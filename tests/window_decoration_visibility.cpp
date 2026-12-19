#include "app_window.h"
#include "text_chain.h"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

namespace {

constexpr COLORREF kCanvasColor = RGB(16, 18, 22);
constexpr unsigned kColumn = 2;
constexpr unsigned kWidthCells = 4;
constexpr unsigned kUnderlineRow = 1;
constexpr unsigned kStrikeRow = 2;
constexpr unsigned kControlRow = 3;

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
    int foreground = 0;
    bool valid = false;
};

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

    const BYTE background_red = static_cast<BYTE>((kCanvasColor >> 0) & 0xFF);
    const BYTE background_green = static_cast<BYTE>((kCanvasColor >> 8) & 0xFF);
    const BYTE background_blue = static_cast<BYTE>((kCanvasColor >> 16) & 0xFF);

    for (int y = top; y < bottom; ++y) {
        const std::uint32_t* row =
            capture.pixels + static_cast<std::size_t>(y) * capture.width;
        for (int x = left; x < right; ++x) {
            const std::uint32_t pixel = row[x];
            const BYTE red = static_cast<BYTE>((pixel >> 16) & 0xFF);
            const BYTE green = static_cast<BYTE>((pixel >> 8) & 0xFF);
            const BYTE blue = static_cast<BYTE>(pixel & 0xFF);
            ++scan.total;
            if (red == background_red && green == background_green &&
                blue == background_blue) {
                ++scan.background;
            } else {
                ++scan.foreground;
            }
        }
    }
    scan.valid = true;
    return scan;
}

RECT LineBand(
    const sutty::AppWindow& window,
    unsigned row,
    const sutty::render::FontMetrics& metrics,
    bool underline) {
    const int x = static_cast<int>(window.grid_origin_x()) +
                  static_cast<int>(kColumn * window.grid_cell_width());
    const int right = x + static_cast<int>(kWidthCells * window.grid_cell_width());
    const int row_top = static_cast<int>(window.grid_origin_y()) +
                        static_cast<int>(row * window.grid_cell_height());
    const int offset = underline ? metrics.underline_offset : metrics.strikethrough_offset;
    const int top = row_top + metrics.baseline + offset;
    return RECT{x, top - 2, right, top + 6};
}

struct LineScan {
    int foreground = 0;
    int best_y = -1;
    int best_foreground = 0;
};

LineScan ScanLine(
    const Capture& capture,
    const RECT& band) {
    LineScan line{};
    for (int y = band.top; y < band.bottom; ++y) {
        const RECT strip{band.left, y, band.right, y + 1};
        const Scan scan = ScanPixels(capture, strip);
        line.foreground += scan.foreground;
        if (scan.foreground > line.best_foreground) {
            line.best_foreground = scan.foreground;
            line.best_y = y;
        }
    }
    return line;
}

void PutStyledSpace(
    sutty::render::TextSnapshot& snapshot,
    unsigned row,
    unsigned column,
    bool underline,
    bool strikethrough,
    const D2D1_COLOR_F& color) {
    sutty::render::TextCell& cell = snapshot.rows[row].cells[column];
    cell.cluster = L" ";
    cell.width_cells = 1;
    cell.color = color;
    cell.underline = underline;
    cell.strikethrough = strikethrough;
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
        std::printf("window_decoration_visibility create=failed exit=1\n");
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

    sutty::render::TextChain chain;
    sutty::render::FontMetrics metrics;
    const bool metrics_ok =
        chain.Initialize() && chain.ComputeMetrics(12.0f, 96, &metrics) &&
        metrics.valid;

    const D2D1_COLOR_F text_color = D2D1::ColorF(226.0f / 255.0f,
                                                  231.0f / 255.0f,
                                                  238.0f / 255.0f,
                                                  1.0f);
    sutty::render::TextSnapshot snapshot;
    snapshot.rows.resize(window.grid_rows());
    for (sutty::render::TextRow& row : snapshot.rows) {
        row.cells.resize(window.grid_columns());
    }
    for (unsigned i = 0; i < kWidthCells; ++i) {
        PutStyledSpace(snapshot, kUnderlineRow, kColumn + i, true, false, text_color);
        PutStyledSpace(snapshot, kStrikeRow, kColumn + i, false, true, text_color);
        PutStyledSpace(snapshot, kControlRow, kColumn + i, false, false, text_color);
    }
    window.set_text_snapshot_for_testing(std::move(snapshot));
    window.set_cursor_visible_for_testing(false);
    InvalidateAndPaint(hwnd);

    Capture visible{};
    const bool captured = CaptureClient(hwnd, visible);
    LineScan underline;
    LineScan strike;
    LineScan control;
    if (captured && metrics_ok) {
        underline = ScanLine(visible, LineBand(window, kUnderlineRow, metrics, true));
        strike = ScanLine(visible, LineBand(window, kStrikeRow, metrics, false));
        control = ScanLine(visible, LineBand(window, kControlRow, metrics, true));
    }
    ReleaseCapture(visible);

    const int minimum_line_pixels =
        static_cast<int>(kWidthCells * window.grid_cell_width() / 2);
    const int underline_top =
        static_cast<int>(window.grid_origin_y()) +
        static_cast<int>(kUnderlineRow * window.grid_cell_height()) +
        metrics.baseline + metrics.underline_offset;
    const int strike_top =
        static_cast<int>(window.grid_origin_y()) +
        static_cast<int>(kStrikeRow * window.grid_cell_height()) +
        metrics.baseline + metrics.strikethrough_offset;
    const bool captured_ok = captured;
    const bool metrics_valid =
        metrics_ok && metrics.underline_thickness >= 1 &&
        metrics.strikethrough_thickness >= 1;
    const bool underline_ok =
        underline.foreground >= minimum_line_pixels &&
        underline.best_y >= underline_top - 1 &&
        underline.best_y <= underline_top + static_cast<int>(metrics.underline_thickness) + 1;
    const bool strike_ok =
        strike.foreground >= minimum_line_pixels &&
        strike.best_y >= strike_top - 1 &&
        strike.best_y <= strike_top + static_cast<int>(metrics.strikethrough_thickness) + 1;
    const bool control_ok = control.foreground == 0;
    const bool d2d_ready = window.d2d_ready();

    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool pass = d2d_ready && captured_ok && metrics_valid && underline_ok &&
                      strike_ok && control_ok && closed;

    std::printf(
        "window_decoration_visibility d2d=%d capture=%d underline=%d "
        "underline_y=%d strike=%d strike_y=%d control=%d close=%d exit=%d\n",
        d2d_ready ? 1 : 0,
        captured_ok ? 1 : 0,
        underline.foreground,
        underline.best_y,
        strike.foreground,
        strike.best_y,
        control.foreground,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
