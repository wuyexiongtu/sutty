#include "d2d_renderer.h"
#include "text_chain.h"

#include <d2d1helper.h>
#include <windows.h>

#include <cstdint>
#include <cstdio>

namespace {

constexpr const wchar_t* kClassName = L"SuttyD2DTextSmoke";

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

void PumpMessages() {
    MSG message = {};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != 0) {
        if (message.message == WM_QUIT) {
            return;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

struct ClientCapture {
    HBITMAP bitmap = nullptr;
    HDC memory_dc = nullptr;
    HDC window_dc = nullptr;
    HGDIOBJ previous_bitmap = nullptr;
    const std::uint32_t* pixels = nullptr;
    int width = 0;
    int height = 0;
};

void ReleaseCapture(ClientCapture& capture) {
    if (capture.memory_dc != nullptr) {
        if (capture.previous_bitmap != nullptr) {
            SelectObject(capture.memory_dc, capture.previous_bitmap);
        }
        DeleteDC(capture.memory_dc);
    }
    if (capture.bitmap != nullptr) {
        DeleteObject(capture.bitmap);
    }
    if (capture.window_dc != nullptr) {
        ReleaseDC(nullptr, capture.window_dc);
    }
    capture = ClientCapture{};
}

bool CaptureClient(HWND hwnd, ClientCapture& capture) {
    RECT client{};
    if (GetClientRect(hwnd, &client) == FALSE) {
        return false;
    }
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    if (width <= 0 || height <= 0) {
        return false;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    capture.bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (capture.bitmap == nullptr || bits == nullptr) {
        ReleaseCapture(capture);
        return false;
    }

    capture.window_dc = GetDC(hwnd);
    if (capture.window_dc == nullptr) {
        ReleaseCapture(capture);
        return false;
    }

    capture.memory_dc = CreateCompatibleDC(capture.window_dc);
    if (capture.memory_dc == nullptr) {
        ReleaseCapture(capture);
        return false;
    }

    capture.previous_bitmap = SelectObject(capture.memory_dc, capture.bitmap);
    if (capture.previous_bitmap == nullptr) {
        ReleaseCapture(capture);
        return false;
    }

    if (BitBlt(
            capture.memory_dc,
            0,
            0,
            width,
            height,
            capture.window_dc,
            0,
            0,
            SRCCOPY) == FALSE) {
        ReleaseCapture(capture);
        return false;
    }

    capture.pixels = static_cast<const std::uint32_t*>(bits);
    capture.width = width;
    capture.height = height;
    return true;
}

std::uint32_t PixelAt(const ClientCapture& capture, int x, int y) {
    if (capture.pixels == nullptr || x < 0 || y < 0 || x >= capture.width ||
        y >= capture.height) {
        return 0;
    }
    return capture.pixels[static_cast<std::size_t>(y) * capture.width + x];
}

int CountBrightPixels(const ClientCapture& capture, const RECT& area) {
    int count = 0;
    for (int y = area.top; y < area.bottom; ++y) {
        for (int x = area.left; x < area.right; ++x) {
            const std::uint32_t pixel = PixelAt(capture, x, y);
            const unsigned red = (pixel >> 16) & 0xFF;
            const unsigned green = (pixel >> 8) & 0xFF;
            const unsigned blue = pixel & 0xFF;
            if (red + green + blue > 240) {
                ++count;
            }
        }
    }
    return count;
}

int CountRedPixels(const ClientCapture& capture, const RECT& area) {
    int count = 0;
    for (int y = area.top; y < area.bottom; ++y) {
        for (int x = area.left; x < area.right; ++x) {
            const std::uint32_t pixel = PixelAt(capture, x, y);
            const unsigned red = (pixel >> 16) & 0xFF;
            const unsigned green = (pixel >> 8) & 0xFF;
            const unsigned blue = pixel & 0xFF;
            if (red > 120 && red > green + 40 && red > blue + 40) {
                ++count;
            }
        }
    }
    return count;
}

bool InClient(const ClientCapture& capture, const RECT& area) {
    return area.left >= 0 && area.top >= 0 && area.right <= capture.width &&
           area.bottom <= capture.height && area.right > area.left &&
           area.bottom > area.top;
}

bool RenderTextFrame(
    sutty::render::D2DRenderer& renderer,
    unsigned width,
    unsigned height,
    const sutty::render::FontMetrics& metrics,
    const sutty::render::GlyphMatch& glyph,
    bool* glyph_drawn,
    bool* rect_drawn) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (!renderer.BeginFrame()) {
            return false;
        }

        renderer.FillRect(
            D2D1::RectF(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height)),
            D2D1::ColorF(0.05f, 0.06f, 0.08f, 1.0f));

        const bool empty_run_rejected = !renderer.DrawGlyphRun(
            DWRITE_GLYPH_RUN{},

            D2D1::Point2F(0.0f, 0.0f),
            D2D1::ColorF(D2D1::ColorF::White));
        const bool invalid_rect_rejected = !renderer.DrawRect(
            D2D1::RectF(0.0f, 0.0f, 1.0f, 1.0f),
            D2D1::ColorF(D2D1::ColorF::Red),
            0.0f);
        if (!empty_run_rejected || !invalid_rect_rejected) {
            renderer.EndFrame();
            return false;
        }

        UINT16 glyph_index = glyph.glyph_index;
        FLOAT advance = static_cast<FLOAT>(metrics.cell_width);
        DWRITE_GLYPH_OFFSET offset{0.0f, 0.0f};
        DWRITE_GLYPH_RUN run{};
        run.fontFace = glyph.face.Get();
        run.fontEmSize = metrics.em_px;
        run.glyphCount = 1;
        run.glyphIndices = &glyph_index;
        run.glyphAdvances = &advance;
        run.glyphOffsets = &offset;
        run.isSideways = FALSE;
        run.bidiLevel = 0;

        *glyph_drawn = renderer.DrawGlyphRun(
            run,
            D2D1::Point2F(40.0f, 40.0f + static_cast<float>(metrics.baseline)),
            D2D1::ColorF(D2D1::ColorF::White));
        *rect_drawn = renderer.DrawRect(
            D2D1::RectF(200.0f, 40.0f, 280.0f, 80.0f),
            D2D1::ColorF(D2D1::ColorF::Red),
            1.5f);

        const sutty::render::FrameResult result = renderer.EndFrame();
        if (result == sutty::render::FrameResult::kOk) {
            return true;
        }
        if (result == sutty::render::FrameResult::kUnavailable) {
            return false;
        }
    }
    return false;
}

bool CheckStateContract() {
    sutty::render::D2DRenderer uninitialized;
    DWRITE_GLYPH_RUN empty{};
    const bool state_rejected = !uninitialized.DrawGlyphRun(
        empty,
        D2D1::Point2F(0.0f, 0.0f),
        D2D1::ColorF(D2D1::ColorF::White));
    return state_rejected && uninitialized.last_hr() == E_NOTIMPL;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    WNDCLASSW window_class{};
    window_class.lpfnWndProc = WindowProc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = kClassName;

    if (RegisterClassW(&window_class) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        std::printf("d2d_text_smoke register-class=failed error=%lu exit=1\n", GetLastError());
        return 1;
    }

    HWND hwnd = CreateWindowExW(
        0,
        kClassName,
        L"sutty D2D text smoke",
        WS_OVERLAPPEDWINDOW,
        100,
        100,
        640,
        240,
        nullptr,
        nullptr,
        window_class.hInstance,
        nullptr);
    if (hwnd == nullptr) {
        std::printf("d2d_text_smoke create-window=failed error=%lu exit=1\n", GetLastError());
        UnregisterClassW(kClassName, window_class.hInstance);
        return 1;
    }

    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    PumpMessages();

    RECT client{};
    GetClientRect(hwnd, &client);
    const unsigned width = static_cast<unsigned>(client.right - client.left);
    const unsigned height = static_cast<unsigned>(client.bottom - client.top);

    sutty::render::TextChain chain;
    const bool chain_ready = chain.Initialize();
    sutty::render::GlyphMatch glyph;
    sutty::render::FontMetrics metrics;
    const bool glyph_ready =
        chain_ready && chain.ResolveGlyph(L'M', &glyph) &&
        chain.ComputeMetrics(12.0f, 96, &metrics);

    sutty::render::D2DRenderer renderer;
    const bool initialized = renderer.Initialize(hwnd, width, height);
    bool frame_ok = false;
    bool glyph_drawn = false;
    bool rect_drawn = false;
    if (initialized && glyph_ready) {
        frame_ok = RenderTextFrame(
            renderer, width, height, metrics, glyph, &glyph_drawn, &rect_drawn);
    }

    int bright_pixels = -1;
    int red_pixels = -1;
    bool capture_ok = false;
    if (frame_ok && glyph_drawn && rect_drawn) {
        Sleep(100);
        PumpMessages();
        ClientCapture capture;
        capture_ok = CaptureClient(hwnd, capture);
        if (capture_ok) {
            const RECT glyph_area{
                32,
                32,
                32 + static_cast<LONG>(metrics.cell_width) * 2,
                32 + static_cast<LONG>(metrics.cell_height) * 2};
            const RECT rect_area{190, 30, 290, 90};
            if (InClient(capture, glyph_area) && InClient(capture, rect_area)) {
                bright_pixels = CountBrightPixels(capture, glyph_area);
                red_pixels = CountRedPixels(capture, rect_area);
            } else {
                capture_ok = false;
            }
        }
        ReleaseCapture(capture);
    }

    const bool state_ok = CheckStateContract();
    const bool pixels_ok = bright_pixels >= 8 && red_pixels >= 8;
    const bool pass = chain_ready && glyph_ready && initialized && frame_ok && glyph_drawn &&
                      rect_drawn && capture_ok && pixels_ok && state_ok;

    std::printf(
        "d2d_text_smoke chain=%d glyph=%d init=%d frame=%d draw=%d rect=%d capture=%d "
        "bright=%d red=%d state=%d exit=%d\n",
        chain_ready ? 1 : 0,
        glyph_ready ? 1 : 0,
        initialized ? 1 : 0,
        frame_ok ? 1 : 0,
        glyph_drawn ? 1 : 0,
        rect_drawn ? 1 : 0,
        capture_ok ? 1 : 0,
        bright_pixels,
        red_pixels,
        state_ok ? 1 : 0,
        pass ? 0 : 1);

    renderer.Shutdown();
    DestroyWindow(hwnd);
    UnregisterClassW(kClassName, window_class.hInstance);
    return pass ? 0 : 1;
}
