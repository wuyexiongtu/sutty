#include "app_window.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

namespace {

constexpr int kMinimumSelectionPixels = 10;
constexpr int kMinimumWideSelectionPixels = 4;
constexpr int kMinimumTextPixels = 4;
constexpr int kMinimumCursorFillPixels = 10;
constexpr int kMinimumScrollbarTrackPixels = 40;
constexpr int kMinimumScrollbarThumbPixels = 200;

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
    int selection = 0;
    int opaque_selection = 0;
    int core = 0;
    int cursor_fill = 0;
    int cursor_dark = 0;
    int scrollbar_track = 0;
    int scrollbar_thumb = 0;
    bool valid = false;
};

RECT Inset(const RECT& rect, int x, int y) {
    return RECT{rect.left + x, rect.top + y, rect.right - x, rect.bottom - y};
}

Scan ScanPixels(const Capture& capture, const RECT& area) {
    Scan scan{};
    if (capture.pixels == nullptr || capture.width <= 0 || capture.height <= 0) {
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
    if (right > capture.width) {
        right = capture.width;
    }
    if (bottom > capture.height) {
        bottom = capture.height;
    }
    if (right <= left || bottom <= top) {
        return scan;
    }

    for (int y = top; y < bottom; ++y) {
        const std::uint32_t* row =
            capture.pixels + static_cast<std::size_t>(y) * capture.width;
        for (int x = left; x < right; ++x) {
            const std::uint32_t pixel = row[x];
            const int red = static_cast<int>((pixel >> 16) & 0xFF);
            const int green = static_cast<int>((pixel >> 8) & 0xFF);
            const int blue = static_cast<int>(pixel & 0xFF);
            ++scan.total;

            // Canvas is (16,18,22); a 62% selection fill lands near
            // (47,86,141). Keep the band broad enough for D2D/sRGB blending.
            if (blue >= 120 && blue <= 165 && blue - red >= 70 && red <= 60) {
                ++scan.selection;
            }
            if (std::abs(red - 66) <= 3 && std::abs(green - 128) <= 3 &&
                std::abs(blue - 214) <= 3) {
                ++scan.opaque_selection;
            }

            // ClearType keeps the glyph core near-white but can fringe the
            // individual channels; the minimum channel still distinguishes a
            // glyph painted above the selection from a selected-over glyph.
            if (std::min({red, green, blue}) >= 220) {
                ++scan.core;
            }

            if (std::abs(red - 70) <= 3 && std::abs(green - 140) <= 3 &&
                std::abs(blue - 210) <= 3) {
                ++scan.cursor_fill;
            }
            // Cursor text is dark on the blue block.
            if (red + green + blue < 220) {
                ++scan.cursor_dark;
            }
            // opaque overlay colours. D2D FillRectangle preserves
            // the numeric channel values for these software-target frames.
            if (std::abs(red - 28) <= 3 && std::abs(green - 31) <= 3 &&
                std::abs(blue - 36) <= 3) {
                ++scan.scrollbar_track;
            }
            if (std::abs(red - 96) <= 3 && std::abs(green - 108) <= 3 &&
                std::abs(blue - 124) <= 3) {
                ++scan.scrollbar_thumb;
            }
        }
    }
    scan.valid = true;
    return scan;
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

void PutCluster(
    sutty::render::TextSnapshot& snapshot,
    unsigned row,
    unsigned column,
    std::wstring cluster,
    unsigned width_cells,
    const D2D1_COLOR_F& color) {
    if (row >= snapshot.rows.size() || column >= snapshot.rows[row].cells.size()) {
        return;
    }
    sutty::render::TextCell& cell = snapshot.rows[row].cells[column];
    cell.cluster = std::move(cluster);
    cell.width_cells = width_cells;
    cell.color = color;
    if (width_cells == 2 && column + 1 < snapshot.rows[row].cells.size()) {
        snapshot.rows[row].cells[column + 1] = sutty::render::TextCell{};
        snapshot.rows[row].cells[column + 1].width_cells = 0;
    }
}

void InvalidateAndPaint(HWND hwnd) {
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
        std::printf("window_selection_visibility create=failed exit=1\n");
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
    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    InvalidateAndPaint(hwnd);

    const D2D1_COLOR_F text_color = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
    constexpr unsigned kEmptyRow = 1;
    constexpr unsigned kEmptyColumn = 2;
    constexpr unsigned kControlColumn = 5;
    constexpr unsigned kWideRow = 2;
    constexpr unsigned kWideColumn = 4;
    constexpr unsigned kTextRow = 3;
    constexpr unsigned kTextColumn = 2;
    constexpr unsigned kCursorRow = 4;
    constexpr unsigned kCursorColumn = 2;

    sutty::render::TextSnapshot snapshot;
    snapshot.rows.resize(window.grid_rows());
    for (sutty::render::TextRow& row : snapshot.rows) {
        row.cells.resize(window.grid_columns());
    }
    PutCluster(snapshot, kTextRow, kTextColumn, L"M", 1, text_color);
    PutCluster(snapshot, kWideRow, kWideColumn, L"中", 2, text_color);
    PutCluster(snapshot, kCursorRow, kCursorColumn, L"M", 1, text_color);
    window.set_text_snapshot_for_testing(std::move(snapshot));
    window.set_cursor_visible_for_testing(false);

    InvalidateAndPaint(hwnd);
    Capture plain{};
    const bool plain_captured = CaptureClient(hwnd, plain);
    const Scan plain_text =
        plain_captured
            ? ScanPixels(plain, Inset(CellArea(window, kTextRow, kTextColumn, 1), 1, 1))
            : Scan{};
    ReleaseCapture(plain);

    const std::vector<sutty::SelectionSpan> spans{
        {kEmptyRow, kEmptyColumn, 3},
        {kWideRow, kWideColumn, 2},
        {kTextRow, 1, 4},
        {kCursorRow, 1, 4},
    };
    window.set_selection_spans_for_testing(spans);
    InvalidateAndPaint(hwnd);
    Capture selected{};
    const bool selected_captured = CaptureClient(hwnd, selected);
    const Scan empty_selected =
        selected_captured
            ? ScanPixels(selected, Inset(CellArea(window, kEmptyRow, kEmptyColumn, 1), 2, 2))
            : Scan{};
    const Scan empty_control =
        selected_captured
            ? ScanPixels(selected, Inset(CellArea(window, kEmptyRow, kControlColumn, 1), 2, 2))
            : Scan{};
    const Scan selected_text =
        selected_captured
            ? ScanPixels(selected, Inset(CellArea(window, kTextRow, kTextColumn, 1), 1, 1))
            : Scan{};
    const Scan wide_left =
        selected_captured
            ? ScanPixels(selected, Inset(CellArea(window, kWideRow, kWideColumn, 1), 1, 1))
            : Scan{};
    const Scan wide_right =
        selected_captured
            ? ScanPixels(selected, Inset(CellArea(window, kWideRow, kWideColumn + 1, 1), 1, 1))
            : Scan{};
    ReleaseCapture(selected);

    window.set_cursor_visible_for_testing(true);
    const bool cursor_set = window.SetCursorCell(kCursorRow, kCursorColumn);
    InvalidateAndPaint(hwnd);
    Capture cursor{};
    const bool cursor_captured = CaptureClient(hwnd, cursor);
    const Scan cursor_scan =
        cursor_captured
            ? ScanPixels(cursor, Inset(CellArea(window, kCursorRow, kCursorColumn, 1), 2, 2))
            : Scan{};
    ReleaseCapture(cursor);

    // the D2D layer paints an opaque track/thumb over the grid's
    // right edge. The same geometry exists in the GDI gesture test; this capture
    // proves the D2D path actually reaches the screen and disappears at max=0.
    window.set_scroll_state_for_testing(40, 0);
    InvalidateAndPaint(hwnd);
    Capture scrollbar{};
    const bool scrollbar_captured = CaptureClient(hwnd, scrollbar);
    const sutty::app::ScrollbarGeometry bar =
        window.scrollbar_geometry_for_testing();
    const RECT track_probe{
        bar.track.left + 2,
        bar.track.top + 4,
        bar.track.right - 2,
        bar.track.top + 28};
    const RECT thumb_probe{
        bar.thumb.left + 2,
        bar.thumb.top + 4,
        bar.thumb.right - 2,
        bar.thumb.bottom - 4};
    const Scan scrollbar_track_scan =
        scrollbar_captured ? ScanPixels(scrollbar, track_probe) : Scan{};
    const Scan scrollbar_thumb_scan =
        scrollbar_captured ? ScanPixels(scrollbar, thumb_probe) : Scan{};
    ReleaseCapture(scrollbar);

    window.set_scroll_state_for_testing(0, 0);
    InvalidateAndPaint(hwnd);
    Capture scrollbar_hidden{};
    const bool scrollbar_hidden_captured = CaptureClient(hwnd, scrollbar_hidden);
    const Scan hidden_scan =
        scrollbar_hidden_captured
            ? ScanPixels(scrollbar_hidden, track_probe)
            : Scan{};
    ReleaseCapture(scrollbar_hidden);

    const bool d2d_ready = window.d2d_ready();
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool selection_ok =
        empty_selected.selection >= kMinimumSelectionPixels &&
        empty_selected.opaque_selection == 0;
    const bool control_ok = empty_control.selection == 0;
    const bool text_ok =
        plain_text.core >= kMinimumTextPixels &&
        selected_text.core >= kMinimumTextPixels;
    const bool wide_ok =
        wide_left.selection >= kMinimumWideSelectionPixels &&
        wide_right.selection >= kMinimumWideSelectionPixels;
    const bool cursor_ok =
        cursor_scan.cursor_fill >= kMinimumCursorFillPixels &&
        cursor_scan.cursor_dark >= kMinimumTextPixels;
    const bool scrollbar_ok =
        bar.visible &&
        scrollbar_track_scan.scrollbar_track >= kMinimumScrollbarTrackPixels &&
        scrollbar_thumb_scan.scrollbar_thumb >= kMinimumScrollbarThumbPixels;
    const bool scrollbar_hidden_ok =
        hidden_scan.scrollbar_track == 0 && hidden_scan.scrollbar_thumb == 0;
    const bool pass = d2d_ready && plain_captured && selected_captured &&
                      cursor_captured && scrollbar_captured &&
                      scrollbar_hidden_captured && cursor_set && selection_ok &&
                      control_ok && text_ok && wide_ok && cursor_ok &&
                      scrollbar_ok && scrollbar_hidden_ok && closed;

    std::printf(
        "window_selection_visibility d2d=%d capture=%d empty=%d control=%d "
        "opaque=%d plain_core=%d text_core=%d wide_left=%d wide_right=%d "
        "cursor_fill=%d cursor_dark=%d scrollbar_track=%d scrollbar_thumb=%d "
        "scrollbar_hidden=%d close=%d exit=%d\n",
        d2d_ready ? 1 : 0,
        plain_captured && selected_captured && cursor_captured &&
                scrollbar_captured && scrollbar_hidden_captured
            ? 1
            : 0,
        empty_selected.selection,
        empty_control.selection,
        empty_selected.opaque_selection,
        plain_text.core,
        selected_text.core,
        wide_left.selection,
        wide_right.selection,
        cursor_scan.cursor_fill,
        cursor_scan.cursor_dark,
        scrollbar_track_scan.scrollbar_track,
        scrollbar_thumb_scan.scrollbar_thumb,
        scrollbar_hidden_ok ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
