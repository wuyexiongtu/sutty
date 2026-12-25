// SUT-30 probe: a missing-glyph prompt discovered during a canvas-only paint
// must schedule a status-bar repaint. Without that, the status bar can keep
// showing "STATUS: ready" until an unrelated shell invalidation arrives.
#include "app_window.h"

#include <d2d1.h>
#include <windows.h>

#include <cstdio>
#include <string>
#include <utility>

namespace {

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

void InvalidateAndPaint(HWND hwnd) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
}

bool StatusBarDirty(HWND hwnd, const RECT& status_bar) {
    HRGN region = CreateRectRgn(0, 0, 0, 0);
    if (region == nullptr) {
        return false;
    }
    const int type = GetUpdateRgn(hwnd, region, FALSE);
    const bool dirty =
        type != ERROR && type != NULLREGION &&
        PtInRegion(region, status_bar.left + 1, status_bar.bottom - 2) != FALSE;
    DeleteObject(region);
    return dirty;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, true);
    if (!window.Create(SW_HIDE)) {
        std::printf("window_missing_prompt_invalidate create=failed exit=1\n");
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
    const bool ready = chain_ok && window.d2d_ready() && window.text_chain_ready() &&
                       window.grid_valid();
    window.set_cursor_visible_for_testing(false);

    const D2D1_COLOR_F text_color = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
    constexpr unsigned kRow = 1;
    constexpr unsigned kColumn = 2;

    sutty::render::TextSnapshot missing_snapshot;
    missing_snapshot.rows.resize(window.grid_rows());
    for (sutty::render::TextRow& row : missing_snapshot.rows) {
        row.cells.resize(window.grid_columns());
    }
    PutCluster(
        missing_snapshot,
        kRow,
        kColumn,
        std::wstring(1, static_cast<wchar_t>(0xE0A0)),
        1,
        text_color);
    window.set_text_snapshot_for_testing(std::move(missing_snapshot));
    InvalidateAndPaint(hwnd);
    const bool prompt_visible_after_full_paint =
        window.missing_glyph_prompt_for_testing() &&
        Contains(window.status_text_for_testing(), L"missing glyphs");

    // Return to a clean sample so the status bar has a "ready" frame to keep.
    sutty::render::TextSnapshot normal_snapshot;
    normal_snapshot.rows.resize(window.grid_rows());
    for (sutty::render::TextRow& row : normal_snapshot.rows) {
        row.cells.resize(window.grid_columns());
    }
    window.set_text_snapshot_for_testing(std::move(normal_snapshot));
    InvalidateAndPaint(hwnd);
    const bool prompt_cleared = !window.missing_glyph_prompt_for_testing();

    // Re-introduce the missing glyph, clear the full-window invalidation, then
    // paint only the canvas. The D2D pass discovers the prompt; the status bar
    // is not in the update region unless PaintD2DText schedules it.
    sutty::render::TextSnapshot missing_again;
    missing_again.rows.resize(window.grid_rows());
    for (sutty::render::TextRow& row : missing_again.rows) {
        row.cells.resize(window.grid_columns());
    }
    PutCluster(
        missing_again,
        kRow,
        kColumn,
        std::wstring(1, static_cast<wchar_t>(0xE0A0)),
        1,
        text_color);
    window.set_text_snapshot_for_testing(std::move(missing_again));
    ValidateRect(hwnd, nullptr);
    InvalidateRect(hwnd, &window.layout().canvas, FALSE);
    UpdateWindow(hwnd);

    const bool prompt_after_canvas_paint = window.missing_glyph_prompt_for_testing();
    const RECT status_bar = window.layout().status_bar;
    const bool status_repaint_scheduled = StatusBarDirty(hwnd, status_bar);
    UpdateWindow(hwnd);
    const bool follow_up_drained = !StatusBarDirty(hwnd, status_bar);

    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool pass = ready && prompt_visible_after_full_paint && prompt_cleared &&
                      prompt_after_canvas_paint && status_repaint_scheduled &&
                      follow_up_drained && closed;
    std::printf(
        "window_missing_prompt_invalidate ready=%d prompt_full=%d cleared=%d "
        "prompt_after_canvas=%d status_dirty=%d drained=%d close=%d exit=%d\n",
        ready ? 1 : 0,
        prompt_visible_after_full_paint ? 1 : 0,
        prompt_cleared ? 1 : 0,
        prompt_after_canvas_paint ? 1 : 0,
        status_repaint_scheduled ? 1 : 0,
        follow_up_drained ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
