#include "app_window.h"
#include "clipboard_win32.h"
#include "session_worker.h"

#include <windows.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using sutty::AppWindow;
using sutty::session::SessionEndReason;
using sutty::session::SessionError;
using sutty::session::SessionErrorCode;
using sutty::session::SessionNotification;
using sutty::session::SessionObserver;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;

std::string g_key_blob = "app-host-key-a";
bool g_accept_prompt = false;
std::wstring g_reject_host;
std::size_t g_prompt_calls = 0;
sutty::ssh::HostKeyInfo g_prompt_key;
std::vector<sutty::ssh::HostKeyInfo> g_prompt_keys;
bool g_jump_verifier_attached = false;
std::size_t g_jump_verifier_count = 0;
std::size_t g_jump_count = 0;

bool ContainsText(const std::wstring& text, const wchar_t* needle) {
    return needle != nullptr && text.find(needle) != std::wstring::npos;
}

bool AcceptHostKeyPrompt(HWND, const sutty::ssh::HostKeyInfo& key) {
    ++g_prompt_calls;
    g_prompt_key = key;
    g_prompt_keys.push_back(key);
    if (!g_reject_host.empty() && key.host == g_reject_host) {
        return false;
    }
    return g_accept_prompt;
}

class FakeHostKeyWorker final : public SessionWorker {
public:
    FakeHostKeyWorker(sutty::ssh::SshSessionConfig config,
                      SessionObserver* observer)
        : config_(std::move(config)), observer_(observer) {}

    ~FakeHostKeyWorker() override {
        RequestStop();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    bool Start(SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_) {
            return false;
        }
        started_ = true;
        state_ = SessionState::kStarting;
        thread_ = std::thread(&FakeHostKeyWorker::Run, this);
        return true;
    }

    void RequestStop() noexcept override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_requested_ = true;
            if (state_ == SessionState::kStarting ||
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
            return state_ == SessionState::kClosed ||
                   state_ == SessionState::kFailed;
        };
        if (stopped()) {
            return true;
        }
        if (timeout_ms == 0) {
            return false;
        }
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                            stopped);
    }

    bool PostInput(std::string_view, SessionError*) override { return false; }
    bool PostKey(const sutty::terminal::KeyEvent&, SessionError*) override {
        return false;
    }
    bool PostMouse(const sutty::terminal::MouseEvent&, SessionError*) override {
        return false;
    }
    bool PostResize(unsigned, unsigned, SessionError*) override { return false; }
    bool PostScroll(int, SessionError*) override { return false; }
    bool CopyText(const sutty::terminal::TextRange&, std::string*,
                  SessionError*) override {
        return false;
    }
    sutty::session::FrameSnapshotPtr TakeLatestFrame() noexcept override {
        return nullptr;
    }
    SessionStatus status() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        SessionStatus status;
        status.state = state_;
        status.end_reason = end_reason_;
        status.error = error_;
        return status;
    }

private:
    sutty::ssh::SshHostKeyVerdict InvokeVerifier(
        const sutty::ssh::SshEndpointConfig& endpoint) {
        if (!endpoint.host_key_verifier) {
            return sutty::ssh::SshHostKeyVerdict::kReject;
        }
        sutty::ssh::HostKeyInfo key;
        key.host = endpoint.host;
        key.port = endpoint.port;
        key.key_type = "ssh-ed25519";
        key.key_blob = g_key_blob;
        try {
            return endpoint.host_key_verifier(key);
        } catch (...) {
            return sutty::ssh::SshHostKeyVerdict::kReject;
        }
    }

    void Run() {
        g_jump_verifier_attached = false;
        g_jump_verifier_count = 0;
        g_jump_count = config_.jumps.size();
        sutty::ssh::SshHostKeyVerdict verdict =
            sutty::ssh::SshHostKeyVerdict::kAccept;
        bool failed_jump = false;
        std::uint8_t failed_jump_index = 0;
        for (std::size_t i = 0; i < config_.jumps.size(); ++i) {
            const auto& endpoint = config_.jumps[i].endpoint;
            if (endpoint.host_key_verifier) {
                ++g_jump_verifier_count;
                if (i == 0) {
                    g_jump_verifier_attached = true;
                }
            }
            const sutty::ssh::SshHostKeyVerdict jump_verdict =
                InvokeVerifier(endpoint);
            if (jump_verdict != sutty::ssh::SshHostKeyVerdict::kAccept) {
                verdict = jump_verdict;
                failed_jump = true;
                failed_jump_index = static_cast<std::uint8_t>(i + 1);
                break;
            }
        }
        if (verdict == sutty::ssh::SshHostKeyVerdict::kAccept) {
            verdict = InvokeVerifier(config_.endpoint);
        }

        std::unique_lock<std::mutex> lock(mutex_);
        if (stop_requested_ || state_ == SessionState::kStopping) {
            SetTerminalLocked(SessionState::kClosed, SessionEndReason::kUserStop,
                              SessionErrorCode::kStopped,
                              sutty::ssh::SshStage::kNone);
            lock.unlock();
            Notify();
            return;
        }
        if (verdict == sutty::ssh::SshHostKeyVerdict::kAccept) {
            state_ = SessionState::kRunning;
            end_reason_ = SessionEndReason::kNone;
            error_.Clear();
            lock.unlock();
            Notify();
            lock.lock();
            cv_.wait(lock, [this] { return stop_requested_; });
            SetTerminalLocked(SessionState::kClosed, SessionEndReason::kUserStop,
                              SessionErrorCode::kStopped,
                              sutty::ssh::SshStage::kNone);
            lock.unlock();
            Notify();
            return;
        }

        const sutty::ssh::SshStage stage =
            verdict == sutty::ssh::SshHostKeyVerdict::kChanged
                ? sutty::ssh::SshStage::kHostKeyChanged
                : sutty::ssh::SshStage::kHostKeyUnknown;
        SetTerminalLocked(SessionState::kFailed,
                          SessionEndReason::kStartFailed,
                          SessionErrorCode::kSshFailure, stage);
        error_.ssh_role = failed_jump ? sutty::ssh::SshConnectionRole::kJump
                                      : sutty::ssh::SshConnectionRole::kTarget;
        error_.ssh_jump_index = failed_jump ? failed_jump_index : 0;
        error_.ssh_jump_count =
            static_cast<std::uint8_t>(config_.jumps.size());
        error_.ssh_proxy_index = 0;
        error_.ssh_proxy_count = 0;
        lock.unlock();
        Notify();
    }

    void SetTerminalLocked(SessionState state, SessionEndReason reason,
                           SessionErrorCode code, sutty::ssh::SshStage stage) {
        state_ = state;
        end_reason_ = reason;
        error_.code = code;
        error_.ssh_stage = stage;
        error_.ssh_source = sutty::ssh::SshErrorSource::kInternal;
        error_.ssh_code = 0;
    }

    void Notify() noexcept {
        if (observer_ != nullptr) {
            observer_->OnSessionNotification(SessionNotification::kStateChanged);
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool started_ = false;
    bool stop_requested_ = false;
    SessionState state_ = SessionState::kIdle;
    SessionEndReason end_reason_ = SessionEndReason::kNone;
    SessionError error_;
    SessionObserver* observer_ = nullptr;
    sutty::ssh::SshSessionConfig config_;
    std::thread thread_;
};

FakeHostKeyWorker* g_worker = nullptr;

std::unique_ptr<SessionWorker> StartHostKeyWorker(
    sutty::ssh::SshSessionConfig config, SessionObserver* observer) {
    auto worker = std::make_unique<FakeHostKeyWorker>(std::move(config), observer);
    g_worker = worker.get();
    return worker;
}

bool PumpUntil(HWND hwnd, const std::function<bool()>& predicate,
               unsigned timeout_ms = 4000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    MSG message = {};
    while (std::chrono::steady_clock::now() < deadline) {
        while (PeekMessageW(&message, hwnd, 0, 0, PM_REMOVE) != FALSE) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (predicate()) {
            return true;
        }
        Sleep(1);
    }
    return predicate();
}

bool CloseWindow(AppWindow* window) {
    if (window == nullptr || window->hwnd() == nullptr) {
        return true;
    }
    SendMessageW(window->hwnd(), WM_CLOSE, 0, 0);
    return PumpUntil(window->hwnd(), [window] {
        return IsWindow(window->hwnd()) == FALSE;
    }, 5000);
}

bool RunCloseReleasesWaiter() {
    g_accept_prompt = false;
    g_prompt_calls = 0;
    auto clipboard = std::make_unique<sutty::Win32Clipboard>();
    AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96},
                     false, std::move(clipboard));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.SetSessionWorkerFactoryForTesting(&StartHostKeyWorker);
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);

    sutty::ssh::SshSessionConfig config;
    config.endpoint.host = L"close.example";
    config.endpoint.port = 2222;
    SessionError error;
    const bool started = window.StartSession(std::move(config), &error);

    bool pending = false;
    for (unsigned attempt = 0; attempt < 100 && !pending; ++attempt) {
        pending = window.host_key_prompt_pending_for_testing();
        if (!pending) {
            Sleep(10);
        }
    }
    // No pump here: the posted WM_APP prompt deliberately remains queued.
    // WM_CLOSE must cancel the broker entry and wake the blocked fake worker
    // even when the UI never got a chance to show the prompt.
    const bool closed = pending && CloseWindow(&window);
    return started && closed;
}

bool RunAcceptAndReuse() {
    g_accept_prompt = true;
    g_prompt_calls = 0;
    g_prompt_key = {};
    g_key_blob = "app-host-key-a";
    auto clipboard = std::make_unique<sutty::Win32Clipboard>();
    AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96},
                     false, std::move(clipboard));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.SetSessionWorkerFactoryForTesting(&StartHostKeyWorker);
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);
    g_worker = nullptr;

    sutty::ssh::SshSessionConfig first;
    first.endpoint.host = L"hostkey.example";
    first.endpoint.port = 2222;
    SessionError first_error;
    const bool first_started = window.StartSession(std::move(first), &first_error);
    const bool first_prompt = PumpUntil(window.hwnd(), [&window] {
        return window.host_key_prompt_count_for_testing() == 1 &&
               window.host_key_trust_size_for_testing() == 1 &&
               window.session_active();
    });
    const bool first_info =
        g_prompt_calls == 1 && g_prompt_key.host == L"hostkey.example" &&
        g_prompt_key.port == 2222 && g_prompt_key.key_type == "ssh-ed25519" &&
        g_prompt_key.key_blob == "app-host-key-a" &&
        !g_prompt_key.key_blob.empty();
    FakeHostKeyWorker* first_worker = g_worker;

    sutty::ssh::SshSessionConfig second;
    second.endpoint.host = L"hostkey.example";
    second.endpoint.port = 2222;
    SessionError second_error;
    const bool second_started = window.StartSession(std::move(second), &second_error);
    const bool second_no_prompt = PumpUntil(window.hwnd(), [&window] {
        return window.session_tab_count_for_testing() == 2 &&
               window.session_active();
    }) &&
        window.host_key_prompt_count_for_testing() == 1 &&
        window.host_key_trust_size_for_testing() == 1;
    FakeHostKeyWorker* second_worker = g_worker;
    const bool two_workers = first_worker != nullptr &&
                             second_worker != nullptr &&
                             first_worker != second_worker;
    const bool closed = CloseWindow(&window);
    return first_started && first_prompt && first_info && second_started &&
           second_no_prompt && two_workers && closed;
}

bool RunCancelLeavesBlank() {
    g_accept_prompt = false;
    g_prompt_calls = 0;
    g_prompt_key = {};
    auto clipboard = std::make_unique<sutty::Win32Clipboard>();
    AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96},
                     false, std::move(clipboard));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.SetSessionWorkerFactoryForTesting(&StartHostKeyWorker);
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);
    g_worker = nullptr;

    sutty::ssh::SshSessionConfig config;
    config.endpoint.host = L"cancel.example";
    config.endpoint.port = 2222;
    SessionError error;
    const bool started = window.StartSession(std::move(config), &error);
    const bool prompt = PumpUntil(window.hwnd(), [&window] {
        return window.host_key_prompt_count_for_testing() == 1 &&
               !window.session_active();
    });
    const bool blank =
        window.session_tab_count_for_testing() == 1 &&
        !window.session_active() && !window.host_key_prompt_pending_for_testing();
    const bool status = ContainsText(
        window.status_text_for_testing(), L"已取消主机密钥验证");
    const bool closed = CloseWindow(&window);
    return started && prompt && blank && status && closed;
}

bool RunChangedLeavesBlank() {
    g_accept_prompt = true;
    g_prompt_calls = 0;
    g_key_blob = "app-host-key-a";
    auto clipboard = std::make_unique<sutty::Win32Clipboard>();
    AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96},
                     false, std::move(clipboard));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.SetSessionWorkerFactoryForTesting(&StartHostKeyWorker);
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);
    g_worker = nullptr;

    sutty::ssh::SshSessionConfig first;
    first.endpoint.host = L"changed.example";
    first.endpoint.port = 2222;
    SessionError first_error;
    const bool first_started = window.StartSession(std::move(first), &first_error);
    const bool first_prompt = PumpUntil(window.hwnd(), [&window] {
        return window.host_key_trust_size_for_testing() == 1 &&
               window.session_active();
    });

    g_key_blob = "app-host-key-b";
    sutty::ssh::SshSessionConfig second;
    second.endpoint.host = L"changed.example";
    second.endpoint.port = 2222;
    SessionError second_error;
    const bool second_started = window.StartSession(std::move(second), &second_error);
    const bool changed = PumpUntil(window.hwnd(), [&window] {
        return window.session_tab_count_for_testing() == 2 &&
               !window.session_active() &&
               window.host_key_prompt_count_for_testing() == 1;
    });
    const bool status = ContainsText(
        window.status_text_for_testing(), L"主机密钥已变化，连接已阻止");
    const bool closed = CloseWindow(&window);
    return first_started && first_prompt && second_started && changed && status &&
           closed;
}

bool RunJumpVerifierAttached() {
    g_accept_prompt = true;
    g_prompt_calls = 0;
    g_prompt_key = {};
    g_prompt_keys.clear();
    g_jump_verifier_attached = false;
    g_jump_verifier_count = 0;
    g_jump_count = 0;
    g_reject_host.clear();
    auto clipboard = std::make_unique<sutty::Win32Clipboard>();
    AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96},
                     false, std::move(clipboard));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.SetSessionWorkerFactoryForTesting(&StartHostKeyWorker);
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);

    sutty::ssh::SshSessionConfig config;
    config.endpoint.host = L"target.example";
    config.endpoint.port = 2222;
    config.jumps.emplace_back();
    config.jumps.back().endpoint.host = L"jump.example";
    config.jumps.back().endpoint.port = 2222;
    config.jumps.back().endpoint.user = L"jumper";
    config.jumps.back().auth.password = L"jump-secret";
    SessionError error;
    const bool started = window.StartSession(std::move(config), &error);
    const bool prompts = PumpUntil(window.hwnd(), [&window] {
        return window.host_key_prompt_count_for_testing() == 2 &&
               window.host_key_trust_size_for_testing() == 2 &&
               window.session_active();
    });
    const bool attached = g_jump_verifier_attached;
    const bool order = g_prompt_calls == 2 && g_prompt_keys.size() == 2 &&
                       g_prompt_keys[0].host == L"jump.example" &&
                       g_prompt_keys[0].port == 2222 &&
                       g_prompt_keys[1].host == L"target.example" &&
                       g_prompt_keys[1].port == 2222;
    const bool closed = CloseWindow(&window);
    return started && prompts && attached && order && closed;
}

// RC-04-5 §9.4: two jumps plus target each prompt independently with the
// jump i/n / target location. Rejecting jump 2 stops before the target is
// prompted or dialed.
bool RunTwoJumpVerifierOrderAndReject() {
    bool accepted = false;
    {
        g_accept_prompt = true;
        g_reject_host.clear();
        g_prompt_calls = 0;
        g_prompt_key = {};
        g_prompt_keys.clear();
        g_worker = nullptr;
        auto clipboard = std::make_unique<sutty::Win32Clipboard>();
        AppWindow window(GetModuleHandleW(nullptr),
                         sutty::win32::DpiMetrics{96, 96}, false,
                         std::move(clipboard));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        window.SetSessionWorkerFactoryForTesting(&StartHostKeyWorker);
        window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);

        sutty::ssh::SshSessionConfig config;
        config.endpoint.host = L"target-two.example";
        config.endpoint.port = 2200;
        config.jumps.emplace_back();
        config.jumps.back().endpoint.host = L"jump-one.example";
        config.jumps.back().endpoint.port = 2201;
        config.jumps.emplace_back();
        config.jumps.back().endpoint.host = L"jump-two.example";
        config.jumps.back().endpoint.port = 2202;
        SessionError error;
        const bool started = window.StartSession(std::move(config), &error);
        const bool prompted = PumpUntil(window.hwnd(), [&window] {
            return window.host_key_prompt_count_for_testing() == 3 &&
                   window.host_key_trust_size_for_testing() == 3 &&
                   window.session_active();
        });
        const bool order =
            g_prompt_calls == 3 && g_prompt_keys.size() == 3 &&
            g_prompt_keys[0].host == L"jump-one.example" &&
            g_prompt_keys[0].port == 2201 &&
            g_prompt_keys[0].jump_index == 1 &&
            g_prompt_keys[0].jump_count == 2 &&
            g_prompt_keys[1].host == L"jump-two.example" &&
            g_prompt_keys[1].port == 2202 &&
            g_prompt_keys[1].jump_index == 2 &&
            g_prompt_keys[1].jump_count == 2 &&
            g_prompt_keys[2].host == L"target-two.example" &&
            g_prompt_keys[2].port == 2200 &&
            g_prompt_keys[2].jump_index == 0 &&
            g_prompt_keys[2].jump_count == 2;
        const bool verifiers =
            g_jump_verifier_attached && g_jump_verifier_count == 2 &&
            g_jump_count == 2;
        const bool closed = CloseWindow(&window);
        accepted = started && prompted && order && verifiers && closed;
    }

    bool rejected = false;
    {
        g_accept_prompt = true;
        g_reject_host = L"jump-two-b.example";
        g_prompt_calls = 0;
        g_prompt_key = {};
        g_prompt_keys.clear();
        g_worker = nullptr;
        auto clipboard = std::make_unique<sutty::Win32Clipboard>();
        AppWindow window(GetModuleHandleW(nullptr),
                         sutty::win32::DpiMetrics{96, 96}, false,
                         std::move(clipboard));
        if (!window.Create(SW_HIDE)) {
            g_reject_host.clear();
            return false;
        }
        window.layout_for_testing();
        window.SetSessionWorkerFactoryForTesting(&StartHostKeyWorker);
        window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);

        sutty::ssh::SshSessionConfig config;
        config.endpoint.host = L"target-reject.example";
        config.endpoint.port = 2230;
        config.jumps.emplace_back();
        config.jumps.back().endpoint.host = L"jump-one-b.example";
        config.jumps.back().endpoint.port = 2231;
        config.jumps.emplace_back();
        config.jumps.back().endpoint.host = L"jump-two-b.example";
        config.jumps.back().endpoint.port = 2232;
        SessionError error;
        const bool started = window.StartSession(std::move(config), &error);
        const bool stopped = PumpUntil(window.hwnd(), [&window] {
            return window.host_key_prompt_count_for_testing() == 2 &&
                   !window.session_active() &&
                   !window.host_key_prompt_pending_for_testing();
        });
        const bool only_two_prompts =
            g_prompt_calls == 2 && g_prompt_keys.size() == 2 &&
            g_prompt_keys[0].host == L"jump-one-b.example" &&
            g_prompt_keys[0].jump_index == 1 &&
            g_prompt_keys[0].jump_count == 2 &&
            g_prompt_keys[1].host == L"jump-two-b.example" &&
            g_prompt_keys[1].jump_index == 2 &&
            g_prompt_keys[1].jump_count == 2;
        const bool status = ContainsText(window.status_text_for_testing(),
                                         L"已取消主机密钥验证");
        const bool closed = CloseWindow(&window);
        rejected =
            started && stopped && only_two_prompts && status && closed;
    }
    g_reject_host.clear();
    return accepted && rejected;
}

AppWindow* g_nested_window = nullptr;
bool g_nested_prompt_seen = false;
bool g_nested_pending = false;
std::size_t g_nested_deferred = 0;

// AUD-16: stand in for a modal dialog that keeps pumping the owner's thread
// messages. The queued host-key prompt must defer while this loop runs, even
// across several 50 ms retry ticks, instead of nesting a second modal.
sutty::ConnectionDialogResult NestedModalDialog(HWND hwnd,
                                                sutty::ConnectionDraft*) {
    const ULONGLONG deadline = GetTickCount64() + 150;
    for (;;) {
        MSG message = {};
        while (PeekMessageW(&message, hwnd, 0, 0, PM_REMOVE) != FALSE) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (GetTickCount64() >= deadline) {
            break;
        }
        Sleep(5);
    }
    g_nested_prompt_seen = g_prompt_calls != 0;
    g_nested_pending = g_nested_window->host_key_prompt_pending_for_testing();
    g_nested_deferred =
        g_nested_window->host_key_prompt_deferred_count_for_testing();
    sutty::ConnectionDialogResult result;
    result.outcome = sutty::ConnectionDialogOutcome::kCanceled;
    return result;
}

bool RunPromptDeferredDuringModal() {
    g_accept_prompt = true;
    g_prompt_calls = 0;
    g_key_blob = "app-host-key-a";
    g_nested_prompt_seen = false;
    g_nested_pending = false;
    g_nested_deferred = 0;
    auto clipboard = std::make_unique<sutty::Win32Clipboard>();
    AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96},
                     false, std::move(clipboard));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.SetSessionWorkerFactoryForTesting(&StartHostKeyWorker);
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);
    g_nested_window = &window;

    sutty::ssh::SshSessionConfig config;
    config.endpoint.host = L"defer.example";
    config.endpoint.port = 2222;
    SessionError error;
    const bool started = window.StartSession(std::move(config), &error);
    bool pending = false;
    for (unsigned attempt = 0; attempt < 100 && !pending; ++attempt) {
        pending = window.host_key_prompt_pending_for_testing();
        if (!pending) {
            Sleep(10);
        }
    }
    // The prompt message stays queued; the connection dialog's modal pump is
    // what dispatches it, with modal_depth_ already raised.
    window.SetConnectionDialogFactoryForTesting(&NestedModalDialog);
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kFileNewSession), 0);
    const bool deferred_in_modal =
        pending && !g_nested_prompt_seen && g_nested_pending &&
        g_nested_deferred == 1;
    const bool shown_after_modal = PumpUntil(window.hwnd(), [&window] {
        return window.host_key_prompt_count_for_testing() == 1 &&
               window.host_key_trust_size_for_testing() == 1 &&
               window.session_active();
    });
    const bool single_prompt = g_prompt_calls == 1 &&
                               window.host_key_prompt_deferred_count_for_testing() == 0;
    const bool closed = CloseWindow(&window);
    g_nested_window = nullptr;
    return started && deferred_in_modal && shown_after_modal && single_prompt &&
           closed;
}

// AUD-61: an allocation failure while accepting a host key must downgrade the
// decision to rejection and stay inside the broker and window procedure.
bool RunTrustAllocationFailure() {
    sutty::HostKeyPromptBroker broker;
    sutty::FailNextHostKeyTrustForTesting();
    sutty::ssh::HostKeyInfo key;
    key.host = L"oom.example";
    key.port = 2222;
    key.key_type = "ssh-ed25519";
    key.key_blob = "app-host-key-oom";
    bool poster_called = false;
    bool resolve_result = false;
    const sutty::ssh::SshHostKeyVerdict verdict =
        broker.Request(key, 1, [&broker, &poster_called, &resolve_result](
            std::uint64_t request_id, std::uint32_t,
            const sutty::ssh::HostKeyInfo&) {
            poster_called = true;
            resolve_result = broker.Resolve(request_id, true);
            return resolve_result;
        });
    return poster_called && resolve_result &&
           verdict == sutty::ssh::SshHostKeyVerdict::kReject &&
           broker.trust_size_for_testing() == 0 &&
           !broker.HasPending() &&
           broker.pending_count_for_testing() == 0;
}

}  // namespace

int wmain() {
    struct TestCase {
        const char* name;
        bool (*run)();
    };
    const TestCase cases[] = {
        {"close_releases", &RunCloseReleasesWaiter},
        {"accept_reuse", &RunAcceptAndReuse},
        {"cancel_blank", &RunCancelLeavesBlank},
        {"changed_blank", &RunChangedLeavesBlank},
        {"jump_verifier", &RunJumpVerifierAttached},
        {"two_jump_verifier", &RunTwoJumpVerifierOrderAndReject},
        {"prompt_deferred", &RunPromptDeferredDuringModal},
        {"trust_alloc_failure", &RunTrustAllocationFailure},
    };
    for (const TestCase& test : cases) {
        if (!test.run()) {
            std::printf("app_window_host_key %s=FAIL\n", test.name);
            return 1;
        }
    }
    std::printf(
        "app_window_host_key close_releases=1 accept_reuse=1 "
        "cancel_blank=1 changed_blank=1 jump_verifier=1 two_jump_verifier=1 "
        "prompt_deferred=1 trust_alloc_failure=1 exit=0\n");
    return 0;
}
