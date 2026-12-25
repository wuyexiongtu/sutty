// P1-07a-2/b-3: deterministic AppWindow scroll-view and selection contract.
// The worker is a fake so wheel/key handling, target retention, bottom-follow,
// grid hit-testing and drag spans can be observed without SSH. Copy/paste
// cases arrive in P1-07b-4/P1-07c.

#include "app_window.h"
#include "clipboard_win32.h"
#include "resource_sampler.h"
#include "session_tab.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using sutty::session::FrameSnapshot;
using sutty::session::FrameSnapshotPtr;
using sutty::session::SessionEndReason;
using sutty::session::SessionError;
using sutty::session::SessionErrorCode;
using sutty::session::SessionNotification;
using sutty::session::SessionObserver;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;
using sutty::ConnectionDialogOutcome;
using sutty::ConnectionDialogResult;
using sutty::ConnectionDraft;

enum class DialogScript {
    kCancel,
    kFailure,
    kAccept,
    kAcceptEmptyHost,
    kAcceptJump,
};

DialogScript g_dialog_script = DialogScript::kCancel;
unsigned g_dialog_calls = 0;
bool g_dialog_capture_ok = false;
std::wstring g_dialog_failure_message;
ULONGLONG g_window_close_shared_ms = 0;

ConnectionDialogResult ScriptedConnectionDialog(HWND owner, ConnectionDraft* draft) {
    ++g_dialog_calls;
    g_dialog_capture_ok = owner != nullptr && GetCapture() == owner;
    switch (g_dialog_script) {
    case DialogScript::kCancel:
        if (draft != nullptr) {
            draft->ClearSecrets();
        }
        return ConnectionDialogResult{ConnectionDialogOutcome::kCanceled, {}};
    case DialogScript::kFailure:
        if (draft != nullptr) {
            draft->ClearSecrets();
        }
        return ConnectionDialogResult{ConnectionDialogOutcome::kFailed,
                                      g_dialog_failure_message};
    case DialogScript::kAccept:
        if (draft != nullptr) {
            draft->host = L"dialog.example";
            draft->port = 2222;
            draft->user = L"dialog-user";
            draft->auth_method = sutty::ssh::SshAuthMethod::kPassword;
            draft->password = L"dialog-secret";
        }
        return ConnectionDialogResult{ConnectionDialogOutcome::kAccepted, {}};
    case DialogScript::kAcceptEmptyHost:
        if (draft != nullptr) {
            draft->ClearSecrets();
        }
        return ConnectionDialogResult{ConnectionDialogOutcome::kAccepted, {}};
    case DialogScript::kAcceptJump:
        if (draft != nullptr) {
            draft->host = L"jump-dialog-target.example";
            draft->port = 22;
            draft->user = L"target-user";
            draft->auth_method = sutty::ssh::SshAuthMethod::kPassword;
            draft->password = L"target-secret";
            sutty::ConnectionChainNode proxy_node;
            proxy_node.kind = sutty::ConnectionChainNodeKind::kProxy;
            proxy_node.proxy.type = sutty::ssh::SshProxyType::kHttpConnect;
            proxy_node.proxy.host = L"jump-proxy.example";
            proxy_node.proxy.port = 3128;
            proxy_node.proxy.auth_method =
                sutty::ssh::SshProxyAuthMethod::kUsernamePassword;
            proxy_node.proxy.username = L"proxy-user";
            proxy_node.proxy.password = L"proxy-secret";
            draft->chain.push_back(std::move(proxy_node));
            sutty::ConnectionChainNode jump_node;
            jump_node.kind = sutty::ConnectionChainNodeKind::kJump;
            jump_node.jump.endpoint.host = L"jump-dialog.example";
            jump_node.jump.endpoint.port = 2222;
            jump_node.jump.endpoint.user = L"jumper";
            jump_node.jump.auth.method = sutty::ssh::SshAuthMethod::kPassword;
            jump_node.jump.auth.password = L"jump-secret";
            draft->chain.push_back(std::move(jump_node));
        }
        return ConnectionDialogResult{ConnectionDialogOutcome::kAccepted, {}};
    }
    return ConnectionDialogResult{ConnectionDialogOutcome::kFailed,
                                  L"unknown dialog script"};
}

void SetDialogScript(DialogScript script, std::wstring failure = {}) {
    g_dialog_script = script;
    g_dialog_calls = 0;
    g_dialog_capture_ok = false;
    g_dialog_failure_message = std::move(failure);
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
            if (fail_next_start_) {
                fail_next_start_ = false;
                state_ = SessionState::kFailed;
                end_reason_ = SessionEndReason::kStartFailed;
                if (error != nullptr) {
                    error->code = SessionErrorCode::kAllocationFailure;
                    error->detail = L"fake start failure";
                }
                return false;
            }
            if (started_) {
                return false;
            }
            started_ = true;
            state_ = SessionState::kRunning;
            end_reason_ = SessionEndReason::kNone;
        }
        Notify(SessionNotification::kStateChanged);
        return true;
    }

    void FailNextStart() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        fail_next_start_ = true;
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

    void SetPresentationActive(bool active) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        presentation_active_ = active;
        presentation_transitions_.push_back(active ? 1u : 0u);
    }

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
        if (stop_wait_cap_ms_ != 0) {
            stop_wait_timeouts_.push_back(timeout_ms);
            const unsigned cap = std::min(timeout_ms, stop_wait_cap_ms_);
            lock.unlock();
            Sleep(cap);
            return false;
        }
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), stopped);
    }

    void CapStopWaitForTesting(unsigned cap_ms) {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_wait_cap_ms_ = cap_ms;
    }

    std::vector<unsigned> stop_wait_timeouts() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stop_wait_timeouts_;
    }

    bool PostInput(std::string_view utf8, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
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

    bool PostMouse(const sutty::terminal::MouseEvent&,
                   SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        return true;
    }

    bool PostResize(unsigned columns, unsigned rows, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kStarting && state_ != SessionState::kRunning) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kStopped;
            }
            return false;
        }
        resize_requests_.push_back(ResizeRequest{columns, rows});
        return true;
    }

    bool PostScroll(int top_offset, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ != SessionState::kStarting &&
                state_ != SessionState::kRunning) {
                if (error != nullptr) {
                    error->code = SessionErrorCode::kStopped;
                }
                return false;
            }
            scroll_attempts_.push_back(top_offset);
            if (fail_next_scroll_) {
                fail_next_scroll_ = false;
                if (error != nullptr) {
                    error->code = SessionErrorCode::kQueueFull;
                }
                return false;
            }
            scroll_requests_.push_back(top_offset);
        }
        return true;
    }

    bool CopyText(const sutty::terminal::TextRange& range, std::string* utf8,
                  SessionError* error) override {
        if (utf8 != nullptr) {
            utf8->clear();
        }
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        copy_ranges_.push_back(range);
        if (state_ != SessionState::kStarting && state_ != SessionState::kRunning) {
            if (error != nullptr) {
                error->code = SessionErrorCode::kStopped;
            }
            return false;
        }
        if (fail_next_copy_) {
            fail_next_copy_ = false;
            if (error != nullptr) {
                error->code = copy_error_;
            }
            return false;
        }
        if (utf8 != nullptr) {
            *utf8 = copy_text_;
        }
        return true;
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

    bool bracketed_paste() const noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        return bracketed_paste_;
    }

    SessionStatus status() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        SessionStatus result;
        result.state = state_;
        result.generation = generation_;
        result.end_reason = end_reason_;
        return result;
    }

    void PushFrame(FrameSnapshotPtr frame) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            generation_ = frame->generation;
            bracketed_paste_ = frame->screen.bracketed_paste;
            frames_.push_back(std::move(frame));
        }
        Notify(SessionNotification::kFrameReady);
    }

    // Mirrors a worker Feed that changed DEC mode 2004 before the UI drains
    // the next frame; the stale last_frame must not decide paste wrapping.
    void SetLiveBracketedPaste(bool enabled) {
        std::lock_guard<std::mutex> lock(mutex_);
        bracketed_paste_ = enabled;
    }

    void NotifyStateChanged() {
        Notify(SessionNotification::kStateChanged);
    }

    void CompleteStop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = SessionState::kClosed;
            end_reason_ = SessionEndReason::kUserStop;
        }
        cv_.notify_all();
    }

    void FailSession(SessionEndReason reason) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = SessionState::kFailed;
            end_reason_ = reason;
        }
        cv_.notify_all();
        NotifyStateChanged();
    }

    void FailNextScroll() {
        std::lock_guard<std::mutex> lock(mutex_);
        fail_next_scroll_ = true;
    }

    void FailNextInput() {
        std::lock_guard<std::mutex> lock(mutex_);
        fail_next_input_ = true;
    }

    void SetCopyText(std::string text) {
        std::lock_guard<std::mutex> lock(mutex_);
        copy_text_ = std::move(text);
        fail_next_copy_ = false;
        copy_error_ = SessionErrorCode::kNone;
    }

    void FailNextCopy(SessionErrorCode code) {
        std::lock_guard<std::mutex> lock(mutex_);
        fail_next_copy_ = true;
        copy_error_ = code;
    }

    std::vector<sutty::terminal::TextRange> copy_ranges() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return copy_ranges_;
    }

    bool stop_requested() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stop_requested_;
    }

    bool presentation_active() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return presentation_active_;
    }

    std::vector<std::uint8_t> presentation_transitions() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return presentation_transitions_;
    }

    std::vector<std::string> inputs() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return inputs_;
    }

    std::vector<sutty::terminal::KeyEvent> key_events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return key_events_;
    }

    void ClearKeyEvents() {
        std::lock_guard<std::mutex> lock(mutex_);
        key_events_.clear();
    }

    std::vector<int> scroll_attempts() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return scroll_attempts_;
    }

    std::vector<int> scroll_requests() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return scroll_requests_;
    }

private:
    struct ResizeRequest {
        unsigned columns = 0;
        unsigned rows = 0;
    };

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
    bool presentation_active_ = true;
    bool fail_next_scroll_ = false;
    bool fail_next_input_ = false;
    bool fail_next_copy_ = false;
    bool fail_next_start_ = false;
    SessionErrorCode copy_error_ = SessionErrorCode::kNone;
    std::string copy_text_;
    SessionEndReason end_reason_ = SessionEndReason::kNone;
    std::uint64_t generation_ = 0;
    std::deque<FrameSnapshotPtr> frames_;
    bool bracketed_paste_ = false;
    std::vector<std::string> inputs_;
    std::vector<sutty::terminal::KeyEvent> key_events_;
    std::vector<std::uint8_t> presentation_transitions_;
    std::vector<ResizeRequest> resize_requests_;
    std::vector<int> scroll_attempts_;
    std::vector<int> scroll_requests_;
    std::vector<sutty::terminal::TextRange> copy_ranges_;
    unsigned stop_wait_cap_ms_ = 0;
    std::vector<unsigned> stop_wait_timeouts_;
};

FakeSessionWorker* g_start_factory_worker = nullptr;
std::wstring g_start_factory_host;
std::wstring g_start_factory_user;
std::uint16_t g_start_factory_port = 0;
bool g_start_factory_jump_enabled = false;
std::wstring g_start_factory_jump_host;
std::uint16_t g_start_factory_jump_port = 0;
std::wstring g_start_factory_jump_user;
std::wstring g_start_factory_jump_password;
int g_start_factory_target_proxy_type = 0;
int g_start_factory_jump_proxy_type = 0;
std::wstring g_start_factory_jump_proxy_host;
std::uint16_t g_start_factory_jump_proxy_port = 0;
std::wstring g_start_factory_jump_proxy_user;
std::wstring g_start_factory_jump_proxy_password;
bool g_start_factory_target_verifier = false;
bool g_start_factory_jump_verifier = false;
struct StartedChainSnapshot {
    std::wstring target_host;
    std::wstring first_jump_host;
    std::size_t jump_count = 0;
    std::size_t first_jump_proxy_count = 0;
    std::size_t target_proxy_count = 0;
    bool jump_verifier = false;
    bool target_verifier = false;
};
std::vector<StartedChainSnapshot> g_start_factory_chains;
bool g_fail_worker_create = false;
bool g_fail_next_start = false;

std::unique_ptr<SessionWorker> StartFakeSessionWorker(
    sutty::ssh::SshSessionConfig config, SessionObserver* observer) {
    g_start_factory_host = config.endpoint.host;
    g_start_factory_user = config.endpoint.user;
    g_start_factory_port = config.endpoint.port;
    g_start_factory_jump_enabled = !config.jumps.empty();
    if (!config.jumps.empty()) {
        const auto& jump = config.jumps.front();
        g_start_factory_jump_host = jump.endpoint.host;
        g_start_factory_jump_port = jump.endpoint.port;
        g_start_factory_jump_user = jump.endpoint.user;
        g_start_factory_jump_password = jump.auth.password;
        const auto& jump_proxies = jump.endpoint.proxy_chain.proxies;
        g_start_factory_jump_proxy_type =
            jump_proxies.empty()
                ? 0
                : static_cast<int>(jump_proxies.front().type);
        if (!jump_proxies.empty()) {
            g_start_factory_jump_proxy_host = jump_proxies.front().host;
            g_start_factory_jump_proxy_port = jump_proxies.front().port;
            g_start_factory_jump_proxy_user = jump_proxies.front().username;
            g_start_factory_jump_proxy_password = jump_proxies.front().password;
        }
        g_start_factory_jump_verifier =
            static_cast<bool>(jump.endpoint.host_key_verifier);
    }
    const auto& target_proxies = config.endpoint.proxy_chain.proxies;
    g_start_factory_target_proxy_type =
        target_proxies.empty() ? 0
                               : static_cast<int>(target_proxies.front().type);
    g_start_factory_target_verifier =
        static_cast<bool>(config.endpoint.host_key_verifier);
    StartedChainSnapshot chain_snapshot;
    chain_snapshot.target_host = config.endpoint.host;
    chain_snapshot.jump_count = config.jumps.size();
    chain_snapshot.first_jump_proxy_count =
        config.jumps.empty()
            ? 0
            : config.jumps.front().endpoint.proxy_chain.proxies.size();
    chain_snapshot.target_proxy_count =
        config.endpoint.proxy_chain.proxies.size();
    chain_snapshot.jump_verifier =
        !config.jumps.empty() &&
        static_cast<bool>(config.jumps.front().endpoint.host_key_verifier);
    chain_snapshot.target_verifier =
        static_cast<bool>(config.endpoint.host_key_verifier);
    if (!config.jumps.empty()) {
        chain_snapshot.first_jump_host = config.jumps.front().endpoint.host;
    }
    g_start_factory_chains.push_back(std::move(chain_snapshot));
    if (g_fail_worker_create) {
        g_fail_worker_create = false;
        g_start_factory_worker = nullptr;
        return nullptr;
    }
    auto worker = std::make_unique<FakeSessionWorker>(observer);
    if (g_fail_next_start) {
        g_fail_next_start = false;
        worker->FailNextStart();
    }
    g_start_factory_worker = worker.get();
    return worker;
}

class FakeClipboard final : public sutty::Clipboard {
public:
    sutty::ClipboardReadResult ReadText(HWND owner, std::wstring* text,
                                        std::wstring* error,
                                        std::size_t max_chars) override {
        ++read_calls_;
        read_owner_ = owner;
        last_read_max_chars_ = max_chars;
        last_read_too_large_ = false;
        if (text != nullptr) {
            text->clear();
        }
        if (read_fail_) {
            read_fail_ = false;
            if (error != nullptr) {
                *error = L"fake clipboard read failure";
            }
            return sutty::ClipboardReadResult::kUnavailable;
        }
        if (read_text_.size() > max_chars) {
            last_read_too_large_ = true;
            if (error != nullptr) {
                *error = L"fake clipboard text too large";
            }
            return sutty::ClipboardReadResult::kTooLarge;
        }
        if (text != nullptr) {
            *text = read_text_;
        }
        if (error != nullptr) {
            error->clear();
        }
        return sutty::ClipboardReadResult::kOk;
    }

    bool WriteText(HWND owner, std::wstring_view text,
                   std::wstring* error) override {
        ++write_calls_;
        owner_ = owner;
        writes_.emplace_back(text);
        if (fail_next_) {
            fail_next_ = false;
            if (error != nullptr) {
                *error = L"fake clipboard failure";
            }
            return false;
        }
        if (error != nullptr) {
            error->clear();
        }
        return true;
    }

    void SetReadText(std::wstring text) {
        read_text_ = std::move(text);
        read_fail_ = false;
    }

    void FailNextRead() noexcept { read_fail_ = true; }
    void FailNextWrite() noexcept { fail_next_ = true; }

    unsigned read_calls() const noexcept { return read_calls_; }
    HWND read_owner() const noexcept { return read_owner_; }
    std::size_t last_read_max_chars() const noexcept {
        return last_read_max_chars_;
    }
    bool last_read_too_large() const noexcept { return last_read_too_large_; }
    unsigned write_calls() const noexcept { return write_calls_; }
    HWND owner() const noexcept { return owner_; }
    const std::wstring& last_text() const noexcept {
        static const std::wstring kEmpty;
        return writes_.empty() ? kEmpty : writes_.back();
    }

private:
    unsigned read_calls_ = 0;
    HWND read_owner_ = nullptr;
    std::size_t last_read_max_chars_ = 0;
    bool last_read_too_large_ = false;
    std::wstring read_text_;
    bool read_fail_ = false;
    unsigned write_calls_ = 0;
    HWND owner_ = nullptr;
    bool fail_next_ = false;
    std::vector<std::wstring> writes_;
};

std::shared_ptr<FrameSnapshot> MakeFrame(
    unsigned columns,
    unsigned rows,
    std::uint64_t generation,
    bool alt_screen,
    int scroll_offset,
    int scroll_max_offset,
    wchar_t marker) {
    auto frame = std::make_shared<FrameSnapshot>();
    frame->generation = generation;
    frame->scroll_max_offset = scroll_max_offset;
    frame->screen.rows = rows;
    frame->screen.cols = columns;
    frame->screen.alt_screen = alt_screen;
    frame->screen.scroll_offset = scroll_offset;
    frame->screen.cursor.row = 0;
    frame->screen.cursor.column = 0;
    frame->screen.cursor.visible = true;
    frame->screen.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        frame->screen.lines[row].cells.resize(columns);
        frame->screen.lines[row].line_id = 1000u + row;
        if (row == 0 && columns > 0) {
            frame->screen.lines[row].cells[0].cluster.assign(1, marker);
            frame->screen.lines[row].cells[0].width_cells = 1;
        }
    }
    frame->damage.full = true;
    return frame;
}

std::shared_ptr<FrameSnapshot> MakeSelectionFrame(
    unsigned columns,
    unsigned rows,
    std::uint64_t generation,
    std::uint64_t first_line,
    bool alt_screen = false) {
    auto frame = MakeFrame(
        columns, rows, generation, alt_screen, 0, 0, L'S');
    for (unsigned row = 0; row < rows; ++row) {
        frame->screen.lines[row].line_id =
            alt_screen ? 0 : first_line + row;
    }
    return frame;
}

bool SpanIs(
    const sutty::AppWindow& window,
    std::size_t index,
    unsigned row,
    unsigned first_column,
    unsigned column_count) {
    const auto& spans = window.selection_spans_for_testing();
    return index < spans.size() && spans[index].row == row &&
           spans[index].first_column == first_column &&
           spans[index].column_count == column_count;
}

int CellCenterX(const sutty::AppWindow& window, unsigned column) {
    return static_cast<int>(window.grid_origin_x()) +
           static_cast<int>((column * 2u + 1u) * window.grid_cell_width() / 2u);
}

int CellCenterY(const sutty::AppWindow& window, unsigned row) {
    return static_cast<int>(window.grid_origin_y()) +
           static_cast<int>((row * 2u + 1u) * window.grid_cell_height() / 2u);
}

bool HasMarker(const sutty::AppWindow& window, wchar_t marker) {
    const auto& snapshot = window.text_snapshot_for_testing();
    return !snapshot.rows.empty() && !snapshot.rows[0].cells.empty() &&
           snapshot.rows[0].cells[0].cluster == std::wstring(1, marker);
}

bool HasInput(const FakeSessionWorker& worker, const std::string& expected) {
    for (const std::string& input : worker.inputs()) {
        if (input == expected) {
            return true;
        }
    }
    return false;
}

bool HasKey(const FakeSessionWorker& worker, sutty::terminal::Key expected) {
    for (const auto& key : worker.key_events()) {
        if (key.key == expected) {
            return true;
        }
    }
    return false;
}

bool ContainsText(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
}

HMENU FindCommandMenu(HMENU root, sutty::CommandId command) {
    if (root == nullptr) {
        return nullptr;
    }
    const int count = GetMenuItemCount(root);
    for (int index = 0; index < count; ++index) {
        HMENU submenu = GetSubMenu(root, index);
        if (submenu == nullptr) {
            continue;
        }
        if (GetMenuState(
                submenu, static_cast<UINT>(command), MF_BYCOMMAND) !=
            0xFFFFFFFFu) {
            return submenu;
        }
    }
    return nullptr;
}

bool EditCopyEnabled(const sutty::AppWindow& window) {
    HMENU menu = FindCommandMenu(window.menu(), sutty::CommandId::kEditCopy);
    if (menu == nullptr) {
        return false;
    }
    const UINT state = GetMenuState(
        menu, static_cast<UINT>(sutty::CommandId::kEditCopy), MF_BYCOMMAND);
    return state != 0xFFFFFFFFu && (state & MF_GRAYED) == 0;
}

bool RangeIs(const sutty::terminal::TextRange& range,
             std::uint64_t start_line,
             unsigned start_column,
             std::uint64_t end_line,
             unsigned end_column) {
    return range.start.line_id == start_line &&
           range.start.column == start_column &&
           range.end.line_id == end_line &&
           range.end.column == end_column;
}

bool EditPasteEnabled(const sutty::AppWindow& window) {
    HMENU menu = FindCommandMenu(window.menu(), sutty::CommandId::kEditPaste);
    if (menu == nullptr) {
        return false;
    }
    const UINT state = GetMenuState(
        menu, static_cast<UINT>(sutty::CommandId::kEditPaste), MF_BYCOMMAND);
    return state != 0xFFFFFFFFu && (state & MF_GRAYED) == 0;
}

bool FileNewEnabled(const sutty::AppWindow& window) {
    HMENU menu = FindCommandMenu(window.menu(), sutty::CommandId::kFileNewSession);
    if (menu == nullptr) {
        return false;
    }
    const UINT state = GetMenuState(
        menu,
        static_cast<UINT>(sutty::CommandId::kFileNewSession),
        MF_BYCOMMAND);
    return state != 0xFFFFFFFFu && (state & MF_GRAYED) == 0;
}

bool SendEditAccelerator(sutty::AppWindow& window, WPARAM key) {
    HACCEL accelerator = window.accelerator_for_testing();
    if (accelerator == nullptr) {
        return false;
    }

    BYTE old_state[256] = {};
    if (GetKeyboardState(old_state) == FALSE) {
        return false;
    }
    BYTE down_state[256] = {};
    std::memcpy(down_state, old_state, sizeof(down_state));
    down_state[VK_CONTROL] = 0x80;
    down_state[VK_SHIFT] = 0x80;
    if (SetKeyboardState(down_state) == FALSE) {
        return false;
    }

    MSG message{};
    message.hwnd = window.hwnd();
    message.message = WM_KEYDOWN;
    message.wParam = key;
    message.lParam = 1;
    const int translated = TranslateAcceleratorW(
        window.hwnd(), accelerator, &message);
    SetKeyboardState(old_state);
    return translated != 0;
}

bool SendCopyAccelerator(sutty::AppWindow& window) {
    return SendEditAccelerator(window, 'C');
}

bool SendPasteAccelerator(sutty::AppWindow& window) {
    return SendEditAccelerator(window, 'V');
}

std::vector<ACCEL> ReadAccelerators(HACCEL accelerator) {
    if (accelerator == nullptr) {
        return {};
    }
    const int count = CopyAcceleratorTableW(accelerator, nullptr, 0);
    if (count <= 0) {
        return {};
    }
    std::vector<ACCEL> entries(static_cast<std::size_t>(count));
    if (CopyAcceleratorTableW(accelerator, entries.data(), count) != count) {
        return {};
    }
    return entries;
}

bool HasAccelerator(const std::vector<ACCEL>& entries,
                    sutty::CommandId command,
                    BYTE modifiers,
                    WORD key) {
    for (const ACCEL& entry : entries) {
        if (entry.cmd == static_cast<WORD>(command) && entry.key == key &&
            entry.fVirt == static_cast<BYTE>(FVIRTKEY | FNOINVERT | modifiers)) {
            return true;
        }
    }
    return false;
}

std::wstring MenuTextForCommand(const sutty::AppWindow& window,
                                sutty::CommandId command) {
    HMENU menu = FindCommandMenu(window.menu(), command);
    if (menu == nullptr) {
        return {};
    }
    wchar_t buffer[256] = {};
    if (GetMenuStringW(
            menu,
            static_cast<UINT>(command),
            buffer,
            256,
            MF_BYCOMMAND) == 0) {
        return {};
    }
    return buffer;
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

void SendWheel(HWND hwnd, int delta, bool control = false) {
    const WPARAM key_state = control ? MK_CONTROL : 0;
    // P2-01b-5b: WM_MOUSEWHEEL carries screen coordinates. Keep the established
    // terminal-scroll tests over the canvas so they do not accidentally target
    // the new tab-strip wheel path.
    RECT client{};
    POINT point{0, 0};
    if (GetClientRect(hwnd, &client) != FALSE) {
        point.x = (client.left + client.right) / 2;
        point.y = (client.top + client.bottom) / 2;
        ClientToScreen(hwnd, &point);
    }
    SendMessageW(
        hwnd,
        WM_MOUSEWHEEL,
        MAKEWPARAM(key_state, static_cast<WORD>(delta)),
        MAKELPARAM(point.x, point.y));
}

void SendTabStripWheel(HWND hwnd, int delta, bool horizontal = false) {
    RECT strip{};
    if (GetClientRect(hwnd, &strip) == FALSE) {
        return;
    }
    POINT point{strip.right / 2, strip.top + 10};
    ClientToScreen(hwnd, &point);
    const UINT message = horizontal ? WM_MOUSEHWHEEL : WM_MOUSEWHEEL;
    SendMessageW(
        hwnd, message,
        MAKEWPARAM(0, static_cast<WORD>(delta)),
        MAKELPARAM(point.x, point.y));
}

void SendMouseDown(HWND hwnd, int x, int y) {
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
}

void SendShiftMouseDown(sutty::AppWindow& window, int x, int y) {
    window.SetSessionModifiersForTesting(true, false);
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
    window.ClearSessionModifiersForTesting();
}

void SendMouseMove(HWND hwnd, int x, int y) {
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(x, y));
}

void SendMouseUp(HWND hwnd, int x, int y) {
    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
}

void SendKey(
    sutty::AppWindow& window,
    WPARAM key,
    bool shift = false,
    bool control = false) {
    window.SetSessionModifiersForTesting(shift, control);
    SendMessageW(window.hwnd(), WM_KEYDOWN, key, 0);
    window.ClearSessionModifiersForTesting();
}

bool LastRequestIs(const FakeSessionWorker& worker, int expected) {
    const std::vector<int> requests = worker.scroll_requests();
    return !requests.empty() && requests.back() == expected;
}

bool RunClipboardWin32Contract() {
    sutty::Win32Clipboard clipboard;

    std::wstring error = L"sentinel";
    const bool null_output_rejected =
        clipboard.ReadText(nullptr, nullptr, &error, 64u * 1024u) ==
            sutty::ClipboardReadResult::kUnavailable &&
        error == L"clipboard text output missing";
    const bool null_error_safe =
        clipboard.ReadText(nullptr, nullptr, nullptr, 64u * 1024u) ==
        sutty::ClipboardReadResult::kUnavailable;

    error = L"sentinel";
    const bool embedded_nul_rejected =
        !clipboard.WriteText(nullptr, std::wstring_view(L"a\0b", 3), &error) &&
        error == L"clipboard text contains NUL";

    const auto make_block = [](std::wstring_view value) -> HGLOBAL {
        const std::size_t chars = value.size() + 1;
        HGLOBAL block =
            GlobalAlloc(GMEM_MOVEABLE, chars * sizeof(wchar_t));
        if (block == nullptr) {
            return nullptr;
        }
        void* raw = GlobalLock(block);
        if (raw == nullptr) {
            GlobalFree(block);
            return nullptr;
        }
        auto* destination = static_cast<wchar_t*>(raw);
        if (!value.empty()) {
            std::memcpy(destination, value.data(),
                        value.size() * sizeof(wchar_t));
        }
        destination[value.size()] = L'\0';
        GlobalUnlock(block);
        return block;
    };

    const auto read_block = [](HGLOBAL block, std::size_t max_chars,
                               std::wstring* text, std::wstring* read_error) {
        return sutty::Win32Clipboard::ReadTextFromGlobalForTesting(
            block, max_chars, text, read_error);
    };

    std::wstring text;
    error.clear();
    HGLOBAL exact_block = make_block(L"abc");
    const bool bounded_exact =
        exact_block != nullptr &&
        read_block(exact_block, 3, &text, &error) ==
            sutty::ClipboardReadResult::kOk &&
        text == L"abc";
    if (exact_block != nullptr) {
        GlobalFree(exact_block);
    }

    text = L"sentinel";
    error.clear();
    HGLOBAL oversized_block = make_block(L"abcd");
    const auto oversized_result =
        oversized_block != nullptr
            ? read_block(oversized_block, 3, &text, &error)
            : sutty::ClipboardReadResult::kUnavailable;
    const bool bounded_oversized =
        oversized_block != nullptr &&
        oversized_result == sutty::ClipboardReadResult::kTooLarge &&
        text.empty() && error == L"clipboard text too large";
    if (oversized_block != nullptr) {
        GlobalFree(oversized_block);
    }

    text = L"sentinel";
    error.clear();
    HGLOBAL zero_limit_block = make_block(L"a");
    const bool zero_limit_rejected =
        zero_limit_block != nullptr &&
        read_block(zero_limit_block, 0, &text, &error) ==
            sutty::ClipboardReadResult::kTooLarge &&
        text.empty();
    if (zero_limit_block != nullptr) {
        GlobalFree(zero_limit_block);
    }

    text = L"sentinel";
    error.clear();
    HGLOBAL empty_block = make_block(L"");
    const bool empty_block_accepted =
        empty_block != nullptr &&
        read_block(empty_block, 0, &text, &error) ==
            sutty::ClipboardReadResult::kOk &&
        text.empty();
    if (empty_block != nullptr) {
        GlobalFree(empty_block);
    }

    text = L"sentinel";
    error = L"sentinel";
    const bool null_handle_rejected =
        read_block(nullptr, 3, &text, &error) ==
            sutty::ClipboardReadResult::kUnavailable &&
        text.empty() && error == L"clipboard text unavailable";

    return null_output_rejected && null_error_safe && embedded_nul_rejected &&
           bounded_exact && bounded_oversized && zero_limit_rejected &&
           empty_block_accepted && null_handle_rejected;
}
bool RunReadOnlyCopyContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    FakeClipboard* clipboard = clipboard_owner.get();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();

    auto fake_owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* fake = fake_owner.get();
    window.AdoptSessionWorkerForTesting(std::move(fake_owner));
    if (!fake->Start(nullptr)) {
        return false;
    }

    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();
    fake->PushFrame(MakeSelectionFrame(columns, rows, 40, 7000));
    PumpMessages(window.hwnd());
    fake->SetCopyText("S");

    // Plain left click on the active shell line now positions the remote
    // cursor, so selection fixtures use a short drag.
    SendMouseDown(
        window.hwnd(), CellCenterX(window, 0), CellCenterY(window, 0));
    SendMouseMove(
        window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseUp(
        window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    const bool selection_ready =
        window.has_selection_for_testing() &&
        window.selection_anchor_for_testing().line_id == 7000;
    const unsigned writes_before_running = clipboard->write_calls();
    const bool running_copy =
        SendCopyAccelerator(window) &&
        clipboard->write_calls() == writes_before_running + 1 &&
        clipboard->last_text() == L"S" &&
        fake->copy_ranges().size() == 1;

    // Move the accepted frame to a new absolute line window while the selection
    // still points at an older line: this is the scrollback shape that must fail
    // without appending a partial copy.
    fake->PushFrame(MakeSelectionFrame(columns, rows, 41, 7100));
    PumpMessages(window.hwnd());
    const bool historical_selection =
        window.has_selection_for_testing() &&
        window.selection_anchor_for_testing().line_id == 7000;

    // Stage a pending byte and a retry timer, then deliver a terminal status.
    // Read-only teardown must drop both instead of retrying into a dead worker.
    fake->FailNextInput();
    SendMessageW(window.hwnd(), WM_CHAR, 'Q', 0);
    PumpMessages(window.hwnd());
    const bool pending_staged =
        window.pending_input_for_testing() == "Q" &&
        window.input_retry_timer_active_for_testing();

    fake->FailSession(SessionEndReason::kTransportLost);
    PumpMessages(window.hwnd());
    const bool read_only =
        window.session_read_only_for_testing() &&
        !window.cursor_visible_for_testing() &&
        window.pending_input_for_testing().empty() &&
        !window.input_retry_timer_active_for_testing();
    const bool selection_survived = window.has_selection_for_testing();

    const unsigned writes_before_outside = clipboard->write_calls();
    const std::size_t copies_before_outside = fake->copy_ranges().size();
    const bool outside_copy = SendCopyAccelerator(window);
    const bool outside_status =
        window.status_text_for_testing() ==
            L"STATUS: copy failed: selection is outside the visible screen";
    const bool outside_no_worker =
        fake->copy_ranges().size() == copies_before_outside;
    const bool outside_no_write =
        clipboard->write_calls() == writes_before_outside;
    const bool outside_kept_selection = window.has_selection_for_testing();

    // A fresh selection on the retained last frame is still copyable in
    // read-only mode and must not touch the stopped worker.
    SendMouseDown(
        window.hwnd(), CellCenterX(window, 0), CellCenterY(window, 0));
    SendMouseMove(
        window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseUp(
        window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    const bool readonly_selection =
        window.has_selection_for_testing() &&
        window.selection_anchor_for_testing().line_id == 7100 &&
        EditCopyEnabled(window);
    const unsigned writes_before_readonly = clipboard->write_calls();
    const std::size_t copies_before_readonly = fake->copy_ranges().size();
    const bool readonly_copy =
        SendCopyAccelerator(window) &&
        clipboard->write_calls() == writes_before_readonly + 1 &&
        clipboard->last_text() == L"S" &&
        fake->copy_ranges().size() == copies_before_readonly;
    const bool paste_disabled = !EditPasteEnabled(window);

    return selection_ready && running_copy && historical_selection &&
           pending_staged && read_only && selection_survived && outside_copy &&
           outside_status && outside_no_worker && outside_no_write &&
           outside_kept_selection && readonly_selection && readonly_copy &&
           paste_disabled;
}

bool RunReadOnlyAltContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();

    auto fake_owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* fake = fake_owner.get();
    window.AdoptSessionWorkerForTesting(std::move(fake_owner));
    if (!fake->Start(nullptr)) {
        return false;
    }

    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();
    fake->PushFrame(MakeSelectionFrame(columns, rows, 50, 8000));
    PumpMessages(window.hwnd());
    SendMouseDown(
        window.hwnd(), CellCenterX(window, 0), CellCenterY(window, 0));
    SendMouseMove(
        window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseUp(
        window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    const bool primary_selected = window.has_selection_for_testing();

    fake->PushFrame(MakeSelectionFrame(columns, rows, 51, 0, true));
    PumpMessages(window.hwnd());
    const bool alt_cleared = !window.has_selection_for_testing();

    fake->FailSession(SessionEndReason::kTransportLost);
    PumpMessages(window.hwnd());
    const bool read_only =
        window.session_read_only_for_testing() &&
        !window.cursor_visible_for_testing();
    const bool alt_status =
        window.status_text_for_testing().find(
            L"copy unavailable on alt screen") != std::wstring::npos;

    SendMouseDown(
        window.hwnd(), CellCenterX(window, 0), CellCenterY(window, 0));
    SendMouseUp(
        window.hwnd(), CellCenterX(window, 0), CellCenterY(window, 0));
    const bool alt_no_selection = !window.has_selection_for_testing();

    return primary_selected && alt_cleared && read_only && alt_status &&
           alt_no_selection;
}

bool RunBlockSelectionContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    FakeClipboard* clipboard = clipboard_owner.get();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();

    auto fake_owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* fake = fake_owner.get();
    window.AdoptSessionWorkerForTesting(std::move(fake_owner));
    if (!fake->Start(nullptr)) {
        return false;
    }

    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();
    if (rows < 4 || columns < 8) {
        return false;
    }

    auto send_alt_mouse_down = [&window](int x, int y) {
        window.SetSessionModifiersForTesting(false, false, true);
        SendMessageW(
            window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
        window.ClearSessionModifiersForTesting();
    };

    // A plain drag stays linear; block mode must not leak across gestures.
    fake->PushFrame(MakeSelectionFrame(columns, rows, 60, 9000));
    PumpMessages(window.hwnd());
    SendMouseDown(window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseMove(window.hwnd(), CellCenterX(window, 3), CellCenterY(window, 2));
    SendMouseUp(window.hwnd(), CellCenterX(window, 3), CellCenterY(window, 2));
    const bool linear_spans =
        window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 3 &&
        SpanIs(window, 0, 0, 1, columns - 1) &&
        SpanIs(window, 1, 1, 0, columns) &&
        SpanIs(window, 2, 2, 0, 4);
    fake->SetCopyText("linear");
    const bool linear_copy =
        SendCopyAccelerator(window) && !fake->copy_ranges().empty() &&
        !fake->copy_ranges().back().rectangular &&
        RangeIs(fake->copy_ranges().back(), 9000, 1, 9002, 4) &&
        clipboard->last_text() == L"linear";

    // Remote mouse reporting is enabled on this frame. Alt+left drag must
    // still produce a local rectangular selection and forward one block range.
    auto mouse_frame = MakeSelectionFrame(columns, rows, 61, 9000);
    mouse_frame->screen.mouse_mode = 1;
    fake->PushFrame(std::move(mouse_frame));
    PumpMessages(window.hwnd());
    send_alt_mouse_down(CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseMove(window.hwnd(), CellCenterX(window, 4), CellCenterY(window, 2));
    SendMouseUp(window.hwnd(), CellCenterX(window, 4), CellCenterY(window, 2));
    const bool block_alt_drag =
        window.has_selection_for_testing() &&
        !window.selection_drag_active_for_testing() &&
        window.selection_anchor_for_testing().line_id == 9000 &&
        window.selection_anchor_for_testing().column == 1 &&
        window.selection_focus_for_testing().line_id == 9002 &&
        window.selection_focus_for_testing().column == 4 &&
        window.selection_span_count_for_testing() == 3 &&
        SpanIs(window, 0, 0, 1, 4) && SpanIs(window, 1, 1, 1, 4) &&
        SpanIs(window, 2, 2, 1, 4);
    fake->SetCopyText("block");
    const bool block_copy =
        SendCopyAccelerator(window) && !fake->copy_ranges().empty() &&
        fake->copy_ranges().back().rectangular &&
        RangeIs(fake->copy_ranges().back(), 9000, 1, 9002, 5) &&
        clipboard->last_text() == L"block";

    // Reverse dragging normalizes line and column bounds independently.
    send_alt_mouse_down(CellCenterX(window, 4), CellCenterY(window, 2));
    SendMouseMove(window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseUp(window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    const bool block_reverse =
        window.has_selection_for_testing() &&
        window.selection_anchor_for_testing().line_id == 9002 &&
        window.selection_anchor_for_testing().column == 4 &&
        window.selection_focus_for_testing().line_id == 9000 &&
        window.selection_focus_for_testing().column == 1 &&
        window.selection_span_count_for_testing() == 3 &&
        SpanIs(window, 0, 0, 1, 4) && SpanIs(window, 1, 1, 1, 4) &&
        SpanIs(window, 2, 2, 1, 4);

    // Shift+click extends the active block and keeps the rectangular mode.
    SendShiftMouseDown(window, CellCenterX(window, 2), CellCenterY(window, 1));
    SendMouseUp(window.hwnd(), CellCenterX(window, 2), CellCenterY(window, 1));
    const bool block_shift =
        window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 2 &&
        SpanIs(window, 0, 1, 2, 3) && SpanIs(window, 1, 2, 2, 3);
    fake->SetCopyText("shifted");
    const bool block_shift_copy =
        SendCopyAccelerator(window) && !fake->copy_ranges().empty() &&
        fake->copy_ranges().back().rectangular &&
        RangeIs(fake->copy_ranges().back(), 9001, 2, 9002, 5) &&
        clipboard->last_text() == L"shifted";

    // Alt+double-click press starts block mode instead of word selection.
    window.SetSessionModifiersForTesting(false, false, true);
    SendMessageW(
        window.hwnd(), WM_LBUTTONDBLCLK, MK_LBUTTON,
        MAKELPARAM(CellCenterX(window, 2), CellCenterY(window, 2)));
    window.ClearSessionModifiersForTesting();
    SendMouseMove(window.hwnd(), CellCenterX(window, 3), CellCenterY(window, 3));
    SendMouseUp(window.hwnd(), CellCenterX(window, 3), CellCenterY(window, 3));
    const bool block_double_click =
        window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 2 &&
        SpanIs(window, 0, 2, 2, 2) && SpanIs(window, 1, 3, 2, 2);
    fake->SetCopyText("dbl");
    const bool block_double_click_copy =
        SendCopyAccelerator(window) && !fake->copy_ranges().empty() &&
        fake->copy_ranges().back().rectangular &&
        RangeIs(fake->copy_ranges().back(), 9002, 2, 9003, 4) &&
        clipboard->last_text() == L"dbl";

    // A subsequent non-Alt drag resets the mode back to a linear selection.
    fake->PushFrame(MakeSelectionFrame(columns, rows, 62, 9000));
    PumpMessages(window.hwnd());
    SendMouseDown(window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseMove(window.hwnd(), CellCenterX(window, 3), CellCenterY(window, 2));
    SendMouseUp(window.hwnd(), CellCenterX(window, 3), CellCenterY(window, 2));
    fake->SetCopyText("reset");
    const bool block_reset =
        window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 3 &&
        SpanIs(window, 0, 0, 1, columns - 1) &&
        SpanIs(window, 1, 1, 0, columns) &&
        SpanIs(window, 2, 2, 0, 4) &&
        SendCopyAccelerator(window) && !fake->copy_ranges().empty() &&
        !fake->copy_ranges().back().rectangular &&
        RangeIs(fake->copy_ranges().back(), 9000, 1, 9002, 4) &&
        clipboard->last_text() == L"reset";

    // Read-only visible snapshot copy also honors a block range.
    auto readonly_frame = MakeSelectionFrame(columns, rows, 63, 9900);
    auto put = [&readonly_frame](unsigned row, unsigned column, wchar_t ch) {
        sutty::terminal::Cell& cell =
            readonly_frame->screen.lines[row].cells[column];
        cell.cluster.assign(1, ch);
        cell.width_cells = 1;
    };
    put(0, 1, L'a');
    put(0, 2, L'b');
    put(1, 1, L'd');
    put(1, 2, L'e');
    fake->PushFrame(std::move(readonly_frame));
    PumpMessages(window.hwnd());
    fake->FailSession(SessionEndReason::kTransportLost);
    PumpMessages(window.hwnd());
    send_alt_mouse_down(CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseMove(window.hwnd(), CellCenterX(window, 2), CellCenterY(window, 1));
    SendMouseUp(window.hwnd(), CellCenterX(window, 2), CellCenterY(window, 1));
    const std::size_t copies_before_readonly = fake->copy_ranges().size();
    const unsigned writes_before_readonly = clipboard->write_calls();
    const bool readonly_block =
        window.session_read_only_for_testing() &&
        window.has_selection_for_testing() &&
        SendCopyAccelerator(window) &&
        clipboard->write_calls() == writes_before_readonly + 1 &&
        clipboard->last_text() == L"ab\r\nde" &&
        fake->copy_ranges().size() == copies_before_readonly;

    const bool pass =
        linear_spans && linear_copy && block_alt_drag && block_copy &&
        block_reverse && block_shift && block_shift_copy &&
        block_double_click && block_double_click_copy && block_reset &&
        readonly_block;
    std::printf(
        "block_selection alt_drag=%d copy=%d reverse=%d shift=%d "
        "shift_copy=%d double_click=%d double_click_copy=%d reset=%d "
        "readonly=%d exit=%d\n",
        block_alt_drag ? 1 : 0, block_copy ? 1 : 0, block_reverse ? 1 : 0,
        block_shift ? 1 : 0, block_shift_copy ? 1 : 0,
        block_double_click ? 1 : 0, block_double_click_copy ? 1 : 0,
        block_reset ? 1 : 0, readonly_block ? 1 : 0, pass ? 0 : 1);
    return pass;
}

bool RunCommandCursorClickContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();

    auto fake_owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* fake = fake_owner.get();
    window.AdoptSessionWorkerForTesting(std::move(fake_owner));
    if (!fake->Start(nullptr)) {
        return false;
    }

    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();
    if (rows < 4 || columns < 12) {
        return false;
    }

    auto make_frame = [&](std::uint64_t generation,
                          std::uint64_t first_line) {
        auto frame = MakeSelectionFrame(columns, rows, generation, first_line);
        for (auto& line : frame->screen.lines) {
            for (auto& cell : line.cells) {
                cell.cluster = L" ";
                cell.width_cells = 1;
            }
            line.continuation = false;
        }
        frame->screen.mouse_mode = 0;
        frame->screen.cursor.visible = true;
        return frame;
    };
    auto put_text = [](FrameSnapshot& frame, unsigned row, unsigned column,
                       const wchar_t* text) {
        for (std::size_t i = 0; text[i] != L'\0'; ++i) {
            frame.screen.lines[row].cells[column + i].cluster =
                std::wstring(1, text[i]);
            frame.screen.lines[row].cells[column + i].width_cells = 1;
        }
    };
    auto alt_click = [&](int x, int y) {
        window.SetSessionModifiersForTesting(false, false, true);
        SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                     MAKELPARAM(x, y));
        window.ClearSessionModifiersForTesting();
        SendMessageW(window.hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(x, y));
    };
    auto plain_click = [&](int x, int y) {
        SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                     MAKELPARAM(x, y));
        SendMessageW(window.hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(x, y));
    };
    auto keys_are = [&](sutty::terminal::Key expected, std::size_t count) {
        const auto events = fake->key_events();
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

    // RC-06-1: these cursor-click cases use synthetic frames whose screen
    // cursor does not correspond to any tracked shell command line. Mark that
    // line unknown once (Insert is still an untrackable editing key) so the
    // clicks exercise raw arrow-key counting; tracked click positioning is
    // covered by TestClickCursorTracking in app_window_history_test.
    SendKey(window, VK_INSERT);
    fake->ClearKeyEvents();

    // Plain left click: Left moves to before the clicked character; Right
    // moves to before the character after the insertion point.
    auto single = make_frame(70, 9100);
    put_text(*single, 0, 2, L"abcdef");
    single->screen.cursor.row = 0;
    single->screen.cursor.column = 4;
    fake->PushFrame(std::move(single));
    PumpMessages(window.hwnd());
    fake->ClearKeyEvents();
    plain_click(CellCenterX(window, 2), CellCenterY(window, 0));
    const bool single_left =
        keys_are(sutty::terminal::Key::kLeft, 2) &&
        !window.has_selection_for_testing() &&
        !window.selection_drag_active_for_testing();

    fake->ClearKeyEvents();
    alt_click(CellCenterX(window, 2), CellCenterY(window, 0));
    const bool alt_click_still_positions =
        keys_are(sutty::terminal::Key::kLeft, 2) &&
        !window.has_selection_for_testing();

    fake->ClearKeyEvents();
    plain_click(CellCenterX(window, 5), CellCenterY(window, 0));
    const bool single_right =
        keys_are(sutty::terminal::Key::kRight, 1) &&
        !window.has_selection_for_testing();

    // Wide glyph: the tail cell is not a character, so it must not add an
    // extra arrow press.
    auto wide = make_frame(71, 9200);
    put_text(*wide, 0, 2, L"a");
    wide->screen.lines[0].cells[3].cluster = L"中";
    wide->screen.lines[0].cells[3].width_cells = 2;
    wide->screen.lines[0].cells[4].width_cells = 0;
    put_text(*wide, 0, 5, L"b");
    wide->screen.cursor.row = 0;
    wide->screen.cursor.column = 5;
    fake->PushFrame(std::move(wide));
    PumpMessages(window.hwnd());
    fake->ClearKeyEvents();
    plain_click(CellCenterX(window, 3), CellCenterY(window, 0));
    const bool wide_skip_tail = keys_are(sutty::terminal::Key::kLeft, 1);

    // Soft wrap: row 0 -> row 1 is one logical command. Target is row 0 col
    // columns-2; cursor is row 1 col 3. Left count = 2 + 3 = 5.
    auto wrapped = make_frame(72, 9300);
    put_text(*wrapped, 0, 0, L"aaaaaaaa");
    put_text(*wrapped, 1, 0, L"bbbb");
    wrapped->screen.lines[1].continuation = true;
    wrapped->screen.cursor.row = 1;
    wrapped->screen.cursor.column = 3;
    fake->PushFrame(std::move(wrapped));
    PumpMessages(window.hwnd());
    fake->ClearKeyEvents();
    plain_click(CellCenterX(window, columns - 2), CellCenterY(window, 0));
    const bool soft_wrap_cross_row =
        keys_are(sutty::terminal::Key::kLeft, 5) &&
        !window.has_selection_for_testing();

    // Alt+drag starting on the wrapped command line still produces a block
    // selection and sends no arrow keys.
    fake->ClearKeyEvents();
    window.SetSessionModifiersForTesting(false, false, true);
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(CellCenterX(window, 1), CellCenterY(window, 1)));
    window.ClearSessionModifiersForTesting();
    SendMouseMove(window.hwnd(), CellCenterX(window, 2), CellCenterY(window, 0));
    SendMouseUp(window.hwnd(), CellCenterX(window, 2), CellCenterY(window, 0));
    const bool alt_drag_kept = fake->key_events().empty() &&
                               window.has_selection_for_testing();

    // Plain drag stays a linear selection and sends no arrows. Shift+click
    // extends it without moving the remote cursor.
    auto linear = make_frame(73, 9350);
    put_text(*linear, 0, 1, L"abcdef");
    linear->screen.cursor.row = 0;
    linear->screen.cursor.column = 4;
    fake->PushFrame(std::move(linear));
    PumpMessages(window.hwnd());
    fake->ClearKeyEvents();
    SendMouseDown(window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseMove(window.hwnd(), CellCenterX(window, 3), CellCenterY(window, 0));
    SendMouseUp(window.hwnd(), CellCenterX(window, 3), CellCenterY(window, 0));
    const bool plain_drag_selects =
        fake->key_events().empty() && window.has_selection_for_testing() &&
        window.selection_focus_for_testing().column == 3 &&
        !window.selection_drag_active_for_testing();
    fake->ClearKeyEvents();
    SendShiftMouseDown(window, CellCenterX(window, 5), CellCenterY(window, 0));
    SendMouseUp(window.hwnd(), CellCenterX(window, 5), CellCenterY(window, 0));
    const bool shift_click_extends =
        fake->key_events().empty() && window.has_selection_for_testing() &&
        window.selection_focus_for_testing().column == 5;

    // Editor click chain: first click moves the cursor, double-click selects a
    // word, and the third click selects the line without extra arrow keys.
    auto word = make_frame(74, 9360);
    put_text(*word, 0, 1, L"foo bar");
    word->screen.cursor.row = 0;
    word->screen.cursor.column = 3;
    fake->PushFrame(std::move(word));
    PumpMessages(window.hwnd());
    fake->ClearKeyEvents();
    plain_click(CellCenterX(window, 1), CellCenterY(window, 0));
    SendMessageW(window.hwnd(), WM_LBUTTONDBLCLK, MK_LBUTTON,
                 MAKELPARAM(CellCenterX(window, 1), CellCenterY(window, 0)));
    SendMouseUp(window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    const bool word_select_after_move =
        keys_are(sutty::terminal::Key::kLeft, 2) &&
        window.has_selection_for_testing() &&
        !window.selection_drag_active_for_testing();
    SendMouseDown(window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseUp(window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    const bool line_select_after_word =
        keys_are(sutty::terminal::Key::kLeft, 2) &&
        window.has_selection_for_testing() &&
        window.selection_focus_for_testing().column == columns - 1;

    // Hard newline rows are not continuation rows. A click on another hard
    // line must be rejected (no arrows) and leave the old block fallback.
    auto multiline = make_frame(75, 9400);
    put_text(*multiline, 0, 2, L"echo first");
    put_text(*multiline, 1, 2, L"echo second");
    multiline->screen.cursor.row = 1;
    multiline->screen.cursor.column = 4;
    fake->PushFrame(std::move(multiline));
    PumpMessages(window.hwnd());
    fake->ClearKeyEvents();
    plain_click(CellCenterX(window, 3), CellCenterY(window, 0));
    const bool hard_multiline_rejected = fake->key_events().empty();

    // Scrolled-back view is history, not the active shell edit line.
    auto scrolled = make_frame(76, 9500);
    put_text(*scrolled, 0, 2, L"abc");
    scrolled->screen.cursor.row = 0;
    scrolled->screen.cursor.column = 2;
    scrolled->screen.scroll_offset = 1;
    scrolled->scroll_max_offset = 3;
    fake->PushFrame(std::move(scrolled));
    PumpMessages(window.hwnd());
    fake->ClearKeyEvents();
    plain_click(CellCenterX(window, 3), CellCenterY(window, 0));
    const bool scrolled_rejected = fake->key_events().empty();

    const bool pass =
        single_left && alt_click_still_positions && single_right &&
        wide_skip_tail && soft_wrap_cross_row && alt_drag_kept &&
        plain_drag_selects && shift_click_extends && word_select_after_move &&
        line_select_after_word && hard_multiline_rejected &&
        scrolled_rejected;
    std::printf(
        "command_cursor_click single_left=%d single_right=%d alt_click=%d "
        "wide=%d wrap=%d alt_drag=%d drag=%d shift=%d word=%d line=%d "
        "multiline_reject=%d scroll_reject=%d exit=%d\n",
        single_left ? 1 : 0, single_right ? 1 : 0,
        alt_click_still_positions ? 1 : 0, wide_skip_tail ? 1 : 0,
        soft_wrap_cross_row ? 1 : 0, alt_drag_kept ? 1 : 0,
        plain_drag_selects ? 1 : 0, shift_click_extends ? 1 : 0,
        word_select_after_move ? 1 : 0, line_select_after_word ? 1 : 0,
        hard_multiline_rejected ? 1 : 0, scrolled_rejected ? 1 : 0,
        pass ? 0 : 1);
    return pass;
}

bool RunInputScrollFollowContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();

    auto fake_owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* fake = fake_owner.get();
    window.AdoptSessionWorkerForTesting(std::move(fake_owner));
    if (!fake->Start(nullptr)) {
        return false;
    }

    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();
    fake->PushFrame(MakeFrame(columns, rows, 1, false, 0, 20, L'A'));
    PumpMessages(window.hwnd());

    auto scroll_up_and_confirm = [&](unsigned generation, wchar_t marker) {
        SendWheel(window.hwnd(), WHEEL_DELTA);
        fake->PushFrame(
            MakeFrame(columns, rows, generation, false, 3, 20, marker));
        PumpMessages(window.hwnd());
        return window.scroll_target_offset_for_testing() == 3 &&
               !window.scroll_target_pending_for_testing();
    };

    // Printable typing returns to the live input line and still reaches the
    // shell.
    const bool scrolled_for_char = scroll_up_and_confirm(2, L'B');
    const std::size_t requests_before_char = fake->scroll_requests().size();
    const std::size_t inputs_before_char = fake->inputs().size();
    SendMessageW(window.hwnd(), WM_CHAR, L'a', 1);
    const bool char_requested =
        fake->scroll_requests().size() == requests_before_char + 1 &&
        LastRequestIs(*fake, 0) &&
        window.scroll_target_offset_for_testing() == 0 &&
        window.scroll_target_pending_for_testing() &&
        fake->inputs().size() == inputs_before_char + 1 &&
        fake->inputs().back() == "a";
    fake->PushFrame(MakeFrame(columns, rows, 3, false, 0, 20, L'C'));
    PumpMessages(window.hwnd());
    const bool char_follow =
        scrolled_for_char && char_requested &&
        !window.scroll_target_pending_for_testing() &&
        window.scroll_target_offset_for_testing() == 0;

    // A mapped terminal key (Left arrow) follows the same snap rule and keeps
    // its key event.
    const bool scrolled_for_key = scroll_up_and_confirm(4, L'D');
    const std::size_t requests_before_key = fake->scroll_requests().size();
    const std::size_t keys_before_key = fake->key_events().size();
    SendKey(window, VK_LEFT);
    const bool key_requested =
        fake->scroll_requests().size() == requests_before_key + 1 &&
        LastRequestIs(*fake, 0) &&
        window.scroll_target_offset_for_testing() == 0 &&
        window.scroll_target_pending_for_testing() &&
        fake->key_events().size() == keys_before_key + 1 &&
        fake->key_events().back().key == sutty::terminal::Key::kLeft;
    fake->PushFrame(MakeFrame(columns, rows, 5, false, 0, 20, L'E'));
    PumpMessages(window.hwnd());
    const bool key_follow =
        scrolled_for_key && key_requested &&
        !window.scroll_target_pending_for_testing() &&
        window.scroll_target_offset_for_testing() == 0;

    // Enter also returns to the live input line.
    const bool scrolled_for_enter = scroll_up_and_confirm(6, L'F');
    const std::size_t inputs_before_enter = fake->inputs().size();
    SendMessageW(window.hwnd(), WM_CHAR, L'\r', 1);
    const bool enter_requested =
        LastRequestIs(*fake, 0) &&
        window.scroll_target_offset_for_testing() == 0 &&
        window.scroll_target_pending_for_testing() &&
        fake->inputs().size() == inputs_before_enter + 1 &&
        fake->inputs().back() == "\r";
    fake->PushFrame(MakeFrame(columns, rows, 7, false, 0, 20, L'G'));
    PumpMessages(window.hwnd());
    const bool enter_follow =
        scrolled_for_enter && enter_requested &&
        !window.scroll_target_pending_for_testing() &&
        window.scroll_target_offset_for_testing() == 0;

    // Typing at the bottom must not manufacture another scroll request.
    const std::size_t requests_before_bottom =
        fake->scroll_requests().size();
    const std::size_t inputs_before_bottom = fake->inputs().size();
    SendMessageW(window.hwnd(), WM_CHAR, L'b', 1);
    const bool bottom_no_scroll =
        fake->scroll_requests().size() == requests_before_bottom &&
        fake->inputs().size() == inputs_before_bottom + 1 &&
        fake->inputs().back() == "b" &&
        window.scroll_target_offset_for_testing() == 0 &&
        !window.scroll_target_pending_for_testing();

    const bool pass = char_follow && key_follow && enter_follow &&
                      bottom_no_scroll;
    std::printf(
        "input_scroll_follow char=%d key=%d enter=%d bottom_no_scroll=%d "
        "exit=%d\n",
        char_follow ? 1 : 0, key_follow ? 1 : 0, enter_follow ? 1 : 0,
        bottom_no_scroll ? 1 : 0, pass ? 0 : 1);
    return pass;
}

}  // namespace

bool RunNotificationRouteContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();

    // Active tab and a second worker that owns its own observer/tab id. The
    // second worker must be able to publish without waking the active one.
    sutty::SessionTab& active = window.PrepareSessionTabForTesting(101);
    auto active_owner = std::make_unique<FakeSessionWorker>(&active);
    FakeSessionWorker* active_worker = active_owner.get();
    window.AdoptSessionWorkerForTesting(std::move(active_owner));
    if (!active_worker->Start(nullptr)) {
        return false;
    }
    PumpMessages(window.hwnd());

    sutty::SessionTab other;
    other.id = 202;
    other.SetNotifyTarget(window.hwnd());
    FakeSessionWorker other_worker(&other);
    if (!other_worker.Start(nullptr)) {
        return false;
    }

    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();
    other_worker.PushFrame(
        MakeFrame(columns, rows, 9, false, 0, 40, L'B'));
    PumpMessages(window.hwnd());
    const bool foreign_ignored =
        window.session_frame_generation_for_testing() == 0 &&
        !window.has_screen_snapshot_for_testing();

    // A queued notification with no live tab id must also be ignored.
    PostMessageW(window.hwnd(), sutty::kSessionNotifyMessage,
                 static_cast<WPARAM>(
                     SessionNotification::kFrameReady),
                 static_cast<LPARAM>(303));
    PumpMessages(window.hwnd());
    const bool unknown_ignored =
        window.session_frame_generation_for_testing() == 0 &&
        !window.has_screen_snapshot_for_testing();

    active_worker->PushFrame(
        MakeFrame(columns, rows, 1, false, 0, 40, L'A'));
    PumpMessages(window.hwnd());
    const bool active_applied =
        window.session_frame_generation_for_testing() == 1 &&
        window.has_screen_snapshot_for_testing() && HasMarker(window, L'A');

    // The foreign observer can post again after the active frame; its id must
    // keep the notification out of the active tab's drain path.
    other_worker.PushFrame(
        MakeFrame(columns, rows, 10, false, 0, 40, L'B'));
    PumpMessages(window.hwnd());
    const bool foreign_never_applied =
        window.session_frame_generation_for_testing() == 1 &&
        HasMarker(window, L'A') && !HasMarker(window, L'B');

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    active_worker->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    const bool closed = IsWindow(window.hwnd()) == FALSE;
    return foreign_ignored && unknown_ignored && active_applied &&
           foreign_never_applied && closed;
}

bool RunTabStateIsolationContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();

    const auto attach = [&](sutty::SessionTab& tab,
                            std::unique_ptr<FakeSessionWorker> worker) {
        tab.grid_columns = columns;
        tab.grid_rows = rows;
        tab.frame_gate.Reset(columns, rows);
        tab.worker = std::move(worker);
        return static_cast<FakeSessionWorker*>(tab.worker.get());
    };

    sutty::SessionTab& tab_a = window.PrepareSessionTabForTesting(101);
    auto worker_a_owner = std::make_unique<FakeSessionWorker>(&tab_a);
    FakeSessionWorker* worker_a = attach(tab_a, std::move(worker_a_owner));
    if (!worker_a->Start(nullptr)) {
        return false;
    }
    worker_a->PushFrame(
        MakeFrame(columns, rows, 1, false, 0, 12, L'A'));
    PumpMessages(window.hwnd());
    const bool tab_a_initial =
        window.active_tab_id_for_testing() == 101 &&
        window.session_frame_generation_for_testing() == 1 &&
        window.scroll_max_offset_for_testing() == 12 &&
        HasMarker(window, L'A') && !window.session_read_only_for_testing();

    sutty::SessionTab& tab_b = window.PrepareSessionTabForTesting(202);
    auto worker_b_owner = std::make_unique<FakeSessionWorker>(&tab_b);
    FakeSessionWorker* worker_b = attach(tab_b, std::move(worker_b_owner));
    if (!worker_b->Start(nullptr)) {
        return false;
    }
    worker_b->PushFrame(
        MakeFrame(columns, rows, 2, false, 0, 5, L'B'));
    PumpMessages(window.hwnd());
    const bool tab_b_initial =
        window.active_tab_id_for_testing() == 202 &&
        window.session_frame_generation_for_testing() == 2 &&
        window.scroll_max_offset_for_testing() == 5 &&
        HasMarker(window, L'B') && !window.session_read_only_for_testing();

    // A background tab must not overwrite B's gate/scroll state.
    worker_a->PushFrame(
        MakeFrame(columns, rows, 3, false, 0, 8, L'C'));
    PumpMessages(window.hwnd());
    const bool background_ignored =
        window.session_frame_generation_for_testing() == 2 &&
        window.scroll_max_offset_for_testing() == 5 && HasMarker(window, L'B');

    const bool switched_a = window.ActivateSessionTabForTesting(101);
    const bool tab_a_kept =
        window.active_tab_id_for_testing() == 101 &&
        window.session_frame_generation_for_testing() == 3 &&
        window.scroll_max_offset_for_testing() == 8 &&
        HasMarker(window, L'C') && !HasMarker(window, L'A');
    const bool switched_b = window.ActivateSessionTabForTesting(202);
    const bool tab_b_kept = window.active_tab_id_for_testing() == 202 &&
                            window.session_frame_generation_for_testing() == 2 &&
                            window.scroll_max_offset_for_testing() == 5;

    // Read-only is per-tab and must be captured even if the terminal state
    // arrives while the tab is in the background. Failing A must not make B
    // read-only, and switching back to A must show its read-only state.
    worker_a->FailSession(SessionEndReason::kTransportLost);
    PumpMessages(window.hwnd());
    const bool background_failure_isolated =
        window.active_tab_id_for_testing() == 202 &&
        !window.session_read_only_for_testing();
    const bool activate_a_after_background_failure =
        window.ActivateSessionTabForTesting(101);
    const bool tab_a_read_only = window.session_read_only_for_testing();
    const bool tab_a_cursor_hidden = !window.cursor_visible_for_testing();
    const bool activate_b_after_failure =
        window.ActivateSessionTabForTesting(202);
    const bool tab_b_writable = !window.session_read_only_for_testing();
    const bool activate_a_after_failure =
        window.ActivateSessionTabForTesting(101);
    const bool tab_a_still_read_only = window.session_read_only_for_testing();

    // Close the window while A remains a background tab. P2-01b-3 stops every
    // tab's worker before the HWND is destroyed, not only the active one.
    const bool activate_b_for_close = window.ActivateSessionTabForTesting(202);
    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    const bool background_stopped = worker_a->stop_requested();
    worker_b->CompleteStop();
    worker_a->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    const bool closed = IsWindow(window.hwnd()) == FALSE;

    return tab_a_initial && tab_b_initial && background_ignored && switched_a &&
           tab_a_kept && switched_b && tab_b_kept &&
           background_failure_isolated && activate_a_after_background_failure &&
           tab_a_read_only && tab_a_cursor_hidden && activate_b_after_failure &&
           tab_b_writable && activate_a_after_failure && tab_a_still_read_only &&
           activate_b_for_close && background_stopped && closed;
}

bool RunTabPresentationContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.set_start_failure_modal_suppressed_for_testing(true);
    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();

    const auto attach = [&](sutty::SessionTab& tab,
                            std::unique_ptr<FakeSessionWorker> worker) {
        tab.grid_columns = columns;
        tab.grid_rows = rows;
        tab.frame_gate.Reset(columns, rows);
        tab.worker = std::move(worker);
        return static_cast<FakeSessionWorker*>(tab.worker.get());
    };

    sutty::SessionTab& tab_a = window.PrepareSessionTabForTesting(101);
    auto worker_a_owner = std::make_unique<FakeSessionWorker>(&tab_a);
    FakeSessionWorker* worker_a = attach(tab_a, std::move(worker_a_owner));
    if (!worker_a->Start(nullptr) || !worker_a->presentation_active()) {
        return false;
    }
    worker_a->PushFrame(MakeFrame(columns, rows, 1, false, 0, 9, L'A'));
    PumpMessages(window.hwnd());
    const bool initial_a =
        window.active_tab_id_for_testing() == 101 &&
        window.session_frame_generation_for_testing() == 1 &&
        HasMarker(window, L'A') && worker_a->presentation_active();

    // A frame-ready wake-up without a queued frame, repeated twice, must not
    // clear the visible frame or manufacture a generation.
    PostMessageW(window.hwnd(), sutty::kSessionNotifyMessage,
                 static_cast<WPARAM>(SessionNotification::kFrameReady), 101);
    PostMessageW(window.hwnd(), sutty::kSessionNotifyMessage,
                 static_cast<WPARAM>(SessionNotification::kFrameReady), 101);
    PumpMessages(window.hwnd());
    const bool empty_notifications_ignored =
        window.session_frame_generation_for_testing() == 1 &&
        window.has_screen_snapshot_for_testing() && HasMarker(window, L'A');

    // Re-activating the already active tab is a visibility request only: no
    // presentation false/true pair and no duplicate notification.
    const bool same_active_a =
        window.ActivateSessionTabForTesting(101) &&
        window.ActivateSessionTabForTesting(101);
    const bool same_active_kept =
        worker_a->presentation_active() &&
        worker_a->presentation_transitions().empty() &&
        window.session_frame_generation_for_testing() == 1 &&
        HasMarker(window, L'A');

    sutty::SessionTab& tab_b = window.PrepareSessionTabForTesting(202);
    // A was moved to background before B had a worker. The active pointer must
    // still never contain two presentation-active workers.
    const bool background_before_attach =
        !worker_a->presentation_active() &&
        worker_a->presentation_transitions() ==
            std::vector<std::uint8_t>{0};

    auto worker_b_owner = std::make_unique<FakeSessionWorker>(&tab_b);
    FakeSessionWorker* worker_b = attach(tab_b, std::move(worker_b_owner));
    if (!worker_b->Start(nullptr) || !worker_b->presentation_active()) {
        return false;
    }
    worker_b->PushFrame(MakeFrame(columns, rows, 2, false, 0, 4, L'B'));
    PumpMessages(window.hwnd());
    const bool active_b =
        window.active_tab_id_for_testing() == 202 &&
        window.session_frame_generation_for_testing() == 2 &&
        HasMarker(window, L'B') && !worker_a->presentation_active();

    // The background worker retains its final frame and terminal state without
    // a frame-ready notification path. The active B screen must not change.
    worker_a->PushFrame(MakeFrame(columns, rows, 5, false, 0, 12, L'X'));
    worker_a->FailSession(SessionEndReason::kTransportLost);
    PumpMessages(window.hwnd());
    const bool background_final_retained =
        window.active_tab_id_for_testing() == 202 &&
        window.session_frame_generation_for_testing() == 2 &&
        HasMarker(window, L'B') && tab_a.read_only &&
        !worker_a->presentation_active() && tab_a.worker.get() == worker_a;

    const bool switch_to_final = window.ActivateSessionTabForTesting(101);
    const bool final_applied =
        switch_to_final && window.active_tab_id_for_testing() == 101 &&
        window.session_frame_generation_for_testing() == 5 &&
        HasMarker(window, L'X') && window.session_read_only_for_testing() &&
        !window.cursor_visible_for_testing() &&
        worker_a->presentation_active() &&
        worker_a->presentation_transitions() ==
            std::vector<std::uint8_t>{0, 1};

    // Applying the final frame does not make a repeated empty wake-up repaint
    // or change the generation.
    PostMessageW(window.hwnd(), sutty::kSessionNotifyMessage,
                 static_cast<WPARAM>(SessionNotification::kFrameReady), 101);
    PumpMessages(window.hwnd());
    const bool final_stable =
        window.session_frame_generation_for_testing() == 5 &&
        HasMarker(window, L'X') && window.session_read_only_for_testing() &&
        !window.cursor_visible_for_testing();

    // Switching away must stop A and restore B; A's retained final frame
    // remains available for a later read-only revisit.
    const bool switch_back_b = window.ActivateSessionTabForTesting(202);
    const bool b_restored =
        switch_back_b && window.active_tab_id_for_testing() == 202 &&
        !window.session_read_only_for_testing() &&
        window.session_frame_generation_for_testing() == 2 &&
        HasMarker(window, L'B') && !HasMarker(window, L'X');
    const bool a_background_again =
        !worker_a->presentation_active() && worker_b->presentation_active() &&
        worker_b->presentation_transitions() ==
            std::vector<std::uint8_t>{0, 1};

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    worker_a->CompleteStop();
    worker_b->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    const bool closed = IsWindow(window.hwnd()) == FALSE;

    return initial_a && empty_notifications_ignored && same_active_a &&
           same_active_kept && background_before_attach && active_b &&
           background_final_retained && final_applied && final_stable &&
           b_restored && a_background_again && closed;
}

bool RunStartSessionOwnershipContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
    g_start_factory_worker = nullptr;

    sutty::ssh::SshSessionConfig config;
    SessionError start_error;
    const bool started = window.StartSession(std::move(config), &start_error);
    FakeSessionWorker* first_worker = g_start_factory_worker;
    auto* first_tab = static_cast<sutty::SessionTab*>(
        window.session_observer_for_testing());
    const bool first_owned =
        started && first_worker != nullptr && first_tab != nullptr &&
        first_tab->id == 1 && first_tab->worker.get() == first_worker &&
        window.session_active();

    sutty::ssh::SshSessionConfig second_config;
    SessionError second_error;
    const bool second_started =
        window.StartSession(std::move(second_config), &second_error);
    FakeSessionWorker* second_worker = g_start_factory_worker;
    auto* second_tab = static_cast<sutty::SessionTab*>(
        window.session_observer_for_testing());
    const bool second_owned =
        second_started && second_worker != nullptr &&
        second_worker != first_worker && second_tab != nullptr &&
        second_tab->id == 2 && second_tab->worker.get() == second_worker &&
        window.session_active();
    const bool first_still_running =
        first_worker != nullptr && !first_worker->stop_requested();
    const bool both_tabs =
        window.session_tab_count_for_testing() == 2 &&
        window.active_tab_id_for_testing() == 2 && first_still_running;
    const bool targets =
        window.session_notify_target_for_testing(1) == window.hwnd() &&
        window.session_notify_target_for_testing(2) == window.hwnd();

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    if (first_worker != nullptr) {
        first_worker->CompleteStop();
    }
    if (second_worker != nullptr) {
        second_worker->CompleteStop();
    }
    PumpMessages(window.hwnd(), 500);
    const bool closed = IsWindow(window.hwnd()) == FALSE;
    return first_owned && second_owned && both_tabs && targets && closed;
}

bool RunSessionCapacityContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.set_start_failure_modal_suppressed_for_testing(true);
    window.set_tab_context_menu_suppressed_for_testing(true);
    window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
    window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
    g_fail_worker_create = false;
    g_fail_next_start = false;
    g_start_factory_worker = nullptr;
    g_start_factory_chains.clear();

    const auto click_plus = [](sutty::AppWindow& target) {
        const RECT rect = target.tab_new_rect_for_testing();
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
            return false;
        }
        const int x = (rect.left + rect.right) / 2;
        const int y = (rect.top + rect.bottom) / 2;
        SendMouseDown(target.hwnd(), x, y);
        SendMouseUp(target.hwnd(), x, y);
        return true;
    };
    const auto right_click_tab = [](sutty::AppWindow& target,
                                    std::uint32_t id) {
        const RECT rect = target.tab_rect_for_testing(id);
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
            return false;
        }
        const int x = (rect.left + rect.right) / 2;
        const int y = (rect.top + rect.bottom) / 2;
        SendMessageW(target.hwnd(), WM_RBUTTONDOWN, MK_RBUTTON,
                     MAKELPARAM(x, y));
        SendMessageW(target.hwnd(), WM_RBUTTONUP, 0, MAKELPARAM(x, y));
        return true;
    };

    std::vector<FakeSessionWorker*> workers;
    workers.reserve(sutty::session::kMaxLiveSessions);
    std::vector<std::uint32_t> tab_ids;
    tab_ids.reserve(8);
    bool starts_ok = true;
    std::uint32_t last_pane_id = 0;
    const auto click_pane = [&window](std::uint32_t tab_id,
                                      std::uint32_t pane_id) {
        const RECT rect = window.pane_rect_for_testing(tab_id, pane_id);
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
            return false;
        }
        const int x = (rect.left + rect.right) / 2;
        const int y = (rect.top + rect.bottom) / 2;
        SendMouseDown(window.hwnd(), x, y);
        SendMouseUp(window.hwnd(), x, y);
        PumpMessages(window.hwnd());
        return window.active_focused_pane_id_for_testing() == pane_id;
    };
    SetDialogScript(DialogScript::kAccept);
    for (unsigned index = 0; index < 8 && starts_ok; ++index) {
        g_start_factory_worker = nullptr;
        const std::wstring suffix = std::to_wstring(index + 1);
        sutty::ssh::SshSessionConfig config;
        config.endpoint.host = L"target-" + suffix + L".example";
        config.endpoint.port = static_cast<std::uint16_t>(2300 + index);
        config.endpoint.user = L"user-" + suffix;
        config.endpoint.proxy_chain.proxies.emplace_back();
        config.endpoint.proxy_chain.proxies.back().host =
            L"target-proxy-" + suffix;
        config.jumps.emplace_back();
        config.jumps.back().endpoint.host = L"jump-a-" + suffix;
        config.jumps.back().endpoint.proxy_chain.proxies.emplace_back();
        config.jumps.back().endpoint.proxy_chain.proxies.back().host =
            L"jump-proxy-" + suffix;
        config.jumps.emplace_back();
        config.jumps.back().endpoint.host = L"jump-b-" + suffix;
        SessionError start_error;
        const bool started = window.StartSession(std::move(config), &start_error);
        const bool snapshot_ok =
            !g_start_factory_chains.empty() &&
            g_start_factory_chains.back().target_host ==
                L"target-" + suffix + L".example" &&
            g_start_factory_chains.back().first_jump_host ==
                L"jump-a-" + suffix &&
            g_start_factory_chains.back().jump_count == 2 &&
            g_start_factory_chains.back().first_jump_proxy_count == 1 &&
            g_start_factory_chains.back().target_proxy_count == 1 &&
            g_start_factory_chains.back().jump_verifier &&
            g_start_factory_chains.back().target_verifier;
        const std::uint32_t tab_id = window.active_tab_id_for_testing();
        const std::uint32_t primary =
            window.active_focused_pane_id_for_testing();
        if (!started || g_start_factory_worker == nullptr || !snapshot_ok ||
            tab_id == 0 || primary == 0 ||
            window.session_tab_count_for_testing() != index + 1) {
            starts_ok = false;
            break;
        }
        workers.push_back(g_start_factory_worker);
        tab_ids.push_back(tab_id);

        const auto split = [&](sutty::CommandId command,
                               std::size_t expected_panes) {
            g_start_factory_worker = nullptr;
            SendMessageW(window.hwnd(), WM_COMMAND,
                         static_cast<WPARAM>(command), 0);
            PumpMessages(window.hwnd());
            if (g_start_factory_worker == nullptr ||
                window.pane_count_for_tab_for_testing(tab_id) !=
                    expected_panes ||
                window.active_tab_id_for_testing() != tab_id) {
                return false;
            }
            workers.push_back(g_start_factory_worker);
            return true;
        };

        // Each of the 8 tabs owns four panes, for the 32-session global cap.
        if (!split(sutty::CommandId::kSessionSplitRight, 2) ||
            !split(sutty::CommandId::kSessionSplitDown, 3) ||
            !click_pane(tab_id, primary) ||
            !split(sutty::CommandId::kSessionSplitDown, 4)) {
            starts_ok = false;
            break;
        }
        last_pane_id = window.active_focused_pane_id_for_testing();
    }
    bool every_tab_has_four = starts_ok && tab_ids.size() == 8;
    for (const std::uint32_t tab_id : tab_ids) {
        every_tab_has_four =
            every_tab_has_four &&
            window.pane_count_for_tab_for_testing(tab_id) == 4;
    }
    const bool full =
        every_tab_has_four &&
        window.live_session_count_for_testing() == 32 &&
        window.session_tab_count_for_testing() == 8 &&
        workers.size() == 32 && g_start_factory_chains.size() == 32 &&
        !window.tab_new_enabled_for_testing() && !FileNewEnabled(window);
    if (!full) {
        DestroyWindow(window.hwnd());
        return false;
    }

    // A failed worker remains owned by its pane and still consumes a slot.
    // TransportLost is the read-only path, so this proves neither terminal
    // state nor read-only presentation releases capacity.
    FakeSessionWorker* terminal_worker = workers.back();
    terminal_worker->FailSession(SessionEndReason::kTransportLost);
    PumpMessages(window.hwnd());
    const sutty::SessionTab* terminal_pane =
        window.session_pane_for_testing(last_pane_id);
    const bool terminal_still_counted =
        terminal_pane != nullptr && terminal_pane->read_only &&
        terminal_pane->worker.get() == terminal_worker &&
        window.live_session_count_for_testing() == 32 &&
        window.pane_count_for_tab_for_testing(tab_ids.back()) == 4 &&
        !window.tab_new_enabled_for_testing() && !FileNewEnabled(window);

    // A 33rd direct start is rejected before a worker is allocated, even with
    // its own independent chain configuration.
    g_start_factory_worker = nullptr;
    SessionError overflow_error;
    sutty::ssh::SshSessionConfig overflow_config;
    overflow_config.endpoint.host = L"target-33rd.example";
    overflow_config.jumps.emplace_back();
    overflow_config.jumps.back().endpoint.host = L"jump-33rd.example";
    const std::size_t chains_before_overflow = g_start_factory_chains.size();
    const bool overflow_rejected =
        !window.StartSession(std::move(overflow_config), &overflow_error) &&
        overflow_error.code == SessionErrorCode::kCapacity &&
        g_start_factory_worker == nullptr &&
        g_start_factory_chains.size() == chains_before_overflow &&
        window.session_tab_count_for_testing() == 8 &&
        window.live_session_count_for_testing() == 32 &&
        ContainsText(window.status_text_for_testing(),
                     L"最多同时运行 32 个会话");

    // + and File > New Session must not create a blank tab or open the dialog
    // at 8 tabs / 32 live sessions.
    SetDialogScript(DialogScript::kAccept);
    const bool plus_clicked = click_plus(window);
    const bool plus_rejected =
        plus_clicked && g_dialog_calls == 0 &&
        window.session_tab_count_for_testing() == 8 &&
        window.live_session_count_for_testing() == 32 &&
        ContainsText(window.status_text_for_testing(),
                     L"最多同时运行 32 个会话");
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kFileNewSession), 0),
        0);
    const bool menu_command_rejected =
        g_dialog_calls == 0 && window.session_tab_count_for_testing() == 8 &&
        window.live_session_count_for_testing() == 32;

    // The context menu records the same gate even when its native loop is
    // suppressed by the routing harness.
    const bool context_opened = right_click_tab(window, tab_ids.back());
    const bool context_rejected =
        context_opened &&
        window.tab_context_target_for_testing() == tab_ids.back() &&
        !window.tab_context_new_enabled_for_testing();

    // A closing tab is no longer visible but still owns all four pane workers.
    const bool close_started =
        window.RequestCloseSessionTabForTesting(tab_ids.front());
    const bool closing_still_counted =
        close_started && window.session_tab_closing_for_testing(tab_ids.front()) &&
        window.session_tab_count_for_testing() == 7 &&
        window.live_session_count_for_testing() == 32 &&
        !window.tab_new_enabled_for_testing();
    g_start_factory_worker = nullptr;
    SessionError closing_error;
    sutty::ssh::SshSessionConfig closing_config;
    const bool overflow_during_close =
        !window.StartSession(std::move(closing_config), &closing_error) &&
        closing_error.code == SessionErrorCode::kCapacity &&
        g_start_factory_worker == nullptr &&
        window.live_session_count_for_testing() == 32;

    for (std::size_t i = 0; i < 4; ++i) {
        workers[i]->CompleteStop();
    }
    PumpMessages(window.hwnd(), 500);
    const bool capacity_released =
        window.live_session_count_for_testing() == 28 &&
        window.session_tab_count_for_testing() == 7 &&
        window.tab_new_enabled_for_testing() && FileNewEnabled(window) &&
        !ContainsText(window.status_text_for_testing(),
                      L"最多同时运行 32 个会话");
    const bool context_enabled_after_release =
        right_click_tab(window, tab_ids.back()) &&
        window.tab_context_new_enabled_for_testing();

    // A released tab slot must be immediately reusable by the same production
    // entry point that was disabled at the cap.
    g_start_factory_worker = nullptr;
    SetDialogScript(DialogScript::kAccept);
    const bool reopened_clicked = click_plus(window);
    FakeSessionWorker* reopened_worker = g_start_factory_worker;
    const bool capacity_reused =
        reopened_clicked && g_dialog_calls == 1 && reopened_worker != nullptr &&
        window.live_session_count_for_testing() == 29 &&
        window.session_tab_count_for_testing() == 8 &&
        !window.tab_new_enabled_for_testing();

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    // The first four fake workers belonged to the closed tab and were freed
    // with it; only the surviving 28 workers still need CompleteStop.
    for (std::size_t i = 4; i < workers.size(); ++i) {
        workers[i]->CompleteStop();
    }
    if (reopened_worker != nullptr) {
        reopened_worker->CompleteStop();
    }
    PumpMessages(window.hwnd(), 500);
    const bool closed = IsWindow(window.hwnd()) == FALSE;

    return full && terminal_still_counted && overflow_rejected &&
           plus_rejected && menu_command_rejected && context_rejected &&
           closing_still_counted && overflow_during_close &&
           capacity_released && context_enabled_after_release &&
           capacity_reused && closed;
}

bool RunDirectDraftStartContract() {
    const auto close_blank_window = [](sutty::AppWindow& window) {
        SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
        PumpMessages(window.hwnd(), 500);
        return IsWindow(window.hwnd()) == FALSE;
    };
    const auto close_worker_window = [](sutty::AppWindow& window,
                                        FakeSessionWorker* worker) {
        SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
        if (worker != nullptr) {
            worker->CompleteStop();
        }
        PumpMessages(window.hwnd(), 500);
        return IsWindow(window.hwnd()) == FALSE;
    };

    bool valid_ok = false;
    {
        auto clipboard_owner = std::make_unique<FakeClipboard>();
        sutty::AppWindow window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false,
            std::move(clipboard_owner));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        g_fail_worker_create = false;
        g_fail_next_start = false;
        g_start_factory_worker = nullptr;
        g_start_factory_host.clear();
        g_start_factory_user.clear();
        g_start_factory_port = 0;
        window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
        window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
        SetDialogScript(DialogScript::kAccept);

        sutty::ConnectionDraft draft;
        draft.host = L"draft.example";
        draft.port = 2200;
        draft.user = L"draft-user";
        draft.auth_method = sutty::ssh::SshAuthMethod::kPassword;
        draft.password = L"draft-secret";
        const bool started = window.StartNewSessionFromDraft(std::move(draft));
        FakeSessionWorker* worker = g_start_factory_worker;
        auto* tab = static_cast<sutty::SessionTab*>(
            window.session_observer_for_testing());
        valid_ok =
            started && worker != nullptr && g_dialog_calls == 0 &&
            g_start_factory_host == L"draft.example" &&
            g_start_factory_user == L"draft-user" &&
            g_start_factory_port == 2200 &&
            window.session_tab_count_for_testing() == 1 &&
            window.active_tab_id_for_testing() == 1 &&
            window.session_active() &&
            window.session_notify_target_for_testing(1) == window.hwnd() &&
            tab != nullptr && tab->connection_host == L"draft.example" &&
            tab->connection_user == L"draft-user" &&
            tab->connection_port == 2200 && draft.password.empty();
        valid_ok = valid_ok && close_worker_window(window, worker);
    }

    bool invalid_ok = false;
    {
        auto clipboard_owner = std::make_unique<FakeClipboard>();
        sutty::AppWindow window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false,
            std::move(clipboard_owner));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        g_fail_worker_create = false;
        g_fail_next_start = false;
        g_start_factory_worker = nullptr;
        window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
        window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
        SetDialogScript(DialogScript::kAccept);

        sutty::ConnectionDraft draft;
        draft.host.clear();
        draft.user = L"draft-user";
        const bool started = window.StartNewSessionFromDraft(std::move(draft));
        invalid_ok =
            !started && g_dialog_calls == 0 && g_start_factory_worker == nullptr &&
            window.session_tab_count_for_testing() == 0 &&
            window.active_tab_id_for_testing() == 0 &&
            !window.session_active() &&
            ContainsText(window.status_text_for_testing(), L"主机不能为空");
        invalid_ok = invalid_ok && close_blank_window(window);
    }

    bool start_failure_ok = false;
    {
        auto clipboard_owner = std::make_unique<FakeClipboard>();
        sutty::AppWindow window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false,
            std::move(clipboard_owner));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        g_fail_worker_create = false;
        g_fail_next_start = true;
        g_start_factory_worker = nullptr;
        window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
        window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
        SetDialogScript(DialogScript::kAccept);

        sutty::ConnectionDraft draft;
        draft.host = L"draft.example";
        draft.port = 22;
        draft.user = L"draft-user";
        draft.auth_method = sutty::ssh::SshAuthMethod::kPassword;
        draft.password = L"draft-secret";
        const bool started = window.StartNewSessionFromDraft(std::move(draft));
        FakeSessionWorker* failed_worker = g_start_factory_worker;
        g_start_factory_worker = nullptr;
        start_failure_ok =
            !started && failed_worker != nullptr && g_dialog_calls == 0 &&
            window.session_tab_count_for_testing() == 0 &&
            window.active_tab_id_for_testing() == 0 &&
            !window.session_active() &&
            ContainsText(window.status_text_for_testing(), L"会话启动失败");
        start_failure_ok = start_failure_ok && close_blank_window(window);
    }

    return valid_ok && invalid_ok && start_failure_ok;
}

bool RunConnectionEntryContract() {
    const auto click_plus = [](sutty::AppWindow& window) {
        const RECT rect = window.tab_new_rect_for_testing();
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
            return false;
        }
        const int x = (rect.left + rect.right) / 2;
        const int y = (rect.top + rect.bottom) / 2;
        SendMouseDown(window.hwnd(), x, y);
        SendMouseUp(window.hwnd(), x, y);
        return true;
    };
    const auto close_blank_window = [](sutty::AppWindow& window) {
        SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
        PumpMessages(window.hwnd(), 500);
        return IsWindow(window.hwnd()) == FALSE;
    };
    const auto close_worker_window = [](sutty::AppWindow& window,
                                        FakeSessionWorker* worker) {
        SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
        if (worker != nullptr) {
            worker->CompleteStop();
        }
        PumpMessages(window.hwnd(), 500);
        return IsWindow(window.hwnd()) == FALSE;
    };
    const auto close_two_worker_window = [](sutty::AppWindow& window,
                                            FakeSessionWorker* first,
                                            FakeSessionWorker* second) {
        SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
        if (first != nullptr) {
            first->CompleteStop();
        }
        if (second != nullptr) {
            second->CompleteStop();
        }
        PumpMessages(window.hwnd(), 500);
        return IsWindow(window.hwnd()) == FALSE;
    };

    bool cancel_ok = false;
    {
        auto clipboard_owner = std::make_unique<FakeClipboard>();
        sutty::AppWindow window(
            GetModuleHandleW(nullptr),
            sutty::win32::DpiMetrics{96, 96},
            false,
            std::move(clipboard_owner));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
        window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
        g_start_factory_worker = nullptr;
        SetDialogScript(DialogScript::kCancel);
        const bool clicked = click_plus(window);
        cancel_ok =
            clicked && g_dialog_calls == 1 && g_dialog_capture_ok &&
            window.session_tab_count_for_testing() == 0 &&
            window.active_tab_id_for_testing() == 0 &&
            !window.session_active() && g_start_factory_worker == nullptr;
        cancel_ok = cancel_ok && close_blank_window(window);
    }

    bool accept_ok = false;
    {
        auto clipboard_owner = std::make_unique<FakeClipboard>();
        sutty::AppWindow window(
            GetModuleHandleW(nullptr),
            sutty::win32::DpiMetrics{96, 96},
            false,
            std::move(clipboard_owner));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
        window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
        g_start_factory_worker = nullptr;
        g_start_factory_host.clear();
        g_start_factory_user.clear();
        g_start_factory_port = 0;
        SetDialogScript(DialogScript::kAccept);
        const bool clicked = click_plus(window);
        FakeSessionWorker* worker = g_start_factory_worker;
        accept_ok =
            clicked && g_dialog_calls == 1 && g_dialog_capture_ok &&
            worker != nullptr &&
            window.session_tab_count_for_testing() == 1 &&
            window.active_tab_id_for_testing() == 1 &&
            window.session_active() &&
            g_start_factory_host == L"dialog.example" &&
            g_start_factory_user == L"dialog-user" &&
            g_start_factory_port == 2222 &&
            window.session_notify_target_for_testing(1) == window.hwnd();
        accept_ok = accept_ok && close_worker_window(window, worker);
    }

    bool dialog_failure_ok = false;
    {
        auto clipboard_owner = std::make_unique<FakeClipboard>();
        sutty::AppWindow window(
            GetModuleHandleW(nullptr),
            sutty::win32::DpiMetrics{96, 96},
            false,
            std::move(clipboard_owner));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
        window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
        g_start_factory_worker = nullptr;
        SetDialogScript(DialogScript::kFailure, L"dialog transport failed");
        const bool clicked = click_plus(window);
        dialog_failure_ok =
            clicked && g_dialog_calls == 1 && g_dialog_capture_ok &&
            window.session_tab_count_for_testing() == 0 &&
            window.active_tab_id_for_testing() == 0 &&
            !window.session_active() &&
            ContainsText(window.status_text_for_testing(),
                         L"dialog transport failed");
        dialog_failure_ok = dialog_failure_ok && close_blank_window(window);
    }

    bool validation_failure_ok = false;
    {
        auto clipboard_owner = std::make_unique<FakeClipboard>();
        sutty::AppWindow window(
            GetModuleHandleW(nullptr),
            sutty::win32::DpiMetrics{96, 96},
            false,
            std::move(clipboard_owner));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
        window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
        g_start_factory_worker = nullptr;
        SetDialogScript(DialogScript::kAcceptEmptyHost);
        const bool clicked = click_plus(window);
        validation_failure_ok =
            clicked && g_dialog_calls == 1 && g_dialog_capture_ok &&
            window.session_tab_count_for_testing() == 0 &&
            window.active_tab_id_for_testing() == 0 &&
            !window.session_active() &&
            ContainsText(window.status_text_for_testing(), L"主机不能为空");
        validation_failure_ok =
            validation_failure_ok && close_blank_window(window);
    }

    bool start_failure_ok = false;
    {
        auto clipboard_owner = std::make_unique<FakeClipboard>();
        sutty::AppWindow window(
            GetModuleHandleW(nullptr),
            sutty::win32::DpiMetrics{96, 96},
            false,
            std::move(clipboard_owner));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
        window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
        g_start_factory_worker = nullptr;
        g_fail_next_start = true;
        SetDialogScript(DialogScript::kAccept);
        const bool clicked = click_plus(window);
        g_start_factory_worker = nullptr;
        start_failure_ok =
            clicked && g_dialog_calls == 1 && g_dialog_capture_ok &&
            window.session_tab_count_for_testing() == 0 &&
            window.active_tab_id_for_testing() == 0 &&
            !window.session_active() &&
            ContainsText(window.status_text_for_testing(), L"会话启动失败");
        start_failure_ok = start_failure_ok && close_blank_window(window);
    }

    bool worker_alloc_failure_ok = false;
    {
        auto clipboard_owner = std::make_unique<FakeClipboard>();
        sutty::AppWindow window(
            GetModuleHandleW(nullptr),
            sutty::win32::DpiMetrics{96, 96},
            false,
            std::move(clipboard_owner));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
        window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
        g_start_factory_worker = nullptr;
        g_fail_worker_create = true;
        SetDialogScript(DialogScript::kAccept);
        const bool clicked = click_plus(window);
        worker_alloc_failure_ok =
            clicked && g_dialog_calls == 1 && g_dialog_capture_ok &&
            window.session_tab_count_for_testing() == 0 &&
            window.active_tab_id_for_testing() == 0 &&
            !window.session_active() &&
            ContainsText(window.status_text_for_testing(), L"会话启动失败");
        worker_alloc_failure_ok =
            worker_alloc_failure_ok && close_blank_window(window);
    }

    bool menu_entry_ok = false;
    {
        auto clipboard_owner = std::make_unique<FakeClipboard>();
        sutty::AppWindow window(
            GetModuleHandleW(nullptr),
            sutty::win32::DpiMetrics{96, 96},
            false,
            std::move(clipboard_owner));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
        window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
        g_start_factory_worker = nullptr;
        g_start_factory_host.clear();
        SetDialogScript(DialogScript::kAccept);
        SendMessageW(
            window.hwnd(), WM_COMMAND,
            MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kFileNewSession), 0),
            0);
        FakeSessionWorker* worker = g_start_factory_worker;
        menu_entry_ok =
            g_dialog_calls == 1 && worker != nullptr &&
            window.session_tab_count_for_testing() == 1 &&
            window.active_tab_id_for_testing() == 1 &&
            window.session_active() &&
            g_start_factory_host == L"dialog.example";
        menu_entry_ok = menu_entry_ok && close_worker_window(window, worker);
    }

    bool multi_session_ok = false;
    {
        auto clipboard_owner = std::make_unique<FakeClipboard>();
        sutty::AppWindow window(
            GetModuleHandleW(nullptr),
            sutty::win32::DpiMetrics{96, 96},
            false,
            std::move(clipboard_owner));
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
        window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
        g_start_factory_worker = nullptr;
        SetDialogScript(DialogScript::kAccept);
        const bool first_clicked = click_plus(window);
        FakeSessionWorker* first_worker = g_start_factory_worker;
        // Canceling a second new-connection dialog must not create a blank
        // tab or disturb the existing active session.
        SetDialogScript(DialogScript::kCancel);
        const bool cancel_clicked = first_clicked && click_plus(window);
        const bool cancel_kept_first =
            cancel_clicked && g_dialog_calls == 1 &&
            window.session_tab_count_for_testing() == 1 &&
            window.active_tab_id_for_testing() == 1 &&
            window.session_active() && first_worker != nullptr &&
            !first_worker->stop_requested();
        SetDialogScript(DialogScript::kAccept);
        const bool second_clicked = cancel_kept_first && click_plus(window);
        FakeSessionWorker* second_worker = g_start_factory_worker;
        multi_session_ok =
            second_clicked && cancel_kept_first && g_dialog_capture_ok &&
            first_worker != nullptr && second_worker != nullptr &&
            second_worker != first_worker &&
            window.session_tab_count_for_testing() == 2 &&
            window.active_tab_id_for_testing() == 2 &&
            window.session_active() && !first_worker->stop_requested();

        // Closing the active second session must leave the first worker alive
        // and select its tab.
        const bool close_second = window.RequestCloseSessionTabForTesting(2);
        if (second_worker != nullptr) {
            second_worker->CompleteStop();
        }
        PumpMessages(window.hwnd(), 500);
        const bool first_kept =
            window.session_tab_count_for_testing() == 1 &&
            window.active_tab_id_for_testing() == 1 && window.session_active() &&
            first_worker != nullptr && !first_worker->stop_requested();
        multi_session_ok = multi_session_ok && close_second && first_kept;
        multi_session_ok =
            multi_session_ok && close_two_worker_window(window, first_worker,
                                                        nullptr);
    }

    return cancel_ok && accept_ok && dialog_failure_ok &&
           validation_failure_ok && start_failure_ok &&
           worker_alloc_failure_ok && menu_entry_ok && multi_session_ok;
}

bool RunJumpConnectionEntryContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.SetSessionWorkerFactoryForTesting(&StartFakeSessionWorker);
    window.SetConnectionDialogFactoryForTesting(&ScriptedConnectionDialog);
    g_start_factory_worker = nullptr;
    g_start_factory_jump_enabled = false;
    g_start_factory_jump_host.clear();
    g_start_factory_jump_port = 0;
    g_start_factory_jump_user.clear();
    g_start_factory_jump_password.clear();
    g_start_factory_jump_proxy_type = 0;
    g_start_factory_jump_proxy_host.clear();
    g_start_factory_jump_proxy_port = 0;
    g_start_factory_jump_proxy_user.clear();
    g_start_factory_jump_proxy_password.clear();
    g_start_factory_target_verifier = false;
    g_start_factory_jump_verifier = false;
    SetDialogScript(DialogScript::kAcceptJump);

    const RECT plus = window.tab_new_rect_for_testing();
    if (plus.right <= plus.left || plus.bottom <= plus.top) {
        SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
        PumpMessages(window.hwnd(), 500);
        return false;
    }
    const int x = (plus.left + plus.right) / 2;
    const int y = (plus.top + plus.bottom) / 2;
    SendMouseDown(window.hwnd(), x, y);
    SendMouseUp(window.hwnd(), x, y);

    FakeSessionWorker* worker = g_start_factory_worker;
    const bool config_ok =
        g_dialog_calls == 1 && g_dialog_capture_ok &&
        g_start_factory_host == L"jump-dialog-target.example" &&
        g_start_factory_user == L"target-user" &&
        g_start_factory_port == 22 && g_start_factory_jump_enabled &&
        g_start_factory_jump_host == L"jump-dialog.example" &&
        g_start_factory_jump_port == 2222 &&
        g_start_factory_jump_user == L"jumper" &&
        g_start_factory_jump_password == L"jump-secret" &&
        g_start_factory_target_proxy_type ==
            static_cast<int>(sutty::ssh::SshProxyType::kNone) &&
        g_start_factory_jump_proxy_type ==
            static_cast<int>(sutty::ssh::SshProxyType::kHttpConnect) &&
        g_start_factory_jump_proxy_host == L"jump-proxy.example" &&
        g_start_factory_jump_proxy_port == 3128 &&
        g_start_factory_jump_proxy_user == L"proxy-user" &&
        g_start_factory_jump_proxy_password == L"proxy-secret";
    const bool verifier_ok = g_start_factory_target_verifier &&
                             g_start_factory_jump_verifier;
    const bool window_ok =
        worker != nullptr && window.session_tab_count_for_testing() == 1 &&
        window.active_tab_id_for_testing() == 1 && window.session_active() &&
        window.session_notify_target_for_testing(1) == window.hwnd();

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    if (worker != nullptr) {
        worker->CompleteStop();
    }
    PumpMessages(window.hwnd(), 500);
    const bool closed = IsWindow(window.hwnd()) == FALSE;
    return config_ok && verifier_ok && window_ok && closed;
}

bool RunDestroyNotificationContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    sutty::SessionTab& tab_a = window.PrepareSessionTabForTesting(101);
    sutty::SessionTab& tab_b = window.PrepareSessionTabForTesting(202);
    const HWND hwnd = window.hwnd();
    const bool before = tab_a.notify_target_for_testing() == hwnd &&
                        tab_b.notify_target_for_testing() == hwnd;
    DestroyWindow(hwnd);
    const bool destroyed = IsWindow(hwnd) == FALSE;
    const bool after = tab_a.notify_target_for_testing() == nullptr &&
                       tab_b.notify_target_for_testing() == nullptr;
    return before && destroyed && after;
}

bool RunTabStripGeometryContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();

    sutty::SessionTab& tab_a = window.PrepareSessionTabForTesting(101);
    tab_a.title = L"alpha";
    sutty::SessionTab& tab_b = window.PrepareSessionTabForTesting(202);
    tab_b.title = L"beta";

    const RECT strip = window.tab_strip_rect_for_testing();
    const RECT rect_a = window.tab_rect_for_testing(101);
    const RECT rect_b = window.tab_rect_for_testing(202);
    const bool geometry_valid =
        strip.right > strip.left && strip.bottom > strip.top &&
        rect_a.left >= strip.left && rect_a.right <= strip.right &&
        rect_b.left >= strip.left && rect_b.right <= strip.right &&
        rect_a.top == strip.top && rect_a.bottom == strip.bottom &&
        rect_b.top == strip.top && rect_b.bottom == strip.bottom &&
        rect_a.right <= rect_b.left;
    const int ax = (rect_a.left + rect_a.right) / 2;
    const int ay = (rect_a.top + rect_a.bottom) / 2;
    const int bx = (rect_b.left + rect_b.right) / 2;
    const int by = (rect_b.top + rect_b.bottom) / 2;
    const bool hit_a = window.tab_at_point_for_testing(ax, ay) == 101;
    const bool hit_b = window.tab_at_point_for_testing(bx, by) == 202;
    const bool outside =
        window.tab_at_point_for_testing(strip.right + 1, ay) == 0 &&
        window.tab_at_point_for_testing(ax, strip.bottom + 1) == 0;
    const bool hidden_default =
        window.tab_rect_for_testing(0).right == 0 &&
        window.tab_rect_for_testing(0).left == 0;

    return geometry_valid && hit_a && hit_b && outside && hidden_default;
}

bool RunTabViewSwitchContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();

    const auto attach = [&](sutty::SessionTab& tab,
                            std::unique_ptr<FakeSessionWorker> worker) {
        tab.grid_columns = columns;
        tab.grid_rows = rows;
        tab.frame_gate.Reset(columns, rows);
        tab.worker = std::move(worker);
        return static_cast<FakeSessionWorker*>(tab.worker.get());
    };
    const auto click_tab = [&](std::uint32_t id) {
        const RECT rect = window.tab_rect_for_testing(id);
        const int x = (rect.left + rect.right) / 2;
        const int y = (rect.top + rect.bottom) / 2;
        SendMouseDown(window.hwnd(), x, y);
        SendMouseUp(window.hwnd(), x, y);
    };

    sutty::SessionTab& tab_a = window.PrepareSessionTabForTesting(101);
    auto worker_a_owner = std::make_unique<FakeSessionWorker>(&tab_a);
    FakeSessionWorker* worker_a = attach(tab_a, std::move(worker_a_owner));
    if (!worker_a->Start(nullptr)) {
        return false;
    }
    auto frame_a = MakeFrame(columns, rows, 1, false, 0, 12, L'A');
    frame_a->screen.cursor.row = 1;
    frame_a->screen.cursor.column = 2;
    worker_a->PushFrame(std::move(frame_a));
    PumpMessages(window.hwnd());
    SendMouseDown(
        window.hwnd(), CellCenterX(window, 0), CellCenterY(window, 0));
    SendMouseMove(
        window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseUp(
        window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    const bool a_ready =
        window.active_tab_id_for_testing() == 101 &&
        window.session_frame_generation_for_testing() == 1 &&
        window.cursor_row() == 1 && window.cursor_column() == 2 &&
        HasMarker(window, L'A') && window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 1;

    sutty::SessionTab& tab_b = window.PrepareSessionTabForTesting(202);
    auto worker_b_owner = std::make_unique<FakeSessionWorker>(&tab_b);
    FakeSessionWorker* worker_b = attach(tab_b, std::move(worker_b_owner));
    if (!worker_b->Start(nullptr)) {
        return false;
    }
    auto frame_b = MakeFrame(columns, rows, 2, false, 0, 5, L'B');
    frame_b->screen.cursor.row = 2;
    frame_b->screen.cursor.column = 3;
    worker_b->PushFrame(std::move(frame_b));
    PumpMessages(window.hwnd());
    const bool b_ready =
        window.active_tab_id_for_testing() == 202 &&
        window.session_frame_generation_for_testing() == 2 &&
        window.cursor_row() == 2 && window.cursor_column() == 3 &&
        HasMarker(window, L'B') && !window.has_selection_for_testing();

    click_tab(101);
    const bool switched_a =
        window.active_tab_id_for_testing() == 101 &&
        window.session_frame_generation_for_testing() == 1 &&
        window.cursor_row() == 1 && window.cursor_column() == 2 &&
        HasMarker(window, L'A') && window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 1;

    click_tab(202);
    const bool switched_b =
        window.active_tab_id_for_testing() == 202 &&
        window.session_frame_generation_for_testing() == 2 &&
        window.cursor_row() == 2 && window.cursor_column() == 3 &&
        HasMarker(window, L'B') && !window.has_selection_for_testing();

    click_tab(202);
    const bool active_click_noop = window.active_tab_id_for_testing() == 202;

    // A resize invalidates every tab's old-grid snapshot. Switching to A must
    // show a blank pending frame, not stretch its old snapshot into the new
    // grid; the next A frame fills the view.
    SetWindowPos(window.hwnd(), nullptr, 0, 0, 640, 480,
                 SWP_NOMOVE | SWP_NOZORDER);
    PumpMessages(window.hwnd());
    const unsigned resized_columns = window.grid_columns();
    const unsigned resized_rows = window.grid_rows();
    click_tab(101);
    const bool stale_a_cleared =
        window.active_tab_id_for_testing() == 101 &&
        !window.has_screen_snapshot_for_testing() &&
        !window.cursor_visible_for_testing() && !HasMarker(window, L'A');
    auto frame_a2 =
        MakeFrame(resized_columns, resized_rows, 4, false, 0, 0, L'D');
    worker_a->PushFrame(std::move(frame_a2));
    PumpMessages(window.hwnd());
    const bool resized_a_ready =
        window.active_tab_id_for_testing() == 101 &&
        window.has_screen_snapshot_for_testing() && HasMarker(window, L'D');

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    worker_a->CompleteStop();
    worker_b->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    const bool closed = IsWindow(window.hwnd()) == FALSE;
    return a_ready && b_ready && switched_a && switched_b &&
           active_click_noop && stale_a_cleared && resized_a_ready && closed;
}

bool RunTabLifecycleContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    // CAND-05: Session() must be safe even before Create() installs the id-0
    // placeholder tab. The old implementation dereferenced active_tab_ here.
    const bool session_before_create = !window.session_active();
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.set_start_failure_modal_suppressed_for_testing(true);
    // P2-02b-1 / P4-07 P4-2: production `+` now opens the connection dialog and
    // publishes a tab only after a worker starts. Keep the tab-lifecycle
    // contract on blank tabs through the explicit test hook instead.
    const unsigned columns = window.grid_columns();
    const unsigned rows = window.grid_rows();

    const auto click_rect = [&](RECT rect) {
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
            return false;
        }
        const int x = (rect.left + rect.right) / 2;
        const int y = (rect.top + rect.bottom) / 2;
        SendMouseDown(window.hwnd(), x, y);
        SendMouseUp(window.hwnd(), x, y);
        return true;
    };
    const auto click_plus = [&] {
        return click_rect(window.tab_new_rect_for_testing());
    };
    const auto click_close = [&](std::uint32_t id) {
        return click_rect(window.tab_close_rect_for_testing(id));
    };
    const auto attach_active = [&](std::unique_ptr<FakeSessionWorker> worker) {
        FakeSessionWorker* raw = worker.get();
        window.AdoptSessionWorkerForTesting(std::move(worker));
        return raw;
    };

    const RECT plus_rect = window.tab_new_rect_for_testing();
    const bool plus_geometry =
        plus_rect.right > plus_rect.left &&
        plus_rect.left >= window.tab_strip_rect_for_testing().left &&
        plus_rect.right <= window.tab_strip_rect_for_testing().right;
    const bool first_blank = window.NewSessionTabForTesting() &&
                             window.session_tab_count_for_testing() == 1 &&
                             window.active_tab_id_for_testing() == 1;
    const bool second_blank = window.NewSessionTabForTesting() &&
                              window.session_tab_count_for_testing() == 2 &&
                              window.active_tab_id_for_testing() == 2;
    const bool close_geometry =
        window.tab_close_rect_for_testing(2).right >
            window.tab_close_rect_for_testing(2).left &&
        window.tab_close_rect_for_testing(2).right <=
            window.tab_rect_for_testing(2).right;
    const bool blank_no_confirmation =
        !window.tab_close_confirmation_required_for_testing(2);

    auto worker_two_owner =
        std::make_unique<FakeSessionWorker>(window.session_observer_for_testing());
    FakeSessionWorker* worker_two = attach_active(std::move(worker_two_owner));
    const bool worker_two_started = worker_two->Start(nullptr);
    const bool worker_needs_confirmation =
        window.tab_close_confirmation_required_for_testing(2);
    worker_two->PushFrame(MakeFrame(columns, rows, 1, false, 0, 4, L'2'));
    PumpMessages(window.hwnd());

    const bool activate_one = window.ActivateSessionTabForTesting(1);
    auto worker_one_owner =
        std::make_unique<FakeSessionWorker>(window.session_observer_for_testing());
    FakeSessionWorker* worker_one = attach_active(std::move(worker_one_owner));
    const bool worker_one_started = worker_one->Start(nullptr);
    worker_one->PushFrame(MakeFrame(columns, rows, 2, false, 0, 6, L'1'));
    PumpMessages(window.hwnd());
    const bool activate_two = window.ActivateSessionTabForTesting(2);

    const bool close_two_click = click_close(2);
    const bool close_two_switched =
        window.active_tab_id_for_testing() == 1 &&
        window.session_tab_closing_for_testing(2) &&
        worker_two->stop_requested();
    worker_two->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    const bool close_two_removed =
        window.session_tab_count_for_testing() == 1 &&
        window.tab_rect_for_testing(2).right == 0 &&
        window.active_tab_id_for_testing() == 1;

    const bool third_blank = window.NewSessionTabForTesting() &&
                             window.session_tab_count_for_testing() == 2 &&
                             window.active_tab_id_for_testing() == 3;
    const bool close_one_click = click_close(1);
    const bool close_one_background =
        window.active_tab_id_for_testing() == 3 &&
        window.session_tab_closing_for_testing(1) &&
        worker_one->stop_requested();
    worker_one->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    const bool close_one_removed =
        window.session_tab_count_for_testing() == 1 &&
        window.tab_rect_for_testing(1).right == 0 &&
        window.active_tab_id_for_testing() == 3;

    // Tab-3 stays alive so the cap/scroll checks can continue in this window;
    // closing the last visible tab quits the window (covered by the pane
    // lifecycle suite).
    bool tab_creation = true;
    for (unsigned i = 0; i < 6; ++i) {
        tab_creation = tab_creation && window.NewSessionTabForTesting();
    }
    const std::uint32_t id_at_seven = window.active_tab_id_for_testing();
    const bool plus_enabled_at_seven =
        window.session_tab_count_for_testing() == 7 &&
        window.tab_new_enabled_for_testing();
    tab_creation = tab_creation && window.NewSessionTabForTesting();
    const std::uint32_t id_at_eight = window.active_tab_id_for_testing();
    SendTabStripWheel(window.hwnd(), WHEEL_DELTA);
    const bool wheel_without_overflow =
        window.session_tab_count_for_testing() == 8 &&
        !window.tab_strip_overflow_for_testing() &&
        window.tab_strip_scroll_for_testing() == 0;
    const bool plus_disabled_at_eight =
        tab_creation && window.session_tab_count_for_testing() == 8 &&
        window.active_tab_id_for_testing() == id_at_eight &&
        !window.tab_new_enabled_for_testing() && !FileNewEnabled(window);
    const bool ninth_rejected =
        !window.NewSessionTabForTesting() &&
        window.session_tab_count_for_testing() == 8 &&
        window.active_tab_id_for_testing() == id_at_eight;
    const bool plus_click_ignored =
        click_plus() && window.session_tab_count_for_testing() == 8 &&
        window.active_tab_id_for_testing() == id_at_eight;
    const bool close_eighth =
        window.RequestCloseSessionTabForTesting(id_at_eight) &&
        window.session_tab_count_for_testing() == 7 &&
        window.active_tab_id_for_testing() == id_at_seven;
    const bool plus_reenabled_after_close =
        close_eighth && window.tab_new_enabled_for_testing() &&
        FileNewEnabled(window);

    DestroyWindow(window.hwnd());

    auto fallback_clipboard = std::make_unique<FakeClipboard>();
    sutty::AppWindow fallback_window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(fallback_clipboard));
    bool session_fallback = fallback_window.Create(SW_HIDE) &&
                            fallback_window.session_object_for_testing() != nullptr;
    fallback_window.ClearActiveSessionForTesting();
    session_fallback = session_fallback && !fallback_window.session_active() &&
                       fallback_window.session_object_for_testing() != nullptr;
    if (fallback_window.hwnd() != nullptr) {
        DestroyWindow(fallback_window.hwnd());
    }

    return session_before_create && session_fallback && plus_geometry &&
           first_blank && second_blank && close_geometry &&
           blank_no_confirmation && worker_two_started &&
           worker_needs_confirmation && worker_one_started && activate_one &&
           activate_two && close_two_click && close_two_switched &&
           close_two_removed && third_blank && close_one_click &&
           close_one_background && close_one_removed &&
           plus_enabled_at_seven &&
           wheel_without_overflow && plus_disabled_at_eight &&
           ninth_rejected && plus_click_ignored && close_eighth &&
           plus_reenabled_after_close;
}

bool RunWindowCloseAllTabsContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.set_start_failure_modal_suppressed_for_testing(true);
    const unsigned columns = window.grid_columns();
    const unsigned rows = window.grid_rows();

    sutty::SessionTab& tab_one = window.PrepareSessionTabForTesting(101);
    auto worker_one_owner = std::make_unique<FakeSessionWorker>(&tab_one);
    FakeSessionWorker* worker_one = worker_one_owner.get();
    tab_one.grid_columns = columns;
    tab_one.grid_rows = rows;
    tab_one.frame_gate.Reset(columns, rows);
    tab_one.worker = std::move(worker_one_owner);
    if (!worker_one->Start(nullptr)) {
        return false;
    }
    worker_one->PushFrame(MakeFrame(columns, rows, 1, false, 0, 3, L'A'));
    PumpMessages(window.hwnd());

    sutty::SessionTab& tab_two = window.PrepareSessionTabForTesting(202);
    auto worker_two_owner = std::make_unique<FakeSessionWorker>(&tab_two);
    FakeSessionWorker* worker_two = worker_two_owner.get();
    tab_two.grid_columns = columns;
    tab_two.grid_rows = rows;
    tab_two.frame_gate.Reset(columns, rows);
    tab_two.worker = std::move(worker_two_owner);
    if (!worker_two->Start(nullptr)) {
        return false;
    }
    worker_two->PushFrame(MakeFrame(columns, rows, 2, false, 0, 5, L'B'));
    PumpMessages(window.hwnd());

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    const bool deferred =
        IsWindow(window.hwnd()) != FALSE &&
        window.session_stop_pending_for_testing() &&
        worker_one->stop_requested() && worker_two->stop_requested();
    worker_one->CompleteStop();
    worker_two->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    return deferred && IsWindow(window.hwnd()) == FALSE;
}

bool RunWindowCloseSharedDeadlineContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.set_start_failure_modal_suppressed_for_testing(true);
    const unsigned columns = window.grid_columns();
    const unsigned rows = window.grid_rows();

    // AUD-06: eight workers that never complete their stop path force the
    // close fallback after the poll budget. With a per-worker 1000 ms wait the
    // UI thread is blocked for ~8 seconds; with one shared deadline it is
    // bounded to roughly one second plus the 50 x 20 ms poll window.
    FakeSessionWorker* workers[8] = {};
    for (unsigned i = 0; i < 8; ++i) {
        sutty::SessionTab& tab =
            window.PrepareSessionTabForTesting(100 + i);
        auto worker = std::make_unique<FakeSessionWorker>(&tab);
        workers[i] = worker.get();
        tab.grid_columns = columns;
        tab.grid_rows = rows;
        tab.frame_gate.Reset(columns, rows);
        tab.worker = std::move(worker);
        if (!workers[i]->Start(nullptr)) {
            return false;
        }
        workers[i]->PushFrame(MakeFrame(columns, rows, i + 1, false, 0, 3,
                                       static_cast<wchar_t>(L'A' + i)));
    }
    PumpMessages(window.hwnd());

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    const ULONGLONG start = GetTickCount64();
    while (IsWindow(window.hwnd()) != FALSE &&
           GetTickCount64() - start < 10000) {
        PumpMessages(window.hwnd(), 10);
    }
    const ULONGLONG elapsed_ms = GetTickCount64() - start;
    g_window_close_shared_ms = elapsed_ms;
    const bool destroyed = IsWindow(window.hwnd()) == FALSE;
    if (!destroyed) {
        for (auto* worker : workers) {
            if (worker != nullptr) {
                worker->CompleteStop();
            }
        }
        PumpMessages(window.hwnd(), 500);
    }
    // A generous ceiling keeps slow CI hosts honest while still separating
    // the old 8 x 1000 ms serial path (~9 s) from the shared-deadline path.
    return destroyed && elapsed_ms < 6500;
}

bool RunTabContextMenuContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.set_start_failure_modal_suppressed_for_testing(true);
    window.set_tab_context_menu_suppressed_for_testing(true);
    const unsigned columns = window.grid_columns();
    const unsigned rows = window.grid_rows();

    sutty::SessionTab& tab_one = window.PrepareSessionTabForTesting(101);
    sutty::SessionTab& tab_two = window.PrepareSessionTabForTesting(202);
    sutty::SessionTab& tab_three = window.PrepareSessionTabForTesting(303);
    (void)tab_one;

    auto worker_two_owner = std::make_unique<FakeSessionWorker>(&tab_two);
    FakeSessionWorker* worker_two = worker_two_owner.get();
    tab_two.grid_columns = columns;
    tab_two.grid_rows = rows;
    tab_two.frame_gate.Reset(columns, rows);
    tab_two.worker = std::move(worker_two_owner);
    if (!worker_two->Start(nullptr)) {
        return false;
    }

    auto worker_three_owner = std::make_unique<FakeSessionWorker>(&tab_three);
    FakeSessionWorker* worker_three = worker_three_owner.get();
    tab_three.grid_columns = columns;
    tab_three.grid_rows = rows;
    tab_three.frame_gate.Reset(columns, rows);
    tab_three.worker = std::move(worker_three_owner);
    if (!worker_three->Start(nullptr)) {
        return false;
    }

    const auto right_click = [&](int x, int y) {
        SendMessageW(window.hwnd(), WM_RBUTTONDOWN, MK_RBUTTON,
                     MAKELPARAM(x, y));
        SendMessageW(window.hwnd(), WM_RBUTTONUP, 0, MAKELPARAM(x, y));
    };
    const auto right_click_rect = [&](RECT rect) {
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
            return false;
        }
        right_click((rect.left + rect.right) / 2,
                    (rect.top + rect.bottom) / 2);
        return true;
    };

    const unsigned opens_before = window.tab_context_open_count_for_testing();
    const bool tab_target =
        right_click_rect(window.tab_rect_for_testing(202)) &&
        window.tab_context_target_for_testing() == 202 &&
        window.tab_context_open_count_for_testing() == opens_before + 1 &&
        window.active_tab_id_for_testing() == 303;
    const bool close_area_target =
        right_click_rect(window.tab_close_rect_for_testing(202)) &&
        window.tab_context_target_for_testing() == 202 &&
        window.tab_context_open_count_for_testing() == opens_before + 2;

    const RECT strip = window.tab_strip_rect_for_testing();
    const int canvas_x = strip.left + 10;
    const int canvas_y = strip.bottom + 20;
    right_click(canvas_x, canvas_y);
    const bool canvas_not_context =
        window.tab_context_target_for_testing() == 202 &&
        window.tab_context_open_count_for_testing() == opens_before + 2;

    const bool close_others = window.CloseOtherSessionTabsForTesting(202);
    const bool others_deferred =
        window.active_tab_id_for_testing() == 202 &&
        window.session_tab_closing_for_testing(303) &&
        worker_three->stop_requested();
    if (!others_deferred) {
        return false;
    }
    worker_three->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    const bool others_removed =
        window.session_tab_count_for_testing() == 1 &&
        window.tab_rect_for_testing(101).right == 0 &&
        window.tab_rect_for_testing(303).right == 0 &&
        window.active_tab_id_for_testing() == 202;

    sutty::SessionTab& tab_four = window.PrepareSessionTabForTesting(404);
    auto worker_four_owner = std::make_unique<FakeSessionWorker>(&tab_four);
    FakeSessionWorker* worker_four = worker_four_owner.get();
    tab_four.grid_columns = columns;
    tab_four.grid_rows = rows;
    tab_four.frame_gate.Reset(columns, rows);
    tab_four.worker = std::move(worker_four_owner);
    if (!worker_four->Start(nullptr)) {
        return false;
    }
    const bool close_right = window.CloseSessionTabsRightOfForTesting(202);
    const bool right_deferred =
        window.active_tab_id_for_testing() == 202 &&
        window.session_tab_closing_for_testing(404) &&
        worker_four->stop_requested();
    if (!right_deferred) {
        return false;
    }
    worker_four->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    const bool right_removed =
        window.session_tab_count_for_testing() == 1 &&
        window.tab_rect_for_testing(404).right == 0 &&
        window.active_tab_id_for_testing() == 202;

    DestroyWindow(window.hwnd());
    return tab_target && close_area_target && canvas_not_context &&
           close_others && others_deferred && others_removed && close_right &&
           right_deferred && right_removed;
}

bool RunTabStripOverflowContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.set_start_failure_modal_suppressed_for_testing(true);
    // Keep scroll/overflow coverage independent of the product eight-tab cap.
    window.SetTabLimitForTesting(16);
    const HWND hwnd = window.hwnd();

    const auto click_rect = [&](RECT rect) {
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
            return false;
        }
        const int x = (rect.left + rect.right) / 2;
        const int y = (rect.top + rect.bottom) / 2;
        SendMouseDown(hwnd, x, y);
        SendMouseUp(hwnd, x, y);
        return true;
    };

    bool created = true;
    for (unsigned i = 0; i < 10; ++i) {
        created = created && window.NewSessionTabForTesting();
    }
    if (!created) {
        DestroyWindow(hwnd);
        return false;
    }
    const bool initial_overflow =
        window.session_tab_count_for_testing() == 10 &&
        window.tab_strip_overflow_for_testing() &&
        window.tab_strip_scroll_for_testing() == 2 &&
        window.tab_strip_scroll_max_for_testing() == 2 &&
        window.tab_rect_for_testing(1).right == 0 &&
        window.tab_rect_for_testing(2).right == 0 &&
        window.tab_rect_for_testing(3).right > 0 &&
        window.tab_rect_for_testing(10).right > 0;
    const bool buttons_geometry =
        window.tab_scroll_button_rect_for_testing(false).right >
            window.tab_scroll_button_rect_for_testing(false).left &&
        window.tab_scroll_button_rect_for_testing(true).right >
            window.tab_scroll_button_rect_for_testing(true).left &&
        window.tab_scroll_button_rect_for_testing(false).right <
            window.tab_rect_for_testing(3).left &&
        window.tab_scroll_button_rect_for_testing(true).left >
            window.tab_rect_for_testing(10).right;

    SendTabStripWheel(hwnd, WHEEL_DELTA);
    const bool wheel_up_one =
        window.tab_strip_scroll_for_testing() == 1 &&
        window.tab_rect_for_testing(2).right > 0 &&
        window.tab_rect_for_testing(10).right == 0;
    SendTabStripWheel(hwnd, WHEEL_DELTA);
    const bool wheel_up_start =
        window.tab_strip_scroll_for_testing() == 0 &&
        window.tab_rect_for_testing(1).right > 0 &&
        window.tab_rect_for_testing(9).right == 0;
    SendTabStripWheel(hwnd, WHEEL_DELTA);
    const bool wheel_start_stays =
        window.tab_strip_scroll_for_testing() == 0;
    const bool left_boundary_click = click_rect(
        window.tab_scroll_button_rect_for_testing(false));
    const bool left_boundary_stays =
        left_boundary_click && window.tab_strip_scroll_for_testing() == 0;

    const bool right_click = click_rect(
        window.tab_scroll_button_rect_for_testing(true));
    const bool right_click_moves =
        right_click && window.tab_strip_scroll_for_testing() == 1 &&
        window.active_tab_id_for_testing() == 10;
    SendTabStripWheel(hwnd, WHEEL_DELTA, true);
    const bool horizontal_right =
        window.tab_strip_scroll_for_testing() == 2 &&
        window.tab_rect_for_testing(10).right > 0;
    SendTabStripWheel(hwnd, WHEEL_DELTA, true);
    const bool horizontal_end_stays =
        window.tab_strip_scroll_for_testing() == 2;
    SendTabStripWheel(hwnd, -WHEEL_DELTA, true);
    const bool horizontal_left =
        window.tab_strip_scroll_for_testing() == 1;

    // Re-activating the current tab is still an explicit visibility request
    // after manual wheel scrolling moved it off-page.
    const bool same_active_reveal =
        window.ActivateSessionTabForTesting(10) &&
        window.tab_strip_scroll_for_testing() == 2 &&
        window.tab_rect_for_testing(10).right > 0;
    // A programmatic switch to a hidden tab must carry the viewport with it,
    // then back to the last tab when it becomes active again.
    const bool switch_hidden =
        window.ActivateSessionTabForTesting(1) &&
        window.active_tab_id_for_testing() == 1 &&
        window.tab_strip_scroll_for_testing() == 0 &&
        window.tab_rect_for_testing(1).right > 0 &&
        window.tab_rect_for_testing(10).right == 0;
    const bool switch_back =
        window.ActivateSessionTabForTesting(10) &&
        window.active_tab_id_for_testing() == 10 &&
        window.tab_strip_scroll_for_testing() == 2 &&
        window.tab_rect_for_testing(10).right > 0;

    const std::uint32_t active_id = window.active_tab_id_for_testing();
    const bool close_keeps_active_visible =
        window.RequestCloseSessionTabForTesting(active_id) &&
        window.session_tab_count_for_testing() == 9 &&
        window.active_tab_id_for_testing() == active_id - 1 &&
        window.tab_strip_scroll_for_testing() == 1 &&
        window.tab_rect_for_testing(active_id).right == 0 &&
        window.tab_rect_for_testing(active_id - 1).right > 0;

    // Narrowing the window reduces the number of fitting tabs; the active tab
    // must remain visible instead of being clipped by the scroll cursor.
    RECT window_rect{};
    GetWindowRect(hwnd, &window_rect);
    const bool resized = SetWindowPos(
        hwnd, nullptr, window_rect.left, window_rect.top, 640, 480,
        SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
    if (!resized) {
        DestroyWindow(hwnd);
        return false;
    }
    window.layout_for_testing();
    const bool narrow_scroll =
        window.tab_strip_scroll_for_testing() == 4 &&
        window.tab_strip_scroll_max_for_testing() == 4 &&
        window.tab_rect_for_testing(4).right == 0 &&
        window.tab_rect_for_testing(5).right > 0 &&
        window.tab_rect_for_testing(active_id - 1).right > 0;

    // More than one b-5a page of tabs must still be covered by "close others";
    // the old fixed eight-element id array stopped collecting at the page size.
    bool added = true;
    for (unsigned i = 0; i < 4; ++i) {
        added = added && window.NewSessionTabForTesting();
    }
    const bool batch_close =
        added && window.session_tab_count_for_testing() == 13 &&
        window.CloseOtherSessionTabsForTesting(6) &&
        window.session_tab_count_for_testing() == 1 &&
        window.active_tab_id_for_testing() == 6 &&
        window.tab_strip_scroll_for_testing() == 0;

    DestroyWindow(hwnd);
    return initial_overflow && buttons_geometry && wheel_up_one &&
           wheel_up_start && wheel_start_stays && left_boundary_stays &&
           right_click_moves && horizontal_right && horizontal_end_stays &&
           horizontal_left && same_active_reveal && switch_hidden &&
           switch_back && close_keeps_active_visible && narrow_scroll &&
           batch_close;
}

bool RunResourceSamplerContract() {
    const sutty::test::ProcessResourceSample sample =
        sutty::test::SampleProcessResources();
    return sample.memory_valid && sample.handles_valid &&
           sample.private_bytes > 0 && sample.handle_count > 0;
}

bool RunPresentationRecordingContract() {
    FakeSessionWorker worker(nullptr);
    bool ok = worker.presentation_active();
    worker.SetPresentationActive(false);
    worker.SetPresentationActive(true);
    const std::vector<std::uint8_t> transitions =
        worker.presentation_transitions();
    ok = ok && transitions.size() == 2 && transitions[0] == 0 &&
         transitions[1] == 1 && worker.presentation_active();
    return ok;
}

bool RunSelectionDragButtonContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    const unsigned columns = window.grid_columns();
    const unsigned rows = window.grid_rows();

    auto worker_owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* worker = worker_owner.get();
    if (!worker->Start(nullptr)) {
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(worker_owner));
    worker->PushFrame(MakeFrame(columns, rows, 1, false, 0, 40, L'S'));
    PumpMessages(window.hwnd());

    const int x0 = CellCenterX(window, 0);
    const int x1 = CellCenterX(window, 1);
    const int y0 = CellCenterY(window, 0);
    SendMouseDown(window.hwnd(), x0, y0);
    const bool drag_started = window.selection_drag_active_for_testing();
    SendMessageW(window.hwnd(), WM_RBUTTONUP, 0, MAKELPARAM(x1, y0));
    const bool right_kept =
        drag_started && window.selection_drag_active_for_testing();
    SendMouseMove(window.hwnd(), x1, y0);
    const bool right_extended =
        right_kept && window.selection_drag_active_for_testing() &&
        window.selection_focus_for_testing().column == 1;
    SendMessageW(window.hwnd(), WM_MBUTTONUP, 0, MAKELPARAM(x1, y0));
    const bool middle_kept =
        right_extended && window.selection_drag_active_for_testing();
    SendMouseUp(window.hwnd(), x1, y0);
    const bool left_ended =
        middle_kept && !window.selection_drag_active_for_testing();
    SendMouseMove(window.hwnd(), CellCenterX(window, 2), y0);
    const bool ended_move_ignored =
        window.selection_focus_for_testing().column == 1;

    const auto bar = window.scrollbar_geometry_for_testing();
    const bool bar_ready = bar.visible && bar.thumb.right > bar.thumb.left &&
                           bar.thumb.bottom > bar.thumb.top;
    const int thumb_x = static_cast<int>((bar.thumb.left + bar.thumb.right) / 2);
    const int thumb_y = static_cast<int>((bar.thumb.top + bar.thumb.bottom) / 2);
    SendMouseDown(window.hwnd(), thumb_x, thumb_y);
    const bool scrollbar_started =
        bar_ready && window.scrollbar_drag_active_for_testing();
    SendMessageW(window.hwnd(), WM_RBUTTONUP, 0, MAKELPARAM(thumb_x, thumb_y));
    const bool scrollbar_right_kept =
        scrollbar_started && window.scrollbar_drag_active_for_testing();
    SendMessageW(window.hwnd(), WM_MBUTTONUP, 0, MAKELPARAM(thumb_x, thumb_y));
    const bool scrollbar_middle_kept =
        scrollbar_right_kept && window.scrollbar_drag_active_for_testing();
    SendMouseUp(window.hwnd(), thumb_x, thumb_y);
    const bool scrollbar_left_ended =
        scrollbar_middle_kept && !window.scrollbar_drag_active_for_testing();

    worker->CompleteStop();
    DestroyWindow(window.hwnd());
    return drag_started && right_kept && right_extended && middle_kept &&
           left_ended && ended_move_ignored && bar_ready && scrollbar_started &&
           scrollbar_right_kept && scrollbar_middle_kept &&
           scrollbar_left_ended;
}

bool RunSelectionAutoScrollContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    const unsigned columns = window.grid_columns();
    const unsigned rows = window.grid_rows();

    auto worker_owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* worker = worker_owner.get();
    if (!worker->Start(nullptr)) {
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(worker_owner));
    worker->PushFrame(MakeFrame(columns, rows, 1, false, 5, 40, L'S'));
    PumpMessages(window.hwnd());

    const int anchor_x = CellCenterX(window, 0);
    const int anchor_y = CellCenterY(window, 0);
    const int grid_top = static_cast<int>(window.grid_origin_y());
    const int grid_bottom =
        grid_top + static_cast<int>(rows * window.grid_cell_height());
    const int above_y = grid_top > 0 ? grid_top - 1 : -20;
    const int below_y = grid_bottom + 5;

    SendMouseDown(window.hwnd(), anchor_x, anchor_y);
    SendMouseMove(window.hwnd(), anchor_x, above_y);
    const bool timer_above =
        window.selection_auto_scroll_active_for_testing() &&
        worker->scroll_requests().empty();
    window.StepSelectionAutoScrollForTesting();
    const bool scroll_top =
        LastRequestIs(*worker, 6) &&
        window.scroll_target_offset_for_testing() == 6;
    window.StepSelectionAutoScrollForTesting();
    const bool scroll_continues =
        scroll_top && LastRequestIs(*worker, 7) &&
        window.scroll_target_offset_for_testing() == 7;

    SendMouseMove(window.hwnd(), anchor_x, CellCenterY(window, 1));
    const bool stopped_inside =
        scroll_continues &&
        !window.selection_auto_scroll_active_for_testing();

    SendMouseMove(window.hwnd(), anchor_x, below_y);
    const bool timer_below =
        stopped_inside && window.selection_auto_scroll_active_for_testing();
    window.StepSelectionAutoScrollForTesting();
    const bool scroll_bottom =
        timer_below && LastRequestIs(*worker, 6) &&
        window.scroll_target_offset_for_testing() == 6;

    SendMessageW(window.hwnd(), WM_CAPTURECHANGED, 0, 0);
    const bool stopped_capture =
        scroll_bottom && !window.selection_auto_scroll_active_for_testing() &&
        !window.selection_drag_active_for_testing();

    SendMouseDown(window.hwnd(), anchor_x, anchor_y);
    SendMouseMove(window.hwnd(), anchor_x, below_y);
    const bool timer_before_up =
        window.selection_auto_scroll_active_for_testing();
    SendMouseUp(window.hwnd(), anchor_x, below_y);
    const bool stopped_up =
        timer_before_up && !window.selection_auto_scroll_active_for_testing();

    SendMouseDown(window.hwnd(), anchor_x, anchor_y);
    SendMouseMove(window.hwnd(), anchor_x, below_y);
    const bool timer_before_switch =
        window.selection_auto_scroll_active_for_testing();
    window.PrepareSessionTabForTesting(900);
    const bool stopped_switch =
        timer_before_switch &&
        !window.selection_auto_scroll_active_for_testing() &&
        !window.selection_drag_active_for_testing();
    const bool back_active = window.ActivateSessionTabForTesting(0);

    SendMouseDown(window.hwnd(), anchor_x, anchor_y);
    SendMouseMove(window.hwnd(), anchor_x, below_y);
    const bool timer_before_stop =
        window.selection_auto_scroll_active_for_testing();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kSessionDisconnect), 0),
        0);
    const bool stopped_session =
        timer_before_stop &&
        !window.selection_auto_scroll_active_for_testing() &&
        !window.selection_drag_active_for_testing() &&
        worker->stop_requested();

    worker->CompleteStop();
    DestroyWindow(window.hwnd());
    return timer_above && scroll_top && scroll_continues && stopped_inside &&
           timer_below && scroll_bottom && stopped_capture && stopped_up &&
           stopped_switch && back_active && stopped_session;
}

bool RunClosingTabsSharedDeadlineContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    window.set_start_failure_modal_suppressed_for_testing(true);
    const unsigned columns = window.grid_columns();
    const unsigned rows = window.grid_rows();

    FakeSessionWorker* workers[8] = {};
    bool setup = true;
    for (unsigned i = 0; i < 8; ++i) {
        sutty::SessionTab& tab = window.PrepareSessionTabForTesting(100 + i);
        auto worker = std::make_unique<FakeSessionWorker>(&tab);
        workers[i] = worker.get();
        tab.grid_columns = columns;
        tab.grid_rows = rows;
        tab.frame_gate.Reset(columns, rows);
        tab.worker = std::move(worker);
        workers[i]->CapStopWaitForTesting(10);
        setup = setup && workers[i]->Start(nullptr);
    }

    bool closing = setup;
    for (unsigned i = 0; i < 8; ++i) {
        closing =
            closing && window.RequestCloseSessionTabForTesting(100 + i);
    }
    for (unsigned poll = 0; poll < 50; ++poll) {
        window.PollCloseTimerForTesting();
    }

    bool shared_deadline = closing;
    bool decreasing = false;
    for (auto* worker : workers) {
        const std::vector<unsigned> timeouts =
            worker != nullptr ? worker->stop_wait_timeouts()
                              : std::vector<unsigned>{};
        shared_deadline =
            shared_deadline && timeouts.size() == 1 &&
            timeouts[0] <= 1000;
        if (!timeouts.empty() && timeouts[0] < 1000) {
            decreasing = true;
        }
    }
    shared_deadline = shared_deadline && decreasing;

    for (auto* worker : workers) {
        if (worker != nullptr) {
            worker->CompleteStop();
        }
    }
    window.PollCloseTimerForTesting();
    DestroyWindow(window.hwnd());
    return shared_deadline;
}

bool RunSessionDrainTimerFallbackContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    window.FailNextSessionDrainTimerForTesting();
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    const bool timer_failed =
        !window.session_drain_timer_active_for_testing() &&
        window.session_drain_timer_failed_for_testing();
    const unsigned columns = window.grid_columns();
    const unsigned rows = window.grid_rows();

    auto worker_owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* worker = worker_owner.get();
    if (!worker->Start(nullptr)) {
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(worker_owner));
    ShowWindow(window.hwnd(), SW_SHOW);
    worker->PushFrame(MakeFrame(columns, rows, 1, false, 0, 3, L'D'));
    const bool before_paint = !window.has_screen_snapshot_for_testing();
    InvalidateRect(window.hwnd(), nullptr, FALSE);
    UpdateWindow(window.hwnd());
    const bool paint_drained =
        window.has_screen_snapshot_for_testing() && HasMarker(window, L'D');
    PumpMessages(window.hwnd());

    worker->CompleteStop();
    DestroyWindow(window.hwnd());
    return timer_failed && before_paint && paint_drained;
}

bool RunTabSwitchHighSurrogateContract() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        return false;
    }
    window.layout_for_testing();
    const unsigned columns = window.grid_columns();
    const unsigned rows = window.grid_rows();

    auto worker_owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* worker = worker_owner.get();
    if (!worker->Start(nullptr)) {
        return false;
    }
    window.AdoptSessionWorkerForTesting(std::move(worker_owner));
    worker->PushFrame(MakeFrame(columns, rows, 1, false, 0, 3, L'H'));
    PumpMessages(window.hwnd());

    const bool initially_empty = worker->inputs().empty();
    SendMessageW(window.hwnd(), WM_CHAR, 0xD83D, 1);
    const bool high_held = worker->inputs().empty();
    window.PrepareSessionTabForTesting(77);
    const bool switched =
        window.active_tab_id_for_testing() == 77 &&
        worker->inputs().size() == 1 &&
        worker->inputs().back() == "\xEF\xBF\xBD";
    const bool back_active = window.ActivateSessionTabForTesting(0);
    SendMessageW(window.hwnd(), WM_CHAR, 0xDE00, 1);
    const bool low_replacement =
        back_active && worker->inputs().size() == 2 &&
        worker->inputs().back() == "\xEF\xBF\xBD";

    worker->CompleteStop();
    DestroyWindow(window.hwnd());
    return initially_empty && high_held && switched && low_replacement;
}

int main() {
    SetProcessDPIAware();
    const bool presentation_record = RunPresentationRecordingContract();
    const bool resource_sampler = RunResourceSamplerContract();
    const bool clipboard_win32 = RunClipboardWin32Contract();
    const bool notification_route = RunNotificationRouteContract();
    const bool tab_isolation = RunTabStateIsolationContract();
    const bool tab_presentation = RunTabPresentationContract();
    const bool start_ownership = RunStartSessionOwnershipContract();
    const bool session_capacity = RunSessionCapacityContract();
    const bool destroy_targets = RunDestroyNotificationContract();
    const bool tab_strip = RunTabStripGeometryContract();
    const bool tab_view_switch = RunTabViewSwitchContract();
    const bool tab_lifecycle = RunTabLifecycleContract();
    const bool tab_overflow = RunTabStripOverflowContract();
    const bool window_close_all = RunWindowCloseAllTabsContract();
    const bool window_close_shared = RunWindowCloseSharedDeadlineContract();
    const bool tab_context = RunTabContextMenuContract();
    const bool connection_entry = RunConnectionEntryContract();
    const bool direct_draft_start = RunDirectDraftStartContract();
    const bool jump_entry = RunJumpConnectionEntryContract();
    const bool selection_drag_button = RunSelectionDragButtonContract();
    const bool selection_auto_scroll = RunSelectionAutoScrollContract();
    const bool closing_tabs_shared = RunClosingTabsSharedDeadlineContract();
    const bool drain_timer_fallback = RunSessionDrainTimerFallbackContract();
    const bool tab_switch_surrogate = RunTabSwitchHighSurrogateContract();

    auto clipboard_owner = std::make_unique<FakeClipboard>();
    FakeClipboard* clipboard = clipboard_owner.get();
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        std::move(clipboard_owner));
    if (!window.Create(SW_HIDE)) {
        std::printf("app_window_view_selection create=failed exit=1\n");
        return 1;
    }
    window.layout_for_testing();
    // P3-03b-2: paste confirmation must never block the automation run. The
    // seam defaults to "yes"; the P3-03b-3 cases below flip it to "no" to
    // prove the cancel path sends zero bytes.
    window.set_paste_confirmation_suppressed_for_testing(true);
    window.set_paste_confirmation_answer_for_testing(true);

    // P2-08a-2: command metadata is the only source for menu text and the
    // generated accelerator table. Font/exit shortcuts stay display-only so
    // the IME path and system Alt+F4 behavior remain unchanged.
    const std::wstring new_text =
        MenuTextForCommand(window, sutty::CommandId::kFileNewSession);
    const std::wstring copy_text =
        MenuTextForCommand(window, sutty::CommandId::kEditCopy);
    const std::wstring paste_text =
        MenuTextForCommand(window, sutty::CommandId::kEditPaste);
    const std::wstring reset_text =
        MenuTextForCommand(window, sutty::CommandId::kViewResetFont);
    const std::wstring about_text =
        MenuTextForCommand(window, sutty::CommandId::kHelpAbout);
    const std::wstring help_text =
        MenuTextForCommand(window, sutty::CommandId::kHelpTopics);
    const std::wstring find_text =
        MenuTextForCommand(window, sutty::CommandId::kEditFind);
    const std::wstring split_right_text =
        MenuTextForCommand(window, sutty::CommandId::kSessionSplitRight);
    const std::wstring split_down_text =
        MenuTextForCommand(window, sutty::CommandId::kSessionSplitDown);
    const std::wstring close_pane_text =
        MenuTextForCommand(window, sutty::CommandId::kSessionClosePane);
    const std::wstring tmux_compat_text =
        MenuTextForCommand(window, sutty::CommandId::kSessionTmuxCompat);
    const std::wstring show_suggestions_text =
        MenuTextForCommand(window, sutty::CommandId::kEditShowSuggestions);
    const std::wstring toggle_suggestions_text =
        MenuTextForCommand(window, sutty::CommandId::kEditToggleAutoSuggest);
    const bool menu_shortcuts =
        new_text.find(L"Ctrl+Shift+N") != std::wstring::npos &&
        copy_text.find(L"Ctrl+Shift+C") != std::wstring::npos &&
        paste_text.find(L"Ctrl+Shift+V") != std::wstring::npos &&
        reset_text.find(L"Ctrl+0") != std::wstring::npos &&
        help_text.find(L"F1") != std::wstring::npos &&
        split_right_text.find(L"Ctrl+Shift+D") != std::wstring::npos &&
        split_down_text.find(L"Ctrl+Shift+E") != std::wstring::npos &&
        close_pane_text.find(L"Ctrl+Shift+W") != std::wstring::npos &&
        tmux_compat_text.find(L"Ctrl+Shift+M") != std::wstring::npos &&
        find_text.find(L"Ctrl+F") != std::wstring::npos &&
        show_suggestions_text.find(L"Ctrl+Shift+Space") !=
            std::wstring::npos &&
        toggle_suggestions_text.find(L'\t') == std::wstring::npos &&
        about_text.find(L'\t') == std::wstring::npos;

    const std::vector<ACCEL> accelerators =
        ReadAccelerators(window.accelerator_for_testing());
    const bool accelerator_contract =
        accelerators.size() == 9 &&
        HasAccelerator(accelerators, sutty::CommandId::kFileNewSession,
                       FCONTROL | FSHIFT, 'N') &&
        HasAccelerator(accelerators, sutty::CommandId::kEditCopy,
                       FCONTROL | FSHIFT, 'C') &&
        HasAccelerator(accelerators, sutty::CommandId::kEditPaste,
                       FCONTROL | FSHIFT, 'V') &&
        HasAccelerator(accelerators, sutty::CommandId::kEditShowSuggestions,
                       FCONTROL | FSHIFT, VK_SPACE) &&
        HasAccelerator(accelerators, sutty::CommandId::kHelpTopics, 0, VK_F1) &&
        HasAccelerator(accelerators, sutty::CommandId::kSessionSplitRight,
                       FCONTROL | FSHIFT, 'D') &&
        HasAccelerator(accelerators, sutty::CommandId::kSessionSplitDown,
                       FCONTROL | FSHIFT, 'E') &&
        HasAccelerator(accelerators, sutty::CommandId::kSessionClosePane,
                       FCONTROL | FSHIFT, 'W') &&
        HasAccelerator(accelerators, sutty::CommandId::kSessionTmuxCompat,
                       FCONTROL | FSHIFT, 'M') &&
        !HasAccelerator(accelerators, sutty::CommandId::kFileExit, FALT,
                        VK_F4) &&
        !HasAccelerator(accelerators, sutty::CommandId::kViewResetFont,
                        FCONTROL, '0');

    // P3-1/SUT-34: a window without a session is not an input target. Both
    // the menu command and the accelerator must report that state instead of
    // silently dropping the paste before the clipboard is read.
    const bool paste_menu_before_session = !EditPasteEnabled(window);
    clipboard->SetReadText(L"before session");
    const unsigned reads_before_inactive_paste = clipboard->read_calls();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_no_session_command =
        clipboard->read_calls() == reads_before_inactive_paste &&
        ContainsText(window.status_text_for_testing(),
                     L"paste failed: session not ready");
    const bool paste_no_session_shortcut =
        SendPasteAccelerator(window) &&
        clipboard->read_calls() == reads_before_inactive_paste &&
        ContainsText(window.status_text_for_testing(),
                     L"paste failed: session not ready");
    const bool paste_no_session =
        paste_menu_before_session && paste_no_session_command &&
        paste_no_session_shortcut;

    const unsigned rows = window.grid_rows();
    const unsigned columns = window.grid_columns();
    const int page_lines = rows > 1 ? static_cast<int>(rows) - 1 : 1;

    auto fake_owner = std::make_unique<FakeSessionWorker>(
        window.session_observer_for_testing());
    FakeSessionWorker* fake = fake_owner.get();
    if (!fake->Start(nullptr)) {
        std::printf("app_window_view_selection fake_start=failed exit=1\n");
        return 1;
    }
    window.AdoptSessionWorkerForTesting(std::move(fake_owner));

    fake->PushFrame(MakeFrame(columns, rows, 1, false, 0, 40, L'A'));
    PumpMessages(window.hwnd());
    const bool initial =
        window.has_screen_snapshot_for_testing() && HasMarker(window, L'A') &&
        window.scroll_max_offset_for_testing() == 40 &&
        window.scroll_target_offset_for_testing() == 0 &&
        !window.scroll_target_pending_for_testing();
    const bool copy_menu_initial = !EditCopyEnabled(window);
    const bool paste_menu_initial = EditPasteEnabled(window);
    const unsigned writes_before_empty = clipboard->write_calls();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditCopy), 0),
        0);
    const bool empty_copy = !window.has_selection_for_testing() &&
                            clipboard->write_calls() == writes_before_empty &&
                            !ContainsText(
                                window.status_text_for_testing(),
                                L"copy failed");

    // Two half-notch deltas accumulate into one 3-line wheel step.
    SendWheel(window.hwnd(), WHEEL_DELTA / 2);
    const bool half_notch_kept =
        fake->scroll_requests().empty() &&
        window.scroll_target_offset_for_testing() == 0;
    SendWheel(window.hwnd(), WHEEL_DELTA / 2);
    const bool wheel_three =
        half_notch_kept && fake->scroll_requests().size() == 1 &&
        LastRequestIs(*fake, 3) &&
        window.scroll_target_offset_for_testing() == 3 &&
        window.scroll_target_pending_for_testing();

    // A pre-scroll frame must not overwrite the newer user target.
    fake->PushFrame(MakeFrame(columns, rows, 2, false, 1, 40, L'B'));
    PumpMessages(window.hwnd());
    const bool target_held =
        window.scroll_target_offset_for_testing() == 3 &&
        window.scroll_target_pending_for_testing() &&
        fake->scroll_requests().size() == 1;

    fake->PushFrame(MakeFrame(columns, rows, 3, false, 3, 40, L'C'));
    PumpMessages(window.hwnd());
    const bool wheel_settled =
        window.scroll_target_offset_for_testing() == 3 &&
        !window.scroll_target_pending_for_testing();

    // Scrolling down to zero re-enters bottom-follow mode.
    SendWheel(window.hwnd(), -WHEEL_DELTA);
    const bool wheel_bottom_requested =
        LastRequestIs(*fake, 0) &&
        window.scroll_target_offset_for_testing() == 0 &&
        window.scroll_target_pending_for_testing();
    fake->PushFrame(MakeFrame(columns, rows, 4, false, 0, 40, L'D'));
    PumpMessages(window.hwnd());
    const bool wheel_bottom =
        wheel_bottom_requested &&
        window.scroll_target_offset_for_testing() == 0 &&
        !window.scroll_target_pending_for_testing();

    // A large wheel step clamps to max; another upward notch is a no-op.
    SendWheel(window.hwnd(), WHEEL_DELTA * 20);
    const bool wheel_top_requested =
        LastRequestIs(*fake, 40) &&
        window.scroll_target_offset_for_testing() == 40 &&
        window.scroll_target_pending_for_testing();
    fake->PushFrame(MakeFrame(columns, rows, 5, false, 40, 40, L'E'));
    PumpMessages(window.hwnd());
    const std::size_t requests_at_top = fake->scroll_requests().size();
    SendWheel(window.hwnd(), WHEEL_DELTA);
    const bool wheel_top =
        wheel_top_requested &&
        fake->scroll_requests().size() == requests_at_top &&
        window.scroll_target_offset_for_testing() == 40 &&
        !window.scroll_target_pending_for_testing();

    // Leave the top before the keyboard/scroll-view checks so PageUp has room.
    SendKey(window, VK_END, false, true);
    const bool ctrl_end_requested =
        LastRequestIs(*fake, 0) &&
        window.scroll_target_offset_for_testing() == 0 &&
        window.scroll_target_pending_for_testing();
    fake->PushFrame(MakeFrame(columns, rows, 6, false, 0, 40, L'Z'));
    PumpMessages(window.hwnd());
    const bool ctrl_end =
        ctrl_end_requested && !window.scroll_target_pending_for_testing();

    SendKey(window, VK_PRIOR, true, false);
    const bool page_up_requested =
        LastRequestIs(*fake, page_lines) &&
        window.scroll_target_offset_for_testing() == page_lines &&
        window.scroll_target_pending_for_testing();
    fake->PushFrame(
        MakeFrame(columns, rows, 7, false, page_lines, 40, L'F'));
    PumpMessages(window.hwnd());
    const bool page_up =
        page_up_requested &&
        !window.scroll_target_pending_for_testing();

    SendKey(window, VK_NEXT, true, false);
    const bool page_down_requested =
        LastRequestIs(*fake, 0) &&
        window.scroll_target_offset_for_testing() == 0 &&
        window.scroll_target_pending_for_testing();
    fake->PushFrame(MakeFrame(columns, rows, 8, false, 0, 40, L'G'));
    PumpMessages(window.hwnd());
    const bool page_down =
        page_down_requested &&
        !window.scroll_target_pending_for_testing();

    SendKey(window, VK_HOME, false, true);
    const bool home_requested =
        LastRequestIs(*fake, 40) &&
        window.scroll_target_offset_for_testing() == 40 &&
        window.scroll_target_pending_for_testing();
    fake->PushFrame(MakeFrame(columns, rows, 9, false, 40, 40, L'H'));
    PumpMessages(window.hwnd());
    const bool ctrl_home =
        home_requested && !window.scroll_target_pending_for_testing();


    // Unmodified PageUp/PageDown/Home/End are still terminal input, not scroll
    // commands. The first one while scrolled follows snapOnInput and requests
    // one return-to-bottom; subsequent keys add no scroll traffic.
    const std::size_t attempts_before_plain = fake->scroll_attempts().size();
    const std::size_t inputs_before_plain = fake->inputs().size();
    const std::size_t keys_before_plain = fake->key_events().size();
    SendKey(window, VK_PRIOR);
    SendKey(window, VK_NEXT);
    const bool plain_pages_sent =
        fake->scroll_attempts().size() == attempts_before_plain + 1 &&
        LastRequestIs(*fake, 0) &&
        window.scroll_target_offset_for_testing() == 0 &&
        window.scroll_target_pending_for_testing() &&
        fake->inputs().size() == inputs_before_plain &&
        fake->key_events().size() == keys_before_plain + 2 &&
        HasKey(*fake, sutty::terminal::Key::kPageUp) &&
        HasKey(*fake, sutty::terminal::Key::kPageDown);
    const std::size_t attempts_after_plain_pages =
        fake->scroll_attempts().size();
    SendKey(window, VK_HOME);
    SendKey(window, VK_END);
    const bool plain_home_end_sent =
        HasKey(*fake, sutty::terminal::Key::kHome) &&
        HasKey(*fake, sutty::terminal::Key::kEnd) &&
        fake->inputs().size() == inputs_before_plain &&
        fake->scroll_attempts().size() == attempts_after_plain_pages;
    const bool plain_keys = plain_pages_sent && plain_home_end_sent;

    // Alternate screen never scrolls, even when the primary range returns.
    // The frame carries a non-zero max to prove the alt flag alone hides the
    // overlay and resets the consumed range.
    fake->PushFrame(MakeFrame(columns, rows, 10, true, 0, 40, L'V'));
    PumpMessages(window.hwnd());
    const bool alt_ready =
        HasMarker(window, L'V') &&
        window.scroll_max_offset_for_testing() == 0 &&
        window.scroll_target_offset_for_testing() == 0 &&
        !window.scrollbar_geometry_for_testing().visible;
    const std::size_t attempts_before_alt = fake->scroll_attempts().size();
    SendWheel(window.hwnd(), WHEEL_DELTA);
    SendKey(window, VK_PRIOR, true, false);
    SendKey(window, VK_HOME, false, true);
    const bool alt_ignored =
        alt_ready &&
        fake->scroll_attempts().size() == attempts_before_alt &&
        window.scroll_max_offset_for_testing() == 0 &&
        window.scroll_target_offset_for_testing() == 0 &&
        !window.scroll_target_pending_for_testing();

    fake->PushFrame(MakeFrame(columns, rows, 11, false, 0, 40, L'P'));
    PumpMessages(window.hwnd());
    SendWheel(window.hwnd(), WHEEL_DELTA);
    const bool alt_restore_requested =
        LastRequestIs(*fake, 3) &&
        window.scroll_max_offset_for_testing() == 40 &&
        window.scroll_target_offset_for_testing() == 3;
    fake->PushFrame(MakeFrame(columns, rows, 12, false, 3, 40, L'Q'));
    PumpMessages(window.hwnd());
    const bool alt_restore =
        alt_restore_requested &&
        !window.scroll_target_pending_for_testing();

    // Once a request has settled, output-driven offset changes become the new
    // target. The next wheel step starts from that actual offset, not 3.
    fake->PushFrame(MakeFrame(columns, rows, 13, false, 5, 42, L'R'));
    PumpMessages(window.hwnd());
    const bool output_target =
        window.scroll_target_offset_for_testing() == 5 &&
        !window.scroll_target_pending_for_testing();
    SendWheel(window.hwnd(), WHEEL_DELTA);
    const bool output_used =
        LastRequestIs(*fake, 8) &&
        window.scroll_target_offset_for_testing() == 8;
    fake->PushFrame(MakeFrame(columns, rows, 14, false, 8, 42, L'S'));
    PumpMessages(window.hwnd());
    const bool output_follow =
        output_target && output_used &&
        !window.scroll_target_pending_for_testing();

    // A rejected PostScroll keeps the latest target and retries on the next
    // worker wake-up without blocking the UI.
    const std::size_t attempts_before_retry = fake->scroll_attempts().size();
    const std::size_t accepted_before_retry = fake->scroll_requests().size();
    fake->FailNextScroll();
    SendWheel(window.hwnd(), WHEEL_DELTA * 2);
    const bool retry_kept =
        window.scroll_target_offset_for_testing() == 14 &&
        window.scroll_target_pending_for_testing() &&
        fake->scroll_attempts().size() == attempts_before_retry + 1 &&
        fake->scroll_requests().size() == accepted_before_retry;
    fake->NotifyStateChanged();
    PumpMessages(window.hwnd());
    const bool retry_sent =
        fake->scroll_attempts().size() == attempts_before_retry + 2 &&
        fake->scroll_requests().size() == accepted_before_retry + 1 &&
        LastRequestIs(*fake, 14) &&
        window.scroll_target_offset_for_testing() == 14 &&
        window.scroll_target_pending_for_testing();
    fake->PushFrame(MakeFrame(columns, rows, 15, false, 14, 42, L'T'));
    PumpMessages(window.hwnd());
    const bool retry =
        retry_kept && retry_sent &&
        !window.scroll_target_pending_for_testing();

    // Ctrl+End returns to bottom-follow; later output keeps offset zero and
    // does not manufacture another scroll request.
    SendKey(window, VK_END, false, true);
    const bool bottom_requested =
        LastRequestIs(*fake, 0) &&
        window.scroll_target_pending_for_testing();
    fake->PushFrame(MakeFrame(columns, rows, 16, false, 0, 42, L'U'));
    PumpMessages(window.hwnd());
    const std::size_t requests_at_bottom = fake->scroll_requests().size();
    fake->PushFrame(MakeFrame(columns, rows, 17, false, 0, 44, L'W'));
    PumpMessages(window.hwnd());
    const bool bottom_follow =
        bottom_requested &&
        fake->scroll_requests().size() == requests_at_bottom &&
        window.scroll_target_offset_for_testing() == 0 &&
        !window.scroll_target_pending_for_testing();

    // P1-07a-3: overlay geometry. At offset 0 the thumb sits at the bottom;
    // the track covers the last 10 DIP of the grid without changing its width.
    const int grid_left = static_cast<int>(window.grid_origin_x());
    const int grid_top = static_cast<int>(window.grid_origin_y());
    const int grid_right =
        grid_left + static_cast<int>(columns * window.grid_cell_width());
    const int grid_bottom =
        grid_top + static_cast<int>(rows * window.grid_cell_height());
    const int track_height = grid_bottom - grid_top;
    const long long content_rows = static_cast<long long>(rows) + 44;
    const int expected_thumb_height = std::max(
        16,
        static_cast<int>(
            (static_cast<long long>(track_height) * rows + content_rows / 2) /
            content_rows));

    sutty::app::ScrollbarGeometry bar =
        window.scrollbar_geometry_for_testing();
    const bool scrollbar_geometry =
        bar.visible && bar.scroll_max_offset == 44 &&
        bar.track.left == grid_right - 10 && bar.track.top == grid_top &&
        bar.track.right == grid_right && bar.track.bottom == grid_bottom &&
        bar.thumb.left == bar.track.left && bar.thumb.right == bar.track.right &&
        bar.thumb.Height() == expected_thumb_height &&
        bar.thumb.bottom == bar.track.bottom &&
        bar.thumb_travel == track_height - expected_thumb_height &&
        !window.scrollbar_drag_active_for_testing();

    // No retained history hides the overlay; restoring the range brings it back.
    fake->PushFrame(MakeFrame(columns, rows, 18, false, 0, 0, L'X'));
    PumpMessages(window.hwnd());
    const bool no_history_hidden =
        window.scroll_max_offset_for_testing() == 0 &&
        !window.scrollbar_geometry_for_testing().visible;
    fake->PushFrame(MakeFrame(columns, rows, 19, false, 0, 44, L'Y'));
    PumpMessages(window.hwnd());
    const bool range_restored =
        window.scroll_max_offset_for_testing() == 44 &&
        window.scrollbar_geometry_for_testing().visible;

    // A track click above the thumb pages up; a click below it pages down.
    bar = window.scrollbar_geometry_for_testing();
    const int track_x = (bar.track.left + bar.track.right) / 2;
    SendMouseDown(window.hwnd(), track_x, bar.track.top + 2);
    SendMouseUp(window.hwnd(), track_x, bar.track.top + 2);
    const bool track_page_requested =
        LastRequestIs(*fake, page_lines) &&
        window.scroll_target_offset_for_testing() == page_lines &&
        window.scroll_target_pending_for_testing() &&
        !window.scrollbar_drag_active_for_testing();
    fake->PushFrame(
        MakeFrame(columns, rows, 20, false, page_lines, 44, L'Z'));
    PumpMessages(window.hwnd());
    const bool track_page_up =
        track_page_requested && !window.scroll_target_pending_for_testing();

    bar = window.scrollbar_geometry_for_testing();
    const int below_y = bar.thumb.bottom + 4;
    const bool below_is_track = below_y < bar.track.bottom;
    SendMouseDown(window.hwnd(), track_x, below_y);
    SendMouseUp(window.hwnd(), track_x, below_y);
    const bool track_below_requested =
        LastRequestIs(*fake, 0) &&
        window.scroll_target_offset_for_testing() == 0 &&
        window.scroll_target_pending_for_testing();
    fake->PushFrame(MakeFrame(columns, rows, 21, false, 0, 44, L'a'));
    PumpMessages(window.hwnd());
    const bool track_page_down =
        below_is_track && track_below_requested &&
        !window.scroll_target_pending_for_testing();

    // Thumb drag maps the absolute thumb-top position, not incremental mouse
    // deltas. Dragging to the track top requests max; dragging to the bottom
    // requests 0.
    bar = window.scrollbar_geometry_for_testing();
    const int thumb_height = bar.thumb.Height();
    const int grab_px = thumb_height / 2;
    const int thumb_x = (bar.thumb.left + bar.thumb.right) / 2;
    SendMouseDown(window.hwnd(), thumb_x, bar.thumb.top + grab_px);
    const bool drag_started =
        window.scrollbar_drag_active_for_testing();
    SendMouseMove(window.hwnd(), thumb_x, bar.track.top + grab_px);
    const bool drag_top_requested =
        LastRequestIs(*fake, 44) &&
        window.scroll_target_offset_for_testing() == 44 &&
        window.scroll_target_pending_for_testing() &&
        window.scrollbar_drag_active_for_testing();
    SendMouseUp(window.hwnd(), thumb_x, bar.track.top + grab_px);
    const bool drag_released = !window.scrollbar_drag_active_for_testing();
    fake->PushFrame(MakeFrame(columns, rows, 22, false, 44, 44, L'b'));
    PumpMessages(window.hwnd());
    const bool drag_to_top =
        drag_started && drag_top_requested && drag_released &&
        !window.scroll_target_pending_for_testing();

    bar = window.scrollbar_geometry_for_testing();
    SendMouseDown(window.hwnd(), thumb_x, bar.thumb.top + grab_px);
    SendMouseMove(
        window.hwnd(), thumb_x, bar.track.bottom - thumb_height + grab_px);
    const bool drag_bottom_requested =
        LastRequestIs(*fake, 0) &&
        window.scroll_target_offset_for_testing() == 0 &&
        window.scroll_target_pending_for_testing() &&
        window.scrollbar_drag_active_for_testing();
    SendMouseUp(window.hwnd(), thumb_x, bar.track.bottom - thumb_height + grab_px);
    fake->PushFrame(MakeFrame(columns, rows, 23, false, 0, 44, L'c'));
    PumpMessages(window.hwnd());
    const bool drag_to_bottom =
        drag_bottom_requested &&
        !window.scrollbar_drag_active_for_testing() &&
        !window.scroll_target_pending_for_testing();

    // A huge history range exercises the 16px minimum thumb.
    fake->PushFrame(MakeFrame(columns, rows, 24, false, 0, 100000, L'd'));
    PumpMessages(window.hwnd());
    bar = window.scrollbar_geometry_for_testing();
    const bool minimum_thumb =
        bar.visible && bar.thumb.Height() == 16 &&
        bar.thumb.bottom == bar.track.bottom;

    // P1-07b-3: grid hit-testing and absolute-line selection. A wide glyph at
    // row 1/col 1 has a tail at col 2; selecting the tail must snap to the lead.
    std::shared_ptr<FrameSnapshot> selection_frame =
        MakeSelectionFrame(columns, rows, 25, 3000);
    if (columns > 2 && rows > 4) {
        selection_frame->screen.lines[1].cells[1].cluster = L"中";
        selection_frame->screen.lines[1].cells[1].width_cells = 2;
        selection_frame->screen.lines[1].cells[2].cluster.clear();
        selection_frame->screen.lines[1].cells[2].width_cells = 0;
    }
    fake->PushFrame(std::move(selection_frame));
    PumpMessages(window.hwnd());
    const bool selection_ready =
        window.has_screen_snapshot_for_testing() &&
        !window.has_selection_for_testing();

    SendMouseDown(
        window.hwnd(), CellCenterX(window, 2), CellCenterY(window, 1));
    const bool tail_snap =
        window.selection_drag_active_for_testing() &&
        window.has_selection_for_testing() &&
        window.selection_anchor_for_testing().line_id == 3001 &&
        window.selection_anchor_for_testing().column == 1 &&
        window.selection_focus_for_testing().line_id == 3001 &&
        window.selection_focus_for_testing().column == 1 &&
        window.selection_span_count_for_testing() == 1 &&
        SpanIs(window, 0, 1, 1, 1);
    SendMouseUp(
        window.hwnd(), CellCenterX(window, 2), CellCenterY(window, 1));
    const bool tail_snap_released =
        tail_snap && !window.selection_drag_active_for_testing() &&
        window.has_selection_for_testing();

    // P1-07b-4: a live selection enables Edit > Copy; the command copies the
    // worker's UTF-8 through the injected clipboard as CRLF UTF-16.
    const bool copy_menu_selected = EditCopyEnabled(window);
    fake->SetCopyText("one\ntwo");
    const unsigned writes_before_command = clipboard->write_calls();
    const std::size_t ranges_before_command = fake->copy_ranges().size();
    const std::size_t inputs_before_command = fake->inputs().size();
    const std::uint64_t generation_before_command =
        window.session_frame_generation_for_testing();
    const int scroll_before_command =
        window.scroll_target_offset_for_testing();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditCopy), 0),
        0);
    const std::vector<sutty::terminal::TextRange> command_ranges =
        fake->copy_ranges();
    const bool copy_command =
        copy_menu_selected &&
        clipboard->write_calls() == writes_before_command + 1 &&
        clipboard->owner() == window.hwnd() &&
        clipboard->last_text() == L"one\r\ntwo" &&
        command_ranges.size() == ranges_before_command + 1 &&
        RangeIs(command_ranges.back(), 3001, 1, 3001, 2) &&
        fake->inputs().size() == inputs_before_command &&
        window.session_frame_generation_for_testing() ==
            generation_before_command &&
        window.scroll_target_offset_for_testing() == scroll_before_command &&
        window.has_selection_for_testing() &&
        !ContainsText(window.status_text_for_testing(), L"copy failed");

    // The registered Ctrl+Shift+C accelerator must invoke the same command
    // without sending a character to the shell.
    fake->SetCopyText("three\nfour");
    const unsigned writes_before_shortcut = clipboard->write_calls();
    const std::size_t inputs_before_shortcut = fake->inputs().size();
    const bool accelerator_translated = SendCopyAccelerator(window);
    const bool copy_shortcut =
        accelerator_translated &&
        clipboard->write_calls() == writes_before_shortcut + 1 &&
        clipboard->last_text() == L"three\r\nfour" &&
        fake->inputs().size() == inputs_before_shortcut &&
        window.session_frame_generation_for_testing() ==
            generation_before_command &&
        window.scroll_target_offset_for_testing() == scroll_before_command &&
        window.has_selection_for_testing();

    SendMouseDown(
        window.hwnd(), CellCenterX(window, 2), CellCenterY(window, 0));
    SendMouseMove(
        window.hwnd(), CellCenterX(window, 4), CellCenterY(window, 2));
    SendMouseUp(
        window.hwnd(), CellCenterX(window, 4), CellCenterY(window, 2));
    const bool drag_multi =
        window.has_selection_for_testing() &&
        !window.selection_drag_active_for_testing() &&
        window.selection_span_count_for_testing() == 3 &&
        SpanIs(window, 0, 0, 2, columns - 2) &&
        SpanIs(window, 1, 1, 0, columns) &&
        SpanIs(window, 2, 2, 0, 5);

    SendShiftMouseDown(
        window, CellCenterX(window, 1), CellCenterY(window, 3));
    SendMouseUp(
        window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 3));
    const bool shift_click =
        window.has_selection_for_testing() &&
        !window.selection_drag_active_for_testing() &&
        window.selection_anchor_for_testing().line_id == 3000 &&
        window.selection_anchor_for_testing().column == 2 &&
        window.selection_focus_for_testing().line_id == 3003 &&
        window.selection_focus_for_testing().column == 1 &&
        window.selection_span_count_for_testing() == 4 &&
        SpanIs(window, 3, 3, 0, 2);

    // Absolute line ids keep the selection stable across a scrolled frame;
    // only the visible spans are recomputed.
    fake->PushFrame(MakeSelectionFrame(columns, rows, 26, 3001));
    PumpMessages(window.hwnd());
    const bool scrolled_spans =
        window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 3 &&
        SpanIs(window, 0, 0, 0, columns) &&
        SpanIs(window, 1, 1, 0, columns) &&
        SpanIs(window, 2, 2, 0, 2);

    // Worker busy and clipboard failures retain the selection and show a safe
    // status; a later successful copy clears that status.
    fake->FailNextCopy(sutty::session::SessionErrorCode::kBusy);
    const unsigned writes_before_busy = clipboard->write_calls();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditCopy), 0),
        0);
    const bool copy_busy =
        window.has_selection_for_testing() &&
        clipboard->write_calls() == writes_before_busy &&
        ContainsText(window.status_text_for_testing(), L"copy failed: busy");

    fake->SetCopyText("retry");
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditCopy), 0),
        0);
    const bool copy_recovered =
        window.has_selection_for_testing() &&
        !ContainsText(window.status_text_for_testing(), L"copy failed");

    fake->SetCopyText("clipboard\nfailure");
    clipboard->FailNextWrite();
    const unsigned writes_before_clipboard_failure = clipboard->write_calls();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditCopy), 0),
        0);
    const bool clipboard_failure =
        window.has_selection_for_testing() &&
        clipboard->write_calls() == writes_before_clipboard_failure + 1 &&
        ContainsText(window.status_text_for_testing(),
                     L"copy failed: clipboard unavailable");

    // Losing capture cancels the drag but retains the already-selected range.
    SendMouseDown(
        window.hwnd(), CellCenterX(window, 3), CellCenterY(window, 3));
    const bool cancel_drag_started =
        window.selection_drag_active_for_testing() &&
        window.selection_span_count_for_testing() == 1;
    SendMessageW(window.hwnd(), WM_CAPTURECHANGED, 0, 0);
    const bool capture_cancel =
        cancel_drag_started && !window.selection_drag_active_for_testing() &&
        window.has_selection_for_testing() &&
        window.selection_focus_for_testing().line_id == 3004 &&
        window.selection_focus_for_testing().column == 3 &&
        window.selection_span_count_for_testing() == 1 &&
        SpanIs(window, 0, 3, 3, 1);

    // Drag points outside the grid clamp to the nearest visible cell.
    SendMouseDown(
        window.hwnd(), CellCenterX(window, 0), CellCenterY(window, 0));
    SendMouseMove(window.hwnd(), -20, -20);
    const bool clamp_top =
        window.selection_focus_for_testing().line_id == 3001 &&
        window.selection_focus_for_testing().column == 0 &&
        window.selection_span_count_for_testing() == 1 &&
        SpanIs(window, 0, 0, 0, 1);
    const int outside_x =
        static_cast<int>(window.grid_origin_x()) +
        static_cast<int>(columns * window.grid_cell_width()) + 20;
    const int outside_y =
        static_cast<int>(window.grid_origin_y()) +
        static_cast<int>(rows * window.grid_cell_height()) + 20;
    SendMouseMove(window.hwnd(), outside_x, outside_y);
    const bool clamp_bottom =
        window.selection_focus_for_testing().line_id == 3001 + rows - 1 &&
        window.selection_focus_for_testing().column == columns - 1 &&
        window.selection_span_count_for_testing() == rows &&
        SpanIs(window, 0, 0, 0, columns) &&
        SpanIs(window, rows - 1, rows - 1, 0, columns);
    SendMouseUp(window.hwnd(), outside_x, outside_y);
    const bool clamp_points = clamp_top && clamp_bottom;

    // An expired absolute range clears the selection, disables Copy, and
    // exposes a bounded status instead of copying stale text.
    fake->FailNextCopy(sutty::session::SessionErrorCode::kInvalidArgument);
    const unsigned writes_before_invalid = clipboard->write_calls();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditCopy), 0),
        0);
    const bool copy_invalid =
        !window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 0 &&
        !EditCopyEnabled(window) &&
        clipboard->write_calls() == writes_before_invalid &&
        ContainsText(window.status_text_for_testing(),
                     L"copy failed: selection expired");

    // P1-07c-2: Paste is enabled whenever the session accepts input. The
    // command must read through the injected clipboard, normalize the whole
    // payload, and enqueue it as one atomic PostInput request.
    clipboard->SetReadText(L"one\r\ntwo");
    const unsigned reads_before_paste = clipboard->read_calls();
    const std::size_t inputs_before_paste = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const std::vector<std::string> paste_inputs = fake->inputs();
    const bool paste_command =
        clipboard->read_calls() == reads_before_paste + 1 &&
        clipboard->read_owner() == window.hwnd() &&
        paste_inputs.size() == inputs_before_paste + 1 &&
        paste_inputs.back() == "one\rtwo" &&
        window.pending_input_for_testing().empty() &&
        !ContainsText(window.status_text_for_testing(), L"paste failed");

    // The registered Ctrl+Shift+V accelerator takes the same path and never
    // sends a literal 'V' to the shell.
    clipboard->SetReadText(L"three\nfour");
    const std::size_t inputs_before_paste_shortcut = fake->inputs().size();
    const bool paste_accelerator_translated = SendPasteAccelerator(window);
    const std::vector<std::string> shortcut_inputs = fake->inputs();
    const bool paste_shortcut =
        paste_accelerator_translated &&
        shortcut_inputs.size() == inputs_before_paste_shortcut + 1 &&
        shortcut_inputs.back() == "three\rfour" &&
        !HasInput(*fake, "V");

    // NUL is removed; CRLF, bare CR, and bare LF each become one PTY Enter.
    clipboard->SetReadText(std::wstring(L"a\0b\r\nc\rd\ne", 10));
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_newlines =
        !fake->inputs().empty() &&
        fake->inputs().back() == "ab\rc\rd\re";

    // A valid surrogate pair becomes one scalar; each unpaired half becomes
    // U+FFFD instead of being silently dropped.
    clipboard->SetReadText(
        std::wstring(L"\xD83D\xDE00|\xD83Dx|\xDE00y", 8));
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_surrogates =
        !fake->inputs().empty() &&
        fake->inputs().back() ==
        "\xF0\x9F\x98\x80|\xEF\xBF\xBDx|\xEF\xBF\xBDy";

    clipboard->SetReadText(L"");
    const std::size_t inputs_before_empty_paste = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_empty =
        fake->inputs().size() == inputs_before_empty_paste &&
        ContainsText(window.status_text_for_testing(), L"clipboard empty");

    // Exactly 64 KiB is accepted; the next byte rejects the whole payload at
    // the adapter boundary, before AppWindow can materialize it.
    clipboard->SetReadText(std::wstring(64u * 1024u, L'a'));
    const std::size_t inputs_before_limit_paste = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const std::vector<std::string> limit_inputs = fake->inputs();
    const bool paste_at_limit =
        limit_inputs.size() == inputs_before_limit_paste + 1 &&
        limit_inputs.back().size() == 64u * 1024u &&
        clipboard->last_read_max_chars() == 64u * 1024u &&
        !clipboard->last_read_too_large();

    // P2-1/SUT-33: the adapter rejects 64 KiB + 1 UTF-16 units without
    // copying the text; the caller still reports the bounded paste status.
    clipboard->SetReadText(std::wstring(64u * 1024u + 1u, L'a'));
    const std::size_t inputs_before_large_paste = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_too_large =
        fake->inputs().size() == inputs_before_large_paste &&
        clipboard->last_read_too_large() &&
        ContainsText(window.status_text_for_testing(),
                     L"paste too large (64 KiB)");

    // A 64 KiB UTF-16 payload can still exceed 64 KiB after UTF-8 conversion;
    // that second cap remains reachable and also rejects the whole payload.
    clipboard->SetReadText(std::wstring(64u * 1024u, L'\x4E00'));
    const std::size_t inputs_before_conversion_large = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_conversion_too_large =
        fake->inputs().size() == inputs_before_conversion_large &&
        !clipboard->last_read_too_large() &&
        ContainsText(window.status_text_for_testing(),
                     L"paste too large (64 KiB)");

    clipboard->FailNextRead();
    const std::size_t inputs_before_read_failure = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_clipboard_failure =
        fake->inputs().size() == inputs_before_read_failure &&
        ContainsText(window.status_text_for_testing(),
                     L"clipboard unavailable");

    // A worker queue-full result retains the whole paste and the existing
    // notification-driven retry sends it later.
    clipboard->SetReadText(L"retry");
    fake->FailNextInput();
    const std::size_t inputs_before_queue_retry = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_queue_kept =
        window.pending_input_for_testing() == "retry" &&
        fake->inputs().size() == inputs_before_queue_retry;
    fake->NotifyStateChanged();
    PumpMessages(window.hwnd());
    const bool paste_queue_retry =
        paste_queue_kept && HasInput(*fake, "retry") &&
        window.pending_input_for_testing().empty();

    // If pending keyboard input plus a maximal paste would exceed the queue,
    // reject the paste as a unit and leave the earlier bytes pending.
    fake->FailNextInput();
    SendMessageW(window.hwnd(), WM_CHAR, L'X', 1);
    const bool pending_staged =
        window.pending_input_for_testing() == "X";
    clipboard->SetReadText(std::wstring(64u * 1024u, L'a'));
    const std::size_t inputs_before_pending_full = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_pending_full =
        pending_staged &&
        fake->inputs().size() == inputs_before_pending_full &&
        window.pending_input_for_testing() == "X" &&
        ContainsText(window.status_text_for_testing(),
                     L"paste failed: input queue full");
    fake->NotifyStateChanged();
    PumpMessages(window.hwnd());
    const bool pending_recovered =
        HasInput(*fake, "X") && window.pending_input_for_testing().empty();

    // P3-2/SUT-36: a queue-full paste must not look successful when the retry
    // timer cannot be armed. Keep the bytes pending, expose the failure, and
    // allow a later notification to retry once the timer obstruction is gone.
    clipboard->SetReadText(L"stalled");
    fake->FailNextInput();
    window.FailNextInputRetryTimerForTesting();
    const std::size_t inputs_before_stalled_paste = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_timer_failed =
        fake->inputs().size() == inputs_before_stalled_paste &&
        window.pending_input_for_testing() == "stalled" &&
        !window.input_retry_timer_active_for_testing() &&
        ContainsText(window.status_text_for_testing(),
                     L"paste failed: input queue full");
    fake->NotifyStateChanged();
    PumpMessages(window.hwnd());
    const bool paste_timer_recovered =
        HasInput(*fake, "stalled") &&
        window.pending_input_for_testing().empty();

    // Alt screen clears the selection and rejects a new grid selection. The
    // frame also carries DEC mode 2004 so the paste checks below use the same
    // accepted snapshot as the UI.
    auto alt_frame = MakeSelectionFrame(columns, rows, 27, 0, true);
    alt_frame->screen.bracketed_paste = true;
    fake->PushFrame(std::move(alt_frame));
    PumpMessages(window.hwnd());
    const bool alt_cleared =
        !window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 0;
    SendMouseDown(
        window.hwnd(), CellCenterX(window, 0), CellCenterY(window, 0));
    SendMouseUp(
        window.hwnd(), CellCenterX(window, 0), CellCenterY(window, 0));
    const bool alt_no_selection =
        alt_cleared && !window.has_selection_for_testing();

    // DEC mode 2004 must wrap the entire paste and preserve CR line endings.
    clipboard->SetReadText(L"one\ntwo");
    const std::size_t inputs_before_bracketed = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const std::vector<std::string> bracketed_inputs = fake->inputs();
    const bool bracketed_paste =
        bracketed_inputs.size() == inputs_before_bracketed + 1 &&
        bracketed_inputs.back() == "\x1b[200~one\rtwo\x1b[201~" &&
        window.pending_input_for_testing().empty();

    // A clipboard-provided terminator must not close the bracket early.
    clipboard->SetReadText(std::wstring(L"a\x1b[201~b", 8));
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const std::vector<std::string> sanitized_inputs = fake->inputs();
    const bool bracketed_terminator =
        sanitized_inputs.size() == inputs_before_bracketed + 2 &&
        sanitized_inputs.back() == "\x1b[200~ab\x1b[201~";

    // The wrapper consumes 12 of the 64 KiB budget in bracketed mode.
    const std::size_t bracket_body_limit = 64u * 1024u - 12u;
    clipboard->SetReadText(std::wstring(bracket_body_limit, L'a'));
    const std::size_t inputs_before_bracket_limit = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const std::vector<std::string> bracket_limit_inputs = fake->inputs();
    const bool bracketed_at_limit =
        bracket_limit_inputs.size() == inputs_before_bracket_limit + 1 &&
        bracket_limit_inputs.back().size() == 64u * 1024u &&
        bracket_limit_inputs.back().compare(0, 6, "\x1b[200~") == 0 &&
        bracket_limit_inputs.back().compare(
            64u * 1024u - 6u, 6, "\x1b[201~") == 0 &&
        clipboard->last_read_max_chars() == 64u * 1024u &&
        !clipboard->last_read_too_large();

    clipboard->SetReadText(std::wstring(bracket_body_limit + 1u, L'a'));
    const std::size_t inputs_before_bracket_over = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool bracketed_over_limit =
        fake->inputs().size() == inputs_before_bracket_over &&
        !clipboard->last_read_too_large() &&
        ContainsText(window.status_text_for_testing(),
                     L"paste too large (64 KiB)");

    // P3-03b-3: under bracketed paste a control character is literal payload,
    // so it must not prompt. The seam still answers "no": receiving the paste
    // proves the prompt was skipped instead of auto-accepted.
    window.set_paste_confirmation_answer_for_testing(false);
    clipboard->SetReadText(std::wstring(L"a\x1b[31m", 6));
    const std::size_t inputs_before_bracket_control = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_confirm_bracket_control_skipped =
        fake->inputs().size() == inputs_before_bracket_control + 1 &&
        fake->inputs().back() == "\x1b[200~a\x1b[31m\x1b[201~" &&
        !window.paste_cancelled_for_testing();

    // RC-06-6a: a bracketed multi-line payload of visible text only is sent
    // wrapped without a confirmation prompt.
    window.set_paste_confirmation_answer_for_testing(false);
    clipboard->SetReadText(L"one\ntwo");
    const std::size_t inputs_before_bracket_multiline = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_confirm_bracket_multiline =
        fake->inputs().size() == inputs_before_bracket_multiline + 1 &&
        fake->inputs().back() == "\x1b[200~one\rtwo\x1b[201~" &&
        !window.paste_cancelled_for_testing();

    // Multi-line bracketed payloads that also carry a control character stay
    // guarded; "No" sends nothing.
    window.set_paste_confirmation_answer_for_testing(false);
    clipboard->SetReadText(std::wstring(L"one\x1b[31m\ntwo"));
    const std::size_t inputs_before_bracket_multiline_control =
        fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_confirm_bracket_multiline_control =
        fake->inputs().size() == inputs_before_bracket_multiline_control &&
        window.paste_cancelled_for_testing() &&
        ContainsText(window.status_text_for_testing(), L"paste cancelled");

    // The worker can leave DEC mode 2004 before the UI drains the next frame.
    // Paste must consult the worker's live mode, not the stale bracket flag in
    // the last applied frame, or a foreground program like cat receives
    // literal ESC[200~ / ESC[201~ markers.
    fake->SetLiveBracketedPaste(false);
    clipboard->SetReadText(L"live_plain");
    const std::size_t inputs_before_live_state = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const std::vector<std::string> live_state_inputs = fake->inputs();
    bool live_state_paste =
        live_state_inputs.size() == inputs_before_live_state + 1 &&
        live_state_inputs.back() == "live_plain";

    // A normal frame restores selectability; a grid reflow must clear the old
    // absolute columns instead of remapping them.
    fake->PushFrame(MakeSelectionFrame(columns, rows, 28, 4000));
    PumpMessages(window.hwnd());

    // Conversely, the worker can enable DEC mode 2004 before the UI applies
    // that frame. The live true state must still wrap, despite last_frame off.
    fake->SetLiveBracketedPaste(true);
    clipboard->SetReadText(L"live_wrap");
    const std::size_t inputs_before_live_wrap = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const std::vector<std::string> live_wrap_inputs = fake->inputs();
    live_state_paste =
        live_state_paste &&
        live_wrap_inputs.size() == inputs_before_live_wrap + 1 &&
        live_wrap_inputs.back() == "\x1b[200~live_wrap\x1b[201~";
    fake->SetLiveBracketedPaste(false);

    window.set_paste_confirmation_answer_for_testing(false);
    clipboard->SetReadText(L"one\r\ntwo");
    const std::size_t inputs_before_confirm = fake->inputs().size();
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_confirm_no_bytes =
        fake->inputs().size() == inputs_before_confirm &&
        window.pending_input_for_testing().empty() &&
        window.paste_cancelled_for_testing() &&
        ContainsText(window.status_text_for_testing(), L"paste cancelled");

    // "Yes" sends the whole normalized payload as one unit.
    window.set_paste_confirmation_answer_for_testing(true);
    clipboard->SetReadText(L"one\r\ntwo");
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_confirm_multiline =
        fake->inputs().size() == inputs_before_confirm + 1 &&
        fake->inputs().back() == "one\rtwo" &&
        !window.paste_cancelled_for_testing();

    // A single-line control character asks outside bracketed paste; "No"
    // leaves the queue untouched.
    window.set_paste_confirmation_answer_for_testing(false);
    clipboard->SetReadText(std::wstring(L"a\x1b[31m", 6));
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_confirm_control =
        fake->inputs().size() == inputs_before_confirm + 1 &&
        window.paste_cancelled_for_testing() &&
        ContainsText(window.status_text_for_testing(), L"paste cancelled");

    // A plain single-line paste never prompts even though the seam answers
    // "no", so ordinary pasting keeps its zero-friction behavior.
    clipboard->SetReadText(L"plain");
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool paste_single_line_no_prompt =
        fake->inputs().size() == inputs_before_confirm + 2 &&
        fake->inputs().back() == "plain" &&
        !window.paste_cancelled_for_testing();
    SendMouseDown(
        window.hwnd(), CellCenterX(window, 0), CellCenterY(window, 0));
    SendMouseMove(
        window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    SendMouseUp(
        window.hwnd(), CellCenterX(window, 1), CellCenterY(window, 0));
    const bool before_resize_selection = window.has_selection_for_testing();

    RECT window_rect{};
    GetWindowRect(window.hwnd(), &window_rect);
    const int new_width =
        (window_rect.right - window_rect.left) - 200;
    const int new_height =
        (window_rect.bottom - window_rect.top) - 120;
    SetWindowPos(
        window.hwnd(), nullptr, 0, 0, new_width, new_height,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    PumpMessages(window.hwnd());
    const bool resize_cleared =
        before_resize_selection &&
        window.grid_valid() &&
        !window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 0;

    const unsigned resized_columns = window.grid_columns();
    const unsigned resized_rows = window.grid_rows();
    fake->PushFrame(MakeFrame(
        resized_columns, resized_rows, 29, false, 0, 0, L'R'));
    PumpMessages(window.hwnd());
    SendMouseDown(
        window.hwnd(),
        CellCenterX(window, 0),
        CellCenterY(window, 0));
    SendMouseMove(
        window.hwnd(),
        CellCenterX(window, 1),
        CellCenterY(window, 0));
    SendMouseUp(
        window.hwnd(),
        CellCenterX(window, 1),
        CellCenterY(window, 0));
    const bool stop_selection_started =
        window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 1;

    // Restore a visible scrollbar for the existing close/drag teardown check.
    fake->PushFrame(MakeFrame(
        resized_columns, resized_rows, 30, false, 0, 44, L'w'));
    PumpMessages(window.hwnd());
    const bool stop_selection_survived_frame =
        window.has_selection_for_testing();

    const bool scrollbar_page = track_page_up && track_page_down;
    const bool scrollbar_drag = drag_to_top && drag_to_bottom;
    const bool scrollbar_hide = no_history_hidden && range_restored &&
                                alt_ready;

    // Starting a drag and then closing must clear capture/scroll state before
    // the asynchronous worker stop completes.
    bar = window.scrollbar_geometry_for_testing();
    const sutty::terminal::TextPoint selection_before_scrollbar =
        window.selection_anchor_for_testing();
    SendMouseDown(
        window.hwnd(),
        (bar.thumb.left + bar.thumb.right) / 2,
        (bar.thumb.top + bar.thumb.bottom) / 2);
    const bool close_drag_started =
        window.scrollbar_drag_active_for_testing() &&
        window.has_selection_for_testing() &&
        window.selection_anchor_for_testing().line_id ==
            selection_before_scrollbar.line_id &&
        window.selection_anchor_for_testing().column ==
            selection_before_scrollbar.column;

    // Stage rejected input so WM_CLOSE can prove the pending queue is cleared
    // before the worker finishes stopping.
    fake->FailNextInput();
    SendMessageW(window.hwnd(), WM_CHAR, L'Q', 1);
    const bool close_pending_input =
        window.pending_input_for_testing() == "Q";

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    const unsigned reads_before_close_paste = clipboard->read_calls();
    clipboard->SetReadText(L"after close");
    SendMessageW(
        window.hwnd(),
        WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
        0);
    const bool close_paste_command =
        clipboard->read_calls() == reads_before_close_paste &&
        ContainsText(window.status_text_for_testing(),
                     L"paste failed: session stopped");
    const bool close_paste_shortcut =
        SendPasteAccelerator(window) &&
        clipboard->read_calls() == reads_before_close_paste &&
        ContainsText(window.status_text_for_testing(),
                     L"paste failed: session stopped");
    const bool close_paste = close_paste_command && close_paste_shortcut;
    const bool close_deferred =
        IsWindow(window.hwnd()) != FALSE &&
        window.session_stop_pending_for_testing() && fake->stop_requested() &&
        close_drag_started && !window.scrollbar_drag_active_for_testing() &&
        close_pending_input && window.pending_input_for_testing().empty() &&
        stop_selection_started && stop_selection_survived_frame &&
        !window.has_selection_for_testing() &&
        window.selection_span_count_for_testing() == 0 &&
        clipboard->read_calls() == reads_before_close_paste &&
        close_paste && !EditPasteEnabled(window);
    fake->CompleteStop();
    PumpMessages(window.hwnd(), 500);
    const bool close_completed = IsWindow(window.hwnd()) == FALSE;
    const bool readonly_copy = RunReadOnlyCopyContract();
    const bool readonly_alt = RunReadOnlyAltContract();
    const bool block_selection = RunBlockSelectionContract();
    const bool command_cursor_click = RunCommandCursorClickContract();
    const bool input_scroll_follow = RunInputScrollFollowContract();

    const bool pass =
        presentation_record && resource_sampler && clipboard_win32 &&
        notification_route && tab_isolation &&
        tab_presentation && start_ownership && destroy_targets && tab_strip &&
        tab_view_switch &&
        session_capacity && tab_lifecycle && tab_overflow && window_close_all &&
        window_close_shared && tab_context &&
        connection_entry && direct_draft_start && jump_entry &&
        menu_shortcuts && accelerator_contract &&
        initial && wheel_three &&
        target_held && wheel_settled && wheel_bottom && wheel_top && page_up &&
        page_down && ctrl_home && ctrl_end && plain_keys && alt_ignored &&
        alt_restore && output_follow && retry && bottom_follow &&
        scrollbar_geometry && scrollbar_page && scrollbar_drag && scrollbar_hide &&
        minimum_thumb && selection_ready && tail_snap_released && drag_multi &&
        shift_click && scrolled_spans && copy_menu_initial && empty_copy &&
        copy_menu_selected && copy_command && copy_shortcut && copy_busy &&
        copy_recovered && clipboard_failure && copy_invalid && capture_cancel &&
        paste_menu_initial && paste_no_session && paste_command && paste_shortcut &&
        paste_newlines && paste_surrogates && paste_empty && paste_at_limit &&
        paste_too_large && paste_conversion_too_large &&
        paste_clipboard_failure && paste_queue_retry &&
        paste_pending_full && pending_recovered && paste_timer_failed &&
        paste_timer_recovered && bracketed_paste && bracketed_terminator &&
        bracketed_at_limit && bracketed_over_limit &&
        paste_confirm_multiline && paste_confirm_control &&
        paste_confirm_no_bytes && paste_confirm_bracket_control_skipped &&
        paste_confirm_bracket_multiline && paste_confirm_bracket_multiline_control &&
        paste_single_line_no_prompt &&
        clamp_points && alt_no_selection && resize_cleared &&
        stop_selection_started && stop_selection_survived_frame &&
        close_deferred && close_completed && readonly_copy && readonly_alt &&
        block_selection && command_cursor_click && input_scroll_follow &&
        selection_drag_button && selection_auto_scroll &&
        closing_tabs_shared && drain_timer_fallback && tab_switch_surrogate &&
        live_state_paste;

    std::printf(
        "app_window_view_selection presentation_record=%d resource_sampler=%d "
        "clipboard_win32=%d notification_route=%d "
        "tab_isolation=%d start_ownership=%d destroy_targets=%d "
        "tab_presentation=%d tab_strip=%d tab_view_switch=%d tab_lifecycle=%d "
        "session_capacity=%d "
        "tab_overflow=%d window_close_all=%d window_close_shared=%d "
        "window_close_shared_ms=%llu tab_context=%d "
        "connection_entry=%d direct_draft_start=%d jump_entry=%d initial=%d "
        "menu_shortcuts=%d accelerator_contract=%d "
        "wheel_three=%d "
        "target_held=%d wheel_settled=%d wheel_bottom=%d wheel_top=%d "
        "page_up=%d page_down=%d ctrl_home=%d ctrl_end=%d plain_keys=%d "
        "alt=%d alt_restore=%d output_follow=%d retry=%d bottom_follow=%d "
        "scrollbar_geometry=%d scrollbar_page=%d scrollbar_drag=%d "
        "scrollbar_hide=%d scrollbar_min=%d "
        "selection_ready=%d tail_snap=%d drag_multi=%d shift=%d "
        "copy_menu_initial=%d copy_menu=%d empty_copy=%d copy_command=%d "
        "copy_shortcut=%d copy_busy=%d copy_recovered=%d "
        "clipboard_failure=%d copy_invalid=%d "
        "paste_menu=%d paste_no_session=%d paste_command=%d paste_shortcut=%d "
        "paste_newlines=%d "
        "paste_surrogates=%d paste_empty=%d paste_at_limit=%d "
        "paste_large=%d paste_conversion_large=%d "
        "paste_clipboard=%d paste_queue=%d paste_pending=%d "
        "pending_recovered=%d paste_stalled=%d paste_stalled_recovered=%d "
        "paste_bracket=%d paste_bracket_terminator=%d "
        "paste_bracket_limit=%d paste_bracket_over=%d "
        "paste_confirm_multiline=%d paste_confirm_control=%d "
        "paste_confirm_no_bytes=%d paste_confirm_bracket_control=%d "
        "paste_confirm_bracket_multiline=%d "
        "paste_confirm_bracket_multiline_control=%d paste_plain_no_prompt=%d "
        "scroll_spans=%d capture_cancel=%d clamp=%d alt_no_selection=%d "
        "resize_cleared=%d stop_selection=%d "
        "close_paste=%d close_deferred=%d close=%d "
        "read_only_copy=%d read_only_alt=%d block_selection=%d "
        "selection_drag_button=%d selection_auto_scroll=%d "
        "closing_tabs_shared=%d drain_timer_fallback=%d "
        "tab_switch_surrogate=%d live_state=%d exit=%d\n",
        presentation_record ? 1 : 0,
        resource_sampler ? 1 : 0,
        clipboard_win32 ? 1 : 0,
        notification_route ? 1 : 0,
        tab_isolation ? 1 : 0,
        start_ownership ? 1 : 0,
        destroy_targets ? 1 : 0,
        tab_presentation ? 1 : 0,
        tab_strip ? 1 : 0,
        tab_view_switch ? 1 : 0,
        tab_lifecycle ? 1 : 0,
        session_capacity ? 1 : 0,
        tab_overflow ? 1 : 0,
        window_close_all ? 1 : 0,
        window_close_shared ? 1 : 0,
        static_cast<unsigned long long>(g_window_close_shared_ms),
        tab_context ? 1 : 0,
        connection_entry ? 1 : 0,
        direct_draft_start ? 1 : 0,
        jump_entry ? 1 : 0,
        initial ? 1 : 0,
        menu_shortcuts ? 1 : 0,
        accelerator_contract ? 1 : 0,
        wheel_three ? 1 : 0,
        target_held ? 1 : 0,
        wheel_settled ? 1 : 0,
        wheel_bottom ? 1 : 0,
        wheel_top ? 1 : 0,
        page_up ? 1 : 0,
        page_down ? 1 : 0,
        ctrl_home ? 1 : 0,
        ctrl_end ? 1 : 0,
        plain_keys ? 1 : 0,
        alt_ignored ? 1 : 0,
        alt_restore ? 1 : 0,
        output_follow ? 1 : 0,
        retry ? 1 : 0,
        bottom_follow ? 1 : 0,
        scrollbar_geometry ? 1 : 0,
        scrollbar_page ? 1 : 0,
        scrollbar_drag ? 1 : 0,
        scrollbar_hide ? 1 : 0,
        minimum_thumb ? 1 : 0,
        selection_ready ? 1 : 0,
        tail_snap_released ? 1 : 0,
        drag_multi ? 1 : 0,
        shift_click ? 1 : 0,
        copy_menu_initial ? 1 : 0,
        copy_menu_selected ? 1 : 0,
        empty_copy ? 1 : 0,
        copy_command ? 1 : 0,
        copy_shortcut ? 1 : 0,
        copy_busy ? 1 : 0,
        copy_recovered ? 1 : 0,
        clipboard_failure ? 1 : 0,
        copy_invalid ? 1 : 0,
        paste_menu_initial ? 1 : 0,
        paste_no_session ? 1 : 0,
        paste_command ? 1 : 0,
        paste_shortcut ? 1 : 0,
        paste_newlines ? 1 : 0,
        paste_surrogates ? 1 : 0,
        paste_empty ? 1 : 0,
        paste_at_limit ? 1 : 0,
        paste_too_large ? 1 : 0,
        paste_conversion_too_large ? 1 : 0,
        paste_clipboard_failure ? 1 : 0,
        paste_queue_retry ? 1 : 0,
        paste_pending_full ? 1 : 0,
        pending_recovered ? 1 : 0,
        paste_timer_failed ? 1 : 0,
        paste_timer_recovered ? 1 : 0,
        bracketed_paste ? 1 : 0,
        bracketed_terminator ? 1 : 0,
        bracketed_at_limit ? 1 : 0,
        bracketed_over_limit ? 1 : 0,
        paste_confirm_multiline ? 1 : 0,
        paste_confirm_control ? 1 : 0,
        paste_confirm_no_bytes ? 1 : 0,
        paste_confirm_bracket_control_skipped ? 1 : 0,
        paste_confirm_bracket_multiline ? 1 : 0,
        paste_confirm_bracket_multiline_control ? 1 : 0,
        paste_single_line_no_prompt ? 1 : 0,
        scrolled_spans ? 1 : 0,
        capture_cancel ? 1 : 0,
        clamp_points ? 1 : 0,
        alt_no_selection ? 1 : 0,
        resize_cleared ? 1 : 0,
        stop_selection_started ? 1 : 0,
        close_paste ? 1 : 0,
        close_deferred ? 1 : 0,
        close_completed ? 1 : 0,
        readonly_copy ? 1 : 0,
        readonly_alt ? 1 : 0,
        block_selection ? 1 : 0,
        selection_drag_button ? 1 : 0,
        selection_auto_scroll ? 1 : 0,
        closing_tabs_shared ? 1 : 0,
        drain_timer_fallback ? 1 : 0,
        tab_switch_surrogate ? 1 : 0,
        live_state_paste ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
