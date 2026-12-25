// P4-07 P4-2: split-pane connect flow invalidation, focus-following title and
// status text, and focused-pane reconnect/disconnect/search operations.

#include "app_window.h"
#include "commands.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using sutty::session::FrameSnapshotPtr;
using sutty::session::RevealResult;
using sutty::session::SearchResult;
using sutty::session::SearchResultPtr;
using sutty::session::SessionError;
using sutty::session::SessionErrorCode;
using sutty::session::SessionNotification;
using sutty::session::SessionObserver;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;

struct SearchCall {
    std::wstring query;
    std::size_t match_offset = 0;
    std::uint64_t request_id = 0;
};

struct RevealCall {
    std::uint64_t line_id = 0;
    unsigned margin_rows = 0;
    std::uint64_t request_id = 0;
};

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

    bool RequestReconnect(SessionError* error = nullptr) noexcept override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        ++reconnect_requests_;
        return true;
    }

    void SetPresentationActive(bool active) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        presentation_calls_.push_back(active);
    }

    std::vector<bool> presentation_calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return presentation_calls_;
    }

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

    std::size_t resize_request_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return resize_requests_.size();
    }

    bool PostScroll(int, SessionError*) override { return false; }

    bool CopyText(const sutty::terminal::TextRange&, std::string*,
                  SessionError*) override {
        return false;
    }

    bool PostSearch(std::wstring_view query, std::uint64_t* request_id,
                    SessionError* error) override {
        return PostSearch(query, 0, request_id, error);
    }

    bool PostSearch(std::wstring_view query, std::size_t match_offset,
                    std::uint64_t* request_id, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        if (request_id != nullptr) {
            *request_id = 0;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kRunning) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kStopped;
            }
            return false;
        }
        const std::uint64_t id = next_search_id_++;
        search_calls_.push_back(SearchCall{
            std::wstring(query.begin(), query.end()), match_offset, id});
        if (request_id != nullptr) {
            *request_id = id;
        }
        return true;
    }

    SearchResultPtr TakeSearchResult() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        SearchResultPtr result = std::move(search_result_);
        search_result_.reset();
        return result;
    }

    bool TakeSearchFailure(std::uint64_t*) noexcept override { return false; }

    bool PostRevealLine(std::uint64_t line_id, unsigned margin_rows,
                        SessionError* error,
                        std::uint64_t* request_id) override {
        if (error != nullptr) {
            error->Clear();
        }
        if (request_id != nullptr) {
            *request_id = 0;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kRunning || line_id == 0) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kStopped;
            }
            return false;
        }
        const std::uint64_t id = next_reveal_id_++;
        reveal_calls_.push_back(RevealCall{line_id, margin_rows, id});
        if (request_id != nullptr) {
            *request_id = id;
        }
        return true;
    }

    bool TakeRevealResult(RevealResult*) noexcept override { return false; }

    FrameSnapshotPtr TakeLatestFrame() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++take_latest_calls_;
        if (frames_.empty()) {
            return nullptr;
        }
        FrameSnapshotPtr latest = std::move(frames_.back());
        frames_.clear();
        return latest;
    }

    // CR25-I1: queue a frame exactly like the worker mailbox (newest wins on
    // TakeLatestFrame, older entries are dropped).
    void PushFrame(FrameSnapshotPtr frame) {
        std::lock_guard<std::mutex> lock(mutex_);
        frames_.push_back(std::move(frame));
    }

    std::size_t queued_frame_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return frames_.size();
    }

    std::size_t take_latest_call_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return take_latest_calls_;
    }

    SessionStatus status() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        SessionStatus status;
        status.state = state_;
        return status;
    }

    void SetDuplicateConfig(std::wstring host, std::uint16_t port,
                            std::wstring user, std::wstring password,
                            bool include_credentials) {
        std::lock_guard<std::mutex> lock(mutex_);
        duplicate_host_ = std::move(host);
        duplicate_port_ = port;
        duplicate_user_ = std::move(user);
        duplicate_password_ = std::move(password);
        duplicate_include_credentials_ = include_credentials;
        has_duplicate_config_ = true;
    }

    bool CopyConnectionConfig(
        sutty::ssh::SshSessionConfig* out) const noexcept override {
        if (out == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_duplicate_config_) {
            return false;
        }
        try {
            *out = sutty::ssh::SshSessionConfig{};
            out->endpoint.host = duplicate_host_;
            out->endpoint.port = duplicate_port_;
            out->endpoint.user = duplicate_user_;
            out->auth.method = sutty::ssh::SshAuthMethod::kPassword;
            if (duplicate_include_credentials_) {
                out->auth.password = duplicate_password_;
            }
            return true;
        } catch (...) {
            out->ClearSecrets();
            *out = sutty::ssh::SshSessionConfig{};
            return false;
        }
    }

    void SetState(SessionState state) {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = state;
    }

    void SetHostKeyVerifier(sutty::ssh::SshHostKeyVerifier verifier) {
        std::lock_guard<std::mutex> lock(mutex_);
        host_key_verifier_ = std::move(verifier);
    }

    sutty::ssh::SshHostKeyVerifier host_key_verifier() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return host_key_verifier_;
    }

    void CompleteStop() {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = SessionState::kClosed;
    }

    void NotifyStateChanged() {
        Notify(SessionNotification::kStateChanged);
    }

    void PublishSearch(std::uint64_t request_id,
                       std::vector<std::uint64_t> line_ids) {
        auto result = std::make_shared<SearchResult>();
        result->request_id = request_id;
        result->match_offset = 0;
        result->search.total_matches = line_ids.size();
        result->search.truncated = false;
        result->search.matches.reserve(line_ids.size());
        for (const std::uint64_t line_id : line_ids) {
            sutty::terminal::TextMatch match;
            match.line_id = line_id;
            match.start_column = 0;
            match.end_column = 1;
            result->search.matches.push_back(match);
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            search_result_ = std::move(result);
        }
        Notify(SessionNotification::kSearchReady);
    }

    bool stop_requested() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stop_requested_;
    }

    unsigned reconnect_requests() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return reconnect_requests_;
    }

    std::size_t search_call_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return search_calls_.size();
    }

    SearchCall search_call(std::size_t index) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return search_calls_.at(index);
    }

    std::size_t reveal_call_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return reveal_calls_.size();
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
    unsigned reconnect_requests_ = 0;
    SessionState state_ = SessionState::kIdle;
    std::vector<FrameSnapshotPtr> frames_;
    std::size_t take_latest_calls_ = 0;
    std::vector<bool> presentation_calls_;
    std::vector<std::pair<unsigned, unsigned>> resize_requests_;
    std::vector<SearchCall> search_calls_;
    std::vector<RevealCall> reveal_calls_;
    SearchResultPtr search_result_;
    std::uint64_t next_search_id_ = 1;
    std::uint64_t next_reveal_id_ = 1;
    sutty::ssh::SshHostKeyVerifier host_key_verifier_;
    bool has_duplicate_config_ = false;
    bool duplicate_include_credentials_ = false;
    std::wstring duplicate_host_;
    std::uint16_t duplicate_port_ = 0;
    std::wstring duplicate_user_;
    std::wstring duplicate_password_;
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

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
}

bool MenuCommandEnabled(sutty::AppWindow* window, sutty::CommandId command) {
    HMENU root = window->menu();
    if (root == nullptr) {
        return false;
    }
    const int count = GetMenuItemCount(root);
    for (int index = 0; index < count; ++index) {
        HMENU submenu = GetSubMenu(root, index);
        if (submenu == nullptr) {
            continue;
        }
        if (GetMenuState(submenu, static_cast<UINT>(command),
                         MF_BYCOMMAND) == static_cast<UINT>(-1)) {
            continue;
        }
        SendMessageW(window->hwnd(), WM_INITMENUPOPUP,
                     reinterpret_cast<WPARAM>(submenu), 0);
        const UINT state = GetMenuState(submenu, static_cast<UINT>(command),
                                        MF_BYCOMMAND);
        return state != static_cast<UINT>(-1) &&
               (state & (MF_GRAYED | MF_DISABLED)) == 0;
    }
    return false;
}

bool ClickPane(sutty::AppWindow* window, std::uint32_t tab_id,
               std::uint32_t pane_id) {
    const RECT rect = window->pane_rect_for_testing(tab_id, pane_id);
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return false;
    }
    const int x = (rect.left + rect.right) / 2;
    const int y = (rect.top + rect.bottom) / 2;
    SendMessageW(window->hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(x, y));
    SendMessageW(window->hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(x, y));
    PumpMessages(window->hwnd());
    return true;
}

enum class DialogMode {
    kCancel,
    kAccept,
    kSwitchTab,
    kFocusChange,
};

DialogMode g_dialog_mode = DialogMode::kCancel;
sutty::AppWindow* g_dialog_window = nullptr;
std::uint32_t g_dialog_other_tab = 0;
std::uint32_t g_dialog_target_tab = 0;
std::uint32_t g_dialog_injected_pane = 0;
unsigned g_dialog_calls = 0;
unsigned g_worker_factory_calls = 0;
unsigned g_host_key_prompts = 0;
std::wstring g_host_key_prompt_host;
std::uint16_t g_host_key_prompt_port = 0;
bool g_modal_commands_ignored = false;
unsigned g_prefill_dialog_calls = 0;
std::wstring g_prefill_host;
std::wstring g_prefill_user;
std::uint16_t g_prefill_port = 0;
bool g_prefill_secret_empty = false;
std::size_t g_prefill_chain_size = 0;
std::wstring g_last_worker_host;
std::wstring g_last_worker_user;
std::uint16_t g_last_worker_port = 0;

bool HostKeyPromptFactory(HWND, const sutty::ssh::HostKeyInfo& info) {
    ++g_host_key_prompts;
    g_host_key_prompt_host = info.host;
    g_host_key_prompt_port = info.port;
    return true;
}

sutty::ConnectionDialogResult PaneDialogFactory(
    HWND, sutty::ConnectionDraft* draft) {
    ++g_dialog_calls;
    if (g_dialog_mode == DialogMode::kCancel) {
        if (draft != nullptr) {
            draft->ClearSecrets();
        }
        return sutty::ConnectionDialogResult{
            sutty::ConnectionDialogOutcome::kCanceled, {}};
    }
    if (draft != nullptr) {
        draft->host = L"pane.example";
        draft->port = 2202;
        draft->user = L"pane";
        draft->auth_method = sutty::ssh::SshAuthMethod::kPassword;
        draft->password = L"pane-secret";
    }
    if (g_dialog_mode == DialogMode::kSwitchTab &&
        g_dialog_window != nullptr) {
        g_dialog_window->ActivateSessionTabForTesting(g_dialog_other_tab);
    } else if (g_dialog_mode == DialogMode::kFocusChange &&
               g_dialog_window != nullptr) {
        const std::size_t before_count =
            g_dialog_window->pane_count_for_tab_for_testing(
                g_dialog_target_tab);
        const std::uint32_t before_focus =
            g_dialog_window->active_focused_pane_id_for_testing();
        SendMessageW(g_dialog_window->hwnd(), WM_COMMAND,
                     static_cast<WPARAM>(sutty::CommandId::kSessionClosePane),
                     0);
        SendMessageW(g_dialog_window->hwnd(), WM_COMMAND,
                     static_cast<WPARAM>(sutty::CommandId::kSessionSplitRight),
                     0);
        g_modal_commands_ignored =
            before_count ==
                g_dialog_window->pane_count_for_tab_for_testing(
                    g_dialog_target_tab) &&
            before_focus ==
                g_dialog_window->active_focused_pane_id_for_testing();
        g_dialog_window->SplitPaneForTesting(
            g_dialog_target_tab, g_dialog_injected_pane,
            sutty::SplitDirection::kRight, true);
    }
    return sutty::ConnectionDialogResult{
        sutty::ConnectionDialogOutcome::kAccepted, {}};
}

std::unique_ptr<SessionWorker> CreateFakeWorker(
    sutty::ssh::SshSessionConfig config, sutty::session::SessionObserver* obs) {
    auto verifier = config.endpoint.host_key_verifier;
    g_last_worker_host = config.endpoint.host;
    g_last_worker_user = config.endpoint.user;
    g_last_worker_port = config.endpoint.port;
    const std::wstring worker_password = config.auth.password;
    config.ClearSecrets();
    ++g_worker_factory_calls;
    auto worker = std::unique_ptr<FakePaneWorker>(new FakePaneWorker(obs));
    worker->SetDuplicateConfig(g_last_worker_host, g_last_worker_port,
                               g_last_worker_user, worker_password,
                               !worker_password.empty());
    worker->SetHostKeyVerifier(std::move(verifier));
    return std::unique_ptr<SessionWorker>(std::move(worker));
}

sutty::ConnectionDialogResult PrefillDialogFactory(
    HWND, sutty::ConnectionDraft* draft) {
    ++g_prefill_dialog_calls;
    if (draft != nullptr) {
        g_prefill_host = draft->host;
        g_prefill_user = draft->user;
        g_prefill_port = draft->port;
        g_prefill_secret_empty = draft->password.empty();
        g_prefill_chain_size = draft->chain.size();
        draft->password = L"entered-secret";
    }
    return sutty::ConnectionDialogResult{
        sutty::ConnectionDialogOutcome::kAccepted, {}};
}

FakePaneWorker* WorkerForPane(sutty::AppWindow* window,
                              std::uint32_t pane_id) {
    const sutty::SessionTab* pane = window->session_pane_for_testing(pane_id);
    if (pane == nullptr || pane->worker == nullptr) {
        return nullptr;
    }
    return dynamic_cast<FakePaneWorker*>(pane->worker.get());
}

bool TestPaneConnectAndFocusOperations() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!CreateTestWindow(&window)) {
        puts("FAIL window create");
        return false;
    }
    constexpr std::uint32_t kTab = 101;
    window.PrepareSessionTabForTesting(kTab);
    auto primary_owner = std::make_unique<FakePaneWorker>(
        window.session_observer_for_testing());
    FakePaneWorker* primary = primary_owner.get();
    if (!primary->Start(nullptr)) {
        puts("FAIL primary start");
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(primary_owner));
    window.set_pane_identity_for_testing(kTab, L"", L"main",
                                         L"main.example", 2201);
    PumpMessages(window.hwnd());

    if (!Contains(window.status_text_for_testing(),
                  L"main@main.example:2201") ||
        window.tab_title_for_testing(kTab) != L"main.example") {
        puts("FAIL primary focus title/status baseline");
        return false;
    }

    g_dialog_window = &window;
    g_dialog_calls = 0;
    g_worker_factory_calls = 0;
    window.SetConnectionDialogFactoryForTesting(&PaneDialogFactory);
    window.SetSessionWorkerFactoryForTesting(&CreateFakeWorker);

    // Cancel leaves panes, focus and worker count untouched.
    g_dialog_mode = DialogMode::kCancel;
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitRight), 0);
    PumpMessages(window.hwnd());
    if (g_dialog_calls != 1 ||
        window.pane_count_for_tab_for_testing(kTab) != 1 ||
        window.active_focused_pane_id_for_testing() != kTab ||
        g_worker_factory_calls != 0) {
        puts("FAIL split dialog cancel changed state");
        return false;
    }

    // Accepted split inserts the pane, adopts its worker and focuses it.
    g_dialog_mode = DialogMode::kAccept;
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitRight), 0);
    PumpMessages(window.hwnd());
    const std::uint32_t extra_id = window.active_focused_pane_id_for_testing();
    if (g_dialog_calls != 2 || g_worker_factory_calls != 1 ||
        window.pane_count_for_tab_for_testing(kTab) != 2 ||
        extra_id == 0 || extra_id == kTab) {
        puts("FAIL split dialog accepted flow");
        return false;
    }
    const sutty::SessionTab* extra_view =
        window.session_pane_for_testing(extra_id);
    FakePaneWorker* extra = WorkerForPane(&window, extra_id);
    if (extra_view == nullptr || extra == nullptr ||
        extra_view->connection_host != L"pane.example" ||
        extra_view->connection_user != L"pane" ||
        extra_view->connection_port != 2202) {
        puts("FAIL split pane connection identity");
        return false;
    }

    // Second cancel with an extra pane focused must not change focus.
    g_dialog_mode = DialogMode::kCancel;
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitDown), 0);
    PumpMessages(window.hwnd());
    if (g_dialog_calls != 3 ||
        window.pane_count_for_tab_for_testing(kTab) != 2 ||
        window.active_focused_pane_id_for_testing() != extra_id) {
        puts("FAIL split dialog cancel with extra focus");
        return false;
    }

    // Status bar and tab title follow the focused pane.
    if (!Contains(window.status_text_for_testing(),
                  L"pane@pane.example:2202") ||
        window.tab_title_for_testing(kTab) != L"pane.example") {
        puts("FAIL extra focus status/title");
        return false;
    }
    window.set_pane_identity_for_testing(extra_id, L"extra-title", L"pane",
                                         L"pane.example", 2202);
    if (window.tab_title_for_testing(kTab) != L"extra-title") {
        puts("FAIL explicit title priority");
        return false;
    }
    if (!ClickPane(&window, kTab, kTab) ||
        window.active_focused_pane_id_for_testing() != kTab ||
        !Contains(window.status_text_for_testing(),
                  L"main@main.example:2201") ||
        window.tab_title_for_testing(kTab) != L"main.example") {
        puts("FAIL primary focus follows status/title");
        return false;
    }
    window.set_pane_identity_for_testing(kTab, L"main-title", L"main",
                                         L"main.example", 2201);
    if (window.tab_title_for_testing(kTab) != L"main-title") {
        puts("FAIL primary explicit title");
        return false;
    }
    window.set_pane_identity_for_testing(extra_id, L"", L"", L"", 0);
    if (!ClickPane(&window, kTab, extra_id) ||
        window.tab_title_for_testing(kTab) != L"Session 101") {
        puts("FAIL title Session id fallback");
        return false;
    }
    window.set_pane_identity_for_testing(extra_id, L"", L"pane",
                                         L"pane.example", 2202);
    if (window.tab_title_for_testing(kTab) != L"pane.example") {
        puts("FAIL title host fallback restore");
        return false;
    }

    // Search follows the focused extra pane: alt screen rejects, command opens
    // against that pane's worker, results arrive through the extra-pane route,
    // and a focus change closes search and clears highlights.
    window.set_pane_scroll_for_testing(extra_id, 0, 0, true);
    if (MenuCommandEnabled(&window, sutty::CommandId::kEditFind)) {
        puts("FAIL alt screen extra pane search menu enabled");
        return false;
    }
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kEditFind), 0);
    PumpMessages(window.hwnd());
    if (window.search_visible_for_testing()) {
        puts("FAIL alt screen extra pane opened search");
        return false;
    }
    window.set_pane_scroll_for_testing(extra_id, 0, 0, false);
    if (!MenuCommandEnabled(&window, sutty::CommandId::kEditFind)) {
        puts("FAIL primary screen extra pane search menu disabled");
        return false;
    }
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kEditFind), 0);
    PumpMessages(window.hwnd());
    if (!window.search_visible_for_testing() ||
        window.search_pane_id_for_testing() != extra_id) {
        puts("FAIL extra pane search target");
        return false;
    }
    SendMessageW(window.hwnd(), WM_CHAR, 'a', 0);
    PumpMessages(window.hwnd(), 220);
    if (extra->search_call_count() != 1 || primary->search_call_count() != 0 ||
        !window.search_pending_for_testing()) {
        puts("FAIL extra pane PostSearch routing");
        return false;
    }
    const SearchCall extra_call = extra->search_call(0);
    if (extra_call.query != L"a" || extra_call.request_id == 0) {
        puts("FAIL extra pane search query");
        return false;
    }
    extra->PublishSearch(extra_call.request_id, {1});
    PumpMessages(window.hwnd());
    if (window.search_match_count_for_testing() != 1 ||
        window.search_pending_for_testing() || extra->reveal_call_count() == 0 ||
        primary->reveal_call_count() != 0) {
        puts("FAIL extra pane search result/reveal routing");
        return false;
    }
    const auto extra_grid =
        window.pane_grid_for_testing(kTab, extra_id);
    if (!extra_grid.valid) {
        puts("FAIL extra pane grid unavailable after search");
        return false;
    }
    sutty::terminal::ScreenSnapshot extra_frame;
    extra_frame.rows = extra_grid.rows;
    extra_frame.cols = extra_grid.columns;
    extra_frame.lines.resize(extra_frame.rows);
    for (unsigned row = 0; row < extra_frame.rows; ++row) {
        extra_frame.lines[row].cells.resize(extra_frame.cols);
        extra_frame.lines[row].line_id = row + 1;
    }
    sutty::terminal::TerminalError extra_frame_error;
    const bool extra_frame_applied =
        window.SetScreenSnapshotForPaneForTesting(extra_id, extra_frame,
                                                   &extra_frame_error);
    if (!extra_frame_applied || window.search_span_count_for_testing() != 1) {
        std::printf("FAIL extra pane initial search span applied=%d spans=%zu ids=%zu err=%d\n",
                    extra_frame_applied ? 1 : 0,
                    window.search_span_count_for_testing(),
                    window.pane_visible_line_ids_for_testing(extra_id).size(),
                    static_cast<int>(extra_frame_error.code));
        return false;
    }
    for (unsigned row = 0; row < extra_frame.rows; ++row) {
        extra_frame.lines[row].line_id = row + 100;
    }
    if (!window.SetScreenSnapshotForPaneForTesting(extra_id, extra_frame) ||
        window.search_span_count_for_testing() != 0) {
        puts("FAIL extra pane frame retained stale search span");
        return false;
    }
    for (unsigned row = 0; row < extra_frame.rows; ++row) {
        extra_frame.lines[row].line_id = row + 1;
    }
    if (!window.SetScreenSnapshotForPaneForTesting(extra_id, extra_frame) ||
        window.search_span_count_for_testing() != 1) {
        puts("FAIL extra pane frame did not refresh search span");
        return false;
    }
    if (!ClickPane(&window, kTab, kTab) ||
        window.active_focused_pane_id_for_testing() != kTab ||
        window.search_visible_for_testing() ||
        !window.search_query_for_testing().empty() ||
        window.search_match_count_for_testing() != 0 ||
        window.search_span_count_for_testing() != 0 ||
        window.search_pane_id_for_testing() != 0 ||
        window.search_reveal_request_id_for_testing() != 0) {
        puts("FAIL focus change search cleanup");
        return false;
    }

    // Opening search on the primary pane now targets the primary worker.
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kEditFind), 0);
    PumpMessages(window.hwnd());
    SendMessageW(window.hwnd(), WM_CHAR, 'b', 0);
    PumpMessages(window.hwnd(), 220);
    if (!window.search_visible_for_testing() ||
        window.search_pane_id_for_testing() != kTab ||
        primary->search_call_count() != 1 ||
        extra->search_call_count() != 1) {
        puts("FAIL primary pane search retarget");
        return false;
    }
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_ESCAPE, 0);
    PumpMessages(window.hwnd());
    if (window.search_visible_for_testing()) {
        puts("FAIL primary search escape");
        return false;
    }

    // A background extra-pane host-key prompt must reach the UI, use that
    // pane's connection info, and not replace the focused primary pane.
    window.SetHostKeyPromptFactoryForTesting(&HostKeyPromptFactory);
    g_host_key_prompts = 0;
    g_host_key_prompt_host.clear();
    g_host_key_prompt_port = 0;
    auto verifier = extra->host_key_verifier();
    if (!verifier) {
        puts("FAIL extra pane host-key verifier missing");
        return false;
    }
    sutty::ssh::HostKeyInfo host_key;
    host_key.host = L"pane.example";
    host_key.port = 2202;
    host_key.key_type = "ssh-ed25519";
    host_key.key_blob = "pane-host-key-blob";
    sutty::ssh::SshHostKeyVerdict verdict =
        sutty::ssh::SshHostKeyVerdict::kReject;
    std::thread prompt_thread([&]() { verdict = verifier(host_key); });
    for (int i = 0; i < 100 && g_host_key_prompts == 0; ++i) {
        PumpMessages(window.hwnd(), 10);
    }
    prompt_thread.join();
    if (g_host_key_prompts != 1 ||
        g_host_key_prompt_host != L"pane.example" ||
        g_host_key_prompt_port != 2202 ||
        verdict != sutty::ssh::SshHostKeyVerdict::kAccept ||
        window.active_focused_pane_id_for_testing() != kTab) {
        puts("FAIL background pane host-key prompt routing");
        return false;
    }

    host_key.host = L"oom.example";
    host_key.port = 2203;
    host_key.key_blob = "oom-host-key-blob";
    verdict = sutty::ssh::SshHostKeyVerdict::kAccept;
    g_host_key_prompts = 0;
    std::atomic<int> oom_verdict{static_cast<int>(
        sutty::ssh::SshHostKeyVerdict::kAccept)};
    window.FailNextHostKeyPendingInfoCopyForTesting();
    std::thread oom_thread([&]() {
        oom_verdict.store(static_cast<int>(verifier(host_key)),
                          std::memory_order_release);
    });
    bool oom_rejected = false;
    for (int i = 0; i < 200; ++i) {
        PumpMessages(window.hwnd(), 10);
        if (oom_verdict.load(std::memory_order_acquire) !=
            static_cast<int>(sutty::ssh::SshHostKeyVerdict::kAccept)) {
            oom_rejected = true;
            break;
        }
    }
    if (oom_verdict.load(std::memory_order_acquire) ==
        static_cast<int>(sutty::ssh::SshHostKeyVerdict::kAccept)) {
        window.CancelAllHostKeyPromptsForTesting();
    }
    oom_thread.join();
    if (!oom_rejected ||
        oom_verdict.load(std::memory_order_acquire) !=
            static_cast<int>(sutty::ssh::SshHostKeyVerdict::kReject) ||
        window.host_key_prompt_pending_for_testing() || g_host_key_prompts != 0) {
        puts("FAIL host-key pending copy OOM did not reject prompt");
        return false;
    }

    // Reconnect and disconnect commands apply only to the focused extra pane.
    if (!ClickPane(&window, kTab, extra_id) ||
        window.active_focused_pane_id_for_testing() != extra_id) {
        puts("FAIL focus extra for commands");
        return false;
    }
    extra->SetState(SessionState::kDisconnected);
    extra->NotifyStateChanged();
    PumpMessages(window.hwnd());
    if (!MenuCommandEnabled(&window, sutty::CommandId::kSessionReconnect)) {
        puts("FAIL extra disconnected reconnect menu");
        return false;
    }
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionReconnect), 0);
    PumpMessages(window.hwnd());
    if (extra->reconnect_requests() != 1 ||
        primary->reconnect_requests() != 0) {
        puts("FAIL reconnect focused pane targeting");
        return false;
    }
    extra->SetState(SessionState::kRunning);
    extra->NotifyStateChanged();
    PumpMessages(window.hwnd());
    if (!Contains(window.status_text_for_testing(),
                  L"pane@pane.example:2202")) {
        puts("FAIL extra running status restore");
        return false;
    }

    // Closing the focused primary pane retires its shell; title and status
    // must fall through to the remaining focused extra pane.
    if (!ClickPane(&window, kTab, kTab) ||
        window.active_focused_pane_id_for_testing() != kTab) {
        puts("FAIL focus primary for close");
        return false;
    }
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionClosePane), 0);
    PumpMessages(window.hwnd());
    if (window.pane_count_for_tab_for_testing(kTab) != 1 ||
        window.active_focused_pane_id_for_testing() != extra_id ||
        !primary->stop_requested() ||
        window.session_pane_for_testing(kTab) != nullptr ||
        window.tab_title_for_testing(kTab) != L"pane.example" ||
        !Contains(window.status_text_for_testing(),
                  L"pane@pane.example:2202")) {
        puts("FAIL close primary shell focus fallback");
        return false;
    }
    primary->CompleteStop();
    PumpMessages(window.hwnd(), 300);
    window.PollCloseTimerForTesting();

    // Disconnect the remaining focused extra pane and let it stop cleanly.
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionDisconnect), 0);
    PumpMessages(window.hwnd());
    const sutty::SessionTab* extra_after =
        window.session_pane_for_testing(extra_id);
    if (!extra->stop_requested() || extra_after == nullptr ||
        !extra_after->stop_pending || extra_after->input_enabled) {
        puts("FAIL disconnect focused extra pane");
        return false;
    }
    if (!MenuCommandEnabled(&window, sutty::CommandId::kSessionDisconnect) &&
        extra_after->stop_pending) {
        // Disconnect must be disabled while the pane is stopping.
    } else if (extra_after->stop_pending) {
        puts("FAIL disconnect menu while stopping");
        return false;
    }
    extra->CompleteStop();
    extra->NotifyStateChanged();
    PumpMessages(window.hwnd(), 300);
    if (window.session_pane_for_testing(extra_id) == nullptr ||
        window.session_pane_for_testing(extra_id)->stop_pending) {
        puts("FAIL extra pane stop completion");
        return false;
    }

    DestroyWindow(window.hwnd());
    return true;
}

bool TestPaneConnectInvalidation() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!CreateTestWindow(&window)) {
        puts("FAIL invalidation window create");
        return false;
    }
    constexpr std::uint32_t kOtherTab = 402;
    constexpr std::uint32_t kTab = 401;
    window.PrepareSessionTabForTesting(kOtherTab);
    window.PrepareSessionTabForTesting(kTab);
    auto primary_owner = std::make_unique<FakePaneWorker>(
        window.session_observer_for_testing());
    FakePaneWorker* primary = primary_owner.get();
    if (!primary->Start(nullptr)) {
        puts("FAIL invalidation primary start");
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(primary_owner));
    PumpMessages(window.hwnd());

    g_dialog_window = &window;
    window.SetConnectionDialogFactoryForTesting(&PaneDialogFactory);
    window.SetSessionWorkerFactoryForTesting(&CreateFakeWorker);

    // Switching tabs inside the modal invalidates the pending split.
    g_dialog_mode = DialogMode::kSwitchTab;
    g_dialog_other_tab = kOtherTab;
    g_dialog_calls = 0;
    g_worker_factory_calls = 0;
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitRight), 0);
    PumpMessages(window.hwnd());
    if (g_dialog_calls != 1 || g_worker_factory_calls != 0 ||
        window.active_tab_id_for_testing() != kOtherTab ||
        window.pane_count_for_tab_for_testing(kTab) != 1) {
        puts("FAIL split dialog tab-switch invalidation");
        return false;
    }

    // Moving focus inside the modal also invalidates the pending split; the
    // injected pane remains, but no dialog worker/pane is added.
    if (!window.ActivateSessionTabForTesting(kTab)) {
        puts("FAIL reactivate target tab");
        return false;
    }
    constexpr std::uint32_t kExtra = 403;
    constexpr std::uint32_t kInjected = 404;
    if (window.SplitPaneForTesting(kTab, kExtra, sutty::SplitDirection::kBottom,
                                   true) == nullptr) {
        puts("FAIL setup extra pane for focus invalidation");
        return false;
    }
    auto extra_owner = std::make_unique<FakePaneWorker>(
        window.pane_observer_for_testing(kExtra));
    if (!extra_owner->Start(nullptr) ||
        !window.AdoptSessionWorkerOnPaneForTesting(kExtra,
                                                    std::move(extra_owner))) {
        puts("FAIL setup extra worker");
        return false;
    }
    PumpMessages(window.hwnd());
    g_dialog_mode = DialogMode::kFocusChange;
    g_dialog_target_tab = kTab;
    g_dialog_injected_pane = kInjected;
    g_dialog_calls = 0;
    g_worker_factory_calls = 0;
    g_modal_commands_ignored = false;
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionSplitRight), 0);
    PumpMessages(window.hwnd());
    if (g_dialog_calls != 1 || g_worker_factory_calls != 0 ||
        !g_modal_commands_ignored ||
        window.pane_count_for_tab_for_testing(kTab) != 3 ||
        window.active_focused_pane_id_for_testing() != kInjected) {
        puts("FAIL split dialog modal guard/focus-change invalidation");
        return false;
    }

    DestroyWindow(window.hwnd());
    return true;
}

bool TestDuplicateConnection() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!CreateTestWindow(&window)) {
        puts("FAIL duplicate window create");
        return false;
    }
    constexpr std::uint32_t kSourceTab = 201;
    window.PrepareSessionTabForTesting(kSourceTab);
    auto source_owner = std::make_unique<FakePaneWorker>(
        window.session_observer_for_testing());
    source_owner->SetDuplicateConfig(L"dup.example", 2222, L"dupuser",
                                     L"dup-secret", true);
    FakePaneWorker* source = source_owner.get();
    if (!source->Start(nullptr)) {
        puts("FAIL duplicate source start");
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(source_owner));
    window.set_pane_identity_for_testing(kSourceTab, L"", L"dupuser",
                                         L"dup.example", 2222);
    PumpMessages(window.hwnd());

    g_dialog_calls = 0;
    g_worker_factory_calls = 0;
    g_prefill_dialog_calls = 0;
    g_last_worker_host.clear();
    g_last_worker_user.clear();
    g_last_worker_port = 0;
    window.SetConnectionDialogFactoryForTesting(&PrefillDialogFactory);
    window.SetSessionWorkerFactoryForTesting(&CreateFakeWorker);

    if (!MenuCommandEnabled(&window,
                            sutty::CommandId::kSessionDuplicateNewTab) ||
        !MenuCommandEnabled(&window,
                            sutty::CommandId::kSessionDuplicateSplitRight) ||
        !MenuCommandEnabled(&window,
                            sutty::CommandId::kSessionDuplicateSplitDown)) {
        puts("FAIL duplicate menu commands disabled");
        return false;
    }

    // Complete in-memory credentials: new tab starts directly, no dialog.
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(
                     sutty::CommandId::kSessionDuplicateNewTab),
                 0);
    PumpMessages(window.hwnd());
    const std::uint32_t new_tab = window.active_tab_id_for_testing();
    if (g_prefill_dialog_calls != 0 || g_worker_factory_calls != 1 ||
        window.session_tab_count_for_testing() != 2 || new_tab == kSourceTab ||
        g_last_worker_host != L"dup.example" ||
        g_last_worker_user != L"dupuser" || g_last_worker_port != 2222) {
        puts("FAIL duplicate new tab direct path");
        return false;
    }
    const sutty::SessionTab* new_tab_view =
        window.session_pane_for_testing(new_tab);
    if (new_tab_view == nullptr ||
        new_tab_view->connection_host != L"dup.example" ||
        new_tab_view->connection_user != L"dupuser" ||
        new_tab_view->connection_port != 2222 ||
        WorkerForPane(&window, new_tab) == nullptr ||
        WorkerForPane(&window, new_tab) == source) {
        puts("FAIL duplicate new tab independent session");
        return false;
    }

    // Complete credentials: split right duplicates into the active tab.
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(
                     sutty::CommandId::kSessionDuplicateSplitRight),
                 0);
    PumpMessages(window.hwnd());
    const std::uint32_t split_pane =
        window.active_focused_pane_id_for_testing();
    if (g_prefill_dialog_calls != 0 || g_worker_factory_calls != 2 ||
        window.pane_count_for_tab_for_testing(new_tab) != 2 ||
        split_pane == 0 || split_pane == new_tab ||
        g_last_worker_host != L"dup.example") {
        puts("FAIL duplicate split direct path");
        return false;
    }

    // Missing retained credentials: prefill dialog opens with non-secret
    // identity and user re-enters the secret; no secret is prefilled.
    if (!window.ActivateSessionTabForTesting(kSourceTab)) {
        puts("FAIL duplicate activate source");
        return false;
    }
    source->SetDuplicateConfig(L"dup.example", 2222, L"dupuser", L"", false);
    g_prefill_dialog_calls = 0;
    g_prefill_host.clear();
    g_prefill_user.clear();
    g_prefill_port = 0;
    g_prefill_secret_empty = false;
    g_prefill_chain_size = 0;
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(
                     sutty::CommandId::kSessionDuplicateNewTab),
                 0);
    PumpMessages(window.hwnd());
    if (g_prefill_dialog_calls != 1 || !g_prefill_secret_empty ||
        g_prefill_host != L"dup.example" ||
        g_prefill_user != L"dupuser" || g_prefill_port != 2222 ||
        g_prefill_chain_size != 0 ||
        window.session_tab_count_for_testing() != 3 ||
        g_worker_factory_calls != 3) {
        puts("FAIL duplicate prefill fallback");
        return false;
    }

    DestroyWindow(window.hwnd());
    return true;
}

bool TestPaneMaximizeAndDivider() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!CreateTestWindow(&window)) {
        puts("FAIL maxdiv window create");
        return false;
    }
    constexpr std::uint32_t kTab = 301;
    window.PrepareSessionTabForTesting(kTab);
    auto source_owner = std::make_unique<FakePaneWorker>(
        window.session_observer_for_testing());
    source_owner->SetDuplicateConfig(L"maxdiv.example", 22, L"maxdiv",
                                     L"secret", true);
    if (!source_owner->Start(nullptr)) {
        puts("FAIL maxdiv source start");
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(source_owner));
    window.set_pane_identity_for_testing(kTab, L"", L"maxdiv",
                                         L"maxdiv.example", 22);
    PumpMessages(window.hwnd());
    window.SetConnectionDialogFactoryForTesting(&PrefillDialogFactory);
    window.SetSessionWorkerFactoryForTesting(&CreateFakeWorker);
    g_prefill_dialog_calls = 0;
    g_worker_factory_calls = 0;

    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(
                     sutty::CommandId::kSessionDuplicateSplitRight),
                 0);
    PumpMessages(window.hwnd());
    const std::uint32_t extra = window.active_focused_pane_id_for_testing();
    if (g_prefill_dialog_calls != 0 || g_worker_factory_calls != 1 ||
        extra == 0 || extra == kTab ||
        window.pane_count_for_tab_for_testing(kTab) != 2 ||
        window.pane_divider_count_for_testing(kTab) != 1) {
        puts("FAIL maxdiv setup split");
        return false;
    }
    const RECT primary_before = window.pane_rect_for_testing(kTab, kTab);
    const RECT extra_before = window.pane_rect_for_testing(kTab, extra);
    const RECT divider_before =
        window.pane_divider_rect_for_testing(kTab, 0);
    if (primary_before.right <= primary_before.left ||
        extra_before.right <= extra_before.left ||
        divider_before.right <= divider_before.left) {
        puts("FAIL maxdiv geometry baseline");
        return false;
    }
    const int canvas_left = primary_before.left;
    const int canvas_top = primary_before.top;
    const int canvas_right = extra_before.right;
    const int canvas_bottom = extra_before.bottom;
    const int divider_x = (divider_before.left + divider_before.right) / 2;
    const int divider_y = (divider_before.top + divider_before.bottom) / 2;

    // Drag the vertical divider far left: min content width keeps both panes
    // at least 48 DIP (~48 px at 96 DPI).
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(divider_x, divider_y));
    if (!window.pane_divider_drag_active_for_testing()) {
        puts("FAIL maxdiv drag did not start");
        return false;
    }
    SendMessageW(window.hwnd(), WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(canvas_left + 2, divider_y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(canvas_left + 2, divider_y));
    PumpMessages(window.hwnd());
    const RECT primary_left = window.pane_rect_for_testing(kTab, kTab);
    const RECT extra_left = window.pane_rect_for_testing(kTab, extra);
    const RECT divider_left =
        window.pane_divider_rect_for_testing(kTab, 0);
    if (window.pane_divider_drag_active_for_testing() ||
        divider_left.left >= divider_before.left ||
        primary_left.right - primary_left.left < 48 ||
        extra_left.right - extra_left.left < 48) {
        puts("FAIL maxdiv drag left clamp");
        return false;
    }

    // Drag far right: the second pane is also protected by the minimum.
    const int divider_x2 =
        (divider_left.left + divider_left.right) / 2;
    const int divider_y2 = (divider_left.top + divider_left.bottom) / 2;
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(divider_x2, divider_y2));
    SendMessageW(window.hwnd(), WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(canvas_right - 2, divider_y2));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(canvas_right - 2, divider_y2));
    PumpMessages(window.hwnd());
    const RECT primary_right = window.pane_rect_for_testing(kTab, kTab);
    const RECT extra_right = window.pane_rect_for_testing(kTab, extra);
    if (primary_right.right - primary_right.left < 48 ||
        extra_right.right - extra_right.left < 48 ||
        extra_right.right - extra_right.left >=
            extra_before.right - extra_before.left) {
        puts("FAIL maxdiv drag right clamp");
        return false;
    }

    // Maximize hides the other pane, removes dividers and disables splits.
    if (!MenuCommandEnabled(
            &window, sutty::CommandId::kSessionTogglePaneMaximize)) {
        puts("FAIL maxdiv menu disabled with two panes");
        return false;
    }
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(
                     sutty::CommandId::kSessionTogglePaneMaximize),
                 0);
    PumpMessages(window.hwnd());
    const RECT max_rect = window.pane_rect_for_testing(kTab, extra);
    const RECT hidden_rect = window.pane_rect_for_testing(kTab, kTab);
    if (!window.pane_maximized_for_testing() ||
        window.pane_maximized_pane_id_for_testing() != extra ||
        max_rect.left != canvas_left || max_rect.top != canvas_top ||
        max_rect.right != canvas_right || max_rect.bottom != canvas_bottom ||
        hidden_rect.right > hidden_rect.left ||
        window.pane_divider_count_for_testing(kTab) != 0 ||
        MenuCommandEnabled(&window, sutty::CommandId::kSessionSplitRight) ||
        MenuCommandEnabled(&window, sutty::CommandId::kSessionSplitDown) ||
        MenuCommandEnabled(
            &window, sutty::CommandId::kSessionDuplicateSplitRight)) {
        puts("FAIL maxdiv maximize layout/gates");
        return false;
    }
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(
                     sutty::CommandId::kSessionTogglePaneMaximize),
                 0);
    PumpMessages(window.hwnd());
    if (window.pane_maximized_for_testing() ||
        window.pane_maximized_pane_id_for_testing() != 0 ||
        window.pane_divider_count_for_testing(kTab) != 1 ||
        window.pane_rect_for_testing(kTab, kTab).right <=
            window.pane_rect_for_testing(kTab, kTab).left) {
        puts("FAIL maxdiv restore layout");
        return false;
    }

    // Closing the maximized pane restores the remaining pane to full canvas.
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(
                     sutty::CommandId::kSessionTogglePaneMaximize),
                 0);
    PumpMessages(window.hwnd());
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(sutty::CommandId::kSessionClosePane), 0);
    PumpMessages(window.hwnd());
    if (window.pane_maximized_for_testing() ||
        window.pane_count_for_tab_for_testing(kTab) != 1 ||
        MenuCommandEnabled(
            &window, sutty::CommandId::kSessionTogglePaneMaximize) ||
        window.pane_divider_count_for_testing(kTab) != 0) {
        puts("FAIL maxdiv close maximized pane cleanup");
        return false;
    }

    DestroyWindow(window.hwnd());
    return true;
}

FrameSnapshotPtr MakePaneFrame(unsigned columns, unsigned rows,
                               std::uint64_t generation, wchar_t mark) {
    auto frame = std::make_shared<sutty::session::FrameSnapshot>();
    frame->generation = generation;
    frame->full_repaint = true;
    frame->screen.rows = rows;
    frame->screen.cols = columns;
    frame->screen.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        auto& line = frame->screen.lines[row];
        line.line_id = row + 1;
        line.cells.resize(columns);
    }
    if (rows > 0 && columns > 0) {
        frame->screen.lines[0].cells[0].cluster.assign(1, mark);
        frame->screen.lines[0].cells[0].width_cells = 1;
    }
    frame->damage.full = true;
    return frame;
}

wchar_t PaneFirstChar(const sutty::SessionTab* pane) {
    if (pane == nullptr || pane->text_snapshot.rows.empty() ||
        pane->text_snapshot.rows[0].cells.empty() ||
        pane->text_snapshot.rows[0].cells[0].cluster.empty()) {
        return L'?';
    }
    return pane->text_snapshot.rows[0].cells[0].cluster[0];
}

std::vector<bool> PresentationCallsSince(const FakePaneWorker* worker,
                                         std::size_t from) {
    const std::vector<bool> calls = worker->presentation_calls();
    if (from >= calls.size()) {
        return {};
    }
    return std::vector<bool>(calls.begin() + static_cast<std::ptrdiff_t>(from),
                             calls.end());
}

// CR25-I1: a pane hidden by an extra-pane maximize keeps its worker running,
// so its frames must still be consumed from the mailbox (a full worker mailbox
// stops SSH reads) but must not touch the gate, snapshot or frame_apply_failed.
// Once the pane is visible again the window requests a full repaint and the
// published frame is applied through the normal drain path.
bool TestHiddenPaneFrameDrainAndRestore() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!CreateTestWindow(&window)) {
        puts("FAIL cr25i1 window create");
        return false;
    }
    bool ok = true;
    constexpr std::uint32_t kTabA = 101;
    constexpr std::uint32_t kExtraA = 102;
    constexpr std::uint32_t kExtraB = 103;
    constexpr std::uint32_t kTabB = 201;

    auto adopt = [&](std::uint32_t pane_id) -> FakePaneWorker* {
        auto owner = std::make_unique<FakePaneWorker>(
            window.pane_observer_for_testing(pane_id));
        FakePaneWorker* raw = owner.get();
        if (!raw->Start(nullptr) ||
            !window.AdoptSessionWorkerOnPaneForTesting(pane_id,
                                                      std::move(owner))) {
            return nullptr;
        }
        return raw;
    };

    window.PrepareSessionTabForTesting(kTabA);
    FakePaneWorker* w101 = adopt(kTabA);
    FakePaneWorker* w102 = nullptr;
    FakePaneWorker* w103 = nullptr;
    if (w101 == nullptr ||
        window.SplitPaneForTesting(kTabA, kExtraA,
                                   sutty::SplitDirection::kRight, true) ==
            nullptr ||
        (w102 = adopt(kExtraA)) == nullptr ||
        window.SplitPaneForTesting(kTabA, kExtraB,
                                   sutty::SplitDirection::kBottom, true) ==
            nullptr ||
        (w103 = adopt(kExtraB)) == nullptr) {
        puts("FAIL cr25i1 tab A setup");
        DestroyWindow(window.hwnd());
        return false;
    }
    PumpMessages(window.hwnd());

    const sutty::render::GridLayout g101 =
        window.pane_grid_for_testing(kTabA, kTabA);
    const sutty::render::GridLayout g102 =
        window.pane_grid_for_testing(kTabA, kExtraA);
    const sutty::render::GridLayout g103 =
        window.pane_grid_for_testing(kTabA, kExtraB);
    if (!g101.valid || !g102.valid || !g103.valid) {
        puts("FAIL cr25i1 grid setup");
        DestroyWindow(window.hwnd());
        return false;
    }

    w101->PushFrame(MakePaneFrame(g101.columns, g101.rows, 1, L'A'));
    w102->PushFrame(MakePaneFrame(g102.columns, g102.rows, 1, L'X'));
    w103->PushFrame(MakePaneFrame(g103.columns, g103.rows, 1, L'Z'));
    window.PollSessionMailboxForTesting();
    PumpMessages(window.hwnd());
    if (PaneFirstChar(window.session_pane_for_testing(kTabA)) != L'A' ||
        PaneFirstChar(window.session_pane_for_testing(kExtraA)) != L'X' ||
        PaneFirstChar(window.session_pane_for_testing(kExtraB)) != L'Z' ||
        window.session_pane_for_testing(kTabA)->frame_gate.last_generation() !=
            1 ||
        window.session_pane_for_testing(kTabA)->frame_apply_failed) {
        puts("FAIL cr25i1 initial frames");
        ok = false;
    }

    auto toggle_max = [&]() {
        SendMessageW(window.hwnd(), WM_COMMAND,
                     static_cast<WPARAM>(
                         sutty::CommandId::kSessionTogglePaneMaximize),
                     0);
        PumpMessages(window.hwnd());
    };
    const RECT r102 = window.pane_rect_for_testing(kTabA, kExtraA);
    const int cx = (r102.left + r102.right) / 2;
    const int cy = (r102.top + r102.bottom) / 2;
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(cx, cy));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(cx, cy));
    PumpMessages(window.hwnd());
    toggle_max();
    if (window.pane_maximized_pane_id_for_testing() != kExtraA) {
        puts("FAIL cr25i1 maximize setup");
        DestroyWindow(window.hwnd());
        return false;
    }
    const std::size_t w101_resizes = w101->resize_request_count();
    const std::size_t w103_resizes = w103->resize_request_count();
    const std::size_t w101_takes_before = w101->take_latest_call_count();
    const std::size_t w103_takes_before = w103->take_latest_call_count();

    // Hidden panes: frames must be consumed and dropped without touching the
    // gate, snapshot or failure state.
    for (unsigned i = 0; i < 3; ++i) {
        w101->PushFrame(MakePaneFrame(
            g101.columns, g101.rows, 2 + i, static_cast<wchar_t>(L'B' + i)));
        w103->PushFrame(MakePaneFrame(
            g103.columns, g103.rows, 2 + i, static_cast<wchar_t>(L'Q' + i)));
    }
    window.PollSessionMailboxForTesting();
    if (w101->queued_frame_count() != 0 ||
        w103->queued_frame_count() != 0 ||
        w101->take_latest_call_count() <= w101_takes_before ||
        w103->take_latest_call_count() <= w103_takes_before ||
        PaneFirstChar(window.session_pane_for_testing(kTabA)) != L'A' ||
        PaneFirstChar(window.session_pane_for_testing(kExtraB)) != L'Z' ||
        window.session_pane_for_testing(kTabA)->frame_apply_failed ||
        window.session_pane_for_testing(kExtraB)->frame_apply_failed ||
        window.session_pane_for_testing(kTabA)->frame_gate.last_generation() !=
            1 ||
        window.session_pane_for_testing(kExtraB)->frame_gate.last_generation() !=
            1 ||
        !window.session_pane_for_testing(kTabA)->has_screen_snapshot ||
        !window.session_pane_for_testing(kExtraB)->has_screen_snapshot ||
        window.session_pane_for_testing(kTabA)->text_snapshot.rows.size() !=
            g101.rows ||
        w101->resize_request_count() != w101_resizes ||
        w103->resize_request_count() != w103_resizes) {
        puts("FAIL cr25i1 hidden pane frames");
        ok = false;
    }

    // The maximized pane itself keeps applying its frames.
    const sutty::render::GridLayout g102_max =
        window.pane_grid_for_testing(kTabA, kExtraA);
    w102->PushFrame(MakePaneFrame(g102_max.columns, g102_max.rows, 2, L'Y'));
    window.PollSessionMailboxForTesting();
    if (PaneFirstChar(window.session_pane_for_testing(kExtraA)) != L'Y') {
        puts("FAIL cr25i1 maximized extra frame");
        ok = false;
    }

    // Unmaximize: the hidden panes become visible again and must request a
    // fresh full repaint; the maximized pane stays untouched.
    const std::size_t w101_pres_before = w101->presentation_calls().size();
    const std::size_t w103_pres_before = w103->presentation_calls().size();
    const std::size_t w102_pres_before = w102->presentation_calls().size();
    toggle_max();
    if (window.pane_maximized_for_testing() ||
        PresentationCallsSince(w101, w101_pres_before) !=
            std::vector<bool>({false, true}) ||
        PresentationCallsSince(w103, w103_pres_before) !=
            std::vector<bool>({false, true}) ||
        w102->presentation_calls().size() != w102_pres_before) {
        puts("FAIL cr25i1 restore activation sequence");
        ok = false;
    }
    w101->PushFrame(MakePaneFrame(g101.columns, g101.rows, 5, L'F'));
    w103->PushFrame(MakePaneFrame(g103.columns, g103.rows, 5, L'R'));
    window.PollSessionMailboxForTesting();
    if (PaneFirstChar(window.session_pane_for_testing(kTabA)) != L'F' ||
        PaneFirstChar(window.session_pane_for_testing(kExtraB)) != L'R' ||
        !window.session_pane_for_testing(kTabA)->has_screen_snapshot ||
        window.session_pane_for_testing(kTabA)->frame_apply_failed ||
        window.session_pane_for_testing(kExtraB)->frame_apply_failed ||
        window.session_pane_for_testing(kTabA)->frame_gate.last_generation() !=
            5 ||
        window.session_pane_for_testing(kExtraB)->frame_gate.last_generation() !=
            5 ||
        window.session_pane_for_testing(kTabA)->grid_columns != g101.columns) {
        puts("FAIL cr25i1 restored full frame apply");
        ok = false;
    }

    // Maximize again, switch to another tab and back: the hidden primary keeps
    // its snapshot and still consumes frames; unmaximizing requests a full
    // frame again.
    const RECT r102_max = window.pane_rect_for_testing(kTabA, kExtraA);
    const int mcx = (r102_max.left + r102_max.right) / 2;
    const int mcy = (r102_max.top + r102_max.bottom) / 2;
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(mcx, mcy));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(mcx, mcy));
    PumpMessages(window.hwnd());
    toggle_max();
    if (!window.pane_maximized_for_testing() ||
        window.pane_maximized_pane_id_for_testing() != kExtraA) {
        puts("FAIL cr25i1 second maximize");
        ok = false;
    }
    window.PrepareSessionTabForTesting(kTabB);
    if (adopt(kTabB) == nullptr) {
        puts("FAIL cr25i1 tab B setup");
        ok = false;
    }
    PumpMessages(window.hwnd());
    if (!window.ActivateSessionTabForTesting(kTabA)) {
        puts("FAIL cr25i1 switch back");
        ok = false;
    }
    PumpMessages(window.hwnd());
    if (!window.pane_maximized_for_testing() ||
        window.pane_maximized_pane_id_for_testing() != kExtraA ||
        PaneFirstChar(window.session_pane_for_testing(kTabA)) != L'F') {
        puts("FAIL cr25i1 tab round-trip hidden state");
        ok = false;
    }
    w101->PushFrame(MakePaneFrame(g101.columns, g101.rows, 6, L'H'));
    window.PollSessionMailboxForTesting();
    if (w101->queued_frame_count() != 0 ||
        PaneFirstChar(window.session_pane_for_testing(kTabA)) != L'F' ||
        window.session_pane_for_testing(kTabA)->frame_gate.last_generation() !=
            5) {
        puts("FAIL cr25i1 hidden frame after tab round-trip");
        ok = false;
    }
    const std::size_t w101_pres_switched = w101->presentation_calls().size();
    const std::size_t w103_pres_switched = w103->presentation_calls().size();
    toggle_max();
    if (PresentationCallsSince(w101, w101_pres_switched) !=
            std::vector<bool>({false, true}) ||
        PresentationCallsSince(w103, w103_pres_switched) !=
            std::vector<bool>({false, true})) {
        puts("FAIL cr25i1 restore after tab round-trip");
        ok = false;
    }
    w101->PushFrame(MakePaneFrame(g101.columns, g101.rows, 7, L'I'));
    w103->PushFrame(MakePaneFrame(g103.columns, g103.rows, 7, L'S'));
    window.PollSessionMailboxForTesting();
    if (PaneFirstChar(window.session_pane_for_testing(kTabA)) != L'I' ||
        PaneFirstChar(window.session_pane_for_testing(kExtraB)) != L'S' ||
        window.session_pane_for_testing(kTabA)->frame_gate.last_generation() !=
            7 ||
        window.session_pane_for_testing(kExtraB)->frame_gate.last_generation() !=
            7 ||
        window.session_pane_for_testing(kTabA)->frame_apply_failed ||
        window.session_pane_for_testing(kExtraB)->frame_apply_failed) {
        puts("FAIL cr25i1 restored frames after tab round-trip");
        ok = false;
    }

    DestroyWindow(window.hwnd());
    return ok;
}

// CR25-01: maximizing an extra (non-primary) pane and switching away to a
// split tab and back must refresh window-level grid_layout_ to the maximized
// pane's grid and must not resize the hidden primary pane from that grid.
bool TestExtraPaneMaximizeTabSwitchGrid() {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!CreateTestWindow(&window)) {
        puts("FAIL cr2501 window create");
        return false;
    }
    bool ok = true;
    constexpr std::uint32_t kTabA = 101;
    constexpr std::uint32_t kExtraA = 102;
    constexpr std::uint32_t kTabB = 201;
    constexpr std::uint32_t kExtraB = 202;

    auto adopt = [&](std::uint32_t pane_id) -> FakePaneWorker* {
        auto owner = std::make_unique<FakePaneWorker>(
            window.pane_observer_for_testing(pane_id));
        FakePaneWorker* raw = owner.get();
        if (!raw->Start(nullptr) ||
            !window.AdoptSessionWorkerOnPaneForTesting(pane_id,
                                                      std::move(owner))) {
            return nullptr;
        }
        return raw;
    };

    window.PrepareSessionTabForTesting(kTabA);
    FakePaneWorker* w101 = adopt(kTabA);
    if (w101 == nullptr ||
        window.SplitPaneForTesting(kTabA, kExtraA,
                                   sutty::SplitDirection::kRight, true) ==
            nullptr ||
        adopt(kExtraA) == nullptr) {
        puts("FAIL cr2501 tab A setup");
        DestroyWindow(window.hwnd());
        return false;
    }
    PumpMessages(window.hwnd());
    const unsigned primary_cols_before =
        window.session_pane_for_testing(kTabA)->grid_columns;
    const unsigned primary_rows_before =
        window.session_pane_for_testing(kTabA)->grid_rows;

    // CR25-01R: deliver a real primary frame first. Skipping resize on the
    // hidden primary must preserve this snapshot across maximize/unmaximize
    // and across tab switch round-trips (otherwise the pane stays blank until
    // the remote produces new output).
    sutty::terminal::ScreenSnapshot primary_frame;
    primary_frame.rows = primary_rows_before;
    primary_frame.cols = primary_cols_before;
    primary_frame.lines.resize(primary_frame.rows);
    for (unsigned row = 0; row < primary_frame.rows; ++row) {
        primary_frame.lines[row].cells.resize(primary_frame.cols);
        primary_frame.lines[row].line_id = row + 1;
    }
    sutty::terminal::TerminalError primary_frame_err;
    if (!window.SetScreenSnapshotForPaneForTesting(kTabA, primary_frame,
                                                  &primary_frame_err)) {
        puts("FAIL cr2501 primary frame inject");
        DestroyWindow(window.hwnd());
        return false;
    }
    const auto primary_frame_kept = [&]() -> bool {
        const sutty::SessionTab* primary =
            window.session_pane_for_testing(kTabA);
        return primary != nullptr && primary->has_screen_snapshot &&
               primary->text_snapshot.rows.size() == primary_rows_before &&
               primary->text_snapshot.rows[0].cells.size() ==
                   primary_cols_before;
    };
    const std::size_t w101_resizes_before = w101->resize_request_count();
    auto toggle_max = [&]() {
        SendMessageW(window.hwnd(), WM_COMMAND,
                     static_cast<WPARAM>(
                         sutty::CommandId::kSessionTogglePaneMaximize),
                     0);
        PumpMessages(window.hwnd());
    };

    const RECT extra_rect = window.pane_rect_for_testing(kTabA, kExtraA);
    const int cx = (extra_rect.left + extra_rect.right) / 2;
    const int cy = (extra_rect.top + extra_rect.bottom) / 2;
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(cx, cy));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(cx, cy));
    PumpMessages(window.hwnd());
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(
                     sutty::CommandId::kSessionTogglePaneMaximize),
                 0);
    PumpMessages(window.hwnd());

    const sutty::render::GridLayout max_entry =
        window.pane_grid_for_testing(kTabA, kExtraA);
    if (!window.pane_maximized_for_testing() ||
        window.pane_maximized_pane_id_for_testing() != kExtraA ||
        !max_entry.valid || max_entry.columns <= primary_cols_before) {
        puts("FAIL cr2501 maximize setup");
        DestroyWindow(window.hwnd());
        return false;
    }
    if (window.session_pane_for_testing(kTabA)->grid_columns !=
            primary_cols_before ||
        window.session_pane_for_testing(kTabA)->grid_rows !=
            primary_rows_before) {
        puts("FAIL cr2501 hidden primary resized on maximize");
        ok = false;
    }
    if (!primary_frame_kept()) {
        puts("FAIL cr2501r primary snapshot cleared on maximize");
        ok = false;
    }

    // Same-tag direct unmaximize cycle (CR25-01R reviewer's reproduction).
    toggle_max();
    if (window.pane_maximized_for_testing() ||
        !primary_frame_kept() ||
        w101->resize_request_count() != w101_resizes_before) {
        puts("FAIL cr2501r primary blank after direct unmaximize");
        ok = false;
    }
    toggle_max();  // maximize extra again for tab round-trip below

    window.PrepareSessionTabForTesting(kTabB);
    if (adopt(kTabB) == nullptr ||
        window.SplitPaneForTesting(kTabB, kExtraB,
                                   sutty::SplitDirection::kRight, false) ==
            nullptr ||
        adopt(kExtraB) == nullptr) {
        puts("FAIL cr2501 tab B setup");
        DestroyWindow(window.hwnd());
        return false;
    }
    PumpMessages(window.hwnd());
    const sutty::render::GridLayout b_primary_grid =
        window.pane_grid_for_testing(kTabB, kTabB);
    if (b_primary_grid.columns == max_entry.columns) {
        puts("FAIL cr2501 tab B grid must differ from maximized grid");
        ok = false;
    }

    if (!window.ActivateSessionTabForTesting(kTabA)) {
        puts("FAIL cr2501 switch back failed");
        ok = false;
    }
    PumpMessages(window.hwnd());
    if (!window.pane_maximized_for_testing() ||
        window.grid_columns() != max_entry.columns ||
        window.grid_rows() != max_entry.rows) {
        puts("FAIL cr2501 stale window grid after switch back");
        ok = false;
    }
    if (window.session_pane_for_testing(kTabA)->grid_columns !=
            primary_cols_before ||
        window.session_pane_for_testing(kTabA)->grid_rows !=
            primary_rows_before) {
        puts("FAIL cr2501 hidden primary resized to other tab grid");
        ok = false;
    }
    if (window.session_pane_for_testing(kExtraA)->grid_columns !=
        max_entry.columns) {
        puts("FAIL cr2501 maximized extra pane size wrong");
        ok = false;
    }
    if (!primary_frame_kept()) {
        puts("FAIL cr2501r primary snapshot cleared after tab round-trip");
        ok = false;
    }

    toggle_max();
    const sutty::render::GridLayout restored_primary =
        window.pane_grid_for_testing(kTabA, kTabA);
    if (window.pane_maximized_for_testing() ||
        !restored_primary.valid ||
        window.grid_columns() != restored_primary.columns ||
        window.grid_rows() != restored_primary.rows ||
        window.session_pane_for_testing(kTabA)->grid_columns !=
            restored_primary.columns) {
        puts("FAIL cr2501 unmaximize restore grid");
        ok = false;
    }
    if (!primary_frame_kept() ||
        w101->resize_request_count() != w101_resizes_before) {
        puts("FAIL cr2501r primary blank after round-trip unmaximize");
        ok = false;
    }

    DestroyWindow(window.hwnd());
    return ok;
}

}  // namespace

int main() {
    if (!TestPaneConnectAndFocusOperations()) {
        return 1;
    }
    if (!TestPaneConnectInvalidation()) {
        return 1;
    }
    if (!TestDuplicateConnection()) {
        return 1;
    }
    if (!TestPaneMaximizeAndDivider()) {
        return 1;
    }
    if (!TestHiddenPaneFrameDrainAndRestore()) {
        return 1;
    }
    if (!TestExtraPaneMaximizeTabSwitchGrid()) {
        return 1;
    }
    puts("pane_connect=ok");
    return 0;
}