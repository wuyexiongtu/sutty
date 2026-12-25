#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include <windows.h>
// terminal_types.h uses `small` as a field name. windows.h defines it as a
// macro, so undo it before pulling in the session contract.
#ifdef small
#undef small
#endif

#include "cd_path_prediction.h"
#include "command_history.h"
#include "grid_layout.h"
#include "session_worker.h"
#include "terminal_view_model.h"
#include "text_run.h"

namespace sutty {

// P2-01a-2: one window message carries both the notification kind (wParam) and
// the stable tab id (lParam). The lParam value is not a pointer, so a queued
// message for a closed tab is harmless: the UI discards an unknown id.
inline constexpr UINT kSessionNotifyMessage = WM_APP + 1;

// P2-01a-1: per-tab state contract. P2-01a-3 makes SessionTab the owner of the
// live session state:
//   - SessionTab owns all terminal/session state that must survive a tab switch;
//   - AppWindow keeps the HWND, renderer, fonts/text chain, clipboard and
//     layout, and owns the SessionTab objects;
//   - the worker observer must stay valid until the worker reaches kClosed or
//     kFailed. SessionTab destroys its worker before it is destroyed, and
//     AppWindow clears notification targets before dropping the tabs.
//
// The fields below intentionally mirror the former single-session AppWindow
// fields. P2-01a-2 wires the observer/notification route; P2-01a-3 moved frame,
// input, close, read-only, scroll and remote-mouse state here.
class SessionTab final : public session::SessionObserver {
public:
    SessionTab() = default;
    ~SessionTab() override = default;
    SessionTab(const SessionTab&) = delete;
    SessionTab& operator=(const SessionTab&) = delete;
    // The address must stay stable while a worker holds this observer.
    SessionTab(SessionTab&&) = delete;
    SessionTab& operator=(SessionTab&&) = delete;

    // Called on the UI thread before the worker is started. The worker thread
    // only reads the atomic handle and posts a small wake-up message.
    void SetNotifyTarget(HWND hwnd) noexcept {
        notify_hwnd_.store(hwnd, std::memory_order_relaxed);
    }

    void ClearNotifyTarget() noexcept {
        notify_hwnd_.store(nullptr, std::memory_order_relaxed);
    }

    // SessionObserver implementation. Never touch non-atomic tab state here:
    // this runs on the worker thread. A failed PostMessage means the UI is
    // tearing down or out of queue space; report that to the worker so it can
    // retry a later notification instead of keeping a stale pending flag.
    bool OnSessionNotification(
        session::SessionNotification notification) noexcept override {
        const HWND hwnd = notify_hwnd_.load(std::memory_order_relaxed);
        if (hwnd == nullptr) {
            return false;
        }
        return PostMessageW(
                   hwnd, kSessionNotifyMessage,
                   static_cast<WPARAM>(notification),
                   static_cast<LPARAM>(static_cast<LONG_PTR>(id))) != FALSE;
    }

    // Stable UI-side id used by the notification route. It is not the worker's
    // session id and never leaves the window. Kept 32-bit so it fits LPARAM on
    // both Win32 and x64 builds.
    std::uint32_t id = 0;

    std::unique_ptr<session::SessionWorker> worker;
    session::SessionFrameGate frame_gate;
    unsigned grid_columns = 0;
    unsigned grid_rows = 0;

    bool stop_pending = false;
    bool close_after_stop = false;
    bool close_timer_active = false;
    // P2-01b-3: a user-requested tab close hides the tab immediately and
    // keeps it alive until its worker reaches a terminal state. The flag is
    // separate from stop_pending because a background tab is stopping without
    // being active.
    bool closing = false;
    // P4-07 P4-1/P4-2: a split pane removed from its tab's pane tree. The
    // object stays owned until its worker reaches a terminal state, but it no
    // longer receives notifications, layout or input. For the primary pane the
    // SessionTab object remains as the tab's stable identity shell.
    bool pane_retired = false;
    unsigned close_wait_polls = 0;
    bool input_retry_timer_active = false;
    bool input_enabled = true;
    bool input_failed = false;
    bool frame_apply_failed = false;
    std::wstring frame_error;
    session::SessionState last_state = session::SessionState::kIdle;

    // P1-09a-3: the last frame accepted by the gate is the only source for
    // read-only selection/copy; it must not be replaced after disconnect.
    session::FrameSnapshotPtr last_frame;
    bool read_only = false;
    bool start_failure_prompted = false;

    // P2-01b-2: view state travels with the tab. AppWindow owns the renderer
    // and grid geometry, but each tab keeps the accepted snapshot, cursor and
    // selection that must survive an active-tab switch.
    render::TextSnapshot text_snapshot;
    render::GridCursor cursor;
    std::vector<std::uint64_t> visible_line_ids;
    bool has_screen_snapshot = false;
    bool has_received_screen_snapshot = false;
    // CR25-I1: true while this pane is absent from its tab's pane_layout (an
    // extra pane is maximized). Hidden panes drop frames without touching
    // their gate/snapshot; a hidden->visible transition requests a fresh full
    // frame so the retained snapshot cannot stay stale.
    bool layout_hidden = false;
    bool missing_glyph_prompt = false;
    app::SelectionModel selection;
    bool selection_drag_active = false;
    UINT selection_drag_button_up = 0;
    // RC-06-4: true when the active selection was created on a tmux-compatible
    // alternate-screen snapshot; copy must use last_frame visible text rather
    // than worker scrollback CopyText.
    bool selection_alternate = false;

    // P1-07a-2: the latest accepted frame owns the scroll range; the UI keeps
    // its requested target until the worker reports a matching/clamped frame.
    int scroll_max_offset = 0;
    int scroll_target_offset = 0;
    int wheel_remainder = 0;
    // P3-05: Ctrl+wheel is a separate high-resolution stream from scroll.
    int font_wheel_remainder = 0;
    bool scroll_target_pending = false;
    bool scroll_request_in_flight = false;

    bool alt_screen = false;
    // Latest snapshot DECSET 1007 state (cleared outside the alt screen).
    bool alternate_scroll = false;
    bool scrollbar_drag_active = false;
    int scrollbar_drag_grab_px = 0;
    UINT scrollbar_drag_button_up = 0;

    // F-04: one remote button/capture at a time; wheel events never capture.
    bool remote_mouse_button_down = false;
    bool remote_mouse_capture = false;
    terminal::MouseButton remote_mouse_button = terminal::MouseButton::kNone;
    int remote_wheel_remainder = 0;
    // AUD-21: last client position reported to the remote, reused to send the
    // missing button-up when capture or the view is reset mid-drag.
    int remote_mouse_x = 0;
    int remote_mouse_y = 0;

    bool modifiers_forced = false;
    bool shift_forced = false;
    bool control_forced = false;
    bool alt_forced = false;

    std::string pending_input;
    wchar_t pending_high_surrogate = 0;
    // Per-pane in-memory command history and current typed-line tracker.
    app::CommandHistory command_history;
    // Pending remote history query for this pane; 0 means none.
    std::uint64_t remote_history_request_id = 0;
    // RC-02 per-pane path prediction state. cd_directory_key is the resolved
    // query key (CdPredictionDirectoryKey) that owns the pending request and
    // cached listing; it is cleared with the line/cwd/session.
    std::uint64_t cd_directory_request_id = 0;
    bool cd_directory_query_attempted = false;
    std::wstring cd_directory_key;
    std::vector<app::CdPathEntry> cd_path_entries;

    // RC-05-2: per-pane tmux compatibility switch and latest probe state.
    // The switch is in-memory only and survives reconnect; probe state never
    // survives focus/tab changes, reconnect, alt-screen exits or stops.
    bool tmux_compat_enabled = false;
    std::uint64_t tmux_probe_request_id = 0;
    ULONGLONG tmux_probe_request_ms = 0;
    bool tmux_probe_has_result = false;
    session::TmuxStateResult tmux_probe_result;
    ULONGLONG tmux_probe_received_ms = 0;
    // RC-05-3: last evaluated gate/freshness used to detect expiry and
    // fail-closed transitions without rescanning the terminal.
    bool tmux_assist_allowed = false;
    bool tmux_probe_fresh_observed = false;
    // RC-05-7: one-shot read-only auto-detection when entering the alternate
    // screen with the explicit tmux switch off. A detected tmux only produces
    // a status-bar hint; the user still enables compatibility mode manually.
    bool tmux_auto_detect_attempted = false;
    bool tmux_auto_detect_pending = false;
    bool tmux_auto_detect_hint = false;
    // RC-06-4: probe transitioned from a non-shell foreground to an allowed
    // shell while the tracked line is unknown; shown until input/reset/gate
    // close/mode off/focus switch/reconnect.
    bool tmux_tui_exit_hint = false;

    // P2-01b will use this for the tab label; kept here now so the tab model
    // has a single owner rather than a parallel title map.
    std::wstring title;

    // User-facing target identity, copied before the worker takes ownership of
    // the SSH config. The status bar shows this even when the worker is gone.
    std::wstring connection_host;
    std::wstring connection_user;
    std::uint16_t connection_port = 0;

    // P2-01a-4: observe the notification target after WM_NCDESTROY.
#ifdef SUTTY_D2D_TEST_HOOKS
    HWND notify_target_for_testing() const noexcept {
        return notify_hwnd_.load(std::memory_order_relaxed);
    }
#endif

private:
    std::atomic<HWND> notify_hwnd_{nullptr};
};

static_assert(std::is_default_constructible_v<SessionTab>);
static_assert(!std::is_copy_constructible_v<SessionTab>);
static_assert(!std::is_move_constructible_v<SessionTab>);

}  // namespace sutty
