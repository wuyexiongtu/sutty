// P1-06b b-3: AppWindow owns a single session worker seam. This test uses a
// deterministic worker so it can prove the UI-side contract without SSH:
// generation/grid gating, resize coordination, basic input retry, and async
// close ordering.

#include "app_window.h"
#include "click_sequence.h"

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using sutty::session::FrameSnapshot;
using sutty::session::FrameSnapshotPtr;
using sutty::session::SessionError;
using sutty::session::SessionErrorCode;
using sutty::session::SessionNotification;
using sutty::session::SessionObserver;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;

struct ResizeRequest {
    unsigned columns = 0;
    unsigned rows = 0;
};

sutty::ConnectionDialogResult CancelInitialDialog(HWND, sutty::ConnectionDraft*) {
    sutty::ConnectionDialogResult result;
    result.outcome = sutty::ConnectionDialogOutcome::kCanceled;
    return result;
}

class FakeSessionWorker final : public SessionWorker {
public:
    explicit FakeSessionWorker(SessionObserver* observer) : observer_(observer) {}

    bool Start(SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (started_) {
                return false;
            }
            started_ = true;
            state_ = SessionState::kRunning;
            has_terminal_status_ = false;
        }
        Notify(SessionNotification::kStateChanged);
        return true;
    }

    void RequestStop() noexcept override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_requested_ = true;
            if (state_ == SessionState::kIdle || state_ == SessionState::kStarting ||
                state_ == SessionState::kRunning) {
                state_ = SessionState::kStopping;
            }
        }
        cv_.notify_all();
    }

    void SetPresentationActive(bool) noexcept override {}

    bool WaitForStopped(unsigned timeout_ms) override {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto stopped = [this] {
            return state_ == SessionState::kClosed || state_ == SessionState::kFailed;
        };
        if (stopped()) {
            return true;
        }
        if (timeout_ms == 0) {
            return false;
        }
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), stopped);
    }

    bool PostInput(std::string_view utf8, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ != SessionState::kStarting && state_ != SessionState::kRunning) {
                if (error != nullptr) {
                    error->code = SessionErrorCode::kStopped;
                }
                return false;
            }
            if (fail_next_input_) {
                fail_next_input_ = false;
                if (error != nullptr) {
                    error->code = SessionErrorCode::kQueueFull;
                }
                return false;
            }
            inputs_.emplace_back(utf8);
        }
        return true;
    }

    bool PostKey(const sutty::terminal::KeyEvent& key,
                 SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kStarting &&
            state_ != SessionState::kRunning) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kStopped;
            }
            return false;
        }
        key_events_.push_back(key);
        return true;
    }

    bool PostMouse(const sutty::terminal::MouseEvent& mouse,
                   SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kStarting &&
            state_ != SessionState::kRunning) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kStopped;
            }
            return false;
        }
        mouse_events_.push_back(mouse);
        return true;
    }

    bool PostResize(unsigned columns, unsigned rows, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ != SessionState::kStarting && state_ != SessionState::kRunning) {
                if (error != nullptr) {
                    error->code = SessionErrorCode::kStopped;
                }
                return false;
            }
            resize_requests_.push_back(ResizeRequest{columns, rows});
        }
        return true;
    }

    bool PostScroll(int top_offset, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        if (top_offset < 0) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kInvalidArgument;
            }
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ != SessionState::kStarting && state_ != SessionState::kRunning) {
                if (error != nullptr) {
                    error->code = SessionErrorCode::kStopped;
                }
                return false;
            }
        }
        return true;
    }

    bool CopyText(const sutty::terminal::TextRange&, std::string* utf8,
                  SessionError* error) override {
        if (utf8 != nullptr) {
            utf8->clear();
        }
        if (error != nullptr) {
            error->Clear();
            error->code = SessionErrorCode::kInvalidArgument;
        }
        return false;
    }

    void SetConnectionState(SessionState state, std::uint8_t attempt,
                            std::uint8_t max_attempts,
                            std::uint32_t next_delay_ms) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = state;
            reconnect_attempt_ = attempt;
            reconnect_max_attempts_ = max_attempts;
            reconnect_next_delay_ms_ = next_delay_ms;
            has_terminal_status_ = false;
        }
        Notify(SessionNotification::kStateChanged);
    }

    bool RequestReconnect(SessionError* error) noexcept override {
        if (error != nullptr) {
            error->Clear();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ != SessionState::kDisconnected || stop_requested_) {
                if (error != nullptr) {
                    error->code = SessionErrorCode::kBusy;
                    error->detail = L"fake manual reconnect busy";
                }
                return false;
            }
            ++reconnect_requests_;
        }
        return true;
    }

    std::size_t reconnect_requests() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return reconnect_requests_;
    }

    FrameSnapshotPtr TakeLatestFrame() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (frames_.empty()) {
            return nullptr;
        }
        FrameSnapshotPtr latest = frames_.back();
        frames_.clear();
        return latest;
    }

    SessionStatus status() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (has_terminal_status_) {
            return terminal_status_;
        }
        SessionStatus result;
        result.state = state_;
        result.generation = generation_;
        result.reconnect_attempt = reconnect_attempt_;
        result.reconnect_max_attempts = reconnect_max_attempts_;
        result.reconnect_next_delay_ms = reconnect_next_delay_ms_;
        result.current_directory = current_directory_;
        return result;
    }

    void SetCurrentDirectory(std::string directory) {
        std::lock_guard<std::mutex> lock(mutex_);
        current_directory_ = std::move(directory);
    }

    void PushFrame(FrameSnapshotPtr frame) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            generation_ = frame->generation;
            frames_.push_back(std::move(frame));
        }
        Notify(SessionNotification::kFrameReady);
    }

    void NotifyStateChanged() {
        Notify(SessionNotification::kStateChanged);
    }

    void CompleteStop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = SessionState::kClosed;
            has_terminal_status_ = false;
        }
        cv_.notify_all();
    }

    void Fail(SessionStatus failed) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = failed.state;
            terminal_status_ = std::move(failed);
            has_terminal_status_ = true;
        }
        cv_.notify_all();
        Notify(SessionNotification::kStateChanged);
    }

    void FailNextInput() {
        std::lock_guard<std::mutex> lock(mutex_);
        fail_next_input_ = true;
    }

    bool stop_requested() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stop_requested_;
    }

    std::vector<std::string> inputs() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return inputs_;
    }

    std::vector<sutty::terminal::KeyEvent> key_events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return key_events_;
    }

    std::vector<sutty::terminal::MouseEvent> mouse_events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return mouse_events_;
    }

    std::vector<ResizeRequest> resize_requests() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return resize_requests_;
    }

private:
    void Notify(SessionNotification notification) {
        SessionObserver* observer = observer_;
        if (observer != nullptr) {
            observer->OnSessionNotification(notification);
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    SessionObserver* observer_ = nullptr;
    SessionState state_ = SessionState::kIdle;
    bool started_ = false;
    bool stop_requested_ = false;
    bool fail_next_input_ = false;
    bool has_terminal_status_ = false;
    SessionStatus terminal_status_;
    std::uint64_t generation_ = 0;
    std::uint8_t reconnect_attempt_ = 0;
    std::uint8_t reconnect_max_attempts_ = 0;
    std::uint32_t reconnect_next_delay_ms_ = 0;
    std::string current_directory_;
    std::size_t reconnect_requests_ = 0;
    std::deque<FrameSnapshotPtr> frames_;
    std::vector<std::string> inputs_;
    std::vector<sutty::terminal::KeyEvent> key_events_;
    std::vector<sutty::terminal::MouseEvent> mouse_events_;
    std::vector<ResizeRequest> resize_requests_;
};

FrameSnapshotPtr MakeFrame(
    unsigned columns,
    unsigned rows,
    std::uint64_t generation,
    wchar_t marker,
    unsigned cursor_row = 0,
    unsigned cursor_column = 0,
    std::uint8_t mouse_mode = 0) {
    auto frame = std::make_shared<FrameSnapshot>();
    frame->generation = generation;
    frame->screen.rows = rows;
    frame->screen.cols = columns;
    frame->screen.mouse_mode = mouse_mode;
    frame->screen.cursor.row = cursor_row;
    frame->screen.cursor.column = cursor_column;
    frame->screen.cursor.visible = true;
    frame->screen.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        frame->screen.lines[row].cells.resize(columns);
        frame->screen.lines[row].line_id = row + 1;
        if (row == 0 && columns > 0) {
            frame->screen.lines[row].cells[0].cluster.assign(1, marker);
            frame->screen.lines[row].cells[0].width_cells = 1;
        }
    }
    frame->damage.full = true;
    return frame;
}

FrameSnapshotPtr MakeTextFrame(unsigned columns, unsigned rows,
                               std::uint64_t generation,
                               const std::wstring& text) {
    auto frame = std::make_shared<FrameSnapshot>();
    frame->generation = generation;
    frame->screen.rows = rows;
    frame->screen.cols = columns;
    frame->screen.cursor.visible = true;
    frame->screen.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        frame->screen.lines[row].cells.resize(columns);
        frame->screen.lines[row].line_id = row + 1;
    }
    for (unsigned index = 0;
         index < text.size() && index < frame->screen.lines[0].cells.size();
         ++index) {
        frame->screen.lines[0].cells[index].cluster.assign(1, text[index]);
        frame->screen.lines[0].cells[index].width_cells = 1;
    }
    frame->damage.full = true;
    return frame;
}

bool HasMarker(const sutty::AppWindow& window, wchar_t marker) {
    const auto& snapshot = window.text_snapshot_for_testing();
    return snapshot.rows.size() > 0 && snapshot.rows[0].cells.size() > 0 &&
           snapshot.rows[0].cells[0].cluster == std::wstring(1, marker);
}

void PumpMessages(HWND hwnd, unsigned timeout_ms = 0) {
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
        Sleep(5);
    }
}

bool HasInput(const FakeSessionWorker& worker, const std::string& expected) {
    const std::vector<std::string> inputs = worker.inputs();
    for (const std::string& input : inputs) {
        if (input == expected) {
            return true;
        }
    }
    return false;
}

bool HasKey(const FakeSessionWorker& worker, sutty::terminal::Key expected) {
    const std::vector<sutty::terminal::KeyEvent> keys = worker.key_events();
    for (const auto& key : keys) {
        if (key.key == expected) {
            return true;
        }
    }
    return false;
}

bool HasKeyModifiers(const FakeSessionWorker& worker,
                     sutty::terminal::Key expected,
                     bool shift,
                     bool control,
                     bool alt) {
    const std::vector<sutty::terminal::KeyEvent> keys = worker.key_events();
    for (const auto& key : keys) {
        if (key.key == expected && key.shift == shift &&
            key.control == control && key.alt == alt) {
            return true;
        }
    }
    return false;
}

bool TestClickSequence() {
    sutty::app::ClickSequence sequence;
    sutty::terminal::TextPoint cell{10, 2};
    if (sequence.Press(1000, cell, false, 500) != 1 || sequence.count() != 1) {
        return false;
    }
    if (sequence.Press(1100, cell, true, 500) != 2 || sequence.count() != 2) {
        return false;
    }
    if (sequence.Press(1200, cell, false, 500) != 3 || sequence.count() != 0) {
        return false;
    }
    if (sequence.Press(1300, cell, false, 500) != 1 || sequence.count() != 1) {
        return false;
    }
    if (sequence.Press(1400, sutty::terminal::TextPoint{10, 3}, false, 500) !=
            1 ||
        sequence.count() != 1) {
        return false;
    }

    sequence.Reset();
    if (sequence.Press(2000, cell, true, 500) != 2 || sequence.count() != 2) {
        return false;
    }
    if (sequence.Press(2600, cell, false, 500) != 1 || sequence.count() != 1) {
        return false;
    }
    return true;
}

// AUD-09: the close-confirmation modal pumps thread messages. A host-key
// rejection dispatched inside it resets the tab in place and frees the old
// SessionTab; the close path must re-resolve by id instead of using it.
bool TestCloseConfirmTabReset() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.PrepareSessionTabForTesting(1);
    auto owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* fake = owner.get();
    if (!fake->Start(nullptr)) {
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(owner));
    window.PrepareSessionTabForTesting(2);
    window.ActivateSessionTabForTesting(1);
    PumpMessages(window.hwnd());

    bool reset_seen = false;
    window.SetCloseConfirmationActionForTesting([&] {
        SessionStatus failed;
        failed.state = SessionState::kFailed;
        failed.end_reason = sutty::session::SessionEndReason::kStartFailed;
        failed.error.code = SessionErrorCode::kSshFailure;
        failed.error.ssh_stage = sutty::ssh::SshStage::kHostKeyUnknown;
        fake->Fail(std::move(failed));
        PumpMessages(window.hwnd());
        reset_seen = window.live_session_count_for_testing() == 0;
    });
    const bool closed = window.RequestCloseSessionTabWithConfirmForTesting(1);
    const bool survived = reset_seen && closed &&
                          window.active_tab_id_for_testing() == 2 &&
                          window.session_tab_count_for_testing() == 1 &&
                          !window.session_tab_closing_for_testing(2);
    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    PumpMessages(window.hwnd(), 300);
    return survived && IsWindow(window.hwnd()) == FALSE;
}

// AUD-11/12: the stop and input-retry timers are window-owned and poll every
// tab. Switching away must neither strand a background tab's queued input nor
// leave a stopping background tab unfinished after its worker completes.
bool TestCrossTabTimers() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.PrepareSessionTabForTesting(1);
    auto owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* fake = owner.get();
    if (!fake->Start(nullptr)) {
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(owner));
    PumpMessages(window.hwnd());

    fake->FailNextInput();
    SendMessageW(window.hwnd(), WM_CHAR, L'R', 1);
    const bool retry_armed =
        window.pending_input_for_testing() == "R" &&
        window.input_retry_timer_active_for_testing() &&
        window.session_input_retry_timer_active_for_testing();

    window.PrepareSessionTabForTesting(2);
    PumpMessages(window.hwnd(), 150);
    const bool background_flushed =
        HasInput(*fake, "R") &&
        !window.session_input_retry_timer_active_for_testing();

    window.ActivateSessionTabForTesting(1);
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionDisconnect), 0);
    const bool stop_armed = window.session_stop_pending_for_testing() &&
                            window.session_stop_timer_active_for_testing();

    window.ActivateSessionTabForTesting(2);
    PumpMessages(window.hwnd(), 100);
    const bool stop_timer_kept = window.session_stop_timer_active_for_testing();

    // CompleteStop deliberately sends no notification: only the shared stop
    // timer can observe the background tab reaching its terminal state.
    fake->CompleteStop();
    PumpMessages(window.hwnd(), 300);
    const bool background_stopped =
        !window.session_stop_timer_active_for_testing() &&
        window.session_status_for_tab_testing(1).state == SessionState::kClosed;

    window.ActivateSessionTabForTesting(1);
    const bool stop_cleared = !window.session_stop_pending_for_testing();

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    PumpMessages(window.hwnd(), 500);
    return retry_armed && background_flushed && stop_armed && stop_timer_kept &&
           background_stopped && stop_cleared && IsWindow(window.hwnd()) == FALSE;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!window.Create(SW_HIDE)) {
        std::printf("app_window_session create=failed exit=1\n");
        return 1;
    }
    window.layout_for_testing();

    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();
    const bool static_before =
        rows > 1 && columns > 1 && !window.has_screen_snapshot_for_testing() &&
        window.text_snapshot_for_testing().rows.size() == rows;
    window.SetConnectionDialogFactoryForTesting(&CancelInitialDialog);
    bool initial_canceled = false;
    const bool initial_cancel =
        !window.PromptInitialConnection(&initial_canceled) &&
        initial_canceled && window.session_tab_count_for_testing() == 0 &&
        window.active_tab_id_for_testing() == 0 &&
        !window.session_active() && !window.has_screen_snapshot_for_testing();
    window.SetConnectionDialogFactoryForTesting(nullptr);
    const bool click_sequence = TestClickSequence();

    auto fake_owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* fake = fake_owner.get();
    if (!fake->Start(nullptr)) {
        std::printf("app_window_session fake_start=failed exit=1\n");
        return 1;
    }
    window.AdoptSessionWorkerForTesting(std::move(fake_owner));

    // A real frame replaces the static sample.
    fake->PushFrame(MakeFrame(columns, rows, 1, L'A'));
    PumpMessages(window.hwnd());
    const bool first_frame =
        window.has_screen_snapshot_for_testing() &&
        window.has_received_screen_snapshot_for_testing() && HasMarker(window, L'A');

    // Status bar context: the target identity and the shell-reported OSC 7
    // directory are visible, without the old technical STATUS/font prefix.
    window.set_active_tab_connection_for_testing(L"jm", L"build-host", 2222);
    fake->SetCurrentDirectory("/home/jm/work");
    fake->NotifyStateChanged();
    PumpMessages(window.hwnd());
    const std::wstring context_status = window.status_text_for_testing();
    const bool status_context =
        context_status.find(L"STATUS:") == std::wstring::npos &&
        context_status.find(L"jm@build-host:2222  /home/jm/work") !=
            std::wstring::npos;
    fake->SetCurrentDirectory("");
    fake->NotifyStateChanged();
    PumpMessages(window.hwnd());
    const bool status_cwd_missing =
        window.status_text_for_testing().find(L"cwd not reported") !=
        std::wstring::npos;
    window.set_active_tab_connection_for_testing(L"", L"", 0);

    // Same generation is a duplicate; old dimensions are stale.
    fake->PushFrame(MakeFrame(columns, rows, 1, L'Z'));
    PumpMessages(window.hwnd());
    const bool duplicate_ignored = HasMarker(window, L'A');

    auto stale_size = MakeFrame(columns - 1, rows, 2, L'Q');
    fake->PushFrame(std::move(stale_size));
    PumpMessages(window.hwnd());
    const bool old_size_ignored = HasMarker(window, L'A');

    // A newer generation with the correct grid is applied.
    fake->PushFrame(MakeFrame(columns, rows, 3, L'B'));
    PumpMessages(window.hwnd());
    const bool newer_applied = HasMarker(window, L'B');

    // SetScreenSnapshot rejection must keep the previous frame intact.
    fake->PushFrame(MakeFrame(columns, rows, 4, L'X', rows, 0));
    PumpMessages(window.hwnd());
    const bool rejected_kept_previous =
        window.has_screen_snapshot_for_testing() && HasMarker(window, L'B') &&
        window.status_text_for_testing().find(L"frame rejected") != std::wstring::npos;

    // A recovered frame clears the visible rejection state.
    fake->PushFrame(MakeFrame(columns, rows, 5, L'C'));
    PumpMessages(window.hwnd());
    const bool recovered = window.has_screen_snapshot_for_testing() &&
                           HasMarker(window, L'C') &&
                           window.status_text_for_testing().find(L"frame rejected") ==
                               std::wstring::npos;

    // WM_SIZE must clear the stale grid content, ask the worker for the new
    // geometry, and never resurrect the static sample after a real frame.
    RECT outer{};
    GetWindowRect(window.hwnd(), &outer);
    SetWindowPos(
        window.hwnd(),
        nullptr,
        0,
        0,
        outer.right - outer.left + 240,
        outer.bottom - outer.top,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    SendMessageW(window.hwnd(), WM_SIZE, SIZE_RESTORED, 0);
    PumpMessages(window.hwnd());

    const unsigned resized_columns = window.grid_columns();
    const unsigned resized_rows = window.grid_rows();
    const std::vector<ResizeRequest> resizes = fake->resize_requests();
    const bool resize_sent =
        resized_columns > columns &&
        !resizes.empty() && resizes.back().columns == resized_columns &&
        resizes.back().rows == resized_rows;
    const bool cleared_for_pending =
        window.has_received_screen_snapshot_for_testing() &&
        !window.has_screen_snapshot_for_testing() &&
        window.text_snapshot_for_testing().rows.empty();

    // An old-size frame that was already queued before the resize is rejected.
    fake->PushFrame(MakeFrame(columns, rows, 6, L'D'));
    PumpMessages(window.hwnd());
    const bool old_frame_after_resize_ignored =
        !window.has_screen_snapshot_for_testing() &&
        window.text_snapshot_for_testing().rows.empty();

    fake->PushFrame(MakeFrame(resized_columns, resized_rows, 7, L'E'));
    PumpMessages(window.hwnd());
    const bool resized_frame_applied =
        window.has_screen_snapshot_for_testing() && HasMarker(window, L'E');

    // P3-02b-3: a local double click selects the word, and a third press
    // selects the whole visible line. The frame stays in the primary screen.
    fake->PushFrame(MakeTextFrame(resized_columns, resized_rows, 9, L"word"));
    PumpMessages(window.hwnd());
    const int word_x = static_cast<int>(window.grid_origin_x()) +
                       static_cast<int>(window.grid_cell_width()) * 2 +
                       static_cast<int>(window.grid_cell_width()) / 2;
    const int word_y = static_cast<int>(window.grid_origin_y()) +
                       static_cast<int>(window.grid_cell_height()) / 2;
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(word_x, word_y));
    SendMessageW(window.hwnd(), WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(word_x, word_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(word_x, word_y));
    const bool word_selection =
        window.has_selection_for_testing() &&
        window.selection_anchor_for_testing().line_id == 1 &&
        window.selection_anchor_for_testing().column == 0 &&
        window.selection_focus_for_testing().line_id == 1 &&
        window.selection_focus_for_testing().column == 3 &&
        !window.selection_drag_active_for_testing();

    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(word_x, word_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(word_x, word_y));
    const bool line_selection =
        window.has_selection_for_testing() &&
        window.selection_anchor_for_testing().line_id == 1 &&
        window.selection_anchor_for_testing().column == 0 &&
        window.selection_focus_for_testing().line_id == 1 &&
        window.selection_focus_for_testing().column == resized_columns - 1 &&
        !window.selection_drag_active_for_testing();

    // Shift only bypasses remote reporting; it must not change word/line
    // selection semantics.
    window.SetSessionModifiersForTesting(true, false, false);
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_SHIFT,
                 MAKELPARAM(word_x, word_y));
    SendMessageW(window.hwnd(), WM_LBUTTONDBLCLK, MK_SHIFT,
                 MAKELPARAM(word_x, word_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, MK_SHIFT,
                 MAKELPARAM(word_x, word_y));
    const bool shift_word_selection =
        window.selection_anchor_for_testing().column == 0 &&
        window.selection_focus_for_testing().column == 3 &&
        !window.selection_drag_active_for_testing();
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_SHIFT,
                 MAKELPARAM(word_x, word_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, MK_SHIFT,
                 MAKELPARAM(word_x, word_y));
    window.ClearSessionModifiersForTesting();
    const bool shift_line_selection =
        window.selection_focus_for_testing().column == resized_columns - 1 &&
        !window.selection_drag_active_for_testing();

    // A third press on a different cell must start a new single click, not
    // inherit the double-click chain and select a line.
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(word_x, word_y));
    SendMessageW(window.hwnd(), WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(word_x, word_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(word_x, word_y));
    const int other_x = static_cast<int>(window.grid_origin_x()) +
                        static_cast<int>(window.grid_cell_width()) / 2;
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(other_x, word_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(other_x, word_y));
    const bool different_cell_reset =
        window.selection_anchor_for_testing().column == 0 &&
        window.selection_focus_for_testing().column == 0 &&
        !window.selection_drag_active_for_testing();

    // F-04: a frame that enabled 1003 mouse reporting routes a plain click
    // through the worker instead of starting a local selection. The worker is
    // the only owner of the live mode/protocol encoding.
    fake->PushFrame(MakeFrame(resized_columns, resized_rows, 10, L'F', 0, 0, 3));
    PumpMessages(window.hwnd());
    const bool mouse_frame_applied =
        window.has_screen_snapshot_for_testing() && HasMarker(window, L'F');

    const int grid_x = static_cast<int>(window.grid_origin_x()) +
                       static_cast<int>(window.grid_cell_width()) * 2 +
                       static_cast<int>(window.grid_cell_width()) / 2;
    const int grid_y = static_cast<int>(window.grid_origin_y()) +
                       static_cast<int>(window.grid_cell_height()) * 1 +
                       static_cast<int>(window.grid_cell_height()) / 2;
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(grid_x, grid_y));
    SendMessageW(window.hwnd(), WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(grid_x, grid_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(grid_x, grid_y));

    const std::vector<sutty::terminal::MouseEvent> mouse_events =
        fake->mouse_events();
    bool mouse_down = false;
    bool mouse_move = false;
    bool mouse_up = false;
    for (const auto& event : mouse_events) {
        mouse_down |= event.action == sutty::terminal::MouseAction::kButtonDown &&
                      event.button == sutty::terminal::MouseButton::kLeft &&
                      event.row == 1 && event.column == 2;
        mouse_move |= event.action == sutty::terminal::MouseAction::kMove &&
                      event.row == 1 && event.column == 2;
        mouse_up |= event.action == sutty::terminal::MouseAction::kButtonUp &&
                    event.button == sutty::terminal::MouseButton::kLeft &&
                    event.row == 1 && event.column == 2;
    }
    const bool remote_mouse =
        mouse_frame_applied && mouse_down && mouse_move && mouse_up;

    // A wheel notch over the grid becomes a remote 1000 report, not local
    // scrollback movement.
    const std::size_t mouse_before_wheel = fake->mouse_events().size();
    POINT wheel_point{grid_x, grid_y};
    ClientToScreen(window.hwnd(), &wheel_point);
    SendMessageW(window.hwnd(), WM_MOUSEWHEEL,
                 MAKEWPARAM(0, WHEEL_DELTA),
                 MAKELPARAM(wheel_point.x, wheel_point.y));
    bool remote_wheel = false;
    for (const auto& event : fake->mouse_events()) {
        if (event.action == sutty::terminal::MouseAction::kButtonDown &&
            event.button == sutty::terminal::MouseButton::kWheelUp &&
            event.row == 1 && event.column == 2) {
            remote_wheel = true;
            break;
        }
    }
    remote_wheel &= fake->mouse_events().size() > mouse_before_wheel;

    // The scrollbar still owns its thumb while mouse reporting is enabled.
    window.set_scroll_state_for_testing(1, 0);
    const sutty::app::ScrollbarGeometry scrollbar =
        window.scrollbar_geometry_for_testing();
    const std::size_t mouse_before_scrollbar = fake->mouse_events().size();
    const int scrollbar_x = (scrollbar.thumb.left + scrollbar.thumb.right) / 2;
    const int scrollbar_y = (scrollbar.thumb.top + scrollbar.thumb.bottom) / 2;
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(scrollbar_x, scrollbar_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(scrollbar_x, scrollbar_y));
    const bool scrollbar_priority =
        scrollbar.visible &&
        fake->mouse_events().size() == mouse_before_scrollbar;
    window.set_scroll_state_for_testing(0, 0);

    // Shift must remain the local-selection escape hatch while reporting is on.
    const std::size_t mouse_before_shift = fake->mouse_events().size();
    window.SetSessionModifiersForTesting(true, false, false);
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_SHIFT,
                 MAKELPARAM(grid_x, grid_y));
    const bool shift_drag_active = window.selection_drag_active_for_testing();
    SendMessageW(window.hwnd(), WM_LBUTTONUP, MK_SHIFT,
                 MAKELPARAM(grid_x, grid_y));
    window.ClearSessionModifiersForTesting();
    const bool shift_selection =
        fake->mouse_events().size() == mouse_before_shift &&
        window.has_selection_for_testing() && shift_drag_active &&
        !window.selection_drag_active_for_testing();

    // P3-02b-1: the real window class must produce double-click messages.
    const bool class_style =
        (GetClassLongPtrW(window.hwnd(), GCL_STYLE) & CS_DBLCLKS) != 0;

    // A remote double click is two complete press/release pairs. The second
    // press arrives as WM_LBUTTONDBLCLK and must be re-sent to the worker.
    const std::size_t mouse_before_double = fake->mouse_events().size();
    SendMessageW(window.hwnd(), WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(grid_x, grid_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(grid_x, grid_y));
    bool double_down = false;
    bool double_up = false;
    const auto& double_events = fake->mouse_events();
    for (std::size_t index = mouse_before_double;
         index < double_events.size(); ++index) {
        double_down |=
            double_events[index].action ==
                sutty::terminal::MouseAction::kButtonDown &&
            double_events[index].button ==
                sutty::terminal::MouseButton::kLeft;
        double_up |=
            double_events[index].action ==
                sutty::terminal::MouseAction::kButtonUp &&
            double_events[index].button ==
                sutty::terminal::MouseButton::kLeft;
    }
    const bool remote_double =
        double_down && double_up &&
        double_events.size() == mouse_before_double + 2;

    // The third remote press is another complete pair and must not create a
    // local line selection.
    const std::size_t mouse_before_remote_triple = fake->mouse_events().size();
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(grid_x, grid_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(grid_x, grid_y));
    const bool remote_triple =
        fake->mouse_events().size() == mouse_before_remote_triple + 2 &&
        !window.has_selection_for_testing();

    // With Shift, the same double click is local word selection and writes
    // zero mouse bytes even though mouse reporting is enabled.
    const std::size_t mouse_before_shift_double = fake->mouse_events().size();
    window.SetSessionModifiersForTesting(true, false, false);
    SendMessageW(window.hwnd(), WM_LBUTTONDBLCLK, MK_SHIFT,
                 MAKELPARAM(grid_x, grid_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, MK_SHIFT,
                 MAKELPARAM(grid_x, grid_y));
    window.ClearSessionModifiersForTesting();
    const bool shift_remote_double =
        fake->mouse_events().size() == mouse_before_shift_double &&
        window.has_selection_for_testing();

    // AUD-21: losing capture while the remote button is held sends one
    // kButtonUp at the last reported cell and clears the pressed state.
    const std::size_t mouse_before_capture_loss = fake->mouse_events().size();
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(grid_x, grid_y));
    SendMessageW(window.hwnd(), WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(grid_x, grid_y));
    SendMessageW(window.hwnd(), WM_CAPTURECHANGED, 0, 0);
    bool capture_up = false;
    const std::vector<sutty::terminal::MouseEvent> capture_events =
        fake->mouse_events();
    for (std::size_t index = mouse_before_capture_loss;
         index < capture_events.size(); ++index) {
        capture_up |=
            capture_events[index].action ==
                sutty::terminal::MouseAction::kButtonUp &&
            capture_events[index].button ==
                sutty::terminal::MouseButton::kLeft &&
            capture_events[index].row == 1 &&
            capture_events[index].column == 2;
    }
    const std::size_t mouse_after_capture_loss = capture_events.size();
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(grid_x, grid_y));
    const bool capture_release =
        capture_up &&
        mouse_after_capture_loss == mouse_before_capture_loss + 3 &&
        fake->mouse_events().size() == mouse_after_capture_loss;

    // AUD-21: scrolling while a remote button is held releases it first.
    window.set_scroll_state_for_testing(5, 0);
    const std::size_t mouse_before_scroll_release = fake->mouse_events().size();
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(grid_x, grid_y));
    window.SetSessionModifiersForTesting(true, false, false);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_PRIOR, 0);
    window.ClearSessionModifiersForTesting();
    bool scroll_up = false;
    const std::vector<sutty::terminal::MouseEvent> scroll_events =
        fake->mouse_events();
    for (std::size_t index = mouse_before_scroll_release;
         index < scroll_events.size(); ++index) {
        scroll_up |=
            scroll_events[index].action ==
                sutty::terminal::MouseAction::kButtonUp &&
            scroll_events[index].button ==
                sutty::terminal::MouseButton::kLeft &&
            scroll_events[index].row == 1 &&
            scroll_events[index].column == 2;
    }
    const bool scroll_release =
        scroll_up &&
        scroll_events.size() == mouse_before_scroll_release + 2;
    window.set_scroll_state_for_testing(0, 0);

    // Basic input: text, controls, arrows, Ctrl letters, surrogate pairs.
    SendMessageW(window.hwnd(), WM_CHAR, L'A', 1);
    SendMessageW(window.hwnd(), WM_CHAR, L'\r', 1);
    SendMessageW(window.hwnd(), WM_CHAR, L'\b', 1);
    SendMessageW(window.hwnd(), WM_CHAR, L'\t', 1);
    SendMessageW(window.hwnd(), WM_CHAR, 0x1B, 1);
    SendMessageW(window.hwnd(), WM_CHAR, 0x03, 1);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_UP, 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_HOME, 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_END, 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_DELETE, 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_LEFT, 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_RIGHT, 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_INSERT, 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_PRIOR, 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_NEXT, 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_F1, 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_F12, 0);
    window.SetSessionModifiersForTesting(false, false, true);
    SendMessageW(window.hwnd(), WM_SYSKEYDOWN, VK_UP, 0);
    window.ClearSessionModifiersForTesting();
    SendMessageW(window.hwnd(), WM_CHAR, L'\x4E2D', 1);
    SendMessageW(window.hwnd(), WM_CHAR, 0xD83D, 1);
    SendMessageW(window.hwnd(), WM_CHAR, 0xDE00, 1);

    const bool text_input = HasInput(*fake, "A");
    const bool controls =
        HasInput(*fake, "\r") && HasInput(*fake, "\b") && HasInput(*fake, "\t") &&
        HasInput(*fake, "\x1b") && HasInput(*fake, "\x03");
    const bool keys =
        HasKey(*fake, sutty::terminal::Key::kUp) &&
        HasKey(*fake, sutty::terminal::Key::kHome) &&
        HasKey(*fake, sutty::terminal::Key::kEnd) &&
        HasKey(*fake, sutty::terminal::Key::kDelete) &&
        HasKey(*fake, sutty::terminal::Key::kLeft) &&
        HasKey(*fake, sutty::terminal::Key::kRight) &&
        HasKey(*fake, sutty::terminal::Key::kInsert) &&
        HasKey(*fake, sutty::terminal::Key::kPageUp) &&
        HasKey(*fake, sutty::terminal::Key::kPageDown) &&
        HasKey(*fake, sutty::terminal::Key::kF1) &&
        HasKey(*fake, sutty::terminal::Key::kF12);
    const bool alt_key = HasKeyModifiers(*fake, sutty::terminal::Key::kUp,
                                        false, false, true);
    const bool cjk = HasInput(*fake, "\xE4\xB8\xAD");
    const bool surrogate =
        HasInput(*fake, "\xF0\x9F\x98\x80");

    // AUD-25: Alt+letter reaches the session as ESC+char (Meta). AltGr
    // (Ctrl+Alt) and Alt plus a control character keep their default handling.
    window.SetSessionModifiersForTesting(false, false, true);
    SendMessageW(window.hwnd(), WM_SYSCHAR, L'b', (1L << 29));
    const bool alt_meta = HasInput(*fake, "\x1b" "b");
    window.SetSessionModifiersForTesting(false, true, true);
    const std::size_t inputs_before_altgr = fake->inputs().size();
    SendMessageW(window.hwnd(), WM_SYSCHAR, L'q', (1L << 29));
    const bool altgr_ignored = fake->inputs().size() == inputs_before_altgr;
    window.SetSessionModifiersForTesting(false, false, true);
    SendMessageW(window.hwnd(), WM_SYSCHAR, L'\x01', (1L << 29));
    const bool alt_control_ignored =
        fake->inputs().size() == inputs_before_altgr;
    window.ClearSessionModifiersForTesting();

    // A rejected PostInput keeps the bytes and retries on the next wake-up.
    fake->FailNextInput();
    SendMessageW(window.hwnd(), WM_CHAR, L'R', 1);
    const bool retry_kept = window.pending_input_for_testing() == "R";
    fake->NotifyStateChanged();
    PumpMessages(window.hwnd());
    const bool retry_sent = HasInput(*fake, "R") &&
                            window.pending_input_for_testing().empty();

    // P2-07c-3 background isolation: a reconnect on a non-active tab must
    // update only that tab's input/read-only flags and must never leak into
    // the active tab's status or input state.
    const std::uint32_t foreground_tab_id = window.active_tab_id_for_testing();
    window.PrepareSessionTabForTesting(2);
    std::unique_ptr<FakeSessionWorker> background_worker =
        std::make_unique<FakeSessionWorker>(
            window.session_observer_for_testing());
    FakeSessionWorker* background_fake = background_worker.get();
    window.AdoptSessionWorkerForTesting(std::move(background_worker));
    window.ActivateSessionTabForTesting(foreground_tab_id);
    PumpMessages(window.hwnd());
    background_fake->SetConnectionState(SessionState::kReconnecting, 1, 5, 1000);
    PumpMessages(window.hwnd());
    const bool background_isolated =
        window.session_read_only_for_tab_testing(2) &&
        !window.session_input_enabled_for_tab_testing(2) &&
        !window.session_read_only_for_testing() &&
        window.session_input_enabled_for_testing() &&
        window.live_session_count_for_testing() == 2 &&
        window.status_text_for_testing().find(L"connection lost") ==
            std::wstring::npos;

    // P2-07c-3: reconnect is a non-terminal read-only state. The same worker
    // must keep the last frame visible, reject input, and expose the exact
    // connection-loss status text; reconnect success restores input.
    fake->SetConnectionState(SessionState::kReconnecting, 1, 5, 1000);
    PumpMessages(window.hwnd());
    const std::wstring reconnect_status = window.status_text_for_testing();
    const bool reconnect_text =
        reconnect_status.find(L"connection lost — reconnecting 1/5") !=
        std::wstring::npos;
    const bool reconnect_read_only =
        window.session_read_only_for_testing() &&
        !window.session_input_enabled_for_testing();
    const std::size_t inputs_before_reconnect = fake->inputs().size();
    SendMessageW(window.hwnd(), WM_CHAR, L'X', 1);
    PumpMessages(window.hwnd());
    const bool reconnect_input_rejected =
        fake->inputs().size() == inputs_before_reconnect &&
        window.pending_input_for_testing().empty();
    HMENU session_menu = GetSubMenu(window.menu(), 3);
    const UINT disconnect_state =
        session_menu != nullptr
            ? GetMenuState(session_menu, static_cast<UINT>(
                                           sutty::CommandId::kSessionDisconnect),
                           MF_BYCOMMAND)
            : static_cast<UINT>(-1);
    const UINT reconnect_state =
        session_menu != nullptr
            ? GetMenuState(session_menu, static_cast<UINT>(
                                           sutty::CommandId::kSessionReconnect),
                           MF_BYCOMMAND)
            : static_cast<UINT>(-1);
    const bool reconnect_close_confirmation =
        window.tab_close_confirmation_required_for_testing(
            window.active_tab_id_for_testing());
    const bool reconnect_menu =
        disconnect_state != static_cast<UINT>(-1) &&
        (disconnect_state & (MF_GRAYED | MF_DISABLED)) == 0 &&
        reconnect_state != static_cast<UINT>(-1) &&
        (reconnect_state & (MF_GRAYED | MF_DISABLED)) != 0;

    fake->SetConnectionState(SessionState::kDisconnected, 5, 5, 0);
    PumpMessages(window.hwnd());
    const bool disconnected_text =
        window.status_text_for_testing().find(
            L"connection lost — auto reconnect stopped; Session > Reconnect") !=
        std::wstring::npos;
    const bool disconnected_read_only =
        window.session_read_only_for_testing() &&
        !window.session_input_enabled_for_testing();
    const UINT disconnected_reconnect_state =
        session_menu != nullptr
            ? GetMenuState(session_menu, static_cast<UINT>(
                                           sutty::CommandId::kSessionReconnect),
                           MF_BYCOMMAND)
            : static_cast<UINT>(-1);
    const bool disconnected_menu =
        disconnected_reconnect_state != static_cast<UINT>(-1) &&
        (disconnected_reconnect_state & (MF_GRAYED | MF_DISABLED)) == 0;
    const std::uint32_t manual_tab_count =
        window.session_tab_count_for_testing();
    const std::uint32_t manual_tab_id = window.active_tab_id_for_testing();
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionReconnect), 0);
    PumpMessages(window.hwnd());
    const bool manual_requested =
        fake->reconnect_requests() == 1 &&
        window.session_tab_count_for_testing() == manual_tab_count &&
        window.active_tab_id_for_testing() == manual_tab_id;

    fake->SetConnectionState(SessionState::kReconnecting, 1, 5, 0);
    PumpMessages(window.hwnd());
    const bool manual_status =
        window.status_text_for_testing().find(
            L"connection lost — reconnecting 1/5") != std::wstring::npos;

    fake->SetConnectionState(SessionState::kRunning, 0, 0, 0);
    PumpMessages(window.hwnd());
    const bool reconnect_restored =
        !window.session_read_only_for_testing() &&
        window.session_input_enabled_for_testing();
    SendMessageW(window.hwnd(), WM_CHAR, L'Y', 1);
    PumpMessages(window.hwnd());
    const bool reconnect_input_restored = HasInput(*fake, "Y");

    // WM_CLOSE must not destroy the HWND while the worker is still stopping.
    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    const bool close_deferred =
        IsWindow(window.hwnd()) != FALSE &&
        window.session_stop_pending_for_testing() && fake->stop_requested();
    fake->CompleteStop();
    background_fake->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    const bool close_completed = IsWindow(window.hwnd()) == FALSE;

    // P1-09a-2: a terminal start failure owns the status bar and requests the
    // foreground-only dialog once. The fake worker reports auth metadata, and
    // a secret-laden detail must never reach the visible text.
    bool failure_status = false;
    bool failure_prompt_policy = false;
    bool failure_prompted = false;
    bool failure_no_secret = false;
    {
        sutty::AppWindow fail_window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
        if (fail_window.Create(SW_HIDE)) {
            fail_window.layout_for_testing();
            auto fail_owner = std::make_unique<FakeSessionWorker>(
                fail_window.session_observer_for_testing());
            FakeSessionWorker* fail_worker = fail_owner.get();
            fail_worker->Start(nullptr);
            fail_window.AdoptSessionWorkerForTesting(std::move(fail_owner));

            failure_prompt_policy =
                fail_window.start_failure_prompt_allowed_for_testing(
                    fail_window.hwnd()) &&
                !fail_window.start_failure_prompt_allowed_for_testing(nullptr);
            fail_window.set_start_failure_modal_suppressed_for_testing(true);

            SessionStatus failed;
            failed.state = SessionState::kFailed;
            failed.end_reason =
                sutty::session::SessionEndReason::kStartFailed;
            failed.error.code = SessionErrorCode::kSshFailure;
            failed.error.ssh_stage = sutty::ssh::SshStage::kAuth;
            failed.error.ssh_source = sutty::ssh::SshErrorSource::kLibssh2;
            failed.error.ssh_code = -18;
            failed.error.detail =
                L"hunter2 C:\\Users\\jm\\.ssh\\id_rsa passphrase";
            fail_worker->Fail(std::move(failed));
            PumpMessages(fail_window.hwnd());

            wchar_t expected[160];
            swprintf_s(
                expected,
                std::size(expected),
                L"STATUS: connect failed \u2014 authentication failed  "
                L"grid=%ux%u",
                fail_window.grid_columns(), fail_window.grid_rows());
            const std::wstring text = fail_window.status_text_for_testing();
            failure_status = text == expected;
            failure_no_secret =
                text.find(L"hunter2") == std::wstring::npos &&
                text.find(L"C:\\Users\\jm\\.ssh\\id_rsa") ==
                    std::wstring::npos &&
                text.find(L"passphrase") == std::wstring::npos;
            failure_prompted =
                fail_window.start_failure_prompted_for_testing();
        }
    }

    const bool close_confirm_reset = TestCloseConfirmTabReset();
    const bool cross_tab_timers = TestCrossTabTimers();

    const bool pass = static_before && initial_cancel && first_frame &&
                      status_context && status_cwd_missing && duplicate_ignored &&
                      old_size_ignored && newer_applied &&
                      rejected_kept_previous && recovered && resize_sent &&
                      cleared_for_pending && old_frame_after_resize_ignored &&
                      resized_frame_applied && remote_mouse && remote_wheel &&
                      scrollbar_priority && shift_selection &&
                      word_selection && line_selection &&
                      shift_word_selection && shift_line_selection &&
                      different_cell_reset &&
                      class_style && remote_double && remote_triple &&
                      shift_remote_double && click_sequence &&
                      capture_release && scroll_release &&
                      text_input && controls && keys &&
                      alt_key && cjk && surrogate &&
                      alt_meta && altgr_ignored && alt_control_ignored &&
                      retry_kept && retry_sent &&
                      reconnect_text && reconnect_read_only &&
                      reconnect_input_rejected && reconnect_menu &&
                      reconnect_close_confirmation &&
                      disconnected_text && disconnected_read_only &&
                      disconnected_menu && manual_requested && manual_status &&
                      reconnect_restored && reconnect_input_restored &&
                      background_isolated &&
                      close_deferred && close_completed &&
                      failure_status && failure_prompt_policy &&
                      failure_prompted && failure_no_secret &&
                      close_confirm_reset && cross_tab_timers;

    std::printf(
        "app_window_session static=%d initial_cancel=%d first=%d status_context=%d status_cwd_missing=%d "
        "duplicate=%d old_size=%d "
        "newer=%d rejected_kept=%d recovered=%d resize_sent=%d cleared=%d "
        "old_after_resize=%d resized_frame=%d remote_mouse=%d remote_wheel=%d "
        "scrollbar_priority=%d shift_selection=%d "
        "word_selection=%d line_selection=%d "
        "shift_word=%d shift_line=%d different_cell=%d "
        "remote_triple=%d shift_remote_double=%d "
        "click_sequence=%d class_style=%d remote_double=%d "
        "capture_release=%d scroll_release=%d "
        "text=%d controls=%d keys=%d "
        "alt_key=%d cjk=%d surrogate=%d alt_meta=%d altgr=%d alt_ctrl=%d "
        "retry_kept=%d retry_sent=%d "
        "reconnect_text=%d reconnect_readonly=%d reconnect_input=%d "
        "reconnect_menu=%d disconnected_text=%d disconnected_readonly=%d "
        "disconnected_menu=%d manual_requested=%d manual_status=%d "
        "reconnect_close_confirm=%d "
        "reconnect_restored=%d reconnect_input_restored=%d "
        "background_isolated=%d "
        "close_deferred=%d close=%d fail_status=%d fail_prompt_policy=%d "
        "fail_prompted=%d fail_no_secret=%d close_confirm_reset=%d "
        "cross_tab_timers=%d exit=%d\n",
        static_before ? 1 : 0,
        initial_cancel ? 1 : 0,
        first_frame ? 1 : 0,
        status_context ? 1 : 0,
        status_cwd_missing ? 1 : 0,
        duplicate_ignored ? 1 : 0,
        old_size_ignored ? 1 : 0,
        newer_applied ? 1 : 0,
        rejected_kept_previous ? 1 : 0,
        recovered ? 1 : 0,
        resize_sent ? 1 : 0,
        cleared_for_pending ? 1 : 0,
        old_frame_after_resize_ignored ? 1 : 0,
        resized_frame_applied ? 1 : 0,
        remote_mouse ? 1 : 0,
        remote_wheel ? 1 : 0,
        scrollbar_priority ? 1 : 0,
        shift_selection ? 1 : 0,
        word_selection ? 1 : 0,
        line_selection ? 1 : 0,
        shift_word_selection ? 1 : 0,
        shift_line_selection ? 1 : 0,
        different_cell_reset ? 1 : 0,
        remote_triple ? 1 : 0,
        shift_remote_double ? 1 : 0,
        click_sequence ? 1 : 0,
        class_style ? 1 : 0,
        remote_double ? 1 : 0,
        capture_release ? 1 : 0,
        scroll_release ? 1 : 0,
        text_input ? 1 : 0,
        controls ? 1 : 0,
        keys ? 1 : 0,
        alt_key ? 1 : 0,
        cjk ? 1 : 0,
        surrogate ? 1 : 0,
        alt_meta ? 1 : 0,
        altgr_ignored ? 1 : 0,
        alt_control_ignored ? 1 : 0,
        retry_kept ? 1 : 0,
        retry_sent ? 1 : 0,
        reconnect_text ? 1 : 0,
        reconnect_read_only ? 1 : 0,
        reconnect_input_rejected ? 1 : 0,
        reconnect_menu ? 1 : 0,
        disconnected_text ? 1 : 0,
        disconnected_read_only ? 1 : 0,
        disconnected_menu ? 1 : 0,
        manual_requested ? 1 : 0,
        manual_status ? 1 : 0,
        reconnect_close_confirmation ? 1 : 0,
        reconnect_restored ? 1 : 0,
        reconnect_input_restored ? 1 : 0,
        background_isolated ? 1 : 0,
        close_deferred ? 1 : 0,
        close_completed ? 1 : 0,
        failure_status ? 1 : 0,
        failure_prompt_policy ? 1 : 0,
        failure_prompted ? 1 : 0,
        failure_no_secret ? 1 : 0,
        close_confirm_reset ? 1 : 0,
        cross_tab_timers ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
