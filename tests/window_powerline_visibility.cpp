// P1-04d-2: proves the Powerline PUA path draws a hollow tofu box and raises
// the one-time status-bar prompt, while normal ASCII/CJK text stays visible.
// The test chain has Latin/CJK fallbacks but deliberately no Nerd Font, so the
// PUA result does not depend on whether a Powerline font is installed.
#include "app_window.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

namespace {

constexpr COLORREF kCanvasColor = RGB(16, 18, 22);
constexpr int kMinimumTextPixels = 4;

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

RECT CenterArea(const RECT& cell) {
    const int inset_x = std::max(2, static_cast<int>(cell.right - cell.left) / 3);
    const int inset_y = std::max(2, static_cast<int>(cell.bottom - cell.top) / 3);
    return RECT{
        cell.left + inset_x,
        cell.top + inset_y,
        cell.right - inset_x,
        cell.bottom - inset_y};
}

void InvalidateAndPaint(HWND hwnd) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
}

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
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

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96});
    if (!window.Create(SW_HIDE)) {
        std::printf("window_powerline_visibility create=failed exit=1\n");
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

    const bool chain_ok =
        window.set_text_chain_families_for_testing({L"Consolas", L"Microsoft YaHei"});
    const bool chain_ready = window.text_chain_ready() && window.grid_valid();

    const D2D1_COLOR_F text_color = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
    constexpr unsigned kPowerlineRow = 1;
    constexpr unsigned kPowerlineColumn = 2;
    constexpr unsigned kAsciiRow = 2;
    constexpr unsigned kAsciiColumn = 2;
    constexpr unsigned kCjkRow = 3;
    constexpr unsigned kCjkColumn = 2;

    sutty::render::TextSnapshot missing_snapshot;
    missing_snapshot.rows.resize(window.grid_rows());
    for (sutty::render::TextRow& row : missing_snapshot.rows) {
        row.cells.resize(window.grid_columns());
    }
    PutCluster(
        missing_snapshot,
        kPowerlineRow,
        kPowerlineColumn,
        std::wstring(1, static_cast<wchar_t>(0xE0A0)),
        1,
        text_color);
    PutCluster(missing_snapshot, kAsciiRow, kAsciiColumn, L"A", 1, text_color);
    PutCluster(missing_snapshot, kCjkRow, kCjkColumn, L"中", 2, text_color);
    window.set_text_snapshot_for_testing(std::move(missing_snapshot));
    window.set_cursor_visible_for_testing(false);
    InvalidateAndPaint(hwnd);

    Capture missing{};
    const bool missing_captured = CaptureClient(hwnd, missing);
    const RECT powerline_cell =
        CellArea(window, kPowerlineRow, kPowerlineColumn, 1);
    const Scan tofu =
        missing_captured ? ScanPixels(missing, powerline_cell) : Scan{};
    const Scan ascii =
        missing_captured
            ? ScanPixels(missing, CellArea(window, kAsciiRow, kAsciiColumn, 1))
            : Scan{};
    const Scan cjk =
        missing_captured
            ? ScanPixels(missing, CellArea(window, kCjkRow, kCjkColumn, 2))
            : Scan{};
    const int tofu_center =
        missing_captured ? ScanPixels(missing, CenterArea(powerline_cell)).foreground : -1;
    ReleaseCapture(missing);

    const std::wstring missing_status = window.status_text_for_testing();
    const bool prompt_ok =
        window.missing_glyph_prompt_for_testing() &&
        Contains(missing_status, L"missing glyphs") &&
        Contains(missing_status, L"font=12pt");
    const bool tofu_ok = tofu.foreground >= kMinimumTextPixels && tofu_center == 0;
    const bool normal_text_ok =
        ascii.foreground >= kMinimumTextPixels &&
        cjk.foreground >= kMinimumTextPixels;

    // Replacing the sample clears the pending prompt; a frame with no missing
    // glyphs must not keep the warning visible.
    sutty::render::TextSnapshot normal_snapshot;
    normal_snapshot.rows.resize(window.grid_rows());
    for (sutty::render::TextRow& row : normal_snapshot.rows) {
        row.cells.resize(window.grid_columns());
    }
    PutCluster(normal_snapshot, kAsciiRow, kAsciiColumn, L"A", 1, text_color);
    PutCluster(normal_snapshot, kCjkRow, kCjkColumn, L"中", 2, text_color);
    window.set_text_snapshot_for_testing(std::move(normal_snapshot));
    InvalidateAndPaint(hwnd);
    const bool no_prompt_ok =
        !window.missing_glyph_prompt_for_testing() &&
        !Contains(window.status_text_for_testing(), L"missing glyphs");

    const bool restore_ok =
        window.set_text_chain_families_for_testing(sutty::render::TextChain::DefaultFamilies());
    window.set_font_size_for_testing(sutty::render::kDefaultFontSizePoints);
    InvalidateAndPaint(hwnd);
    const bool restored_visible =
        restore_ok && window.d2d_ready() && window.text_chain_ready() && window.grid_valid();

    const bool d2d_ready = window.d2d_ready();
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool pass =
        d2d_ready && chain_ok && chain_ready && missing_captured && tofu_ok &&
        normal_text_ok && prompt_ok && no_prompt_ok && restored_visible && closed;

    std::printf(
        "window_powerline_visibility d2d=%d chain=%d tofu=%d tofu_center=%d "
        "ascii=%d cjk=%d prompt=%d no_prompt=%d restore=%d close=%d exit=%d\n",
        d2d_ready ? 1 : 0,
        (chain_ok && chain_ready) ? 1 : 0,
        tofu.foreground,
        tofu_center,
        ascii.foreground,
        cjk.foreground,
        prompt_ok ? 1 : 0,
        no_prompt_ok ? 1 : 0,
        restored_visible ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
