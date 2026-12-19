// split-pane connect flow invalidation, focus-following title and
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

    FrameSnapshotPtr TakeLatestFrame() noexcept override { return nullptr; }

    SessionStatus status() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        SessionStatus status;
        status.state = state_;
        return status;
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
    std::vector<std::pair<unsigned, unsigned>> resize_requests_;
    std::vector<SearchCall> search_calls_;
    std::vector<RevealCall> reveal_calls_;
    SearchResultPtr search_result_;
    std::uint64_t next_search_id_ = 1;
    std::uint64_t next_reveal_id_ = 1;
    sutty::ssh::SshHostKeyVerifier host_key_verifier_;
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
    config.ClearSecrets();
    ++g_worker_factory_calls;
    auto worker = std::unique_ptr<FakePaneWorker>(new FakePaneWorker(obs));
    worker->SetHostKeyVerifier(std::move(verifier));
    return std::unique_ptr<SessionWorker>(std::move(worker));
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

}  // namespace

int main() {
    if (!TestPaneConnectAndFocusOperations()) {
        return 1;
    }
    if (!TestPaneConnectInvalidation()) {
        return 1;
    }
    puts("pane_connect=ok");
    return 0;
}