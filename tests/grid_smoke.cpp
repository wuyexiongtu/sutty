#include "app_window.h"

#include <algorithm>
#include <cstdio>

namespace {

void InvalidateAndPaint(HWND hwnd) {
    // A D2D target can return kRetry on its first Win7 frame. The window
    // invalidates the full grid when that happens, so drive one follow-up
    // paint to verify that the retry is actually drained.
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
        std::printf("grid_smoke create=failed exit=1\n");
        return 1;
    }

    const HWND hwnd = window.hwnd();
    SetWindowPos(
        hwnd,
        nullptr,
        100,
        100,
        0,
        0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    InvalidateAndPaint(hwnd);

    const sutty::render::GridLayout expected_layout =
        sutty::render::ComputeGridLayout(
            window.layout().canvas,
            window.grid_cell_width(),
            window.grid_cell_height());
    const bool initial_ok =
        window.grid_valid() &&
        window.text_chain_ready() &&
        expected_layout.valid &&
        window.grid_columns() == expected_layout.columns &&
        window.grid_rows() == expected_layout.rows &&
        window.cursor_row() == 0 &&
        window.cursor_column() == 0 &&
        window.cursor_visible() &&
        window.grid_damage_valid() &&
        window.d2d_ready();
    const bool initial_damage_cleared = window.grid_dirty_row_count() == 0;
    const unsigned initial_cursor_row = window.cursor_row();
    const unsigned initial_cursor_column = window.cursor_column();
    const bool d2d_ready = window.d2d_ready();

    const bool moved_ok = window.SetCursorCell(5, 10);
    const bool cursor_ok =
        window.cursor_row() == 5 && window.cursor_column() == 10;
    const bool old_row_dirty = window.grid_row_dirty(0);
    const bool new_row_dirty = window.grid_row_dirty(5);
    const bool other_rows_clean = !window.grid_row_dirty(1) && !window.grid_row_dirty(6);
    const unsigned dirty_count = window.grid_dirty_row_count();
    const bool damage_count_ok = dirty_count == 2;
    const bool oob_ok =
        !window.SetCursorCell(window.grid_rows(), 0) &&
        !window.SetCursorCell(0, window.grid_columns()) &&
        window.cursor_row() == 5 && window.cursor_column() == 10;

    const RECT old_row_rect = expected_layout.RowRect(0);
    const RECT new_row_rect = expected_layout.RowRect(5);
    const RECT untouched_row_rect = expected_layout.RowRect(1);
    HRGN update_region = CreateRectRgn(0, 0, 0, 0);
    const int update_type =
        update_region != nullptr ? GetUpdateRgn(hwnd, update_region, FALSE) : ERROR;
    const bool update_region_ok =
        update_type != ERROR &&
        PtInRegion(update_region, old_row_rect.left + 1, old_row_rect.top + 1) != FALSE &&
        PtInRegion(update_region, new_row_rect.left + 1, new_row_rect.top + 1) != FALSE &&
        PtInRegion(
            update_region, untouched_row_rect.left + 1, untouched_row_rect.top + 1) == FALSE;
    const RECT tab_strip = window.layout().tab_strip;
    const RECT status_bar = window.layout().status_bar;
    const bool tab_strip_update_ok =
        update_type != ERROR &&
        PtInRegion(update_region, tab_strip.left + 1, tab_strip.top + 1) != FALSE;
    const bool status_bar_update_ok =
        update_type != ERROR &&
        PtInRegion(update_region, status_bar.left + 1, status_bar.bottom - 2) != FALSE;
    const bool shell_text_update_ok = tab_strip_update_ok && status_bar_update_ok;
    if (update_region != nullptr) {
        DeleteObject(update_region);
    }

    InvalidateAndPaint(hwnd);
    const bool post_paint_clean =
        window.grid_dirty_row_count() == 0 &&
        window.cursor_row() == 5 &&
        window.cursor_column() == 10;

    bool fallback_ok = false;
    bool fallback_damage_invalid = false;
    bool fallback_canvas_update = false;
    bool fallback_tab_update = false;
    bool fallback_status_update = false;
#if defined(SUTTY_GRID_DAMAGE_TEST_HOOKS)
    sutty::render::FailNextGridDamageResetForTesting(true);

    RECT outer_rect{};
    if (GetWindowRect(hwnd, &outer_rect) != FALSE) {
        const int outer_width = outer_rect.right - outer_rect.left + 1;
        const int outer_height = outer_rect.bottom - outer_rect.top;
        SetWindowPos(
            hwnd,
            nullptr,
            0,
            0,
            outer_width,
            outer_height,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        InvalidateAndPaint(hwnd);
    }

    fallback_damage_invalid = !window.grid_damage_valid();
    const bool fallback_moved = window.SetCursorCell(4, 9);
    HRGN fallback_region = CreateRectRgn(0, 0, 0, 0);
    const int fallback_type =
        fallback_region != nullptr ? GetUpdateRgn(hwnd, fallback_region, FALSE) : ERROR;
    const RECT fallback_canvas = window.layout().canvas;
    const RECT fallback_tab = window.layout().tab_strip;
    const RECT fallback_status = window.layout().status_bar;
    fallback_canvas_update =
        fallback_type != ERROR &&
        PtInRegion(fallback_region, fallback_canvas.left + 2, fallback_canvas.top + 2) != FALSE;
    fallback_tab_update =
        fallback_type != ERROR &&
        PtInRegion(fallback_region, fallback_tab.left + 1, fallback_tab.top + 1) != FALSE;
    fallback_status_update =
        fallback_type != ERROR &&
        PtInRegion(fallback_region, fallback_status.left + 1, fallback_status.bottom - 2) != FALSE;
    if (fallback_region != nullptr) {
        DeleteObject(fallback_region);
    }
    fallback_ok =
        fallback_damage_invalid && fallback_moved && fallback_canvas_update &&
        fallback_tab_update && fallback_status_update;
#endif

    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool pass =
        initial_ok && initial_damage_cleared && moved_ok && cursor_ok &&
        old_row_dirty && new_row_dirty && other_rows_clean && damage_count_ok &&
        update_region_ok && shell_text_update_ok && oob_ok && post_paint_clean &&
        fallback_ok && closed;

    std::printf(
        "grid_smoke grid=%ux%u cursor=%u,%u d2d=%d close=%d exit=%d\n",
        window.grid_columns(),
        window.grid_rows(),
        initial_cursor_row,
        initial_cursor_column,
        d2d_ready ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);
    std::printf(
        "grid_cursor cursor=5,10 old_row_dirty=%d new_row_dirty=%d dirty_count=%u "
        "update_region=%d post_paint_clean=%d close=%d exit=%d\n",
        old_row_dirty ? 1 : 0,
        new_row_dirty ? 1 : 0,
        dirty_count,
        update_region_ok ? 1 : 0,
        post_paint_clean ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);
    std::printf(
        "grid_strips tab_strip=%d status_bar=%d exit=%d\n",
        tab_strip_update_ok ? 1 : 0,
        status_bar_update_ok ? 1 : 0,
        shell_text_update_ok ? 0 : 1);
    std::printf(
        "grid_fallback damage_invalid=%d canvas=%d tab_strip=%d status_bar=%d "
        "valid=%d exit=%d\n",
        fallback_damage_invalid ? 1 : 0,
        fallback_canvas_update ? 1 : 0,
        fallback_tab_update ? 1 : 0,
        fallback_status_update ? 1 : 0,
        fallback_ok ? 1 : 0,
        fallback_ok ? 0 : 1);

    bool gdi_created = false;
    bool gdi_grid_ok = false;
    bool gdi_pixel_ok = false;
    bool gdi_underline_ok = false;
    bool gdi_bar_ok = false;
    bool gdi_closed = false;
    unsigned gdi_columns = 0;
    unsigned gdi_rows = 0;
    long gdi_client_width = 0;
    long gdi_client_height = 0;
    long gdi_canvas_width = 0;
    long gdi_canvas_height = 0;
    {
        sutty::AppWindow gdi_window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
        gdi_created = gdi_window.Create(SW_HIDE) && gdi_window.hwnd() != nullptr;
        if (gdi_created) {
            const HWND gdi_hwnd = gdi_window.hwnd();
            RECT gdi_rect{0, 0, 960, 640};
            AdjustWindowRectEx(&gdi_rect, WS_OVERLAPPEDWINDOW, TRUE, 0);
            SetWindowPos(
                gdi_hwnd,
                nullptr,
                100,
                100,
                gdi_rect.right - gdi_rect.left,
                gdi_rect.bottom - gdi_rect.top,
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            ShowWindow(gdi_hwnd, SW_SHOWNOACTIVATE);
            InvalidateAndPaint(gdi_hwnd);
            const bool moved = gdi_window.SetCursorCell(5, 10);
            InvalidateAndPaint(gdi_hwnd);

            RECT gdi_client{};
            GetClientRect(gdi_hwnd, &gdi_client);
            gdi_client_width = gdi_client.right - gdi_client.left;
            gdi_client_height = gdi_client.bottom - gdi_client.top;
            gdi_canvas_width = gdi_window.layout().canvas.right - gdi_window.layout().canvas.left;
            gdi_canvas_height = gdi_window.layout().canvas.bottom - gdi_window.layout().canvas.top;
            gdi_columns = gdi_window.grid_columns();
            gdi_rows = gdi_window.grid_rows();
            const sutty::render::GridLayout gdi_layout =
                sutty::render::ComputeGridLayout(
                    gdi_window.layout().canvas,
                    gdi_window.grid_cell_width(),
                    gdi_window.grid_cell_height());
            gdi_grid_ok =
                gdi_window.grid_valid() && gdi_window.grid_damage_valid() &&
                gdi_layout.valid &&
                gdi_columns == gdi_layout.columns &&
                gdi_rows == gdi_layout.rows &&
                moved && !gdi_window.d2d_ready();

            const RECT cell = gdi_layout.CellRect(5, 10);
            HDC dc = GetDC(gdi_hwnd);
            if (dc != nullptr && cell.right > cell.left && cell.bottom > cell.top) {
                const COLORREF fill = RGB(70, 140, 210);
                const int center_x = cell.left + (cell.right - cell.left) / 2;
                const int center_y = cell.top + (cell.bottom - cell.top) / 2;
                const COLORREF pixel = GetPixel(dc, center_x, center_y);
                gdi_pixel_ok = pixel == fill;

                // F-12: the GDI fallback must render the same shape contract
                // as D2D, not silently fall back to a full block.
                gdi_window.set_cursor_style_for_testing(false, 2);
                InvalidateAndPaint(gdi_hwnd);
                const COLORREF underline_center = GetPixel(dc, center_x, center_y);
                const COLORREF underline_bottom = GetPixel(dc, center_x, cell.bottom - 1);
                gdi_underline_ok = underline_center != fill && underline_bottom == fill;

                gdi_window.set_cursor_style_for_testing(false, 3);
                InvalidateAndPaint(gdi_hwnd);
                const int thickness =
                    std::max(2, static_cast<int>(cell.right - cell.left) / 8);
                const int bar_probe_x = cell.left + thickness - 1;
                const COLORREF bar_left = GetPixel(dc, bar_probe_x, center_y);
                const COLORREF bar_right = GetPixel(dc, cell.right - 1, center_y);
                const COLORREF bar_center = GetPixel(dc, center_x, center_y);
                gdi_bar_ok = bar_left == fill && bar_right != fill &&
                              bar_center != fill;
                gdi_window.set_cursor_style_for_testing(false, 1);
                ReleaseDC(gdi_hwnd, dc);
            }
            SendMessageW(gdi_hwnd, WM_CLOSE, 0, 0);
            gdi_closed = IsWindow(gdi_hwnd) == FALSE;
        }
    }
    const bool gdi_shape_ok = gdi_underline_ok && gdi_bar_ok;
    const bool gdi_pass =
        gdi_created && gdi_grid_ok && gdi_pixel_ok && gdi_shape_ok && gdi_closed;

    std::printf(
        "gdi_cursor d2d=0 grid=%ux%u client=%ldx%ld canvas=%ldx%ld grid_ok=%d pixel=%d "
        "underline=%d bar=%d close=%d exit=%d\n",
        gdi_columns,
        gdi_rows,
        gdi_client_width,
        gdi_client_height,
        gdi_canvas_width,
        gdi_canvas_height,
        gdi_grid_ok ? 1 : 0,
        gdi_pixel_ok ? 1 : 0,
        gdi_underline_ok ? 1 : 0,
        gdi_bar_ok ? 1 : 0,
        gdi_closed ? 1 : 0,
        gdi_pass ? 0 : 1);

    return (pass && gdi_pass) ? 0 : 1;
}
