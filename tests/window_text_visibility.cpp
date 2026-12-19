#include "app_window.h"
#include "test_text_fixture.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

constexpr COLORREF kCanvasColor = RGB(16, 18, 22);
constexpr int kMinimumRowPixels = 20;
constexpr int kMinimumAsciiPixels = 4;
constexpr int kMinimumCjkPixels = 8;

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

struct Scan {
    int total = 0;
    int background = 0;
    int bright = 0;
    bool valid = false;
};

Scan ScanPixels(
    const std::uint32_t* pixels,
    int width,
    int height,
    const RECT& area) {
    Scan scan{};
    if (pixels == nullptr || width <= 0 || height <= 0) {
        return scan;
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
    if (right > width) {
        right = width;
    }
    if (bottom > height) {
        bottom = height;
    }
    if (right <= left || bottom <= top) {
        return scan;
    }

    const COLORREF background = kCanvasColor;
    const BYTE background_red = static_cast<BYTE>((background >> 0) & 0xFF);
    const BYTE background_green = static_cast<BYTE>((background >> 8) & 0xFF);
    const BYTE background_blue = static_cast<BYTE>((background >> 16) & 0xFF);

    for (int y = top; y < bottom; ++y) {
        const std::uint32_t* row = pixels + static_cast<std::size_t>(y) * width;
        for (int x = left; x < right; ++x) {
            const std::uint32_t pixel = row[x];
            const BYTE red = static_cast<BYTE>((pixel >> 16) & 0xFF);
            const BYTE green = static_cast<BYTE>((pixel >> 8) & 0xFF);
            const BYTE blue = static_cast<BYTE>(pixel & 0xFF);
            ++scan.total;
            if (red == background_red && green == background_green &&
                blue == background_blue) {
                ++scan.background;
            }
            if (static_cast<unsigned>(red) + green + blue > 300) {
                ++scan.bright;
            }
        }
    }
    scan.valid = true;
    return scan;
}

int ForegroundPixels(const Scan& scan) {
    if (!scan.valid || scan.total <= 0 || scan.background * 2 < scan.total) {
        return -1;
    }
    return scan.total - scan.background;
}

struct SampleLocation {
    bool found = false;
    unsigned row = 0;
    unsigned ascii_column = 0;
    unsigned cjk_column = 0;
};

SampleLocation FindMixedSampleRow(const sutty::render::TextSnapshot& snapshot) {
    SampleLocation location;
    for (unsigned row = 0; row < snapshot.rows.size(); ++row) {
        int ascii_column = -1;
        int cjk_column = -1;
        const sutty::render::TextRow& text_row = snapshot.rows[row];
        for (unsigned column = 0; column < text_row.cells.size(); ++column) {
            const sutty::render::TextCell& cell = text_row.cells[column];
            if (cell.cluster.empty() || cell.width_cells == 0) {
                continue;
            }
            const wchar_t codepoint = cell.cluster[0];
            if (codepoint < 0x80 && ascii_column < 0) {
                ascii_column = static_cast<int>(column);
            }
            if (codepoint >= 0x2E80 && codepoint <= 0x9FFF && cjk_column < 0) {
                cjk_column = static_cast<int>(column);
            }
        }
        if (ascii_column >= 0 && cjk_column >= 0) {
            location.found = true;
            location.row = row;
            location.ascii_column = static_cast<unsigned>(ascii_column);
            location.cjk_column = static_cast<unsigned>(cjk_column);
            return location;
        }
    }
    return location;
}

RECT CellArea(
    const sutty::AppWindow& window,
    unsigned row,
    unsigned column,
    unsigned width_cells) {
    const int x = static_cast<int>(window.grid_origin_x()) +
                  static_cast<int>(column * window.grid_cell_width());
    const int y = static_cast<int>(window.grid_origin_y()) +
                  static_cast<int>(row * window.grid_cell_height());
    const int right = x + static_cast<int>(width_cells * window.grid_cell_width());
    const int bottom = y + static_cast<int>(window.grid_cell_height());
    return RECT{x, y, right, bottom};
}

RECT RowArea(const sutty::AppWindow& window, unsigned row) {
    const int x = static_cast<int>(window.grid_origin_x());
    const int y = static_cast<int>(window.grid_origin_y()) +
                  static_cast<int>(row * window.grid_cell_height());
    const int right = x + static_cast<int>(window.grid_columns() * window.grid_cell_width());
    const int bottom = y + static_cast<int>(window.grid_cell_height());
    return RECT{x, y, right, bottom};
}

void InvalidateAndPaint(HWND hwnd) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
}

SampleLocation FindEmptyCell(const sutty::render::TextSnapshot& snapshot) {
    SampleLocation location;
    for (unsigned row = 0; row < snapshot.rows.size(); ++row) {
        const sutty::render::TextRow& text_row = snapshot.rows[row];
        for (unsigned column = 0; column < text_row.cells.size(); ++column) {
            const sutty::render::TextCell& cell = text_row.cells[column];
            if (cell.cluster.empty() && cell.width_cells == 1) {
                location.found = true;
                location.row = row;
                location.ascii_column = column;
                return location;
            }
        }
    }
    return location;
}

int PaintGdiSampleForeground(
    sutty::AppWindow& window,
    const SampleLocation& location) {
    if (!location.found || !window.grid_valid()) {
        return -1;
    }

    RECT client{};
    if (GetClientRect(window.hwnd(), &client) == FALSE) {
        return -1;
    }
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    if (width <= 0 || height <= 0) {
        return -1;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap == nullptr || bits == nullptr) {
        if (bitmap != nullptr) {
            DeleteObject(bitmap);
        }
        return -1;
    }

    HDC window_dc = GetDC(window.hwnd());
    HDC memory_dc = window_dc != nullptr ? CreateCompatibleDC(window_dc) : nullptr;
    bool painted = false;
    if (memory_dc != nullptr) {
        HGDIOBJ previous = SelectObject(memory_dc, bitmap);
        if (previous != nullptr) {
            window.paint_gdi_for_testing(memory_dc);
            painted = true;
            SelectObject(memory_dc, previous);
        }
        DeleteDC(memory_dc);
    }
    if (window_dc != nullptr) {
        ReleaseDC(window.hwnd(), window_dc);
    }

    int foreground = -1;
    if (painted) {
        const Scan scan = ScanPixels(
            static_cast<const std::uint32_t*>(bits),
            width,
            height,
            RowArea(window, location.row));
        foreground = ForegroundPixels(scan);
    }

    DeleteObject(bitmap);
    return foreground;
}

bool GdiPixelAt(sutty::AppWindow& window, int x, int y, COLORREF* color) {
    if (color == nullptr || !window.grid_valid()) {
        return false;
    }

    RECT client{};
    if (GetClientRect(window.hwnd(), &client) == FALSE) {
        return false;
    }
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    if (width <= 0 || height <= 0 || x < 0 || y < 0 || x >= width || y >= height) {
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
    HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap == nullptr || bits == nullptr) {
        if (bitmap != nullptr) {
            DeleteObject(bitmap);
        }
        return false;
    }

    HDC window_dc = GetDC(window.hwnd());
    HDC memory_dc = window_dc != nullptr ? CreateCompatibleDC(window_dc) : nullptr;
    bool painted = false;
    if (memory_dc != nullptr) {
        HGDIOBJ previous = SelectObject(memory_dc, bitmap);
        if (previous != nullptr) {
            window.paint_gdi_for_testing(memory_dc);
            *color = GetPixel(memory_dc, x, y);
            painted = true;
            SelectObject(memory_dc, previous);
        }
        DeleteDC(memory_dc);
    }
    if (window_dc != nullptr) {
        ReleaseDC(window.hwnd(), window_dc);
    }
    DeleteObject(bitmap);
    return painted;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96});
    if (!window.Create(SW_HIDE)) {
        std::printf("window_text_visibility create=failed exit=1\n");
        return 1;
    }

    const HWND hwnd = window.hwnd();
    RECT window_rect{0, 0, 960, 640};
    AdjustWindowRectEx(&window_rect, WS_OVERLAPPEDWINDOW, TRUE, 0);
    SetWindowPos(
        hwnd,
        nullptr,
        100,
        100,
        window_rect.right - window_rect.left,
        window_rect.bottom - window_rect.top,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    const bool fixture_ok = sutty::test::InjectTextFixture(window);
    InvalidateAndPaint(hwnd);

    const SampleLocation location =
        FindMixedSampleRow(window.text_snapshot_for_testing());
    Capture visible{};
    const bool captured_visible = CaptureClient(hwnd, visible);
    const Scan row_scan = captured_visible
                              ? ScanPixels(
                                    visible.pixels,
                                    visible.width,
                                    visible.height,
                                    RowArea(window, location.row))
                              : Scan{};
    const Scan ascii_scan = captured_visible
                                ? ScanPixels(
                                      visible.pixels,
                                      visible.width,
                                      visible.height,
                                      CellArea(window, location.row, location.ascii_column, 1))
                                : Scan{};
    const Scan cjk_scan = captured_visible
                              ? ScanPixels(
                                    visible.pixels,
                                    visible.width,
                                    visible.height,
                                    CellArea(window, location.row, location.cjk_column, 2))
                              : Scan{};
    const int row_foreground = ForegroundPixels(row_scan);
    ReleaseCapture(visible);

    window.set_cursor_visible_for_testing(false);
    InvalidateAndPaint(hwnd);
    Capture hidden_cursor{};
    const bool captured_hidden = CaptureClient(hwnd, hidden_cursor);
    const Scan hidden_scan = captured_hidden
                                 ? ScanPixels(
                                       hidden_cursor.pixels,
                                       hidden_cursor.width,
                                       hidden_cursor.height,
                                       RowArea(window, location.row))
                                 : Scan{};
    const int hidden_foreground = ForegroundPixels(hidden_scan);
    ReleaseCapture(hidden_cursor);

    sutty::AppWindow gdi_window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    bool gdi_body_ok = false;
    bool gdi_hidden_body_ok = false;
    bool gdi_selection_ok = false;
    bool gdi_scrollbar_ok = false;
    int gdi_body_foreground = -1;
    unsigned gdi_empty_row = 0;
    unsigned gdi_empty_column = 0;
    COLORREF gdi_selection_pixel = CLR_INVALID;
    int gdi_selection_span_count = 0;
    int gdi_selection_rect[4] = {0, 0, 0, 0};
    int gdi_scrollbar_visible = 0;
    COLORREF gdi_scrollbar_pixel = CLR_INVALID;
    int gdi_scrollbar_thumb[4] = {0, 0, 0, 0};
    if (gdi_window.Create(SW_HIDE)) {
        sutty::test::InjectTextFixture(gdi_window);
        const SampleLocation gdi_location =
            FindMixedSampleRow(gdi_window.text_snapshot_for_testing());
        gdi_body_foreground =
            PaintGdiSampleForeground(gdi_window, gdi_location);
        gdi_body_ok = gdi_body_foreground >= kMinimumRowPixels;

        gdi_window.set_cursor_visible_for_testing(false);
        gdi_hidden_body_ok =
            PaintGdiSampleForeground(gdi_window, gdi_location) >= kMinimumRowPixels;

        const SampleLocation gdi_empty =
            FindEmptyCell(gdi_window.text_snapshot_for_testing());
        gdi_empty_row = gdi_empty.row;
        gdi_empty_column = gdi_empty.ascii_column;
        if (gdi_empty.found && gdi_empty.row < gdi_window.grid_rows() &&
            gdi_empty.ascii_column < gdi_window.grid_columns()) {
            gdi_window.set_selection_spans_for_testing(
                {sutty::SelectionSpan{gdi_empty.row, gdi_empty.ascii_column, 1}});
            gdi_selection_span_count =
                static_cast<int>(gdi_window.selection_spans_for_testing().size());
            const RECT cell =
                CellArea(gdi_window, gdi_empty.row, gdi_empty.ascii_column, 1);
            gdi_selection_rect[0] = cell.left;
            gdi_selection_rect[1] = cell.top;
            gdi_selection_rect[2] = cell.right;
            gdi_selection_rect[3] = cell.bottom;
            gdi_selection_ok =
                GdiPixelAt(
                    gdi_window,
                    (cell.left + cell.right) / 2,
                    (cell.top + cell.bottom) / 2,
                    &gdi_selection_pixel) &&
                gdi_selection_pixel == RGB(47, 86, 141);
        }

        gdi_window.set_selection_spans_for_testing({});
        gdi_window.set_scroll_state_for_testing(40, 0);
        const sutty::app::ScrollbarGeometry gdi_scrollbar =
            gdi_window.scrollbar_geometry_for_testing();
        gdi_scrollbar_visible = gdi_scrollbar.visible ? 1 : 0;
        gdi_scrollbar_thumb[0] = gdi_scrollbar.thumb.left;
        gdi_scrollbar_thumb[1] = gdi_scrollbar.thumb.top;
        gdi_scrollbar_thumb[2] = gdi_scrollbar.thumb.right;
        gdi_scrollbar_thumb[3] = gdi_scrollbar.thumb.bottom;
        if (gdi_scrollbar.visible && !gdi_scrollbar.thumb.Empty()) {
            gdi_scrollbar_ok =
                GdiPixelAt(
                    gdi_window,
                    (gdi_scrollbar.thumb.left + gdi_scrollbar.thumb.right) / 2,
                    (gdi_scrollbar.thumb.top + gdi_scrollbar.thumb.bottom) / 2,
                    &gdi_scrollbar_pixel) &&
                gdi_scrollbar_pixel == RGB(96, 108, 124);
        }
    }

    const bool d2d_ready = window.d2d_ready();
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool sample_ok = fixture_ok && location.found;
    const bool visible_ok =
        row_foreground >= kMinimumRowPixels &&
        ascii_scan.bright >= kMinimumAsciiPixels &&
        cjk_scan.bright >= kMinimumCjkPixels;
    const bool hidden_cursor_ok = hidden_foreground >= kMinimumRowPixels;
    const bool pass = d2d_ready && sample_ok && captured_visible &&
                      visible_ok && captured_hidden && hidden_cursor_ok &&
                      gdi_body_ok && gdi_hidden_body_ok && gdi_selection_ok &&
                      gdi_scrollbar_ok && closed;

    std::printf(
        "window_text_visibility d2d=%d sample=%d row=%u ascii=%d cjk=%d "
        "row_fg=%d hidden_fg=%d gdi_body_fg=%d gdi_body=%d gdi_hidden=%d "
        "gdi_empty=%u,%u gdi_sel_pixel=0x%06lX gdi_selection=%d "
        "gdi_sel_spans=%d gdi_sel_rect=%d,%d,%d,%d "
        "gdi_scroll_visible=%d gdi_scroll_pixel=0x%06lX "
        "gdi_scroll_thumb=%d,%d,%d,%d gdi_scrollbar=%d "
        "close=%d exit=%d\n",
        d2d_ready ? 1 : 0,
        sample_ok ? 1 : 0,
        location.row,
        ascii_scan.bright,
        cjk_scan.bright,
        row_foreground,
        hidden_foreground,
        gdi_body_foreground,
        gdi_body_ok ? 1 : 0,
        gdi_hidden_body_ok ? 1 : 0,
        gdi_empty_row,
        gdi_empty_column,
        static_cast<unsigned long>(gdi_selection_pixel),
        gdi_selection_ok ? 1 : 0,
        gdi_selection_span_count,
        gdi_selection_rect[0],
        gdi_selection_rect[1],
        gdi_selection_rect[2],
        gdi_selection_rect[3],
        gdi_scrollbar_visible,
        static_cast<unsigned long>(gdi_scrollbar_pixel),
        gdi_scrollbar_thumb[0],
        gdi_scrollbar_thumb[1],
        gdi_scrollbar_thumb[2],
        gdi_scrollbar_thumb[3],
        gdi_scrollbar_ok ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
