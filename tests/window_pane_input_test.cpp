// P4-07 P3-1: focus model, click hit-testing, and pane-directed keyboard,
// IME, clipboard and frame delivery. The focused pane owns input regardless of
// whether it is the active tab's primary or an extra split pane.

#include "app_window.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using sutty::session::FrameSnapshotPtr;
using sutty::session::SessionError;
using sutty::session::SessionErrorCode;
using sutty::session::SessionNotification;
using sutty::session::SessionObserver;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;

struct ReadReply {
    sutty::ImeReadResult result = sutty::ImeReadResult::kOk;
    std::wstring text;
};

class FakeImeBackend final : public sutty::ImeBackend {
public:
    sutty::ImeReadResult ReadCompositionString(HWND, DWORD,
                                               std::size_t,
                                               std::wstring* text) override {
        if (text == nullptr) {
            return sutty::ImeReadResult::kUnavailable;
        }
        text->clear();
        if (replies_.empty()) {
            return sutty::ImeReadResult::kOk;
        }
        ReadReply reply = std::move(replies_.front());
        replies_.pop_front();
        *text = std::move(reply.text);
        return reply.result;
    }

    sutty::ImeReadResult ReadCompositionCursor(HWND, std::size_t,
                                               std::size_t* cursor) override {
        if (cursor == nullptr) {
            return sutty::ImeReadResult::kUnavailable;
        }
        *cursor = cursor_value_;
        return cursor_result_;
    }

    bool SetCompositionWindow(HWND, POINT point) override {
        composition_points_.push_back(point);
        return true;
    }

    bool SetCandidateWindow(HWND, POINT point) override {
        candidate_points_.push_back(point);
        return true;
    }

    bool CancelComposition(HWND) noexcept override {
        ++cancel_count_;
        return true;
    }

    void PushReply(sutty::ImeReadResult result, std::wstring text = L"") {
        replies_.push_back(ReadReply{result, std::move(text)});
    }

    void SetCursorReply(sutty::ImeReadResult result, std::size_t value) noexcept {
        cursor_result_ = result;
        cursor_value_ = value;
    }

    unsigned cancel_count() const noexcept { return cancel_count_; }
    const std::vector<POINT>& composition_points() const noexcept {
        return composition_points_;
    }

private:
    std::deque<ReadReply> replies_;
    std::vector<POINT> composition_points_;
    std::vector<POINT> candidate_points_;
    sutty::ImeReadResult cursor_result_ = sutty::ImeReadResult::kOk;
    std::size_t cursor_value_ = 0;
    unsigned cancel_count_ = 0;
};

class FakePaneWorker final : public SessionWorker {
public:
    explicit FakePaneWorker(SessionObserver* observer) : observer_(observer) {}

    bool Start(SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        state_ = SessionState::kRunning;
        if (observer_ != nullptr) {
            observer_->OnSessionNotification(SessionNotification::kStateChanged);
        }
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

    bool PostMouse(const sutty::terminal::MouseEvent& event,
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

    bool CopyText(const sutty::terminal::TextRange& range, std::string* utf8,
                  SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        copy_ranges_.push_back(range);
        if (utf8 != nullptr) {
            *utf8 = copy_text_;
        }
        return true;
    }

    FrameSnapshotPtr TakeLatestFrame() noexcept override {
        return std::move(pending_frame_);
    }

    SessionStatus status() const override {
        SessionStatus status;
        status.state = state_;
        return status;
    }

    void PushFrame(FrameSnapshotPtr frame) noexcept {
        pending_frame_ = std::move(frame);
    }

    void SetCopyText(std::string text) { copy_text_ = std::move(text); }
    void CompleteStop() noexcept { state_ = SessionState::kClosed; }

    const std::vector<std::string>& inputs() const noexcept { return inputs_; }
    const std::vector<sutty::terminal::MouseEvent>& mouse_events() const noexcept {
        return mouse_events_;
    }
    const std::vector<sutty::terminal::KeyEvent>& key_events() const noexcept {
        return key_events_;
    }
    const std::vector<sutty::terminal::TextRange>& copy_ranges() const noexcept {
        return copy_ranges_;
    }

private:
    SessionObserver* observer_ = nullptr;
    SessionState state_ = SessionState::kIdle;
    FrameSnapshotPtr pending_frame_;
    std::vector<std::string> inputs_;
    std::vector<sutty::terminal::KeyEvent> key_events_;
    std::vector<sutty::terminal::MouseEvent> mouse_events_;
    std::vector<sutty::terminal::TextRange> copy_ranges_;
    std::string copy_text_;
};

class FakeClipboard final : public sutty::Clipboard {
public:
    sutty::ClipboardReadResult ReadText(HWND, std::wstring* text,
                                        std::wstring* error,
                                        std::size_t) override {
        ++read_calls_;
        if (text != nullptr) {
            *text = read_text_;
        }
        if (error != nullptr) {
            error->clear();
        }
        return sutty::ClipboardReadResult::kOk;
    }

    bool WriteText(HWND, std::wstring_view text,
                   std::wstring* error) override {
        if (error != nullptr) {
            error->clear();
        }
        writes_.emplace_back(text);
        return true;
    }

    void SetReadText(std::wstring text) { read_text_ = std::move(text); }
    const std::vector<std::wstring>& writes() const noexcept { return writes_; }
    unsigned read_calls() const noexcept { return read_calls_; }

private:
    std::wstring read_text_;
    std::vector<std::wstring> writes_;
    unsigned read_calls_ = 0;
};

void PumpMessages(HWND hwnd) {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE) {
        if (message.message == WM_QUIT) {
            return;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    (void)hwnd;
}

FrameSnapshotPtr MakeFrame(unsigned columns, unsigned rows,
                           std::uint64_t generation, wchar_t marker,
                           bool alt_screen, std::uint8_t mouse_mode = 0) {
    auto frame = std::make_shared<sutty::session::FrameSnapshot>();
    frame->generation = generation;
    frame->screen.rows = rows;
    frame->screen.cols = columns;
    frame->screen.alt_screen = alt_screen;
    frame->screen.mouse_mode = mouse_mode;
    frame->screen.cursor.visible = true;
    frame->screen.lines.resize(rows);
    for (unsigned row = 0; row < rows; ++row) {
        frame->screen.lines[row].line_id = row + 1;
        frame->screen.lines[row].cells.resize(columns);
        for (unsigned column = 0; column < columns; ++column) {
            frame->screen.lines[row].cells[column].width_cells = 1;
            if (row == 0 && column == 0) {
                frame->screen.lines[row].cells[column].cluster.assign(1,
                                                                     marker);
            }
        }
    }
    frame->damage.full = true;
    return frame;
}

struct PaneFixture {
    PaneFixture(bool focus_extra,
                std::unique_ptr<sutty::Clipboard> clipboard = nullptr,
                std::unique_ptr<sutty::ImeBackend> ime = nullptr)
        : window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96},
                 false, std::move(clipboard), std::move(ime)) {
        ready = Initialize(focus_extra);
    }

    ~PaneFixture() {
        if (primary != nullptr) {
            primary->CompleteStop();
        }
        if (extra != nullptr) {
            extra->CompleteStop();
        }
    }

    bool Initialize(bool focus_extra) {
        if (!window.Create(SW_HIDE)) {
            return false;
        }
        window.layout_for_testing();
        window.PrepareSessionTabForTesting(101);
        auto primary_owner = std::make_unique<FakePaneWorker>(
            window.session_observer_for_testing());
        primary = primary_owner.get();
        if (!primary->Start(nullptr)) {
            return false;
        }
        window.AdoptSessionWorkerForTesting(std::move(primary_owner));
        PumpMessages(window.hwnd());

        if (window.SplitPaneForTesting(101, 102,
                                       sutty::SplitDirection::kRight,
                                       focus_extra) == nullptr) {
            return false;
        }
        auto extra_owner =
            std::make_unique<FakePaneWorker>(window.pane_observer_for_testing(102));
        extra = extra_owner.get();
        if (!extra->Start(nullptr)) {
            return false;
        }
        if (!window.AdoptSessionWorkerOnPaneForTesting(102,
                                                       std::move(extra_owner))) {
            return false;
        }
        PumpMessages(window.hwnd());
        window.layout_for_testing();
        return window.focused_pane_id_for_tab_for_testing(101) ==
               (focus_extra ? 102u : 101u);
    }

    bool ClickPane(std::uint32_t pane_id) {
        const RECT rect = window.pane_rect_for_testing(101, pane_id);
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
            return false;
        }
        const int x = (rect.left + rect.right) / 2;
        const int y = (rect.top + rect.bottom) / 2;
        SendMessageW(window.hwnd(), WM_LBUTTONDOWN, 0, MAKELPARAM(x, y));
        SendMessageW(window.hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(x, y));
        return true;
    }

    sutty::AppWindow window;
    FakePaneWorker* primary = nullptr;
    FakePaneWorker* extra = nullptr;
    bool ready = false;
};

bool Check(bool condition, const char* label) {
    if (!condition) {
        std::printf("FAIL %s\n", label);
    }
    return condition;
}

POINT PaneCellCenter(const sutty::render::GridLayout& grid, unsigned row,
                     unsigned column) {
    POINT point{};
    point.x = static_cast<int>(grid.origin_x) +
              static_cast<int>((column * 2u + 1u) * grid.cell_width / 2u);
    point.y = static_cast<int>(grid.origin_y) +
              static_cast<int>((row * 2u + 1u) * grid.cell_height / 2u);
    return point;
}

bool IsMouseEvent(const sutty::terminal::MouseEvent& event,
                  sutty::terminal::MouseAction action,
                  sutty::terminal::MouseButton button, unsigned row,
                  unsigned column) {
    return event.action == action && event.button == button &&
           event.row == row && event.column == column;
}

HMENU FindCommandMenu(HMENU menu, sutty::CommandId id) {
    if (menu == nullptr) {
        return nullptr;
    }
    const int count = GetMenuItemCount(menu);
    for (int i = 0; i < count; ++i) {
        if (GetMenuItemID(menu, static_cast<UINT>(i)) ==
            static_cast<UINT>(id)) {
            return menu;
        }
        HMENU sub = GetSubMenu(menu, i);
        if (HMENU found = FindCommandMenu(sub, id)) {
            return found;
        }
    }
    return nullptr;
}

bool CommandMenuEnabled(const sutty::AppWindow& window, sutty::CommandId id) {
    HMENU menu = FindCommandMenu(window.menu(), id);
    if (menu == nullptr) {
        return false;
    }
    const UINT state =
        GetMenuState(menu, static_cast<UINT>(id), MF_BYCOMMAND);
    return state != 0xFFFFFFFFu && (state & MF_GRAYED) == 0;
}

bool ContainsInput(const std::vector<std::string>& inputs,
                   std::string_view needle) {
    for (const std::string& value : inputs) {
        if (value == needle) {
            return true;
        }
    }
    return false;
}

bool TestFocusAndKeyboard() {
    PaneFixture fixture(false);
    if (!fixture.ready) {
        return Check(false, "focus fixture");
    }
    sutty::AppWindow& window = fixture.window;

    bool ok = Check(window.active_focused_pane_id_for_testing() == 101,
                    "initial_primary_focus");
    ok &= Check(fixture.ClickPane(102), "click_extra");
    ok &= Check(window.active_focused_pane_id_for_testing() == 102,
                "click_extra_focuses");
    SendMessageW(window.hwnd(), WM_KEYDOWN, VK_PRIOR, 0);
    SendMessageW(window.hwnd(), WM_CHAR, L'z', 0);
    ok &= Check(fixture.extra->key_events().size() == 1 &&
                    fixture.primary->key_events().empty(),
                "key_goes_to_focused_extra");
    ok &= Check(ContainsInput(fixture.extra->inputs(), "z") &&
                    fixture.primary->inputs().empty(),
                "char_goes_to_focused_extra");

    ok &= Check(fixture.ClickPane(101), "click_primary");
    ok &= Check(window.active_focused_pane_id_for_testing() == 101,
                "click_primary_focuses");
    SendMessageW(window.hwnd(), WM_CHAR, L'p', 0);
    ok &= Check(ContainsInput(fixture.primary->inputs(), "p") &&
                    fixture.extra->inputs().size() == 1,
                "char_follows_primary_focus");

    // Double click on a pane also transfers focus before selection handling.
    const RECT extra_rect = window.pane_rect_for_testing(101, 102);
    const int ex = (extra_rect.left + extra_rect.right) / 2;
    const int ey = (extra_rect.top + extra_rect.bottom) / 2;
    SendMessageW(window.hwnd(), WM_LBUTTONDBLCLK, 0, MAKELPARAM(ex, ey));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(ex, ey));
    ok &= Check(window.active_focused_pane_id_for_testing() == 102,
                "dblclick_extra_focuses");
    return ok;
}

bool TestPasteCopyAndExtraFrames() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    FakeClipboard* clipboard = clipboard_owner.get();
    clipboard->SetReadText(L"paste-me");
    PaneFixture fixture(false, std::move(clipboard_owner));
    if (!fixture.ready) {
        return Check(false, "clipboard fixture");
    }
    sutty::AppWindow& window = fixture.window;

    window.set_pane_selection_line_for_testing(102, 900, 0, 2);
    bool ok = Check(!CommandMenuEnabled(window, sutty::CommandId::kEditCopy),
                    "copy_disabled_for_nonfocused_selection");
    ok &= Check(fixture.ClickPane(102), "click_extra_clipboard");
    ok &= Check(window.active_focused_pane_id_for_testing() == 102,
                "extra_focus_clipboard");
    ok &= Check(CommandMenuEnabled(window, sutty::CommandId::kEditCopy),
                "copy_enabled_for_focused_selection");

    SendMessageW(window.hwnd(), WM_COMMAND,
                 MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
                 0);
    ok &= Check(ContainsInput(fixture.extra->inputs(), "paste-me") &&
                    fixture.primary->inputs().empty(),
                "paste_targets_focused_extra");

    fixture.extra->SetCopyText("copied-selection");
    SendMessageW(window.hwnd(), WM_COMMAND,
                 MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditCopy), 0),
                 0);
    ok &= Check(fixture.extra->copy_ranges().size() == 1 &&
                    fixture.primary->copy_ranges().empty(),
                "copy_targets_focused_extra_worker");
    ok &= Check(!clipboard->writes().empty() &&
                    clipboard->writes().back() == L"copied-selection",
                "copy_writes_clipboard");

    const sutty::render::GridLayout extra_grid =
        window.pane_grid_for_testing(101, 102);
    if (!extra_grid.valid || extra_grid.rows == 0 || extra_grid.columns == 0) {
        return Check(false, "extra_grid_valid");
    }
    fixture.extra->PushFrame(MakeFrame(extra_grid.columns, extra_grid.rows, 1,
                                       L'E', false));
    SendMessageW(window.hwnd(), WM_APP + 1,
                 static_cast<WPARAM>(SessionNotification::kFrameReady),
                 static_cast<LPARAM>(102));
    const sutty::SessionTab* extra_pane =
        window.session_pane_for_testing(102);
    const sutty::SessionTab* primary_pane =
        window.session_pane_for_testing(101);
    ok &= Check(extra_pane != nullptr && primary_pane != nullptr,
                "frame_panes_available");
    if (extra_pane != nullptr && primary_pane != nullptr) {
        ok &= Check(extra_pane->has_screen_snapshot &&
                        !extra_pane->text_snapshot.rows.empty() &&
                        !extra_pane->text_snapshot.rows[0].cells.empty() &&
                        extra_pane->text_snapshot.rows[0].cells[0].cluster ==
                            L"E",
                    "extra_notification_drains_frame");
        ok &= Check(!primary_pane->has_screen_snapshot,
                    "extra_frame_does_not_touch_primary");

        fixture.extra->PushFrame(MakeFrame(extra_grid.columns, extra_grid.rows,
                                           2, L'F', false));
        window.PollSessionMailboxForTesting();
        ok &= Check(extra_pane->text_snapshot.rows[0].cells[0].cluster == L"F",
                    "poll_drains_active_extra_frame");
    }
    return ok;
}

bool TestFocusedExtraIme() {
    auto ime_owner = std::make_unique<FakeImeBackend>();
    FakeImeBackend* fake_ime = ime_owner.get();
    PaneFixture fixture(true, nullptr, std::move(ime_owner));
    if (!fixture.ready) {
        return Check(false, "ime fixture");
    }
    sutty::AppWindow& window = fixture.window;
    window.set_pane_cursor_for_testing(102, 2, 3, true, false, 0);
    const sutty::render::GridLayout grid =
        window.pane_grid_for_testing(101, 102);
    if (!grid.valid) {
        return Check(false, "ime_grid");
    }

    SendMessageW(window.hwnd(), WM_IME_STARTCOMPOSITION, 0, 0);
    bool ok = Check(window.ime_anchor_row_for_testing() == 2 &&
                        window.ime_anchor_column_for_testing() == 3,
                    "ime_anchor_from_focused_extra_cursor");
    fake_ime->SetCursorReply(sutty::ImeReadResult::kOk, 1);
    fake_ime->PushReply(sutty::ImeReadResult::kOk, L"ni");
    SendMessageW(window.hwnd(), WM_IME_COMPOSITION, 0,
                 static_cast<LPARAM>(GCS_COMPSTR));
    ok &= Check(window.ime_active_for_testing() &&
                    window.ime_text_for_testing() == L"ni",
                "ime_preview_extra");
    const int expected_x =
        static_cast<int>(grid.origin_x) +
        3 * static_cast<int>(grid.cell_width);
    const int expected_y =
        static_cast<int>(grid.origin_y) +
        2 * static_cast<int>(grid.cell_height);
    const auto& points = fake_ime->composition_points();
    ok &= Check(!points.empty() && points.back().x == expected_x &&
                    points.back().y == expected_y,
                "ime_candidate_anchor_extra_grid");

    fake_ime->PushReply(sutty::ImeReadResult::kOk, L"\u4E2D");
    SendMessageW(window.hwnd(), WM_IME_COMPOSITION, 0,
                 static_cast<LPARAM>(GCS_RESULTSTR));
    ok &= Check(ContainsInput(fixture.extra->inputs(), "\xE4\xB8\xAD") &&
                    fixture.primary->inputs().empty(),
                "ime_commit_to_focused_extra");
    SendMessageW(window.hwnd(), WM_IME_ENDCOMPOSITION, 0, 0);

    // Switching focus cancels an active composition and closes the search
    // strip; a late result cannot fall through to either pane.
    window.OpenSearchForTesting(L"q");
    ok &= Check(window.search_visible_for_testing(), "search_visible_before_focus");
    SendMessageW(window.hwnd(), WM_IME_STARTCOMPOSITION, 0, 0);
    fake_ime->PushReply(sutty::ImeReadResult::kOk, L"ab");
    SendMessageW(window.hwnd(), WM_IME_COMPOSITION, 0,
                 static_cast<LPARAM>(GCS_COMPSTR));
    ok &= Check(window.ime_active_for_testing(), "ime_active_before_switch");
    const unsigned cancels_before = fake_ime->cancel_count();
    ok &= Check(fixture.ClickPane(101), "click_primary_ime");
    ok &= Check(window.active_focused_pane_id_for_testing() == 101,
                "focus_switch_to_primary");
    ok &= Check(!window.ime_active_for_testing() &&
                    !window.search_visible_for_testing() &&
                    fake_ime->cancel_count() > cancels_before,
                "focus_switch_cancels_ime_and_search");
    fake_ime->PushReply(sutty::ImeReadResult::kOk, L"late");
    SendMessageW(window.hwnd(), WM_IME_COMPOSITION, 0,
                 static_cast<LPARAM>(GCS_RESULTSTR));
    ok &= Check(fixture.primary->inputs().empty() &&
                    fixture.extra->inputs().size() == 1,
                "late_ime_result_not_committed_after_switch");
    return ok;
}

bool TestSelectionMouseInExtraPane() {
    auto clipboard_owner = std::make_unique<FakeClipboard>();
    FakeClipboard* clipboard = clipboard_owner.get();
    PaneFixture fixture(false, std::move(clipboard_owner));
    if (!fixture.ready) {
        return Check(false, "selection fixture");
    }
    sutty::AppWindow& window = fixture.window;
    const sutty::render::GridLayout primary_grid =
        window.pane_grid_for_testing(101, 101);
    const sutty::render::GridLayout extra_grid =
        window.pane_grid_for_testing(101, 102);
    if (!primary_grid.valid || !extra_grid.valid || primary_grid.rows < 3 ||
        extra_grid.rows < 3 || primary_grid.columns < 6 ||
        extra_grid.columns < 6 || extra_grid.origin_x <=
        primary_grid.origin_x) {
        return Check(false, "selection_grids_valid");
    }
    fixture.primary->PushFrame(MakeFrame(primary_grid.columns,
                                         primary_grid.rows, 1, L'P', false));
    fixture.extra->PushFrame(MakeFrame(extra_grid.columns, extra_grid.rows, 1,
                                       L'E', false));
    window.PollSessionMailboxForTesting();
    const sutty::SessionTab* primary_pane =
        window.session_pane_for_testing(101);
    const sutty::SessionTab* extra_pane = window.session_pane_for_testing(102);
    if (primary_pane == nullptr || extra_pane == nullptr) {
        return Check(false, "selection_panes_available");
    }
    bool ok = Check(primary_pane->has_screen_snapshot &&
                        extra_pane->has_screen_snapshot,
                    "selection_frames_applied");

    // Select columns 2..4 on row 1 of the focused primary pane.
    const POINT primary_anchor = PaneCellCenter(primary_grid, 1, 2);
    const POINT primary_focus = PaneCellCenter(primary_grid, 1, 4);
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(primary_anchor.x, primary_anchor.y));
    SendMessageW(window.hwnd(), WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(primary_focus.x, primary_focus.y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(primary_focus.x, primary_focus.y));
    ok &= Check(primary_pane->selection.anchor().line_id == 2 &&
                    primary_pane->selection.anchor().column == 2 &&
                    primary_pane->selection.focus().line_id == 2 &&
                    primary_pane->selection.focus().column == 4 &&
                    !primary_pane->selection_drag_active,
                "primary_selection_drag");

    // A single click on the extra pane focuses it and starts the selection
    // there; the grid origin of the right split pane must be honoured.
    const POINT extra_anchor = PaneCellCenter(extra_grid, 1, 1);
    const POINT extra_focus = PaneCellCenter(extra_grid, 1, 3);
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(extra_anchor.x, extra_anchor.y));
    ok &= Check(window.active_focused_pane_id_for_testing() == 102,
                "extra_selection_click_focuses");
    SendMessageW(window.hwnd(), WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(extra_focus.x, extra_focus.y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(extra_focus.x, extra_focus.y));
    ok &= Check(extra_pane->selection.anchor().line_id == 2 &&
                    extra_pane->selection.anchor().column == 1 &&
                    extra_pane->selection.focus().line_id == 2 &&
                    extra_pane->selection.focus().column == 3 &&
                    !extra_pane->selection_drag_active,
                "extra_selection_drag");
    ok &= Check(primary_pane->selection.anchor().line_id == 2 &&
                    primary_pane->selection.anchor().column == 2 &&
                    primary_pane->selection.focus().column == 4,
                "primary_selection_kept_when_extra_focused");

    const auto& extra_spans = window.selection_spans_for_testing();
    ok &= Check(extra_spans.size() == 1 && extra_spans[0].row == 1 &&
                    extra_spans[0].first_column == 1 &&
                    extra_spans[0].column_count == 3,
                "extra_selection_spans_cached");

    fixture.extra->SetCopyText("extra-copy");
    fixture.primary->SetCopyText("primary-copy");
    SendMessageW(window.hwnd(), WM_COMMAND,
                 MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditCopy), 0),
                 0);
    ok &= Check(fixture.extra->copy_ranges().size() == 1 &&
                    fixture.primary->copy_ranges().empty(),
                "extra_copy_targets_extra_worker");
    if (!fixture.extra->copy_ranges().empty()) {
        const sutty::terminal::TextRange range =
            fixture.extra->copy_ranges().back();
        ok &= Check(range.start.line_id == 2 && range.start.column == 1 &&
                        range.end.line_id == 2 && range.end.column == 4,
                    "extra_copy_range");
    }
    ok &= Check(!clipboard->writes().empty() &&
                    clipboard->writes().back() == L"extra-copy",
                "extra_copy_writes_clipboard");

    // Focus switches through the per-pane scrollbars keep both retained
    // selections intact and swap the focused overlay cache.
    window.set_pane_scroll_for_testing(101, 10, 0, false);
    window.set_pane_scroll_for_testing(102, 10, 0, false);
    const sutty::app::ScrollbarGeometry primary_bar =
        window.scrollbar_geometry_for_pane_for_testing(101);
    const sutty::app::ScrollbarGeometry extra_bar =
        window.scrollbar_geometry_for_pane_for_testing(102);
    if (!primary_bar.visible || !extra_bar.visible) {
        return Check(false, "selection_scrollbars_visible");
    }
    const POINT primary_thumb{
        (primary_bar.thumb.left + primary_bar.thumb.right) / 2,
        (primary_bar.thumb.top + primary_bar.thumb.bottom) / 2};
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(primary_thumb.x, primary_thumb.y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(primary_thumb.x, primary_thumb.y));
    ok &= Check(window.active_focused_pane_id_for_testing() == 101,
                "scrollbar_click_focuses_primary");
    ok &= Check(extra_pane->selection.anchor().column == 1 &&
                    extra_pane->selection.focus().column == 3,
                "extra_selection_kept_when_primary_focused");
    ok &= Check(primary_pane->selection.anchor().column == 2 &&
                    primary_pane->selection.focus().column == 4,
                "primary_selection_kept_when_primary_focused");
    const auto& primary_spans = window.selection_spans_for_testing();
    ok &= Check(primary_spans.size() == 1 && primary_spans[0].row == 1 &&
                    primary_spans[0].first_column == 2 &&
                    primary_spans[0].column_count == 3,
                "primary_selection_spans_restored");

    const POINT extra_thumb{
        (extra_bar.thumb.left + extra_bar.thumb.right) / 2,
        (extra_bar.thumb.top + extra_bar.thumb.bottom) / 2};
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(extra_thumb.x, extra_thumb.y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(extra_thumb.x, extra_thumb.y));
    ok &= Check(window.active_focused_pane_id_for_testing() == 102,
                "scrollbar_click_focuses_extra");
    const auto& restored_spans = window.selection_spans_for_testing();
    ok &= Check(restored_spans.size() == 1 && restored_spans[0].row == 1 &&
                    restored_spans[0].first_column == 1 &&
                    restored_spans[0].column_count == 3,
                "extra_selection_spans_restored");
    return ok;
}

bool TestRemoteMousePaneRelative() {
    PaneFixture fixture(true);
    if (!fixture.ready) {
        return Check(false, "remote_mouse_fixture");
    }
    sutty::AppWindow& window = fixture.window;
    const sutty::render::GridLayout primary_grid =
        window.pane_grid_for_testing(101, 101);
    const sutty::render::GridLayout extra_grid =
        window.pane_grid_for_testing(101, 102);
    if (!primary_grid.valid || !extra_grid.valid || primary_grid.rows < 3 ||
        extra_grid.rows < 3 || primary_grid.columns < 5 ||
        extra_grid.columns < 5 || extra_grid.origin_x <=
        primary_grid.origin_x) {
        return Check(false, "remote_mouse_grids_valid");
    }
    fixture.primary->PushFrame(MakeFrame(primary_grid.columns,
                                         primary_grid.rows, 1, L'P', false, 3));
    fixture.extra->PushFrame(MakeFrame(extra_grid.columns, extra_grid.rows, 1,
                                       L'E', false, 3));
    window.PollSessionMailboxForTesting();
    const sutty::SessionTab* extra_pane = window.session_pane_for_testing(102);
    if (extra_pane == nullptr || !extra_pane->has_screen_snapshot ||
        !extra_pane->last_frame ||
        extra_pane->last_frame->screen.mouse_mode != 3) {
        return Check(false, "remote_mouse_extra_frame");
    }

    const POINT extra_down = PaneCellCenter(extra_grid, 1, 2);
    const POINT extra_move = PaneCellCenter(extra_grid, 1, 4);
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(extra_down.x, extra_down.y));
    SendMessageW(window.hwnd(), WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(extra_move.x, extra_move.y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(extra_move.x, extra_move.y));
    bool ok = Check(window.active_focused_pane_id_for_testing() == 102,
                    "remote_mouse_extra_stays_focused");
    const auto& extra_events = fixture.extra->mouse_events();
    ok &= Check(extra_events.size() == 3 &&
                    IsMouseEvent(extra_events[0],
                                 sutty::terminal::MouseAction::kButtonDown,
                                 sutty::terminal::MouseButton::kLeft, 1, 2) &&
                    IsMouseEvent(extra_events[1],
                                 sutty::terminal::MouseAction::kMove,
                                 sutty::terminal::MouseButton::kNone, 1, 4) &&
                    IsMouseEvent(extra_events[2],
                                 sutty::terminal::MouseAction::kButtonUp,
                                 sutty::terminal::MouseButton::kLeft, 1, 4),
                "remote_mouse_extra_relative_coords");
    ok &= Check(fixture.primary->mouse_events().empty(),
                "remote_mouse_does_not_leak_to_primary");
    ok &= Check(!extra_pane->selection.HasSelection(),
                "remote_mouse_extra_no_local_selection");

    const std::size_t extra_before_wheel = extra_events.size();
    POINT wheel_point = PaneCellCenter(extra_grid, 2, 3);
    ClientToScreen(window.hwnd(), &wheel_point);
    SendMessageW(window.hwnd(), WM_MOUSEWHEEL,
                 MAKEWPARAM(0, WHEEL_DELTA),
                 MAKELPARAM(wheel_point.x, wheel_point.y));
    const auto& wheel_events = fixture.extra->mouse_events();
    ok &= Check(wheel_events.size() == extra_before_wheel + 1 &&
                    IsMouseEvent(wheel_events.back(),
                                 sutty::terminal::MouseAction::kButtonDown,
                                 sutty::terminal::MouseButton::kWheelUp, 2, 3),
                "remote_wheel_extra_relative_coords");
    ok &= Check(fixture.primary->mouse_events().empty(),
                "remote_wheel_not_sent_to_primary");

    // Clicking the primary pane transfers focus first, then reports the
    // primary-relative cell only to the primary worker.
    const std::size_t extra_before_primary = wheel_events.size();
    const POINT primary_down = PaneCellCenter(primary_grid, 2, 1);
    SendMessageW(window.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(primary_down.x, primary_down.y));
    SendMessageW(window.hwnd(), WM_LBUTTONUP, 0,
                 MAKELPARAM(primary_down.x, primary_down.y));
    ok &= Check(window.active_focused_pane_id_for_testing() == 101,
                "remote_mouse_primary_click_focuses");
    const auto& primary_events = fixture.primary->mouse_events();
    ok &= Check(primary_events.size() == 2 &&
                    IsMouseEvent(primary_events[0],
                                 sutty::terminal::MouseAction::kButtonDown,
                                 sutty::terminal::MouseButton::kLeft, 2, 1) &&
                    IsMouseEvent(primary_events[1],
                                 sutty::terminal::MouseAction::kButtonUp,
                                 sutty::terminal::MouseButton::kLeft, 2, 1),
                "remote_mouse_primary_relative_coords");
    ok &= Check(fixture.extra->mouse_events().size() == extra_before_primary,
                "remote_mouse_no_extra_events_after_focus_change");
    return ok;
}

}  // namespace

int main() {
    SetProcessDPIAware();
    bool ok = true;
    ok &= TestFocusAndKeyboard();
    ok &= TestPasteCopyAndExtraFrames();
    ok &= TestFocusedExtraIme();
    ok &= TestSelectionMouseInExtraPane();
    ok &= TestRemoteMousePaneRelative();
    std::printf("pane_input=%s\n", ok ? "ok" : "failed");
    return ok ? 0 : 1;
}