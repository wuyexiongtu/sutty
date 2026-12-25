// P1-08a: IME message ownership and the single GCS_RESULTSTR commit path.
// The fake backend keeps this deterministic and makes the "preview must not
// reach the PTY" and "result commits once" contracts observable without a
// real input method.

#include "app_window.h"
#include "ime_backend.h"
#include "startup.h"

#include <imm.h>
#include <windows.h>

#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using sutty::AppWindow;

// Mirrors the focus-scoped font hotkey ids in app_window.cpp.
constexpr int kFontHotkeyDecreaseForTest = 0x5353;
using sutty::ImeBackend;
using sutty::ImeReadResult;
using sutty::session::FrameSnapshot;
using sutty::session::FrameSnapshotPtr;
using sutty::session::SessionError;
using sutty::session::SessionErrorCode;
using sutty::session::SessionNotification;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;

struct ReadReply {
    ImeReadResult result = ImeReadResult::kOk;
    std::wstring text;
};

class FakeImeBackend final : public ImeBackend {
public:
    ImeReadResult ReadCompositionString(HWND, DWORD attribute,
                                        std::size_t max_chars,
                                        std::wstring* text) override {
        attributes_.push_back(attribute);
        read_max_chars_.push_back(max_chars);
        if (text == nullptr) {
            return ImeReadResult::kUnavailable;
        }
        text->clear();
        if (replies_.empty()) {
            return ImeReadResult::kOk;
        }
        ReadReply reply = std::move(replies_.front());
        replies_.pop_front();
        *text = std::move(reply.text);
        return reply.result;
    }

    ImeReadResult ReadCompositionCursor(HWND owner,
                                        std::size_t max_chars,
                                        std::size_t* cursor) override {
        ++cursor_calls_;
        last_cursor_owner_ = owner;
        last_cursor_max_chars_ = max_chars;
        if (cursor == nullptr) {
            return ImeReadResult::kUnavailable;
        }
        if (cursor_result_ == ImeReadResult::kOk) {
            *cursor = cursor_value_ <= max_chars ? cursor_value_ : max_chars;
        } else {
            *cursor = 0;
        }
        return cursor_result_;
    }

    bool SetCompositionWindow(HWND, POINT point) override {
        composition_points_.push_back(point);
        return composition_window_result_;
    }

    bool SetCandidateWindow(HWND, POINT point) override {
        candidate_points_.push_back(point);
        return candidate_window_result_;
    }

    bool CancelComposition(HWND) noexcept override {
        ++cancel_count_;
        if (cancel_observer_) {
            try {
                cancel_observer_();
            } catch (...) {
            }
        }
        return true;
    }

    void PushReply(ImeReadResult result, std::wstring text = L"") {
        replies_.push_back(ReadReply{result, std::move(text)});
    }

    void SetCursorReply(ImeReadResult result, std::size_t value) noexcept {
        cursor_result_ = result;
        cursor_value_ = value;
    }

    void SetCompositionWindowResultForTesting(bool result) noexcept {
        composition_window_result_ = result;
    }

    void SetCandidateWindowResultForTesting(bool result) noexcept {
        candidate_window_result_ = result;
    }

    void SetCancelObserverForTesting(std::function<void()> observer) {
        cancel_observer_ = std::move(observer);
    }

    void ClearRepliesForTesting() noexcept { replies_.clear(); }

    unsigned cancel_count_for_testing() const noexcept { return cancel_count_; }
    unsigned cursor_calls_for_testing() const noexcept { return cursor_calls_; }
    std::size_t last_cursor_max_chars_for_testing() const noexcept {
        return last_cursor_max_chars_;
    }
    const std::vector<POINT>& composition_points_for_testing() const noexcept {
        return composition_points_;
    }
    const std::vector<POINT>& candidate_points_for_testing() const noexcept {
        return candidate_points_;
    }
    const std::vector<DWORD>& attributes_for_testing() const noexcept {
        return attributes_;
    }
    const std::vector<std::size_t>& read_max_chars_for_testing() const noexcept {
        return read_max_chars_;
    }

private:
    std::deque<ReadReply> replies_;
    std::vector<DWORD> attributes_;
    std::vector<std::size_t> read_max_chars_;
    std::vector<POINT> composition_points_;
    std::vector<POINT> candidate_points_;
    ImeReadResult cursor_result_ = ImeReadResult::kOk;
    std::size_t cursor_value_ = 0;
    std::size_t last_cursor_max_chars_ = 0;
    HWND last_cursor_owner_ = nullptr;
    unsigned cursor_calls_ = 0;
    unsigned cancel_count_ = 0;
    bool composition_window_result_ = true;
    bool candidate_window_result_ = true;
    std::function<void()> cancel_observer_;
};

class FakeSessionWorker final : public SessionWorker {
public:
    bool Start(SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        state_ = SessionState::kRunning;
        return true;
    }

    void RequestStop() noexcept override { state_ = SessionState::kClosed; }

    void SetPresentationActive(bool) noexcept override {}

    bool WaitForStopped(unsigned) override {
        return state_ == SessionState::kClosed ||
               state_ == SessionState::kFailed;
    }

    bool PostInput(std::string_view utf8, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        if (state_ != SessionState::kRunning) {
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
        if (state_ != SessionState::kRunning) {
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

    FrameSnapshotPtr TakeLatestFrame() noexcept override {
        return std::move(pending_frame_);
    }

    void PushFrameForTesting(FrameSnapshotPtr frame) noexcept {
        pending_frame_ = std::move(frame);
    }

    SessionStatus status() const override {
        SessionStatus result;
        result.state = state_;
        return result;
    }

    const std::vector<std::string>& inputs_for_testing() const noexcept {
        return inputs_;
    }

    void FailForTesting() noexcept { state_ = SessionState::kFailed; }

    void ResumeForTesting() noexcept { state_ = SessionState::kRunning; }

    void FailNextInputForTesting() noexcept { fail_next_input_ = true; }

private:
    SessionState state_ = SessionState::kIdle;
    FrameSnapshotPtr pending_frame_;
    std::vector<std::string> inputs_;
    std::vector<sutty::terminal::KeyEvent> key_events_;
    bool fail_next_input_ = false;
};

bool Check(bool condition, const char* label) {
    if (!condition) {
        std::printf("app_window_ime check=%s result=failed\n", label);
    }
    return condition;
}

void SendComposition(HWND hwnd, DWORD flags) {
    SendMessageW(hwnd, WM_IME_COMPOSITION, 0, static_cast<LPARAM>(flags));
}

void StartComposition(HWND hwnd) {
    SendMessageW(hwnd, WM_IME_STARTCOMPOSITION, 0, 0);
}

FrameSnapshotPtr MakeFrame(unsigned columns, unsigned rows,
                           std::uint64_t generation, wchar_t marker,
                           bool alt_screen) {
    auto frame = std::make_shared<FrameSnapshot>();
    frame->generation = generation;
    frame->screen.rows = rows;
    frame->screen.cols = columns;
    frame->screen.alt_screen = alt_screen;
    frame->screen.cursor.visible = true;
    frame->screen.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        frame->screen.lines[row].cells.resize(columns);
        if (row == 0 && columns > 0) {
            frame->screen.lines[row].cells[0].cluster.assign(1, marker);
            frame->screen.lines[row].cells[0].width_cells = 1;
        }
    }
    frame->damage.full = true;
    return frame;
}

bool HasMarker(const AppWindow& window, wchar_t marker) {
    const auto& snapshot = window.text_snapshot_for_testing();
    return !snapshot.rows.empty() && !snapshot.rows[0].cells.empty() &&
           snapshot.rows[0].cells[0].cluster == std::wstring(1, marker);
}

bool Contains(const std::wstring& value, const wchar_t* needle) {
    return value.find(needle) != std::wstring::npos;
}

std::unique_ptr<sutty::Clipboard> ThrowClipboardAllocation() {
    throw std::bad_alloc();
}

void CaptureStartupError(void* context, const wchar_t* message) {
    auto* text = static_cast<std::wstring*>(context);
    if (text != nullptr && message != nullptr) {
        *text = message;
    }
}

}  // namespace

int main() {
    SetProcessDPIAware();

    auto backend = std::make_unique<FakeImeBackend>();
    FakeImeBackend* fake_ime = backend.get();
    AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{96, 96},
        false,
        nullptr,
        std::move(backend));
    if (!window.Create(SW_HIDE)) {
        std::printf("app_window_ime create=failed exit=1\n");
        return 1;
    }
    window.layout_for_testing();

    auto worker_owner = std::make_unique<FakeSessionWorker>();
    FakeSessionWorker* worker = worker_owner.get();
    if (!worker->Start(nullptr)) {
        std::printf("app_window_ime worker_start=failed exit=1\n");
        return 1;
    }
    window.AdoptSessionWorkerForTesting(std::move(worker_owner));
    // P2-01a-2: manual wake-ups must carry the active tab identity; a bare
    // WM_APP+1 message is now treated as belonging to an unknown tab.
    const LPARAM session_tab_id =
        static_cast<LPARAM>(window.active_tab_id_for_testing());

    bool ok = true;

    // Preview: the composition string is local, and platform character/key
    // messages must not leak to the PTY while the IME owns the composition.
    const std::size_t snapshot_rows_before =
        window.text_snapshot_for_testing().rows.size();
    StartComposition(window.hwnd());
    fake_ime->SetCursorReply(ImeReadResult::kOk, 2);
    fake_ime->PushReply(ImeReadResult::kOk, L"zhong");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    ok &= Check(window.ime_active_for_testing(), "preview_active");
    ok &= Check(window.ime_text_for_testing() == L"zhong", "preview_text");
    ok &= Check(worker->inputs_for_testing().empty(), "preview_no_input");
    ok &= Check(fake_ime->cursor_calls_for_testing() == 1,
                "preview_reads_cursor");
    ok &= Check(fake_ime->last_cursor_max_chars_for_testing() == 5,
                "preview_cursor_max");
    const auto& preview_layout = window.ime_layout_for_testing();
    ok &= Check(preview_layout.rows.size() == 1, "preview_layout_row");
    ok &= Check(preview_layout.rows[0].cells.size() == 5,
                "preview_layout_cells");
    ok &= Check(window.ime_caret_for_testing() == 2, "preview_caret_state");
    ok &= Check(preview_layout.caret_column ==
                    window.ime_anchor_column_for_testing() + 2,
                "preview_caret_column");
    ok &= Check(window.text_snapshot_for_testing().rows.size() ==
                    snapshot_rows_before,
                "preview_not_in_snapshot");

    const int expected_composition_x =
        static_cast<int>(window.grid_origin_x()) +
        static_cast<int>(window.ime_anchor_column_for_testing()) *
            static_cast<int>(window.grid_cell_width());
    const int expected_composition_y =
        static_cast<int>(window.grid_origin_y()) +
        static_cast<int>(window.ime_anchor_row_for_testing()) *
            static_cast<int>(window.grid_cell_height());
    const auto& composition_points =
        fake_ime->composition_points_for_testing();
    ok &= Check(composition_points.size() == 2,
                "composition_points_start_and_compstr");
    ok &= Check(composition_points.size() >= 1 &&
                    composition_points[0].x == expected_composition_x &&
                    composition_points[0].y == expected_composition_y,
                "composition_point_anchor");
    ok &= Check(composition_points.size() >= 2 &&
                    composition_points[1].x == expected_composition_x &&
                    composition_points[1].y == expected_composition_y,
                "composition_point_layout");

    const int expected_candidate_x =
        static_cast<int>(window.grid_origin_x()) +
        (static_cast<int>(window.ime_anchor_column_for_testing()) + 2) *
            static_cast<int>(window.grid_cell_width());
    const int expected_candidate_y =
        static_cast<int>(window.grid_origin_y()) +
        (static_cast<int>(window.ime_anchor_row_for_testing()) + 1) *
            static_cast<int>(window.grid_cell_height());
    const auto& candidate_points = fake_ime->candidate_points_for_testing();
    ok &= Check(candidate_points.size() == 1, "candidate_points_one");
    ok &= Check(candidate_points.size() >= 1 &&
                    candidate_points[0].x == expected_candidate_x &&
                    candidate_points[0].y == expected_candidate_y,
                "candidate_point_caret");

    // The candidate anchor follows the composition caret, not just the anchor
    // cell; a second COMPSTR with cursor 4 must move it by two cells.
    fake_ime->SetCursorReply(ImeReadResult::kOk, 4);
    fake_ime->PushReply(ImeReadResult::kOk, L"zhong");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    ok &= Check(candidate_points.size() == 2, "candidate_points_two");
    ok &= Check(candidate_points.size() >= 2 &&
                    candidate_points[1].x ==
                        expected_candidate_x + 2 *
                            static_cast<int>(window.grid_cell_width()) &&
                    candidate_points[1].y == expected_candidate_y,
                "candidate_point_follows_caret");

    SendMessageW(window.hwnd(), WM_CHAR, L'z', 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_LEFT, 0);
    SendMessageW(window.hwnd(), WM_IME_CHAR, L'z', 0);
    ok &= Check(worker->inputs_for_testing().empty(), "preview_suppresses_char_key");
    ok &= Check(window.ime_char_count_for_testing() == 1, "ime_char_accounted");

    // Result: exactly one UTF-8 commit. WM_IME_CHAR and WM_CHAR around the
    // result must not duplicate it.
    fake_ime->PushReply(ImeReadResult::kOk, L"\u4E2D");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(window.ime_result_pending_for_testing(), "result_pending");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "result_clears_layout");
    ok &= Check(worker->inputs_for_testing().size() == 1, "result_one_commit");
    ok &= Check(worker->inputs_for_testing()[0] == "\xE4\xB8\xAD",
                "result_utf8");
    SendMessageW(window.hwnd(), WM_IME_CHAR, L'\u4E2D', 0);
    SendMessageW(window.hwnd(), WM_CHAR, L'\u4E2D', 0);
    ok &= Check(worker->inputs_for_testing().size() == 1,
                "result_no_duplicate");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(worker->inputs_for_testing().size() == 1,
                "result_duplicate_suppressed");

    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);
    ok &= Check(!window.ime_active_for_testing(), "end_clears_active");
    ok &= Check(!window.ime_result_pending_for_testing(), "end_clears_pending");
    ok &= Check(window.ime_text_for_testing().empty(), "end_clears_preview");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "end_clears_layout");

    // AUD-03: committing an IME result while the search strip is open must not
    // let a search-append allocation failure escape CommitImeResult's noexcept
    // boundary. The result stays consumed, the query is unchanged, and the
    // failure is visible instead of terminating the process.
    StartComposition(window.hwnd());
    fake_ime->SetCursorReply(ImeReadResult::kOk, 1);
    fake_ime->PushReply(ImeReadResult::kOk, L"a");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    window.OpenSearchForTesting(L"");
    fake_ime->PushReply(ImeReadResult::kOk, L"search");
    const std::size_t inputs_before_search_oom =
        worker->inputs_for_testing().size();
    const std::size_t query_before_search_oom =
        window.search_query_for_testing().size();
    window.FailNextSearchAppendForTesting();
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(window.search_query_for_testing().size() ==
                    query_before_search_oom,
                "search_append_oom_keeps_query");
    ok &= Check(window.ime_result_pending_for_testing(),
                "search_append_oom_consumes_result");
    ok &= Check(Contains(window.status_text_for_testing(),
                         L"搜索输入失败"),
                "search_append_oom_status");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_search_oom,
                "search_append_oom_no_input");
    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_ESCAPE, 0);
    ok &= Check(!window.search_visible_for_testing(),
                "search_append_oom_closes_search");

    // CAND-03: the search shortcut is an app-level command. Opening the search
    // strip must cancel the active IME composition exactly like the menu
    // "Find" path, so no old preview survives and no late result can fall
    // through to the terminal or the new query.
    StartComposition(window.hwnd());
    fake_ime->SetCursorReply(ImeReadResult::kOk, 2);
    fake_ime->PushReply(ImeReadResult::kOk, L"pre");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const unsigned cancels_before_search_shortcut =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_search_shortcut =
        worker->inputs_for_testing().size();
    window.SetSessionModifiersForTesting(true, true);
    SendMessageW(window.hwnd(), WM_KEYDOWN, 'F', 0);
    window.ClearSessionModifiersForTesting();
    ok &= Check(window.search_visible_for_testing(),
                "search_shortcut_opens");
    ok &= Check(!window.ime_active_for_testing(),
                "search_shortcut_cancels_ime");
    ok &= Check(window.ime_text_for_testing().empty(),
                "search_shortcut_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "search_shortcut_clears_layout");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_search_shortcut + 1,
                "search_shortcut_cancels_once");
    fake_ime->PushReply(ImeReadResult::kOk, L"late");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(window.search_query_for_testing().empty(),
                "search_shortcut_late_result_no_query");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_search_shortcut,
                "search_shortcut_no_input");
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_ESCAPE, 0);
    ok &= Check(!window.search_visible_for_testing(),
                "search_shortcut_closes");

    // Documented order is RESULTSTR before ENDCOMPOSITION. If END arrives
    // first, the generation is cancelled; a late RESULTSTR must not resurrect
    // the composition, read the backend, or produce a second commit.
    fake_ime->SetCursorReply(ImeReadResult::kOk, 0);
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"ni");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);
    const std::uint64_t generation_before_late_result =
        window.ime_generation_for_testing();
    const std::size_t inputs_before_late_result =
        worker->inputs_for_testing().size();
    const std::size_t reads_before_late_result =
        fake_ime->attributes_for_testing().size();
    fake_ime->PushReply(ImeReadResult::kOk, L"late");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(!window.ime_active_for_testing(), "late_result_stays_cancelled");
    ok &= Check(window.ime_text_for_testing().empty(), "late_result_no_preview");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "late_result_no_layout");
    ok &= Check(!window.ime_result_pending_for_testing(),
                "late_result_no_pending");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_late_result,
                "late_result_no_input");
    ok &= Check(fake_ime->attributes_for_testing().size() ==
                    reads_before_late_result,
                "late_result_no_backend_read");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_late_result,
                "late_result_no_generation");
    fake_ime->ClearRepliesForTesting();

    // A backend that cannot provide GCS_CURSORPOS falls back to the end of the
    // preview; the overlay still renders instead of failing the composition.
    StartComposition(window.hwnd());
    fake_ime->SetCursorReply(ImeReadResult::kTooLarge, 99);
    fake_ime->PushReply(ImeReadResult::kOk, L"ni");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    ok &= Check(window.ime_caret_for_testing() == 2, "cursor_too_large_fallback");
    ok &= Check(window.ime_layout_for_testing().rows.size() == 1 &&
                    window.ime_layout_for_testing().rows[0].cells.size() == 2,
                "cursor_too_large_layout");
    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);
    fake_ime->SetCursorReply(ImeReadResult::kOk, 0);

    // An oversized COMPSTR is rejected before it can become preview text or
    // reach the PTY. The composition generation advances exactly once and the
    // backend is told to cancel.
    StartComposition(window.hwnd());
    const std::uint64_t generation_before_compstr_too_large =
        window.ime_generation_for_testing();
    const unsigned cancels_before_compstr_too_large =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_compstr_too_large =
        worker->inputs_for_testing().size();
    fake_ime->PushReply(ImeReadResult::kTooLarge);
    SendComposition(window.hwnd(), GCS_COMPSTR);
    ok &= Check(!window.ime_active_for_testing(),
                "compstr_too_large_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "compstr_too_large_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "compstr_too_large_clears_layout");
    ok &= Check(Contains(window.status_text_for_testing(),
                         L"IME composition too long"),
                "compstr_too_large_status");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_compstr_too_large + 1,
                "compstr_too_large_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_compstr_too_large + 1,
                "compstr_too_large_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_compstr_too_large,
                "compstr_too_large_no_input");

    // Focus loss cancels the composition and does not produce input.
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"ni");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_focus_loss =
        window.ime_generation_for_testing();
    const unsigned cancels_before = fake_ime->cancel_count_for_testing();
    SendMessageW(window.hwnd(), WM_KILLFOCUS, 0, 0);
    ok &= Check(!window.ime_active_for_testing(), "focus_loss_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(), "focus_loss_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "focus_loss_clears_layout");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_focus_loss + 1,
                "focus_loss_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() == cancels_before + 1,
                "focus_loss_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() == 1,
                "focus_loss_no_input");

    // A late COMPSTR after focus loss must not resurrect the cancelled
    // composition or read a new preview.
    const std::size_t reads_before_late = fake_ime->attributes_for_testing().size();
    SendComposition(window.hwnd(), GCS_COMPSTR);
    ok &= Check(!window.ime_active_for_testing(), "late_preview_stays_cancelled");
    ok &= Check(window.ime_text_for_testing().empty(), "late_preview_ignored");
    ok &= Check(fake_ime->attributes_for_testing().size() == reads_before_late,
                "late_preview_no_backend_read");

    // A failed result read is visible and never sends partial text.
    StartComposition(window.hwnd());
    const std::uint64_t generation_before_unavailable =
        window.ime_generation_for_testing();
    const unsigned cancels_before_unavailable =
        fake_ime->cancel_count_for_testing();
    fake_ime->PushReply(ImeReadResult::kUnavailable);
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(!window.ime_active_for_testing(), "unavailable_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "unavailable_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "unavailable_clears_layout");
    ok &= Check(Contains(window.status_text_for_testing(),
                         L"IME composition unavailable"),
                "unavailable_status");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_unavailable + 1,
                "unavailable_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_unavailable + 1,
                "unavailable_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() == 1,
                "unavailable_no_input");

    // Oversized composition is rejected before allocation/commit.
    StartComposition(window.hwnd());
    const std::uint64_t generation_before_result_too_large =
        window.ime_generation_for_testing();
    const unsigned cancels_before_result_too_large =
        fake_ime->cancel_count_for_testing();
    fake_ime->PushReply(ImeReadResult::kTooLarge);
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(!window.ime_active_for_testing(), "too_large_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "too_large_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "too_large_clears_layout");
    ok &= Check(Contains(window.status_text_for_testing(),
                         L"IME composition too long"),
                "too_large_status");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_result_too_large + 1,
                "too_large_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_result_too_large + 1,
                "too_large_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() == 1,
                "too_large_no_input");

    // A queue-full result is accepted when the retry timer is armed: the text
    // stays pending, commits exactly once on the next wake-up, and a duplicate
    // RESULTSTR cannot append it again.
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"queue");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_queue_retry =
        window.ime_generation_for_testing();
    const unsigned cancels_before_queue_retry =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_queue_retry =
        worker->inputs_for_testing().size();
    worker->FailNextInputForTesting();
    fake_ime->PushReply(ImeReadResult::kOk, L"queue");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(window.ime_result_pending_for_testing(),
                "queue_retry_result_pending");
    ok &= Check(window.pending_input_for_testing() == "queue",
                "queue_retry_keeps_bytes");
    ok &= Check(window.input_retry_timer_active_for_testing(),
                "queue_retry_arms_timer");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_queue_retry,
                "queue_retry_no_partial_input");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_queue_retry,
                "queue_retry_keeps_composition");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_queue_retry,
                "queue_retry_keeps_generation");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(window.pending_input_for_testing() == "queue",
                "queue_retry_duplicate_no_append");
    SendMessageW(window.hwnd(), WM_APP + 1,
                 static_cast<WPARAM>(SessionNotification::kStateChanged),
                 session_tab_id);
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_queue_retry + 1,
                "queue_retry_commits_once");
    ok &= Check(worker->inputs_for_testing().back() == "queue",
                "queue_retry_commits_full_text");
    ok &= Check(window.pending_input_for_testing().empty(),
                "queue_retry_clears_pending");
    ok &= Check(!window.input_retry_timer_active_for_testing(),
                "queue_retry_stops_timer");
    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);

    // If the retry timer cannot be armed, the same queue-full rejection must be
    // visible. The result is cancelled, the bytes remain pending, and a later
    // worker wake-up still delivers the full text exactly once.
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"stall");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_queue_failure =
        window.ime_generation_for_testing();
    const unsigned cancels_before_queue_failure =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_queue_failure =
        worker->inputs_for_testing().size();
    worker->FailNextInputForTesting();
    window.FailNextInputRetryTimerForTesting();
    fake_ime->PushReply(ImeReadResult::kOk, L"stall");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(!window.ime_active_for_testing(),
                "queue_failure_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "queue_failure_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "queue_failure_clears_layout");
    ok &= Check(Contains(window.status_text_for_testing(),
                         L"IME commit failed: input queue full"),
                "queue_failure_status");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_queue_failure + 1,
                "queue_failure_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_queue_failure + 1,
                "queue_failure_cancels_backend");
    ok &= Check(window.pending_input_for_testing() == "stall",
                "queue_failure_keeps_bytes");
    ok &= Check(!window.input_retry_timer_active_for_testing(),
                "queue_failure_no_timer");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_queue_failure,
                "queue_failure_no_partial_input");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(window.pending_input_for_testing() == "stall",
                "queue_failure_duplicate_no_append");
    SendMessageW(window.hwnd(), WM_APP + 1,
                 static_cast<WPARAM>(SessionNotification::kStateChanged),
                 session_tab_id);
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_queue_failure + 1,
                "queue_failure_retry_commits_once");
    ok &= Check(worker->inputs_for_testing().back() == "stall",
                "queue_failure_retry_commits_full_text");
    ok &= Check(window.pending_input_for_testing().empty(),
                "queue_failure_retry_clears_pending");
    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);

    // A stopped session cannot accept the result. The visible failure is
    // specific to the session state and no bytes reach the worker.
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"stop");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    worker->FailForTesting();
    const std::uint64_t generation_before_stopped_commit =
        window.ime_generation_for_testing();
    const unsigned cancels_before_stopped_commit =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_stopped_commit =
        worker->inputs_for_testing().size();
    fake_ime->PushReply(ImeReadResult::kOk, L"stop");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(!window.ime_active_for_testing(),
                "stopped_commit_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "stopped_commit_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "stopped_commit_clears_layout");
    ok &= Check(Contains(window.status_text_for_testing(),
                         L"IME commit failed: session stopped"),
                "stopped_commit_status");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_stopped_commit + 1,
                "stopped_commit_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_stopped_commit + 1,
                "stopped_commit_cancels_backend");
    ok &= Check(window.pending_input_for_testing().empty(),
                "stopped_commit_no_pending");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_stopped_commit,
                "stopped_commit_no_input");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_stopped_commit,
                "stopped_commit_duplicate_no_input");
    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);
    worker->ResumeForTesting();

    // Invalid UTF-16 is another terminal commit failure: it must be visible,
    // cancel the overlay, and never enqueue replacement or partial bytes.
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"x");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_invalid_text =
        window.ime_generation_for_testing();
    const unsigned cancels_before_invalid_text =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_invalid_text =
        worker->inputs_for_testing().size();
    fake_ime->PushReply(
        ImeReadResult::kOk,
        std::wstring(1, static_cast<wchar_t>(0xD800)));
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(!window.ime_active_for_testing(),
                "invalid_text_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "invalid_text_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "invalid_text_clears_layout");
    ok &= Check(Contains(window.status_text_for_testing(),
                         L"IME commit failed: invalid text"),
                "invalid_text_status");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_invalid_text + 1,
                "invalid_text_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_invalid_text + 1,
                "invalid_text_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_invalid_text,
                "invalid_text_no_input");
    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);

    // A failed composition-window placement is observable but must not cancel
    // the composition or block its result commit.
    const std::size_t inputs_before_position_failure =
        worker->inputs_for_testing().size();
    fake_ime->SetCompositionWindowResultForTesting(false);
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"x");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    ok &= Check(window.ime_active_for_testing(),
                "composition_position_failure_keeps_active");
    ok &= Check(window.ime_composition_window_failed_for_testing(),
                "composition_position_failure_recorded");
    ok &= Check(Contains(window.status_text_for_testing(),
                         L"IME window position failed"),
                "composition_position_failure_status");
    fake_ime->PushReply(ImeReadResult::kOk, L"x");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_position_failure + 1,
                "composition_position_failure_still_commits");
    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);
    fake_ime->SetCompositionWindowResultForTesting(true);

    // Candidate-window failure follows the same rule: visible status, but the
    // composition stays active and its result still commits exactly once.
    const std::size_t inputs_before_candidate_failure =
        worker->inputs_for_testing().size();
    fake_ime->SetCandidateWindowResultForTesting(false);
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"x");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    ok &= Check(window.ime_active_for_testing(),
                "candidate_position_failure_keeps_active");
    ok &= Check(window.ime_candidate_window_failed_for_testing(),
                "candidate_position_failure_recorded");
    ok &= Check(Contains(window.status_text_for_testing(),
                         L"IME window position failed"),
                "candidate_position_failure_status");
    fake_ime->PushReply(ImeReadResult::kOk, L"x");
    SendComposition(window.hwnd(), GCS_RESULTSTR);
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_candidate_failure + 1,
                "candidate_position_failure_still_commits");
    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);
    fake_ime->SetCandidateWindowResultForTesting(true);

    // Resize invalidates the composition anchor before layout changes.
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"a");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_resize =
        window.ime_generation_for_testing();
    const unsigned cancels_before_resize = fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_resize =
        worker->inputs_for_testing().size();
    SendMessageW(window.hwnd(), WM_SIZE, SIZE_RESTORED, 0);
    ok &= Check(!window.ime_active_for_testing(), "resize_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(), "resize_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "resize_clears_layout");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_resize + 1,
                "resize_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_resize + 1,
                "resize_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() == inputs_before_resize,
                "resize_no_input");

    // Font-size changes rebuild cell metrics; the active composition and its
    // candidate anchor must be cancelled before the reflow.
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"c");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_font =
        window.ime_generation_for_testing();
    const unsigned cancels_before_font =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_font =
        worker->inputs_for_testing().size();
    const float font_before = window.font_size_points_for_testing();
    window.set_font_size_for_testing(font_before + 1.0f);
    ok &= Check(!window.ime_active_for_testing(), "font_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "font_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "font_clears_layout");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_font + 1,
                "font_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_font + 1,
                "font_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() == inputs_before_font,
                "font_no_input");

    // P3-05: Ctrl+wheel changes the font size and must cancel the active
    // composition before the cell metrics reflow.
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"e");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_ctrl_wheel =
        window.ime_generation_for_testing();
    const unsigned cancels_before_ctrl_wheel =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_ctrl_wheel =
        worker->inputs_for_testing().size();
    const float font_before_ctrl_wheel =
        window.font_size_points_for_testing();
    SendMessageW(window.hwnd(), WM_MOUSEWHEEL,
                 MAKEWPARAM(MK_CONTROL, WHEEL_DELTA), MAKELPARAM(10, 10));
    ok &= Check(!window.ime_active_for_testing(),
                "ctrl_wheel_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "ctrl_wheel_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "ctrl_wheel_clears_layout");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_ctrl_wheel + 1,
                "ctrl_wheel_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_ctrl_wheel + 1,
                "ctrl_wheel_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_ctrl_wheel,
                "ctrl_wheel_no_input");
    ok &= Check(window.font_size_points_for_testing() ==
                    font_before_ctrl_wheel +
                        sutty::render::kFontSizeStepPoints,
                "ctrl_wheel_changes_font");
    window.set_font_size_for_testing(font_before);

    // P3-05: Ctrl+Plus routes through the same command path and must cancel an
    // active composition before the cell metrics change.
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"f");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_ctrl_plus =
        window.ime_generation_for_testing();
    const unsigned cancels_before_ctrl_plus =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_ctrl_plus =
        worker->inputs_for_testing().size();
    const float font_before_ctrl_plus =
        window.font_size_points_for_testing();
    window.SetSessionModifiersForTesting(false, true);
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_OEM_PLUS, 0);
    window.ClearSessionModifiersForTesting();
    ok &= Check(!window.ime_active_for_testing(),
                "ctrl_plus_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "ctrl_plus_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "ctrl_plus_clears_layout");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_ctrl_plus + 1,
                "ctrl_plus_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_ctrl_plus + 1,
                "ctrl_plus_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_ctrl_plus,
                "ctrl_plus_no_input");
    ok &= Check(window.font_size_points_for_testing() ==
                    font_before_ctrl_plus +
                        sutty::render::kFontSizeStepPoints,
                "ctrl_plus_changes_font");
    window.set_font_size_for_testing(font_before);

    // The focus-scoped hotkey is the fallback for IMEs that consume the key
    // before WM_KEYDOWN; WM_HOTKEY must reach the same command.
    const float font_before_hotkey = window.font_size_points_for_testing();
    SendMessageW(window.hwnd(), WM_HOTKEY, kFontHotkeyDecreaseForTest, 0);
    ok &= Check(window.font_size_points_for_testing() ==
                    font_before_hotkey -
                        sutty::render::kFontSizeStepPoints,
                "font_hotkey_decrease_changes_font");
    SendMessageW(window.hwnd(), WM_HOTKEY, 0x5FFF, 0);
    ok &= Check(window.font_size_points_for_testing() ==
                    font_before_hotkey -
                        sutty::render::kFontSizeStepPoints,
                "unknown_hotkey_ignored");
    window.set_font_size_for_testing(font_before);

    // Scrolling changes the line under the composition anchor; it must cancel
    // rather than leave a candidate box attached to a stale cell.
    window.set_scroll_state_for_testing(5, 0);
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"d");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_scroll =
        window.ime_generation_for_testing();
    const unsigned cancels_before_scroll =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_scroll =
        worker->inputs_for_testing().size();
    SendMessageW(window.hwnd(), WM_MOUSEWHEEL,
                 MAKEWPARAM(0, WHEEL_DELTA), MAKELPARAM(10, 10));
    ok &= Check(!window.ime_active_for_testing(), "scroll_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "scroll_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "scroll_clears_layout");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_scroll + 1,
                "scroll_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_scroll + 1,
                "scroll_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() == inputs_before_scroll,
                "scroll_no_input");
    window.set_scroll_state_for_testing(0, 0);

    // Session failure reaches the same cancellation path as stop/close.
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"b");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_failure =
        window.ime_generation_for_testing();
    const unsigned cancels_before_failure =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_failure =
        worker->inputs_for_testing().size();
    worker->FailForTesting();
    SendMessageW(
        window.hwnd(),
        WM_APP + 1,
        static_cast<WPARAM>(SessionNotification::kStateChanged),
        session_tab_id);
    ok &= Check(!window.ime_active_for_testing(), "failure_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "failure_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "failure_clears_layout");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_failure + 1,
                "failure_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_failure + 1,
                "failure_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_failure,
                "failure_no_input");

    // Attribute ownership: only the flagged preview/result path is read.
    ok &= Check(fake_ime->attributes_for_testing().size() >= 3,
                "backend_read_observed");
    ok &= Check(fake_ime->attributes_for_testing()[0] == GCS_COMPSTR,
                "preview_uses_compstr");
    ok &= Check(fake_ime->attributes_for_testing()[2] == GCS_RESULTSTR,
                "result_uses_resultstr");
    bool read_limit_ok =
        !fake_ime->read_max_chars_for_testing().empty();
    for (const std::size_t max_chars :
         fake_ime->read_max_chars_for_testing()) {
        read_limit_ok = read_limit_ok && max_chars == 4096;
    }
    ok &= Check(read_limit_ok, "backend_read_limit");

    // P1-08d-1: an input-language change, a mouse click, and a menu command
    // each represent a new user intent. The active preview must be cancelled
    // before those paths can consume the event or dispatch a command.
    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"lang");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_language =
        window.ime_generation_for_testing();
    const unsigned cancels_before_language =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_language =
        worker->inputs_for_testing().size();
    SendMessageW(window.hwnd(), WM_INPUTLANGCHANGE, TRUE, 0);
    ok &= Check(!window.ime_active_for_testing(),
                "input_language_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "input_language_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "input_language_clears_layout");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_language + 1,
                "input_language_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_language + 1,
                "input_language_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_language,
                "input_language_no_input");

    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"click");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_click =
        window.ime_generation_for_testing();
    const unsigned cancels_before_click =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_click =
        worker->inputs_for_testing().size();
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(1, 1));
    ok &= Check(!window.ime_active_for_testing(), "click_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(), "click_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "click_clears_layout");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_click + 1,
                "click_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_click + 1,
                "click_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() == inputs_before_click,
                "click_no_input");

    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"menu");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_command =
        window.ime_generation_for_testing();
    const unsigned cancels_before_command =
        fake_ime->cancel_count_for_testing();
    const std::size_t inputs_before_command =
        worker->inputs_for_testing().size();
    SendMessageW(window.hwnd(), WM_COMMAND,
                 MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditCopy), 0),
                 0);
    ok &= Check(!window.ime_active_for_testing(), "command_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(), "command_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "command_clears_layout");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_command + 1,
                "command_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_command + 1,
                "command_cancels_backend");
    ok &= Check(worker->inputs_for_testing().size() == inputs_before_command,
                "command_no_input");

    // P1-08d-2: a normal frame is not a context switch. The first alt-screen
    // frame cancels once; repeated alt-screen frames and leaving alt screen do
    // not cancel an active composition.
    const unsigned columns = window.grid_columns();
    const unsigned rows = window.grid_rows();
    const std::size_t inputs_before_alt_frames =
        worker->inputs_for_testing().size();
    worker->ResumeForTesting();

    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"normal");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_normal =
        window.ime_generation_for_testing();
    const unsigned cancels_before_normal =
        fake_ime->cancel_count_for_testing();
    worker->PushFrameForTesting(
        MakeFrame(columns, rows, 1, L'N', false));
    SendMessageW(window.hwnd(), WM_APP + 1,
                 static_cast<WPARAM>(SessionNotification::kFrameReady),
                 session_tab_id);
    ok &= Check(window.ime_active_for_testing(), "normal_frame_keeps_active");
    ok &= Check(window.ime_text_for_testing() == L"normal",
                "normal_frame_keeps_text");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_normal,
                "normal_frame_keeps_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_normal,
                "normal_frame_no_cancel");
    ok &= Check(HasMarker(window, L'N'), "normal_frame_applied");

    const std::uint64_t generation_before_alt =
        window.ime_generation_for_testing();
    const unsigned cancels_before_alt =
        fake_ime->cancel_count_for_testing();
    worker->PushFrameForTesting(
        MakeFrame(columns, rows, 2, L'A', true));
    SendMessageW(window.hwnd(), WM_APP + 1,
                 static_cast<WPARAM>(SessionNotification::kFrameReady),
                 session_tab_id);
    ok &= Check(!window.ime_active_for_testing(),
                "alt_frame_clears_active");
    ok &= Check(window.ime_text_for_testing().empty(),
                "alt_frame_clears_text");
    ok &= Check(window.ime_layout_for_testing().rows.empty(),
                "alt_frame_clears_layout");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_alt + 1,
                "alt_frame_advances_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_alt + 1,
                "alt_frame_cancels_once");
    ok &= Check(HasMarker(window, L'A'), "alt_frame_applied");

    StartComposition(window.hwnd());
    fake_ime->PushReply(ImeReadResult::kOk, L"alt2");
    SendComposition(window.hwnd(), GCS_COMPSTR);
    const std::uint64_t generation_before_repeat_alt =
        window.ime_generation_for_testing();
    const unsigned cancels_before_repeat_alt =
        fake_ime->cancel_count_for_testing();
    worker->PushFrameForTesting(
        MakeFrame(columns, rows, 3, L'B', true));
    SendMessageW(window.hwnd(), WM_APP + 1,
                 static_cast<WPARAM>(SessionNotification::kFrameReady),
                 session_tab_id);
    ok &= Check(window.ime_active_for_testing(),
                "repeat_alt_frame_keeps_active");
    ok &= Check(window.ime_text_for_testing() == L"alt2",
                "repeat_alt_frame_keeps_text");
    ok &= Check(window.ime_generation_for_testing() ==
                    generation_before_repeat_alt,
                "repeat_alt_frame_keeps_generation");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_repeat_alt,
                "repeat_alt_frame_no_cancel");
    ok &= Check(HasMarker(window, L'B'), "repeat_alt_frame_applied");

    const unsigned cancels_before_leave_alt =
        fake_ime->cancel_count_for_testing();
    worker->PushFrameForTesting(
        MakeFrame(columns, rows, 4, L'C', false));
    SendMessageW(window.hwnd(), WM_APP + 1,
                 static_cast<WPARAM>(SessionNotification::kFrameReady),
                 session_tab_id);
    ok &= Check(window.ime_active_for_testing(),
                "leave_alt_frame_keeps_active");
    ok &= Check(window.ime_text_for_testing() == L"alt2",
                "leave_alt_frame_keeps_text");
    ok &= Check(fake_ime->cancel_count_for_testing() ==
                    cancels_before_leave_alt,
                "leave_alt_frame_no_cancel");
    ok &= Check(HasMarker(window, L'C'), "leave_alt_frame_applied");
    ok &= Check(worker->inputs_for_testing().size() ==
                    inputs_before_alt_frames,
                "alt_frames_no_input");

    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);

    // P1-08d-4: the production DPI refresh path must cancel the composition
    // before its layout pass. A second window starts with a DPI different from
    // the live system value, so one WM_SETTINGCHANGE exercises the real
    // RefreshDpi()/QuerySystem() transition rather than an injected metric.
    const sutty::win32::DpiMetrics live_dpi =
        sutty::win32::DpiMetrics::QuerySystem();
    const int alternate_dpi = live_dpi.dpi_x == 96 ? 168 : 96;
    auto dpi_backend = std::make_unique<FakeImeBackend>();
    FakeImeBackend* dpi_ime = dpi_backend.get();
    AppWindow dpi_window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{alternate_dpi, alternate_dpi},
        false,
        nullptr,
        std::move(dpi_backend));
    const bool dpi_created = dpi_window.Create(SW_HIDE);
    ok &= Check(dpi_created, "dpi_window_create");
    if (dpi_created) {
        dpi_window.layout_for_testing();
        auto dpi_worker_owner = std::make_unique<FakeSessionWorker>();
        FakeSessionWorker* dpi_worker = dpi_worker_owner.get();
        ok &= Check(dpi_worker->Start(nullptr), "dpi_worker_start");
        dpi_window.AdoptSessionWorkerForTesting(std::move(dpi_worker_owner));

        // Keep the client larger than both the initial and live DPI minimums.
        // The real RefreshDpi() then takes its no-resize layout branch instead
        // of relying on a WM_SIZE cancellation to mask a missing explicit one.
        ok &= Check(
            SetWindowPos(dpi_window.hwnd(), nullptr, 0, 0, 2200, 1400,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE,
            "dpi_window_resize");

        StartComposition(dpi_window.hwnd());
        dpi_ime->PushReply(ImeReadResult::kOk, L"dpi");
        SendComposition(dpi_window.hwnd(), GCS_COMPSTR);
        const bool dpi_preview_before =
            dpi_window.ime_active_for_testing() &&
            dpi_window.ime_text_for_testing() == L"dpi" &&
            !dpi_window.ime_layout_for_testing().rows.empty();
        const unsigned layouts_before_dpi_change =
            dpi_window.layout_count_for_testing();
        const std::uint64_t generation_before_dpi_change =
            dpi_window.ime_generation_for_testing();
        const unsigned cancels_before_dpi_change =
            dpi_ime->cancel_count_for_testing();
        const std::size_t inputs_before_dpi_change =
            dpi_worker->inputs_for_testing().size();
        unsigned layout_at_cancel = 0;
        dpi_ime->SetCancelObserverForTesting([&]() {
            layout_at_cancel = dpi_window.layout_count_for_testing();
        });
        SendMessageW(dpi_window.hwnd(), WM_SETTINGCHANGE, 0, 0);
        ok &= Check(dpi_preview_before, "dpi_preview_before_change");
        ok &= Check(!dpi_window.ime_active_for_testing(),
                    "dpi_change_clears_active");
        ok &= Check(dpi_window.ime_text_for_testing().empty(),
                    "dpi_change_clears_text");
        ok &= Check(dpi_window.ime_layout_for_testing().rows.empty(),
                    "dpi_change_clears_layout");
        ok &= Check(dpi_window.ime_generation_for_testing() ==
                        generation_before_dpi_change + 1,
                    "dpi_change_advances_generation");
        ok &= Check(dpi_ime->cancel_count_for_testing() ==
                        cancels_before_dpi_change + 1,
                    "dpi_change_cancels_once");
        ok &= Check(layout_at_cancel == layouts_before_dpi_change,
                    "dpi_cancel_before_layout");
        ok &= Check(dpi_window.layout_count_for_testing() >
                        layouts_before_dpi_change,
                    "dpi_layout_after_cancel");
        ok &= Check(dpi_worker->inputs_for_testing().size() ==
                        inputs_before_dpi_change,
                    "dpi_change_no_input");

        // A second settings change with an unchanged live DPI must not cancel
        // or rebuild layout; this guards against an unconditional refresh path.
        StartComposition(dpi_window.hwnd());
        dpi_ime->PushReply(ImeReadResult::kOk, L"dpi2");
        SendComposition(dpi_window.hwnd(), GCS_COMPSTR);
        const std::uint64_t generation_before_stable_dpi =
            dpi_window.ime_generation_for_testing();
        const unsigned cancels_before_stable_dpi =
            dpi_ime->cancel_count_for_testing();
        const std::size_t inputs_before_stable_dpi =
            dpi_worker->inputs_for_testing().size();
        const unsigned layouts_before_stable_dpi =
            dpi_window.layout_count_for_testing();
        SendMessageW(dpi_window.hwnd(), WM_SETTINGCHANGE, 0, 0);
        ok &= Check(dpi_window.ime_active_for_testing(),
                    "stable_dpi_keeps_active");
        ok &= Check(dpi_window.ime_text_for_testing() == L"dpi2",
                    "stable_dpi_keeps_text");
        ok &= Check(!dpi_window.ime_layout_for_testing().rows.empty(),
                    "stable_dpi_keeps_layout");
        ok &= Check(dpi_window.ime_generation_for_testing() ==
                        generation_before_stable_dpi,
                    "stable_dpi_keeps_generation");
        ok &= Check(dpi_ime->cancel_count_for_testing() ==
                        cancels_before_stable_dpi,
                    "stable_dpi_no_cancel");
        ok &= Check(dpi_window.layout_count_for_testing() ==
                        layouts_before_stable_dpi,
                    "stable_dpi_no_layout");
        ok &= Check(dpi_worker->inputs_for_testing().size() ==
                        inputs_before_stable_dpi,
                    "stable_dpi_no_input");
        SendMessageW(dpi_window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);
        dpi_ime->SetCancelObserverForTesting(nullptr);
        DestroyWindow(dpi_window.hwnd());
    }

    // CAND-02: a font-family allocation failure during RefreshDpi must not
    // leave the window on the new DPI with a null GDI font. The rollback must
    // restore the previous DPI and rebuild both font handles.
    auto oom_backend = std::make_unique<FakeImeBackend>();
    AppWindow oom_window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{alternate_dpi, alternate_dpi},
        false,
        nullptr,
        std::move(oom_backend));
    const bool oom_created = oom_window.Create(SW_HIDE);
    ok &= Check(oom_created, "dpi_oom_window_create");
    if (oom_created) {
        oom_window.layout_for_testing();
        ok &= Check(
            SetWindowPos(oom_window.hwnd(), nullptr, 0, 0, 2200, 1400,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE,
            "dpi_oom_window_resize");
        const sutty::win32::DpiMetrics before_oom =
            oom_window.dpi_for_testing();
        const HFONT text_before_oom = oom_window.text_font_for_testing();
        const HFONT gdi_before_oom = oom_window.gdi_grid_font_for_testing();
        AppWindow::FailNextGdiFontFamilyCopyForTesting();
        SendMessageW(oom_window.hwnd(), WM_SETTINGCHANGE, 0, 0);
        ok &= Check(oom_window.dpi_for_testing().dpi_x == before_oom.dpi_x &&
                        oom_window.dpi_for_testing().dpi_y == before_oom.dpi_y,
                    "dpi_oom_rolls_back_dpi");
        ok &= Check(oom_window.text_font_for_testing() != nullptr,
                    "dpi_oom_restores_text_font");
        ok &= Check(oom_window.gdi_grid_font_for_testing() != nullptr,
                    "dpi_oom_restores_gdi_font");
        ok &= Check(text_before_oom != nullptr && gdi_before_oom != nullptr,
                    "dpi_oom_fonts_were_present");
        DestroyWindow(oom_window.hwnd());
    }

    DestroyWindow(window.hwnd());

    // AUD-01b: arm the existing GDI family-copy fault before construction. A
    // noexcept constructor would terminate here; the fixed boundary must let
    // the test catch std::bad_alloc and continue.
    bool constructor_oom_caught = false;
    AppWindow::FailNextGdiFontFamilyCopyForTesting();
    try {
        AppWindow constructor_oom_window(
            GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    } catch (const std::bad_alloc&) {
        constructor_oom_caught = true;
    }
    ok &= Check(constructor_oom_caught, "constructor_bad_alloc_caught");

    // AUD-01b: inject a clipboard allocation failure through the production
    // entry boundary. The reporter captures the fixed message instead of
    // opening a MessageBox in the test process.
    std::wstring reported_error;
    const int entry_exit = sutty::RunApplication(
        GetModuleHandleW(nullptr), SW_HIDE, &ThrowClipboardAllocation,
        {&CaptureStartupError, &reported_error});
    ok &= Check(entry_exit == 2, "entry_bad_alloc_exit");
    ok &= Check(reported_error == sutty::kStartupLowMemoryMessage,
                "entry_bad_alloc_message");

    if (!ok) {
        std::printf("app_window_ime exit=1\n");
        return 1;
    }
    std::printf(
        "app_window_ime preview=1 commit=1 dedupe=1 cancel=1 alt=1 dpi=1 "
        "constructor_oom=1 entry_oom=1 exit=0\n");
    return 0;
}
