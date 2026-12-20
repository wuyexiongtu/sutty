// multi-viewport clipped rendering. Proves both the D2D and the
// GDI path draw each pane inside its own viewport: independent snapshots,
// divider never overwritten, only the focused pane draws a cursor, extra-pane
// selection and scrollbar use the pane's own geometry, and a missing glyph in
// one pane does not mark another pane.

#include "app_window.h"

#include <d2d1.h>
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr COLORREF kCanvasColor = RGB(16, 18, 22);
constexpr COLORREF kDividerColor = RGB(60, 66, 76);
constexpr COLORREF kCursorColor = RGB(70, 140, 210);
constexpr COLORREF kD2DSelectionColor = RGB(66, 128, 214);
constexpr COLORREF kGdiSelectionColor = RGB(47, 86, 141);
constexpr COLORREF kScrollbarThumbColor = RGB(96, 108, 124);

struct Pixels {
    HBITMAP bitmap = nullptr;
    HDC memory_dc = nullptr;
    HDC window_dc = nullptr;
    HGDIOBJ previous_bitmap = nullptr;
    std::vector<std::uint32_t> data;
    int width = 0;
    int height = 0;
};

void ReleasePixels(Pixels& pixels) {
    if (pixels.memory_dc != nullptr) {
        if (pixels.previous_bitmap != nullptr) {
            SelectObject(pixels.memory_dc, pixels.previous_bitmap);
        }
        DeleteDC(pixels.memory_dc);
    }
    if (pixels.bitmap != nullptr) {
        DeleteObject(pixels.bitmap);
    }
    if (pixels.window_dc != nullptr) {
        ReleaseDC(nullptr, pixels.window_dc);
    }
    pixels = Pixels{};
}

bool AllocateDib(HWND hwnd, Pixels& pixels, void** bits_out) {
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
    pixels.bitmap =
        CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (pixels.bitmap == nullptr || bits == nullptr) {
        ReleasePixels(pixels);
        return false;
    }
    pixels.width = width;
    pixels.height = height;
    *bits_out = bits;
    return true;
}

bool CaptureD2D(HWND hwnd, Pixels& pixels) {
    void* bits = nullptr;
    if (!AllocateDib(hwnd, pixels, &bits)) {
        return false;
    }
    pixels.window_dc = GetDC(hwnd);
    if (pixels.window_dc == nullptr) {
        ReleasePixels(pixels);
        return false;
    }
    pixels.memory_dc = CreateCompatibleDC(pixels.window_dc);
    if (pixels.memory_dc == nullptr) {
        ReleasePixels(pixels);
        return false;
    }
    pixels.previous_bitmap = SelectObject(pixels.memory_dc, pixels.bitmap);
    if (pixels.previous_bitmap == nullptr) {
        ReleasePixels(pixels);
        return false;
    }
    if (BitBlt(pixels.memory_dc, 0, 0, pixels.width, pixels.height,
               pixels.window_dc, 0, 0, SRCCOPY) == FALSE) {
        ReleasePixels(pixels);
        return false;
    }
    const std::size_t count =
        static_cast<std::size_t>(pixels.width) * pixels.height;
    const auto* source = static_cast<const std::uint32_t*>(bits);
    pixels.data.assign(source, source + count);
    return true;
}

bool CaptureGdi(sutty::AppWindow& window, Pixels& pixels) {
    void* bits = nullptr;
    if (!AllocateDib(window.hwnd(), pixels, &bits)) {
        return false;
    }
    pixels.window_dc = GetDC(window.hwnd());
    if (pixels.window_dc == nullptr) {
        ReleasePixels(pixels);
        return false;
    }
    pixels.memory_dc = CreateCompatibleDC(pixels.window_dc);
    if (pixels.memory_dc == nullptr) {
        ReleasePixels(pixels);
        return false;
    }
    pixels.previous_bitmap = SelectObject(pixels.memory_dc, pixels.bitmap);
    if (pixels.previous_bitmap == nullptr) {
        ReleasePixels(pixels);
        return false;
    }
    window.paint_gdi_for_testing(pixels.memory_dc);
    const std::size_t count =
        static_cast<std::size_t>(pixels.width) * pixels.height;
    const auto* source = static_cast<const std::uint32_t*>(bits);
    pixels.data.assign(source, source + count);
    return true;
}

bool PixelAt(const Pixels& pixels, int x, int y, COLORREF* color) {
    if (x < 0 || y < 0 || x >= pixels.width || y >= pixels.height ||
        pixels.data.empty()) {
        return false;
    }
    const std::uint32_t pixel =
        pixels.data[static_cast<std::size_t>(y) * pixels.width + x];
    *color = RGB(static_cast<BYTE>((pixel >> 16) & 0xFF),
                 static_cast<BYTE>((pixel >> 8) & 0xFF),
                 static_cast<BYTE>(pixel & 0xFF));
    return true;
}

int CountColor(const Pixels& pixels, const RECT& area, COLORREF color) {
    int count = 0;
    const int left = area.left < 0 ? 0 : area.left;
    const int top = area.top < 0 ? 0 : area.top;
    const int right = area.right > pixels.width ? pixels.width : area.right;
    const int bottom = area.bottom > pixels.height ? pixels.height : area.bottom;
    for (int y = top; y < bottom; ++y) {
        for (int x = left; x < right; ++x) {
            COLORREF actual = CLR_INVALID;
            if (PixelAt(pixels, x, y, &actual) && actual == color) {
                ++count;
            }
        }
    }
    return count;
}

int CountNotColor(const Pixels& pixels, const RECT& area, COLORREF color) {
    int count = 0;
    const int left = area.left < 0 ? 0 : area.left;
    const int top = area.top < 0 ? 0 : area.top;
    const int right = area.right > pixels.width ? pixels.width : area.right;
    const int bottom = area.bottom > pixels.height ? pixels.height : area.bottom;
    for (int y = top; y < bottom; ++y) {
        for (int x = left; x < right; ++x) {
            COLORREF actual = CLR_INVALID;
            if (PixelAt(pixels, x, y, &actual) && actual != color) {
                ++count;
            }
        }
    }
    return count;
}

void InvalidateAndPaint(HWND hwnd) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
}

sutty::render::TextSnapshot MakeSnapshot(unsigned rows, unsigned columns) {
    sutty::render::TextSnapshot snapshot;
    snapshot.rows.resize(rows);
    for (sutty::render::TextRow& row : snapshot.rows) {
        row.cells.resize(columns);
    }
    return snapshot;
}

void PutText(sutty::render::TextSnapshot& snapshot, unsigned row,
             unsigned column, const std::wstring& text) {
    if (row >= snapshot.rows.size()) {
        return;
    }
    sutty::render::TextRow& target = snapshot.rows[row];
    for (std::size_t i = 0; i < text.size(); ++i) {
        const std::size_t at = column + i;
        if (at >= target.cells.size()) {
            break;
        }
        sutty::render::TextCell& cell = target.cells[at];
        cell.cluster.assign(1, text[i]);
        cell.width_cells = 1;
        cell.color = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
    }
}

RECT CellRect(const sutty::render::GridLayout& grid, unsigned row,
              unsigned col, unsigned columns = 1) {
    RECT rect = grid.CellRect(row, col);
    rect.right = rect.left + static_cast<LONG>(columns * grid.cell_width);
    return rect;
}

bool CreateSizedWindow(sutty::AppWindow& window, HWND* hwnd_out) {
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    HWND hwnd = window.hwnd();
    RECT window_rect{0, 0, 960, 640};
    AdjustWindowRectEx(&window_rect, WS_OVERLAPPEDWINDOW, TRUE, 0);
    // Keep the whole client area on-screen; a smaller hosted desktop clips
    // the right/bottom edges and leaves them unpainted in captures.
    SetWindowPos(hwnd, nullptr, 0, 0,
                 window_rect.right - window_rect.left,
                 window_rect.bottom - window_rect.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    *hwnd_out = hwnd;
    return true;
}

struct PaneFixture {
    RECT primary_rect{};
    RECT extra_rect{};
    RECT divider{};
    sutty::render::GridLayout primary_grid{};
    sutty::render::GridLayout extra_grid{};
    sutty::render::TextSnapshot extra_snapshot{};
};

bool PreparePanes(sutty::AppWindow& window, bool visible, PaneFixture* fixture) {
    HWND hwnd = nullptr;
    if (!CreateSizedWindow(window, &hwnd)) {
        return false;
    }
    if (visible) {
        ShowWindow(hwnd, SW_SHOW);
        BringWindowToTop(hwnd);
        SetForegroundWindow(hwnd);
        InvalidateAndPaint(hwnd);
    } else {
        window.layout_for_testing();
    }
    window.set_text_chain_families_for_testing(
        {L"Consolas", L"Microsoft YaHei"});

    window.PrepareSessionTabForTesting(101);
    if (window.SplitPaneForTesting(101, 102, sutty::SplitDirection::kRight,
                                   true) == nullptr) {
        return false;
    }

    fixture->primary_rect = window.pane_rect_for_testing(101, 101);
    fixture->extra_rect = window.pane_rect_for_testing(101, 102);
    fixture->divider = window.pane_divider_rect_for_testing(101, 0);
    fixture->primary_grid = window.pane_grid_for_testing(101, 101);
    fixture->extra_grid = window.pane_grid_for_testing(101, 102);
    if (!fixture->primary_grid.valid || !fixture->extra_grid.valid ||
        fixture->primary_grid.rows < 4 || fixture->extra_grid.rows < 4) {
        return false;
    }

    sutty::render::TextSnapshot primary_snapshot =
        MakeSnapshot(fixture->primary_grid.rows, fixture->primary_grid.columns);
    PutText(primary_snapshot, 0, 1, L"PRIMARY");
    fixture->extra_snapshot =
        MakeSnapshot(fixture->extra_grid.rows, fixture->extra_grid.columns);
    PutText(fixture->extra_snapshot, 1, 1, L"EXTRA");

    window.set_pane_text_snapshot_for_testing(101,
                                              std::move(primary_snapshot));
    window.set_pane_text_snapshot_for_testing(102, fixture->extra_snapshot);
    window.set_pane_cursor_for_testing(101, 2, 3, true, false, 1);
    window.set_pane_cursor_for_testing(102, 2, 3, true, false, 1);
    window.set_pane_selection_line_for_testing(102, 77, 2, 10);
    window.set_pane_scroll_for_testing(102, 40, 0, false);
    if (visible) {
        InvalidateAndPaint(hwnd);
    }
    return true;
}

bool VerifyPixels(const PaneFixture& fixture, const Pixels& pixels,
                  bool gdi) {
    const COLORREF selection_color =
        gdi ? kGdiSelectionColor : kD2DSelectionColor;

    // Each pane shows its own snapshot inside its own viewport.
    const RECT primary_text_area = CellRect(fixture.primary_grid, 0, 1, 7);
    const RECT extra_text_area = CellRect(fixture.extra_grid, 1, 1, 5);
    const int primary_text =
        CountNotColor(pixels, primary_text_area, kCanvasColor);
    const int extra_text =
        CountNotColor(pixels, extra_text_area, kCanvasColor);

    // Divider is painted by the shell and must never be covered by panes.
    bool divider_ok = true;
    if (fixture.divider.right <= fixture.divider.left ||
        fixture.divider.bottom <= fixture.divider.top) {
        divider_ok = false;
    } else {
        const int sample_y[] = {
            fixture.divider.top + 1,
            fixture.divider.top + (fixture.divider.bottom -
                                   fixture.divider.top) / 2,
            fixture.divider.bottom - 2};
        for (int y : sample_y) {
            COLORREF actual = CLR_INVALID;
            if (!PixelAt(pixels, fixture.divider.left, y, &actual) ||
                actual != kDividerColor) {
                divider_ok = false;
                break;
            }
        }
    }

    // Only the focused extra pane draws its cursor.
    const RECT primary_cursor = CellRect(fixture.primary_grid, 2, 3);
    const RECT extra_cursor = CellRect(fixture.extra_grid, 2, 3);
    COLORREF primary_cursor_px = CLR_INVALID;
    COLORREF extra_cursor_px = CLR_INVALID;
    const bool primary_cursor_at =
        PixelAt(pixels, (primary_cursor.left + primary_cursor.right) / 2,
                (primary_cursor.top + primary_cursor.bottom) / 2,
                &primary_cursor_px);
    const bool extra_cursor_at =
        PixelAt(pixels, (extra_cursor.left + extra_cursor.right) / 2,
                (extra_cursor.top + extra_cursor.bottom) / 2,
                &extra_cursor_px);
    const bool cursor_ok = primary_cursor_at && extra_cursor_at &&
                           primary_cursor_px == kCanvasColor &&
                           extra_cursor_px == kCursorColor;

    // Extra-pane selection is built from the pane's own SelectionModel. D2D
    // applies the selection alpha over the canvas; GDI uses its flat colour.
    const RECT extra_selection = CellRect(fixture.extra_grid, 0, 4);
    COLORREF selection_px = CLR_INVALID;
    const bool selection_pixel_ok =
        PixelAt(pixels, (extra_selection.left + extra_selection.right) / 2,
                (extra_selection.top + extra_selection.bottom) / 2,
                &selection_px) &&
        (gdi ? selection_px == selection_color
             : (GetBValue(selection_px) >= 120 &&
                GetBValue(selection_px) <= 165 &&
                static_cast<int>(GetBValue(selection_px)) -
                        static_cast<int>(GetRValue(selection_px)) >= 70 &&
                GetRValue(selection_px) <= 60));
    const bool selection_ok =
        selection_pixel_ok &&
        CountColor(pixels, fixture.primary_rect, selection_color) == 0;

    // Extra-pane scrollbar is drawn at that pane's own right edge.
    RECT extra_scroll_strip = fixture.extra_rect;
    extra_scroll_strip.left = extra_scroll_strip.right - 12;
    const int extra_thumb =
        CountColor(pixels, extra_scroll_strip, kScrollbarThumbColor);
    RECT primary_scroll_strip = fixture.primary_rect;
    primary_scroll_strip.left = primary_scroll_strip.right - 12;
    const int primary_thumb =
        CountColor(pixels, primary_scroll_strip, kScrollbarThumbColor);

    std::printf(
        "pane_render_%s primary_text=%d extra_text=%d divider=%d cursor=%d "
        "selection=%d extra_thumb=%d primary_thumb=%d\n",
        gdi ? "gdi" : "d2d", primary_text, extra_text, divider_ok ? 1 : 0,
        cursor_ok ? 1 : 0, selection_ok ? 1 : 0, extra_thumb, primary_thumb);
    return primary_text >= 20 && extra_text >= 20 && divider_ok && cursor_ok &&
           selection_ok && extra_thumb >= 8 && primary_thumb == 0;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(GetModuleHandleW(nullptr),
                            sutty::win32::DpiMetrics{96, 96}, true);
    PaneFixture fixture{};
    if (!PreparePanes(window, true, &fixture)) {
        puts("FAIL prepare d2d panes");
        return 1;
    }
    if (window.active_focused_pane_id_for_testing() != 102) {
        puts("FAIL focused pane hook");
        return 1;
    }

    Pixels d2d{};
    const bool d2d_ready = window.d2d_ready();
    const bool d2d_captured = CaptureD2D(window.hwnd(), d2d);
    const bool d2d_ok = d2d_ready && d2d_captured &&
                        VerifyPixels(fixture, d2d, false);
    ReleasePixels(d2d);

    // Missing glyph in the extra pane marks only that pane; the status bar
    // aggregates any active pane. Primary pane flag must stay untouched.
    sutty::render::TextSnapshot extra_missing = fixture.extra_snapshot;
    PutText(extra_missing, 3, 1, std::wstring(1, static_cast<wchar_t>(0xE0A0)));
    window.set_pane_text_snapshot_for_testing(102, std::move(extra_missing));
    InvalidateAndPaint(window.hwnd());
    const sutty::SessionTab* extra_pane =
        window.session_pane_for_testing(102);
    const sutty::SessionTab* primary_pane =
        window.session_pane_for_testing(101);
    const std::wstring status = window.status_text_for_testing();
    const bool missing_isolated =
        extra_pane != nullptr && primary_pane != nullptr &&
        extra_pane->missing_glyph_prompt && !primary_pane->missing_glyph_prompt &&
        status.find(L"missing glyphs") != std::wstring::npos;

    const HWND d2d_hwnd = window.hwnd();
    const bool d2d_posted = PostMessageW(d2d_hwnd, WM_CLOSE, 0, 0) != FALSE;
    const int d2d_result = d2d_posted ? window.RunMessageLoop() : -1;
    const bool d2d_closed =
        d2d_posted && IsWindow(d2d_hwnd) == FALSE && d2d_result == 0;

    sutty::AppWindow gdi_window(GetModuleHandleW(nullptr),
                                sutty::win32::DpiMetrics{96, 96}, false);
    PaneFixture gdi_fixture{};
    bool gdi_ok = false;
    if (PreparePanes(gdi_window, false, &gdi_fixture)) {
        Pixels gdi{};
        const bool gdi_captured = CaptureGdi(gdi_window, gdi);
        gdi_ok = gdi_captured && VerifyPixels(gdi_fixture, gdi, true);
        ReleasePixels(gdi);
    }
    const HWND gdi_hwnd = gdi_window.hwnd();
    if (gdi_hwnd != nullptr && IsWindow(gdi_hwnd)) {
        PostMessageW(gdi_hwnd, WM_CLOSE, 0, 0);
        gdi_window.RunMessageLoop();
    }

    const bool pass = d2d_ok && missing_isolated && gdi_ok && d2d_closed;
    std::printf("pane_render_visibility d2d=%d missing=%d gdi=%d exit=%d %s\n",
                d2d_ok ? 1 : 0, missing_isolated ? 1 : 0, gdi_ok ? 1 : 0,
                pass ? 0 : 1, pass ? "pane_render_visibility=ok" : "FAIL");
    return pass ? 0 : 1;
}