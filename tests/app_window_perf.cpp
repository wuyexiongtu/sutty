// P3-06a-1 product paint performance probe.
// This is evidence tooling, not a CTest: it drives the real AppWindow D2D
// paint path and reports total plus phase timings under a fixed scene.
#include "app_window.h"

#include <windows.h>
#include <psapi.h>
#include <d2d1helper.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

WNDPROC g_previous_window_proc = nullptr;
std::vector<double>* g_flood_paint_intervals = nullptr;
LARGE_INTEGER g_flood_frequency{};
LARGE_INTEGER g_flood_last_paint{};
bool g_flood_has_last_paint = false;

LRESULT CALLBACK PerfWindowProc(
    HWND hwnd,
    UINT message,
    WPARAM wparam,
    LPARAM lparam) {
    if (message == WM_GETMINMAXINFO && g_previous_window_proc != nullptr) {
        const LRESULT result =
            CallWindowProcW(g_previous_window_proc, hwnd, message, wparam, lparam);
        auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
        info->ptMaxTrackSize.x = 4096;
        info->ptMaxTrackSize.y = 4096;
        return result;
    }
    if (message == WM_PAINT && g_flood_paint_intervals != nullptr) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (g_flood_has_last_paint && g_flood_frequency.QuadPart > 0) {
            const double interval_ms =
                static_cast<double>(now.QuadPart - g_flood_last_paint.QuadPart) *
                1000.0 / static_cast<double>(g_flood_frequency.QuadPart);
            g_flood_paint_intervals->push_back(interval_ms);
        }
        g_flood_last_paint = now;
        g_flood_has_last_paint = true;
    }
    return g_previous_window_proc != nullptr
               ? CallWindowProcW(g_previous_window_proc, hwnd, message, wparam, lparam)
               : DefWindowProcW(hwnd, message, wparam, lparam);
}

struct GridSpec {
    unsigned columns = 0;
    unsigned rows = 0;
};

struct Options {
    int dpi = 96;
    std::vector<GridSpec> grids{{80, 24}, {200, 50}};
    std::string scene = "all";
    std::string profile = "p0";
    int warmup_frames = 20;
    int measure_frames = 100;
    int runs = 3;
    int flood_mb = 10;
    double flood_budget_ms = 100.0;
    std::string output_prefix = "p3-06a1-perf";
    bool help = false;
};

struct MetricStats {
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double max = 0.0;
};

struct PhaseSummary {
    MetricStats total;
    MetricStats shell;
    MetricStats text_build;
    MetricStats background;
    MetricStats overlay;
    MetricStats text_draw;
    MetricStats composition;
    MetricStats cursor;
    MetricStats scrollbar;
    MetricStats present;
    MetricStats gdi_text;
    MetricStats fallback;
};

struct RunResult {
    unsigned columns = 0;
    unsigned rows = 0;
    std::string scene;
    int run = 0;
    int warmup_frames = 0;
    int measure_frames = 0;
    int client_width = 0;
    int client_height = 0;
    int canvas_width = 0;
    int canvas_height = 0;
    int dpi = 96;
    bool d2d = false;
    bool clean = false;
    bool close = false;
    int exit_code = -1;
    double cpu_ms_per_frame = -1.0;
    double private_start_mib = -1.0;
    double private_peak_delta_mib = -1.0;
    unsigned gdi_start = 0;
    unsigned gdi_end = 0;
    unsigned user_start = 0;
    unsigned user_end = 0;
    unsigned long long glyph_cache_hits = 0;
    unsigned long long glyph_cache_misses = 0;
    unsigned long long glyph_cache_evictions = 0;
    std::size_t glyph_cache_size = 0;
    std::size_t glyph_cache_capacity = 0;
    PhaseSummary phases;
};

// P3-06c-1: minimal latest-frame worker used only by the flood probe. It
// coalesces wake-ups exactly like the production worker's pending-notification
// flag, so the UI sees one mailbox drain per published batch rather than one
// WM_APP message per produced frame.
class FloodWorker final : public sutty::session::SessionWorker {
public:
    explicit FloodWorker(sutty::session::SessionObserver* observer)
        : observer_(observer) {}

    bool Start(sutty::session::SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = sutty::session::SessionState::kRunning;
        }
        Notify(sutty::session::SessionNotification::kStateChanged);
        return true;
    }

    void RequestStop() noexcept override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = sutty::session::SessionState::kClosed;
        }
        Notify(sutty::session::SessionNotification::kStateChanged);
    }

    void SetPresentationActive(bool) noexcept override {}

    bool WaitForStopped(unsigned) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_ == sutty::session::SessionState::kClosed ||
               state_ == sutty::session::SessionState::kFailed;
    }

    bool PostInput(std::string_view, sutty::session::SessionError* error) override {
        return Reject(error);
    }

    bool PostKey(const sutty::terminal::KeyEvent&,
                 sutty::session::SessionError* error) override {
        return Reject(error);
    }

    bool PostMouse(const sutty::terminal::MouseEvent&,
                   sutty::session::SessionError* error) override {
        return Reject(error);
    }

    bool PostResize(unsigned, unsigned,
                    sutty::session::SessionError* error) override {
        return Reject(error);
    }

    bool PostScroll(int, sutty::session::SessionError* error) override {
        return Reject(error);
    }

    bool CopyText(const sutty::terminal::TextRange&, std::string* utf8,
                  sutty::session::SessionError* error) override {
        if (utf8 != nullptr) {
            utf8->clear();
        }
        return Reject(error);
    }

    sutty::session::FrameSnapshotPtr TakeLatestFrame() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto frame = std::move(latest_);
        latest_.reset();
        notification_pending_ = false;
        return frame;
    }

    sutty::session::SessionStatus status() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        sutty::session::SessionStatus result;
        result.state = state_;
        result.generation = generation_;
        return result;
    }

    void PushFrame(sutty::session::FrameSnapshotPtr frame) {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            generation_ = frame->generation;
            latest_ = std::move(frame);
            if (!notification_pending_) {
                notification_pending_ = true;
                notify = true;
            }
        }
        if (notify && observer_ != nullptr) {
            observer_->OnSessionNotification(
                sutty::session::SessionNotification::kFrameReady);
        }
    }

private:
    static bool Reject(sutty::session::SessionError* error) {
        if (error != nullptr) {
            error->Clear();
            error->code = sutty::session::SessionErrorCode::kStopped;
        }
        return false;
    }

    void Notify(sutty::session::SessionNotification notification) {
        if (observer_ != nullptr) {
            observer_->OnSessionNotification(notification);
        }
    }

    mutable std::mutex mutex_;
    sutty::session::SessionObserver* observer_ = nullptr;
    sutty::session::SessionState state_ = sutty::session::SessionState::kIdle;
    sutty::session::FrameSnapshotPtr latest_;
    std::uint64_t generation_ = 0;
    bool notification_pending_ = false;
};

sutty::session::FrameSnapshotPtr MakeScrollFrame(
    unsigned columns,
    unsigned rows,
    int scroll_offset,
    int scroll_max_offset,
    std::uint64_t generation) {
    auto frame = std::make_shared<sutty::session::FrameSnapshot>();
    frame->generation = generation;
    frame->scroll_max_offset = scroll_max_offset;
    frame->screen.rows = rows;
    frame->screen.cols = columns;
    frame->screen.scroll_offset = scroll_offset;
    frame->screen.cursor.visible = false;
    frame->screen.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        const unsigned line = static_cast<unsigned>(scroll_offset) + row;
        frame->screen.lines[row].cells.resize(columns);
        frame->screen.lines[row].line_id = line + 1U;
        const wchar_t marker =
            static_cast<wchar_t>(L'A' + (line % 26U));
        for (unsigned column = 0; column < columns; ++column) {
            auto& cell = frame->screen.lines[row].cells[column];
            cell.cluster.assign(1, (column == 0U) ? marker : L'.');
            cell.width_cells = 1;
        }
    }
    frame->damage.full = true;
    frame->full_repaint = true;
    return frame;
}

// P3-06d-1: 5,000-line scrollback worker. PostScroll only updates the latest
// target; a single producer observes that target and publishes at most one
// frame per wake-up, so rapid wheel input cannot build an unbounded queue.
class ScrollWorker final : public sutty::session::SessionWorker {
public:
    ScrollWorker(sutty::session::SessionObserver* observer,
                 unsigned columns,
                 unsigned rows,
                 int scroll_max_offset)
        : observer_(observer),
          columns_(columns),
          rows_(rows),
          scroll_max_offset_(scroll_max_offset) {}

    ~ScrollWorker() override { RequestStop(); }

    bool Start(sutty::session::SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = sutty::session::SessionState::kRunning;
        }
        producer_ = std::thread([this]() { ProducerLoop(); });
        Notify(sutty::session::SessionNotification::kStateChanged);
        return true;
    }

    void RequestStop() noexcept override {
        stop_.store(true);
        if (producer_.joinable()) {
            producer_.join();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = sutty::session::SessionState::kClosed;
        }
        Notify(sutty::session::SessionNotification::kStateChanged);
    }

    void SetPresentationActive(bool) noexcept override {}

    bool WaitForStopped(unsigned) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_ == sutty::session::SessionState::kClosed ||
               state_ == sutty::session::SessionState::kFailed;
    }

    bool PostInput(std::string_view, sutty::session::SessionError* error) override {
        return Reject(error);
    }

    bool PostKey(const sutty::terminal::KeyEvent&,
                 sutty::session::SessionError* error) override {
        return Reject(error);
    }

    bool PostMouse(const sutty::terminal::MouseEvent&,
                   sutty::session::SessionError* error) override {
        return Reject(error);
    }

    bool PostResize(unsigned, unsigned,
                    sutty::session::SessionError* error) override {
        return Reject(error);
    }

    bool PostScroll(int top_offset, sutty::session::SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        target_.store(std::clamp(top_offset, 0, scroll_max_offset_));
        requested_.store(true);
        return true;
    }

    bool CopyText(const sutty::terminal::TextRange&, std::string* utf8,
                  sutty::session::SessionError* error) override {
        if (utf8 != nullptr) {
            utf8->clear();
        }
        return Reject(error);
    }

    sutty::session::FrameSnapshotPtr TakeLatestFrame() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto frame = std::move(latest_);
        latest_.reset();
        notification_pending_ = false;
        return frame;
    }

    sutty::session::SessionStatus status() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        sutty::session::SessionStatus result;
        result.state = state_;
        result.generation = generation_;
        return result;
    }

    std::vector<double> TakeBuildSamples() {
        stop_.store(true);
        if (producer_.joinable()) {
            producer_.join();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        return build_ms_;
    }

private:
    static bool Reject(sutty::session::SessionError* error) {
        if (error != nullptr) {
            error->Clear();
            error->code = sutty::session::SessionErrorCode::kStopped;
        }
        return false;
    }

    void Notify(sutty::session::SessionNotification notification) {
        if (observer_ != nullptr) {
            observer_->OnSessionNotification(notification);
        }
    }

    void ProducerLoop() {
        while (!stop_.load()) {
            if (!requested_.exchange(false)) {
                Sleep(1);
                continue;
            }
            const int offset = target_.load();
            LARGE_INTEGER begin{};
            LARGE_INTEGER end{};
            LARGE_INTEGER frequency{};
            QueryPerformanceFrequency(&frequency);
            QueryPerformanceCounter(&begin);
            const std::uint64_t generation = ++generation_counter_;
            auto frame = MakeScrollFrame(
                columns_, rows_, offset, scroll_max_offset_, generation);
            QueryPerformanceCounter(&end);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                build_ms_.push_back(
                    static_cast<double>(end.QuadPart - begin.QuadPart) *
                    1000.0 / static_cast<double>(frequency.QuadPart));
                latest_ = std::move(frame);
                generation_ = generation;
                if (!notification_pending_) {
                    notification_pending_ = true;
                    // Notify outside the lock; OnSessionNotification only posts.
                    // The flag is cleared by TakeLatestFrame.
                } else {
                    continue;
                }
            }
            Notify(sutty::session::SessionNotification::kFrameReady);
        }
    }

    mutable std::mutex mutex_;
    sutty::session::SessionObserver* observer_ = nullptr;
    unsigned columns_ = 0;
    unsigned rows_ = 0;
    int scroll_max_offset_ = 0;
    sutty::session::SessionState state_ = sutty::session::SessionState::kIdle;
    sutty::session::FrameSnapshotPtr latest_;
    std::uint64_t generation_ = 0;
    std::uint64_t generation_counter_ = 0;
    bool notification_pending_ = false;
    std::atomic<bool> requested_{false};
    std::atomic<bool> stop_{false};
    std::atomic<int> target_{0};
    std::thread producer_;
    std::vector<double> build_ms_;
};

bool ParseInt(const std::string& text, int* value) {
    try {
        std::size_t consumed = 0;
        const int parsed = std::stoi(text, &consumed);
        if (consumed != text.size()) {
            return false;
        }
        *value = parsed;
        return true;
    } catch (...) {
        return false;
    }
}

bool ParseGrid(const std::string& text, GridSpec* grid) {
    const std::size_t separator = text.find_first_of("xX");
    if (separator == std::string::npos) {
        return false;
    }
    int columns = 0;
    int rows = 0;
    if (!ParseInt(text.substr(0, separator), &columns) ||
        !ParseInt(text.substr(separator + 1), &rows) ||
        columns <= 0 || rows <= 0 || columns > 512 || rows > 256) {
        return false;
    }
    grid->columns = static_cast<unsigned>(columns);
    grid->rows = static_cast<unsigned>(rows);
    return true;
}

bool ParseGridList(const std::string& text, std::vector<GridSpec>* grids) {
    grids->clear();
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t end = text.find(',', start);
        const std::string item = text.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        GridSpec grid;
        if (!ParseGrid(item, &grid)) {
            return false;
        }
        grids->push_back(grid);
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return !grids->empty();
}

void PrintUsage() {
    std::cout
        << "Usage: sutty_app_window_perf [options]\n"
        << "  --dpi 96|120|168          fixed AppWindow DPI, default 96\n"
        << "  --grid 80x24,200x50       grids to measure, default both\n"
        << "  --scene full|cursor|dirty|flood|scroll|all  default all\n"
        << "  --profile p0|text         p0 = P0-02 dense scene, text = plain text\n"
        << "  --warmup N                warmup frames, default 20\n"
        << "  --frames N                measured frames, default 100\n"
        << "  --runs N                  repetitions per scene/grid, default 3\n"
        << "  --flood-mb N              flood payload MiB, default 10\n"
        << "  --flood-budget-ms N       max allowed paint interval, default 100\n"
        << "  --output PREFIX           write PREFIX.txt and PREFIX.csv\n"
        << "  --help                    show this text\n";
}

bool ParseOptions(int argc, char** argv, Options* options) {
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--help") {
            options->help = true;
            return true;
        }
        if (index + 1 >= argc) {
            std::cerr << "app_window_perf missing value for " << argument << "\n";
            return false;
        }
        const std::string value = argv[++index];
        if (argument == "--dpi") {
            int dpi = 0;
            if (!ParseInt(value, &dpi) || (dpi != 96 && dpi != 120 && dpi != 168)) {
                std::cerr << "app_window_perf invalid dpi: " << value << "\n";
                return false;
            }
            options->dpi = dpi;
        } else if (argument == "--grid") {
            if (!ParseGridList(value, &options->grids)) {
                std::cerr << "app_window_perf invalid grid: " << value << "\n";
                return false;
            }
        } else if (argument == "--scene") {
            if (value != "full" && value != "cursor" && value != "dirty" &&
                value != "flood" && value != "scroll" && value != "all") {
                std::cerr << "app_window_perf invalid scene: " << value << "\n";
                return false;
            }
            options->scene = value;
        } else if (argument == "--profile") {
            if (value != "p0" && value != "text") {
                std::cerr << "app_window_perf invalid profile: " << value << "\n";
                return false;
            }
            options->profile = value;
        } else if (argument == "--warmup") {
            if (!ParseInt(value, &options->warmup_frames) ||
                options->warmup_frames < 1) {
                std::cerr << "app_window_perf invalid warmup: " << value << "\n";
                return false;
            }
        } else if (argument == "--frames") {
            if (!ParseInt(value, &options->measure_frames) ||
                options->measure_frames < 10) {
                std::cerr << "app_window_perf invalid frames: " << value << "\n";
                return false;
            }
        } else if (argument == "--runs") {
            if (!ParseInt(value, &options->runs) || options->runs < 1) {
                std::cerr << "app_window_perf invalid runs: " << value << "\n";
                return false;
            }
        } else if (argument == "--flood-mb") {
            if (!ParseInt(value, &options->flood_mb) || options->flood_mb < 1) {
                std::cerr << "app_window_perf invalid flood-mb: " << value << "\n";
                return false;
            }
        } else if (argument == "--flood-budget-ms") {
            try {
                std::size_t consumed = 0;
                options->flood_budget_ms = std::stod(value, &consumed);
                if (consumed != value.size() || options->flood_budget_ms <= 0.0) {
                    throw std::invalid_argument("bad budget");
                }
            } catch (...) {
                std::cerr << "app_window_perf invalid flood-budget-ms: " << value
                          << "\n";
                return false;
            }
        } else if (argument == "--output") {
            if (value.empty()) {
                std::cerr << "app_window_perf empty output\n";
                return false;
            }
            options->output_prefix = value;
        } else {
            std::cerr << "app_window_perf unknown option: " << argument << "\n";
            return false;
        }
    }
    return true;
}

std::vector<std::string> SelectScenes(const Options& options) {
    if (options.scene == "all") {
        return {"full", "cursor", "dirty"};
    }
    return {options.scene};
}

std::string FormatGrid(unsigned columns, unsigned rows) {
    std::ostringstream text;
    text << columns << 'x' << rows;
    return text.str();
}

ULONGLONG FileTimeValue(const FILETIME& value) {
    ULARGE_INTEGER converted{};
    converted.LowPart = value.dwLowDateTime;
    converted.HighPart = value.dwHighDateTime;
    return converted.QuadPart;
}

bool ReadProcessTimes(ULONGLONG* kernel, ULONGLONG* user) {
    FILETIME creation{};
    FILETIME exit{};
    FILETIME kernel_time{};
    FILETIME user_time{};
    if (GetProcessTimes(
            GetCurrentProcess(), &creation, &exit, &kernel_time, &user_time) == FALSE) {
        return false;
    }
    *kernel = FileTimeValue(kernel_time);
    *user = FileTimeValue(user_time);
    return true;
}

bool ReadPrivateUsage(unsigned long long* bytes) {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    if (GetProcessMemoryInfo(
            GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
            sizeof(counters)) == FALSE) {
        return false;
    }
    *bytes = static_cast<unsigned long long>(counters.PrivateUsage);
    return true;
}

unsigned ReadGdiObjects() {
    return static_cast<unsigned>(GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS));
}

unsigned ReadUserObjects() {
    return static_cast<unsigned>(GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS));
}

MetricStats ComputeStats(std::vector<double> samples) {
    MetricStats stats;
    if (samples.empty()) {
        return stats;
    }
    std::sort(samples.begin(), samples.end());
    const auto percentile = [&samples](double p) {
        std::size_t index = static_cast<std::size_t>(
            std::ceil(p * static_cast<double>(samples.size()))) - 1;
        if (index >= samples.size()) {
            index = samples.size() - 1;
        }
        return samples[index];
    };
    stats.p50 = percentile(0.50);
    stats.p95 = percentile(0.95);
    stats.p99 = percentile(0.99);
    stats.max = samples.back();
    return stats;
}

bool PaintFull(HWND hwnd) {
    if (InvalidateRect(hwnd, nullptr, FALSE) == FALSE) {
        return false;
    }
    return UpdateWindow(hwnd) != FALSE;
}

bool PaintSceneFrame(
    sutty::AppWindow& window,
    const std::string& scene,
    int frame_index) {
    if (scene == "full") {
        return PaintFull(window.hwnd());
    }
    if (scene == "cursor") {
        const unsigned row = (frame_index % 2 == 0) ? 1U : 0U;
        const unsigned column = (frame_index % 2 == 0) ? 1U : 0U;
        return window.SetCursorCell(row, column) &&
               UpdateWindow(window.hwnd()) != FALSE;
    }
    const unsigned row = (frame_index % 2 == 0) ? 1U : 0U;
    return window.mark_dirty_rows_for_testing(row, row) &&
           UpdateWindow(window.hwnd()) != FALSE;
}

bool SizeToGrid(
    sutty::AppWindow& window,
    unsigned columns,
    unsigned rows) {
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        const sutty::ShellLayout& layout = window.layout();
        const int tab_height = layout.canvas.top;
        const int status_height = layout.status_bar.bottom - layout.status_bar.top;
        const int client_width =
            static_cast<int>(columns) * static_cast<int>(window.grid_cell_width());
        const int client_height =
            static_cast<int>(rows) * static_cast<int>(window.grid_cell_height()) +
            tab_height + status_height;
        RECT outer{0, 0, client_width, client_height};
        if (AdjustWindowRectEx(&outer, WS_OVERLAPPEDWINDOW, TRUE, 0) == FALSE) {
            return false;
        }
        if (SetWindowPos(
                window.hwnd(), nullptr, 0, 0,
                outer.right - outer.left, outer.bottom - outer.top,
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER) == FALSE) {
            return false;
        }
        UpdateWindow(window.hwnd());
        if (window.grid_columns() == columns && window.grid_rows() == rows) {
            return true;
        }
    }
    return false;
}

void PutCluster(
    sutty::render::TextSnapshot& snapshot,
    unsigned row,
    unsigned column,
    wchar_t ch,
    const D2D1_COLOR_F& color) {
    if (row >= snapshot.rows.size() || column >= snapshot.rows[row].cells.size()) {
        return;
    }
    sutty::render::TextCell& cell = snapshot.rows[row].cells[column];
    cell.cluster.assign(1, ch);
    cell.width_cells = 1;
    cell.color = color;
}

void PutText(
    sutty::render::TextSnapshot& snapshot,
    unsigned row,
    unsigned column,
    const std::wstring& text,
    const D2D1_COLOR_F& color) {
    if (row >= snapshot.rows.size()) {
        return;
    }
    unsigned col = column;
    for (wchar_t ch : text) {
        if (col >= snapshot.rows[row].cells.size()) {
            break;
        }
        PutCluster(snapshot, row, col, ch, color);
        ++col;
    }
}

D2D1_COLOR_F PaletteColor(unsigned index) {
    const unsigned r = (index * 37U + 12U) % 256U;
    const unsigned g = (index * 73U + 40U) % 256U;
    const unsigned b = (index * 109U + 80U) % 256U;
    return D2D1::ColorF(
        static_cast<float>(r) / 255.0f,
        static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f,
        1.0f);
}

void FillSnapshot(
    sutty::render::TextSnapshot& snapshot,
    unsigned columns,
    unsigned rows,
    bool p0_profile) {
    snapshot = sutty::render::TextSnapshot{};
    snapshot.rows.resize(rows);
    for (sutty::render::TextRow& row : snapshot.rows) {
        row.cells.resize(columns);
    }
    if (columns == 0 || rows == 0) {
        return;
    }
    const D2D1_COLOR_F primary = D2D1::ColorF(0.92f, 0.94f, 0.98f, 1.0f);
    const D2D1_COLOR_F muted = D2D1::ColorF(0.63f, 0.66f, 0.71f, 1.0f);

    if (p0_profile) {
        // P0-02 scene: full grid of spaces, mixed text, underline/selection
        // rows, 16x16 ANSI blocks, and filled lower rows. This is the scene
        // used for the 80x24 gate baseline, not the lighter a-1 text smoke.
        for (sutty::render::TextRow& row : snapshot.rows) {
            for (sutty::render::TextCell& cell : row.cells) {
                cell.cluster.assign(1, L' ');
                cell.width_cells = 1;
                cell.color = muted;
            }
        }
        PutText(snapshot, 0, 0, L"P0-02 D2D 1.0 + DWrite 1.0 | terminal grid", primary);
        PutText(snapshot, 1, 0, L"ASCII: The quick brown fox jumps over the lazy dog 0123456789 !@#$%^&*() []{} <> /\\ | ~", primary);
        PutText(snapshot, 2, 0, L"CJK: 中文测试 · 日本語 · 한국어 · 全角：（）【】、。；：！？", primary);
        PutText(snapshot, 3, 0, L"Symbols: ─│┌┐└┘├┤┬┴┼ █▓▒░ →←↑↓ ✓ ✗ ⚡", primary);
        PutText(snapshot, 4, 0, L"Underline: 这段文字带下划线 underline sample 0123456789", primary);
        PutText(snapshot, 5, 0, L"Selection: 这段文字在选区内 selected sample 0123456789", primary);
        for (unsigned row = 4; row <= 5 && row < rows; ++row) {
            for (sutty::render::TextCell& cell : snapshot.rows[row].cells) {
                cell.underline = row == 4;
            }
        }
        for (unsigned i = 0; i < 16 && 6 + i < rows; ++i) {
            for (unsigned j = 0; j < 16 && j * 2 < columns; ++j) {
                const unsigned row = 6 + i;
                const unsigned column = j * 2;
                PutCluster(
                    snapshot, row, column, L'■',
                    PaletteColor(16 + i * 16 + j));
            }
        }
        const wchar_t pattern[] = L"终端渲染 200x50 D2D/DWrite 中文测试 ABC 0123456789 ─│┌┐ ";
        for (unsigned row = 22; row < rows; ++row) {
            for (unsigned column = 0; column < columns; ++column) {
                const wchar_t ch = pattern[(row * 13U + column) %
                                           (sizeof(pattern) / sizeof(pattern[0]) - 1)];
                PutCluster(snapshot, row, column, ch, (row % 2 == 0) ? muted : primary);
            }
        }
        return;
    }

    PutText(snapshot, 0, 0, L"P3-06a-1 AppWindow paint probe", primary);
    PutText(snapshot, 1, 0, L"ASCII: Aa 0123 [] {} # @ % + - * / = < >", muted);
    PutText(snapshot, 2, 0, L"CJK: 中文 简体 繁體 日本語 カタカナ 한국어", primary);
    const wchar_t pattern[] = L"abcdefghijklmnopqrstuvwxyz0123456789";
    for (unsigned row = 3; row < rows; ++row) {
        for (unsigned column = 0; column < columns; ++column) {
            const wchar_t ch =
                pattern[(row * 17U + column) % (sizeof(pattern) / sizeof(pattern[0]) - 1)];
            PutCluster(snapshot, row, column, ch, (row % 2 == 0) ? muted : primary);
        }
    }
}

bool CloseWindow(sutty::AppWindow& window, int* exit_code) {
    const HWND hwnd = window.hwnd();
    if (hwnd == nullptr || IsWindow(hwnd) == FALSE) {
        *exit_code = 0;
        return true;
    }
    if (PostMessageW(hwnd, WM_CLOSE, 0, 0) == FALSE) {
        *exit_code = 1;
        return false;
    }
    *exit_code = window.RunMessageLoop();
    return IsWindow(hwnd) == FALSE && *exit_code == 0;
}

sutty::session::FrameSnapshotPtr MakeFloodFrame(
    unsigned columns,
    unsigned rows,
    std::uint64_t generation) {
    auto frame = std::make_shared<sutty::session::FrameSnapshot>();
    frame->generation = generation;
    frame->screen.rows = rows;
    frame->screen.cols = columns;
    frame->screen.cursor.visible = false;
    frame->screen.lines.resize(rows);
    const wchar_t pattern[] = L"0123456789abcdefghijklmnopqrstuvwxyz";
    for (unsigned row = 0; row < rows; ++row) {
        frame->screen.lines[row].cells.resize(columns);
        frame->screen.lines[row].line_id = generation * 1000U + row + 1U;
        for (unsigned column = 0; column < columns; ++column) {
            auto& cell = frame->screen.lines[row].cells[column];
            cell.cluster.assign(
                1, pattern[(row * 17U + column + generation) %
                           (sizeof(pattern) / sizeof(pattern[0]) - 1)]);
            cell.width_cells = 1;
        }
    }
    frame->damage.full = true;
    frame->full_repaint = true;
    return frame;
}

void PumpWindowMessages(HWND hwnd, unsigned timeout_ms) {
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE) {
            if (message.message == WM_QUIT) {
                return;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (timeout_ms == 0 || GetTickCount64() >= deadline || !IsWindow(hwnd)) {
            return;
        }
        Sleep(1);
    }
}

bool RunFlood(
    sutty::AppWindow& window,
    const Options& options,
    const GridSpec& grid,
    std::ostream& text) {
    const HWND hwnd = window.hwnd();
    if (hwnd == nullptr) {
        return false;
    }

    auto worker = std::make_unique<FloodWorker>(window.session_observer_for_testing());
    FloodWorker* flood = worker.get();
    window.AdoptSessionWorkerForTesting(std::move(worker));
    if (!flood->Start(nullptr)) {
        return false;
    }
    window.set_cursor_visible_for_testing(false);
    if (!PaintFull(hwnd)) {
        return false;
    }
    PumpWindowMessages(hwnd, 20);

    std::vector<double> intervals;
    QueryPerformanceFrequency(&g_flood_frequency);
    g_flood_last_paint = {};
    g_flood_has_last_paint = false;
    g_flood_paint_intervals = &intervals;
    if (!PaintFull(hwnd)) {
        g_flood_paint_intervals = nullptr;
        return false;
    }
    PumpWindowMessages(hwnd, 10);

    const std::size_t target_bytes =
        static_cast<std::size_t>(options.flood_mb) * 1024U * 1024U;
    const std::size_t bytes_per_frame =
        static_cast<std::size_t>(grid.columns) * grid.rows * sizeof(wchar_t);
    const std::size_t frame_count = bytes_per_frame == 0
                                        ? 0
                                        : (target_bytes + bytes_per_frame - 1) /
                                              bytes_per_frame;
    std::atomic<bool> producer_done{false};
    std::atomic<bool> producer_stop{false};
    std::thread producer([&]() {
        std::size_t produced_bytes = 0;
        std::uint64_t generation = 1;
        while (produced_bytes < target_bytes && !producer_stop.load()) {
            flood->PushFrame(MakeFloodFrame(grid.columns, grid.rows, generation++));
            produced_bytes += bytes_per_frame;
            if ((generation & 63U) == 0U) {
                Sleep(0);
            }
        }
        producer_done.store(true);
    });

    const ULONGLONG deadline = GetTickCount64() + 15000;
    for (;;) {
        bool had_message = false;
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE) {
            had_message = true;
            if (message.message == WM_QUIT) {
                break;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (producer_done.load() && !had_message) {
            break;
        }
        if (GetTickCount64() >= deadline) {
            producer_stop.store(true);
            break;
        }
        Sleep(1);
    }
    producer_stop.store(true);
    producer.join();
    PumpWindowMessages(hwnd, 100);
    g_flood_paint_intervals = nullptr;

    const MetricStats interval_stats = ComputeStats(intervals);
    const std::uint64_t final_generation =
        window.session_frame_generation_for_testing();
    const unsigned first_tab = window.active_tab_id_for_testing();
    const bool new_tab = window.NewSessionTabForTesting();
    const std::size_t tabs_after_new = window.session_tab_count_for_testing();
    const unsigned second_tab = window.active_tab_id_for_testing();
    const bool switch_ok =
        new_tab && second_tab != 0 && second_tab != first_tab &&
        window.ActivateSessionTabForTesting(first_tab) &&
        window.active_tab_id_for_testing() == first_tab;
    const bool close_requested =
        second_tab != 0 && window.RequestCloseSessionTabForTesting(second_tab);
    PumpWindowMessages(hwnd, 100);
    const bool close_ok =
        close_requested &&
        window.session_tab_count_for_testing() < tabs_after_new;

    const bool budget_ok =
        intervals.size() >= 1U && interval_stats.max <= options.flood_budget_ms;
    const bool final_frame_ok =
        frame_count > 0U && final_generation == frame_count;
    text << "flood grid=" << FormatGrid(grid.columns, grid.rows)
         << " mb=" << options.flood_mb
         << " frames=" << frame_count
         << " final_generation=" << final_generation
         << " paints=" << intervals.size()
         << " interval_p50=" << std::fixed << std::setprecision(4)
         << interval_stats.p50
         << " interval_p95=" << interval_stats.p95
         << " interval_p99=" << interval_stats.p99
         << " interval_max=" << interval_stats.max
         << " budget_ms=" << std::setprecision(1) << options.flood_budget_ms
         << " switch=" << (switch_ok ? 1 : 0)
         << " close=" << (close_ok ? 1 : 0)
         << " final_frame=" << (final_frame_ok ? 1 : 0)
         << " result="
         << (budget_ok && switch_ok && close_ok && final_frame_ok ? "PASS"
                                                                  : "FAIL")
         << '\n';
    return budget_ok && switch_ok && close_ok && final_frame_ok;
}

bool RunScroll(
    sutty::AppWindow& window,
    const GridSpec& grid,
    std::ostream& text) {
    const HWND hwnd = window.hwnd();
    if (hwnd == nullptr) {
        return false;
    }

    constexpr int kScrollbackLines = 5000;
    const int scroll_max_offset =
        std::max(0, kScrollbackLines - static_cast<int>(grid.rows));
    auto worker = std::make_unique<ScrollWorker>(
        window.session_observer_for_testing(),
        grid.columns,
        grid.rows,
        scroll_max_offset);
    ScrollWorker* scroll = worker.get();
    window.AdoptSessionWorkerForTesting(std::move(worker));
    if (!scroll->Start(nullptr)) {
        return false;
    }
    if (!scroll->PostScroll(0, nullptr)) {
        return false;
    }
    for (int attempt = 0; attempt < 1000 &&
                          window.session_frame_generation_for_testing() == 0;
         ++attempt) {
        PumpWindowMessages(hwnd, 1);
        Sleep(1);
    }
    if (window.session_frame_generation_for_testing() == 0) {
        return false;
    }
    window.set_scroll_state_for_testing(scroll_max_offset, 0);
    PumpWindowMessages(hwnd, 50);

    std::vector<double> intervals;
    QueryPerformanceFrequency(&g_flood_frequency);
    g_flood_last_paint = {};
    g_flood_has_last_paint = false;
    g_flood_paint_intervals = &intervals;
    if (!PaintFull(hwnd)) {
        g_flood_paint_intervals = nullptr;
        return false;
    }

    RECT client{};
    GetClientRect(hwnd, &client);
    POINT pointer{};
    pointer.x = static_cast<LONG>(window.grid_origin_x()) +
                static_cast<LONG>(window.grid_cell_width() * grid.columns / 2U);
    pointer.y = client.bottom - 5;
    ClientToScreen(hwnd, &pointer);
    const LPARAM wheel_lparam =
        MAKELPARAM(static_cast<WORD>(pointer.x), static_cast<WORD>(pointer.y));
    const ULONGLONG input_start = GetTickCount64();
    int events = 0;
    while (window.scroll_target_offset_for_testing() < scroll_max_offset &&
           events < scroll_max_offset * 2 + 32) {
        for (int batch = 0;
             batch < 16 &&
             window.scroll_target_offset_for_testing() < scroll_max_offset;
             ++batch) {
            SendMessageW(
                hwnd,
                WM_MOUSEWHEEL,
                MAKEWPARAM(0, static_cast<WORD>(WHEEL_DELTA)),
                wheel_lparam);
            ++events;
        }
        PumpWindowMessages(hwnd, 0);
        if (!IsWindow(hwnd)) {
            break;
        }
    }
    const ULONGLONG settle_deadline = GetTickCount64() + 5000;
    while (window.scroll_target_pending_for_testing() &&
           GetTickCount64() < settle_deadline && IsWindow(hwnd)) {
        PumpWindowMessages(hwnd, 1);
        Sleep(1);
    }
    const bool max_reached =
        window.scroll_target_offset_for_testing() == scroll_max_offset &&
        !window.scroll_target_pending_for_testing();

    int drag_target = -1;
    bool drag_ok = false;
    const auto scrollbar = window.scrollbar_geometry_for_testing();
    if (scrollbar.visible && scrollbar.thumb.Height() > 0) {
        const int x = (scrollbar.thumb.left + scrollbar.thumb.right) / 2;
        const int y = (scrollbar.thumb.top + scrollbar.thumb.bottom) / 2;
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
        SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON,
                     MAKELPARAM(x, scrollbar.track.bottom - 2));
        SendMessageW(hwnd, WM_LBUTTONUP, 0,
                     MAKELPARAM(x, scrollbar.track.bottom - 2));
        const ULONGLONG drag_deadline = GetTickCount64() + 5000;
        while (window.scroll_target_pending_for_testing() &&
               GetTickCount64() < drag_deadline && IsWindow(hwnd)) {
            PumpWindowMessages(hwnd, 1);
            Sleep(1);
        }
        drag_target = window.scroll_target_offset_for_testing();
        drag_ok = drag_target == 0 &&
                  !window.scroll_target_pending_for_testing();
    }

    PumpWindowMessages(hwnd, 100);
    const ULONGLONG response_ms = GetTickCount64() - input_start;
    g_flood_paint_intervals = nullptr;

    const std::vector<double> build_ms = scroll->TakeBuildSamples();
    const MetricStats build_stats = ComputeStats(build_ms);
    const MetricStats interval_stats = ComputeStats(intervals);
    const int final_offset = window.scroll_target_offset_for_testing();
    const int final_max = window.scroll_max_offset_for_testing();
    const bool pending = window.scroll_target_pending_for_testing();
    const bool offset_ok =
        final_max == scroll_max_offset && max_reached && drag_ok &&
        final_offset == 0 && !pending;
    const bool budget_ok =
        intervals.size() >= 1U && interval_stats.p95 <= 16.0 &&
        interval_stats.max <= 100.0;
    text << "scroll grid=" << FormatGrid(grid.columns, grid.rows)
         << " lines=" << kScrollbackLines
         << " max_offset=" << scroll_max_offset
         << " events=" << events
         << " max_reached=" << (max_reached ? 1 : 0)
         << " drag=" << (drag_ok ? 1 : 0)
         << " drag_target=" << drag_target
         << " target=" << final_offset
         << " input="
         << (window.session_input_enabled_for_testing() ? 1 : 0)
         << " pending=" << (pending ? 1 : 0)
         << " paints=" << intervals.size()
         << " interval_p50=" << std::fixed << std::setprecision(4)
         << interval_stats.p50
         << " interval_p95=" << interval_stats.p95
         << " interval_p99=" << interval_stats.p99
         << " interval_max=" << interval_stats.max
         << " snapshot_p50_us=" << std::setprecision(1)
         << build_stats.p50 * 1000.0
         << " snapshot_p95_us=" << build_stats.p95 * 1000.0
         << " snapshot_max_us=" << build_stats.max * 1000.0
         << " response_ms=" << response_ms
         << " result="
         << (offset_ok && budget_ok ? "PASS" : "FAIL") << '\n';
    return offset_ok && budget_ok;
}

struct PhaseSamples {
    std::vector<double> total;
    std::vector<double> shell;
    std::vector<double> text_build;
    std::vector<double> background;
    std::vector<double> overlay;
    std::vector<double> text_draw;
    std::vector<double> composition;
    std::vector<double> cursor;
    std::vector<double> scrollbar;
    std::vector<double> present;
    std::vector<double> gdi_text;
    std::vector<double> fallback;
};

PhaseSummary Summarize(const PhaseSamples& samples) {
    PhaseSummary result;
    result.total = ComputeStats(samples.total);
    result.shell = ComputeStats(samples.shell);
    result.text_build = ComputeStats(samples.text_build);
    result.background = ComputeStats(samples.background);
    result.overlay = ComputeStats(samples.overlay);
    result.text_draw = ComputeStats(samples.text_draw);
    result.composition = ComputeStats(samples.composition);
    result.cursor = ComputeStats(samples.cursor);
    result.scrollbar = ComputeStats(samples.scrollbar);
    result.present = ComputeStats(samples.present);
    result.gdi_text = ComputeStats(samples.gdi_text);
    result.fallback = ComputeStats(samples.fallback);
    return result;
}

bool RunScene(
    sutty::AppWindow& window,
    const Options& options,
    const GridSpec& grid,
    const std::string& scene,
    int run_index,
    std::ofstream& csv,
    RunResult* result) {
    const HWND hwnd = window.hwnd();
    if (hwnd == nullptr) {
        return false;
    }
    if (scene == "cursor" || options.profile == "p0") {
        window.set_cursor_visible_for_testing(true);
        if (!window.SetCursorCell(0, 0)) {
            return false;
        }
    } else {
        window.set_cursor_visible_for_testing(false);
    }
    if (!PaintFull(hwnd)) {
        return false;
    }
    for (int frame = 0; frame < options.warmup_frames; ++frame) {
        if (!PaintSceneFrame(window, scene, frame)) {
            return false;
        }
    }
    if (window.grid_dirty_row_count() != 0 && !PaintFull(hwnd)) {
        return false;
    }
    if (window.grid_dirty_row_count() != 0) {
        return false;
    }

    RECT client{};
    if (GetClientRect(hwnd, &client) == FALSE) {
        return false;
    }
    const RECT canvas = window.layout().canvas;
    ULONGLONG cpu_kernel_start = 0;
    ULONGLONG cpu_user_start = 0;
    const bool cpu_start_ok = ReadProcessTimes(&cpu_kernel_start, &cpu_user_start);
    unsigned long long private_start = 0;
    const bool private_start_ok = ReadPrivateUsage(&private_start);
    const unsigned gdi_start = ReadGdiObjects();
    const unsigned user_start = ReadUserObjects();
    const auto glyph_cache_before = window.glyph_cache_stats_for_testing();
    PhaseSamples samples;
    unsigned long long private_peak = private_start_ok ? private_start : 0;
    bool private_peak_ok = private_start_ok;
    bool clean = true;
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);

    for (int frame = 0; frame < options.measure_frames; ++frame) {
        LARGE_INTEGER start{};
        LARGE_INTEGER end{};
        QueryPerformanceCounter(&start);
        if (!PaintSceneFrame(window, scene, frame)) {
            return false;
        }
        QueryPerformanceCounter(&end);
        const double total_ms = frequency.QuadPart > 0
            ? static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0 /
                  static_cast<double>(frequency.QuadPart)
            : 0.0;
        const sutty::PaintPhaseBreakdown phase =
            window.last_paint_phase_breakdown_for_testing();
        samples.total.push_back(total_ms);
        samples.shell.push_back(phase.shell_ms);
        samples.text_build.push_back(phase.text_build_ms);
        samples.background.push_back(phase.background_ms);
        samples.overlay.push_back(phase.overlay_ms);
        samples.text_draw.push_back(phase.text_draw_ms);
        samples.composition.push_back(phase.composition_ms);
        samples.cursor.push_back(phase.cursor_ms);
        samples.scrollbar.push_back(phase.scrollbar_ms);
        samples.present.push_back(phase.present_ms);
        samples.gdi_text.push_back(phase.gdi_text_ms);
        samples.fallback.push_back(phase.fallback_ms);

        unsigned long long private_now = 0;
        if (ReadPrivateUsage(&private_now)) {
            private_peak = std::max(private_peak, private_now);
        } else {
            private_peak_ok = false;
        }
        const bool frame_clean = window.grid_dirty_row_count() == 0;
        clean = clean && frame_clean;
        csv << grid.columns << 'x' << grid.rows << ','
            << scene << ',' << run_index << ',' << (frame + 1) << ','
            << std::fixed << std::setprecision(4) << total_ms << ','
            << phase.shell_ms << ',' << phase.text_build_ms << ','
            << phase.background_ms << ',' << phase.overlay_ms << ','
            << phase.text_draw_ms << ',' << phase.composition_ms << ','
            << phase.cursor_ms << ',' << phase.scrollbar_ms << ','
            << phase.present_ms << ',' << phase.gdi_text_ms << ','
            << phase.fallback_ms << ','
            << phase.text_runs << ',' << phase.text_glyphs << ','
            << phase.text_backgrounds << ',' << phase.text_decorations << ','
            << phase.text_tofu_boxes << ',' << phase.brush_binds << ','
            << phase.text_blank_cells << ',' << phase.text_non_blank_cells << ','
            << private_now << ',' << (frame_clean ? 1 : 0) << '\n';
    }

    ULONGLONG cpu_kernel_end = 0;
    ULONGLONG cpu_user_end = 0;
    const bool cpu_end_ok = ReadProcessTimes(&cpu_kernel_end, &cpu_user_end);
    result->columns = grid.columns;
    result->rows = grid.rows;
    result->scene = scene;
    result->run = run_index;
    result->warmup_frames = options.warmup_frames;
    result->measure_frames = options.measure_frames;
    result->client_width = client.right - client.left;
    result->client_height = client.bottom - client.top;
    result->canvas_width = canvas.right - canvas.left;
    result->canvas_height = canvas.bottom - canvas.top;
    result->dpi = options.dpi;
    result->d2d = window.d2d_ready();
    result->clean = clean;
    result->gdi_start = gdi_start;
    result->gdi_end = ReadGdiObjects();
    result->user_start = user_start;
    result->user_end = ReadUserObjects();
    const auto glyph_cache_after = window.glyph_cache_stats_for_testing();
    result->glyph_cache_hits =
        glyph_cache_after.hits - glyph_cache_before.hits;
    result->glyph_cache_misses =
        glyph_cache_after.misses - glyph_cache_before.misses;
    result->glyph_cache_evictions =
        glyph_cache_after.evictions - glyph_cache_before.evictions;
    result->glyph_cache_size = glyph_cache_after.size;
    result->glyph_cache_capacity = glyph_cache_after.capacity;
    result->phases = Summarize(samples);
    if (cpu_start_ok && cpu_end_ok) {
        const ULONGLONG delta = (cpu_kernel_end + cpu_user_end) -
                                (cpu_kernel_start + cpu_user_start);
        result->cpu_ms_per_frame =
            static_cast<double>(delta) / 10000.0 /
            static_cast<double>(options.measure_frames);
    }
    if (private_start_ok) {
        result->private_start_mib = static_cast<double>(private_start) / 1048576.0;
    }
    if (private_start_ok && private_peak_ok) {
        result->private_peak_delta_mib =
            (static_cast<double>(private_peak) - static_cast<double>(private_start)) /
            1048576.0;
    }
    return clean;
}

void WriteResult(std::ostream& text, const RunResult& result) {
    const auto write = [&text](const char* name, const MetricStats& stats) {
        text << ' ' << name << "_p50=" << std::fixed << std::setprecision(4)
             << stats.p50 << ' ' << name << "_p95=" << stats.p95
             << ' ' << name << "_p99=" << stats.p99
             << ' ' << name << "_max=" << stats.max;
    };
    text << "perf grid=" << FormatGrid(result.columns, result.rows)
         << " scene=" << result.scene << " run=" << result.run
         << " dpi=" << result.dpi
         << " client=" << result.client_width << 'x' << result.client_height
         << " canvas=" << result.canvas_width << 'x' << result.canvas_height
         << " warmup=" << result.warmup_frames << " frames=" << result.measure_frames;
    write("total", result.phases.total);
    write("shell", result.phases.shell);
    write("text_build", result.phases.text_build);
    write("background", result.phases.background);
    write("overlay", result.phases.overlay);
    write("text_draw", result.phases.text_draw);
    write("composition", result.phases.composition);
    write("cursor", result.phases.cursor);
    write("scrollbar", result.phases.scrollbar);
    write("present", result.phases.present);
    write("gdi_text", result.phases.gdi_text);
    write("fallback", result.phases.fallback);
    text << " cpu_ms_per_frame=" << std::setprecision(4) << result.cpu_ms_per_frame
         << " private_start_mib=" << std::setprecision(3) << result.private_start_mib
         << " private_peak_delta_mib=" << result.private_peak_delta_mib
         << " gdi_start=" << result.gdi_start << " gdi_end=" << result.gdi_end
         << " user_start=" << result.user_start << " user_end=" << result.user_end
         << " glyph_cache_hits=" << result.glyph_cache_hits
         << " glyph_cache_misses=" << result.glyph_cache_misses
         << " glyph_cache_evictions=" << result.glyph_cache_evictions
         << " glyph_cache_size=" << result.glyph_cache_size
         << " glyph_cache_capacity=" << result.glyph_cache_capacity
         << " clean=" << (result.clean ? 1 : 0)
         << " d2d=" << (result.d2d ? 1 : 0)
         << " close=" << (result.close ? 1 : 0)
         << " exit=" << result.exit_code << '\n';
}

bool RunGrid(
    const Options& options,
    const GridSpec& grid,
    std::ofstream& csv,
    std::ostream& text) {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{options.dpi, options.dpi},
        true);
    if (!window.Create(SW_HIDE)) {
        std::cout << "app_window_perf create=failed\n";
        return false;
    }
    const HWND hwnd = window.hwnd();
    g_previous_window_proc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(
            hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&PerfWindowProc)));
    if (g_previous_window_proc == nullptr) {
        std::cout << "app_window_perf subclass=failed\n";
        return false;
    }
    bool ok = SizeToGrid(window, grid.columns, grid.rows);
    if (ok) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        for (unsigned attempt = 0; attempt < 4 && ok; ++attempt) {
            ok = PaintFull(hwnd);
        }
    }
    if (ok) {
        ok = window.set_text_chain_families_for_testing(
            {L"Consolas", L"Microsoft YaHei", L"Malgun Gothic"});
    }
    if (ok) {
        sutty::render::TextSnapshot snapshot;
        FillSnapshot(snapshot, grid.columns, grid.rows, options.profile == "p0");
        window.set_text_snapshot_for_testing(std::move(snapshot));
        if (options.profile == "p0") {
            window.set_selection_spans_for_testing(
                {sutty::SelectionSpan{5, 0, std::min<unsigned>(grid.columns, 32)}});
        }
        ok = PaintFull(hwnd);
    }
    if (ok && !window.grid_valid()) {
        ok = false;
    }
    if (ok && !window.d2d_ready()) {
        std::cout << "app_window_perf d2d_not_ready\n";
        ok = false;
    }

    std::vector<RunResult> results;
    if (ok && options.scene == "flood") {
        ok = RunFlood(window, options, grid, text);
    } else if (ok && options.scene == "scroll") {
        ok = RunScroll(window, grid, text);
    } else if (ok) {
        for (const std::string& scene : SelectScenes(options)) {
            for (int run = 1; run <= options.runs; ++run) {
                RunResult result;
                if (!RunScene(window, options, grid, scene, run, csv, &result)) {
                    std::cout << "app_window_perf scene_failed grid="
                              << FormatGrid(grid.columns, grid.rows)
                              << " scene=" << scene << " run=" << run << '\n';
                    ok = false;
                    break;
                }
                results.push_back(result);
            }
            if (!ok) {
                break;
            }
        }
    }

    int exit_code = -1;
    if (g_previous_window_proc != nullptr) {
        SetWindowLongPtrW(
            hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_previous_window_proc));
        g_previous_window_proc = nullptr;
    }
    const bool closed = CloseWindow(window, &exit_code);
    for (RunResult& result : results) {
        result.close = closed;
        result.exit_code = exit_code;
        WriteResult(text, result);
    }
    if (!closed || exit_code != 0) {
        ok = false;
    }
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    SetProcessDPIAware();
    Options options;
    if (!ParseOptions(argc, argv, &options)) {
        PrintUsage();
        return 1;
    }
    if (options.help) {
        PrintUsage();
        return 0;
    }

    const std::string text_path = options.output_prefix + ".txt";
    const std::string csv_path = options.output_prefix + ".csv";
    std::ofstream text(text_path.c_str(), std::ios::out | std::ios::trunc);
    std::ofstream csv(csv_path.c_str(), std::ios::out | std::ios::trunc);
    if (!text.is_open() || !csv.is_open()) {
        std::cerr << "app_window_perf output_open=failed\n";
        return 1;
    }
    text << "# sutty P3-06a-1 AppWindow paint probe\n";
    text << "# grid scene run frames total/shell/text_build/background/overlay/"
            "text_draw/composition/cursor/scrollbar/present/gdi_text/fallback "
            "p50/p95/p99/max cpu private gdi user clean d2d close exit\n";
    csv << "grid,scene,run,frame,total_ms,shell_ms,text_build_ms,background_ms,"
           "overlay_ms,text_draw_ms,composition_ms,cursor_ms,scrollbar_ms,"
           "present_ms,gdi_text_ms,fallback_ms,text_runs,text_glyphs,"
           "text_backgrounds,text_decorations,text_tofu_boxes,brush_binds,"
           "text_blank_cells,text_non_blank_cells,private_usage_bytes,clean\n";

    bool ok = true;
    for (const GridSpec& grid : options.grids) {
        if (!RunGrid(options, grid, csv, text)) {
            ok = false;
            break;
        }
    }
    text.close();
    csv.close();
    if (!ok) {
        std::cout << "app_window_perf=failed\n";
        return 1;
    }
    std::cout << "app_window_perf=ok output=" << options.output_prefix
              << ".txt," << options.output_prefix << ".csv\n";
    return 0;
}
