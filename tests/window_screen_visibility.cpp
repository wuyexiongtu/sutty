#include "app_window.h"
#include "screen_model.h"
#include "terminal_types.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace {

constexpr int kMinimumTextPixels = 4;
constexpr int kMinimumWidePixels = 8;
constexpr int kMinimumCursorFillPixels = 10;
constexpr int kMinimumCursorTextPixels = 4;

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
            if (red >= 65 && red <= 75 && green >= 135 && green <= 145 &&
                blue >= 205 && blue <= 215) {
                ++scan.fill;
            }
            if (red + green + blue < 220) {
                ++scan.dark;
            }
            if (red + green + blue > 300) {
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

void InvalidateAndPaint(HWND hwnd) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
}

bool CheckTextCell(
    const sutty::render::TextSnapshot& snapshot,
    unsigned row,
    unsigned column,
    const wchar_t* cluster) {
    if (row >= snapshot.rows.size() || column >= snapshot.rows[row].cells.size()) {
        return false;
    }
    return snapshot.rows[row].cells[column].cluster == cluster;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96});
    if (!window.Create(SW_HIDE)) {
        std::printf("window_screen_visibility create=failed exit=1\n");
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

    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();
    const bool grid_ok = rows > 2 && columns > 10;
    const bool blank_fallback = [&window, rows, columns, grid_ok]() {
        if (!grid_ok || window.has_screen_snapshot_for_testing()) {
            return false;
        }
        const sutty::render::TextSnapshot& snapshot = window.text_snapshot_for_testing();
        if (snapshot.rows.size() != rows) {
            return false;
        }
        for (const sutty::render::TextRow& row : snapshot.rows) {
            if (row.cells.size() != columns) {
                return false;
            }
            for (const sutty::render::TextCell& cell : row.cells) {
                if (!cell.cluster.empty()) {
                    return false;
                }
            }
        }
        return true;
    }();

    sutty::terminal::ScreenModel model(rows, columns);
    sutty::terminal::TerminalError feed_error;
    const bool fed = model.Feed(
                         "\x1b[1mS\x1b[38;5;196mUTTY\x1b[0m\r\nM\b\r\n\xE4\xB8\xAD"
                         "\x1b[4;1H\x1b[8mX\x1b[0m\x1b[4mU\x1b[0m"
                         "\x1b[9mK\x1b[0m\x1b[3mI\x1b[0m"
                         "\x1b[2;1H",
                         &feed_error) &&
                     feed_error.ok();

    sutty::terminal::ScreenSnapshot snapshot;
    sutty::terminal::TerminalError snapshot_error;
    const bool snapshot_ok =
        model.Snapshot(&snapshot, &snapshot_error) && snapshot_error.ok();

    sutty::terminal::TerminalError set_error;
    const bool set_ok = window.SetScreenSnapshot(snapshot, &set_error);
    const bool external_active = window.has_screen_snapshot_for_testing();
    const auto& text = window.text_snapshot_for_testing();
    const bool text_shape =
        text.rows.size() == rows &&
        text.rows[0].cells.size() == columns &&
        text.rows[1].cells.size() == columns &&
        text.rows[2].cells.size() == columns;
    const bool text_ok =
        text_shape &&
        CheckTextCell(text, 0, 0, L"S") &&
        text.rows[0].cells[0].bold &&
        text.rows[0].cells[1].color.r > 0.9f &&
        text.rows[0].cells[1].color.g < 0.1f &&
        text.rows[0].cells[1].color.b < 0.1f &&
        CheckTextCell(text, 1, 0, L"M") &&
        CheckTextCell(text, 2, 0, L"\u4E2D") &&
        text.rows[2].cells[0].width_cells == 2 &&
        text.rows[2].cells[1].width_cells == 0 &&
        text.rows[2].cells[1].cluster.empty() &&
        text.rows.size() > 3 &&
        text.rows[3].cells.size() > 3 &&
        text.rows[3].cells[0].cluster.empty() &&
        text.rows[3].cells[1].underline &&
        text.rows[3].cells[2].strikethrough &&
        text.rows[3].cells[3].italic;
    const bool cursor_ok =
        window.cursor_row() == 1 && window.cursor_column() == 0 &&
        window.cursor_visible();

    // A size mismatch must be rejected without replacing the accepted frame.
    sutty::terminal::ScreenSnapshot mismatched = snapshot;
    mismatched.cols += 1;
    sutty::terminal::TerminalError mismatch_error;
    const bool mismatch_rejected =
        !window.SetScreenSnapshot(mismatched, &mismatch_error) &&
        mismatch_error.code == sutty::terminal::TerminalErrorCode::kInvalidArgument &&
        window.has_screen_snapshot_for_testing() &&
        CheckTextCell(window.text_snapshot_for_testing(), 0, 0, L"S") &&
        window.cursor_row() == 1 && window.cursor_column() == 0;

    InvalidateAndPaint(hwnd);
    Capture visible{};
    const bool captured = CaptureClient(hwnd, visible);
    const Scan text_scan = captured
                               ? ScanPixels(visible, Inset(CellArea(window, 0, 0, 1), 2, 2))
                               : Scan{};
    const Scan wide_scan = captured
                               ? ScanPixels(visible, Inset(CellArea(window, 2, 0, 2), 2, 2))
                               : Scan{};
    const Scan cursor_scan = captured
                                 ? ScanPixels(
                                       visible, Inset(CellArea(window, 1, 0, 1), 2, 2))
                                 : Scan{};
    const Scan conceal_scan = captured
                                  ? ScanPixels(
                                        visible, Inset(CellArea(window, 3, 0, 1), 2, 2))
                                  : Scan{};
    const Scan styled_scan = captured
                                 ? ScanPixels(
                                       visible, Inset(CellArea(window, 3, 1, 1), 2, 2))
                                 : Scan{};
    ReleaseCapture(visible);

    sutty::terminal::ScreenSnapshot hidden_cursor = snapshot;
    hidden_cursor.cursor.visible = false;
    sutty::terminal::TerminalError hidden_error;
    const bool hidden_cursor_ok =
        window.SetScreenSnapshot(hidden_cursor, &hidden_error) &&
        hidden_error.ok() && !window.cursor_visible();

    const bool visible_ok =
        text_scan.bright >= kMinimumTextPixels &&
        wide_scan.bright >= kMinimumWidePixels &&
        cursor_scan.fill >= kMinimumCursorFillPixels &&
        cursor_scan.dark >= kMinimumCursorTextPixels &&
        conceal_scan.bright == 0 && styled_scan.bright >= kMinimumTextPixels;

    const bool d2d_ready = window.d2d_ready();
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool pass = grid_ok && blank_fallback && fed && snapshot_ok &&
                      set_ok && set_error.ok() && external_active && text_ok &&
                      cursor_ok && mismatch_rejected && captured && visible_ok &&
                      hidden_cursor_ok && d2d_ready && closed;

    std::printf(
        "window_screen_visibility d2d=%d grid=%ux%u blank=%d set=%d "
        "text=%d cursor=%d hidden_cursor=%d mismatch=%d capture=%d "
        "text_pixels=%d wide_pixels=%d cursor_fill=%d cursor_dark=%d "
        "conceal_pixels=%d styled_pixels=%d "
        "close=%d exit=%d\n",
        d2d_ready ? 1 : 0,
        rows,
        columns,
        blank_fallback ? 1 : 0,
        set_ok ? 1 : 0,
        text_ok ? 1 : 0,
        cursor_ok ? 1 : 0,
        hidden_cursor_ok ? 1 : 0,
        mismatch_rejected ? 1 : 0,
        captured ? 1 : 0,
        text_scan.bright,
        wide_scan.bright,
        cursor_scan.fill,
        cursor_scan.dark,
        conceal_scan.bright,
        styled_scan.bright,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
