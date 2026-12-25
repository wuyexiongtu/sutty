// P1-04d-1: proves the menu font-size path rebuilds metrics, clears the glyph
// cache, reflows the grid, clamps the cursor, updates menu state and keeps text
// visible. Runs at a deterministic 96 DPI.
#include "app_window.h"
#include "test_text_fixture.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

constexpr COLORREF kCanvasColor = RGB(16, 18, 22);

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

int ForegroundPixels(const Capture& capture, const RECT& area) {
    if (capture.pixels == nullptr || capture.width <= 0 || capture.height <= 0) {
        return -1;
    }

    const int left = std::max(0, static_cast<int>(area.left));
    const int top = std::max(0, static_cast<int>(area.top));
    const int right = std::min(capture.width, static_cast<int>(area.right));
    const int bottom = std::min(capture.height, static_cast<int>(area.bottom));
    if (right <= left || bottom <= top) {
        return -1;
    }

    const BYTE background_red = static_cast<BYTE>((kCanvasColor >> 0) & 0xFF);
    const BYTE background_green = static_cast<BYTE>((kCanvasColor >> 8) & 0xFF);
    const BYTE background_blue = static_cast<BYTE>((kCanvasColor >> 16) & 0xFF);
    int foreground = 0;
    for (int y = top; y < bottom; ++y) {
        const std::uint32_t* row =
            capture.pixels + static_cast<std::size_t>(y) * capture.width;
        for (int x = left; x < right; ++x) {
            const std::uint32_t pixel = row[x];
            const BYTE red = static_cast<BYTE>((pixel >> 16) & 0xFF);
            const BYTE green = static_cast<BYTE>((pixel >> 8) & 0xFF);
            const BYTE blue = static_cast<BYTE>(pixel & 0xFF);
            if (red != background_red || green != background_green || blue != background_blue) {
                ++foreground;
            }
        }
    }
    return foreground;
}

void InvalidateAndPaint(HWND hwnd) {
    // A software D2D target can return kRetry on its first Win7 frame.
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
}

struct Metrics {
    unsigned cell_width = 0;
    unsigned cell_height = 0;
    unsigned columns = 0;
    unsigned rows = 0;
    float font = 0.0f;
};

Metrics ReadMetrics(const sutty::AppWindow& window) {
    Metrics metrics;
    metrics.cell_width = window.grid_cell_width();
    metrics.cell_height = window.grid_cell_height();
    metrics.columns = window.grid_columns();
    metrics.rows = window.grid_rows();
    metrics.font = window.font_size_points_for_testing();
    return metrics;
}

bool LayoutModelMatches(
    sutty::AppWindow& window,
    unsigned columns,
    unsigned rows) {
    RECT client{};
    const sutty::ShellLayout layout = window.layout();
    if (!GetClientRect(window.hwnd(), &client) ||
        !layout.valid || window.grid_cell_width() == 0 ||
        window.grid_cell_height() == 0) {
        return false;
    }
    const int chrome_width = (client.right - client.left) -
                             (layout.canvas.right - layout.canvas.left);
    const int chrome_height = (client.bottom - client.top) -
                              (layout.canvas.bottom - layout.canvas.top);
    const int width = chrome_width +
                      static_cast<int>(columns * window.grid_cell_width());
    const int height = chrome_height +
                       static_cast<int>(rows * window.grid_cell_height());
    const sutty::ShellLayout model = sutty::ComputeShellLayout(
        width, height, sutty::win32::DpiMetrics{96, 96});
    const sutty::render::GridLayout grid = sutty::render::ComputeGridLayout(
        model.canvas, window.grid_cell_width(), window.grid_cell_height());
    return model.valid && grid.valid &&
           grid.columns == columns && grid.rows == rows;
}

bool ResizeToGrid(
    sutty::AppWindow& window,
    unsigned columns,
    unsigned rows,
    unsigned* actual_columns,
    unsigned* actual_rows,
    bool* screen_clamped) {
    *screen_clamped = false;
    RECT client{};
    if (!GetClientRect(window.hwnd(), &client) ||
        client.right <= client.left || client.bottom <= client.top ||
        window.grid_columns() == 0 || window.grid_rows() == 0) {
        return false;
    }
    const sutty::ShellLayout layout = window.layout();
    const unsigned cell_width = window.grid_cell_width();
    const unsigned cell_height = window.grid_cell_height();
    if (!layout.valid || cell_width == 0 || cell_height == 0) {
        return false;
    }
    const int canvas_width = layout.canvas.right - layout.canvas.left;
    const int canvas_height = layout.canvas.bottom - layout.canvas.top;
    if (canvas_width <= 0 || canvas_height <= 0) {
        return false;
    }
    const int chrome_width = (client.right - client.left) - canvas_width;
    const int chrome_height = (client.bottom - client.top) - canvas_height;
    int width = chrome_width + static_cast<int>(columns * cell_width);
    int height = chrome_height + static_cast<int>(rows * cell_height);
    RECT frame{0, 0, width, height};
    AdjustWindowRectEx(&frame, WS_OVERLAPPEDWINDOW, TRUE, 0);
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    const HMONITOR hmonitor = MonitorFromWindow(window.hwnd(), MONITOR_DEFAULTTONEAREST);
    if (hmonitor != nullptr && GetMonitorInfoW(hmonitor, &monitor)) {
        const int work_width = monitor.rcWork.right - monitor.rcWork.left;
        const int work_height = monitor.rcWork.bottom - monitor.rcWork.top;
        const int frame_width = frame.right - frame.left;
        const int frame_height = frame.bottom - frame.top;
        *screen_clamped = frame_width > work_width || frame_height > work_height;
    }
    if (!SetWindowPos(
            window.hwnd(), nullptr, 100, 100,
            frame.right - frame.left, frame.bottom - frame.top,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER)) {
        return false;
    }
    InvalidateAndPaint(window.hwnd());
    *actual_columns = window.grid_columns();
    *actual_rows = window.grid_rows();
    const int column_delta = static_cast<int>(*actual_columns) -
                             static_cast<int>(columns);
    const int row_delta = static_cast<int>(*actual_rows) -
                          static_cast<int>(rows);
    const bool exact = column_delta >= -1 && column_delta <= 1 &&
                       row_delta >= -1 && row_delta <= 1;
    // 8pt x 80 columns is narrower than the 640-DIP minimum client width, so
    // the window is intentionally clamped and the grid can only be larger.
    const bool minimum_clamped =
        (width < 640 || height < 400) &&
        *actual_columns >= columns && *actual_rows >= rows;
    const bool screen_clamped_ok =
        *screen_clamped && *actual_columns > 0 && *actual_rows > 0 &&
        *actual_columns <= columns && *actual_rows <= rows;
    return exact || minimum_clamped || screen_clamped_ok;
}

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
}

bool MenuEnabled(HMENU menu, sutty::CommandId command) {
    const UINT state = GetMenuState(menu, static_cast<UINT>(command), MF_BYCOMMAND);
    return state != 0xFFFFFFFFu && (state & MF_GRAYED) == 0;
}

bool MenuGrayed(HMENU menu, sutty::CommandId command) {
    const UINT state = GetMenuState(menu, static_cast<UINT>(command), MF_BYCOMMAND);
    return state != 0xFFFFFFFFu && (state & MF_GRAYED) != 0;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96});
    if (!window.Create(SW_HIDE)) {
        std::printf("window_font_size_visibility create=failed exit=1\n");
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
    window.set_cursor_visible_for_testing(false);
    const bool fixture_ok = sutty::test::InjectTextFixture(window);
    InvalidateAndPaint(hwnd);

    const Metrics initial = ReadMetrics(window);
    const bool initial_ok =
        window.d2d_ready() &&
        window.text_chain_ready() &&
        window.grid_valid() &&
        initial.font == sutty::render::kDefaultFontSizePoints &&
        initial.cell_width > 0 &&
        initial.cell_height > 0 &&
        initial.columns > 0 &&
        initial.rows > 0;

    const unsigned initial_cache_size =
        static_cast<unsigned>(window.glyph_cache_stats_for_testing().size);
    window.set_selection_spans_for_testing(
        std::vector<sutty::SelectionSpan>{{0, 0, 2}, {1, 1, 1}});
    const bool selection_seeded = window.selection_span_count_for_testing() == 2;
    const float p16 = window.set_font_size_for_testing(16.0f);
    const unsigned cache_after_set =
        static_cast<unsigned>(window.glyph_cache_stats_for_testing().size);
    const bool selection_cleared_ok = window.selection_span_count_for_testing() == 0;
    const Metrics m16 = ReadMetrics(window);
    const bool changed16_ok =
        selection_seeded &&
        p16 == 16.0f &&
        m16.font == 16.0f &&
        m16.cell_width >= initial.cell_width &&
        m16.cell_height > initial.cell_height &&
        m16.columns <= initial.columns &&
        m16.rows <= initial.rows &&
        selection_cleared_ok;

    const bool cache_cleared_ok = initial_cache_size > 0 && cache_after_set == 0;
    sutty::test::InjectTextFixture(window);
    InvalidateAndPaint(hwnd);
    const unsigned cache_after_paint =
        static_cast<unsigned>(window.glyph_cache_stats_for_testing().size);
    const bool cache_refilled_ok = cache_after_paint > 0;

    Capture visible{};
    const bool captured = CaptureClient(hwnd, visible);
    const int foreground = captured ? ForegroundPixels(visible, window.layout().canvas) : -1;
    ReleaseCapture(visible);
    const bool text_visible_ok = foreground >= 200;

    const bool menu16_ok =
        MenuEnabled(window.menu(), sutty::CommandId::kViewIncreaseFont) &&
        MenuEnabled(window.menu(), sutty::CommandId::kViewDecreaseFont) &&
        MenuEnabled(window.menu(), sutty::CommandId::kViewResetFont);

    const bool cursor_before_clamp =
        window.SetCursorCell(m16.rows - 1, m16.columns - 1);
    window.set_font_size_for_testing(32.0f);
    const Metrics m32 = ReadMetrics(window);
    const bool clamp_ok =
        cursor_before_clamp &&
        m32.font == 32.0f &&
        window.cursor_row() < m32.rows &&
        window.cursor_column() < m32.columns;
    const bool menu32_ok =
        MenuGrayed(window.menu(), sutty::CommandId::kViewIncreaseFont) &&
        MenuEnabled(window.menu(), sutty::CommandId::kViewDecreaseFont);

    window.set_font_size_for_testing(8.0f);
    const Metrics m8 = ReadMetrics(window);
    const bool menu8_ok =
        MenuEnabled(window.menu(), sutty::CommandId::kViewIncreaseFont) &&
        MenuGrayed(window.menu(), sutty::CommandId::kViewDecreaseFont);
    const bool lower_bound_ok =
        m8.font == 8.0f &&
        m8.cell_width < initial.cell_width &&
        m8.cell_height < initial.cell_height;

    const float upper_clamped = window.set_font_size_for_testing(100.0f);
    const float lower_clamped = window.set_font_size_for_testing(1.0f);
    const Metrics m8_clamped = ReadMetrics(window);
    const bool bounds_ok =
        upper_clamped == 32.0f &&
        m8_clamped.font == 8.0f &&
        lower_clamped == 8.0f;

    window.set_font_size_for_testing(sutty::render::kDefaultFontSizePoints);
    const Metrics reset = ReadMetrics(window);
    const bool reset_ok =
        reset.font == sutty::render::kDefaultFontSizePoints &&
        reset.cell_width == initial.cell_width &&
        reset.cell_height == initial.cell_height &&
        reset.columns == initial.columns &&
        reset.rows == initial.rows &&
        MenuEnabled(window.menu(), sutty::CommandId::kViewIncreaseFont) &&
        MenuEnabled(window.menu(), sutty::CommandId::kViewDecreaseFont);

    SendMessageW(
        hwnd,
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kViewIncreaseFont), 0),
        0);
    const bool command_increase_ok =
        window.font_size_points_for_testing() == 13.0f;
    SendMessageW(
        hwnd,
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kViewDecreaseFont), 0),
        0);
    const bool command_decrease_ok =
        window.font_size_points_for_testing() == 12.0f;
    SendMessageW(
        hwnd,
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kViewResetFont), 0),
        0);
    const bool command_reset_ok =
        window.font_size_points_for_testing() == 12.0f;
    const bool command_ok =
        command_increase_ok && command_decrease_ok && command_reset_ok;

    // P3-05: Ctrl+wheel is a separate high-resolution font-size stream.
    const float wheel_base = window.font_size_points_for_testing();
    SendMessageW(
        hwnd,
        WM_MOUSEWHEEL,
        MAKEWPARAM(MK_CONTROL, WHEEL_DELTA),
        MAKELPARAM(10, 10));
    const bool ctrl_wheel_up =
        window.font_size_points_for_testing() ==
        wheel_base + sutty::render::kFontSizeStepPoints;
    SendMessageW(
        hwnd,
        WM_MOUSEWHEEL,
        MAKEWPARAM(MK_CONTROL, -WHEEL_DELTA),
        MAKELPARAM(10, 10));
    const bool ctrl_wheel_down =
        window.font_size_points_for_testing() == wheel_base;
    SendMessageW(
        hwnd,
        WM_MOUSEWHEEL,
        MAKEWPARAM(MK_CONTROL, WHEEL_DELTA / 2),
        MAKELPARAM(10, 10));
    const bool ctrl_wheel_half_kept =
        window.font_size_points_for_testing() == wheel_base;
    SendMessageW(
        hwnd,
        WM_MOUSEWHEEL,
        MAKEWPARAM(MK_CONTROL, WHEEL_DELTA / 2),
        MAKELPARAM(10, 10));
    const bool ctrl_wheel_half_step =
        window.font_size_points_for_testing() ==
        wheel_base + sutty::render::kFontSizeStepPoints;
    window.set_font_size_for_testing(sutty::render::kMaxFontSizePoints);
    SendMessageW(
        hwnd,
        WM_MOUSEWHEEL,
        MAKEWPARAM(MK_CONTROL, WHEEL_DELTA),
        MAKELPARAM(10, 10));
    const bool ctrl_wheel_upper_clamped =
        window.font_size_points_for_testing() ==
        sutty::render::kMaxFontSizePoints;
    window.set_font_size_for_testing(sutty::render::kMinFontSizePoints);
    SendMessageW(
        hwnd,
        WM_MOUSEWHEEL,
        MAKEWPARAM(MK_CONTROL, -WHEEL_DELTA),
        MAKELPARAM(10, 10));
    const bool ctrl_wheel_lower_clamped =
        window.font_size_points_for_testing() ==
        sutty::render::kMinFontSizePoints;
    window.set_font_size_for_testing(sutty::render::kDefaultFontSizePoints);
    const bool ctrl_wheel_ok =
        ctrl_wheel_up && ctrl_wheel_down && ctrl_wheel_half_kept &&
        ctrl_wheel_half_step && ctrl_wheel_upper_clamped &&
        ctrl_wheel_lower_clamped;

    // P3-05: Ctrl+Plus/Minus are app shortcuts for the existing font commands.
    const float shortcut_base = window.font_size_points_for_testing();
    const auto send_font_key = [&](WPARAM key, bool shift, bool control) {
        window.SetSessionModifiersForTesting(shift, control);
        SendMessageW(hwnd, WM_KEYDOWN, key, 0);
        window.ClearSessionModifiersForTesting();
    };
    send_font_key(VK_OEM_PLUS, false, true);
    const bool ctrl_plus =
        window.font_size_points_for_testing() ==
        shortcut_base + sutty::render::kFontSizeStepPoints;
    send_font_key(VK_OEM_MINUS, false, true);
    const bool ctrl_minus =
        window.font_size_points_for_testing() == shortcut_base;
    send_font_key(VK_ADD, false, true);
    const bool ctrl_numpad_plus =
        window.font_size_points_for_testing() ==
        shortcut_base + sutty::render::kFontSizeStepPoints;
    send_font_key(VK_SUBTRACT, false, true);
    const bool ctrl_numpad_minus =
        window.font_size_points_for_testing() == shortcut_base;
    send_font_key(VK_OEM_PLUS, true, true);
    const bool ctrl_shift_plus =
        window.font_size_points_for_testing() ==
        shortcut_base + sutty::render::kFontSizeStepPoints;
    window.set_font_size_for_testing(
        sutty::render::kDefaultFontSizePoints +
        sutty::render::kFontSizeStepPoints * 2.0f);
    send_font_key('0', false, true);
    const bool ctrl_zero =
        window.font_size_points_for_testing() ==
        sutty::render::kDefaultFontSizePoints;
    window.set_font_size_for_testing(shortcut_base);
    send_font_key(VK_OEM_PLUS, false, false);
    const bool plain_plus_ignored =
        window.font_size_points_for_testing() == shortcut_base;
    const bool font_shortcut_ok =
        ctrl_plus && ctrl_minus && ctrl_numpad_plus &&
        ctrl_numpad_minus && ctrl_shift_plus && ctrl_zero &&
        plain_plus_ignored;

    // P3-05b-1: font-size and high-contrast combination boundaries. The three
    // cases cover the minimum/maximum font size at 80x24 and the wide 200x50
    // grid at 8pt; selection search overlays must remain usable after each
    // rebuild, and the canvas/ink roles must still come from the system.
    window.set_high_contrast_for_testing(true);
    const COLORREF hc_canvas = window.high_contrast_canvas_for_testing();
    const COLORREF hc_ink = window.high_contrast_default_ink_for_testing();
    const bool hc_roles_ok =
        hc_canvas == GetSysColor(COLOR_WINDOW) &&
        hc_ink == GetSysColor(COLOR_WINDOWTEXT);

    struct FontHighContrastCase {
        float font;
        unsigned columns;
        unsigned rows;
        const wchar_t* label;
    };
    const FontHighContrastCase cases[] = {
        {8.0f, 80, 24, L"8pt/80x24"},
        {8.0f, 200, 50, L"8pt/200x50"},
        {32.0f, 80, 24, L"32pt/80x24"},
    };
    bool b1_cases_ok = true;
    for (const auto& test : cases) {
        window.set_font_size_for_testing(test.font);
        const bool model_required = test.font == 32.0f || test.columns >= 200;
        const bool layout_model_ok =
            !model_required || LayoutModelMatches(window, test.columns, test.rows);
        unsigned actual_columns = 0;
        unsigned actual_rows = 0;
        bool screen_clamped = false;
        const bool resized = ResizeToGrid(
            window, test.columns, test.rows, &actual_columns, &actual_rows,
            &screen_clamped);
        const Metrics metrics = ReadMetrics(window);
        const bool font_ok = metrics.font == test.font;
        window.set_selection_spans_for_testing(
            std::vector<sutty::SelectionSpan>{{0, 0, 2}});
        const bool selection_ok =
            window.selection_span_count_for_testing() == 1;
        window.OpenSearchForTesting(L"SUTTY");
        const RECT search_rect = window.search_bar_rect_for_testing();
        const bool search_ok =
            window.search_visible_for_testing() &&
            search_rect.right > search_rect.left &&
            search_rect.bottom > search_rect.top;
        SendMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
        const bool search_closed = !window.search_visible_for_testing();
        const bool case_ok =
            resized && layout_model_ok && window.grid_valid() &&
            window.d2d_ready() && font_ok && selection_ok && search_ok &&
            search_closed;
        b1_cases_ok = b1_cases_ok && case_ok;
        std::printf(
            "b1 case=%ls font=%d model=%d grid=%ux%u actual=%ux%u "
            "clamped=%d selection=%d search=%d closed=%d ok=%d\n",
            test.label, font_ok ? 1 : 0, layout_model_ok ? 1 : 0,
            test.columns, test.rows, actual_columns, actual_rows,
            screen_clamped ? 1 : 0, selection_ok ? 1 : 0,
            search_ok ? 1 : 0, search_closed ? 1 : 0, case_ok ? 1 : 0);
    }
    window.set_selection_spans_for_testing({});
    window.set_high_contrast_for_testing(false);
    window.set_font_size_for_testing(sutty::render::kDefaultFontSizePoints);
    const bool b1_ok = hc_roles_ok && b1_cases_ok;

    const bool d2d_ready = window.d2d_ready();
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool pass =
        fixture_ok && initial_ok && changed16_ok && cache_cleared_ok && cache_refilled_ok &&
        captured && text_visible_ok && menu16_ok && clamp_ok && menu32_ok &&
        lower_bound_ok && menu8_ok && bounds_ok && reset_ok && command_ok &&
        ctrl_wheel_ok && font_shortcut_ok && b1_ok && d2d_ready && closed;

    std::printf(
        "window_font_size_visibility d2d=%d initial=%u,%u/%ux%u "
        "m16=%u,%u/%u,%u m32=%u,%u/%u,%u m8=%u,%u "
        "font=%.0f/%.0f/%.0f cache=%u/%u/%u text=%d menu=%d "
        "selection=%d clamp=%d bounds=%d reset=%d command=%d "
        "ctrl_wheel=%d shortcut=%d hc=%d b1=%d close=%d exit=%d\n",
        d2d_ready ? 1 : 0,
        initial.cell_width,
        initial.cell_height,
        initial.columns,
        initial.rows,
        m16.cell_width,
        m16.cell_height,
        m16.columns,
        m16.rows,
        m32.cell_width,
        m32.cell_height,
        m32.columns,
        m32.rows,
        m8.cell_width,
        m8.cell_height,
        initial.font,
        m16.font,
        m32.font,
        initial_cache_size,
        cache_after_set,
        cache_after_paint,
        foreground,
        (menu16_ok && menu32_ok && menu8_ok) ? 1 : 0,
        selection_cleared_ok ? 1 : 0,
        clamp_ok ? 1 : 0,
        bounds_ok ? 1 : 0,
        reset_ok ? 1 : 0,
        command_ok ? 1 : 0,
        ctrl_wheel_ok ? 1 : 0,
        font_shortcut_ok ? 1 : 0,
        hc_roles_ok ? 1 : 0,
        b1_ok ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
