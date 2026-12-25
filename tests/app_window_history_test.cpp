// Deterministic window-level regression for the command-history popup and
// empty-line direct recall: remote history load/failure/reconnect, local
// tracking, keyboard selection, fill via Tab/Up/Down, Esc dismissal, and
// guards (search/alt-screen/focus switch).

#include "app_window.h"
#include "commands.h"
#include "shared_history.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {

using sutty::session::CdDirectoryQuery;
using sutty::session::CdDirectoryQueryRoot;
using sutty::session::CdDirectoryResult;
using sutty::session::FrameSnapshot;
using sutty::session::FrameSnapshotPtr;
using sutty::session::RemoteHistoryResult;
using sutty::session::RemoteHistoryShell;
using sutty::session::SessionError;
using sutty::session::SessionErrorCode;
using sutty::session::SessionNotification;
using sutty::session::SessionObserver;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

bool CheckSize(const char* label, std::size_t actual, std::size_t expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%llu expected=%llu\n", label,
                static_cast<unsigned long long>(actual),
                static_cast<unsigned long long>(expected));
    return false;
}

FrameSnapshotPtr MakeFrame(unsigned columns, unsigned rows,
                           std::uint64_t generation, bool alt_screen = false,
                           std::uint8_t mouse_mode = 0) {
    auto frame = std::make_shared<FrameSnapshot>();
    frame->generation = generation;
    frame->screen.rows = rows;
    frame->screen.cols = columns;
    frame->screen.alt_screen = alt_screen;
    frame->screen.mouse_mode = mouse_mode;
    frame->screen.cursor.visible = true;
    frame->screen.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        auto& line = frame->screen.lines[row];
        line.line_id = row + 1;
        line.cells.resize(columns);
        if (columns > 0) {
            line.cells[0].cluster = L"history-contract";
            line.cells[0].width_cells = 1;
        }
    }
    frame->damage.full = true;
    return frame;
}

class HistoryFakeWorker final : public SessionWorker {
public:
    explicit HistoryFakeWorker(SessionObserver* observer)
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
            if (error != nullptr) {
                error->code = SessionErrorCode::kStopped;
            }
            return false;
        }
        if (fail_next_input_queue_full_) {
            fail_next_input_queue_full_ = false;
            if (error != nullptr) {
                error->code = SessionErrorCode::kQueueFull;
            }
            return false;
        }
        inputs_.emplace_back(utf8.data(), utf8.size());
        return true;
    }

    bool PostKey(const sutty::terminal::KeyEvent&,
                 SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kRunning) {
            return false;
        }
        ++key_count_;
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
                error->code = state_ == SessionState::kIdle
                                  ? SessionErrorCode::kNotInitialized
                                  : SessionErrorCode::kBusy;
            }
            return false;
        }
        const std::uint64_t id = next_history_id_++;
        history_requests_.push_back(id);
        *request_id = id;
        return true;
    }

    bool TakeRemoteHistoryResult(RemoteHistoryResult* out) noexcept override {
        if (out == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_history_result_) {
            return false;
        }
        *out = std::move(history_result_);
        has_history_result_ = false;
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
                error->code = state_ == SessionState::kIdle
                                  ? SessionErrorCode::kNotInitialized
                                  : SessionErrorCode::kBusy;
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

    void FailNextInputQueueFull() {
        std::lock_guard<std::mutex> lock(mutex_);
        fail_next_input_queue_full_ = true;
    }

    void PublishCdDirectory(CdDirectoryResult result) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cd_result_ = std::move(result);
            has_cd_result_ = true;
        }
        Notify(SessionNotification::kCdDirectoryReady);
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

    void PushFrame(FrameSnapshotPtr frame) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            frame_ = std::move(frame);
        }
        Notify(SessionNotification::kFrameReady);
    }

    void PublishHistory(RemoteHistoryResult result) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            history_result_ = std::move(result);
            has_history_result_ = true;
        }
        Notify(SessionNotification::kHistoryReady);
    }

    void SetConnectionState(SessionState state) {
        std::uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = state;
            generation = generation_;
        }
        (void)generation;
        Notify(SessionNotification::kStateChanged);
    }

    std::size_t history_post_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return history_requests_.size();
    }

    std::uint64_t last_history_request() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return history_requests_.empty() ? 0 : history_requests_.back();
    }

    std::size_t input_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return inputs_.size();
    }

    std::string last_input() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return inputs_.empty() ? std::string() : inputs_.back();
    }

    std::size_t key_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return key_count_;
    }

    std::size_t mouse_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return mouse_events_.size();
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
    std::vector<std::uint64_t> history_requests_;
    RemoteHistoryResult history_result_;
    bool has_history_result_ = false;
    std::vector<std::string> inputs_;
    std::size_t key_count_ = 0;
    std::vector<sutty::terminal::MouseEvent> mouse_events_;
    FrameSnapshotPtr frame_;
    std::string current_directory_;
    bool fail_next_input_queue_full_ = false;
    std::uint64_t next_cd_id_ = 1;
    std::vector<std::uint64_t> cd_requests_;
    CdDirectoryQuery last_cd_query_;
    CdDirectoryResult cd_result_;
    bool has_cd_result_ = false;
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

std::string AsciiUtf8(const std::wstring& text) {
    std::string out;
    out.reserve(text.size());
    for (wchar_t ch : text) {
        if (ch < 0x80) {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

std::string WideUtf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
        static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
            static_cast<int>(text.size()), out.data(), length, nullptr,
            nullptr) != length) {
        return {};
    }
    return out;
}

bool CheckStrings(const char* label, const std::vector<std::wstring>& actual,
                  const std::vector<std::wstring>& expected) {
    bool ok = CheckSize(label, actual.size(), expected.size());
    const std::size_t count =
        actual.size() < expected.size() ? actual.size() : expected.size();
    for (std::size_t i = 0; i < count; ++i) {
        if (actual[i] != expected[i]) {
            std::printf("FAIL %s[%llu] mismatch\n", label,
                        static_cast<unsigned long long>(i));
            ok = false;
        }
    }
    return ok;
}

CdDirectoryResult MakeCdResult(std::uint64_t request_id, std::string raw,
                               bool ok = true) {
    CdDirectoryResult result;
    result.request_id = request_id;
    result.ok = ok;
    result.raw = std::move(raw);
    if (!ok) {
        result.error.code = SessionErrorCode::kSshFailure;
    }
    return result;
}

std::string EraseThen(const std::string& previous, const std::string& next) {
    return std::string(previous.size(), '\x7f') + next;
}

struct Fixture {
    std::unique_ptr<sutty::AppWindow> window;
    HistoryFakeWorker* fake = nullptr;
};

class MinimalImeBackend final : public sutty::ImeBackend {
public:
    sutty::ImeReadResult ReadCompositionString(
        HWND, DWORD, std::size_t, std::wstring* text) override {
        if (text == nullptr) {
            return sutty::ImeReadResult::kUnavailable;
        }
        text->clear();
        return sutty::ImeReadResult::kOk;
    }
    sutty::ImeReadResult ReadCompositionCursor(
        HWND, std::size_t, std::size_t* cursor) override {
        if (cursor == nullptr) {
            return sutty::ImeReadResult::kUnavailable;
        }
        *cursor = 0;
        return sutty::ImeReadResult::kOk;
    }
    bool SetCompositionWindow(HWND, POINT) override { return true; }
    bool SetCandidateWindow(HWND, POINT) override { return true; }
    bool CancelComposition(HWND) noexcept override { return true; }
};

bool InitFixture(Fixture* fixture, bool with_ime = false, int dpi = 96) {
    std::unique_ptr<sutty::ImeBackend> ime;
    if (with_ime) {
        ime = std::make_unique<MinimalImeBackend>();
    }
    fixture->window = std::make_unique<sutty::AppWindow>(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{dpi, dpi}, false,
        nullptr, std::move(ime));
    if (!fixture->window->Create(SW_HIDE)) {
        return false;
    }
    // FULL-02: pin modifiers so direct history recall never depends on the
    // host's physical Ctrl/Shift/Alt state.
    fixture->window->SetSessionModifiersForTesting(false, false);
    fixture->window->layout_for_testing();
    fixture->window->PrepareSessionTabForTesting(101);
    auto fake_owner = std::make_unique<HistoryFakeWorker>(
        fixture->window->session_observer_for_testing());
    fixture->fake = fake_owner.get();
    if (!fixture->fake->Start(nullptr)) {
        return false;
    }
    fixture->window->AdoptSessionWorkerForTesting(std::move(fake_owner));
    fixture->window->layout_for_testing();
    fixture->fake->PushFrame(MakeFrame(fixture->window->grid_columns(),
                                       fixture->window->grid_rows(), 1, false));
    for (int i = 0; i < 50 && fixture->fake->history_post_count() == 0; ++i) {
        PumpMessages(fixture->window->hwnd(), 10);
    }
    return fixture->window->has_screen_snapshot_for_testing() &&
           fixture->window->has_received_screen_snapshot_for_testing();
}

void SendChar(HWND hwnd, wchar_t ch) {
    SendMessageW(hwnd, WM_CHAR, static_cast<WPARAM>(ch), 0);
}

void SendKey(HWND hwnd, UINT vk) {
    SendMessageW(hwnd, WM_KEYDOWN, static_cast<WPARAM>(vk), 0);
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

POINT CenterOfRect(const RECT& rect) {
    return POINT{(rect.left + rect.right) / 2, (rect.top + rect.bottom) / 2};
}

void SendMouseMove(HWND hwnd, int x, int y) {
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(x, y));
}

void SendLeftClick(HWND hwnd, int x, int y) {
    const LPARAM lparam = MAKELPARAM(x, y);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lparam);
    SendMessageW(hwnd, WM_LBUTTONUP, 0, lparam);
}

void SendWheel(HWND hwnd, int x, int y, int delta) {
    POINT screen{x, y};
    if (ClientToScreen(hwnd, &screen) == FALSE) {
        return;
    }
    SendMessageW(hwnd, WM_MOUSEWHEEL,
                 MAKEWPARAM(0, static_cast<WORD>(delta)),
                 MAKELPARAM(screen.x, screen.y));
}

bool FindOutsidePopupPoint(const RECT& pane, const RECT& popup, POINT* out) {
    if (out == nullptr) {
        return false;
    }
    const int margin = 12;
    const int xs[] = {popup.left - margin, popup.right + margin,
                      pane.left + margin, pane.right - margin};
    const int ys[] = {popup.bottom + margin, popup.top - margin,
                      pane.top + margin, pane.bottom - margin};
    for (int y : ys) {
        for (int x : xs) {
            if (x <= pane.left + 2 || x >= pane.right - 2 ||
                y <= pane.top + 2 || y >= pane.bottom - 2) {
                continue;
            }
            const POINT candidate{x, y};
            if (PtInRect(&popup, candidate) == FALSE) {
                *out = candidate;
                return true;
            }
        }
    }
    return false;
}

bool Contains(const std::vector<std::wstring>& values,
              const std::wstring& target) {
    for (const std::wstring& value : values) {
        if (value == target) {
            return true;
        }
    }
    return false;
}

RemoteHistoryResult MakeHistoryResult(std::uint64_t request_id,
                                      RemoteHistoryShell shell,
                                      std::string raw, bool ok = true) {
    RemoteHistoryResult result;
    result.request_id = request_id;
    result.ok = ok;
    result.shell = shell;
    result.raw = std::move(raw);
    if (!ok) {
        result.error.code = SessionErrorCode::kSshFailure;
    }
    return result;
}

bool TestRemoteLoadKeyboardAndGuards() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    ok &= CheckBool("initial.request", fixture.fake->history_post_count() == 1,
                    true);
    const std::uint64_t request_id = fixture.fake->last_history_request();
    ok &= CheckBool("initial.request.id", request_id != 0, true);

    fixture.fake->PublishHistory(MakeHistoryResult(
        request_id, RemoteHistoryShell::kBash,
        "git status\ngit log\nls -la\n"));
    PumpMessages(hwnd, 50);
    ok &= CheckBool("remote.loaded.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("type.popup.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    std::vector<std::wstring> matches =
        fixture.window->history_popup_matches_for_testing();
    ok &= CheckSize("type.popup.count", matches.size(), 2);
    ok &= CheckBool("type.popup.git_status",
                    Contains(matches, L"git status"), true);
    ok &= CheckBool("type.popup.git_log", Contains(matches, L"git log"), true);
    ok &= CheckBool("type.popup.selected0",
                    fixture.window->history_popup_selected_for_testing() == 0,
                    true);

    // Geometry must stay inside the focused pane's rect.
    const RECT popup = fixture.window->history_popup_rect_for_testing();
    const std::uint32_t tab_id = fixture.window->active_tab_id_for_testing();
    const std::uint32_t pane_id =
        fixture.window->active_focused_pane_id_for_testing();
    const RECT pane = fixture.window->pane_rect_for_testing(tab_id, pane_id);
    ok &= CheckBool("geometry.nonempty",
                    popup.right > popup.left && popup.bottom > popup.top, true);
    ok &= CheckBool("geometry.inside",
                    popup.left >= pane.left && popup.top >= pane.top &&
                        popup.right <= pane.right &&
                        popup.bottom <= pane.bottom,
                    true);

    SendKey(hwnd, VK_DOWN);
    ok &= CheckBool("down.selected1",
                    fixture.window->history_popup_selected_for_testing() == 1,
                    true);
    const std::wstring selected =
        fixture.window->history_popup_matches_for_testing().at(1);
    const std::size_t inputs_before_right = fixture.fake->input_count();
    const std::size_t keys_before_right = fixture.fake->key_count();
    SendKey(hwnd, VK_RIGHT);
    PumpMessages(hwnd, 0);
    ok &= CheckSize("right.one_input", fixture.fake->input_count(),
                    inputs_before_right + 1);
    ok &= CheckBool("right.payload",
                    fixture.fake->last_input() ==
                        std::string(3, '\x7f') + AsciiUtf8(selected),
                    true);
    ok &= CheckSize("right.no_arrow_key", fixture.fake->key_count(),
                    keys_before_right);
    ok &= CheckBool("right.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    // Enter submits the replaced line through the normal input path and makes
    // it available as current-session history.
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    ok &= CheckBool("enter.payload", fixture.fake->last_input() == "\r", true);
    ok &= CheckBool("enter.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    matches = fixture.window->history_popup_matches_for_testing();
    ok &= CheckBool("retype.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    ok &= CheckSize("retype.count", matches.size(), 2);
    ok &= CheckBool("retype.contains_both",
                    Contains(matches, L"git status") &&
                        Contains(matches, L"git log"),
                    true);

    // Esc dismisses without sending anything to the worker.
    const std::size_t inputs_before_esc = fixture.fake->input_count();
    const std::size_t keys_before_esc = fixture.fake->key_count();
    SendKey(hwnd, VK_ESCAPE);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("esc.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    ok &= CheckBool("esc.no_input",
                    fixture.fake->input_count() == inputs_before_esc, true);
    ok &= CheckBool("esc.no_key", fixture.fake->key_count() == keys_before_esc,
                    true);

    // A new input edit re-opens the popup; repeated spaces collapse for
    // matching and narrow the result to "git status".
    SendText(hwnd, L"   status");
    PumpMessages(hwnd, 0);
    matches = fixture.window->history_popup_matches_for_testing();
    ok &= CheckBool("space.reopen",
                    fixture.window->history_popup_visible_for_testing(), true);
    ok &= CheckSize("space.count", matches.size(), 1);
    ok &= CheckBool("space.match",
                    !matches.empty() && matches[0] == L"git status", true);

    // Opening search must cancel the popup.
    fixture.window->SetSessionModifiersForTesting(true, true);
    SendKey(hwnd, 'F');
    fixture.window->SetSessionModifiersForTesting(false, false);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("search.hides.popup",
                    fixture.window->history_popup_visible_for_testing(), false);

    // Close search before further checks in a fresh fixture; here just verify
    // the guard above. (Search state is local to this fixture.)
    return ok;
}

bool TestAltScreenHidesPopup() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("alt.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git status\n"));
    PumpMessages(hwnd, 50);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("alt.popup.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    fixture.fake->PushFrame(MakeFrame(fixture.window->grid_columns(),
                                      fixture.window->grid_rows(), 2, true));
    PumpMessages(hwnd, 50);
    ok &= CheckBool("alt.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    return ok;
}

bool TestTranslatedKeyGuards() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("translated.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git status\n"));
    PumpMessages(hwnd, 50);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("translated.tab.popup",
                    fixture.window->history_popup_visible_for_testing(), true);

    const std::size_t before_right = fixture.fake->input_count();
    const std::size_t before_right_keys = fixture.fake->key_count();
    SendKeyTranslated(hwnd, VK_RIGHT);
    ok &= CheckSize("translated.right.inputs", fixture.fake->input_count(),
                    before_right + 1);
    ok &= CheckBool("translated.right.payload",
                    fixture.fake->last_input() ==
                        std::string(3, '\x7f') + "git status",
                    true);
    ok &= CheckSize("translated.right.no_arrow", fixture.fake->key_count(),
                    before_right_keys);
    ok &= CheckBool("translated.right.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    // Tab replaced the tracked line; Ctrl+C clears the remote line, so the
    // next popup session starts from a known-empty line (AUD-83).
    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("translated.esc.popup",
                    fixture.window->history_popup_visible_for_testing(), true);
    const std::size_t before_esc = fixture.fake->input_count();
    const std::size_t before_keys = fixture.fake->key_count();
    SendKeyTranslated(hwnd, VK_ESCAPE);
    ok &= CheckSize("translated.esc.no_input", fixture.fake->input_count(),
                    before_esc);
    ok &= CheckSize("translated.esc.no_key", fixture.fake->key_count(),
                    before_keys);
    ok &= CheckBool("translated.esc.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    // Suppression must consume only the translated char of the dismissed
    // popup key; a later ordinary Esc still reaches the PTY.
    SendKeyTranslated(hwnd, VK_ESCAPE);
    ok &= CheckSize("translated.esc.later_input",
                    fixture.fake->input_count(), before_esc + 1);
    ok &= CheckBool("translated.esc.later_payload",
                    fixture.fake->last_input() == "\x1b", true);
    return ok;
}

bool TestHiddenLineEditTracking() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("hidden_edit.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git status\n"));
    PumpMessages(hwnd, 50);

    struct KeyCase {
        UINT vk;
        const char* name;
    };
    const KeyCase keys[] = {
        {VK_UP, "up"},      {VK_DOWN, "down"}, {VK_INSERT, "ins"},
        {VK_PRIOR, "pgup"}, {VK_NEXT, "pgdn"},
    };
    for (const KeyCase& key : keys) {
        const std::string prefix =
            std::string("hidden_edit.") + key.name;
        // AUD-83: a key forwarded to the remote shell may move the cursor or
        // replace the line out of band. The local prefix becomes unknown, so
        // later typing must neither popup nor be appended to a stale prefix.
        SendChar(hwnd, L'\x03');
        PumpMessages(hwnd, 0);
        SendText(hwnd, L"zzz");
        PumpMessages(hwnd, 0);
        ok &= CheckBool((prefix + ".starts_hidden").c_str(),
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        SendKeyTranslated(hwnd, key.vk);
        const std::size_t inputs_before = fixture.fake->input_count();
        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        ok &= CheckBool((prefix + ".unknown_hidden").c_str(),
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        ok &= CheckBool((prefix + ".no_popup_after_key").c_str(),
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        // The typed bytes still reach the shell, but the tracker stays unknown
        // and must not claim them as a fresh prefix.
        ok &= CheckBool((prefix + ".still_unknown").c_str(),
                        fixture.window->history_popup_matches_for_testing()
                            .empty(),
                        true);
        (void)inputs_before;
        // Ctrl+C yields a fresh shell line; tracking resumes from there.
        SendChar(hwnd, L'\x03');
        PumpMessages(hwnd, 0);
        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        ok &= CheckBool((prefix + ".visible").c_str(),
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        const std::vector<std::wstring> matches =
            fixture.window->history_popup_matches_for_testing();
        ok &= CheckSize((prefix + ".count").c_str(), matches.size(), 1);
        ok &= CheckBool((prefix + ".match").c_str(),
                        !matches.empty() && matches[0] == L"git status", true);
    }
    return ok;
}

bool TestPopupLineEditTracking() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("popup_edit.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git status\n"));
    PumpMessages(hwnd, 50);

    struct KeyCase {
        UINT vk;
        const char* name;
    };
    const KeyCase keys[] = {
        {VK_INSERT, "ins"}, {VK_PRIOR, "pgup"}, {VK_NEXT, "pgdn"},
    };
    for (const KeyCase& key : keys) {
        const std::string prefix = std::string("popup_edit.") + key.name;
        // Ctrl+C yields a fresh known-empty shell line before each case.
        SendChar(hwnd, L'\x03');
        PumpMessages(hwnd, 0);
        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        ok &= CheckBool((prefix + ".popup_visible").c_str(),
                        fixture.window->history_popup_visible_for_testing(),
                        true);

        const std::size_t inputs_before_key = fixture.fake->input_count();
        const std::size_t keys_before_key = fixture.fake->key_count();
        SendKeyTranslated(hwnd, key.vk);
        ok &= CheckBool((prefix + ".popup_closed").c_str(),
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        // The editing key still goes to the remote shell, without injecting
        // any history fill payload.
        ok &= CheckSize((prefix + ".key_forwarded").c_str(),
                        fixture.fake->key_count(), keys_before_key + 1);
        ok &= CheckSize((prefix + ".key_no_payload").c_str(),
                        fixture.fake->input_count(), inputs_before_key);

        // REV-01: the forwarded key may have moved within a non-empty remote
        // line. The next Up must pass through too instead of recalling local
        // history with zero erases and appending it to the remote line.
        const std::size_t inputs_before_up = fixture.fake->input_count();
        const std::size_t keys_before_up = fixture.fake->key_count();
        SendKeyTranslated(hwnd, VK_UP);
        ok &= CheckSize((prefix + ".up_forwarded").c_str(),
                        fixture.fake->key_count(), keys_before_up + 1);
        ok &= CheckSize((prefix + ".up_no_history_fill").c_str(),
                        fixture.fake->input_count(), inputs_before_up);
        ok &= CheckBool((prefix + ".up_popup_hidden").c_str(),
                        fixture.window->history_popup_visible_for_testing(),
                        false);
    }
    return ok;
}

bool TestCursorLineEditTracking() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("cursor_edit.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git status\necho ab\necho b\n"));
    PumpMessages(hwnd, 50);
    const sutty::SessionTab* pane =
        fixture.window->session_object_for_testing();

    // Cursor keys stay tracked while the popup is visible and keep it open.
    struct CursorCase {
        UINT vk;
        const char* name;
        std::size_t expected_cursor;
    };
    // RC-06-2: Right accepts the selected history command as a whole-line
    // replacement, never forwards a Right arrow, and closes the popup.
    {
        SendChar(hwnd, L'\x03');
        PumpMessages(hwnd, 0);
        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        const std::size_t keys_before = fixture.fake->key_count();
        const std::size_t inputs_before = fixture.fake->input_count();
        SendKeyTranslated(hwnd, VK_RIGHT);
        ok &= CheckSize("cursor_key.right.no_key_forwarded",
                        fixture.fake->key_count(), keys_before);
        ok &= CheckSize("cursor_key.right.payload",
                        fixture.fake->input_count(), inputs_before + 1);
        ok &= CheckBool("cursor_key.right.payload_value",
                        fixture.fake->last_input() ==
                            std::string(3, '\x7f') + "git status",
                        true);
        ok &= CheckBool("cursor_key.right.line",
                        pane->command_history.current_line() == L"git status",
                        true);
        ok &= CheckSize("cursor_key.right.cursor",
                        pane->command_history.cursor_codepoint_index(), 10);
        ok &= CheckBool("cursor_key.right.popup_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
    }
    const CursorCase cursor_cases[] = {
        {VK_LEFT, "left", 2},   {VK_HOME, "home", 0},
        {VK_END, "end", 3},     {VK_DELETE, "del", 3},
    };
    for (const CursorCase& item : cursor_cases) {
        const std::string prefix =
            std::string("cursor_key.") + item.name;
        SendChar(hwnd, L'\x03');
        PumpMessages(hwnd, 0);
        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        ok &= CheckBool((prefix + ".popup_visible").c_str(),
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        const std::size_t keys_before = fixture.fake->key_count();
        const std::size_t inputs_before = fixture.fake->input_count();
        SendKeyTranslated(hwnd, item.vk);
        ok &= CheckSize((prefix + ".key_forwarded").c_str(),
                        fixture.fake->key_count(), keys_before + 1);
        ok &= CheckSize((prefix + ".no_payload").c_str(),
                        fixture.fake->input_count(), inputs_before);
        ok &= CheckBool((prefix + ".line_kept").c_str(),
                        pane != nullptr &&
                            pane->command_history.current_line() == L"git",
                        true);
        ok &= CheckSize((prefix + ".cursor").c_str(),
                        pane->command_history.cursor_codepoint_index(),
                        item.expected_cursor);
        ok &= CheckBool((prefix + ".popup_kept").c_str(),
                        fixture.window->history_popup_visible_for_testing(),
                        true);
    }

    // Middle insert/delete via window input updates the tracked line.
    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"echo ab");
    PumpMessages(hwnd, 0);
    ok &= CheckSize("cursor_edit.typed.cursor",
                    pane->command_history.cursor_codepoint_index(), 7);
    SendKeyTranslated(hwnd, VK_LEFT);
    SendChar(hwnd, L'\b');
    PumpMessages(hwnd, 0);
    ok &= CheckBool("cursor_edit.backspace_mid.line",
                    pane->command_history.current_line() == L"echo b", true);
    ok &= CheckSize("cursor_edit.backspace_mid.cursor",
                    pane->command_history.cursor_codepoint_index(), 5);
    ok &= CheckBool("cursor_edit.popup.updated",
                    fixture.window->history_popup_visible_for_testing(), true);
    const std::vector<std::wstring> matches =
        fixture.window->history_popup_matches_for_testing();
    ok &= CheckSize("cursor_edit.popup.count", matches.size(), 1);
    ok &= CheckBool("cursor_edit.popup.match",
                    !matches.empty() && matches[0] == L"echo b", true);

    SendKeyTranslated(hwnd, VK_HOME);
    ok &= CheckSize("cursor_edit.home",
                    pane->command_history.cursor_codepoint_index(), 0);
    ok &= CheckBool("cursor_edit.popup.kept_home",
                    fixture.window->history_popup_visible_for_testing(), true);
    SendText(hwnd, L"x");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("cursor_edit.home.insert",
                    pane->command_history.current_line() == L"xecho b", true);
    ok &= CheckSize("cursor_edit.home.insert.cursor",
                    pane->command_history.cursor_codepoint_index(), 1);

    // Ctrl+E / Ctrl+B / Delete are tracked through AppendText control codes.
    SendChar(hwnd, L'\x05');
    PumpMessages(hwnd, 0);
    ok &= CheckSize("cursor_edit.ctrl_e",
                    pane->command_history.cursor_codepoint_index(), 7);
    SendChar(hwnd, L'\x02');
    PumpMessages(hwnd, 0);
    ok &= CheckSize("cursor_edit.ctrl_b",
                    pane->command_history.cursor_codepoint_index(), 6);
    SendKeyTranslated(hwnd, VK_DELETE);
    ok &= CheckBool("cursor_edit.delete.line",
                    pane->command_history.current_line() == L"xecho ", true);
    ok &= CheckSize("cursor_edit.delete.cursor",
                    pane->command_history.cursor_codepoint_index(), 6);
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    ok &= CheckBool("cursor_edit.submit.recorded",
                    pane->command_history.Query(L"xecho").size() == 1, true);

    // Modified cursor keys are shell-specific (word/selection); fail closed.
    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    const std::size_t keys_before_modified = fixture.fake->key_count();
    fixture.window->SetSessionModifiersForTesting(true, false);
    SendKeyTranslated(hwnd, VK_LEFT);
    fixture.window->ClearSessionModifiersForTesting();
    ok &= CheckSize("cursor_mod.key_forwarded", fixture.fake->key_count(),
                    keys_before_modified + 1);
    ok &= CheckBool("cursor_mod.invalidated",
                    pane->command_history.line_unknown(), true);

    // History fill from a mid-line caret sends End before the DEL payload.
    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    SendKeyTranslated(hwnd, VK_HOME);
    ok &= CheckSize("cursor_fill.home",
                    pane->command_history.cursor_codepoint_index(), 0);
    const std::size_t keys_before_fill = fixture.fake->key_count();
    const std::size_t inputs_before_fill = fixture.fake->input_count();
    SendKeyTranslated(hwnd, VK_RIGHT);
    ok &= CheckSize("cursor_fill.end_key",
                    fixture.fake->key_count(), keys_before_fill + 1);
    ok &= CheckSize("cursor_fill.payload_count",
                    fixture.fake->input_count(), inputs_before_fill + 1);
    ok &= CheckBool("cursor_fill.payload",
                    fixture.fake->last_input() ==
                        std::string(3, '\x7f') + "git status",
                    true);
    ok &= CheckBool("cursor_fill.line",
                    pane->command_history.current_line() == L"git status",
                    true);
    ok &= CheckSize("cursor_fill.cursor",
                    pane->command_history.cursor_codepoint_index(), 10);
    return ok;
}

bool TestClickCursorTracking() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("click_cursor.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    const sutty::SessionTab* pane =
        fixture.window->session_object_for_testing();
    auto frame = MakeFrame(fixture.window->grid_columns(),
                           fixture.window->grid_rows(), 2, false);
    auto* mutable_frame =
        std::const_pointer_cast<FrameSnapshot>(frame).get();
    mutable_frame->screen.cursor.row = 0;
    mutable_frame->screen.cursor.column = 3;
    fixture.fake->PushFrame(std::move(frame));
    PumpMessages(hwnd, 50);

    const auto layout =
        fixture.window->pane_grid_for_testing(101, 101);
    const auto cell_x = [&](unsigned column) {
        return static_cast<int>(layout.origin_x) +
               static_cast<int>((column * 2u + 1u) * layout.cell_width / 2u);
    };
    const auto cell_y = [&](unsigned row) {
        return static_cast<int>(layout.origin_y) +
               static_cast<int>((row * 2u + 1u) * layout.cell_height / 2u);
    };

    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckSize("click_cursor.typed",
                    pane->command_history.cursor_codepoint_index(), 3);

    // Click left from screen column 3 to column 1 -> two Left arrows, tracked
    // cursor moves from 3 to 1 without invalidating the line.
    const std::size_t keys_before_click = fixture.fake->key_count();
    SendLeftClick(hwnd, cell_x(1), cell_y(0));
    PumpMessages(hwnd, 0);
    ok &= CheckSize("click_cursor.left_keys",
                    fixture.fake->key_count(), keys_before_click + 2);
    ok &= CheckBool("click_cursor.known",
                    !pane->command_history.line_unknown(), true);
    ok &= CheckSize("click_cursor.left_pos",
                    pane->command_history.cursor_codepoint_index(), 1);
    SendText(hwnd, L"X");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("click_cursor.insert",
                    pane->command_history.current_line() == L"gXit", true);
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    ok &= CheckBool("click_cursor.recorded",
                    pane->command_history.Query(L"gXit").size() == 1, true);

    // Overflow: screen cursor column 3 implies two Left keys, but the tracked
    // line is empty. Reject the click, send no keys, and invalidate the line.
    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    const std::size_t keys_before_overflow = fixture.fake->key_count();
    SendLeftClick(hwnd, cell_x(1), cell_y(0));
    PumpMessages(hwnd, 0);
    ok &= CheckSize("click_cursor.overflow_no_keys",
                    fixture.fake->key_count(), keys_before_overflow);
    ok &= CheckBool("click_cursor.overflow_unknown",
                    pane->command_history.line_unknown(), true);
    return ok;
}

bool TestAltScreenHistoryIsolation() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("alt_iso.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git status\n"));
    PumpMessages(hwnd, 50);

    SendText(hwnd, L"pre");
    PumpMessages(hwnd, 0);
    fixture.fake->PushFrame(MakeFrame(fixture.window->grid_columns(),
                                      fixture.window->grid_rows(), 2, true));
    PumpMessages(hwnd, 50);
    ok &= CheckBool("alt_iso.entered_hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    SendText(hwnd, L"altsecret");
    SendChar(hwnd, L'\r');
    SendText(hwnd, L"altpartial");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("alt_iso.typing_hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    fixture.fake->PushFrame(MakeFrame(fixture.window->grid_columns(),
                                      fixture.window->grid_rows(), 3, false));
    PumpMessages(hwnd, 50);
    ok &= CheckBool("alt_iso.left_hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("alt_iso.reset_on_alt",
                    fixture.window->history_popup_visible_for_testing(), true);
    const std::vector<std::wstring> matches =
        fixture.window->history_popup_matches_for_testing();
    ok &= CheckSize("alt_iso.reset_count", matches.size(), 1);
    ok &= CheckBool("alt_iso.reset_match",
                    !matches.empty() && matches[0] == L"git status", true);

    SendChar(hwnd, L'\x1b');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"altsecret");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("alt_iso.no_local_record",
                    fixture.window->history_popup_visible_for_testing(), false);
    ok &= CheckSize("alt_iso.no_match",
                    fixture.window->history_popup_matches_for_testing().size(), 0);
    return ok;
}

bool TestMultilineTabFillRejected() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("multiline.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kFish,
        "- cmd: echo one\\necho two\n"
        "  when: 1700000000\n"
        "- cmd: git status\n"
        "  when: 1700000001\n"));
    PumpMessages(hwnd, 50);
    SendText(hwnd, L"one");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("multiline.popup",
                    fixture.window->history_popup_visible_for_testing(), true);
    const std::vector<std::wstring> matches =
        fixture.window->history_popup_matches_for_testing();
    ok &= CheckSize("multiline.count", matches.size(), 1);
    ok &= CheckBool("multiline.match",
                    !matches.empty() && matches[0] == L"echo one\necho two",
                    true);

    const std::size_t before_right = fixture.fake->input_count();
    SendKeyTranslated(hwnd, VK_RIGHT);
    ok &= CheckSize("multiline.right_rejected", fixture.fake->input_count(),
                    before_right);
    ok &= CheckBool("multiline.popup_kept",
                    fixture.window->history_popup_visible_for_testing(), true);
    return ok;
}

bool TestEmptyLineRecall() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("empty.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();

    // No history available yet: preserve native-shell Up/Down fallback.
    const std::size_t keys_before_fallback = fixture.fake->key_count();
    const std::size_t inputs_before_fallback = fixture.fake->input_count();
    SendKeyTranslated(hwnd, VK_UP);
    ok &= CheckBool("empty.fallback.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    ok &= CheckSize("empty.fallback.key", fixture.fake->key_count(),
                    keys_before_fallback + 1);
    SendKeyTranslated(hwnd, VK_DOWN);
    ok &= CheckBool("empty.down_fallback.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    ok &= CheckSize("empty.down_fallback.key", fixture.fake->key_count(),
                    keys_before_fallback + 2);
    ok &= CheckSize("empty.fallback.no_input", fixture.fake->input_count(),
                    inputs_before_fallback);
    // The forwarded Up/Down may have recalled shell-side history (AUD-83):
    // Ctrl+C returns to a known-empty line before local recall starts.
    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);

    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git status\ngit log\nls -la\n"));
    PumpMessages(hwnd, 50);

    // Plain Up on an empty line recalls the newest command as a full line
    // insertion through the normal input path; the filter popup stays hidden.
    std::size_t inputs_before_up = fixture.fake->input_count();
    const std::size_t keys_before_up = fixture.fake->key_count();
    SendKeyTranslated(hwnd, VK_UP);
    ok &= CheckBool("empty.up.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    ok &= CheckSize("empty.up.one_input", fixture.fake->input_count(),
                    inputs_before_up + 1);
    ok &= CheckBool("empty.up.payload",
                    fixture.fake->last_input() == "ls -la", true);
    ok &= CheckSize("empty.up.no_key", fixture.fake->key_count(),
                    keys_before_up);

    // Repeated Up walks older entries; Down walks back toward the newest.
    SendKeyTranslated(hwnd, VK_UP);
    ok &= CheckBool("empty.up.older.payload",
                    fixture.fake->last_input() ==
                        EraseThen("ls -la", "git log"),
                    true);
    ok &= CheckBool("empty.up.older.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    SendKeyTranslated(hwnd, VK_UP);
    ok &= CheckBool("empty.up.oldest.payload",
                    fixture.fake->last_input() ==
                        EraseThen("git log", "git status"),
                    true);
    inputs_before_up = fixture.fake->input_count();
    SendKeyTranslated(hwnd, VK_UP);
    ok &= CheckSize("empty.up.clamp", fixture.fake->input_count(),
                    inputs_before_up);
    ok &= CheckBool("empty.up.clamp.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    SendKeyTranslated(hwnd, VK_DOWN);
    ok &= CheckBool("empty.down.newer.payload",
                    fixture.fake->last_input() ==
                        EraseThen("git status", "git log"),
                    true);
    SendKeyTranslated(hwnd, VK_DOWN);
    ok &= CheckBool("empty.down.newest.payload",
                    fixture.fake->last_input() ==
                        EraseThen("git log", "ls -la"),
                    true);
    SendKeyTranslated(hwnd, VK_DOWN);
    ok &= CheckBool("empty.down.to_empty.payload",
                    fixture.fake->last_input() == EraseThen("ls -la", ""),
                    true);
    ok &= CheckBool("empty.down.to_empty.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    // Once back on the empty line, Down is no longer consumed and falls back
    // to the remote shell; Up starts a fresh recall of the newest entry.
    const std::size_t keys_before_empty_down = fixture.fake->key_count();
    const std::size_t inputs_before_empty_down = fixture.fake->input_count();
    SendKeyTranslated(hwnd, VK_DOWN);
    ok &= CheckSize("empty.down_on_empty.key", fixture.fake->key_count(),
                    keys_before_empty_down + 1);
    ok &= CheckSize("empty.down_on_empty.no_input",
                    fixture.fake->input_count(), inputs_before_empty_down);
    // AUD-83: the forwarded Down may fill the remote line from the shell's
    // own history, so the line is no longer known to be empty; Up falls back
    // to the shell until Ctrl+C resets the tracking state.
    SendKeyTranslated(hwnd, VK_UP);
    ok &= CheckSize("empty.up_after_shell.forwarded", fixture.fake->key_count(),
                    keys_before_empty_down + 2);
    ok &= CheckSize("empty.up_after_shell.no_input",
                    fixture.fake->input_count(), inputs_before_empty_down);
    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    SendKeyTranslated(hwnd, VK_UP);
    ok &= CheckBool("empty.restart.payload",
                    fixture.fake->last_input() == "ls -la", true);
    ok &= CheckBool("empty.restart.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    // Editing the recalled line deactivates direct recall and resumes the
    // filtered popup against the complete tracked line.
    SendChar(hwnd, L'\b');
    PumpMessages(hwnd, 0);
    ok &= CheckBool("edited.backspace.payload",
                    fixture.fake->last_input() == "\b", true);
    ok &= CheckBool("edited.popup.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    std::vector<std::wstring> matches =
        fixture.window->history_popup_matches_for_testing();
    ok &= CheckSize("edited.popup.count", matches.size(), 1);
    ok &= CheckBool("edited.popup.match",
                    !matches.empty() && matches[0] == L"ls -la", true);

    const std::size_t inputs_before_esc = fixture.fake->input_count();
    const std::size_t keys_before_esc = fixture.fake->key_count();
    SendKeyTranslated(hwnd, VK_ESCAPE);
    ok &= CheckBool("edited.esc.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    ok &= CheckSize("edited.esc.no_input", fixture.fake->input_count(),
                    inputs_before_esc);
    ok &= CheckSize("edited.esc.no_key", fixture.fake->key_count(),
                    keys_before_esc);

    // Submitting the edited line records it as newest local history and the
    // next Up recalls it directly without a popup.
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    ok &= CheckBool("edited.submit.payload",
                    fixture.fake->last_input() == "\r", true);
    ok &= CheckBool("edited.submit.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    SendKeyTranslated(hwnd, VK_UP);
    ok &= CheckBool("edited.recall.payload",
                    fixture.fake->last_input() == "ls -l", true);
    ok &= CheckBool("edited.recall.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    // Enter after a direct fill submits normally and leaves no popup behind.
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    ok &= CheckBool("submitted.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    SendKeyTranslated(hwnd, VK_UP);
    ok &= CheckBool("submitted.recall.payload",
                    fixture.fake->last_input() == "ls -l", true);

    // Recalling local history before the remote snapshot arrives keeps the
    // popup hidden and refreshes the recall list in place when remote lands.
    Fixture late;
    ok &= CheckBool("late.init", InitFixture(&late), true);
    if (!ok) {
        return false;
    }
    HWND late_hwnd = late.window->hwnd();
    SendText(late_hwnd, L"echo hi");
    SendChar(late_hwnd, L'\r');
    PumpMessages(late_hwnd, 0);
    SendKeyTranslated(late_hwnd, VK_UP);
    ok &= CheckBool("late.up.hidden",
                    late.window->history_popup_visible_for_testing(), false);
    ok &= CheckBool("late.up.payload",
                    late.fake->last_input() == "echo hi", true);
    late.fake->PublishHistory(MakeHistoryResult(
        late.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git status\n"));
    PumpMessages(late_hwnd, 50);
    ok &= CheckBool("late.remote.popup.hidden",
                    late.window->history_popup_visible_for_testing(), false);
    SendKeyTranslated(late_hwnd, VK_UP);
    ok &= CheckBool("late.remote.older.payload",
                    late.fake->last_input() ==
                        EraseThen("echo hi", "git status"),
                    true);
    ok &= CheckBool("late.remote.older.hidden",
                    late.window->history_popup_visible_for_testing(), false);
    SendKeyTranslated(late_hwnd, VK_DOWN);
    ok &= CheckBool("late.remote.newer.payload",
                    late.fake->last_input() ==
                        EraseThen("git status", "echo hi"),
                    true);
    return ok;
}

bool TestMultilineDirectRecallSkipped() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("multiline_recall.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kFish,
        "- cmd: echo one\\necho two\n"
        "  when: 1700000000\n"
        "- cmd: git status\n"
        "  when: 1700000001\n"));
    PumpMessages(hwnd, 50);

    const std::size_t inputs_before = fixture.fake->input_count();
    const std::size_t keys_before = fixture.fake->key_count();
    SendKeyTranslated(hwnd, VK_UP);
    ok &= CheckBool("multiline_recall.skip.payload",
                    fixture.fake->last_input() == "git status", true);
    ok &= CheckSize("multiline_recall.skip.inputs",
                    fixture.fake->input_count(), inputs_before + 1);
    ok &= CheckSize("multiline_recall.skip.keys", fixture.fake->key_count(),
                    keys_before);
    SendKeyTranslated(hwnd, VK_UP);
    ok &= CheckSize("multiline_recall.no_unsafe_fill",
                    fixture.fake->input_count(), inputs_before + 1);
    ok &= CheckBool("multiline_recall.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    // When only unsafe multiline history exists, empty-line Up falls back to
    // the remote shell instead of injecting embedded newlines.
    Fixture only_unsafe;
    ok &= CheckBool("only_unsafe.init", InitFixture(&only_unsafe), true);
    if (!ok) {
        return false;
    }
    only_unsafe.fake->PublishHistory(MakeHistoryResult(
        only_unsafe.fake->last_history_request(), RemoteHistoryShell::kFish,
        "- cmd: echo one\\necho two\n"
        "  when: 1700000000\n"));
    PumpMessages(only_unsafe.window->hwnd(), 50);
    const std::size_t unsafe_inputs_before = only_unsafe.fake->input_count();
    const std::size_t unsafe_keys_before = only_unsafe.fake->key_count();
    SendKeyTranslated(only_unsafe.window->hwnd(), VK_UP);
    ok &= CheckSize("only_unsafe.fallback.inputs",
                    only_unsafe.fake->input_count(), unsafe_inputs_before);
    ok &= CheckSize("only_unsafe.fallback.key",
                    only_unsafe.fake->key_count(), unsafe_keys_before + 1);
    ok &= CheckBool("only_unsafe.fallback.hidden",
                    only_unsafe.window->history_popup_visible_for_testing(),
                    false);
    return ok;
}

bool TestLateRemoteAndReconnect() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("reconnect.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    const std::uint64_t first_request = fixture.fake->last_history_request();
    ok &= CheckBool("reconnect.first.id", first_request != 0, true);

    // Typed before remote history arrives: no popup yet.
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("late.before.remote.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    fixture.fake->PublishHistory(MakeHistoryResult(
        first_request, RemoteHistoryShell::kBash, "git status\n"));
    PumpMessages(hwnd, 50);
    ok &= CheckBool("late.after.remote.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    std::vector<std::wstring> matches =
        fixture.window->history_popup_matches_for_testing();
    ok &= CheckSize("late.after.remote.count", matches.size(), 1);
    ok &= CheckBool("late.after.remote.match",
                    !matches.empty() && matches[0] == L"git status", true);

    // Reconnect clears remote history, cancels the popup, and resets the
    // in-progress line; returning to kRunning issues a fresh request.
    fixture.fake->SetConnectionState(SessionState::kReconnecting);
    PumpMessages(hwnd, 50);
    ok &= CheckBool("reconnect.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    fixture.fake->SetConnectionState(SessionState::kRunning);
    PumpMessages(hwnd, 50);
    ok &= CheckBool("reconnect.request.count",
                    fixture.fake->history_post_count() == 2, true);
    const std::uint64_t second_request = fixture.fake->last_history_request();
    ok &= CheckBool("reconnect.request.new", second_request > first_request,
                    true);

    // A failed query degrades silently: no popup and no remote matches.
    fixture.fake->PublishHistory(
        MakeHistoryResult(second_request, RemoteHistoryShell::kUnknown, "",
                          false));
    PumpMessages(hwnd, 50);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("failure.silent.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    // Clear the failed query line and build a local-history command.
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"echo hi");
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"echo");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("local.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    matches = fixture.window->history_popup_matches_for_testing();
    ok &= CheckSize("local.count", matches.size(), 1);
    ok &= CheckBool("local.match",
                    !matches.empty() && matches[0] == L"echo hi", true);

    // Switching focus to a split pane cancels the active popup.
    const std::uint32_t tab_id = fixture.window->active_tab_id_for_testing();
    auto* extra = fixture.window->SplitPaneForTesting(
        tab_id, 9001, sutty::SplitDirection::kRight, true);
    ok &= CheckBool("split.created", extra != nullptr, true);
    PumpMessages(hwnd, 50);
    ok &= CheckBool("split.focus.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    return ok;
}

bool TestCdPredictionFusionAndTabFill() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("cd.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->SetCurrentDirectory("/home/jm");
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "cd docs\ncd olddir\necho cd\ngit status\n"));
    PumpMessages(hwnd, 50);

    SendText(hwnd, L"cd ");
    PumpMessages(hwnd, 0);
    ok &= CheckSize("cd.post.count", fixture.fake->cd_post_count(), 1);
    const CdDirectoryQuery query = fixture.fake->last_cd_query();
    ok &= CheckBool("cd.query.root",
                    query.root == CdDirectoryQueryRoot::kCwd, true);
    ok &= CheckBool("cd.query.dir", query.directory == "/home/jm", true);

    std::vector<std::wstring> matches =
        fixture.window->history_popup_matches_for_testing();
    ok &= CheckStrings("cd.history_only.matches", matches,
                       {L"echo cd", L"cd olddir", L"cd docs"});
    ok &= CheckBool(
        "cd.history_only.header",
        fixture.window->history_popup_header_for_testing() ==
            L"历史命令 (3 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭",
        true);
    ok &= CheckBool("cd.history_only.selected",
                    fixture.window->history_popup_selected_for_testing() == 0,
                    true);

    fixture.fake->PublishCdDirectory(MakeCdResult(
        fixture.fake->last_cd_request_id(),
        "docs/\nProjects/\nzzz/\n"));
    PumpMessages(hwnd, 50);
    matches = fixture.window->history_popup_matches_for_testing();
    ok &= CheckStrings("cd.fused.matches", matches,
                       {L"cd docs", L"cd Projects", L"cd zzz", L"echo cd",
                        L"cd olddir"});
    ok &= CheckBool(
        "cd.fused.header",
        fixture.window->history_popup_header_for_testing() ==
            L"命令建议 (5 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭",
        true);
    // Late directory listing keeps the selected item identity ("echo cd"),
    // which moved from index 0 to index 3.
    ok &= CheckBool("cd.fused.identity",
                    fixture.window->history_popup_selected_for_testing() == 3,
                    true);

    SendKey(hwnd, VK_UP);
    ok &= CheckBool("cd.up.zzz",
                    fixture.window->history_popup_selected_for_testing() == 2,
                    true);
    SendKey(hwnd, VK_UP);
    ok &= CheckBool("cd.up.projects",
                    fixture.window->history_popup_selected_for_testing() == 1,
                    true);
    SendKey(hwnd, VK_UP);
    ok &= CheckBool("cd.up.docs",
                    fixture.window->history_popup_selected_for_testing() == 0,
                    true);
    SendKey(hwnd, VK_UP);
    ok &= CheckBool("cd.up.clamp",
                    fixture.window->history_popup_selected_for_testing() == 0,
                    true);

    const std::size_t inputs_before = fixture.fake->input_count();
    SendKeyTranslated(hwnd, VK_RIGHT);
    PumpMessages(hwnd, 0);
    ok &= CheckSize("cd.right.inputs", fixture.fake->input_count(),
                    inputs_before + 1);
    ok &= CheckBool("cd.right.payload",
                    fixture.fake->last_input() == "docs/", true);
    ok &= CheckBool("cd.right.no_enter",
                    !fixture.fake->last_input().empty() &&
                        fixture.fake->last_input().back() != '\r',
                    true);
    ok &= CheckBool("cd.right.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    const sutty::SessionTab* pane =
        fixture.window->session_object_for_testing();
    ok &= CheckBool("cd.right.line",
                    pane != nullptr &&
                        pane->command_history.current_line() == L"cd docs/",
                    true);
    ok &= CheckSize("cd.right.cursor",
                    pane->command_history.cursor_codepoint_index(), 8);
    return ok;
}

bool TestCdPredictionQuotingUtf8AndQueueFull() {
    bool ok = true;
    {
        Fixture fixture;
        ok &= CheckBool("cd.quote.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "-dash/\n"));
        PumpMessages(hwnd, 50);
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("cd.quote.dash",
                        fixture.fake->last_input() == "./-dash/", true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("cd.squote.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "quo'te/\n"));
        PumpMessages(hwnd, 50);
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("cd.quote.single",
                        fixture.fake->last_input() == "'quo'\\''te'/",
                        true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("cd.space.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(),
            WideUtf8(L"中文 目录/\n")));
        PumpMessages(hwnd, 50);
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("cd.quote.utf8_space",
                        fixture.fake->last_input() ==
                            WideUtf8(L"'中文 目录'/"),
                        true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("cd.home.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cd ~/");
        PumpMessages(hwnd, 0);
        const CdDirectoryQuery query = fixture.fake->last_cd_query();
        ok &= CheckBool("cd.home.root",
                        query.root == CdDirectoryQueryRoot::kHome, true);
        ok &= CheckBool("cd.home.dir", query.directory.empty(), true);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), WideUtf8(L"项目/\n")));
        PumpMessages(hwnd, 50);
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("cd.home.fill",
                        fixture.fake->last_input() ==
                            std::string(2, '\x7f') + WideUtf8(L"~/项目/"),
                        true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("cd.emoji.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cd ");
        SendChar(hwnd, 0xd83d);
        SendChar(hwnd, 0xde00);
        PumpMessages(hwnd, 0);
        const std::wstring emoji_dir = L"\xD83D\xDE00" L"dir";
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(),
            WideUtf8(emoji_dir + L"/\n")));
        PumpMessages(hwnd, 50);
        std::vector<std::wstring> matches =
            fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("cd.emoji.matches", matches,
                           {L"cd " + emoji_dir});
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        const std::string expected_emoji =
            std::string(1, '\x7f') + WideUtf8(emoji_dir + L"/");
        ok &= CheckBool("cd.emoji.token_payload",
                        fixture.fake->last_input() == expected_emoji, true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("cd.queue.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "docs/\n"));
        PumpMessages(hwnd, 50);
        const std::size_t inputs_before = fixture.fake->input_count();
        fixture.fake->FailNextInputQueueFull();
        fixture.window->FailNextInputRetryTimerForTesting();
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckSize("cd.queue.no_input", fixture.fake->input_count(),
                        inputs_before);
        ok &= CheckBool("cd.queue.popup_kept",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        const std::vector<std::wstring> matches =
            fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("cd.queue.matches", matches, {L"cd docs"});
        const sutty::SessionTab* pane =
            fixture.window->session_object_for_testing();
        ok &= CheckBool("cd.queue.line_kept",
                        pane != nullptr &&
                            pane->command_history.current_line() == L"cd ",
                        true);
        ok &= CheckSize("cd.queue.cursor_kept",
                        pane->command_history.cursor_codepoint_index(), 3);
    }
    return ok;
}

bool TestCdPredictionLateGuardsAndFallback() {
    bool ok = true;
    {
        Fixture fixture;
        ok &= CheckBool("cd.late.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("cd.late.initially_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        const std::uint64_t first_cd = fixture.fake->last_cd_request_id();
        fixture.fake->PublishCdDirectory(
            MakeCdResult(first_cd, "zeta/\nalpha/\n"));
        PumpMessages(hwnd, 50);
        std::vector<std::wstring> matches =
            fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("cd.late.dir_only", matches,
                           {L"cd alpha", L"cd zeta"});
        ok &= CheckBool(
            "cd.late.dir_header",
            fixture.window->history_popup_header_for_testing() ==
                L"命令建议 (2 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭",
            true);

        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "cd alpha\ncd beta\nother\n"));
        PumpMessages(hwnd, 50);
        matches = fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("cd.late.history_matches", matches,
                           {L"cd alpha", L"cd zeta", L"cd beta"});
        ok &= CheckBool("cd.late.identity",
                        fixture.window->history_popup_selected_for_testing() ==
                            0,
                        true);

        const std::size_t inputs_before_esc = fixture.fake->input_count();
        const std::size_t keys_before_esc = fixture.fake->key_count();
        SendKeyTranslated(hwnd, VK_ESCAPE);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("cd.esc.hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        ok &= CheckSize("cd.esc.no_input", fixture.fake->input_count(),
                        inputs_before_esc);
        ok &= CheckSize("cd.esc.no_key", fixture.fake->key_count(),
                        keys_before_esc);

        SendText(hwnd, L"a");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("cd.esc.reopen_edit",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        matches = fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("cd.esc.reopen_matches", matches, {L"cd alpha"});

        const std::size_t inputs_before_enter = fixture.fake->input_count();
        SendKeyTranslated(hwnd, VK_RETURN);
        PumpMessages(hwnd, 0);
        ok &= CheckSize("cd.enter.inputs", fixture.fake->input_count(),
                        inputs_before_enter + 1);
        ok &= CheckBool("cd.enter.raw_cr",
                        fixture.fake->last_input() == "\r", true);
        ok &= CheckBool("cd.enter.hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);

        // Reconnect clears the line/candidates; a subsequent cd line issues a
        // fresh request id instead of reusing the old pending identity.
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        const std::uint64_t before_reconnect =
            fixture.fake->last_cd_request_id();
        fixture.fake->SetConnectionState(SessionState::kReconnecting);
        PumpMessages(hwnd, 50);
        fixture.fake->SetConnectionState(SessionState::kRunning);
        PumpMessages(hwnd, 50);
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("cd.reconnect.new_request",
                        fixture.fake->last_cd_request_id() >
                            before_reconnect,
                        true);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "alpha/\n"));
        PumpMessages(hwnd, 50);
        ok &= CheckBool("cd.reconnect.popup",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        fixture.window->SetSessionModifiersForTesting(true, true);
        SendKey(hwnd, 'F');
        fixture.window->SetSessionModifiersForTesting(false, false);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("cd.search.hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
    }
    {
        Fixture fixture;
        ok &= CheckBool("cd.alt.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "docs/\n"));
        PumpMessages(hwnd, 50);
        ok &= CheckBool("cd.alt.visible",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        fixture.fake->PushFrame(MakeFrame(fixture.window->grid_columns(),
                                          fixture.window->grid_rows(), 2,
                                          true));
        PumpMessages(hwnd, 50);
        ok &= CheckBool("cd.alt.hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
    }
    {
        Fixture fixture;
        ok &= CheckBool("cd.ime.init", InitFixture(&fixture, true), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "docs/\n"));
        PumpMessages(hwnd, 50);
        ok &= CheckBool("cd.ime.visible",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        SendMessageW(hwnd, WM_IME_STARTCOMPOSITION, 0, 0);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("cd.ime.active",
                        fixture.window->ime_active_for_testing(), true);
        ok &= CheckBool("cd.ime.popup_inactive",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        const std::size_t inputs_before = fixture.fake->input_count();
        SendKeyTranslated(hwnd, VK_TAB);
        PumpMessages(hwnd, 0);
        ok &= CheckSize("cd.ime.tab_no_input", fixture.fake->input_count(),
                        inputs_before);
    }
    {
        Fixture fixture;
        ok &= CheckBool("cd.fail.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "", false));
        PumpMessages(hwnd, 50);
        ok &= CheckBool("cd.fail.hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "cd docs\n"));
        PumpMessages(hwnd, 50);
        const std::vector<std::wstring> matches =
            fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("cd.fail.history_only", matches, {L"cd docs"});
        ok &= CheckBool(
            "cd.fail.header",
            fixture.window->history_popup_header_for_testing() ==
                L"历史命令 (1 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭",
            true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("cd.nocwd.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "cd docs\n"));
        PumpMessages(hwnd, 50);
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        ok &= CheckSize("cd.nocwd.no_query", fixture.fake->cd_post_count(), 0);
        ok &= CheckBool("cd.nocwd.history_fallback",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        const std::vector<std::wstring> matches =
            fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("cd.nocwd.matches", matches, {L"cd docs"});
    }
    {
        Fixture fixture;
        ok &= CheckBool("cd.syntax.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "cd -P docs\n"));
        PumpMessages(hwnd, 50);
        SendText(hwnd, L"cd -P");
        PumpMessages(hwnd, 0);
        // Typing passes through the active "cd " prefix, so one request may
        // already exist; the unsupported final line must still stay history
        // only even when that late directory result arrives.
        const std::uint64_t early_request =
            fixture.fake->last_cd_request_id();
        ok &= CheckBool("cd.syntax.header",
                        fixture.window->history_popup_header_for_testing() ==
                            L"历史命令 (1 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭",
                        true);
        if (early_request != 0) {
            fixture.fake->PublishCdDirectory(
                MakeCdResult(early_request, "docs/\n"));
            PumpMessages(hwnd, 50);
        }
        ok &= CheckBool(
            "cd.syntax.late_header",
            fixture.window->history_popup_header_for_testing() ==
                L"历史命令 (1 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭",
            true);
        const std::vector<std::wstring> syntax_matches =
            fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("cd.syntax.matches", syntax_matches,
                           {L"cd -P docs"});
    }
    return ok;
}

bool TestReadOnlyPathPrediction() {
    bool ok = true;
    std::vector<std::wstring> matches;
    {
        Fixture fixture;
        ok &= CheckBool("ro.cat.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cat ");
        PumpMessages(hwnd, 0);
        ok &= CheckSize("ro.cat.query", fixture.fake->cd_post_count(), 1);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(),
            "docs/\nREADME.md\nzeta.txt\n"));
        PumpMessages(hwnd, 50);
        matches =
            fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("ro.cat.matches", matches,
                           {L"cat README.md", L"cat docs", L"cat zeta.txt"});
        ok &= CheckBool(
            "ro.cat.header",
            fixture.window->history_popup_header_for_testing() ==
                L"命令建议 (3 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭",
            true);
        const std::size_t inputs_before = fixture.fake->input_count();
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckSize("ro.cat.right.inputs", fixture.fake->input_count(),
                        inputs_before + 1);
        ok &= CheckBool("ro.cat.right.payload",
                        fixture.fake->last_input() == "README.md", true);
        ok &= CheckBool("ro.cat.right.no_enter",
                        !fixture.fake->last_input().empty() &&
                            fixture.fake->last_input().back() != '\r',
                        true);
        ok &= CheckBool("ro.cat.right.hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        const sutty::SessionTab* pane =
            fixture.window->session_object_for_testing();
        ok &= CheckBool("ro.cat.right.line",
                        pane != nullptr &&
                            pane->command_history.current_line() ==
                                L"cat README.md",
                        true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("ro.dir.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cat d");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "README.md\ndocs/\n"));
        PumpMessages(hwnd, 50);
        matches = fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("ro.dir.matches", matches, {L"cat docs"});
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("ro.dir.right.payload",
                        fixture.fake->last_input() ==
                            std::string(1, '\x7f') + "docs/",
                        true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("ro.pushd.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"pushd ");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "README.md\ndocs/\n"));
        PumpMessages(hwnd, 50);
        matches = fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("ro.pushd.matches", matches, {L"pushd docs"});
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("ro.pushd.right.payload",
                        fixture.fake->last_input() == "docs/",
                        true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("ro.fallback.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "ls -l docs\n"));
        PumpMessages(hwnd, 50);
        SendText(hwnd, L"ls -l ");
        PumpMessages(hwnd, 0);
        matches = fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("ro.fallback.matches", matches, {L"ls -l docs"});
        ok &= CheckBool(
            "ro.fallback.header",
            fixture.window->history_popup_header_for_testing() ==
                L"历史命令 (1 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭",
            true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("ro.history.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "cat README.md\ncat /x/other.txt\n"));
        PumpMessages(hwnd, 50);
        SendText(hwnd, L"cat ");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(),
            "docs/\nREADME.md\nzeta.txt\n"));
        PumpMessages(hwnd, 50);
        matches = fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("ro.history.matches", matches,
                           {L"cat README.md", L"cat docs", L"cat zeta.txt",
                            L"cat /x/other.txt"});
    }
    return ok;
}

bool TestFileManagementPathPrediction() {
    bool ok = true;
    std::vector<std::wstring> matches;
    {
        Fixture fixture;
        ok &= CheckBool("fm.cp.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cp ");
        PumpMessages(hwnd, 0);
        ok &= CheckSize("fm.cp.query", fixture.fake->cd_post_count(), 1);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(),
            "docs/\nREADME.md\n"));
        PumpMessages(hwnd, 50);
        matches = fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("fm.cp.matches", matches,
                           {L"cp README.md", L"cp docs"});
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("fm.cp.right.payload",
                        fixture.fake->last_input() == "README.md", true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("fm.dest.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cp README.md d");
        PumpMessages(hwnd, 0);
        ok &= CheckSize("fm.dest.query", fixture.fake->cd_post_count(), 1);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(),
            "src/\nREADME.md\ndocs/\n"));
        PumpMessages(hwnd, 50);
        matches = fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("fm.dest.matches", matches,
                           {L"cp README.md docs"});
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("fm.dest.right.payload",
                        fixture.fake->last_input() ==
                            std::string(1, '\x7f') + "docs/",
                        true);
        const sutty::SessionTab* pane =
            fixture.window->session_object_for_testing();
        ok &= CheckBool("fm.dest.right.line",
                        pane != nullptr &&
                            pane->command_history.current_line() ==
                                L"cp README.md docs/",
                        true);
    }
    {
        Fixture fixture;
        ok &= CheckBool("fm.chmod.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"chmod 6");
        PumpMessages(hwnd, 0);
        ok &= CheckSize("fm.chmod.mode.noquery",
                        fixture.fake->cd_post_count(), 0);
        SendText(hwnd, L"44 ");
        PumpMessages(hwnd, 0);
        ok &= CheckSize("fm.chmod.query", fixture.fake->cd_post_count(), 1);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "run.sh\nbin/\n"));
        PumpMessages(hwnd, 50);
        matches = fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("fm.chmod.matches", matches,
                           {L"chmod 644 bin", L"chmod 644 run.sh"});
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("fm.chmod.right.payload",
                        fixture.fake->last_input() == "bin/", true);
    }
    return ok;
}

bool TestHistoryPathCacheInvalidation() {
    bool ok = true;
    // REV-05: clearing cd prediction state (here a popup-visible untrackable
    // line-editing key cancels the popup; RC-06-1 cursor keys no longer do)
    // must explicitly drop the history path cache for that pane.
    {
        Fixture fixture;
        ok &= CheckBool("cache.clear_cd.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "cd docs\n"));
        PumpMessages(hwnd, 50);
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        ok &= CheckBool(
            "cache.clear_cd.valid.before",
            fixture.window->history_path_cache_valid_for_testing(), true);
        SendKey(hwnd, VK_INSERT);
        PumpMessages(hwnd, 0);
        ok &= CheckBool(
            "cache.clear_cd.invalid",
            fixture.window->history_path_cache_valid_for_testing(), false);
    }
    // Clearing remote history on reconnect must invalidate the same cache.
    {
        Fixture fixture;
        ok &= CheckBool("cache.reconnect.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "cd docs\n"));
        PumpMessages(hwnd, 50);
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 0);
        ok &= CheckBool(
            "cache.reconnect.valid.before",
            fixture.window->history_path_cache_valid_for_testing(), true);
        fixture.fake->SetConnectionState(SessionState::kReconnecting);
        PumpMessages(hwnd, 50);
        ok &= CheckBool(
            "cache.reconnect.invalid",
            fixture.window->history_path_cache_valid_for_testing(), false);
    }
    // CR25-02: after shared history changes, cd path candidates must place
    // directories seen in shared history into the history group ahead of
    // plain listed entries (not alphabetical "aaa" before "tools"), and the
    // merged source must not be limited to RecentEntries' 64 items.
    {
        Fixture fixture;
        ok &= CheckBool("cache.shared.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        sutty::app::SharedHistoryStore store;
        sutty::SessionTab* pane = const_cast<sutty::SessionTab*>(
            fixture.window->session_pane_for_testing(101));
        if (pane == nullptr ||
            !pane->command_history.SetSharedHistory(&store, L"u", L"h", 22)) {
            return false;
        }
        // Oldest shared entry old_shared is 72nd newest (outside the
        // 64-item RecentEntries window); tools is newest shared entry.
        store.Record(L"u", L"h", 22, L"cd /opt/old_shared");
        for (int i = 0; i < 70; ++i) {
            store.Record(L"u", L"h", 22,
                         L"cd /opt/shared_dir_" + std::to_wstring(i));
        }
        store.Record(L"u", L"h", 22, L"cd /opt/tools");
        SendText(hwnd, L"cd ");
        PumpMessages(hwnd, 50);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(),
            "aaa/\nold_shared/\ntools/\n"));
        PumpMessages(hwnd, 50);
        ok &= CheckBool(
            "cache.shared.valid",
            fixture.window->history_path_cache_valid_for_testing(), true);
        const std::vector<std::wstring> matches =
            fixture.window->history_popup_matches_for_testing();
        if (CheckBool("cache.shared.items_ge3", matches.size() >= 3, true)) {
            const std::vector<std::wstring> top3(matches.begin(),
                                                 matches.begin() + 3);
            ok &= CheckStrings("cache.shared.boosted_order", top3,
                               {L"cd old_shared", L"cd tools", L"cd aaa"});
        }
        pane->command_history.ClearSharedHistory();
    }
    return ok;
}

bool TestHistoryPopupMouseClickAndGuards() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("mouse.click.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PushFrame(MakeFrame(fixture.window->grid_columns(),
                                      fixture.window->grid_rows(), 2, false,
                                      3));
    PumpMessages(hwnd, 50);
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git status\ngit log\ngit diff\n"));
    PumpMessages(hwnd, 50);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.click.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    const std::vector<std::wstring> matches =
        fixture.window->history_popup_matches_for_testing();
    ok &= CheckSize("mouse.click.count", matches.size(), 3);
    const RECT row0 =
        fixture.window->history_popup_row_rect_for_testing(0);
    const RECT row1 =
        fixture.window->history_popup_row_rect_for_testing(1);
    const RECT row2 =
        fixture.window->history_popup_row_rect_for_testing(2);
    ok &= CheckBool("mouse.row0.nonempty",
                    row0.right > row0.left && row0.bottom > row0.top, true);
    ok &= CheckBool("mouse.rows.stack",
                    row0.bottom == row1.top && row1.bottom == row2.top, true);

    const std::size_t inputs_before_hover = fixture.fake->input_count();
    const POINT p2 = CenterOfRect(row2);
    SendMouseMove(hwnd, p2.x, p2.y);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.hover.selected2",
                    fixture.window->history_popup_selected_for_testing() == 2,
                    true);
    ok &= CheckSize("mouse.hover.no_input", fixture.fake->input_count(),
                    inputs_before_hover);
    ok &= CheckSize("mouse.hover.no_remote_mouse", fixture.fake->mouse_count(),
                    0);

    const RECT popup = fixture.window->history_popup_rect_for_testing();
    SendMouseMove(hwnd, popup.left + 4, popup.top + 4);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.hover.chrome.keeps",
                    fixture.window->history_popup_selected_for_testing() == 2,
                    true);

    const POINT p1 = CenterOfRect(row1);
    const std::string expected = AsciiUtf8(matches.at(1));
    SendLeftClick(hwnd, p1.x, p1.y);
    PumpMessages(hwnd, 0);
    ok &= CheckSize("mouse.click.one_input", fixture.fake->input_count(),
                    inputs_before_hover + 1);
    ok &= CheckBool("mouse.click.payload",
                    fixture.fake->last_input() ==
                        std::string(3, '\x7f') + expected,
                    true);
    ok &= CheckBool("mouse.click.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    ok &= CheckSize("mouse.click.no_remote_mouse",
                    fixture.fake->mouse_count(), 0);

    const std::size_t inputs_after_click = fixture.fake->input_count();
    SendMessageW(hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON, MAKELPARAM(p1.x, p1.y));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(p1.x, p1.y));
    PumpMessages(hwnd, 0);
    ok &= CheckSize("mouse.doubleclick.swallowed_input",
                    fixture.fake->input_count(), inputs_after_click);
    ok &= CheckSize("mouse.doubleclick.swallowed_mouse",
                    fixture.fake->mouse_count(), 0);
    ok &= CheckBool("mouse.doubleclick.popup_hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    SendChar(hwnd, L'\x03');
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.reopen.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    const RECT reopened_popup =
        fixture.window->history_popup_rect_for_testing();
    const RECT reopened_row0 =
        fixture.window->history_popup_row_rect_for_testing(0);
    const std::vector<std::wstring> reopened_matches =
        fixture.window->history_popup_matches_for_testing();
    const POINT reopened_center = CenterOfRect(reopened_row0);
    const std::size_t inputs_before_other = fixture.fake->input_count();

    const LPARAM row_lparam = MAKELPARAM(reopened_center.x, reopened_center.y);
    SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, row_lparam);
    SendMessageW(hwnd, WM_RBUTTONUP, 0, row_lparam);
    SendMessageW(hwnd, WM_MBUTTONDOWN, MK_MBUTTON, row_lparam);
    SendMessageW(hwnd, WM_MBUTTONUP, 0, row_lparam);
    SendLeftClick(hwnd, reopened_popup.left + 4, reopened_popup.top + 4);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.other.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    ok &= CheckSize("mouse.other.no_input", fixture.fake->input_count(),
                    inputs_before_other);
    ok &= CheckSize("mouse.other.no_remote_mouse",
                    fixture.fake->mouse_count(), 0);

    SendLeftClick(hwnd, reopened_center.x, reopened_center.y);
    PumpMessages(hwnd, 0);
    ok &= CheckSize("mouse.row0.click_input", fixture.fake->input_count(),
                    inputs_before_other + 1);
    ok &= CheckBool("mouse.row0.click_payload",
                    fixture.fake->last_input() ==
                        std::string(3, '\x7f') +
                            AsciiUtf8(reopened_matches.at(0)),
                    true);
    return ok;
}

bool TestHistoryPopupMousePathClick() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("mouse.path.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->SetCurrentDirectory("/home/jm");
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "cd docs\n"));
    PumpMessages(hwnd, 50);
    SendText(hwnd, L"cd ");
    PumpMessages(hwnd, 0);
    fixture.fake->PublishCdDirectory(MakeCdResult(
        fixture.fake->last_cd_request_id(), "Projects/\ndocs/\n"));
    PumpMessages(hwnd, 50);
    const std::vector<std::wstring> matches =
        fixture.window->history_popup_matches_for_testing();
    ok &= CheckStrings("mouse.path.matches", matches,
                       {L"cd docs", L"cd Projects"});
    const RECT row0 =
        fixture.window->history_popup_row_rect_for_testing(0);
    ok &= CheckBool("mouse.path.row0",
                    row0.right > row0.left && row0.bottom > row0.top, true);
    const POINT center = CenterOfRect(row0);
    const std::size_t inputs_before = fixture.fake->input_count();
    SendLeftClick(hwnd, center.x, center.y);
    PumpMessages(hwnd, 0);
    ok &= CheckSize("mouse.path.one_input", fixture.fake->input_count(),
                    inputs_before + 1);
    ok &= CheckBool("mouse.path.payload",
                    fixture.fake->last_input() == "docs/",
                    true);
    ok &= CheckBool("mouse.path.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    const sutty::SessionTab* pane =
        fixture.window->session_object_for_testing();
    ok &= CheckBool("mouse.path.line",
                    pane != nullptr &&
                        pane->command_history.current_line() == L"cd docs/",
                    true);
    return ok;
}

bool TestHistoryPopupMouseWheel() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("mouse.wheel.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PushFrame(MakeFrame(fixture.window->grid_columns(),
                                      fixture.window->grid_rows(), 2, false,
                                      3));
    PumpMessages(hwnd, 50);
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git c0\ngit c1\ngit c2\ngit c3\ngit c4\ngit c5\ngit c6\ngit c7\n"));
    PumpMessages(hwnd, 50);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.wheel.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    ok &= CheckSize("mouse.wheel.count",
                    fixture.window->history_popup_matches_for_testing().size(),
                    8);
    std::size_t visible_rows = 0;
    for (std::size_t index = 0; index < 8; ++index) {
        const RECT row =
            fixture.window->history_popup_row_rect_for_testing(index);
        if (row.right > row.left && row.bottom > row.top) {
            ++visible_rows;
        }
    }
    ok &= CheckBool("mouse.wheel.visible_rows.scrollable",
                    visible_rows > 0 && visible_rows < 8, true);
    const RECT row0 =
        fixture.window->history_popup_row_rect_for_testing(0);
    const POINT center = CenterOfRect(row0);
    const std::size_t inputs_before = fixture.fake->input_count();

    SendWheel(hwnd, center.x, center.y, WHEEL_DELTA);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.wheel.up.clamp",
                    fixture.window->history_popup_selected_for_testing() == 0,
                    true);
    SendWheel(hwnd, center.x, center.y, -WHEEL_DELTA);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.wheel.down.one",
                    fixture.window->history_popup_selected_for_testing() == 1,
                    true);
    SendWheel(hwnd, center.x, center.y, -WHEEL_DELTA / 2);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.wheel.partial.waits",
                    fixture.window->history_popup_selected_for_testing() == 1,
                    true);
    SendWheel(hwnd, center.x, center.y, -WHEEL_DELTA / 2);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.wheel.partial.completes",
                    fixture.window->history_popup_selected_for_testing() == 2,
                    true);
    for (int i = 0;
         i < 10 &&
         fixture.window->history_popup_selected_for_testing() < 7;
         ++i) {
        SendWheel(hwnd, center.x, center.y, -WHEEL_DELTA);
        PumpMessages(hwnd, 0);
    }
    ok &= CheckBool("mouse.wheel.bottom",
                    fixture.window->history_popup_selected_for_testing() == 7,
                    true);
    const RECT bottom_row =
        fixture.window->history_popup_row_rect_for_testing(7);
    const RECT scrolled_out_row =
        fixture.window->history_popup_row_rect_for_testing(0);
    ok &= CheckBool("mouse.wheel.bottom.visible",
                    bottom_row.right > bottom_row.left &&
                        bottom_row.bottom > bottom_row.top,
                    true);
    ok &= CheckBool("mouse.wheel.top.scrolled_out",
                    scrolled_out_row.right <= scrolled_out_row.left ||
                        scrolled_out_row.bottom <= scrolled_out_row.top,
                    true);
    SendWheel(hwnd, center.x, center.y, -WHEEL_DELTA);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.wheel.bottom.clamp",
                    fixture.window->history_popup_selected_for_testing() == 7,
                    true);
    ok &= CheckBool("mouse.wheel.still_visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    ok &= CheckSize("mouse.wheel.no_input", fixture.fake->input_count(),
                    inputs_before);
    ok &= CheckSize("mouse.wheel.no_remote_mouse",
                    fixture.fake->mouse_count(), 0);

    // A partial notch must not leak across dismissal/query changes.
    SendWheel(hwnd, center.x, center.y, -WHEEL_DELTA / 2);
    PumpMessages(hwnd, 0);
    SendKey(hwnd, VK_ESCAPE);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.wheel.esc.hidden",
                    fixture.window->history_popup_visible_for_testing(),
                    false);
    SendText(hwnd, L" ");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.wheel.reopen",
                    fixture.window->history_popup_visible_for_testing(), true);
    ok &= CheckBool("mouse.wheel.reopen.selected0",
                    fixture.window->history_popup_selected_for_testing() == 0,
                    true);
    const std::size_t inputs_after_reopen = fixture.fake->input_count();
    SendWheel(hwnd, center.x, center.y, -WHEEL_DELTA / 2);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.wheel.remainder_reset",
                    fixture.window->history_popup_selected_for_testing() == 0,
                    true);
    SendWheel(hwnd, center.x, center.y, -WHEEL_DELTA / 2);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.wheel.remainder_fresh",
                    fixture.window->history_popup_selected_for_testing() == 1,
                    true);
    ok &= CheckSize("mouse.wheel.reopen.no_input",
                    fixture.fake->input_count(), inputs_after_reopen);
    ok &= CheckSize("mouse.wheel.reopen.no_remote_mouse",
                    fixture.fake->mouse_count(), 0);
    return ok;
}

bool TestHistoryPopupMouseAt120Dpi() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("mouse.dpi120.init", InitFixture(&fixture, false, 120),
                    true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git status\ngit log\n"));
    PumpMessages(hwnd, 50);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.dpi120.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    const RECT row0 =
        fixture.window->history_popup_row_rect_for_testing(0);
    const RECT row1 =
        fixture.window->history_popup_row_rect_for_testing(1);
    ok &= CheckBool("mouse.dpi120.rows",
                    row0.right > row0.left && row0.bottom > row0.top &&
                        row1.top == row0.bottom && row1.right > row1.left,
                    true);
    const std::vector<std::wstring> matches =
        fixture.window->history_popup_matches_for_testing();
    const POINT center = CenterOfRect(row1);
    const std::size_t inputs_before = fixture.fake->input_count();
    SendLeftClick(hwnd, center.x, center.y);
    PumpMessages(hwnd, 0);
    ok &= CheckSize("mouse.dpi120.one_input", fixture.fake->input_count(),
                    inputs_before + 1);
    ok &= CheckBool("mouse.dpi120.payload",
                    fixture.fake->last_input() ==
                        std::string(3, '\x7f') + AsciiUtf8(matches.at(1)),
                    true);
    return ok;
}

bool TestHistoryPopupMouseOutsideClick() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("mouse.outside.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.fake->PushFrame(MakeFrame(fixture.window->grid_columns(),
                                      fixture.window->grid_rows(), 2, false,
                                      3));
    PumpMessages(hwnd, 50);
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
        "git status\ngit log\n"));
    PumpMessages(hwnd, 50);
    SendText(hwnd, L"git");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.outside.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    const RECT popup = fixture.window->history_popup_rect_for_testing();
    const std::uint32_t tab_id = fixture.window->active_tab_id_for_testing();
    const std::uint32_t pane_id =
        fixture.window->active_focused_pane_id_for_testing();
    const RECT pane = fixture.window->pane_rect_for_testing(tab_id, pane_id);
    POINT outside{};
    ok &= CheckBool("mouse.outside.point",
                    FindOutsidePopupPoint(pane, popup, &outside), true);
    const std::size_t inputs_before = fixture.fake->input_count();
    const std::size_t mouse_before = fixture.fake->mouse_count();
    SendLeftClick(hwnd, outside.x, outside.y);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.outside.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);
    ok &= CheckSize("mouse.outside.no_input", fixture.fake->input_count(),
                    inputs_before);
    ok &= CheckBool("mouse.outside.passthrough_mouse",
                    fixture.fake->mouse_count() > mouse_before, true);

    SendText(hwnd, L" ");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.outside.reopen",
                    fixture.window->history_popup_visible_for_testing(), true);
    const RECT reopened_popup =
        fixture.window->history_popup_rect_for_testing();
    POINT outside_wheel{};
    ok &= CheckBool("mouse.outside.wheel_point",
                    FindOutsidePopupPoint(pane, reopened_popup,
                                          &outside_wheel),
                    true);
    const std::size_t mouse_before_wheel = fixture.fake->mouse_count();
    SendWheel(hwnd, outside_wheel.x, outside_wheel.y, -WHEEL_DELTA);
    PumpMessages(hwnd, 0);
    ok &= CheckBool("mouse.outside.wheel_passthrough",
                    fixture.fake->mouse_count() > mouse_before_wheel, true);
    ok &= CheckBool("mouse.outside.wheel.popup_stays",
                    fixture.window->history_popup_visible_for_testing(), true);
    return ok;
}

}  // namespace

bool TestRc062PopupSemantics() {
    bool ok = true;

    // Tab is forwarded to the remote shell's native completion and the local
    // line becomes unknown; it never fills a candidate.
    {
        Fixture fixture;
        ok &= CheckBool("rc062.tab.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "git status\n"));
        PumpMessages(hwnd, 50);
        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.tab.popup",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        const sutty::SessionTab* pane =
            fixture.window->session_object_for_testing();
        const std::size_t inputs_before = fixture.fake->input_count();
        const std::size_t keys_before = fixture.fake->key_count();
        SendKeyTranslated(hwnd, VK_TAB);
        ok &= CheckSize("rc062.tab.one_tab_input",
                        fixture.fake->input_count(), inputs_before + 1);
        ok &= CheckBool("rc062.tab.payload",
                        fixture.fake->last_input() == "\t", true);
        ok &= CheckSize("rc062.tab.no_key", fixture.fake->key_count(),
                        keys_before);
        ok &= CheckBool("rc062.tab.popup_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        ok &= CheckBool("rc062.tab.line_unknown",
                        pane != nullptr && pane->command_history.line_unknown(),
                        true);
        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.tab.typing_stays_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        const std::size_t inputs_before_manual = fixture.fake->input_count();
        SendMessageW(
            hwnd, WM_COMMAND,
            MAKEWPARAM(
                static_cast<WORD>(sutty::CommandId::kEditShowSuggestions),
                0),
            0);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.tab.manual_unknown_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        ok &= CheckSize("rc062.tab.manual_unknown_no_input",
                        fixture.fake->input_count(), inputs_before_manual);
        ok &= CheckBool(
            "rc062.tab.manual_unknown_status",
            fixture.window->status_text_for_testing().find(
                L"命令建议不可用：当前命令行未知") != std::wstring::npos,
            true);
        SendChar(hwnd, L'\x03');
        PumpMessages(hwnd, 0);
        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.tab.reopen_after_reset",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
    }

    // Mid-token path replacement: Backspaces for text left of the caret,
    // Delete sequences for text right of it, then the formatted replacement.
    // Queue failure leaves the model and popup untouched; success preserves
    // trailing arguments and closes the popup.
    {
        Fixture fixture;
        ok &= CheckBool("rc062.mid.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cp docs extra");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "docs/\n"));
        PumpMessages(hwnd, 50);
        ok &= CheckBool("rc062.mid.initially_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);

        const sutty::SessionTab* pane =
            fixture.window->session_object_for_testing();
        for (int i = 0; i < 8; ++i) {
            SendKeyTranslated(hwnd, VK_LEFT);
        }
        ok &= CheckSize("rc062.mid.cursor",
                        pane->command_history.cursor_codepoint_index(), 5);
        ok &= CheckBool("rc062.mid.popup",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        std::vector<std::wstring> matches =
            fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("rc062.mid.matches", matches, {L"cp docs"});
        ok &= CheckBool(
            "rc062.mid.header",
            fixture.window->history_popup_header_for_testing() ==
                L"命令建议 (1 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭",
            true);

        // Queue full: no input, no model change, popup stays open.
        const std::size_t inputs_before_fail = fixture.fake->input_count();
        fixture.fake->FailNextInputQueueFull();
        fixture.window->FailNextInputRetryTimerForTesting();
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckSize("rc062.mid.queue.no_input",
                        fixture.fake->input_count(), inputs_before_fail);
        ok &= CheckBool(
            "rc062.mid.queue.line_kept",
            pane->command_history.current_line() == L"cp docs extra", true);
        ok &= CheckSize("rc062.mid.queue.cursor_kept",
                        pane->command_history.cursor_codepoint_index(), 5);
        ok &= CheckBool("rc062.mid.queue.popup_kept",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        matches = fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("rc062.mid.queue.matches", matches, {L"cp docs"});

        }

    // Successful mid-token acceptance: 2 Backspaces + 2 Delete keys + "docs/".
    {
        Fixture fixture;
        ok &= CheckBool("rc062.mid_ok.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cp docs extra");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), "docs/\n"));
        PumpMessages(hwnd, 50);
        const sutty::SessionTab* pane =
            fixture.window->session_object_for_testing();
        for (int i = 0; i < 8; ++i) {
            SendKeyTranslated(hwnd, VK_LEFT);
        }
        ok &= CheckBool("rc062.mid_ok.popup",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        const std::size_t keys_before_accept = fixture.fake->key_count();
        const std::size_t inputs_before_accept = fixture.fake->input_count();
        SendKeyTranslated(hwnd, VK_RIGHT);
        PumpMessages(hwnd, 0);
        ok &= CheckSize("rc062.mid.right.no_key",
                        fixture.fake->key_count(), keys_before_accept);
        ok &= CheckSize("rc062.mid.right.one_input",
                        fixture.fake->input_count(), inputs_before_accept + 1);
        std::string expected;
        expected.append(2, '\x7f');
        expected.append("\x1b[3~", 4);
        expected.append("\x1b[3~", 4);
        expected += "docs/";
        ok &= CheckBool("rc062.mid.right.payload",
                        fixture.fake->last_input() == expected, true);
        ok &= CheckBool("rc062.mid.right.line",
                        pane->command_history.current_line() ==
                            L"cp docs/ extra",
                        true);
        ok &= CheckSize("rc062.mid.right.cursor",
                        pane->command_history.cursor_codepoint_index(), 8);
        ok &= CheckBool("rc062.mid.right.popup_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        SendChar(hwnd, L'\r');
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.mid.enter.payload",
                        fixture.fake->last_input() == "\r", true);
        ok &= CheckBool(
            "rc062.mid.enter.recorded",
            pane->command_history.Query(L"cp docs/ extra").size() == 1, true);
    }

    // Enter always submits the typed line instead of accepting a candidate.
    {
        Fixture fixture;
        ok &= CheckBool("rc062.enter.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "git status\n"));
        PumpMessages(hwnd, 50);
        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.enter.popup",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        const sutty::SessionTab* pane =
            fixture.window->session_object_for_testing();
        const std::size_t inputs_before = fixture.fake->input_count();
        SendKeyTranslated(hwnd, VK_RETURN);
        ok &= CheckSize("rc062.enter.one_input",
                        fixture.fake->input_count(), inputs_before + 1);
        ok &= CheckBool("rc062.enter.raw_cr",
                        fixture.fake->last_input() == "\r", true);
        ok &= CheckBool("rc062.enter.popup_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        ok &= CheckBool("rc062.enter.line_cleared",
                        pane->command_history.current_line().empty(), true);
        ok &= CheckBool("rc062.enter.recorded_typed",
                        pane->command_history.Query(L"git").size() == 2, true);
    }

    // F1-F24 hide the popup, bypass the application accelerator, and are
    // forwarded as terminal keys.
    {
        Fixture fixture;
        ok &= CheckBool("rc062.fkey.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "git status\n"));
        PumpMessages(hwnd, 50);
        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.fkey.popup",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        MSG message{};
        message.hwnd = hwnd;
        message.message = WM_KEYDOWN;
        message.wParam = VK_F1;
        message.lParam = 1;
        ok &= CheckBool("rc062.fkey.accelerator_bypassed",
                        !fixture.window->TranslateAcceleratorForTesting(
                            &message),
                        true);
        const std::size_t keys_before = fixture.fake->key_count();
        const std::size_t inputs_before = fixture.fake->input_count();
        SendKey(hwnd, VK_F1);
        PumpMessages(hwnd, 0);
        ok &= CheckSize("rc062.fkey.forwarded", fixture.fake->key_count(),
                        keys_before + 1);
        ok &= CheckSize("rc062.fkey.no_input", fixture.fake->input_count(),
                        inputs_before);
        ok &= CheckBool("rc062.fkey.popup_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        const sutty::SessionTab* pane =
            fixture.window->session_object_for_testing();
        ok &= CheckBool("rc062.fkey.line_kept",
                        pane->command_history.current_line() == L"git", true);
    }

    // Runtime auto-show toggle, manual-show session, and empty-line guard.
    {
        Fixture fixture;
        ok &= CheckBool("rc062.menu.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->PublishHistory(MakeHistoryResult(
            fixture.fake->last_history_request(), RemoteHistoryShell::kBash,
            "git status\n"));
        PumpMessages(hwnd, 50);
        ok &= CheckBool("rc062.menu.default_on",
                        fixture.window->history_popup_auto_show_for_testing(),
                        true);
        HMENU edit_menu = GetMenu(hwnd) != nullptr
                              ? GetSubMenu(GetMenu(hwnd), 1)
                              : nullptr;
        ok &= CheckBool("rc062.menu.edit_menu", edit_menu != nullptr, true);
        if (edit_menu != nullptr) {
            const DWORD initial_state = GetMenuState(
                edit_menu,
                static_cast<UINT>(sutty::CommandId::kEditToggleAutoSuggest),
                MF_BYCOMMAND);
            ok &= CheckBool("rc062.menu.initial_checked",
                            (initial_state & MF_CHECKED) != 0, true);
        }

        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.popup_on",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        SendMessageW(
            hwnd, WM_COMMAND,
            MAKEWPARAM(
                static_cast<WORD>(sutty::CommandId::kEditToggleAutoSuggest),
                0),
            0);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.auto_off",
                        fixture.window->history_popup_auto_show_for_testing(),
                        false);
        ok &= CheckBool("rc062.menu.off_hides_now",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        if (edit_menu != nullptr) {
            const DWORD off_state = GetMenuState(
                edit_menu,
                static_cast<UINT>(sutty::CommandId::kEditToggleAutoSuggest),
                MF_BYCOMMAND);
            ok &= CheckBool("rc062.menu.off_unchecked",
                            (off_state & MF_CHECKED) == 0, true);
        }
        SendText(hwnd, L" sta");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.auto_off_stays_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);

        // Manual show works while auto-show is off and survives further
        // edits to the same query.
        SendMessageW(
            hwnd, WM_COMMAND,
            MAKEWPARAM(
                static_cast<WORD>(sutty::CommandId::kEditShowSuggestions),
                0),
            0);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.manual_shown",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        ok &= CheckBool("rc062.menu.manual_keeps_auto_off",
                        fixture.window->history_popup_auto_show_for_testing(),
                        false);
        SendText(hwnd, L"t");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.manual_survives_edit",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        SendKeyTranslated(hwnd, VK_ESCAPE);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.manual_esc_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        SendText(hwnd, L"u");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.manual_esc_clears_session",
                        fixture.window->history_popup_visible_for_testing(),
                        false);

        // Reopening auto restores the normal automatic behavior.
        SendChar(hwnd, L'\x03');
        PumpMessages(hwnd, 0);
        SendMessageW(
            hwnd, WM_COMMAND,
            MAKEWPARAM(
                static_cast<WORD>(sutty::CommandId::kEditToggleAutoSuggest),
                0),
            0);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.auto_on",
                        fixture.window->history_popup_auto_show_for_testing(),
                        true);
        SendText(hwnd, L"git");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.auto_on_reopens",
                        fixture.window->history_popup_visible_for_testing(),
                        true);

        // Losing focus ends the manual session; typing after re-focus does not
        // resurrect it while auto-show remains off.
        SendMessageW(
            hwnd, WM_COMMAND,
            MAKEWPARAM(
                static_cast<WORD>(sutty::CommandId::kEditToggleAutoSuggest),
                0),
            0);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.auto_off_again",
                        fixture.window->history_popup_auto_show_for_testing(),
                        false);
        SendMessageW(
            hwnd, WM_COMMAND,
            MAKEWPARAM(
                static_cast<WORD>(sutty::CommandId::kEditShowSuggestions),
                0),
            0);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.manual_before_blur",
                        fixture.window->history_popup_visible_for_testing(),
                        true);
        SendMessageW(hwnd, WM_KILLFOCUS, 0, 0);
        ok &= CheckBool("rc062.menu.blur_hides_manual",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        SendText(hwnd, L"x");
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.blur_clears_session",
                        fixture.window->history_popup_visible_for_testing(),
                        false);

        // Manual show on an empty line is a guarded no-op with a status hint.
        SendChar(hwnd, L'\x03');
        PumpMessages(hwnd, 0);
        const std::size_t inputs_before_empty = fixture.fake->input_count();
        SendMessageW(
            hwnd, WM_COMMAND,
            MAKEWPARAM(
                static_cast<WORD>(sutty::CommandId::kEditShowSuggestions),
                0),
            0);
        PumpMessages(hwnd, 0);
        ok &= CheckBool("rc062.menu.empty_hidden",
                        fixture.window->history_popup_visible_for_testing(),
                        false);
        ok &= CheckSize("rc062.menu.empty_no_input",
                        fixture.fake->input_count(), inputs_before_empty);
        ok &= CheckBool(
            "rc062.menu.empty_status",
            fixture.window->status_text_for_testing().find(
                L"命令建议不可用：当前命令行为空") != std::wstring::npos,
            true);
    }

    // Hidden entries are only listed when the typed basename starts with '.'.
    {
        Fixture fixture;
        ok &= CheckBool("rc062.hidden.init", InitFixture(&fixture), true);
        if (!ok) {
            return false;
        }
        HWND hwnd = fixture.window->hwnd();
        fixture.fake->SetCurrentDirectory("/home/jm");
        SendText(hwnd, L"cat ");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), ".git/\n.hidden\nvisible.md\n"));
        PumpMessages(hwnd, 50);
        std::vector<std::wstring> matches =
            fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("rc062.hidden.plain", matches,
                           {L"cat visible.md"});
        SendChar(hwnd, L'\x03');
        PumpMessages(hwnd, 0);
        SendText(hwnd, L"cat .");
        PumpMessages(hwnd, 0);
        fixture.fake->PublishCdDirectory(MakeCdResult(
            fixture.fake->last_cd_request_id(), ".git/\n.hidden\nvisible.md\n"));
        PumpMessages(hwnd, 50);
        matches = fixture.window->history_popup_matches_for_testing();
        ok &= CheckStrings("rc062.hidden.dot", matches,
                           {L"cat .git", L"cat .hidden"});
    }
    return ok;
}

bool TestRc063SharedHistory() {
    bool ok = true;
    Fixture fixture;
    ok &= CheckBool("rc063.init", InitFixture(&fixture), true);
    if (!ok) {
        return false;
    }
    HWND hwnd = fixture.window->hwnd();
    fixture.window->set_active_tab_connection_for_testing(L"alice",
                                                          L"Host.Example", 22);
    fixture.fake->PublishHistory(MakeHistoryResult(
        fixture.fake->last_history_request(), RemoteHistoryShell::kBash, ""));
    PumpMessages(hwnd, 50);

    SendText(hwnd, L"echo shared");
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    const sutty::SessionTab* primary =
        fixture.window->session_object_for_testing();
    ok &= CheckBool("rc063.primary.recorded",
                    primary != nullptr &&
                        primary->command_history.Query(L"echo").size() == 1,
                    true);
    ok &= CheckBool("rc063.primary.popup.hidden",
                    fixture.window->history_popup_visible_for_testing(), false);

    const std::uint32_t tab_id = fixture.window->active_tab_id_for_testing();
    sutty::SessionTab* extra = fixture.window->SplitPaneForTesting(
        tab_id, 9501, sutty::SplitDirection::kRight, false);
    ok &= CheckBool("rc063.split.created", extra != nullptr, true);
    if (extra == nullptr) {
        return false;
    }
    ok &= CheckBool(
        "rc063.split.primary_focus",
        fixture.window->active_focused_pane_id_for_testing() == 101, true);
    // Same user/host (case-insensitive)/port target shares history even
    // without a second network connection.
    fixture.window->set_pane_identity_for_testing(9501, L"extra", L"alice",
                                                  L"host.example", 22);
    ok &= CheckStrings("rc063.primary.to.extra", extra->command_history.Query(L"echo"),
                       {L"echo shared"});

    extra->command_history.Record(L"echo from-extra");
    ok &= CheckStrings("rc063.shared.to.primary",
                       primary->command_history.Query(L"echo"),
                       {L"echo shared", L"echo from-extra"});

    // Typing in the focused primary pane merges local -> shared -> remote;
    // the extra pane's record appears in the popup without any remote query.
    SendText(hwnd, L"echo");
    PumpMessages(hwnd, 0);
    ok &= CheckBool("rc063.popup.visible",
                    fixture.window->history_popup_visible_for_testing(), true);
    ok &= CheckStrings("rc063.popup.matches",
                       fixture.window->history_popup_matches_for_testing(),
                       {L"echo shared", L"echo from-extra"});
    ok &= CheckBool(
        "rc063.popup.header",
        fixture.window->history_popup_header_for_testing() ==
            L"历史命令 (2 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭",
        true);

    // Same host with a different port is a different target and must stay
    // isolated; rebinding the extra pane switches it to the new target.
    fixture.window->set_pane_identity_for_testing(9501, L"other", L"alice",
                                                  L"host.example", 2222);
    extra->command_history.Record(L"echo isolated");
    ok &= CheckStrings("rc063.iso.primary", primary->command_history.Query(L"isolated"),
                       {});
    ok &= CheckStrings("rc063.iso.extra", extra->command_history.Query(L"isolated"),
                       {L"echo isolated"});

    // A line marked unknown by Tab forwards input but never records locally or
    // into shared history.
    SendKeyTranslated(hwnd, VK_TAB);
    PumpMessages(hwnd, 0);
    SendText(hwnd, L"ghost shared");
    SendChar(hwnd, L'\r');
    PumpMessages(hwnd, 0);
    ok &= CheckBool("rc063.unknown.local",
                    primary->command_history.Query(L"ghost").empty(), true);
    fixture.window->set_pane_identity_for_testing(9501, L"extra", L"alice",
                                                  L"host.example", 22);
    ok &= CheckBool("rc063.unknown.shared",
                    extra->command_history.Query(L"ghost").empty(), true);
    // The shared target entries from before the unknown submit remain (the
    // extra pane still has its own local "echo isolated" first).
    ok &= CheckStrings("rc063.unknown.keeps_shared",
                       extra->command_history.Query(L"echo"),
                       {L"echo isolated", L"echo from-extra",
                        L"echo shared"});
    return ok;
}

int main() {
    SetProcessDPIAware();
    const bool remote = TestRemoteLoadKeyboardAndGuards();
    const bool alt = TestAltScreenHidesPopup();
    const bool reconnect = TestLateRemoteAndReconnect();
    const bool translated = TestTranslatedKeyGuards();
    const bool hidden_edit = TestHiddenLineEditTracking();
    const bool popup_edit = TestPopupLineEditTracking();
    const bool cursor_edit = TestCursorLineEditTracking();
    const bool click_cursor = TestClickCursorTracking();
    const bool alt_iso = TestAltScreenHistoryIsolation();
    const bool multiline = TestMultilineTabFillRejected();
    const bool multiline_recall = TestMultilineDirectRecallSkipped();
    const bool empty_recall = TestEmptyLineRecall();
    const bool cd_fusion = TestCdPredictionFusionAndTabFill();
    const bool cd_quoting = TestCdPredictionQuotingUtf8AndQueueFull();
    const bool cd_guards = TestCdPredictionLateGuardsAndFallback();
    const bool ro_path = TestReadOnlyPathPrediction();
    const bool fm_path = TestFileManagementPathPrediction();
    const bool cache_invalidation = TestHistoryPathCacheInvalidation();
    const bool mouse_click = TestHistoryPopupMouseClickAndGuards();
    const bool mouse_path = TestHistoryPopupMousePathClick();
    const bool mouse_wheel = TestHistoryPopupMouseWheel();
    const bool mouse_dpi120 = TestHistoryPopupMouseAt120Dpi();
    const bool mouse_outside = TestHistoryPopupMouseOutsideClick();
    const bool rc062 = TestRc062PopupSemantics();
    const bool rc063 = TestRc063SharedHistory();
    const bool passed = remote && alt && reconnect && translated &&
                        hidden_edit && popup_edit && cursor_edit &&
                        click_cursor && alt_iso && multiline &&
                        multiline_recall && empty_recall && cd_fusion &&
                        cd_quoting && cd_guards && ro_path && fm_path &&
                        cache_invalidation && mouse_click && mouse_path &&
                        mouse_wheel && mouse_dpi120 && mouse_outside &&
                        rc062 && rc063;
    std::printf(
        "app_window_history remote=%d alt=%d reconnect=%d translated=%d "
        "hidden_edit=%d popup_edit=%d cursor_edit=%d click_cursor=%d "
        "alt_iso=%d multiline=%d "
        "multiline_recall=%d empty_recall=%d cd_fusion=%d cd_quoting=%d "
        "cd_guards=%d ro_path=%d fm_path=%d cache_invalidation=%d "
        "mouse_click=%d mouse_path=%d mouse_wheel=%d mouse_dpi120=%d "
        "mouse_outside=%d rc062=%d rc063=%d exit=%d\n",
        remote ? 1 : 0, alt ? 1 : 0, reconnect ? 1 : 0, translated ? 1 : 0,
        hidden_edit ? 1 : 0, popup_edit ? 1 : 0, cursor_edit ? 1 : 0,
        click_cursor ? 1 : 0, alt_iso ? 1 : 0,
        multiline ? 1 : 0, multiline_recall ? 1 : 0, empty_recall ? 1 : 0,
        cd_fusion ? 1 : 0, cd_quoting ? 1 : 0, cd_guards ? 1 : 0,
        ro_path ? 1 : 0, fm_path ? 1 : 0, cache_invalidation ? 1 : 0,
        mouse_click ? 1 : 0, mouse_path ? 1 : 0, mouse_wheel ? 1 : 0,
        mouse_dpi120 ? 1 : 0, mouse_outside ? 1 : 0, rc062 ? 1 : 0,
        rc063 ? 1 : 0, passed ? 0 : 1);
    return passed ? 0 : 1;
}