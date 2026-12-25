// P3-04b-1: background color channel end to end. A terminal snapshot with
// ANSI/256/RGB/default backgrounds must convert into TextCell background
// values (ConvertScreenCell) and paint as visible cell fills (D2D pass).

#include "app_window.h"
#include "terminal_types.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>

using namespace sutty::terminal;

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

// Average colour of the central area of one grid cell.
bool CellCenterColor(
    const Capture& capture,
    const sutty::AppWindow& window,
    unsigned row,
    unsigned column,
    int* red,
    int* green,
    int* blue) {
    if (capture.pixels == nullptr) {
        return false;
    }
    const int cell_width = static_cast<int>(window.grid_cell_width());
    const int cell_height = static_cast<int>(window.grid_cell_height());
    const int x0 = static_cast<int>(window.grid_origin_x()) +
                   static_cast<int>(column) * cell_width + cell_width / 4;
    const int y0 = static_cast<int>(window.grid_origin_y()) +
                   static_cast<int>(row) * cell_height + cell_height / 4;
    const int x1 = x0 + cell_width / 2;
    const int y1 = y0 + cell_height / 2;
    if (x0 < 0 || y0 < 0 || x1 > capture.width || y1 > capture.height) {
        return false;
    }
    long long total_red = 0;
    long long total_green = 0;
    long long total_blue = 0;
    int count = 0;
    for (int y = y0; y < y1; ++y) {
        const std::uint32_t* line =
            capture.pixels + static_cast<std::size_t>(y) * capture.width;
        for (int x = x0; x < x1; ++x) {
            const std::uint32_t pixel = line[x];
            total_red += static_cast<int>((pixel >> 16) & 0xFF);
            total_green += static_cast<int>((pixel >> 8) & 0xFF);
            total_blue += static_cast<int>(pixel & 0xFF);
            ++count;
        }
    }
    if (count == 0) {
        return false;
    }
    *red = static_cast<int>(total_red / count);
    *green = static_cast<int>(total_green / count);
    *blue = static_cast<int>(total_blue / count);
    return true;
}

bool Near(int actual, int expected, int tolerance) {
    return std::abs(actual - expected) <= tolerance;
}

bool ColorChannelMatches(
    const char* label,
    float actual,
    int expected_8bit,
    bool* ok) {
    const float expected = static_cast<float>(expected_8bit) / 255.0f;
    if (std::fabs(actual - expected) > 0.002f) {
        std::printf(
            "FAIL %s actual=%.4f expected=%.4f\n", label, actual, expected);
        *ok = false;
        return false;
    }
    return true;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96});
    if (!window.Create(SW_HIDE)) {
        std::printf("app_window_background create=failed exit=1\n");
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
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }

    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();
    if (rows < 4 || columns < 8) {
        std::printf("app_window_background grid=small rows=%u cols=%u exit=1\n",
                    rows, columns);
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        window.RunMessageLoop();
        return 1;
    }

    // The pre-connect tab must be a real blank page: no phase label, sample
    // text or Powerline glyphs. Status-bar hints live outside the text grid.
    const auto& startup_text = window.text_snapshot_for_testing();
    bool startup_blank = true;
    for (const sutty::render::TextRow& row : startup_text.rows) {
        for (const sutty::render::TextCell& cell : row.cells) {
            if (!cell.cluster.empty()) {
                startup_blank = false;
            }
        }
    }
    if (!startup_blank) {
        std::printf("FAIL startup.blank actual=0 expected=1\n");
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        window.RunMessageLoop();
        return 1;
    }

    std::printf("startup.blank=1\n");

    // P3-05a-2: SPI_SETHIGHCONTRAST broadcasts WM_SETTINGCHANGE with the new
    // HIGHCONTRAST structure in lParam. The handler must consume that structure
    // instead of calling SPI_GETHIGHCONTRAST, which can deadlock against the
    // broadcaster. Fabricating the message also proves the production path is
    // independent of the host's current accessibility setting.
    window.set_high_contrast_for_testing(false);
    HIGHCONTRASTW hc_update{};
    hc_update.cbSize = sizeof(hc_update);
    hc_update.dwFlags = HCF_HIGHCONTRASTON;
    SendMessageW(
        hwnd,
        WM_SETTINGCHANGE,
        SPI_SETHIGHCONTRAST,
        reinterpret_cast<LPARAM>(&hc_update));
    const bool hc_message_on =
        window.high_contrast_enabled_for_testing();
    hc_update.dwFlags = 0;
    SendMessageW(
        hwnd,
        WM_SETTINGCHANGE,
        SPI_SETHIGHCONTRAST,
        reinterpret_cast<LPARAM>(&hc_update));
    const bool hc_message_off =
        !window.high_contrast_enabled_for_testing();
    if (!hc_message_on || !hc_message_off) {
        std::printf(
            "FAIL hc_settingchange on=%d off=%d\n",
            hc_message_on ? 1 : 0,
            hc_message_off ? 1 : 0);
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        window.RunMessageLoop();
        return 1;
    }
    window.set_high_contrast_for_testing(false);

    sutty::terminal::ScreenSnapshot snapshot;
    snapshot.rows = rows;
    snapshot.cols = columns;
    snapshot.cursor.visible = false;
    snapshot.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        snapshot.lines[row].cells.resize(columns);
    }

    auto indexed = [](std::uint8_t index) {
        sutty::terminal::Color color;
        color.type = sutty::terminal::ColorType::kIndexed;
        color.index = index;
        return color;
    };
    auto rgb = [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        sutty::terminal::Color color;
        color.type = sutty::terminal::ColorType::kRgb;
        color.red = r;
        color.green = g;
        color.blue = b;
        return color;
    };
    sutty::terminal::Color default_bg;
    default_bg.type = sutty::terminal::ColorType::kDefaultBackground;
    sutty::terminal::Color default_fg;
    default_fg.type = sutty::terminal::ColorType::kDefaultForeground;
    sutty::terminal::Color default_fg_as_bg;
    default_fg_as_bg.type = sutty::terminal::ColorType::kDefaultForeground;

    const unsigned row = 1;
    for (unsigned column = 0; column < columns; ++column) {
        snapshot.lines[row].cells[column].style.background = default_bg;
    }
    snapshot.lines[row].cells[0].style.background = indexed(1);     // ANSI red
    snapshot.lines[row].cells[1].style.background = indexed(208);   // 256 orange
    snapshot.lines[row].cells[2].style.background = rgb(60, 120, 200);  // true color
    snapshot.lines[row].cells[3].style.background = default_bg;     // no fill
    snapshot.lines[row].cells[4].style.background = default_fg_as_bg;
    // Text-free copies for exact pixel checks: glyphs blend white ink into
    // the covered area, so cells 5-7 must hold the pure background fill.
    snapshot.lines[row].cells[5].style.background = indexed(1);
    snapshot.lines[row].cells[6].style.background = indexed(208);
    snapshot.lines[row].cells[7].style.background = rgb(60, 120, 200);
    // P3-05: low-contrast explicit ink on the default paper must be repaired
    // when high contrast is active. Use the actual system paper as the ink so
    // the pair is 1:1 regardless of the developer's current theme.
    const COLORREF system_paper = GetSysColor(COLOR_WINDOW);
    snapshot.lines[row].cells[9].style.foreground =
        rgb(GetRValue(system_paper), GetGValue(system_paper),
            GetBValue(system_paper));
    snapshot.lines[row].cells[0].cluster = L"A";
    snapshot.lines[row].cells[1].cluster = L"B";
    snapshot.lines[row].cells[2].cluster = L"C";

    sutty::terminal::TerminalError error;
    const bool set_ok = window.SetScreenSnapshot(snapshot, &error);
    window.set_cursor_visible_for_testing(false);

    // ConvertScreenCell layer: TextCell background values.
    bool convert_ok = false;
    if (set_ok) {
        const auto& text = window.text_snapshot_for_testing();
        convert_ok = text.rows.size() > row;
        if (convert_ok && text.rows[row].cells.size() >= 5) {
            const sutty::render::TextCell& ansi = text.rows[row].cells[0];
            bool cell_ok = true;
            ColorChannelMatches("convert.ansi.set", ansi.background_set ? 1.0f : 0.0f, 255, &cell_ok);
            ColorChannelMatches("convert.ansi.r", ansi.background.r, 128, &cell_ok);
            ColorChannelMatches("convert.ansi.g", ansi.background.g, 0, &cell_ok);
            ColorChannelMatches("convert.ansi.b", ansi.background.b, 0, &cell_ok);

            const sutty::render::TextCell& cube = text.rows[row].cells[1];
            ColorChannelMatches("convert.cube.r", cube.background.r, 255, &cell_ok);
            ColorChannelMatches("convert.cube.g", cube.background.g, 135, &cell_ok);
            ColorChannelMatches("convert.cube.b", cube.background.b, 0, &cell_ok);

            const sutty::render::TextCell& truecolor = text.rows[row].cells[2];
            ColorChannelMatches("convert.rgb.r", truecolor.background.r, 60, &cell_ok);
            ColorChannelMatches("convert.rgb.g", truecolor.background.g, 120, &cell_ok);
            ColorChannelMatches("convert.rgb.b", truecolor.background.b, 200, &cell_ok);

            const sutty::render::TextCell& none = text.rows[row].cells[3];
            if (none.background_set) {
                std::printf("FAIL convert.default.set actual=1 expected=0\n");
                cell_ok = false;
            }

            const sutty::render::TextCell& fg_as_bg = text.rows[row].cells[4];
            ColorChannelMatches("convert.fg_bg.set", fg_as_bg.background_set ? 1.0f : 0.0f, 255, &cell_ok);
            ColorChannelMatches("convert.fg_bg.r", fg_as_bg.background.r, 226, &cell_ok);
            ColorChannelMatches("convert.fg_bg.g", fg_as_bg.background.g, 231, &cell_ok);
            ColorChannelMatches("convert.fg_bg.b", fg_as_bg.background.b, 238, &cell_ok);
            convert_ok = cell_ok;
        }
    }

    // D2D layer: the backgrounds must be visible as filled pixels.
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
    Capture capture{};
    const bool captured = CaptureClient(hwnd, capture);
    bool paint_ok = false;
    int ansi_red = -1;
    int ansi_green = -1;
    int ansi_blue = -1;
    int cube_red = -1;
    int cube_green = -1;
    int cube_blue = -1;
    int rgb_red = -1;
    int rgb_green = -1;
    int rgb_blue = -1;
    int none_red = -1;
    int none_green = -1;
    int none_blue = -1;
    if (captured) {
        // Text-free cells 5-7 hold the pure background fills.
        bool ansi_seen = CellCenterColor(capture, window, row, 5, &ansi_red, &ansi_green, &ansi_blue);
        bool cube_seen = CellCenterColor(capture, window, row, 6, &cube_red, &cube_green, &cube_blue);
        bool rgb_seen = CellCenterColor(capture, window, row, 7, &rgb_red, &rgb_green, &rgb_blue);
        bool none_seen = CellCenterColor(capture, window, row, 3, &none_red, &none_green, &none_blue);
        paint_ok = ansi_seen && cube_seen && rgb_seen && none_seen &&
                   Near(ansi_red, 128, 6) && Near(ansi_green, 0, 6) && Near(ansi_blue, 0, 6) &&
                   Near(cube_red, 255, 6) && Near(cube_green, 135, 6) && Near(cube_blue, 0, 6) &&
                   Near(rgb_red, 60, 6) && Near(rgb_green, 120, 6) && Near(rgb_blue, 200, 6) &&
                   Near(none_red, 16, 8) && Near(none_green, 18, 8) && Near(none_blue, 22, 8);
    }
    ReleaseCapture(capture);

    // P3-04b-1 fix: the cell background must stay below the selection overlay.
    // Selecting the ANSI-red cell must blend the selection colour on top
    // (66/128/214 at 62% over 128/0/0), not hide it behind an opaque fill.
    bool selection_ok = false;
    int sel_red = -1;
    int sel_green = -1;
    int sel_blue = -1;
    if (captured) {
        sutty::SelectionSpan span;
        span.row = row;
        span.first_column = 5;
        span.column_count = 1;
        window.set_selection_spans_for_testing({span});
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            InvalidateRect(hwnd, nullptr, FALSE);
            UpdateWindow(hwnd);
        }
        Capture selection_capture{};
        if (CaptureClient(hwnd, selection_capture)) {
            const bool seen = CellCenterColor(
                selection_capture, window, row, 5, &sel_red, &sel_green,
                &sel_blue);
            selection_ok =
                seen && Near(sel_red, 90, 8) && Near(sel_green, 79, 8) &&
                Near(sel_blue, 133, 8);
            ReleaseCapture(selection_capture);
        }
    }

    // P3-04b-2: cell-level SGR 7 swaps fg/bg; DECSCNM only swaps defaults.
    // Text-free cells make the resolved background the pixel under test.
    bool reverse_ok = false;
    bool global_ok = false;
    int rev_red = -1;
    int rev_green = -1;
    int rev_blue = -1;
    int glb_red = -1;
    int glb_green = -1;
    int glb_blue = -1;
    auto clear_row = [&](ScreenSnapshot& target) {
        for (auto& cell : target.lines[row].cells) {
            cell.style = sutty::terminal::CellStyle{};
            cell.cluster.clear();
        }
    };
    if (captured) {
        ScreenSnapshot reverse_snapshot = snapshot;
        clear_row(reverse_snapshot);
        auto set_style = [&](unsigned column, sutty::terminal::Color fg,
                             sutty::terminal::Color bg, bool reverse) {
            auto& style = reverse_snapshot.lines[row].cells[column].style;
            style.foreground = fg;
            style.background = bg;
            style.reverse = reverse;
        };
        set_style(5, indexed(15), indexed(1), true);   // -> white bg
        set_style(6, default_fg, indexed(4), true);    // -> default fg bg
        set_style(7, indexed(2), default_bg, true);    // -> green bg
        set_style(8, indexed(1), indexed(15), true);   // -> red bg

        sutty::terminal::TerminalError reverse_error;
        const bool reverse_set =
            window.SetScreenSnapshot(reverse_snapshot, &reverse_error);
        bool reverse_pixels = false;
        if (reverse_set) {
            const auto& text = window.text_snapshot_for_testing();
            bool cells_ok = text.rows.size() > row &&
                            text.rows[row].cells.size() >= 9;
            if (cells_ok) {
                const auto& cell5 = text.rows[row].cells[5];
                const auto& cell6 = text.rows[row].cells[6];
                const auto& cell7 = text.rows[row].cells[7];
                const auto& cell8 = text.rows[row].cells[8];
                ColorChannelMatches("rev.fg5.r", cell5.color.r, 128, &cells_ok);
                ColorChannelMatches("rev.bg5.set", cell5.background_set ? 1.0f : 0.0f, 255, &cells_ok);
                ColorChannelMatches("rev.bg5.r", cell5.background.r, 255, &cells_ok);
                ColorChannelMatches("rev.bg6.g", cell6.background.g, 231, &cells_ok);
                ColorChannelMatches("rev.fg7.r", cell7.color.r, 16, &cells_ok);
                ColorChannelMatches("rev.bg7.g", cell7.background.g, 128, &cells_ok);
                ColorChannelMatches("rev.bg8.r", cell8.background.r, 128, &cells_ok);
                ColorChannelMatches("rev.fg8.r", cell8.color.r, 255, &cells_ok);
            }
            for (unsigned attempt = 0; attempt < 3; ++attempt) {
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateWindow(hwnd);
            }
            Capture reverse_capture{};
            if (CaptureClient(hwnd, reverse_capture)) {
                int r = -1, g = -1, b = -1;
                const bool white = CellCenterColor(
                    reverse_capture, window, row, 5, &rev_red, &rev_green, &rev_blue);
                const bool white_ok = white && Near(rev_red, 255, 4) &&
                                      Near(rev_green, 255, 4) && Near(rev_blue, 255, 4);
                const bool fg_bg = CellCenterColor(
                    reverse_capture, window, row, 6, &r, &g, &b);
                const bool fg_bg_ok = fg_bg && Near(r, 226, 4) &&
                                      Near(g, 231, 4) && Near(b, 238, 4);
                const bool green = CellCenterColor(
                    reverse_capture, window, row, 7, &r, &g, &b);
                const bool green_ok = green && Near(r, 0, 4) && Near(g, 128, 4) &&
                                      Near(b, 0, 4);
                const bool red = CellCenterColor(
                    reverse_capture, window, row, 8, &r, &g, &b);
                const bool red_ok = red && Near(r, 128, 4) && Near(g, 0, 4) &&
                                    Near(b, 0, 4);
                reverse_pixels = white_ok && fg_bg_ok && green_ok && red_ok;
                ReleaseCapture(reverse_capture);
            }
            reverse_ok = cells_ok && reverse_pixels;
        }

        ScreenSnapshot global_snapshot = snapshot;
        clear_row(global_snapshot);
        global_snapshot.reverse = true;
        auto set_global = [&](unsigned column, sutty::terminal::Color fg,
                              sutty::terminal::Color bg, bool reverse) {
            auto& style = global_snapshot.lines[row].cells[column].style;
            style.foreground = fg;
            style.background = bg;
            style.reverse = reverse;
        };
        set_global(5, indexed(15), indexed(1), false);  // explicit stays red
        set_global(6, default_fg, default_bg, false);   // default bg fills 226
        set_global(7, default_fg, indexed(4), false);   // fg becomes canvas
        set_global(8, default_fg, default_bg, true);    // reverse+global cancels
        sutty::terminal::TerminalError global_error;
        const bool global_set =
            window.SetScreenSnapshot(global_snapshot, &global_error);
        bool global_pixels = false;
        if (global_set) {
            const auto& text = window.text_snapshot_for_testing();
            bool cells_ok = text.rows.size() > row &&
                            text.rows[row].cells.size() >= 9;
            if (cells_ok) {
                const auto& cell5 = text.rows[row].cells[5];
                const auto& cell6 = text.rows[row].cells[6];
                const auto& cell7 = text.rows[row].cells[7];
                const auto& cell8 = text.rows[row].cells[8];
                ColorChannelMatches("glb.bg5.r", cell5.background.r, 128, &cells_ok);
                ColorChannelMatches("glb.bg6.set", cell6.background_set ? 1.0f : 0.0f, 255, &cells_ok);
                ColorChannelMatches("glb.bg6.r", cell6.background.r, 226, &cells_ok);
                ColorChannelMatches("glb.fg7.r", cell7.color.r, 16, &cells_ok);
                ColorChannelMatches("glb.bg7.b", cell7.background.b, 255, &cells_ok);
                if (cell8.background_set) {
                    std::printf("FAIL glb.bg8.set actual=1 expected=0\n");
                    cells_ok = false;
                }
                ColorChannelMatches("glb.fg8.r", cell8.color.r, 226, &cells_ok);
            }
            for (unsigned attempt = 0; attempt < 3; ++attempt) {
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateWindow(hwnd);
            }
            Capture global_capture{};
            if (CaptureClient(hwnd, global_capture)) {
                int r = -1, g = -1, b = -1;
                const bool red = CellCenterColor(
                    global_capture, window, row, 5, &glb_red, &glb_green, &glb_blue);
                const bool red_ok = red && Near(glb_red, 128, 4) &&
                                    Near(glb_green, 0, 4) && Near(glb_blue, 0, 4);
                const bool fg_bg = CellCenterColor(
                    global_capture, window, row, 6, &r, &g, &b);
                const bool fg_bg_ok = fg_bg && Near(r, 226, 4) &&
                                      Near(g, 231, 4) && Near(b, 238, 4);
                const bool blue = CellCenterColor(
                    global_capture, window, row, 7, &r, &g, &b);
                const bool blue_ok = blue && Near(r, 59, 4) && Near(g, 120, 4) &&
                                     Near(b, 255, 4);
                const bool canvas = CellCenterColor(
                    global_capture, window, row, 8, &r, &g, &b);
                const bool canvas_ok = canvas && Near(r, 16, 4) &&
                                       Near(g, 18, 4) && Near(b, 22, 4);
                global_pixels = red_ok && fg_bg_ok && blue_ok && canvas_ok;
                ReleaseCapture(global_capture);
            }
            global_ok = cells_ok && global_pixels;
        }
    }

    // P3-05: forcing the system high-contrast bit must switch the D2D canvas
    // from sutty's dark palette to the system COLOR_WINDOW role. The cell at
    // row 1 / column 8 is default-ink and text-free, so the sampled pixel is
    // the canvas itself rather than a glyph blend.
    bool contrast_ok = false;
    int contrast_red = -1;
    int contrast_green = -1;
    int contrast_blue = -1;
    {
        window.set_high_contrast_for_testing(true);
        sutty::terminal::TerminalError contrast_error;
        const bool contrast_set =
            window.SetScreenSnapshot(snapshot, &contrast_error);
        bool ink_repaired = false;
        if (contrast_set) {
            const auto& text = window.text_snapshot_for_testing();
            if (text.rows.size() > row && text.rows[row].cells.size() > 9) {
                const auto& ink = text.rows[row].cells[9].color;
                ink_repaired =
                    (ink.r < 0.01f && ink.g < 0.01f && ink.b < 0.01f) ||
                    (ink.r > 0.99f && ink.g > 0.99f && ink.b > 0.99f);
            }
        }
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            InvalidateRect(hwnd, nullptr, FALSE);
            UpdateWindow(hwnd);
        }
        Capture contrast_capture{};
        if (CaptureClient(hwnd, contrast_capture)) {
            const bool sampled = CellCenterColor(
                contrast_capture, window, row, 8, &contrast_red,
                &contrast_green, &contrast_blue);
            const COLORREF system_canvas = GetSysColor(COLOR_WINDOW);
            const bool palette_ok =
                window.high_contrast_canvas_for_testing() == system_canvas &&
                window.high_contrast_default_ink_for_testing() ==
                    GetSysColor(COLOR_WINDOWTEXT) &&
                window.high_contrast_tab_for_testing() ==
                    GetSysColor(COLOR_HIGHLIGHT) &&
                window.high_contrast_status_for_testing() ==
                    GetSysColor(COLOR_BTNFACE);
            contrast_ok =
                contrast_set && ink_repaired && sampled && palette_ok &&
                Near(contrast_red, GetRValue(system_canvas), 4) &&
                Near(contrast_green, GetGValue(system_canvas), 4) &&
                Near(contrast_blue, GetBValue(system_canvas), 4);
            ReleaseCapture(contrast_capture);
        }
        window.set_high_contrast_for_testing(false);
    }

    const bool d2d_ready = window.d2d_ready();
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    // GDI fallback: the same snapshot must paint the same cell backgrounds.
    // D2D is disabled on this window, so PaintGdiBackgrounds is the only path
    // that can produce these pixels.
    bool gdi_ok = false;
    bool gdi_paint = false;
    bool gdi_contrast_ok = false;
    int gdi_red = -1;
    int gdi_green = -1;
    int gdi_blue = -1;
    {
        sutty::AppWindow gdi_window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96},
            false);
        if (gdi_window.Create(SW_HIDE)) {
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
            ShowWindow(gdi_hwnd, SW_SHOW);
            BringWindowToTop(gdi_hwnd);
            SetForegroundWindow(gdi_hwnd);
            const bool grid_same = gdi_window.grid_rows() == rows &&
                                   gdi_window.grid_columns() == columns;
            sutty::terminal::TerminalError gdi_error;
            const bool gdi_set =
                grid_same && gdi_window.SetScreenSnapshot(snapshot, &gdi_error);
            gdi_window.set_cursor_visible_for_testing(false);
            for (unsigned attempt = 0; attempt < 3; ++attempt) {
                InvalidateRect(gdi_hwnd, nullptr, FALSE);
                UpdateWindow(gdi_hwnd);
            }
            Capture gdi_capture{};
            if (gdi_set && !gdi_window.d2d_ready() &&
                CaptureClient(gdi_hwnd, gdi_capture)) {
                int red = -1;
                int green = -1;
                int blue = -1;
                const bool ansi_seen_gdi = CellCenterColor(
                    gdi_capture, gdi_window, row, 5, &gdi_red, &gdi_green,
                    &gdi_blue);
                const bool cube_seen_gdi = CellCenterColor(
                    gdi_capture, gdi_window, row, 6, &red, &green, &blue);
                const int gdi_cube_red = red;
                const int gdi_cube_green = green;
                const int gdi_cube_blue = blue;
                const bool rgb_seen_gdi = CellCenterColor(
                    gdi_capture, gdi_window, row, 7, &red, &green, &blue);
                gdi_paint =
                    ansi_seen_gdi && cube_seen_gdi && rgb_seen_gdi &&
                    Near(gdi_red, 128, 3) && Near(gdi_green, 0, 3) &&
                    Near(gdi_blue, 0, 3) && Near(gdi_cube_red, 255, 3) &&
                    Near(gdi_cube_green, 135, 3) &&
                    Near(gdi_cube_blue, 0, 3) && Near(red, 60, 3) &&
                    Near(green, 120, 3) && Near(blue, 200, 3);
                ReleaseCapture(gdi_capture);
            }
            // P3-05 GDI fallback: the same high-contrast canvas role must
            // replace the dark canvas even when D2D is unavailable.
            gdi_window.set_high_contrast_for_testing(true);
            for (unsigned attempt = 0; attempt < 3; ++attempt) {
                InvalidateRect(gdi_hwnd, nullptr, FALSE);
                UpdateWindow(gdi_hwnd);
            }
            Capture gdi_contrast_capture{};
            if (CaptureClient(gdi_hwnd, gdi_contrast_capture)) {
                int red = -1;
                int green = -1;
                int blue = -1;
                const bool sampled = CellCenterColor(
                    gdi_contrast_capture, gdi_window, row, 8, &red, &green,
                    &blue);
                const COLORREF system_canvas = GetSysColor(COLOR_WINDOW);
                gdi_contrast_ok =
                    sampled &&
                    Near(red, GetRValue(system_canvas), 4) &&
                    Near(green, GetGValue(system_canvas), 4) &&
                    Near(blue, GetBValue(system_canvas), 4);
                ReleaseCapture(gdi_contrast_capture);
            }
            gdi_window.set_high_contrast_for_testing(false);
            PostMessageW(gdi_hwnd, WM_CLOSE, 0, 0);
            const int gdi_result = gdi_window.RunMessageLoop();
            gdi_ok = gdi_set && IsWindow(gdi_hwnd) == FALSE && gdi_result == 0;
        }
    }

    const bool pass = set_ok && convert_ok && captured && paint_ok &&
                      selection_ok && reverse_ok && global_ok && gdi_ok &&
                      gdi_paint && gdi_contrast_ok && d2d_ready && closed &&
                      contrast_ok;
    std::printf(
        "app_window_background set=%d convert=%d d2d=%d capture=%d paint=%d "
        "selection=%d sel=%d/%d/%d "
        "reverse=%d rev=%d/%d/%d global=%d glb=%d/%d/%d "
        "gdi=%d gdi_paint=%d gdi_contrast=%d gdi_ansi=%d/%d/%d "
        "contrast=%d contrast_px=%d/%d/%d "
        "ansi=%d/%d/%d cube=%d/%d/%d rgb=%d/%d/%d canvas=%d/%d/%d "
        "close=%d exit=%d\n",
        set_ok ? 1 : 0,
        convert_ok ? 1 : 0,
        d2d_ready ? 1 : 0,
        captured ? 1 : 0,
        paint_ok ? 1 : 0,
        selection_ok ? 1 : 0,
        sel_red,
        sel_green,
        sel_blue,
        reverse_ok ? 1 : 0,
        rev_red,
        rev_green,
        rev_blue,
        global_ok ? 1 : 0,
        glb_red,
        glb_green,
        glb_blue,
        gdi_ok ? 1 : 0,
        gdi_paint ? 1 : 0,
        gdi_contrast_ok ? 1 : 0,
        gdi_red,
        gdi_green,
        gdi_blue,
        contrast_ok ? 1 : 0,
        contrast_red,
        contrast_green,
        contrast_blue,
        ansi_red,
        ansi_green,
        ansi_blue,
        cube_red,
        cube_green,
        cube_blue,
        rgb_red,
        rgb_green,
        rgb_blue,
        none_red,
        none_green,
        none_blue,
        closed ? 1 : 0,
        pass ? 0 : 1);
    return pass ? 0 : 1;
}
