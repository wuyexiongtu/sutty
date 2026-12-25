// RC-05-2: AppWindow per-pane tmux compatibility mode, menu check state,
// polling timer, notification routing, focus/reconnect cleanup and status hint.
#include "app_window.h"

#include <windows.h>

#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "clipboard.h"
#include "session.h"
#include "session_worker.h"

namespace {

using sutty::AppWindow;
using sutty::CommandId;
using sutty::SplitDirection;
using sutty::session::CdDirectoryQuery;
using sutty::session::CdDirectoryQueryRoot;
using sutty::session::CdDirectoryResult;
using sutty::session::FrameSnapshot;
using sutty::session::FrameSnapshotPtr;
using sutty::session::SessionError;
using sutty::session::SessionErrorCode;
using sutty::session::SessionNotification;
using sutty::session::SessionObserver;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;
using sutty::session::TmuxStateResult;

int g_failures = 0;

void Check(const char* label, bool condition) {
    if (condition) {
        return;
    }
    std::printf("FAIL %s\n", label);
    ++g_failures;
}

void CheckContains(const char* label, const std::wstring& text,
                   const wchar_t* needle) {
    if (text.find(needle) != std::wstring::npos) {
        return;
    }
    std::printf("FAIL %s (status missing expected hint)\n", label);
    ++g_failures;
}

void CheckNotContains(const char* label, const std::wstring& text,
                      const wchar_t* needle) {
    if (text.find(needle) == std::wstring::npos) {
        return;
    }
    std::printf("FAIL %s (status has unexpected hint)\n", label);
    ++g_failures;
}

FrameSnapshotPtr MakeFrame(unsigned columns, unsigned rows,
                           std::uint64_t generation, bool alt_screen) {
    auto frame = std::make_shared<FrameSnapshot>();
    frame->generation = generation;
    frame->screen.rows = rows;
    frame->screen.cols = columns;
    frame->screen.alt_screen = alt_screen;
    frame->screen.cursor.visible = true;
    frame->screen.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        auto& line = frame->screen.lines[row];
        line.line_id = row + 1;
        line.cells.resize(columns);
        if (columns > 0) {
            line.cells[0].cluster = L"tmux-contract";
            line.cells[0].width_cells = 1;
        }
    }
    frame->damage.full = true;
    return frame;
}

TmuxStateResult MakeTmuxResult(std::uint64_t request_id,
                                std::string command,
                                bool ok = true,
                                std::uint8_t clients = 1,
                                std::string path = "/srv/app",
                                std::string pane_id = "%0",
                                bool in_mode = false,
                                bool dead = false) {
    TmuxStateResult result;
    result.request_id = request_id;
    result.ok = ok;
    if (!ok) {
        result.error.code = SessionErrorCode::kSshFailure;
        return result;
    }
    result.client_count = clients;
    result.pane_id = std::move(pane_id);
    result.pane_current_command = std::move(command);
    result.pane_current_path = std::move(path);
    result.pane_in_mode = in_mode;
    result.pane_dead = dead;
    return result;
}

CdDirectoryResult MakeCdResult(std::uint64_t request_id, std::string raw,
                               bool ok = true) {
    CdDirectoryResult result;
    result.request_id = request_id;
    result.ok = ok;
    if (ok) {
        result.raw = std::move(raw);
    } else {
        result.error.code = SessionErrorCode::kSshFailure;
    }
    return result;
}

class TmuxFakeWorker final : public SessionWorker {
public:
    explicit TmuxFakeWorker(SessionObserver* observer)
        : observer_(observer) {}

    bool Start(SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_) {
            return false;
        }
        started_ = true;
        state_ = SessionState::kRunning;
        return true;
    }

    void RequestStop() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = SessionState::kClosed;
    }

    void SetPresentationActive(bool) noexcept override {}

    bool WaitForStopped(unsigned) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_ == SessionState::kClosed ||
               state_ == SessionState::kFailed;
    }

    bool PostInput(std::string_view utf8, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kRunning) {
            return false;
        }
        inputs_.emplace_back(utf8);
        return true;
    }

    bool PostKey(const sutty::terminal::KeyEvent& key,
                 SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kRunning) {
            return false;
        }
        if (fail_next_key_) {
            fail_next_key_ = false;
            if (error != nullptr) {
                error->code = SessionErrorCode::kQueueFull;
            }
            return false;
        }
        key_events_.push_back(key);
        return true;
    }

    bool PostMouse(const sutty::terminal::MouseEvent& event,
                   SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kRunning) {
            return false;
        }
        mouse_events_.push_back(event);
        return true;
    }

    bool PostResize(unsigned, unsigned, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        return true;
    }

    bool PostScroll(int, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        ++scroll_calls_;
        return true;
    }

    bool CopyText(const sutty::terminal::TextRange&, std::string* utf8,
                  SessionError* error) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++copy_calls_;
        }
        if (utf8 != nullptr) {
            utf8->clear();
        }
        if (error != nullptr) {
            error->Clear();
            error->code = SessionErrorCode::kInvalidArgument;
        }
        return false;
    }

    bool PostRemoteHistoryRequest(std::uint64_t* request_id,
                                  SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        if (request_id == nullptr) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kInvalidArgument;
            }
            return false;
        }
        *request_id = 0;
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kRunning) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kBusy;
            }
            return false;
        }
        *request_id = next_history_id_++;
        return true;
    }

    bool PostTmuxStateRequest(std::uint64_t* request_id,
                              SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        if (request_id == nullptr) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kInvalidArgument;
            }
            return false;
        }
        *request_id = 0;
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kRunning) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kBusy;
            }
            return false;
        }
        const std::uint64_t id = next_tmux_id_++;
        tmux_requests_.push_back(id);
        *request_id = id;
        return true;
    }

    bool TakeTmuxStateResult(TmuxStateResult* out) noexcept override {
        if (out == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_tmux_result_) {
            return false;
        }
        *out = std::move(tmux_result_);
        has_tmux_result_ = false;
        return true;
    }

    bool PostCdDirectoryRequest(const CdDirectoryQuery& query,
                                std::uint64_t* request_id,
                                SessionError* error = nullptr) override {
        if (error != nullptr) {
            error->Clear();
        }
        if (request_id == nullptr) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kInvalidArgument;
            }
            return false;
        }
        *request_id = 0;
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kRunning) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kBusy;
            }
            return false;
        }
        const std::uint64_t id = next_cd_id_++;
        cd_requests_.push_back(id);
        last_cd_query_ = query;
        *request_id = id;
        return true;
    }

    bool TakeCdDirectoryResult(CdDirectoryResult* out) noexcept override {
        if (out == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_cd_result_) {
            return false;
        }
        *out = std::move(cd_result_);
        has_cd_result_ = false;
        return true;
    }

    FrameSnapshotPtr TakeLatestFrame() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        FrameSnapshotPtr frame = std::move(frame_);
        frame_.reset();
        return frame;
    }

    SessionStatus status() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        SessionStatus result;
        result.state = state_;
        result.generation = generation_;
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
            frame_ = std::move(frame);
        }
        Notify(SessionNotification::kFrameReady);
    }

    void PublishTmuxResult(TmuxStateResult result) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tmux_result_ = std::move(result);
            has_tmux_result_ = true;
        }
        Notify(SessionNotification::kTmuxStateReady);
    }

    void PublishCdDirectory(CdDirectoryResult result) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cd_result_ = std::move(result);
            has_cd_result_ = true;
        }
        Notify(SessionNotification::kCdDirectoryReady);
    }

    void SetConnectionState(SessionState state) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = state;
        }
        Notify(SessionNotification::kStateChanged);
    }

    std::size_t tmux_post_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return tmux_requests_.size();
    }

    std::uint64_t last_tmux_request_id() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return tmux_requests_.empty() ? 0 : tmux_requests_.back();
    }

    std::size_t input_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return inputs_.size();
    }

    std::string last_input() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return inputs_.empty() ? std::string{} : inputs_.back();
    }

    std::size_t key_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return key_events_.size();
    }

    std::vector<sutty::terminal::KeyEvent> key_events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return key_events_;
    }

    void ClearKeyEvents() {
        std::lock_guard<std::mutex> lock(mutex_);
        key_events_.clear();
    }

    void FailNextKey() {
        std::lock_guard<std::mutex> lock(mutex_);
        fail_next_key_ = true;
    }

    std::size_t scroll_calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return scroll_calls_;
    }

    std::vector<sutty::terminal::MouseEvent> mouse_events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return mouse_events_;
    }

    void ClearMouseEvents() {
        std::lock_guard<std::mutex> lock(mutex_);
        mouse_events_.clear();
    }

    std::size_t cd_post_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return cd_requests_.size();
    }

    std::uint64_t last_cd_request_id() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return cd_requests_.empty() ? 0 : cd_requests_.back();
    }

    CdDirectoryQuery last_cd_query() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_cd_query_;
    }

    std::size_t copy_calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return copy_calls_;
    }

private:
    void Notify(SessionNotification notification) {
        if (observer_ != nullptr) {
            observer_->OnSessionNotification(notification);
        }
    }

    mutable std::mutex mutex_;
    SessionObserver* observer_ = nullptr;
    SessionState state_ = SessionState::kIdle;
    bool started_ = false;
    std::uint64_t generation_ = 1;
    std::uint64_t next_history_id_ = 1;
    std::uint64_t next_tmux_id_ = 1;
    std::vector<std::uint64_t> tmux_requests_;
    TmuxStateResult tmux_result_;
    bool has_tmux_result_ = false;
    std::string current_directory_;
    std::vector<std::string> inputs_;
    std::vector<sutty::terminal::KeyEvent> key_events_;
    std::vector<sutty::terminal::MouseEvent> mouse_events_;
    std::size_t copy_calls_ = 0;
    std::size_t scroll_calls_ = 0;
    bool fail_next_key_ = false;
    std::uint64_t next_cd_id_ = 1;
    std::vector<std::uint64_t> cd_requests_;
    CdDirectoryQuery last_cd_query_;
    CdDirectoryResult cd_result_;
    bool has_cd_result_ = false;
    FrameSnapshotPtr frame_;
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
        if (timeout_ms == 0 || GetTickCount64() >= deadline || !IsWindow(hwnd)) {
            return;
        }
        Sleep(5);
    }
}

template <typename Predicate>
bool WaitUntil(HWND hwnd, Predicate predicate, unsigned timeout_ms = 800) {
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        if (predicate()) {
            return true;
        }
        if (GetTickCount64() >= deadline) {
            return false;
        }
        PumpMessages(hwnd, 10);
    }
}

class TmuxFakeClipboard final : public sutty::Clipboard {
public:
    sutty::ClipboardReadResult ReadText(HWND, std::wstring* text,
                                        std::wstring* error,
                                        std::size_t) override {
        if (text != nullptr) {
            text->clear();
        }
        if (error != nullptr) {
            error->clear();
        }
        return sutty::ClipboardReadResult::kOk;
    }

    bool WriteText(HWND, std::wstring_view text,
                   std::wstring* error) override {
        ++write_calls;
        last_text.assign(text);
        if (error != nullptr) {
            error->clear();
        }
        return true;
    }

    unsigned write_calls = 0;
    std::wstring last_text;
};

struct Fixture {
    std::unique_ptr<AppWindow> window;
    TmuxFakeWorker* fake = nullptr;
    std::unique_ptr<TmuxFakeClipboard> clipboard_owner;
    TmuxFakeClipboard* clipboard = nullptr;

    HWND hwnd() const { return window->hwnd(); }
};

bool InitFixture(Fixture* fixture, std::uint64_t generation) {
    fixture->clipboard_owner = std::make_unique<TmuxFakeClipboard>();
    fixture->clipboard = fixture->clipboard_owner.get();
    fixture->window = std::make_unique<AppWindow>(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false,
        std::move(fixture->clipboard_owner), nullptr);
    if (!fixture->window->Create(SW_HIDE)) {
        return false;
    }
    fixture->window->SetSessionModifiersForTesting(false, false);
    fixture->window->layout_for_testing();
    fixture->window->PrepareSessionTabForTesting(101);
    auto fake_owner = std::make_unique<TmuxFakeWorker>(
        fixture->window->session_observer_for_testing());
    fixture->fake = fake_owner.get();
    if (!fixture->fake->Start(nullptr)) {
        return false;
    }
    fixture->window->AdoptSessionWorkerForTesting(std::move(fake_owner));
    fixture->window->layout_for_testing();
    fixture->fake->PushFrame(MakeFrame(fixture->window->grid_columns(),
                                       fixture->window->grid_rows(),
                                       generation, false));
    return WaitUntil(fixture->hwnd(), [fixture]() {
        return fixture->window->has_received_screen_snapshot_for_testing();
    });
}

void SendTmuxCommand(AppWindow* window) {
    SendMessageW(window->hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(CommandId::kSessionTmuxCompat), 0);
}

void PushAltFrame(Fixture* fixture, std::uint64_t generation, bool alt,
                  unsigned columns, unsigned rows) {
    fixture->fake->PushFrame(
        MakeFrame(columns, rows, generation, alt));
    PumpMessages(fixture->hwnd(), 30);
}

void PublishValid(TmuxFakeWorker* fake, std::uint64_t request_id,
                  std::string command = "bash") {
    fake->PublishTmuxResult(
        MakeTmuxResult(request_id, std::move(command), true, 1));
}

void SendChar(HWND hwnd, wchar_t ch) {
    SendMessageW(hwnd, WM_CHAR, static_cast<WPARAM>(ch), 0);
}

void SendText(HWND hwnd, const wchar_t* text) {
    for (const wchar_t* p = text; p != nullptr && *p != L'\0'; ++p) {
        SendChar(hwnd, *p);
    }
}

void SendKeyTranslated(HWND hwnd, UINT vk) {
    const LPARAM scan = static_cast<LPARAM>(
        MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    const LPARAM lparam = 1 | (scan << 16);
    PostMessageW(hwnd, WM_KEYDOWN, static_cast<WPARAM>(vk), lparam);
    PumpMessages(hwnd, 0);
}

bool MatchesContain(const std::vector<std::wstring>& matches,
                    const wchar_t* needle) {
    for (const std::wstring& match : matches) {
        if (match == needle) {
            return true;
        }
    }
    return false;
}

void ToggleAndReachReady(Fixture* fixture, std::uint64_t* generation,
                         HWND hwnd) {
    // Primary pane is already inside the outer alternate screen.
    SendTmuxCommand(fixture->window.get());
    PumpMessages(hwnd, 20);
    Check("toggle_enabled", fixture->window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("toggle_checked", fixture->window->tmux_compat_menu_checked_for_testing());
    Check("toggle_posted_probe", fixture->fake->tmux_post_count() >= 1);
    Check("toggle_timer_active", fixture->window->tmux_probe_timer_active_for_testing());
    PublishValid(fixture->fake, fixture->fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("toggle_ready", fixture->window->tmux_shell_assist_allowed_for_testing());
    (void)generation;
}

bool ClickPane(AppWindow* window, std::uint32_t tab_id,
               std::uint32_t pane_id) {
    const RECT rect = window->pane_rect_for_testing(tab_id, pane_id);
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return false;
    }
    const int x = (rect.left + rect.right) / 2;
    const int y = (rect.top + rect.bottom) / 2;
    SendMessageW(window->hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
    SendMessageW(window->hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(x, y));
    PumpMessages(window->hwnd(), 20);
    return window->active_focused_pane_id_for_testing() == pane_id;
}

void TestPrimaryProbeLifecycleAndReconnect() {
    Fixture f;
    Check("init_primary", InitFixture(&f, 1));
    if (f.window == nullptr || f.fake == nullptr) {
        return;
    }
    AppWindow* window = f.window.get();
    HWND hwnd = f.hwnd();
    window->SetTmuxProbeClockForTesting(10000);

    // Default off: no probe, no timer, no hint, menu enabled while running.
    Check("default_mode_off", !window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("default_unchecked", !window->tmux_compat_menu_checked_for_testing());
    Check("default_menu_enabled", window->tmux_compat_menu_enabled_for_testing());
    Check("default_no_probe", f.fake->tmux_post_count() == 0);
    Check("default_timer_off", !window->tmux_probe_timer_active_for_testing());
    CheckNotContains("default_status", window->status_text_for_testing(), L"tmux 兼容");
    HMENU menu = GetMenu(hwnd);
    Check("menu_present", menu != nullptr);
    Check("menu_native_unchecked",
          (GetMenuState(menu, static_cast<UINT>(CommandId::kSessionTmuxCompat),
                        MF_BYCOMMAND) &
           MF_CHECKED) == 0);

    // Enable on the normal screen: switch is remembered, no polling yet.
    SendTmuxCommand(window);
    PumpMessages(hwnd, 20);
    Check("normal_enabled", window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("normal_checked", window->tmux_compat_menu_checked_for_testing());
    Check("menu_native_checked",
          (GetMenuState(menu, static_cast<UINT>(CommandId::kSessionTmuxCompat),
                        MF_BYCOMMAND) &
           MF_CHECKED) != 0);
    Check("normal_no_probe", f.fake->tmux_post_count() == 0);
    Check("normal_timer_off", !window->tmux_probe_timer_active_for_testing());
    CheckContains("normal_standby", window->status_text_for_testing(), L"tmux 兼容: 待命");
    Check("normal_gate_allows", window->tmux_shell_assist_allowed_for_testing());

    // Enter outer alt-screen: immediate probe + 500 ms timer + probing hint.
    PushAltFrame(&f, 2, true, window->grid_columns(), window->grid_rows());
    Check("alt_probe_posted", f.fake->tmux_post_count() >= 1);
    Check("alt_timer_on", window->tmux_probe_timer_active_for_testing());
    Check("alt_gate_closed", !window->tmux_shell_assist_allowed_for_testing());
    CheckContains("alt_probing", window->status_text_for_testing(), L"tmux 兼容: 探测中");
    const std::uint64_t first_request = f.fake->last_tmux_request_id();
    Check("first_request", first_request != 0);

    // A mismatched late result is consumed and discarded.
    f.fake->PublishTmuxResult(MakeTmuxResult(first_request + 50, "bash"));
    PumpMessages(hwnd, 30);
    Check("mismatch_no_result",
          !window->tmux_probe_has_result_for_pane_for_testing(101));
    Check("mismatch_gate_closed", !window->tmux_shell_assist_allowed_for_testing());
    CheckContains("mismatch_probing", window->status_text_for_testing(),
                  L"tmux 兼容: 探测中");

    // Matching valid result enables the unified gate and status.
    PublishValid(f.fake, first_request);
    PumpMessages(hwnd, 30);
    Check("valid_has_result",
          window->tmux_probe_has_result_for_pane_for_testing(101));
    Check("valid_gate_open", window->tmux_shell_assist_allowed_for_testing());
    Check("valid_pane_id",
          window->tmux_probe_pane_id_for_pane_for_testing(101) == "%0");
    CheckContains("valid_ready", window->status_text_for_testing(), L"tmux 兼容: 已就绪");

    // Freshness expiry fails closed even before the next poll tick.
    window->SetTmuxProbeClockForTesting(10000 + 1601);
    Check("expired_gate_closed", !window->tmux_shell_assist_allowed_for_testing());
    CheckContains("expired_hint", window->status_text_for_testing(), L"tmux 兼容: 不可用");
    window->PollTmuxProbeForTesting();
    const std::size_t posts_after_expiry = f.fake->tmux_post_count();
    Check("expired_repolled", posts_after_expiry >= 2);
    Check("expired_pending_gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());
    CheckContains("expired_pending_hint", window->status_text_for_testing(),
                  L"tmux 兼容: 探测中");
    const std::uint64_t second_request = f.fake->last_tmux_request_id();
    PublishValid(f.fake, second_request);
    PumpMessages(hwnd, 30);
    Check("refreshed_ready", window->tmux_shell_assist_allowed_for_testing());

    // Fresh result with a non-shell foreground command fails closed.
    window->PollTmuxProbeForTesting();
    PublishValid(f.fake, f.fake->last_tmux_request_id(), "vim");
    PumpMessages(hwnd, 30);
    Check("non_shell_gate_closed", !window->tmux_shell_assist_allowed_for_testing());
    CheckContains("non_shell_hint", window->status_text_for_testing(),
                  L"tmux 兼容: 不可用");

    // Fresh failed result fails closed.
    window->PollTmuxProbeForTesting();
    f.fake->PublishTmuxResult(
        MakeTmuxResult(f.fake->last_tmux_request_id(), "bash", false));
    PumpMessages(hwnd, 30);
    Check("failed_gate_closed", !window->tmux_shell_assist_allowed_for_testing());
    CheckContains("failed_hint", window->status_text_for_testing(),
                  L"tmux 兼容: 不可用");

    // Fresh multi-client result fails closed.
    window->PollTmuxProbeForTesting();
    f.fake->PublishTmuxResult(
        MakeTmuxResult(f.fake->last_tmux_request_id(), "bash", true, 2));
    PumpMessages(hwnd, 30);
    Check("multi_client_gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());

    // Recover to ready.
    window->PollTmuxProbeForTesting();
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("recovered_ready", window->tmux_shell_assist_allowed_for_testing());

    // Disable: stop polling, clear state, drop late result.
    const std::uint64_t before_disable_request = f.fake->last_tmux_request_id();
    SendTmuxCommand(window);
    PumpMessages(hwnd, 20);
    Check("disabled_off", !window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("disabled_unchecked", !window->tmux_compat_menu_checked_for_testing());
    Check("menu_native_unchecked_after_disable",
          (GetMenuState(menu, static_cast<UINT>(CommandId::kSessionTmuxCompat),
                        MF_BYCOMMAND) &
           MF_CHECKED) == 0);
    Check("disabled_timer_off", !window->tmux_probe_timer_active_for_testing());
    Check("disabled_state_cleared",
          !window->tmux_probe_has_result_for_pane_for_testing(101));
    Check("disabled_gate_closed", !window->tmux_shell_assist_allowed_for_testing());
    CheckNotContains("disabled_no_hint", window->status_text_for_testing(), L"tmux 兼容");
    f.fake->PublishTmuxResult(MakeTmuxResult(before_disable_request, "bash"));
    PumpMessages(hwnd, 30);
    Check("disabled_late_ignored",
          !window->tmux_probe_has_result_for_pane_for_testing(101));
    Check("disabled_late_gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());

    // Re-enable inside alt-screen probes immediately again.
    SendTmuxCommand(window);
    PumpMessages(hwnd, 20);
    Check("reenabled_probe", f.fake->tmux_post_count() > posts_after_expiry);
    Check("reenabled_timer_on", window->tmux_probe_timer_active_for_testing());
    CheckContains("reenabled_probing", window->status_text_for_testing(),
                  L"tmux 兼容: 探测中");
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("reenabled_ready", window->tmux_shell_assist_allowed_for_testing());

    // Leaving alt-screen clears probe state and stops timer but keeps switch.
    PushAltFrame(&f, 3, false, window->grid_columns(), window->grid_rows());
    Check("leave_alt_mode_kept", window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("leave_alt_state_cleared",
          !window->tmux_probe_has_result_for_pane_for_testing(101));
    Check("leave_alt_timer_off", !window->tmux_probe_timer_active_for_testing());
    CheckContains("leave_alt_standby", window->status_text_for_testing(),
                  L"tmux 兼容: 待命");

    // Re-enter alt-screen: the retained switch probes again.
    const std::size_t before_reenter = f.fake->tmux_post_count();
    PushAltFrame(&f, 4, true, window->grid_columns(), window->grid_rows());
    Check("reenter_probe", f.fake->tmux_post_count() > before_reenter);
    Check("reenter_timer_on", window->tmux_probe_timer_active_for_testing());
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("reenter_ready", window->tmux_shell_assist_allowed_for_testing());

    // Reconnect clears probe state but retains the per-pane switch.
    const std::uint64_t pre_reconnect_request = f.fake->last_tmux_request_id();
    f.fake->SetConnectionState(SessionState::kReconnecting);
    PumpMessages(hwnd, 30);
    Check("reconnect_mode_kept", window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("reconnect_checked", window->tmux_compat_menu_checked_for_testing());
    Check("reconnect_menu_disabled", !window->tmux_compat_menu_enabled_for_testing());
    Check("reconnect_timer_off", !window->tmux_probe_timer_active_for_testing());
    Check("reconnect_state_cleared",
          !window->tmux_probe_has_result_for_pane_for_testing(101));
    Check("reconnect_gate_closed", !window->tmux_shell_assist_allowed_for_testing());
    f.fake->PublishTmuxResult(MakeTmuxResult(pre_reconnect_request, "bash"));
    PumpMessages(hwnd, 30);
    Check("reconnect_late_ignored",
          !window->tmux_probe_has_result_for_pane_for_testing(101));
    Check("reconnect_late_gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());

    // Running recovery triggers a fresh probe.
    const std::size_t before_recover = f.fake->tmux_post_count();
    f.fake->SetConnectionState(SessionState::kRunning);
    PumpMessages(hwnd, 30);
    Check("recover_menu_enabled", window->tmux_compat_menu_enabled_for_testing());
    Check("recover_timer_on", window->tmux_probe_timer_active_for_testing());
    Check("recover_probe_posted", f.fake->tmux_post_count() > before_recover);
    CheckContains("recover_probing", window->status_text_for_testing(),
                  L"tmux 兼容: 探测中");
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("recover_ready", window->tmux_shell_assist_allowed_for_testing());

    // Disconnected disables the menu command but preserves the check mark.
    f.fake->SetConnectionState(SessionState::kDisconnected);
    PumpMessages(hwnd, 30);
    Check("disconnected_menu_disabled",
          !window->tmux_compat_menu_enabled_for_testing());
    Check("disconnected_checked", window->tmux_compat_menu_checked_for_testing());
    SendTmuxCommand(window);
    PumpMessages(hwnd, 20);
    Check("disconnected_toggle_ignored",
          window->tmux_compat_enabled_for_pane_for_testing(101));
    f.fake->SetConnectionState(SessionState::kRunning);
    PumpMessages(hwnd, 30);
}

void TestSplitFocusAndTabCleanup() {
    Fixture f;
    Check("init_split", InitFixture(&f, 1));
    if (f.window == nullptr || f.fake == nullptr) {
        return;
    }
    AppWindow* window = f.window.get();
    HWND hwnd = f.hwnd();
    window->SetTmuxProbeClockForTesting(20000);
    TmuxFakeWorker* primary_fake = f.fake;

    // Primary enters alt-screen with mode on and a ready probe.
    PushAltFrame(&f, 2, true, window->grid_columns(), window->grid_rows());
    std::uint64_t generation = 2;
    ToggleAndReachReady(&f, &generation, hwnd);
    Check("split_primary_ready", window->tmux_shell_assist_allowed_for_testing());

    // Split keeps primary focused; adopt a second worker on the new pane.
    sutty::SessionTab* extra = window->SplitPaneForTesting(
        101, 201, SplitDirection::kRight, false);
    Check("split_extra_created", extra != nullptr);
    if (extra == nullptr) {
        return;
    }
    auto fake2_owner = std::make_unique<TmuxFakeWorker>(
        window->pane_observer_for_testing(201));
    TmuxFakeWorker* fake2 = fake2_owner.get();
    Check("split_fake2_start", fake2->Start(nullptr));
    Check("split_adopt", window->AdoptSessionWorkerOnPaneForTesting(
                             201, std::move(fake2_owner)));
    window->layout_for_testing();
    // Resizing after the split clears the pending pane snapshot until the
    // worker repaints; deliver the primary pane's alternate-screen frame again.
    const auto grid1 = window->pane_grid_for_testing(101, 101);
    primary_fake->PushFrame(MakeFrame(grid1.columns, grid1.rows, 3, true));
    PumpMessages(hwnd, 30);
    const auto grid2 = window->pane_grid_for_testing(101, 201);
    fake2->PushFrame(MakeFrame(grid2.columns, grid2.rows, 1, true));
    Check("split_primary_alt_restored", WaitUntil(hwnd, [&]() {
              const sutty::SessionTab* pane =
                  window->session_pane_for_testing(101);
              return pane != nullptr && pane->alt_screen;
          }));
    Check("split_extra_alt", WaitUntil(hwnd, [&]() {
              const sutty::SessionTab* pane =
                  window->session_pane_for_testing(201);
              return pane != nullptr && pane->alt_screen;
          }));

    // Focus moves to the extra pane: old pane's probe state is cleared and
    // its timer stops; new pane's per-pane mode is still off.
    Check("focus_extra", ClickPane(window, 101, 201));
    Check("focus_primary_mode_kept",
          window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("focus_primary_state_cleared",
          !window->tmux_probe_has_result_for_pane_for_testing(101));
    Check("focus_extra_mode_off",
          !window->tmux_compat_enabled_for_pane_for_testing(201));
    Check("focus_extra_timer_off", !window->tmux_probe_timer_active_for_testing());
    CheckNotContains("focus_extra_no_hint", window->status_text_for_testing(),
                     L"tmux 兼容");

    // Enable mode on the extra pane only; its probe is independent.
    SendTmuxCommand(window);
    PumpMessages(hwnd, 20);
    Check("extra_enabled", window->tmux_compat_enabled_for_pane_for_testing(201));
    Check("extra_timer_on", window->tmux_probe_timer_active_for_testing());
    Check("extra_probe_posted", fake2->tmux_post_count() >= 1);
    PublishValid(fake2, fake2->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("extra_ready", window->tmux_shell_assist_allowed_for_testing());
    Check("extra_has_result",
          window->tmux_probe_has_result_for_pane_for_testing(201));

    // Focus returns to primary: extra state cleared, primary re-probes with
    // the retained switch and its own worker.
    const std::size_t primary_posts_before = primary_fake->tmux_post_count();
    Check("focus_primary", ClickPane(window, 101, 101));
    Check("focus_back_extra_mode_kept",
          window->tmux_compat_enabled_for_pane_for_testing(201));
    Check("focus_back_extra_state_cleared",
          !window->tmux_probe_has_result_for_pane_for_testing(201));
    Check("focus_back_primary_timer_on",
          window->tmux_probe_timer_active_for_testing());
    Check("focus_back_primary_probe",
          primary_fake->tmux_post_count() > primary_posts_before);
    CheckContains("focus_back_probing", window->status_text_for_testing(),
                  L"tmux 兼容: 探测中");
    PublishValid(primary_fake, primary_fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("focus_back_ready", window->tmux_shell_assist_allowed_for_testing());

    // Late result from the now-unfocused extra worker is discarded.
    fake2->PublishTmuxResult(MakeTmuxResult(fake2->last_tmux_request_id(),
                                            "bash"));
    PumpMessages(hwnd, 30);
    Check("focus_late_extra_ignored",
          !window->tmux_probe_has_result_for_pane_for_testing(201));
    Check("focus_late_primary_ready",
          window->tmux_shell_assist_allowed_for_testing());

    // Tab switch clears the old focused pane's probe state and stops timer;
    // switching back re-probes automatically because the switch is retained.
    window->PrepareSessionTabForTesting(102);
    window->layout_for_testing();
    Check("tab_switch_primary_state_cleared",
          !window->tmux_probe_has_result_for_pane_for_testing(101));
    Check("tab_switch_primary_mode_kept",
          window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("tab_switch_timer_off", !window->tmux_probe_timer_active_for_testing());
    auto fake3_owner = std::make_unique<TmuxFakeWorker>(
        window->session_observer_for_testing());
    TmuxFakeWorker* fake3 = fake3_owner.get();
    Check("tab_fake3_start", fake3->Start(nullptr));
    window->AdoptSessionWorkerForTesting(std::move(fake3_owner));
    window->layout_for_testing();
    fake3->PushFrame(MakeFrame(window->grid_columns(), window->grid_rows(),
                               1, true));
    Check("tab102_alt", WaitUntil(hwnd, [&]() {
              const sutty::SessionTab* pane =
                  window->session_pane_for_testing(102);
              return pane != nullptr && pane->alt_screen;
          }));
    SendTmuxCommand(window);
    PumpMessages(hwnd, 20);
    Check("tab102_enabled", window->tmux_compat_enabled_for_pane_for_testing(102));
    Check("tab102_probe", fake3->tmux_post_count() >= 1);
    PublishValid(fake3, fake3->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("tab102_ready", window->tmux_shell_assist_allowed_for_testing());

    const std::size_t primary_posts_before_return =
        primary_fake->tmux_post_count();
    Check("activate_tab101", window->ActivateSessionTabForTesting(101));
    window->layout_for_testing();
    // Tab restore may drop the pending snapshot; the worker repaints the
    // primary pane in its alternate screen after the layout settles.
    const auto grid1_back = window->pane_grid_for_testing(101, 101);
    primary_fake->PushFrame(
        MakeFrame(grid1_back.columns, grid1_back.rows, 10, true));
    PumpMessages(hwnd, 30);
    Check("activate_tab101_alt", WaitUntil(hwnd, [&]() {
              const sutty::SessionTab* pane =
                  window->session_pane_for_testing(101);
              return pane != nullptr && pane->alt_screen;
          }));
    Check("activate_tab102_state_cleared",
          !window->tmux_probe_has_result_for_pane_for_testing(102));
    Check("activate_tab102_mode_kept",
          window->tmux_compat_enabled_for_pane_for_testing(102));
    Check("activate_tab101_mode_kept",
          window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("activate_tab101_timer_on",
          window->tmux_probe_timer_active_for_testing());
    Check("activate_tab101_probe",
          primary_fake->tmux_post_count() > primary_posts_before_return);
    CheckContains("activate_tab101_probing", window->status_text_for_testing(),
                  L"tmux 兼容: 探测中");
    PublishValid(primary_fake, primary_fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("activate_tab101_ready",
          window->tmux_shell_assist_allowed_for_testing());
}

void TestTmuxCompatToggleLineState() {
    // Main screen: enabling/disabling keeps the accurately tracked shell line.
    {
        Fixture f;
        Check("toggleline.main.init", InitFixture(&f, 1));
        if (f.window == nullptr || f.fake == nullptr) {
            return;
        }
        AppWindow* window = f.window.get();
        HWND hwnd = f.hwnd();
        window->SetTmuxProbeClockForTesting(10000);

        SendText(hwnd, L"ls -la");
        SendChar(hwnd, L'\r');
        PumpMessages(hwnd, 0);
        SendText(hwnd, L"abc");
        PumpMessages(hwnd, 0);

        const sutty::SessionTab* pane = window->session_pane_for_testing(101);
        Check("toggleline.main.pane", pane != nullptr);
        if (pane != nullptr) {
            Check("toggleline.main.typed",
                  pane->command_history.current_line() == L"abc");
            SendTmuxCommand(window);
            PumpMessages(hwnd, 20);
            Check("toggleline.main.enabled",
                  window->tmux_compat_enabled_for_pane_for_testing(101));
            Check("toggleline.main.line_kept",
                  pane->command_history.current_line() == L"abc");
            Check("toggleline.main.known", !pane->command_history.line_unknown());

            SendTmuxCommand(window);
            PumpMessages(hwnd, 20);
            Check("toggleline.main.off_kept",
                  pane->command_history.current_line() == L"abc");
            SendTmuxCommand(window);
            PumpMessages(hwnd, 20);
            Check("toggleline.main.reon_kept",
                  pane->command_history.current_line() == L"abc");

            // With a known non-empty line, Up must pass through to the shell
            // rather than append a history recall with zero DELs.
            const std::size_t inputs_before = f.fake->input_count();
            SendKeyTranslated(hwnd, VK_UP);
            PumpMessages(hwnd, 20);
            Check("toggleline.main.no_input",
                  f.fake->input_count() == inputs_before);
            Check("toggleline.main.up_unknown",
                  pane->command_history.line_unknown());
        }
    }

    // Alternate screen: enabling with untracked input already in the tmux
    // shell invalidates the line and keeps it unknown after the probe opens
    // the gate, so Up passes through instead of doing 0 DEL + recall.
    {
        Fixture f;
        Check("toggleline.alt.init", InitFixture(&f, 1));
        if (f.window == nullptr || f.fake == nullptr) {
            return;
        }
        AppWindow* window = f.window.get();
        HWND hwnd = f.hwnd();
        window->SetTmuxProbeClockForTesting(10000);

        SendText(hwnd, L"ls -la");
        SendChar(hwnd, L'\r');
        PumpMessages(hwnd, 0);
        PushAltFrame(&f, 2, true, window->grid_columns(), window->grid_rows());
        SendText(hwnd, L"abc");
        PumpMessages(hwnd, 0);

        SendTmuxCommand(window);
        PumpMessages(hwnd, 20);
        const sutty::SessionTab* pane = window->session_pane_for_testing(101);
        Check("toggleline.alt.pane", pane != nullptr);
        if (pane != nullptr) {
            Check("toggleline.alt.enabled",
                  window->tmux_compat_enabled_for_pane_for_testing(101));
            Check("toggleline.alt.unknown", pane->command_history.line_unknown());
            Check("toggleline.alt.empty",
                  pane->command_history.current_line().empty());
        }
        PublishValid(f.fake, f.fake->last_tmux_request_id());
        PumpMessages(hwnd, 30);
        Check("toggleline.alt.ready",
              window->tmux_shell_assist_allowed_for_testing());
        Check("toggleline.alt.unknown_after_ready",
              pane != nullptr && pane->command_history.line_unknown());

        const std::size_t inputs_before = f.fake->input_count();
        const std::size_t keys_before = f.fake->key_count();
        SendKeyTranslated(hwnd, VK_UP);
        PumpMessages(hwnd, 20);
        Check("toggleline.alt.up_no_input",
              f.fake->input_count() == inputs_before);
        Check("toggleline.alt.up_key", f.fake->key_count() == keys_before + 1);
    }
}

void TestTmuxHistoryPopupAndRecall() {
    Fixture f;
    Check("hist.init", InitFixture(&f, 1));
    if (f.window == nullptr || f.fake == nullptr) {
        return;
    }
    AppWindow* window = f.window.get();
    HWND hwnd = f.hwnd();
    window->SetTmuxProbeClockForTesting(10000);

    // Seed local history on the primary screen.
    SendText(hwnd, L"ls -la");
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"git status");
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);

    PushAltFrame(&f, 2, true, window->grid_columns(), window->grid_rows());
    ToggleAndReachReady(&f, nullptr, hwnd);

    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    Check("hist.popup.visible",
          window->history_popup_visible_for_testing());
    const std::vector<std::wstring> matches =
        window->history_popup_matches_for_testing();
    Check("hist.popup.count", matches.size() == 1);
    Check("hist.popup.match",
          !matches.empty() && matches[0] == L"git status");

    SendKeyTranslated(hwnd, VK_ESCAPE);
    Check("hist.esc.hidden",
          !window->history_popup_visible_for_testing());

    // Ctrl+C clears the shell line, then empty-line Up recalls the newest
    // command directly through the normal input path.
    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    const std::size_t inputs_before = f.fake->input_count();
    const std::size_t keys_before = f.fake->key_count();
    SendKeyTranslated(hwnd, VK_UP);
    Check("hist.recall.popup_hidden",
          !window->history_popup_visible_for_testing());
    Check("hist.recall.one_input",
          f.fake->input_count() == inputs_before + 1);
    Check("hist.recall.no_key",
          f.fake->key_count() == keys_before);
    Check("hist.recall.payload",
          f.fake->last_input() == "git status");
}

void TestTmuxEffectiveCwdPathCandidatesAndExpiry() {
    Fixture f;
    Check("cwd.init", InitFixture(&f, 1));
    if (f.window == nullptr || f.fake == nullptr) {
        return;
    }
    AppWindow* window = f.window.get();
    HWND hwnd = f.hwnd();
    window->SetTmuxProbeClockForTesting(10000);
    window->set_active_tab_connection_for_testing(L"jm", L"host", 22);
    f.fake->SetCurrentDirectory("/osc7/app");
    CheckContains("cwd.osc7.initial", window->status_text_for_testing(),
                  L"/osc7/app");

    PushAltFrame(&f, 2, true, window->grid_columns(), window->grid_rows());
    SendTmuxCommand(window);
    PumpMessages(hwnd, 20);
    CheckContains("cwd.osc7.probing", window->status_text_for_testing(),
                  L"/osc7/app");

    f.fake->PublishTmuxResult(MakeTmuxResult(
        f.fake->last_tmux_request_id(), "bash", true, 1, "/tmux/app"));
    PumpMessages(hwnd, 30);
    Check("cwd.ready", window->tmux_shell_assist_allowed_for_testing());
    CheckContains("cwd.probe.status", window->status_text_for_testing(),
                  L"/tmux/app");
    CheckNotContains("cwd.probe.no_osc7", window->status_text_for_testing(),
                     L"/osc7/app");

    SendText(hwnd, L"cd ");
    PumpMessages(hwnd, 0);
    Check("cwd.cd.post1", f.fake->cd_post_count() == 1);
    CdDirectoryQuery query = f.fake->last_cd_query();
    Check("cwd.cd.root", query.root == CdDirectoryQueryRoot::kCwd);
    Check("cwd.cd.dir", query.directory == "/tmux/app");

    f.fake->PublishCdDirectory(MakeCdResult(
        f.fake->last_cd_request_id(), "docs/\nProjects/\n"));
    PumpMessages(hwnd, 50);
    Check("cwd.cd.visible", window->history_popup_visible_for_testing());
    std::vector<std::wstring> matches =
        window->history_popup_matches_for_testing();
    Check("cwd.cd.count", matches.size() == 2);
    Check("cwd.cd.docs", MatchesContain(matches, L"cd docs"));
    Check("cwd.cd.projects", MatchesContain(matches, L"cd Projects"));

    // A fresh probe with a new pane path refreshes path candidates using the
    // probe cwd and updates the status bar immediately.
    window->PollTmuxProbeForTesting();
    const std::uint64_t path_change_request =
        f.fake->last_tmux_request_id();
    f.fake->PublishTmuxResult(MakeTmuxResult(
        path_change_request, "bash", true, 1, "/tmux/app/sub"));
    PumpMessages(hwnd, 50);
    Check("cwd.path_change.ready",
          window->tmux_shell_assist_allowed_for_testing());
    CheckContains("cwd.path_change.status",
                  window->status_text_for_testing(), L"/tmux/app/sub");
    CheckNotContains("cwd.path_change.no_osc7",
                     window->status_text_for_testing(), L"/osc7/app");
    Check("cwd.path_change.cd_post",
          f.fake->cd_post_count() == 2);
    query = f.fake->last_cd_query();
    Check("cwd.path_change.cd_dir", query.directory == "/tmux/app/sub");

    f.fake->PublishCdDirectory(MakeCdResult(
        f.fake->last_cd_request_id(), "beta/\n"));
    PumpMessages(hwnd, 50);
    Check("cwd.path_change.popup",
          window->history_popup_visible_for_testing());
    matches = window->history_popup_matches_for_testing();
    Check("cwd.path_change.one", matches.size() == 1);
    Check("cwd.path_change.beta", MatchesContain(matches, L"cd beta"));

    SendKeyTranslated(hwnd, VK_RIGHT);
    PumpMessages(hwnd, 0);
    Check("cwd.right.payload", f.fake->last_input() == "beta/");
    Check("cwd.right.hidden",
          !window->history_popup_visible_for_testing());

    // Expiry falls back to OSC 7, closes the gate, and invalidates the line.
    window->SetTmuxProbeClockForTesting(10000 + 1601);
    window->PollTmuxProbeForTesting();
    Check("cwd.expired.gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());
    CheckContains("cwd.expired.osc7", window->status_text_for_testing(),
                  L"/osc7/app");
    CheckNotContains("cwd.expired.no_probe",
                     window->status_text_for_testing(), L"/tmux/app/sub");
    Check("cwd.expired.popup_hidden",
          !window->history_popup_visible_for_testing());
    const sutty::SessionTab* pane = window->session_pane_for_testing(101);
    Check("cwd.expired.line_unknown",
          pane != nullptr && pane->command_history.line_unknown());
}

void TestTmuxStateTransitionsInvalidateLineAndPopup() {
    Fixture f;
    Check("trans.init", InitFixture(&f, 1));
    if (f.window == nullptr || f.fake == nullptr) {
        return;
    }
    AppWindow* window = f.window.get();
    HWND hwnd = f.hwnd();
    window->SetTmuxProbeClockForTesting(10000);

    SendText(hwnd, L"git status");
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    PushAltFrame(&f, 2, true, window->grid_columns(), window->grid_rows());
    ToggleAndReachReady(&f, nullptr, hwnd);

    const sutty::SessionTab* pane = window->session_pane_for_testing(101);
    Check("trans.pane", pane != nullptr);
    if (pane == nullptr) {
        return;
    }

    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    Check("trans.popup.initial",
          window->history_popup_visible_for_testing());

    // Non-shell foreground result cancels popup/recall and invalidates line.
    window->PollTmuxProbeForTesting();
    f.fake->PublishTmuxResult(MakeTmuxResult(
        f.fake->last_tmux_request_id(), "vim"));
    PumpMessages(hwnd, 30);
    Check("trans.non_shell.gate",
          !window->tmux_shell_assist_allowed_for_testing());
    Check("trans.non_shell.popup_hidden",
          !window->history_popup_visible_for_testing());
    Check("trans.non_shell.unknown", pane->command_history.line_unknown());
    Check("trans.non_shell.line_empty",
          pane->command_history.current_line().empty());

    // Returning to a shell does not guess a prompt; line stays unknown until
    // Ctrl+C (or Enter) clears the remote line.
    window->PollTmuxProbeForTesting();
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("trans.return.gate",
          window->tmux_shell_assist_allowed_for_testing());
    Check("trans.return.unknown_kept",
          pane->command_history.line_unknown());
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    Check("trans.return.no_popup",
          !window->history_popup_visible_for_testing());
    Check("trans.return.no_prefix",
          pane->command_history.current_line().empty());

    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    Check("trans.ctrl_c.reset", !pane->command_history.line_unknown());
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    Check("trans.ctrl_c.popup",
          window->history_popup_visible_for_testing());

    // pane_id change invalidates even while the new pane is still a shell.
    window->PollTmuxProbeForTesting();
    f.fake->PublishTmuxResult(MakeTmuxResult(
        f.fake->last_tmux_request_id(), "bash", true, 1, "/srv/app", "%1"));
    PumpMessages(hwnd, 30);
    Check("trans.pane_id.gate",
          window->tmux_shell_assist_allowed_for_testing());
    Check("trans.pane_id.updated",
          window->tmux_probe_pane_id_for_pane_for_testing(101) == "%1");
    Check("trans.pane_id.popup_hidden",
          !window->history_popup_visible_for_testing());
    Check("trans.pane_id.unknown", pane->command_history.line_unknown());

    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    Check("trans.pane_id.popup",
          window->history_popup_visible_for_testing());

    // Copy-mode (pane_in_mode=1) fails closed and invalidates.
    window->PollTmuxProbeForTesting();
    f.fake->PublishTmuxResult(MakeTmuxResult(
        f.fake->last_tmux_request_id(), "bash", true, 1, "/srv/app", "%1",
        true));
    PumpMessages(hwnd, 30);
    Check("trans.in_mode.gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());
    Check("trans.in_mode.popup_hidden",
          !window->history_popup_visible_for_testing());
    Check("trans.in_mode.unknown", pane->command_history.line_unknown());

    // Recover to shell, clear with Ctrl+C, then verify probe failure path.
    window->PollTmuxProbeForTesting();
    f.fake->PublishTmuxResult(MakeTmuxResult(
        f.fake->last_tmux_request_id(), "bash", true, 1, "/srv/app", "%1"));
    PumpMessages(hwnd, 30);
    Check("trans.in_mode.recovered",
          window->tmux_shell_assist_allowed_for_testing());
    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    Check("trans.fail.setup_popup",
          window->history_popup_visible_for_testing());

    window->PollTmuxProbeForTesting();
    f.fake->PublishTmuxResult(MakeTmuxResult(
        f.fake->last_tmux_request_id(), "bash", false));
    PumpMessages(hwnd, 30);
    Check("trans.fail.gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());
    Check("trans.fail.popup_hidden",
          !window->history_popup_visible_for_testing());
    Check("trans.fail.unknown", pane->command_history.line_unknown());

    // Fresh recovery plus expiry also invalidates an open popup/line.
    window->PollTmuxProbeForTesting();
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("trans.expiry.recovered",
          window->tmux_shell_assist_allowed_for_testing());
    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    Check("trans.expiry.setup_popup",
          window->history_popup_visible_for_testing());

    window->SetTmuxProbeClockForTesting(10000 + 1601);
    window->PollTmuxProbeForTesting();
    Check("trans.expiry.gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());
    Check("trans.expiry.popup_hidden",
          !window->history_popup_visible_for_testing());
    Check("trans.expiry.unknown", pane->command_history.line_unknown());
}

void TestTmuxSubmitProbeTimer() {
    Fixture f;
    Check("submit.init", InitFixture(&f, 1));
    if (f.window == nullptr || f.fake == nullptr) {
        return;
    }
    AppWindow* window = f.window.get();
    HWND hwnd = f.hwnd();
    window->SetTmuxProbeClockForTesting(10000);
    PushAltFrame(&f, 2, true, window->grid_columns(), window->grid_rows());
    ToggleAndReachReady(&f, nullptr, hwnd);

    // Enter schedules a delayed sample; firing it forces a new latest-wins
    // request even when a periodic probe was already in flight.
    window->PollTmuxProbeForTesting();
    const std::uint64_t in_flight = f.fake->last_tmux_request_id();
    const std::size_t posts_before = f.fake->tmux_post_count();
    SendText(hwnd, L"echo hi");
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    Check("submit.timer_armed",
          window->tmux_submit_probe_timer_active_for_testing());
    window->FireTmuxSubmitProbeTimerForTesting();
    Check("submit.timer_cleared",
          !window->tmux_submit_probe_timer_active_for_testing());
    Check("submit.forced_post",
          f.fake->tmux_post_count() == posts_before + 1);
    Check("submit.new_request",
          f.fake->last_tmux_request_id() != in_flight);
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("submit.ready_again",
          window->tmux_shell_assist_allowed_for_testing());

    // Leaving the alternate screen cancels any pending submit timer and a
    // stale fire cannot post another probe.
    SendText(hwnd, L"pwd");
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    Check("submit.rearm",
          window->tmux_submit_probe_timer_active_for_testing());
    const std::size_t posts_before_leave = f.fake->tmux_post_count();
    PushAltFrame(&f, 3, false, window->grid_columns(), window->grid_rows());
    Check("submit.cancel_on_leave",
          !window->tmux_submit_probe_timer_active_for_testing());
    window->FireTmuxSubmitProbeTimerForTesting();
    Check("submit.stale_fire_ignored",
          f.fake->tmux_post_count() == posts_before_leave);
}

void TestTmuxMouseCursorPositioning() {
    Fixture f;
    Check("mouse.init", InitFixture(&f, 1));
    if (f.window == nullptr || f.fake == nullptr) {
        return;
    }
    AppWindow* window = f.window.get();
    HWND hwnd = f.hwnd();
    const unsigned rows = window->grid_rows();
    const unsigned columns = window->grid_columns();
    Check("mouse.grid", rows >= 3 && columns >= 12);
    if (rows < 3 || columns < 12) {
        return;
    }
    window->SetTmuxProbeClockForTesting(10000);
    const auto layout = window->pane_grid_for_testing(101, 101);
    const auto cell_x = [&](unsigned column) {
        return static_cast<int>(layout.origin_x) +
               static_cast<int>((column * 2u + 1u) * layout.cell_width / 2u);
    };
    const auto cell_y = [&](unsigned row) {
        return static_cast<int>(layout.origin_y) +
               static_cast<int>((row * 2u + 1u) * layout.cell_height / 2u);
    };
    const auto make_frame = [&](std::uint64_t generation,
                                std::uint64_t first_line,
                                std::uint8_t mouse_mode) {
        auto frame = std::make_shared<FrameSnapshot>();
        frame->generation = generation;
        frame->screen.rows = rows;
        frame->screen.cols = columns;
        frame->screen.alt_screen = true;
        frame->screen.mouse_mode = mouse_mode;
        frame->screen.cursor.visible = true;
        frame->screen.lines.resize(rows);
        for (unsigned row = 0; row < rows; ++row) {
            auto& line = frame->screen.lines[row];
            line.line_id = first_line + row;
            line.cells.resize(columns);
            for (auto& cell : line.cells) {
                cell.cluster = L" ";
                cell.width_cells = 1;
            }
        }
        frame->damage.full = true;
        return frame;
    };
    const auto put_text = [](FrameSnapshot& frame, unsigned row,
                             unsigned column, const wchar_t* text) {
        for (std::size_t i = 0; text[i] != L'\0'; ++i) {
            frame.screen.lines[row].cells[column + i].cluster =
                std::wstring(1, text[i]);
            frame.screen.lines[row].cells[column + i].width_cells = 1;
        }
    };
    const auto click = [&](int x, int y) {
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
        SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
    };
    const auto keys_are = [&](sutty::terminal::Key expected,
                              std::size_t count) {
        const auto events = f.fake->key_events();
        if (events.size() != count) {
            return false;
        }
        for (const auto& event : events) {
            if (event.key != expected || event.shift || event.control ||
                event.alt) {
                return false;
            }
        }
        return true;
    };

    auto frame = make_frame(2, 9300, 0);
    put_text(*frame, 0, 0, L"aaaaaaaa");
    put_text(*frame, 1, 0, L"bbbb");
    frame->screen.lines[1].continuation = true;
    frame->screen.cursor.row = 1;
    frame->screen.cursor.column = 3;
    f.fake->PushFrame(std::move(frame));
    PumpMessages(hwnd, 30);

    // Mode off: alternate screen still rejects local cursor positioning.
    f.fake->ClearKeyEvents();
    click(cell_x(columns - 2), cell_y(0));
    Check("mouse.mode_off.no_keys", f.fake->key_events().empty());
    Check("mouse.mode_off.no_selection",
          !window->has_selection_for_testing());

    SendTmuxCommand(window);
    PumpMessages(hwnd, 20);
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("mouse.ready", window->tmux_shell_assist_allowed_for_testing());

    // Gate open, mouse off: click moves the remote cursor across the soft-wrap
    // chain with plain Left arrow keys and no local selection.
    f.fake->ClearKeyEvents();
    click(cell_x(columns - 2), cell_y(0));
    PumpMessages(hwnd, 0);
    Check("mouse.wrap.left5", keys_are(sutty::terminal::Key::kLeft, 5));
    Check("mouse.wrap.no_selection",
          !window->has_selection_for_testing());
    Check("mouse.wrap.no_mouse", f.fake->mouse_events().empty());

    // Reverse direction across the same soft-wrap chain uses Right arrows.
    auto wrap_right = make_frame(3, 9350, 0);
    put_text(*wrap_right, 0, 0, L"aaaaaaaa");
    put_text(*wrap_right, 1, 0, L"bbbb");
    wrap_right->screen.lines[1].continuation = true;
    wrap_right->screen.cursor.row = 0;
    wrap_right->screen.cursor.column = columns - 2;
    f.fake->PushFrame(std::move(wrap_right));
    PumpMessages(hwnd, 30);
    f.fake->ClearKeyEvents();
    click(cell_x(2), cell_y(1));
    PumpMessages(hwnd, 0);
    Check("mouse.wrap.right4", keys_are(sutty::terminal::Key::kRight, 4));

    // RC-06-4: mouse-off dragging abandons cursor positioning and selects the
    // current alternate-screen snapshot instead.
    f.fake->ClearKeyEvents();
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(cell_x(columns - 2), cell_y(0)));
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(cell_x(columns - 2) + 100, cell_y(1)));
    SendMessageW(hwnd, WM_LBUTTONUP, 0,
                 MAKELPARAM(cell_x(columns - 2) + 100, cell_y(1)));
    PumpMessages(hwnd, 0);
    Check("mouse.drag.no_keys", f.fake->key_events().empty());
    Check("mouse.drag.selection",
          window->has_selection_for_testing() &&
              !window->selection_drag_active_for_testing());

    // A rapid second click (WM_LBUTTONDBLCLK) still positions the cursor.
    f.fake->ClearKeyEvents();
    SendMessageW(hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(cell_x(2), cell_y(1)));
    SendMessageW(hwnd, WM_LBUTTONUP, 0,
                 MAKELPARAM(cell_x(2), cell_y(1)));
    PumpMessages(hwnd, 0);
    Check("mouse.dblclk.right4",
          keys_are(sutty::terminal::Key::kRight, 4));
    Check("mouse.dblclk.no_selection",
          !window->has_selection_for_testing());

    // Hard newline rows are not part of the soft-wrap chain.
    auto hard = make_frame(4, 9400, 0);
    put_text(*hard, 0, 0, L"aaaaaaaa");
    put_text(*hard, 1, 0, L"bbbb");
    hard->screen.lines[1].continuation = false;
    hard->screen.cursor.row = 1;
    hard->screen.cursor.column = 2;
    f.fake->PushFrame(std::move(hard));
    PumpMessages(hwnd, 30);
    f.fake->ClearKeyEvents();
    click(cell_x(2), cell_y(0));
    Check("mouse.hard_newline.rejected", f.fake->key_events().empty());

    // mouse on: tmux owns the click; no local cursor movement or selection.
    auto mouse_on = make_frame(5, 9500, 1);
    put_text(*mouse_on, 0, 0, L"aaaaaaaa");
    put_text(*mouse_on, 1, 0, L"bbbb");
    mouse_on->screen.lines[1].continuation = true;
    mouse_on->screen.cursor.row = 1;
    mouse_on->screen.cursor.column = 3;
    f.fake->PushFrame(std::move(mouse_on));
    PumpMessages(hwnd, 30);
    f.fake->ClearKeyEvents();
    f.fake->ClearMouseEvents();
    click(cell_x(columns - 2), cell_y(0));
    PumpMessages(hwnd, 0);
    const auto mouse_events = f.fake->mouse_events();
    Check("mouse.mouse_on.no_keys", f.fake->key_events().empty());
    Check("mouse.mouse_on.no_selection",
          !window->has_selection_for_testing());
    Check("mouse.mouse_on.remote_count", mouse_events.size() == 2);
    Check("mouse.mouse_on.remote_down",
          !mouse_events.empty() &&
              mouse_events[0].action ==
                  sutty::terminal::MouseAction::kButtonDown &&
              mouse_events[0].button ==
                  sutty::terminal::MouseButton::kLeft);
    Check("mouse.mouse_on.remote_up",
          mouse_events.size() >= 2 &&
              mouse_events[1].action ==
                  sutty::terminal::MouseAction::kButtonUp &&
              mouse_events[1].button ==
                  sutty::terminal::MouseButton::kLeft);

    // mouse on + Alt-left must not bypass tmux reporting into local cursor
    // positioning either.
    f.fake->ClearKeyEvents();
    f.fake->ClearMouseEvents();
    window->SetSessionModifiersForTesting(false, false, true);
    click(cell_x(columns - 2), cell_y(0));
    window->ClearSessionModifiersForTesting();
    PumpMessages(hwnd, 0);
    Check("mouse.mouse_on.alt_no_keys", f.fake->key_events().empty());
    Check("mouse.mouse_on.alt_no_bypass",
          f.fake->mouse_events().empty() &&
              !window->has_selection_for_testing());

    // mouse off again, gate closes on non-shell: click is rejected.
    auto off_again = make_frame(6, 9600, 0);
    put_text(*off_again, 0, 0, L"aaaaaaaa");
    put_text(*off_again, 1, 0, L"bbbb");
    off_again->screen.lines[1].continuation = true;
    off_again->screen.cursor.row = 1;
    off_again->screen.cursor.column = 3;
    f.fake->PushFrame(std::move(off_again));
    PumpMessages(hwnd, 30);
    window->PollTmuxProbeForTesting();
    f.fake->PublishTmuxResult(MakeTmuxResult(
        f.fake->last_tmux_request_id(), "vim"));
    PumpMessages(hwnd, 30);
    Check("mouse.gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());
    f.fake->ClearKeyEvents();
    f.fake->ClearMouseEvents();
    click(cell_x(columns - 2), cell_y(0));
    PumpMessages(hwnd, 0);
    Check("mouse.gate_closed.no_keys", f.fake->key_events().empty());
    Check("mouse.gate_closed.no_mouse", f.fake->mouse_events().empty());
    Check("mouse.gate_closed.local_selection_allowed",
          window->has_selection_for_testing());
}

void TestTmuxAutoDetectHint() {
    Fixture f;
    Check("auto.init", InitFixture(&f, 1));
    if (f.window == nullptr || f.fake == nullptr) {
        return;
    }
    AppWindow* window = f.window.get();
    HWND hwnd = f.hwnd();
    window->SetTmuxProbeClockForTesting(30000);

    // Primary screen keeps the default off behavior with zero probes.
    Check("auto.primary_no_probe", f.fake->tmux_post_count() == 0);
    CheckNotContains("auto.primary_no_hint", window->status_text_for_testing(),
                     L"检测到 tmux");

    // Entering the outer alternate screen with the switch off probes once.
    PushAltFrame(&f, 2, true, window->grid_columns(), window->grid_rows());
    const std::size_t entry_posts = f.fake->tmux_post_count();
    Check("auto.entry_probe_once", entry_posts == 1);
    Check("auto.entry_pending",
          window->tmux_auto_detect_pending_for_pane_for_testing(101));
    Check("auto.entry_timer_off", !window->tmux_probe_timer_active_for_testing());
    Check("auto.entry_mode_off",
          !window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("auto.entry_gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());
    CheckNotContains("auto.pending_no_hint",
                     window->status_text_for_testing(), L"检测到 tmux");

    // Additional alternate-screen frames do not multiply detection probes.
    PushAltFrame(&f, 3, true, window->grid_columns(), window->grid_rows());
    Check("auto.one_shot", f.fake->tmux_post_count() == entry_posts);

    // A valid single-client tmux result shows only the hint, never opens the
    // assist gate or turns the explicit switch on.
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("auto.hint_flag",
          window->tmux_auto_detect_hint_for_pane_for_testing(101));
    Check("auto.hint_pending_cleared",
          !window->tmux_auto_detect_pending_for_pane_for_testing(101));
    CheckContains("auto.hint_text", window->status_text_for_testing(),
                  L"检测到 tmux：可在“会话 > tmux 兼容模式”开启");
    Check("auto.hint_mode_off",
          !window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("auto.hint_gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());
    Check("auto.hint_no_probe_result",
          !window->tmux_probe_has_result_for_pane_for_testing(101));
    Check("auto.hint_timer_off", !window->tmux_probe_timer_active_for_testing());
    PushAltFrame(&f, 4, true, window->grid_columns(), window->grid_rows());
    Check("auto.hint_still_one_shot", f.fake->tmux_post_count() == entry_posts);

    // Leaving the alternate screen clears the hint and detection state.
    PushAltFrame(&f, 5, false, window->grid_columns(), window->grid_rows());
    Check("auto.leave_hint_cleared",
          !window->tmux_auto_detect_hint_for_pane_for_testing(101));
    CheckNotContains("auto.leave_no_hint",
                     window->status_text_for_testing(), L"检测到 tmux");

    // A fresh alternate-screen episode probes again; failure stays silent.
    const std::size_t before_failed = f.fake->tmux_post_count();
    PushAltFrame(&f, 6, true, window->grid_columns(), window->grid_rows());
    Check("auto.failed_episode_probe",
          f.fake->tmux_post_count() == before_failed + 1);
    f.fake->PublishTmuxResult(
        MakeTmuxResult(f.fake->last_tmux_request_id(), "bash", false));
    PumpMessages(hwnd, 30);
    Check("auto.failed_no_hint",
          !window->tmux_auto_detect_hint_for_pane_for_testing(101));
    CheckNotContains("auto.failed_status",
                     window->status_text_for_testing(), L"检测到 tmux");

    // A successful detection followed by enabling replaces the hint with the
    // regular probing/ready status.
    PushAltFrame(&f, 7, false, window->grid_columns(), window->grid_rows());
    PushAltFrame(&f, 8, true, window->grid_columns(), window->grid_rows());
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("auto.second_hint",
          window->tmux_auto_detect_hint_for_pane_for_testing(101));
    SendTmuxCommand(window);
    PumpMessages(hwnd, 20);
    Check("auto.enabled",
          window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("auto.toggle_clears_hint",
          !window->tmux_auto_detect_hint_for_pane_for_testing(101));
    CheckContains("auto.toggle_probing", window->status_text_for_testing(),
                  L"tmux 兼容: 探测中");
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("auto.toggle_ready", window->tmux_shell_assist_allowed_for_testing());

    // Manually disabling inside alt-screen suppresses re-detection for this
    // alternate-screen episode.
    const std::size_t before_disable = f.fake->tmux_post_count();
    SendTmuxCommand(window);
    PumpMessages(hwnd, 20);
    Check("auto.disable_off",
          !window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("auto.disable_no_hint",
          !window->tmux_auto_detect_hint_for_pane_for_testing(101));
    CheckNotContains("auto.disable_status", window->status_text_for_testing(),
                     L"检测到 tmux");
    Check("auto.disable_no_probe", f.fake->tmux_post_count() == before_disable);
    PushAltFrame(&f, 9, true, window->grid_columns(), window->grid_rows());
    Check("auto.disable_suppressed", f.fake->tmux_post_count() == before_disable);

    // Leaving and re-entering re-arms auto-detection.
    PushAltFrame(&f, 10, false, window->grid_columns(), window->grid_rows());
    PushAltFrame(&f, 11, true, window->grid_columns(), window->grid_rows());
    Check("auto.rearmed", f.fake->tmux_post_count() == before_disable + 1);
}

void TestRc064AltSelectionCopyCtrlAndTuiHint() {
    Fixture f;
    Check("rc064.init", InitFixture(&f, 1));
    if (f.window == nullptr || f.fake == nullptr) {
        return;
    }
    AppWindow* window = f.window.get();
    HWND hwnd = f.hwnd();
    const unsigned rows = window->grid_rows();
    const unsigned columns = window->grid_columns();
    Check("rc064.grid", rows >= 3 && columns >= 16);
    if (rows < 3 || columns < 16) {
        return;
    }
    window->SetTmuxProbeClockForTesting(10000);
    const auto layout = window->pane_grid_for_testing(101, 101);
    const auto cell_x = [&](unsigned column) {
        return static_cast<int>(layout.origin_x) +
               static_cast<int>((column * 2u + 1u) * layout.cell_width / 2u);
    };
    const auto cell_y = [&](unsigned row) {
        return static_cast<int>(layout.origin_y) +
               static_cast<int>((row * 2u + 1u) * layout.cell_height / 2u);
    };
    const auto make_alt_frame = [&](std::uint64_t generation,
                                    std::uint64_t first_line,
                                    std::uint8_t mouse_mode,
                                    unsigned cursor_row,
                                    unsigned cursor_column) {
        auto frame = std::make_shared<FrameSnapshot>();
        frame->generation = generation;
        frame->screen.rows = rows;
        frame->screen.cols = columns;
        frame->screen.alt_screen = true;
        frame->screen.mouse_mode = mouse_mode;
        frame->screen.cursor.visible = true;
        frame->screen.cursor.row = cursor_row;
        frame->screen.cursor.column = cursor_column;
        frame->screen.lines.resize(rows);
        for (unsigned row = 0; row < rows; ++row) {
            auto& line = frame->screen.lines[row];
            line.line_id = first_line + row;
            line.cells.resize(columns);
            for (auto& cell : line.cells) {
                cell.cluster = L" ";
                cell.width_cells = 1;
            }
        }
        frame->damage.full = true;
        return frame;
    };
    const auto put_text = [](FrameSnapshot& frame, unsigned row,
                             unsigned column, const wchar_t* text) {
        for (std::size_t i = 0; text[i] != L'\0'; ++i) {
            frame.screen.lines[row].cells[column + i].cluster =
                std::wstring(1, text[i]);
            frame.screen.lines[row].cells[column + i].width_cells = 1;
        }
    };
    const auto copy_command = [&]() {
        SendMessageW(hwnd, WM_COMMAND,
                     static_cast<WPARAM>(CommandId::kEditCopy), 0);
        PumpMessages(hwnd, 0);
    };

    PushAltFrame(&f, 2, true, columns, rows);
    ToggleAndReachReady(&f, nullptr, hwnd);
    Check("rc064.ready", window->tmux_shell_assist_allowed_for_testing());

    auto frame = make_alt_frame(3, 9700, 0, 0, 10);
    put_text(*frame, 0, 0, L"alpha beta");
    put_text(*frame, 1, 0, L"second line");
    f.fake->PushFrame(std::move(frame));
    PumpMessages(hwnd, 30);

    // mouse off: dragging past the threshold selects the visible alt snapshot
    // and never sends cursor keys or invokes worker scrollback CopyText.
    f.fake->ClearKeyEvents();
    f.fake->ClearMouseEvents();
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(cell_x(0), cell_y(0)));
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(cell_x(10), cell_y(0)));
    SendMessageW(hwnd, WM_LBUTTONUP, 0,
                 MAKELPARAM(cell_x(10), cell_y(0)));
    PumpMessages(hwnd, 0);
    Check("rc064.drag.no_keys", f.fake->key_events().empty());
    Check("rc064.drag.no_mouse", f.fake->mouse_events().empty());
    Check("rc064.drag.selection",
          window->has_selection_for_testing() &&
              !window->selection_drag_active_for_testing());
    const unsigned clipboard_before = f.clipboard->write_calls;
    copy_command();
    Check("rc064.copy.writes", f.clipboard->write_calls == clipboard_before + 1);
    Check("rc064.copy.text", f.clipboard->last_text == L"alpha beta");
    Check("rc064.copy.no_worker_scrollback", f.fake->copy_calls() == 0);

    // Any new alternate-screen frame clears the selection.
    auto next_frame = make_alt_frame(4, 9800, 0, 0, 10);
    put_text(*next_frame, 0, 0, L"alpha beta");
    f.fake->PushFrame(std::move(next_frame));
    PumpMessages(hwnd, 30);
    Check("rc064.new_alt_frame_clears", !window->has_selection_for_testing());

    // Ctrl+left mouse off performs local positioning and never selects, even
    // when dragged.
    {
        auto ctrl_frame = make_alt_frame(5, 9900, 0, 0, 9);
        put_text(*ctrl_frame, 0, 0, L"alpha beta");
        f.fake->PushFrame(std::move(ctrl_frame));
        PumpMessages(hwnd, 30);
    }
    f.fake->ClearKeyEvents();
    window->SetSessionModifiersForTesting(false, true);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(cell_x(2), cell_y(0)));
    SendMessageW(hwnd, WM_LBUTTONUP, 0,
                 MAKELPARAM(cell_x(2), cell_y(0)));
    window->ClearSessionModifiersForTesting();
    PumpMessages(hwnd, 0);
    {
        const auto keys = f.fake->key_events();
        bool left7 = keys.size() == 7;
        for (const auto& event : keys) {
            left7 = left7 && event.key == sutty::terminal::Key::kLeft &&
                    !event.shift && !event.control && !event.alt;
        }
        Check("rc064.ctrl.mouse_off.left7", left7);
    }
    Check("rc064.ctrl.mouse_off.no_selection",
          !window->has_selection_for_testing());

    f.fake->ClearKeyEvents();
    f.fake->ClearMouseEvents();
    window->SetSessionModifiersForTesting(false, true);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(cell_x(2), cell_y(0)));
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(cell_x(10), cell_y(0)));
    SendMessageW(hwnd, WM_LBUTTONUP, 0,
                 MAKELPARAM(cell_x(10), cell_y(0)));
    window->ClearSessionModifiersForTesting();
    PumpMessages(hwnd, 0);
    Check("rc064.ctrl.mouse_off.drag_no_keys", f.fake->key_events().empty());
    Check("rc064.ctrl.mouse_off.drag_no_selection",
          !window->has_selection_for_testing() &&
              !window->selection_drag_active_for_testing());

    // mouse on: Ctrl+left bypasses remote mouse reporting, moves locally and
    // never selects; dragging cancels without leaking remote events/selection.
    auto mouse_on = make_alt_frame(6, 10000, 1, 0, 9);
    put_text(*mouse_on, 0, 0, L"alpha beta");
    f.fake->PushFrame(std::move(mouse_on));
    PumpMessages(hwnd, 30);
    Check("rc064.new_frame_clears2", !window->has_selection_for_testing());
    f.fake->ClearKeyEvents();
    f.fake->ClearMouseEvents();
    window->SetSessionModifiersForTesting(false, true);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(cell_x(2), cell_y(0)));
    SendMessageW(hwnd, WM_LBUTTONUP, 0,
                 MAKELPARAM(cell_x(2), cell_y(0)));
    window->ClearSessionModifiersForTesting();
    PumpMessages(hwnd, 0);
    {
        const auto keys = f.fake->key_events();
        bool left7 = keys.size() == 7;
        for (const auto& event : keys) {
            left7 = left7 && event.key == sutty::terminal::Key::kLeft &&
                    !event.shift && !event.control && !event.alt;
        }
        Check("rc064.ctrl.mouse_on.left7", left7);
    }
    Check("rc064.ctrl.mouse_on.no_mouse", f.fake->mouse_events().empty());
    Check("rc064.ctrl.mouse_on.no_selection",
          !window->has_selection_for_testing());

    f.fake->ClearKeyEvents();
    f.fake->ClearMouseEvents();
    window->SetSessionModifiersForTesting(false, true);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(cell_x(2), cell_y(0)));
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(cell_x(10), cell_y(0)));
    SendMessageW(hwnd, WM_LBUTTONUP, 0,
                 MAKELPARAM(cell_x(10), cell_y(0)));
    window->ClearSessionModifiersForTesting();
    PumpMessages(hwnd, 0);
    Check("rc064.ctrl.mouse_on.drag_no_keys", f.fake->key_events().empty());
    Check("rc064.ctrl.mouse_on.drag_no_mouse", f.fake->mouse_events().empty());
    Check("rc064.ctrl.mouse_on.drag_no_selection",
          !window->has_selection_for_testing());
    Check("rc064.ctrl.mouse_on.remote_not_sent",
          f.fake->mouse_events().empty());

    // mouse on: Shift+left bypasses remote mouse and selects the current alt
    // snapshot for copying.
    f.fake->ClearKeyEvents();
    f.fake->ClearMouseEvents();
    window->SetSessionModifiersForTesting(true, false);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(cell_x(0), cell_y(0)));
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(cell_x(10), cell_y(0)));
    SendMessageW(hwnd, WM_LBUTTONUP, 0,
                 MAKELPARAM(cell_x(10), cell_y(0)));
    window->ClearSessionModifiersForTesting();
    PumpMessages(hwnd, 0);
    Check("rc064.shift.mouse_on.no_mouse", f.fake->mouse_events().empty());
    Check("rc064.shift.mouse_on.selection",
          window->has_selection_for_testing());
    const unsigned clipboard_before_shift = f.clipboard->write_calls;
    copy_command();
    Check("rc064.shift.copy",
          f.clipboard->write_calls == clipboard_before_shift + 1 &&
              f.clipboard->last_text == L"alpha beta" &&
              f.fake->copy_calls() == 0);

    // Leaving the alternate screen clears selection.
    PushAltFrame(&f, 7, false, columns, rows);
    Check("rc064.leave_alt_clears", !window->has_selection_for_testing());
    PushAltFrame(&f, 8, true, columns, rows);
    PublishValid(f.fake, f.fake->last_tmux_request_id());
    PumpMessages(hwnd, 30);
    Check("rc064.reenter_ready",
          window->tmux_shell_assist_allowed_for_testing());

    // Gate closed but mode enabled: double click selects a word and triple
    // click selects the line on the current alt snapshot.
    auto off_frame = make_alt_frame(9, 10100, 0, 0, 10);
    put_text(*off_frame, 0, 0, L"alpha beta");
    f.fake->PushFrame(std::move(off_frame));
    PumpMessages(hwnd, 30);
    window->PollTmuxProbeForTesting();
    f.fake->PublishTmuxResult(MakeTmuxResult(
        f.fake->last_tmux_request_id(), "vim"));
    PumpMessages(hwnd, 30);
    Check("rc064.vim_gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());
    {
        const auto first_click = [&]() {
            SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON,
                         MAKELPARAM(cell_x(7), cell_y(0)));
            SendMessageW(hwnd, WM_LBUTTONUP, 0,
                         MAKELPARAM(cell_x(7), cell_y(0)));
        };
        first_click();
        SendMessageW(hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON,
                     MAKELPARAM(cell_x(7), cell_y(0)));
        SendMessageW(hwnd, WM_LBUTTONUP, 0,
                     MAKELPARAM(cell_x(7), cell_y(0)));
        PumpMessages(hwnd, 0);
        Check("rc064.dblclk.word_selection",
              window->has_selection_for_testing());
        const unsigned before = f.clipboard->write_calls;
        copy_command();
        Check("rc064.dblclk.copy_word",
              f.clipboard->write_calls == before + 1 &&
                  f.clipboard->last_text == L"beta" &&
                  f.fake->copy_calls() == 0);
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON,
                     MAKELPARAM(cell_x(7), cell_y(0)));
        SendMessageW(hwnd, WM_LBUTTONUP, 0,
                     MAKELPARAM(cell_x(7), cell_y(0)));
        PumpMessages(hwnd, 0);
        Check("rc064.triple.line_selection",
              window->has_selection_for_testing());
        const unsigned before_line = f.clipboard->write_calls;
        copy_command();
        Check("rc064.triple.copy_line",
              f.clipboard->write_calls == before_line + 1 &&
                  f.clipboard->last_text == L"alpha beta" &&
                  f.fake->copy_calls() == 0);
    }

    // TUI exit hint: non-shell -> allowed shell while line is unknown shows the
    // persistent status hint; Ctrl+C clears it (and line_unknown).
    const sutty::SessionTab* pane = window->session_pane_for_testing(101);
    Check("rc064.tui.pane", pane != nullptr);
    if (pane == nullptr) {
        return;
    }
    Check("rc064.tui.unknown_before",
          pane->command_history.line_unknown());
    window->PollTmuxProbeForTesting();
    PublishValid(f.fake, f.fake->last_tmux_request_id(), "bash");
    PumpMessages(hwnd, 30);
    Check("rc064.tui.ready",
          window->tmux_shell_assist_allowed_for_testing());
    CheckContains("rc064.tui.hint_shown", window->status_text_for_testing(),
                  L"tmux 已回到 shell：按 Enter 或 Ctrl+C 重置命令辅助");
    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    Check("rc064.tui.hint_cleared",
          window->status_text_for_testing().find(
              L"tmux 已回到 shell") == std::wstring::npos);
    Check("rc064.tui.line_reset",
          !pane->command_history.line_unknown());

    // Returning from vim again shows the hint; disabling tmux compat mode
    // clears it.
    window->PollTmuxProbeForTesting();
    f.fake->PublishTmuxResult(MakeTmuxResult(
        f.fake->last_tmux_request_id(), "vim"));
    PumpMessages(hwnd, 30);
    window->PollTmuxProbeForTesting();
    PublishValid(f.fake, f.fake->last_tmux_request_id(), "bash");
    PumpMessages(hwnd, 30);
    CheckContains("rc064.tui.hint_again", window->status_text_for_testing(),
                  L"tmux 已回到 shell：按 Enter 或 Ctrl+C 重置命令辅助");
    SendTmuxCommand(window);
    PumpMessages(hwnd, 20);
    Check("rc064.tui.disabled",
          !window->tmux_compat_enabled_for_pane_for_testing(101));
    Check("rc064.tui.hint_cleared_on_disable",
          window->status_text_for_testing().find(
              L"tmux 已回到 shell") == std::wstring::npos);
}

void TestRc065AlternateScreenWheel() {
    Fixture f;
    Check("rc065.init", InitFixture(&f, 1));
    if (f.window == nullptr || f.fake == nullptr) {
        return;
    }
    AppWindow* window = f.window.get();
    HWND hwnd = f.hwnd();
    window->SetTmuxProbeClockForTesting(10000);
    const unsigned rows = window->grid_rows();
    const unsigned columns = window->grid_columns();

    const auto make_wheel_frame = [&](std::uint64_t generation, bool alt,
                                      std::uint8_t mouse_mode,
                                      bool alternate_scroll, int scroll_max) {
        auto frame = std::make_shared<FrameSnapshot>();
        frame->generation = generation;
        frame->screen.rows = rows;
        frame->screen.cols = columns;
        frame->screen.alt_screen = alt;
        frame->screen.mouse_mode = mouse_mode;
        frame->screen.alternate_scroll = alternate_scroll;
        frame->screen.cursor.visible = true;
        frame->scroll_max_offset = scroll_max;
        frame->screen.lines.resize(rows);
        for (unsigned row = 0; row < rows; ++row) {
            auto& line = frame->screen.lines[row];
            line.line_id = row + 1;
            line.cells.resize(columns);
            for (auto& cell : line.cells) {
                cell.cluster = L" ";
                cell.width_cells = 1;
            }
        }
        frame->damage.full = true;
        return frame;
    };
    const auto send_wheel = [&](int delta, WPARAM keys = 0) {
        RECT client{};
        POINT point{0, 0};
        if (GetClientRect(hwnd, &client) != FALSE) {
            point.x = (client.left + client.right) / 2;
            point.y = (client.top + client.bottom) / 2;
            ClientToScreen(hwnd, &point);
        }
        SendMessageW(hwnd, WM_MOUSEWHEEL,
                     MAKEWPARAM(keys, static_cast<WORD>(delta)),
                     MAKELPARAM(point.x, point.y));
        PumpMessages(hwnd, 0);
    };
    const auto push_frame = [&](FrameSnapshotPtr frame) {
        f.fake->PushFrame(std::move(frame));
        PumpMessages(hwnd, 30);
    };
    const auto keys_are = [&](sutty::terminal::Key key, std::size_t count) {
        const auto events = f.fake->key_events();
        if (events.size() != count) {
            return false;
        }
        for (const auto& event : events) {
            if (event.key != key || event.shift || event.control || event.alt) {
                return false;
            }
        }
        return true;
    };
    const auto toggle_command = [&]() {
        SendMessageW(hwnd, WM_COMMAND,
                     MAKEWPARAM(
                         static_cast<WORD>(
                             sutty::CommandId::kViewAlternateScrollWheel),
                         0),
                     0);
        PumpMessages(hwnd, 0);
    };

    HMENU view_menu =
        GetMenu(hwnd) != nullptr ? GetSubMenu(GetMenu(hwnd), 2) : nullptr;
    Check("rc065.menu.view", view_menu != nullptr);
    const DWORD initial_state =
        view_menu != nullptr
            ? GetMenuState(view_menu,
                           static_cast<UINT>(
                               sutty::CommandId::kViewAlternateScrollWheel),
                           MF_BYCOMMAND)
            : 0;
    Check("rc065.menu.default_on",
          window->alternate_scroll_wheel_enabled_for_testing() &&
              (initial_state & MF_CHECKED) != 0 &&
              (initial_state & MF_GRAYED) == 0);

    // Menu on (default), DECSET 1007 off, mouse off: wheel becomes 3/6 plain
    // Up/Down keys, half-notch deltas accumulate.
    push_frame(make_wheel_frame(2, true, 0, false, 0));
    const std::size_t scroll_before_alt = f.fake->scroll_calls();
    f.fake->ClearKeyEvents();
    send_wheel(WHEEL_DELTA);
    Check("rc065.up3", keys_are(sutty::terminal::Key::kUp, 3));
    f.fake->ClearKeyEvents();
    send_wheel(-WHEEL_DELTA);
    Check("rc065.down3", keys_are(sutty::terminal::Key::kDown, 3));
    f.fake->ClearKeyEvents();
    send_wheel(WHEEL_DELTA / 2);
    Check("rc065.half_no_keys", f.fake->key_events().empty());
    send_wheel(WHEEL_DELTA / 2);
    Check("rc065.half_accumulates",
          keys_are(sutty::terminal::Key::kUp, 3));
    f.fake->ClearKeyEvents();
    send_wheel(WHEEL_DELTA * 2);
    Check("rc065.two_notches", keys_are(sutty::terminal::Key::kUp, 6));
    // Real WM_MOUSEWHEEL carries a signed 16-bit delta; 32760 is the largest
    // multiple of WHEEL_DELTA and yields 273 notches * 3 = 819 keys.
    f.fake->ClearKeyEvents();
    send_wheel(32760);
    Check("rc065.large_delta",
          keys_are(sutty::terminal::Key::kUp, 819));

    // Queue failure stops this send; the next wheel works again.
    f.fake->ClearKeyEvents();
    f.fake->FailNextKey();
    send_wheel(WHEEL_DELTA);
    Check("rc065.failure_no_keys", f.fake->key_events().empty());
    send_wheel(WHEEL_DELTA);
    Check("rc065.failure_recovers",
          keys_are(sutty::terminal::Key::kUp, 3));
    Check("rc065.alt_no_local_scroll",
          f.fake->scroll_calls() == scroll_before_alt);

    // Turn the runtime menu switch off: no wheel keys when DECSET 1007 is off.
    toggle_command();
    Check("rc065.menu.off",
          !window->alternate_scroll_wheel_enabled_for_testing());
    if (view_menu != nullptr) {
        const DWORD off_state = GetMenuState(
            view_menu,
            static_cast<UINT>(sutty::CommandId::kViewAlternateScrollWheel),
            MF_BYCOMMAND);
        Check("rc065.menu.off_unchecked", (off_state & MF_CHECKED) == 0);
    }
    push_frame(make_wheel_frame(3, true, 0, false, 0));
    f.fake->ClearKeyEvents();
    send_wheel(WHEEL_DELTA);
    Check("rc065.menu_off_no_1007_no_keys", f.fake->key_events().empty());
    Check("rc065.menu_off_no_local_scroll",
          f.fake->scroll_calls() == scroll_before_alt);

    // DECSET 1007 alone enables translation while the menu is off.
    push_frame(make_wheel_frame(4, true, 0, true, 0));
    f.fake->ClearKeyEvents();
    send_wheel(WHEEL_DELTA);
    Check("rc065.1007_enables", keys_are(sutty::terminal::Key::kUp, 3));
    Check("rc065.1007_pane_flag",
          window->session_pane_for_testing(101)->alternate_scroll);
    // Leaving the alternate screen drops the cached mode on the pane.
    push_frame(make_wheel_frame(5, false, 0, true, 0));
    Check("rc065.leave_alt_clears_1007",
          !window->session_pane_for_testing(101)->alternate_scroll);

    // Menu back on; mouse_mode != 0 keeps remote wheel reporting priority.
    toggle_command();
    Check("rc065.menu.on_again",
          window->alternate_scroll_wheel_enabled_for_testing());
    push_frame(make_wheel_frame(6, true, 1, true, 0));
    f.fake->ClearKeyEvents();
    f.fake->ClearMouseEvents();
    send_wheel(WHEEL_DELTA);
    Check("rc065.mouse_mode_remote_no_keys",
          f.fake->key_events().empty() &&
              !f.fake->mouse_events().empty());

    // Shift/Alt suppress translation but still consume the wheel.
    push_frame(make_wheel_frame(7, true, 0, false, 0));
    f.fake->ClearKeyEvents();
    f.fake->ClearMouseEvents();
    window->SetSessionModifiersForTesting(true, false);
    send_wheel(WHEEL_DELTA, MK_SHIFT);
    window->ClearSessionModifiersForTesting();
    Check("rc065.shift_no_keys",
          f.fake->key_events().empty() && f.fake->mouse_events().empty());
    window->SetSessionModifiersForTesting(false, false, true);
    send_wheel(WHEEL_DELTA, MK_ALT);
    window->ClearSessionModifiersForTesting();
    Check("rc065.alt_no_keys",
          f.fake->key_events().empty() && f.fake->mouse_events().empty());

    // Ctrl+wheel always changes font size, never sends session keys.
    const float base_font = window->font_size_points_for_testing();
    f.fake->ClearKeyEvents();
    window->SetSessionModifiersForTesting(false, true);
    send_wheel(WHEEL_DELTA, MK_CONTROL);
    window->ClearSessionModifiersForTesting();
    Check("rc065.ctrl_wheel_font",
          window->font_size_points_for_testing() ==
                  base_font + sutty::render::kFontSizeStepPoints &&
              f.fake->key_events().empty());
    window->set_font_size_for_testing(base_font);
    Check("rc065.alt_no_local_scroll_after_mods",
          f.fake->scroll_calls() == scroll_before_alt);

    // Primary screen keeps local scrollback scrolling, no arrow keys.
    push_frame(make_wheel_frame(8, false, 0, false, 40));
    f.fake->ClearKeyEvents();
    const std::size_t scroll_before_primary = f.fake->scroll_calls();
    send_wheel(WHEEL_DELTA);
    Check("rc065.primary_local_scroll",
          f.fake->scroll_calls() == scroll_before_primary + 1 &&
              f.fake->key_events().empty() &&
              window->scroll_target_offset_for_testing() == 3);

    // tmux compat shell gate suppresses translation; TUI (vim) gate-closed
    // allows translation again.
    push_frame(make_wheel_frame(9, true, 0, false, 0));
    ToggleAndReachReady(&f, nullptr, hwnd);
    Check("rc065.tmux_ready",
          window->tmux_shell_assist_allowed_for_testing());
    f.fake->ClearKeyEvents();
    const std::size_t scroll_before_tmux = f.fake->scroll_calls();
    send_wheel(WHEEL_DELTA);
    Check("rc065.tmux_shell_suppressed",
          f.fake->key_events().empty() &&
              f.fake->scroll_calls() == scroll_before_tmux);
    window->PollTmuxProbeForTesting();
    f.fake->PublishTmuxResult(MakeTmuxResult(
        f.fake->last_tmux_request_id(), "vim"));
    PumpMessages(hwnd, 30);
    Check("rc065.tmux_vim_gate_closed",
          !window->tmux_shell_assist_allowed_for_testing());
    f.fake->ClearKeyEvents();
    send_wheel(WHEEL_DELTA);
    Check("rc065.tmux_vim_allows_arrows",
          keys_are(sutty::terminal::Key::kUp, 3));
}

}  // namespace

int main() {
    TestPrimaryProbeLifecycleAndReconnect();
    TestSplitFocusAndTabCleanup();
    TestTmuxCompatToggleLineState();
    TestTmuxHistoryPopupAndRecall();
    TestTmuxEffectiveCwdPathCandidatesAndExpiry();
    TestTmuxStateTransitionsInvalidateLineAndPopup();
    TestTmuxSubmitProbeTimer();
    TestTmuxMouseCursorPositioning();
    TestTmuxAutoDetectHint();
    TestRc064AltSelectionCopyCtrlAndTuiHint();
    TestRc065AlternateScreenWheel();
    if (g_failures != 0) {
        std::printf("app_window_tmux_compat exit=1 failures=%d\n", g_failures);
        return 1;
    }
    std::printf("app_window_tmux_compat contract exit=0\n");
    return 0;
}