// P4-07 P1-2: runtime split-pane foundations. This deterministic window test
// proves (1) notification lParam pane-id routing distinguishes the primary
// pane from an extra background pane inside the same active tab, (2) stale or
// unknown pane ids are ignored, (3) tab close waits for every worker in the
// pane group before releasing the group, and (4) window close also stops and
// waits for extra-pane workers.

#include "app_window.h"
#include "commands.h"

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using sutty::session::FrameSnapshotPtr;
using sutty::session::SessionEndReason;
using sutty::session::SessionError;
using sutty::session::SessionNotification;
using sutty::session::SessionObserver;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;

class FakePaneWorker final : public SessionWorker {
public:
    explicit FakePaneWorker(SessionObserver* observer) : observer_(observer) {}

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
            end_reason_ = SessionEndReason::kNone;
            ssh_stage_ = sutty::ssh::SshStage::kNone;
        }
        Notify(SessionNotification::kStateChanged);
        return true;
    }

    void RequestStop() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_requested_ = true;
        if (state_ == SessionState::kIdle ||
            state_ == SessionState::kStarting ||
            state_ == SessionState::kRunning ||
            state_ == SessionState::kReconnecting ||
            state_ == SessionState::kDisconnected) {
            state_ = SessionState::kStopping;
        }
    }

    void SetPresentationActive(bool) noexcept override {}

    bool WaitForStopped(unsigned timeout_ms) override {
        (void)timeout_ms;
        std::lock_guard<std::mutex> lock(mutex_);
        return IsTerminalLocked();
    }

    bool PostInput(std::string_view, SessionError*) override { return false; }

    bool PostKey(const sutty::terminal::KeyEvent&, SessionError*) override {
        return false;
    }

    bool PostMouse(const sutty::terminal::MouseEvent&, SessionError*) override {
        return false;
    }

    bool PostResize(unsigned columns, unsigned rows,
                    SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        resize_requests_.emplace_back(columns, rows);
        return true;
    }

    bool PostScroll(int, SessionError*) override { return false; }

    bool CopyText(const sutty::terminal::TextRange&, std::string*,
                  SessionError*) override {
        return false;
    }

    FrameSnapshotPtr TakeLatestFrame() noexcept override { return nullptr; }

    SessionStatus status() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        SessionStatus status;
        status.state = state_;
        status.end_reason = end_reason_;
        status.error.ssh_stage = ssh_stage_;
        return status;
    }

    void FailStart(sutty::ssh::SshStage stage, bool notify = true) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = SessionState::kFailed;
            end_reason_ = SessionEndReason::kStartFailed;
            ssh_stage_ = stage;
        }
        if (notify) {
            NotifyStateChanged();
        }
    }

    void SetState(SessionState state) {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = state;
    }

    void CloseRemotely(bool notify = true) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = SessionState::kClosed;
            end_reason_ = SessionEndReason::kRemoteClosed;
        }
        if (notify) {
            NotifyStateChanged();
        }
    }

    void FailSession(SessionEndReason reason) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = SessionState::kFailed;
            end_reason_ = reason;
        }
        NotifyStateChanged();
    }

    void CompleteStop() {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = SessionState::kClosed;
        end_reason_ = SessionEndReason::kUserStop;
    }

    void NotifyStateChanged() {
        Notify(SessionNotification::kStateChanged);
    }

    bool stop_requested() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stop_requested_;
    }

    std::vector<std::pair<unsigned, unsigned>> resize_requests() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return resize_requests_;
    }

private:
    bool IsTerminalLocked() const noexcept {
        return state_ == SessionState::kClosed ||
               state_ == SessionState::kFailed;
    }

    void Notify(SessionNotification notification) {
        if (observer_ != nullptr) {
            observer_->OnSessionNotification(notification);
        }
    }

    SessionObserver* observer_ = nullptr;
    mutable std::mutex mutex_;
    bool started_ = false;
    bool stop_requested_ = false;
    SessionState state_ = SessionState::kIdle;
    SessionEndReason end_reason_ = SessionEndReason::kNone;
    sutty::ssh::SshStage ssh_stage_ = sutty::ssh::SshStage::kNone;
    std::vector<std::pair<unsigned, unsigned>> resize_requests_;
};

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
        if (timeout_ms == 0 || GetTickCount64() >= deadline ||
            !IsWindow(hwnd)) {
            return;
        }
        Sleep(5);
    }
}

bool CreateTestWindow(sutty::AppWindow* window) {
    if (!window->Create(SW_HIDE)) {
        return false;
    }
    window->layout_for_testing();
    return true;
}

bool TestPaneRoutingAndGroupClose() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!CreateTestWindow(&window)) {
        puts("FAIL window create");
        return false;
    }

    window.PrepareSessionTabForTesting(101);
    if (window.pane_count_for_tab_for_testing(101) != 1 ||
        window.focused_pane_id_for_tab_for_testing(101) != 101 ||
        window.pane_owner_tab_id_for_testing(101) != 101) {
        puts("FAIL initial single-pane group");
        return false;
    }

    auto primary_owner = std::make_unique<FakePaneWorker>(
        window.session_observer_for_testing());
    FakePaneWorker* primary = primary_owner.get();
    if (!primary->Start(nullptr)) {
        puts("FAIL primary start");
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(primary_owner));
    PumpMessages(window.hwnd());

    sutty::SessionTab* extra = window.SplitPaneForTesting(
        101, 202, sutty::SplitDirection::kRight, false);
    if (extra == nullptr ||
        window.pane_count_for_tab_for_testing(101) != 2 ||
        window.focused_pane_id_for_tab_for_testing(101) != 101 ||
        window.pane_owner_tab_id_for_testing(202) != 101 ||
        window.pane_notify_target_for_testing(202) != window.hwnd() ||
        window.session_notify_target_for_testing(101) != window.hwnd()) {
        puts("FAIL split pane registration");
        return false;
    }
    if (window.SplitPaneForTesting(101, 203,
                                   sutty::SplitDirection::kRight,
                                   false) != nullptr ||
        window.pane_count_for_tab_for_testing(101) != 2 ||
        window.SplitPaneForTesting(101, 101,
                                   sutty::SplitDirection::kRight, false) !=
            nullptr ||
        window.SplitPaneForTesting(101, 0, sutty::SplitDirection::kBottom,
                                   false) != nullptr) {
        puts("FAIL third column, duplicate or zero pane id accepted");
        return false;
    }

    auto extra_owner = std::make_unique<FakePaneWorker>(
        window.pane_observer_for_testing(202));
    FakePaneWorker* extra_worker = extra_owner.get();
    if (!extra_worker->Start(nullptr) ||
        !window.AdoptSessionWorkerOnPaneForTesting(202,
                                                   std::move(extra_owner))) {
        puts("FAIL extra worker adopt");
        return false;
    }
    PumpMessages(window.hwnd());

    if (window.live_session_count_for_testing() != 2 ||
        window.active_tab_id_for_testing() != 101 ||
        window.session_tab_count_for_testing() != 1) {
        puts("FAIL extra worker counted in group");
        return false;
    }

    // Notifications carrying the extra pane id must update only that pane and
    // must not change the active primary pane or switch focus.
    extra_worker->SetState(SessionState::kReconnecting);
    extra_worker->NotifyStateChanged();
    PumpMessages(window.hwnd());
    const sutty::SessionTab* extra_view =
        window.session_pane_for_testing(202);
    const sutty::SessionTab* primary_view =
        window.session_pane_for_testing(101);
    if (extra_view == nullptr || primary_view == nullptr ||
        !extra_view->read_only || extra_view->last_state !=
                                      SessionState::kReconnecting ||
        primary_view->read_only ||
        primary_view->last_state != SessionState::kRunning ||
        window.active_tab_id_for_testing() != 101) {
        puts("FAIL background pane isolation");
        return false;
    }

    extra_worker->SetState(SessionState::kRunning);
    extra_worker->NotifyStateChanged();
    PumpMessages(window.hwnd());
    extra_view = window.session_pane_for_testing(202);
    if (extra_view == nullptr || extra_view->read_only ||
        extra_view->last_state != SessionState::kRunning) {
        puts("FAIL background pane recovery");
        return false;
    }

    // Unknown pane ids are ignored without touching either real pane.
    PostMessageW(window.hwnd(), sutty::kSessionNotifyMessage,
                 static_cast<WPARAM>(SessionNotification::kStateChanged),
                 9999);
    PumpMessages(window.hwnd());
    if (window.active_tab_id_for_testing() != 101 ||
        window.session_pane_for_testing(202) != extra_view) {
        puts("FAIL unknown pane id routing");
        return false;
    }

    // Add a second blank tab as replacement, activate the split tab and close
    // it. The tab must stay owned while either pane worker is still alive.
    window.PrepareSessionTabForTesting(102);
    if (!window.ActivateSessionTabForTesting(101) ||
        window.active_tab_id_for_testing() != 101) {
        puts("FAIL activate split tab");
        return false;
    }
    if (!window.tab_close_confirmation_required_for_testing(101)) {
        puts("FAIL running pane group needs confirmation");
        return false;
    }
    if (!window.RequestCloseSessionTabForTesting(101) ||
        !window.session_tab_closing_for_testing(101) ||
        window.session_tab_count_for_testing() != 1 ||
        window.active_tab_id_for_testing() != 102 ||
        !primary->stop_requested() || !extra_worker->stop_requested() ||
        window.live_session_count_for_testing() != 2) {
        puts("FAIL group close starts every worker");
        return false;
    }

    primary->CompleteStop();
    window.PollCloseTimerForTesting();
    if (!window.session_tab_closing_for_testing(101) ||
        window.session_pane_for_testing(202) == nullptr ||
        window.session_tab_count_for_testing() != 1) {
        puts("FAIL close released before extra stopped");
        return false;
    }

    extra_worker->CompleteStop();
    window.PollCloseTimerForTesting();
    if (window.session_tab_closing_for_testing(101) ||
        window.session_pane_for_testing(101) != nullptr ||
        window.session_pane_for_testing(202) != nullptr ||
        window.live_session_count_for_testing() != 0 ||
        window.pane_owner_tab_id_for_testing(202) != 0 ||
        window.session_tab_count_for_testing() != 1) {
        puts("FAIL close did not release full pane group");
        return false;
    }

    // Queued wake-ups for a released pane id are discarded silently.
    PostMessageW(window.hwnd(), sutty::kSessionNotifyMessage,
                 static_cast<WPARAM>(SessionNotification::kStateChanged),
                 202);
    PumpMessages(window.hwnd());
    if (window.active_tab_id_for_testing() != 102 ||
        window.live_session_count_for_testing() != 0) {
        puts("FAIL stale pane notification");
        return false;
    }

    // Window close must also stop and wait for extra-pane workers, including
    // when the tab's primary pane has no worker at all.
    if (window.SplitPaneForTesting(102, 303, sutty::SplitDirection::kBottom,
                                   false) == nullptr) {
        puts("FAIL split blank tab");
        return false;
    }
    auto close_owner = std::make_unique<FakePaneWorker>(
        window.pane_observer_for_testing(303));
    FakePaneWorker* close_worker = close_owner.get();
    if (!close_worker->Start(nullptr) ||
        !window.AdoptSessionWorkerOnPaneForTesting(303,
                                                   std::move(close_owner))) {
        puts("FAIL adopt extra window-close worker");
        return false;
    }
    PumpMessages(window.hwnd());
    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    if (!close_worker->stop_requested() || !IsWindow(window.hwnd())) {
        puts("FAIL window close did not stop extra worker");
        return false;
    }
    close_worker->CompleteStop();
    window.PollCloseTimerForTesting();
    PumpMessages(window.hwnd());
    if (IsWindow(window.hwnd())) {
        puts("FAIL window close did not finish after extra worker stopped");
        return false;
    }
    return true;
}

bool TestRemoteExitPaneClose() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    window.set_start_failure_modal_suppressed_for_testing(true);
    if (!CreateTestWindow(&window)) {
        puts("FAIL remote exit window create");
        return false;
    }

    const auto start_primary = [](sutty::AppWindow& target,
                                  std::uint32_t tab_id) -> FakePaneWorker* {
        target.PrepareSessionTabForTesting(tab_id);
        auto owner = std::make_unique<FakePaneWorker>(
            target.session_observer_for_testing());
        FakePaneWorker* raw = owner.get();
        if (!raw->Start(nullptr)) {
            return nullptr;
        }
        target.AdoptSessionWorkerForTesting(std::move(owner));
        PumpMessages(target.hwnd());
        return raw;
    };
    const auto start_extra = [](sutty::AppWindow& target,
                                std::uint32_t pane_id) -> FakePaneWorker* {
        auto owner = std::make_unique<FakePaneWorker>(
            target.pane_observer_for_testing(pane_id));
        FakePaneWorker* raw = owner.get();
        if (!raw->Start(nullptr) ||
            !target.AdoptSessionWorkerOnPaneForTesting(
                pane_id, std::move(owner))) {
            return nullptr;
        }
        PumpMessages(target.hwnd());
        return raw;
    };

    // A: a background split pane exits cleanly -> only that leaf closes, focus
    // stays on the primary pane and the tab remains active.
    FakePaneWorker* primary = start_primary(window, 101);
    if (primary == nullptr ||
        window.SplitPaneForTesting(101, 202,
                                   sutty::SplitDirection::kRight, false) ==
            nullptr) {
        puts("FAIL remote exit split 202");
        return false;
    }
    FakePaneWorker* worker_202 = start_extra(window, 202);
    if (worker_202 == nullptr) {
        puts("FAIL remote exit adopt 202");
        return false;
    }
    worker_202->CloseRemotely();
    PumpMessages(window.hwnd());
    if (window.active_tab_id_for_testing() != 101 ||
        window.pane_count_for_tab_for_testing(101) != 1 ||
        window.focused_pane_id_for_tab_for_testing(101) != 101 ||
        window.session_pane_for_testing(202) != nullptr ||
        window.session_pane_for_testing(101) == nullptr ||
        window.live_session_count_for_testing() != 1 ||
        window.session_read_only_for_testing()) {
        puts("FAIL background split pane clean exit");
        return false;
    }

    // B: the focused split pane exits cleanly -> sibling gets focus.
    if (window.SplitPaneForTesting(101, 203,
                                   sutty::SplitDirection::kRight, true) ==
            nullptr) {
        puts("FAIL remote exit split 203");
        return false;
    }
    FakePaneWorker* worker_203 = start_extra(window, 203);
    if (worker_203 == nullptr ||
        window.focused_pane_id_for_tab_for_testing(101) != 203) {
        puts("FAIL remote exit adopt 203");
        return false;
    }
    worker_203->CloseRemotely();
    PumpMessages(window.hwnd());
    if (window.active_tab_id_for_testing() != 101 ||
        window.pane_count_for_tab_for_testing(101) != 1 ||
        window.focused_pane_id_for_tab_for_testing(101) != 101 ||
        window.active_focused_pane_id_for_testing() != 101 ||
        window.session_pane_for_testing(203) != nullptr) {
        puts("FAIL focused split pane clean exit");
        return false;
    }

    // C: the primary leaf exits while a split remains -> the tab shell stays,
    // the extra pane is promoted and keeps the tab alive.
    if (window.SplitPaneForTesting(101, 204,
                                   sutty::SplitDirection::kRight, false) ==
            nullptr) {
        puts("FAIL remote exit split 204");
        return false;
    }
    FakePaneWorker* worker_204 = start_extra(window, 204);
    if (worker_204 == nullptr ||
        window.focused_pane_id_for_tab_for_testing(101) != 101) {
        puts("FAIL remote exit adopt 204");
        return false;
    }
    primary->CloseRemotely();
    PumpMessages(window.hwnd());
    if (window.active_tab_id_for_testing() != 101 ||
        window.pane_count_for_tab_for_testing(101) != 1 ||
        window.focused_pane_id_for_tab_for_testing(101) != 204 ||
        window.session_pane_for_testing(101) != nullptr ||
        window.session_pane_for_testing(204) == nullptr ||
        window.live_session_count_for_testing() != 1) {
        puts("FAIL primary leaf clean exit promotes extra");
        return false;
    }

    // D: the last pane of a tab exits cleanly while another tab remains ->
    // only that tab closes; the surviving tab stays active and the window
    // stays open.
    FakePaneWorker* survivor = start_primary(window, 701);
    if (survivor == nullptr ||
        window.active_tab_id_for_testing() != 701 ||
        window.session_tab_count_for_testing() != 2) {
        puts("FAIL survivor tab setup");
        return false;
    }
    worker_204->CloseRemotely();
    PumpMessages(window.hwnd());
    if (window.active_tab_id_for_testing() != 701 ||
        window.session_tab_count_for_testing() != 1 ||
        window.live_session_count_for_testing() != 1 ||
        window.session_pane_for_testing(204) != nullptr ||
        window.pane_owner_tab_id_for_testing(204) != 0 ||
        window.pane_count_for_tab_for_testing(101) != 0 ||
        IsWindow(window.hwnd()) == FALSE || survivor->stop_requested()) {
        puts("FAIL last pane clean exit closes only its tab");
        return false;
    }

    // D2: the last visible single-pane tab exits cleanly -> the window closes
    // instead of lingering on the hidden placeholder tab.
    HWND window_hwnd = window.hwnd();
    survivor->CloseRemotely();
    PumpMessages(window_hwnd, 500);
    if (IsWindow(window_hwnd) != FALSE || window.hwnd() != nullptr ||
        window.session_tab_count_for_testing() != 0 ||
        window.live_session_count_for_testing() != 0 ||
        window.session_pane_for_testing(701) != nullptr) {
        puts("FAIL last tab clean exit quits window");
        return false;
    }

    sutty::AppWindow second_window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    second_window.set_start_failure_modal_suppressed_for_testing(true);
    if (!CreateTestWindow(&second_window)) {
        puts("FAIL remote exit second window create");
        return false;
    }
    HWND second_hwnd = second_window.hwnd();

    // E: a background tab closing cleanly leaves the active tab and window
    // untouched.
    if (start_primary(second_window, 601) == nullptr ||
        start_primary(second_window, 602) == nullptr) {
        puts("FAIL background tab setup");
        return false;
    }
    if (second_window.active_tab_id_for_testing() != 602 ||
        second_window.session_tab_count_for_testing() != 2) {
        puts("FAIL background tab baseline");
        return false;
    }
    FakePaneWorker* background = static_cast<FakePaneWorker*>(
        second_window.session_pane_for_testing(601)->worker.get());
    background->CloseRemotely();
    PumpMessages(second_window.hwnd());
    if (second_window.active_tab_id_for_testing() != 602 ||
        second_window.session_tab_count_for_testing() != 1 ||
        second_window.session_pane_for_testing(601) != nullptr ||
        second_window.live_session_count_for_testing() != 1 ||
        IsWindow(second_hwnd) == FALSE) {
        puts("FAIL background tab clean exit");
        return false;
    }

    // F: the fallback mailbox timer closes a background pane whose wake-up was
    // lost, without requiring a kStateChanged notification.
    FakePaneWorker* active_603 = start_primary(second_window, 603);
    FakePaneWorker* background_602 = static_cast<FakePaneWorker*>(
        second_window.session_pane_for_testing(602)->worker.get());
    if (active_603 == nullptr || background_602 == nullptr ||
        second_window.active_tab_id_for_testing() != 603) {
        puts("FAIL poll remote exit setup");
        return false;
    }
    background_602->CloseRemotely(false);
    second_window.PollSessionMailboxForTesting();
    PumpMessages(second_window.hwnd());
    if (second_window.active_tab_id_for_testing() != 603 ||
        second_window.session_tab_count_for_testing() != 1 ||
        second_window.session_pane_for_testing(602) != nullptr ||
        second_window.live_session_count_for_testing() != 1 ||
        IsWindow(second_hwnd) == FALSE) {
        puts("FAIL poll remote exit background close");
        return false;
    }

    // G: an abnormal disconnect keeps the active pane read-only with its error
    // state instead of closing it or the window.
    active_603->FailSession(SessionEndReason::kTransportLost);
    PumpMessages(second_window.hwnd());
    if (second_window.active_tab_id_for_testing() != 603 ||
        second_window.session_tab_count_for_testing() != 1 ||
        second_window.session_pane_for_testing(603) == nullptr ||
        !second_window.session_read_only_for_testing() ||
        second_window.live_session_count_for_testing() != 1 ||
        IsWindow(second_hwnd) == FALSE) {
        puts("FAIL abnormal disconnect kept read-only");
        return false;
    }

    SendMessageW(second_window.hwnd(), WM_CLOSE, 0, 0);
    PumpMessages(second_window.hwnd(), 500);
    if (IsWindow(second_window.hwnd())) {
        puts("FAIL remote exit test window close");
        return false;
    }
    return true;
}

bool TestManualLastTabClose() {
    // A: closing the last visible running tab quits the window, and while its
    // worker drains the close-pending state rejects new sessions.
    {
        sutty::AppWindow window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
        window.set_start_failure_modal_suppressed_for_testing(true);
        if (!CreateTestWindow(&window)) {
            puts("FAIL manual close window create");
            return false;
        }
        HWND hwnd = window.hwnd();
        window.PrepareSessionTabForTesting(801);
        auto owner = std::make_unique<FakePaneWorker>(
            window.session_observer_for_testing());
        FakePaneWorker* worker = owner.get();
        if (!worker->Start(nullptr)) {
            puts("FAIL manual close worker start");
            return false;
        }
        window.AdoptSessionWorkerForTesting(std::move(owner));
        PumpMessages(hwnd);
        if (!window.RequestCloseSessionTabForTesting(801) ||
            !worker->stop_requested() ||
            !window.session_tab_closing_for_testing(801) ||
            window.session_tab_count_for_testing() != 0) {
            puts("FAIL manual close last running tab starts stop");
            return false;
        }
        PumpMessages(hwnd);
        if (IsWindow(hwnd) == FALSE || window.tab_new_enabled_for_testing()) {
            puts("FAIL manual close waits in close-pending state");
            return false;
        }
        worker->CompleteStop();
        window.PollCloseTimerForTesting();
        PumpMessages(hwnd, 500);
        if (IsWindow(hwnd) != FALSE || window.hwnd() != nullptr) {
            puts("FAIL manual close last running tab quits window");
            return false;
        }
    }

    // B: closing the last visible blank tab quits immediately through the same
    // normal WM_CLOSE path.
    {
        sutty::AppWindow window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
        if (!CreateTestWindow(&window)) {
            puts("FAIL blank last tab window create");
            return false;
        }
        HWND hwnd = window.hwnd();
        if (!window.NewSessionTabForTesting()) {
            puts("FAIL blank last tab setup");
            return false;
        }
        const std::uint32_t tab_id = window.active_tab_id_for_testing();
        if (tab_id == 0 || !window.RequestCloseSessionTabForTesting(tab_id)) {
            puts("FAIL blank last tab close request");
            return false;
        }
        PumpMessages(hwnd, 500);
        if (IsWindow(hwnd) != FALSE || window.hwnd() != nullptr ||
            window.session_tab_count_for_testing() != 0) {
            puts("FAIL blank last tab close quits window");
            return false;
        }
    }
    // C: posting WM_CLOSE can fail; the close timer must still finish closing
    // the window after the last tab's worker drains.
    {
        sutty::AppWindow window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
        window.set_start_failure_modal_suppressed_for_testing(true);
        if (!CreateTestWindow(&window)) {
            puts("FAIL close post fallback window create");
            return false;
        }
        HWND hwnd = window.hwnd();
        window.PrepareSessionTabForTesting(811);
        auto owner = std::make_unique<FakePaneWorker>(
            window.session_observer_for_testing());
        FakePaneWorker* worker = owner.get();
        if (!worker->Start(nullptr)) {
            puts("FAIL close post fallback worker start");
            return false;
        }
        window.AdoptSessionWorkerForTesting(std::move(owner));
        PumpMessages(hwnd);
        window.FailNextWindowClosePostForTesting();
        if (!window.RequestCloseSessionTabForTesting(811) ||
            !worker->stop_requested() ||
            !window.session_tab_closing_for_testing(811) ||
            window.session_tab_count_for_testing() != 0) {
            puts("FAIL close post fallback starts stop");
            return false;
        }
        window.PollCloseTimerForTesting();
        if (IsWindow(hwnd) == FALSE || window.tab_new_enabled_for_testing()) {
            puts("FAIL close post fallback enters close-pending state");
            return false;
        }
        worker->CompleteStop();
        window.PollCloseTimerForTesting();
        PumpMessages(hwnd, 500);
        if (IsWindow(hwnd) != FALSE || window.hwnd() != nullptr) {
            puts("FAIL close post fallback closes running last tab window");
            return false;
        }
    }

    // D: same failed post for a blank last tab, which is removed synchronously
    // before the deferred window close runs.
    {
        sutty::AppWindow window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
        if (!CreateTestWindow(&window)) {
            puts("FAIL blank post fallback window create");
            return false;
        }
        HWND hwnd = window.hwnd();
        if (!window.NewSessionTabForTesting()) {
            puts("FAIL blank post fallback setup");
            return false;
        }
        const std::uint32_t tab_id = window.active_tab_id_for_testing();
        window.FailNextWindowClosePostForTesting();
        if (tab_id == 0 || !window.RequestCloseSessionTabForTesting(tab_id)) {
            puts("FAIL blank post fallback close request");
            return false;
        }
        window.PollCloseTimerForTesting();
        PumpMessages(hwnd, 500);
        if (IsWindow(hwnd) != FALSE || window.hwnd() != nullptr ||
            window.session_tab_count_for_testing() != 0) {
            puts("FAIL blank post fallback closes window");
            return false;
        }
    }
    return true;
}

bool SameResize(const std::pair<unsigned, unsigned>& actual,
                const sutty::render::GridLayout& grid) {
    return grid.valid && actual.first == grid.columns &&
           actual.second == grid.rows;
}

bool ResizeTestWindow(sutty::AppWindow* window, int delta_width,
                      int delta_height) {
    RECT window_rect{};
    if (window == nullptr || window->hwnd() == nullptr ||
        GetWindowRect(window->hwnd(), &window_rect) == FALSE) {
        return false;
    }
    const int width = window_rect.right - window_rect.left + delta_width;
    const int height = window_rect.bottom - window_rect.top + delta_height;
    if (width <= 0 || height <= 0) {
        return false;
    }
    SetWindowPos(window->hwnd(), nullptr, 0, 0, width, height,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    PumpMessages(window->hwnd());
    return true;
}

bool SameGrid(const sutty::render::GridLayout& a,
              const sutty::render::GridLayout& b) {
    return a.valid && b.valid && a.columns == b.columns && a.rows == b.rows &&
           a.cell_width == b.cell_width && a.cell_height == b.cell_height &&
           a.origin_x == b.origin_x && a.origin_y == b.origin_y &&
           a.canvas.left == b.canvas.left && a.canvas.top == b.canvas.top &&
           a.canvas.right == b.canvas.right &&
           a.canvas.bottom == b.canvas.bottom;
}

sutty::render::TextSnapshot MakePaneSnapshot(
    const sutty::render::GridLayout& grid, wchar_t marker) {
    sutty::render::TextSnapshot snapshot;
    if (!grid.valid || grid.rows == 0 || grid.columns == 0) {
        return snapshot;
    }
    snapshot.rows.resize(grid.rows);
    for (sutty::render::TextRow& row : snapshot.rows) {
        row.cells.resize(grid.columns);
        for (sutty::render::TextCell& cell : row.cells) {
            cell.cluster.assign(1, marker);
            cell.width_cells = 1;
        }
    }
    return snapshot;
}

bool SetupFourPaneTab(sutty::AppWindow& window, std::uint32_t base_id,
                      FakePaneWorker** workers) {
    window.PrepareSessionTabForTesting(base_id);
    auto primary_owner = std::make_unique<FakePaneWorker>(
        window.session_observer_for_testing());
    workers[0] = primary_owner.get();
    if (!workers[0]->Start(nullptr)) {
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(primary_owner));
    PumpMessages(window.hwnd());

    // Split right on the primary, bottom on the right column, then bottom on
    // the primary again: a deterministic 2x2 quad with primary focus.
    if (window.SplitPaneForTesting(base_id, base_id + 1,
                                   sutty::SplitDirection::kRight, true) ==
            nullptr ||
        window.SplitPaneForTesting(base_id, base_id + 2,
                                   sutty::SplitDirection::kBottom, false) ==
            nullptr ||
        window.SplitPaneForTesting(base_id, base_id + 3,
                                   sutty::SplitDirection::kBottom, false) ==
            nullptr ||
        window.pane_count_for_tab_for_testing(base_id) != 4) {
        return false;
    }

    for (unsigned i = 1; i < 4; ++i) {
        auto owner = std::make_unique<FakePaneWorker>(
            window.pane_observer_for_testing(base_id + i));
        workers[i] = owner.get();
        if (!workers[i]->Start(nullptr) ||
            !window.AdoptSessionWorkerOnPaneForTesting(
                base_id + i, std::move(owner))) {
            return false;
        }
    }
    PumpMessages(window.hwnd());
    return true;
}

bool SeedFourPaneViews(sutty::AppWindow& window, std::uint32_t base_id) {
    static constexpr wchar_t kMarkers[4] = {L'A', L'B', L'C', L'D'};
    for (unsigned i = 0; i < 4; ++i) {
        const std::uint32_t pane_id = base_id + i;
        const sutty::render::GridLayout grid =
            window.pane_grid_for_testing(base_id, pane_id);
        if (!grid.valid || grid.columns == 0 || grid.rows == 0 ||
            grid.columns < 2) {
            return false;
        }
        window.set_pane_text_snapshot_for_testing(
            pane_id, MakePaneSnapshot(grid, kMarkers[i]));
        window.set_pane_selection_line_for_testing(
            pane_id, 700 + i, 0, 1);
        window.set_pane_missing_glyph_prompt_for_testing(pane_id, true);
        const sutty::SessionTab* pane =
            window.session_pane_for_testing(pane_id);
        if (pane == nullptr || !pane->selection.HasSelection() ||
            !pane->missing_glyph_prompt ||
            pane->text_snapshot.rows.size() != grid.rows) {
            return false;
        }
    }
    return true;
}

bool CheckPanesReflowedAndCleared(
    sutty::AppWindow& window, std::uint32_t base_id, FakePaneWorker** workers,
    const sutty::render::GridLayout* old_grids,
    const std::size_t* old_resize_counts, const char* label) {
    bool ok = true;
    for (unsigned i = 0; i < 4; ++i) {
        const std::uint32_t pane_id = base_id + i;
        const sutty::render::GridLayout next =
            window.pane_grid_for_testing(base_id, pane_id);
        const std::vector<std::pair<unsigned, unsigned>> requests =
            workers[i]->resize_requests();
        const sutty::SessionTab* pane =
            window.session_pane_for_testing(pane_id);
        const bool grid_changed =
            next.valid && old_grids[i].valid &&
            (next.columns != old_grids[i].columns ||
             next.rows != old_grids[i].rows);
        const bool resized =
            requests.size() == old_resize_counts[i] + 1 &&
            SameResize(requests.back(), next);
        const bool cleared = pane != nullptr &&
                             !pane->selection.HasSelection() &&
                             !pane->missing_glyph_prompt &&
                             !pane->has_screen_snapshot;
        bool stale_snapshot_cleared =
            pane != nullptr && pane->text_snapshot.rows.empty();
        if (pane != nullptr && !stale_snapshot_cleared && i == 0) {
            // The primary pane may hold a freshly rebuilt blank sample sized
            // to the new grid, but never the old marker content.
            stale_snapshot_cleared =
                pane->text_snapshot.rows.size() == next.rows &&
                (next.rows == 0 ||
                 pane->text_snapshot.rows[0].cells.size() == next.columns) &&
                (next.rows == 0 || next.columns == 0 ||
                 pane->text_snapshot.rows[0].cells[0].cluster.empty());
        }
        if (!grid_changed || !resized || !cleared ||
            !stale_snapshot_cleared) {
            std::printf("FAIL %s pane=%u grid_changed=%d resized=%d "
                        "cleared=%d snapshot_cleared=%d\n",
                        label, pane_id, grid_changed ? 1 : 0,
                        resized ? 1 : 0, cleared ? 1 : 0,
                        stale_snapshot_cleared ? 1 : 0);
            ok = false;
        }
    }
    return ok;
}

bool TestPaneLayoutAndResize() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!CreateTestWindow(&window)) {
        puts("FAIL layout window create");
        return false;
    }
    window.PrepareSessionTabForTesting(301);

    auto primary_owner = std::make_unique<FakePaneWorker>(
        window.session_observer_for_testing());
    FakePaneWorker* primary = primary_owner.get();
    if (!primary->Start(nullptr)) {
        puts("FAIL layout primary start");
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(primary_owner));
    PumpMessages(window.hwnd());

    sutty::SessionTab* extra = window.SplitPaneForTesting(
        301, 302, sutty::SplitDirection::kRight, false);
    if (extra == nullptr) {
        puts("FAIL layout split pane");
        return false;
    }
    const RECT left_rect = window.pane_rect_for_testing(301, 301);
    const RECT right_rect = window.pane_rect_for_testing(301, 302);
    const sutty::render::GridLayout left_grid =
        window.pane_grid_for_testing(301, 301);
    const sutty::render::GridLayout right_grid =
        window.pane_grid_for_testing(301, 302);
    const RECT divider = window.pane_divider_rect_for_testing(301, 0);
    if (left_rect.right <= left_rect.left ||
        right_rect.right <= right_rect.left ||
        left_rect.bottom <= left_rect.top ||
        window.pane_divider_count_for_testing(301) != 1 ||
        divider.left != left_rect.right ||
        divider.right != right_rect.left ||
        divider.right - divider.left != 1 ||
        divider.top != left_rect.top || divider.bottom != left_rect.bottom ||
        right_rect.top != left_rect.top || right_rect.bottom != left_rect.bottom ||
        left_rect.right - left_rect.left <= 0 ||
        right_rect.right - right_rect.left <= 0 ||
        !left_grid.valid || !right_grid.valid ||
        left_grid.columns >= right_grid.columns + 2 ||
        right_grid.columns >= left_grid.columns + 2) {
        puts("FAIL split geometry and divider");
        return false;
    }

    // Splitting must immediately resize the existing primary worker to the
    // pane's own grid (never leave it on the old full-width grid).
    const auto primary_after_split = primary->resize_requests();
    if (primary_after_split.empty() ||
        !SameResize(primary_after_split.back(), left_grid)) {
        puts("FAIL primary resize after split");
        return false;
    }

    // A newly adopted extra pane already starts at its own pane geometry, so
    // it should not receive a redundant resize until the layout changes.
    auto extra_owner = std::make_unique<FakePaneWorker>(
        window.pane_observer_for_testing(302));
    FakePaneWorker* extra_worker = extra_owner.get();
    if (!extra_worker->Start(nullptr) ||
        !window.AdoptSessionWorkerOnPaneForTesting(302,
                                                   std::move(extra_owner))) {
        puts("FAIL layout extra adopt");
        return false;
    }
    PumpMessages(window.hwnd());
    if (!extra_worker->resize_requests().empty()) {
        puts("FAIL unexpected initial extra resize");
        return false;
    }

    // Window resize re-lays both panes and posts each pane's new grid.
    if (!ResizeTestWindow(&window, 160, 80)) {
        puts("FAIL layout first resize");
        return false;
    }
    const sutty::render::GridLayout resized_left =
        window.pane_grid_for_testing(301, 301);
    const sutty::render::GridLayout resized_right =
        window.pane_grid_for_testing(301, 302);
    const auto primary_w1 = primary->resize_requests();
    const auto extra_w1 = extra_worker->resize_requests();
    if (primary_w1.size() != primary_after_split.size() + 1 ||
        !SameResize(primary_w1.back(), resized_left) ||
        extra_w1.size() != 1 || !SameResize(extra_w1.back(), resized_right) ||
        resized_left.columns <= left_grid.columns ||
        resized_right.columns <= right_grid.columns) {
        puts("FAIL both panes resize with window");
        return false;
    }

    // Background tab panes must not resize immediately; activation catches up.
    window.PrepareSessionTabForTesting(303);
    const std::size_t primary_before_bg = primary->resize_requests().size();
    const std::size_t extra_before_bg = extra_worker->resize_requests().size();
    if (!ResizeTestWindow(&window, -240, -160)) {
        puts("FAIL layout background resize");
        return false;
    }
    if (primary->resize_requests().size() != primary_before_bg ||
        extra_worker->resize_requests().size() != extra_before_bg) {
        puts("FAIL background pane resized immediately");
        return false;
    }
    if (!window.ActivateSessionTabForTesting(301)) {
        puts("FAIL activate split tab after background resize");
        return false;
    }
    PumpMessages(window.hwnd());
    const sutty::render::GridLayout caught_left =
        window.pane_grid_for_testing(301, 301);
    const sutty::render::GridLayout caught_right =
        window.pane_grid_for_testing(301, 302);
    const auto primary_w2 = primary->resize_requests();
    const auto extra_w2 = extra_worker->resize_requests();
    if (primary_w2.size() != primary_before_bg + 1 ||
        !SameResize(primary_w2.back(), caught_left) ||
        extra_w2.size() != extra_before_bg + 1 ||
        !SameResize(extra_w2.back(), caught_right) ||
        caught_left.columns >= resized_left.columns ||
        caught_left.rows >= resized_left.rows ||
        caught_right.columns >= resized_right.columns ||
        caught_right.rows >= resized_right.rows) {
        std::printf(
            "FAIL activation catches up pane resize "
            "p=%zu/%zu e=%zu/%zu caught=%ux%u,%ux%u resized=%ux%u,%ux%u\n",
            primary_w2.size(), primary_before_bg + 1,
            extra_w2.size(), extra_before_bg + 1,
            caught_left.columns, caught_left.rows,
            caught_right.columns, caught_right.rows,
            resized_left.columns, resized_left.rows,
            resized_right.columns, resized_right.rows);
        return false;
    }
    return true;
}

bool TestFourPaneWindowFontAndBackgroundReflow() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!CreateTestWindow(&window)) {
        puts("FAIL reflow window create");
        return false;
    }
    constexpr std::uint32_t kTab = 501;
    FakePaneWorker* workers[4]{};
    if (!SetupFourPaneTab(window, kTab, workers)) {
        puts("FAIL reflow four-pane setup");
        return false;
    }

    sutty::render::GridLayout grids[4]{};
    std::size_t resize_counts[4]{};
    for (unsigned i = 0; i < 4; ++i) {
        grids[i] = window.pane_grid_for_testing(kTab, kTab + i);
        resize_counts[i] = workers[i]->resize_requests().size();
    }
    if (!SeedFourPaneViews(window, kTab)) {
        puts("FAIL reflow seed view");
        return false;
    }

    // Window resize: all four active panes resize and clear stale view state.
    if (!ResizeTestWindow(&window, 180, 100) ||
        !CheckPanesReflowedAndCleared(window, kTab, workers, grids,
                                      resize_counts, "window_resize")) {
        return false;
    }

    // Font scaling: every active pane adopts the new cell metrics and worker
    // grid; all pane selections/prompts/snapshots are cleared.
    for (unsigned i = 0; i < 4; ++i) {
        grids[i] = window.pane_grid_for_testing(kTab, kTab + i);
        resize_counts[i] = workers[i]->resize_requests().size();
    }
    if (!SeedFourPaneViews(window, kTab)) {
        puts("FAIL font seed view");
        return false;
    }
    const float applied = window.set_font_size_for_testing(20.0f);
    PumpMessages(window.hwnd());
    if (applied < 19.99f || applied > 20.01f ||
        !CheckPanesReflowedAndCleared(window, kTab, workers, grids,
                                      resize_counts, "font_scale")) {
        if (applied < 19.99f || applied > 20.01f) {
            puts("FAIL font_scale applied point size");
        }
        return false;
    }
    if (window.set_font_size_for_testing(
            sutty::render::kDefaultFontSizePoints) !=
        sutty::render::kDefaultFontSizePoints) {
        puts("FAIL font restore applied point size");
        return false;
    }
    PumpMessages(window.hwnd());

    // Background split tab: window resize must not send resize to its hidden
    // panes; activation catches up geometry and discards every old-pane view.
    for (unsigned i = 0; i < 4; ++i) {
        grids[i] = window.pane_grid_for_testing(kTab, kTab + i);
        resize_counts[i] = workers[i]->resize_requests().size();
    }
    if (!SeedFourPaneViews(window, kTab)) {
        puts("FAIL background seed view");
        return false;
    }
    window.PrepareSessionTabForTesting(510);
    if (window.active_tab_id_for_testing() != 510 ||
        !ResizeTestWindow(&window, -140, -80)) {
        puts("FAIL background resize setup");
        return false;
    }
    for (unsigned i = 0; i < 4; ++i) {
        const std::uint32_t pane_id = kTab + i;
        if (workers[i]->resize_requests().size() != resize_counts[i]) {
            std::printf("FAIL background_resize pane=%u resized_while_hidden\n",
                        pane_id);
            return false;
        }
        const sutty::render::GridLayout hidden_grid =
            window.pane_grid_for_testing(kTab, pane_id);
        if (!hidden_grid.valid || SameGrid(hidden_grid, grids[i])) {
            std::printf("FAIL background_resize pane=%u geometry_not_updated\n",
                        pane_id);
            return false;
        }
    }
    if (!window.ActivateSessionTabForTesting(kTab)) {
        puts("FAIL background activate split tab");
        return false;
    }
    PumpMessages(window.hwnd());
    return CheckPanesReflowedAndCleared(window, kTab, workers, grids,
                                        resize_counts, "background_activate");
}

bool TestFourPaneDpiReflow() {
    const sutty::win32::DpiMetrics live_dpi =
        sutty::win32::DpiMetrics::QuerySystem();
    const int alternate_x = live_dpi.dpi_x == 96 ? 168 : 96;
    const int alternate_y = live_dpi.dpi_y == 96 ? 168 : 96;
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{alternate_x, alternate_y}, false);
    if (!CreateTestWindow(&window)) {
        puts("FAIL dpi reflow window create");
        return false;
    }
    if (SetWindowPos(window.hwnd(), nullptr, 0, 0, 2200, 1400,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) == FALSE) {
        puts("FAIL dpi reflow window resize");
        return false;
    }
    PumpMessages(window.hwnd());

    constexpr std::uint32_t kTab = 601;
    FakePaneWorker* workers[4]{};
    if (!SetupFourPaneTab(window, kTab, workers)) {
        puts("FAIL dpi reflow four-pane setup");
        return false;
    }
    sutty::render::GridLayout grids[4]{};
    std::size_t resize_counts[4]{};
    for (unsigned i = 0; i < 4; ++i) {
        grids[i] = window.pane_grid_for_testing(kTab, kTab + i);
        resize_counts[i] = workers[i]->resize_requests().size();
    }
    if (!SeedFourPaneViews(window, kTab)) {
        puts("FAIL dpi seed view");
        return false;
    }

    SendMessageW(window.hwnd(), WM_SETTINGCHANGE, 0, 0);
    PumpMessages(window.hwnd());
    const sutty::win32::DpiMetrics current = window.dpi_for_testing();
    if (current.dpi_x != live_dpi.dpi_x || current.dpi_y != live_dpi.dpi_y) {
        puts("FAIL dpi_change not applied");
        return false;
    }
    const bool ok = CheckPanesReflowedAndCleared(
        window, kTab, workers, grids, resize_counts, "dpi_change");
    DestroyWindow(window.hwnd());
    return ok;
}

bool TestPaneCommandStateAndLimit() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!CreateTestWindow(&window)) {
        puts("FAIL command window create");
        return false;
    }
    constexpr std::uint32_t kTab = 701;
    window.PrepareSessionTabForTesting(kTab);
    auto primary_owner = std::make_unique<FakePaneWorker>(
        window.session_observer_for_testing());
    FakePaneWorker* primary = primary_owner.get();
    if (!primary->Start(nullptr)) {
        puts("FAIL command primary start");
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(primary_owner));
    PumpMessages(window.hwnd());

    HMENU session_menu = GetSubMenu(window.menu(), 3);
    auto refresh_menu = [&]() {
        if (session_menu != nullptr) {
            SendMessageW(window.hwnd(), WM_INITMENUPOPUP,
                         reinterpret_cast<WPARAM>(session_menu), 0);
        }
    };
    auto menu_enabled = [&](sutty::CommandId command) {
        if (session_menu == nullptr) {
            return false;
        }
        const UINT state = GetMenuState(session_menu,
                                        static_cast<UINT>(command),
                                        MF_BYCOMMAND);
        return state != static_cast<UINT>(-1) &&
               (state & (MF_GRAYED | MF_DISABLED)) == 0;
    };

    refresh_menu();
    if (!menu_enabled(sutty::CommandId::kSessionSplitRight) ||
        !menu_enabled(sutty::CommandId::kSessionSplitDown) ||
        menu_enabled(sutty::CommandId::kSessionClosePane)) {
        puts("FAIL single-pane command menu state");
        return false;
    }

    static bool dialog_accept = false;
    static unsigned dialog_calls = 0;
    dialog_accept = true;
    dialog_calls = 0;
    window.SetConnectionDialogFactoryForTesting(
        [](HWND, sutty::ConnectionDraft* draft) {
            ++dialog_calls;
            if (dialog_accept) {
                if (draft != nullptr) {
                    draft->host = L"pane-dialog.example";
                    draft->port = 2222;
                    draft->user = L"pane-user";
                    draft->auth_method = sutty::ssh::SshAuthMethod::kPassword;
                    draft->password = L"pane-secret";
                }
                return sutty::ConnectionDialogResult{
                    sutty::ConnectionDialogOutcome::kAccepted, {}};
            }
            if (draft != nullptr) {
                draft->ClearSecrets();
            }
            return sutty::ConnectionDialogResult{
                sutty::ConnectionDialogOutcome::kCanceled, {}};
        });
    window.SetSessionWorkerFactoryForTesting(
        [](sutty::ssh::SshSessionConfig config,
           sutty::session::SessionObserver* observer) {
            config.ClearSecrets();
            return std::unique_ptr<SessionWorker>(
                new FakePaneWorker(observer));
        });

    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitRight), 0);
    PumpMessages(window.hwnd());
    const std::uint32_t second_pane = window.active_focused_pane_id_for_testing();
    if (dialog_calls != 1 ||
        window.pane_count_for_tab_for_testing(kTab) != 2 ||
        second_pane == 0 || second_pane == kTab ||
        window.focused_pane_id_for_tab_for_testing(kTab) != second_pane ||
        window.pane_owner_tab_id_for_testing(second_pane) != kTab ||
        window.session_pane_for_testing(second_pane) == nullptr) {
        std::printf("FAIL split command right calls=%u panes=%zu focused=%u\n",
                    dialog_calls,
                    window.pane_count_for_tab_for_testing(kTab),
                    second_pane);
        return false;
    }
    // The right column is already occupied: another right split is grayed out,
    // while a bottom split may still form a 2x2 quad.
    refresh_menu();
    if (menu_enabled(sutty::CommandId::kSessionSplitRight) ||
        !menu_enabled(sutty::CommandId::kSessionSplitDown) ||
        !menu_enabled(sutty::CommandId::kSessionClosePane)) {
        puts("FAIL two-column directional menu state");
        return false;
    }

    // Cancel leaves the tree, focus and session count untouched.
    dialog_accept = false;
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitDown), 0);
    PumpMessages(window.hwnd());
    if (dialog_calls != 2 ||
        window.pane_count_for_tab_for_testing(kTab) != 2 ||
        window.active_focused_pane_id_for_testing() != second_pane) {
        puts("FAIL split command cancel changed state");
        return false;
    }

    // A third pane splits the right column bottom: third row/column splits
    // from the bottom-right corner are blocked.
    dialog_accept = true;
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitDown), 0);
    PumpMessages(window.hwnd());
    if (dialog_calls != 3 ||
        window.pane_count_for_tab_for_testing(kTab) != 3) {
        puts("FAIL split to three panes");
        return false;
    }
    const std::uint32_t third_pane = window.active_focused_pane_id_for_testing();
    if (third_pane == 0 || third_pane == kTab || third_pane == second_pane) {
        puts("FAIL third pane focus");
        return false;
    }
    refresh_menu();
    if (menu_enabled(sutty::CommandId::kSessionSplitRight) ||
        menu_enabled(sutty::CommandId::kSessionSplitDown) ||
        !menu_enabled(sutty::CommandId::kSessionClosePane)) {
        puts("FAIL three-pane corner directional menu state");
        return false;
    }
    // Accelerators bypass the greyed menu; both directional commands must be
    // ignored without opening a dialog or changing the tree.
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitRight), 0);
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitDown), 0);
    PumpMessages(window.hwnd());
    if (dialog_calls != 3 ||
        window.pane_count_for_tab_for_testing(kTab) != 3 ||
        window.active_focused_pane_id_for_testing() != third_pane) {
        puts("FAIL three-pane corner split command not blocked");
        return false;
    }

    // Click the full-height left pane: splitting it bottom completes the 2x2
    // quad, while a right split would still create a third column.
    const RECT primary_rect = window.pane_rect_for_testing(kTab, kTab);
    if (primary_rect.right <= primary_rect.left ||
        primary_rect.bottom <= primary_rect.top) {
        puts("FAIL primary pane rect for focus click");
        return false;
    }
    const int click_x = (primary_rect.left + primary_rect.right) / 2;
    const int click_y = (primary_rect.top + primary_rect.bottom) / 2;
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(click_x, click_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(click_x, click_y));
    PumpMessages(window.hwnd());
    if (window.active_focused_pane_id_for_testing() != kTab) {
        puts("FAIL primary pane click focus");
        return false;
    }
    refresh_menu();
    if (menu_enabled(sutty::CommandId::kSessionSplitRight) ||
        !menu_enabled(sutty::CommandId::kSessionSplitDown) ||
        !menu_enabled(sutty::CommandId::kSessionClosePane)) {
        puts("FAIL left-span directional menu state");
        return false;
    }
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitDown), 0);
    PumpMessages(window.hwnd());
    if (dialog_calls != 4 ||
        window.pane_count_for_tab_for_testing(kTab) != 4) {
        puts("FAIL split to four panes");
        return false;
    }
    const std::uint32_t fourth_pane = window.active_focused_pane_id_for_testing();
    if (fourth_pane == 0 || fourth_pane == kTab ||
        fourth_pane == second_pane || fourth_pane == third_pane) {
        puts("FAIL fourth pane focus");
        return false;
    }
    refresh_menu();
    if (menu_enabled(sutty::CommandId::kSessionSplitRight) ||
        menu_enabled(sutty::CommandId::kSessionSplitDown) ||
        !menu_enabled(sutty::CommandId::kSessionClosePane)) {
        puts("FAIL four-pane command menu state");
        return false;
    }
    // Accelerators bypass the greyed menu; the command handler must reject
    // the command without opening a dialog or changing the tree.
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitRight), 0);
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitDown), 0);
    PumpMessages(window.hwnd());
    if (dialog_calls != 4 ||
        window.pane_count_for_tab_for_testing(kTab) != 4 ||
        window.active_focused_pane_id_for_testing() != fourth_pane) {
        puts("FAIL four-pane split command not blocked");
        return false;
    }

    // Close the focused extra pane: it leaves the tree and focus immediately,
    // its worker is stopped asynchronously and released after reaching a
    // terminal state.
    const sutty::SessionTab* closing_pane =
        window.session_pane_for_testing(fourth_pane);
    FakePaneWorker* closing_worker = nullptr;
    if (closing_pane != nullptr && closing_pane->worker != nullptr) {
        closing_worker =
            dynamic_cast<FakePaneWorker*>(closing_pane->worker.get());
    }
    if (closing_worker == nullptr) {
        puts("FAIL close pane worker lookup");
        return false;
    }
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionClosePane), 0);
    PumpMessages(window.hwnd());
    if (window.pane_count_for_tab_for_testing(kTab) != 3 ||
        window.active_focused_pane_id_for_testing() == fourth_pane ||
        window.session_pane_for_testing(fourth_pane) != nullptr ||
        window.pane_owner_tab_id_for_testing(fourth_pane) != 0 ||
        !closing_worker->stop_requested() ||
        window.live_session_count_for_testing() != 4) {
        puts("FAIL close pane tree/focus/async state");
        return false;
    }
    refresh_menu();
    if (menu_enabled(sutty::CommandId::kSessionSplitRight) ||
        !menu_enabled(sutty::CommandId::kSessionSplitDown) ||
        !menu_enabled(sutty::CommandId::kSessionClosePane)) {
        puts("FAIL close pane menu state");
        return false;
    }
    closing_worker->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    if (window.live_session_count_for_testing() != 3) {
        puts("FAIL close pane worker release");
        return false;
    }

    // Cleanup any pending stop timers and primary worker before destroying.
    PumpMessages(window.hwnd(), 100);
    DestroyWindow(window.hwnd());
    return true;
}

bool TestPollActiveExtraPaneRemoteExit() {
    // FULL-01: the fallback mailbox poll must drain active-tab extra panes
    // without holding references into extra_panes across pane erasure.
    {
        sutty::AppWindow window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
        window.set_start_failure_modal_suppressed_for_testing(true);
        if (!CreateTestWindow(&window)) {
            puts("FAIL poll active extra window create");
            return false;
        }
        constexpr std::uint32_t kTab = 1101;
        FakePaneWorker* workers[4]{};
        if (!SetupFourPaneTab(window, kTab, workers)) {
            puts("FAIL poll active extra four-pane setup");
            return false;
        }

        // Two extra panes close remotely before their wake-up notifications
        // are delivered. The old range-for over extra_panes erased the first
        // element, compacted the vector, and skipped the second closed pane.
        workers[1]->CloseRemotely(false);
        workers[2]->CloseRemotely(false);
        window.PollSessionMailboxForTesting();
        const std::uint32_t focused =
            window.active_focused_pane_id_for_testing();
        if (window.active_tab_id_for_testing() != kTab ||
            window.pane_count_for_tab_for_testing(kTab) != 2 ||
            window.session_pane_for_testing(kTab) == nullptr ||
            window.session_pane_for_testing(kTab + 1) != nullptr ||
            window.session_pane_for_testing(kTab + 2) != nullptr ||
            window.session_pane_for_testing(kTab + 3) == nullptr ||
            (focused != kTab && focused != kTab + 3) ||
            window.live_session_count_for_testing() != 2) {
            puts("FAIL poll active extra clean exit drains all");
            return false;
        }
        // The surviving extra pane also exits without a wake-up: erasing the
        // last extra element while the primary stays open must remain safe.
        workers[3]->CloseRemotely(false);
        window.PollSessionMailboxForTesting();
        if (window.active_tab_id_for_testing() != kTab ||
            window.pane_count_for_tab_for_testing(kTab) != 1 ||
            window.focused_pane_id_for_tab_for_testing(kTab) != kTab ||
            window.session_pane_for_testing(kTab) == nullptr ||
            window.session_pane_for_testing(kTab + 3) != nullptr ||
            window.live_session_count_for_testing() != 1) {
            puts("FAIL poll active last extra clean exit");
            return false;
        }
        workers[0]->CompleteStop();
        SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
        PumpMessages(window.hwnd(), 500);
        if (IsWindow(window.hwnd())) {
            puts("FAIL poll active extra cleanup close");
            return false;
        }
    }

    // With the primary already retired, the last extra pane is the tab's last
    // pane. Its clean exit removes the whole TabPaneSet; the poll must not
    // touch the released set or iterator afterwards.
    {
        sutty::AppWindow window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
        window.set_start_failure_modal_suppressed_for_testing(true);
        if (!CreateTestWindow(&window)) {
            puts("FAIL poll last extra window create");
            return false;
        }
        constexpr std::uint32_t kTab = 1201;
        window.PrepareSessionTabForTesting(kTab);
        auto primary_owner = std::make_unique<FakePaneWorker>(
            window.session_observer_for_testing());
        FakePaneWorker* primary = primary_owner.get();
        if (!primary->Start(nullptr)) {
            puts("FAIL poll last extra primary start");
            return false;
        }
        window.AdoptSessionWorkerForTesting(std::move(primary_owner));
        PumpMessages(window.hwnd());
        if (window.SplitPaneForTesting(kTab, kTab + 1,
                                       sutty::SplitDirection::kRight,
                                       false) == nullptr) {
            puts("FAIL poll last extra split");
            return false;
        }
        auto extra_owner = std::make_unique<FakePaneWorker>(
            window.pane_observer_for_testing(kTab + 1));
        FakePaneWorker* extra = extra_owner.get();
        if (!extra->Start(nullptr) ||
            !window.AdoptSessionWorkerOnPaneForTesting(
                kTab + 1, std::move(extra_owner))) {
            puts("FAIL poll last extra adopt");
            return false;
        }
        PumpMessages(window.hwnd());

        primary->CloseRemotely(false);
        window.PollSessionMailboxForTesting();
        if (window.active_tab_id_for_testing() != kTab ||
            window.pane_count_for_tab_for_testing(kTab) != 1 ||
            window.focused_pane_id_for_tab_for_testing(kTab) != kTab + 1 ||
            window.session_pane_for_testing(kTab) != nullptr ||
            window.session_pane_for_testing(kTab + 1) == nullptr ||
            window.live_session_count_for_testing() != 1) {
            puts("FAIL poll primary retirement promotes extra");
            return false;
        }

        HWND hwnd = window.hwnd();
        extra->CloseRemotely(false);
        window.PollSessionMailboxForTesting();
        if (window.session_tab_count_for_testing() != 0 ||
            window.session_pane_for_testing(kTab + 1) != nullptr ||
            window.live_session_count_for_testing() != 0) {
            puts("FAIL poll last extra clean exit closes tab");
            return false;
        }
        PumpMessages(hwnd, 500);
        if (IsWindow(hwnd) != FALSE || window.hwnd() != nullptr) {
            puts("FAIL poll last extra clean exit closes window");
            return false;
        }
    }
    return true;
}

bool TestActiveExtraHostKeyResetRefresh() {
    // FULL-01 follow-up: a host-key start failure on an active extra pane
    // replaces that pane in place. The caller must re-resolve the pane by id
    // and run the focused refresh against the replacement, never dereference
    // the released SessionTab.
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    window.set_start_failure_modal_suppressed_for_testing(true);
    if (!CreateTestWindow(&window)) {
        puts("FAIL active extra host-key window create");
        return false;
    }
    constexpr std::uint32_t kTab = 1301;
    constexpr std::uint32_t kExtra = 1302;
    window.PrepareSessionTabForTesting(kTab);
    auto primary_owner = std::make_unique<FakePaneWorker>(
        window.session_observer_for_testing());
    FakePaneWorker* primary = primary_owner.get();
    if (!primary->Start(nullptr)) {
        puts("FAIL active extra host-key primary start");
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(primary_owner));
    PumpMessages(window.hwnd());

    sutty::SessionTab* old_extra = window.SplitPaneForTesting(
        kTab, kExtra, sutty::SplitDirection::kRight, true);
    if (old_extra == nullptr) {
        puts("FAIL active extra host-key split");
        return false;
    }
    auto extra_owner = std::make_unique<FakePaneWorker>(
        window.pane_observer_for_testing(kExtra));
    FakePaneWorker* extra = extra_owner.get();
    if (!extra->Start(nullptr) ||
        !window.AdoptSessionWorkerOnPaneForTesting(
            kExtra, std::move(extra_owner))) {
        puts("FAIL active extra host-key adopt");
        return false;
    }
    PumpMessages(window.hwnd());
    if (window.active_focused_pane_id_for_testing() != kExtra ||
        window.pane_count_for_tab_for_testing(kTab) != 2) {
        puts("FAIL active extra host-key focus setup");
        return false;
    }

    ShowWindow(window.hwnd(), SW_SHOWNOACTIVATE);
    ValidateRect(window.hwnd(), nullptr);
    extra->FailStart(sutty::ssh::SshStage::kHostKeyUnknown, false);
    window.PollSessionMailboxForTesting();
    const sutty::SessionTab* replacement =
        window.session_pane_for_testing(kExtra);
    RECT update{};
    const bool invalidated =
        GetUpdateRect(window.hwnd(), &update, FALSE) != FALSE;
    if (replacement == nullptr || replacement == old_extra ||
        replacement->worker != nullptr ||
        window.active_tab_id_for_testing() != kTab ||
        window.pane_count_for_tab_for_testing(kTab) != 2 ||
        window.focused_pane_id_for_tab_for_testing(kTab) != kExtra ||
        window.active_focused_pane_id_for_testing() != kExtra ||
        window.live_session_count_for_testing() != 1 || !invalidated) {
        puts("FAIL active extra host-key reset refresh");
        return false;
    }

    // The same path must hold for a changed host key.
    auto changed_owner = std::make_unique<FakePaneWorker>(
        window.pane_observer_for_testing(kExtra));
    FakePaneWorker* changed = changed_owner.get();
    if (!changed->Start(nullptr) ||
        !window.AdoptSessionWorkerOnPaneForTesting(
            kExtra, std::move(changed_owner))) {
        puts("FAIL active extra changed-key adopt");
        return false;
    }
    PumpMessages(window.hwnd());
    ValidateRect(window.hwnd(), nullptr);
    changed->FailStart(sutty::ssh::SshStage::kHostKeyChanged, false);
    window.PollSessionMailboxForTesting();
    const sutty::SessionTab* second_replacement =
        window.session_pane_for_testing(kExtra);
    const bool second_invalidated =
        GetUpdateRect(window.hwnd(), &update, FALSE) != FALSE;
    if (second_replacement == nullptr ||
        second_replacement == replacement ||
        second_replacement->worker != nullptr ||
        window.pane_count_for_tab_for_testing(kTab) != 2 ||
        window.focused_pane_id_for_tab_for_testing(kTab) != kExtra ||
        window.active_focused_pane_id_for_testing() != kExtra ||
        window.live_session_count_for_testing() != 1 ||
        !second_invalidated) {
        puts("FAIL active extra changed-key reset refresh");
        return false;
    }

    primary->CompleteStop();
    DestroyWindow(window.hwnd());
    return true;
}

}  // namespace

int main() {
    if (!TestPaneCommandStateAndLimit()) {
        return 1;
    }
    if (!TestPaneRoutingAndGroupClose()) {
        return 1;
    }
    if (!TestRemoteExitPaneClose()) {
        return 1;
    }
    if (!TestPollActiveExtraPaneRemoteExit()) {
        return 1;
    }
    if (!TestActiveExtraHostKeyResetRefresh()) {
        return 1;
    }
    if (!TestManualLastTabClose()) {
        return 1;
    }
    if (!TestPaneLayoutAndResize()) {
        return 1;
    }
    if (!TestFourPaneWindowFontAndBackgroundReflow()) {
        return 1;
    }
    if (!TestFourPaneDpiReflow()) {
        return 1;
    }
    puts("pane_lifecycle=ok");
    return 0;
}