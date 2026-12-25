// SUT-29 adjacent P2: a failed static-sample rebuild during WM_SIZE must not
// unwind through WindowProc. The window falls back to an invalid grid and
// rebuilds successfully on the next layout pass.
#include "app_window.h"

#include <windows.h>

#include <cstdio>

namespace {

bool SnapshotMatchesGrid(
    const sutty::render::TextSnapshot& snapshot,
    unsigned rows,
    unsigned columns) {
    if (snapshot.rows.size() != rows) {
        return false;
    }
    for (const sutty::render::TextRow& row : snapshot.rows) {
        if (row.cells.size() != columns) {
            return false;
        }
    }
    return true;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!window.Create(SW_HIDE)) {
        std::printf("window_layout_oom create=failed exit=1\n");
        return 1;
    }
    window.layout_for_testing();

    RECT outer{};
    const bool have_rect = GetWindowRect(window.hwnd(), &outer) != FALSE;
    const unsigned layout_before = window.layout_count_for_testing();
    window.FailNextLayoutRebuildForTesting(true);
    const bool resized =
        have_rect &&
        SetWindowPos(
            window.hwnd(),
            nullptr,
            0,
            0,
            outer.right - outer.left + 200,
            outer.bottom - outer.top,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER) != FALSE;

    const bool alive = IsWindow(window.hwnd()) != FALSE;
    const bool layout_ran = window.layout_count_for_testing() > layout_before;
    const bool degraded =
        !window.grid_valid() && window.text_snapshot_for_testing().rows.empty();

    window.layout_for_testing();
    const bool recovered = window.grid_valid() && window.grid_rows() > 0 &&
                           window.grid_columns() > 0;
    const bool snapshot_matches =
        recovered &&
        SnapshotMatchesGrid(
            window.text_snapshot_for_testing(),
            window.grid_rows(),
            window.grid_columns());

    PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(window.hwnd()) == FALSE && result == 0;

    const bool pass = have_rect && resized && alive && layout_ran && degraded &&
                      recovered && snapshot_matches && closed;
    std::printf(
        "window_layout_oom resized=%d alive=%d layout_ran=%d degraded=%d "
        "recovered=%d snapshot=%d close=%d exit=%d\n",
        resized ? 1 : 0,
        alive ? 1 : 0,
        layout_ran ? 1 : 0,
        degraded ? 1 : 0,
        recovered ? 1 : 0,
        snapshot_matches ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);
    return pass ? 0 : 1;
}
