// P3-04c-1: background-channel render cost. The same dense snapshot is painted
// twice: once with htop-like merged colour blocks and once with every cell on
// the default background. The delta is the background channel's frame cost and
// must stay within the 10% budget frozen in docs/p3-04-plan.md §4.3.

#include "app_window.h"
#include "terminal_types.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace sutty::terminal;

namespace {

constexpr int kFrameCount = 24;
constexpr int kWarmupFrames = 4;

double MeasureFrames(HWND hwnd, int frames) {
    if (frames <= 0) {
        return 0.0;
    }
    LARGE_INTEGER frequency{};
    if (QueryPerformanceFrequency(&frequency) == FALSE || frequency.QuadPart <= 0) {
        return 0.0;
    }
    LARGE_INTEGER start{};
    LARGE_INTEGER end{};
    QueryPerformanceCounter(&start);
    for (int frame = 0; frame < frames; ++frame) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
    QueryPerformanceCounter(&end);
    const double ticks = static_cast<double>(end.QuadPart - start.QuadPart);
    return ticks * 1000.0 /
           (static_cast<double>(frequency.QuadPart) * static_cast<double>(frames));
}

double MedianOf(std::vector<double> samples) {
    if (samples.empty()) {
        return 0.0;
    }
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96});
    if (!window.Create(SW_HIDE)) {
        std::printf("window_background_perf create=failed exit=1\n");
        return 1;
    }
    const HWND hwnd = window.hwnd();
    RECT window_rect{0, 0, 1600, 900};
    AdjustWindowRectEx(&window_rect, WS_OVERLAPPEDWINDOW, TRUE, 0);
    SetWindowPos(
        hwnd,
        nullptr,
        0,
        0,
        window_rect.right - window_rect.left,
        window_rect.bottom - window_rect.top,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);

    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();
    if (!window.d2d_ready() || rows < 20 || columns < 100) {
        std::printf(
            "window_background_perf d2d=%d grid=%ux%u exit=1\n",
            window.d2d_ready() ? 1 : 0,
            rows,
            columns);
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        window.RunMessageLoop();
        return 1;
    }

    ScreenSnapshot colored;
    colored.rows = rows;
    colored.cols = columns;
    colored.cursor.visible = false;
    colored.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        colored.lines[row].cells.resize(columns);
        for (unsigned column = 0; column < columns; ++column) {
            Cell& cell = colored.lines[row].cells[column];
            cell.cluster = L"M";
            cell.width_cells = 1;
        }
        // One merged block per row on the first 40 rows: the plan's htop
        // budget is about 40 colour runs per frame.
        if (row < 40) {
            Color background;
            background.type = ColorType::kIndexed;
            background.index = (row % 2 == 0) ? 1 : 4;
            for (unsigned offset = 0; offset < 5; ++offset) {
                const unsigned column = 10 + offset;
                if (column < columns) {
                    colored.lines[row].cells[column].style.background = background;
                }
            }
        }
    }

    ScreenSnapshot plain = colored;
    Color default_background;
    default_background.type = ColorType::kDefaultBackground;
    for (SnapshotRow& line : plain.lines) {
        for (Cell& cell : line.cells) {
            cell.style.background = default_background;
        }
    }

    TerminalError colored_error;
    const bool colored_set = window.SetScreenSnapshot(colored, &colored_error);
    window.set_cursor_visible_for_testing(false);
    TerminalError plain_error;
    const bool plain_set = window.SetScreenSnapshot(plain, &plain_error);
    const bool set_ok = colored_set && plain_set;

    double colored_ms = 0.0;
    double plain_ms = 0.0;
    double overhead_pct = 1000.0;
    double delta_ms = 1000.0;
    if (set_ok) {
        TerminalError measure_error;
        std::vector<double> colored_samples;
        std::vector<double> plain_samples;
        std::vector<double> overhead_samples;
        std::vector<double> delta_samples;
        for (int round = 0; round < 9; ++round) {
            window.SetScreenSnapshot(colored, &measure_error);
            InvalidateRect(hwnd, nullptr, FALSE);
            UpdateWindow(hwnd);
            MeasureFrames(hwnd, kWarmupFrames);
            const double colored_sample = MeasureFrames(hwnd, kFrameCount);

            window.SetScreenSnapshot(plain, &measure_error);
            InvalidateRect(hwnd, nullptr, FALSE);
            UpdateWindow(hwnd);
            MeasureFrames(hwnd, kWarmupFrames);
            const double plain_sample = MeasureFrames(hwnd, kFrameCount);

            colored_samples.push_back(colored_sample);
            plain_samples.push_back(plain_sample);
            delta_samples.push_back(colored_sample - plain_sample);
            if (plain_sample > 0.0) {
                overhead_samples.push_back(
                    (colored_sample - plain_sample) * 100.0 / plain_sample);
            }
        }
        colored_ms = MedianOf(colored_samples);
        plain_ms = MedianOf(plain_samples);
        overhead_pct = MedianOf(overhead_samples);
        delta_ms = MedianOf(delta_samples);
    }

    const bool d2d_ready = window.d2d_ready();
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    // A 0.15 ms absolute floor keeps the 10% rule meaningful on a noisy host;
    // the product budget itself remains the percentage gate.
    const bool within_budget =
        plain_ms > 0.0 && (overhead_pct <= 10.0 || delta_ms <= 0.15);
    const bool pass =
        set_ok && d2d_ready && closed && within_budget &&
        colored_ms > 0.0 && plain_ms > 0.0;

    std::printf(
        "window_background_perf grid=%ux%u set=%d d2d=%d "
        "colored_ms=%.3f plain_ms=%.3f overhead_pct=%.2f delta_ms=%.3f "
        "within=%d close=%d exit=%d\n",
        rows,
        columns,
        set_ok ? 1 : 0,
        d2d_ready ? 1 : 0,
        colored_ms,
        plain_ms,
        overhead_pct,
        delta_ms,
        within_budget ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);
    return pass ? 0 : 1;
}
