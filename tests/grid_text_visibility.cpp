#include "app_window.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace {

const COLORREF kTabStripColor = GetSysColor(COLOR_3DFACE);
const COLORREF kStatusBarColor = GetSysColor(COLOR_3DFACE);
constexpr int kMinimumTextPixels = 10;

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

// GetPixel per pixel costs a driver round trip and made this test exceed the
// CTest timeout on the shell strips (tens of thousands of pixels). Copy the
// client into a 32bpp DIB once and scan memory instead.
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
    info.bmiHeader.biHeight = -height;  // top-down rows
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

    if (BitBlt(capture.memory_dc, 0, 0, width, height, capture.window_dc, 0, 0, SRCCOPY) == FALSE) {
        ReleaseCapture(capture);
        return false;
    }

    capture.pixels = static_cast<const std::uint32_t*>(bits);
    capture.width = width;
    capture.height = height;
    return true;
}

struct AreaScan {
    int total = 0;
    int matching = 0;  // pixels equal to the requested background colour
    bool valid = false;
};

// Counts scanned pixels and how many still carry the strip background colour.
// A blank readback (all white) has matching == 0 and must not be read as "text
// present"; before the window was activated this test could pass that way.
AreaScan ScanArea(const ClientCapture& capture, const RECT& area, COLORREF background) {
    AreaScan scan{};
    if (capture.pixels == nullptr) {
        return scan;
    }

    int left = area.left + 4;
    int right = area.right - 4;
    int top = area.top + 4;
    int bottom = area.bottom - 4;
    if (left < 0) {
        left = 0;
    }
    if (top < 0) {
        top = 0;
    }
    if (right > capture.width) {
        right = capture.width;
    }
    if (bottom > capture.height) {
        bottom = capture.height;
    }
    if (right <= left || bottom <= top) {
        return scan;
    }
    const BYTE background_red = GetRValue(background);
    const BYTE background_green = GetGValue(background);
    const BYTE background_blue = GetBValue(background);

    for (int y = top; y < bottom; ++y) {
        const std::uint32_t* row = capture.pixels + static_cast<std::size_t>(y) * capture.width;
        for (int x = left; x < right; ++x) {
            const std::uint32_t pixel = row[x];
            const BYTE red = static_cast<BYTE>((pixel >> 16) & 0xFF);
            const BYTE green = static_cast<BYTE>((pixel >> 8) & 0xFF);
            const BYTE blue = static_cast<BYTE>(pixel & 0xFF);
            ++scan.total;
            if (red == background_red && green == background_green && blue == background_blue) {
                ++scan.matching;
            }
        }
    }
    scan.valid = true;
    return scan;
}

// Text pixels are only meaningful when most of the strip still shows its own
// background colour; otherwise the readback is blank and the count is junk.
int TextPixels(const AreaScan& scan) {
    if (!scan.valid || scan.total <= 0 || scan.matching * 2 < scan.total) {
        return -1;
    }
    return scan.total - scan.matching;
}

void InvalidateAndPaint(HWND hwnd) {
    // Match grid_smoke: a D2D target can return kRetry on its first Win7
    // frame, so drive one follow-up paint after a full invalidation.
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96});
    if (!window.Create(SW_HIDE)) {
        std::printf("grid_text_visibility create=failed exit=1\n");
        return 1;
    }

    const HWND hwnd = window.hwnd();
    RECT window_rect{0, 0, 960, 640};
    AdjustWindowRectEx(&window_rect, WS_OVERLAPPEDWINDOW, TRUE, 0);
    // Keep the whole client area on-screen; a smaller hosted desktop clips
    // the right/bottom edges and leaves them unpainted in captures.
    SetWindowPos(
        hwnd,
        nullptr,
        0,
        0,
        window_rect.right - window_rect.left,
        window_rect.bottom - window_rect.top,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    // Activation matters: without it this session's D2D hwnd target presents a
    // blank surface, and the blank surface used to count as "text present".
    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    InvalidateAndPaint(hwnd);

    const RECT tab_strip = window.layout().tab_strip;
    const RECT status_bar = window.layout().status_bar;
    const bool d2d_ready = window.d2d_ready();

    ClientCapture before{};
    const bool captured_before = CaptureClient(hwnd, before);
    const AreaScan tab_before_scan = captured_before ? ScanArea(before, tab_strip, kTabStripColor) : AreaScan{};
    const AreaScan status_before_scan =
        captured_before ? ScanArea(before, status_bar, kStatusBarColor) : AreaScan{};
    const int tab_before = TextPixels(tab_before_scan);
    const int status_before = TextPixels(status_before_scan);
    ReleaseCapture(before);

    const bool moved = window.SetCursorCell(5, 10);
    UpdateWindow(hwnd);

    ClientCapture after{};
    const bool captured_after = CaptureClient(hwnd, after);
    const AreaScan tab_after_scan = captured_after ? ScanArea(after, tab_strip, kTabStripColor) : AreaScan{};
    const AreaScan status_after_scan =
        captured_after ? ScanArea(after, status_bar, kStatusBarColor) : AreaScan{};
    const int tab_after = TextPixels(tab_after_scan);
    const int status_after = TextPixels(status_after_scan);
    ReleaseCapture(after);

    const bool readback_ok =
        tab_before_scan.valid && status_before_scan.valid && tab_after_scan.valid &&
        status_after_scan.valid && tab_before >= 0 && status_before >= 0 && tab_after >= 0 &&
        status_after >= 0;
    // Idle startup keeps the status bar blank and has no TABS placeholder;
    // the tab strip still carries the visible new-tab (+) affordance.
    const bool before_ok = tab_before >= kMinimumTextPixels && status_before == 0;
    const bool after_ok = tab_after >= kMinimumTextPixels && status_after == 0;

    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool pass = d2d_ready && moved && captured_before && captured_after && readback_ok &&
                      before_ok && after_ok && closed;

    std::printf(
        "grid_text_visibility d2d=%d moved=%d readback=%d tab_before=%d tab_after=%d "
        "status_before=%d status_after=%d close=%d exit=%d\n",
        d2d_ready ? 1 : 0,
        moved ? 1 : 0,
        readback_ok ? 1 : 0,
        tab_before,
        tab_after,
        status_before,
        status_after,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
