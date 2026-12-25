#pragma once

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cd_path_prediction.h"
#include "clipboard.h"
#include "click_sequence.h"
#include "commands.h"
#include "connection_dialog.h"
#include "d2d_renderer.h"
#include "dpi.h"
#include "grid_layout.h"
#include "host_key_prompt.h"
#include "ime_backend.h"
#include "ime_composition.h"
#include "ime_window_placement.h"
#include "pane_layout.h"
#include "pane_tree.h"
// rpcndr.h (via windows.h / d2d headers) defines `small` as a macro, which
// would rename CellStyle::small. Keep the terminal contract field name stable
// for this public header and undefine the ancient Windows spelling here.
// This must happen before session_worker.h, which indirectly includes the
// terminal contract.
#ifdef small
#undef small
#endif
#include "session_worker.h"
#include "session_tab.h"
#include "shared_history.h"
#include "shell_layout.h"
#include "search_highlight.h"
#include "paste_safety.h"
#include "terminal_types.h"
#include "terminal_view_model.h"
#include "text_chain.h"
#include "text_run.h"

namespace sutty {

// P1-04c-3: grid-cell span used by the selection overlay. P1-07b converts
// SelectionModel::ViewSpan into this visual geometry; it carries no anchor or
// clipboard state.
struct SelectionSpan {
    unsigned row = 0;
    unsigned first_column = 0;
    unsigned column_count = 0;
};

// P3-06a-1: per-frame phase breakdown for the product paint path. This small
// value is always present so test and production translation units agree on
// AppWindow's layout; production never writes it and does not enable timing.
struct PaintPhaseBreakdown {
    double shell_ms = 0.0;
    double text_build_ms = 0.0;
    double background_ms = 0.0;
    double overlay_ms = 0.0;
    double text_draw_ms = 0.0;
    double composition_ms = 0.0;
    double cursor_ms = 0.0;
    double scrollbar_ms = 0.0;
    double present_ms = 0.0;
    double gdi_text_ms = 0.0;
    double fallback_ms = 0.0;
    double total_ms = 0.0;
    // P3-06b-2 audit counters. Always present so test and production layouts
    // agree; only the test-hook paint path updates them.
    unsigned text_runs = 0;
    unsigned text_glyphs = 0;
    unsigned text_backgrounds = 0;
    unsigned text_decorations = 0;
    unsigned text_tofu_boxes = 0;
    unsigned brush_binds = 0;
    unsigned text_blank_cells = 0;
    unsigned text_non_blank_cells = 0;
};

// Minimal product window shell. P1-02b owns native frame, sizing, minimum
// track size and placeholder layout; P1-02c adds the native menu and commands;
// P1-02d refreshes system DPI on WM_SETTINGCHANGE; P1-03a-D connects the D2D
// software target with the existing GDI text fallback; P1-03b adds the fixed
// cell grid, static cursor placeholder and row-level invalidation; P1-04b-3
// paints a static D2D text sample while leaving the GDI path cursor-only;
// P1-04c-2 repaints the block-cursor cell with the cursor text colour;
// P1-04c-3 paints semi-transparent selection spans under the text layer;
// P1-04d-1 adds the menu-driven runtime font size and rebuild path;
// P1-04d-2 raises a one-time missing-glyph prompt for Powerline PUA cells.
// P1-06a a-3 replaces the static body with a terminal ScreenSnapshot when one
// is published; the static sample remains the no-snapshot fallback.
// P1-06b b-3 adds the single-session worker seam: notifications only wake the
// UI, frames are gated by generation/grid, and WM_CLOSE stops the worker before
// the HWND is destroyed. P2-01a-2 moves the observer to SessionTab so the
// wake-up carries a stable tab id.
class AppWindow final {
public:
    explicit AppWindow(HINSTANCE instance);
    // Deterministic DPI for window geometry tests/probes; production uses
    // QuerySystem through the single-argument constructor. Setting
    // enable_d2d=false exercises the GDI fallback path. P1-07b-4 accepts an
    // optional UI-thread clipboard; production injects Win32Clipboard while a
    // null implementation makes copy fail visibly in deterministic tests.
    AppWindow(HINSTANCE instance, win32::DpiMetrics dpi, bool enable_d2d = true,
              std::unique_ptr<Clipboard> clipboard = nullptr,
              std::unique_ptr<ImeBackend> ime = nullptr);
    ~AppWindow();

    AppWindow(const AppWindow&) = delete;
    AppWindow& operator=(const AppWindow&) = delete;

    bool Create(int show_command);
    // Startup entry: open a session tab and show the connection dialog
    // immediately. When the user cancels, *canceled is true and the caller
    // exits the process instead of leaving an empty terminal window behind.
    bool PromptInitialConnection(bool* canceled,
                                 std::wstring initial_notice = {}) noexcept;
    // PuTTY/WinSCP startup entry: show the connection dialog prefilled from
    // initial_draft. focus_password places initial focus on the password field
    // (for password auth); on cancel *canceled is true and no empty tab is
    // created. When accepted, the same provisional-tab contract as
    // StartNewSessionFromDraft applies. error_message receives a user-facing
    // failure text on non-canceled failure when non-null.
    bool PromptInitialConnectionWithDraft(ConnectionDraft initial_draft,
                                          bool focus_password,
                                          bool* canceled = nullptr,
                                          std::wstring* error_message = nullptr,
                                          std::wstring initial_notice = {}) noexcept;
    // Non-modal shared entry: builds the SSH config from an in-memory draft,
    // starts a provisional worker and publishes the new tab only after Start()
    // succeeds. Dialog and automatic startup callers use this path so failures
    // never leave an empty tab behind. The draft (including its secrets) is
    // consumed and cleared on every return path. error_message receives a
    // user-facing failure text when non-null.
    bool StartNewSessionFromDraft(ConnectionDraft draft,
                                  std::wstring* error_message = nullptr) noexcept;
    // RC-06-6a: shared publish path for direct in-memory duplicate/redial.
    bool StartNewSessionFromConfig(ssh::SshSessionConfig config,
                                   std::wstring* error_message = nullptr) noexcept;
    int RunMessageLoop();
    // SUT-31: a font-chain startup failure must be actionable, not a generic
    // window-creation error. Empty when Create has not failed on startup.
    const wchar_t* startup_error() const noexcept { return startup_error_; }

    HWND hwnd() const noexcept { return hwnd_; }
    HMENU menu() const noexcept { return menu_; }
    const ShellLayout& layout() const noexcept { return layout_; }
    bool d2d_ready() const noexcept { return renderer_.ready(); }
    render::RendererState renderer_state() const noexcept { return renderer_.state(); }
    unsigned grid_columns() const noexcept { return grid_layout_.columns; }
    unsigned grid_rows() const noexcept { return grid_layout_.rows; }
    unsigned grid_cell_width() const noexcept { return grid_layout_.cell_width; }
    unsigned grid_cell_height() const noexcept { return grid_layout_.cell_height; }
    unsigned grid_origin_x() const noexcept {
        return static_cast<unsigned>(grid_layout_.origin_x);
    }
    unsigned grid_origin_y() const noexcept {
        return static_cast<unsigned>(grid_layout_.origin_y);
    }
    bool grid_valid() const noexcept { return grid_layout_.valid; }
    bool text_chain_ready() const noexcept { return text_chain_.ready(); }
    const render::FontChainStatus& text_chain_status() const noexcept {
        return text_chain_.status();
    }
    unsigned cursor_row() const noexcept { return Session().cursor.row; }
    unsigned cursor_column() const noexcept { return Session().cursor.col; }
    bool cursor_visible() const noexcept { return Session().cursor.visible; }
    bool grid_row_dirty(unsigned row) const noexcept { return grid_damage_.IsRowDirty(row); }
    unsigned grid_dirty_row_count() const noexcept { return grid_damage_.dirty_row_count(); }
    bool grid_damage_valid() const noexcept { return grid_damage_valid_; }
    bool SetCursorCell(unsigned row, unsigned col);
    // P1-06a a-3: consume an already constructed terminal snapshot. The
    // snapshot must match the current grid; a mismatch leaves the previous
    // frame and cursor untouched. The window never retains a ScreenModel.
    bool SetScreenSnapshot(const terminal::ScreenSnapshot& snapshot,
                           terminal::TerminalError* error = nullptr) noexcept;

    // P2-01a-3: a successful start appends a new SessionTab, makes it active and
    // hands the worker to that tab. StartSession must run on the UI thread after
    // Create; connection/authentication failures are asynchronous and surface
    // through status text, while false means the worker could not be launched.
    bool StartSession(ssh::SshSessionConfig config,
                      session::SessionError* error = nullptr);
    bool session_active() const noexcept { return Session().worker != nullptr; }

    // P2-01a-4: test seam type. Kept unconditional so the AppWindow object has
    // the same layout in test and production translation units; the factory is
    // only set by tests and is null in production.
    using SessionWorkerFactoryForTesting = std::unique_ptr<session::SessionWorker> (*)(
        ssh::SshSessionConfig config, session::SessionObserver* observer);
    // P2-02b-1: replace only the modal dialog. The production entry still owns
    // tab creation, draft validation, worker creation and failure rollback.
    using ConnectionDialogFactoryForTesting = ConnectionDialogResult (*)(
        HWND owner, ConnectionDraft* draft);
    // P2-03a-2b: replace only the native host-key confirmation. Returning true
    // means "trust and connect"; the worker still waits for the answer through
    // HostKeyPromptBroker.
    using HostKeyPromptFactoryForTesting = bool (*)(
        HWND owner, const ssh::HostKeyInfo& host_key);

#ifdef SUTTY_D2D_TEST_HOOKS
    // P1-07b-4: inspect the registered copy accelerator without dispatching a
    // synthetic key through the production message loop.
    HACCEL accelerator_for_testing() const noexcept { return accelerator_; }
    // AUD-24: exercise the message loop accelerator gate with a fabricated
    // message without entering the blocking GetMessage loop.
    bool TranslateAcceleratorForTesting(MSG* message) {
        return TranslateAcceleratorMessage(message);
    }
    // Test-only: lets the window-level recovery test drive the owned renderer
    // into kUnavailable and observe the event-driven recovery.
    render::D2DRenderer& renderer_for_testing() noexcept { return renderer_; }
    // SUT-22/SUT-23: inspect the owned font and the brush cache without
    // exposing either handle for mutation.
    HFONT text_font_for_testing() const noexcept { return text_font_; }
    int brush_cache_count_for_testing() const noexcept;
    // Paints the GDI shell/grid into a caller-supplied DC so the brush cache can
    // be exercised without depending on WM_PAINT delivery.
    void layout_for_testing();
    void paint_gdi_for_testing(HDC dc);
    // P3-06a-1: mark one or more rows dirty and invalidate only those rows so
    // the performance probe can measure the dirty-row scene without a full
    // window invalidation.
    bool mark_dirty_rows_for_testing(unsigned first_row, unsigned last_row) noexcept;
    PaintPhaseBreakdown last_paint_phase_breakdown_for_testing() const noexcept {
        return last_paint_phase_breakdown_;
    }
    // SUT-26: proves one settings change produces at most one layout pass.
    unsigned layout_count_for_testing() const noexcept { return layout_count_; }
    // P2-4: observe the paint retry state without exposing the timer handle.
    unsigned paint_retry_count_for_testing() const noexcept {
        return paint_retry_count_;
    }
    unsigned paint_retry_delay_for_testing() const noexcept {
        return paint_retry_delay_ms_;
    }
    bool paint_retry_timer_active_for_testing() const noexcept {
        return paint_retry_timer_active_;
    }
    // P3-05: system high-contrast is a process-wide setting. The test seam
    // proves the palette contract without mutating the developer's desktop,
    // while production refreshes the same flag on WM_SETTINGCHANGE.
    bool high_contrast_enabled_for_testing() const noexcept;
    void set_high_contrast_for_testing(bool enabled) noexcept;
    COLORREF high_contrast_canvas_for_testing() const noexcept;
    COLORREF high_contrast_default_ink_for_testing() const noexcept;
    COLORREF high_contrast_tab_for_testing() const noexcept;
    COLORREF high_contrast_status_for_testing() const noexcept;
    // P1-04c-2: block-cursor text is rebuilt with the cursor text colour.
    const render::TextSnapshot& text_snapshot_for_testing() const noexcept {
        return Session().text_snapshot;
    }
    bool has_screen_snapshot_for_testing() const noexcept {
        return Session().has_screen_snapshot;
    }
    // P3-04c-2: expose the last accepted frame's DECSCNM flag without adding
    // renderer state; the contract test owns the ScreenModel layer.
    bool screen_reverse_for_testing() const noexcept {
        return Session().last_frame != nullptr &&
               Session().last_frame->screen.reverse;
    }
    int screen_background_type_for_testing(std::wstring_view needle) const noexcept {
        const auto* frame = Session().last_frame.get();
        if (frame == nullptr) {
            return -1;
        }
        for (const auto& row : frame->screen.lines) {
            std::wstring text;
            std::vector<const sutty::terminal::Cell*> cells;
            for (const auto& cell : row.cells) {
                text += cell.cluster;
                for (unsigned i = 0; i < cell.width_cells; ++i) {
                    cells.push_back(&cell);
                }
            }
            const std::size_t at = text.rfind(needle);
            if (at != std::wstring::npos && at < cells.size()) {
                return static_cast<int>(cells[at]->style.background.type);
            }
        }
        return -2;
    }
    // P3-04c-2 diagnostic: distinguish a global DECSCNM cell from a cell that
    // also carries SGR 7 (the two cancel for default colours).
    int screen_cell_reverse_for_testing(std::wstring_view needle) const noexcept {
        const auto* frame = Session().last_frame.get();
        if (frame == nullptr) {
            return -1;
        }
        for (const auto& row : frame->screen.lines) {
            std::wstring text;
            std::vector<const sutty::terminal::Cell*> cells;
            for (const auto& cell : row.cells) {
                text += cell.cluster;
                for (unsigned i = 0; i < cell.width_cells; ++i) {
                    cells.push_back(&cell);
                }
            }
            const std::size_t at = text.rfind(needle);
            if (at != std::wstring::npos && at < cells.size()) {
                return cells[at]->style.reverse ? 1 : 0;
            }
        }
        return -2;
    }
    // SUT-29 adjacent P2: make the next static-sample rebuild fail once so the
    // WM_SIZE exception boundary can be exercised without changing production
    // object layout.
    void FailNextLayoutRebuildForTesting(bool fail) noexcept;
    // CAND-02/AUD-01b: make the next GDI font-family copy fail once so the
    // DPI rollback and constructor exception-boundary paths can be exercised
    // deterministically. Static so it can be armed before construction.
    static void FailNextGdiFontFamilyCopyForTesting() noexcept;
    win32::DpiMetrics dpi_for_testing() const noexcept { return dpi_; }
    HFONT gdi_grid_font_for_testing() const noexcept { return gdi_grid_font_; }
    void set_text_snapshot_for_testing(render::TextSnapshot snapshot) noexcept {
        Session().text_snapshot = std::move(snapshot);
        Session().has_screen_snapshot = false;
        Session().missing_glyph_prompt = false;
        if (hwnd_ != nullptr) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
    void set_cursor_visible_for_testing(bool visible) noexcept {
        Session().cursor.visible = visible;
        UpdateCursorBlink();
        if (hwnd_ != nullptr) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
    void set_cursor_style_for_testing(bool blink, std::uint8_t shape) noexcept {
        Session().cursor.blink = blink;
        Session().cursor.shape = shape;
        cursor_blink_on_ = true;
        UpdateCursorBlink();
        if (hwnd_ != nullptr) {
            InvalidateCursorCell();
        }
    }
    // F-12: observe the cursor phase and drive the timer without waiting for
    // WM_TIMER, so a pixel test can prove both blink states deterministically.
    bool cursor_blink_timer_active_for_testing() const noexcept {
        return cursor_blink_timer_active_;
    }
    bool cursor_blink_on_for_testing() const noexcept { return cursor_blink_on_; }
    std::uint8_t cursor_shape_for_testing() const noexcept { return Session().cursor.shape; }
    bool AdvanceCursorBlinkForTesting() noexcept;
    // P1-04c-3: visual spans only; no anchor/focus/absolute-row model.
    void set_selection_spans_for_testing(std::vector<SelectionSpan> spans) noexcept {
        selection_spans_ = std::move(spans);
        if (hwnd_ != nullptr) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
    // P1-04c-4: rebuild the font chain with a deliberately style-poor chain so
    // synthetic bold / upright italic can be exercised at the window layer.
    bool set_text_chain_families_for_testing(
        const std::vector<std::wstring>& families) {
        if (!text_chain_.Initialize(families)) {
            return false;
        }
        Session().missing_glyph_prompt = false;
        RebuildCellMetrics();
        if (hwnd_ != nullptr) {
            UpdateLayout(hwnd_);
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return true;
    }
    // P1-04d-1: drive the runtime font-size rebuild and inspect its observable
    // state without exposing a production configuration API.
    float set_font_size_for_testing(float points);
    float font_size_points_for_testing() const noexcept { return font_points_; }
    std::wstring status_text_for_testing() const { return BuildStatusText(); }
    void set_active_tab_connection_for_testing(std::wstring user,
                                               std::wstring host,
                                               std::uint16_t port) {
        Session().connection_user = std::move(user);
        Session().connection_host = std::move(host);
        Session().connection_port = port;
        BindSharedHistoryForPane(&Session());
    }
    // P4-07 P4-2: give any pane (primary or extra) a deterministic display
    // identity so title/status focus routing can be asserted without SSH.
    void set_pane_identity_for_testing(std::uint32_t pane_id,
                                       std::wstring title,
                                       std::wstring user,
                                       std::wstring host,
                                       std::uint16_t port) {
        SessionTab* pane = FindSessionPane(pane_id);
        if (pane == nullptr) {
            return;
        }
        pane->title = std::move(title);
        pane->connection_user = std::move(user);
        pane->connection_host = std::move(host);
        pane->connection_port = port;
        BindSharedHistoryForPane(pane);
    }
    // P1-09a-2: decide the foreground-only startup-failure prompt without
    // creating a modal dialog, and keep the full notification path from
    // blocking a test on MessageBox.
    bool start_failure_prompt_allowed_for_testing(HWND foreground) const noexcept {
        return StartFailurePromptAllowed(foreground);
    }
    void set_start_failure_modal_suppressed_for_testing(bool suppressed) noexcept {
        suppress_modal_for_testing_ = suppressed;
    }
    // P3-03b-2: the multi-line/control-character prompt is a real MessageBoxW
    // in production. Tests answer it through these seams instead of blocking
    // on a modal dialog; the answer defaults to "no" so an unconfigured test
    // fails closed rather than silently pasting.
    void set_paste_confirmation_suppressed_for_testing(bool suppressed) noexcept {
        suppress_paste_confirmation_for_testing_ = suppressed;
    }
    void set_paste_confirmation_answer_for_testing(bool accept) noexcept {
        paste_confirmation_answer_for_testing_ = accept;
    }
    bool paste_cancelled_for_testing() const noexcept {
        return paste_cancelled_;
    }
    bool start_failure_prompted_for_testing() const noexcept {
        return Session().start_failure_prompted;
    }
    bool session_read_only_for_testing() const noexcept {
        return Session().read_only;
    }
    bool session_input_enabled_for_testing() const noexcept {
        return Session().input_enabled;
    }
    bool cursor_visible_for_testing() const noexcept { return Session().cursor.visible; }
    render::GlyphCacheStats glyph_cache_stats_for_testing() const noexcept {
        return text_chain_.glyph_cache_stats();
    }
    unsigned selection_span_count_for_testing() const noexcept {
        return static_cast<unsigned>(selection_spans_.size());
    }
    const std::vector<SelectionSpan>& selection_spans_for_testing() const noexcept {
        return selection_spans_;
    }
    bool has_selection_for_testing() const noexcept {
        return Session().selection.HasSelection();
    }
    unsigned left_click_count_for_testing() const noexcept {
        return left_click_sequence_.count();
    }
    // P3-01d: the search strip is an AppWindow-owned overlay; tests can inspect
    // its open state and geometry without a worker-side search result.
    bool search_visible_for_testing() const noexcept { return search_visible_; }
    std::uint32_t search_pane_id_for_testing() const noexcept {
        return search_pane_id_;
    }
    RECT search_bar_rect_for_testing() const noexcept {
        return layout_.valid ? layout_.search_bar : RECT{};
    }
    const std::wstring& search_query_for_testing() const noexcept {
        return search_query_;
    }
    std::size_t search_caret_for_testing() const noexcept {
        return search_caret_;
    }
    std::size_t search_selection_anchor_for_testing() const noexcept {
        return search_selection_anchor_;
    }
    bool search_match_case_for_testing() const noexcept {
        return search_match_case_;
    }
    RECT search_input_rect_for_testing() const noexcept;
    RECT search_match_case_rect_for_testing() const noexcept;
    RECT search_previous_rect_for_testing() const noexcept;
    RECT search_next_rect_for_testing() const noexcept;
    RECT search_close_rect_for_testing() const noexcept;
    // P3-01e-1: real-session smoke observes the async result and cached spans
    // without exposing the mutable match vector.
    std::size_t search_match_count_for_testing() const noexcept {
        return search_matches_.size();
    }
    std::size_t search_span_count_for_testing() const noexcept {
        return search_spans_.size();
    }
    bool search_pending_for_testing() const noexcept { return search_pending_; }
    void RunSearchRequestForTesting() noexcept { StartSearchRequest(); }
    // R-09: deterministic AppWindow search navigation/result contract checks.
    std::size_t search_current_index_for_testing() const noexcept {
        return search_current_index_;
    }
    std::size_t search_page_offset_for_testing() const noexcept {
        return search_page_offset_;
    }
    std::size_t search_total_matches_for_testing() const noexcept {
        return search_total_matches_;
    }
    const std::wstring& search_error_for_testing() const noexcept {
        return search_error_;
    }
    // R-05: deterministic allocation-failure seams for the two new paint/notify
    // allocation sites.
    void OpenSearchForTesting(std::wstring query);
    void FailNextSearchTextBuildForTesting() noexcept {
        fail_next_search_text_build_for_testing_ = true;
    }
    // R-06: force the UI-side result apply allocation to fail once.
    void FailNextSearchResultApplyForTesting() noexcept {
        fail_next_search_result_apply_for_testing_ = true;
    }
    // AUD-03: force the search query append allocation to fail once.
    void FailNextSearchAppendForTesting() noexcept {
        fail_next_search_append_for_testing_ = true;
    }
    // R-01: run the same mailbox drain used by the fallback timer without
    // waiting for a real 500 ms tick.
    void PollSessionMailboxForTesting() noexcept;
    // R-02: the reveal request id must be zero once the search is closed.
    std::uint64_t search_reveal_request_id_for_testing() const noexcept {
        return search_reveal_request_id_;
    }
    void PromptStartFailureForTesting(const session::SessionStatus& status);
    bool selection_drag_active_for_testing() const noexcept {
        return Session().selection_drag_active;
    }
    terminal::TextPoint selection_anchor_for_testing() const noexcept {
        return Session().selection.anchor();
    }
    terminal::TextPoint selection_focus_for_testing() const noexcept {
        return Session().selection.focus();
    }
    bool missing_glyph_prompt_for_testing() const noexcept {
        return Session().missing_glyph_prompt;
    }
    // P1-06b b-3: inject a deterministic worker and observe the UI-side gate,
    // input retry and close state without a real SSH connection. P2-01a-2
    // returns the active tab observer; calling it lazily creates the test tab.
    session::SessionObserver* session_observer_for_testing() noexcept;
    // P2-01a-4: verify the production StartSession path without SSH. The factory
    // receives the same observer pointer that would go to CreateSessionWorker.
    void SetSessionWorkerFactoryForTesting(
        SessionWorkerFactoryForTesting factory) noexcept {
        worker_factory_for_testing_ = factory;
    }
    // P2-02b-1: tests use this to keep the `+` path synchronous and inspect
    // cancel/failure/validation outcomes without entering a modal loop.
    void SetConnectionDialogFactoryForTesting(
        ConnectionDialogFactoryForTesting factory) noexcept {
        connection_dialog_factory_for_testing_ = factory;
    }
    // P2-03a-2b: inspect the shared prompt gate without entering a modal loop.
    void SetHostKeyPromptFactoryForTesting(
        HostKeyPromptFactoryForTesting factory) noexcept {
        host_key_prompt_factory_for_testing_ = factory;
    }
    std::size_t host_key_prompt_count_for_testing() const noexcept {
        return host_key_prompts_.prompt_count_for_testing();
    }
    std::size_t host_key_trust_size_for_testing() const noexcept {
        return host_key_prompts_.trust_size_for_testing();
    }
    bool host_key_prompt_pending_for_testing() const noexcept {
        return host_key_prompts_.HasPending();
    }
    void CancelAllHostKeyPromptsForTesting() noexcept {
        host_key_prompts_.CancelAll();
    }
    void FailNextHostKeyPendingInfoCopyForTesting() noexcept {
        sutty::FailNextHostKeyPendingInfoCopyForTesting();
    }
    bool SetScreenSnapshotForPaneForTesting(
        std::uint32_t pane_id, const terminal::ScreenSnapshot& snapshot,
        terminal::TerminalError* error = nullptr) noexcept {
        SessionTab* pane = const_cast<SessionTab*>(session_pane_for_testing(pane_id));
        const render::GridLayout* grid = GridForPane(pane);
        return pane != nullptr && grid != nullptr &&
               SetScreenSnapshotForPane(pane, *grid, snapshot, error);
    }
    std::vector<std::uint64_t> pane_visible_line_ids_for_testing(
        std::uint32_t pane_id) const {
        const SessionTab* pane = session_pane_for_testing(pane_id);
        return pane != nullptr ? pane->visible_line_ids
                               : std::vector<std::uint64_t>{};
    }
    std::size_t host_key_prompt_deferred_count_for_testing() const noexcept {
        return deferred_host_key_prompts_.size();
    }
    // Create/replace the active test-only tab and return its stable identity.
    SessionTab& PrepareSessionTabForTesting(std::uint32_t id) noexcept;
    bool ActivateSessionTabForTesting(std::uint32_t id) noexcept;
    bool session_read_only_for_tab_testing(std::uint32_t id) const noexcept;
    bool session_input_enabled_for_tab_testing(std::uint32_t id) const noexcept;
    session::SessionStatus session_status_for_tab_testing(
        std::uint32_t id) const;
    std::uint32_t active_tab_id_for_testing() const noexcept;
    // CAND-05: the active tab reference must stay non-null even after the last
    // tab closes. Returning the address (rather than dereferencing a member)
    // makes the null-reference regression observable.
    const SessionTab* session_object_for_testing() const noexcept {
        return &Session();
    }
    // CAND-05 injection: reproduce the post-allocation-failure state where
    // Create() has no active tab but the window object is still alive.
    void ClearActiveSessionForTesting() noexcept;
    HWND session_notify_target_for_testing(std::uint32_t id) const noexcept;
    // P2-01b-1: inspect the tab-strip geometry and hit test. P2-01b-2 wires
    // the same hit test to production click activation.
    RECT tab_strip_rect_for_testing() const noexcept;
    RECT tab_rect_for_testing(std::uint32_t id) const noexcept;
    std::wstring tab_title_for_testing(std::uint32_t id) const;
    std::uint32_t tab_at_point_for_testing(int x, int y) const noexcept;
    // P2-01b-3: tab lifecycle seams. The production close path is also
    // exercised through the painted +/x hit rectangles.
    unsigned session_tab_count_for_testing() const noexcept;
    bool session_tab_closing_for_testing(std::uint32_t id) const noexcept;
    bool NewSessionTabForTesting() noexcept;
    bool RequestCloseSessionTabForTesting(std::uint32_t id) noexcept;
    // AUD-09: drive the production confirm=true path; the action seam runs
    // where the confirmation MessageBoxW would pump thread messages.
    bool RequestCloseSessionTabWithConfirmForTesting(std::uint32_t id) noexcept;
    void SetCloseConfirmationActionForTesting(
        std::function<void()> action) noexcept {
        close_confirmation_action_for_testing_ = std::move(action);
    }
    // P2-06c-1: count only tabs that still own a worker, including
    // read-only/failed/closing tabs until removal. Blank tabs do not count.
    std::size_t live_session_count_for_testing() const noexcept;
    // P2-01b-5b overflow remains available for blank tabs. P2-06c-1 adds the
    // independent live-worker cap to this control.
    bool tab_new_enabled_for_testing() const noexcept;
    // Exercise scroll/overflow geometry beyond the product eight-tab cap.
    // Production never calls this; zero restores the product limit.
    void SetTabLimitForTesting(std::size_t limit) noexcept;
    RECT tab_new_rect_for_testing() const noexcept;
    // P2-01b-5b: inspect overflow without exposing the scroll cursor itself.
    bool tab_strip_overflow_for_testing() const noexcept;
    std::size_t tab_strip_scroll_for_testing() const noexcept;
    std::size_t tab_strip_scroll_max_for_testing() const noexcept;
    RECT tab_scroll_button_rect_for_testing(bool right) const noexcept;
    RECT tab_close_rect_for_testing(std::uint32_t id) const noexcept;
    bool tab_close_confirmation_required_for_testing(
        std::uint32_t id) const noexcept;
    // P2-01b-4a: inspect the tab context-menu routing without entering the
    // native menu loop. The suppressed flag records the target and leaves
    // command execution to the direct test seams below.
    void set_tab_context_menu_suppressed_for_testing(bool suppress) noexcept {
        tab_context_menu_suppressed_for_testing_ = suppress;
    }
    std::uint32_t tab_context_target_for_testing() const noexcept {
        return tab_context_target_for_testing_;
    }
    unsigned tab_context_open_count_for_testing() const noexcept {
        return tab_context_open_count_for_testing_;
    }
    // P2-06c-1: record the enabled state of "新建标签" even when the native
    // menu loop is suppressed by the routing tests above.
    bool tab_context_new_enabled_for_testing() const noexcept {
        return tab_context_new_enabled_for_testing_;
    }
    bool CloseOtherSessionTabsForTesting(std::uint32_t keep_id) noexcept;
    bool CloseSessionTabsRightOfForTesting(std::uint32_t id) noexcept;
    void AdoptSessionWorkerForTesting(
        std::unique_ptr<session::SessionWorker> worker) noexcept;
    // P4-07 P1-2: split-pane runtime seams. SplitPaneForTesting adds a real
    // SessionTab pane to the tab's TabGroup/PaneTree; focus_new_pane mirrors
    // the production split rule while tests may keep the primary pane focused
    // to exercise background-pane isolation within the active tab.
    SessionTab* SplitPaneForTesting(std::uint32_t tab_id,
                                    std::uint32_t new_pane_id,
                                    SplitDirection direction,
                                    bool focus_new_pane) noexcept;
    bool AdoptSessionWorkerOnPaneForTesting(
        std::uint32_t pane_id,
        std::unique_ptr<session::SessionWorker> worker) noexcept;
    session::SessionObserver* pane_observer_for_testing(
        std::uint32_t pane_id) noexcept;
    HWND pane_notify_target_for_testing(std::uint32_t pane_id) const noexcept;
    const SessionTab* session_pane_for_testing(
        std::uint32_t pane_id) const noexcept {
        return FindSessionPane(pane_id);
    }
    std::size_t pane_count_for_tab_for_testing(std::uint32_t tab_id) const noexcept;
    std::uint32_t focused_pane_id_for_tab_for_testing(
        std::uint32_t tab_id) const noexcept;
    std::uint32_t pane_owner_tab_id_for_testing(
        std::uint32_t pane_id) const noexcept;
    // P4-07 P2-1: inspect the computed per-pane geometry and dividers.
    RECT pane_rect_for_testing(std::uint32_t tab_id,
                               std::uint32_t pane_id) const noexcept;
    render::GridLayout pane_grid_for_testing(
        std::uint32_t tab_id, std::uint32_t pane_id) const noexcept;
    std::size_t pane_divider_count_for_testing(
        std::uint32_t tab_id) const noexcept;
    // Command-history popup observation seams. These report effective popup
    // state after focus/search/alt-screen guards, not just the cached flag.
    bool history_popup_visible_for_testing() const noexcept;
    bool history_path_cache_valid_for_testing() const noexcept {
        return history_path_cache_valid_;
    }
    bool history_popup_auto_show_for_testing() const noexcept {
        return history_popup_auto_show_;
    }
    bool alternate_scroll_wheel_enabled_for_testing() const noexcept {
        return alternate_scroll_wheel_enabled_;
    }
    std::size_t history_popup_count_for_testing() const noexcept;
    std::size_t history_popup_selected_for_testing() const noexcept;
    std::vector<std::wstring> history_popup_matches_for_testing() const;
    std::wstring history_popup_header_for_testing() const;
    RECT history_popup_rect_for_testing() const noexcept;
    RECT history_popup_row_rect_for_testing(
        std::size_t item_index) const noexcept;
    RECT pane_divider_rect_for_testing(std::uint32_t tab_id,
                                       std::size_t index) const noexcept;
    bool pane_divider_drag_active_for_testing() const noexcept {
        return divider_drag_active_;
    }
    bool pane_maximized_for_testing() const noexcept;
    std::uint32_t pane_maximized_pane_id_for_testing() const noexcept;
    std::uint32_t active_focused_pane_id_for_testing() const noexcept;
    void set_pane_text_snapshot_for_testing(std::uint32_t pane_id,
                                            render::TextSnapshot snapshot) noexcept;
    void set_pane_cursor_for_testing(std::uint32_t pane_id, unsigned row,
                                     unsigned col, bool visible, bool blink,
                                     std::uint8_t shape) noexcept;
    void set_pane_selection_line_for_testing(std::uint32_t pane_id,
                                             std::uint64_t line_id,
                                             unsigned first_column,
                                             unsigned last_column) noexcept;
    void set_pane_missing_glyph_prompt_for_testing(std::uint32_t pane_id,
                                                   bool prompt) noexcept;
    void set_pane_scroll_for_testing(std::uint32_t pane_id, int max_offset,
                                     int target_offset,
                                     bool alt_screen) noexcept;
    app::ScrollbarGeometry scrollbar_geometry_for_pane_for_testing(
        std::uint32_t pane_id) const noexcept;
    bool has_received_screen_snapshot_for_testing() const noexcept {
        return Session().has_received_screen_snapshot;
    }
    bool session_stop_pending_for_testing() const noexcept {
        return Session().stop_pending;
    }
    // P3-2/SUT-36: force the next retry timer arm to fail and observe whether
    // pending input is still presented as successfully scheduled.
    void FailNextInputRetryTimerForTesting() noexcept;
    bool input_retry_timer_active_for_testing() const noexcept {
        return Session().input_retry_timer_active;
    }
    // AUD-48: force the next mailbox drain timer arm to fail.
    void FailNextSessionDrainTimerForTesting() noexcept;
    // FULL-04: force the next last-tab WM_CLOSE post to fail.
    void FailNextWindowClosePostForTesting() noexcept;
    bool session_drain_timer_active_for_testing() const noexcept {
        return session_drain_timer_active_;
    }
    bool session_drain_timer_failed_for_testing() const noexcept {
        return session_drain_timer_failed_;
    }
    // AUD-46: observe and drive selection drag edge auto-scroll.
    bool selection_auto_scroll_active_for_testing() const noexcept {
        return selection_auto_scroll_timer_active_;
    }
    void StepSelectionAutoScrollForTesting() noexcept {
        StepSelectionAutoScroll();
    }
    void PollCloseTimerForTesting() noexcept {
        PollCloseTimer(hwnd_);
    }
    // AUD-11/12: window-level timer ownership, independent of the active tab.
    bool session_stop_timer_active_for_testing() const noexcept {
        return session_close_timer_active_;
    }
    bool session_input_retry_timer_active_for_testing() const noexcept {
        return input_retry_timer_active_;
    }
    const std::string& pending_input_for_testing() const noexcept {
        return Session().pending_input;
    }
    // P1-08a: observe the local composition state without exposing the
    // backend or the IME string outside the test seam.
    bool ime_active_for_testing() const noexcept { return ime_active_; }
    bool ime_result_pending_for_testing() const noexcept {
        return ime_result_pending_;
    }
    std::uint64_t ime_generation_for_testing() const noexcept {
        return ime_generation_;
    }
    const std::wstring& ime_text_for_testing() const noexcept {
        return ime_text_;
    }
    // P1-08b: the overlay layout is pure local state; tests can inspect its
    // cells and caret without painting or reading pixels.
    const CompositionLayout& ime_layout_for_testing() const noexcept {
        return ime_layout_;
    }
    unsigned ime_anchor_row_for_testing() const noexcept {
        return ime_anchor_row_;
    }
    unsigned ime_anchor_column_for_testing() const noexcept {
        return ime_anchor_column_;
    }
    std::size_t ime_caret_for_testing() const noexcept { return ime_caret_; }
    unsigned ime_char_count_for_testing() const noexcept {
        return ime_char_count_;
    }
    bool ime_composition_window_failed_for_testing() const noexcept {
        return ime_composition_window_failed_;
    }
    bool ime_candidate_window_failed_for_testing() const noexcept {
        return ime_candidate_window_failed_;
    }
    // P1-06b b-4: observe the pty grid accepted by the worker and the newest
    // frame generation applied by the UI-side gate.
    unsigned session_grid_columns_for_testing() const noexcept {
        return Session().grid_columns;
    }
    unsigned session_grid_rows_for_testing() const noexcept {
        return Session().grid_rows;
    }
    std::uint64_t session_frame_generation_for_testing() const noexcept {
        return Session().frame_gate.last_generation();
    }
    // P1-07a-2: observe the consumed scroll range and the UI's latest target.
    int scroll_max_offset_for_testing() const noexcept {
        return Session().scroll_max_offset;
    }
    int scroll_target_offset_for_testing() const noexcept {
        return Session().scroll_target_offset;
    }
    bool scroll_target_pending_for_testing() const noexcept {
        return Session().scroll_target_pending;
    }
    app::ScrollbarGeometry scrollbar_geometry_for_testing() const noexcept {
        return CurrentScrollbarGeometry();
    }
    bool scrollbar_drag_active_for_testing() const noexcept {
        return Session().scrollbar_drag_active;
    }
    // Visual-test seam: set the accepted range/offset without a live worker so
    // the D2D track/thumb can be captured. Production state still comes from
    // FrameSnapshot and PostScroll.
    void set_scroll_state_for_testing(
        int max_offset,
        int target_offset,
        bool alt_screen = false) noexcept {
        Session().scroll_max_offset = max_offset > 0 ? max_offset : 0;
        Session().scroll_target_offset = target_offset < 0 ? 0 : target_offset;
        if (Session().scroll_target_offset > Session().scroll_max_offset) {
            Session().scroll_target_offset = Session().scroll_max_offset;
        }
        Session().alt_screen = alt_screen;
        Session().wheel_remainder = 0;
        Session().scroll_target_pending = false;
        Session().scroll_request_in_flight = false;
        Session().scrollbar_drag_active = false;
        Session().scrollbar_drag_grab_px = 0;
        Session().scrollbar_drag_button_up = 0;
        if (hwnd_ != nullptr) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
    // Deterministic modifier state for WM_KEYDOWN tests; production reads the
    // thread keyboard state through GetKeyState().
    void SetSessionModifiersForTesting(bool shift, bool control,
                                       bool alt = false) noexcept {
        Session().modifiers_forced = true;
        Session().shift_forced = shift;
        Session().control_forced = control;
        Session().alt_forced = alt;
    }
    void ClearSessionModifiersForTesting() noexcept {
        Session().modifiers_forced = false;
        Session().alt_forced = false;
    }
    // RC-05-2: deterministic tmux mode/probe observation seams.
    bool tmux_compat_enabled_for_pane_for_testing(
        std::uint32_t pane_id) const noexcept;
    bool tmux_probe_has_result_for_pane_for_testing(
        std::uint32_t pane_id) const noexcept;
    std::string tmux_probe_pane_id_for_pane_for_testing(
        std::uint32_t pane_id) const;
    bool tmux_probe_timer_active_for_testing() const noexcept {
        return tmux_probe_timer_active_;
    }
    bool tmux_submit_probe_timer_active_for_testing() const noexcept {
        return tmux_submit_probe_timer_active_;
    }
    void FireTmuxSubmitProbeTimerForTesting() noexcept {
        OnTmuxSubmitProbeTimerFired();
    }
    bool tmux_shell_assist_allowed_for_testing() const noexcept;
    bool tmux_auto_detect_hint_for_pane_for_testing(
        std::uint32_t pane_id) const noexcept;
    bool tmux_auto_detect_pending_for_pane_for_testing(
        std::uint32_t pane_id) const noexcept;
    bool tmux_compat_menu_enabled_for_testing() const noexcept {
        return MenuCommandEnabled(CommandId::kSessionTmuxCompat);
    }
    bool tmux_compat_menu_checked_for_testing() const noexcept {
        return TmuxCompatCheckedForFocusedPane();
    }
    void PollTmuxProbeForTesting() noexcept { PollTmuxProbe(hwnd_); }
    void SetTmuxProbeClockForTesting(ULONGLONG now_ms) noexcept {
        tmux_clock_forced_ = true;
        tmux_clock_ms_ = now_ms;
    }
    void ClearTmuxProbeClockForTesting() noexcept {
        tmux_clock_forced_ = false;
        tmux_clock_ms_ = 0;
    }
#endif

private:
    struct TabPaneSet;
    // P4-07 P2-2: one visible pane viewport for the active tab.
    struct PaneRenderView {
        SessionTab* pane = nullptr;
        const render::GridLayout* grid = nullptr;
        RECT clip{};
        bool focused = false;
        bool primary = false;
    };
    // The active tab is always present after Create() succeeds. Session()
    // centralizes the AppWindow -> SessionTab field migration.
    SessionTab& Session() noexcept;
    const SessionTab& Session() const noexcept;

    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    void UpdateLayout(HWND hwnd);
    void UpdateGridLayout();
    // P4-07 P2-1: per-tab pane geometry and active-tab worker resize fan-out.
    unsigned LayoutCellWidth() const noexcept;
    unsigned LayoutCellHeight() const noexcept;
    bool RebuildPaneLayoutForSet(TabPaneSet* set,
                                 unsigned cell_width,
                                 unsigned cell_height);
    void RebuildAllPaneLayouts(unsigned cell_width, unsigned cell_height);
    void RefreshActivePaneGridFromLayout() noexcept;
    // P4-07 P3-3: global reflow keeps per-pane view state aligned with each
    // pane's own grid and clears stale glyph prompts across hidden panes too.
    bool PaneViewMatchesGrid(const SessionTab& pane,
                             const render::GridLayout& grid) const noexcept;
    void ClampPaneCursorToGrid(SessionTab* pane,
                               const render::GridLayout& grid) noexcept;
    void ClearPaneTextSnapshotForPendingFrame(SessionTab* pane) noexcept;
    void ClearActivePaneSelections() noexcept;
    void ClearAllPaneMissingGlyphPrompts() noexcept;
    const PaneLayout* ActivePaneLayout() const noexcept;
    SessionTab* FocusedSessionPane() noexcept;
    const SessionTab* FocusedSessionPane() const noexcept;
    const SessionTab* TabFocusPane(const SessionTab& tab) const noexcept;
    SessionTab* SearchTargetPane() noexcept;
    const SessionTab* SearchTargetPane() const noexcept;
    // P4-07 P3-1: focus transfer between panes of the active tab. Returns false
    // when the pane does not belong to the active tab or is already focused.
    bool SetFocusedPane(std::uint32_t pane_id) noexcept;
    SessionTab* PaneAtClientPoint(int x, int y) noexcept;
    std::uint32_t ActiveFocusedPaneId() const noexcept;
    const render::GridLayout* GridForPane(const SessionTab* pane) const noexcept;
    unsigned CollectActivePaneViews(PaneRenderView* views,
                                    unsigned capacity) const noexcept;
    app::ScrollbarGeometry ScrollbarGeometryForPane(
        const SessionTab& pane, const render::GridLayout& grid) const noexcept;
    std::vector<SelectionSpan> BuildSelectionSpansForPane(
        const SessionTab& pane, const render::GridLayout& grid) const;
    bool AnyActivePaneMissingGlyph() const noexcept;
    // SUT-29 adjacent P2: WM_SIZE allocation failure falls back to an empty,
    // invalid grid instead of unwinding through the window procedure.
    void ResetLayoutAfterFailure() noexcept;
    void ClampCursorToGrid();
    void InvalidateGridRows();
    void InvalidateShellTextAreas();
    void SyncRendererSize(HWND hwnd);
    void RecoverD2D(HWND hwnd);
    // P1-06b b-3/F-06: pty geometry follows the current grid. The gate is
    // reset only after PostResize accepts (queues) the geometry, so an
    // old-size frame can never win. A later local ScreenModel resize failure
    // is terminal in the worker, so this gate never waits forever on a frame
    // the worker cannot produce.
    void SyncSessionGrid(HWND hwnd);
    void HandleSessionNotification(HWND hwnd,
                                   session::SessionNotification notification,
                                   std::uint32_t tab_id);
    // R-01: the worker can publish a frame/status/search result after its
    // PostMessage wake-up failed. This low-frequency drain closes that gap
    // without relying on a future output event.
    void PollSessionMailbox(HWND hwnd) noexcept;
    // P2-02b-2: a background tab still owns its terminal state. Update only
    // that tab's read-only/input flags; never touch the active view or UI.
    // Returns true when the pane reached a clean remote exit and the caller
    // should close that pane (or its tab when it is the last pane).
    bool UpdateBackgroundSessionStatus(SessionTab* tab) noexcept;
    void DrainSessionFrame();
    // P4-07 P3-1: active-tab extra panes receive frames and status through
    // their own pane path without stealing focus or touching the primary grid.
    void DrainSessionFrameForPane(SessionTab* pane);
    bool SetScreenSnapshotForPane(
        SessionTab* pane, const render::GridLayout& grid,
        const terminal::ScreenSnapshot& snapshot,
        terminal::TerminalError* error = nullptr) noexcept;
    void HandleActiveExtraPaneNotification(
        HWND hwnd, session::SessionNotification notification,
        SessionTab* pane);
    void HandleSessionChar(wchar_t codepoint);
    bool HandleSessionKeyDown(WPARAM key);
    // Command-history popup: tracks the current typed line per focused pane,
    // filters newest-first history using normalized contiguous matching, and
    // paints a non-focusable overlay inside the focused pane. On an empty line
    // plain Up/Down recall complete history entries directly through the normal
    // input path (keeping local line tracking in sync); the filter popup stays
    // for non-empty tracked input.
    void CancelHistoryPopup() noexcept;
    void HideHistoryPopup() noexcept;
    void ClearCdPredictionForPane(SessionTab* pane) noexcept;
    void InvalidateHistoryPathCache() noexcept;
    void InvalidateHistoryPathCacheForPane(const SessionTab* pane) noexcept;
    void EnsureCdDirectoryQueryForPane(
        SessionTab* pane, const app::CdPathParseResult& parse) noexcept;
    void HandleCdDirectoryReadyForPane(SessionTab* pane) noexcept;
    bool HistoryPopupHasPathItems() const noexcept;
    std::wstring BuildHistoryPopupHeader() const;
    bool BuildCdParseForPane(SessionTab* pane, std::wstring_view line,
                             std::size_t cursor_codepoint_index,
                             app::CdPathParseResult* parse) const noexcept;
    void ShowCommandSuggestionsForFocusedPane();
    void ToggleHistoryPopupAutoShow();
    void ToggleAlternateScrollWheel();
    void ResetHistoryRecall() noexcept;
    bool HistoryRecallActiveForPane(const SessionTab* pane) const noexcept;
    void RefreshHistoryRecallForPane(SessionTab* pane) noexcept;
    bool ApplyHistoryRecallLine(SessionTab* pane, std::wstring_view command);
    bool QueueHistoryLineReplacement(SessionTab* pane,
                                     const std::string& encoded);
    void RefreshHistoryStateAfterLineEdit(SessionTab* pane) noexcept;
    void SyncHistoryPopupForPane(SessionTab* pane) noexcept;
    void TrackSessionHistoryText(SessionTab* pane,
                                 std::wstring_view text) noexcept;
    // RC-05-2: per-pane tmux compatibility mode, read-only probe scheduling
    // and the frozen allow_shell_assist gate.
    ULONGLONG TmuxProbeNowMs() const noexcept;
    bool TmuxProbeEligibleForPane(const SessionTab& pane) const noexcept;
    bool TmuxAutoDetectEligibleForPane(const SessionTab& pane) const noexcept;
    void StartTmuxAutoDetectForFocusedPane() noexcept;
    bool TmuxShellAssistAllowedForPane(
        const SessionTab& pane) const noexcept;
    void ClearTmuxProbeStateForPane(SessionTab* pane) noexcept;
    void StopTmuxProbeTimer(HWND hwnd) noexcept;
    void StopTmuxSubmitProbeTimer() noexcept;
    void ScheduleTmuxSubmitProbeForPane(SessionTab* pane) noexcept;
    void OnTmuxSubmitProbeTimerFired() noexcept;
    void InvalidateTmuxShellAssistForPane(SessionTab* pane) noexcept;
    void RequestTmuxStateProbeForFocusedPane() noexcept;
    void RefreshTmuxProbeScheduling(HWND hwnd, bool probe_now) noexcept;
    void PollTmuxProbe(HWND hwnd) noexcept;
    void HandleTmuxStateReadyForPane(SessionTab* pane) noexcept;
    bool CanToggleTmuxCompatForFocusedPane() const noexcept;
    void ToggleTmuxCompatForFocusedPane(HWND hwnd) noexcept;
    void AppendTmuxCompatStatus(wchar_t* buffer, std::size_t size) const noexcept;
    bool TmuxCompatCheckedForFocusedPane() const noexcept;
    // RC-06-4: tmux alternate-screen pointer paths (Ctrl+left local cursor
    // positioning and local visible-snapshot selection/copy).
    bool TmuxAltScreenForPane(const SessionTab& pane) const noexcept;
    bool TmuxAltPositioningBaseAllowedForPane(
        const SessionTab& pane) const noexcept;
    bool TmuxAltPlainClickPositioningAllowedForPane(
        const SessionTab& pane) const noexcept;
    bool TmuxCtrlClickPositioningAllowedForPane(
        const SessionTab& pane) const noexcept;
    bool BeginTmuxCtrlClickPositioning(int x, int y);
    void ClearTmuxCtrlClickGesture() noexcept;
    void ArmCommandClick(SessionTab* pane, int x, int y,
                         bool bypass_mouse_mode) noexcept;
    // Remote shell history: loaded once when a pane enters kRunning and again
    // after every reconnect; a failed or unsupported query silently degrades
    // to the current-session history.
    void RequestRemoteHistoryForPane(SessionTab* pane) noexcept;
    void ClearRemoteHistoryForPane(SessionTab* pane) noexcept;
    // RC-06-3: bind/unbind this pane's command history to the window-owned
    // in-memory shared store using its connection user/host/port.
    void BindSharedHistoryForPane(SessionTab* pane) noexcept;
    void HandleRemoteHistoryReadyForPane(SessionTab* pane) noexcept;
    bool HistoryPopupActive() const noexcept;
    bool TryHandleHistoryRecallKey(WPARAM key);
    bool HandleHistoryKeyDown(WPARAM key);
    void AcceptHistorySelection();
    struct HistoryPopupLayout {
        RECT rect{};
        RECT header{};
        std::size_t first_row = 0;
        std::size_t visible_rows = 0;
        int pad = 0;
        int row_height = 0;
        int header_height = 0;
    };
    enum class HistoryPopupHit {
        kOutside,
        kChrome,
        kRow,
    };
    bool ComputeHistoryPopupLayout(HistoryPopupLayout* layout) const noexcept;
    RECT HistoryPopupRowRect(const HistoryPopupLayout& layout,
                             std::size_t item_index) const noexcept;
    HistoryPopupHit HitTestHistoryPopup(int x, int y,
                                        HistoryPopupLayout* layout,
                                        std::size_t* item_index) const noexcept;
    bool SelectHistoryPopupIndex(std::size_t index) noexcept;
    bool HandleHistoryPopupMouseDown(HWND hwnd, WPARAM message, int x, int y,
                                     bool double_click) noexcept;
    bool HandleHistoryPopupMouseMove(int x, int y) noexcept;
    bool HandleHistoryPopupWheel(WPARAM wparam, LPARAM lparam) noexcept;
    void DismissHistoryPopup() noexcept;
    void PaintD2DHistoryPopup();
    void PaintGdiHistoryPopupBackground(HDC dc);
    void PaintHistoryPopupText(HDC dc);
    // AUD-25: Alt+letter Meta input is ESC followed by the character as UTF-8.
    void HandleSessionAltChar(wchar_t codepoint);
    // P3-05: Ctrl+Plus/Minus are app shortcuts, not terminal input.
    bool HandleFontShortcut(HWND hwnd, WPARAM key);
    // P3-05: focus-scoped hotkey fallback for IMEs that consume the key before
    // WM_KEYDOWN (observed with Microsoft Pinyin and Ctrl+Minus).
    void RegisterFontHotkeys(HWND hwnd);
    void UnregisterFontHotkeys(HWND hwnd);
    bool HandleFontHotkey(HWND hwnd, int hotkey_id);
    // P1-08a: local IME composition state. Only GCS_RESULTSTR is committed;
    // P1-08b adds the pure overlay layout and D2D paint pass.
    ImeReadResult ReadImeText(DWORD attribute, std::wstring* text) noexcept;
    void ReadImeCursor(std::size_t* cursor) noexcept;
    bool RebuildImeLayout() noexcept;
    void ClearImeLayout() noexcept;
    void InvalidateImeCompositionArea(
        const CompositionLayout& layout) noexcept;
    bool ComputeImePlacement(ImeWindowPlacement* placement) const noexcept;
    bool PositionImeCompositionWindow() noexcept;
    bool PositionImeCandidateWindow() noexcept;
    void UpdateImeWindowPositionStatus() noexcept;
    bool CommitImeResult() noexcept;
    void CancelImeComposition() noexcept;
    // P1-07a-2: wheel and scroll-key entry points. `HandleSessionWheel`
    // returns true when the message belongs to the terminal and was consumed.
    bool HandleSessionWheel(int delta, bool control_pressed);
    bool HandleSessionScrollKeyDown(WPARAM key);
    int ScrollPageLines() const noexcept;
    int ScrollPageLinesForPane(const SessionTab* pane) const noexcept;
    void ScrollByLines(int lines);
    void ScrollByLinesForPane(SessionTab* pane, int lines);
    void RequestScrollOffset(int top_offset);
    void RequestScrollOffsetForPane(SessionTab* pane, int top_offset,
                                    bool cancel_ime = true);
    void SnapScrollbackToBottomForInput(SessionTab* pane);
    void RetryScrollRequest();
    void RetryScrollRequestForPane(SessionTab* pane);
    bool SessionInputAllowedForPane(const SessionTab& pane) const noexcept;
    void CancelScrollbarDragForPane(SessionTab* pane) noexcept;
    SessionTab* DraggingScrollbarPane() noexcept;
    const SessionTab* DraggingScrollbarPane() const noexcept;
    void ApplyFrameScrollState(const session::FrameSnapshot& frame) noexcept;
    void ApplyFrameScrollStateForPane(
        SessionTab* pane, const session::FrameSnapshot& frame) noexcept;
    void ResetScrollState() noexcept;
    // P1-07a-3: the scrollbar is hit-tested before any selection path.
    bool HandleScrollbarMouseDown(WPARAM button_down_message, int x, int y);
    bool HandleScrollbarMouseMove(int x, int y);
    void EndScrollbarDrag() noexcept;
    void ResetScrollbarDrag() noexcept;
    void CancelScrollbarDrag() noexcept;
    app::ScrollbarGeometry CurrentScrollbarGeometry() const noexcept;
    // F-04: remote mouse reporting. The scrollbar and active local selection
    // always win; Shift (or Alt+left for block selection) overrides reporting
    // so local selection stays available.
    bool RemoteMouseReportingAllowed() const noexcept;
    bool GridCellForMouse(int x, int y, bool clamp_to_grid, unsigned* row,
                          unsigned* column) const noexcept;
    bool HandleRemoteMouseButton(bool pressed, WPARAM message, int x, int y);
    bool HandleRemoteMouseMove(int x, int y);
    bool HandleRemoteMouseWheel(WPARAM wparam, LPARAM lparam);
    void ReleaseRemoteMouse() noexcept;
    void ResetRemoteMouseState() noexcept;
    // P1-07b-3: absolute-line selection anchored from grid hit-testing. The
    // scrollbar must be tested first; these helpers never touch the clipboard.
    bool HandleSelectionMouseDown(int x, int y);
    bool HandleSelectionMouseMove(int x, int y);
    // A left click without drag on the active shell line moves the remote line
    // editor cursor with plain Left/Right keys, matching normal text editors.
    // Alt+left drag block selection remains unchanged.
    bool TryCompleteCommandClick(SessionTab* pane, int x, int y);
    bool TryMoveCommandLineCursorAt(int x, int y,
                                    bool bypass_mouse_mode = false);
    void ResetCommandClick() noexcept;
    void CancelCommandClickIfDragged(int x, int y) noexcept;
    void UpdateSelectionAutoScroll(int x, int y, int dy) noexcept;
    void StepSelectionAutoScroll() noexcept;
    void StopSelectionAutoScroll() noexcept;
    bool SelectWordAt(terminal::TextPoint point);
    bool SelectLineAt(terminal::TextPoint point);
    bool VisibleRowForLine(std::uint64_t line_id, unsigned* row) const noexcept;
    void ReleaseSelectionCaptureForClickSelection() noexcept;
    void EndSelectionDrag() noexcept;
    void ResetSelectionDrag() noexcept;
    void CancelSelectionDrag() noexcept;
    void ClearSelection() noexcept;
    void ClearSelectionForPane(SessionTab* pane) noexcept;
    void RefreshSelectionSpans() noexcept;
    void RefreshSearchSpans() noexcept;
    // P3-01d: in-window search strip. The query is entered on the UI thread and
    // sent through SessionWorker::PostSearch; only the latest request id is
    // accepted when results arrive.
    struct SearchBarGeometry {
        RECT input{};
        RECT count{};
        RECT match_case{};
        RECT previous{};
        RECT next{};
        RECT close{};
        bool valid = false;
    };
    SearchBarGeometry ComputeSearchBarGeometry() const noexcept;
    RECT SearchInputInnerRect(const SearchBarGeometry& geometry) const noexcept;
    int SearchTextScrollOffset(HDC dc, int available_width) const noexcept;
    bool SearchShortcutPressed(WPARAM key) const noexcept;
    // AUD-24: while the search strip is visible the accelerator table must not
    // reach the session; the paste shortcut is routed into the query instead.
    bool PasteShortcutPressed(WPARAM key) const noexcept;
    bool TranslateAcceleratorMessage(MSG* message);
    void PasteSearchFromClipboard();
    bool HandleSearchKeyDown(HWND hwnd, WPARAM key);
    bool HandleSearchMouseDown(HWND hwnd, int x, int y, bool double_click);
    bool HandleSearchMouseMove(int x, int y);
    bool HandleSearchMouseUp(HWND hwnd);
    void CancelSearchMouseDrag(HWND hwnd) noexcept;
    void OpenSearch(HWND hwnd);
    void CloseSearch(HWND hwnd, bool restore_focus);
    void AppendSearchText(std::wstring_view text) noexcept;
    void RemoveSearchChar() noexcept;
    void DeleteSearchForward() noexcept;
    void MoveSearchCaret(std::size_t target, bool extend_selection) noexcept;
    void SelectAllSearchText() noexcept;
    void CopySearchSelectionToClipboard(bool cut);
    void ToggleSearchMatchCase();
    std::size_t SearchSelectionStart() const noexcept;
    std::size_t SearchSelectionEnd() const noexcept;
    std::size_t SearchCaretFromX(int x) const noexcept;
    std::size_t SearchCaretStepBack(std::size_t index) const noexcept;
    std::size_t SearchCaretStepForward(std::size_t index) const noexcept;
    void PaintSearchBar(HDC dc);
    void StartSearchRequest() noexcept;
    void ScheduleSearchRequest() noexcept;
    bool RequestSearchPage(std::size_t match_offset) noexcept;
    void HandleSearchReady() noexcept;
    bool RequestSearchReveal(std::uint64_t line_id) noexcept;
    void HandleRevealReady() noexcept;
    void MoveSearchMatch(int direction);
    void InvalidateSearchBar();
    // P1-07b-4: copy the current absolute range through the worker and write
    // UTF-16 text (with CRLF) through the UI-thread clipboard boundary.
    void CopySelectionToClipboard();
    // P1-07c-2: read CF_UNICODETEXT, normalize it to terminal input, and queue
    // the whole paste or reject it without partial writes.
    void PasteFromClipboard();
    void SetEditStatus(std::wstring_view message) noexcept;
    void ClearEditStatus() noexcept;
    void RefreshSelectionMenuState() noexcept;
    bool SelectionAllowed() const noexcept;
    // RC-05-4: raw grid hit-testing is shared by selection and tmux shell
    // cursor positioning; SelectionAllowed stays the selection-only gate.
    bool HitTestGridCellRaw(int x, int y, bool clamp_to_grid,
                            terminal::TextPoint* point) const noexcept;
    bool HitTestGridCell(int x, int y, bool clamp_to_grid,
                         terminal::TextPoint* point) const noexcept;
    bool ShiftPressed() const noexcept;
    bool ControlPressed() const noexcept;
    bool AltPressed() const noexcept;
    bool QueueSessionInput(std::string_view utf8);
    bool QueueSessionInputToPane(SessionTab* pane, std::string_view utf8);
    bool QueueSessionKey(const terminal::KeyEvent& key);
    bool QueueSessionKeyRepeated(const terminal::KeyEvent& key,
                                 std::size_t count);
    bool QueueSessionMouse(const terminal::MouseEvent& event);
    enum class InputFlushResult {
        kPosted,
        kRetryArmed,
        kFailed,
    };
    InputFlushResult FlushPendingInput(SessionTab* tab);
    void BeginSessionStop(HWND hwnd, bool close_after_stop);
    void FinishSessionStop(HWND hwnd, SessionTab* tab);
    // AUD-06: close fallbacks must share one deadline. Waiting per worker
    // multiplies the UI stall by the number of tabs.
    void WaitForAllStoppedShared(unsigned timeout_ms) noexcept;
    void WaitForClosingStoppedShared(unsigned timeout_ms) noexcept;
    void StopSessionBlocking() noexcept;
    void ResetSessionTimers(HWND hwnd) noexcept;
    void ClearTextSnapshotForPendingFrame() noexcept;
    void InvalidateStatusBar();
    bool SessionInputAllowed() const noexcept;
    // P1-09a-3: terminal disconnect/failure without a user stop enters a
    // read-only view: input and IME stop, the cursor hides, and selection/copy
    // keep working against the last accepted frame.
    void BeginReadOnlySession(HWND hwnd);
    void ApplyMinimumSize(HWND hwnd, MINMAXINFO* info) const;
    // Returns true only when the system DPI actually changed; callers use it to
    // decide whether a renderer recovery attempt is warranted (SUT-19).
    bool RefreshDpi(HWND hwnd);
    // P3-05: returns true only when the high-contrast bit changed.
    bool RefreshHighContrast();
    void OnPaint(HWND hwnd);
    // SUT-31: explain why the font chain cannot establish terminal metrics.
    void FormatStartupFontError() noexcept;
    // P2-4: after a failed paint, retry immediately once, then use a bounded
    // exponential timer so persistent OOM cannot spin inside WM_PAINT.
    void SchedulePaintRetry(HWND hwnd);
    void ResetPaintRetry(HWND hwnd) noexcept;
    void PaintD2DShell();
    // P2-01b-1: tab-strip model, background polish and hit testing. Text is
    // painted by PaintText after the D2D frame; click activation is P2-01b-2.
    // P2-01b-5b: stack capacity for one paint/hit-test pass, not the product tab
    // cap. The product allows at most eight tabs; a narrow window can still
    // overflow and uses the scroll cursor.
    static constexpr std::size_t kMaxSessionTabs = 8;
    static constexpr std::size_t kMaxTabStripSlots = 16;
    struct TabStripSlot {
        const SessionTab* tab = nullptr;
        RECT rect{};
        RECT close_rect{};
        bool active = false;
        wchar_t title[64] = L"";
    };
    struct TabStripMetrics {
        bool valid = false;
        bool overflow = false;
        int tab_width = 0;
        int gap = 0;
        int left_limit = 0;
        int right_limit = 0;
        std::size_t fit_count = 0;
    };
    TabStripMetrics ComputeTabStripMetrics(
        std::size_t tab_count) const noexcept;
    std::size_t TabStripScrollMax() const noexcept;
    std::size_t EffectiveTabStripScroll() const noexcept;
    void ClampTabStripScroll() noexcept;
    void EnsureActiveTabVisible() noexcept;
    bool ScrollTabStripBy(int delta) noexcept;
    void InvalidateTabStrip() noexcept;
    bool TabStripHasOverflow() const noexcept;
    RECT TabScrollButtonRect(bool right) const noexcept;
    bool HitTestTabScrollButton(int x, int y, bool* right) const noexcept;
    bool HandleTabStripWheel(WPARAM wparam, LPARAM lparam,
                             bool horizontal) noexcept;
    std::size_t LayoutTabStrip(TabStripSlot* slots,
                               std::size_t capacity) const noexcept;
    std::uint32_t HitTestTabStrip(int x, int y) const noexcept;
    RECT TabNewButtonRect() const noexcept;
    bool HitTestTabClose(int x, int y, std::uint32_t* id) const noexcept;
    bool HitTestNewSessionButton(int x, int y) const noexcept;
    bool HandleTabStripMouseDown(HWND hwnd, int x, int y) noexcept;
    void PaintD2DTabStrip();
    void PaintGdiTabStrip(HDC dc);
    // P2-01b-3: new/close tab lifecycle. Closing is asynchronous for tabs
    // that own a worker; the tab stays owned by tabs_ until the worker reaches
    // a terminal state.
    bool NewSessionTab() noexcept;
    // P2-02b-1 / P4-07 P4-2: +, tab context menu and File > New Session collect
    // connection information first and publish a new tab only after the dialog
    // is accepted and the session worker starts successfully. Cancel, dialog
    // failure, draft validation failure, allocation failure or synchronous
    // Start() failure leave the existing tabs and focus unchanged.
    bool StartNewSessionFromDialog(
        bool* canceled = nullptr,
        ConnectionDraft initial_draft = ConnectionDraft{},
        ConnectionDialogOptions dialog_options = {},
        std::wstring* error_message = nullptr) noexcept;
    // Starts a worker on an existing published blank tab for direct/internal
    // callers. Dialog entry points use a provisional tab instead so failures
    // cannot expose an empty tab.
    bool StartSessionOnTab(SessionTab* tab, ssh::SshSessionConfig config,
                           bool rollback_on_start_failure,
                           session::SessionError* error);
    // P2-03a-2b: attach the AppWindow trust/prompt bridge to the worker's
    // endpoints when no explicit verifier is supplied. P2-05a-1 attaches both
    // the target and enabled jump endpoint so each hop keeps its own host key.
    bool AttachHostKeyVerifier(ssh::SshSessionConfig* config,
                               std::uint32_t tab_id);
    void HandleHostKeyPrompt(HWND hwnd, std::uint64_t request_id,
                             std::uint32_t tab_id);
    void CancelHostKeyPromptForTab(std::uint32_t tab_id) noexcept;
    // AUD-16: prompts arriving inside another modal loop wait on this queue
    // instead of nesting; the broker waiter keeps waiting on its worker.
    void DeferHostKeyPrompt(std::uint64_t request_id,
                            std::uint32_t tab_id) noexcept;
    void RetryDeferredHostKeyPrompts(HWND hwnd) noexcept;
    bool StartWorkerOnActiveTab(
        SessionTab* tab, std::unique_ptr<session::SessionWorker> worker,
        unsigned columns, unsigned rows, bool rollback_on_start_failure,
        session::SessionError* error);
    void ResetSessionTabToBlank(SessionTab* tab) noexcept;
    // P2-02b-2 replaces the former window-wide single-session gate with a per-tab gate.
    // P2-01b-5b replaced the b-5a hard cap with overflow scrolling. The product
    // now caps the tab collection at eight again; this predicate also guards
    // window lifetime and close state.
    bool CanCreateSessionTab() const noexcept;
    // P2-06c-1: a new connection needs both a valid window and a free live
    // worker slot. Blank tabs remain governed by CanCreateSessionTab().
    std::size_t LiveSessionCount() const noexcept;
    bool CanStartNewSession() const noexcept;
    // P4-07 P4-1: split/close commands are window-level and disabled at the
    // 4-pane limit or when the requested direction would exceed two columns /
    // two rows, while a tab is closing, or during a modal dialog.
    bool CanSplitActivePane(SplitDirection direction) const noexcept;
    bool CanCloseActivePane() const noexcept;
    bool StartSplitPaneFromDialog(SplitDirection direction,
                                  bool* canceled = nullptr,
                                  ConnectionDraft initial_draft = ConnectionDraft{}) noexcept;
    bool StartSplitPaneFromConfig(SplitDirection direction,
                                  std::uint32_t target_tab_id,
                                  std::uint32_t target_focus_id,
                                  ssh::SshSessionConfig config) noexcept;
    // RC-06-6a: duplicate the focused pane's in-memory connection. Uses
    // retained credentials directly when complete; otherwise opens a prefilled
    // connection dialog. No configuration or secret is persisted.
    bool CanDuplicateConnection() const noexcept;
    bool CanDuplicateConnectionSplit(SplitDirection direction) const noexcept;
    bool CopyFocusedConnectionForDuplicate(ssh::SshSessionConfig* config,
                                           ConnectionDraft* prefill) noexcept;
    bool DuplicateFocusedConnectionNewTab() noexcept;
    bool DuplicateFocusedConnectionSplit(SplitDirection direction) noexcept;
    // RC-06-6b: pane maximize/restore and divider drag.
    bool ActivePaneIsMaximized() const noexcept;
    bool CanTogglePaneMaximize() const noexcept;
    bool TogglePaneMaximize() noexcept;
    void ApplyPaneLayoutAfterMaximizeChange() noexcept;
    // CR25-I1: update per-pane hidden flags for the active tab and request a
    // full repaint for every pane that becomes visible again.
    void RefreshActivePaneLayoutVisibility() noexcept;
    const PaneDividerInfo* ActiveDividerAtPoint(int x, int y) const noexcept;
    bool BeginDividerDrag(int x, int y) noexcept;
    void UpdateDividerDrag(int x, int y) noexcept;
    void EndDividerDrag() noexcept;
    bool CloseFocusedPane() noexcept;
    // Normal shell exit/logout closes only that pane, or its whole tab when it
    // was the last pane. Abnormal disconnects stay on the read-only path.
    bool ClosePaneOnRemoteExit(HWND hwnd, SessionTab* pane) noexcept;
    void RetireRemovedPane(HWND hwnd, SessionTab* pane) noexcept;
    std::uint32_t AllocatePaneId() noexcept;
    bool IsPaneIdInUse(std::uint32_t pane_id) const noexcept;
    bool PaneIsActiveInTab(const SessionTab* pane) const noexcept;
    void CancelFocusScopedOperations() noexcept;
    void ApplyFocusedPaneChangeSideEffects() noexcept;
    void CleanupRetiredPanes(HWND hwnd) noexcept;
    bool RequestCloseSessionTab(std::uint32_t id, bool confirm) noexcept;
    bool ConfirmCloseSessionTab(HWND hwnd, const SessionTab& tab) const noexcept;
    bool CloseTabNeedsConfirmation(const SessionTab& tab) const noexcept;
    bool HandleTabStripRightDown(HWND hwnd, int x, int y) noexcept;
    bool HandleTabStripRightUp(HWND hwnd, int x, int y) noexcept;
    void ShowTabContextMenu(HWND hwnd, std::uint32_t id, int x, int y) noexcept;
    bool CloseOtherSessionTabs(std::uint32_t keep_id, bool confirm) noexcept;
    bool CloseSessionTabsRightOf(std::uint32_t id, bool confirm) noexcept;
    bool CloseSessionTabsExcept(std::uint32_t anchor_id, bool right_only,
                                bool confirm) noexcept;
    bool ConfirmCloseSessionTabs(HWND hwnd, const SessionTab* const* tabs,
                                 std::size_t count) const noexcept;
    // P3-03b-2: production prompt for multi-line/control-character pastes.
    // Returns true when the paste may proceed.
    bool ConfirmPasteSafety(const app::PasteSafetyInfo& info,
                            bool bracketed_paste) noexcept;
    std::size_t CountVisibleSessionTabsRightOf(std::uint32_t id) const noexcept;
    SessionTab* FindSessionTab(std::uint32_t id) noexcept;
    const SessionTab* FindSessionTab(std::uint32_t id) const noexcept;
    // P4-07 P1-2: runtime split pane group owned by a tab. The primary pane
    // remains the SessionTab stored in tabs_ (its id is the stable tab id);
    // extra panes carry globally unique pane ids and independent workers.
    struct TabPaneSet {
        SessionTab* primary = nullptr;
        std::unique_ptr<TabGroup> group;
        std::vector<std::unique_ptr<SessionTab>> extra_panes;
        std::uint32_t maximized_pane_id = 0;
        PaneLayout pane_layout;

        SessionTab* FindPane(std::uint32_t pane_id) noexcept;
        const SessionTab* FindPane(std::uint32_t pane_id) const noexcept;
    };
    TabPaneSet* EnsureTabPaneSet(SessionTab* primary) noexcept;
    TabPaneSet* FindTabPaneSet(std::uint32_t tab_id) noexcept;
    const TabPaneSet* FindTabPaneSet(std::uint32_t tab_id) const noexcept;
    void RemoveTabPaneSet(std::uint32_t tab_id) noexcept;
    SessionTab* FindSessionPane(std::uint32_t pane_id) noexcept;
    const SessionTab* FindSessionPane(std::uint32_t pane_id) const noexcept;
    std::uint32_t PaneOwnerTabId(const SessionTab* pane) const noexcept;
    std::uint32_t PaneOwnerTabIdForId(std::uint32_t pane_id) const noexcept;
    bool TabHasLiveWorker(const SessionTab* primary) const noexcept;
    bool TabWorkersStopped(const SessionTab* primary) const noexcept;
    std::size_t VisibleSessionTabCount() const noexcept;
    SessionTab* ReplacementForClosingTab(const SessionTab* closing) noexcept;
    void RemoveSessionTab(HWND hwnd, SessionTab* tab) noexcept;
    bool EnsureCloseTimer(HWND hwnd) noexcept;
    void PollCloseTimer(HWND hwnd) noexcept;
    void PollClosingTabs(HWND hwnd) noexcept;
    void ContinueWindowCloseFallback(HWND hwnd) noexcept;
    // AUD-11/12: one window-owned timer per concern polls every tab; the sync
    // helpers arm it while any tab has demand and kill it when none does.
    void PollSessionStop(HWND hwnd) noexcept;
    void PollInputRetry(HWND hwnd) noexcept;
    void SyncSessionCloseTimer(HWND hwnd) noexcept;
    void SyncInputRetryTimer(HWND hwnd) noexcept;
    void BeginWindowClose(HWND hwnd) noexcept;
    void PollWindowClose(HWND hwnd) noexcept;
    // P2-01b-2: active switching keeps snapshot/cursor/selection with the tab.
    // The pointer overload is also used by StartSession and test preparation so
    // every active change goes through one view-restore point.
    bool ActivateSessionTab(std::uint32_t id) noexcept;
    bool SetActiveSessionTab(SessionTab* target) noexcept;
    bool ActivateTabAtPoint(HWND hwnd, int x, int y) noexcept;
    void RestoreActiveTabView() noexcept;
    // Returns true when the active tab's snapshot can be kept; a hidden
    // primary pane (extra pane maximized) counts as matching.
    bool ActiveTabViewMatchesGrid() const noexcept;
    // P1-04c-3: selection is a background overlay, painted before glyphs so the
    // text keeps its own colour and stays crisp.
    void PaintD2DSelection(const render::GridLayout& grid,
                           const std::vector<SelectionSpan>& spans);
    // P3-01d-2: visible search matches use a translucent background; the
    // current match gets a stronger fill. Both stay below glyphs.
    void PaintD2DSearch(const render::GridLayout& grid,
                        const std::vector<SearchHighlightSpan>& spans);
    // P1-07a-3: overlay track/thumb, painted after text so it can cover the
    // last column without changing the grid or pty width.
    void PaintD2DScrollbar(const SessionTab& pane,
                           const render::GridLayout& grid);
    // P3-04b-1: build the text layer once per frame so its cell backgrounds
    // can be painted before selection/search overlays. `built` stays false
    // when there is nothing to draw (or the build rejected the snapshot).
    bool PrepareD2DText(const SessionTab& pane,
                        const render::GridLayout& grid,
                        render::TextRunBuildResult* out, bool* built) noexcept;
    void PaintD2DBackgrounds(const render::TextRunBuildResult& built) noexcept;
    // P1-08b: local composition overlay; paints an opaque background, the
    // composed clusters and the composition caret. It never touches the active tab's text_snapshot.
    bool PaintD2DComposition(const render::GridLayout& grid) noexcept;
    // P1-04c-2: shared glyph/decoration/tofu pass used by both the normal text
    // layer and the cursor-cell repaint.
    void DrawD2DTextBuild(const render::TextRunBuildResult& built);
    // P1-04c-2: rebuild one cursor cell with the cursor text colour. Returns
    // false when the cell has no repaintable glyph (empty/wide tail/out of range).
    bool BuildD2DCursorText(const SessionTab& pane,
                            const render::GridLayout& grid,
                            render::TextRunBuildResult* out);
    bool PaintD2DCursor(const SessionTab& pane,
                        const render::GridLayout& grid) noexcept;
    void PaintGdiShell(HDC dc, const RECT& client);
    // Returns false when any pane had to be skipped (for example SaveDC or
    // IntersectClipRect failed under GDI resource exhaustion), so the caller
    // can keep the damage dirty and schedule a retry (AUD-89).
    bool PaintGdiGrid(HDC dc);
    void PaintGdiBackgrounds(HDC dc, const SessionTab& pane,
                             const render::GridLayout& grid);
    void PaintGdiSelection(HDC dc, const render::GridLayout& grid,
                           const std::vector<SelectionSpan>& spans);
    void PaintGdiSearch(HDC dc, const render::GridLayout& grid,
                        const std::vector<SearchHighlightSpan>& spans);
    void PaintGdiTextGrid(HDC dc, const SessionTab& pane,
                          const render::GridLayout& grid);
    void PaintGdiScrollbar(HDC dc, const SessionTab& pane,
                           const render::GridLayout& grid);
    void PaintGdiCursor(HDC dc, const SessionTab& pane,
                        const render::GridLayout& grid);
    void PaintText(HDC dc);
    // F-12: the cursor blink phase is UI state; the remote controls only the
    // blink flag and shape. The timer exists only while the window has focus
    // and an accepted terminal frame, so an unfocused terminal stays solid.
    bool CursorBlinkEligible() const noexcept;
    void UpdateCursorBlink() noexcept;
    void StopCursorBlink() noexcept;
    void InvalidateCursorCell() noexcept;
    // The pre-connect tab is intentionally empty: no phase labels or rendering
    // samples. Rows are sized for cursor/layout but every cell stays blank.
    void RebuildEmptyTextSnapshot();
    // SUT-23: fixed-colour GDI brushes are cached for the window lifetime
    // instead of being created and destroyed per rectangle.
    void FillRectColor(HDC dc, const RECT& rect, COLORREF color);
    HBRUSH BrushFor(COLORREF color);
    void ReleaseBrushes();
    // SUT-22: shell labels use a font owned by the window, derived from
    // DEFAULT_GUI_FONT and scaled from the system DPI to this window's DPI.
    void RebuildTextFont();
    // P1-04a: DWrite cell metrics replace the P1-03 placeholder when the font
    // chain is ready; the placeholder remains the explicit fallback.
    void RebuildCellMetrics();
    // F-05: fixed-pitch GDI body font derived from the current cell metrics.
    void RebuildGdiGridFont();
    // P1-04d-1: menu font-size entry. The rebuild order is intentionally fixed:
    // clamp -> clear glyph cache -> metrics -> layout -> cursor clamp -> clear
    // visual selection -> invalidate.
    void SetFontSizePoints(float points);
    void FormatStatusText(wchar_t* buffer, std::size_t size) const noexcept;
    std::wstring BuildStatusText() const;
    // P1-09a-2: startup-failure dialogs are modal and steal focus, so they are
    // only allowed while this window is foreground and only once per session.
    bool StartFailurePromptAllowed(HWND foreground) const noexcept;
    void MaybePromptStartFailure(HWND hwnd,
                                 const session::SessionStatus& status);
    bool MenuCommandEnabled(CommandId command) const noexcept;
    HMENU BuildMenu();
    void UpdateMenuState(HMENU menu);
    void HandleCommand(HWND hwnd, WPARAM wparam);
    void ShowAbout(HWND hwnd);
    void ShowHelp(HWND hwnd);

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HMENU menu_ = nullptr;
    bool menu_attached_ = false;
    HACCEL accelerator_ = nullptr;
    std::vector<ACCEL> accelerator_entries_;
    bool class_registered_ = false;
    bool high_contrast_ = false;
    win32::DpiMetrics dpi_;
    bool d2d_enabled_ = true;
    ShellMetrics shell_metrics_;
    ShellLayout layout_;
    render::GridLayout grid_layout_;
    render::GridDamage grid_damage_;
    PaintPhaseBreakdown last_paint_phase_breakdown_{};
    bool grid_damage_valid_ = true;
    // F-12: phase starts solid; the timer is armed only while the focused
    // window has an accepted terminal frame and the remote blink flag is set.
    // The cursor/snapshot/selection themselves live in the active SessionTab.
    bool cursor_blink_on_ = true;
    bool cursor_blink_timer_active_ = false;
    render::D2DRenderer renderer_;
    render::TextChain text_chain_;
    render::FontMetrics cell_metrics_;
    float font_points_ = render::kDefaultFontSizePoints;
    std::vector<SelectionSpan> selection_spans_;
    bool selection_auto_scroll_timer_active_ = false;
    int selection_auto_scroll_x_ = 0;
    int selection_auto_scroll_y_ = 0;
    int selection_auto_scroll_dy_ = 0;
    bool session_drain_timer_active_ = false;
    bool session_drain_timer_failed_ = false;
    bool selection_menu_enabled_ = false;
    // P3-02b-1: only local left clicks participate; remote clicks reset the
    // chain so a later Shift-click cannot inherit a stale count.
    app::ClickSequence left_click_sequence_;
    // Left click gesture discriminator: selection starts on press, but a
    // press/release without drag over the active shell line is routed to
    // command-line cursor positioning instead. Shift+left click keeps
    // extending an existing selection as in a text editor.
    bool command_click_pending_ = false;
    std::uint32_t command_click_pane_id_ = 0;
    int command_click_x_ = 0;
    int command_click_y_ = 0;
    bool command_click_bypass_mouse_mode_ = false;
    // RC-06-4: Ctrl+left in a tmux alternate screen bypasses remote mouse
    // reporting for the whole gesture, including drags that cancel positioning.
    bool tmux_ctrl_click_active_ = false;
    std::uint32_t tmux_ctrl_click_pane_id_ = 0;
    // P3-02b-3: releasing capture after word/line selection must not reset the
    // click chain; otherwise the third click cannot become a line selection.
    bool preserve_click_sequence_on_capture_change_ = false;
    // P3-01d: search is an active-tab-only UI state. Switching tabs closes it
    // rather than carrying a stale query to another session.
    bool search_visible_ = false;
    std::uint32_t search_pane_id_ = 0;
    std::wstring search_query_;
    std::size_t search_caret_ = 0;
    std::size_t search_selection_anchor_ = 0;
    bool search_match_case_ = false;
    bool search_drag_active_ = false;
    int search_scroll_x_ = 0;
    // A high surrogate delivered by a separate WM_CHAR is held here until its
    // low half arrives; search_query_ must never contain a partial scalar.
    wchar_t search_pending_high_ = 0;
    std::uint64_t search_request_id_ = 0;
    std::vector<terminal::TextMatch> search_matches_;
    std::vector<SearchHighlightSpan> search_spans_;
    std::uint64_t search_reveal_request_id_ = 0;
    std::size_t search_current_index_ = 0;
    // R-08: global index of search_matches_.front() and whether the pending
    // request is a page fetch rather than a fresh query.
    std::size_t search_page_offset_ = 0;
    std::size_t search_page_target_ = 0;
    bool search_page_request_ = false;
    std::size_t search_total_matches_ = 0;
    bool search_truncated_ = false;
    bool search_pending_ = false;
    bool search_debounce_active_ = false;
    std::wstring search_error_;
    // Command-history popup state belongs to the active focused pane. Esc
    // dismisses the popup for the current tracked query only; a subsequent
    // input edit re-opens it when matches exist.
    bool history_popup_visible_ = false;
    bool history_popup_dismissed_ = false;
    // RC-06-2: auto popup preference (runtime only, default on) and the
    // per-query manual session opened by Edit > 显示命令建议.
    bool history_popup_auto_show_ = true;
    bool history_popup_manual_session_ = false;
    // RC-06-5: runtime-only switch (default on) for DECSET 1007 alternate
    // screen wheel-to-arrow translation.
    bool alternate_scroll_wheel_enabled_ = true;
    std::uint32_t history_popup_pane_id_ = 0;
    std::wstring history_popup_query_;
    std::vector<app::CdSuggestionItem> history_popup_items_;
    std::size_t history_popup_selected_ = 0;
    int history_popup_wheel_remainder_ = 0;
    bool history_popup_swallow_next_double_click_ = false;
    // Empty-line Up/Down direct recall state for the active focused pane.
    // The tracked line must still equal matches[index] or the state is stale.
    bool history_recall_active_ = false;
    std::uint32_t history_recall_pane_id_ = 0;
    std::vector<std::wstring> history_recall_matches_;
    std::size_t history_recall_index_ = 0;
    // AUD-98: cached result of extracting path names from the pane's merged
    // local+remote history. Rebuilt only when the pane, command word or
    // history snapshot revision changes, not on every keystroke.
    bool history_path_cache_valid_ = false;
    std::uint32_t history_path_cache_pane_id_ = 0;
    std::uint64_t history_path_cache_revision_ = 0;
    std::wstring history_path_cache_command_;
    std::unordered_set<std::wstring> history_path_cache_names_;
    // TranslateMessage posts WM_CHAR after a consumed WM_KEYDOWN; retain the
    // character to swallow so popup-only Tab/Esc never reach the PTY.
    wchar_t history_popup_suppress_char_ = 0;
    // P2-01b-2: a tab-strip press must not leak its release/move into remote
    // mouse reporting or terminal selection.
    bool tab_click_suppress_ = false;
    // RC-06-6b: active divider drag. Geometry is captured on press so ratio
    // calculation stays stable while the layout is rebuilt on every move.
    bool divider_drag_active_ = false;
    std::uint32_t divider_drag_tab_id_ = 0;
    std::uint32_t divider_drag_path_bits_ = 0;
    unsigned divider_drag_path_depth_ = 0;
    SplitAxis divider_drag_axis_ = SplitAxis::kColumns;
    RECT divider_drag_parent_{};
    int divider_drag_thickness_ = 1;
    int divider_drag_grab_px_ = 0;
    int divider_drag_last_ratio_ = kDefaultSplitRatioPermille;
    std::unique_ptr<Clipboard> clipboard_;
    // P1-08a: UI-thread IME adapter and the minimum state needed to distinguish
    // composition preview from the single result commit. It is deliberately
    // separate from SessionTab::text_snapshot/ScreenModel.
    std::unique_ptr<ImeBackend> ime_;
    bool ime_active_ = false;
    bool ime_cancelled_ = false;
    bool ime_result_seen_ = false;
    bool ime_result_pending_ = false;
    std::uint64_t ime_generation_ = 0;
    std::wstring ime_text_;
    // P1-08b: composition anchor and derived layout. The layout is rebuilt from
    // ime_text_ and the grid; it is never merged into SessionTab::text_snapshot.
    unsigned ime_anchor_row_ = 0;
    unsigned ime_anchor_column_ = 0;
    std::size_t ime_caret_ = 0;
    CompositionLayout ime_layout_;
    unsigned ime_char_count_ = 0;
    // P1-08c: records the last composition-window placement attempt; a false
    // result must not abort or commit the active composition.
    bool ime_composition_window_failed_ = false;
    // P1-08c: candidate-window placement is independent from the composition
    // window and is only attempted while a preview layout exists.
    bool ime_candidate_window_failed_ = false;
    // Safe, short UI status for copy/paste failures; cleared on the next
    // successful edit command or selection/lifecycle reset. Never contains
    // terminal text or clipboard contents.
    std::wstring edit_status_;
    HFONT text_font_ = nullptr;
    // Dedicated slightly larger font for the tab-strip "+" affordance so the
    // glyph stays legible against the 28 DIP tab strip.
    HFONT new_tab_font_ = nullptr;
    // F-05: the GDI fallback needs a fixed-pitch grid font distinct from the
    // shell-label font. It is rebuilt whenever cell metrics or DPI change.
    HFONT gdi_grid_font_ = nullptr;
    unsigned layout_count_ = 0;
    wchar_t startup_error_[512] = L"";
    unsigned paint_retry_count_ = 0;
    unsigned paint_retry_delay_ms_ = 0;
    bool paint_retry_timer_active_ = false;

    // P2-01a-3: all per-tab session state now lives in SessionTab. AppWindow
    // only keeps the owned tab collection and a non-owning active pointer.
    // `tabs_` is declared before the pointer so a tab and its worker remain
    // valid while the pointer is used; SessionTab owns its worker from this
    // slice onward.
    // RC-06-3: process-local shared history must outlive every pane and its
    // CommandHistory shared-store pointer. Never persisted and never cleared
    // when a pane closes; only window/process teardown releases it.
    app::SharedHistoryStore shared_history_;
    // P2-03a-2b: declared before tabs_ so it outlives every worker's host-key
    // callback during member destruction. The store is process-memory only.
    HostKeyPromptBroker host_key_prompts_;
    std::vector<std::unique_ptr<SessionTab>> tabs_;
    // P4-07 P1-2: declared after tabs_ so extra panes and their TabGroup model
    // are destroyed before the primary SessionTabs they reference.
    std::vector<std::unique_ptr<TabPaneSet>> pane_sets_;
    // CAND-05: Session() must stay valid when the constructor's default-tab
    // allocation failed (active_tab_ == nullptr). This no-session tab owns no
    // worker and is never part of tabs_.
    SessionTab empty_session_;
    SessionTab* active_tab_ = nullptr;
    std::uint32_t next_session_tab_id_ = 1;
    // P2-01b-3: one timer polls tab closes and one whole-window close. They
    // share kTabCloseTimerId; the flags keep the timer from outliving the
    // state that armed it.
    bool tab_close_timer_active_ = false;
    // AUD-11/12: per-tab flags mark demand only; these flags own the HWND
    // timers so a tab switch can neither orphan nor cross-kill them.
    bool session_close_timer_active_ = false;
    bool input_retry_timer_active_ = false;
    // AUD-16: depth of active modal loops on this thread; mutable because the
    // const confirmation seams also enter the modal scope.
    mutable unsigned modal_depth_ = 0;
    bool host_key_retry_timer_active_ = false;
    std::vector<std::pair<std::uint64_t, std::uint32_t>>
        deferred_host_key_prompts_;
    bool window_close_pending_ = false;
    // FULL-04: last-tab WM_CLOSE posting failed; finish via the close timer.
    bool window_close_fallback_pending_ = false;
    unsigned window_close_poll_count_ = 0;
    // P2-01b-4a: right-button down on the tab strip is consumed locally until
    // the button-up opens the native context menu. This keeps a stray right
    // click out of the remote-mouse stream.
    bool tab_right_pending_ = false;
    std::uint32_t tab_right_target_id_ = 0;
    bool tab_context_menu_suppressed_for_testing_ = false;
    std::uint32_t tab_context_target_for_testing_ = 0;
    unsigned tab_context_open_count_for_testing_ = 0;
    bool tab_context_new_enabled_for_testing_ = true;
    // RC-05-2: one window-owned timer polls the focused pane's tmux probe.
    // The clock override is test-only (forced flag distinguishes 0 ms).
    bool tmux_probe_timer_active_ = false;
    bool tmux_submit_probe_timer_active_ = false;
    bool tmux_clock_forced_ = false;
    ULONGLONG tmux_clock_ms_ = 0;
    // P2-01b-5b: one integer scroll cursor shared by D2D, GDI and hit-test.
    // Remainders preserve high-resolution wheel deltas instead of rounding
    // every partial notch to a tab move.
    std::size_t tab_strip_scroll_ = 0;
    int tab_strip_wheel_remainder_ = 0;
    int tab_strip_hwheel_remainder_ = 0;
    // Zero keeps the product eight-tab cap; tests raise it to exercise the
    // scroll cursor without changing production behavior.
    std::size_t tab_limit_for_testing_ = 0;
    bool suppress_modal_for_testing_ = false;
    std::function<void()> close_confirmation_action_for_testing_;
    // P3-03b-2: paste confirmation seams and the result of the last paste.
    bool suppress_paste_confirmation_for_testing_ = false;
    bool paste_confirmation_answer_for_testing_ = false;
    bool paste_cancelled_ = false;
    bool fail_next_search_text_build_for_testing_ = false;
    bool fail_next_search_result_apply_for_testing_ = false;
    bool fail_next_search_append_for_testing_ = false;
    bool force_start_failure_prompt_for_testing_ = false;
    SessionWorkerFactoryForTesting worker_factory_for_testing_ = nullptr;
    ConnectionDialogFactoryForTesting connection_dialog_factory_for_testing_ =
        nullptr;
    HostKeyPromptFactoryForTesting host_key_prompt_factory_for_testing_ =
        nullptr;

    struct BrushEntry {
        COLORREF color = 0;
        HBRUSH brush = nullptr;
    };
    static constexpr int kBrushCacheSize = 32;
    BrushEntry brushes_[kBrushCacheSize] = {};
};

}  // namespace sutty
