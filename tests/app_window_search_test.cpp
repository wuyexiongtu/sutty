// R-09: deterministic AppWindow search UI contract. A fake worker supplies
// request ids/results directly, so this test does not depend on real SSH or
// focus/timing outside the window message queue.
#include "app_window.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {

using sutty::session::FrameSnapshot;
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
    bool match_case = false;
};

struct RevealCall {
    std::uint64_t line_id = 0;
    unsigned margin_rows = 0;
    std::uint64_t request_id = 0;
};

FrameSnapshotPtr MakeFrame(unsigned columns, unsigned rows,
                           std::uint64_t generation,
                           std::uint64_t first_line_id);

class SearchFakeWorker final : public SessionWorker {
public:
    explicit SearchFakeWorker(SessionObserver* observer) : observer_(observer) {}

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

    bool PostInput(std::string_view, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
            error->code = SessionErrorCode::kStopped;
        }
        return false;
    }

    bool PostKey(const sutty::terminal::KeyEvent& key,
                 SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        keys_.push_back(key);
        return state_ == SessionState::kRunning;
    }

    bool PostMouse(const sutty::terminal::MouseEvent&, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        return false;
    }

    bool PostResize(unsigned columns, unsigned rows, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        FrameSnapshotPtr next;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ != SessionState::kRunning) {
                if (error != nullptr) {
                    error->code = SessionErrorCode::kStopped;
                }
                return false;
            }
            ++generation_;
            next = MakeFrame(columns, rows, generation_, frame_first_line_id_);
            frame_ = next;
        }
        Notify(SessionNotification::kFrameReady);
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

    bool PostSearch(std::wstring_view query, std::uint64_t* request_id,
                    SessionError* error) override {
        return PostSearch(query, 0, request_id, error);
    }

    bool PostSearch(std::wstring_view query, std::size_t match_offset,
                    std::uint64_t* request_id, SessionError* error) override {
        return PostSearch(query, match_offset, false, request_id, error);
    }

    bool PostSearch(std::wstring_view query, std::size_t match_offset,
                    bool match_case, std::uint64_t* request_id,
                    SessionError* error) override {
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
            std::wstring(query.begin(), query.end()), match_offset, id,
            match_case});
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

    void SetConnectionState(SessionState state, std::uint8_t attempt,
                            std::uint8_t max_attempts,
                            std::uint32_t next_delay_ms) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = state;
            reconnect_attempt_ = attempt;
            reconnect_max_attempts_ = max_attempts;
            reconnect_next_delay_ms_ = next_delay_ms;
        }
        Notify(SessionNotification::kStateChanged);
    }

    void SetConnectionStateSilently(SessionState state) {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = state;
    }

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

    bool TakeRevealResult(RevealResult* out) noexcept override {
        if (out == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_reveal_result_) {
            return false;
        }
        *out = reveal_result_;
        has_reveal_result_ = false;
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
        result.reconnect_attempt = reconnect_attempt_;
        result.reconnect_max_attempts = reconnect_max_attempts_;
        result.reconnect_next_delay_ms = reconnect_next_delay_ms_;
        return result;
    }

    void SetFrameOrigin(std::uint64_t first_line_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        frame_first_line_id_ = first_line_id;
    }

    void PublishSearch(std::uint64_t request_id, std::size_t match_offset,
                       std::vector<std::uint64_t> line_ids,
                       std::size_t total_matches, bool truncated) {
        auto result = std::make_shared<SearchResult>();
        result->request_id = request_id;
        result->match_offset = match_offset;
        result->search.total_matches = total_matches;
        result->search.truncated = truncated;
        result->search.matches.reserve(line_ids.size());
        for (std::uint64_t line_id : line_ids) {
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

    void PublishReveal(std::uint64_t request_id, std::uint64_t line_id, bool ok) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            reveal_result_.request_id = request_id;
            reveal_result_.line_id = line_id;
            reveal_result_.ok = ok;
            reveal_result_.error.Clear();
            if (!ok) {
                reveal_result_.error.code = SessionErrorCode::kInvalidArgument;
            }
            has_reveal_result_ = true;
        }
        Notify(SessionNotification::kRevealReady);
    }

    void PushFrame(FrameSnapshotPtr frame) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            frame_ = std::move(frame);
        }
        Notify(SessionNotification::kFrameReady);
    }

    // R-01: publish into the mailbox without a wake-up, simulating a failed
    // PostMessage from the worker thread.
    void PushFrameSilently(FrameSnapshotPtr frame) {
        std::lock_guard<std::mutex> lock(mutex_);
        frame_ = std::move(frame);
    }

    std::size_t search_call_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return search_calls_.size();
    }

    SearchCall search_call(std::size_t index) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return search_calls_.at(index);
    }

    SearchCall last_search_call() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return search_calls_.back();
    }

    std::size_t reveal_call_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return reveal_calls_.size();
    }

    RevealCall last_reveal_call() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return reveal_calls_.back();
    }

    std::size_t key_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return keys_.size();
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
    std::uint64_t next_search_id_ = 1;
    std::uint64_t next_reveal_id_ = 1;
    std::uint64_t generation_ = 1;
    std::uint64_t frame_first_line_id_ = 1;
    std::uint8_t reconnect_attempt_ = 0;
    std::uint8_t reconnect_max_attempts_ = 0;
    std::uint32_t reconnect_next_delay_ms_ = 0;
    std::vector<SearchCall> search_calls_;
    std::vector<RevealCall> reveal_calls_;
    std::vector<sutty::terminal::KeyEvent> keys_;
    SearchResultPtr search_result_;
    RevealResult reveal_result_;
    bool has_reveal_result_ = false;
    FrameSnapshotPtr frame_;
};

FrameSnapshotPtr MakeFrame(unsigned columns, unsigned rows,
                           std::uint64_t generation,
                           std::uint64_t first_line_id) {
    auto frame = std::make_shared<FrameSnapshot>();
    frame->generation = generation;
    frame->screen.rows = rows;
    frame->screen.cols = columns;
    frame->screen.cursor.visible = true;
    frame->screen.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        auto& line = frame->screen.lines[row];
        line.line_id = first_line_id + row;
        line.cells.resize(columns);
        if (columns > 0) {
            line.cells[0].cluster = L"search-contract";
            line.cells[0].width_cells = 1;
        }
    }
    frame->damage.full = true;
    return frame;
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

struct Fixture {
    std::unique_ptr<sutty::AppWindow> window;
    SearchFakeWorker* fake = nullptr;
};

// AUD-24: deterministic clipboard for the search paste accelerator.
class FixedClipboard final : public sutty::Clipboard {
public:
    explicit FixedClipboard(std::wstring text) : text_(std::move(text)) {}

    sutty::ClipboardReadResult ReadText(HWND, std::wstring* text,
                                        std::wstring* error,
                                        std::size_t max_chars) override {
        if (error != nullptr) {
            error->clear();
        }
        ++reads_;
        if (text == nullptr) {
            return sutty::ClipboardReadResult::kUnavailable;
        }
        if (text_.size() > max_chars) {
            return sutty::ClipboardReadResult::kTooLarge;
        }
        *text = text_;
        return sutty::ClipboardReadResult::kOk;
    }

    bool WriteText(HWND, std::wstring_view, std::wstring*) override {
        return false;
    }

    std::size_t reads() const noexcept { return reads_; }

private:
    std::wstring text_;
    std::size_t reads_ = 0;
};

class EditableClipboard final : public sutty::Clipboard {
public:
    sutty::ClipboardReadResult ReadText(HWND, std::wstring* text,
                                        std::wstring* error,
                                        std::size_t max_chars) override {
        if (error != nullptr) {
            error->clear();
        }
        if (text == nullptr) {
            return sutty::ClipboardReadResult::kUnavailable;
        }
        if (text_.size() > max_chars) {
            return sutty::ClipboardReadResult::kTooLarge;
        }
        *text = text_;
        return sutty::ClipboardReadResult::kOk;
    }

    bool WriteText(HWND, std::wstring_view text, std::wstring* error) override {
        if (error != nullptr) {
            error->clear();
        }
        text_.assign(text.begin(), text.end());
        return true;
    }

    const std::wstring& text() const noexcept { return text_; }

private:
    std::wstring text_;
};

bool InitFixture(Fixture* fixture, std::uint64_t first_line_id = 1,
                 std::unique_ptr<sutty::Clipboard> clipboard = nullptr) {
    fixture->window = std::make_unique<sutty::AppWindow>(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false,
        std::move(clipboard));
    if (!fixture->window->Create(SW_HIDE)) {
        return false;
    }
    fixture->window->layout_for_testing();
    auto fake_owner = std::make_unique<SearchFakeWorker>(
        fixture->window->session_observer_for_testing());
    fixture->fake = fake_owner.get();
    if (!fixture->fake->Start(nullptr)) {
        return false;
    }
    fixture->window->AdoptSessionWorkerForTesting(std::move(fake_owner));
    fixture->fake->SetFrameOrigin(first_line_id);
    fixture->fake->PushFrame(MakeFrame(
        fixture->window->grid_columns(), fixture->window->grid_rows(), 1,
        first_line_id));
    PumpMessages(fixture->window->hwnd());
    return fixture->window->has_screen_snapshot_for_testing() &&
           fixture->window->has_received_screen_snapshot_for_testing();
}

void SendSearchShortcut(Fixture* fixture) {
    fixture->window->SetSessionModifiersForTesting(true, true);
    SendMessageW(fixture->window->hwnd(), WM_KEYDOWN, 'F', 0);
    fixture->window->ClearSessionModifiersForTesting();
}

void SendSearchChar(Fixture* fixture, wchar_t ch) {
    SendMessageW(fixture->window->hwnd(), WM_CHAR, static_cast<WPARAM>(ch), 0);
}

void SendSearchKey(Fixture* fixture, WPARAM key, bool shift = false) {
    fixture->window->SetSessionModifiersForTesting(shift, false);
    SendMessageW(fixture->window->hwnd(), WM_KEYDOWN, key, 0);
    fixture->window->ClearSessionModifiersForTesting();
}

std::vector<std::uint64_t> RangeLineIds(std::uint64_t first, std::uint64_t last) {
    std::vector<std::uint64_t> ids;
    for (std::uint64_t id = first; id <= last; ++id) {
        ids.push_back(id);
    }
    return ids;
}

bool TestShortcutDebounceAndEscape() {
    Fixture fixture;
    if (!InitFixture(&fixture)) {
        return false;
    }
    const bool closed_before = !fixture.window->search_visible_for_testing();
    SendSearchShortcut(&fixture);
    const bool opened = fixture.window->search_visible_for_testing() &&
                        fixture.window->search_query_for_testing().empty();
    SendSearchChar(&fixture, L'a');
    SendSearchChar(&fixture, L'b');
    const bool typed_before_timer =
        fixture.window->search_query_for_testing() == L"ab" &&
        fixture.fake->search_call_count() == 0 &&
        !fixture.window->search_pending_for_testing();
    PumpMessages(fixture.window->hwnd(), 220);
    const bool debounced =
        fixture.fake->search_call_count() == 1 &&
        fixture.fake->last_search_call().query == L"ab" &&
        fixture.fake->last_search_call().match_offset == 0 &&
        fixture.window->search_pending_for_testing();

    const SearchCall call = fixture.fake->last_search_call();
    fixture.fake->PublishSearch(call.request_id, 0, {1, 5, 10}, 3, false);
    PumpMessages(fixture.window->hwnd());
    const bool result_applied =
        fixture.window->search_visible_for_testing() &&
        fixture.window->search_match_count_for_testing() == 3 &&
        fixture.window->search_span_count_for_testing() == 3 &&
        fixture.window->search_total_matches_for_testing() == 3 &&
        !fixture.window->search_pending_for_testing();

    SendSearchKey(&fixture, VK_ESCAPE);
    const bool escaped = !fixture.window->search_visible_for_testing() &&
                         fixture.window->search_query_for_testing().empty();
    return closed_before && opened && typed_before_timer && debounced &&
           result_applied && escaped;
}

bool TestFirstMatchAndNavigation() {
    Fixture fixture;
    // The viewport starts at line 5; matches below it at 1, 6 and 10 must
    // resolve to the first one at/after the top (line 6).
    if (!InitFixture(&fixture, 5)) {
        return false;
    }
    SendSearchShortcut(&fixture);
    SendSearchChar(&fixture, L'q');
    PumpMessages(fixture.window->hwnd(), 220);
    if (fixture.fake->search_call_count() != 1) {
        return false;
    }
    const SearchCall initial = fixture.fake->last_search_call();
    fixture.fake->PublishSearch(initial.request_id, 0, {1, 6, 10}, 3, false);
    PumpMessages(fixture.window->hwnd());
    const bool first_at_or_after_top =
        fixture.window->search_current_index_for_testing() == 1 &&
        fixture.fake->last_reveal_call().line_id == 6;

    SendSearchKey(&fixture, VK_RETURN);
    const bool enter_forward =
        fixture.window->search_current_index_for_testing() == 2 &&
        fixture.fake->last_reveal_call().line_id == 10 &&
        fixture.fake->key_count() == 0;

    SendSearchKey(&fixture, VK_RETURN, true);
    const bool shift_back =
        fixture.window->search_current_index_for_testing() == 1 &&
        fixture.fake->last_reveal_call().line_id == 6;
    SendSearchKey(&fixture, VK_RETURN, true);
    const bool shift_back_again =
        fixture.window->search_current_index_for_testing() == 0 &&
        fixture.fake->last_reveal_call().line_id == 1;

    const std::size_t calls_before_wrap = fixture.fake->search_call_count();
    SendSearchKey(&fixture, VK_RETURN, true);
    const bool wrap_requested =
        fixture.fake->search_call_count() == calls_before_wrap + 1 &&
        fixture.fake->last_search_call().query == L"q";
    const SearchCall wrap = fixture.fake->last_search_call();
    fixture.fake->PublishSearch(wrap.request_id, 0, {1, 6, 10}, 3, false);
    PumpMessages(fixture.window->hwnd());
    const bool wrapped_to_newest =
        fixture.window->search_current_index_for_testing() == 2 &&
        fixture.fake->last_reveal_call().line_id == 10;

    // The worker reports an evicted line asynchronously; the strip stays open
    // at the same index and surfaces the unavailable state.
    const RevealCall reveal = fixture.fake->last_reveal_call();
    fixture.fake->PublishReveal(reveal.request_id, reveal.line_id, false);
    PumpMessages(fixture.window->hwnd());
    const bool evicted_kept_state =
        fixture.window->search_visible_for_testing() &&
        fixture.window->search_current_index_for_testing() == 2 &&
        !fixture.window->search_error_for_testing().empty();

    return first_at_or_after_top && enter_forward && shift_back &&
           shift_back_again && wrap_requested && wrapped_to_newest &&
           evicted_kept_state;
}

bool TestStaleResultFiltering() {
    Fixture fixture;
    if (!InitFixture(&fixture)) {
        return false;
    }
    SendSearchShortcut(&fixture);
    SendSearchChar(&fixture, L'a');
    PumpMessages(fixture.window->hwnd(), 220);
    const SearchCall first = fixture.fake->search_call(0);
    fixture.fake->PublishSearch(first.request_id, 0, {1, 2, 3}, 3, false);
    PumpMessages(fixture.window->hwnd());
    const bool first_applied =
        fixture.window->search_match_count_for_testing() == 3;

    SendSearchChar(&fixture, L'b');
    PumpMessages(fixture.window->hwnd(), 220);
    const bool second_requested =
        fixture.fake->search_call_count() == 2 &&
        fixture.fake->last_search_call().query == L"ab" &&
        fixture.window->search_pending_for_testing() &&
        fixture.window->search_match_count_for_testing() == 0;
    const SearchCall second = fixture.fake->last_search_call();

    // An old request id arriving while "ab" is pending must be ignored.
    fixture.fake->PublishSearch(first.request_id, 0, {99}, 1, false);
    PumpMessages(fixture.window->hwnd());
    const bool stale_ignored =
        fixture.window->search_match_count_for_testing() == 0 &&
        fixture.window->search_total_matches_for_testing() == 0 &&
        fixture.window->search_pending_for_testing();

    fixture.fake->PublishSearch(second.request_id, 0, {2}, 1, false);
    PumpMessages(fixture.window->hwnd());
    const bool newest_applied =
        fixture.window->search_match_count_for_testing() == 1 &&
        fixture.window->search_total_matches_for_testing() == 1 &&
        !fixture.window->search_pending_for_testing();
    return first_applied && second_requested && stale_ignored && newest_applied;
}

bool TestTabSwitchClosesSearch() {
    Fixture fixture;
    if (!InitFixture(&fixture)) {
        return false;
    }
    SendSearchShortcut(&fixture);
    SendSearchChar(&fixture, L't');
    PumpMessages(fixture.window->hwnd(), 220);
    const SearchCall call = fixture.fake->last_search_call();
    fixture.fake->PublishSearch(call.request_id, 0, {1}, 1, false);
    PumpMessages(fixture.window->hwnd());
    const bool open_with_result =
        fixture.window->search_visible_for_testing() &&
        fixture.window->search_match_count_for_testing() == 1;
    fixture.window->PrepareSessionTabForTesting(2);
    PumpMessages(fixture.window->hwnd());
    return open_with_result &&
           !fixture.window->search_visible_for_testing();
}

bool TestPagingBeyondCacheLimit() {
    Fixture fixture;
    if (!InitFixture(&fixture)) {
        return false;
    }
    SendSearchShortcut(&fixture);
    SendSearchChar(&fixture, L'z');
    PumpMessages(fixture.window->hwnd(), 220);
    const SearchCall page0 = fixture.fake->last_search_call();
    fixture.fake->PublishSearch(page0.request_id, 0, RangeLineIds(1, 1000),
                                1001, true);
    PumpMessages(fixture.window->hwnd());
    const bool first_page =
        fixture.window->search_match_count_for_testing() == 1000 &&
        fixture.window->search_page_offset_for_testing() == 0 &&
        fixture.window->search_total_matches_for_testing() == 1001;

    // Shift+Enter from global index 0 wraps to global 1000; the UI must ask
    // for the page aligned at 1000 instead of trying to index its 1,000-row
    // cache directly.
    SendSearchKey(&fixture, VK_RETURN, true);
    const bool last_page_requested =
        fixture.window->search_pending_for_testing() &&
        fixture.fake->last_search_call().match_offset == 1000;
    const SearchCall last_page = fixture.fake->last_search_call();
    fixture.fake->PublishSearch(last_page.request_id, 1000, {1001}, 1001, false);
    PumpMessages(fixture.window->hwnd());
    const bool last_page_applied =
        fixture.window->search_page_offset_for_testing() == 1000 &&
        fixture.window->search_match_count_for_testing() == 1 &&
        fixture.window->search_total_matches_for_testing() == 1001 &&
        fixture.fake->last_reveal_call().line_id == 1001;

    SendSearchKey(&fixture, VK_RETURN);
    const bool wrap_page_requested =
        fixture.window->search_pending_for_testing() &&
        fixture.fake->last_search_call().match_offset == 0;
    const SearchCall wrap_page = fixture.fake->last_search_call();
    fixture.fake->PublishSearch(wrap_page.request_id, 0,
                                RangeLineIds(1, 1000), 1001, true);
    PumpMessages(fixture.window->hwnd());
    const bool wrap_applied =
        fixture.window->search_page_offset_for_testing() == 0 &&
        fixture.window->search_match_count_for_testing() == 1000 &&
        fixture.fake->last_reveal_call().line_id == 1;
    return first_page && last_page_requested && last_page_applied &&
           wrap_page_requested && wrap_applied;
}

bool TestFallbackDrainWithoutNotification() {
    Fixture fixture;
    if (!InitFixture(&fixture)) {
        return false;
    }
    const std::uint64_t initial_generation =
        fixture.window->session_frame_generation_for_testing();
    fixture.fake->PushFrameSilently(MakeFrame(
        fixture.window->grid_columns(), fixture.window->grid_rows(),
        initial_generation + 1, 1));
    PumpMessages(fixture.window->hwnd());
    const bool stayed_stale =
        fixture.window->session_frame_generation_for_testing() ==
        initial_generation;
    fixture.window->PollSessionMailboxForTesting();
    const bool frame_drained =
        fixture.window->has_screen_snapshot_for_testing() &&
        fixture.window->session_frame_generation_for_testing() ==
            initial_generation + 1;

    // A silent state change must also be observed by the same fallback path.
    fixture.fake->SetConnectionStateSilently(SessionState::kDisconnected);
    fixture.window->PollSessionMailboxForTesting();
    const bool status_drained = fixture.window->session_read_only_for_testing();
    return stayed_stale && frame_drained && status_drained;
}

bool TestReconnectClosesSearchAndReveal() {
    Fixture fixture;
    if (!InitFixture(&fixture)) {
        return false;
    }
    SendSearchShortcut(&fixture);
    SendSearchChar(&fixture, L'r');
    PumpMessages(fixture.window->hwnd(), 220);
    if (fixture.fake->search_call_count() != 1) {
        return false;
    }
    const SearchCall call = fixture.fake->last_search_call();
    fixture.fake->PublishSearch(call.request_id, 0, {5, 7}, 2, false);
    PumpMessages(fixture.window->hwnd());
    const bool open_with_pending_reveal =
        fixture.window->search_visible_for_testing() &&
        fixture.window->search_match_count_for_testing() == 2 &&
        fixture.window->search_reveal_request_id_for_testing() != 0;

    fixture.fake->SetConnectionState(SessionState::kReconnecting, 1, 5, 1000);
    PumpMessages(fixture.window->hwnd());
    const bool cleared =
        !fixture.window->search_visible_for_testing() &&
        fixture.window->search_match_count_for_testing() == 0 &&
        !fixture.window->search_pending_for_testing() &&
        fixture.window->search_reveal_request_id_for_testing() == 0 &&
        fixture.window->search_page_offset_for_testing() == 0 &&
        fixture.window->session_read_only_for_testing();
    return open_with_pending_reveal && cleared;
}

bool TestSearchApplyAllocationFailureRecovers() {
    Fixture fixture;
    if (!InitFixture(&fixture)) {
        return false;
    }
    SendSearchShortcut(&fixture);
    SendSearchChar(&fixture, L'a');
    PumpMessages(fixture.window->hwnd(), 220);
    if (fixture.fake->search_call_count() != 1) {
        return false;
    }
    const SearchCall failed_call = fixture.fake->last_search_call();
    fixture.window->FailNextSearchResultApplyForTesting();
    fixture.fake->PublishSearch(failed_call.request_id, 0, {1, 2}, 2, false);
    PumpMessages(fixture.window->hwnd());
    const bool failure_contained =
        fixture.window->search_visible_for_testing() &&
        !fixture.window->search_pending_for_testing() &&
        fixture.window->search_match_count_for_testing() == 0 &&
        !fixture.window->search_error_for_testing().empty();

    SendSearchChar(&fixture, L'b');
    PumpMessages(fixture.window->hwnd(), 220);
    const SearchCall retry_call = fixture.fake->last_search_call();
    fixture.fake->PublishSearch(retry_call.request_id, 0, {1}, 1, false);
    PumpMessages(fixture.window->hwnd());
    const bool recovered =
        fixture.window->search_match_count_for_testing() == 1 &&
        fixture.window->search_error_for_testing().empty();
    return failure_contained && recovered;
}

bool TestAstralBackspaceRemovesWholeCharacter() {
    Fixture fixture;
    if (!InitFixture(&fixture)) {
        return false;
    }
    SendSearchShortcut(&fixture);
    const wchar_t high = static_cast<wchar_t>(0xD83D);
    const wchar_t low = static_cast<wchar_t>(0xDE00);
    SendSearchChar(&fixture, high);
    SendSearchChar(&fixture, low);
    std::wstring expected;
    expected.push_back(high);
    expected.push_back(low);
    const bool typed =
        fixture.window->search_query_for_testing() == expected;

    SendSearchKey(&fixture, VK_BACK);
    const bool removed =
        fixture.window->search_query_for_testing().empty();
    return typed && removed;
}

bool TestSearchLimitDoesNotSplitSurrogatePair() {
    Fixture fixture;
    if (!InitFixture(&fixture)) {
        return false;
    }
    SendSearchShortcut(&fixture);
    for (int index = 0; index < 255; ++index) {
        SendSearchChar(&fixture, L'a');
    }
    SendSearchChar(&fixture, static_cast<wchar_t>(0xD83D));
    SendSearchChar(&fixture, static_cast<wchar_t>(0xDE00));

    const std::wstring& after_emoji =
        fixture.window->search_query_for_testing();
    bool no_surrogate = true;
    for (const wchar_t value : after_emoji) {
        if (value >= 0xD800 && value <= 0xDFFF) {
            no_surrogate = false;
            break;
        }
    }
    const bool pair_rejected =
        after_emoji.size() == 255 && no_surrogate;

    SendSearchChar(&fixture, L'b');
    const std::wstring& after_ascii =
        fixture.window->search_query_for_testing();
    const bool room_still_usable =
        after_ascii.size() == 256 && after_ascii.back() == L'b';
    return pair_rejected && room_still_usable;
}

bool SetControlShiftKeyboardState(const BYTE* saved, bool down) {
    if (saved == nullptr) {
        return false;
    }
    BYTE state[256] = {};
    std::memcpy(state, saved, sizeof(state));
    state[VK_CONTROL] = down ? 0x80 : 0;
    state[VK_SHIFT] = down ? 0x80 : 0;
    return SetKeyboardState(state) != FALSE;
}

bool TestAcceleratorGatingWithSearch() {
    auto clipboard = std::make_unique<FixedClipboard>(L"abc\ndef");
    FixedClipboard* clipboard_view = clipboard.get();
    Fixture fixture;
    if (!InitFixture(&fixture, 1, std::move(clipboard))) {
        return false;
    }
    BYTE saved_state[256] = {};
    const bool state_saved = GetKeyboardState(saved_state) != FALSE;
    MSG message{};
    message.hwnd = fixture.window->hwnd();
    message.message = WM_KEYDOWN;
    message.lParam = 1;

    // Baseline: with the search strip closed, an accelerator still translates.
    const bool ctrl_shift_set =
        state_saved && SetControlShiftKeyboardState(saved_state, true);
    fixture.window->SetSessionModifiersForTesting(true, true);
    message.wParam = 'C';
    const bool normal_copy_translated =
        ctrl_shift_set &&
        fixture.window->TranslateAcceleratorForTesting(&message);
    fixture.window->ClearSessionModifiersForTesting();
    if (state_saved) {
        SetKeyboardState(saved_state);
    }

    SendSearchShortcut(&fixture);
    if (!fixture.window->search_visible_for_testing()) {
        return false;
    }

    // Ctrl+Shift+C must not reach the copy command while searching.
    const bool blocked_state_set =
        state_saved && SetControlShiftKeyboardState(saved_state, true);
    fixture.window->SetSessionModifiersForTesting(true, true);
    message.wParam = 'C';
    const bool copy_blocked =
        blocked_state_set &&
        !fixture.window->TranslateAcceleratorForTesting(&message);
    // Ctrl+Shift+V reads the clipboard into the query instead of the PTY.
    message.wParam = 'V';
    const std::size_t reads_before_paste = clipboard_view->reads();
    const bool paste_translated =
        blocked_state_set &&
        fixture.window->TranslateAcceleratorForTesting(&message);
    const bool pasted_to_query =
        paste_translated &&
        clipboard_view->reads() == reads_before_paste + 1 &&
        fixture.window->search_query_for_testing() == L"abc def" &&
        fixture.fake->key_count() == 0;

    // F1 must not open Help while the search strip is focused.
    if (state_saved) {
        SetKeyboardState(saved_state);
    }
    fixture.window->SetSessionModifiersForTesting(false, false);
    message.wParam = VK_F1;
    const bool help_blocked =
        !fixture.window->TranslateAcceleratorForTesting(&message);
    fixture.window->ClearSessionModifiersForTesting();
    return normal_copy_translated && copy_blocked && help_blocked &&
           pasted_to_query;
}

bool TestEditorSearchBar() {
    auto clipboard = std::make_unique<EditableClipboard>();
    EditableClipboard* clipboard_view = clipboard.get();
    Fixture fixture;
    if (!InitFixture(&fixture, 1, std::move(clipboard))) {
        return false;
    }
    sutty::AppWindow& window = *fixture.window;
    HWND hwnd = window.hwnd();

    // Ctrl+F without Shift opens the search bar too.
    window.SetSessionModifiersForTesting(false, true);
    SendMessageW(hwnd, WM_KEYDOWN, 'F', 0);
    window.ClearSessionModifiersForTesting();
    const bool ctrl_f_open = window.search_visible_for_testing();

    SendSearchChar(&fixture, L'a');
    SendSearchChar(&fixture, L'c');
    SendSearchKey(&fixture, VK_LEFT);
    SendSearchChar(&fixture, L'b');
    const bool typed_mid =
        window.search_query_for_testing() == L"abc" &&
        window.search_caret_for_testing() == 2;

    SendSearchKey(&fixture, VK_HOME);
    SendSearchKey(&fixture, VK_DELETE);
    const bool delete_forward =
        window.search_query_for_testing() == L"bc" &&
        window.search_caret_for_testing() == 0;

    SendSearchKey(&fixture, VK_END);
    SendSearchKey(&fixture, VK_LEFT, true);
    const bool shift_selected =
        window.search_query_for_testing() == L"bc" &&
        window.search_selection_anchor_for_testing() == 2 &&
        window.search_caret_for_testing() == 1;
    SendSearchChar(&fixture, L'Z');
    const bool replaced_selection =
        window.search_query_for_testing() == L"bZ" &&
        window.search_caret_for_testing() == 2;

    auto send_ctrl_key = [&](WPARAM key) {
        window.SetSessionModifiersForTesting(false, true);
        SendMessageW(hwnd, WM_KEYDOWN, key, 0);
        window.ClearSessionModifiersForTesting();
    };
    send_ctrl_key('A');
    const bool select_all =
        window.search_selection_anchor_for_testing() == 0 &&
        window.search_caret_for_testing() == 2;
    send_ctrl_key('C');
    const bool copied = clipboard_view->text() == L"bZ";
    clipboard_view->WriteText(hwnd, L"xy", nullptr);
    send_ctrl_key('V');
    const bool pasted_replaces =
        window.search_query_for_testing() == L"xy" &&
        window.search_caret_for_testing() == 2;
    send_ctrl_key('A');
    send_ctrl_key('X');
    const bool cut = window.search_query_for_testing().empty() &&
                     clipboard_view->text() == L"xy";

    // Mouse drag inside the editable field selects text; typing replaces it.
    SendSearchChar(&fixture, L'a');
    SendSearchChar(&fixture, L'b');
    SendSearchChar(&fixture, L'c');
    const RECT input = window.search_input_rect_for_testing();
    const int mid_y = (input.top + input.bottom) / 2;
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(input.left + 2, mid_y));
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(input.right - 2, mid_y));
    SendMessageW(hwnd, WM_LBUTTONUP, 0,
                 MAKELPARAM(input.right - 2, mid_y));
    const bool mouse_selected =
        window.search_selection_anchor_for_testing() == 0 &&
        window.search_caret_for_testing() == 3;
    SendSearchChar(&fixture, L'q');
    const bool mouse_replaced = window.search_query_for_testing() == L"q";

    // Publish one result page, then exercise the previous/next and close
    // buttons with real mouse messages.
    PumpMessages(hwnd, 220);
    const bool scheduled =
        fixture.fake->search_call_count() == 1 &&
        !fixture.fake->last_search_call().match_case;
    const SearchCall initial = fixture.fake->last_search_call();
    fixture.fake->PublishSearch(initial.request_id, 0, {1, 2, 3}, 3, false);
    PumpMessages(hwnd);
    auto click_rect = [&](const RECT& rect) {
        const int x = (rect.left + rect.right) / 2;
        const int y = (rect.top + rect.bottom) / 2;
        const LPARAM point = MAKELPARAM(x, y);
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, point);
        SendMessageW(hwnd, WM_LBUTTONUP, 0, point);
    };
    const bool results_ready =
        window.search_match_count_for_testing() == 3 &&
        window.search_current_index_for_testing() == 0;
    click_rect(window.search_next_rect_for_testing());
    const bool next_clicked =
        window.search_current_index_for_testing() == 1 &&
        fixture.fake->last_reveal_call().line_id == 2;
    click_rect(window.search_previous_rect_for_testing());
    const bool previous_clicked =
        window.search_current_index_for_testing() == 0 &&
        fixture.fake->last_reveal_call().line_id == 1;

    // Match-case toggle issues an immediate request with the option set and
    // flips back on the second click.
    const std::size_t calls_before_case = fixture.fake->search_call_count();
    click_rect(window.search_match_case_rect_for_testing());
    const bool case_on =
        window.search_match_case_for_testing() &&
        fixture.fake->search_call_count() == calls_before_case + 1 &&
        fixture.fake->last_search_call().match_case;
    click_rect(window.search_match_case_rect_for_testing());
    const bool case_off =
        !window.search_match_case_for_testing() &&
        fixture.fake->search_call_count() == calls_before_case + 2 &&
        !fixture.fake->last_search_call().match_case;
    const SearchCall case_call = fixture.fake->last_search_call();
    fixture.fake->PublishSearch(case_call.request_id, 0, {1}, 1, false);
    PumpMessages(hwnd);

    click_rect(window.search_close_rect_for_testing());
    const bool closed_by_button = !window.search_visible_for_testing();

    const bool pass = ctrl_f_open && typed_mid && delete_forward &&
                      shift_selected && replaced_selection && select_all &&
                      copied && pasted_replaces && cut && mouse_selected &&
                      mouse_replaced && scheduled && results_ready &&
                      next_clicked && previous_clicked && case_on &&
                      case_off && closed_by_button;
    std::printf(
        "editor_search_bar ctrl_f=%d mid=%d delete=%d shift_sel=%d "
        "replace_sel=%d select_all=%d copy=%d paste=%d cut=%d mouse_sel=%d "
        "mouse_replace=%d controls=%d case_on=%d case_off=%d close=%d exit=%d\n",
        ctrl_f_open ? 1 : 0, typed_mid ? 1 : 0, delete_forward ? 1 : 0,
        shift_selected ? 1 : 0, replaced_selection ? 1 : 0,
        select_all ? 1 : 0, copied ? 1 : 0, pasted_replaces ? 1 : 0,
        cut ? 1 : 0, mouse_selected ? 1 : 0, mouse_replaced ? 1 : 0,
        (scheduled && results_ready && next_clicked && previous_clicked) ? 1 : 0,
        case_on ? 1 : 0, case_off ? 1 : 0, closed_by_button ? 1 : 0,
        pass ? 0 : 1);
    return pass;
}

}  // namespace

int main() {
    SetProcessDPIAware();
    const bool shortcut = TestShortcutDebounceAndEscape();
    const bool navigation = TestFirstMatchAndNavigation();
    const bool stale = TestStaleResultFiltering();
    const bool tab_switch = TestTabSwitchClosesSearch();
    const bool paging = TestPagingBeyondCacheLimit();
    const bool fallback = TestFallbackDrainWithoutNotification();
    const bool reconnect = TestReconnectClosesSearchAndReveal();
    const bool alloc_failure = TestSearchApplyAllocationFailureRecovers();
    const bool astral_backspace = TestAstralBackspaceRemovesWholeCharacter();
    const bool limit_pair = TestSearchLimitDoesNotSplitSurrogatePair();
    const bool accelerator_gating = TestAcceleratorGatingWithSearch();
    const bool editor_bar = TestEditorSearchBar();
    const bool passed = shortcut && navigation && stale && tab_switch &&
                        paging && fallback && reconnect && alloc_failure &&
                        astral_backspace && limit_pair && accelerator_gating &&
                        editor_bar;
    std::printf(
        "app_window_search shortcut=%d navigation=%d stale=%d tab_switch=%d "
        "paging=%d fallback=%d reconnect=%d alloc_failure=%d "
        "astral_backspace=%d limit_pair=%d accelerator_gating=%d "
        "editor_bar=%d exit=%d\n",
        shortcut ? 1 : 0, navigation ? 1 : 0, stale ? 1 : 0,
        tab_switch ? 1 : 0, paging ? 1 : 0, fallback ? 1 : 0,
        reconnect ? 1 : 0, alloc_failure ? 1 : 0,
        astral_backspace ? 1 : 0, limit_pair ? 1 : 0,
        accelerator_gating ? 1 : 0, editor_bar ? 1 : 0, passed ? 0 : 1);
    return passed ? 0 : 1;
}
