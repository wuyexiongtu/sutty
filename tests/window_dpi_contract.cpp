// P1-04d-3: the 80x24 capture matrix must be a real AppWindow, and the D2D
// target must actually accept ClearType at both the host 96 DPI and 168 DPI
// metrics. This is the testable half of the screenshot matrix; the PNG capture
// probe is evidence-only.
#include "app_window.h"

#include <windows.h>
#include <d2d1.h>

#include <algorithm>
#include <cstdio>

namespace {

WNDPROC g_previous_window_proc = nullptr;

LRESULT CALLBACK ContractWindowProc(
    HWND hwnd,
    UINT message,
    WPARAM wparam,
    LPARAM lparam) {
    if (message == WM_GETMINMAXINFO && g_previous_window_proc != nullptr) {
        const LRESULT result =
            CallWindowProcW(g_previous_window_proc, hwnd, message, wparam, lparam);
        auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
        info->ptMaxTrackSize.x = 4096;
        info->ptMaxTrackSize.y = 4096;
        return result;
    }
    return g_previous_window_proc != nullptr
               ? CallWindowProcW(
                     g_previous_window_proc, hwnd, message, wparam, lparam)
               : DefWindowProcW(hwnd, message, wparam, lparam);
}

void InvalidateAndPaint(HWND hwnd) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
}

bool ResizeToGrid(
    sutty::AppWindow& window,
    unsigned columns,
    unsigned rows,
    int* out_client_width,
    int* out_client_height) {
    const sutty::ShellLayout& layout = window.layout();
    const int tab_height = layout.canvas.top;
    const int status_height = layout.status_bar.bottom - layout.status_bar.top;
    const int client_width =
        static_cast<int>(columns) * static_cast<int>(window.grid_cell_width());
    const int client_height =
        static_cast<int>(rows) * static_cast<int>(window.grid_cell_height()) +
        tab_height + status_height;
    if (client_width <= 0 || client_height <= 0) {
        return false;
    }

    RECT outer{0, 0, client_width, client_height};
    if (AdjustWindowRectEx(&outer, WS_OVERLAPPEDWINDOW, TRUE, 0) == FALSE) {
        return false;
    }
    if (SetWindowPos(
            window.hwnd(),
            nullptr,
            50,
            50,
            outer.right - outer.left,
            outer.bottom - outer.top,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER) == FALSE) {
        return false;
    }
    UpdateWindow(window.hwnd());

    RECT client{};
    if (GetClientRect(window.hwnd(), &client) == FALSE) {
        return false;
    }
    if (out_client_width != nullptr) {
        *out_client_width = client.right - client.left;
    }
    if (out_client_height != nullptr) {
        *out_client_height = client.bottom - client.top;
    }
    return true;
}

bool RunDpiContract(int dpi) {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{dpi, dpi});
    if (!window.Create(SW_HIDE)) {
        std::printf("dpi=%d create=0\n", dpi);
        return false;
    }

    const HWND hwnd = window.hwnd();
    g_previous_window_proc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(
            hwnd,
            GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(&ContractWindowProc)));
    if (g_previous_window_proc == nullptr) {
        std::printf("dpi=%d subclass=0\n", dpi);
        return false;
    }

    int client_width = 0;
    int client_height = 0;
    const bool resized =
        ResizeToGrid(window, 80, 24, &client_width, &client_height);
    ShowWindow(hwnd, SW_SHOW);
    InvalidateAndPaint(hwnd);

    D2D1_TEXT_ANTIALIAS_MODE mode = D2D1_TEXT_ANTIALIAS_MODE_DEFAULT;
    if (window.d2d_ready()) {
        mode = window.renderer_for_testing().text_antialias_mode_for_testing();
    }
    const bool grid_ok =
        window.grid_valid() && window.grid_columns() == 80 &&
        window.grid_rows() == 24;
    // Pinned DIP ratio: 9x19 at 96 DPI scales to 11x24 at 120 and 15x33 at 168.
    // 96/168 are exact contract rows (tolerance 0); 120 allows one pixel because
    // the rasterizer rounds a 11.25 px advance down at 125% scaling.
    unsigned expected_cell_width = 9u;
    unsigned expected_cell_height = 19u;
    unsigned kCellTolerance = 0u;
    if (dpi == 120) {
        expected_cell_width = 11u;
        expected_cell_height = 24u;
        kCellTolerance = 1u;
    } else if (dpi != 96) {
        expected_cell_width = 15u;
        expected_cell_height = 33u;
    }
    // P4-01 b-1: 120 DPI is a real user setting on Win7 (125% scaling) and the
    // 96/168 rows alone do not prove the intermediate scale. Font rasterizer
    // hinting can move the metric by one pixel at non-integer scales, so the
    // 120 row pins the ratio with a single-pixel tolerance instead of an exact
    // magic number, while client/metrics consistency stays exact.
    const unsigned actual_cell_width = window.grid_cell_width();
    const unsigned actual_cell_height = window.grid_cell_height();
    const bool size_ok =
        (actual_cell_width > expected_cell_width
             ? actual_cell_width - expected_cell_width
             : expected_cell_width - actual_cell_width) <= kCellTolerance &&
        (actual_cell_height > expected_cell_height
             ? actual_cell_height - expected_cell_height
             : expected_cell_height - actual_cell_height) <= kCellTolerance;
    const int expected_client_width =
        80 * static_cast<int>(actual_cell_width);
    const int expected_client_height =
        24 * static_cast<int>(actual_cell_height) +
        window.layout().canvas.top +
        (window.layout().status_bar.bottom - window.layout().status_bar.top);
    const bool client_ok =
        client_width == expected_client_width &&
        client_height == expected_client_height;
    const bool antialias_ok =
        window.d2d_ready() && mode == D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE;
    const bool metrics_ok =
        size_ok && window.text_chain_ready();
    const bool pass = resized && client_ok && grid_ok && antialias_ok && metrics_ok;

    std::printf(
        "dpi=%d client=%dx%d grid=%ux%u cell=%ux%u d2d=%d mode=%d "
        "client_ok=%d grid_ok=%d antialias_ok=%d metrics_ok=%d\n",
        dpi,
        client_width,
        client_height,
        window.grid_columns(),
        window.grid_rows(),
        window.grid_cell_width(),
        window.grid_cell_height(),
        window.d2d_ready() ? 1 : 0,
        static_cast<int>(mode),
        client_ok ? 1 : 0,
        grid_ok ? 1 : 0,
        antialias_ok ? 1 : 0,
        metrics_ok ? 1 : 0);

    if (g_previous_window_proc != nullptr) {
        SetWindowLongPtrW(
            hwnd,
            GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(g_previous_window_proc));
        g_previous_window_proc = nullptr;
    }
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    return pass && result == 0 && IsWindow(hwnd) == FALSE;
}

bool CheckDpiOverflowGuard() {
    // AUD-69: MulDiv overflow must not produce a negative pixel size.
    const sutty::win32::DpiMetrics huge{480, 480};
    const int dip = 1000000000;
    bool ok = true;
    const int scaled_x = huge.ScaleDipX(dip);
    if (scaled_x != dip) {
        std::printf("FAIL dpi.overflow.x actual=%d expected=%d\n", scaled_x, dip);
        ok = false;
    }
    const int scaled_y = huge.ScaleDipY(dip);
    if (scaled_y != dip) {
        std::printf("FAIL dpi.overflow.y actual=%d expected=%d\n", scaled_y, dip);
        ok = false;
    }
    const int scaled = huge.ScaleDip(dip);
    if (scaled != dip) {
        std::printf("FAIL dpi.overflow actual=%d expected=%d\n", scaled, dip);
        ok = false;
    }
    return ok;
}

}  // namespace

int main() {
    SetProcessDPIAware();
    const bool overflow_ok = CheckDpiOverflowGuard();
    const bool at_96 = RunDpiContract(96);
    const bool at_120 = RunDpiContract(120);
    const bool at_168 = RunDpiContract(168);
    const bool pass = overflow_ok && at_96 && at_120 && at_168;
    std::printf(
        "window_dpi_contract dpi96=%d dpi120=%d dpi168=%d exit=%d\n",
        at_96 ? 1 : 0,
        at_120 ? 1 : 0,
        at_168 ? 1 : 0,
        pass ? 0 : 1);
    return pass ? 0 : 1;
}
