#include "app_window.h"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace {

constexpr int kCursorFillRed = 70;
constexpr int kCursorFillGreen = 140;
constexpr int kCursorFillBlue = 210;
constexpr int kMinimumTextPixels = 4;
constexpr int kMinimumFillPixels = 10;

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
    int fill = 0;
    int dark = 0;
    int bright = 0;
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
            if (std::abs(red - kCursorFillRed) <= 3 &&
                std::abs(green - kCursorFillGreen) <= 3 &&
                std::abs(blue - kCursorFillBlue) <= 3) {
                ++scan.fill;
            }
            // Cursor text is dark on the blue block; canvas background is also
            // dark, so callers only treat this as meaningful with fill > 0.
            if (red + green + blue < 220) {
                ++scan.dark;
            }
            if (red > 150 && green > 160 && blue > 170) {
                ++scan.bright;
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

bool ApplyCursorStyle(
    sutty::AppWindow& window,
    unsigned row,
    unsigned column,
    bool blink,
    std::uint8_t shape) {
    sutty::terminal::ScreenSnapshot snapshot;
    snapshot.rows = window.grid_rows();
    snapshot.cols = window.grid_columns();
    snapshot.cursor.row = row;
    snapshot.cursor.column = column;
    snapshot.cursor.visible = true;
    snapshot.cursor.blink = blink;
    snapshot.cursor.shape = shape;
    snapshot.lines.resize(snapshot.rows);
    for (sutty::terminal::SnapshotRow& line : snapshot.lines) {
        line.cells.resize(snapshot.cols);
    }
    sutty::terminal::TerminalError error;
    return window.SetScreenSnapshot(snapshot, &error);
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
        std::printf("window_cursor_text_visibility create=failed exit=1\n");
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
    InvalidateAndPaint(hwnd);

    const D2D1_COLOR_F text_color = D2D1::ColorF(226.0f / 255.0f,
                                                  231.0f / 255.0f,
                                                  238.0f / 255.0f,
                                                  1.0f);
    constexpr unsigned kRow = 1;
    constexpr unsigned kColumn = 2;
    constexpr unsigned kWideRow = 2;
    constexpr unsigned kWideColumn = 4;

    sutty::render::TextSnapshot snapshot;
    snapshot.rows.resize(window.grid_rows());
    for (sutty::render::TextRow& row : snapshot.rows) {
        row.cells.resize(window.grid_columns());
    }
    PutCluster(snapshot, kRow, kColumn, L"M", 1, text_color);
    PutCluster(snapshot, kWideRow, kWideColumn, L"中", 2, text_color);
    window.set_text_snapshot_for_testing(std::move(snapshot));
    window.set_cursor_visible_for_testing(true);

    const bool cursor_set = window.SetCursorCell(kRow, kColumn);
    InvalidateAndPaint(hwnd);
    Capture visible{};
    const bool captured = CaptureClient(hwnd, visible);
    const Scan cursor_scan =
        captured ? ScanPixels(visible, Inset(CellArea(window, kRow, kColumn, 1), 2, 2))
                 : Scan{};
    ReleaseCapture(visible);

    window.set_cursor_visible_for_testing(false);
    InvalidateAndPaint(hwnd);
    Capture normal{};
    const bool captured_normal = CaptureClient(hwnd, normal);
    const Scan normal_scan =
        captured_normal
            ? ScanPixels(normal, Inset(CellArea(window, kRow, kColumn, 1), 2, 2))
            : Scan{};
    ReleaseCapture(normal);

    window.set_cursor_visible_for_testing(true);
    const bool wide_cursor_set = window.SetCursorCell(kWideRow, kWideColumn);
    InvalidateAndPaint(hwnd);
    Capture wide{};
    const bool captured_wide = CaptureClient(hwnd, wide);
    const Scan wide_scan =
        captured_wide
            ? ScanPixels(wide, Inset(CellArea(window, kWideRow, kWideColumn, 2), 2, 2))
            : Scan{};
    ReleaseCapture(wide);

    const bool underline_set = ApplyCursorStyle(window, kRow, kColumn, false, 2);
    InvalidateAndPaint(hwnd);
    Capture underline{};
    const bool captured_underline = CaptureClient(hwnd, underline);
    const RECT underline_cell = CellArea(window, kRow, kColumn, 1);
    const RECT underline_inner = Inset(underline_cell, 2, 2);
    const int underline_thickness =
        std::max(2, static_cast<int>(window.grid_cell_height()) / 8);
    const RECT underline_top{
        underline_inner.left, underline_cell.top,
        underline_inner.right, underline_cell.top + underline_thickness};
    const RECT underline_bottom{
        underline_inner.left, underline_cell.bottom - underline_thickness,
        underline_inner.right, underline_cell.bottom};
    const Scan underline_scan =
        captured_underline ? ScanPixels(underline, underline_cell) : Scan{};
    const Scan underline_top_scan =
        captured_underline ? ScanPixels(underline, underline_top) : Scan{};
    const Scan underline_bottom_scan =
        captured_underline ? ScanPixels(underline, underline_bottom) : Scan{};
    ReleaseCapture(underline);

    const bool bar_set = ApplyCursorStyle(window, kRow, kColumn, false, 3);
    InvalidateAndPaint(hwnd);
    Capture bar{};
    const bool captured_bar = CaptureClient(hwnd, bar);
    const RECT bar_cell = CellArea(window, kRow, kColumn, 1);
    const int bar_thickness =
        std::max(2, static_cast<int>(window.grid_cell_width()) / 8);
    const RECT bar_left{
        bar_cell.left, bar_cell.top,
        bar_cell.left + bar_thickness, bar_cell.bottom};
    const RECT bar_right{
        bar_cell.right - bar_thickness, bar_cell.top,
        bar_cell.right, bar_cell.bottom};
    const Scan bar_scan = captured_bar ? ScanPixels(bar, bar_cell) : Scan{};
    const Scan bar_left_scan = captured_bar ? ScanPixels(bar, bar_left) : Scan{};
    const Scan bar_right_scan = captured_bar ? ScanPixels(bar, bar_right) : Scan{};
    ReleaseCapture(bar);

    const bool block_set = ApplyCursorStyle(window, kRow, kColumn, false, 1);
    InvalidateAndPaint(hwnd);
    Capture block{};
    const bool captured_block = CaptureClient(hwnd, block);
    const Scan block_scan =
        captured_block
            ? ScanPixels(block, Inset(CellArea(window, kRow, kColumn, 1), 2, 2))
            : Scan{};
    ReleaseCapture(block);

    // F-12: the blink timer is focus-scoped. Drive both phases through the
    // test seam instead of sleeping, then prove the off phase removes the
    // cursor fill without removing the terminal text layer.
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);
    const bool blink_set = ApplyCursorStyle(window, kRow, kColumn, true, 1);
    const bool blink_timer_active = window.cursor_blink_timer_active_for_testing();
    InvalidateAndPaint(hwnd);
    Capture blink_on{};
    const bool captured_blink_on = CaptureClient(hwnd, blink_on);
    const Scan blink_on_scan =
        captured_blink_on
            ? ScanPixels(blink_on, Inset(CellArea(window, kRow, kColumn, 1), 2, 2))
            : Scan{};
    ReleaseCapture(blink_on);

    const bool blink_off_toggled = window.AdvanceCursorBlinkForTesting();
    const bool blink_off_phase = !window.cursor_blink_on_for_testing();
    InvalidateAndPaint(hwnd);
    Capture blink_off{};
    const bool captured_blink_off = CaptureClient(hwnd, blink_off);
    const Scan blink_off_scan =
        captured_blink_off
            ? ScanPixels(blink_off, Inset(CellArea(window, kRow, kColumn, 1), 2, 2))
            : Scan{};
    ReleaseCapture(blink_off);

    const bool blink_on_toggled = window.AdvanceCursorBlinkForTesting();
    const bool blink_on_phase = window.cursor_blink_on_for_testing();
    InvalidateAndPaint(hwnd);
    Capture blink_again{};
    const bool captured_blink_again = CaptureClient(hwnd, blink_again);
    const Scan blink_again_scan =
        captured_blink_again
            ? ScanPixels(blink_again, Inset(CellArea(window, kRow, kColumn, 1), 2, 2))
            : Scan{};
    ReleaseCapture(blink_again);

    // P3-04b-3: a steady cursor (blink=false, e.g. vim guicursor) must not arm
    // the blink timer and must keep its fill on every frame. The dead phase
    // above is driven by the test seam; this style can never reach it.
    const bool steady_set = ApplyCursorStyle(window, kRow, kColumn, false, 2);
    const bool steady_timer_active =
        window.cursor_blink_timer_active_for_testing();
    InvalidateAndPaint(hwnd);
    Capture steady{};
    const bool captured_steady = CaptureClient(hwnd, steady);
    const Scan steady_scan =
        captured_steady
            ? ScanPixels(steady, CellArea(window, kRow, kColumn, 1))
            : Scan{};
    ReleaseCapture(steady);

    const bool d2d_ready = window.d2d_ready();
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool cursor_text_ok =
        cursor_scan.fill >= kMinimumFillPixels &&
        cursor_scan.dark >= kMinimumTextPixels;
    const bool normal_text_ok = normal_scan.bright >= kMinimumTextPixels;
    const bool wide_text_ok =
        wide_scan.fill >= kMinimumFillPixels * 2 &&
        wide_scan.dark >= kMinimumTextPixels;
    const bool underline_ok =
        underline_set && captured_underline &&
        underline_scan.fill < cursor_scan.fill / 2 &&
        underline_top_scan.fill == 0 &&
        underline_bottom_scan.fill > 0;
    const bool bar_ok =
        bar_set && captured_bar && bar_scan.fill < cursor_scan.fill &&
        bar_left_scan.fill > 0 && bar_right_scan.fill == 0;
    const bool block_ok =
        block_set && captured_block &&
        block_scan.fill >= kMinimumFillPixels &&
        block_scan.fill > underline_scan.fill;
    const bool blink_ok =
        blink_set && blink_timer_active && captured_blink_on &&
        captured_blink_off && captured_blink_again && blink_off_toggled &&
        blink_on_toggled && blink_off_phase && blink_on_phase &&
        blink_on_scan.fill >= kMinimumFillPixels &&
        blink_off_scan.fill == 0 &&
        blink_again_scan.fill >= kMinimumFillPixels;
    const bool steady_ok =
        steady_set && !steady_timer_active && captured_steady &&
        steady_scan.fill > 0;
    const bool pass = d2d_ready && captured && captured_normal && captured_wide &&
                      captured_underline && captured_bar && captured_block &&
                      captured_blink_on && captured_blink_off &&
                      captured_blink_again && captured_steady && cursor_set &&
                      wide_cursor_set && underline_set && bar_set && block_set &&
                      blink_set && steady_set && normal_scan.fill == 0 &&
                      cursor_text_ok && normal_text_ok && wide_text_ok &&
                      underline_ok && bar_ok && block_ok && blink_ok &&
                      steady_ok && closed;

    std::printf(
        "window_cursor_text_visibility d2d=%d capture=%d cursor_fill=%d "
        "cursor_dark=%d normal_bright=%d wide_fill=%d wide_dark=%d "
        "normal_fill=%d "
        "underline_fill=%d underline_top=%d underline_bottom=%d "
        "bar_fill=%d bar_left=%d bar_right=%d block_fill=%d "
        "blink_timer=%d blink_on_fill=%d blink_off_fill=%d blink_again_fill=%d "
        "blink_phase=%d/%d steady_timer=%d steady_fill=%d "
        "close=%d exit=%d\n",
        d2d_ready ? 1 : 0,
        captured && captured_normal && captured_wide && captured_underline &&
                captured_bar && captured_block && captured_blink_on &&
                captured_blink_off && captured_blink_again && captured_steady
            ? 1
            : 0,
        cursor_scan.fill,
        cursor_scan.dark,
        normal_scan.bright,
        wide_scan.fill,
        wide_scan.dark,
        normal_scan.fill,
        underline_scan.fill,
        underline_top_scan.fill,
        underline_bottom_scan.fill,
        bar_scan.fill,
        bar_left_scan.fill,
        bar_right_scan.fill,
        block_scan.fill,
        blink_timer_active ? 1 : 0,
        blink_on_scan.fill,
        blink_off_scan.fill,
        blink_again_scan.fill,
        blink_off_phase ? 0 : 1,
        blink_on_phase ? 1 : 0,
        steady_timer_active ? 1 : 0,
        steady_scan.fill,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
