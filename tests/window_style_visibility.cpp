#include "app_window.h"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace {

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
    long long energy = 0;
    int ink = 0;
    int core = 0;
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
            scan.energy += red + green + blue;
            if (std::min({red, green, blue}) >= 128) {
                ++scan.ink;
            }
            if (std::min({red, green, blue}) >= 220) {
                ++scan.core;
            }
        }
    }
    scan.valid = true;
    return scan;
}

RECT CellArea(
    const sutty::AppWindow& window,
    unsigned row,
    unsigned column) {
    const int x = static_cast<int>(window.grid_origin_x()) +
                  static_cast<int>(column * window.grid_cell_width());
    const int y = static_cast<int>(window.grid_origin_y()) +
                  static_cast<int>(row * window.grid_cell_height());
    return RECT{
        x,
        y,
        x + static_cast<int>(window.grid_cell_width()),
        y + static_cast<int>(window.grid_cell_height())};
}

void PutCluster(
    sutty::render::TextSnapshot& snapshot,
    unsigned row,
    unsigned column,
    std::wstring cluster,
    bool bold,
    bool italic) {
    if (row >= snapshot.rows.size() || column >= snapshot.rows[row].cells.size()) {
        return;
    }
    sutty::render::TextCell& cell = snapshot.rows[row].cells[column];
    cell.cluster = std::move(cluster);
    cell.width_cells = 1;
    cell.color = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
    cell.bold = bold;
    cell.italic = italic;
}

void InvalidateAndPaint(HWND hwnd) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
}

void SendTabStripWheel(HWND hwnd, int delta, bool horizontal = false) {
    RECT strip{};
    if (GetClientRect(hwnd, &strip) == FALSE) {
        return;
    }
    POINT point{strip.right / 2, strip.top + 10};
    ClientToScreen(hwnd, &point);
    const UINT message = horizontal ? WM_MOUSEHWHEEL : WM_MOUSEWHEEL;
    SendMessageW(
        hwnd,
        message,
        MAKEWPARAM(0, static_cast<WORD>(delta)),
        MAKELPARAM(point.x, point.y));
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96});
    if (!window.Create(SW_HIDE)) {
        std::printf("window_style_visibility create=failed exit=1\n");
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
    auto& tab_a = window.PrepareSessionTabForTesting(101);
    tab_a.title = L"Alpha";
    auto& tab_b = window.PrepareSessionTabForTesting(202);
    tab_b.title = L"Beta";
    InvalidateAndPaint(hwnd);

    // Segoe UI Symbol is regular-only on the supported systems, so its bold
    // and italic requests must take the c4 fallback path. Courier New keeps
    // the Latin cells on exact bold/italic faces for the comparison.
    const bool chain_set = window.set_text_chain_families_for_testing(
        {L"Courier New", L"Segoe UI Symbol"});
    if (!chain_set) {
        std::printf("window_style_visibility chain=failed exit=1\n");
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        window.RunMessageLoop();
        return 1;
    }

    constexpr unsigned kLatinRow = 1;
    constexpr unsigned kLatinNormal = 1;
    constexpr unsigned kLatinBold = 3;
    constexpr unsigned kLatinItalic = 5;
    constexpr unsigned kLatinBoth = 7;
    constexpr unsigned kFallbackRow = 2;
    constexpr unsigned kFallbackNormal = 1;
    constexpr unsigned kFallbackBold = 3;
    constexpr unsigned kFallbackItalic = 5;
    constexpr unsigned kFallbackBoth = 7;

    sutty::render::TextSnapshot snapshot;
    snapshot.rows.resize(window.grid_rows());
    for (sutty::render::TextRow& row : snapshot.rows) {
        row.cells.resize(window.grid_columns());
    }
    PutCluster(snapshot, kLatinRow, kLatinNormal, L"M", false, false);
    PutCluster(snapshot, kLatinRow, kLatinBold, L"M", true, false);
    PutCluster(snapshot, kLatinRow, kLatinItalic, L"M", false, true);
    PutCluster(snapshot, kLatinRow, kLatinBoth, L"M", true, true);
    PutCluster(snapshot, kFallbackRow, kFallbackNormal, L"☀", false, false);
    PutCluster(snapshot, kFallbackRow, kFallbackBold, L"☀", true, false);
    PutCluster(snapshot, kFallbackRow, kFallbackItalic, L"☀", false, true);
    PutCluster(snapshot, kFallbackRow, kFallbackBoth, L"☀", true, true);
    window.set_text_snapshot_for_testing(std::move(snapshot));
    window.set_cursor_visible_for_testing(false);

    InvalidateAndPaint(hwnd);
    Capture capture{};
    const bool captured = CaptureClient(hwnd, capture);
    const Scan latin_normal =
        captured
            ? ScanPixels(capture, Inset(CellArea(window, kLatinRow, kLatinNormal), 1, 1))
            : Scan{};
    const Scan latin_bold =
        captured
            ? ScanPixels(capture, Inset(CellArea(window, kLatinRow, kLatinBold), 1, 1))
            : Scan{};
    const Scan latin_italic =
        captured
            ? ScanPixels(capture, Inset(CellArea(window, kLatinRow, kLatinItalic), 1, 1))
            : Scan{};
    const Scan latin_both =
        captured
            ? ScanPixels(capture, Inset(CellArea(window, kLatinRow, kLatinBoth), 1, 1))
            : Scan{};
    const Scan fallback_normal =
        captured
            ? ScanPixels(capture, Inset(CellArea(window, kFallbackRow, kFallbackNormal), 1, 1))
            : Scan{};
    const Scan fallback_bold =
        captured
            ? ScanPixels(capture, Inset(CellArea(window, kFallbackRow, kFallbackBold), 1, 1))
            : Scan{};
    const Scan fallback_italic =
        captured
            ? ScanPixels(capture, Inset(CellArea(window, kFallbackRow, kFallbackItalic), 1, 1))
            : Scan{};
    const Scan fallback_both =
        captured
            ? ScanPixels(capture, Inset(CellArea(window, kFallbackRow, kFallbackBoth), 1, 1))
            : Scan{};
    const RECT tab_a_rect = window.tab_rect_for_testing(101);
    const RECT tab_b_rect = window.tab_rect_for_testing(202);
    const Scan tab_a_scan =
        captured ? ScanPixels(capture, Inset(tab_a_rect, 2, 2)) : Scan{};
    const Scan tab_b_scan =
        captured ? ScanPixels(capture, Inset(tab_b_rect, 2, 2)) : Scan{};
    const RECT close_a_rect = window.tab_close_rect_for_testing(101);
    const RECT new_tab_rect = window.tab_new_rect_for_testing();
    const Scan close_a_scan =
        captured ? ScanPixels(capture, close_a_rect) : Scan{};
    const Scan new_tab_scan =
        captured ? ScanPixels(capture, new_tab_rect) : Scan{};
    const int tab_a_x = (tab_a_rect.left + tab_a_rect.right) / 2;
    const int tab_a_y = (tab_a_rect.top + tab_a_rect.bottom) / 2;
    const int tab_b_x = (tab_b_rect.left + tab_b_rect.right) / 2;
    const int tab_b_y = (tab_b_rect.top + tab_b_rect.bottom) / 2;
    const bool tab_geometry =
        tab_a_rect.right > tab_a_rect.left &&
        tab_b_rect.right > tab_b_rect.left &&
        tab_a_rect.right <= tab_b_rect.left;
    const bool tab_hit = window.tab_at_point_for_testing(tab_a_x, tab_a_y) == 101 &&
                         window.tab_at_point_for_testing(tab_b_x, tab_b_y) == 202;
    const bool tab_active_style =
        tab_a_scan.ink > 0 && tab_b_scan.ink > 0 &&
        tab_b_scan.energy > tab_a_scan.energy;
    const bool tab_actions =
        close_a_rect.right > close_a_rect.left &&
        new_tab_rect.right > new_tab_rect.left &&
        close_a_scan.ink > 0 && new_tab_scan.ink > 0;
    ReleaseCapture(capture);

    // P2-01b-2: clicking the inactive tab must repaint the active background
    // and title with the same geometry the hit test resolved.
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(tab_a_x, tab_a_y));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(tab_a_x, tab_a_y));
    InvalidateAndPaint(hwnd);
    Capture after_click{};
    const bool clicked_capture = CaptureClient(hwnd, after_click);
    const RECT after_a_rect = window.tab_rect_for_testing(101);
    const RECT after_b_rect = window.tab_rect_for_testing(202);
    const Scan after_a_scan =
        clicked_capture ? ScanPixels(after_click, Inset(after_a_rect, 2, 2))
                        : Scan{};
    const Scan after_b_scan =
        clicked_capture ? ScanPixels(after_click, Inset(after_b_rect, 2, 2))
                        : Scan{};
    const bool tab_click =
        clicked_capture && window.active_tab_id_for_testing() == 101 &&
        after_a_scan.ink > 0 && after_b_scan.ink > 0 &&
        after_a_scan.energy > after_b_scan.energy;
    ReleaseCapture(after_click);

    // SUT-37: a canvas-only invalidation still presents a full D2D frame.
    // The following GDI text pass must repaint the tab titles even though the
    // update region does not include the strip. Before the full-client text DC
    // this erased every title until a resize produced a full-window paint.
    RECT canvas_client{};
    const RECT strip_rect = window.tab_strip_rect_for_testing();
    bool canvas_region_ready = GetClientRect(hwnd, &canvas_client) != FALSE;
    if (canvas_region_ready) {
        canvas_client.top = strip_rect.bottom;
    }
    if (canvas_region_ready && InvalidateRect(hwnd, &canvas_client, FALSE) != FALSE) {
        UpdateWindow(hwnd);
    }
    Capture after_canvas_repaint{};
    const bool canvas_captured = CaptureClient(hwnd, after_canvas_repaint);
    const Scan repaint_a_scan =
        canvas_captured ? ScanPixels(after_canvas_repaint,
                                     Inset(window.tab_rect_for_testing(101), 2, 2))
                        : Scan{};
    const Scan repaint_b_scan =
        canvas_captured ? ScanPixels(after_canvas_repaint,
                                     Inset(window.tab_rect_for_testing(202), 2, 2))
                        : Scan{};
    const bool tab_repaint =
        canvas_region_ready && canvas_captured &&
        repaint_a_scan.ink > 0 && repaint_b_scan.ink > 0;
    ReleaseCapture(after_canvas_repaint);

    // P2-01b-5b: a ninth tab must turn on the overflow controls instead of
    // disabling +. The strip auto-scrolls so the new active tab is visible;
    // one wheel notch then reveals the first tab and disables the left arrow.
    // Production caps at eight tabs; raise the test limit to keep this
    // scroll-path coverage independent of the cap.
    window.SetTabLimitForTesting(16);
    bool overflow_state = true;
    for (unsigned i = 0; i < 7; ++i) {
        overflow_state = overflow_state && window.NewSessionTabForTesting();
    }
    overflow_state =
        overflow_state && window.session_tab_count_for_testing() == 9 &&
        window.tab_new_enabled_for_testing() &&
        window.tab_strip_overflow_for_testing() &&
        window.tab_strip_scroll_for_testing() == 1 &&
        window.tab_strip_scroll_max_for_testing() == 1 &&
        window.tab_rect_for_testing(101).right == 0 &&
        window.tab_rect_for_testing(202).right > 0;

    InvalidateAndPaint(hwnd);
    Capture overflow_capture{};
    const bool overflow_captured = CaptureClient(hwnd, overflow_capture);
    const Scan plus_overflow_scan =
        overflow_captured ? ScanPixels(overflow_capture, new_tab_rect) : Scan{};
    const RECT left_arrow_rect =
        window.tab_scroll_button_rect_for_testing(false);
    const RECT right_arrow_rect =
        window.tab_scroll_button_rect_for_testing(true);
    const Scan left_arrow_scan =
        overflow_captured ? ScanPixels(overflow_capture, left_arrow_rect)
                          : Scan{};
    const Scan right_arrow_scan =
        overflow_captured ? ScanPixels(overflow_capture, right_arrow_rect)
                          : Scan{};
    const bool arrows_geometry =
        left_arrow_rect.right > left_arrow_rect.left &&
        right_arrow_rect.right > right_arrow_rect.left &&
        left_arrow_rect.right < window.tab_rect_for_testing(202).left &&
        right_arrow_rect.left > window.tab_rect_for_testing(209).right;

    SendTabStripWheel(hwnd, WHEEL_DELTA);
    InvalidateAndPaint(hwnd);
    Capture scrolled_capture{};
    const bool scrolled_captured = CaptureClient(hwnd, scrolled_capture);
    const RECT first_rect = window.tab_rect_for_testing(101);
    const RECT last_rect = window.tab_rect_for_testing(209);
    const Scan first_visible_scan =
        scrolled_captured ? ScanPixels(scrolled_capture, Inset(first_rect, 2, 2))
                          : Scan{};
    const Scan left_disabled_scan =
        scrolled_captured ? ScanPixels(scrolled_capture, left_arrow_rect) : Scan{};
    const Scan right_enabled_scan =
        scrolled_captured ? ScanPixels(scrolled_capture, right_arrow_rect) : Scan{};
    const bool wheel_scrolled =
        scrolled_captured && window.tab_strip_scroll_for_testing() == 0 &&
        first_rect.right > 0 && last_rect.right == 0 &&
        first_visible_scan.ink > 0;

    ReleaseCapture(overflow_capture);
    ReleaseCapture(scrolled_capture);
    // Enabled arrows use button ink (darker over the light 3D face); disabled
    // arrows use COLOR_GRAYTEXT, so their scan energy stays closer to the face.
    const bool arrow_contrast =
        left_arrow_scan.valid && right_arrow_scan.valid &&
        left_disabled_scan.valid && right_enabled_scan.valid &&
        left_arrow_scan.energy < left_disabled_scan.energy &&
        right_arrow_scan.energy > right_enabled_scan.energy;
    const bool overflow_visual =
        overflow_state && overflow_captured && scrolled_captured &&
        plus_overflow_scan.ink > 0 && arrows_geometry &&
        arrow_contrast && wheel_scrolled;

    const bool d2d_ready = window.d2d_ready();
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool latin_ok =
        latin_normal.ink > 0 && latin_bold.ink > 0 && latin_italic.ink > 0 &&
        latin_both.ink > 0 && latin_bold.energy > latin_normal.energy &&
        latin_italic.energy > 0;
    // Italic fallback must be upright and therefore pixel-identical to the
    // normal face; bold fallback must add ink through the +1 DIP redraw.
    const bool fallback_ok =
        fallback_normal.ink > 0 &&
        fallback_bold.energy > fallback_normal.energy &&
        fallback_italic.energy == fallback_normal.energy &&
        fallback_both.energy > fallback_normal.energy;
    const bool tab_strip_ok = tab_geometry && tab_hit && tab_active_style;
    const bool pass = d2d_ready && chain_set && captured && latin_ok &&
                      fallback_ok && tab_strip_ok && tab_actions && tab_click &&
                      tab_repaint && overflow_visual && closed;

    std::printf(
        "window_style_visibility d2d=%d capture=%d "
        "tab_strip=%d tab_actions=%d tab_click=%d tab_repaint=%d "
        "tab_overflow=%d plus_energy=%lld/%lld "
        "newtab_rect=%d,%d,%d,%d newtab_ink=%d "
        "close_rect=%d,%d,%d,%d close_ink=%d "
        "arrow_energy=%lld/%lld,%lld/%lld "
        "tab_energy=%lld/%lld,%lld/%lld "
        "latin=%d/%d/%d/%d energy=%lld/%lld/%lld/%lld "
        "fallback=%d/%d/%d/%d energy=%lld/%lld/%lld/%lld "
        "close=%d exit=%d\n",
        d2d_ready ? 1 : 0,
        captured ? 1 : 0,
        tab_strip_ok ? 1 : 0,
        tab_actions ? 1 : 0,
        tab_click ? 1 : 0,
        tab_repaint ? 1 : 0,
        overflow_visual ? 1 : 0,
        new_tab_scan.energy,
        plus_overflow_scan.energy,
        static_cast<int>(new_tab_rect.left),
        static_cast<int>(new_tab_rect.top),
        static_cast<int>(new_tab_rect.right),
        static_cast<int>(new_tab_rect.bottom),
        static_cast<int>(new_tab_scan.ink),
        static_cast<int>(close_a_rect.left),
        static_cast<int>(close_a_rect.top),
        static_cast<int>(close_a_rect.right),
        static_cast<int>(close_a_rect.bottom),
        static_cast<int>(close_a_scan.ink),
        left_arrow_scan.energy,
        right_arrow_scan.energy,
        left_disabled_scan.energy,
        right_enabled_scan.energy,
        tab_a_scan.energy,
        tab_b_scan.energy,
        after_a_scan.energy,
        after_b_scan.energy,
        latin_normal.ink,
        latin_bold.ink,
        latin_italic.ink,
        latin_both.ink,
        latin_normal.energy,
        latin_bold.energy,
        latin_italic.energy,
        latin_both.energy,
        fallback_normal.ink,
        fallback_bold.ink,
        fallback_italic.ink,
        fallback_both.ink,
        fallback_normal.energy,
        fallback_bold.energy,
        fallback_italic.energy,
        fallback_both.energy,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
