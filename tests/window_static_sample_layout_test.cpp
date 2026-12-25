// SUT-29: an unchanged layout pass must not replace the current snapshot, while
// a real grid change must still rebuild it as a blank, grid-sized snapshot.
#include "app_window.h"

#include <windows.h>

#include <cstdio>
#include <utility>

namespace {

bool HasSentinel(const sutty::render::TextSnapshot& snapshot) {
    return snapshot.rows.size() > 1 && snapshot.rows[1].cells.size() > 1 &&
           snapshot.rows[1].cells[1].cluster == L"X";
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!window.Create(SW_HIDE)) {
        std::printf("window_static_sample_layout create=failed exit=1\n");
        return 1;
    }
    window.layout_for_testing();

    if (!window.grid_valid() || window.grid_rows() < 2 || window.grid_columns() < 2) {
        std::printf("window_static_sample_layout grid=invalid exit=1\n");
        return 1;
    }

    sutty::render::TextSnapshot snapshot;
    snapshot.rows.resize(window.grid_rows());
    for (sutty::render::TextRow& row : snapshot.rows) {
        row.cells.resize(window.grid_columns());
    }
    snapshot.rows[1].cells[1].cluster = L"X";
    snapshot.rows[1].cells[1].width_cells = 1;
    window.set_text_snapshot_for_testing(std::move(snapshot));

    const unsigned layout_before = window.layout_count_for_testing();
    const bool injected = HasSentinel(window.text_snapshot_for_testing());
    window.layout_for_testing();
    const bool layout_ran = window.layout_count_for_testing() == layout_before + 1;
    const bool preserved = HasSentinel(window.text_snapshot_for_testing());

    RECT outer{};
    const bool have_rect = GetWindowRect(window.hwnd(), &outer) != FALSE;
    const int old_columns = static_cast<int>(window.grid_columns());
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
    const bool grid_grew = static_cast<int>(window.grid_columns()) > old_columns;
    const sutty::render::TextSnapshot& rebuilt = window.text_snapshot_for_testing();
    bool rebuilt_blank = rebuilt.rows.size() == window.grid_rows();
    for (const sutty::render::TextRow& row : rebuilt.rows) {
        if (row.cells.size() != window.grid_columns()) {
            rebuilt_blank = false;
            break;
        }
        for (const sutty::render::TextCell& cell : row.cells) {
            if (!cell.cluster.empty()) {
                rebuilt_blank = false;
                break;
            }
        }
        if (!rebuilt_blank) {
            break;
        }
    }

    PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(window.hwnd()) == FALSE && result == 0;

    const bool pass = window.grid_valid() && injected && layout_ran && preserved &&
                      resized && grid_grew && rebuilt_blank && closed;
    std::printf(
        "window_static_sample_layout injected=%d layout_ran=%d preserved=%d "
        "resized=%d columns=%d->%d rebuilt_blank=%d close=%d exit=%d\n",
        injected ? 1 : 0,
        layout_ran ? 1 : 0,
        preserved ? 1 : 0,
        resized ? 1 : 0,
        old_columns,
        static_cast<int>(window.grid_columns()),
        rebuilt_blank ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
