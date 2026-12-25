// P1-08b: D2D composition overlay visibility. This captures a real software
// D2D frame with a fake IME backend, so the test observes the inline preview,
// the opaque cover over committed text, the composition caret, and the hidden
// block cursor without needing a real input method.

#include "app_window.h"
#include "ime_backend.h"

#include <d2d1helper.h>
#include <imm.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

namespace {

using sutty::AppWindow;
using sutty::ImeBackend;
using sutty::ImeReadResult;

class FakeImeBackend final : public ImeBackend {
public:
    ImeReadResult ReadCompositionString(HWND, DWORD, std::size_t,
                                        std::wstring* text) override {
        if (text == nullptr) {
            return ImeReadResult::kUnavailable;
        }
        *text = text_;
        return ImeReadResult::kOk;
    }

    ImeReadResult ReadCompositionCursor(HWND, std::size_t max_chars,
                                        std::size_t* cursor) override {
        if (cursor == nullptr) {
            return ImeReadResult::kUnavailable;
        }
        *cursor = cursor_ <= max_chars ? cursor_ : max_chars;
        return ImeReadResult::kOk;
    }

    bool SetCompositionWindow(HWND, POINT) override { return true; }
    bool SetCandidateWindow(HWND, POINT) override { return true; }
    bool CancelComposition(HWND) noexcept override { return true; }

    void SetText(std::wstring text) noexcept { text_ = std::move(text); }
    void SetCursor(std::size_t cursor) noexcept { cursor_ = cursor; }

private:
    std::wstring text_;
    std::size_t cursor_ = 0;
};

struct Capture {
    HBITMAP bitmap = nullptr;
    HDC memory_dc = nullptr;
    HDC window_dc = nullptr;
    HGDIOBJ previous_bitmap = nullptr;
    const std::uint32_t* pixels = nullptr;
    int width = 0;
    int height = 0;
};

void ReleaseCapture(Capture& capture) {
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
    capture = Capture{};
}

bool CaptureClient(HWND hwnd, Capture& capture) {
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
    capture.bitmap =
        CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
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
    if (BitBlt(capture.memory_dc, 0, 0, width, height, capture.window_dc, 0, 0,
               SRCCOPY) == FALSE) {
        ReleaseCapture(capture);
        return false;
    }
    capture.pixels = static_cast<const std::uint32_t*>(bits);
    capture.width = width;
    capture.height = height;
    return true;
}

struct Scan {
    int light = 0;
    int red = 0;
    int cursor_fill = 0;
    int composition_caret = 0;
};

void ScanPixels(const Capture& capture, const RECT& area, Scan* scan) {
    if (scan == nullptr || capture.pixels == nullptr) {
        return;
    }
    int left = area.left;
    int right = area.right;
    int top = area.top;
    int bottom = area.bottom;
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
        return;
    }
    for (int y = top; y < bottom; ++y) {
        const std::uint32_t* row =
            capture.pixels + static_cast<std::size_t>(y) * capture.width;
        for (int x = left; x < right; ++x) {
            const std::uint32_t pixel = row[x];
            const int red = static_cast<int>((pixel >> 16) & 0xFF);
            const int green = static_cast<int>((pixel >> 8) & 0xFF);
            const int blue = static_cast<int>(pixel & 0xFF);
            if (red >= 220 && green >= 220 && blue >= 220) {
                ++scan->light;
            }
            if (red >= 180 && green <= 60 && blue <= 60) {
                ++scan->red;
            }
            if (std::abs(red - 70) <= 3 && std::abs(green - 140) <= 3 &&
                std::abs(blue - 210) <= 3) {
                ++scan->cursor_fill;
            }
            if (red >= 90 && red <= 165 && green >= 165 && blue >= 210) {
                ++scan->composition_caret;
            }
        }
    }
}

RECT CellArea(const AppWindow& window,
              unsigned row,
              unsigned column,
              unsigned width_cells) {
    const int x = static_cast<int>(window.grid_origin_x()) +
                  static_cast<int>(column * window.grid_cell_width());
    const int y = static_cast<int>(window.grid_origin_y()) +
                  static_cast<int>(row * window.grid_cell_height());
    return RECT{x, y, x + static_cast<int>(width_cells * window.grid_cell_width()),
                y + static_cast<int>(window.grid_cell_height())};
}

void PaintNow(HWND hwnd) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
}

void SendComposition(HWND hwnd, DWORD flags) {
    SendMessageW(hwnd, WM_IME_COMPOSITION, 0, static_cast<LPARAM>(flags));
}

bool Check(bool condition, const char* label) {
    if (!condition) {
        std::printf("window_ime_composition_visibility check=%s result=failed\n",
                    label);
    }
    return condition;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    auto backend = std::make_unique<FakeImeBackend>();
    FakeImeBackend* ime = backend.get();
    AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96},
                     true, nullptr, std::move(backend));
    if (!window.Create(SW_HIDE)) {
        std::printf(
            "window_ime_composition_visibility create=failed exit=1\n");
        return 1;
    }

    const HWND hwnd = window.hwnd();
    RECT window_rect{0, 0, 960, 640};
    AdjustWindowRectEx(&window_rect, WS_OVERLAPPEDWINDOW, TRUE, 0);
    SetWindowPos(hwnd, nullptr, 100, 100,
                 window_rect.right - window_rect.left,
                 window_rect.bottom - window_rect.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    PaintNow(hwnd);
    window.layout_for_testing();

    constexpr unsigned kAnchorRow = 4;
    constexpr unsigned kAnchorColumn = 6;
    sutty::render::TextSnapshot snapshot;
    snapshot.rows.resize(window.grid_rows());
    for (sutty::render::TextRow& row : snapshot.rows) {
        row.cells.resize(window.grid_columns());
    }
    if (kAnchorRow < snapshot.rows.size() &&
        kAnchorColumn < snapshot.rows[kAnchorRow].cells.size()) {
        snapshot.rows[kAnchorRow].cells[kAnchorColumn].cluster = L"X";
        snapshot.rows[kAnchorRow].cells[kAnchorColumn].color =
            D2D1::ColorF(1.0f, 0.0f, 0.0f, 1.0f);
    }
    window.set_text_snapshot_for_testing(std::move(snapshot));
    window.set_cursor_visible_for_testing(true);
    const bool cursor_set = window.SetCursorCell(kAnchorRow, kAnchorColumn);
    PaintNow(hwnd);

    ime->SetText(L"zhong");
    ime->SetCursor(3);
    SendMessageW(hwnd, WM_IME_STARTCOMPOSITION, 0, 0);
    SendComposition(hwnd, GCS_COMPSTR);
    PaintNow(hwnd);

    const auto& layout = window.ime_layout_for_testing();
    const bool layout_ok = layout.rows.size() == 1 &&
                           layout.rows[0].cells.size() == 5 &&
                           layout.caret_column ==
                               window.ime_anchor_column_for_testing() + 3;
    Capture preview{};
    const bool preview_captured = CaptureClient(hwnd, preview);
    Scan preview_scan{};
    if (preview_captured) {
        ScanPixels(preview,
                   CellArea(window, kAnchorRow, kAnchorColumn, 5),
                   &preview_scan);
    }
    const bool preview_ok = preview_scan.light >= 8;
    const bool opaque_ok = preview_scan.red == 0;
    const bool caret_ok = preview_scan.composition_caret > 0;
    const bool block_hidden = preview_scan.cursor_fill == 0;
    ReleaseCapture(preview);

    SendMessageW(hwnd, WM_IME_ENDCOMPOSITION, 0, 0);
    PaintNow(hwnd);
    Capture ended{};
    const bool ended_captured = CaptureClient(hwnd, ended);
    Scan ended_scan{};
    if (ended_captured) {
        ScanPixels(ended,
                   CellArea(window, kAnchorRow, kAnchorColumn, 5),
                   &ended_scan);
    }
    const bool end_clears_overlay = ended_scan.light == 0;
    const bool end_restores_block = ended_scan.cursor_fill > 0;
    ReleaseCapture(ended);

    // CJK preview uses two 2-cell clusters; this catches a missing wide tail
    // in the temporary snapshot rather than only the pure layout.
    ime->SetText(L"\u4E2D\u6587");
    ime->SetCursor(2);
    SendMessageW(hwnd, WM_IME_STARTCOMPOSITION, 0, 0);
    SendComposition(hwnd, GCS_COMPSTR);
    PaintNow(hwnd);
    const auto& cjk_layout = window.ime_layout_for_testing();
    const bool cjk_layout_ok =
        cjk_layout.rows.size() == 1 && cjk_layout.rows[0].cells.size() == 2 &&
        cjk_layout.rows[0].cells[0].width_cells == 2 &&
        cjk_layout.rows[0].cells[1].width_cells == 2;
    Capture cjk{};
    const bool cjk_captured = CaptureClient(hwnd, cjk);
    Scan cjk_scan{};
    if (cjk_captured) {
        ScanPixels(cjk, CellArea(window, kAnchorRow, kAnchorColumn, 4),
                   &cjk_scan);
    }
    const bool cjk_ok = cjk_scan.light >= 8;
    const bool cjk_block_hidden = cjk_scan.cursor_fill == 0;
    ReleaseCapture(cjk);
    SendMessageW(hwnd, WM_IME_ENDCOMPOSITION, 0, 0);

    // A composition that wraps must draw its continuation row at column 0.
    // This catches an anchor offset being applied to every row instead of only
    // the first row.
    ime->SetText(std::wstring(window.grid_columns(), L'a'));
    ime->SetCursor(0);
    SendMessageW(hwnd, WM_IME_STARTCOMPOSITION, 0, 0);
    SendComposition(hwnd, GCS_COMPSTR);
    PaintNow(hwnd);
    const auto& wrap_layout = window.ime_layout_for_testing();
    const bool wrap_layout_ok =
        wrap_layout.rows.size() == 2 &&
        wrap_layout.rows[0].row == kAnchorRow &&
        wrap_layout.rows[1].row == kAnchorRow + 1 &&
        wrap_layout.rows[1].first_column == 0;
    Capture wrap{};
    const bool wrap_captured = CaptureClient(hwnd, wrap);
    Scan wrap_scan{};
    if (wrap_captured && kAnchorRow + 1 < window.grid_rows()) {
        ScanPixels(wrap,
                   CellArea(window, kAnchorRow + 1, 0,
                            std::min(6u, window.grid_columns())),
                   &wrap_scan);
    }
    const bool wrap_ok = wrap_captured && wrap_scan.light >= 8;
    ReleaseCapture(wrap);
    SendMessageW(hwnd, WM_IME_ENDCOMPOSITION, 0, 0);
    PaintNow(hwnd);

    const bool d2d_ready = window.d2d_ready();
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int loop_result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && loop_result == 0;

    const bool pass = d2d_ready && cursor_set && layout_ok && preview_captured &&
                      ended_captured && cjk_captured && preview_ok && opaque_ok &&
                      caret_ok && block_hidden && end_clears_overlay &&
                      end_restores_block && cjk_layout_ok && cjk_ok &&
                      cjk_block_hidden && wrap_layout_ok && wrap_ok && closed;

    std::printf(
        "window_ime_composition_visibility d2d=%d cursor=%d layout=%d "
        "capture=%d light=%d red=%d caret=%d block_hidden=%d end_overlay=%d "
        "end_block=%d cjk_layout=%d cjk_light=%d cjk_block=%d "
        "wrap_layout=%d wrap_light=%d close=%d exit=%d\n",
        d2d_ready ? 1 : 0, cursor_set ? 1 : 0, layout_ok ? 1 : 0,
        preview_captured && ended_captured && cjk_captured && wrap_captured
            ? 1
            : 0,
        preview_scan.light, preview_scan.red, preview_scan.composition_caret,
        block_hidden ? 1 : 0, end_clears_overlay ? 1 : 0,
        end_restores_block ? 1 : 0, cjk_layout_ok ? 1 : 0, cjk_scan.light,
        cjk_block_hidden ? 1 : 0, wrap_layout_ok ? 1 : 0, wrap_scan.light,
        closed ? 1 : 0, pass ? 0 : 1);
    return pass ? 0 : 1;
}
