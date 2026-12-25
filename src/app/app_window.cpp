#include "app_window.h"

#include <d2d1helper.h>
#include <imm.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <iterator>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>

#include "app_text.h"
#include "cd_path_prediction.h"
#include "command_history.h"
#include "host_key_dialog.h"
#include "ime_backend_win32.h"
#include "info_dialog.h"
#include "paste_safety.h"
#include "remote_history.h"
#include "search_highlight.h"
#include "selection_text.h"
#include "session_tab.h"
#include "tmux_compat.h"
#include "sutty/diagnostics.h"
#include "sutty/version.h"
#include "word_classifier.h"

namespace sutty {
namespace {

// P3-05: the system high-contrast flag is process-wide, so one cached flag is
// shared by every window's paint path. Tests set it through AppWindow's seam;
// a real WM_SETTINGCHANGE refreshes it from SPI_GETHIGHCONTRAST.
bool g_high_contrast = false;
constexpr const wchar_t* kWindowClass = L"SuttyMainWindow";
constexpr const wchar_t* kWindowTitle = L"sutty";
constexpr DWORD kWindowStyle = WS_OVERLAPPEDWINDOW;
constexpr int kInitialClientWidth = 960;
constexpr int kInitialClientHeight = 640;
constexpr COLORREF kBackgroundColor = RGB(24, 24, 24);
// Kept as high-contrast sentinels for the tab strip; normal paint uses the
// system 3D/window roles via TabStripFaceColor/TabActiveFaceColor.
constexpr COLORREF kTabStripColor = RGB(38, 42, 48);
constexpr COLORREF kTabActiveColor = RGB(55, 62, 72);
constexpr COLORREF kTabActiveTextColor = RGB(240, 244, 250);
constexpr int kTabStripPaddingDip = 8;
constexpr int kTabGapDip = 2;
constexpr int kTabMinWidthDip = 104;
constexpr int kTabMaxWidthDip = 184;
// P2-01b-3: the strip permanently reserves room for the new-tab button and
// each visible tab reserves room for its close glyph. The title is laid out
// inside the remaining cell and ellipsized by DrawText.
constexpr int kTabNewButtonWidthDip = 34;
constexpr int kTabCloseWidthDip = 20;
// P2-01b-5b: overflow adds two compact edge buttons; they are reserved only
// while at least one tab is outside the viewport.
constexpr int kTabScrollButtonWidthDip = 20;
constexpr COLORREF kCanvasColor = RGB(16, 18, 22);
// Kept as the high-contrast sentinel for the status bar; the normal palette is
// the system 3D face/ink so the strip matches a native Windows status bar.
constexpr COLORREF kStatusBarColor = RGB(32, 36, 42);
// Native Windows status-bar palette: 3D face with button text and a shadow
// separator. GetSysColor keeps classic, Aero and high-contrast themes correct.
COLORREF StatusBarFaceColor() noexcept {
    return GetSysColor(COLOR_3DFACE);
}
COLORREF StatusBarInkColor() noexcept {
    return GetSysColor(COLOR_BTNTEXT);
}
COLORREF StatusBarBorderColor() noexcept {
    return GetSysColor(COLOR_3DSHADOW);
}
// Native Windows tab-control palette: 3D face strip, window-coloured active
// tab, button ink and a 3D shadow separator. High contrast maps the active tab
// and its ink onto the selection roles, matching the rest of the chrome.
COLORREF TabStripFaceColor() noexcept {
    return GetSysColor(COLOR_3DFACE);
}
COLORREF TabStripBorderColor() noexcept {
    return GetSysColor(COLOR_3DSHADOW);
}
COLORREF TabActiveFaceColor() noexcept {
    return g_high_contrast ? GetSysColor(COLOR_HIGHLIGHT)
                           : GetSysColor(COLOR_WINDOW);
}
COLORREF TabActiveInkColor() noexcept {
    return g_high_contrast ? GetSysColor(COLOR_HIGHLIGHTTEXT)
                           : GetSysColor(COLOR_WINDOWTEXT);
}
COLORREF TabInactiveInkColor() noexcept {
    return g_high_contrast ? GetSysColor(COLOR_GRAYTEXT)
                           : GetSysColor(COLOR_BTNTEXT);
}
COLORREF TabControlInkColor(bool enabled) noexcept {
    return enabled ? TabInactiveInkColor() : GetSysColor(COLOR_GRAYTEXT);
}
constexpr COLORREF kSearchBarColor = RGB(28, 34, 44);
constexpr COLORREF kSearchTextColor = RGB(220, 226, 236);
constexpr COLORREF kSearchInputColor = RGB(18, 22, 29);
constexpr COLORREF kSearchInputBorderColor = RGB(72, 80, 94);
constexpr COLORREF kSearchButtonActiveColor = RGB(52, 72, 100);
constexpr COLORREF kSearchErrorTextColor = RGB(235, 120, 120);
constexpr COLORREF kDividerColor = RGB(60, 66, 76);
constexpr COLORREF kMutedTextColor = RGB(160, 166, 176);
// P2-01b-5b: disabled ink marks unavailable actions and paging boundaries. It
// is no longer tied to an 8-tab cap; + only dims when the window cannot create.
constexpr COLORREF kDisabledTextColor = RGB(100, 106, 116);
constexpr COLORREF kCursorFillColor = RGB(70, 140, 210);
constexpr COLORREF kCursorTextColor = RGB(16, 18, 22);
constexpr COLORREF kCursorBorderColor = RGB(190, 225, 255);
// P3-04b-1: the default terminal foreground, shared by ForegroundColor and
// BackgroundColor so a default-foreground background stays the exact mirror
// of default-foreground text.
constexpr COLORREF kDefaultForegroundColor = RGB(226, 231, 238);
constexpr COLORREF kSelectionFillColor = RGB(66, 128, 214);
constexpr float kSelectionOpacity = 0.62f;
constexpr COLORREF kSearchFillColor = RGB(255, 190, 60);
constexpr float kSearchOpacity = 0.42f;
constexpr COLORREF kSearchCurrentFillColor = RGB(255, 125, 0);
constexpr float kSearchCurrentOpacity = 0.72f;
constexpr COLORREF kSearchBorderColor = RGB(240, 190, 70);
constexpr COLORREF kSearchCurrentBorderColor = RGB(255, 248, 200);
// GDI has no per-primitive alpha; this is kSelectionFillColor blended 62% over
// kCanvasColor, matching the D2D selection overlay for the opaque fallback.
constexpr COLORREF kGdiSelectionFillColor = RGB(47, 86, 141);
constexpr COLORREF kGdiSearchFillColor = RGB(116, 90, 38);
constexpr COLORREF kGdiSearchCurrentFillColor = RGB(188, 95, 6);
constexpr COLORREF kGdiSearchBorderColor = RGB(240, 190, 70);
constexpr COLORREF kGdiSearchCurrentBorderColor = RGB(255, 248, 200);
constexpr COLORREF kScrollbarTrackColor = RGB(28, 31, 36);
constexpr COLORREF kScrollbarThumbColor = RGB(96, 108, 124);
// P1-08b: inline composition text stays on the terminal foreground; the caret
// is a thin accent bar instead of the normal block cursor.
constexpr COLORREF kCompositionTextColor = RGB(226, 231, 238);
constexpr COLORREF kCompositionCaretColor = RGB(126, 200, 240);
constexpr UINT_PTR kPaintRetryTimerId = 1;
constexpr unsigned kPaintRetryBaseDelayMs = 50;
constexpr unsigned kPaintRetryMaxDelayMs = 1000;
// P1-06b b-3: all observer traffic is reduced to the SessionTab wake-up in
// session_tab.h. Timer ids stay outside the paint-retry id so a repaint retry
// cannot mask a pending session stop.
// P3-05: Microsoft Pinyin consumes Ctrl+Minus before it can become
// WM_KEYDOWN. Focus-scoped hotkeys keep the font shortcuts reachable while
// sutty is the active window without stealing them from other applications.
constexpr int kFontHotkeyIncrease = 0x5351;
constexpr int kFontHotkeyIncreaseShift = 0x5352;
constexpr int kFontHotkeyDecrease = 0x5353;
constexpr int kFontHotkeyDecreaseShift = 0x5354;
constexpr int kFontHotkeyIncreaseNumpad = 0x5355;
constexpr int kFontHotkeyDecreaseNumpad = 0x5356;
constexpr int kFontHotkeyReset = 0x5357;
constexpr UINT_PTR kSessionCloseTimerId = 2;
constexpr UINT_PTR kSessionInputRetryTimerId = 3;
// F-12: the cursor blink timer must not share an id with the paint/session
// timers above. A 500 ms half-period matches the usual terminal cadence.
constexpr UINT_PTR kCursorBlinkTimerId = 4;
// P2-01b-3: one timer drives tab-close polling and whole-window close. The
// active-session close timer remains separate because Disconnect keeps the
// window alive after the worker stops.
constexpr UINT_PTR kTabCloseTimerId = 5;
constexpr UINT_PTR kSearchDebounceTimerId = 6;
constexpr unsigned kSearchDebounceMs = 150;
// R-01: fallback mailbox drain. The worker normally posts kSessionNotifyMessage,
// but a failed PostMessage must not strand the latest frame/status forever.
constexpr UINT_PTR kSessionDrainTimerId = 7;
constexpr unsigned kSessionDrainIntervalMs = 500;
constexpr unsigned kTabClosePollMs = 20;
constexpr unsigned kTabCloseForcePolls = 50;
constexpr UINT kHostKeyPromptMessage = WM_APP + 2;
// P2-01b-4a: native tab context menu command ids. These are local to the
// popup menu; root-menu commands remain in commands.h.
constexpr UINT kTabContextNew = 1;
constexpr UINT kTabContextClose = 2;
constexpr UINT kTabContextCloseOthers = 3;
constexpr UINT kTabContextCloseRight = 4;
// P2-06c-1: one fixed user-visible message for both the + click and the
// dialog entry. The count is part of the frozen capacity contract.
constexpr wchar_t kLiveSessionCapacityStatus[] =
    L"最多同时运行 32 个会话，请先关闭一个会话";
constexpr wchar_t kLiveSessionCapacityDetail[] =
    L"maximum of 32 live sessions reached";
constexpr unsigned kCursorBlinkIntervalMs = 500;
constexpr std::uint8_t kCursorShapeBlock = 1;
constexpr std::uint8_t kCursorShapeUnderline = 2;
constexpr std::uint8_t kCursorShapeBarLeft = 3;
constexpr unsigned kSessionClosePollMs = 20;
constexpr unsigned kSessionInputRetryMs = 16;
constexpr unsigned kSessionStopWaitMs = 1000;
// AUD-16: deferred host-key prompts retry on a slow timer so a modal pump
// cannot busy-spin on an immediately re-posted message.
constexpr UINT_PTR kHostKeyPromptRetryTimerId = 8;
constexpr unsigned kHostKeyPromptRetryMs = 50;
constexpr UINT_PTR kSelectionAutoScrollTimerId = 9;
constexpr unsigned kSelectionAutoScrollMs = 50;
// RC-05-2: focused-pane read-only tmux probe poll timer.
constexpr UINT_PTR kTmuxProbeTimerId = 10;
// RC-05-3: one-shot post-submit tmux probe after Enter reaches a shell pane.
constexpr UINT_PTR kTmuxSubmitProbeTimerId = 11;

enum class TmuxCompatHint {
    kDisabled,
    kStandby,
    kProbing,
    kReady,
    kUnavailable,
};

bool TmuxProbeFreshAt(const SessionTab& pane, ULONGLONG now) noexcept {
    return pane.tmux_probe_has_result && now >= pane.tmux_probe_received_ms &&
           now - pane.tmux_probe_received_ms <=
               session::kTmuxProbeFreshMs;
}

app::TmuxCompatGateInput TmuxGateInputForPane(
    const SessionTab& pane, ULONGLONG now) noexcept {
    app::TmuxCompatGateInput input;
    input.alt_screen = pane.alt_screen;
    input.tmux_compat_enabled = pane.tmux_compat_enabled;
    input.probe_fresh = TmuxProbeFreshAt(pane, now);
    if (pane.tmux_probe_has_result) {
        input.probe_ok = pane.tmux_probe_result.ok;
        input.client_count = pane.tmux_probe_result.client_count;
        input.pane_current_command =
            pane.tmux_probe_result.pane_current_command;
        input.pane_in_mode = pane.tmux_probe_result.pane_in_mode;
        input.pane_dead = pane.tmux_probe_result.pane_dead;
    }
    return input;
}

// RC-05-3: effective working directory for the status bar and path
// prediction. A fresh successful tmux probe wins over OSC 7; otherwise the
// shell-reported OSC 7 value is kept as the fallback.
std::string EffectiveCwdForPane(const SessionTab& pane,
                                const std::string& osc7_cwd,
                                ULONGLONG now) noexcept {
    try {
        if (pane.tmux_compat_enabled && TmuxProbeFreshAt(pane, now) &&
            pane.tmux_probe_result.ok &&
            !pane.tmux_probe_result.pane_current_path.empty()) {
            return pane.tmux_probe_result.pane_current_path;
        }
        return osc7_cwd;
    } catch (...) {
        return {};
    }
}

TmuxCompatHint EvaluateTmuxCompatHint(const SessionTab& pane,
                                     ULONGLONG now) noexcept {
    if (!pane.tmux_compat_enabled) {
        return TmuxCompatHint::kDisabled;
    }
    if (!pane.alt_screen) {
        return TmuxCompatHint::kStandby;
    }
    if (TmuxProbeFreshAt(pane, now)) {
        return app::AllowShellAssist(TmuxGateInputForPane(pane, now))
                   ? TmuxCompatHint::kReady
                   : TmuxCompatHint::kUnavailable;
    }
    const bool request_pending = pane.tmux_probe_request_id != 0;
    const bool request_fresh =
        request_pending && pane.tmux_probe_request_ms != 0 &&
        now >= pane.tmux_probe_request_ms &&
        now - pane.tmux_probe_request_ms <= session::kTmuxProbeFreshMs;
    if (pane.tmux_probe_has_result) {
        // An expired result fails closed; only an in-flight refresh reports
        // probing again.
        return request_fresh ? TmuxCompatHint::kProbing
                             : TmuxCompatHint::kUnavailable;
    }
    if (request_pending && !request_fresh) {
        return TmuxCompatHint::kUnavailable;
    }
    return TmuxCompatHint::kProbing;
}

// AUD-16: modal loops keep pumping thread messages; the depth counter lets
// nested prompt requests defer instead of breaking the outer modal contract.
class ModalScope {
public:
    explicit ModalScope(unsigned* depth) noexcept : depth_(depth) { ++*depth_; }
    ~ModalScope() { --*depth_; }
    ModalScope(const ModalScope&) = delete;
    ModalScope& operator=(const ModalScope&) = delete;

private:
    unsigned* depth_;
};

std::uint8_t NormalizeCursorShape(std::uint8_t shape) noexcept {
    return shape == kCursorShapeUnderline || shape == kCursorShapeBarLeft
               ? shape
               : kCursorShapeBlock;
}

int CursorBandThickness(int extent) noexcept {
    if (extent <= 0) {
        return 0;
    }
    return std::min(std::max(2, extent / 8), extent);
}
constexpr std::size_t kMaxPendingInputBytes = 64u * 1024u;
// P1-07c-2: normalized clipboard text is capped as one unit. The same number
// is the input-queue byte limit, so a single paste can never be partially
// appended or silently truncated.
constexpr std::size_t kPasteMaxBytes = 64u * 1024u;
// DEC private mode 2004 wrapper. The payload cap includes these 12 bytes so
// QueueSessionInput still accepts the whole paste as one unit.
constexpr std::string_view kBracketedPasteStart = "\x1b[200~";
constexpr std::string_view kBracketedPasteEnd = "\x1b[201~";
constexpr std::size_t kBracketedPasteWrapperBytes = 12;
// P1-08a: composition strings are local UI state, so a small fixed ceiling is
// enough. A larger payload is rejected before allocation and never partially
// committed.
constexpr std::size_t kMaxImeCompositionUtf16 = 4096u;

// Maps only non-text keys; WM_CHAR remains the source for printable text and
// control characters. Function keys are contiguous in terminal::Key.
bool MapSessionKey(WPARAM key, terminal::KeyEvent* event) noexcept
{
    if (event == nullptr) {
        return false;
    }
    terminal::Key mapped = terminal::Key::kNone;
    switch (key) {
    case VK_UP:
        mapped = terminal::Key::kUp;
        break;
    case VK_DOWN:
        mapped = terminal::Key::kDown;
        break;
    case VK_LEFT:
        mapped = terminal::Key::kLeft;
        break;
    case VK_RIGHT:
        mapped = terminal::Key::kRight;
        break;
    case VK_INSERT:
        mapped = terminal::Key::kInsert;
        break;
    case VK_DELETE:
        mapped = terminal::Key::kDelete;
        break;
    case VK_HOME:
        mapped = terminal::Key::kHome;
        break;
    case VK_END:
        mapped = terminal::Key::kEnd;
        break;
    case VK_PRIOR:
        mapped = terminal::Key::kPageUp;
        break;
    case VK_NEXT:
        mapped = terminal::Key::kPageDown;
        break;
    default:
        break;
    }
    if (mapped != terminal::Key::kNone) {
        event->key = mapped;
        return true;
    }
    if (key >= VK_F1 && key <= VK_F12) {
        event->key = static_cast<terminal::Key>(
            static_cast<unsigned>(terminal::Key::kF1) +
            static_cast<unsigned>(key - VK_F1));
        return true;
    }
    return false;
}

// Keys that still make the tracked command line unknowable in RC-06-1.
// Cursor movement and Delete are now applied to CommandHistory after the
// remote input is accepted; Insert/PgUp/PgDn remain untrackable.
bool IsHistoryLineEditingKey(WPARAM key) noexcept {
    return key == VK_INSERT || key == VK_PRIOR || key == VK_NEXT;
}

bool IsCursorEditingKey(WPARAM key) noexcept {
    return key == VK_LEFT || key == VK_RIGHT || key == VK_HOME ||
           key == VK_END || key == VK_DELETE;
}

WPARAM RemoteMouseButtonUpMessage(terminal::MouseButton button) noexcept {
    switch (button) {
    case terminal::MouseButton::kLeft:
        return WM_LBUTTONUP;
    case terminal::MouseButton::kMiddle:
        return WM_MBUTTONUP;
    case terminal::MouseButton::kRight:
        return WM_RBUTTONUP;
    case terminal::MouseButton::kNone:
    case terminal::MouseButton::kWheelUp:
    case terminal::MouseButton::kWheelDown:
        break;
    }
    return 0;
}

bool SameSelectionSpans(const std::vector<SelectionSpan>& left,
                        const std::vector<SelectionSpan>& right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i].row != right[i].row ||
            left[i].first_column != right[i].first_column ||
            left[i].column_count != right[i].column_count) {
            return false;
        }
    }
    return true;
}

bool SameSearchSpans(const std::vector<SearchHighlightSpan>& left,
                     const std::vector<SearchHighlightSpan>& right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i].row != right[i].row ||
            left[i].first_column != right[i].first_column ||
            left[i].column_count != right[i].column_count ||
            left[i].current != right[i].current) {
            return false;
        }
    }
    return true;
}
// P1-07a-2: Windows delivers one WHEEL_DELTA (120) per notch. High-resolution
// wheels can split a notch into smaller deltas, so the remainder is retained.
constexpr int kScrollLinesPerNotch = 3;

#ifdef SUTTY_D2D_TEST_HOOKS
bool g_fail_next_layout_rebuild_for_testing = false;
bool g_fail_next_input_retry_timer_for_testing = false;
bool g_fail_next_gdi_font_family_copy_for_testing = false;
bool g_fail_next_session_drain_timer_for_testing = false;
bool g_fail_next_window_close_post_for_testing = false;

void ThrowIfLayoutRebuildFailureForTesting() {
    if (!g_fail_next_layout_rebuild_for_testing) {
        return;
    }
    g_fail_next_layout_rebuild_for_testing = false;
    throw std::bad_alloc();
}

void ThrowIfGdiFontFamilyCopyFailureForTesting() {
    if (!g_fail_next_gdi_font_family_copy_for_testing) {
        return;
    }
    g_fail_next_gdi_font_family_copy_for_testing = false;
    throw std::bad_alloc();
}
#endif

unsigned PaintRetryDelayFor(unsigned failure_count) noexcept {
    if (failure_count <= 2) {
        return kPaintRetryBaseDelayMs;
    }
    const unsigned shift = std::min(failure_count - 2, 4u);
    return std::min(
        kPaintRetryBaseDelayMs << shift,
        kPaintRetryMaxDelayMs);
}

UINT ButtonUpMessageForDown(UINT down_message) noexcept {
    switch (down_message) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        return WM_LBUTTONUP;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
        return WM_MBUTTONUP;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
        return WM_RBUTTONUP;
    default:
        return 0;
    }
}

bool IsTerminalSessionState(session::SessionState state) noexcept {
    return state == session::SessionState::kClosed ||
           state == session::SessionState::kFailed;
}

bool IsReconnectSessionState(session::SessionState state) noexcept {
    return state == session::SessionState::kReconnecting ||
           state == session::SessionState::kDisconnected;
}

// P1-09a-3: terminal reasons that keep the last screen readable. User stop has
// no read-only phase, and a start failure has no screen to preserve.
// kRemoteClosed is only a fallback: a real clean remote exit closes the pane
// (or its tab) before the read-only branch; if closing cannot proceed (for
// example the hidden fallback tab), retaining the final screen is still safer
// than dropping it.
bool IsReadOnlyEndReason(session::SessionEndReason reason) noexcept {
    switch (reason) {
    case session::SessionEndReason::kRemoteClosed:
    case session::SessionEndReason::kTransportLost:
    case session::SessionEndReason::kTerminalFailed:
    case session::SessionEndReason::kInternalFailure:
        return true;
    case session::SessionEndReason::kUserStop:
    case session::SessionEndReason::kStartFailed:
    case session::SessionEndReason::kNone:
        return false;
    }
    return false;
}

bool IsCleanRemoteExitStatus(const session::SessionStatus& status) noexcept {
    return status.state == session::SessionState::kClosed &&
           status.end_reason == session::SessionEndReason::kRemoteClosed;
}

// Append one Unicode scalar as strict UTF-8. WM_CHAR can deliver a surrogate
// pair in two messages, so the caller keeps the high half until the low half
// arrives. The function may allocate; callers convert that into a visible
// input failure rather than unwinding through a window procedure.
void AppendUtf8(std::uint32_t codepoint, std::string* out) {
    if (out == nullptr) {
        return;
    }
    if (codepoint <= 0x7Fu) {
        out->push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FFu) {
        out->push_back(static_cast<char>(0xC0u | (codepoint >> 6u)));
        out->push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    } else if (codepoint <= 0xFFFFu) {
        out->push_back(static_cast<char>(0xE0u | (codepoint >> 12u)));
        out->push_back(static_cast<char>(0x80u | ((codepoint >> 6u) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    } else {
        out->push_back(static_cast<char>(0xF0u | (codepoint >> 18u)));
        out->push_back(static_cast<char>(0x80u | ((codepoint >> 12u) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | ((codepoint >> 6u) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    }
}

// P1-07b-4: CopyText publishes strict UTF-8 with '\n' separators. Windows
// clipboard text uses CRLF, so convert after decoding rather than mutating the
// worker/model contract. The function returns false for invalid UTF-8 and
// leaves the output empty.
bool Utf8ToClipboardText(std::string_view utf8, std::wstring* out) {
    if (out == nullptr) {
        return false;
    }
    out->clear();
    if (utf8.empty()) {
        return true;
    }
    if (utf8.size() > static_cast<std::size_t>(
                          std::numeric_limits<int>::max())) {
        return false;
    }

    const int length = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        utf8.data(),
        static_cast<int>(utf8.size()),
        nullptr,
        0);
    if (length <= 0) {
        return false;
    }

    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            utf8.data(),
            static_cast<int>(utf8.size()),
            wide.data(),
            length) != length) {
        return false;
    }

    out->reserve(wide.size());
    for (wchar_t codepoint : wide) {
        if (codepoint == L'\n') {
            out->push_back(L'\r');
        }
        out->push_back(codepoint);
    }
    return true;
}

// P1-08a: IME results are already UTF-16. Convert them strictly to UTF-8 before
// they enter the same bounded QueueSessionInput path as WM_CHAR.
bool WideToUtf8(std::wstring_view text, std::string* out) {
    if (out == nullptr) {
        return false;
    }
    out->clear();
    if (text.empty()) {
        return true;
    }
    if (text.size() > static_cast<std::size_t>(
                          std::numeric_limits<int>::max())) {
        return false;
    }

    const int length = WideCharToMultiByte(
        CP_UTF8,
        WC_ERR_INVALID_CHARS,
        text.data(),
        static_cast<int>(text.size()),
        nullptr,
        0,
        nullptr,
        nullptr);
    if (length <= 0) {
        return false;
    }

    std::string utf8(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(
            CP_UTF8,
            WC_ERR_INVALID_CHARS,
            text.data(),
            static_cast<int>(text.size()),
            utf8.data(),
            length,
            nullptr,
            nullptr) != length) {
        return false;
    }

    out->assign(utf8.data(), utf8.size());
    return true;
}

// RC-02: strict UTF-8 to UTF-16 for remote cwd / directory query paths. Unlike
// the clipboard variant this preserves line breaks exactly and rejects
// malformed input.
bool Utf8ToWideStrict(std::string_view utf8, std::wstring* out) {
    if (out == nullptr) {
        return false;
    }
    out->clear();
    if (utf8.empty()) {
        return true;
    }
    if (utf8.size() > static_cast<std::size_t>(
                          std::numeric_limits<int>::max())) {
        return false;
    }
    const int length = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        utf8.data(),
        static_cast<int>(utf8.size()),
        nullptr,
        0);
    if (length <= 0) {
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            utf8.data(),
            static_cast<int>(utf8.size()),
            wide.data(),
            length) != length) {
        return false;
    }
    *out = std::move(wide);
    return true;
}

bool IsDirectHistoryFillSafe(const std::wstring& command) {
    if (command.empty() ||
        command.size() > app::kMaxTrackedCommandLine) {
        return false;
    }
    for (const wchar_t value : command) {
        if (value < 0x20 || value == 0x7f) {
            return false;
        }
    }
    std::string encoded;
    return WideToUtf8(command, &encoded);
}

std::vector<std::wstring> FilterDirectHistoryRecallEntries(
    std::vector<std::wstring> entries) {
    std::vector<std::wstring> filtered;
    filtered.reserve(entries.size());
    for (std::wstring& entry : entries) {
        if (IsDirectHistoryFillSafe(entry)) {
            filtered.push_back(std::move(entry));
        }
    }
    return filtered;
}

// P1-07c-2: clipboard UTF-16 to terminal input. Remove NUL, normalize all
// line endings to '\r', and replace unpaired surrogates with U+FFFD. The
// caller receives no partial text when the 64 KiB normalized limit is hit.
enum class ClipboardPasteResult {
    kOk,
    kEmpty,
    kTooLarge,
};

bool IsHighSurrogate(wchar_t value) noexcept {
    return value >= 0xD800u && value <= 0xDBFFu;
}

bool IsLowSurrogate(wchar_t value) noexcept {
    return value >= 0xDC00u && value <= 0xDFFFu;
}

ClipboardPasteResult ConvertClipboardText(std::wstring_view text,
                                          std::string* out,
                                          std::wstring* normalized = nullptr) {
    if (out == nullptr) {
        return ClipboardPasteResult::kEmpty;
    }
    out->clear();
    if (normalized != nullptr) {
        normalized->clear();
    }

    bool wrote = false;
    for (std::size_t index = 0; index < text.size(); ++index) {
        const wchar_t value = text[index];
        if (value == L'\0') {
            continue;
        }

        if (value == L'\r') {
            // CRLF is one PTY Enter; a bare CR or LF is also one Enter.
            if (index + 1 < text.size() && text[index + 1] == L'\n') {
                ++index;
            }
            out->push_back('\r');
            if (normalized != nullptr) {
                normalized->push_back(L'\r');
            }
            wrote = true;
        } else if (value == L'\n') {
            out->push_back('\r');
            if (normalized != nullptr) {
                normalized->push_back(L'\r');
            }
            wrote = true;
        } else if (IsHighSurrogate(value)) {
            std::uint32_t codepoint = 0xFFFDu;
            if (index + 1 < text.size() && IsLowSurrogate(text[index + 1])) {
                const std::uint32_t high = static_cast<std::uint32_t>(value);
                const std::uint32_t low =
                    static_cast<std::uint32_t>(text[index + 1]);
                codepoint = 0x10000u + ((high - 0xD800u) << 10u) +
                            (low - 0xDC00u);
                if (normalized != nullptr) {
                    normalized->push_back(value);
                    normalized->push_back(text[index + 1]);
                }
                ++index;
            } else if (normalized != nullptr) {
                normalized->push_back(static_cast<wchar_t>(0xFFFD));
            }
            AppendUtf8(codepoint, out);
            wrote = true;
        } else if (IsLowSurrogate(value)) {
            // A low surrogate without its high half is malformed; make the
            // replacement visible instead of dropping the character.
            if (normalized != nullptr) {
                normalized->push_back(static_cast<wchar_t>(0xFFFD));
            }
            AppendUtf8(0xFFFDu, out);
            wrote = true;
        } else {
            if (normalized != nullptr) {
                normalized->push_back(value);
            }
            AppendUtf8(static_cast<std::uint32_t>(value), out);
            wrote = true;
        }

        if (out->size() > kPasteMaxBytes) {
            out->clear();
            if (normalized != nullptr) {
                normalized->clear();
            }
            return ClipboardPasteResult::kTooLarge;
        }
    }

    if (!wrote) {
        out->clear();
        if (normalized != nullptr) {
            normalized->clear();
        }
        return ClipboardPasteResult::kEmpty;
    }
    return ClipboardPasteResult::kOk;
}

// Bracketed paste is requested by the remote application via DEC mode 2004.
// Strip an embedded terminator from clipboard text before adding our own; otherwise
// pasted data could close the boundary early and turn the rest into typed input.
bool BuildBracketedPaste(std::string_view text, std::string* out) {
    if (out == nullptr) {
        return false;
    }
    out->clear();
    out->reserve(text.size() + kBracketedPasteWrapperBytes);
    out->append(kBracketedPasteStart.data(), kBracketedPasteStart.size());

    std::size_t cursor = 0;
    while (cursor < text.size()) {
        const std::size_t end = text.find(kBracketedPasteEnd, cursor);
        if (end == std::string_view::npos) {
            out->append(text.data() + cursor, text.size() - cursor);
            break;
        }
        out->append(text.data() + cursor, end - cursor);
        cursor = end + kBracketedPasteEnd.size();
    }
    out->append(kBracketedPasteEnd.data(), kBracketedPasteEnd.size());
    return true;
}

// P3-05: map the fixed dark theme onto Windows high-contrast system roles.
// The map is intentionally role-based rather than colour-based: chrome that
// used to be a dark surface becomes COLOR_WINDOW/BTNFACE, active surfaces
// become COLOR_HIGHLIGHT, and all body ink becomes COLOR_WINDOWTEXT. Explicit
// terminal RGB/ANSI colours remain application-controlled; only default ink,
// paper and sutty's own chrome are replaced.
COLORREF HighContrastColor(COLORREF color) noexcept {
    if (!g_high_contrast) {
        return color;
    }
    if (color == kBackgroundColor || color == kCanvasColor ||
        color == kSearchBarColor || color == kScrollbarTrackColor) {
        return GetSysColor(COLOR_WINDOW);
    }
    if (color == kTabStripColor || color == kStatusBarColor) {
        return GetSysColor(COLOR_BTNFACE);
    }
    if (color == kTabActiveColor || color == kSelectionFillColor ||
        color == kSearchFillColor || color == kSearchCurrentFillColor ||
        color == kSearchBorderColor || color == kSearchCurrentBorderColor ||
        color == kGdiSelectionFillColor || color == kGdiSearchFillColor ||
        color == kGdiSearchCurrentFillColor ||
        color == kGdiSearchBorderColor ||
        color == kGdiSearchCurrentBorderColor || color == kCursorFillColor ||
        color == kCompositionCaretColor) {
        return GetSysColor(COLOR_HIGHLIGHT);
    }
    if (color == kTabActiveTextColor || color == kCursorTextColor) {
        return GetSysColor(COLOR_HIGHLIGHTTEXT);
    }
    if (color == kDefaultForegroundColor || color == kSearchTextColor ||
        color == kCompositionTextColor || color == kCursorBorderColor ||
        color == kDividerColor || color == kScrollbarThumbColor) {
        return GetSysColor(COLOR_WINDOWTEXT);
    }
    if (color == kMutedTextColor || color == kDisabledTextColor ||
        color == RGB(160, 170, 182)) {
        return GetSysColor(COLOR_GRAYTEXT);
    }
    return color;
}

D2D1_COLOR_F ToD2DColor(COLORREF color, float opacity = 1.0f) {
    // P3-05: keep every custom-painted surface on the system high-contrast
    // roles. The mapping is by resolved COLORREF, so it covers D2D chrome,
    // GDI chrome and the default terminal ink/paper without duplicating paint
    // conditionals in each drawing routine.
    if (g_high_contrast) {
        color = HighContrastColor(color);
        if (color == GetSysColor(COLOR_HIGHLIGHT)) {
            opacity = 1.0f;
        }
    }
    return D2D1::ColorF(
        static_cast<float>(GetRValue(color)) / 255.0f,
        static_cast<float>(GetGValue(color)) / 255.0f,
        static_cast<float>(GetBValue(color)) / 255.0f,
        std::clamp(opacity, 0.0f, 1.0f));
}

COLORREF ToGdiColor(const D2D1_COLOR_F& color) noexcept {
    const auto channel = [](float value) noexcept {
        return static_cast<BYTE>(
            std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    return RGB(channel(color.r), channel(color.g), channel(color.b));
}

D2D1_COLOR_F RgbColor(
    std::uint8_t red,
    std::uint8_t green,
    std::uint8_t blue) noexcept {
    return D2D1::ColorF(
        static_cast<float>(red) / 255.0f,
        static_cast<float>(green) / 255.0f,
        static_cast<float>(blue) / 255.0f);
}

// xterm-compatible ANSI palette shared by foreground and background
// (P3-04b-1). 16 base colours, 6x6x6 colour cube, 24-step grayscale.
D2D1_COLOR_F IndexedColor(std::uint8_t index) noexcept {
    // Blue and bright blue are lifted from the classic dark VGA values so
// directory listings (bold ANSI blue on the dark canvas) stay legible.
    static constexpr std::uint8_t kAnsi[16][3] = {
        {0, 0, 0},       {128, 0, 0},     {0, 128, 0},     {128, 128, 0},
        {59, 120, 255},  {128, 0, 128},   {0, 128, 128},   {192, 192, 192},
        {128, 128, 128}, {255, 0, 0},     {0, 255, 0},     {255, 255, 0},
        {120, 170, 255}, {255, 0, 255},   {0, 255, 255},   {255, 255, 255},
    };
    if (index < 16) {
        return RgbColor(kAnsi[index][0], kAnsi[index][1], kAnsi[index][2]);
    }
    if (index < 232) {
        const unsigned cube = static_cast<unsigned>(index) - 16;
        const auto level = [](unsigned component) noexcept {
            return static_cast<std::uint8_t>(
                component == 0 ? 0 : 55 + static_cast<int>(component) * 40);
        };
        return RgbColor(
            level(cube / 36),
            level((cube / 6) % 6),
            level(cube % 6));
    }
    const std::uint8_t gray =
        static_cast<std::uint8_t>(8 + (static_cast<unsigned>(index) - 232) * 10);
    return RgbColor(gray, gray, gray);
}

// P3-05: explicit SGR colours are application-controlled, but high contrast
// still has to keep their ink legible. Preserve a colour when it already has
// WCAG 4.5:1 contrast against the resolved cell paper; otherwise replace only
// the ink with black or white, whichever is farther from that paper.
float RelativeLuminance(const D2D1_COLOR_F& color) noexcept {
    const auto channel = [](float value) noexcept {
        value = std::clamp(value, 0.0f, 1.0f);
        return value <= 0.03928f ? value / 12.92f
                                 : std::pow((value + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * channel(color.r) + 0.7152f * channel(color.g) +
           0.0722f * channel(color.b);
}

float ContrastRatio(const D2D1_COLOR_F& first,
                    const D2D1_COLOR_F& second) noexcept {
    const float light = std::max(RelativeLuminance(first),
                                 RelativeLuminance(second));
    const float dark = std::min(RelativeLuminance(first),
                                RelativeLuminance(second));
    return (light + 0.05f) / (dark + 0.05f);
}

void EnsureHighContrastCell(render::TextCell* target) {
    if (!g_high_contrast || target == nullptr) {
        return;
    }
    const D2D1_COLOR_F paper =
        target->background_set ? target->background
                               : ToD2DColor(GetSysColor(COLOR_WINDOW));
    if (ContrastRatio(target->color, paper) >= 4.5f) {
        return;
    }
    const D2D1_COLOR_F black = ToD2DColor(RGB(0, 0, 0));
    const D2D1_COLOR_F white = ToD2DColor(RGB(255, 255, 255));
    target->color = ContrastRatio(black, paper) >= ContrastRatio(white, paper)
                        ? black
                        : white;
}

// P3-04b-2: default colours resolve differently under DECSCNM (global reverse):
// the default foreground becomes the canvas colour and the default background
// becomes the default foreground. Explicit indexed/RGB colours never change.
D2D1_COLOR_F ForegroundColor(
    const terminal::Color& color,
    bool global_reverse) noexcept {
    switch (color.type) {
    case terminal::ColorType::kDefaultBackground:
        // A cell can deliberately use the default background as foreground.
        return ToD2DColor(global_reverse ? kDefaultForegroundColor
                                         : kCanvasColor);
    case terminal::ColorType::kIndexed:
        return IndexedColor(color.index);
    case terminal::ColorType::kRgb:
        return RgbColor(color.red, color.green, color.blue);
    case terminal::ColorType::kDefaultForeground:
    default:
        return ToD2DColor(global_reverse ? kCanvasColor
                                         : kDefaultForegroundColor);
    }
}

// P3-04b-1: background resolves through the same palette as the foreground.
// The default background sets nothing - the canvas fill already shows
// through; every other colour resolves to a concrete fill. P3-04b-2 adds the
// DECSCNM default swap: default background fills with the default foreground,
// while a default-foreground-as-background cell becomes the canvas under it.
D2D1_COLOR_F BackgroundColor(
    const terminal::Color& color,
    bool global_reverse,
    bool* background_set) noexcept {
    if (background_set != nullptr) {
        *background_set = true;
    }
    switch (color.type) {
    case terminal::ColorType::kDefaultForeground:
        if (global_reverse) {
            if (background_set != nullptr) {
                *background_set = false;
            }
            return ToD2DColor(kCanvasColor);
        }
        return ToD2DColor(kDefaultForegroundColor);
    case terminal::ColorType::kIndexed:
        return IndexedColor(color.index);
    case terminal::ColorType::kRgb:
        return RgbColor(color.red, color.green, color.blue);
    case terminal::ColorType::kDefaultBackground:
    default:
        if (global_reverse) {
            return ToD2DColor(kDefaultForegroundColor);
        }
        if (background_set != nullptr) {
            *background_set = false;
        }
        return ToD2DColor(kCanvasColor);
    }
}

void ConvertScreenCell(
    const terminal::Cell& source,
    bool global_reverse,
    render::TextCell* target) {
    if (target == nullptr) {
        return;
    }
    target->cluster = source.style.conceal ? std::wstring{} : source.cluster;
    target->width_cells = source.width_cells;
    if (target->width_cells > 2) {
        target->width_cells = 1;
    }
    if (target->width_cells == 0) {
        // The wide-glyph tail must stay empty; drawing the lead twice would
        // duplicate the glyph and shift the rest of the row.
        target->cluster.clear();
    }
    // P3-04b-2: cell-level SGR 7/27 swaps the two colour descriptors before
    // resolution; DECSCNM then swaps how the default colours resolve. The
    // order is fixed so reverse + DECSCNM cancels out for default cells.
    const terminal::Color& foreground =
        source.style.reverse ? source.style.background : source.style.foreground;
    const terminal::Color& background =
        source.style.reverse ? source.style.foreground : source.style.background;
    target->color = ForegroundColor(foreground, global_reverse);
    bool background_set = false;
    target->background =
        BackgroundColor(background, global_reverse, &background_set);
    target->background_set = background_set;
    EnsureHighContrastCell(target);
    target->bold = source.style.bold;
    target->italic = source.style.italic;
    target->underline = source.style.underline != 0;
    target->strikethrough = source.style.strike;
}

void SetSnapshotError(
    terminal::TerminalError* error,
    terminal::TerminalErrorCode code) noexcept {
    if (error == nullptr) {
        return;
    }
    error->code = code;
    error->detail.clear();
}

D2D1_RECT_F ToD2DRect(const RECT& rect) {
    return D2D1::RectF(
        static_cast<float>(rect.left),
        static_cast<float>(rect.top),
        static_cast<float>(rect.right),
        static_cast<float>(rect.bottom));
}

RECT ToRect(const app::ViewRect& rect) noexcept {
    return RECT{rect.left, rect.top, rect.right, rect.bottom};
}


struct CompositionWidthBinding {
    render::TextChain* chain = nullptr;
    const render::FontMetrics* metrics = nullptr;
};

// P1-08b: natural font advance is the primary width source. A cluster that is
// wider than 1.5 cell widths occupies two grid columns; a shaping failure
// returns 0 so the pure model uses the Unicode East Asian fallback.
unsigned ResolveCompositionWidth(
    void* context,
    const std::wstring& cluster) noexcept {
    const auto* binding = static_cast<const CompositionWidthBinding*>(context);
    if (binding == nullptr || binding->chain == nullptr ||
        binding->metrics == nullptr || !binding->metrics->valid ||
        binding->metrics->cell_width == 0 || cluster.empty()) {
        return 0;
    }

    render::ShapedCluster shaped;
    if (!binding->chain->ShapeCluster(
            cluster, binding->metrics->em_px, render::GlyphStyle{}, &shaped) ||
        shaped.glyph_advances.empty()) {
        return 0;
    }

    float natural_advance = 0.0f;
    for (float advance : shaped.glyph_advances) {
        natural_advance += advance;
    }
    if (!(natural_advance > 0.0f)) {
        return 0;
    }
    return natural_advance >
                   static_cast<float>(binding->metrics->cell_width) * 1.5f
               ? 2u
               : 1u;
}

void FillD2DRectColor(
    render::D2DRenderer& renderer,
    const RECT& rect,
    COLORREF color,
    float opacity = 1.0f) {
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return;
    }
    renderer.FillRect(ToD2DRect(rect), ToD2DColor(color, opacity));
}

std::wstring CommandMenuText(const CommandSpec& command,
                             const wchar_t* label_override = nullptr) {
    const wchar_t* label =
        label_override != nullptr ? label_override : command.label;
    std::wstring text = label != nullptr ? label : L"";
    if (command.shortcut.label != nullptr) {
        text.push_back(L'\t');
        text.append(command.shortcut.label);
    }
    return text;
}

std::vector<ACCEL> BuildCommandAccelerators() {
    std::vector<ACCEL> accelerators;
    for (std::size_t menu_index = 0; menu_index < kMenuCount; ++menu_index) {
        const MenuSpec& menu = kMenus[menu_index];
        for (std::size_t command_index = 0; command_index < menu.command_count;
             ++command_index) {
            const CommandSpec& command = menu.commands[command_index];
            if (!command.shortcut.accelerator ||
                command.shortcut.virtual_key == 0) {
                continue;
            }
            ACCEL entry{};
            entry.fVirt = static_cast<BYTE>(
                FVIRTKEY | FNOINVERT | command.shortcut.modifiers);
            entry.key = command.shortcut.virtual_key;
            entry.cmd = static_cast<WORD>(command.id);
            accelerators.push_back(entry);
        }
    }
    return accelerators;
}

void DrawTextLabel(
    HDC dc,
    const RECT& area,
    const wchar_t* text,
    COLORREF color,
    int padding,
    UINT format) {
    if (dc == nullptr || text == nullptr) {
        return;
    }

    RECT text_rect = area;
    text_rect.left += padding;
    text_rect.right -= padding;
    if ((format & DT_VCENTER) == 0) {
        text_rect.top += padding;
        text_rect.bottom -= padding;
    }
    if (text_rect.right <= text_rect.left || text_rect.bottom <= text_rect.top) {
        return;
    }

    SetTextColor(dc, HighContrastColor(color));
    DrawTextW(dc, text, -1, &text_rect, format);
}

// RAII boundaries for the two native scopes that must be closed even when a
// paint path unwinds. Both EndPaint and EndFrame are noexcept.
class PaintScope {
public:
    PaintScope(HWND hwnd, PAINTSTRUCT* paint) noexcept
        : hwnd_(hwnd), paint_(paint) {}

    ~PaintScope() {
        if (active_) {
            EndPaint(hwnd_, paint_);
        }
    }

    PaintScope(const PaintScope&) = delete;
    PaintScope& operator=(const PaintScope&) = delete;

    void End() noexcept {
        if (active_) {
            EndPaint(hwnd_, paint_);
            active_ = false;
        }
    }

private:
    HWND hwnd_ = nullptr;
    PAINTSTRUCT* paint_ = nullptr;
    bool active_ = true;
};

class D2DFrameScope {
public:
    explicit D2DFrameScope(render::D2DRenderer& renderer) noexcept
        : renderer_(renderer) {}

    ~D2DFrameScope() {
        if (active_) {
            renderer_.EndFrame();
        }
    }

    D2DFrameScope(const D2DFrameScope&) = delete;
    D2DFrameScope& operator=(const D2DFrameScope&) = delete;

    render::FrameResult End() noexcept {
        active_ = false;
        return renderer_.EndFrame();
    }

private:
    render::D2DRenderer& renderer_;
    bool active_ = true;
};

}  // namespace

AppWindow::AppWindow(HINSTANCE instance)
    : AppWindow(instance, win32::DpiMetrics::QuerySystem(), true, nullptr,
                nullptr) {}

AppWindow::AppWindow(
    HINSTANCE instance,
    win32::DpiMetrics dpi,
    bool enable_d2d,
    std::unique_ptr<Clipboard> clipboard,
    std::unique_ptr<ImeBackend> ime)
    : instance_(instance),
      dpi_(dpi),
      d2d_enabled_(enable_d2d),
      clipboard_(std::move(clipboard)),
      ime_(std::move(ime)) {
    shell_metrics_ = ComputeShellMetrics(dpi_);
    text_chain_.Initialize();
    // AUD-01b: RebuildCellMetrics can throw from the font-family copy in
    // RebuildGdiGridFont. Do it before creating raw GDI font handles so a
    // failed construction cannot leak text_font_.
    RebuildCellMetrics();
    RebuildTextFont();
    // P2-01a-3: keep one default tab alive even before StartSession. This
    // preserves the no-session UI state and gives every session field a stable
    // tab owner; Create() retries if this allocation fails.
    try {
        auto tab = std::make_unique<SessionTab>();
        tab->id = 0;
        tabs_.push_back(std::move(tab));
        active_tab_ = tabs_.back().get();
    } catch (...) {
        tabs_.clear();
        active_tab_ = nullptr;
    }
    if (ime_ == nullptr) {
        // The default backend is allocation-backed. A failure leaves IME
        // disabled while ordinary WM_CHAR input continues to work.
        try {
            ime_ = std::make_unique<Win32ImeBackend>();
        } catch (...) {
            ime_.reset();
        }
    }
}

SessionTab& AppWindow::Session() noexcept {
    return active_tab_ != nullptr ? *active_tab_ : empty_session_;
}

const SessionTab& AppWindow::Session() const noexcept {
    return active_tab_ != nullptr ? *active_tab_ : empty_session_;
}

bool AppWindow::PaneViewMatchesGrid(
    const SessionTab& pane, const render::GridLayout& grid) const noexcept {
    if (!grid.valid || grid.rows == 0 || grid.columns == 0) {
        return false;
    }
    if (pane.text_snapshot.rows.size() != grid.rows) {
        return false;
    }
    for (const render::TextRow& row : pane.text_snapshot.rows) {
        if (row.cells.size() != grid.columns) {
            return false;
        }
    }
    return true;
}

// Reports whether the active tab's stored snapshot still matches the grid it
// would be drawn on. A hidden primary pane (an extra pane is maximized) has no
// visible grid to compare against, so it is treated as matching; the only
// caller (RestoreActiveTabView) uses the result solely to decide whether the
// snapshot can be kept instead of discarded.
bool AppWindow::ActiveTabViewMatchesGrid() const noexcept {
    if (active_tab_ != nullptr) {
        if (const TabPaneSet* set = FindTabPaneSet(active_tab_->id)) {
            if (set->pane_layout.valid) {
                const PaneLayoutEntry* entry =
                    set->pane_layout.Find(active_tab_->id);
                if (entry == nullptr) {
                    // Primary pane is hidden (an extra pane is maximized):
                    // its snapshot is not rendered and keeps its own grid.
                    return true;
                }
                if (entry->grid.valid) {
                    return PaneViewMatchesGrid(Session(), entry->grid);
                }
            }
        }
    }
    return PaneViewMatchesGrid(Session(), grid_layout_);
}

void AppWindow::RestoreActiveTabView() noexcept {
    if (!ActiveTabViewMatchesGrid()) {
        Session().text_snapshot = render::TextSnapshot{};
        Session().visible_line_ids.clear();
        Session().has_screen_snapshot = false;
        Session().cursor.visible = false;
        Session().selection.Clear();
        Session().selection_alternate = false;
        Session().missing_glyph_prompt = false;
        ResetSelectionDrag();
    }

    // P4-07 P3-3: a background tab's extra panes kept their old-size
    // snapshots while the window/font/DPI changed. Activation rebuilds every
    // pane's layout first, so discard any extra-pane view that no longer
    // matches its own grid before the first catch-up frame arrives.
    if (active_tab_ != nullptr) {
        if (TabPaneSet* set = FindTabPaneSet(active_tab_->id)) {
            if (set->pane_layout.valid) {
                for (const std::unique_ptr<SessionTab>& extra :
                     set->extra_panes) {
                    if (extra == nullptr) {
                        continue;
                    }
                    const PaneLayoutEntry* entry =
                        set->pane_layout.Find(extra->id);
                    if (entry == nullptr || !entry->grid.valid) {
                        continue;
                    }
                    if (!PaneViewMatchesGrid(*extra, entry->grid)) {
                        ClearPaneTextSnapshotForPendingFrame(extra.get());
                        ClearSelectionForPane(extra.get());
                        ClampPaneCursorToGrid(extra.get(), entry->grid);
                    }
                }
            }
        }
    }

    // A brand-new tab has no accepted frame yet; preserve the existing static
    // sample behavior. A tab that has received a frame but lost its matching
    // snapshot must stay blank until the worker publishes the new grid.
    if (Session().text_snapshot.rows.empty() &&
        !Session().has_received_screen_snapshot) {
        try {
            RebuildEmptyTextSnapshot();
        } catch (...) {
            Session().text_snapshot = render::TextSnapshot{};
            Session().has_screen_snapshot = false;
        }
    }

    ClampCursorToGrid();
    cursor_blink_on_ = true;
    UpdateCursorBlink();
    selection_spans_.clear();
    RefreshSelectionSpans();
}

bool AppWindow::SetActiveSessionTab(SessionTab* target) noexcept {
    if (target == nullptr || target->closing) {
        return false;
    }
    if (active_tab_ == target) {
        // Re-activating the current tab is still a request to make it visible,
        // which matters after a manual wheel scroll moved it off-page.
        EnsureActiveTabVisible();
        if (hwnd_ != nullptr) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return true;
    }

    // P2-06c-2: take the old worker to background before the active pointer
    // moves. The window must never expose two presentation-active workers.
    if (active_tab_ != nullptr && active_tab_->worker != nullptr) {
        active_tab_->worker->SetPresentationActive(false);
    }

    // The click is a new user intent. Cancel any old-tab drag/composition
    // before swapping the active pointer so no capture or IME preview follows
    // the old session. RC-05-2: probe state is focus/tab scoped; the new
    // focused pane starts with a clean slot and probes again only if eligible.
    if (SessionTab* old_focused = FocusedSessionPane()) {
        if (old_focused->selection_alternate) {
            ClearSelectionForPane(old_focused);
        }
        ClearTmuxProbeStateForPane(old_focused);
    }
    StopTmuxProbeTimer(hwnd_);
    CancelHistoryPopup();
    if (search_visible_) {
        CloseSearch(hwnd_, false);
    }
    CancelImeComposition();
    CancelScrollbarDrag();
    CancelSelectionDrag();
    ReleaseRemoteMouse();
    ClearEditStatus();

    if (active_tab_ != nullptr && active_tab_->pending_high_surrogate != 0) {
        active_tab_->pending_high_surrogate = 0;
        try {
            std::string utf8;
            AppendUtf8(0xFFFDu, &utf8);
            (void)QueueSessionInput(utf8);
        } catch (...) {
            active_tab_->input_failed = true;
        }
    }

    active_tab_ = target;
    // P4-07 P2-1: the target tab's primary pane drives grid_layout_ before
    // RestoreActiveTabView checks whether its retained snapshot still matches.
    try {
        if (TabPaneSet* set = FindTabPaneSet(target->id)) {
            if (set->group != nullptr) {
                (void)RebuildPaneLayoutForSet(set, LayoutCellWidth(),
                                              LayoutCellHeight());
                RefreshActivePaneGridFromLayout();
            }
        }
    } catch (...) {
        // Keep the previous geometry; the switch itself must not unwind.
    }
    // The new worker is usually already active by default, but make the
    // transition explicit and idempotent. A running worker schedules a full
    // replace frame; a terminal worker leaves its retained final frame for the
    // drain below.
    if (Session().worker != nullptr) {
        Session().worker->SetPresentationActive(true);
    }
    ResetScrollbarDrag();
    ResetSelectionDrag();
    ResetRemoteMouseState();

    RestoreActiveTabView();
    try {
        SyncSessionGrid(hwnd_);
        // P2-06c-2: a background tab may have retained a final frame while
        // read-only. Drain it after active=true; read-only remains no-input.
        if (!Session().stop_pending && Session().worker != nullptr) {
            DrainSessionFrame();
        }
    } catch (...) {
        // A switch must not unwind the window procedure if a worker queue
        // rejects the resize. The status bar still reflects the target state.
    }
    RefreshTmuxProbeScheduling(hwnd_, true);
    UpdateMenuState(menu_);
    InvalidateStatusBar();
    // P2-01b-5b: keep the active tab in the scrolled viewport. This covers
    // clicking a tab, Ctrl-style programmatic switches, and test preparation.
    EnsureActiveTabVisible();
    if (hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return true;
}

bool AppWindow::ActivateSessionTab(std::uint32_t id) noexcept {
    for (auto& tab : tabs_) {
        if (tab != nullptr && tab->id == id && !tab->closing) {
            return SetActiveSessionTab(tab.get());
        }
    }
    return false;
}

bool AppWindow::ActivateTabAtPoint(HWND hwnd, int x, int y) noexcept {
    const std::uint32_t tab_id = HitTestTabStrip(x, y);
    if (tab_id == 0 || HitTestNewSessionButton(x, y)) {
        return false;
    }
    if (HitTestTabClose(x, y, nullptr)) {
        return false;
    }
    CancelImeComposition();
    SetFocus(hwnd);
    ActivateSessionTab(tab_id);
    SetCapture(hwnd);
    tab_click_suppress_ = true;
    return true;
}

bool AppWindow::HandleTabStripMouseDown(HWND hwnd, int x, int y) noexcept {
    if (window_close_pending_) {
        return true;
    }
    bool scroll_right = false;
    if (HitTestTabScrollButton(x, y, &scroll_right)) {
        // P2-01b-5b: the edge buttons share the same press/release ownership as
        // a tab click so the release cannot leak into canvas selection.
        ScrollTabStripBy(scroll_right ? 1 : -1);
        SetFocus(hwnd);
        SetCapture(hwnd);
        tab_click_suppress_ = true;
        return true;
    }
    if (HitTestNewSessionButton(x, y)) {
        // P2-06c-1: the + control stays visible but is disabled at the
        // live-worker cap. A closing window still consumes the click without
        // taking focus, capture or mutating sessions.
        if (!CanCreateSessionTab()) {
            return true;
        }
        if (!CanStartNewSession()) {
            SetEditStatus(kLiveSessionCapacityStatus);
            return true;
        }
        // P4-07 P4-2: collect connection info first; the tab is published only
        // after the dialog is accepted and the worker has started. Arm
        // focus/capture before the modal so activation loss (or the dialog's
        // own capture) clears suppression instead of installing a capture that
        // has no matching physical button release.
        SetFocus(hwnd);
        SetCapture(hwnd);
        tab_click_suppress_ = true;
        StartNewSessionFromDialog();
        return true;
    }
    std::uint32_t close_id = 0;
    if (HitTestTabClose(x, y, &close_id)) {
        // Capture before the modal close confirmation. MessageBox may take
        // capture and send WM_CAPTURECHANGED; in that case the suppression
        // flag is already cleared and the eventual release cannot be mistaken
        // for a canvas press.
        SetFocus(hwnd);
        SetCapture(hwnd);
        tab_click_suppress_ = true;
        const bool started = RequestCloseSessionTab(close_id, true);
        if (!started) {
            tab_click_suppress_ = false;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
        }
        return true;
    }
    return ActivateTabAtPoint(hwnd, x, y);
}

SessionTab* AppWindow::FindSessionTab(std::uint32_t id) noexcept {
    for (auto& tab : tabs_) {
        if (tab != nullptr && tab->id == id) {
            return tab.get();
        }
    }
    return nullptr;
}

const SessionTab* AppWindow::FindSessionTab(std::uint32_t id) const noexcept {
    for (const auto& tab : tabs_) {
        if (tab != nullptr && tab->id == id) {
            return tab.get();
        }
    }
    return nullptr;
}

SessionTab* AppWindow::TabPaneSet::FindPane(
    std::uint32_t pane_id) noexcept {
    for (auto& extra : extra_panes) {
        if (extra != nullptr && extra->id == pane_id) {
            return extra.get();
        }
    }
    return nullptr;
}

const SessionTab* AppWindow::TabPaneSet::FindPane(
    std::uint32_t pane_id) const noexcept {
    for (const auto& extra : extra_panes) {
        if (extra != nullptr && extra->id == pane_id) {
            return extra.get();
        }
    }
    return nullptr;
}

AppWindow::TabPaneSet* AppWindow::EnsureTabPaneSet(
    SessionTab* primary) noexcept {
    if (primary == nullptr || primary->id == 0) {
        return nullptr;
    }
    if (TabPaneSet* existing = FindTabPaneSet(primary->id)) {
        if (existing->primary == primary) {
            return existing;
        }
        RemoveTabPaneSet(primary->id);
    }
    try {
        auto set = std::make_unique<TabPaneSet>();
        set->primary = primary;
        set->group = std::make_unique<TabGroup>(primary->id, primary->id);
        TabPaneSet* raw = set.get();
        pane_sets_.push_back(std::move(set));
        return raw;
    } catch (...) {
        return nullptr;
    }
}

AppWindow::TabPaneSet* AppWindow::FindTabPaneSet(
    std::uint32_t tab_id) noexcept {
    if (tab_id == 0) {
        return nullptr;
    }
    for (auto& set : pane_sets_) {
        if (set != nullptr && set->primary != nullptr &&
            set->primary->id == tab_id) {
            return set.get();
        }
    }
    return nullptr;
}

const AppWindow::TabPaneSet* AppWindow::FindTabPaneSet(
    std::uint32_t tab_id) const noexcept {
    if (tab_id == 0) {
        return nullptr;
    }
    for (const auto& set : pane_sets_) {
        if (set != nullptr && set->primary != nullptr &&
            set->primary->id == tab_id) {
            return set.get();
        }
    }
    return nullptr;
}

void AppWindow::RemoveTabPaneSet(std::uint32_t tab_id) noexcept {
    InvalidateHistoryPathCache();
    for (auto it = pane_sets_.begin(); it != pane_sets_.end(); ++it) {
        TabPaneSet* set = it->get();
        if (set == nullptr || set->primary == nullptr ||
            set->primary->id != tab_id) {
            continue;
        }
        for (auto& extra : set->extra_panes) {
            if (extra != nullptr) {
                extra->close_timer_active = false;
                extra->input_retry_timer_active = false;
                extra->ClearNotifyTarget();
            }
        }
        pane_sets_.erase(it);
        return;
    }
}

bool AppWindow::PaneIsActiveInTab(const SessionTab* pane) const noexcept {
    if (pane == nullptr || pane->pane_retired) {
        return false;
    }
    const TabPaneSet* set = FindTabPaneSet(PaneOwnerTabId(pane));
    if (set != nullptr && set->group != nullptr) {
        return set->group->tree().Contains(pane->id);
    }
    return true;
}

SessionTab* AppWindow::FindSessionPane(std::uint32_t pane_id) noexcept {
    // Existing single-session tests and the pre-connection fallback tab use
    // id 0 as the primary pane id before any real tab exists. Extra split panes
    // are always required to have non-zero ids. A retired pane stays owned
    // until its worker stops, but is invisible to notification/command routing.
    if (SessionTab* primary = FindSessionTab(pane_id)) {
        if (!PaneIsActiveInTab(primary)) {
            return nullptr;
        }
        return primary;
    }
    for (auto& set : pane_sets_) {
        if (set == nullptr) {
            continue;
        }
        if (SessionTab* extra = set->FindPane(pane_id)) {
            if (!PaneIsActiveInTab(extra)) {
                return nullptr;
            }
            return extra;
        }
    }
    return nullptr;
}

const SessionTab* AppWindow::FindSessionPane(
    std::uint32_t pane_id) const noexcept {
    if (const SessionTab* primary = FindSessionTab(pane_id)) {
        if (!PaneIsActiveInTab(primary)) {
            return nullptr;
        }
        return primary;
    }
    for (const auto& set : pane_sets_) {
        if (set == nullptr) {
            continue;
        }
        if (const SessionTab* extra = set->FindPane(pane_id)) {
            if (!PaneIsActiveInTab(extra)) {
                return nullptr;
            }
            return extra;
        }
    }
    return nullptr;
}

bool AppWindow::IsPaneIdInUse(std::uint32_t pane_id) const noexcept {
    if (pane_id == 0) {
        return true;
    }
    if (FindSessionTab(pane_id) != nullptr) {
        return true;
    }
    for (const auto& set : pane_sets_) {
        if (set != nullptr && set->FindPane(pane_id) != nullptr) {
            return true;
        }
    }
    return false;
}

std::uint32_t AppWindow::AllocatePaneId() noexcept {
    if (next_session_tab_id_ == 0) {
        next_session_tab_id_ = 1;
    }
    while (IsPaneIdInUse(next_session_tab_id_)) {
        ++next_session_tab_id_;
    }
    return next_session_tab_id_++;
}

std::uint32_t AppWindow::PaneOwnerTabId(const SessionTab* pane) const noexcept {
    if (pane == nullptr) {
        return 0;
    }
    for (const auto& set : pane_sets_) {
        if (set == nullptr || set->primary == nullptr) {
            continue;
        }
        if (set->primary == pane || set->FindPane(pane->id) == pane) {
            return set->primary->id;
        }
    }
    return 0;
}

std::uint32_t AppWindow::PaneOwnerTabIdForId(
    std::uint32_t pane_id) const noexcept {
    if (pane_id == 0 || FindSessionPane(pane_id) == nullptr) {
        return 0;
    }
    if (FindSessionTab(pane_id) != nullptr) {
        return pane_id;
    }
    for (const auto& set : pane_sets_) {
        if (set != nullptr && set->primary != nullptr &&
            set->FindPane(pane_id) != nullptr) {
            return set->primary->id;
        }
    }
    return 0;
}

bool AppWindow::TabHasLiveWorker(const SessionTab* primary) const noexcept {
    if (primary == nullptr) {
        return false;
    }
    if (primary->worker != nullptr) {
        return true;
    }
    const TabPaneSet* set = FindTabPaneSet(primary->id);
    if (set == nullptr) {
        return false;
    }
    for (const auto& extra : set->extra_panes) {
        if (extra != nullptr && extra->worker != nullptr) {
            return true;
        }
    }
    return false;
}

bool AppWindow::TabWorkersStopped(const SessionTab* primary) const noexcept {
    if (primary == nullptr) {
        return true;
    }
    if (primary->worker != nullptr && !primary->worker->WaitForStopped(0)) {
        return false;
    }
    const TabPaneSet* set = FindTabPaneSet(primary->id);
    if (set == nullptr) {
        return true;
    }
    for (const auto& extra : set->extra_panes) {
        if (extra != nullptr && extra->worker != nullptr &&
            !extra->worker->WaitForStopped(0)) {
            return false;
        }
    }
    return true;
}

std::size_t AppWindow::VisibleSessionTabCount() const noexcept {
    std::size_t count = 0;
    for (const auto& tab : tabs_) {
        if (tab != nullptr && tab->id != 0 && !tab->closing) {
            ++count;
        }
    }
    return count;
}

SessionTab* AppWindow::ReplacementForClosingTab(
    const SessionTab* closing) noexcept {
    if (closing == nullptr) {
        return nullptr;
    }
    std::size_t index = tabs_.size();
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i].get() == closing) {
            index = i;
            break;
        }
    }
    if (index == tabs_.size()) {
        return nullptr;
    }
    // Prefer the tab on the right, then the left, and finally the hidden
    // default tab. That keeps close-active behavior close to common terminal
    // tab strips without ever leaving active_tab_ dangling.
    for (std::size_t i = index + 1; i < tabs_.size(); ++i) {
        SessionTab* candidate = tabs_[i].get();
        if (candidate != nullptr && candidate->id != 0 && !candidate->closing) {
            return candidate;
        }
    }
    for (std::size_t i = index; i > 0; --i) {
        SessionTab* candidate = tabs_[i - 1].get();
        if (candidate != nullptr && candidate->id != 0 && !candidate->closing) {
            return candidate;
        }
    }
    for (auto& tab : tabs_) {
        if (tab != nullptr && tab->id == 0 && !tab->closing) {
            return tab.get();
        }
    }
    return nullptr;
}

bool AppWindow::CanCreateSessionTab() const noexcept {
    // The product limit is eight visible session tabs. Overflow scrolling
    // still exists for narrow windows where eight tabs do not fit, but it no
    // longer permits a ninth tab.
    std::size_t limit = kMaxSessionTabs;
#ifdef SUTTY_D2D_TEST_HOOKS
    if (tab_limit_for_testing_ != 0) {
        limit = tab_limit_for_testing_;
    }
#endif
    return hwnd_ != nullptr && !window_close_pending_ &&
           VisibleSessionTabCount() < limit;
}

std::size_t AppWindow::LiveSessionCount() const noexcept {
    std::size_t count = 0;
    for (const auto& tab : tabs_) {
        if (tab == nullptr) {
            continue;
        }
        if (tab->worker != nullptr) {
            ++count;
        }
        if (const TabPaneSet* set = FindTabPaneSet(tab->id)) {
            for (const auto& extra : set->extra_panes) {
                if (extra != nullptr && extra->worker != nullptr) {
                    ++count;
                }
            }
        }
    }
    return count;
}

bool AppWindow::CanStartNewSession() const noexcept {
    // P2-06c-1: the cap is on workers, not tabs. A failed, read-only or
    // closing tab keeps its worker and therefore its slot until removal.
    return CanCreateSessionTab() &&
           LiveSessionCount() < session::kMaxLiveSessions;
}

bool AppWindow::NewSessionTab() noexcept {
    if (!CanCreateSessionTab()) {
        return false;
    }
    try {
        auto tab = std::make_unique<SessionTab>();
        tab->id = AllocatePaneId();
        tab->SetNotifyTarget(hwnd_);
        SessionTab* raw = tab.get();
        tabs_.push_back(std::move(tab));
        // P4-07 P1-2: every published tab owns a single-leaf TabGroup
        // initialized with its stable tab id as the primary pane id.
        EnsureTabPaneSet(raw);
        SetActiveSessionTab(raw);
        return true;
    } catch (...) {
        return false;
    }
}

bool AppWindow::CloseTabNeedsConfirmation(const SessionTab& tab) const noexcept {
    const auto pane_needs_confirmation = [](const SessionTab& pane) noexcept {
        if (pane.worker == nullptr || pane.stop_pending) {
            return false;
        }
        try {
            return !IsTerminalSessionState(pane.worker->status().state);
        } catch (...) {
            return false;
        }
    };
    if (pane_needs_confirmation(tab)) {
        return true;
    }
    const TabPaneSet* set = FindTabPaneSet(tab.id);
    if (set != nullptr) {
        for (const auto& extra : set->extra_panes) {
            if (extra != nullptr && pane_needs_confirmation(*extra)) {
                return true;
            }
        }
    }
    return false;
}

bool AppWindow::ConfirmCloseSessionTab(HWND hwnd,
                                       const SessionTab& tab) const noexcept {
    if (!CloseTabNeedsConfirmation(tab)) {
        return true;
    }
#ifdef SUTTY_D2D_TEST_HOOKS
    if (close_confirmation_action_for_testing_) {
        ModalScope modal(&modal_depth_);
        try {
            close_confirmation_action_for_testing_();
        } catch (...) {
        }
        return true;
    }
#endif
    if (suppress_modal_for_testing_) {
        return true;
    }
    ModalScope modal(&modal_depth_);
    const int result = MessageBoxW(
        hwnd,
        L"关闭该标签将断开当前会话。\n\n继续关闭？",
        L"sutty",
        MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2);
    return result == IDOK;
}

// P3-03b-2: a paste is confirmed only when the normalized text can change what
// the remote command line does without the user seeing it: multiple lines, or
// control characters that are not bracketed payload. The default button is No
// so a stray Enter or a closed dialog never pastes.
bool AppWindow::ConfirmPasteSafety(const app::PasteSafetyInfo& info,
                                   bool bracketed_paste) noexcept {
    if (suppress_paste_confirmation_for_testing_) {
        return paste_confirmation_answer_for_testing_;
    }

    wchar_t body[512] = L"";
    std::size_t used = 0;
    if (info.multiline) {
        const int written = swprintf_s(
            body, std::size(body), L"粘贴内容共 %zu 行，将一次发送。\n\n",
            info.line_count);
        if (written > 0) {
            used = static_cast<std::size_t>(written);
        }
    }
    if (info.control_chars && used < 512) {
        wchar_t kind[8] = L"";
        const char* name = app::PasteControlKindName(info.first_kind);
        for (std::size_t i = 0; i < 7 && name[i] != '\0'; ++i) {
            kind[i] = static_cast<wchar_t>(static_cast<unsigned char>(name[i]));
        }
        const int written =
            swprintf_s(body + used, std::size(body) - used,
                       L"检测到 %zu 个控制字符（首个 U+%04X %s）。\n\n",
                       info.control_count,
                       static_cast<unsigned>(info.first_control), kind);
        if (written > 0) {
            used += static_cast<std::size_t>(written);
        }
    }
    if (bracketed_paste && used < 512) {
        const int written = swprintf_s(
            body + used, std::size(body) - used,
            L"当前远端为 bracketed paste，控制字符将按字面发送。\n\n");
        if (written > 0) {
            used += static_cast<std::size_t>(written);
        }
    }
    if (used < 512) {
        swprintf_s(body + used, std::size(body) - used, L"仍要粘贴？");
    }

    ModalScope modal(&modal_depth_);
    const int result = MessageBoxW(hwnd_, body, L"sutty",
                                   MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
    return result == IDYES;
}

bool AppWindow::RequestCloseSessionTab(std::uint32_t id, bool confirm) noexcept {
    SessionTab* tab = FindSessionTab(id);
    if (tab == nullptr || tab->id == 0 || tab->closing ||
        window_close_pending_) {
        return false;
    }
    if (confirm && !ConfirmCloseSessionTab(hwnd_, *tab)) {
        return false;
    }
    // AUD-09: the confirmation modal pumps messages that can reset this tab
    // in place or close it; only the re-resolved pointer may be mutated.
    tab = FindSessionTab(id);
    if (tab == nullptr || tab->closing || window_close_pending_) {
        return false;
    }

    SessionTab* replacement = nullptr;
    if (active_tab_ == tab) {
        replacement = ReplacementForClosingTab(tab);
        if (replacement == nullptr) {
            return false;
        }
        SetActiveSessionTab(replacement);
    }

    tab->closing = true;
    tab->close_wait_polls = 0;
    tab->input_enabled = false;
    tab->input_failed = false;
    tab->frame_apply_failed = false;
    tab->frame_error.clear();
    tab->pending_input.clear();
    tab->pending_high_surrogate = 0;
    TabPaneSet* pane_set = FindTabPaneSet(tab->id);
    if (pane_set != nullptr) {
        for (auto& extra : pane_set->extra_panes) {
            if (extra == nullptr) {
                continue;
            }
            extra->closing = true;
            extra->close_wait_polls = 0;
            extra->input_enabled = false;
            extra->input_failed = false;
            extra->pending_input.clear();
            extra->pending_high_surrogate = 0;
        }
    }
    // Closing the last visible session tab leaves no workspace to return to.
    // Route through WM_CLOSE so worker shutdown stays asynchronous and matches
    // File > Exit; abnormal disconnects never reach this path.
    if (VisibleSessionTabCount() == 0 && hwnd_ != nullptr &&
        !window_close_pending_) {
        bool post_close = true;
#ifdef SUTTY_D2D_TEST_HOOKS
        if (g_fail_next_window_close_post_for_testing) {
            g_fail_next_window_close_post_for_testing = false;
            post_close = false;
        }
#endif
        if (post_close) {
            post_close = PostMessageW(hwnd_, WM_CLOSE, 0, 0) != 0;
        }
        if (post_close) {
            window_close_fallback_pending_ = false;
        } else {
            // FULL-04: the posted close is lost; arm the close timer so the
            // fallback runs after this close request unwinds.
            window_close_fallback_pending_ = true;
            (void)EnsureCloseTimer(hwnd_);
        }
    }
    // The closing tab immediately leaves the visible ordinal range. Keep the
    // scroll cursor and any replacement active tab inside the new viewport.
    ClampTabStripScroll();
    EnsureActiveTabVisible();
    UpdateMenuState(menu_);
    if (hwnd_ != nullptr) {
        InvalidateStatusBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    const auto for_each_pane = [&](auto&& fn) {
        fn(tab);
        if (pane_set != nullptr) {
            for (auto& extra : pane_set->extra_panes) {
                if (extra != nullptr) {
                    fn(extra.get());
                }
            }
        }
    };
    if (!TabHasLiveWorker(tab)) {
        RemoveSessionTab(hwnd_, tab);
        ContinueWindowCloseFallback(hwnd_);
        return true;
    }

    for_each_pane([&](SessionTab* pane) {
        if (pane->worker == nullptr) {
            return;
        }
        pane->stop_pending = true;
        CancelHostKeyPromptForTab(pane->id);
        pane->worker->RequestStop();
    });
    if (TabWorkersStopped(tab)) {
        RemoveSessionTab(hwnd_, tab);
        ContinueWindowCloseFallback(hwnd_);
        return true;
    }

    if (EnsureCloseTimer(hwnd_)) {
        return true;
    }

    // Timer allocation is exceptional. Fall back to one bounded wait so a
    // closing tab cannot remain permanently hidden and owned.
    const ULONGLONG deadline = GetTickCount64() + kSessionStopWaitMs;
    for_each_pane([&](SessionTab* pane) {
        if (pane->worker == nullptr) {
            return;
        }
        const ULONGLONG now = GetTickCount64();
        const unsigned remaining =
            now < deadline ? static_cast<unsigned>(deadline - now) : 0;
        pane->worker->WaitForStopped(remaining);
    });
    RemoveSessionTab(hwnd_, tab);
    ContinueWindowCloseFallback(hwnd_);
    return true;
}

bool AppWindow::ConfirmCloseSessionTabs(
    HWND hwnd, const SessionTab* const* tabs, std::size_t count) const noexcept {
    if (suppress_modal_for_testing_ || tabs == nullptr || count == 0) {
        return true;
    }
    unsigned running = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (tabs[i] != nullptr && CloseTabNeedsConfirmation(*tabs[i])) {
            ++running;
        }
    }
    if (running == 0) {
        return true;
    }
    wchar_t text[160] = L"";
    swprintf_s(text, std::size(text),
               L"关闭 %u 个标签？其中 %u 个会话仍在运行。\n\n继续关闭？",
               static_cast<unsigned>(count), running);
    ModalScope modal(&modal_depth_);
    const int result = MessageBoxW(
        hwnd, text, L"sutty",
        MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2);
    return result == IDOK;
}

bool AppWindow::CloseSessionTabsExcept(std::uint32_t anchor_id,
                                       bool right_only,
                                       bool confirm) noexcept {
    if (window_close_pending_ || anchor_id == 0) {
        return false;
    }
    std::size_t anchor_index = tabs_.size();
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i] != nullptr && tabs_[i]->id == anchor_id) {
            anchor_index = i;
            break;
        }
    }
    if (anchor_index == tabs_.size()) {
        return false;
    }

    // Collect ids dynamically so "close others/right" covers every visible tab
    // without assuming the current product cap or paint-slot count.
    std::vector<std::uint32_t> ids;
    try {
        ids.reserve(VisibleSessionTabCount());
    } catch (...) {
        return false;
    }
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        const SessionTab* tab = tabs_[i].get();
        if (tab == nullptr || tab->id == 0 || tab->closing) {
            continue;
        }
        if (right_only && i <= anchor_index) {
            continue;
        }
        if (!right_only && tab->id == anchor_id) {
            continue;
        }
        try {
            ids.push_back(tab->id);
        } catch (...) {
            return false;
        }
    }
    if (ids.empty()) {
        return false;
    }

    if (confirm) {
        std::vector<const SessionTab*> targets;
        try {
            targets.reserve(ids.size());
            for (std::uint32_t id : ids) {
                targets.push_back(FindSessionTab(id));
            }
        } catch (...) {
            return false;
        }
        if (!ConfirmCloseSessionTabs(hwnd_, targets.data(),
                                     targets.size())) {
            return false;
        }
    }

    bool requested = false;
    for (std::uint32_t id : ids) {
        if (RequestCloseSessionTab(id, false)) {
            requested = true;
        }
    }
    return requested;
}

bool AppWindow::CloseOtherSessionTabs(std::uint32_t keep_id,
                                      bool confirm) noexcept {
    return CloseSessionTabsExcept(keep_id, false, confirm);
}

bool AppWindow::CloseSessionTabsRightOf(std::uint32_t id,
                                        bool confirm) noexcept {
    return CloseSessionTabsExcept(id, true, confirm);
}

std::size_t AppWindow::CountVisibleSessionTabsRightOf(
    std::uint32_t id) const noexcept {
    std::size_t anchor_index = tabs_.size();
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i] != nullptr && tabs_[i]->id == id) {
            anchor_index = i;
            break;
        }
    }
    if (anchor_index == tabs_.size()) {
        return 0;
    }
    std::size_t count = 0;
    for (std::size_t i = anchor_index + 1; i < tabs_.size(); ++i) {
        if (tabs_[i] != nullptr && tabs_[i]->id != 0 && !tabs_[i]->closing) {
            ++count;
        }
    }
    return count;
}

bool AppWindow::HandleTabStripRightDown(HWND hwnd, int x, int y) noexcept {
    if (!layout_.valid) {
        return false;
    }
    const POINT point{x, y};
    if (PtInRect(&layout_.tab_strip, point) == FALSE) {
        return false;
    }
    if (window_close_pending_) {
        return true;
    }
    bool scroll_right = false;
    if (HitTestTabScrollButton(x, y, &scroll_right)) {
        // Edge buttons are left-click affordances; consume a right click so it
        // cannot open the blank-strip menu or reach the remote mouse stream.
        (void)scroll_right;
        return true;
    }
    std::uint32_t id = HitTestTabStrip(x, y);
    if (id == 0) {
        std::uint32_t close_id = 0;
        if (HitTestTabClose(x, y, &close_id)) {
            id = close_id;
        }
    }
    tab_right_target_id_ = id;
    tab_right_pending_ = true;
    SetFocus(hwnd);
    SetCapture(hwnd);
    return true;
}

bool AppWindow::HandleTabStripRightUp(HWND hwnd, int x, int y) noexcept {
    if (!tab_right_pending_) {
        return false;
    }
    tab_right_pending_ = false;
    const std::uint32_t id = tab_right_target_id_;
    tab_right_target_id_ = 0;
    if (GetCapture() == hwnd) {
        ReleaseCapture();
    }
    ShowTabContextMenu(hwnd, id, x, y);
    return true;
}

void AppWindow::ShowTabContextMenu(HWND hwnd, std::uint32_t id, int x,
                                   int y) noexcept {
    tab_context_target_for_testing_ = id;
    ++tab_context_open_count_for_testing_;
    const bool can_new = CanStartNewSession();
    tab_context_new_enabled_for_testing_ = can_new;
    if (tab_context_menu_suppressed_for_testing_) {
        return;
    }
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr) {
        return;
    }
    const auto append = [&](UINT command, const wchar_t* label,
                            bool enabled) {
        return AppendMenuW(
                   menu,
                   MF_STRING | (enabled ? MF_ENABLED : MF_GRAYED),
                   command,
                   label) != FALSE;
    };
    const CommandSpec* new_tab_command =
        FindCommandSpec(CommandId::kFileNewSession);
    const std::wstring new_tab_text =
        new_tab_command != nullptr
            ? CommandMenuText(*new_tab_command, L"新建标签")
            : std::wstring(L"新建标签");
    if (!append(kTabContextNew, new_tab_text.c_str(), can_new)) {
        DestroyMenu(menu);
        return;
    }
    const SessionTab* tab = FindSessionTab(id);
    if (tab != nullptr && tab->id != 0 && !tab->closing) {
        if (AppendMenuW(menu, MF_SEPARATOR, 0, nullptr) == FALSE) {
            DestroyMenu(menu);
            return;
        }
        const bool can_close = !window_close_pending_;
        if (!append(kTabContextClose, L"关闭标签", can_close) ||
            !append(kTabContextCloseOthers, L"关闭其他标签",
                    can_close && VisibleSessionTabCount() > 1) ||
            !append(kTabContextCloseRight, L"关闭右侧标签",
                    can_close && CountVisibleSessionTabsRightOf(id) > 0)) {
            DestroyMenu(menu);
            return;
        }
    }
    POINT point{x, y};
    if (ClientToScreen(hwnd, &point) == FALSE) {
        DestroyMenu(menu);
        return;
    }
    SetForegroundWindow(hwnd);
    int command = 0;
    {
        ModalScope modal(&modal_depth_);
        command = TrackPopupMenuEx(
            menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point.x, point.y, hwnd,
            nullptr);
    }
    DestroyMenu(menu);
    if (command == 0) {
        return;
    }
    switch (command) {
        case kTabContextNew:
            StartNewSessionFromDialog();
            break;
        case kTabContextClose:
            RequestCloseSessionTab(id, true);
            break;
        case kTabContextCloseOthers:
            CloseOtherSessionTabs(id, true);
            break;
        case kTabContextCloseRight:
            CloseSessionTabsRightOf(id, true);
            break;
        default:
            break;
    }
}

void AppWindow::RemoveSessionTab(HWND hwnd, SessionTab* tab) noexcept {
    if (tab == nullptr) {
        return;
    }
    ClearTmuxProbeStateForPane(tab);
    if (active_tab_ == tab) {
        SessionTab* replacement = ReplacementForClosingTab(tab);
        if (replacement != nullptr) {
            SetActiveSessionTab(replacement);
        } else {
            active_tab_ = nullptr;
            StopTmuxProbeTimer(hwnd);
        }
    }
    // AUD-11/12: the stop/retry timers are window-owned; dropping this tab
    // only removes its demand, never another tab's armed timer.
    tab->close_timer_active = false;
    tab->input_retry_timer_active = false;
    tab->ClearNotifyTarget();
    InvalidateHistoryPathCacheForPane(tab);
    if (tab->id != 0) {
        RemoveTabPaneSet(tab->id);
    }
    for (auto it = tabs_.begin(); it != tabs_.end(); ++it) {
        if (it->get() == tab) {
            tabs_.erase(it);
            break;
        }
    }
    SyncSessionCloseTimer(hwnd);
    SyncInputRetryTimer(hwnd);
    // P2-06c-1: once a worker slot is released, do not leave the stale
    // capacity warning that the user just resolved.
    if (LiveSessionCount() < session::kMaxLiveSessions &&
        edit_status_ == kLiveSessionCapacityStatus) {
        ClearEditStatus();
    }
    // The erased tab may have changed the visible ordinal range; clamp after
    // the vector mutation so a stale cursor cannot skip a remaining tab.
    ClampTabStripScroll();
    EnsureActiveTabVisible();
    UpdateMenuState(menu_);
    if (hwnd != nullptr) {
        InvalidateStatusBar();
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

bool AppWindow::EnsureCloseTimer(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return false;
    }
    if (tab_close_timer_active_) {
        return true;
    }
    if (SetTimer(hwnd, kTabCloseTimerId, kTabClosePollMs, nullptr) == 0) {
        return false;
    }
    tab_close_timer_active_ = true;
    return true;
}

void AppWindow::PollCloseTimer(HWND hwnd) noexcept {
    if (!tab_close_timer_active_) {
        return;
    }
    if (window_close_pending_) {
        PollWindowClose(hwnd);
        return;
    }
    PollClosingTabs(hwnd);
    if (window_close_fallback_pending_ && !window_close_pending_) {
        window_close_fallback_pending_ = false;
        BeginWindowClose(hwnd != nullptr ? hwnd : hwnd_);
    }
}

void AppWindow::ContinueWindowCloseFallback(HWND hwnd) noexcept {
    if (!window_close_fallback_pending_ || window_close_pending_) {
        return;
    }
    if (tab_close_timer_active_ || EnsureCloseTimer(hwnd_)) {
        return;
    }
    // Both the posted close and timer arming failed. All panic-free async
    // paths are exhausted, so finish the close once the tab is already gone.
    window_close_fallback_pending_ = false;
    BeginWindowClose(hwnd != nullptr ? hwnd : hwnd_);
}

void AppWindow::PollClosingTabs(HWND hwnd) noexcept {
    bool any_closing = false;
    bool any_force_wait = false;
    for (const auto& entry : tabs_) {
        SessionTab* tab = entry.get();
        if (tab == nullptr || !tab->closing) {
            continue;
        }
        any_closing = true;
        if (TabWorkersStopped(tab)) {
            continue;
        }
        ++tab->close_wait_polls;
        if (tab->close_wait_polls >= kTabCloseForcePolls) {
            any_force_wait = true;
        }
    }
    if (any_force_wait) {
        WaitForClosingStoppedShared(kSessionStopWaitMs);
    }

    std::size_t index = 0;
    while (index < tabs_.size()) {
        SessionTab* tab = tabs_[index].get();
        if (tab == nullptr || !tab->closing) {
            ++index;
            continue;
        }
        if (TabWorkersStopped(tab)) {
            // RemoveSessionTab erases this element; keep the same index for
            // the next element that slides into its place.
            RemoveSessionTab(hwnd, tab);
            continue;
        }
        ++index;
    }

    if (!any_closing) {
        if (hwnd != nullptr) {
            KillTimer(hwnd, kTabCloseTimerId);
        }
        tab_close_timer_active_ = false;
        return;
    }
    bool still_closing = false;
    for (const auto& tab : tabs_) {
        if (tab != nullptr && tab->closing) {
            still_closing = true;
            break;
        }
    }
    if (!still_closing) {
        if (hwnd != nullptr) {
            KillTimer(hwnd, kTabCloseTimerId);
        }
        tab_close_timer_active_ = false;
    }
}

void AppWindow::SyncSessionCloseTimer(HWND hwnd) noexcept {
    bool needed = false;
    for (const auto& tab : tabs_) {
        if (tab == nullptr) {
            continue;
        }
        if (tab->close_timer_active) {
            needed = true;
            break;
        }
        if (const TabPaneSet* set = FindTabPaneSet(tab->id)) {
            for (const auto& extra : set->extra_panes) {
                if (extra != nullptr && extra->close_timer_active) {
                    needed = true;
                    break;
                }
            }
        }
        if (needed) {
            break;
        }
    }
    if (!needed) {
        if (session_close_timer_active_) {
            if (hwnd != nullptr) {
                KillTimer(hwnd, kSessionCloseTimerId);
            }
            session_close_timer_active_ = false;
        }
        return;
    }
    if (session_close_timer_active_ || hwnd == nullptr) {
        return;
    }
    if (SetTimer(hwnd, kSessionCloseTimerId, kSessionClosePollMs, nullptr) != 0) {
        session_close_timer_active_ = true;
    }
}

void AppWindow::SyncInputRetryTimer(HWND hwnd) noexcept {
    bool needed = false;
    for (const auto& tab : tabs_) {
        if (tab == nullptr) {
            continue;
        }
        if (tab->input_retry_timer_active) {
            needed = true;
            break;
        }
        if (const TabPaneSet* set = FindTabPaneSet(tab->id)) {
            for (const auto& extra : set->extra_panes) {
                if (extra != nullptr && extra->input_retry_timer_active) {
                    needed = true;
                    break;
                }
            }
        }
        if (needed) {
            break;
        }
    }
    if (!needed) {
        if (input_retry_timer_active_) {
            if (hwnd != nullptr) {
                KillTimer(hwnd, kSessionInputRetryTimerId);
            }
            input_retry_timer_active_ = false;
        }
        return;
    }
    if (input_retry_timer_active_ || hwnd == nullptr) {
        return;
    }
    if (SetTimer(hwnd, kSessionInputRetryTimerId, kSessionInputRetryMs,
                 nullptr) != 0) {
        input_retry_timer_active_ = true;
    }
}

void AppWindow::PollSessionStop(HWND hwnd) noexcept {
    for (auto& entry : tabs_) {
        SessionTab* tab = entry.get();
        if (tab == nullptr) {
            continue;
        }
        if (tab->close_timer_active &&
            (tab->worker == nullptr || tab->worker->WaitForStopped(0))) {
            FinishSessionStop(hwnd, tab);
            // close_after_stop may have destroyed the window under us.
            if (hwnd != nullptr && IsWindow(hwnd) == FALSE) {
                return;
            }
        }
        TabPaneSet* set = FindTabPaneSet(tab->id);
        if (set != nullptr) {
            for (auto& extra : set->extra_panes) {
                if (extra == nullptr || !extra->close_timer_active) {
                    continue;
                }
                if (extra->worker != nullptr &&
                    !extra->worker->WaitForStopped(0)) {
                    continue;
                }
                FinishSessionStop(hwnd, extra.get());
                if (hwnd != nullptr && IsWindow(hwnd) == FALSE) {
                    return;
                }
            }
        }
    }
    CleanupRetiredPanes(hwnd);
    SyncSessionCloseTimer(hwnd);
}

void AppWindow::PollInputRetry(HWND hwnd) noexcept {
    for (auto& entry : tabs_) {
        SessionTab* tab = entry.get();
        if (tab == nullptr) {
            continue;
        }
        if (tab->input_retry_timer_active) {
            // FlushPendingInput re-marks demand only while bytes stay queued.
            tab->input_retry_timer_active = false;
            FlushPendingInput(tab);
        }
        TabPaneSet* set = FindTabPaneSet(tab->id);
        if (set != nullptr) {
            for (auto& extra : set->extra_panes) {
                if (extra == nullptr || !extra->input_retry_timer_active) {
                    continue;
                }
                extra->input_retry_timer_active = false;
                FlushPendingInput(extra.get());
            }
        }
    }
    SyncInputRetryTimer(hwnd);
}

void AppWindow::WaitForAllStoppedShared(unsigned timeout_ms) noexcept {
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    const auto wait_pane = [&](SessionTab* pane) {
        if (pane == nullptr || pane->worker == nullptr) {
            return;
        }
        const ULONGLONG now = GetTickCount64();
        const unsigned remaining =
            now < deadline ? static_cast<unsigned>(deadline - now) : 0;
        pane->worker->WaitForStopped(remaining);
    };
    for (auto& tab : tabs_) {
        if (tab == nullptr) {
            continue;
        }
        wait_pane(tab.get());
        const TabPaneSet* set = FindTabPaneSet(tab->id);
        if (set != nullptr) {
            for (const auto& extra : set->extra_panes) {
                wait_pane(extra.get());
            }
        }
    }
}

void AppWindow::WaitForClosingStoppedShared(unsigned timeout_ms) noexcept {
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    const auto wait_pane = [&](SessionTab* pane) {
        if (pane == nullptr || pane->worker == nullptr ||
            pane->worker->WaitForStopped(0)) {
            return;
        }
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) {
            return;
        }
        const unsigned remaining = static_cast<unsigned>(deadline - now);
        pane->worker->WaitForStopped(remaining);
    };
    for (auto& entry : tabs_) {
        SessionTab* tab = entry.get();
        if (tab == nullptr || !tab->closing ||
            tab->close_wait_polls < kTabCloseForcePolls) {
            continue;
        }
        wait_pane(tab);
        TabPaneSet* set = FindTabPaneSet(tab->id);
        if (set != nullptr) {
            for (auto& extra : set->extra_panes) {
                wait_pane(extra.get());
            }
        }
    }
}

void AppWindow::BeginWindowClose(HWND hwnd) noexcept {
    if (window_close_pending_) {
        return;
    }
    window_close_pending_ = true;
    window_close_fallback_pending_ = false;
    window_close_poll_count_ = 0;
    tab_right_pending_ = false;
    tab_right_target_id_ = 0;
    if (GetCapture() == hwnd) {
        ReleaseCapture();
    }
    CancelImeComposition();
    // Match BeginSessionStop's visible cleanup for the currently active tab:
    // close must not leave a scrollbar/selection capture, selection overlay or
    // edit message behind while the worker drains.
    ResetScrollState();
    ClearEditStatus();

    bool any_worker = false;
    const auto stop_pane = [&](SessionTab* pane) {
        if (pane == nullptr || pane->worker == nullptr) {
            return;
        }
        any_worker = true;
        pane->stop_pending = true;
        pane->input_enabled = false;
        pane->input_failed = false;
        pane->frame_apply_failed = false;
        pane->frame_error.clear();
        pane->pending_input.clear();
        pane->pending_high_surrogate = 0;
        CancelHostKeyPromptForTab(pane->id);
        pane->worker->RequestStop();
    };
    for (auto& tab : tabs_) {
        if (tab == nullptr) {
            continue;
        }
        stop_pane(tab.get());
        TabPaneSet* set = FindTabPaneSet(tab->id);
        if (set != nullptr) {
            for (auto& extra : set->extra_panes) {
                stop_pane(extra.get());
            }
        }
    }
    UpdateMenuState(menu_);
    InvalidateStatusBar();

    if (!any_worker) {
        DestroyWindow(hwnd);
        return;
    }
    if (EnsureCloseTimer(hwnd)) {
        return;
    }

    // Timer allocation is exceptional; use one shared bounded wait across all
    // workers before destroying the HWND. A per-worker wait would scale the UI
    // stall with the tab count.
    WaitForAllStoppedShared(kSessionStopWaitMs);
    DestroyWindow(hwnd);
}

void AppWindow::PollWindowClose(HWND hwnd) noexcept {
    bool all_stopped = true;
    for (auto& tab : tabs_) {
        if (tab == nullptr) {
            continue;
        }
        if (tab->worker != nullptr && !tab->worker->WaitForStopped(0)) {
            all_stopped = false;
            break;
        }
        const TabPaneSet* set = FindTabPaneSet(tab->id);
        if (set != nullptr) {
            for (const auto& extra : set->extra_panes) {
                if (extra != nullptr && extra->worker != nullptr &&
                    !extra->worker->WaitForStopped(0)) {
                    all_stopped = false;
                    break;
                }
            }
        }
        if (!all_stopped) {
            break;
        }
    }
    if (!all_stopped) {
        ++window_close_poll_count_;
        if (window_close_poll_count_ < kTabCloseForcePolls) {
            return;
        }
        WaitForAllStoppedShared(kSessionStopWaitMs);
    }
    if (hwnd != nullptr) {
        KillTimer(hwnd, kTabCloseTimerId);
    }
    tab_close_timer_active_ = false;
    window_close_pending_ = false;
    if (hwnd != nullptr) {
        DestroyWindow(hwnd);
    }
}

AppWindow::~AppWindow() {    // Stop the observer before the HWND and the window-owned state disappear.
    // Normal close uses the asynchronous WM_CLOSE path; this is the bounded
    // teardown fallback for stack unwinding or a caller that destroys the
    // window directly.
    CancelImeComposition();
    host_key_prompts_.CancelAll();
    StopSessionBlocking();
    if (text_font_ != nullptr) {
        DeleteObject(static_cast<HGDIOBJ>(text_font_));
        text_font_ = nullptr;
    }
    if (new_tab_font_ != nullptr) {
        DeleteObject(static_cast<HGDIOBJ>(new_tab_font_));
        new_tab_font_ = nullptr;
    }
    if (gdi_grid_font_ != nullptr) {
        DeleteObject(static_cast<HGDIOBJ>(gdi_grid_font_));
        gdi_grid_font_ = nullptr;
    }
    ReleaseBrushes();
    renderer_.Shutdown();
    if (hwnd_ != nullptr && IsWindow(hwnd_) != FALSE) {
        DestroyWindow(hwnd_);
    }
    if (class_registered_) {
        UnregisterClassW(kWindowClass, instance_);
    }
    if (accelerator_ != nullptr) {
        DestroyAcceleratorTable(accelerator_);
        accelerator_ = nullptr;
    }
    if (menu_ != nullptr) {
        // DestroyWindow owns and destroys an attached menu. Only destroy a
        // menu that was never attached to a window.
        if (!menu_attached_) {
            DestroyMenu(menu_);
        }
        menu_ = nullptr;
    }
}

#ifdef SUTTY_D2D_TEST_HOOKS
void AppWindow::OpenSearchForTesting(std::wstring query) {
    if (SessionTab* focused = FocusedSessionPane()) {
        if (focused->selection_alternate) {
            ClearSelectionForPane(focused);
        }
    }
    search_visible_ = true;
    search_pane_id_ =
        active_tab_ != nullptr ? ActiveFocusedPaneId() : 0;
    search_query_ = std::move(query);
    search_caret_ = search_query_.size();
    search_selection_anchor_ = search_caret_;
    search_pending_high_ = 0;
    search_match_case_ = false;
    search_drag_active_ = false;
    search_scroll_x_ = 0;
    search_pending_ = false;
    search_error_.clear();
    search_matches_.clear();
    search_spans_.clear();
    search_total_matches_ = 0;
    search_current_index_ = 0;
    search_page_offset_ = 0;
    search_page_target_ = 0;
    search_page_request_ = false;
    search_truncated_ = false;
    if (hwnd_ != nullptr) {
        UpdateLayout(hwnd_);
    }
}

void AppWindow::PromptStartFailureForTesting(
    const session::SessionStatus& status) {
    force_start_failure_prompt_for_testing_ = true;
    Session().start_failure_prompted = false;
    MaybePromptStartFailure(hwnd_, status);
    force_start_failure_prompt_for_testing_ = false;
}

void AppWindow::FailNextLayoutRebuildForTesting(bool fail) noexcept {
    g_fail_next_layout_rebuild_for_testing = fail;
}

void AppWindow::FailNextGdiFontFamilyCopyForTesting() noexcept {
    g_fail_next_gdi_font_family_copy_for_testing = true;
}

void AppWindow::FailNextInputRetryTimerForTesting() noexcept {
    g_fail_next_input_retry_timer_for_testing = true;
}

void AppWindow::FailNextSessionDrainTimerForTesting() noexcept {
    g_fail_next_session_drain_timer_for_testing = true;
}

void AppWindow::FailNextWindowClosePostForTesting() noexcept {
    g_fail_next_window_close_post_for_testing = true;
}
#endif

bool AppWindow::Create(int show_command) {
    startup_error_[0] = L'\0';
    if (instance_ == nullptr) {
        return false;
    }
    RefreshHighContrast();
    // SUT-18: Create owns the window, menu and accelerator handles. Re-entering
    // after any of them exists would overwrite the old handles and leak GDI and
    // USER objects. A failure before they are created leaves all of them null,
    // and that path may be retried on the same instance.
    if (hwnd_ != nullptr || menu_ != nullptr || accelerator_ != nullptr) {
        return false;
    }
    if (active_tab_ == nullptr) {
        try {
            auto tab = std::make_unique<SessionTab>();
            tab->id = 0;
            tabs_.push_back(std::move(tab));
            active_tab_ = tabs_.back().get();
        } catch (...) {
            swprintf_s(startup_error_, L"session state allocation failed");
            return false;
        }
    }
    // SUT-31 / ADR-016 §5: without a monospace metric source there is no
    // meaningful terminal grid. Fail before creating any window, menu,
    // renderer or session resources so the user sees one actionable error.
    if (!text_chain_.ready() || !cell_metrics_.valid) {
        FormatStartupFontError();
        return false;
    }

    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    window_class.lpfnWndProc = &AppWindow::WindowProc;
    window_class.hInstance = instance_;
    window_class.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hbrBackground = nullptr;
    window_class.lpszClassName = kWindowClass;

    if (RegisterClassExW(&window_class) == 0) {
        if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
    } else {
        class_registered_ = true;
    }

    menu_ = BuildMenu();
    if (menu_ == nullptr) {
        return false;
    }

    accelerator_entries_ = BuildCommandAccelerators();
    if (accelerator_entries_.empty()) {
        return false;
    }
    accelerator_ = CreateAcceleratorTableW(
        accelerator_entries_.data(),
        static_cast<int>(accelerator_entries_.size()));
    if (accelerator_ == nullptr) {
        return false;
    }

    RECT window_rect{
        0,
        0,
        std::max(kInitialClientWidth, shell_metrics_.minimum_client_width),
        std::max(kInitialClientHeight, shell_metrics_.minimum_client_height)};
    if (AdjustWindowRectEx(&window_rect, kWindowStyle, menu_ != nullptr, 0) == FALSE) {
        return false;
    }

    hwnd_ = CreateWindowExW(
        0,
        kWindowClass,
        kWindowTitle,
        kWindowStyle,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        window_rect.right - window_rect.left,
        window_rect.bottom - window_rect.top,
        nullptr,
        menu_,
        instance_,
        this);
    if (hwnd_ == nullptr) {
        return false;
    }
    menu_attached_ = true;

    // R-01: a lost PostMessage must not leave the mailbox undrained. The timer
    // is intentionally low-frequency because it only covers notification
    // delivery failure; normal wakes still drive the UI immediately.
    bool drain_timer_armed = false;
#ifdef SUTTY_D2D_TEST_HOOKS
    if (g_fail_next_session_drain_timer_for_testing) {
        g_fail_next_session_drain_timer_for_testing = false;
    } else
#endif
    {
        drain_timer_armed = SetTimer(hwnd_, kSessionDrainTimerId,
                                     kSessionDrainIntervalMs, nullptr) != 0;
    }
    session_drain_timer_active_ = drain_timer_armed;
    session_drain_timer_failed_ = !drain_timer_armed;
    if (!drain_timer_armed) {
        diagnostics::Record record{};
        record.event = diagnostics::Event::kUiSessionDrainTimerFailed;
        diagnostics::Emit(record);
    }

    UpdateLayout(hwnd_);

    RECT client{};
    if (GetClientRect(hwnd_, &client) != FALSE) {
        const int client_width = client.right - client.left;
        const int client_height = client.bottom - client.top;
        if (d2d_enabled_ && client_width > 0 && client_height > 0) {
            renderer_.Initialize(
                hwnd_,
                static_cast<unsigned>(client_width),
                static_cast<unsigned>(client_height));
        }
    }

    ShowWindow(hwnd_, show_command);
    UpdateWindow(hwnd_);
    return true;
}

int AppWindow::RunMessageLoop() {
    MSG message{};
    int result = 0;
    while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        if (TranslateAcceleratorMessage(&message)) {
            continue;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (result == -1) {
        return 1;
    }
    return static_cast<int>(message.wParam);
}

LRESULT CALLBACK AppWindow::WindowProc(
    HWND hwnd,
    UINT message,
    WPARAM wparam,
    LPARAM lparam) {
    AppWindow* self = nullptr;
    if (message == WM_NCCREATE) {
        // SUT-24: a malformed WM_NCCREATE (null lparam) must not be
        // dereferenced; refuse NC creation instead of falling through.
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        if (create == nullptr) {
            return FALSE;
        }
        self = static_cast<AppWindow*>(create->lpCreateParams);
        if (self != nullptr) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
            if (self->active_tab_ != nullptr) {
                self->active_tab_->SetNotifyTarget(hwnd);
            }
        }
    } else {
        self = reinterpret_cast<AppWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self != nullptr) {
        try {
            return self->HandleMessage(hwnd, message, wparam, lparam);
        } catch (...) {
            // Last-resort boundary: an allocation failure must not terminate
            // the process. Paint scopes close before control reaches here.
            return 0;
        }
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT AppWindow::HandleMessage(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_GETMINMAXINFO:
        ApplyMinimumSize(hwnd, reinterpret_cast<MINMAXINFO*>(lparam));
        return 0;
    case WM_SIZE:
        if (wparam != SIZE_MINIMIZED) {
            // P1-08a: a composition anchor is client/grid-relative. Reflowing
            // the grid invalidates it, so cancel before the layout changes.
            CancelImeComposition();
            EndDividerDrag();
            UpdateLayout(hwnd);
            // The renderer target follows the client size even when the grid
            // rebuild failed; the next WM_SIZE can retry the text snapshot.
            SyncRendererSize(hwnd);
            SyncSessionGrid(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_TIMER:
        if (wparam == kPaintRetryTimerId) {
            if (!paint_retry_timer_active_) {
                return 0;
            }
            paint_retry_timer_active_ = false;
            KillTimer(hwnd, kPaintRetryTimerId);
            paint_retry_delay_ms_ = 0;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wparam == kTabCloseTimerId) {
            PollCloseTimer(hwnd);
            return 0;
        }
        if (wparam == kSessionDrainTimerId) {
            PollSessionMailbox(hwnd);
            return 0;
        }
        if (wparam == kSelectionAutoScrollTimerId) {
            StepSelectionAutoScroll();
            return 0;
        }
        if (wparam == kTmuxProbeTimerId) {
            PollTmuxProbe(hwnd);
            return 0;
        }
        if (wparam == kTmuxSubmitProbeTimerId) {
            OnTmuxSubmitProbeTimerFired();
            return 0;
        }
        if (wparam == kSearchDebounceTimerId) {
            search_debounce_active_ = false;
            KillTimer(hwnd, kSearchDebounceTimerId);
            if (search_visible_) {
                StartSearchRequest();
            }
            return 0;
        }
        if (wparam == kSessionCloseTimerId) {
            PollSessionStop(hwnd);
            return 0;
        }
        if (wparam == kSessionInputRetryTimerId) {
            PollInputRetry(hwnd);
            return 0;
        }
        if (wparam == kHostKeyPromptRetryTimerId) {
            RetryDeferredHostKeyPrompts(hwnd);
            return 0;
        }
        if (wparam == kCursorBlinkTimerId) {
            if (!cursor_blink_timer_active_ || !CursorBlinkEligible()) {
                UpdateCursorBlink();
                return 0;
            }
            cursor_blink_on_ = !cursor_blink_on_;
            InvalidateCursorCell();
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_CHAR:
        // A history-popup key consumed in WM_KEYDOWN has already caused
        // TranslateMessage to post its WM_CHAR; swallow exactly that char so
        // Tab fill and Esc dismissal never leak into the PTY.
        if (history_popup_suppress_char_ != 0) {
            const wchar_t suppressed = history_popup_suppress_char_;
            history_popup_suppress_char_ = 0;
            if (static_cast<wchar_t>(wparam) == suppressed) {
                return 0;
            }
        }
        // A composition preview must never reach the PTY. The platform also
        // delivers an IME result as WM_CHAR in some layouts; keep suppressing
        // until ENDCOMPOSITION so the GCS_RESULTSTR path stays authoritative.
        if (ime_active_ || ime_result_pending_) {
            return 0;
        }
        if (search_visible_) {
            if (wparam >= 0x20 && wparam != 0x7f) {
                const wchar_t text[] = {static_cast<wchar_t>(wparam), 0};
                AppendSearchText(text);
            }
            return 0;
        }
        HandleSessionChar(static_cast<wchar_t>(wparam));
        return 0;
    case WM_IME_STARTCOMPOSITION: {
        if (ime_ != nullptr) {
            ClearImeLayout();
            ime_active_ = true;
            ime_cancelled_ = false;
            ime_result_seen_ = false;
            ime_result_pending_ = false;
            ++ime_generation_;
            ime_text_.clear();
            ime_caret_ = 0;
            ime_anchor_row_ = 0;
            ime_anchor_column_ = 0;
            const SessionTab* focused = FocusedSessionPane();
            const render::GridLayout* grid = GridForPane(focused);
            if (focused != nullptr) {
                ime_anchor_row_ = focused->cursor.row;
                ime_anchor_column_ = focused->cursor.col;
            }
            if (grid != nullptr && grid->valid && grid->rows > 0 &&
                grid->columns > 0) {
                ime_anchor_row_ =
                    std::min(ime_anchor_row_, grid->rows - 1);
                ime_anchor_column_ =
                    std::min(ime_anchor_column_, grid->columns - 1);
            }
            ime_composition_window_failed_ = false;
            ime_candidate_window_failed_ = false;
            PositionImeCompositionWindow();
            UpdateImeWindowPositionStatus();
        }
        return 0;
    }
    case WM_IME_COMPOSITION: {
        if (ime_ == nullptr) {
            return 0;
        }
        if (!ime_active_) {
            // A late COMPSTR after END/KILLFOCUS must not resurrect a
            // cancelled composition. Only a fresh START opens a new one.
            if (ime_cancelled_) {
                return 0;
            }
            ime_active_ = true;
            ime_result_seen_ = false;
            ++ime_generation_;
        }
        const DWORD flags = static_cast<DWORD>(lparam);
        if ((flags & GCS_RESULTSTR) != 0) {
            if (!ime_result_seen_) {
                CommitImeResult();
            }
            return 0;
        }
        if ((flags & GCS_COMPSTR) != 0 && !ime_result_pending_) {
            std::wstring text;
            const ImeReadResult read =
                ReadImeText(GCS_COMPSTR, &text);
            if (read == ImeReadResult::kOk) {
                ime_text_ = std::move(text);
            } else if (read == ImeReadResult::kTooLarge) {
                SetEditStatus(L"IME composition too long");
                CancelImeComposition();
                return 0;
            } else {
                SetEditStatus(L"IME composition unavailable");
                CancelImeComposition();
                return 0;
            }
        }
        if (!ime_result_pending_ &&
            (flags & (GCS_COMPSTR | GCS_CURSORPOS)) != 0) {
            ReadImeCursor(&ime_caret_);
            RebuildImeLayout();
            PositionImeCompositionWindow();
            PositionImeCandidateWindow();
            UpdateImeWindowPositionStatus();
        }
        return 0;
    }
    case WM_IME_ENDCOMPOSITION: {
        ime_active_ = false;
        ime_cancelled_ = true;
        ime_result_pending_ = false;
        ime_text_.clear();
        ClearImeLayout();
        // A result message may already have cleared the layout and repainted
        // with the block cursor suppressed. END must repaint the anchor cell so
        // the normal cursor cannot stay hidden until an unrelated invalidation.
        const render::GridLayout* grid = GridForPane(FocusedSessionPane());
        if (hwnd_ != nullptr && grid != nullptr && grid->valid &&
            grid->columns > 0 && grid->rows > 0) {
            RECT anchor = grid->CellRect(
                std::min(ime_anchor_row_, grid->rows - 1),
                std::min(ime_anchor_column_, grid->columns - 1));
            InvalidateRect(hwnd_, &anchor, FALSE);
        }
        return 0;
    }
    case WM_IME_CHAR:
        // v1 uses GCS_RESULTSTR as the only commit path. Keep the platform
        // message accounted for, but never let it duplicate the result.
        ++ime_char_count_;
        return 0;
    case WM_IME_SETCONTEXT:
        // P1-08b: when the D2D path can present the inline overlay, suppress
        // only the system composition window. Candidate UI stays enabled and
        // GDI fallback keeps the default system composition window.
        if (wparam != FALSE && ime_ != nullptr && d2d_enabled_ &&
            renderer_.ready() && layout_.valid) {
            lparam &= ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW);
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_SETCURSOR: {
        if (LOWORD(lparam) == HTCLIENT) {
            if (divider_drag_active_) {
                SetCursor(LoadCursorW(nullptr, divider_drag_axis_ ==
                                                   SplitAxis::kColumns
                                                   ? IDC_SIZEWE
                                                   : IDC_SIZENS));
                return TRUE;
            }
            POINT pt{};
            if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt) &&
                ActiveDividerAtPoint(pt.x, pt.y) != nullptr) {
                const PaneDividerInfo* info =
                    ActiveDividerAtPoint(pt.x, pt.y);
                SetCursor(LoadCursorW(nullptr, info->axis ==
                                                   SplitAxis::kColumns
                                                   ? IDC_SIZEWE
                                                   : IDC_SIZENS));
                return TRUE;
            }
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
    case WM_LBUTTONDBLCLK: {
        // P3-02b-1: the second press replaces WM_LBUTTONDOWN. Tabs and the
        // scrollbar keep ownership; a remote mouse click must be re-sent as a
        // fresh press so mouse-aware applications see both clicks.
        ResetCommandClick();
        const int x = GET_X_LPARAM(lparam);
        const int y = GET_Y_LPARAM(lparam);
        if (history_popup_swallow_next_double_click_) {
            history_popup_swallow_next_double_click_ = false;
            left_click_sequence_.Reset();
            return 0;
        }
        if (HandleHistoryPopupMouseDown(hwnd, message, x, y, true)) {
            left_click_sequence_.Reset();
            return 0;
        }
        if (HandleSearchMouseDown(hwnd, x, y, true)) {
            left_click_sequence_.Reset();
            return 0;
        }
        if (ActivateTabAtPoint(hwnd, x, y)) {
            left_click_sequence_.Reset();
            return 0;
        }
        if (SessionTab* pane = PaneAtClientPoint(x, y)) {
            SetFocusedPane(pane->id);
        }
        if (HandleScrollbarMouseDown(message, x, y)) {
            left_click_sequence_.Reset();
            return 0;
        }
        if (ControlPressed() && !ShiftPressed() && !AltPressed()) {
            SessionTab* focused = FocusedSessionPane();
            if (focused != nullptr && focused->tmux_compat_enabled &&
                focused->alt_screen) {
                if (BeginTmuxCtrlClickPositioning(x, y)) {
                    left_click_sequence_.Reset();
                    return 0;
                }
                if (!RemoteMouseReportingAllowed()) {
                    left_click_sequence_.Reset();
                    return 0;
                }
            }
        }
        if (RemoteMouseReportingAllowed() && !ShiftPressed() && !AltPressed()) {
            left_click_sequence_.Reset();
            if (HandleRemoteMouseButton(true, WM_LBUTTONDOWN, x, y)) {
                return 0;
            }
        }
        if (SessionTab* focused = FocusedSessionPane()) {
            if (!ShiftPressed() && !AltPressed() &&
                TmuxAltPlainClickPositioningAllowedForPane(*focused)) {
                // RC-06-4: mouse-off double click still prioritizes local
                // command-line cursor positioning over word selection.
                left_click_sequence_.Reset();
                if (HandleSelectionMouseDown(x, y)) {
                    ArmCommandClick(focused, x, y, false);
                }
                return 0;
            }
        }
        terminal::TextPoint click_cell;
        if (HitTestGridCell(x, y, false, &click_cell)) {
            if (AltPressed()) {
                left_click_sequence_.Reset();
                (void)HandleSelectionMouseDown(x, y);
            } else {
                const unsigned count = left_click_sequence_.Press(
                    GetTickCount64(), click_cell, true, GetDoubleClickTime());
                if (count == 2) {
                    (void)SelectWordAt(click_cell);
                }
            }
        } else if (HandleSelectionMouseDown(x, y)) {
            // RC-05-4: a rapid second click in the tmux alternate screen is
            // a fresh cursor-positioning press, not a local word selection.
            // Mirror the single-click pending state for the following release.
            if (SessionTab* focused = FocusedSessionPane()) {
                ArmCommandClick(focused, x, y, false);
            }
            return 0;
        } else {
            left_click_sequence_.Reset();
        }
        return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        // P1-08d-1: a click is a new user intent. Drop the composition before
        // the scrollbar, remote mouse or selection paths can consume it.
        if (message == WM_LBUTTONDOWN) {
            history_popup_swallow_next_double_click_ = false;
        }
        CancelImeComposition();
        ResetCommandClick();
        if (HandleHistoryPopupMouseDown(hwnd, message, GET_X_LPARAM(lparam),
                                        GET_Y_LPARAM(lparam), false)) {
            left_click_sequence_.Reset();
            return 0;
        }
        // The search strip owns clicks inside its input and buttons before the
        // tab strip or terminal canvas.
        if (message == WM_LBUTTONDOWN &&
            HandleSearchMouseDown(hwnd, GET_X_LPARAM(lparam),
                                  GET_Y_LPARAM(lparam), false)) {
            left_click_sequence_.Reset();
            return 0;
        }
        // P2-01b-2/P2-01b-3: the tab strip owns left clicks before the canvas
        // controls, including the new-tab and close buttons.
        if (message == WM_LBUTTONDOWN &&
            HandleTabStripMouseDown(hwnd, GET_X_LPARAM(lparam),
                                    GET_Y_LPARAM(lparam))) {
            left_click_sequence_.Reset();
            return 0;
        }
        if (message == WM_RBUTTONDOWN &&
            HandleTabStripRightDown(hwnd, GET_X_LPARAM(lparam),
                                    GET_Y_LPARAM(lparam))) {
            left_click_sequence_.Reset();
            return 0;
        }
        // RC-06-6b: divider drag owns the press before pane focus and
        // terminal/remote-mouse paths see it.
        if (message == WM_LBUTTONDOWN &&
            BeginDividerDrag(GET_X_LPARAM(lparam),
                             GET_Y_LPARAM(lparam))) {
            left_click_sequence_.Reset();
            return 0;
        }
        if (message == WM_LBUTTONDOWN) {
            if (SessionTab* pane =
                    PaneAtClientPoint(GET_X_LPARAM(lparam),
                                      GET_Y_LPARAM(lparam))) {
                SetFocusedPane(pane->id);
            }
        }
        // P1-07a-3/F-04: the scrollbar owns this click before both mouse
        // reporting and selection hit-testing.
        if (HandleScrollbarMouseDown(
                message, GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam))) {
            left_click_sequence_.Reset();
            return 0;
        }
        if (message == WM_LBUTTONDOWN &&
            ControlPressed() && !ShiftPressed() && !AltPressed()) {
            SessionTab* focused = FocusedSessionPane();
            if (focused != nullptr && focused->tmux_compat_enabled &&
                focused->alt_screen) {
                if (BeginTmuxCtrlClickPositioning(
                        GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam))) {
                    left_click_sequence_.Reset();
                    return 0;
                }
                if (!RemoteMouseReportingAllowed()) {
                    left_click_sequence_.Reset();
                    return 0;
                }
            }
        }
        terminal::TextPoint click_cell;
        unsigned click_count = 0;
        if (message == WM_LBUTTONDOWN) {
            const bool block_click = AltPressed();
            const bool local_click =
                (!RemoteMouseReportingAllowed() || ShiftPressed() ||
                 block_click) &&
                HitTestGridCell(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam),
                                false, &click_cell);
            if (local_click) {
                if (block_click) {
                    left_click_sequence_.Reset();
                } else {
                    click_count = left_click_sequence_.Press(
                        GetTickCount64(), click_cell, false,
                        GetDoubleClickTime());
                }
            } else {
                left_click_sequence_.Reset();
            }
        }
        if (message == WM_LBUTTONDOWN && click_count == 3) {
            (void)SelectLineAt(click_cell);
            return 0;
        }
        if (message == WM_LBUTTONDOWN && AltPressed() && !ShiftPressed()) {
            SessionTab* focused = FocusedSessionPane();
            if (focused != nullptr && TmuxAltScreenForPane(*focused) &&
                TmuxAltPlainClickPositioningAllowedForPane(*focused)) {
                // RC-06-4: Alt+left never starts block selection on the tmux
                // alternate screen; a plain click still places the cursor when
                // local positioning is allowed (mouse off).
                if (HitTestGridCell(GET_X_LPARAM(lparam),
                                    GET_Y_LPARAM(lparam), false, nullptr)) {
                    left_click_sequence_.Reset();
                    ArmCommandClick(focused, GET_X_LPARAM(lparam),
                                    GET_Y_LPARAM(lparam), false);
                }
                return 0;
            }
        }
        if (HandleRemoteMouseButton(true, message, GET_X_LPARAM(lparam),
                                    GET_Y_LPARAM(lparam))) {
            return 0;
        }
        if (message == WM_LBUTTONDOWN &&
            HandleSelectionMouseDown(
                GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam))) {
            // Text-editor convention: plain left click places the command-line
            // cursor when released without dragging. Shift+click keeps
            // extending an existing selection; Alt+drag keeps block selection.
            if (!ShiftPressed()) {
                if (SessionTab* focused = FocusedSessionPane()) {
                    ArmCommandClick(focused, GET_X_LPARAM(lparam),
                                    GET_Y_LPARAM(lparam), false);
                }
            }
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
    case WM_MOUSEMOVE:
        if (divider_drag_active_) {
            UpdateDividerDrag(GET_X_LPARAM(lparam),
                              GET_Y_LPARAM(lparam));
            return 0;
        }
        if (search_drag_active_) {
            HandleSearchMouseMove(GET_X_LPARAM(lparam),
                                  GET_Y_LPARAM(lparam));
            return 0;
        }
        if (tab_click_suppress_) {
            return 0;
        }
        if (tab_right_pending_) {
            return 0;
        }
        if (HandleHistoryPopupMouseMove(GET_X_LPARAM(lparam),
                                        GET_Y_LPARAM(lparam))) {
            return 0;
        }
        if (HandleScrollbarMouseMove(
                GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam))) {
            return 0;
        }
        if (command_click_pending_) {
            CancelCommandClickIfDragged(GET_X_LPARAM(lparam),
                                           GET_Y_LPARAM(lparam));
        }
        if (tmux_ctrl_click_active_) {
            return 0;
        }
        if (HandleSelectionMouseMove(
                GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam))) {
            return 0;
        }
        if (HandleRemoteMouseMove(GET_X_LPARAM(lparam),
                                  GET_Y_LPARAM(lparam))) {
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
    case WM_RBUTTONUP:
        if (message == WM_LBUTTONUP && divider_drag_active_) {
            UpdateDividerDrag(GET_X_LPARAM(lparam),
                              GET_Y_LPARAM(lparam));
            EndDividerDrag();
            left_click_sequence_.Reset();
            return 0;
        }
        if (message == WM_LBUTTONUP && HandleSearchMouseUp(hwnd)) {
            return 0;
        }
        if (message == WM_LBUTTONUP && tmux_ctrl_click_active_) {
            SessionTab* pane = FocusedSessionPane();
            if (pane != nullptr && pane->id == tmux_ctrl_click_pane_id_) {
                (void)TryCompleteCommandClick(
                    pane, GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
            }
            ClearTmuxCtrlClickGesture();
            ResetCommandClick();
            if (GetCapture() == hwnd_) {
                ReleaseCapture();
            }
            return 0;
        }
        if (const SessionTab* drag_pane = DraggingScrollbarPane()) {
            if (message == drag_pane->scrollbar_drag_button_up) {
                EndScrollbarDrag();
            }
            return 0;
        }
        if (SessionTab* selection_pane = FocusedSessionPane()) {
            if (selection_pane->selection_drag_active) {
                if (message == selection_pane->selection_drag_button_up) {
                    if (message == WM_LBUTTONUP &&
                        TryCompleteCommandClick(
                            selection_pane, GET_X_LPARAM(lparam),
                            GET_Y_LPARAM(lparam))) {
                        return 0;
                    }
                    EndSelectionDrag();
                }
                return 0;
            }
        }
        if (message == WM_RBUTTONUP &&
            HandleTabStripRightUp(hwnd, GET_X_LPARAM(lparam),
                                  GET_Y_LPARAM(lparam))) {
            return 0;
        }
        if (tab_click_suppress_) {
            tab_click_suppress_ = false;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
            return 0;
        }
        if (HandleRemoteMouseButton(false, message, GET_X_LPARAM(lparam),
                                    GET_Y_LPARAM(lparam))) {
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_CAPTURECHANGED:
        search_drag_active_ = false;
        tab_click_suppress_ = false;
        tab_right_pending_ = false;
        tab_right_target_id_ = 0;
        ClearTmuxCtrlClickGesture();
        ResetCommandClick();
        if (!preserve_click_sequence_on_capture_change_) {
            left_click_sequence_.Reset();
        }
        preserve_click_sequence_on_capture_change_ = false;
        ResetScrollbarDrag();
        EndDividerDrag();
        CancelSelectionDrag();
        ReleaseRemoteMouse();
        return 0;
    case WM_MOUSEWHEEL:
        // P2-01b-5b: the pointer position decides ownership. Over the tab strip,
        // plain wheel scrolls tabs; Ctrl+wheel is left to the existing routing.
        if (HandleTabStripWheel(wparam, lparam, false)) {
            return 0;
        }
        if (HandleHistoryPopupWheel(wparam, lparam)) {
            return 0;
        }
        if (HandleRemoteMouseWheel(wparam, lparam)) {
            return 0;
        }
        if (HandleSessionWheel(
                GET_WHEEL_DELTA_WPARAM(wparam),
                (GET_KEYSTATE_WPARAM(wparam) & MK_CONTROL) != 0)) {
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_MOUSEHWHEEL:
        if (HandleTabStripWheel(wparam, lparam, true)) {
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_SYSKEYDOWN:
        // Alt+F4 must retain the system close behavior; Alt+arrow and the
        // other mapped keys are terminal input.
        if (wparam == VK_F4 && AltPressed()) {
            return DefWindowProcW(hwnd, message, wparam, lparam);
        }
        [[fallthrough]];
    case WM_KEYDOWN:
        // Ctrl+F (and legacy Ctrl+Shift+F) opens the local search bar before any
        // font shortcut or terminal key mapping.
        if (SearchShortcutPressed(wparam)) {
            OpenSearch(hwnd);
            return 0;
        }
        if (search_visible_ && HandleSearchKeyDown(hwnd, wparam)) {
            return 0;
        }
        // P3-05: Ctrl+Plus/Minus are app-level font shortcuts and must work
        // even while the IME owns a composition; HandleCommand cancels it.
        if (HandleFontShortcut(hwnd, wparam)) {
            return 0;
        }
        // While the IME owns the composition, arrows/Delete/Home/End belong to
        // the input method. Consume them here instead of sending VT sequences.
        if (ime_active_ || ime_result_pending_) {
            return 0;
        }
        if (HandleHistoryKeyDown(wparam)) {
            return 0;
        }
        if (HandleSessionKeyDown(wparam)) {
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_SYSCHAR: {
        // AUD-25: Alt+letter is terminal Meta input (ESC+char), not a menu
        // mnemonic or a beep. System combinations (Alt+Space, Alt+Enter) and
        // AltGr (Ctrl+Alt) keep the default handling; Alt+F4 is diverted in
        // WM_SYSKEYDOWN before TranslateMessage can post WM_SYSCHAR.
        const bool alt_context =
            (lparam & (static_cast<LPARAM>(1) << 29)) != 0;
        const wchar_t character = static_cast<wchar_t>(wparam);
        const bool printable = character > 0x20 && character != 0x7f &&
                               !IsHighSurrogate(character) &&
                               !IsLowSurrogate(character);
        if (!alt_context || !printable || !AltPressed() || ControlPressed()) {
            return DefWindowProcW(hwnd, message, wparam, lparam);
        }
        if (ime_active_ || ime_result_pending_) {
            return DefWindowProcW(hwnd, message, wparam, lparam);
        }
        if (!search_visible_ && SessionInputAllowed()) {
            HandleSessionAltChar(character);
        }
        return 0;
    }
    case WM_HOTKEY:
        if (HandleFontHotkey(hwnd, static_cast<int>(wparam))) {
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case kSessionNotifyMessage:
        HandleSessionNotification(
            hwnd,
            static_cast<session::SessionNotification>(wparam),
            static_cast<std::uint32_t>(
                static_cast<std::uintptr_t>(lparam)));
        return 0;
    case kHostKeyPromptMessage:
        HandleHostKeyPrompt(
            hwnd, static_cast<std::uint64_t>(wparam),
            static_cast<std::uint32_t>(
                static_cast<std::uintptr_t>(lparam)));
        return 0;
    case WM_INPUTLANGCHANGE:
        // P1-08d-1: the input method changed, so the old composition context
        // cannot be committed reliably. Cancel before the system switches.
        CancelImeComposition();
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_SETFOCUS:
        RegisterFontHotkeys(hwnd);
        UpdateCursorBlink();
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_ACTIVATE:
        // Hotkeys are focus scoped. WM_ACTIVATE is the backstop for a
        // deactivation path that does not deliver WM_KILLFOCUS first.
        if (LOWORD(wparam) == WA_INACTIVE) {
            UnregisterFontHotkeys(hwnd);
            if (history_popup_manual_session_) {
                history_popup_manual_session_ = false;
                HideHistoryPopup();
            }
        } else {
            RegisterFontHotkeys(hwnd);
        }
        UpdateCursorBlink();
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_KILLFOCUS:
        // The IME composition is tied to this window's focus. Clear the local
        // preview before the input method tears down its own context.
        UnregisterFontHotkeys(hwnd);
        CancelImeComposition();
        if (history_popup_manual_session_) {
            history_popup_manual_session_ = false;
            HideHistoryPopup();
        }
        UpdateCursorBlink();
        return DefWindowProcW(hwnd, message, wparam, lparam);
    case WM_SETTINGCHANGE:
        // SUT-26: RefreshDpi owns layout/size/invalidate so one settings change
        // does not lay out or resize the renderer twice. P3-05 adds the
        // high-contrast bit as an independent repaint trigger.
        if (wparam == SPI_SETHIGHCONTRAST) {
            // P3-05a-2: lParam carries the updated HIGHCONTRAST structure for
            // this broadcast. Read it in place instead of calling
            // SPI_GETHIGHCONTRAST: the broadcaster still holds the system
            // settings lock while windows synchronously handle this message,
            // so a SPI_GET call here can deadlock the UI thread.
            bool enabled = high_contrast_;
            if (lparam != 0) {
                const auto* updated =
                    reinterpret_cast<const HIGHCONTRASTW*>(lparam);
                if (updated->cbSize == sizeof(HIGHCONTRASTW)) {
                    enabled = (updated->dwFlags & HCF_HIGHCONTRASTON) != 0;
                }
            }
            const bool changed = enabled != high_contrast_;
            high_contrast_ = enabled;
            g_high_contrast = enabled;
            if (changed) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        {
            const bool dpi_changed = RefreshDpi(hwnd);
            const bool contrast_changed = RefreshHighContrast();
            if (contrast_changed && !dpi_changed) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (dpi_changed) {
                RecoverD2D(hwnd);
            }
        }
        return 0;
    case WM_SYSCOLORCHANGE:
        // The high-contrast theme applies its palette after the setting-change
        // broadcast. Repaint once the system colors actually change, using the
        // cached flag rather than another SPI_GET call.
        if (high_contrast_) {
            InvalidateRect(hwnd, nullptr, FALSE);
        } else {
            // The status strip uses system 3D colors, so a palette change must
            // repaint it even when tabs and canvas keep their fixed palette.
            InvalidateStatusBar();
        }
        return 0;
    case WM_DISPLAYCHANGE:
        // SUT-19: a display change is the low-frequency event that may revive a
        // renderer parked in kUnavailable; WM_PAINT never retries on its own.
        RecoverD2D(hwnd);
        return 0;
    case WM_INITMENUPOPUP:
        UpdateMenuState(reinterpret_cast<HMENU>(wparam));
        return 0;
    case WM_COMMAND:
        HandleCommand(hwnd, wparam);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        OnPaint(hwnd);
        return 0;
    case WM_CLOSE:
        // P2-01b-3: the window may own several workers. Stop all of them and
        // destroy the HWND only after every tab reaches a terminal state.
        BeginWindowClose(hwnd);
        return 0;
    case WM_DESTROY:
        UnregisterFontHotkeys(hwnd);
        CancelImeComposition();
        ResetSessionTimers(hwnd);
        StopSessionBlocking();
        ResetPaintRetry(hwnd);
        renderer_.Shutdown();
        PostQuitMessage(0);
        return 0;
    case WM_NCDESTROY:
        for (auto& tab : tabs_) {
            if (tab != nullptr) {
                tab->ClearNotifyTarget();
            }
        }
        for (auto& set : pane_sets_) {
            if (set == nullptr) {
                continue;
            }
            for (auto& extra : set->extra_panes) {
                if (extra != nullptr) {
                    extra->ClearNotifyTarget();
                }
            }
        }
        renderer_.Shutdown();
        if (menu_attached_) {
            // The window owns this menu; the system destroys it with the
            // window. Drop the stale handle so the destructor cannot destroy it
            // a second time.
            menu_ = nullptr;
            menu_attached_ = false;
        }
        hwnd_ = nullptr;
        layout_ = ShellLayout{};
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return DefWindowProcW(hwnd, message, wparam, lparam);
    default:
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
}

void AppWindow::UpdateLayout(HWND hwnd) {
    ++layout_count_;
    RECT client{};
    if (GetClientRect(hwnd, &client) == FALSE) {
        layout_ = ShellLayout{};
        grid_layout_ = render::GridLayout{};
        grid_damage_valid_ = grid_damage_.Reset(0);
        Session().text_snapshot = render::TextSnapshot{};
        Session().has_screen_snapshot = false;
        Session().cursor.row = 0;
        Session().cursor.col = 0;
        ClearSelection();
        return;
    }
    try {
        layout_ = ComputeShellLayout(
            client.right - client.left,
            client.bottom - client.top,
            dpi_,
            search_visible_);
        UpdateGridLayout();
        // P2-01b-5b: viewport width changes the number of fit slots. Clamp the
        // scroll cursor first, then bring the active tab back into view if the
        // resize clipped it.
        ClampTabStripScroll();
        EnsureActiveTabVisible();
    } catch (const std::bad_alloc&) {
        ResetLayoutAfterFailure();
    } catch (const std::length_error&) {
        ResetLayoutAfterFailure();
    }
}

void AppWindow::ResetLayoutAfterFailure() noexcept {
    // Keep the new shell layout, but do not expose a partially built snapshot
    // or a grid whose dimensions no longer match it. The next layout pass retries.
    grid_layout_ = render::GridLayout{};
    grid_damage_valid_ = false;
    Session().text_snapshot.rows.clear();
    Session().has_screen_snapshot = false;
    Session().cursor.row = 0;
    Session().cursor.col = 0;
    Session().cursor.visible = false;
    StopCursorBlink();
    ClearSelection();
}

unsigned AppWindow::LayoutCellWidth() const noexcept {
    if (cell_metrics_.valid) {
        return cell_metrics_.cell_width;
    }
    // P1-04a explicit fallback: keep the P1-03 placeholder if the DWrite
    // chain cannot provide a metric font, so the shell still lays out.
    return static_cast<unsigned>(
        std::max(0, dpi_.ScaleDipX(render::kPlaceholderCellWidthDip)));
}

unsigned AppWindow::LayoutCellHeight() const noexcept {
    if (cell_metrics_.valid) {
        return cell_metrics_.cell_height;
    }
    return static_cast<unsigned>(
        std::max(0, dpi_.ScaleDipY(render::kPlaceholderCellHeightDip)));
}

bool AppWindow::RebuildPaneLayoutForSet(TabPaneSet* set,
                                        unsigned cell_width,
                                        unsigned cell_height) {
    if (set == nullptr || set->group == nullptr) {
        return false;
    }
    PaneTree& tree = set->group->tree();
    if (set->maximized_pane_id != 0 &&
        (tree.pane_count() <= 1 ||
         !tree.Contains(set->maximized_pane_id))) {
        set->maximized_pane_id = 0;
    }
    PaneLayout next;
    if (set->maximized_pane_id != 0) {
        PaneTree maximized_tree(set->maximized_pane_id);
        next = ComputePaneLayout(layout_.canvas, maximized_tree, dpi_,
                                 cell_width, cell_height);
    } else {
        next = ComputePaneLayout(layout_.canvas, tree, dpi_, cell_width,
                                 cell_height);
    }
    const bool valid = next.valid;
    set->pane_layout = std::move(next);
    return valid;
}

void AppWindow::RebuildAllPaneLayouts(unsigned cell_width,
                                      unsigned cell_height) {
    for (auto& tab : tabs_) {
        if (tab == nullptr || tab->id == 0) {
            continue;
        }
        if (TabPaneSet* set = FindTabPaneSet(tab->id)) {
            if (set->group != nullptr) {
                (void)RebuildPaneLayoutForSet(set, cell_width, cell_height);
            }
        }
    }
}

void AppWindow::RefreshActivePaneGridFromLayout() noexcept {
    if (active_tab_ == nullptr || !layout_.valid) {
        return;
    }
    TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set == nullptr || !set->pane_layout.valid) {
        return;
    }
    const PaneLayoutEntry* entry = set->pane_layout.Find(active_tab_->id);
    render::GridLayout next = render::ComputeGridLayout(
        layout_.canvas, LayoutCellWidth(), LayoutCellHeight());
    if (entry != nullptr && entry->grid.valid) {
        next = entry->grid;
    } else if (set->pane_layout.entries.size() == 1 &&
               set->pane_layout.entries[0].grid.valid) {
        // An extra pane is maximized: RebuildPaneLayoutForSet builds a
        // single-node PaneTree, so ComputePaneLayout always yields exactly
        // this one entry; this branch is the normal maximized-extra-pane path
        // and reflects the single visible entry's grid rather than leaving
        // the previous tab's grid_layout_ in place. `next` keeps the
        // whole-canvas ComputeGridLayout value above only as a defensive
        // fallback for a valid layout whose single entry has no usable grid.
        next = set->pane_layout.entries[0].grid;
    }
    grid_layout_ = next;
    grid_damage_valid_ = grid_damage_.Reset(grid_layout_.rows);
    if (grid_damage_valid_) {
        grid_damage_.MarkAll();
    }
}

const PaneLayout* AppWindow::ActivePaneLayout() const noexcept {
    if (active_tab_ == nullptr) {
        return nullptr;
    }
    const TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set == nullptr || !set->pane_layout.valid) {
        return nullptr;
    }
    return &set->pane_layout;
}

SessionTab* AppWindow::FocusedSessionPane() noexcept {
    if (active_tab_ == nullptr) {
        return nullptr;
    }
    const TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set != nullptr && set->group != nullptr) {
        const std::uint32_t focused_id = set->group->tree().focused_pane_id();
        if (focused_id != 0) {
            const SessionTab* pane = set->FindPane(focused_id);
            if (pane != nullptr) {
                return const_cast<SessionTab*>(pane);
            }
        }
    }
    return active_tab_;
}

const SessionTab* AppWindow::FocusedSessionPane() const noexcept {
    if (active_tab_ == nullptr) {
        return nullptr;
    }
    const TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set != nullptr && set->group != nullptr) {
        const std::uint32_t focused_id = set->group->tree().focused_pane_id();
        if (focused_id != 0) {
            const SessionTab* pane = set->FindPane(focused_id);
            if (pane != nullptr) {
                return pane;
            }
        }
    }
    return active_tab_;
}

const SessionTab* AppWindow::TabFocusPane(
    const SessionTab& tab) const noexcept {
    const TabPaneSet* set = FindTabPaneSet(tab.id);
    if (set != nullptr && set->group != nullptr && set->group->valid()) {
        const std::uint32_t focused_id =
            set->group->tree().focused_pane_id();
        if (focused_id != 0 && focused_id != tab.id) {
            const SessionTab* extra = set->FindPane(focused_id);
            if (extra != nullptr && !extra->pane_retired) {
                return extra;
            }
        }
    }
    return &tab;
}

SessionTab* AppWindow::SearchTargetPane() noexcept {
    if (search_pane_id_ != 0) {
        SessionTab* pane = FindSessionPane(search_pane_id_);
        if (pane != nullptr) {
            return pane;
        }
    }
    return FocusedSessionPane();
}

const SessionTab* AppWindow::SearchTargetPane() const noexcept {
    if (search_pane_id_ != 0) {
        const SessionTab* pane = FindSessionPane(search_pane_id_);
        if (pane != nullptr) {
            return pane;
        }
    }
    return FocusedSessionPane();
}

std::uint32_t AppWindow::ActiveFocusedPaneId() const noexcept {
    if (active_tab_ == nullptr) {
        return 0;
    }
    const TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set != nullptr && set->group != nullptr) {
        return set->group->tree().focused_pane_id();
    }
    return active_tab_->id;
}

void AppWindow::CancelFocusScopedOperations() noexcept {
    // Focus transfer ends operations scoped to the previous focused pane.
    // Cancel them before changing the target so the old pane still owns its
    // invalidation anchor and drag/capture state. RC-05-2: probe state is also
    // focus-scoped and must fail closed immediately.
    if (SessionTab* old_focused = FocusedSessionPane()) {
        if (old_focused->selection_alternate) {
            ClearSelectionForPane(old_focused);
        }
        ClearTmuxProbeStateForPane(old_focused);
    }
    StopTmuxProbeTimer(hwnd_);
    CancelHistoryPopup();
    CancelImeComposition();
    CancelSelectionDrag();
    EndScrollbarDrag();
    EndDividerDrag();
    StopSelectionAutoScroll();
    if (search_visible_) {
        CloseSearch(hwnd_, false);
    }
}

void AppWindow::ApplyFocusedPaneChangeSideEffects() noexcept {
    // The overlay cache belongs to the focused pane. Recompute it for the new
    // focus so a preserved non-focused selection is restored on refocus.
    RefreshSelectionSpans();
    cursor_blink_on_ = true;
    UpdateCursorBlink();
    RefreshTmuxProbeScheduling(hwnd_, true);
    UpdateMenuState(menu_);
    if (hwnd_ != nullptr) {
        InvalidateStatusBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool AppWindow::SetFocusedPane(std::uint32_t pane_id) noexcept {
    if (active_tab_ == nullptr || pane_id == 0) {
        return false;
    }
    const SessionTab* current = FocusedSessionPane();
    if (current != nullptr && current->id == pane_id) {
        return false;
    }
    TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set == nullptr || set->group == nullptr ||
        !set->group->tree().Contains(pane_id)) {
        return false;
    }
    if (set->maximized_pane_id != 0 &&
        pane_id != set->maximized_pane_id) {
        return false;
    }
    SessionTab* target =
        pane_id == active_tab_->id ? active_tab_ : set->FindPane(pane_id);
    if (target == nullptr || target->pane_retired) {
        return false;
    }
    CancelFocusScopedOperations();
    if (!set->group->tree().SetFocus(pane_id)) {
        return false;
    }
    ApplyFocusedPaneChangeSideEffects();
    return true;
}

SessionTab* AppWindow::PaneAtClientPoint(int x, int y) noexcept {
    PaneRenderView views[kMaxPanesPerTab]{};
    const unsigned count = CollectActivePaneViews(views, kMaxPanesPerTab);
    POINT point{x, y};
    for (unsigned i = 0; i < count; ++i) {
        if (views[i].pane != nullptr &&
            PtInRect(&views[i].clip, point) != FALSE) {
            return views[i].pane;
        }
    }
    return nullptr;
}

bool AppWindow::ActivePaneIsMaximized() const noexcept {
    const TabPaneSet* set =
        active_tab_ == nullptr ? nullptr : FindTabPaneSet(active_tab_->id);
    return set != nullptr && set->maximized_pane_id != 0;
}

#ifdef SUTTY_D2D_TEST_HOOKS
bool AppWindow::pane_maximized_for_testing() const noexcept {
    return ActivePaneIsMaximized();
}

std::uint32_t AppWindow::pane_maximized_pane_id_for_testing() const noexcept {
    const TabPaneSet* set =
        active_tab_ == nullptr ? nullptr : FindTabPaneSet(active_tab_->id);
    return set == nullptr ? 0 : set->maximized_pane_id;
}
#endif

bool AppWindow::CanTogglePaneMaximize() const noexcept {
    if (hwnd_ == nullptr || modal_depth_ > 0 || window_close_pending_) {
        return false;
    }
    const SessionTab* primary = active_tab_;
    if (primary == nullptr || primary->id == 0 || primary->closing) {
        return false;
    }
    const TabPaneSet* set = FindTabPaneSet(primary->id);
    return set != nullptr && set->group != nullptr && set->group->valid() &&
           set->group->tree().pane_count() > 1;
}

void AppWindow::ApplyPaneLayoutAfterMaximizeChange() noexcept {
    if (active_tab_ == nullptr) {
        return;
    }
    TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set == nullptr || set->group == nullptr) {
        return;
    }
    (void)RebuildPaneLayoutForSet(set, LayoutCellWidth(), LayoutCellHeight());
    if (hwnd_ != nullptr) {
        try {
            UpdateLayout(hwnd_);
            SyncSessionGrid(hwnd_);
        } catch (...) {
        }
    }
    RefreshActivePaneGridFromLayout();
    RefreshSelectionSpans();
    UpdateMenuState(menu_);
    if (hwnd_ != nullptr) {
        InvalidateStatusBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void AppWindow::RefreshActivePaneLayoutVisibility() noexcept {
    if (active_tab_ == nullptr) {
        return;
    }
    TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set == nullptr || !set->pane_layout.valid) {
        return;
    }
    const auto refresh = [this, set](SessionTab* pane) {
        if (pane == nullptr) {
            return;
        }
        const bool hidden = set->pane_layout.Find(pane->id) == nullptr;
        const bool was_hidden = pane->layout_hidden;
        pane->layout_hidden = hidden;
        if (!was_hidden || hidden || pane->worker == nullptr) {
            return;
        }
        // CR25-I1: the pane missed every frame while hidden. Ask the worker
        // for a full repaint with the same activation transition a background
        // tab uses, then drain whatever is ready right away; the forced full
        // frame is published asynchronously and applied by the next wake-up.
        pane->worker->SetPresentationActive(false);
        pane->worker->SetPresentationActive(true);
        try {
            DrainSessionFrameForPane(pane);
        } catch (...) {
        }
    };
    refresh(active_tab_);
    for (const std::unique_ptr<SessionTab>& extra : set->extra_panes) {
        if (extra != nullptr) {
            refresh(extra.get());
        }
    }
}

bool AppWindow::TogglePaneMaximize() noexcept {
    if (!CanTogglePaneMaximize()) {
        return false;
    }
    TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set == nullptr || set->group == nullptr) {
        return false;
    }
    EndDividerDrag();
    CancelSelectionDrag();
    EndScrollbarDrag();
    if (set->maximized_pane_id != 0) {
        set->maximized_pane_id = 0;
    } else {
        set->maximized_pane_id = set->group->tree().focused_pane_id();
    }
    ApplyPaneLayoutAfterMaximizeChange();
    return true;
}

const PaneDividerInfo* AppWindow::ActiveDividerAtPoint(int x,
                                                       int y) const noexcept {
    if (active_tab_ == nullptr) {
        return nullptr;
    }
    const TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set == nullptr || set->group == nullptr ||
        set->maximized_pane_id != 0 || !set->pane_layout.valid) {
        return nullptr;
    }
    const int slop =
        std::max(1, static_cast<int>(dpi_.ScaleDipX(kPaneDividerHitSlopDip)));
    for (const PaneDividerInfo& info : set->pane_layout.divider_infos) {
        if (info.axis == SplitAxis::kColumns) {
            if (x >= info.rect.left - slop &&
                x < info.rect.right + slop && y >= info.rect.top &&
                y < info.rect.bottom) {
                return &info;
            }
        } else {
            if (y >= info.rect.top - slop &&
                y < info.rect.bottom + slop && x >= info.rect.left &&
                x < info.rect.right) {
                return &info;
            }
        }
    }
    return nullptr;
}

bool AppWindow::BeginDividerDrag(int x, int y) noexcept {
    if (hwnd_ == nullptr || modal_depth_ > 0 || window_close_pending_) {
        return false;
    }
    const PaneDividerInfo* info = ActiveDividerAtPoint(x, y);
    if (info == nullptr || active_tab_ == nullptr) {
        return false;
    }
    ResetCommandClick();
    CancelSelectionDrag();
    EndScrollbarDrag();
    divider_drag_active_ = true;
    divider_drag_tab_id_ = active_tab_->id;
    divider_drag_path_bits_ = info->path_bits;
    divider_drag_path_depth_ = info->path_depth;
    divider_drag_axis_ = info->axis;
    divider_drag_parent_ = info->parent_rect;
    divider_drag_thickness_ = std::max(1, info->thickness);
    divider_drag_grab_px_ =
        info->axis == SplitAxis::kColumns ? x - info->rect.left
                                          : y - info->rect.top;
    divider_drag_last_ratio_ = info->ratio_permille;
    SetCapture(hwnd_);
    return true;
}

void AppWindow::UpdateDividerDrag(int x, int y) noexcept {
    if (!divider_drag_active_ || hwnd_ == nullptr) {
        return;
    }
    TabPaneSet* set = FindTabPaneSet(divider_drag_tab_id_);
    if (set == nullptr || set->group == nullptr ||
        set->maximized_pane_id != 0) {
        EndDividerDrag();
        return;
    }
    const RECT& parent = divider_drag_parent_;
    const bool columns = divider_drag_axis_ == SplitAxis::kColumns;
    const int extent =
        columns ? parent.right - parent.left : parent.bottom - parent.top;
    const int usable = extent - divider_drag_thickness_;
    if (usable <= 0) {
        return;
    }
    const int desired_first =
        (columns ? x - divider_drag_grab_px_ - parent.left
                 : y - divider_drag_grab_px_ - parent.top);
    int lo = kMinSplitRatioPermille;
    int hi = kMaxSplitRatioPermille;
    const int min_px = std::max(
        1, static_cast<int>(columns ? dpi_.ScaleDipX(kPaneMinContentDip)
                                    : dpi_.ScaleDipY(kPaneMinContentDip)));
    if (usable >= min_px * 2) {
        const int pixel_lo =
            (min_px * 1000 + usable - 1) / usable;
        const int pixel_hi = ((usable - min_px) * 1000) / usable;
        if (pixel_lo <= pixel_hi) {
            lo = std::max(lo, pixel_lo);
            hi = std::min(hi, pixel_hi);
        }
    }
    if (lo > hi) {
        lo = kMinSplitRatioPermille;
        hi = kMaxSplitRatioPermille;
    }
    const int raw_ratio =
        static_cast<int>((static_cast<long long>(desired_first) * 1000) /
                         usable);
    const int ratio = std::clamp(raw_ratio, lo, hi);
    if (ratio == divider_drag_last_ratio_) {
        return;
    }
    if (!set->group->tree().SetSplitRatio(divider_drag_path_bits_,
                                          divider_drag_path_depth_, ratio)) {
        return;
    }
    divider_drag_last_ratio_ = ratio;
    try {
        UpdateLayout(hwnd_);
        SyncSessionGrid(hwnd_);
    } catch (...) {
    }
    InvalidateStatusBar();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::EndDividerDrag() noexcept {
    if (!divider_drag_active_) {
        return;
    }
    divider_drag_active_ = false;
    divider_drag_tab_id_ = 0;
    divider_drag_path_bits_ = 0;
    divider_drag_path_depth_ = 0;
    if (hwnd_ != nullptr && GetCapture() == hwnd_) {
        ReleaseCapture();
    }
}

const render::GridLayout* AppWindow::GridForPane(
    const SessionTab* pane) const noexcept {
    if (pane == nullptr || active_tab_ == nullptr) {
        return nullptr;
    }
    const TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set != nullptr && set->pane_layout.valid) {
        const PaneLayoutEntry* entry = set->pane_layout.Find(pane->id);
        if (entry != nullptr) {
            return &entry->grid;
        }
    }
    return pane == active_tab_ ? &grid_layout_ : nullptr;
}

unsigned AppWindow::CollectActivePaneViews(PaneRenderView* views,
                                           unsigned capacity) const noexcept {
    if (views == nullptr || capacity == 0 || active_tab_ == nullptr ||
        !layout_.valid) {
        return 0;
    }
    const TabPaneSet* set = FindTabPaneSet(active_tab_->id);
    if (set != nullptr && set->group != nullptr && set->pane_layout.valid &&
        !set->pane_layout.entries.empty()) {
        const std::uint32_t focused_id = set->group->tree().focused_pane_id();
        unsigned count = 0;
        for (const PaneLayoutEntry& entry : set->pane_layout.entries) {
            if (count >= capacity) {
                break;
            }
            // TabPaneSet::FindPane only searches the extra pane list; the
            // primary pane is owned by tabs_ and pointed to by active_tab_.
            const SessionTab* const_pane =
                entry.pane_id == active_tab_->id
                    ? active_tab_
                    : set->FindPane(entry.pane_id);
            if (const_pane == nullptr) {
                continue;
            }
            SessionTab* pane = const_cast<SessionTab*>(const_pane);
            PaneRenderView& view = views[count++];
            view.pane = pane;
            view.grid = &entry.grid;
            view.clip = entry.rect;
            view.focused = entry.pane_id == focused_id;
            view.primary = pane == active_tab_;
        }
        if (count > 0) {
            return count;
        }
    }
    views[0].pane = active_tab_;
    views[0].grid = &grid_layout_;
    views[0].clip = layout_.canvas;
    views[0].focused = true;
    views[0].primary = true;
    return 1;
}

app::ScrollbarGeometry AppWindow::ScrollbarGeometryForPane(
    const SessionTab& pane, const render::GridLayout& grid) const noexcept {
    app::ScrollbarLayoutInput input;
    if (grid.valid && grid.columns != 0 && grid.rows != 0) {
        const long long left = grid.origin_x;
        const long long top = grid.origin_y;
        const long long right =
            left + static_cast<long long>(grid.columns) * grid.cell_width;
        const long long bottom =
            top + static_cast<long long>(grid.rows) * grid.cell_height;
        input.track = app::ViewRect{
            static_cast<int>(left),
            static_cast<int>(top),
            static_cast<int>(right),
            static_cast<int>(bottom)};
    }
    input.width_px = std::max(1, dpi_.ScaleDipX(app::kScrollbarWidthDip));
    input.rows = grid.rows;
    input.scroll_offset = pane.scroll_target_offset;
    input.scroll_max_offset = pane.alt_screen ? 0 : pane.scroll_max_offset;
    input.min_thumb_px = app::kScrollbarMinThumbPx;
    return app::ComputeScrollbarGeometry(input);
}

std::vector<SelectionSpan> AppWindow::BuildSelectionSpansForPane(
    const SessionTab& pane, const render::GridLayout& grid) const {
    std::vector<SelectionSpan> next;
    if (!grid.valid || grid.columns == 0 || !pane.selection.HasSelection()) {
        return next;
    }
    const std::vector<app::ViewSpan> views =
        pane.selection.SpansFor(pane.visible_line_ids, grid.columns);
    next.reserve(views.size());
    for (const app::ViewSpan& view : views) {
        next.push_back(SelectionSpan{
            view.row, view.first_column, view.column_count});
    }
    return next;
}

bool AppWindow::AnyActivePaneMissingGlyph() const noexcept {
    PaneRenderView views[kMaxPanesPerTab]{};
    const unsigned count = CollectActivePaneViews(views, kMaxPanesPerTab);
    for (unsigned i = 0; i < count; ++i) {
        if (views[i].pane != nullptr && views[i].pane->missing_glyph_prompt) {
            return true;
        }
    }
    return active_tab_ != nullptr && active_tab_->missing_glyph_prompt;
}

void AppWindow::UpdateGridLayout() {
    const unsigned cell_width = LayoutCellWidth();
    const unsigned cell_height = LayoutCellHeight();
    const render::GridLayout legacy =
        render::ComputeGridLayout(layout_.canvas, cell_width, cell_height);
    const auto same_grid_geometry = [](const render::GridLayout& a,
                                       const render::GridLayout& b) {
        return a.valid && b.valid &&
               a.cell_width == b.cell_width &&
               a.cell_height == b.cell_height &&
               a.columns == b.columns && a.rows == b.rows &&
               a.origin_x == b.origin_x && a.origin_y == b.origin_y &&
               a.canvas.left == b.canvas.left &&
               a.canvas.top == b.canvas.top &&
               a.canvas.right == b.canvas.right &&
               a.canvas.bottom == b.canvas.bottom;
    };

    // P4-07 P2-1/P3-3: every tab keeps its own per-pane geometry. Capture the
    // active tab's extra-pane grids first so any pane whose own grid changed can
    // drop old selection/snapshot state even when the primary grid stayed put.
    struct OldPaneGrid {
        std::uint32_t pane_id = 0;
        render::GridLayout grid{};
    };
    OldPaneGrid old_extras[kMaxPanesPerTab]{};
    unsigned old_extra_count = 0;
    if (active_tab_ != nullptr) {
        const TabPaneSet* active_set = FindTabPaneSet(active_tab_->id);
        if (active_set != nullptr && active_set->pane_layout.valid) {
            for (const std::unique_ptr<SessionTab>& extra :
                 active_set->extra_panes) {
                if (extra == nullptr ||
                    old_extra_count >= kMaxPanesPerTab) {
                    continue;
                }
                const PaneLayoutEntry* entry =
                    active_set->pane_layout.Find(extra->id);
                if (entry != nullptr) {
                    old_extras[old_extra_count].pane_id = extra->id;
                    old_extras[old_extra_count].grid = entry->grid;
                    ++old_extra_count;
                }
            }
        }
    }

    // The active tab's primary pane drives the existing window-level
    // grid_layout_/damage path; single-pane tabs resolve to the legacy layout.
    RebuildAllPaneLayouts(cell_width, cell_height);
    render::GridLayout updated = legacy;
    if (active_tab_ != nullptr) {
        const TabPaneSet* set = FindTabPaneSet(active_tab_->id);
        if (set != nullptr && set->pane_layout.valid) {
            const PaneLayoutEntry* entry =
                set->pane_layout.Find(active_tab_->id);
            if (entry != nullptr && entry->grid.valid) {
                updated = entry->grid;
            }
        }
    }

    const bool changed = !same_grid_geometry(grid_layout_, updated);
    const bool dimensions_changed =
        !grid_layout_.valid || !updated.valid ||
        grid_layout_.columns != updated.columns ||
        grid_layout_.rows != updated.rows;

    grid_layout_ = updated;
    if (changed) {
        // A moved/resized track invalidates the mouse-to-thumb grab origin.
        CancelScrollbarDrag();
        // P1-07b-3: column/row geometry is part of the selection address;
        // never map old absolute columns onto a reflowed grid. Every pane in
        // the active tab reflows with the window/font/DPI.
        ClearActivePaneSelections();
        // SUT-29: only a real grid change may replace the injected/current
        // snapshot. An external terminal snapshot stays valid while only cell
        // metrics or origin change; a row/column change has no matching
        // snapshot and falls back to the static sample until P1-06b publishes
        // a new one.
        //
        // P1-06b b-3 D9: once a real frame has been accepted, a temporary lack
        // of a matching frame must not resurrect the static sample. Clear the
        // stale grid content instead; the next accepted frame fills it.
        // CR25-01R: judge primary snapshot invalidation from the primary
        // pane's own target grid in the rebuilt pane layout, not window-level
        // grid_layout_ (which follows a maximized extra pane while the
        // hidden primary pane keeps its own grid and worker size).
        bool primary_entry_known = false;
        bool primary_visible_in_layout = true;
        render::GridLayout primary_target_grid{};
        if (active_tab_ != nullptr) {
            const TabPaneSet* active_set = FindTabPaneSet(active_tab_->id);
            if (active_set != nullptr && active_set->pane_layout.valid) {
                primary_entry_known = true;
                const PaneLayoutEntry* primary_entry =
                    active_set->pane_layout.Find(active_tab_->id);
                if (primary_entry != nullptr && primary_entry->grid.valid) {
                    primary_target_grid = primary_entry->grid;
                } else {
                    primary_visible_in_layout = false;
                }
            }
        }
        // O-2: a primary already cleared for a pending frame is blank on
        // purpose; a cell/origin-only geometry change must not re-run the
        // clear path (ResetScrollState, missing_glyph_prompt reset) again.
        const bool primary_pending_blank =
            !Session().has_screen_snapshot &&
            Session().text_snapshot.rows.empty();
        const bool primary_dimensions_changed =
            !primary_entry_known
                ? (dimensions_changed && !primary_pending_blank)
                : (primary_visible_in_layout && !primary_pending_blank &&
                   !PaneViewMatchesGrid(Session(), primary_target_grid));
        if (primary_dimensions_changed) {
            Session().missing_glyph_prompt = false;
        }
        if (primary_dimensions_changed &&
            Session().has_received_screen_snapshot) {
            ClearTextSnapshotForPendingFrame();
        } else if (primary_visible_in_layout &&
                   !Session().has_screen_snapshot &&
                   !Session().has_received_screen_snapshot) {
            RebuildEmptyTextSnapshot();
        }
    }

    // P4-07 P3-3: extra panes have no static sample; a changed grid dimensions
    // invalidates their retained snapshot/scroll state just like the primary.
    if (active_tab_ != nullptr) {
        TabPaneSet* active_set = FindTabPaneSet(active_tab_->id);
        if (active_set != nullptr && active_set->pane_layout.valid) {
            for (const std::unique_ptr<SessionTab>& extra :
                 active_set->extra_panes) {
                if (extra == nullptr) {
                    continue;
                }
                const PaneLayoutEntry* entry =
                    active_set->pane_layout.Find(extra->id);
                if (entry == nullptr) {
                    continue;
                }
                render::GridLayout old_grid{};
                for (unsigned i = 0; i < old_extra_count; ++i) {
                    if (old_extras[i].pane_id == extra->id) {
                        old_grid = old_extras[i].grid;
                        break;
                    }
                }
                const render::GridLayout& new_grid = entry->grid;
                if (same_grid_geometry(old_grid, new_grid)) {
                    continue;
                }
                ClearSelectionForPane(extra.get());
                const bool extra_dimensions_changed =
                    !old_grid.valid || !new_grid.valid ||
                    old_grid.columns != new_grid.columns ||
                    old_grid.rows != new_grid.rows;
                if (extra_dimensions_changed) {
                    ClearPaneTextSnapshotForPendingFrame(extra.get());
                    ClampPaneCursorToGrid(extra.get(), new_grid);
                }
            }
        }
    }
    if (changed || !grid_damage_valid_) {
        grid_damage_valid_ = grid_damage_.Reset(grid_layout_.rows);
        if (grid_damage_valid_) {
            grid_damage_.MarkAll();
        }
    }

    ClampCursorToGrid();
    if (ime_active_) {
        // P1-08b: font size / DPI / grid changes can alter the anchor and the
        // wide-cluster wrapping. Keep the local preview but rebuild its cells.
        RebuildImeLayout();
    }
    RefreshSearchSpans();
}

void AppWindow::RebuildEmptyTextSnapshot() {
    Session().has_screen_snapshot = false;
    Session().text_snapshot = render::TextSnapshot{};
    if (!grid_layout_.valid || grid_layout_.columns == 0 || grid_layout_.rows == 0) {
        return;
    }

    Session().text_snapshot.rows.resize(grid_layout_.rows);
#ifdef SUTTY_D2D_TEST_HOOKS
    ThrowIfLayoutRebuildFailureForTesting();
#endif
    for (render::TextRow& row : Session().text_snapshot.rows) {
        row.cells.resize(grid_layout_.columns);
    }
}

void AppWindow::ClampCursorToGrid() {
    if (!grid_layout_.valid) {
        Session().cursor.row = 0;
        Session().cursor.col = 0;
        return;
    }
    Session().cursor.row = std::min(Session().cursor.row, grid_layout_.rows - 1);
    Session().cursor.col = std::min(Session().cursor.col, grid_layout_.columns - 1);
}

void AppWindow::InvalidateGridRows() {
    if (hwnd_ == nullptr || !layout_.valid || !grid_layout_.valid) {
        return;
    }

    if (!grid_damage_valid_) {
        // The damage bitmap could not be resized. Fall back to invalidating the
        // whole canvas; painting still draws a complete frame.
        InvalidateRect(hwnd_, &layout_.canvas, FALSE);
        InvalidateShellTextAreas();
        return;
    }

    if (grid_damage_.empty()) {
        return;
    }

    if (grid_damage_.full()) {
        InvalidateRect(hwnd_, &layout_.canvas, FALSE);
        InvalidateShellTextAreas();
        return;
    }

    for (unsigned row = 0; row < grid_layout_.rows; ++row) {
        if (!grid_damage_.IsRowDirty(row)) {
            continue;
        }
        const RECT row_rect = grid_layout_.RowRect(row);
        if (row_rect.right > row_rect.left && row_rect.bottom > row_rect.top) {
            InvalidateRect(hwnd_, &row_rect, FALSE);
        }
    }
    InvalidateShellTextAreas();
}

// SUT-16: the D2D frame presents the whole render target, while the GDI text
// pass is clipped to the BeginPaint update region. Any grid invalidation that
// triggers a D2D frame therefore wipes TABS/STATUS text outside the invalid
// rectangles. Re-invalidating the strip areas keeps the text pass able to
// repaint them; the two-step presentation itself is unchanged.
void AppWindow::InvalidateShellTextAreas() {
    if (hwnd_ == nullptr || !d2d_enabled_ || !layout_.valid) {
        return;
    }

    if (layout_.tab_strip.right > layout_.tab_strip.left &&
        layout_.tab_strip.bottom > layout_.tab_strip.top) {
        InvalidateRect(hwnd_, &layout_.tab_strip, FALSE);
    }
    if (layout_.status_bar.right > layout_.status_bar.left &&
        layout_.status_bar.bottom > layout_.status_bar.top) {
        InvalidateRect(hwnd_, &layout_.status_bar, FALSE);
    }
}

bool AppWindow::CursorBlinkEligible() const noexcept {
    const SessionTab* focused = FocusedSessionPane();
    return hwnd_ != nullptr && focused != nullptr &&
           focused->has_screen_snapshot && focused->cursor.visible &&
           focused->cursor.blink && GetFocus() == hwnd_;
}

void AppWindow::InvalidateCursorCell() noexcept {
    const SessionTab* focused = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(focused);
    if (hwnd_ == nullptr || focused == nullptr || grid == nullptr ||
        !grid->valid || focused->cursor.row >= grid->rows) {
        return;
    }
    const RECT row_rect = grid->RowRect(focused->cursor.row);
    if (row_rect.right > row_rect.left && row_rect.bottom > row_rect.top) {
        InvalidateRect(hwnd_, &row_rect, FALSE);
    }
}

void AppWindow::StopCursorBlink() noexcept {
    const bool was_on = cursor_blink_on_;
    if (hwnd_ != nullptr && cursor_blink_timer_active_) {
        KillTimer(hwnd_, kCursorBlinkTimerId);
    }
    cursor_blink_timer_active_ = false;
    cursor_blink_on_ = true;
    if (!was_on) {
        InvalidateCursorCell();
    }
}

void AppWindow::UpdateCursorBlink() noexcept {
    if (!CursorBlinkEligible()) {
        StopCursorBlink();
        return;
    }
    if (cursor_blink_timer_active_) {
        return;
    }
    cursor_blink_on_ = true;
    if (SetTimer(hwnd_, kCursorBlinkTimerId, kCursorBlinkIntervalMs, nullptr) != 0) {
        cursor_blink_timer_active_ = true;
    }
    // A failed SetTimer leaves the cursor solid; the next state change retries.
    InvalidateCursorCell();
}

#ifdef SUTTY_D2D_TEST_HOOKS
bool AppWindow::AdvanceCursorBlinkForTesting() noexcept {
    const SessionTab* focused = FocusedSessionPane();
    if (!cursor_blink_timer_active_ || focused == nullptr ||
        !focused->cursor.blink || !focused->cursor.visible) {
        return false;
    }
    cursor_blink_on_ = !cursor_blink_on_;
    InvalidateCursorCell();
    return true;
}
#endif

bool AppWindow::SetCursorCell(unsigned row, unsigned col) {
    if (!grid_layout_.valid || row >= grid_layout_.rows || col >= grid_layout_.columns) {
        return false;
    }
    if (row == Session().cursor.row && col == Session().cursor.col) {
        return true;
    }

    const unsigned old_row = Session().cursor.row;
    Session().cursor.row = row;
    Session().cursor.col = col;
    // A move is a visible cursor activity; restart the blink phase in the
    // solid state so the user can find the new cell immediately.
    cursor_blink_on_ = true;
    UpdateCursorBlink();
    grid_damage_.MarkRow(old_row);
    grid_damage_.MarkRow(row);
    InvalidateGridRows();
    return true;
}

bool AppWindow::SetScreenSnapshot(
    const terminal::ScreenSnapshot& snapshot,
    terminal::TerminalError* error) noexcept {
    if (active_tab_ == nullptr) {
        if (error != nullptr) {
            error->Clear();
            SetSnapshotError(error, terminal::TerminalErrorCode::kNotInitialized);
        }
        return false;
    }
    return SetScreenSnapshotForPane(&Session(), grid_layout_, snapshot, error);
}

bool AppWindow::SetScreenSnapshotForPane(
    SessionTab* pane, const render::GridLayout& grid,
    const terminal::ScreenSnapshot& snapshot,
    terminal::TerminalError* error) noexcept {
    if (error != nullptr) {
        error->Clear();
    }
    if (pane == nullptr || !grid.valid || grid.rows == 0 || grid.columns == 0) {
        SetSnapshotError(error, terminal::TerminalErrorCode::kNotInitialized);
        return false;
    }
    if (snapshot.rows == 0 || snapshot.cols == 0 ||
        snapshot.rows != grid.rows ||
        snapshot.cols != grid.columns ||
        snapshot.lines.size() != snapshot.rows ||
        snapshot.cursor.row >= snapshot.rows ||
        snapshot.cursor.column >= snapshot.cols) {
        SetSnapshotError(error, terminal::TerminalErrorCode::kInvalidArgument);
        return false;
    }

    try {
        // Build the complete frame off to the side. A rejected or failed
        // snapshot must leave the previous visible frame and cursor untouched.
        render::TextSnapshot converted;
        std::vector<std::uint64_t> visible_line_ids;
        converted.rows.resize(snapshot.rows);
        visible_line_ids.reserve(snapshot.rows);
        for (unsigned row = 0; row < snapshot.rows; ++row) {
            render::TextRow& target_row = converted.rows[row];
            target_row.cells.resize(snapshot.cols);
            const terminal::SnapshotRow& source_row = snapshot.lines[row];
            visible_line_ids.push_back(source_row.line_id);
            const std::size_t count =
                std::min(source_row.cells.size(),
                         static_cast<std::size_t>(snapshot.cols));
            for (std::size_t column = 0; column < count; ++column) {
                const terminal::Cell& source = source_row.cells[column];
                if (source.width_cells == 0) {
                    render::TextCell tail;
                    tail.width_cells = 0;
                    target_row.cells[column] = std::move(tail);
                    continue;
                }
                ConvertScreenCell(source, snapshot.reverse,
                                  &target_row.cells[column]);
            }

            // Normalise malformed width metadata instead of letting a bad
            // snapshot create an orphan tail or draw a wide glyph off-grid.
            for (std::size_t column = 0; column < target_row.cells.size(); ++column) {
                render::TextCell& cell = target_row.cells[column];
                if (cell.width_cells == 2) {
                    if (column + 1 >= target_row.cells.size()) {
                        cell.width_cells = 1;
                    } else {
                        render::TextCell tail;
                        tail.width_cells = 0;
                        target_row.cells[column + 1] = std::move(tail);
                    }
                } else if (cell.width_cells == 0 &&
                           (column == 0 ||
                            target_row.cells[column - 1].width_cells != 2)) {
                    // Width 0 is only meaningful immediately after a width-2
                    // lead. Turn an orphan tail into a blank single cell.
                    cell.width_cells = 1;
                }
            }
        }

        render::GridCursor cursor;
        cursor.row = snapshot.cursor.row;
        cursor.col = snapshot.cursor.column;
        // P2-06c-2: read-only tabs may apply a retained final frame, but the
        // text must never bring back an input cursor or a blink timer.
        cursor.visible = snapshot.cursor.visible && !pane->read_only;
        cursor.blink = snapshot.cursor.blink;
        cursor.shape = snapshot.cursor.shape;

        // P1-08d-2: entering the alternate screen replaces the cursor/grid
        // context. Cancel the old composition before publishing that frame;
        // repeated alt-screen frames and normal frames keep it alive.
        // History tracking is only for primary-screen shell input: reset it
        // on both transitions so vim/htop keystrokes never become commands or
        // a stale line prefix after returning.
        if (snapshot.alt_screen != pane->alt_screen) {
            pane->command_history.ResetCurrentLine();
            if (pane == FocusedSessionPane()) {
                if (snapshot.alt_screen) {
                    CancelImeComposition();
                }
                CancelHistoryPopup();
            }
        }
        if (snapshot.mouse_mode == 0) {
            if (pane == FocusedSessionPane()) {
                ReleaseRemoteMouse();
            } else {
                // An unfocused pane must not clear the focused pane's capture.
                pane->remote_mouse_button_down = false;
                pane->remote_mouse_capture = false;
                pane->remote_mouse_button = terminal::MouseButton::kNone;
                pane->remote_wheel_remainder = 0;
                pane->remote_mouse_x = 0;
                pane->remote_mouse_y = 0;
            }
        }

        const render::GridCursor previous_cursor = pane->cursor;
        const bool cursor_changed =
            previous_cursor.row != cursor.row ||
            previous_cursor.col != cursor.col ||
            previous_cursor.visible != cursor.visible ||
            previous_cursor.blink != cursor.blink ||
            previous_cursor.shape != cursor.shape;

        pane->text_snapshot = std::move(converted);
        pane->visible_line_ids = std::move(visible_line_ids);
        pane->cursor = cursor;
        pane->has_screen_snapshot = true;
        pane->has_received_screen_snapshot = true;
        const bool is_primary = pane == active_tab_;
        const bool is_focused = pane == FocusedSessionPane();
        if (is_primary || pane == SearchTargetPane()) {
            RefreshSearchSpans();
        }
        if (cursor_changed && is_focused) {
            // A style or position change must be visible even if the previous
            // phase happened to be the off half of a blink.
            cursor_blink_on_ = true;
        }
        if (is_focused) {
            UpdateCursorBlink();
        }
        pane->missing_glyph_prompt = false;
        if (snapshot.alt_screen) {
            ClearSelectionForPane(pane);
        } else if (is_focused) {
            RefreshSelectionSpans();
        }
        if (is_primary) {
            grid_damage_.MarkAll();
            InvalidateGridRows();
        } else if (hwnd_ != nullptr) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return true;
    } catch (const std::bad_alloc&) {
        SetSnapshotError(error, terminal::TerminalErrorCode::kAllocationFailure);
        return false;
    } catch (const std::length_error&) {
        SetSnapshotError(error, terminal::TerminalErrorCode::kAllocationFailure);
        return false;
    }
}

bool AppWindow::AttachHostKeyVerifier(ssh::SshSessionConfig* config,
                                     std::uint32_t tab_id) {
    if (config == nullptr) {
        return false;
    }

    // P2-05a-1 / RC-04-1: every jump hop and the target are independent SSH
    // peers with independent host keys. Attach the same prompt/trust bridge to
    // all of them, but never replace a verifier explicitly supplied by caller.
    const bool attach_target = !config->endpoint.host_key_verifier;
    bool attach_any_jump = false;
    for (const ssh::SshJumpHopConfig& jump : config->jumps) {
        if (!jump.endpoint.host_key_verifier) {
            attach_any_jump = true;
            break;
        }
    }
    if (!attach_target && !attach_any_jump) {
        return true;
    }

    bool target_assigned = false;
    std::vector<std::size_t> jump_indices;
    try {
        const std::uint8_t jump_count = static_cast<std::uint8_t>(
            config->jumps.size() <= 255 ? config->jumps.size() : 255);
        auto make_verifier = [this, tab_id](std::uint8_t jump_index,
                                            std::uint8_t chain_jumps) {
            return [this, tab_id, jump_index,
                    chain_jumps](const ssh::HostKeyInfo& host_key) {
                ssh::HostKeyInfo located = host_key;
                located.jump_index = jump_index;
                located.jump_count = chain_jumps;
                return host_key_prompts_.Request(
                    located, tab_id,
                    [this](std::uint64_t request_id,
                           std::uint32_t owner_tab,
                           const ssh::HostKeyInfo&) {
                        return hwnd_ != nullptr &&
                               PostMessageW(
                                   hwnd_, kHostKeyPromptMessage,
                                   static_cast<WPARAM>(request_id),
                                   static_cast<LPARAM>(owner_tab)) != FALSE;
                    });
            };
        };
        if (attach_target) {
            config->endpoint.host_key_verifier = make_verifier(0, jump_count);
            target_assigned = true;
        }
        for (std::size_t i = 0; i < config->jumps.size(); ++i) {
            ssh::SshJumpHopConfig& jump = config->jumps[i];
            if (!jump.endpoint.host_key_verifier) {
                jump.endpoint.host_key_verifier = make_verifier(
                    static_cast<std::uint8_t>(i + 1), jump_count);
                jump_indices.push_back(i);
            }
        }
    } catch (...) {
        if (target_assigned) {
            config->endpoint.host_key_verifier = {};
        }
        for (const std::size_t index : jump_indices) {
            config->jumps[index].endpoint.host_key_verifier = {};
        }
        return false;
    }
    return true;
}

bool AppWindow::StartSession(
    ssh::SshSessionConfig config,
    session::SessionError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (hwnd_ == nullptr) {
        config.ClearSecrets();
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kNotInitialized;
            error->detail = L"window has not been created";
        }
        return false;
    }
    if (LiveSessionCount() >= session::kMaxLiveSessions) {
        // Reject before allocating a SessionTab or asking the factory for a
        // worker. The caller's credentials must not outlive the failed start.
        config.ClearSecrets();
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kCapacity;
            error->detail = kLiveSessionCapacityDetail;
        }
        SetEditStatus(kLiveSessionCapacityStatus);
        return false;
    }

    const unsigned columns =
        grid_layout_.valid && grid_layout_.columns != 0 ? grid_layout_.columns : 80;
    const unsigned rows =
        grid_layout_.valid && grid_layout_.rows != 0 ? grid_layout_.rows : 24;
    config.terminal.columns = columns;
    config.terminal.rows = rows;

    auto tab = std::make_unique<SessionTab>();
    tab->id = AllocatePaneId();
    tab->SetNotifyTarget(hwnd_);
    if (!AttachHostKeyVerifier(&config, tab->id)) {
        config.ClearSecrets();
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kAllocationFailure;
            error->detail = L"unable to install the host key verifier";
        }
        return false;
    }

    std::unique_ptr<session::SessionWorker> worker;
#ifdef SUTTY_D2D_TEST_HOOKS
    if (worker_factory_for_testing_ != nullptr) {
        // P2-01a-4: keep the production StartSession sequence (tab creation,
        // active publication, field initialization) while substituting only
        // the concrete worker allocation.
        worker = worker_factory_for_testing_(std::move(config), tab.get());
    } else
#endif
    {
        worker = session::CreateSessionWorker(std::move(config), tab.get());
    }
    if (worker == nullptr) {
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kAllocationFailure;
            error->detail = L"unable to allocate the session worker";
        }
        return false;
    }

    // P2-01a-3: the tab owns the worker now. Publish the object before Start()
    // so a fast kStateChanged message can be routed to this tab; the UI still
    // installs the worker pointer before returning to the message loop.
    SessionTab* new_tab = tab.get();
    tabs_.push_back(std::move(tab));
    EnsureTabPaneSet(new_tab);
    SetActiveSessionTab(new_tab);
    // P2-02b-1 keeps the historical StartSession contract: a synchronous
    // Start() failure leaves the tab and its failed worker owned by the window
    // so main.cpp / callers can report it. The dialog path opts into rollback
    // separately.
    return StartWorkerOnActiveTab(new_tab, std::move(worker), columns, rows,
                                  false, error);
}

bool AppWindow::StartSessionOnTab(
    SessionTab* tab, ssh::SshSessionConfig config,
    bool rollback_on_start_failure, session::SessionError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (hwnd_ == nullptr) {
        config.ClearSecrets();
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kNotInitialized;
            error->detail = L"window has not been created";
        }
        return false;
    }
    if (tab == nullptr || tab->id == 0 || tab->closing ||
        FindSessionTab(tab->id) != tab) {
        config.ClearSecrets();
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kInvalidArgument;
            error->detail = L"session tab is not available";
        }
        return false;
    }
    if (tab->worker != nullptr) {
        config.ClearSecrets();
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kBusy;
            error->detail = L"this tab already owns a session";
        }
        return false;
    }
    if (LiveSessionCount() >= session::kMaxLiveSessions) {
        // A pre-existing blank tab may still reach this seam via a stale
        // command or an internal caller. Leave it blank and reject before the
        // host-key verifier and worker are allocated.
        config.ClearSecrets();
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kCapacity;
            error->detail = kLiveSessionCapacityDetail;
        }
        SetEditStatus(kLiveSessionCapacityStatus);
        return false;
    }

    const unsigned columns =
        grid_layout_.valid && grid_layout_.columns != 0 ? grid_layout_.columns : 80;
    const unsigned rows =
        grid_layout_.valid && grid_layout_.rows != 0 ? grid_layout_.rows : 24;
    config.terminal.columns = columns;
    config.terminal.rows = rows;
    tab->connection_host = config.endpoint.host;
    tab->connection_user = config.endpoint.user;
    tab->connection_port = config.endpoint.port;
    BindSharedHistoryForPane(tab);
    if (!AttachHostKeyVerifier(&config, tab->id)) {
        config.ClearSecrets();
        if (rollback_on_start_failure) {
            ResetSessionTabToBlank(tab);
        }
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kAllocationFailure;
            error->detail = L"unable to install the host key verifier";
        }
        return false;
    }

    std::unique_ptr<session::SessionWorker> worker;
#ifdef SUTTY_D2D_TEST_HOOKS
    if (worker_factory_for_testing_ != nullptr) {
        worker = worker_factory_for_testing_(std::move(config), tab);
    } else
#endif
    {
        worker = session::CreateSessionWorker(std::move(config), tab);
    }
    if (worker == nullptr) {
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kAllocationFailure;
            error->detail = L"unable to allocate the session worker";
        }
        return false;
    }
    return StartWorkerOnActiveTab(tab, std::move(worker), columns, rows,
                                  rollback_on_start_failure, error);
}

bool AppWindow::StartWorkerOnActiveTab(
    SessionTab* tab, std::unique_ptr<session::SessionWorker> worker,
    unsigned columns, unsigned rows, bool rollback_on_start_failure,
    session::SessionError* error) {
    if (tab == nullptr || worker == nullptr) {
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kInvalidArgument;
            error->detail = L"session worker is not available";
        }
        return false;
    }
    if (!SetActiveSessionTab(tab)) {
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kInvalidArgument;
            error->detail = L"session tab cannot be activated";
        }
        return false;
    }

    bool started = false;
    try {
        started = worker->Start(error);
    } catch (...) {
        if (error != nullptr) {
            error->code = session::SessionErrorCode::kAllocationFailure;
            error->detail = L"session worker start threw";
        }
    }
    if (!started && rollback_on_start_failure) {
        ResetSessionTabToBlank(tab);
        return false;
    }

    tab->start_failure_prompted = !started;
    tab->worker = std::move(worker);
    tab->grid_columns = columns;
    tab->grid_rows = rows;
    tab->frame_gate = session::SessionFrameGate{};
    tab->frame_gate.Reset(columns, rows);
    tab->stop_pending = false;
    tab->close_after_stop = false;
    tab->input_enabled = started;
    tab->input_failed = false;
    tab->frame_apply_failed = false;
    tab->frame_error.clear();
    ClearEditStatus();
    tab->last_state = session::SessionState::kIdle;
    tab->remote_history_request_id = 0;
    ClearCdPredictionForPane(tab);
    tab->command_history.ClearRemoteEntries();
    tab->last_frame.reset();
    tab->read_only = false;
    tab->pending_input.clear();
    tab->pending_high_surrogate = 0;
    ResetScrollState();
    UpdateMenuState(menu_);
    InvalidateStatusBar();
    return started;
}

void AppWindow::ResetSessionTabToBlank(SessionTab* tab) noexcept {
    std::size_t index = tabs_.size();
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i].get() == tab) {
            index = i;
            break;
        }
    }
    if (tab == nullptr) {
        return;
    }
    ClearTmuxProbeStateForPane(tab);
    if (tab == FocusedSessionPane()) {
        StopTmuxProbeTimer(hwnd_);
    }
    InvalidateHistoryPathCacheForPane(tab);
    if (index == tabs_.size()) {
        // P4-07 P1-2: a background extra pane can also become blank after a
        // host-key rejection or start failure. Replace it in place while
        // preserving its pane id and the rest of the group.
        for (auto& set : pane_sets_) {
            if (set == nullptr) {
                continue;
            }
            for (auto& extra : set->extra_panes) {
                if (extra.get() != tab) {
                    continue;
                }
                CancelHostKeyPromptForTab(tab->id);
                tab->ClearNotifyTarget();
                tab->worker.reset();
                std::unique_ptr<SessionTab> replacement;
                try {
                    replacement = std::make_unique<SessionTab>();
                } catch (...) {
                    tab->grid_columns = 0;
                    tab->grid_rows = 0;
                    tab->input_enabled = false;
                    tab->read_only = true;
                    tab->last_state = session::SessionState::kFailed;
                    tab->start_failure_prompted = true;
                    return;
                }
                replacement->id = tab->id;
                replacement->SetNotifyTarget(hwnd_);
                extra = std::move(replacement);
                return;
            }
        }
        return;
    }

    CancelHostKeyPromptForTab(tab->id);
    const bool was_active = active_tab_ == tab;
    tab->ClearNotifyTarget();
    if (tab->id != 0) {
        RemoveTabPaneSet(tab->id);
    }
    tab->worker.reset();
    std::unique_ptr<SessionTab> replacement;
    try {
        replacement = std::make_unique<SessionTab>();
    } catch (...) {
        // OOM is already a failed session; keep the tab object alive but mark
        // it read-only so it cannot be mistaken for a blank input target.
        tab->grid_columns = 0;
        tab->grid_rows = 0;
        tab->input_enabled = false;
        tab->read_only = true;
        tab->last_state = session::SessionState::kFailed;
        tab->start_failure_prompted = true;
        if (was_active) {
            RestoreActiveTabView();
            UpdateMenuState(menu_);
            InvalidateStatusBar();
        }
        return;
    }
    replacement->id = tab->id;
    replacement->SetNotifyTarget(hwnd_);
    tabs_[index] = std::move(replacement);
    EnsureTabPaneSet(tabs_[index].get());
    if (was_active) {
        active_tab_ = tabs_[index].get();
        RestoreActiveTabView();
        UpdateMenuState(menu_);
        InvalidateStatusBar();
        if (hwnd_ != nullptr) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
}

bool AppWindow::StartNewSessionFromDialog(bool* canceled,
                                          ConnectionDraft initial_draft,
                                          ConnectionDialogOptions dialog_options,
                                          std::wstring* error_message) noexcept {
    if (canceled != nullptr) {
        *canceled = false;
    }
    if (error_message != nullptr) {
        try {
            error_message->clear();
        } catch (...) {
        }
    }
    auto record_error = [error_message](std::wstring_view message) noexcept {
        if (error_message == nullptr) {
            return;
        }
        try {
            error_message->assign(message);
        } catch (...) {
            try {
                error_message->clear();
            } catch (...) {
            }
        }
    };
    if (!CanCreateSessionTab()) {
        record_error(L"无法新建标签页");
        return false;
    }
    if (!CanStartNewSession()) {
        SetEditStatus(kLiveSessionCapacityStatus);
        record_error(kLiveSessionCapacityStatus);
        return false;
    }

    ConnectionDraft draft = std::move(initial_draft);
    ConnectionDialogResult result;
    try {
        ModalScope modal(&modal_depth_);
        if (connection_dialog_factory_for_testing_ != nullptr) {
            result = connection_dialog_factory_for_testing_(hwnd_, &draft);
        } else {
            result = ShowConnectionDialog(hwnd_, &draft, dialog_options);
        }
    } catch (...) {
        // The draft destructor zeroes any secret that was entered.
        SetEditStatus(L"连接对话框失败");
        record_error(L"连接对话框失败");
        return false;
    }
    if (result.outcome == ConnectionDialogOutcome::kCanceled) {
        if (canceled != nullptr) {
            *canceled = true;
        }
        return false;
    }
    if (result.outcome != ConnectionDialogOutcome::kAccepted) {
        const std::wstring_view message =
            result.error.empty() ? std::wstring_view(L"连接对话框失败")
                                 : std::wstring_view(result.error);
        SetEditStatus(message);
        record_error(message);
        return false;
    }
    return StartNewSessionFromDraft(std::move(draft), error_message);
}

bool AppWindow::StartNewSessionFromDraft(ConnectionDraft draft,
                                         std::wstring* error_message) noexcept {
    if (error_message != nullptr) {
        try {
            error_message->clear();
        } catch (...) {
        }
    }
    auto record_error = [error_message](std::wstring_view message) noexcept {
        if (error_message == nullptr) {
            return;
        }
        try {
            error_message->assign(message);
        } catch (...) {
            try {
                error_message->clear();
            } catch (...) {
            }
        }
    };
    auto fail = [this, &record_error](std::wstring_view message) noexcept {
        SetEditStatus(message);
        record_error(message);
        return false;
    };
    if (!CanCreateSessionTab()) {
        record_error(L"无法新建标签页");
        return false;
    }
    if (!CanStartNewSession()) {
        return fail(kLiveSessionCapacityStatus);
    }

    ssh::SshSessionConfig config;
    try {
        ConnectionDraftError draft_error;
        if (!BuildSshSessionConfig(std::move(draft), &config, &draft_error)) {
            return fail(draft_error.message.empty() ? L"连接信息无效"
                                                    : draft_error.message);
        }
    } catch (...) {
        config.ClearSecrets();
        return fail(L"连接信息无效");
    }

    return StartNewSessionFromConfig(std::move(config), error_message);
}

bool AppWindow::StartNewSessionFromConfig(ssh::SshSessionConfig config,
                                          std::wstring* error_message) noexcept {
    if (error_message != nullptr) {
        try {
            error_message->clear();
        } catch (...) {
        }
    }
    auto record_error = [error_message](std::wstring_view message) noexcept {
        if (error_message == nullptr) {
            return;
        }
        try {
            error_message->assign(message);
        } catch (...) {
            try {
                error_message->clear();
            } catch (...) {
            }
        }
    };
    auto fail = [this, &record_error](std::wstring_view message) noexcept {
        SetEditStatus(message);
        record_error(message);
        return false;
    };
    if (!CanCreateSessionTab()) {
        config.ClearSecrets();
        record_error(L"无法新建标签页");
        return false;
    }
    if (!CanStartNewSession()) {
        config.ClearSecrets();
        return fail(kLiveSessionCapacityStatus);
    }

    // Re-check capacity before allocating anything for the new tab. This also
    // preserves the dialog contract where the modal loop may change capacity.
    if (!CanCreateSessionTab() || !CanStartNewSession()) {
        config.ClearSecrets();
        return fail(kLiveSessionCapacityStatus);
    }

    // Keep the new tab provisional until worker->Start succeeds: no blank tab
    // is visible or selectable on cancel, dialog/validation failure, worker
    // allocation failure or synchronous start failure.
    std::unique_ptr<SessionTab> tab;
    try {
        tab = std::make_unique<SessionTab>();
        tab->id = AllocatePaneId();
        tab->SetNotifyTarget(hwnd_);
        // Reserve now so publishing after Start cannot allocate.
        tabs_.reserve(tabs_.size() + 1);
    } catch (...) {
        config.ClearSecrets();
        return fail(L"无法新建标签页");
    }

    const unsigned columns =
        grid_layout_.valid && grid_layout_.columns != 0 ? grid_layout_.columns : 80;
    const unsigned rows =
        grid_layout_.valid && grid_layout_.rows != 0 ? grid_layout_.rows : 24;
    config.terminal.columns = columns;
    config.terminal.rows = rows;
    try {
        tab->connection_host = config.endpoint.host;
        tab->connection_user = config.endpoint.user;
        tab->connection_port = config.endpoint.port;
    } catch (...) {
        config.ClearSecrets();
        tab->ClearNotifyTarget();
        return fail(L"无法新建标签页");
    }
    BindSharedHistoryForPane(tab.get());
    if (!AttachHostKeyVerifier(&config, tab->id)) {
        config.ClearSecrets();
        tab->ClearNotifyTarget();
        return fail(L"会话启动失败");
    }
    // Pre-create the pane set too, so the only work after Start is publishing
    // already-owned state.
    if (EnsureTabPaneSet(tab.get()) == nullptr) {
        config.ClearSecrets();
        tab->ClearNotifyTarget();
        return fail(L"无法新建标签页");
    }

    std::unique_ptr<session::SessionWorker> worker;
    try {
#ifdef SUTTY_D2D_TEST_HOOKS
        if (worker_factory_for_testing_ != nullptr) {
            worker = worker_factory_for_testing_(std::move(config), tab.get());
        } else
#endif
        {
            worker = session::CreateSessionWorker(std::move(config), tab.get());
        }
    } catch (...) {
        worker.reset();
    }
    if (worker == nullptr) {
        CancelHostKeyPromptForTab(tab->id);
        tab->ClearNotifyTarget();
        RemoveTabPaneSet(tab->id);
        return fail(L"会话启动失败");
    }

    session::SessionError start_error;
    bool started = false;
    try {
        started = worker->Start(&start_error);
    } catch (...) {
        started = false;
    }
    if (!started) {
        CancelHostKeyPromptForTab(tab->id);
        tab->ClearNotifyTarget();
        RemoveTabPaneSet(tab->id);
        try {
            worker->RequestStop();
        } catch (...) {
        }
        worker.reset();
        return fail(L"会话启动失败");
    }

    SessionTab* raw = tab.get();
    raw->worker = std::move(worker);
    raw->grid_columns = columns;
    raw->grid_rows = rows;
    raw->frame_gate = session::SessionFrameGate{};
    raw->frame_gate.Reset(columns, rows);
    raw->stop_pending = false;
    raw->close_after_stop = false;
    raw->input_enabled = true;
    raw->input_failed = false;
    raw->frame_apply_failed = false;
    raw->frame_error.clear();
    raw->last_state = session::SessionState::kIdle;
    raw->last_frame.reset();
    raw->read_only = false;
    raw->pending_input.clear();
    raw->pending_high_surrogate = 0;
    raw->start_failure_prompted = false;

    tabs_.push_back(std::move(tab));
    ClearEditStatus();
    SetActiveSessionTab(raw);
    ResetScrollState();
    try {
        UpdateMenuState(menu_);
        InvalidateStatusBar();
    } catch (...) {
        // The session is already live and published; status/menu refresh must
        // not report a start failure or drop the tab.
    }
    return true;
}

bool AppWindow::CanSplitActivePane(SplitDirection direction) const noexcept {
    if (hwnd_ == nullptr || modal_depth_ > 0 || window_close_pending_) {
        return false;
    }
    const SessionTab* primary = active_tab_;
    if (primary == nullptr || primary->id == 0 || primary->closing) {
        return false;
    }
    const TabPaneSet* set = FindTabPaneSet(primary->id);
    if (set == nullptr || set->group == nullptr || !set->group->valid() ||
        set->maximized_pane_id != 0) {
        return false;
    }
    if (!set->group->tree().CanSplit(SplitAxisForDirection(direction)) ||
        LiveSessionCount() >= session::kMaxLiveSessions) {
        return false;
    }
    const std::uint32_t focused_id = set->group->tree().focused_pane_id();
    return focused_id != 0 && FindSessionPane(focused_id) != nullptr;
}

bool AppWindow::CanCloseActivePane() const noexcept {
    if (hwnd_ == nullptr || modal_depth_ > 0 || window_close_pending_) {
        return false;
    }
    const SessionTab* primary = active_tab_;
    if (primary == nullptr || primary->id == 0 || primary->closing) {
        return false;
    }
    const TabPaneSet* set = FindTabPaneSet(primary->id);
    if (set == nullptr || set->group == nullptr || !set->group->valid()) {
        return false;
    }
    if (!set->group->tree().CanClosePane()) {
        return false;
    }
    const std::uint32_t focused_id = set->group->tree().focused_pane_id();
    return focused_id != 0 && FindSessionPane(focused_id) != nullptr;
}

bool AppWindow::StartSplitPaneFromDialog(SplitDirection direction,
                                         bool* canceled,
                                         ConnectionDraft initial_draft) noexcept {
    if (canceled != nullptr) {
        *canceled = false;
    }
    if (!CanSplitActivePane(direction)) {
        return false;
    }
    SessionTab* target_primary = active_tab_;
    TabPaneSet* target_set = FindTabPaneSet(target_primary->id);
    if (target_set == nullptr || target_set->group == nullptr) {
        return false;
    }
    const std::uint32_t target_tab_id = target_primary->id;
    const std::uint32_t target_focus_id =
        target_set->group->tree().focused_pane_id();

    ssh::SshSessionConfig config;
    try {
        ConnectionDraft draft = std::move(initial_draft);
        ConnectionDialogResult result;
        {
            ModalScope modal(&modal_depth_);
            if (connection_dialog_factory_for_testing_ != nullptr) {
                result = connection_dialog_factory_for_testing_(hwnd_, &draft);
            } else {
                result = ShowConnectionDialog(hwnd_, &draft);
            }
        }
        if (result.outcome == ConnectionDialogOutcome::kCanceled) {
            if (canceled != nullptr) {
                *canceled = true;
            }
            return false;
        }
        if (result.outcome != ConnectionDialogOutcome::kAccepted) {
            SetEditStatus(result.error.empty() ? L"连接对话框失败" : result.error);
            return false;
        }
        ConnectionDraftError draft_error;
        if (!BuildSshSessionConfig(std::move(draft), &config, &draft_error)) {
            SetEditStatus(draft_error.message.empty()
                              ? L"连接信息无效"
                              : draft_error.message);
            return false;
        }
    } catch (...) {
        SetEditStatus(L"连接对话框失败");
        return false;
    }

    return StartSplitPaneFromConfig(direction, target_tab_id, target_focus_id,
                                    std::move(config));
}

bool AppWindow::StartSplitPaneFromConfig(
    SplitDirection direction, std::uint32_t target_tab_id,
    std::uint32_t target_focus_id, ssh::SshSessionConfig config) noexcept {
    // The modal loop can switch tabs, move focus or close a pane. Any of those
    // invalidates this split request; discard the result without side effects.
    SessionTab* primary = FindSessionTab(target_tab_id);
    TabPaneSet* set = FindTabPaneSet(target_tab_id);
    if (primary == nullptr || primary->closing || window_close_pending_ ||
        active_tab_ != primary || set == nullptr || set->group == nullptr ||
        !set->group->valid() ||
        set->group->tree().focused_pane_id() != target_focus_id ||
        !set->group->tree().CanSplit(SplitAxisForDirection(direction)) ||
        FindSessionPane(target_focus_id) == nullptr ||
        LiveSessionCount() >= session::kMaxLiveSessions) {
        config.ClearSecrets();
        return false;
    }
    SessionTab* focused_pane = FindSessionPane(target_focus_id);
    if (focused_pane == nullptr) {
        config.ClearSecrets();
        return false;
    }

    const render::GridLayout* focused_grid = GridForPane(focused_pane);
    unsigned columns =
        focused_grid != nullptr && focused_grid->valid &&
                focused_grid->columns != 0
            ? focused_grid->columns
            : (grid_layout_.valid && grid_layout_.columns != 0
                   ? grid_layout_.columns
                   : 80);
    unsigned rows =
        focused_grid != nullptr && focused_grid->valid &&
                focused_grid->rows != 0
            ? focused_grid->rows
            : (grid_layout_.valid && grid_layout_.rows != 0
                   ? grid_layout_.rows
                   : 24);
    config.terminal.columns = columns;
    config.terminal.rows = rows;

    const std::uint32_t new_pane_id = AllocatePaneId();
    std::unique_ptr<SessionTab> pane;
    try {
        pane = std::make_unique<SessionTab>();
        pane->id = new_pane_id;
        pane->SetNotifyTarget(hwnd_);
        set->extra_panes.reserve(set->extra_panes.size() + 1);
    } catch (...) {
        config.ClearSecrets();
        SetEditStatus(L"无法新建窗格");
        return false;
    }
    try {
        pane->connection_host = config.endpoint.host;
        pane->connection_user = config.endpoint.user;
        pane->connection_port = config.endpoint.port;
    } catch (...) {
        config.ClearSecrets();
        pane->ClearNotifyTarget();
        SetEditStatus(L"无法新建窗格");
        return false;
    }
    BindSharedHistoryForPane(pane.get());
    if (!AttachHostKeyVerifier(&config, new_pane_id)) {
        config.ClearSecrets();
        pane->ClearNotifyTarget();
        SetEditStatus(L"会话启动失败");
        return false;
    }

    std::unique_ptr<session::SessionWorker> worker;
    try {
#ifdef SUTTY_D2D_TEST_HOOKS
        if (worker_factory_for_testing_ != nullptr) {
            worker = worker_factory_for_testing_(std::move(config), pane.get());
        } else
#endif
        {
            worker = session::CreateSessionWorker(std::move(config), pane.get());
        }
    } catch (...) {
        worker.reset();
    }
    if (worker == nullptr) {
        CancelHostKeyPromptForTab(new_pane_id);
        pane->ClearNotifyTarget();
        SetEditStatus(L"会话启动失败");
        return false;
    }

    session::SessionError start_error;
    bool started = false;
    try {
        started = worker->Start(&start_error);
    } catch (...) {
        started = false;
    }
    if (!started) {
        CancelHostKeyPromptForTab(new_pane_id);
        pane->ClearNotifyTarget();
        try {
            worker->RequestStop();
        } catch (...) {
        }
        worker.reset();
        SetEditStatus(L"会话启动失败");
        return false;
    }

    pane->worker = std::move(worker);
    pane->grid_columns = columns;
    pane->grid_rows = rows;
    pane->frame_gate = session::SessionFrameGate{};
    pane->frame_gate.Reset(columns, rows);
    pane->stop_pending = false;
    pane->close_after_stop = false;
    pane->input_enabled = true;
    pane->input_failed = false;
    pane->frame_apply_failed = false;
    pane->frame_error.clear();
    pane->last_state = session::SessionState::kIdle;
    pane->last_frame.reset();
    pane->read_only = false;
    pane->pending_input.clear();
    pane->pending_high_surrogate = 0;
    pane->start_failure_prompted = false;

    primary = FindSessionTab(target_tab_id);
    set = FindTabPaneSet(target_tab_id);
    if (primary == nullptr || primary->closing || window_close_pending_ ||
        active_tab_ != primary || set == nullptr || set->group == nullptr ||
        !set->group->valid() ||
        set->group->tree().focused_pane_id() != target_focus_id ||
        !set->group->tree().CanSplit(SplitAxisForDirection(direction))) {
        CancelHostKeyPromptForTab(new_pane_id);
        pane->ClearNotifyTarget();
        try {
            pane->worker->RequestStop();
        } catch (...) {
        }
        pane->worker.reset();
        return false;
    }

    CancelFocusScopedOperations();
    bool split_ok = false;
    try {
        split_ok = set->group->Split(direction, new_pane_id);
    } catch (...) {
        split_ok = false;
    }
    if (!split_ok) {
        CancelHostKeyPromptForTab(new_pane_id);
        pane->ClearNotifyTarget();
        try {
            pane->worker->RequestStop();
        } catch (...) {
        }
        pane->worker.reset();
        SetEditStatus(L"无法新建窗格");
        return false;
    }

    SessionTab* raw = pane.get();
    set->extra_panes.push_back(std::move(pane));
    ApplyFocusedPaneChangeSideEffects();
    if (hwnd_ != nullptr) {
        try {
            UpdateLayout(hwnd_);
            SyncSessionGrid(hwnd_);
        } catch (...) {
            // The pane tree is already published; the next WM_SIZE or paint
            // retries layout without rolling back the new session.
        }
    }
    ClearEditStatus();
    UpdateMenuState(menu_);
    if (hwnd_ != nullptr) {
        InvalidateStatusBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    (void)raw;
    return true;
}

bool AppWindow::CanDuplicateConnection() const noexcept {
    if (hwnd_ == nullptr || modal_depth_ > 0 || window_close_pending_ ||
        !CanStartNewSession()) {
        return false;
    }
    const SessionTab* source = FocusedSessionPane();
    return source != nullptr && source->worker != nullptr &&
           !source->closing && !source->stop_pending;
}

bool AppWindow::CanDuplicateConnectionSplit(
    SplitDirection direction) const noexcept {
    if (!CanSplitActivePane(direction)) {
        return false;
    }
    const SessionTab* source = FocusedSessionPane();
    return source != nullptr && source->worker != nullptr &&
           !source->closing && !source->stop_pending;
}

bool AppWindow::CopyFocusedConnectionForDuplicate(
    ssh::SshSessionConfig* config, ConnectionDraft* prefill) noexcept {
    if (config == nullptr || prefill == nullptr) {
        return false;
    }
    SessionTab* source = FocusedSessionPane();
    if (source == nullptr || source->worker == nullptr ||
        source->stop_pending) {
        return false;
    }
    bool copied = false;
    try {
        copied = source->worker->CopyConnectionConfig(config);
    } catch (...) {
        copied = false;
        config->ClearSecrets();
    }
    if (copied) {
        bool reusable = false;
        try {
            reusable = SshConfigHasReusableCredentials(*config);
        } catch (...) {
            reusable = false;
        }
        if (reusable) {
            return true;
        }
        try {
            *prefill = MakePrefillDraftFromSshConfig(*config);
        } catch (...) {
            // Fall through to the minimal identity prefill below.
        }
    }
    config->ClearSecrets();
    *config = ssh::SshSessionConfig{};
    try {
        if (prefill->host.empty()) {
            prefill->host = source->connection_host;
            prefill->port = source->connection_port == 0
                                ? 22
                                : source->connection_port;
            prefill->user = source->connection_user;
        }
    } catch (...) {
        return false;
    }
    return false;
}

bool AppWindow::DuplicateFocusedConnectionNewTab() noexcept {
    if (!CanDuplicateConnection()) {
        return false;
    }
    ssh::SshSessionConfig config;
    ConnectionDraft prefill;
    if (CopyFocusedConnectionForDuplicate(&config, &prefill)) {
        return StartNewSessionFromConfig(std::move(config), nullptr);
    }
    config.ClearSecrets();
    return StartNewSessionFromDialog(nullptr, std::move(prefill));
}

bool AppWindow::DuplicateFocusedConnectionSplit(
    SplitDirection direction) noexcept {
    if (!CanDuplicateConnectionSplit(direction)) {
        return false;
    }
    const SessionTab* source_primary = active_tab_;
    const TabPaneSet* source_set = FindTabPaneSet(source_primary->id);
    if (source_set == nullptr || source_set->group == nullptr) {
        return false;
    }
    const std::uint32_t target_tab_id = source_primary->id;
    const std::uint32_t target_focus_id =
        source_set->group->tree().focused_pane_id();
    ssh::SshSessionConfig config;
    ConnectionDraft prefill;
    if (CopyFocusedConnectionForDuplicate(&config, &prefill)) {
        return StartSplitPaneFromConfig(direction, target_tab_id,
                                        target_focus_id, std::move(config));
    }
    config.ClearSecrets();
    return StartSplitPaneFromDialog(direction, nullptr, std::move(prefill));
}

bool AppWindow::CloseFocusedPane() noexcept {
    if (!CanCloseActivePane()) {
        return false;
    }
    SessionTab* primary = active_tab_;
    TabPaneSet* set = FindTabPaneSet(primary->id);
    if (set == nullptr || set->group == nullptr) {
        return false;
    }
    const std::uint32_t focused_id = set->group->tree().focused_pane_id();
    SessionTab* pane = FindSessionPane(focused_id);
    if (pane == nullptr) {
        return false;
    }

    CancelFocusScopedOperations();
    if (!set->group->tree().CloseFocusedPane(focused_id)) {
        return false;
    }

    RetireRemovedPane(hwnd_, pane);

    if (hwnd_ != nullptr) {
        try {
            UpdateLayout(hwnd_);
            SyncSessionGrid(hwnd_);
        } catch (...) {
        }
    }
    ApplyFocusedPaneChangeSideEffects();
    CleanupRetiredPanes(hwnd_);
    UpdateMenuState(menu_);
    if (hwnd_ != nullptr) {
        InvalidateStatusBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return true;
}

void AppWindow::RetireRemovedPane(HWND hwnd, SessionTab* pane) noexcept {
    if (pane == nullptr) {
        return;
    }
    pane->pane_retired = true;
    pane->stop_pending = true;
    pane->close_after_stop = false;
    pane->close_timer_active = false;
    ClearTmuxProbeStateForPane(pane);
    InvalidateHistoryPathCacheForPane(pane);
    pane->input_enabled = false;
    pane->input_failed = false;
    pane->frame_apply_failed = false;
    pane->frame_error.clear();
    pane->pending_input.clear();
    pane->pending_high_surrogate = 0;
    pane->input_retry_timer_active = false;
    CancelHostKeyPromptForTab(pane->id);
    ClearSelectionForPane(pane);

    if (pane->worker != nullptr) {
        try {
            pane->worker->RequestStop();
        } catch (...) {
        }
        if (!pane->worker->WaitForStopped(0)) {
            pane->close_timer_active = true;
            SyncSessionCloseTimer(hwnd);
            if (!session_close_timer_active_) {
                // Timer creation is exceptional. Use one bounded wait rather
                // than leaving the pane permanently owned without a poller.
                pane->worker->WaitForStopped(kSessionStopWaitMs);
                if (pane->worker->WaitForStopped(0)) {
                    pane->close_timer_active = false;
                    FinishSessionStop(hwnd, pane);
                }
            }
        } else {
            FinishSessionStop(hwnd, pane);
        }
    } else {
        FinishSessionStop(hwnd, pane);
    }
}

bool AppWindow::ClosePaneOnRemoteExit(HWND hwnd, SessionTab* pane) noexcept {
    if (pane == nullptr || pane->closing || pane->pane_retired ||
        window_close_pending_) {
        return false;
    }
    const std::uint32_t owner_tab_id = PaneOwnerTabId(pane);
    SessionTab* primary = FindSessionTab(owner_tab_id);
    if (owner_tab_id == 0 || primary == nullptr || primary->closing) {
        // The hidden id=0 tab is a pre-session fallback, never a real session.
        return false;
    }
    TabPaneSet* set = FindTabPaneSet(owner_tab_id);
    if (set == nullptr || set->group == nullptr || !set->group->valid()) {
        return pane->id == primary->id &&
               RequestCloseSessionTab(owner_tab_id, false);
    }
    PaneTree& tree = set->group->tree();
    if (!tree.Contains(pane->id)) {
        return false;
    }
    if (tree.pane_count() <= 1) {
        return RequestCloseSessionTab(owner_tab_id, false);
    }

    const bool active_owner =
        active_tab_ != nullptr && active_tab_->id == owner_tab_id;
    const bool was_focused = tree.focused_pane_id() == pane->id;
    if (active_owner && was_focused) {
        CancelFocusScopedOperations();
    }
    if (!set->group->ClosePane(pane->id)) {
        return false;
    }
    RetireRemovedPane(hwnd, pane);

    if (active_owner) {
        if (hwnd_ != nullptr) {
            try {
                UpdateLayout(hwnd_);
                SyncSessionGrid(hwnd_);
            } catch (...) {
            }
        }
        ApplyFocusedPaneChangeSideEffects();
    } else {
        // Updating a background tab's geometry must not resize its workers or
        // touch the active view; SetActiveSessionTab catches up on activation.
        try {
            (void)RebuildPaneLayoutForSet(set, LayoutCellWidth(),
                                          LayoutCellHeight());
        } catch (...) {
        }
    }
    CleanupRetiredPanes(hwnd_);
    if (LiveSessionCount() < session::kMaxLiveSessions &&
        edit_status_ == kLiveSessionCapacityStatus) {
        ClearEditStatus();
    }
    UpdateMenuState(menu_);
    if (hwnd_ != nullptr) {
        InvalidateStatusBar();
        if (active_owner) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
    return true;
}

void AppWindow::CleanupRetiredPanes(HWND hwnd) noexcept {
    (void)hwnd;
    for (auto& tab : tabs_) {
        if (tab == nullptr) {
            continue;
        }
        TabPaneSet* set = FindTabPaneSet(tab->id);
        if (set == nullptr || set->extra_panes.empty()) {
            continue;
        }
        std::size_t write = 0;
        for (std::size_t read = 0; read < set->extra_panes.size(); ++read) {
            std::unique_ptr<SessionTab>& extra = set->extra_panes[read];
            if (extra != nullptr && extra->pane_retired &&
                extra->worker == nullptr && !extra->close_timer_active &&
                !extra->stop_pending) {
                extra->ClearNotifyTarget();
                continue;
            }
            if (write != read) {
                set->extra_panes[write] = std::move(extra);
            }
            ++write;
        }
        set->extra_panes.resize(write);
    }
}

bool AppWindow::PromptInitialConnection(bool* canceled,
                                        std::wstring initial_notice) noexcept {
    if (canceled != nullptr) {
        *canceled = false;
    }
    // The hidden id=0 tab is the pre-session fallback and is intentionally
    // excluded from the tab strip. A real session must live on a new tab, so
    // startup follows the same path as File > New Session.
    ConnectionDialogOptions options;
    options.initial_notice = std::move(initial_notice);
    return StartNewSessionFromDialog(canceled, ConnectionDraft{},
                                     std::move(options), nullptr);
}

bool AppWindow::PromptInitialConnectionWithDraft(ConnectionDraft initial_draft,
                                                 bool focus_password,
                                                 bool* canceled,
                                                 std::wstring* error_message,
                                                 std::wstring initial_notice) noexcept {
    ConnectionDialogOptions options;
    options.focus_password = focus_password;
    options.initial_notice = std::move(initial_notice);
    return StartNewSessionFromDialog(canceled, std::move(initial_draft), options,
                                     error_message);
}


void AppWindow::SyncSessionGrid(HWND hwnd) {
    SessionTab* active = active_tab_;
    if (active == nullptr) {
        return;
    }

    auto sync_pane = [this, hwnd](SessionTab* pane,
                            const render::GridLayout& grid,
                            bool primary) {
        if (pane == nullptr || pane->worker == nullptr || !grid.valid ||
            grid.columns == 0 || grid.rows == 0) {
            return;
        }
        const unsigned columns = grid.columns;
        const unsigned rows = grid.rows;
        if (columns == pane->grid_columns && rows == pane->grid_rows) {
            return;
        }

        session::SessionError error;
        if (!pane->worker->PostResize(columns, rows, &error)) {
            // A stopped worker cannot accept a new geometry. The status bar
            // already reflects that terminal state; keep the last accepted grid
            // values so a later stop does not manufacture a resize request.
            return;
        }

        // D7/D9: old-size frames remain in the mailbox until the worker
        // publishes the new generation. PostResize accepting the request is
        // not proof that the worker's local ScreenModel resize succeeded; F-06
        // makes that later failure terminal so the UI shows a session error
        // instead of waiting on a grid the worker can never publish.
        pane->grid_columns = columns;
        pane->grid_rows = rows;
        pane->frame_gate.Reset(columns, rows);
        if (primary) {
            if (hwnd != nullptr) {
                InvalidateStatusBar();
            }
        } else {
            // P4-07 P3-3: a worker accepted a new pane size, so any retained
            // extra-pane snapshot belongs to the old grid and must not paint
            // until the new-generation frame arrives.
            ClearPaneTextSnapshotForPendingFrame(pane);
            ClampPaneCursorToGrid(pane, grid);
        }
    };

    const TabPaneSet* set = FindTabPaneSet(active->id);
    if (set != nullptr && set->pane_layout.valid) {
        const PaneLayoutEntry* primary_entry =
            set->pane_layout.Find(active->id);
        // Primary pane is absent from pane_layout when an extra pane is
        // maximized: it is hidden, so do not resize its worker from the
        // window-level grid_layout_.
        if (primary_entry != nullptr) {
            sync_pane(active, primary_entry->grid, true);
        }
    } else {
        sync_pane(active, grid_layout_, true);
    }

    if (set != nullptr && set->group != nullptr && set->pane_layout.valid) {
        for (const std::unique_ptr<SessionTab>& extra : set->extra_panes) {
            if (extra == nullptr) {
                continue;
            }
            const PaneLayoutEntry* entry =
                set->pane_layout.Find(extra->id);
            if (entry != nullptr) {
                sync_pane(extra.get(), entry->grid, false);
            }
        }
    }
    // CR25-I1: every layout sync is a visibility checkpoint. A pane that just
    // became visible again (unmaximize, the maximized pane closed on remote
    // exit, or a tab switch back) requests a full repaint with a still-valid
    // pane_layout; merely maximizing does not trigger one.
    RefreshActivePaneLayoutVisibility();
}

void AppWindow::CancelHostKeyPromptForTab(std::uint32_t tab_id) noexcept {
    host_key_prompts_.CancelTab(tab_id);
}

void AppWindow::HandleHostKeyPrompt(HWND hwnd, std::uint64_t request_id,
                                    std::uint32_t tab_id) {
    ssh::HostKeyInfo host_key;
    try {
        if (!host_key_prompts_.PendingInfo(request_id, &host_key)) {
            return;
        }
    } catch (...) {
        // The posted message has been consumed. Reject the request so its
        // worker leaves the condition variable instead of waiting forever.
        host_key_prompts_.Resolve(request_id, false);
        return;
    }
    // AUD-16: a prompt dispatched inside another modal loop must not nest.
    if (modal_depth_ > 0) {
        DeferHostKeyPrompt(request_id, tab_id);
        return;
    }
    SessionTab* pane = FindSessionPane(tab_id);
    if (pane == nullptr || pane->pane_retired || pane->closing ||
        pane->stop_pending || window_close_pending_) {
        host_key_prompts_.Resolve(request_id, false);
        return;
    }
    const std::uint32_t owner_tab_id = PaneOwnerTabId(pane);
    if (owner_tab_id == 0 ||
        (active_tab_ != nullptr && active_tab_->id != owner_tab_id)) {
        if (!ActivateSessionTab(owner_tab_id)) {
            host_key_prompts_.Resolve(request_id, false);
            return;
        }
    }
    pane = FindSessionPane(tab_id);
    if (pane == nullptr || pane->worker == nullptr || pane->pane_retired ||
        pane->closing || pane->stop_pending || window_close_pending_) {
        host_key_prompts_.Resolve(request_id, false);
        return;
    }

    bool accepted = false;
    try {
        if (suppress_modal_for_testing_) {
            accepted = false;
        } else {
            ModalScope modal(&modal_depth_);
            if (host_key_prompt_factory_for_testing_ != nullptr) {
                accepted = host_key_prompt_factory_for_testing_(hwnd, host_key);
            } else {
                accepted = ShowHostKeyDialog(hwnd, host_key) ==
                           HostKeyDialogResult::kAccepted;
            }
        }
    } catch (...) {
        accepted = false;
    }
    if (!host_key_prompts_.Resolve(request_id, accepted) && !accepted) {
        return;
    }
    if (!accepted) {
        SessionTab* current = FindSessionPane(tab_id);
        if (current != nullptr && active_tab_ != nullptr &&
            PaneOwnerTabId(current) == active_tab_->id) {
            SetEditStatus(L"已取消主机密钥验证");
            InvalidateStatusBar();
        }
    }
}

void AppWindow::DeferHostKeyPrompt(std::uint64_t request_id,
                                   std::uint32_t tab_id) noexcept {
    try {
        deferred_host_key_prompts_.emplace_back(request_id, tab_id);
    } catch (...) {
        // OOM must not escape this noexcept path; rejecting wakes the worker.
        host_key_prompts_.Resolve(request_id, false);
        return;
    }
    if (host_key_retry_timer_active_) {
        return;
    }
    if (SetTimer(hwnd_, kHostKeyPromptRetryTimerId, kHostKeyPromptRetryMs,
                 nullptr) == 0) {
        deferred_host_key_prompts_.pop_back();
        host_key_prompts_.Resolve(request_id, false);
        return;
    }
    host_key_retry_timer_active_ = true;
}

void AppWindow::RetryDeferredHostKeyPrompts(HWND hwnd) noexcept {
    if (modal_depth_ > 0) {
        return;
    }
    KillTimer(hwnd, kHostKeyPromptRetryTimerId);
    host_key_retry_timer_active_ = false;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> prompts;
    prompts.swap(deferred_host_key_prompts_);
    for (const auto& prompt : prompts) {
        if (!PostMessage(hwnd, kHostKeyPromptMessage,
                         static_cast<WPARAM>(prompt.first),
                         static_cast<LPARAM>(prompt.second))) {
            host_key_prompts_.Resolve(prompt.first, false);
        }
    }
}

void AppWindow::RequestRemoteHistoryForPane(SessionTab* pane) noexcept {
    if (pane == nullptr || pane->worker == nullptr || pane->stop_pending ||
        pane->closing || pane->pane_retired) {
        return;
    }
    if (pane->remote_history_request_id != 0) {
        return;
    }
    std::uint64_t request_id = 0;
    session::SessionError error;
    bool accepted = false;
    try {
        accepted =
            pane->worker->PostRemoteHistoryRequest(&request_id, &error);
    } catch (...) {
        accepted = false;
    }
    if (accepted && request_id != 0) {
        pane->remote_history_request_id = request_id;
    }
}

void AppWindow::BindSharedHistoryForPane(SessionTab* pane) noexcept {
    if (pane == nullptr) {
        return;
    }
    // Shared history is enhancement-only: allocation failure inside
    // SetSharedHistory disables sharing for this pane without affecting input.
    pane->command_history.SetSharedHistory(
        &shared_history_, pane->connection_user, pane->connection_host,
        pane->connection_port);
}

void AppWindow::ClearRemoteHistoryForPane(SessionTab* pane) noexcept {
    if (pane == nullptr) {
        return;
    }
    pane->remote_history_request_id = 0;
    ClearTmuxProbeStateForPane(pane);
    pane->command_history.ClearRemoteEntries();
    pane->command_history.ResetCurrentLine();
    InvalidateHistoryPathCacheForPane(pane);
    ClearCdPredictionForPane(pane);
    if ((history_popup_visible_ && history_popup_pane_id_ == pane->id) ||
        (history_recall_active_ && history_recall_pane_id_ == pane->id)) {
        CancelHistoryPopup();
    }
}

void AppWindow::HandleRemoteHistoryReadyForPane(SessionTab* pane) noexcept {
    if (pane == nullptr || pane->worker == nullptr) {
        return;
    }
    session::RemoteHistoryResult result;
    bool taken = false;
    try {
        taken = pane->worker->TakeRemoteHistoryResult(&result);
    } catch (...) {
        taken = false;
    }
    if (!taken) {
        return;
    }
    if (pane->remote_history_request_id == 0 ||
        result.request_id != pane->remote_history_request_id) {
        return;
    }
    pane->remote_history_request_id = 0;
    if (pane->closing || pane->pane_retired || pane->stop_pending) {
        return;
    }
    try {
        if (!result.ok) {
            pane->command_history.ClearRemoteEntries();
        } else {
            app::RemoteHistoryParseResult parsed =
                app::ParseRemoteHistory(result.shell, result.raw);
            pane->command_history.SetRemoteEntries(
                std::move(parsed.entries));
        }
    } catch (...) {
        pane->command_history.ClearRemoteEntries();
    }
    if (pane == FocusedSessionPane()) {
        if (HistoryRecallActiveForPane(pane)) {
            RefreshHistoryRecallForPane(pane);
            HideHistoryPopup();
        } else {
            SyncHistoryPopupForPane(pane);
        }
    }
}

// ---------------------------------------------------------------------------
// RC-05-2: per-pane tmux compatibility mode and read-only probe lifecycle.
// ---------------------------------------------------------------------------

ULONGLONG AppWindow::TmuxProbeNowMs() const noexcept {
    return tmux_clock_forced_ ? tmux_clock_ms_ : GetTickCount64();
}

bool AppWindow::TmuxProbeEligibleForPane(
    const SessionTab& pane) const noexcept {
    if (!pane.tmux_compat_enabled || !pane.alt_screen ||
        pane.worker == nullptr || pane.stop_pending || pane.closing ||
        pane.pane_retired) {
        return false;
    }
    try {
        return pane.worker->status().state == session::SessionState::kRunning;
    } catch (...) {
        return false;
    }
}

bool AppWindow::TmuxAutoDetectEligibleForPane(
    const SessionTab& pane) const noexcept {
    if (pane.tmux_compat_enabled || !pane.alt_screen ||
        pane.worker == nullptr || pane.stop_pending || pane.closing ||
        pane.pane_retired) {
        return false;
    }
    try {
        return pane.worker->status().state == session::SessionState::kRunning;
    } catch (...) {
        return false;
    }
}

bool AppWindow::TmuxShellAssistAllowedForPane(
    const SessionTab& pane) const noexcept {
    return app::AllowShellAssist(
        TmuxGateInputForPane(pane, TmuxProbeNowMs()));
}

void AppWindow::ClearTmuxProbeStateForPane(SessionTab* pane) noexcept {
    if (pane == nullptr) {
        return;
    }
    pane->tmux_probe_request_id = 0;
    pane->tmux_probe_request_ms = 0;
    pane->tmux_probe_has_result = false;
    pane->tmux_probe_result = session::TmuxStateResult{};
    pane->tmux_probe_received_ms = 0;
    pane->tmux_assist_allowed = false;
    pane->tmux_probe_fresh_observed = false;
    pane->tmux_auto_detect_attempted = false;
    pane->tmux_auto_detect_pending = false;
    pane->tmux_auto_detect_hint = false;
    pane->tmux_tui_exit_hint = false;
    if (pane == FocusedSessionPane()) {
        StopTmuxSubmitProbeTimer();
    }
}

void AppWindow::StopTmuxProbeTimer(HWND hwnd) noexcept {
    if (hwnd != nullptr && tmux_probe_timer_active_) {
        KillTimer(hwnd, kTmuxProbeTimerId);
    }
    tmux_probe_timer_active_ = false;
}

void AppWindow::StopTmuxSubmitProbeTimer() noexcept {
    if (hwnd_ != nullptr && tmux_submit_probe_timer_active_) {
        KillTimer(hwnd_, kTmuxSubmitProbeTimerId);
    }
    tmux_submit_probe_timer_active_ = false;
}

void AppWindow::ScheduleTmuxSubmitProbeForPane(SessionTab* pane) noexcept {
    if (pane == nullptr || pane != FocusedSessionPane() || hwnd_ == nullptr ||
        !TmuxProbeEligibleForPane(*pane)) {
        return;
    }
    if (SetTimer(hwnd_, kTmuxSubmitProbeTimerId,
                 session::kTmuxSubmitProbeDelayMs, nullptr) != 0) {
        tmux_submit_probe_timer_active_ = true;
    }
}

void AppWindow::OnTmuxSubmitProbeTimerFired() noexcept {
    tmux_submit_probe_timer_active_ = false;
    if (hwnd_ != nullptr) {
        KillTimer(hwnd_, kTmuxSubmitProbeTimerId);
    }
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !TmuxProbeEligibleForPane(*pane)) {
        return;
    }
    // Force a fresh latest-wins sample so an in-flight periodic probe cannot
    // swallow the post-submit observation; a superseded result id is dropped.
    pane->tmux_probe_request_id = 0;
    pane->tmux_probe_request_ms = 0;
    RequestTmuxStateProbeForFocusedPane();
}

void AppWindow::InvalidateTmuxShellAssistForPane(SessionTab* pane) noexcept {
    if (pane == nullptr) {
        return;
    }
    if (pane == FocusedSessionPane()) {
        CancelHistoryPopup();
    }
    pane->tmux_tui_exit_hint = false;
    pane->command_history.InvalidateCurrentLine();
}

void AppWindow::RequestTmuxStateProbeForFocusedPane() noexcept {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !TmuxProbeEligibleForPane(*pane) ||
        pane->tmux_probe_request_id != 0) {
        return;
    }
    std::uint64_t request_id = 0;
    session::SessionError error;
    bool posted = false;
    try {
        posted = pane->worker->PostTmuxStateRequest(&request_id, &error);
    } catch (...) {
        posted = false;
    }
    if (!posted || request_id == 0) {
        return;
    }
    pane->tmux_probe_request_id = request_id;
    pane->tmux_probe_request_ms = TmuxProbeNowMs();
}

void AppWindow::StartTmuxAutoDetectForFocusedPane() noexcept {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr ||
        !TmuxAutoDetectEligibleForPane(*pane) ||
        pane->tmux_auto_detect_attempted ||
        pane->tmux_auto_detect_pending ||
        pane->tmux_probe_request_id != 0) {
        return;
    }
    // One read-only detection attempt per focused alternate-screen episode.
    // Mark the attempt before posting so repeated scheduling calls cannot
    // multiply probes; only a positive single-client result shows the hint.
    pane->tmux_auto_detect_attempted = true;
    std::uint64_t request_id = 0;
    session::SessionError error;
    bool posted = false;
    try {
        posted = pane->worker->PostTmuxStateRequest(&request_id, &error);
    } catch (...) {
        posted = false;
    }
    if (!posted || request_id == 0) {
        return;
    }
    pane->tmux_auto_detect_pending = true;
    pane->tmux_probe_request_id = request_id;
    pane->tmux_probe_request_ms = TmuxProbeNowMs();
}

void AppWindow::RefreshTmuxProbeScheduling(HWND hwnd,
                                           bool probe_now) noexcept {
    SessionTab* pane = FocusedSessionPane();
    if (pane != nullptr && TmuxProbeEligibleForPane(*pane)) {
        if (hwnd != nullptr && !tmux_probe_timer_active_) {
            if (SetTimer(hwnd, kTmuxProbeTimerId,
                         session::kTmuxProbeIntervalMs, nullptr) != 0) {
                tmux_probe_timer_active_ = true;
            }
        }
        if (probe_now) {
            RequestTmuxStateProbeForFocusedPane();
        }
    } else {
        StopTmuxProbeTimer(hwnd);
        if (pane != nullptr && TmuxAutoDetectEligibleForPane(*pane)) {
            StartTmuxAutoDetectForFocusedPane();
        }
    }
}

void AppWindow::PollTmuxProbe(HWND hwnd) noexcept {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !TmuxProbeEligibleForPane(*pane)) {
        StopTmuxProbeTimer(hwnd);
        return;
    }
    const ULONGLONG now = TmuxProbeNowMs();
    const TmuxCompatHint before = EvaluateTmuxCompatHint(*pane, now);
    bool freshness_changed = false;
    if (pane->tmux_probe_fresh_observed &&
        !TmuxProbeFreshAt(*pane, now)) {
        // The last result aged out between ticks: fail closed immediately,
        // cancel popup/recall, and invalidate the tracked line so an old
        // prefix cannot be used for remote fill.
        pane->tmux_probe_fresh_observed = false;
        if (pane->tmux_assist_allowed) {
            InvalidateTmuxShellAssistForPane(pane);
        }
        pane->tmux_assist_allowed = false;
        freshness_changed = true;
    }
    if (pane->tmux_probe_request_id != 0 &&
        pane->tmux_probe_request_ms != 0 &&
        now >= pane->tmux_probe_request_ms &&
        now - pane->tmux_probe_request_ms >
            session::kTmuxProbeFreshMs) {
        // The worker publishes within kTmuxProbeTimeoutMs; an older in-flight
        // id means the notification/result was lost. Re-probe after the fresh
        // window so the UI can recover without ever reusing an old result.
        pane->tmux_probe_request_id = 0;
        pane->tmux_probe_request_ms = 0;
    }
    if (pane->tmux_probe_request_id == 0) {
        std::uint64_t request_id = 0;
        session::SessionError error;
        bool posted = false;
        try {
            posted = pane->worker->PostTmuxStateRequest(&request_id, &error);
        } catch (...) {
            posted = false;
        }
        if (posted && request_id != 0) {
            pane->tmux_probe_request_id = request_id;
            pane->tmux_probe_request_ms = now;
        }
    }
    const TmuxCompatHint after = EvaluateTmuxCompatHint(*pane, now);
    if (after != before || freshness_changed) {
        InvalidateStatusBar();
    }
}

void AppWindow::HandleTmuxStateReadyForPane(SessionTab* pane) noexcept {
    if (pane == nullptr || pane->worker == nullptr) {
        return;
    }
    session::TmuxStateResult result;
    bool taken = false;
    try {
        taken = pane->worker->TakeTmuxStateResult(&result);
    } catch (...) {
        taken = false;
    }
    if (!taken) {
        return;
    }
    const bool matches_pending =
        pane->tmux_probe_request_id != 0 &&
        result.request_id == pane->tmux_probe_request_id;
    if (matches_pending) {
        pane->tmux_probe_request_id = 0;
        pane->tmux_probe_request_ms = 0;
    }
    if (!matches_pending || pane != FocusedSessionPane() ||
        pane->closing || pane->pane_retired || pane->stop_pending) {
        // Late or mismatched results are consumed and discarded.
        return;
    }
    bool running = false;
    try {
        running = pane->worker->status().state ==
                  session::SessionState::kRunning;
    } catch (...) {
        running = false;
    }
    if (!running) {
        return;
    }
    if (!pane->tmux_compat_enabled) {
        if (pane->tmux_auto_detect_pending) {
            pane->tmux_auto_detect_pending = false;
            pane->tmux_auto_detect_hint =
                pane->alt_screen && result.ok && result.client_count == 1;
            InvalidateStatusBar();
        }
        return;
    }
    const ULONGLONG now = TmuxProbeNowMs();
    const bool had_result = pane->tmux_probe_has_result;
    const bool old_fresh =
        had_result && TmuxProbeFreshAt(*pane, now);
    const bool old_allowed = pane->tmux_assist_allowed;
    const bool old_non_shell =
        had_result && pane->tmux_probe_result.ok &&
        !app::IsTmuxShellCommand(
            pane->tmux_probe_result.pane_current_command);
    bool pane_id_changed = false;
    bool path_changed = true;
    bool probe_was_stale = false;
    if (had_result) {
        pane_id_changed =
            !pane->tmux_probe_result.pane_id.empty() &&
            pane->tmux_probe_result.pane_id != result.pane_id;
        path_changed = pane->tmux_probe_result.pane_current_path !=
                       result.pane_current_path;
        probe_was_stale = !old_fresh;
    }
    pane->tmux_probe_has_result = true;
    pane->tmux_probe_result = std::move(result);
    pane->tmux_probe_received_ms = now;
    pane->tmux_probe_fresh_observed = true;

    const bool allowed = TmuxShellAssistAllowedForPane(*pane);
    const bool unavailable = pane->alt_screen && !allowed;
    if (unavailable || pane_id_changed || probe_was_stale) {
        InvalidateTmuxShellAssistForPane(pane);
    }
    pane->tmux_assist_allowed = allowed;
    if (old_non_shell && allowed && !pane_id_changed &&
        pane->command_history.line_unknown()) {
        pane->tmux_tui_exit_hint = true;
    } else if (!allowed || pane_id_changed) {
        pane->tmux_tui_exit_hint = false;
    }
    if (path_changed || (allowed && !old_allowed)) {
        SyncHistoryPopupForPane(pane);
    }
    InvalidateStatusBar();
}

bool AppWindow::CanToggleTmuxCompatForFocusedPane() const noexcept {
    const SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || pane->worker == nullptr ||
        pane->stop_pending || pane->closing || pane->pane_retired) {
        return false;
    }
    try {
        return pane->worker->status().state ==
               session::SessionState::kRunning;
    } catch (...) {
        return false;
    }
}

void AppWindow::ToggleTmuxCompatForFocusedPane(HWND hwnd) noexcept {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !CanToggleTmuxCompatForFocusedPane()) {
        return;
    }
    const bool enabling = !pane->tmux_compat_enabled;
    pane->tmux_compat_enabled = enabling;
    ClearTmuxProbeStateForPane(pane);
    if (enabling) {
        // Never ResetCurrentLine() here: the primary-screen tracker is already
        // authoritative, while alternate-screen input typed behind the closed
        // gate has marked the line unknown. A still-known empty line means no
        // untracked input occurred since entering the alternate screen.
        if (pane->alt_screen) {
            CancelHistoryPopup();
        }
    } else if (pane->alt_screen) {
        // Disabling in the alternate screen closes the gate immediately; the
        // remote line is no longer tracked until an explicit fresh start.
        InvalidateTmuxShellAssistForPane(pane);
        // Respect an explicit opt-out for the rest of this alternate-screen
        // episode: no immediate re-detection hint until leaving or reconnect.
        pane->tmux_auto_detect_attempted = true;
    }
    RefreshTmuxProbeScheduling(hwnd, true);
    UpdateMenuState(menu_);
    if (hwnd != nullptr) {
        InvalidateStatusBar();
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

bool AppWindow::TmuxCompatCheckedForFocusedPane() const noexcept {
    const SessionTab* pane = FocusedSessionPane();
    return pane != nullptr && pane->tmux_compat_enabled;
}

bool AppWindow::TmuxAltScreenForPane(const SessionTab& pane) const noexcept {
    return pane.tmux_compat_enabled && pane.alt_screen &&
           pane.last_frame != nullptr && pane.last_frame->screen.alt_screen;
}

bool AppWindow::TmuxAltPositioningBaseAllowedForPane(
    const SessionTab& pane) const noexcept {
    if (!TmuxAltScreenForPane(pane) || pane.worker == nullptr ||
        pane.read_only || pane.stop_pending || pane.closing ||
        pane.pane_retired || !pane.has_screen_snapshot ||
        !SessionInputAllowedForPane(pane) ||
        !TmuxShellAssistAllowedForPane(pane) ||
        HistoryPopupActive() || search_visible_) {
        return false;
    }
    return pane.scroll_target_offset == 0 &&
           !pane.scroll_target_pending &&
           !pane.scroll_request_in_flight;
}

bool AppWindow::TmuxAltPlainClickPositioningAllowedForPane(
    const SessionTab& pane) const noexcept {
    return TmuxAltPositioningBaseAllowedForPane(pane) &&
           pane.last_frame != nullptr &&
           pane.last_frame->screen.mouse_mode == 0;
}

bool AppWindow::TmuxCtrlClickPositioningAllowedForPane(
    const SessionTab& pane) const noexcept {
    return TmuxAltPositioningBaseAllowedForPane(pane);
}

void AppWindow::ArmCommandClick(SessionTab* pane, int x, int y,
                                bool bypass_mouse_mode) noexcept {
    if (pane == nullptr) {
        return;
    }
    command_click_pending_ = true;
    command_click_pane_id_ = pane->id;
    command_click_x_ = x;
    command_click_y_ = y;
    command_click_bypass_mouse_mode_ = bypass_mouse_mode;
}

void AppWindow::ClearTmuxCtrlClickGesture() noexcept {
    tmux_ctrl_click_active_ = false;
    tmux_ctrl_click_pane_id_ = 0;
}

bool AppWindow::BeginTmuxCtrlClickPositioning(int x, int y) {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr ||
        !TmuxCtrlClickPositioningAllowedForPane(*pane)) {
        return false;
    }
    terminal::TextPoint raw_point;
    if (!HitTestGridCellRaw(x, y, false, &raw_point)) {
        return false;
    }
    ResetCommandClick();
    ArmCommandClick(pane, x, y, true);
    tmux_ctrl_click_active_ = true;
    tmux_ctrl_click_pane_id_ = pane->id;
    if (hwnd_ != nullptr) {
        SetCapture(hwnd_);
    }
    return true;
}

void AppWindow::AppendTmuxCompatStatus(wchar_t* buffer,
                                       std::size_t size) const noexcept {
    if (buffer == nullptr || size == 0) {
        return;
    }
    const SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr) {
        pane = &Session();
    }
    if (pane->worker == nullptr ||
        pane->stop_pending || pane->closing || pane->pane_retired) {
        return;
    }
    try {
        if (pane->worker->status().state != session::SessionState::kRunning) {
            return;
        }
    } catch (...) {
        return;
    }
    const std::size_t used = wcslen(buffer);
    if (!pane->tmux_compat_enabled) {
        if (!pane->tmux_auto_detect_hint || !pane->alt_screen) {
            return;
        }
        if (used + 48 >= size) {
            return;
        }
        swprintf_s(buffer + used,
                   size - used,
                   L"%ls检测到 tmux：可在“会话 > tmux 兼容模式”开启",
                   used == 0 ? L"" : L"  ");
        return;
    }
    const wchar_t* text = nullptr;
    switch (EvaluateTmuxCompatHint(*pane, TmuxProbeNowMs())) {
    case TmuxCompatHint::kStandby:
        text = L"tmux 兼容: 待命";
        break;
    case TmuxCompatHint::kProbing:
        text = L"tmux 兼容: 探测中";
        break;
    case TmuxCompatHint::kReady:
        text = L"tmux 兼容: 已就绪";
        break;
    case TmuxCompatHint::kUnavailable:
        text = L"tmux 兼容: 不可用";
        break;
    case TmuxCompatHint::kDisabled:
    default:
        return;
    }
    if (used + 48 >= size) {
        return;
    }
    swprintf_s(buffer + used,
               size - used,
               L"%ls%ls",
               used == 0 ? L"" : L"  ",
               text);
    if (pane->tmux_tui_exit_hint) {
        const wchar_t* hint =
            L"tmux 已回到 shell：按 Enter 或 Ctrl+C 重置命令辅助";
        const std::size_t updated = wcslen(buffer);
        if (updated + 3 + wcslen(hint) < size) {
            swprintf_s(buffer + updated,
                       size - updated,
                       L"  %ls",
                       hint);
        }
    }
}

void AppWindow::HandleSessionNotification(
    HWND hwnd,
    session::SessionNotification notification,
    std::uint32_t tab_id) {
    // P2-01a-2 / P2-02b-2 / P4-07 P1-2 / P3-1: a queued wake-up may belong to
    // a closed, background-tab or background-pane session. The lParam carries
    // the global pane id; route it to the owning SessionTab. Active-tab extra
    // panes drain their own frames and selection state, while background tabs
    // only record state so focusing them later shows correct input/read-only
    // state without stealing focus or repainting.
    SessionTab* tab = FindSessionPane(tab_id);
    if (tab == nullptr || tab->worker == nullptr) {
        return;
    }
    if (tab != active_tab_) {
        if (active_tab_ != nullptr &&
            PaneOwnerTabId(tab) == active_tab_->id) {
            if (search_visible_ && search_pane_id_ == tab->id) {
                if (notification ==
                    session::SessionNotification::kSearchReady) {
                    HandleSearchReady();
                } else if (notification ==
                           session::SessionNotification::kRevealReady) {
                    HandleRevealReady();
                }
            }
            HandleActiveExtraPaneNotification(hwnd, notification, tab);
        } else if (notification ==
                   session::SessionNotification::kStateChanged) {
            if (UpdateBackgroundSessionStatus(tab)) {
                (void)ClosePaneOnRemoteExit(hwnd, tab);
            }
        } else if (notification == session::SessionNotification::kHistoryReady) {
            HandleRemoteHistoryReadyForPane(tab);
        } else if (notification ==
                   session::SessionNotification::kCdDirectoryReady) {
            HandleCdDirectoryReadyForPane(tab);
        } else if (notification ==
                   session::SessionNotification::kTmuxStateReady) {
            HandleTmuxStateReadyForPane(tab);
        }
        return;
    }
    if (Session().worker == nullptr) {
        return;
    }

    if (notification == session::SessionNotification::kSearchReady) {
        HandleSearchReady();
    } else if (notification ==
               session::SessionNotification::kRevealReady) {
        HandleRevealReady();
    } else if (notification ==
               session::SessionNotification::kHistoryReady) {
        HandleRemoteHistoryReadyForPane(&Session());
    } else if (notification ==
               session::SessionNotification::kCdDirectoryReady) {
        HandleCdDirectoryReadyForPane(&Session());
    } else if (notification ==
               session::SessionNotification::kTmuxStateReady) {
        HandleTmuxStateReadyForPane(&Session());
    }

    if (!Session().stop_pending) {
        DrainSessionFrame();
        // P1-07a-2 D6: a rejected/failed PostScroll keeps the latest target and
        // retries on the next worker wake-up instead of blocking the UI thread.
        RetryScrollRequest();
        FlushPendingInput(&Session());
    }

    if (Session().stop_pending) {
        if (Session().worker->WaitForStopped(0)) {
            FinishSessionStop(hwnd, &Session());
        }
        return;
    }

    session::SessionStatus status;
    try {
        status = Session().worker->status();
    } catch (...) {
        return;
    }

    const bool state_changed = status.state != Session().last_state;
    Session().last_state = status.state;
    if (state_changed && status.end_reason == session::SessionEndReason::kStartFailed &&
        (status.error.ssh_stage == ssh::SshStage::kHostKeyUnknown ||
         status.error.ssh_stage == ssh::SshStage::kHostKeyChanged)) {
        const bool changed =
            status.error.ssh_stage == ssh::SshStage::kHostKeyChanged;
        // Host-key rejection is a deliberate security stop, not a generic
        // connection failure: return the tab to its blank/selectable state and
        // suppress the start-failure modal.
        ResetSessionTabToBlank(tab);
        SetEditStatus(changed ? L"主机密钥已变化，连接已阻止"
                              : L"已取消主机密钥验证");
        InvalidateStatusBar();
        return;
    }
    if (state_changed) {
        MaybePromptStartFailure(hwnd, status);
        // AUD-23: the failure modal pumps messages; the tab may have been
        // reset in place or another tab activated while it was open.
        SessionTab* current = FindSessionPane(tab_id);
        if (current == nullptr || current != tab || current != active_tab_) {
            return;
        }
    }
    if (IsCleanRemoteExitStatus(status)) {
        // A normal shell exit/logout closes this pane immediately; the last
        // pane in a tab takes the tab with it. Only an abnormal disconnect
        // reaches the read-only branches below.
        if (ClosePaneOnRemoteExit(hwnd, tab)) {
            return;
        }
    }
    if (status.state == session::SessionState::kReconnecting ||
        status.state == session::SessionState::kDisconnected) {
        // P2-07c-3: both non-terminal reconnect states keep the last frame
        // visible but reject remote input. BeginReadOnlySession() owns the
        // input/cursor/timer cleanup; the status bar renders the exact
        // connection-loss text in FormatStatusText().
        CancelImeComposition();
        if (state_changed) {
            // R-02: a reconnect starts a new screen generation. Close the
            // search UI and drop any reveal request so an old line id cannot
            // navigate the rebuilt model.
            CloseSearch(hwnd, false);
            ClearRemoteHistoryForPane(tab);
            BeginReadOnlySession(hwnd);
        }
    } else if (status.state != session::SessionState::kStarting &&
               status.state != session::SessionState::kRunning) {
        CancelImeComposition();
        if (state_changed) {
            ClearRemoteHistoryForPane(tab);
            if (IsReadOnlyEndReason(status.end_reason)) {
                BeginReadOnlySession(hwnd);
            } else {
                Session().read_only = false;
                ClearSelectionForPane(&Session());
            }
        }
    } else if (state_changed && status.state == session::SessionState::kRunning &&
               !Session().stop_pending) {
        // A recovered reconnect returns to the same live worker. Re-enable
        // local input and keep the retained frame until the full repaint
        // arrives from the worker.
        Session().input_enabled = true;
        Session().input_failed = false;
        Session().read_only = false;
        Session().cursor.visible = Session().has_screen_snapshot;
        UpdateCursorBlink();
        RequestRemoteHistoryForPane(tab);
    }
    if (state_changed) {
        if (status.state == session::SessionState::kRunning &&
            !Session().stop_pending) {
            RefreshTmuxProbeScheduling(hwnd, true);
        } else {
            RefreshTmuxProbeScheduling(hwnd, false);
        }
    }
    if (notification == session::SessionNotification::kStateChanged ||
        state_changed || Session().frame_apply_failed) {
        UpdateMenuState(menu_);
        if (hwnd != nullptr) {
            InvalidateStatusBar();
        }
    }
}

void AppWindow::HandleActiveExtraPaneNotification(
    HWND hwnd, session::SessionNotification notification, SessionTab* pane) {
    if (pane == nullptr || pane->worker == nullptr) {
        return;
    }
    // P4-07 P4-2: active-tab extra panes share the frame/scroll/input drain
    // path; search replies are routed by the caller only when this pane owns
    // the active search target.
    (void)notification;
    if (notification == session::SessionNotification::kHistoryReady) {
        HandleRemoteHistoryReadyForPane(pane);
    }
    if (notification == session::SessionNotification::kCdDirectoryReady) {
        HandleCdDirectoryReadyForPane(pane);
    }
    if (notification == session::SessionNotification::kTmuxStateReady) {
        HandleTmuxStateReadyForPane(pane);
    }
    if (!pane->stop_pending) {
        DrainSessionFrameForPane(pane);
        RetryScrollRequestForPane(pane);
        FlushPendingInput(pane);
    }
    if (pane->stop_pending) {
        if (pane->worker->WaitForStopped(0)) {
            FinishSessionStop(hwnd, pane);
        }
        return;
    }

    // Host-key start failures replace an extra pane in place, and remote exits
    // can close it. Re-resolve by id before touching the pane again so no
    // branch dereferences a released SessionTab.
    const std::uint32_t pane_id = pane->id;
    const session::SessionState previous_state = pane->last_state;
    const bool clean_remote_exit = UpdateBackgroundSessionStatus(pane);
    if (clean_remote_exit && ClosePaneOnRemoteExit(hwnd, pane)) {
        return;
    }
    pane = FindSessionPane(pane_id);
    if (pane == nullptr) {
        return;
    }
    const bool state_changed = pane->last_state != previous_state;
    const bool focused = pane == FocusedSessionPane();
    if (focused) {
        const session::SessionState state = pane->last_state;
        if (state == session::SessionState::kReconnecting ||
            state == session::SessionState::kDisconnected) {
            CancelImeComposition();
            if (state_changed) {
                CloseSearch(hwnd, false);
            }
        } else if (state != session::SessionState::kStarting &&
                   state != session::SessionState::kRunning) {
            CancelImeComposition();
        }
        if (state_changed) {
            if (pane->last_state == session::SessionState::kRunning) {
                RefreshTmuxProbeScheduling(hwnd, true);
            } else {
                RefreshTmuxProbeScheduling(hwnd, false);
            }
        }
        if (state_changed || pane->frame_apply_failed ||
            notification == session::SessionNotification::kStateChanged) {
            cursor_blink_on_ = true;
            UpdateCursorBlink();
            UpdateMenuState(menu_);
            if (hwnd != nullptr) {
                InvalidateStatusBar();
            }
        }
        if (hwnd != nullptr &&
            (state_changed || notification ==
                 session::SessionNotification::kFrameReady)) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
}

void AppWindow::PollSessionMailbox(HWND hwnd) noexcept {
    // Background tabs publish state changes only, never frames. Active-tab
    // panes are drained below through the same pane path as worker wake-ups.
    // Clean remote exits are collected first and closed after iteration so
    // tab/pane erasure cannot invalidate the traversal.
    std::uint32_t remote_exit_panes[session::kMaxLiveSessions] = {};
    std::size_t remote_exit_count = 0;
    const auto update_background = [&](SessionTab* pane) {
        if (pane == nullptr || !UpdateBackgroundSessionStatus(pane)) {
            return;
        }
        if (remote_exit_count < session::kMaxLiveSessions) {
            remote_exit_panes[remote_exit_count++] = pane->id;
        }
    };
    for (const auto& tab : tabs_) {
        if (tab == nullptr) {
            continue;
        }
        if (active_tab_ != nullptr && tab.get() == active_tab_) {
            continue;
        }
        update_background(tab.get());
        const TabPaneSet* set = FindTabPaneSet(tab->id);
        if (set != nullptr) {
            for (const auto& extra : set->extra_panes) {
                update_background(extra.get());
            }
        }
    }
    for (std::size_t i = 0; i < remote_exit_count; ++i) {
        SessionTab* pane = FindSessionPane(remote_exit_panes[i]);
        if (pane != nullptr) {
            (void)ClosePaneOnRemoteExit(hwnd, pane);
        }
    }
    if (active_tab_ == nullptr) {
        return;
    }
    if (Session().worker != nullptr) {
        HandleSearchReady();
        HandleRevealReady();
        HandleRemoteHistoryReadyForPane(&Session());
        HandleCdDirectoryReadyForPane(&Session());
        HandleTmuxStateReadyForPane(&Session());
        // Reuse the normal active-tab path: drain the latest frame, retry
        // scroll, flush deferred input and refresh status/menu without waiting
        // for a second worker notification.
        HandleSessionNotification(
            hwnd, session::SessionNotification::kFrameReady, active_tab_->id);
    }
    if (active_tab_ == nullptr) {
        return;
    }
    // FULL-01: draining an active extra pane can retire it and erase/compact
    // extra_panes (or release the whole TabPaneSet for the last pane). Snapshot
    // the ids first, then re-resolve each pane before every step so no vector
    // iterator or TabPaneSet reference spans HandleSessionNotification().
    std::uint32_t active_extra_ids[kMaxPanesPerTab] = {};
    std::size_t active_extra_count = 0;
    if (const TabPaneSet* active_set = FindTabPaneSet(active_tab_->id)) {
        for (const auto& extra : active_set->extra_panes) {
            if (extra == nullptr || extra->worker == nullptr) {
                continue;
            }
            if (active_extra_count >= kMaxPanesPerTab) {
                break;
            }
            active_extra_ids[active_extra_count++] = extra->id;
        }
    }
    for (std::size_t i = 0; i < active_extra_count; ++i) {
        if (active_tab_ == nullptr) {
            return;
        }
        SessionTab* extra = FindSessionPane(active_extra_ids[i]);
        if (extra == nullptr || extra->worker == nullptr ||
            extra == active_tab_ ||
            PaneOwnerTabId(extra) != active_tab_->id) {
            continue;
        }
        if (search_visible_ && extra->id == search_pane_id_) {
            HandleSearchReady();
            HandleRevealReady();
        }
        HandleRemoteHistoryReadyForPane(extra);
        HandleCdDirectoryReadyForPane(extra);
        HandleTmuxStateReadyForPane(extra);
        HandleSessionNotification(
            hwnd, session::SessionNotification::kFrameReady, extra->id);
    }
}

#ifdef SUTTY_D2D_TEST_HOOKS
void AppWindow::PollSessionMailboxForTesting() noexcept {
    PollSessionMailbox(hwnd_);
}
#endif

bool AppWindow::UpdateBackgroundSessionStatus(SessionTab* tab) noexcept {
    if (active_tab_ == nullptr || tab == nullptr || tab->worker == nullptr ||
        tab->stop_pending || tab->closing) {
        return false;
    }
    session::SessionStatus status;
    try {
        status = tab->worker->status();
    } catch (...) {
        return false;
    }
    const bool state_changed = status.state != tab->last_state;
    tab->last_state = status.state;
    if (!state_changed) {
        return false;
    }
    if (status.state == session::SessionState::kRunning) {
        // Reconnect success returns the same worker to the live state. Restore
        // input and the retained frame's cursor until the full repaint lands.
        tab->input_enabled = true;
        tab->input_failed = false;
        tab->read_only = false;
        tab->cursor.visible = tab->has_screen_snapshot;
        RequestRemoteHistoryForPane(tab);
        return false;
    }
    if (status.state == session::SessionState::kStarting) {
        return false;
    }
    if (IsReconnectSessionState(status.state)) {
        // Non-terminal reconnect states keep the last applied frame visible and
        // read-only. Do not clear the selection on the primary screen: local
        // copy remains available from a background tab.
        tab->input_enabled = false;
        tab->input_failed = false;
        tab->pending_input.clear();
        tab->pending_high_surrogate = 0;
        tab->cursor.visible = false;
        tab->read_only = true;
        ClearRemoteHistoryForPane(tab);
        if (tab->alt_screen) {
            tab->selection.Clear();
            tab->selection_alternate = false;
        }
        return false;
    }

    // The worker is terminal. Mirror the flags BeginReadOnlySession() would
    // set on the active tab, but leave view, IME, timers and menu untouched.
    tab->input_enabled = false;
    tab->input_failed = false;
    tab->pending_input.clear();
    tab->pending_high_surrogate = 0;
    tab->cursor.visible = false;
    ClearRemoteHistoryForPane(tab);
    if (IsReadOnlyEndReason(status.end_reason)) {
        tab->read_only = true;
        // The alternate screen has no local selection state preserved across
        // a read-only transition.
        if (tab->alt_screen) {
            tab->selection.Clear();
            tab->selection_alternate = false;
        }
    } else {
        tab->read_only = false;
        tab->selection.Clear();
        tab->selection_alternate = false;
    }
    if (status.end_reason == session::SessionEndReason::kStartFailed &&
        (status.error.ssh_stage == ssh::SshStage::kHostKeyUnknown ||
         status.error.ssh_stage == ssh::SshStage::kHostKeyChanged)) {
        // A background host-key stop also returns to a blank tab. The active
        // tab's status text must not change.
        ResetSessionTabToBlank(tab);
        return false;
    }
    if (status.end_reason == session::SessionEndReason::kStartFailed) {
        // A background start failure must not pop a modal later; mark it as
        // already surfaced so activating the tab only shows the status text.
        tab->start_failure_prompted = true;
    }
    return IsCleanRemoteExitStatus(status);
}

void AppWindow::DrainSessionFrame() {
    DrainSessionFrameForPane(&Session());
}

void AppWindow::DrainSessionFrameForPane(SessionTab* pane) {
    if (pane == nullptr || pane->worker == nullptr) {
        return;
    }
    // CR25-I1: a pane hidden by an extra-pane maximize keeps its worker running
    // and publishing frames at its own (unchanged) size, but its layout entry
    // is gone: the hidden primary pane would even fall back to the maximized
    // pane's window-level grid_layout_, and a hidden extra pane gets no grid at
    // all. Always consume the mailbox so the worker never stalls its SSH read
    // on a full frame queue, then drop the frame without touching frame_gate,
    // the retained snapshot or frame_apply_failed. RefreshActivePaneLayoutVisibility
    // requests a fresh full frame once the pane is visible again.
    if (const TabPaneSet* owner_set =
            FindTabPaneSet(PaneOwnerTabId(pane))) {
        if (owner_set->pane_layout.valid &&
            owner_set->pane_layout.Find(pane->id) == nullptr) {
            (void)pane->worker->TakeLatestFrame();
            return;
        }
    }
    const render::GridLayout* grid = GridForPane(pane);
    if (grid == nullptr || !grid->valid) {
        return;
    }

    session::FrameSnapshotPtr frame = pane->worker->TakeLatestFrame();
    if (!frame) {
        return;
    }
    if (!pane->frame_gate.Accept(*frame)) {
        // Stale generation or old grid: keep the current visible frame.
        return;
    }

    terminal::TerminalError error;
    if (SetScreenSnapshotForPane(pane, *grid, frame->screen, &error)) {
        pane->last_frame = std::move(frame);
        ApplyFrameScrollStateForPane(pane, *pane->last_frame);
        pane->frame_apply_failed = false;
        pane->frame_error.clear();
        return;
    }

    // D9: a rejected frame must not clear the previous frame. Keep the terminal
    // error for the status bar; the next notification may carry a usable frame.
    pane->frame_apply_failed = true;
    try {
        pane->frame_error = error.detail;
    } catch (...) {
        pane->frame_error.clear();
    }
    if (pane == FocusedSessionPane()) {
        InvalidateStatusBar();
    }
}

void AppWindow::HandleSessionChar(wchar_t codepoint) {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !SessionInputAllowedForPane(*pane) ||
        codepoint == 0) {
        return;
    }

    // Like Windows Terminal's snapOnInput default, any keyboard input while
    // reviewing scrollback returns to the live input line. Post the scroll
    // before the input bytes so the view starts moving back while the shell
    // processes the input.
    SnapScrollbackToBottomForInput(pane);

    try {
        std::string utf8;
        std::wstring history_text;
        const std::uint32_t value = static_cast<std::uint32_t>(codepoint);
        if (value >= 0xD800u && value <= 0xDBFFu) {
            if (pane->pending_high_surrogate != 0) {
                AppendUtf8(0xFFFDu, &utf8);
                history_text.push_back(static_cast<wchar_t>(0xFFFD));
            }
            pane->pending_high_surrogate = codepoint;
            if (!utf8.empty() &&
                QueueSessionInputToPane(pane, utf8)) {
                TrackSessionHistoryText(pane, history_text);
            }
            return;
        }
        if (value >= 0xDC00u && value <= 0xDFFFu) {
            if (pane->pending_high_surrogate != 0) {
                const std::uint32_t high =
                    static_cast<std::uint32_t>(pane->pending_high_surrogate);
                pane->pending_high_surrogate = 0;
                AppendUtf8(0x10000u + ((high - 0xD800u) << 10u) +
                               (value - 0xDC00u),
                           &utf8);
                history_text.push_back(static_cast<wchar_t>(high));
                history_text.push_back(codepoint);
            } else {
                AppendUtf8(0xFFFDu, &utf8);
                history_text.push_back(static_cast<wchar_t>(0xFFFD));
            }
            if (QueueSessionInputToPane(pane, utf8)) {
                TrackSessionHistoryText(pane, history_text);
            }
            return;
        }

        if (pane->pending_high_surrogate != 0) {
            // A lone high surrogate is malformed input; make the replacement
            // visible rather than silently dropping the previous WM_CHAR.
            pane->pending_high_surrogate = 0;
            AppendUtf8(0xFFFDu, &utf8);
            history_text.push_back(static_cast<wchar_t>(0xFFFD));
        }
        AppendUtf8(value, &utf8);
        history_text.push_back(codepoint);
        if (QueueSessionInputToPane(pane, utf8)) {
            TrackSessionHistoryText(pane, history_text);
        }
    } catch (...) {
        pane->input_failed = true;
        InvalidateStatusBar();
    }
}

void AppWindow::HandleSessionAltChar(wchar_t codepoint) {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !SessionInputAllowedForPane(*pane) ||
        codepoint == 0) {
        return;
    }
    SnapScrollbackToBottomForInput(pane);
    try {
        std::string utf8;
        utf8.push_back('\x1b');
        AppendUtf8(static_cast<std::uint32_t>(codepoint), &utf8);
        if (QueueSessionInputToPane(pane, utf8)) {
            pane->command_history.InvalidateCurrentLine();
            CancelHistoryPopup();
        }
    } catch (...) {
        pane->input_failed = true;
        InvalidateStatusBar();
    }
}

void AppWindow::HideHistoryPopup() noexcept {
    history_popup_wheel_remainder_ = 0;
    history_popup_swallow_next_double_click_ = false;
    if (!history_popup_visible_ && history_popup_items_.empty() &&
        history_popup_selected_ == 0) {
        return;
    }
    history_popup_visible_ = false;
    history_popup_items_.clear();
    history_popup_selected_ = 0;
    if (hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void AppWindow::ResetHistoryRecall() noexcept {
    history_recall_active_ = false;
    history_recall_pane_id_ = 0;
    history_recall_matches_.clear();
    history_recall_index_ = 0;
}

void AppWindow::InvalidateHistoryPathCache() noexcept {
    history_path_cache_valid_ = false;
    history_path_cache_pane_id_ = 0;
    history_path_cache_revision_ = 0;
    history_path_cache_command_.clear();
    history_path_cache_names_.clear();
}

void AppWindow::InvalidateHistoryPathCacheForPane(
    const SessionTab* pane) noexcept {
    if (pane != nullptr && history_path_cache_pane_id_ == pane->id) {
        InvalidateHistoryPathCache();
    }
}

void AppWindow::ClearCdPredictionForPane(SessionTab* pane) noexcept {
    if (pane == nullptr) {
        return;
    }
    InvalidateHistoryPathCacheForPane(pane);
    pane->cd_directory_request_id = 0;
    pane->cd_directory_query_attempted = false;
    pane->cd_directory_key.clear();
    pane->cd_path_entries.clear();
}

void AppWindow::EnsureCdDirectoryQueryForPane(
    SessionTab* pane,
    const app::CdPathParseResult& parse) noexcept {
    if (pane == nullptr || pane->worker == nullptr || !parse.active ||
        pane->stop_pending || pane->closing || pane->pane_retired) {
        return;
    }
    try {
        const std::wstring key = app::CdPredictionDirectoryKey(parse);
        if (key.empty()) {
            return;
        }
        if (pane->cd_directory_key != key) {
            pane->cd_directory_request_id = 0;
            pane->cd_directory_query_attempted = false;
            pane->cd_directory_key = key;
            pane->cd_path_entries.clear();
        }
        if (pane->cd_directory_query_attempted) {
            return;
        }
        pane->cd_directory_query_attempted = true;
        session::CdDirectoryQuery query;
        switch (parse.root) {
            case app::CdPathRoot::kCwd:
                query.root = session::CdDirectoryQueryRoot::kCwd;
                break;
            case app::CdPathRoot::kHome:
                query.root = session::CdDirectoryQueryRoot::kHome;
                break;
            case app::CdPathRoot::kAbsolute:
                query.root = session::CdDirectoryQueryRoot::kAbsolute;
                break;
            case app::CdPathRoot::kNone:
                return;
        }
        if (!WideToUtf8(parse.query_directory, &query.directory)) {
            return;
        }
        std::uint64_t request_id = 0;
        session::SessionError error;
        bool accepted = false;
        try {
            accepted = pane->worker->PostCdDirectoryRequest(
                query, &request_id, &error);
        } catch (...) {
            accepted = false;
        }
        if (accepted && request_id != 0) {
            pane->cd_directory_request_id = request_id;
        }
    } catch (...) {
        // Directory prediction is an enhancement; allocation failure silently
        // degrades to the history-only popup.
    }
}

void AppWindow::HandleCdDirectoryReadyForPane(SessionTab* pane) noexcept {
    if (pane == nullptr || pane->worker == nullptr) {
        return;
    }
    session::CdDirectoryResult result;
    bool taken = false;
    try {
        taken = pane->worker->TakeCdDirectoryResult(&result);
    } catch (...) {
        taken = false;
    }
    if (!taken) {
        return;
    }
    if (pane->cd_directory_request_id == 0 ||
        result.request_id != pane->cd_directory_request_id) {
        return;
    }
    pane->cd_directory_request_id = 0;
    if (pane->closing || pane->pane_retired || pane->stop_pending) {
        return;
    }
    try {
        if (result.ok) {
            pane->cd_path_entries = app::ParsePathListing(result.raw);
        } else {
            pane->cd_path_entries.clear();
        }
    } catch (...) {
        pane->cd_path_entries.clear();
    }
    if (pane == FocusedSessionPane()) {
        SyncHistoryPopupForPane(pane);
    }
}

void AppWindow::CancelHistoryPopup() noexcept {
    const bool had_state = history_popup_visible_ ||
                           !history_popup_items_.empty() ||
                           !history_popup_query_.empty() ||
                           history_popup_pane_id_ != 0 ||
                           history_popup_dismissed_ ||
                           history_popup_manual_session_;
    if (history_popup_pane_id_ != 0) {
        if (SessionTab* pane = FindSessionPane(history_popup_pane_id_)) {
            ClearCdPredictionForPane(pane);
        }
    }
    history_popup_visible_ = false;
    history_popup_manual_session_ = false;
    history_popup_dismissed_ = false;
    history_popup_pane_id_ = 0;
    history_popup_query_.clear();
    history_popup_items_.clear();
    history_popup_selected_ = 0;
    history_popup_wheel_remainder_ = 0;
    history_popup_swallow_next_double_click_ = false;
    ResetHistoryRecall();
    if (had_state && hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool AppWindow::HistoryPopupActive() const noexcept {
    if (!history_popup_visible_ || history_popup_items_.empty() ||
        search_visible_ || ime_active_ || ime_result_pending_) {
        return false;
    }
    const SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || pane->id != history_popup_pane_id_ ||
        !TmuxShellAssistAllowedForPane(*pane) ||
        !SessionInputAllowedForPane(*pane)) {
        return false;
    }
    return pane->command_history.current_line() == history_popup_query_;
}

bool AppWindow::HistoryPopupHasPathItems() const noexcept {
    for (const app::CdSuggestionItem& item : history_popup_items_) {
        if (item.kind == app::CdSuggestionKind::kDirectory ||
            item.kind == app::CdSuggestionKind::kFile) {
            return true;
        }
    }
    return false;
}

std::wstring AppWindow::BuildHistoryPopupHeader() const {
    const std::wstring count = std::to_wstring(history_popup_items_.size());
    if (HistoryPopupHasPathItems()) {
        return L"命令建议 (" + count +
               L" 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭";
    }
    return L"历史命令 (" + count +
           L" 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭";
}

bool AppWindow::BuildCdParseForPane(
    SessionTab* pane, std::wstring_view line,
    std::size_t cursor_codepoint_index,
    app::CdPathParseResult* parse) const noexcept {
    if (parse == nullptr) {
        return false;
    }
    *parse = app::CdPathParseResult{};
    if (pane == nullptr || pane->worker == nullptr) {
        return false;
    }
    try {
        const session::SessionStatus status = pane->worker->status();
        if (status.state != session::SessionState::kRunning) {
            return false;
        }
        std::wstring cwd;
        const std::string effective_cwd = EffectiveCwdForPane(
            *pane, status.current_directory, TmuxProbeNowMs());
        if (!Utf8ToWideStrict(effective_cwd, &cwd)) {
            return false;
        }
        *parse = app::ParseCdPathPredictionLine(line, cwd,
                                                cursor_codepoint_index);
        return parse->active;
    } catch (...) {
        *parse = app::CdPathParseResult{};
        return false;
    }
}

void AppWindow::ShowCommandSuggestionsForFocusedPane() {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr) {
        SetEditStatus(L"命令建议不可用：当前没有活动会话");
        return;
    }
    if (search_visible_ || ime_active_ || ime_result_pending_ ||
        !TmuxShellAssistAllowedForPane(*pane) ||
        !SessionInputAllowedForPane(*pane)) {
        SetEditStatus(L"命令建议不可用：当前窗格不接收 shell 输入");
        return;
    }
    if (pane->command_history.line_unknown()) {
        SetEditStatus(L"命令建议不可用：当前命令行未知");
        return;
    }
    const std::wstring query = pane->command_history.current_line();
    if (query.empty()) {
        SetEditStatus(L"命令建议不可用：当前命令行为空");
        return;
    }
    if (history_recall_active_) {
        ResetHistoryRecall();
    }
    history_popup_manual_session_ = true;
    history_popup_dismissed_ = false;
    history_popup_pane_id_ = pane->id;
    history_popup_query_ = query;
    history_popup_selected_ = 0;
    history_popup_wheel_remainder_ = 0;
    SyncHistoryPopupForPane(pane);
    if (!history_popup_visible_) {
        SetEditStatus(L"命令建议：没有匹配的候选");
    } else {
        ClearEditStatus();
    }
    if (hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void AppWindow::ToggleHistoryPopupAutoShow() {
    history_popup_auto_show_ = !history_popup_auto_show_;
    history_popup_manual_session_ = false;
    if (!history_popup_auto_show_) {
        CancelHistoryPopup();
    } else if (SessionTab* pane = FocusedSessionPane()) {
        SyncHistoryPopupForPane(pane);
    }
    if (menu_ != nullptr) {
        UpdateMenuState(menu_);
    }
    if (hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void AppWindow::ToggleAlternateScrollWheel() {
    alternate_scroll_wheel_enabled_ = !alternate_scroll_wheel_enabled_;
    if (SessionTab* pane = FocusedSessionPane()) {
        pane->wheel_remainder = 0;
    }
    if (menu_ != nullptr) {
        UpdateMenuState(menu_);
    }
}

bool AppWindow::HistoryRecallActiveForPane(
    const SessionTab* pane) const noexcept {
    if (!history_recall_active_ || pane == nullptr ||
        pane->id != history_recall_pane_id_ ||
        history_recall_index_ >= history_recall_matches_.size()) {
        return false;
    }
    if (!TmuxShellAssistAllowedForPane(*pane) ||
        !SessionInputAllowedForPane(*pane)) {
        return false;
    }
    return pane->command_history.current_line() ==
           history_recall_matches_[history_recall_index_];
}

void AppWindow::RefreshHistoryRecallForPane(SessionTab* pane) noexcept {
    if (!HistoryRecallActiveForPane(pane)) {
        if (pane != nullptr && pane->id == history_recall_pane_id_) {
            ResetHistoryRecall();
        }
        return;
    }
    try {
        const std::wstring current =
            history_recall_matches_[history_recall_index_];
        std::vector<std::wstring> entries = FilterDirectHistoryRecallEntries(
            pane->command_history.RecentEntries());
        std::size_t new_index = entries.size();
        for (std::size_t index = 0; index < entries.size(); ++index) {
            if (entries[index] == current) {
                new_index = index;
                break;
            }
        }
        if (new_index >= entries.size()) {
            ResetHistoryRecall();
            return;
        }
        history_recall_matches_ = std::move(entries);
        history_recall_index_ = new_index;
    } catch (...) {
        ResetHistoryRecall();
    }
}

bool AppWindow::QueueHistoryLineReplacement(SessionTab* pane,
                                            const std::string& encoded) {
    if (pane == nullptr || pane->command_history.line_unknown()) {
        return false;
    }
    const std::size_t erase_count =
        pane->command_history.EraseCountForCurrentLine();
    // Build the whole payload before sending End so an allocation failure
    // cannot leave the remote caret moved with local tracking unchanged.
    std::string payload(erase_count, '\x7f');
    payload += encoded;
    const bool cursor_mid_line =
        pane->command_history.cursor_codepoint_index() < erase_count;
    if (cursor_mid_line) {
        terminal::KeyEvent end_key;
        end_key.key = terminal::Key::kEnd;
        if (!QueueSessionKey(end_key)) {
            return false;
        }
    }
    SnapScrollbackToBottomForInput(pane);
    if (!QueueSessionInputToPane(pane, payload)) {
        if (cursor_mid_line) {
            // The End key was already queued, so the remote caret moved even
            // though the replacement payload failed; fail closed locally.
            pane->command_history.InvalidateCurrentLine();
            if (pane == FocusedSessionPane()) {
                CancelHistoryPopup();
            }
        }
        return false;
    }
    return true;
}

void AppWindow::RefreshHistoryStateAfterLineEdit(SessionTab* pane) noexcept {
    if (pane == nullptr) {
        return;
    }
    if (history_recall_active_ && pane->id == history_recall_pane_id_ &&
        !HistoryRecallActiveForPane(pane)) {
        ResetHistoryRecall();
    }
    SyncHistoryPopupForPane(pane);
}

bool AppWindow::ApplyHistoryRecallLine(SessionTab* pane,
                                       std::wstring_view command) {
    if (pane == nullptr) {
        return false;
    }
    // AUD-83: with an unknown tracked line we cannot know how many DEL bytes
    // to send; never append to a remote line that may still hold text.
    if (pane->command_history.line_unknown()) {
        return false;
    }
    try {
        if (!command.empty()) {
            if (command.size() > app::kMaxTrackedCommandLine) {
                SetEditStatus(L"history fill skipped: command too long");
                return false;
            }
            for (const wchar_t value : command) {
                if (value < 0x20 || value == 0x7f) {
                    SetEditStatus(
                        L"history fill skipped: command contains control characters");
                    return false;
                }
            }
        }
        std::string encoded;
        if (!WideToUtf8(command, &encoded)) {
            SetEditStatus(L"history fill failed: invalid text");
            return false;
        }
        if (!QueueHistoryLineReplacement(pane, encoded)) {
            SetEditStatus(SessionInputAllowedForPane(*pane)
                              ? L"history fill failed: input queue full"
                              : L"history fill failed: session stopped");
            return false;
        }
        if (command.empty()) {
            pane->command_history.ResetCurrentLine();
        } else {
            pane->command_history.ReplaceCurrentLine(command);
        }
        ClearEditStatus();
        return true;
    } catch (...) {
        SetEditStatus(L"history fill failed: allocation failure");
        return false;
    }
}

void AppWindow::SyncHistoryPopupForPane(SessionTab* pane) noexcept {
    if (pane == nullptr || pane != FocusedSessionPane()) {
        return;
    }
    if (search_visible_ || !TmuxShellAssistAllowedForPane(*pane) ||
        ime_active_ || ime_result_pending_ ||
        !SessionInputAllowedForPane(*pane)) {
        CancelHistoryPopup();
        return;
    }
    if (pane->command_history.line_unknown()) {
        // AUD-83: the tracked prefix no longer describes the remote line.
        history_popup_manual_session_ = false;
        HideHistoryPopup();
        return;
    }
    if (HistoryRecallActiveForPane(pane)) {
        HideHistoryPopup();
        return;
    }
    try {
        const std::wstring& query = pane->command_history.current_line();
        const bool query_changed =
            history_popup_pane_id_ != pane->id ||
            history_popup_query_ != query;
        if (query_changed) {
            history_popup_pane_id_ = pane->id;
            history_popup_query_ = query;
            history_popup_dismissed_ = false;
            history_popup_selected_ = 0;
            history_popup_wheel_remainder_ = 0;
        }
        if (history_popup_dismissed_) {
            HideHistoryPopup();
            return;
        }
        if (!history_popup_auto_show_ && !history_popup_manual_session_) {
            HideHistoryPopup();
            return;
        }
        if (query.empty() && (query_changed || !history_popup_visible_)) {
            HideHistoryPopup();
            return;
        }

        app::CdPathParseResult parse;
        if (BuildCdParseForPane(pane, query,
                                pane->command_history.cursor_codepoint_index(),
                                &parse)) {
            EnsureCdDirectoryQueryForPane(pane, parse);
        }

        std::vector<app::CdPathEntry> path_entries;
        if (parse.active) {
            const std::wstring key = app::CdPredictionDirectoryKey(parse);
            if (!key.empty() && pane->cd_directory_key == key) {
                path_entries = pane->cd_path_entries;
            }
            // AUD-98: extracting path names from the merged history is
            // expensive (up to 2200 entries). Cache it per pane + command +
            // history snapshot revision and rebuild only when history changes.
            const std::uint64_t revision =
                pane->command_history.revision();
            if (!history_path_cache_valid_ ||
                history_path_cache_pane_id_ != pane->id ||
                history_path_cache_revision_ != revision ||
                history_path_cache_command_ != parse.command) {
                const std::vector<std::wstring> merged =
                    pane->command_history.MergedEntriesForPathExtraction();
                history_path_cache_names_ =
                    app::ExtractHistoryPathNames(merged, parse.command);
                history_path_cache_pane_id_ = pane->id;
                history_path_cache_revision_ = revision;
                history_path_cache_command_ = parse.command;
                history_path_cache_valid_ = true;
            }
        }

        std::vector<std::wstring> history_matches =
            query.empty() ? pane->command_history.RecentEntries()
                          : pane->command_history.Query(query);
        std::unordered_set<std::wstring> empty_history_names;
        std::vector<app::CdSuggestionItem> items =
            app::BuildPathSuggestionItems(
                parse, path_entries,
                parse.active ? history_path_cache_names_ : empty_history_names,
                history_matches);
        if (items.empty()) {
            HideHistoryPopup();
            return;
        }

        const std::size_t old_selected = history_popup_selected_;
        const bool had_old_selected =
            old_selected < history_popup_items_.size();
        app::CdSuggestionKind old_kind = app::CdSuggestionKind::kHistoryCommand;
        std::wstring old_display;
        if (had_old_selected) {
            old_kind = history_popup_items_[old_selected].kind;
            old_display = history_popup_items_[old_selected].display;
        }
        if (query_changed) {
            history_popup_selected_ = 0;
        } else if (had_old_selected) {
            std::size_t found = items.size();
            for (std::size_t index = 0; index < items.size(); ++index) {
                if (items[index].kind == old_kind &&
                    items[index].display == old_display) {
                    found = index;
                    break;
                }
            }
            if (found < items.size()) {
                history_popup_selected_ = found;
            } else if (old_selected >= items.size()) {
                history_popup_selected_ = items.size() - 1;
            } else {
                history_popup_selected_ = 0;
            }
        }
        if (history_popup_selected_ >= items.size()) {
            history_popup_selected_ = items.size() - 1;
        }
        history_popup_items_ = std::move(items);
        const bool was_visible = history_popup_visible_;
        history_popup_visible_ = true;
        if (!was_visible && pane != nullptr && pane->selection_alternate) {
            ClearSelectionForPane(pane);
        }
        if (hwnd_ != nullptr) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    } catch (...) {
        HideHistoryPopup();
    }
}

void AppWindow::TrackSessionHistoryText(SessionTab* pane,
                                        std::wstring_view text) noexcept {
    if (pane == nullptr) {
        return;
    }
    if (!TmuxShellAssistAllowedForPane(*pane)) {
        // Input sent to an alternate-screen tmux shell while the gate is
        // closed is not tracked; the remote line may now hold text, so fail
        // closed instead of letting a later enable assume an empty prompt.
        if (pane->alt_screen) {
            InvalidateTmuxShellAssistForPane(pane);
        }
        return;
    }
    pane->command_history.AppendText(text);
    if (pane->command_history.current_line().empty()) {
        bool reset_or_submit = false;
        bool line_submitted = false;
        for (const wchar_t value : text) {
            if (value == L'\r' || value == L'\n') {
                reset_or_submit = true;
                line_submitted = true;
                break;
            }
            if (value < 0x20 && value != L'\b') {
                reset_or_submit = true;
                break;
            }
        }
        if (line_submitted) {
            ScheduleTmuxSubmitProbeForPane(pane);
        }
        if (reset_or_submit) {
            pane->tmux_tui_exit_hint = false;
            if (pane == FocusedSessionPane()) {
                CancelHistoryPopup();
            }
            return;
        }
    }
    RefreshHistoryStateAfterLineEdit(pane);
}

void AppWindow::AcceptHistorySelection() {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || history_popup_items_.empty() ||
        history_popup_selected_ >= history_popup_items_.size() ||
        !HistoryPopupActive() || pane->command_history.line_unknown()) {
        return;
    }
    try {
        const app::CdSuggestionItem item =
            history_popup_items_[history_popup_selected_];
        if (item.kind != app::CdSuggestionKind::kHistoryCommand) {
            // RC-06-2: path candidates replace only the active token range
            // [token_begin, token_end); history candidates keep the RC-06-1
            // whole-line replacement below.
            const std::wstring& line = pane->command_history.current_line();
            const std::size_t cursor =
                pane->command_history.cursor_codepoint_index();
            app::CdPathParseResult parse;
            if (!BuildCdParseForPane(pane, line, cursor, &parse) ||
                cursor < parse.token_begin || cursor > parse.token_end ||
                parse.token_end > pane->command_history
                                      .EraseCountForCurrentLine()) {
                SetEditStatus(L"path fill skipped: command line changed");
                return;
            }
            const std::wstring& replacement = item.replacement;
            if (replacement.empty()) {
                SetEditStatus(L"path fill skipped: invalid candidate");
                return;
            }
            if (replacement.size() > app::kMaxTrackedCommandLine) {
                SetEditStatus(L"path fill skipped: candidate too long");
                return;
            }
            for (const wchar_t value : replacement) {
                if (value < 0x20 || value == 0x7f) {
                    SetEditStatus(L"path fill skipped: invalid candidate");
                    return;
                }
            }
            if (!pane->command_history.CanReplaceCodepointRange(
                    parse.token_begin, parse.token_end, replacement)) {
                SetEditStatus(L"path fill skipped: command too long");
                return;
            }
            std::string encoded;
            if (!WideToUtf8(replacement, &encoded)) {
                SetEditStatus(L"path fill failed: invalid text");
                return;
            }
            const std::size_t erase_left = cursor - parse.token_begin;
            const std::size_t erase_right = parse.token_end - cursor;
            std::string payload;
            payload.reserve(erase_left + erase_right * 4 + encoded.size());
            payload.append(erase_left, '\x7f');
            for (std::size_t index = 0; index < erase_right; ++index) {
                payload.append("\x1b[3~", 4);
            }
            payload.append(encoded);
            SnapScrollbackToBottomForInput(pane);
            if (!QueueSessionInputToPane(pane, payload)) {
                SetEditStatus(SessionInputAllowedForPane(*pane)
                                  ? L"path fill failed: input queue full"
                                  : L"path fill failed: session stopped");
                return;
            }
            if (!pane->command_history.ReplaceCodepointRange(
                    parse.token_begin, parse.token_end, replacement)) {
                // The replacement bytes are already queued for the remote
                // shell; local tracking can no longer describe the line.
                pane->command_history.InvalidateCurrentLine();
                SetEditStatus(L"path fill failed: local line tracking lost");
                CancelHistoryPopup();
                return;
            }
            ClearEditStatus();
            CancelHistoryPopup();
            return;
        }
        const std::wstring& command = item.fill_command;
        if (command.empty()) {
            return;
        }
        if (command.size() > app::kMaxTrackedCommandLine) {
            SetEditStatus(L"history fill skipped: command too long");
            return;
        }
        for (const wchar_t value : command) {
            if (value < 0x20 || value == 0x7f) {
                SetEditStatus(
                    L"history fill skipped: command contains control characters");
                return;
            }
        }
        std::string encoded;
        if (!WideToUtf8(command, &encoded)) {
            SetEditStatus(L"history fill failed: invalid text");
            return;
        }
        if (!QueueHistoryLineReplacement(pane, encoded)) {
            SetEditStatus(SessionInputAllowedForPane(*pane)
                              ? L"history fill failed: input queue full"
                              : L"history fill failed: session stopped");
            return;
        }
        pane->command_history.ReplaceCurrentLine(command);
        ClearEditStatus();
        CancelHistoryPopup();
    } catch (...) {
        SetEditStatus(L"history fill failed: allocation failure");
    }
}

bool AppWindow::TryHandleHistoryRecallKey(WPARAM key) {
    if (key != VK_UP && key != VK_DOWN) {
        return false;
    }
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !TmuxShellAssistAllowedForPane(*pane) ||
        search_visible_ || !SessionInputAllowedForPane(*pane)) {
        return false;
    }
    if (AltPressed() || ControlPressed() || ShiftPressed()) {
        return false;
    }
    if (pane->command_history.line_unknown()) {
        // AUD-83: the remote line may be non-empty; pass Up/Down through to
        // the shell's own history instead of inserting with zero DELs.
        return false;
    }
    if (HistoryRecallActiveForPane(pane)) {
        if (key == VK_UP) {
            if (history_recall_index_ + 1 <
                history_recall_matches_.size()) {
                if (ApplyHistoryRecallLine(
                        pane,
                        history_recall_matches_[history_recall_index_ + 1])) {
                    ++history_recall_index_;
                }
            }
            return true;
        }
        if (history_recall_index_ > 0) {
            if (ApplyHistoryRecallLine(
                    pane,
                    history_recall_matches_[history_recall_index_ - 1])) {
                --history_recall_index_;
            }
            return true;
        }
        if (ApplyHistoryRecallLine(pane, std::wstring_view{})) {
            ResetHistoryRecall();
        }
        return true;
    }
    if (!pane->command_history.current_line().empty()) {
        return false;
    }
    if (key != VK_UP) {
        return false;
    }
    try {
        std::vector<std::wstring> entries = FilterDirectHistoryRecallEntries(
            pane->command_history.RecentEntries());
        if (entries.empty()) {
            return false;
        }
        CancelHistoryPopup();
        history_recall_matches_ = std::move(entries);
        history_recall_index_ = 0;
        history_recall_pane_id_ = pane->id;
        history_recall_active_ = true;
        if (!ApplyHistoryRecallLine(pane, history_recall_matches_[0])) {
            ResetHistoryRecall();
        }
        return true;
    } catch (...) {
        ResetHistoryRecall();
        return false;
    }
}

bool AppWindow::HandleHistoryKeyDown(WPARAM key) {
    if (!HistoryPopupActive()) {
        if (history_popup_visible_) {
            HideHistoryPopup();
        }
        if (TryHandleHistoryRecallKey(key)) {
            return true;
        }
        // Even when the popup is hidden, remote line-editing/history keys
        // change the shell's line out of band. The line may still hold text,
        // so mark it unknown: typing must not extend a stale prefix, Tab fill
        // stays disabled, and the next CR/LF starts a fresh tracked line.
        if (key == VK_UP || key == VK_DOWN || key == VK_TAB ||
            IsHistoryLineEditingKey(key)) {
            if (SessionTab* pane = FocusedSessionPane()) {
                pane->command_history.InvalidateCurrentLine();
            }
            if (history_recall_active_) {
                ResetHistoryRecall();
            }
            CancelHistoryPopup();
        }
        return false;
    }
    switch (key) {
    case VK_UP:
        if (history_popup_selected_ > 0) {
            --history_popup_selected_;
            if (hwnd_ != nullptr) {
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        }
        return true;
    case VK_DOWN:
        if (history_popup_selected_ + 1 < history_popup_items_.size()) {
            ++history_popup_selected_;
            if (hwnd_ != nullptr) {
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        }
        return true;
    case VK_ESCAPE:
        history_popup_suppress_char_ = 0x1b;
        history_popup_dismissed_ = true;
        history_popup_manual_session_ = false;
        HideHistoryPopup();
        return true;
    case VK_RIGHT:
        // RC-06-2: Right accepts the selected candidate; the arrow itself is
        // consumed and never reaches the remote shell.
        history_popup_suppress_char_ = 0;
        AcceptHistorySelection();
        return true;
    case VK_TAB:
        // RC-06-2: Tab is no longer consumed by the popup. Invalidate the
        // local line and close the popup, then let the normal key/char path
        // forward Tab to the remote shell's own completion.
        if (SessionTab* pane = FocusedSessionPane()) {
            pane->command_history.InvalidateCurrentLine();
        }
        if (history_recall_active_) {
            ResetHistoryRecall();
        }
        CancelHistoryPopup();
        return false;
    case VK_RETURN:
        // Enter continues through WM_CHAR so it submits the current line and
        // records it in history through the normal input path.
        return false;
    default:
        break;
    }

    if (IsHistoryLineEditingKey(key)) {
        if (SessionTab* pane = FocusedSessionPane()) {
            pane->command_history.InvalidateCurrentLine();
        }
        if (history_recall_active_) {
            ResetHistoryRecall();
        }
        CancelHistoryPopup();
        return false;
    }
    if (key >= VK_F1 && key <= VK_F24) {
        HideHistoryPopup();
        return false;
    }
    return false;
}

void AppWindow::DismissHistoryPopup() noexcept {
    history_popup_dismissed_ = true;
    history_popup_manual_session_ = false;
    HideHistoryPopup();
}

bool AppWindow::ComputeHistoryPopupLayout(
    HistoryPopupLayout* out) const noexcept {
    if (out == nullptr) {
        return false;
    }
    *out = HistoryPopupLayout{};
    if (!HistoryPopupActive() || !layout_.valid) {
        return false;
    }
    const SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr) {
        return false;
    }
    const render::GridLayout* grid = GridForPane(pane);
    if (grid == nullptr || !grid->valid || grid->rows == 0 ||
        grid->columns == 0) {
        return false;
    }
    RECT pane_rect = layout_.canvas;
    if (const PaneLayout* pane_layout = ActivePaneLayout()) {
        if (const PaneLayoutEntry* entry = pane_layout->Find(pane->id)) {
            pane_rect = entry->rect;
        }
    }
    if (pane_rect.right <= pane_rect.left ||
        pane_rect.bottom <= pane_rect.top) {
        return false;
    }
    const int pad = std::max(2, dpi_.ScaleDip(8));
    const int pane_width =
        static_cast<int>(pane_rect.right - pane_rect.left);
    const int width = std::min(dpi_.ScaleDip(460), pane_width - 2 * pad);
    if (width < dpi_.ScaleDip(120)) {
        return false;
    }
    const int row_h =
        std::max(dpi_.ScaleDip(18),
                 static_cast<int>(grid->cell_height) + dpi_.ScaleDip(2));
    const int header_h = std::max(dpi_.ScaleDip(20), row_h);
    const int chrome = header_h + 2 * pad;
    unsigned cursor_row = pane->cursor.row;
    if (cursor_row >= grid->rows) {
        cursor_row = grid->rows - 1;
    }
    unsigned cursor_col = pane->cursor.col;
    if (cursor_col >= grid->columns) {
        cursor_col = 0;
    }
    const RECT cursor_cell = grid->CellRect(cursor_row, cursor_col);
    int left = pane_rect.left + pad;
    int right = left + width;
    if (right > pane_rect.right - pad) {
        right = pane_rect.right - pad;
        left = right - width;
    }
    if (left < pane_rect.left) {
        left = pane_rect.left;
        right = left + width;
    }

    int top = 0;
    int height = 0;
    int visible = 0;
    const int above_available =
        (cursor_cell.top - dpi_.ScaleDip(2)) - (pane_rect.top + pad);
    int fit = (above_available - chrome) / row_h;
    if (fit >= 1) {
        visible = std::min<int>(
            std::min<int>(6, static_cast<int>(history_popup_items_.size())),
            fit);
        height = chrome + visible * row_h;
        top = cursor_cell.top - dpi_.ScaleDip(2) - height;
    } else {
        const int below_top = cursor_cell.bottom + dpi_.ScaleDip(2);
        const int below_available = (pane_rect.bottom - pad) - below_top;
        fit = (below_available - chrome) / row_h;
        if (fit < 1) {
            return false;
        }
        visible = std::min<int>(
            std::min<int>(6, static_cast<int>(history_popup_items_.size())),
            fit);
        height = chrome + visible * row_h;
        top = below_top;
    }
    if (top < pane_rect.top + pad) {
        top = pane_rect.top + pad;
    }
    if (top + height > pane_rect.bottom - pad) {
        top = pane_rect.bottom - pad - height;
    }
    if (top < pane_rect.top) {
        top = pane_rect.top;
    }
    if (height <= 0 || top + height > pane_rect.bottom + 1) {
        return false;
    }

    RECT rect{left, top, right, top + height};
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return false;
    }
    std::size_t first_row = 0;
    std::size_t visible_rows = static_cast<std::size_t>(visible);
    std::size_t selected = history_popup_selected_;
    if (selected >= history_popup_items_.size()) {
        selected = 0;
    }
    first_row =
        selected >= visible_rows ? selected - visible_rows + 1 : 0;
    if (first_row + visible_rows > history_popup_items_.size()) {
        first_row = history_popup_items_.size() - visible_rows;
    }
    out->rect = rect;
    out->header = RECT{rect.left + pad, rect.top + pad, rect.right - pad,
                       rect.top + pad + header_h};
    out->first_row = first_row;
    out->visible_rows = visible_rows;
    out->pad = pad;
    out->row_height = row_h;
    out->header_height = header_h;
    return true;
}

RECT AppWindow::HistoryPopupRowRect(const HistoryPopupLayout& layout,
                                    std::size_t item_index) const noexcept {
    if (item_index < layout.first_row ||
        item_index >= layout.first_row + layout.visible_rows ||
        item_index >= history_popup_items_.size()) {
        return RECT{};
    }
    const int row_top =
        layout.rect.top + layout.pad + layout.header_height +
        static_cast<int>(item_index - layout.first_row) * layout.row_height;
    RECT row{layout.rect.left + layout.pad, row_top,
             layout.rect.right - layout.pad, row_top + layout.row_height};
    if (row.right <= row.left || row.bottom <= row.top) {
        return RECT{};
    }
    return row;
}

AppWindow::HistoryPopupHit AppWindow::HitTestHistoryPopup(
    int x, int y, HistoryPopupLayout* layout,
    std::size_t* item_index) const noexcept {
    if (item_index != nullptr) {
        *item_index = 0;
    }
    HistoryPopupLayout computed{};
    HistoryPopupLayout* target = layout != nullptr ? layout : &computed;
    if (!ComputeHistoryPopupLayout(target)) {
        return HistoryPopupHit::kOutside;
    }
    const POINT point{x, y};
    if (PtInRect(&target->rect, point) == FALSE) {
        return HistoryPopupHit::kOutside;
    }
    for (std::size_t row = 0; row < target->visible_rows; ++row) {
        const std::size_t index = target->first_row + row;
        if (index >= history_popup_items_.size()) {
            break;
        }
        const RECT row_rect = HistoryPopupRowRect(*target, index);
        if (row_rect.right > row_rect.left && row_rect.bottom > row_rect.top &&
            PtInRect(&row_rect, point) != FALSE) {
            if (item_index != nullptr) {
                *item_index = index;
            }
            return HistoryPopupHit::kRow;
        }
    }
    if (PtInRect(&target->header, point) != FALSE ||
        PtInRect(&target->rect, point) != FALSE) {
        return HistoryPopupHit::kChrome;
    }
    return HistoryPopupHit::kOutside;
}

bool AppWindow::SelectHistoryPopupIndex(std::size_t index) noexcept {
    if (!HistoryPopupActive() || index >= history_popup_items_.size()) {
        return false;
    }
    if (history_popup_selected_ == index) {
        return true;
    }
    history_popup_selected_ = index;
    if (hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return true;
}

bool AppWindow::HandleHistoryPopupMouseDown(HWND hwnd, WPARAM message,
                                            int x, int y,
                                            bool double_click) noexcept {
    (void)hwnd;
    if (!HistoryPopupActive()) {
        return false;
    }
    HistoryPopupLayout layout{};
    std::size_t item_index = 0;
    const HistoryPopupHit hit =
        HitTestHistoryPopup(x, y, &layout, &item_index);
    if (hit == HistoryPopupHit::kOutside) {
        if (message == WM_LBUTTONDOWN || double_click) {
            DismissHistoryPopup();
        }
        return false;
    }
    if (double_click || message != WM_LBUTTONDOWN ||
        hit != HistoryPopupHit::kRow) {
        return true;
    }
    SelectHistoryPopupIndex(item_index);
    AcceptHistorySelection();
    if (!HistoryPopupActive()) {
        history_popup_swallow_next_double_click_ = true;
    }
    return true;
}

bool AppWindow::HandleHistoryPopupMouseMove(int x, int y) noexcept {
    if (!HistoryPopupActive()) {
        return false;
    }
    HistoryPopupLayout layout{};
    std::size_t item_index = 0;
    const HistoryPopupHit hit =
        HitTestHistoryPopup(x, y, &layout, &item_index);
    if (hit == HistoryPopupHit::kOutside) {
        return false;
    }
    if (hit == HistoryPopupHit::kRow) {
        SelectHistoryPopupIndex(item_index);
    }
    return true;
}

bool AppWindow::HandleHistoryPopupWheel(WPARAM wparam,
                                        LPARAM lparam) noexcept {
    if (!HistoryPopupActive() || hwnd_ == nullptr) {
        return false;
    }
    if ((GET_KEYSTATE_WPARAM(wparam) & MK_CONTROL) != 0) {
        return false;
    }
    POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    if (ScreenToClient(hwnd_, &point) == FALSE) {
        return false;
    }
    HistoryPopupLayout layout{};
    std::size_t item_index = 0;
    if (HitTestHistoryPopup(point.x, point.y, &layout, &item_index) ==
        HistoryPopupHit::kOutside) {
        return false;
    }
    const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
    if (delta == 0) {
        return true;
    }
    history_popup_wheel_remainder_ += delta;
    const int notches = history_popup_wheel_remainder_ / WHEEL_DELTA;
    history_popup_wheel_remainder_ %= WHEEL_DELTA;
    if (notches == 0) {
        return true;
    }
    const std::size_t count = history_popup_items_.size();
    if (count == 0) {
        return true;
    }
    std::size_t selected = history_popup_selected_;
    if (selected >= count) {
        selected = 0;
    }
    if (notches > 0) {
        const std::size_t step = static_cast<std::size_t>(notches);
        selected = selected > step ? selected - step : 0;
    } else {
        const std::size_t step =
            static_cast<std::size_t>(-static_cast<long long>(notches));
        if (step >= count - selected) {
            selected = count - 1;
        } else {
            selected += step;
        }
    }
    SelectHistoryPopupIndex(selected);
    return true;
}

void AppWindow::PaintD2DHistoryPopup() {
    HistoryPopupLayout popup{};
    if (!ComputeHistoryPopupLayout(&popup)) {
        return;
    }
    FillD2DRectColor(renderer_, popup.rect, kDividerColor);
    RECT inner = popup.rect;
    InflateRect(&inner, -1, -1);
    if (inner.right > inner.left && inner.bottom > inner.top) {
        FillD2DRectColor(renderer_, inner, kSearchBarColor);
    }
    if (history_popup_selected_ >= popup.first_row &&
        history_popup_selected_ < popup.first_row + popup.visible_rows) {
        const RECT row =
            HistoryPopupRowRect(popup, history_popup_selected_);
        if (row.right > row.left && row.bottom > row.top) {
            FillD2DRectColor(renderer_, row, kTabActiveColor);
        }
    }
}

void AppWindow::PaintGdiHistoryPopupBackground(HDC dc) {
    if (dc == nullptr) {
        return;
    }
    HistoryPopupLayout popup{};
    if (!ComputeHistoryPopupLayout(&popup)) {
        return;
    }
    FillRectColor(dc, popup.rect, kDividerColor);
    RECT inner = popup.rect;
    InflateRect(&inner, -1, -1);
    if (inner.right > inner.left && inner.bottom > inner.top) {
        FillRectColor(dc, inner, kSearchBarColor);
    }
    if (history_popup_selected_ >= popup.first_row &&
        history_popup_selected_ < popup.first_row + popup.visible_rows) {
        const RECT row =
            HistoryPopupRowRect(popup, history_popup_selected_);
        if (row.right > row.left && row.bottom > row.top) {
            FillRectColor(dc, row, kTabActiveColor);
        }
    }
}

void AppWindow::PaintHistoryPopupText(HDC dc) {
    if (dc == nullptr) {
        return;
    }
    HistoryPopupLayout popup{};
    if (!ComputeHistoryPopupLayout(&popup)) {
        return;
    }

    std::wstring header;
    try {
        header = BuildHistoryPopupHeader();
    } catch (...) {
        header = L"历史命令";
    }
    if (header.empty()) {
        header = HistoryPopupHasPathItems() ? L"命令建议"
                                                 : L"历史命令";
    }
    DrawTextLabel(dc, popup.header, header.c_str(), kMutedTextColor, 0,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS |
                      DT_NOPREFIX);

    for (std::size_t row_index = 0; row_index < popup.visible_rows;
         ++row_index) {
        const std::size_t item_index = popup.first_row + row_index;
        if (item_index >= history_popup_items_.size()) {
            break;
        }
        const RECT row_rect = HistoryPopupRowRect(popup, item_index);
        if (row_rect.right <= row_rect.left ||
            row_rect.bottom <= row_rect.top) {
            continue;
        }
        const bool selected = item_index == history_popup_selected_;
        DrawTextLabel(
            dc, row_rect, history_popup_items_[item_index].display.c_str(),
            selected ? kTabActiveTextColor : kSearchTextColor,
            dpi_.ScaleDip(8),
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS |
                DT_NOPREFIX);
    }
}

#ifdef SUTTY_D2D_TEST_HOOKS
bool AppWindow::history_popup_visible_for_testing() const noexcept {
    return HistoryPopupActive();
}

std::size_t AppWindow::history_popup_count_for_testing() const noexcept {
    return HistoryPopupActive() ? history_popup_items_.size() : 0;
}

std::size_t AppWindow::history_popup_selected_for_testing() const noexcept {
    return HistoryPopupActive() ? history_popup_selected_ : 0;
}

std::vector<std::wstring> AppWindow::history_popup_matches_for_testing()
    const {
    if (!HistoryPopupActive()) {
        return {};
    }
    try {
        std::vector<std::wstring> displays;
        displays.reserve(history_popup_items_.size());
        for (const app::CdSuggestionItem& item : history_popup_items_) {
            displays.push_back(item.display);
        }
        return displays;
    } catch (...) {
        return {};
    }
}

std::wstring AppWindow::history_popup_header_for_testing() const {
    if (!HistoryPopupActive()) {
        return {};
    }
    try {
        return BuildHistoryPopupHeader();
    } catch (...) {
        return {};
    }
}

RECT AppWindow::history_popup_rect_for_testing() const noexcept {
    HistoryPopupLayout popup{};
    if (!ComputeHistoryPopupLayout(&popup)) {
        return RECT{};
    }
    return popup.rect;
}

RECT AppWindow::history_popup_row_rect_for_testing(
    std::size_t item_index) const noexcept {
    HistoryPopupLayout popup{};
    if (!ComputeHistoryPopupLayout(&popup)) {
        return RECT{};
    }
    return HistoryPopupRowRect(popup, item_index);
}
#endif

ImeReadResult AppWindow::ReadImeText(DWORD attribute,
                                      std::wstring* text) noexcept {
    if (ime_ == nullptr) {
        return ImeReadResult::kUnavailable;
    }
    try {
        return ime_->ReadCompositionString(
            hwnd_, attribute, kMaxImeCompositionUtf16, text);
    } catch (...) {
        if (text != nullptr) {
            text->clear();
        }
        return ImeReadResult::kUnavailable;
    }
}

void AppWindow::ReadImeCursor(std::size_t* cursor) noexcept {
    if (cursor == nullptr) {
        return;
    }
    // A cursor offset is an enhancement, not a commit prerequisite. A backend
    // that cannot report it falls back to the end of the preview.
    *cursor = ime_text_.size();
    if (ime_ == nullptr) {
        return;
    }
    try {
        std::size_t value = 0;
        if (ime_->ReadCompositionCursor(
                hwnd_, ime_text_.size(), &value) == ImeReadResult::kOk) {
            *cursor = std::min(value, ime_text_.size());
        }
    } catch (...) {
        *cursor = ime_text_.size();
    }
}

void AppWindow::InvalidateImeCompositionArea(
    const CompositionLayout& layout) noexcept {
    const render::GridLayout* grid = GridForPane(FocusedSessionPane());
    if (hwnd_ == nullptr || grid == nullptr || !grid->valid ||
        grid->columns == 0 || grid->cell_width == 0) {
        return;
    }

    RECT area{};
    bool any = false;
    for (const CompositionRow& row : layout.rows) {
        if (row.row >= grid->rows ||
            row.first_column >= grid->columns ||
            row.column_count == 0) {
            continue;
        }
        const unsigned visible_columns = std::min(
            row.column_count, grid->columns - row.first_column);
        if (visible_columns == 0) {
            continue;
        }
        RECT row_rect = grid->CellRect(row.row, row.first_column);
        row_rect.right = row_rect.left + static_cast<LONG>(
            visible_columns * grid->cell_width);
        if (!any) {
            area = row_rect;
            any = true;
        } else {
            area.left = std::min(area.left, row_rect.left);
            area.top = std::min(area.top, row_rect.top);
            area.right = std::max(area.right, row_rect.right);
            area.bottom = std::max(area.bottom, row_rect.bottom);
        }
    }
    if (any) {
        InvalidateRect(hwnd_, &area, FALSE);
    }
}

void AppWindow::ClearImeLayout() noexcept {
    InvalidateImeCompositionArea(ime_layout_);
    ime_layout_ = CompositionLayout{};
}

bool AppWindow::ComputeImePlacement(
    ImeWindowPlacement* placement) const noexcept {
    const render::GridLayout* grid = GridForPane(FocusedSessionPane());
    if (placement == nullptr || ime_ == nullptr || hwnd_ == nullptr ||
        grid == nullptr || !grid->valid || grid->columns == 0 ||
        grid->rows == 0) {
        return false;
    }

    RECT client{};
    if (!GetClientRect(hwnd_, &client) || client.right <= 0 ||
        client.bottom <= 0) {
        return false;
    }

    ImePlacementGrid placement_grid;
    placement_grid.origin_x = grid->origin_x;
    placement_grid.origin_y = grid->origin_y;
    placement_grid.cell_width = grid->cell_width;
    placement_grid.cell_height = grid->cell_height;
    placement_grid.columns = grid->columns;
    placement_grid.rows = grid->rows;
    placement_grid.client_width = static_cast<int>(client.right);
    placement_grid.client_height = static_cast<int>(client.bottom);

    return ComputeImeWindowPlacement(ime_layout_, ime_anchor_row_,
                                     ime_anchor_column_, placement_grid,
                                     placement);
}

bool AppWindow::PositionImeCompositionWindow() noexcept {
    ImeWindowPlacement placement;
    if (!ComputeImePlacement(&placement)) {
        ime_composition_window_failed_ = true;
        return false;
    }

    const bool positioned = ime_->SetCompositionWindow(
        hwnd_, POINT{placement.composition.x, placement.composition.y});
    ime_composition_window_failed_ = !positioned;
    return positioned;
}

bool AppWindow::PositionImeCandidateWindow() noexcept {
    if (ime_ == nullptr || ime_layout_.rows.empty()) {
        return false;
    }

    ImeWindowPlacement placement;
    if (!ComputeImePlacement(&placement)) {
        ime_candidate_window_failed_ = true;
        return false;
    }

    const bool positioned = ime_->SetCandidateWindow(
        hwnd_, POINT{placement.candidate.x, placement.candidate.y});
    ime_candidate_window_failed_ = !positioned;
    return positioned;
}

void AppWindow::UpdateImeWindowPositionStatus() noexcept {
    constexpr wchar_t kMessage[] = L"IME window position failed";
    if (ime_composition_window_failed_ || ime_candidate_window_failed_) {
        if (edit_status_ != kMessage) {
            SetEditStatus(kMessage);
        }
        return;
    }
    if (edit_status_ == kMessage) {
        ClearEditStatus();
    }
}

bool AppWindow::RebuildImeLayout() noexcept {
    const render::GridLayout* grid = GridForPane(FocusedSessionPane());
    if (!ime_active_ || ime_text_.empty() || grid == nullptr ||
        !grid->valid || grid->columns == 0 || grid->rows == 0) {
        ClearImeLayout();
        return true;
    }

    CompositionWidthBinding binding{&text_chain_, &cell_metrics_};
    CompositionWidthContext width;
    width.context = &binding;
    width.resolve = &ResolveCompositionWidth;

    CompositionLayout next;
    try {
        if (!BuildCompositionLayout(
                ime_text_,
                ime_caret_,
                ime_anchor_row_,
                ime_anchor_column_,
                grid->columns,
                grid->rows,
                width,
                &next)) {
            ClearImeLayout();
            return false;
        }
    } catch (const std::bad_alloc&) {
        ClearImeLayout();
        return false;
    } catch (const std::length_error&) {
        ClearImeLayout();
        return false;
    }

    InvalidateImeCompositionArea(ime_layout_);
    ime_layout_ = std::move(next);
    InvalidateImeCompositionArea(ime_layout_);
    return true;
}

bool AppWindow::CommitImeResult() noexcept {
    std::wstring text;
    const ImeReadResult read = ReadImeText(GCS_RESULTSTR, &text);
    if (read == ImeReadResult::kTooLarge) {
        SetEditStatus(L"IME composition too long");
        CancelImeComposition();
        return false;
    }
    if (read != ImeReadResult::kOk) {
        SetEditStatus(L"IME composition unavailable");
        CancelImeComposition();
        return false;
    }

    // Even an empty result consumes this generation. This prevents a repeated
    // GCS_RESULTSTR message from being committed later.
    ime_result_seen_ = true;
    ime_result_pending_ = true;
    ime_text_.clear();
    ClearImeLayout();
    if (text.empty()) {
        return true;
    }
    if (search_visible_) {
        AppendSearchText(text);
        return true;
    }

    try {
        std::string utf8;
        if (!WideToUtf8(text, &utf8)) {
            SetEditStatus(L"IME commit failed: invalid text");
            CancelImeComposition();
            return false;
        }
        // Align with snapOnInput without cancelling the just-finished IME
        // result state (WM_IME_ENDCOMPOSITION clears ime_result_pending_).
        if (SessionTab* focused = FocusedSessionPane()) {
            if (focused->scroll_target_offset != 0) {
                RequestScrollOffsetForPane(focused, 0, false);
            }
        }
        if (!QueueSessionInput(utf8)) {
            SetEditStatus(SessionInputAllowed()
                              ? L"IME commit failed: input queue full"
                              : L"IME commit failed: session stopped");
            // The result is final, but it could not be scheduled as one unit.
            // Do not leave the overlay active; pending bytes (when retained by
            // the retry path) still get their normal later flush.
            CancelImeComposition();
            return false;
        }
        if (SessionTab* focused = FocusedSessionPane()) {
            TrackSessionHistoryText(focused, text);
        }
    } catch (...) {
        if (SessionTab* focused = FocusedSessionPane()) {
            focused->input_failed = true;
        }
        InvalidateStatusBar();
        CancelImeComposition();
        return false;
    }
    return true;
}

void AppWindow::CancelImeComposition() noexcept {
    if (!ime_active_ && ime_text_.empty() && !ime_result_pending_ &&
        ime_layout_.rows.empty()) {
        return;
    }

    ime_active_ = false;
    ime_cancelled_ = true;
    ime_result_pending_ = false;
    // Suppress any late result for this generation. WM_IME_STARTCOMPOSITION
    // clears this flag for the next composition.
    ime_result_seen_ = true;
    ime_text_.clear();
    ClearImeLayout();
    ++ime_generation_;

    if (ime_ != nullptr) {
        ime_->CancelComposition(hwnd_);
    }
    if (hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool AppWindow::SearchShortcutPressed(WPARAM key) const noexcept {
    // Ctrl+F is the familiar find shortcut; Ctrl+Shift+F stays supported for
    // callers and documentation that already use it.
    return key == 'F' && ControlPressed();
}

bool AppWindow::PasteShortcutPressed(WPARAM key) const noexcept {
    for (std::size_t index = 0; index < std::size(kEditCommands); ++index) {
        const CommandSpec& command = kEditCommands[index];
        if (command.id != CommandId::kEditPaste ||
            command.shortcut.virtual_key == 0) {
            continue;
        }
        const BYTE modifiers = command.shortcut.modifiers;
        return static_cast<WORD>(key) == command.shortcut.virtual_key &&
               (((modifiers & FCONTROL) != 0) == ControlPressed()) &&
               (((modifiers & FSHIFT) != 0) == ShiftPressed()) &&
               (((modifiers & FALT) != 0) == AltPressed());
    }
    return false;
}

bool AppWindow::TranslateAcceleratorMessage(MSG* message) {
    if (message == nullptr || accelerator_ == nullptr || ime_active_ ||
        ime_result_pending_) {
        return false;
    }
    if (HistoryPopupActive() && message->message == WM_KEYDOWN &&
        message->wParam >= VK_F1 && message->wParam <= VK_F24) {
        // RC-06-2: while the suggestion popup is visible F1-F24 hide it and
        // continue through the normal terminal key path instead of triggering
        // an application accelerator (for example Help on F1).
        return false;
    }
    if (search_visible_) {
        // AUD-24: the focused search strip owns the keyboard. Its paste
        // shortcut edits the query; every other key falls through to
        // HandleSearchKeyDown, which consumes it before it can reach the PTY.
        if (message->message == WM_KEYDOWN &&
            PasteShortcutPressed(message->wParam)) {
            PasteSearchFromClipboard();
            return true;
        }
        return false;
    }
    return TranslateAcceleratorW(hwnd_, accelerator_, message) != 0;
}

void AppWindow::PasteSearchFromClipboard() {
    if (!search_visible_ || clipboard_ == nullptr) {
        return;
    }
    std::wstring clipboard_text;
    std::wstring clipboard_error;
    ClipboardReadResult read = ClipboardReadResult::kUnavailable;
    try {
        read = clipboard_->ReadText(hwnd_, &clipboard_text, &clipboard_error,
                                    kPasteMaxBytes);
    } catch (...) {
        read = ClipboardReadResult::kUnavailable;
    }
    if (read != ClipboardReadResult::kOk) {
        SetEditStatus(read == ClipboardReadResult::kTooLarge
                          ? L"paste too large (64 KiB)"
                          : L"paste failed: clipboard unavailable");
        return;
    }
    try {
        // The query is a single line: control characters and line breaks
        // become spaces, matching the WM_CHAR filter that ignores controls.
        std::wstring sanitized;
        sanitized.reserve(clipboard_text.size());
        for (const wchar_t value : clipboard_text) {
            if (value == L'\0') {
                continue;
            }
            if (value < 0x20 || value == 0x7f) {
                sanitized.push_back(L' ');
            } else {
                sanitized.push_back(value);
            }
        }
        AppendSearchText(sanitized);
    } catch (...) {
        SetEditStatus(L"搜索输入失败");
    }
}

void AppWindow::OpenSearch(HWND hwnd) {
    CancelHistoryPopup();
    if (search_visible_) {
        // Ctrl+F again focuses the existing query and selects it, matching the
        // common editor behavior so typing replaces the old term.
        SelectAllSearchText();
        if (hwnd != nullptr) {
            SetFocus(hwnd);
        }
        return;
    }
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || pane->worker == nullptr || pane->stop_pending) {
        SetEditStatus(L"当前没有可搜索的活动会话");
        InvalidateStatusBar();
        return;
    }
    if (pane->alt_screen) {
        SetEditStatus(L"alternate screen 不支持搜索");
        InvalidateStatusBar();
        return;
    }

    // CAND-03: the menu "Find" command already cancels the composition before
    // opening search. The Ctrl+Shift+F path reaches here directly, so cancel
    // here as well; otherwise the old preview survives and a late result would
    // be routed into the new search query.
    CancelImeComposition();

    if (pane->selection_alternate) {
        ClearSelectionForPane(pane);
    }
    search_visible_ = true;
    search_pane_id_ = pane->id;
    search_query_.clear();
    search_caret_ = 0;
    search_selection_anchor_ = 0;
    search_match_case_ = false;
    search_drag_active_ = false;
    search_scroll_x_ = 0;
    search_pending_high_ = 0;
    search_matches_.clear();
    search_spans_.clear();
    search_reveal_request_id_ = 0;
    search_current_index_ = 0;
    search_total_matches_ = 0;
    search_truncated_ = false;
    search_pending_ = false;
    search_request_id_ = 0;
    search_page_offset_ = 0;
    search_page_target_ = 0;
    search_page_request_ = false;
    search_error_.clear();
    if (hwnd != nullptr) {
        UpdateLayout(hwnd);
        SyncSessionGrid(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        SetFocus(hwnd);
    }
}

void AppWindow::CloseSearch(HWND hwnd, bool restore_focus) {
    if (!search_visible_) {
        return;
    }
    if (search_debounce_active_ && hwnd != nullptr) {
        KillTimer(hwnd, kSearchDebounceTimerId);
        search_debounce_active_ = false;
    }
    if (search_drag_active_) {
        CancelSearchMouseDrag(hwnd);
    }
    search_visible_ = false;
    search_pane_id_ = 0;
    search_query_.clear();
    search_caret_ = 0;
    search_selection_anchor_ = 0;
    search_match_case_ = false;
    search_scroll_x_ = 0;
    search_pending_high_ = 0;
    search_matches_.clear();
    search_spans_.clear();
    search_reveal_request_id_ = 0;
    search_current_index_ = 0;
    search_total_matches_ = 0;
    search_truncated_ = false;
    search_pending_ = false;
    search_request_id_ = 0;
    search_page_offset_ = 0;
    search_page_target_ = 0;
    search_page_request_ = false;
    search_error_.clear();
    if (hwnd != nullptr) {
        UpdateLayout(hwnd);
        if (restore_focus) {
            SyncSessionGrid(hwnd);
            SetFocus(hwnd);
            UpdateCursorBlink();
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void AppWindow::AppendSearchText(std::wstring_view text) noexcept {
    if (!search_visible_ || text.empty()) {
        return;
    }
    const std::size_t max_units = terminal::kMaxSearchQueryUnits;
    try {
#ifdef SUTTY_D2D_TEST_HOOKS
        if (fail_next_search_append_for_testing_) {
            fail_next_search_append_for_testing_ = false;
            throw std::bad_alloc();
        }
#endif
        std::wstring insert;
        insert.reserve(text.size() + 1);
        wchar_t pending = search_pending_high_;
        wchar_t carry = 0;
        for (std::size_t index = 0; index < text.size();) {
            const wchar_t value = text[index];
            if (IsHighSurrogate(value)) {
                pending = 0;
                if (index + 1 < text.size()) {
                    if (IsLowSurrogate(text[index + 1])) {
                        insert.push_back(value);
                        insert.push_back(text[index + 1]);
                        index += 2;
                        continue;
                    }
                    ++index;
                    continue;
                }
                carry = value;
                ++index;
                break;
            }
            if (IsLowSurrogate(value)) {
                if (pending != 0) {
                    insert.push_back(pending);
                    insert.push_back(value);
                }
                pending = 0;
                ++index;
                continue;
            }
            pending = 0;
            insert.push_back(value);
            ++index;
        }
        if (insert.empty()) {
            search_pending_high_ = carry;
            InvalidateSearchBar();
            return;
        }

        const std::size_t start = SearchSelectionStart();
        const std::size_t end = SearchSelectionEnd();
        const std::size_t prefix = start;
        const std::size_t suffix = search_query_.size() - end;
        const std::size_t room =
            max_units > prefix + suffix ? max_units - prefix - suffix : 0;
        std::size_t accepted = std::min(insert.size(), room);
        if (accepted > 0 && accepted < insert.size() &&
            IsHighSurrogate(insert[accepted - 1]) &&
            IsLowSurrogate(insert[accepted])) {
            --accepted;
        }
        if (accepted == 0) {
            search_pending_high_ = carry;
            InvalidateSearchBar();
            return;
        }

        std::wstring candidate;
        candidate.reserve(max_units);
        candidate.append(search_query_, 0, prefix);
        candidate.append(insert, 0, accepted);
        if (end < search_query_.size()) {
            candidate.append(search_query_, end, std::wstring::npos);
        }
        search_query_.swap(candidate);
        search_pending_high_ = carry;
        search_caret_ = prefix + accepted;
        search_selection_anchor_ = search_caret_;
    } catch (...) {
        SetEditStatus(L"搜索输入失败");
        InvalidateSearchBar();
        return;
    }
    ScheduleSearchRequest();
    InvalidateSearchBar();
}

std::size_t AppWindow::SearchCaretStepBack(std::size_t index) const noexcept {
    if (index == 0 || search_query_.empty()) {
        return 0;
    }
    index = std::min(index, search_query_.size());
    std::size_t previous = index - 1;
    if (previous > 0 && IsHighSurrogate(search_query_[previous - 1]) &&
        IsLowSurrogate(search_query_[previous])) {
        return previous - 1;
    }
    return previous;
}

std::size_t AppWindow::SearchCaretStepForward(std::size_t index) const noexcept {
    if (index >= search_query_.size()) {
        return search_query_.size();
    }
    const std::size_t next = index + 1;
    if (IsHighSurrogate(search_query_[index]) &&
        next < search_query_.size() && IsLowSurrogate(search_query_[next])) {
        return index + 2;
    }
    return next;
}

std::size_t AppWindow::SearchSelectionStart() const noexcept {
    const std::size_t size = search_query_.size();
    const std::size_t caret = std::min(search_caret_, size);
    const std::size_t anchor = std::min(search_selection_anchor_, size);
    return std::min(caret, anchor);
}

std::size_t AppWindow::SearchSelectionEnd() const noexcept {
    const std::size_t size = search_query_.size();
    const std::size_t caret = std::min(search_caret_, size);
    const std::size_t anchor = std::min(search_selection_anchor_, size);
    return std::max(caret, anchor);
}

void AppWindow::RemoveSearchChar() noexcept {
    if (!search_visible_) {
        return;
    }
    if (search_pending_high_ != 0) {
        search_pending_high_ = 0;
        InvalidateSearchBar();
        return;
    }
    const std::size_t start = SearchSelectionStart();
    const std::size_t end = SearchSelectionEnd();
    if (start == end && search_caret_ == 0) {
        return;
    }
    try {
        if (start < end) {
            search_query_.erase(start, end - start);
            search_caret_ = start;
            search_selection_anchor_ = start;
        } else {
            const std::size_t previous = SearchCaretStepBack(search_caret_);
            search_query_.erase(previous, search_caret_ - previous);
            search_caret_ = previous;
            search_selection_anchor_ = previous;
        }
        search_pending_high_ = 0;
        ScheduleSearchRequest();
        InvalidateSearchBar();
    } catch (...) {
        SetEditStatus(L"搜索输入失败");
        InvalidateSearchBar();
    }
}

void AppWindow::DeleteSearchForward() noexcept {
    if (!search_visible_) {
        return;
    }
    const std::size_t start = SearchSelectionStart();
    const std::size_t end = SearchSelectionEnd();
    if (start == end && search_caret_ >= search_query_.size()) {
        return;
    }
    try {
        if (start < end) {
            search_query_.erase(start, end - start);
            search_caret_ = start;
            search_selection_anchor_ = start;
        } else {
            const std::size_t next = SearchCaretStepForward(search_caret_);
            search_query_.erase(search_caret_, next - search_caret_);
            search_selection_anchor_ = search_caret_;
        }
        search_pending_high_ = 0;
        ScheduleSearchRequest();
        InvalidateSearchBar();
    } catch (...) {
        SetEditStatus(L"搜索输入失败");
        InvalidateSearchBar();
    }
}

void AppWindow::MoveSearchCaret(std::size_t target,
                                bool extend_selection) noexcept {
    if (!search_visible_) {
        return;
    }
    target = std::min(target, search_query_.size());
    if (target > 0 && target < search_query_.size() &&
        IsLowSurrogate(search_query_[target]) &&
        IsHighSurrogate(search_query_[target - 1])) {
        --target;
    }
    search_pending_high_ = 0;
    if (!extend_selection) {
        search_selection_anchor_ = target;
    } else {
        search_selection_anchor_ =
            std::min(search_selection_anchor_, search_query_.size());
    }
    search_caret_ = target;
    InvalidateSearchBar();
}

void AppWindow::SelectAllSearchText() noexcept {
    if (!search_visible_) {
        return;
    }
    search_pending_high_ = 0;
    search_selection_anchor_ = 0;
    search_caret_ = search_query_.size();
    InvalidateSearchBar();
}

void AppWindow::CopySearchSelectionToClipboard(bool cut) {
    if (!search_visible_ || clipboard_ == nullptr) {
        return;
    }
    const std::size_t start = SearchSelectionStart();
    const std::size_t end = SearchSelectionEnd();
    if (start >= end) {
        return;
    }
    try {
        std::wstring selected = search_query_.substr(start, end - start);
        std::wstring error;
        if (!clipboard_->WriteText(hwnd_, selected, &error)) {
            SetEditStatus(L"复制失败");
            InvalidateStatusBar();
            return;
        }
        if (cut) {
            search_query_.erase(start, end - start);
            search_caret_ = start;
            search_selection_anchor_ = start;
            search_pending_high_ = 0;
            ScheduleSearchRequest();
            InvalidateSearchBar();
        }
    } catch (...) {
        SetEditStatus(L"复制失败");
        InvalidateStatusBar();
    }
}

void AppWindow::ToggleSearchMatchCase() {
    if (!search_visible_) {
        return;
    }
    search_match_case_ = !search_match_case_;
    if (search_query_.empty()) {
        InvalidateSearchBar();
        return;
    }
    if (search_debounce_active_ && hwnd_ != nullptr) {
        KillTimer(hwnd_, kSearchDebounceTimerId);
        search_debounce_active_ = false;
    }
    StartSearchRequest();
    InvalidateSearchBar();
}

void AppWindow::ScheduleSearchRequest() noexcept {
    if (!search_visible_) {
        return;
    }
    if (hwnd_ != nullptr &&
        SetTimer(hwnd_, kSearchDebounceTimerId, kSearchDebounceMs, nullptr) != 0) {
        search_debounce_active_ = true;
        return;
    }
    // Timer creation is exceptional; fall back to the previous immediate
    // path rather than leaving the query unsearched.
    StartSearchRequest();
}

void AppWindow::StartSearchRequest() noexcept {
    if (!search_visible_) {
        return;
    }
    search_matches_.clear();
    search_current_index_ = 0;
    search_page_offset_ = 0;
    search_page_target_ = 0;
    search_page_request_ = false;
    search_reveal_request_id_ = 0;
    search_total_matches_ = 0;
    search_truncated_ = false;
    search_error_.clear();
    RefreshSearchSpans();
    if (search_query_.empty()) {
        search_request_id_ = 0;
        search_pending_ = false;
        return;
    }
    SessionTab* pane = SearchTargetPane();
    if (pane == nullptr || pane->worker == nullptr || pane->stop_pending) {
        search_error_ = L"搜索不可用";
        search_pending_ = false;
        return;
    }
    try {
        session::SessionError error;
        std::uint64_t request_id = 0;
        if (!pane->worker->PostSearch(search_query_, 0, search_match_case_,
                                         &request_id, &error)) {
            search_error_ = L"搜索不可用";
            search_pending_ = false;
            return;
        }
        search_request_id_ = request_id;
        search_pending_ = true;
    } catch (...) {
        search_error_ = L"搜索失败";
        search_pending_ = false;
    }
}

bool AppWindow::RequestSearchPage(std::size_t global_target) noexcept {
    SessionTab* pane = SearchTargetPane();
    if (!search_visible_ || search_query_.empty() || pane == nullptr ||
        pane->worker == nullptr || pane->stop_pending) {
        return false;
    }
    if (search_pending_) {
        return true;
    }
    const std::size_t page_size = session::kSearchMaxMatches;
    const std::size_t page_offset =
        (global_target / page_size) * page_size;
    try {
        session::SessionError error;
        std::uint64_t request_id = 0;
        if (!pane->worker->PostSearch(search_query_, page_offset,
                                         search_match_case_, &request_id,
                                         &error) ||
            request_id == 0) {
            search_error_ = L"搜索失败";
            InvalidateSearchBar();
            return false;
        }
        search_request_id_ = request_id;
        search_page_target_ = global_target;
        search_page_request_ = true;
        search_pending_ = true;
        search_error_.clear();
        InvalidateSearchBar();
        return true;
    } catch (...) {
        search_error_ = L"搜索失败";
        InvalidateSearchBar();
        return false;
    }
}

void AppWindow::HandleSearchReady() noexcept {
    SessionTab* pane = SearchTargetPane();
    if (!search_visible_ || pane == nullptr || pane->worker == nullptr) {
        return;
    }
    session::SearchResultPtr result;
    try {
        result = pane->worker->TakeSearchResult();
    } catch (...) {
        return;
    }
    if (!result) {
        // R-06: the worker could not allocate a SearchResult. A failure id is
        // published through the same wake-up so pending cannot stay true.
        std::uint64_t failed_request_id = 0;
        try {
            if (pane->worker->TakeSearchFailure(&failed_request_id) &&
                failed_request_id == search_request_id_) {
                search_pending_ = false;
                search_page_request_ = false;
                search_page_offset_ = 0;
                search_page_target_ = 0;
                search_error_ = L"搜索失败";
                search_matches_.clear();
                search_reveal_request_id_ = 0;
                search_total_matches_ = 0;
                search_truncated_ = false;
                RefreshSearchSpans();
                InvalidateSearchBar();
            }
        } catch (...) {
        }
        return;
    }
    if (result->request_id != search_request_id_) {
        return;
    }
    search_pending_ = false;
    if (!result->error.ok()) {
        search_page_request_ = false;
        search_page_offset_ = 0;
        search_page_target_ = 0;
        search_error_ = L"搜索失败";
        search_matches_.clear();
        search_reveal_request_id_ = 0;
        search_total_matches_ = 0;
        search_truncated_ = false;
        RefreshSearchSpans();
        InvalidateSearchBar();
        return;
    }
    try {
        if (fail_next_search_result_apply_for_testing_) {
            fail_next_search_result_apply_for_testing_ = false;
            throw std::bad_alloc();
        }
        search_matches_ = result->search.matches;
        search_total_matches_ = result->search.total_matches;
        search_truncated_ = result->search.truncated;
        search_page_offset_ = result->match_offset;
        const bool page_request = search_page_request_;
        const std::size_t page_target = search_page_target_;
        search_page_request_ = false;
        search_page_target_ = 0;
        search_current_index_ = 0;
        if (!search_matches_.empty() && page_request) {
            if (page_target >= search_page_offset_ &&
                page_target - search_page_offset_ < search_matches_.size()) {
                search_current_index_ = page_target - search_page_offset_;
            }
        } else if (!search_matches_.empty()) {
            // P3-01 contract: start at the first match at or after the viewport
            // top, wrapping to the oldest match when none remain below the top.
            if (!pane->visible_line_ids.empty()) {
                const std::uint64_t top_line =
                    pane->visible_line_ids.front();
                if (top_line != 0) {
                    std::size_t index = 0;
                    bool found = false;
                    for (; index < search_matches_.size(); ++index) {
                        if (search_matches_[index].line_id >= top_line) {
                            found = true;
                            break;
                        }
                    }
                    search_current_index_ = found ? index : 0;
                }
            }
        }
        search_error_.clear();
        search_reveal_request_id_ = 0;
        RefreshSearchSpans();
        if (!search_matches_.empty() && pane->worker != nullptr) {
            RequestSearchReveal(search_matches_[search_current_index_].line_id);
        }
        InvalidateSearchBar();
    } catch (...) {
        // R-06: a UI-side allocation failure must end the pending state and
        // surface an error instead of terminating through the noexcept
        // handler. The previous highlights are dropped atomically.
        search_pending_ = false;
        search_page_request_ = false;
        search_page_offset_ = 0;
        search_page_target_ = 0;
        search_matches_.clear();
        search_spans_.clear();
        search_reveal_request_id_ = 0;
        search_total_matches_ = 0;
        search_truncated_ = false;
        search_error_ = L"搜索失败";
        InvalidateSearchBar();
    }
}

bool AppWindow::RequestSearchReveal(std::uint64_t line_id) noexcept {
    search_reveal_request_id_ = 0;
    SessionTab* pane = SearchTargetPane();
    if (!search_visible_ || pane == nullptr || pane->worker == nullptr) {
        return false;
    }
    session::SessionError error;
    std::uint64_t request_id = 0;
    try {
        if (!pane->worker->PostRevealLine(line_id, 3, &error,
                                              &request_id) ||
            request_id == 0) {
            search_error_ = L"命中行已不可用，请重新搜索";
            InvalidateSearchBar();
            return false;
        }
    } catch (...) {
        search_error_ = L"跳转请求失败，请重试";
        InvalidateSearchBar();
        return false;
    }
    search_reveal_request_id_ = request_id;
    search_error_.clear();
    return true;
}

void AppWindow::HandleRevealReady() noexcept {
    SessionTab* pane = SearchTargetPane();
    if (!search_visible_ || pane == nullptr || pane->worker == nullptr ||
        search_reveal_request_id_ == 0) {
        return;
    }
    session::RevealResult result;
    try {
        if (!pane->worker->TakeRevealResult(&result)) {
            return;
        }
    } catch (...) {
        return;
    }
    if (result.request_id != search_reveal_request_id_) {
        return;
    }
    if (!result.ok) {
        const bool unavailable =
            result.error.code == session::SessionErrorCode::kInvalidArgument ||
            result.error.terminal_code ==
                terminal::TerminalErrorCode::kInvalidArgument;
        search_error_ = unavailable ? L"命中行已不可用，请重新搜索"
                                    : L"跳转失败，请重试";
    } else {
        search_error_.clear();
    }
    InvalidateSearchBar();
}

void AppWindow::MoveSearchMatch(int direction) {
    if (search_matches_.empty() || search_total_matches_ == 0 ||
        search_pending_) {
        return;
    }
    const std::size_t global_index =
        search_page_offset_ + search_current_index_;
    if (direction > 0) {
        if (global_index + 1 < search_total_matches_) {
            if (search_current_index_ + 1 < search_matches_.size()) {
                ++search_current_index_;
            } else {
                // The next global hit is outside this page; request the page
                // that contains it.
                RequestSearchPage(global_index + 1);
                return;
            }
        } else if (search_page_offset_ != 0) {
            RequestSearchPage(0);
            return;
        } else {
            search_current_index_ = 0;
        }
    } else {
        if (global_index > 0) {
            if (search_current_index_ > 0) {
                --search_current_index_;
            } else {
                RequestSearchPage(global_index - 1);
                return;
            }
        } else {
            // Wrap backwards from the oldest hit to the newest global hit.
            if (search_total_matches_ - 1 != search_page_offset_) {
                RequestSearchPage(search_total_matches_ - 1);
                return;
            }
            search_current_index_ = 0;
        }
    }
    RefreshSearchSpans();
    SessionTab* reveal_target = SearchTargetPane();
    if (reveal_target != nullptr && reveal_target->worker != nullptr) {
        RequestSearchReveal(search_matches_[search_current_index_].line_id);
    }
    InvalidateSearchBar();
}

void AppWindow::RefreshSearchSpans() noexcept {
    SessionTab* pane = SearchTargetPane();
    try {
        std::vector<SearchHighlightSpan> next;
        const render::GridLayout* grid = GridForPane(pane);
        if (grid == nullptr && pane != nullptr && pane == active_tab_) {
            grid = &grid_layout_;
        }
        if (search_visible_ && pane != nullptr && grid != nullptr &&
            grid->valid && !search_matches_.empty()) {
            next = BuildSearchHighlightSpans(
                search_matches_, pane->visible_line_ids,
                search_current_index_, grid->rows, grid->columns);
        }
        if (SameSearchSpans(search_spans_, next)) {
            return;
        }
        const bool extra_pane = pane != nullptr && pane != active_tab_;
        if (extra_pane) {
            if (hwnd_ != nullptr) {
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        } else {
            for (const SearchHighlightSpan& span : search_spans_) {
                grid_damage_.MarkRow(span.row);
            }
            for (const SearchHighlightSpan& span : next) {
                grid_damage_.MarkRow(span.row);
            }
        }
        search_spans_ = std::move(next);
        if (!extra_pane) {
            InvalidateGridRows();
        }
    } catch (...) {
        // Painting must never throw. Drop only the visual overlay; the worker
        // result and current index remain authoritative for the next retry.
        search_spans_.clear();
        grid_damage_.MarkAll();
        InvalidateGridRows();
    }
}

namespace {
int MeasureSearchTextWidth(HDC dc, std::wstring_view text) noexcept {
    if (dc == nullptr || text.empty()) {
        return 0;
    }
    SIZE extent{};
    if (!GetTextExtentPoint32W(dc, text.data(),
                               static_cast<int>(text.size()), &extent)) {
        return 0;
    }
    return extent.cx;
}
}  // namespace

AppWindow::SearchBarGeometry
AppWindow::ComputeSearchBarGeometry() const noexcept {
    SearchBarGeometry geometry;
    if (!layout_.valid || layout_.search_bar.right <= layout_.search_bar.left ||
        layout_.search_bar.bottom <= layout_.search_bar.top) {
        return geometry;
    }
    const RECT bar = layout_.search_bar;
    const int pad = std::max(1, dpi_.ScaleDip(4));
    const int gap = std::max(1, dpi_.ScaleDip(4));
    const int top = bar.top + pad;
    const int bottom = bar.bottom - pad;
    if (bottom - top < dpi_.ScaleDip(16)) {
        return geometry;
    }
    const int button_height = bottom - top;
    const int button_width = std::max(button_height, dpi_.ScaleDip(24));
    int cursor = bar.right - pad;

    geometry.close = {cursor - button_width, top, cursor, bottom};
    cursor = geometry.close.left - gap;
    geometry.next = {cursor - button_width, top, cursor, bottom};
    cursor = geometry.next.left - gap;
    geometry.previous = {cursor - button_width, top, cursor, bottom};
    cursor = geometry.previous.left - gap;
    const int case_width = std::max(button_width, dpi_.ScaleDip(30));
    geometry.match_case = {cursor - case_width, top, cursor, bottom};
    cursor = geometry.match_case.left - gap;

    const int min_input = dpi_.ScaleDip(80);
    int count_width = dpi_.ScaleDip(92);
    const int available_for_count = cursor - gap - (bar.left + pad + min_input);
    if (count_width > available_for_count) {
        count_width = std::max(0, available_for_count);
    }
    geometry.count = {cursor - count_width, top, cursor, bottom};
    cursor -= count_width;
    if (count_width > 0) {
        cursor -= gap;
    }
    geometry.input = {bar.left + pad, top, cursor, bottom};
    geometry.valid =
        geometry.input.right - geometry.input.left >= dpi_.ScaleDip(40) &&
        geometry.close.right > geometry.close.left;
    return geometry;
}

RECT AppWindow::SearchInputInnerRect(
    const SearchBarGeometry& geometry) const noexcept {
    if (!geometry.valid || geometry.input.right <= geometry.input.left ||
        geometry.input.bottom <= geometry.input.top) {
        return RECT{};
    }
    RECT inner = geometry.input;
    const int border = std::max(1, dpi_.ScaleDip(1));
    InflateRect(&inner, -border, -border);
    const int padding_x = std::max(border, dpi_.ScaleDip(6));
    inner.left += padding_x;
    inner.right -= padding_x;
    if (inner.right <= inner.left || inner.bottom <= inner.top) {
        return RECT{};
    }
    return inner;
}

#ifdef SUTTY_D2D_TEST_HOOKS
RECT AppWindow::search_input_rect_for_testing() const noexcept {
    const SearchBarGeometry geometry = ComputeSearchBarGeometry();
    return geometry.valid ? geometry.input : RECT{};
}

RECT AppWindow::search_match_case_rect_for_testing() const noexcept {
    const SearchBarGeometry geometry = ComputeSearchBarGeometry();
    return geometry.valid ? geometry.match_case : RECT{};
}

RECT AppWindow::search_previous_rect_for_testing() const noexcept {
    const SearchBarGeometry geometry = ComputeSearchBarGeometry();
    return geometry.valid ? geometry.previous : RECT{};
}

RECT AppWindow::search_next_rect_for_testing() const noexcept {
    const SearchBarGeometry geometry = ComputeSearchBarGeometry();
    return geometry.valid ? geometry.next : RECT{};
}

RECT AppWindow::search_close_rect_for_testing() const noexcept {
    const SearchBarGeometry geometry = ComputeSearchBarGeometry();
    return geometry.valid ? geometry.close : RECT{};
}
#endif

int AppWindow::SearchTextScrollOffset(HDC dc,
                                      int available_width) const noexcept {
    if (dc == nullptr || search_query_.empty() || available_width <= 0) {
        return 0;
    }
    const int total = MeasureSearchTextWidth(dc, search_query_);
    if (total <= available_width) {
        return 0;
    }
    const int margin = std::max(1, dpi_.ScaleDip(2));
    const int max_scroll = std::max(0, total - available_width + margin);
    const std::size_t caret =
        std::min(search_caret_, search_query_.size());
    const int prefix = MeasureSearchTextWidth(
        dc, std::wstring_view(search_query_).substr(0, caret));
    int offset = std::clamp(search_scroll_x_, 0, max_scroll);
    const int visible_limit = std::max(1, available_width - margin);
    if (prefix - offset > visible_limit) {
        offset = prefix - visible_limit;
    }
    if (prefix - offset < 0) {
        offset = prefix;
    }
    return std::clamp(offset, 0, max_scroll);
}

std::size_t AppWindow::SearchCaretFromX(int x) const noexcept {
    if (!search_visible_ || hwnd_ == nullptr) {
        return search_caret_;
    }
    const SearchBarGeometry geometry = ComputeSearchBarGeometry();
    const RECT inner = SearchInputInnerRect(geometry);
    if (inner.right <= inner.left) {
        return search_caret_;
    }
    if (x <= inner.left) {
        return 0;
    }
    if (x >= inner.right) {
        return search_query_.size();
    }
    const std::size_t size = search_query_.size();
    if (size == 0) {
        return 0;
    }
    HDC dc = GetDC(hwnd_);
    if (dc == nullptr) {
        return search_caret_;
    }
    const HGDIOBJ font = text_font_ != nullptr
                             ? static_cast<HGDIOBJ>(text_font_)
                             : GetStockObject(DEFAULT_GUI_FONT);
    const HGDIOBJ previous_font = SelectObject(dc, font);
    const int available = inner.right - inner.left;
    const int scroll = SearchTextScrollOffset(dc, available);
    const int target = x - inner.left + scroll;
    std::size_t best = 0;
    int best_diff = target >= 0 ? target : -target;
    std::size_t index = 0;
    while (index < size) {
        index = SearchCaretStepForward(index);
        const int width = MeasureSearchTextWidth(
            dc, std::wstring_view(search_query_).substr(0, index));
        const int diff = width >= target ? width - target : target - width;
        if (diff < best_diff) {
            best_diff = diff;
            best = index;
        }
    }
    SelectObject(dc, previous_font);
    ReleaseDC(hwnd_, dc);
    return best;
}

bool AppWindow::HandleSearchMouseDown(HWND hwnd, int x, int y,
                                      bool double_click) {
    if (!search_visible_) {
        return false;
    }
    const SearchBarGeometry geometry = ComputeSearchBarGeometry();
    if (!geometry.valid) {
        return false;
    }
    const POINT point{x, y};
    if (PtInRect(&geometry.input, point) != FALSE) {
        if (double_click) {
            CancelSearchMouseDrag(hwnd);
            SelectAllSearchText();
            return true;
        }
        CancelSearchMouseDrag(hwnd);
        search_caret_ = SearchCaretFromX(x);
        if (ShiftPressed()) {
            search_selection_anchor_ =
                std::min(search_selection_anchor_, search_query_.size());
        } else {
            search_selection_anchor_ = search_caret_;
        }
        search_pending_high_ = 0;
        search_drag_active_ = true;
        if (hwnd != nullptr) {
            SetCapture(hwnd);
        }
        InvalidateSearchBar();
        return true;
    }
    if (PtInRect(&geometry.match_case, point) != FALSE) {
        ToggleSearchMatchCase();
        return true;
    }
    if (PtInRect(&geometry.previous, point) != FALSE) {
        MoveSearchMatch(-1);
        return true;
    }
    if (PtInRect(&geometry.next, point) != FALSE) {
        MoveSearchMatch(1);
        return true;
    }
    if (PtInRect(&geometry.close, point) != FALSE) {
        CloseSearch(hwnd, true);
        return true;
    }
    const RECT bar = layout_.search_bar;
    return PtInRect(&bar, point) != FALSE;
}

bool AppWindow::HandleSearchMouseMove(int x, int y) {
    (void)y;
    if (!search_drag_active_ || !search_visible_) {
        return false;
    }
    search_caret_ = SearchCaretFromX(x);
    search_selection_anchor_ =
        std::min(search_selection_anchor_, search_query_.size());
    search_pending_high_ = 0;
    InvalidateSearchBar();
    return true;
}

void AppWindow::CancelSearchMouseDrag(HWND hwnd) noexcept {
    if (!search_drag_active_) {
        return;
    }
    search_drag_active_ = false;
    if (hwnd != nullptr && GetCapture() == hwnd) {
        ReleaseCapture();
    }
}

bool AppWindow::HandleSearchMouseUp(HWND hwnd) {
    if (!search_drag_active_) {
        return false;
    }
    CancelSearchMouseDrag(hwnd);
    return true;
}

void AppWindow::PaintSearchBar(HDC dc) {
    if (dc == nullptr || !search_visible_) {
        return;
    }
    const SearchBarGeometry geometry = ComputeSearchBarGeometry();
    if (!geometry.valid) {
        return;
    }
    const RECT bar = layout_.search_bar;
    RECT divider = bar;
    divider.top = std::max(bar.top, bar.bottom - 1);
    FillRectColor(dc, divider, kDividerColor);

    const int border = std::max(1, dpi_.ScaleDip(1));
    FillRectColor(dc, geometry.input, kSearchInputBorderColor);
    RECT input_inner = geometry.input;
    InflateRect(&input_inner, -border, -border);
    if (input_inner.right > input_inner.left &&
        input_inner.bottom > input_inner.top) {
        FillRectColor(dc, input_inner, kSearchInputColor);
    }
    RECT content = SearchInputInnerRect(geometry);
    if (content.right > content.left && content.bottom > content.top) {
        const int saved = SaveDC(dc);
        if (saved != 0) {
            IntersectClipRect(dc, content.left, content.top, content.right,
                              content.bottom);
        }
        const int available = content.right - content.left;
        const int scroll = SearchTextScrollOffset(dc, available);
        search_scroll_x_ = scroll;
        const int caret_width = std::max(1, dpi_.ScaleDip(1));
        if (search_query_.empty()) {
            DrawTextLabel(dc, content, L"输入查找内容", kDisabledTextColor, 0,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            RECT caret{content.left, content.top + 2,
                       content.left + caret_width, content.bottom - 2};
            FillRectColor(dc, caret, kSearchTextColor);
        } else {
            const std::size_t start = SearchSelectionStart();
            const std::size_t end = SearchSelectionEnd();
            if (start < end) {
                const int x0 = MeasureSearchTextWidth(
                    dc, std::wstring_view(search_query_).substr(0, start));
                const int x1 = MeasureSearchTextWidth(
                    dc, std::wstring_view(search_query_).substr(0, end));
                RECT selection{content.left + x0 - scroll, content.top,
                               content.left + x1 - scroll, content.bottom};
                FillRectColor(dc, selection, kSelectionFillColor);
            }
            const int total = MeasureSearchTextWidth(dc, search_query_);
            RECT text_rect{content.left - scroll, content.top,
                           content.left - scroll +
                               std::max(total, available) + dpi_.ScaleDip(4),
                           content.bottom};
            DrawTextLabel(dc, text_rect, search_query_.c_str(),
                          kSearchTextColor, 0,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            const std::size_t caret_index =
                std::min(search_caret_, search_query_.size());
            const int caret_x =
                content.left -
                scroll +
                MeasureSearchTextWidth(
                    dc, std::wstring_view(search_query_).substr(0, caret_index));
            RECT caret{caret_x, content.top + 2, caret_x + caret_width,
                       content.bottom - 2};
            FillRectColor(dc, caret, kSearchTextColor);
        }
        if (saved != 0) {
            RestoreDC(dc, saved);
        }
    }

    auto draw_button = [&](const RECT& rect, const wchar_t* label, bool active,
                           bool enabled) {
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
            return;
        }
        if (active) {
            FillRectColor(dc, rect, kSearchButtonActiveColor);
        }
        const COLORREF color =
            !enabled ? kDisabledTextColor
                     : (active ? kTabActiveTextColor : kSearchTextColor);
        DrawTextLabel(dc, rect, label, color, 0,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    };
    const bool has_matches = !search_matches_.empty();
    draw_button(geometry.match_case, L"Aa", search_match_case_, true);
    draw_button(geometry.previous, L"↑", false,
                has_matches && !search_pending_);
    draw_button(geometry.next, L"↓", false,
                has_matches && !search_pending_);
    draw_button(geometry.close, L"×", false, true);

    std::wstring status;
    COLORREF status_color = kMutedTextColor;
    try {
#ifdef SUTTY_D2D_TEST_HOOKS
        if (fail_next_search_text_build_for_testing_) {
            fail_next_search_text_build_for_testing_ = false;
            throw std::bad_alloc();
        }
#endif
        if (!search_query_.empty()) {
            if (search_pending_) {
                status = L"搜索中…";
            } else if (!search_error_.empty()) {
                status = search_error_;
                status_color = kSearchErrorTextColor;
            } else if (!search_matches_.empty()) {
                const std::size_t total =
                    search_total_matches_ > 0 ? search_total_matches_
                                              : search_matches_.size();
                const std::size_t current =
                    std::min(search_page_offset_ + search_current_index_ + 1,
                             total);
                status = std::to_wstring(current) + L"/" +
                         std::to_wstring(total);
                if (search_truncated_) {
                    status += L"+";
                }
                status_color = kSearchTextColor;
            } else {
                status = L"无结果";
            }
        }
    } catch (...) {
        status = L"查找";
    }
    if (!status.empty() && geometry.count.right > geometry.count.left) {
        DrawTextLabel(dc, geometry.count, status.c_str(), status_color, 0,
                      DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS |
                          DT_NOPREFIX);
    }
}

void AppWindow::InvalidateSearchBar() {
    if (hwnd_ == nullptr || !layout_.valid) {
        return;
    }
    if (layout_.search_bar.right > layout_.search_bar.left &&
        layout_.search_bar.bottom > layout_.search_bar.top) {
        InvalidateRect(hwnd_, &layout_.search_bar, FALSE);
    }
}

bool AppWindow::HandleSearchKeyDown(HWND hwnd, WPARAM key) {
    if (!search_visible_) {
        return false;
    }
    const bool shift = ShiftPressed();
    const bool control = ControlPressed();
    if (control) {
        if (key == 'A') {
            SelectAllSearchText();
            return true;
        }
        if (key == 'C') {
            CopySearchSelectionToClipboard(false);
            return true;
        }
        if (key == 'X') {
            CopySearchSelectionToClipboard(true);
            return true;
        }
        if (key == 'V') {
            PasteSearchFromClipboard();
            return true;
        }
    }
    if (key == VK_ESCAPE) {
        CloseSearch(hwnd, true);
        return true;
    }
    if (key == VK_BACK) {
        RemoveSearchChar();
        return true;
    }
    if (key == VK_DELETE) {
        DeleteSearchForward();
        return true;
    }
    if (key == VK_LEFT) {
        MoveSearchCaret(SearchCaretStepBack(search_caret_), shift);
        return true;
    }
    if (key == VK_RIGHT) {
        MoveSearchCaret(SearchCaretStepForward(search_caret_), shift);
        return true;
    }
    if (key == VK_HOME) {
        MoveSearchCaret(0, shift);
        return true;
    }
    if (key == VK_END) {
        MoveSearchCaret(search_query_.size(), shift);
        return true;
    }
    if (key == VK_RETURN || key == VK_F3) {
        MoveSearchMatch(shift ? -1 : 1);
        return true;
    }
    if (key == VK_UP) {
        MoveSearchMatch(-1);
        return true;
    }
    if (key == VK_DOWN) {
        MoveSearchMatch(1);
        return true;
    }
    // The search input owns the keyboard while visible; consume unmatched
    // navigation/function keys so they cannot leak into the remote PTY.
    return key != VK_CONTROL && key != VK_SHIFT && key != VK_MENU;
}

bool AppWindow::HandleSessionKeyDown(WPARAM key) {
    if (!SessionInputAllowed()) {
        return false;
    }
    if (HandleSessionScrollKeyDown(key)) {
        return true;
    }

    terminal::KeyEvent event;
    if (!MapSessionKey(key, &event)) {
        return false;
    }
    event.shift = ShiftPressed();
    event.control = ControlPressed();
    event.alt = AltPressed();
    if (!QueueSessionKey(event)) {
        return false;
    }
    SessionTab* pane = FocusedSessionPane();
    if (pane != nullptr) {
        if (pane->alt_screen && !TmuxShellAssistAllowedForPane(*pane)) {
            // TUI/tmux-shell keys sent behind a closed gate can change the
            // remote line out of band (Tab completion, editing keys,
            // application bindings), so never keep trusting an older tracked
            // line.
            InvalidateTmuxShellAssistForPane(pane);
        } else if (IsCursorEditingKey(key)) {
            if (!event.shift && !event.control && !event.alt) {
                switch (key) {
                case VK_LEFT:
                    pane->command_history.MoveCursorLeft();
                    break;
                case VK_RIGHT:
                    pane->command_history.MoveCursorRight();
                    break;
                case VK_HOME:
                    pane->command_history.MoveCursorHome();
                    break;
                case VK_END:
                    pane->command_history.MoveCursorEnd();
                    break;
                case VK_DELETE:
                    pane->command_history.DeleteForward();
                    break;
                default:
                    break;
                }
                RefreshHistoryStateAfterLineEdit(pane);
            } else {
                // Shift/Ctrl/Alt combinations have shell-specific selection,
                // word or scroll semantics; fail closed instead of guessing.
                pane->command_history.InvalidateCurrentLine();
                if (history_recall_active_) {
                    ResetHistoryRecall();
                }
                CancelHistoryPopup();
            }
        }
    }
    return true;
}

bool AppWindow::HandleFontShortcut(HWND hwnd, WPARAM key) {
    if (key == 0 || !ControlPressed()) {
        return false;
    }
    // AltGr produces Ctrl+Alt; leave that combination to character input so
    // layouts that type '+' or '-' through AltGr are not stolen here.
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) {
        return false;
    }

    for (std::size_t index = 0; index < std::size(kViewCommands); ++index) {
        const CommandSpec& command = kViewCommands[index];
        if (key == command.shortcut.virtual_key ||
            key == command.shortcut.alternate_virtual_key) {
            HandleCommand(hwnd, MAKEWPARAM(static_cast<WORD>(command.id), 0));
            return true;
        }
    }
    return false;
}

void AppWindow::UnregisterFontHotkeys(HWND hwnd) {
    if (hwnd == nullptr) {
        return;
    }
    const int ids[] = {
        kFontHotkeyIncrease,       kFontHotkeyIncreaseShift,
        kFontHotkeyDecrease,       kFontHotkeyDecreaseShift,
        kFontHotkeyIncreaseNumpad, kFontHotkeyDecreaseNumpad,
        kFontHotkeyReset,
    };
    for (int id : ids) {
        UnregisterHotKey(hwnd, id);
    }
}

void AppWindow::RegisterFontHotkeys(HWND hwnd) {
    if (hwnd == nullptr) {
        return;
    }
    // WM_SETFOCUS can arrive repeatedly; clear stale registrations first.
    UnregisterFontHotkeys(hwnd);
    RegisterHotKey(hwnd, kFontHotkeyIncrease, MOD_CONTROL, VK_OEM_PLUS);
    RegisterHotKey(hwnd, kFontHotkeyIncreaseShift, MOD_CONTROL | MOD_SHIFT,
                   VK_OEM_PLUS);
    RegisterHotKey(hwnd, kFontHotkeyDecrease, MOD_CONTROL, VK_OEM_MINUS);
    RegisterHotKey(hwnd, kFontHotkeyDecreaseShift, MOD_CONTROL | MOD_SHIFT,
                   VK_OEM_MINUS);
    RegisterHotKey(hwnd, kFontHotkeyIncreaseNumpad, MOD_CONTROL, VK_ADD);
    RegisterHotKey(hwnd, kFontHotkeyDecreaseNumpad, MOD_CONTROL, VK_SUBTRACT);
    RegisterHotKey(hwnd, kFontHotkeyReset, MOD_CONTROL, '0');
}

bool AppWindow::HandleFontHotkey(HWND hwnd, int hotkey_id) {
    CommandId command = CommandId::kViewIncreaseFont;
    switch (hotkey_id) {
    case kFontHotkeyIncrease:
    case kFontHotkeyIncreaseShift:
    case kFontHotkeyIncreaseNumpad:
        command = CommandId::kViewIncreaseFont;
        break;
    case kFontHotkeyDecrease:
    case kFontHotkeyDecreaseShift:
    case kFontHotkeyDecreaseNumpad:
        command = CommandId::kViewDecreaseFont;
        break;
    case kFontHotkeyReset:
        command = CommandId::kViewResetFont;
        break;
    default:
        return false;
    }
    HandleCommand(hwnd, MAKEWPARAM(static_cast<WORD>(command), 0));
    return true;
}

bool AppWindow::HandleSessionWheel(int delta, bool control_pressed) {
    // P3-05: Ctrl+wheel changes the font size and never scrolls the session.
    if (control_pressed) {
        CancelImeComposition();
        Session().font_wheel_remainder += delta;
        const int notches = Session().font_wheel_remainder / WHEEL_DELTA;
        Session().font_wheel_remainder %= WHEEL_DELTA;
        if (notches != 0) {
            SetFontSizePoints(
                font_points_ +
                static_cast<float>(notches) * render::kFontSizeStepPoints);
        }
        return true;
    }
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !SessionInputAllowedForPane(*pane)) {
        return false;
    }
    if (pane->alt_screen) {
        // RC-06-5: alternate screen never scrolls local scrollback. When
        // DECSET 1007 or the runtime menu switch is enabled (mouse off, no
        // modifier), translate wheel notches into plain Up/Down keys. The tmux
        // shell gate suppresses this so navigation stays inside tmux.
        if (pane->last_frame == nullptr ||
            pane->last_frame->screen.mouse_mode != 0) {
            pane->wheel_remainder = 0;
            return true;
        }
        if (ShiftPressed() || AltPressed()) {
            pane->wheel_remainder = 0;
            return true;
        }
        if (!pane->alternate_scroll && !alternate_scroll_wheel_enabled_) {
            pane->wheel_remainder = 0;
            return true;
        }
        if (pane->tmux_compat_enabled &&
            TmuxShellAssistAllowedForPane(*pane)) {
            pane->wheel_remainder = 0;
            return true;
        }

        pane->wheel_remainder += delta;
        const int notches = pane->wheel_remainder / WHEEL_DELTA;
        pane->wheel_remainder %= WHEEL_DELTA;
        if (notches == 0) {
            return true;
        }
        terminal::KeyEvent key;
        key.key = notches > 0 ? terminal::Key::kUp : terminal::Key::kDown;
        const long long magnitude =
            notches > 0 ? static_cast<long long>(notches)
                        : -static_cast<long long>(notches);
        long long key_count = magnitude * kScrollLinesPerNotch;
        const long long max_keys =
            static_cast<long long>(session::kInputKeyRepeatMax);
        if (key_count > max_keys) {
            key_count = max_keys;
        }
        (void)QueueSessionKeyRepeated(key,
                                      static_cast<std::size_t>(key_count));
        return true;
    }
    if (pane->scroll_max_offset <= 0) {
        pane->wheel_remainder = 0;
        return true;
    }

    pane->wheel_remainder += delta;
    const int notches = pane->wheel_remainder / WHEEL_DELTA;
    pane->wheel_remainder %= WHEEL_DELTA;
    if (notches != 0) {
        ScrollByLinesForPane(pane, notches * kScrollLinesPerNotch);
    }
    return true;
}

bool AppWindow::HandleSessionScrollKeyDown(WPARAM key) {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || pane->scroll_max_offset <= 0 || pane->alt_screen) {
        return false;
    }

    const bool shift = ShiftPressed();
    const bool control = ControlPressed();
    if (shift && !control) {
        const int page_lines = ScrollPageLinesForPane(pane);
        if (key == VK_PRIOR) {
            ScrollByLinesForPane(pane, page_lines);
            return true;
        }
        if (key == VK_NEXT) {
            ScrollByLinesForPane(pane, -page_lines);
            return true;
        }
    }
    if (control && !shift) {
        if (key == VK_HOME) {
            RequestScrollOffsetForPane(pane, pane->scroll_max_offset);
            return true;
        }
        if (key == VK_END) {
            RequestScrollOffsetForPane(pane, 0);
            return true;
        }
    }
    return false;
}

int AppWindow::ScrollPageLines() const noexcept {
    return ScrollPageLinesForPane(FocusedSessionPane());
}

int AppWindow::ScrollPageLinesForPane(const SessionTab* pane) const noexcept {
    if (pane == nullptr) {
        return 1;
    }
    const render::GridLayout* grid = GridForPane(pane);
    if (grid == nullptr || !grid->valid) {
        return 1;
    }
    const int rows = static_cast<int>(grid->rows);
    return rows > 1 ? rows - 1 : 1;
}

app::ScrollbarGeometry AppWindow::CurrentScrollbarGeometry() const noexcept {
    const SessionTab* pane = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(pane);
    if (pane == nullptr || grid == nullptr) {
        return app::ScrollbarGeometry{};
    }
    return ScrollbarGeometryForPane(*pane, *grid);
}

bool AppWindow::RemoteMouseReportingAllowed() const noexcept {
    const SessionTab* pane = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(pane);
    if (pane == nullptr || grid == nullptr || !grid->valid ||
        grid->rows == 0 || grid->columns == 0) {
        return false;
    }
    if (pane->worker == nullptr || !SessionInputAllowedForPane(*pane) ||
        !pane->has_screen_snapshot || !pane->last_frame ||
        pane->selection_drag_active || pane->scrollbar_drag_active ||
        tmux_ctrl_click_active_) {
        return false;
    }
    // Scrolled-back primary content is history, not the live screen; reporting
    // a cell there would be meaningless to the remote application. A pending
    // target also hides the real bottom until the worker settles it.
    if (pane->scroll_target_offset != 0 || pane->scroll_target_pending) {
        return false;
    }
    return pane->last_frame->screen.mouse_mode != 0;
}

bool AppWindow::GridCellForMouse(int x, int y, bool clamp_to_grid,
                                 unsigned* row,
                                 unsigned* column) const noexcept {
    const SessionTab* pane = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(pane);
    if (row == nullptr || column == nullptr || pane == nullptr ||
        grid == nullptr || !grid->valid || !pane->has_screen_snapshot ||
        grid->rows == 0 || grid->columns == 0) {
        return false;
    }

    const int cell_width = static_cast<int>(grid->cell_width);
    const int cell_height = static_cast<int>(grid->cell_height);
    if (cell_width <= 0 || cell_height <= 0) {
        return false;
    }

    const int grid_left = static_cast<int>(grid->origin_x);
    const int grid_top = static_cast<int>(grid->origin_y);
    const long long grid_width =
        static_cast<long long>(grid->columns) * cell_width;
    const long long grid_height =
        static_cast<long long>(grid->rows) * cell_height;
    long long relative_x = static_cast<long long>(x) - grid_left;
    long long relative_y = static_cast<long long>(y) - grid_top;
    if (!clamp_to_grid) {
        if (relative_x < 0 || relative_x >= grid_width ||
            relative_y < 0 || relative_y >= grid_height) {
            return false;
        }
    } else {
        relative_x = std::clamp(relative_x, 0LL, grid_width - 1);
        relative_y = std::clamp(relative_y, 0LL, grid_height - 1);
    }

    const unsigned cell_row = static_cast<unsigned>(
        relative_y / static_cast<long long>(cell_height));
    const unsigned cell_column = static_cast<unsigned>(
        relative_x / static_cast<long long>(cell_width));
    if (cell_row >= grid->rows || cell_column >= grid->columns) {
        return false;
    }
    *row = cell_row;
    *column = cell_column;
    return true;
}

bool AppWindow::HandleRemoteMouseButton(bool pressed, WPARAM message, int x,
                                        int y) {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr) {
        return false;
    }
    if (!RemoteMouseReportingAllowed()) {
        if (!pressed) {
            ReleaseRemoteMouse();
        }
        return false;
    }

    terminal::MouseButton button = terminal::MouseButton::kNone;
    switch (message) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
        button = terminal::MouseButton::kLeft;
        break;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
        button = terminal::MouseButton::kMiddle;
        break;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
        button = terminal::MouseButton::kRight;
        break;
    default:
        return false;
    }

    if (pressed) {
        if (ShiftPressed() ||
            (AltPressed() && button == terminal::MouseButton::kLeft) ||
            pane->selection_drag_active || pane->scrollbar_drag_active) {
            return false;
        }
        unsigned row = 0;
        unsigned column = 0;
        if (!GridCellForMouse(x, y, false, &row, &column)) {
            return false;
        }
        // A remote click is a new terminal intent; a stale local selection
        // must not remain painted over the application's own cursor/mouse UI.
        ClearSelectionForPane(pane);
        terminal::MouseEvent event;
        event.action = terminal::MouseAction::kButtonDown;
        event.button = button;
        event.row = row;
        event.column = column;
        event.shift = ShiftPressed();
        event.control = ControlPressed();
        event.alt = AltPressed();
        if (!QueueSessionMouse(event)) {
            return true;
        }
        pane->remote_mouse_button = button;
        pane->remote_mouse_button_down = true;
        pane->remote_mouse_capture = true;
        pane->remote_mouse_x = x;
        pane->remote_mouse_y = y;
        if (hwnd_ != nullptr) {
            SetCapture(hwnd_);
        }
        return true;
    }

    if (!pane->remote_mouse_button_down || button != pane->remote_mouse_button) {
        return false;
    }

    unsigned row = 0;
    unsigned column = 0;
    if (!GridCellForMouse(x, y, true, &row, &column)) {
        // AUD-21: no cell can be derived; clear the pressed state without
        // re-entering ReleaseRemoteMouse with a still-pressed flag.
        pane->remote_mouse_button_down = false;
        ReleaseRemoteMouse();
        return true;
    }
    terminal::MouseEvent event;
    event.action = terminal::MouseAction::kButtonUp;
    event.button = button;
    event.row = row;
    event.column = column;
    event.shift = ShiftPressed();
    event.control = ControlPressed();
    event.alt = AltPressed();
    (void)QueueSessionMouse(event);
    // AUD-21: the button-up is already queued, so the shared reset must not
    // synthesize a second one.
    pane->remote_mouse_button_down = false;
    ReleaseRemoteMouse();
    return true;
}

bool AppWindow::HandleRemoteMouseMove(int x, int y) {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !RemoteMouseReportingAllowed() ||
        pane->selection_drag_active || pane->scrollbar_drag_active) {
        return false;
    }
    if ((ShiftPressed() || AltPressed()) && !pane->remote_mouse_button_down) {
        return false;
    }

    const std::uint8_t mode = pane->last_frame->screen.mouse_mode;
    if (!pane->remote_mouse_button_down && mode != 3) {
        return false;
    }

    unsigned row = 0;
    unsigned column = 0;
    if (!GridCellForMouse(x, y, pane->remote_mouse_capture, &row, &column)) {
        return false;
    }

    terminal::MouseEvent event;
    event.action = terminal::MouseAction::kMove;
    event.row = row;
    event.column = column;
    event.shift = ShiftPressed();
    event.control = ControlPressed();
    event.alt = AltPressed();
    if (!QueueSessionMouse(event)) {
        return true;
    }
    pane->remote_mouse_x = x;
    pane->remote_mouse_y = y;
    return true;
}

bool AppWindow::HandleRemoteMouseWheel(WPARAM wparam, LPARAM lparam) {
    SessionTab* pane = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(pane);
    if (pane == nullptr || grid == nullptr || !RemoteMouseReportingAllowed()) {
        return false;
    }
    if ((GET_KEYSTATE_WPARAM(wparam) & (MK_CONTROL | MK_SHIFT)) != 0) {
        return false;
    }
    if (hwnd_ == nullptr) {
        return false;
    }

    POINT point{};
    point.x = GET_X_LPARAM(lparam);
    point.y = GET_Y_LPARAM(lparam);
    if (ScreenToClient(hwnd_, &point) == FALSE) {
        return false;
    }

    // The scrollbar remains a local control even while mouse reporting is on.
    const app::ScrollbarGeometry geometry =
        ScrollbarGeometryForPane(*pane, *grid);
    if (geometry.visible &&
        app::HitTestScrollbar(geometry, point.x, point.y) !=
            app::ScrollbarHit::kNone) {
        return false;
    }

    unsigned row = 0;
    unsigned column = 0;
    if (!GridCellForMouse(point.x, point.y, false, &row, &column)) {
        return false;
    }

    const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
    if (delta == 0) {
        return true;
    }
    pane->remote_wheel_remainder += delta;
    const int notches = pane->remote_wheel_remainder / WHEEL_DELTA;
    pane->remote_wheel_remainder %= WHEEL_DELTA;
    if (notches == 0) {
        return true;
    }

    terminal::MouseEvent event;
    event.action = terminal::MouseAction::kButtonDown;
    event.button = notches > 0 ? terminal::MouseButton::kWheelUp
                               : terminal::MouseButton::kWheelDown;
    event.row = row;
    event.column = column;
    event.control = ControlPressed();
    event.alt = AltPressed();
    for (int index = 0; index < std::abs(notches); ++index) {
        if (!QueueSessionMouse(event)) {
            break;
        }
    }
    return true;
}

void AppWindow::ReleaseRemoteMouse() noexcept {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr) {
        return;
    }
    const bool captured = pane->remote_mouse_capture;
    if (pane->remote_mouse_button_down && RemoteMouseReportingAllowed()) {
        const WPARAM up_message =
            RemoteMouseButtonUpMessage(pane->remote_mouse_button);
        if (up_message != 0) {
            bool sent = false;
            try {
                sent = HandleRemoteMouseButton(
                    false, up_message, pane->remote_mouse_x,
                    pane->remote_mouse_y);
            } catch (...) {
                sent = false;
            }
            if (sent) {
                return;
            }
        }
    }
    ResetRemoteMouseState();
    if (captured && hwnd_ != nullptr && GetCapture() == hwnd_) {
        ReleaseCapture();
    }
}

void AppWindow::ResetRemoteMouseState() noexcept {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr) {
        return;
    }
    pane->remote_mouse_button_down = false;
    pane->remote_mouse_capture = false;
    pane->remote_mouse_button = terminal::MouseButton::kNone;
    pane->remote_wheel_remainder = 0;
    pane->remote_mouse_x = 0;
    pane->remote_mouse_y = 0;
}

SessionTab* AppWindow::DraggingScrollbarPane() noexcept {
    return const_cast<SessionTab*>(
        static_cast<const AppWindow*>(this)->DraggingScrollbarPane());
}

const SessionTab* AppWindow::DraggingScrollbarPane() const noexcept {
    PaneRenderView views[kMaxPanesPerTab]{};
    const unsigned count = CollectActivePaneViews(views, kMaxPanesPerTab);
    for (unsigned i = 0; i < count; ++i) {
        if (views[i].pane != nullptr && views[i].pane->scrollbar_drag_active) {
            return views[i].pane;
        }
    }
    return nullptr;
}

bool AppWindow::HandleScrollbarMouseDown(WPARAM button_down_message, int x,
                                         int y) {
    SessionTab* pane = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(pane);
    if (pane == nullptr || grid == nullptr) {
        return false;
    }
    const app::ScrollbarGeometry geometry =
        ScrollbarGeometryForPane(*pane, *grid);
    switch (app::HitTestScrollbar(geometry, x, y)) {
    case app::ScrollbarHit::kThumb:
        pane->scrollbar_drag_active = true;
        pane->scrollbar_drag_button_up =
            ButtonUpMessageForDown(static_cast<UINT>(button_down_message));
        pane->scrollbar_drag_grab_px = y - geometry.thumb.top;
        SetCapture(hwnd_);
        return true;
    case app::ScrollbarHit::kTrackAbove:
        ScrollByLinesForPane(pane, ScrollPageLinesForPane(pane));
        return true;
    case app::ScrollbarHit::kTrackBelow:
        ScrollByLinesForPane(pane, -ScrollPageLinesForPane(pane));
        return true;
    case app::ScrollbarHit::kNone:
        return false;
    }
    return false;
}

bool AppWindow::HandleScrollbarMouseMove(int x, int y) {
    (void)x;
    SessionTab* pane = DraggingScrollbarPane();
    if (pane == nullptr) {
        return false;
    }
    const render::GridLayout* grid = GridForPane(pane);
    if (grid == nullptr) {
        CancelScrollbarDrag();
        return false;
    }

    const app::ScrollbarGeometry geometry =
        ScrollbarGeometryForPane(*pane, *grid);
    if (!geometry.visible) {
        CancelScrollbarDrag();
        return false;
    }

    const int thumb_top = y - pane->scrollbar_drag_grab_px;
    RequestScrollOffsetForPane(
        pane, app::ScrollbarOffsetFromThumbTop(geometry, thumb_top));
    return true;
}

void AppWindow::EndScrollbarDrag() noexcept {
    if (DraggingScrollbarPane() == nullptr) {
        return;
    }
    ResetScrollbarDrag();
    if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }
}

void AppWindow::ResetScrollbarDrag() noexcept {
    PaneRenderView views[kMaxPanesPerTab]{};
    const unsigned count = CollectActivePaneViews(views, kMaxPanesPerTab);
    for (unsigned i = 0; i < count; ++i) {
        SessionTab* pane = views[i].pane;
        if (pane == nullptr) {
            continue;
        }
        pane->scrollbar_drag_active = false;
        pane->scrollbar_drag_grab_px = 0;
        pane->scrollbar_drag_button_up = 0;
    }
}

void AppWindow::CancelScrollbarDrag() noexcept {
    const bool was_dragging = DraggingScrollbarPane() != nullptr;
    ResetScrollbarDrag();
    if (was_dragging && GetCapture() == hwnd_) {
        ReleaseCapture();
    }
}

void AppWindow::CancelScrollbarDragForPane(SessionTab* pane) noexcept {
    if (pane == nullptr || !pane->scrollbar_drag_active) {
        return;
    }
    pane->scrollbar_drag_active = false;
    pane->scrollbar_drag_grab_px = 0;
    pane->scrollbar_drag_button_up = 0;
    if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }
}

bool AppWindow::SelectionAllowed() const noexcept {
    const SessionTab* pane = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(pane);
    if (pane == nullptr || grid == nullptr || !grid->valid ||
        grid->rows == 0 || grid->columns == 0) {
        return false;
    }
    if (pane->worker == nullptr ||
        (!pane->read_only && !pane->input_enabled) ||
        pane->stop_pending || !pane->has_screen_snapshot) {
        return false;
    }
    if (pane->alt_screen) {
        // RC-06-4: tmux-compatible alternate screens allow local selection on
        // the current visible snapshot without depending on probe success.
        if (!TmuxAltScreenForPane(*pane) || search_visible_ ||
            HistoryPopupActive()) {
            return false;
        }
    }
    return pane->visible_line_ids.size() == grid->rows;
}

bool AppWindow::HitTestGridCellRaw(int x, int y, bool clamp_to_grid,
                                   terminal::TextPoint* point) const noexcept {
    const SessionTab* pane = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(pane);
    if (point == nullptr || pane == nullptr || grid == nullptr ||
        !grid->valid || grid->rows == 0 || grid->columns == 0 ||
        pane->visible_line_ids.size() < grid->rows) {
        return false;
    }

    const int cell_width = static_cast<int>(grid->cell_width);
    const int cell_height = static_cast<int>(grid->cell_height);
    if (cell_width <= 0 || cell_height <= 0) {
        return false;
    }

    const int grid_left = static_cast<int>(grid->origin_x);
    const int grid_top = static_cast<int>(grid->origin_y);
    const long long grid_width =
        static_cast<long long>(grid->columns) * cell_width;
    const long long grid_height =
        static_cast<long long>(grid->rows) * cell_height;
    long long relative_x = static_cast<long long>(x) - grid_left;
    long long relative_y = static_cast<long long>(y) - grid_top;
    if (!clamp_to_grid) {
        if (relative_x < 0 || relative_x >= grid_width ||
            relative_y < 0 || relative_y >= grid_height) {
            return false;
        }
    } else {
        relative_x = std::clamp(relative_x, 0LL, grid_width - 1);
        relative_y = std::clamp(relative_y, 0LL, grid_height - 1);
    }

    const unsigned row =
        static_cast<unsigned>(relative_y / static_cast<long long>(cell_height));
    unsigned column =
        static_cast<unsigned>(relative_x / static_cast<long long>(cell_width));
    if (row >= grid->rows || row >= pane->visible_line_ids.size() ||
        row >= pane->text_snapshot.rows.size() ||
        column >= pane->text_snapshot.rows[row].cells.size()) {
        return false;
    }

    // A wide glyph is selected as one cluster: clicking its tail snaps to the
    // lead cell so the range never starts or ends on half a glyph.
    if (pane->text_snapshot.rows[row].cells[column].width_cells == 0) {
        if (column == 0) {
            return false;
        }
        --column;
    }

    const std::uint64_t line_id = pane->visible_line_ids[row];
    if (line_id == 0) {
        return false;
    }
    point->line_id = line_id;
    point->column = column;
    return true;
}

bool AppWindow::HitTestGridCell(int x, int y, bool clamp_to_grid,
                                terminal::TextPoint* point) const noexcept {
    if (!SelectionAllowed()) {
        return false;
    }
    return HitTestGridCellRaw(x, y, clamp_to_grid, point);
}

bool AppWindow::VisibleRowForLine(std::uint64_t line_id,
                                  unsigned* row) const noexcept
{
    if (row == nullptr || line_id == 0) {
        return false;
    }
    const SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr) {
        return false;
    }
    for (std::size_t index = 0; index < pane->visible_line_ids.size();
         ++index) {
        if (pane->visible_line_ids[index] == line_id) {
            *row = static_cast<unsigned>(index);
            return true;
        }
    }
    return false;
}

bool AppWindow::SelectWordAt(terminal::TextPoint point) {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !SelectionAllowed() ||
        pane->last_frame == nullptr) {
        return false;
    }

    unsigned row = 0;
    if (!VisibleRowForLine(point.line_id, &row)) {
        return false;
    }

    const terminal::ScreenSnapshot& screen = pane->last_frame->screen;
    if (row >= screen.lines.size()) {
        return false;
    }

    app::WordRange range{};
    if (!app::FindWordRange(screen, row, point.column, app::IsWordCell, &range)) {
        return false;
    }

    pane->selection.Begin({point.line_id, range.first_column});
    pane->selection.ExtendTo({point.line_id, range.last_column});
    pane->selection_alternate = TmuxAltScreenForPane(*pane);
    ReleaseSelectionCaptureForClickSelection();
    RefreshSelectionSpans();
    return true;
}

bool AppWindow::SelectLineAt(terminal::TextPoint point) {
    SessionTab* pane = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(pane);
    if (pane == nullptr || grid == nullptr || !SelectionAllowed() ||
        grid->columns == 0) {
        return false;
    }

    unsigned row = 0;
    if (!VisibleRowForLine(point.line_id, &row)) {
        return false;
    }
    (void)row;

    pane->selection.Begin({point.line_id, 0});
    pane->selection.ExtendTo(
        {point.line_id, grid->columns - 1});
    pane->selection_alternate = TmuxAltScreenForPane(*pane);
    ReleaseSelectionCaptureForClickSelection();
    RefreshSelectionSpans();
    return true;
}

void AppWindow::ReleaseSelectionCaptureForClickSelection() noexcept {
    SessionTab* pane = FocusedSessionPane();
    if (pane != nullptr) {
        pane->selection_drag_active = false;
        pane->selection_drag_button_up = 0;
    }
    StopSelectionAutoScroll();
    if (hwnd_ != nullptr && GetCapture() == hwnd_) {
        preserve_click_sequence_on_capture_change_ = true;
        if (ReleaseCapture() == FALSE) {
            preserve_click_sequence_on_capture_change_ = false;
        }
    }
}

bool AppWindow::HandleSelectionMouseDown(int x, int y) {
    SessionTab* pane = FocusedSessionPane();
    terminal::TextPoint point;
    if (pane == nullptr) {
        return false;
    }
    if (!HitTestGridCell(x, y, false, &point)) {
        // RC-05-4: tmux shell in the alternate screen keeps selection/copy
        // unavailable, but a plain left click still arms the text-editor
        // cursor-positioning gesture when the tmux gate allows it and the
        // remote mouse stream is off (mouse_mode == 0).
        const bool tmux_cursor_click =
            pane->alt_screen && !AltPressed() && !ShiftPressed() &&
            pane->last_frame != nullptr &&
            pane->last_frame->screen.mouse_mode == 0 &&
            TmuxShellAssistAllowedForPane(*pane) &&
            SessionInputAllowedForPane(*pane) && !pane->read_only &&
            !pane->stop_pending && !pane->closing &&
            pane->scroll_target_offset == 0 &&
            !pane->scroll_target_pending &&
            !pane->scroll_request_in_flight && !HistoryPopupActive() &&
            !search_visible_ && HitTestGridCellRaw(x, y, false, &point);
        if (!tmux_cursor_click) {
            return false;
        }
        pane->selection_drag_button_up = WM_LBUTTONUP;
        pane->selection_drag_active = true;
        if (hwnd_ != nullptr) {
            SetCapture(hwnd_);
        }
        return true;
    }

    pane->selection_drag_button_up = WM_LBUTTONUP;
    // RC-06-4: Ctrl+left is a positioning-only gesture in tmux alternate
    // screens and never starts local text selection.
    if (ControlPressed() && TmuxAltScreenForPane(*pane)) {
        return false;
    }
    // RC-06-4: rectangular block selection is not added to tmux alternate
    // screens; the gesture stays inert there.
    if (AltPressed()) {
        if (TmuxAltScreenForPane(*pane)) {
            return false;
        }
        pane->selection_alternate = false;
        pane->selection.Begin(point, true);
        pane->selection_drag_active = true;
        RefreshSelectionSpans();
        if (hwnd_ != nullptr) {
            SetCapture(hwnd_);
        }
        return true;
    }
    if (ShiftPressed() && pane->selection.HasAnchor()) {
        pane->selection.ExtendTo(point);
        pane->selection_drag_active = true;
        RefreshSelectionSpans();
        if (hwnd_ != nullptr) {
            SetCapture(hwnd_);
        }
        return true;
    }

    pane->selection_alternate = TmuxAltScreenForPane(*pane);
    pane->selection.Begin(point);
    pane->selection_drag_active = true;
    RefreshSelectionSpans();
    if (hwnd_ != nullptr) {
        SetCapture(hwnd_);
    }
    return true;
}

void AppWindow::ResetCommandClick() noexcept {
    command_click_pending_ = false;
    command_click_pane_id_ = 0;
    command_click_x_ = 0;
    command_click_y_ = 0;
    command_click_bypass_mouse_mode_ = false;
}

void AppWindow::CancelCommandClickIfDragged(int x, int y) noexcept {
    if (!command_click_pending_) {
        return;
    }
    const int drag_x = std::max(1, GetSystemMetrics(SM_CXDRAG));
    const int drag_y = std::max(1, GetSystemMetrics(SM_CYDRAG));
    const int dx = x >= command_click_x_ ? x - command_click_x_
                                             : command_click_x_ - x;
    const int dy = y >= command_click_y_ ? y - command_click_y_
                                             : command_click_y_ - y;
    if (dx > drag_x || dy > drag_y) {
        ResetCommandClick();
    }
}

bool AppWindow::TryCompleteCommandClick(SessionTab* pane, int x, int y) {
    if (pane == nullptr || !command_click_pending_) {
        return false;
    }
    const bool same_pane = pane->id == command_click_pane_id_;
    const int down_x = command_click_x_;
    const int down_y = command_click_y_;
    const bool bypass_mouse_mode = command_click_bypass_mouse_mode_;
    ResetCommandClick();
    if (!same_pane) {
        return false;
    }
    const int drag_x = std::max(1, GetSystemMetrics(SM_CXDRAG));
    const int drag_y = std::max(1, GetSystemMetrics(SM_CYDRAG));
    const int dx = x >= down_x ? x - down_x : down_x - x;
    const int dy = y >= down_y ? y - down_y : down_y - y;
    if (dx > drag_x || dy > drag_y) {
        return false;
    }
    if (!TryMoveCommandLineCursorAt(down_x, down_y, bypass_mouse_mode)) {
        return false;
    }
    // Drop the transient press selection without losing the click chain, so
    // double/triple click still reaches word/line selection like an editor.
    if (pane->selection_drag_active) {
        pane->selection_drag_active = false;
        pane->selection_drag_button_up = 0;
    }
    StopSelectionAutoScroll();
    if (hwnd_ != nullptr && GetCapture() == hwnd_) {
        preserve_click_sequence_on_capture_change_ = true;
        if (ReleaseCapture() == FALSE) {
            preserve_click_sequence_on_capture_change_ = false;
        }
    }
    ClearSelectionForPane(pane);
    return true;
}

bool AppWindow::TryMoveCommandLineCursorAt(int x, int y,
                                           bool bypass_mouse_mode) {
    SessionTab* pane = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(pane);
    if (pane == nullptr || grid == nullptr || !grid->valid ||
        grid->rows == 0 || grid->columns == 0 || pane->worker == nullptr ||
        pane->read_only || !TmuxShellAssistAllowedForPane(*pane) ||
        pane->stop_pending || pane->closing || !pane->has_screen_snapshot ||
        !pane->last_frame || !SessionInputAllowedForPane(*pane) ||
        HistoryPopupActive() || search_visible_ ||
        pane->scroll_target_offset != 0 || pane->scroll_target_pending ||
        pane->scroll_request_in_flight) {
        return false;
    }

    const terminal::ScreenSnapshot& screen = pane->last_frame->screen;
    if ((screen.mouse_mode != 0 && !bypass_mouse_mode) ||
        screen.scroll_offset != 0 ||
        !screen.cursor.visible || screen.rows != grid->rows ||
        screen.cols != grid->columns || screen.lines.size() != screen.rows ||
        pane->visible_line_ids.size() != grid->rows ||
        screen.cursor.row >= screen.rows ||
        screen.cursor.column >= screen.cols) {
        return false;
    }

    terminal::TextPoint click_point;
    if (!HitTestGridCellRaw(x, y, false, &click_point)) {
        return false;
    }
    unsigned target_row = 0;
    if (!VisibleRowForLine(click_point.line_id, &target_row) ||
        target_row >= screen.rows) {
        return false;
    }
    const unsigned target_col = click_point.column;
    const unsigned cursor_row = screen.cursor.row;
    const unsigned cursor_col = screen.cursor.column;

    // Hard newlines (including PS2 continuation lines from a real multiline
    // edit buffer) are not continuation rows in libvterm, so the cursor's
    // soft-wrap chain stops there and clicks outside it are rejected.
    unsigned chain_head = cursor_row;
    while (chain_head > 0 && screen.lines[chain_head].continuation) {
        --chain_head;
    }
    unsigned chain_tail = chain_head;
    while (chain_tail + 1 < screen.rows &&
           screen.lines[chain_tail + 1].continuation) {
        ++chain_tail;
    }
    if (target_row < chain_head || target_row > chain_tail) {
        return false;
    }
    for (unsigned row = chain_head; row <= chain_tail; ++row) {
        if (screen.lines[row].cells.size() < screen.cols) {
            return false;
        }
    }

    const bool move_left =
        target_row < cursor_row ||
        (target_row == cursor_row && target_col < cursor_col);
    const bool move_right =
        target_row > cursor_row ||
        (target_row == cursor_row && target_col > cursor_col);
    if (!move_left && !move_right) {
        return true;
    }

    std::size_t key_count = 0;
    bool too_many = false;
    auto add_row = [&](unsigned row, unsigned begin, unsigned end) {
        begin = std::min(begin, screen.cols);
        end = std::min(end, screen.cols);
        for (unsigned column = begin; column < end; ++column) {
            if (screen.lines[row].cells[column].width_cells != 0 &&
                ++key_count > session::kInputKeyRepeatMax) {
                too_many = true;
                return;
            }
        }
    };

    if (move_left) {
        if (target_row == cursor_row) {
            add_row(cursor_row, target_col, cursor_col);
        } else {
            add_row(target_row, target_col, screen.cols);
            for (unsigned row = target_row + 1;
                 row < cursor_row && !too_many; ++row) {
                add_row(row, 0, screen.cols);
            }
            if (!too_many) {
                add_row(cursor_row, 0, cursor_col);
            }
        }
    } else {
        if (target_row == cursor_row) {
            add_row(cursor_row, cursor_col, target_col);
        } else {
            add_row(cursor_row, cursor_col, screen.cols);
            for (unsigned row = cursor_row + 1;
                 row < target_row && !too_many; ++row) {
                add_row(row, 0, screen.cols);
            }
            if (!too_many) {
                add_row(target_row, 0, target_col);
            }
        }
    }
    if (too_many) {
        return false;
    }
    if (key_count == 0) {
        return true;
    }

    // Alternate-screen apps (including tmux compatibility mode) have no primary
    // shell command-line model; leave the line unknown there and let the click
    // keys pass through as before.
    const bool line_known =
        !pane->alt_screen && !pane->command_history.line_unknown();
    const std::size_t line_cursor =
        pane->command_history.cursor_codepoint_index();
    const std::size_t line_total =
        pane->command_history.EraseCountForCurrentLine();
    if (line_known) {
        const std::size_t remaining_right =
            line_cursor <= line_total ? line_total - line_cursor : 0;
        if (line_cursor > line_total ||
            (move_left && key_count > line_cursor) ||
            (!move_left && key_count > remaining_right)) {
            // The tracked command line is shorter than the screen click
            // implies; never inject partial arrow-key moves against a line
            // model we can no longer trust.
            pane->command_history.InvalidateCurrentLine();
            CancelHistoryPopup();
            if (HistoryRecallActiveForPane(pane)) {
                ResetHistoryRecall();
            }
            return false;
        }
    }

    terminal::KeyEvent key;
    key.key = move_left ? terminal::Key::kLeft : terminal::Key::kRight;
    if (!QueueSessionKeyRepeated(key, key_count)) {
        return false;
    }
    if (line_known) {
        for (std::size_t step = 0; step < key_count; ++step) {
            if (move_left) {
                pane->command_history.MoveCursorLeft();
            } else {
                pane->command_history.MoveCursorRight();
            }
        }
        // RC-06-1: a successful click moves the tracked caret instead of
        // discarding the line, so history/path candidates stay available.
        RefreshHistoryStateAfterLineEdit(pane);
    } else {
        pane->command_history.InvalidateCurrentLine();
        CancelHistoryPopup();
        if (HistoryRecallActiveForPane(pane)) {
            ResetHistoryRecall();
        }
    }
    return true;
}

bool AppWindow::HandleSelectionMouseMove(int x, int y) {
    SessionTab* pane = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(pane);
    if (pane == nullptr || grid == nullptr || !pane->selection_drag_active) {
        return false;
    }

    terminal::TextPoint point;
    if (!HitTestGridCell(x, y, true, &point)) {
        StopSelectionAutoScroll();
        return false;
    }
    const long long grid_top = static_cast<long long>(grid->origin_y);
    const long long grid_bottom =
        grid_top + static_cast<long long>(grid->rows) *
                       static_cast<long long>(grid->cell_height);
    int dy = 0;
    if (static_cast<long long>(y) < grid_top) {
        dy = 1;
    } else if (static_cast<long long>(y) >= grid_bottom) {
        dy = -1;
    }
    UpdateSelectionAutoScroll(x, y, dy);
    pane->selection.ExtendTo(point);
    RefreshSelectionSpans();
    return true;
}

void AppWindow::UpdateSelectionAutoScroll(int x, int y, int dy) noexcept {
    SessionTab* pane = FocusedSessionPane();
    if (dy == 0 || pane == nullptr || !pane->selection_drag_active ||
        pane->alt_screen || pane->scroll_max_offset <= 0 ||
        pane->closing) {
        StopSelectionAutoScroll();
        return;
    }
    selection_auto_scroll_x_ = x;
    selection_auto_scroll_y_ = y;
    selection_auto_scroll_dy_ = dy;
    if (selection_auto_scroll_timer_active_ || hwnd_ == nullptr) {
        return;
    }
    if (SetTimer(hwnd_, kSelectionAutoScrollTimerId, kSelectionAutoScrollMs,
                 nullptr) != 0) {
        selection_auto_scroll_timer_active_ = true;
    }
}

void AppWindow::StepSelectionAutoScroll() noexcept {
    if (!selection_auto_scroll_timer_active_) {
        return;
    }
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !pane->selection_drag_active || pane->alt_screen ||
        pane->scroll_max_offset <= 0 || pane->closing ||
        selection_auto_scroll_dy_ == 0) {
        StopSelectionAutoScroll();
        return;
    }
    try {
        const int dy = selection_auto_scroll_dy_;
        const int target = pane->scroll_target_offset;
        const int max_offset = pane->scroll_max_offset;
        if (!((dy > 0 && target >= max_offset) ||
              (dy < 0 && target <= 0))) {
            ScrollByLinesForPane(pane, dy);
        }
        terminal::TextPoint point;
        if (!HitTestGridCell(selection_auto_scroll_x_, selection_auto_scroll_y_,
                             true, &point)) {
            StopSelectionAutoScroll();
            return;
        }
        pane->selection.ExtendTo(point);
        RefreshSelectionSpans();
    } catch (...) {
        StopSelectionAutoScroll();
    }
}

void AppWindow::StopSelectionAutoScroll() noexcept {
    if (selection_auto_scroll_timer_active_ && hwnd_ != nullptr) {
        KillTimer(hwnd_, kSelectionAutoScrollTimerId);
    }
    selection_auto_scroll_timer_active_ = false;
    selection_auto_scroll_x_ = 0;
    selection_auto_scroll_y_ = 0;
    selection_auto_scroll_dy_ = 0;
}

void AppWindow::EndSelectionDrag() noexcept {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !pane->selection_drag_active) {
        return;
    }
    ResetSelectionDrag();
    if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }
}

void AppWindow::ResetSelectionDrag() noexcept {
    if (SessionTab* pane = FocusedSessionPane()) {
        pane->selection_drag_active = false;
        pane->selection_drag_button_up = 0;
    }
    ClearTmuxCtrlClickGesture();
    ResetCommandClick();
    StopSelectionAutoScroll();
}

void AppWindow::CancelSelectionDrag() noexcept {
    SessionTab* pane = FocusedSessionPane();
    const bool was_dragging =
        pane != nullptr && pane->selection_drag_active;
    ResetSelectionDrag();
    if (was_dragging && GetCapture() == hwnd_) {
        ReleaseCapture();
    }
}

void AppWindow::ClearSelection() noexcept {
    ClearSelectionForPane(FocusedSessionPane());
}

void AppWindow::ClearSelectionForPane(SessionTab* pane) noexcept {
    if (pane == nullptr) {
        return;
    }
    const bool focused = pane == FocusedSessionPane();
    if (focused) {
        CancelSelectionDrag();
    }
    const bool had_selection = pane->selection.HasAnchor() ||
                               (focused && !selection_spans_.empty());
    pane->selection.Clear();
    pane->selection_alternate = false;
    if (focused) {
        selection_spans_.clear();
        ClearEditStatus();
        RefreshSelectionMenuState();
        if (hwnd_ != nullptr) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }
    if (had_selection && hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void AppWindow::RefreshSelectionSpans() noexcept {
    RefreshSelectionMenuState();
    SessionTab* pane = FocusedSessionPane();
    const render::GridLayout* grid = GridForPane(pane);
    if (pane == nullptr || grid == nullptr || !grid->valid ||
        grid->columns == 0) {
        selection_spans_.clear();
        return;
    }
    const bool primary_grid = pane == active_tab_;
    try {
        const std::vector<app::ViewSpan> views =
            pane->selection.SpansFor(pane->visible_line_ids, grid->columns);
        std::vector<SelectionSpan> next;
        next.reserve(views.size());
        for (const app::ViewSpan& view : views) {
            next.push_back(SelectionSpan{
                view.row, view.first_column, view.column_count});
        }
        if (SameSelectionSpans(selection_spans_, next)) {
            return;
        }

        if (primary_grid) {
            for (const SelectionSpan& span : selection_spans_) {
                grid_damage_.MarkRow(span.row);
            }
            for (const SelectionSpan& span : next) {
                grid_damage_.MarkRow(span.row);
            }
            selection_spans_ = std::move(next);
            InvalidateGridRows();
        } else {
            selection_spans_ = std::move(next);
            if (hwnd_ != nullptr) {
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        }
    } catch (...) {
        // The model remains authoritative; dropping only the visual overlay is
        // safer than letting an allocation failure escape the window proc.
        if (primary_grid) {
            for (const SelectionSpan& span : selection_spans_) {
                grid_damage_.MarkRow(span.row);
            }
            selection_spans_.clear();
            InvalidateGridRows();
        } else {
            selection_spans_.clear();
            if (hwnd_ != nullptr) {
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        }
    }
}

void AppWindow::CopySelectionToClipboard() {
    SessionTab* pane = FocusedSessionPane();
    if (hwnd_ == nullptr || pane == nullptr ||
        !pane->selection.HasSelection()) {
        return;
    }
    if (!pane->read_only &&
        (pane->worker == nullptr || pane->stop_pending)) {
        return;
    }

    std::string utf8;
    bool copied = false;
    if (pane->read_only || pane->selection_alternate) {
        if (!pane->last_frame) {
            SetEditStatus(L"copy failed: selection expired");
            return;
        }
        terminal::TerminalError error;
        try {
            copied = pane->selection_alternate
                         ? terminal::CopyVisibleTextOnAlternateScreen(
                               pane->last_frame->screen,
                               pane->selection.range(), &utf8, &error)
                         : terminal::CopyVisibleText(
                               pane->last_frame->screen,
                               pane->selection.range(), &utf8, &error);
        } catch (const std::bad_alloc&) {
            error.code = terminal::TerminalErrorCode::kAllocationFailure;
        } catch (...) {
            error.code = terminal::TerminalErrorCode::kInvalidArgument;
        }
        if (!copied) {
            switch (error.code) {
            case terminal::TerminalErrorCode::kInvalidArgument:
                // Do not silently copy the visible prefix of a range that
                // reaches into scrollback, and keep the selection so the user
                // can narrow it.
                SetEditStatus(
                    L"copy failed: selection is outside the visible screen");
                break;
            case terminal::TerminalErrorCode::kNotInitialized:
                SetEditStatus(L"copy failed: session not ready");
                break;
            case terminal::TerminalErrorCode::kAllocationFailure:
                SetEditStatus(L"copy failed: allocation failure");
                break;
            default:
                SetEditStatus(L"copy failed: terminal failure");
                break;
            }
            return;
        }
    } else {
        session::SessionError error;
        try {
            copied = pane->worker->CopyText(
                pane->selection.range(), &utf8, &error);
        } catch (const std::bad_alloc&) {
            error.code = session::SessionErrorCode::kAllocationFailure;
        } catch (...) {
            error.code = session::SessionErrorCode::kTerminalFailure;
        }

        if (!copied) {
            switch (error.code) {
            case session::SessionErrorCode::kInvalidArgument:
                ClearSelectionForPane(pane);
                SetEditStatus(L"copy failed: selection expired");
                break;
            case session::SessionErrorCode::kStopped:
                ClearSelectionForPane(pane);
                SetEditStatus(L"copy failed: session stopped");
                break;
            case session::SessionErrorCode::kNotInitialized:
                SetEditStatus(L"copy failed: session not ready");
                break;
            case session::SessionErrorCode::kBusy:
                SetEditStatus(L"copy failed: busy");
                break;
            case session::SessionErrorCode::kAllocationFailure:
                SetEditStatus(L"copy failed: allocation failure");
                break;
            default:
                SetEditStatus(L"copy failed: worker failure");
                break;
            }
            return;
        }
    }

    std::wstring clipboard_text;
    try {
        if (!Utf8ToClipboardText(utf8, &clipboard_text)) {
            SetEditStatus(L"copy failed: invalid text");
            return;
        }
    } catch (const std::bad_alloc&) {
        SetEditStatus(L"copy failed: allocation failure");
        return;
    } catch (...) {
        SetEditStatus(L"copy failed: invalid text");
        return;
    }

    if (clipboard_ == nullptr) {
        SetEditStatus(L"copy failed: clipboard unavailable");
        return;
    }

    std::wstring clipboard_error;
    bool written = false;
    try {
        written = clipboard_->WriteText(hwnd_, clipboard_text, &clipboard_error);
    } catch (...) {
        written = false;
    }
    if (!written) {
        SetEditStatus(L"copy failed: clipboard unavailable");
        return;
    }

    // A successful copy must not flash a new status; only clear a previous
    // failure so the normal session status returns.
    ClearEditStatus();
}

void AppWindow::PasteFromClipboard() {
    // D8: once close/stop starts, a new edit command must not read the
    // clipboard or append bytes to the dying input queue. An accelerator can
    // still reach this handler even when the menu item is grayed, so every
    // inactive-session branch must leave a visible reason instead of a silent
    // no-op.
    if (hwnd_ == nullptr) {
        return;
    }
    paste_cancelled_ = false;
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || pane->worker == nullptr) {
        SetEditStatus(L"paste failed: session not ready");
        return;
    }
    if (pane->stop_pending) {
        SetEditStatus(L"paste failed: session stopped");
        return;
    }
    if (!pane->input_enabled) {
        SetEditStatus(L"paste failed: session not ready");
        return;
    }
    if (!SessionInputAllowedForPane(*pane)) {
        SetEditStatus(L"paste failed: session not ready");
        return;
    }
    if (clipboard_ == nullptr) {
        SetEditStatus(L"paste failed: clipboard unavailable");
        return;
    }

    std::wstring clipboard_text;
    std::wstring clipboard_error;
    ClipboardReadResult read = ClipboardReadResult::kUnavailable;
    try {
        read = clipboard_->ReadText(hwnd_, &clipboard_text, &clipboard_error,
                                    kPasteMaxBytes);
    } catch (...) {
        read = ClipboardReadResult::kUnavailable;
    }
    if (read == ClipboardReadResult::kTooLarge) {
        SetEditStatus(L"paste too large (64 KiB)");
        return;
    }
    if (read != ClipboardReadResult::kOk) {
        SetEditStatus(L"paste failed: clipboard unavailable");
        return;
    }

    std::string utf8;
    std::wstring normalized_text;
    ClipboardPasteResult conversion = ClipboardPasteResult::kEmpty;
    try {
        conversion =
            ConvertClipboardText(clipboard_text, &utf8, &normalized_text);
    } catch (const std::bad_alloc&) {
        SetEditStatus(L"paste failed: allocation failure");
        return;
    } catch (...) {
        SetEditStatus(L"paste failed: invalid text");
        return;
    }

    if (conversion == ClipboardPasteResult::kEmpty) {
        SetEditStatus(L"paste failed: clipboard empty");
        return;
    }
    if (conversion == ClipboardPasteResult::kTooLarge) {
        SetEditStatus(L"paste too large (64 KiB)");
        return;
    }

    // Read the worker's live terminal mode instead of pane->last_frame: the
    // worker updates it immediately after every terminal Feed, while last_frame
    // only changes after the UI drains the frame (or pauses frames in a
    // background tab). Using the snapshot flag here let a paste wrap itself
    // with ESC[200~ after the remote had already left DEC mode 2004, so cat
    // and other non-readline programs echoed the markers as literal input.
    const bool bracketed_paste = pane->worker->bracketed_paste();
    if (bracketed_paste &&
        utf8.size() > kPasteMaxBytes - kBracketedPasteWrapperBytes) {
        SetEditStatus(L"paste too large (64 KiB)");
        return;
    }

    // P3-03b-2 / RC-06-6a: classify after normalization and after the size
    // caps, so an oversized payload is rejected without a prompt. Outside
    // bracketed paste multi-line or control characters ask; inside bracketed
    // paste only multi-line payloads that also carry control characters ask.
    // AUD-22: the safety prompt pumps messages; remember which pane the user
    // was pasting into so a switch during the modal cannot redirect the bytes.
    const std::uint32_t paste_pane_id = pane->id;
    const app::PasteSafetyInfo safety = app::ClassifyPaste(utf8);
    const bool needs_confirmation =
        app::PasteNeedsConfirmation(safety, bracketed_paste);
    if (needs_confirmation && !ConfirmPasteSafety(safety, bracketed_paste)) {
        paste_cancelled_ = true;
        SetEditStatus(L"paste cancelled");
        return;
    }
    SessionTab* target = pane;
    if (needs_confirmation) {
        target = FindSessionPane(paste_pane_id);
        if (target == nullptr || target != FocusedSessionPane()) {
            paste_cancelled_ = true;
            SetEditStatus(L"paste cancelled: session changed");
            return;
        }
    }
    paste_cancelled_ = false;

    std::string payload;
    if (bracketed_paste) {
        try {
            if (!BuildBracketedPaste(utf8, &payload)) {
                SetEditStatus(L"paste failed: invalid text");
                return;
            }
        } catch (const std::bad_alloc&) {
            SetEditStatus(L"paste failed: allocation failure");
            return;
        } catch (...) {
            SetEditStatus(L"paste failed: invalid text");
            return;
        }
    } else {
        payload = std::move(utf8);
    }

    // QueueSessionInputToPane appends the whole payload or rejects it as one
    // unit. A worker queue-full result retains target->pending_input and uses
    // the existing 16 ms retry timer; no partial paste reaches the PTY.
    SnapScrollbackToBottomForInput(target);
    if (!QueueSessionInputToPane(target, payload)) {
        const bool session_ready = SessionInputAllowedForPane(*target);
        SetEditStatus(session_ready ? L"paste failed: input queue full"
                                    : L"paste failed: session stopped");
        return;
    }
    if (target->pending_input.empty() && target->input_failed) {
        const bool session_ready = SessionInputAllowedForPane(*target);
        SetEditStatus(session_ready ? L"paste failed: input queue full"
                                    : L"paste failed: session stopped");
        return;
    }

    // A successful paste does not add normal status noise; it only clears a
    // previous copy/paste failure.
    ClearEditStatus();
    TrackSessionHistoryText(target, normalized_text);
}

void AppWindow::SetEditStatus(std::wstring_view message) noexcept {
    try {
        edit_status_.assign(message.data(), message.size());
    } catch (...) {
        edit_status_.clear();
    }
    InvalidateStatusBar();
}

void AppWindow::ClearEditStatus() noexcept {
    if (edit_status_.empty()) {
        return;
    }
    edit_status_.clear();
    InvalidateStatusBar();
}

void AppWindow::RefreshSelectionMenuState() noexcept {
    const SessionTab* focused = FocusedSessionPane();
    const bool enabled =
        focused != nullptr && focused->selection.HasSelection();
    if (enabled == selection_menu_enabled_) {
        return;
    }
    selection_menu_enabled_ = enabled;
    UpdateMenuState(menu_);
}

void AppWindow::ScrollByLines(int lines) {
    ScrollByLinesForPane(FocusedSessionPane(), lines);
}

void AppWindow::ScrollByLinesForPane(SessionTab* pane, int lines) {
    if (pane == nullptr || lines == 0 || pane->alt_screen ||
        pane->scroll_max_offset <= 0) {
        return;
    }

    const long long requested =
        static_cast<long long>(pane->scroll_target_offset) + lines;
    const int target = static_cast<int>(std::clamp<long long>(
        requested, 0, pane->scroll_max_offset));
    if (target == pane->scroll_target_offset && !pane->scroll_target_pending) {
        return;
    }
    RequestScrollOffsetForPane(pane, target);
}

void AppWindow::RequestScrollOffset(int top_offset) {
    RequestScrollOffsetForPane(FocusedSessionPane(), top_offset);
}

void AppWindow::RequestScrollOffsetForPane(SessionTab* pane, int top_offset,
                                           bool cancel_ime) {
    if (pane == nullptr || pane->worker == nullptr || pane->stop_pending ||
        pane->alt_screen || pane->scroll_max_offset <= 0 ||
        !SessionInputAllowedForPane(*pane)) {
        return;
    }

    if (cancel_ime && pane == FocusedSessionPane()) {
        // P1-08c: scrolling changes the visible line under the composition
        // anchor; cancel first so the candidate window cannot point at a stale
        // cell.
        CancelImeComposition();
    }

    const int target = std::clamp(top_offset, 0, pane->scroll_max_offset);
    if (target != 0 && pane == &Session()) {
        ReleaseRemoteMouse();
    } else if (target != 0) {
        pane->remote_mouse_button_down = false;
        pane->remote_mouse_capture = false;
        pane->remote_mouse_button = terminal::MouseButton::kNone;
        pane->remote_wheel_remainder = 0;
    }
    pane->scroll_target_offset = target;
    pane->scroll_target_pending = true;
    if (hwnd_ != nullptr && layout_.valid) {
        // The overlay follows the UI target immediately; the worker frame is
        // still authoritative for settling the target.
        InvalidateRect(hwnd_, &layout_.canvas, FALSE);
    }

    session::SessionError error;
    if (pane->worker->PostScroll(target, &error)) {
        pane->scroll_request_in_flight = true;
        return;
    }

    pane->scroll_request_in_flight = false;
    if (error.code == session::SessionErrorCode::kStopped ||
        error.code == session::SessionErrorCode::kNotInitialized) {
        pane->scroll_target_pending = false;
    }
}

void AppWindow::SnapScrollbackToBottomForInput(SessionTab* pane) {
    if (pane == nullptr || pane->scroll_target_offset == 0) {
        return;
    }
    // Align with Windows Terminal's default snapOnInput=true: any input sent
    // to the session while reviewing scrollback returns to the live input line.
    // Only request when the target is non-zero so typing at the bottom adds no
    // extra scroll traffic.
    RequestScrollOffsetForPane(pane, 0);
}

void AppWindow::RetryScrollRequest() {
    RetryScrollRequestForPane(&Session());
}

void AppWindow::RetryScrollRequestForPane(SessionTab* pane) {
    if (pane == nullptr || !pane->scroll_target_pending ||
        pane->scroll_request_in_flight || pane->worker == nullptr ||
        pane->alt_screen || pane->scroll_max_offset <= 0 ||
        !SessionInputAllowedForPane(*pane)) {
        return;
    }

    session::SessionError error;
    if (pane->worker->PostScroll(pane->scroll_target_offset, &error)) {
        pane->scroll_request_in_flight = true;
        return;
    }
    if (error.code == session::SessionErrorCode::kStopped ||
        error.code == session::SessionErrorCode::kNotInitialized) {
        pane->scroll_target_pending = false;
    }
}

void AppWindow::ApplyFrameScrollState(
    const session::FrameSnapshot& frame) noexcept {
    ApplyFrameScrollStateForPane(&Session(), frame);
}

void AppWindow::ApplyFrameScrollStateForPane(
    SessionTab* pane, const session::FrameSnapshot& frame) noexcept {
    if (pane == nullptr) {
        return;
    }
    const bool alt_screen = frame.screen.alt_screen;
    const int max_offset =
        alt_screen ? 0 : std::max(0, frame.scroll_max_offset);
    const int actual_offset =
        alt_screen ? 0 : std::max(0, frame.screen.scroll_offset);

    const bool alt_changed = pane->alt_screen != alt_screen;
    pane->alt_screen = alt_screen;
    pane->alternate_scroll = alt_screen && frame.screen.alternate_scroll;
    if (alt_changed) {
        // RC-06-4: leaving the alternate screen clears any transient alt
        // selection before the primary-screen view becomes active again.
        if (!alt_screen) {
            ClearSelectionForPane(pane);
        }
        // RC-05-2: entering/leaving the outer alternate screen invalidates
        // every previous probe result. A focused pane with the mode enabled
        // re-probes immediately on entry; leaving stops polling and fails
        // closed while the per-pane switch itself stays on.
        ClearTmuxProbeStateForPane(pane);
        if (pane == FocusedSessionPane()) {
            RefreshTmuxProbeScheduling(hwnd_, alt_screen);
            InvalidateStatusBar();
        }
    }
    pane->scroll_max_offset = max_offset;
    if (alt_screen && pane == FocusedSessionPane() && search_visible_) {
        CloseSearch(hwnd_, false);
    }
    if (alt_screen || max_offset == 0) {
        pane->scroll_target_offset = 0;
        pane->wheel_remainder = 0;
        pane->scroll_target_pending = false;
        pane->scroll_request_in_flight = false;
        CancelScrollbarDragForPane(pane);
        if (alt_screen) {
            ClearSelectionForPane(pane);
        }
        return;
    }

    if (!pane->scroll_target_pending) {
        pane->scroll_target_offset = std::min(actual_offset, max_offset);
        return;
    }

    // A newer frame may still be the pre-scroll output frame. Keep the latest
    // user target instead of letting that older view overwrite it.
    const int target = std::clamp(pane->scroll_target_offset, 0, max_offset);
    pane->scroll_target_offset = target;
    if (actual_offset == target) {
        pane->scroll_target_pending = false;
        pane->scroll_request_in_flight = false;
    }
}

void AppWindow::ResetScrollState() noexcept {
    CancelScrollbarDrag();
    ReleaseRemoteMouse();
    ClearSelection();
    Session().scroll_max_offset = 0;
    Session().scroll_target_offset = 0;
    Session().wheel_remainder = 0;
    Session().font_wheel_remainder = 0;
    Session().scroll_target_pending = false;
    Session().scroll_request_in_flight = false;
    Session().alt_screen = false;
    Session().alternate_scroll = false;
    ClearTmuxProbeStateForPane(&Session());
    if (&Session() == FocusedSessionPane()) {
        RefreshTmuxProbeScheduling(hwnd_, false);
    }
}

bool AppWindow::ShiftPressed() const noexcept {
    if (Session().modifiers_forced) {
        return Session().shift_forced;
    }
    return (GetKeyState(VK_SHIFT) & 0x8000) != 0;
}

bool AppWindow::ControlPressed() const noexcept {
    if (Session().modifiers_forced) {
        return Session().control_forced;
    }
    return (GetKeyState(VK_CONTROL) & 0x8000) != 0;
}

bool AppWindow::AltPressed() const noexcept {
    if (Session().modifiers_forced) {
        return Session().alt_forced;
    }
    return (GetKeyState(VK_MENU) & 0x8000) != 0;
}

bool AppWindow::QueueSessionKey(const terminal::KeyEvent& key) {
    SessionTab* pane = FocusedSessionPane();
    if (key.key == terminal::Key::kNone || pane == nullptr ||
        !SessionInputAllowedForPane(*pane) || pane->worker == nullptr) {
        return false;
    }

    session::SessionError error;
    SnapScrollbackToBottomForInput(pane);
    if (!pane->worker->PostKey(key, &error)) {
        pane->input_failed = true;
        InvalidateStatusBar();
        return false;
    }
    pane->input_failed = false;
    return true;
}

bool AppWindow::QueueSessionKeyRepeated(const terminal::KeyEvent& key,
                                        std::size_t count) {
    if (count == 0) {
        return true;
    }
    if (key.key == terminal::Key::kNone ||
        count > session::kInputKeyRepeatMax) {
        return false;
    }
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || !SessionInputAllowedForPane(*pane) ||
        pane->worker == nullptr) {
        return false;
    }

    session::SessionError error;
    SnapScrollbackToBottomForInput(pane);
    if (!pane->worker->PostKeyRepeated(key, count, &error)) {
        pane->input_failed = true;
        InvalidateStatusBar();
        return false;
    }
    pane->input_failed = false;
    return true;
}

bool AppWindow::QueueSessionMouse(const terminal::MouseEvent& event) {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr || pane->worker == nullptr ||
        !SessionInputAllowedForPane(*pane)) {
        return false;
    }

    session::SessionError error;
    if (!pane->worker->PostMouse(event, &error)) {
        pane->input_failed = true;
        InvalidateStatusBar();
        return false;
    }
    pane->input_failed = false;
    return true;
}

bool AppWindow::QueueSessionInput(std::string_view utf8) {
    return QueueSessionInputToPane(FocusedSessionPane(), utf8);
}

bool AppWindow::QueueSessionInputToPane(SessionTab* pane,
                                        std::string_view utf8) {
    if (pane == nullptr || utf8.empty() ||
        !SessionInputAllowedForPane(*pane)) {
        return false;
    }

    try {
        if (utf8.size() > kMaxPendingInputBytes ||
            pane->pending_input.size() > kMaxPendingInputBytes - utf8.size()) {
            pane->input_failed = true;
            InvalidateStatusBar();
            return false;
        }
        pane->pending_input.append(utf8.data(), utf8.size());
    } catch (...) {
        pane->input_failed = true;
        InvalidateStatusBar();
        return false;
    }
    const InputFlushResult flushed = FlushPendingInput(pane);
    // A successful PostInput clears both the pending bytes and the retry flag.
    // A queue-full rejection either arms the retry timer or reports failure; a
    // stop clears them and leaves the failure flag set.
    return flushed == InputFlushResult::kPosted ||
           flushed == InputFlushResult::kRetryArmed;
}

AppWindow::InputFlushResult AppWindow::FlushPendingInput(SessionTab* tab) {
    if (tab == nullptr) {
        return InputFlushResult::kFailed;
    }
    if (tab->pending_input.empty()) {
        tab->input_retry_timer_active = false;
        SyncInputRetryTimer(hwnd_);
        return InputFlushResult::kPosted;
    }
    if (tab->worker == nullptr || !tab->input_enabled) {
        tab->input_retry_timer_active = false;
        SyncInputRetryTimer(hwnd_);
        return InputFlushResult::kFailed;
    }

    session::SessionError error;
    if (tab->worker->PostInput(tab->pending_input, &error)) {
        tab->pending_input.clear();
        tab->input_failed = false;
        tab->input_retry_timer_active = false;
        SyncInputRetryTimer(hwnd_);
        return InputFlushResult::kPosted;
    }

    if (error.code == session::SessionErrorCode::kStopped ||
        error.code == session::SessionErrorCode::kNotInitialized) {
        // Retrying impossible bytes would keep a dead queue alive forever.
        tab->pending_input.clear();
        tab->input_failed = true;
        tab->input_retry_timer_active = false;
        SyncInputRetryTimer(hwnd_);
        InvalidateStatusBar();
        return InputFlushResult::kFailed;
    }

    if (input_retry_timer_active_) {
        tab->input_retry_timer_active = true;
        InvalidateStatusBar();
        return InputFlushResult::kRetryArmed;
    }

    bool timer_armed = false;
    if (hwnd_ != nullptr) {
#ifdef SUTTY_D2D_TEST_HOOKS
        if (g_fail_next_input_retry_timer_for_testing) {
            g_fail_next_input_retry_timer_for_testing = false;
        } else
#endif
        {
            timer_armed =
                SetTimer(hwnd_, kSessionInputRetryTimerId, kSessionInputRetryMs,
                         nullptr) != 0;
        }
    }
    if (!timer_armed) {
        // Keep tab->pending_input so a later worker notification can retry, but
        // never report this flush as successfully scheduled. Paste must retain
        // its visible failure instead of clearing it.
        tab->input_failed = true;
        InvalidateStatusBar();
        return InputFlushResult::kFailed;
    }

    input_retry_timer_active_ = true;
    tab->input_retry_timer_active = true;
    InvalidateStatusBar();
    return InputFlushResult::kRetryArmed;
}

void AppWindow::BeginSessionStop(HWND hwnd, bool close_after_stop) {
    SessionTab* pane = FocusedSessionPane();
    if (pane == nullptr) {
        return;
    }
    if (pane->stop_pending) {
        pane->close_after_stop = pane->close_after_stop || close_after_stop;
        return;
    }

    CancelImeComposition();
    CancelHistoryPopup();
    ClearTmuxProbeStateForPane(pane);
    pane->input_enabled = false;
    pane->input_failed = false;
    pane->frame_apply_failed = false;
    pane->frame_error.clear();
    pane->pending_input.clear();
    pane->pending_high_surrogate = 0;
    if (pane == active_tab_) {
        ResetScrollState();
    } else {
        ClearSelectionForPane(pane);
        pane->scroll_max_offset = 0;
        pane->scroll_target_offset = 0;
        pane->wheel_remainder = 0;
        pane->font_wheel_remainder = 0;
        pane->scroll_target_pending = false;
        pane->scroll_request_in_flight = false;
        pane->alt_screen = false;
        pane->alternate_scroll = false;
        pane->scrollbar_drag_active = false;
        pane->scrollbar_drag_button_up = 0;
    }
    pane->stop_pending = true;
    pane->close_after_stop = close_after_stop;
    if (pane == FocusedSessionPane()) {
        RefreshTmuxProbeScheduling(hwnd, false);
    }
    UpdateMenuState(menu_);
    if (hwnd != nullptr) {
        InvalidateStatusBar();
    }

    if (pane->worker == nullptr) {
        FinishSessionStop(hwnd, pane);
        return;
    }

    CancelHostKeyPromptForTab(pane->id);
    pane->worker->RequestStop();
    if (pane->worker->WaitForStopped(0)) {
        FinishSessionStop(hwnd, pane);
        return;
    }

    // AUD-11: the pane records demand; the window owns the single stop timer.
    pane->close_timer_active = true;
    SyncSessionCloseTimer(hwnd);
    if (session_close_timer_active_) {
        return;
    }
    pane->close_timer_active = false;

    // Timer creation is exceptional. Fall back to one bounded wait instead of
    // leaving the pane in a permanent stopping state.
    pane->worker->WaitForStopped(kSessionStopWaitMs);
    if (pane != active_tab_ && !pane->worker->WaitForStopped(0)) {
        try {
            pane->worker->RequestStop();
            pane->worker->WaitForStopped(kSessionStopWaitMs);
        } catch (...) {
        }
    }
    FinishSessionStop(hwnd, pane);
}

void AppWindow::FinishSessionStop(HWND hwnd, SessionTab* tab) {
    if (tab == nullptr) {
        return;
    }
    tab->close_timer_active = false;
    tab->stop_pending = false;
    tab->input_enabled = false;
    ClearTmuxProbeStateForPane(tab);
    if (tab == FocusedSessionPane()) {
        RefreshTmuxProbeScheduling(hwnd, false);
    }
    if (tab->pane_retired) {
        // A closed split pane releases its worker and notification target as
        // soon as the worker reaches a terminal state. The primary pane object
        // remains as the tab's stable identity shell until the tab closes.
        tab->worker.reset();
        tab->ClearNotifyTarget();
        SyncSessionCloseTimer(hwnd);
        if (tab == active_tab_) {
            UpdateMenuState(menu_);
            if (hwnd != nullptr) {
                InvalidateStatusBar();
            }
        }
        return;
    }
    SyncSessionCloseTimer(hwnd);
    const bool is_active =
        tab == active_tab_ || tab == FocusedSessionPane();
    if (is_active) {
        if (tab == FocusedSessionPane()) {
            StopCursorBlink();
        }
        if (tab == active_tab_) {
            ResetScrollState();
        }
    }

    if (tab->close_after_stop) {
        tab->close_after_stop = false;
        tab->worker.reset();
        if (hwnd != nullptr) {
            DestroyWindow(hwnd);
        }
        return;
    }

    // Disconnect keeps the stopped worker object so the status bar can report
    // the terminal state. WM_CLOSE/DestroyWindow takes the branch above and
    // releases it before the HWND disappears.
    if (is_active) {
        UpdateMenuState(menu_);
        InvalidateStatusBar();
    }
}

void AppWindow::StopSessionBlocking() noexcept {
    CancelImeComposition();
    if (active_tab_ == nullptr) {
        return;
    }
    CancelHostKeyPromptForTab(active_tab_->id);
    if (Session().worker != nullptr) {
        Session().worker->RequestStop();
        Session().worker->WaitForStopped(kSessionStopWaitMs);
        Session().worker.reset();
    }
    Session().stop_pending = false;
    Session().close_after_stop = false;
    Session().input_enabled = false;
    Session().input_failed = false;
    Session().last_state = session::SessionState::kIdle;
    Session().last_frame.reset();
    Session().read_only = false;
    Session().pending_input.clear();
    Session().pending_high_surrogate = 0;
    ClearTmuxProbeStateForPane(&Session());
    StopCursorBlink();
    ResetScrollState();
}

void AppWindow::ResetSessionTimers(HWND hwnd) noexcept {
    if (hwnd != nullptr) {
        KillTimer(hwnd, kSessionDrainTimerId);
    }
    session_drain_timer_active_ = false;
    session_drain_timer_failed_ = false;
    if (hwnd != nullptr && cursor_blink_timer_active_) {
        KillTimer(hwnd, kCursorBlinkTimerId);
    }
    cursor_blink_timer_active_ = false;
    cursor_blink_on_ = true;
    if (hwnd != nullptr && tab_close_timer_active_) {
        KillTimer(hwnd, kTabCloseTimerId);
    }
    tab_close_timer_active_ = false;
    window_close_pending_ = false;
    window_close_fallback_pending_ = false;
    window_close_poll_count_ = 0;
    tab_right_pending_ = false;
    tab_right_target_id_ = 0;
    if (hwnd != nullptr) {
        if (session_close_timer_active_) {
            KillTimer(hwnd, kSessionCloseTimerId);
        }
        if (input_retry_timer_active_) {
            KillTimer(hwnd, kSessionInputRetryTimerId);
        }
        if (host_key_retry_timer_active_) {
            KillTimer(hwnd, kHostKeyPromptRetryTimerId);
        }
    }
    if (hwnd != nullptr) {
        if (selection_auto_scroll_timer_active_) {
            KillTimer(hwnd, kSelectionAutoScrollTimerId);
        }
        if (tmux_probe_timer_active_) {
            KillTimer(hwnd, kTmuxProbeTimerId);
        }
        if (tmux_submit_probe_timer_active_) {
            KillTimer(hwnd, kTmuxSubmitProbeTimerId);
        }
    }
    selection_auto_scroll_timer_active_ = false;
    tmux_probe_timer_active_ = false;
    tmux_submit_probe_timer_active_ = false;
    selection_auto_scroll_x_ = 0;
    selection_auto_scroll_y_ = 0;
    selection_auto_scroll_dy_ = 0;
    session_close_timer_active_ = false;
    input_retry_timer_active_ = false;
    host_key_retry_timer_active_ = false;
    deferred_host_key_prompts_.clear();
    for (auto& tab : tabs_) {
        if (tab != nullptr) {
            tab->close_timer_active = false;
            tab->input_retry_timer_active = false;
        }
    }
    for (auto& set : pane_sets_) {
        if (set == nullptr) {
            continue;
        }
        for (auto& extra : set->extra_panes) {
            if (extra != nullptr) {
                extra->close_timer_active = false;
                extra->input_retry_timer_active = false;
            }
        }
    }
}

void AppWindow::ClampPaneCursorToGrid(
    SessionTab* pane, const render::GridLayout& grid) noexcept {
    if (pane == nullptr) {
        return;
    }
    if (!grid.valid || grid.columns == 0 || grid.rows == 0) {
        pane->cursor.row = 0;
        pane->cursor.col = 0;
        return;
    }
    pane->cursor.row = std::min(pane->cursor.row, grid.rows - 1);
    pane->cursor.col = std::min(pane->cursor.col, grid.columns - 1);
}

void AppWindow::ClearPaneTextSnapshotForPendingFrame(SessionTab* pane) noexcept {
    if (pane == nullptr) {
        return;
    }
    pane->text_snapshot = render::TextSnapshot{};
    pane->has_screen_snapshot = false;
    pane->visible_line_ids.clear();
    pane->cursor.visible = false;
    pane->scroll_max_offset = 0;
    pane->scroll_target_offset = 0;
    pane->wheel_remainder = 0;
    pane->font_wheel_remainder = 0;
    pane->scroll_target_pending = false;
    pane->scroll_request_in_flight = false;
    pane->alt_screen = false;
    pane->alternate_scroll = false;
    pane->missing_glyph_prompt = false;
    ClearTmuxProbeStateForPane(pane);
    if (pane == FocusedSessionPane()) {
        RefreshTmuxProbeScheduling(hwnd_, false);
        UpdateCursorBlink();
    }
}

void AppWindow::ClearActivePaneSelections() noexcept {
    if (active_tab_ == nullptr) {
        return;
    }
    ClearSelectionForPane(active_tab_);
    if (TabPaneSet* set = FindTabPaneSet(active_tab_->id)) {
        for (const std::unique_ptr<SessionTab>& extra : set->extra_panes) {
            ClearSelectionForPane(extra.get());
        }
    }
}

void AppWindow::ClearAllPaneMissingGlyphPrompts() noexcept {
    for (const std::unique_ptr<SessionTab>& tab : tabs_) {
        if (tab != nullptr) {
            tab->missing_glyph_prompt = false;
        }
    }
    for (const std::unique_ptr<TabPaneSet>& set : pane_sets_) {
        if (set == nullptr) {
            continue;
        }
        for (const std::unique_ptr<SessionTab>& extra : set->extra_panes) {
            if (extra != nullptr) {
                extra->missing_glyph_prompt = false;
            }
        }
    }
}

void AppWindow::ClearTextSnapshotForPendingFrame() noexcept {
    Session().text_snapshot = render::TextSnapshot{};
    Session().has_screen_snapshot = false;
    Session().visible_line_ids.clear();
    Session().cursor.visible = false;
    Session().missing_glyph_prompt = false;
    UpdateCursorBlink();
    ResetScrollState();
}

void AppWindow::InvalidateStatusBar() {
    if (hwnd_ == nullptr) {
        return;
    }
    if (layout_.valid && layout_.status_bar.right > layout_.status_bar.left &&
        layout_.status_bar.bottom > layout_.status_bar.top) {
        InvalidateRect(hwnd_, &layout_.status_bar, FALSE);
        return;
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::BeginReadOnlySession(HWND hwnd) {
    // The worker rebuilds its ScreenModel on reconnect, so old search matches
    // and highlight spans no longer refer to the new line-id generation.
    if (search_visible_) {
        CloseSearch(hwnd, false);
    }
    CancelHistoryPopup();
    Session().read_only = true;
    Session().input_enabled = false;
    Session().input_failed = false;
    Session().pending_input.clear();
    Session().pending_high_surrogate = 0;
    Session().input_retry_timer_active = false;
    SyncInputRetryTimer(hwnd);
    Session().cursor.visible = false;
    UpdateCursorBlink();
    InvalidateGridRows();
    CancelImeComposition();
    // The alternate screen has no retained primary-screen text to select.
    if (Session().alt_screen) {
        ClearSelectionForPane(&Session());
    }
    UpdateMenuState(menu_);
    if (hwnd != nullptr) {
        InvalidateStatusBar();
    }
}

bool AppWindow::SessionInputAllowed() const noexcept {
    const SessionTab* focused = FocusedSessionPane();
    return focused != nullptr && SessionInputAllowedForPane(*focused);
}

bool AppWindow::SessionInputAllowedForPane(
    const SessionTab& pane) const noexcept {
    if (pane.worker == nullptr || !pane.input_enabled || pane.stop_pending) {
        return false;
    }
    try {
        const session::SessionStatus status = pane.worker->status();
        return status.state == session::SessionState::kStarting ||
               status.state == session::SessionState::kRunning;
    } catch (...) {
        return false;
    }
}

#ifdef SUTTY_D2D_TEST_HOOKS
SessionTab& AppWindow::PrepareSessionTabForTesting(std::uint32_t id) noexcept {
    auto tab = std::make_unique<SessionTab>();
    tab->id = id;
    tab->SetNotifyTarget(hwnd_);
    SessionTab* raw = tab.get();
    tabs_.push_back(std::move(tab));
    EnsureTabPaneSet(raw);
    SetActiveSessionTab(raw);
    if (next_session_tab_id_ <= id) {
        next_session_tab_id_ = id + 1;
    }
    return *raw;
}

bool AppWindow::ActivateSessionTabForTesting(std::uint32_t id) noexcept {
    return ActivateSessionTab(id);
}

bool AppWindow::session_read_only_for_tab_testing(
    std::uint32_t id) const noexcept {
    const SessionTab* tab = FindSessionTab(id);
    return tab != nullptr && tab->read_only;
}

bool AppWindow::session_input_enabled_for_tab_testing(
    std::uint32_t id) const noexcept {
    const SessionTab* tab = FindSessionTab(id);
    return tab != nullptr && tab->input_enabled;
}

session::SessionStatus AppWindow::session_status_for_tab_testing(
    std::uint32_t id) const {
    const SessionTab* tab = FindSessionTab(id);
    if (tab == nullptr || tab->worker == nullptr) {
        return {};
    }
    return tab->worker->status();
}

session::SessionObserver* AppWindow::session_observer_for_testing() noexcept {
    if (active_tab_ == nullptr) {
        auto tab = std::make_unique<SessionTab>();
        tab->id = AllocatePaneId();
        tab->SetNotifyTarget(hwnd_);
        active_tab_ = tab.get();
        tabs_.push_back(std::move(tab));
        EnsureTabPaneSet(active_tab_);
    }
    return active_tab_;
}

std::uint32_t AppWindow::active_tab_id_for_testing() const noexcept {
    return active_tab_ != nullptr ? active_tab_->id : 0;
}

void AppWindow::ClearActiveSessionForTesting() noexcept {
    active_tab_ = nullptr;
}

HWND AppWindow::session_notify_target_for_testing(std::uint32_t id) const noexcept {
    const SessionTab* pane = FindSessionPane(id);
    return pane != nullptr ? pane->notify_target_for_testing() : nullptr;
}

RECT AppWindow::tab_strip_rect_for_testing() const noexcept {
    return layout_.valid ? layout_.tab_strip : RECT{};
}

RECT AppWindow::tab_rect_for_testing(std::uint32_t id) const noexcept {
    TabStripSlot slots[kMaxTabStripSlots]{};
    const std::size_t count = LayoutTabStrip(slots, std::size(slots));
    for (std::size_t i = 0; i < count; ++i) {
        if (slots[i].tab != nullptr && slots[i].tab->id == id) {
            return slots[i].rect;
        }
    }
    return RECT{};
}

std::uint32_t AppWindow::tab_at_point_for_testing(int x, int y) const noexcept {
    return HitTestTabStrip(x, y);
}

unsigned AppWindow::session_tab_count_for_testing() const noexcept {
    return static_cast<unsigned>(VisibleSessionTabCount());
}

std::size_t AppWindow::live_session_count_for_testing() const noexcept {
    return LiveSessionCount();
}

bool AppWindow::session_tab_closing_for_testing(std::uint32_t id) const noexcept {
    const SessionTab* tab = FindSessionTab(id);
    return tab != nullptr && tab->closing;
}

bool AppWindow::NewSessionTabForTesting() noexcept {
    return NewSessionTab();
}

bool AppWindow::tab_new_enabled_for_testing() const noexcept {
    return CanStartNewSession();
}

void AppWindow::SetTabLimitForTesting(std::size_t limit) noexcept {
    tab_limit_for_testing_ = limit;
}

bool AppWindow::RequestCloseSessionTabForTesting(std::uint32_t id) noexcept {
    return RequestCloseSessionTab(id, false);
}

bool AppWindow::RequestCloseSessionTabWithConfirmForTesting(
    std::uint32_t id) noexcept {
    return RequestCloseSessionTab(id, true);
}

bool AppWindow::CloseOtherSessionTabsForTesting(std::uint32_t keep_id) noexcept {
    return CloseOtherSessionTabs(keep_id, true);
}

bool AppWindow::CloseSessionTabsRightOfForTesting(std::uint32_t id) noexcept {
    return CloseSessionTabsRightOf(id, true);
}

RECT AppWindow::tab_new_rect_for_testing() const noexcept {
    return TabNewButtonRect();
}

bool AppWindow::tab_strip_overflow_for_testing() const noexcept {
    return TabStripHasOverflow();
}

std::size_t AppWindow::tab_strip_scroll_for_testing() const noexcept {
    return EffectiveTabStripScroll();
}

std::size_t AppWindow::tab_strip_scroll_max_for_testing() const noexcept {
    return TabStripScrollMax();
}

RECT AppWindow::tab_scroll_button_rect_for_testing(bool right) const noexcept {
    return TabScrollButtonRect(right);
}

RECT AppWindow::tab_close_rect_for_testing(std::uint32_t id) const noexcept {
    TabStripSlot slots[kMaxTabStripSlots]{};
    const std::size_t count = LayoutTabStrip(slots, std::size(slots));
    for (std::size_t i = 0; i < count; ++i) {
        if (slots[i].tab != nullptr && slots[i].tab->id == id) {
            return slots[i].close_rect;
        }
    }
    return RECT{};
}

bool AppWindow::tab_close_confirmation_required_for_testing(
    std::uint32_t id) const noexcept {
    const SessionTab* tab = FindSessionTab(id);
    return tab != nullptr && CloseTabNeedsConfirmation(*tab);
}

void AppWindow::AdoptSessionWorkerForTesting(
    std::unique_ptr<session::SessionWorker> worker) noexcept {
    if (worker == nullptr) {
        return;
    }
    if (Session().worker != nullptr) {
        StopSessionBlocking();
    }
    if (active_tab_ == nullptr) {
        auto tab = std::make_unique<SessionTab>();
        tab->id = AllocatePaneId();
        tab->SetNotifyTarget(hwnd_);
        active_tab_ = tab.get();
        tabs_.push_back(std::move(tab));
        EnsureTabPaneSet(active_tab_);
    }
    active_tab_->SetNotifyTarget(hwnd_);

    Session().worker = std::move(worker);
    Session().grid_columns =
        grid_layout_.valid && grid_layout_.columns != 0 ? grid_layout_.columns : 80;
    Session().grid_rows =
        grid_layout_.valid && grid_layout_.rows != 0 ? grid_layout_.rows : 24;
    Session().frame_gate = session::SessionFrameGate{};
    Session().frame_gate.Reset(Session().grid_columns, Session().grid_rows);
    Session().stop_pending = false;
    Session().close_after_stop = false;
    Session().input_enabled = true;
    Session().frame_apply_failed = false;
    Session().frame_error.clear();
    Session().input_failed = false;
    Session().last_state = session::SessionState::kIdle;
    Session().last_frame.reset();
    Session().read_only = false;
    Session().pending_input.clear();
    Session().pending_high_surrogate = 0;
    ClearTmuxProbeStateForPane(&Session());
    ResetScrollState();
    RefreshTmuxProbeScheduling(hwnd_, true);
    UpdateMenuState(menu_);
    InvalidateStatusBar();
}

bool AppWindow::tmux_compat_enabled_for_pane_for_testing(
    std::uint32_t pane_id) const noexcept {
    const SessionTab* pane = session_pane_for_testing(pane_id);
    return pane != nullptr && pane->tmux_compat_enabled;
}

bool AppWindow::tmux_probe_has_result_for_pane_for_testing(
    std::uint32_t pane_id) const noexcept {
    const SessionTab* pane = session_pane_for_testing(pane_id);
    return pane != nullptr && pane->tmux_probe_has_result;
}

bool AppWindow::tmux_auto_detect_hint_for_pane_for_testing(
    std::uint32_t pane_id) const noexcept {
    const SessionTab* pane = session_pane_for_testing(pane_id);
    return pane != nullptr && pane->tmux_auto_detect_hint;
}

bool AppWindow::tmux_auto_detect_pending_for_pane_for_testing(
    std::uint32_t pane_id) const noexcept {
    const SessionTab* pane = session_pane_for_testing(pane_id);
    return pane != nullptr && pane->tmux_auto_detect_pending;
}

std::string AppWindow::tmux_probe_pane_id_for_pane_for_testing(
    std::uint32_t pane_id) const {
    const SessionTab* pane = session_pane_for_testing(pane_id);
    if (pane == nullptr || !pane->tmux_probe_has_result) {
        return {};
    }
    return pane->tmux_probe_result.pane_id;
}

bool AppWindow::tmux_shell_assist_allowed_for_testing() const noexcept {
    const SessionTab* pane = FocusedSessionPane();
    return pane != nullptr && TmuxShellAssistAllowedForPane(*pane);
}

SessionTab* AppWindow::SplitPaneForTesting(std::uint32_t tab_id,
                                           std::uint32_t new_pane_id,
                                           SplitDirection direction,
                                           bool focus_new_pane) noexcept {
    if (tab_id == 0 || new_pane_id == 0 ||
        IsPaneIdInUse(new_pane_id)) {
        return nullptr;
    }
    SessionTab* primary = FindSessionTab(tab_id);
    if (primary == nullptr || primary->closing) {
        return nullptr;
    }
    TabPaneSet* set = EnsureTabPaneSet(primary);
    if (set == nullptr || set->group == nullptr) {
        return nullptr;
    }
    try {
        auto pane = std::make_unique<SessionTab>();
        pane->id = new_pane_id;
        pane->SetNotifyTarget(hwnd_);
        SessionTab* raw = pane.get();
        set->extra_panes.push_back(std::move(pane));
        if (!set->group->Split(direction, new_pane_id)) {
            set->extra_panes.pop_back();
            return nullptr;
        }
        if (!focus_new_pane) {
            set->group->SetFocus(primary->id);
        }
        // Re-letterbox immediately after a structural split so the active tab's
        // existing pane workers receive their new geometry right away.
        if (hwnd_ != nullptr) {
            try {
                UpdateLayout(hwnd_);
                SyncSessionGrid(hwnd_);
            } catch (...) {
                // Layout failure keeps the old grid until the next WM_SIZE.
            }
        }
        return raw;
    } catch (...) {
        return nullptr;
    }
}

bool AppWindow::AdoptSessionWorkerOnPaneForTesting(
    std::uint32_t pane_id,
    std::unique_ptr<session::SessionWorker> worker) noexcept {
    if (worker == nullptr) {
        return false;
    }
    SessionTab* pane = FindSessionPane(pane_id);
    if (pane == nullptr) {
        return false;
    }
    if (pane->worker != nullptr) {
        if (pane != active_tab_) {
            return false;
        }
        StopSessionBlocking();
    }
    pane->SetNotifyTarget(hwnd_);
    unsigned initial_columns =
        grid_layout_.valid && grid_layout_.columns != 0 ? grid_layout_.columns : 80;
    unsigned initial_rows =
        grid_layout_.valid && grid_layout_.rows != 0 ? grid_layout_.rows : 24;
    if (TabPaneSet* owner_set =
            FindTabPaneSet(PaneOwnerTabId(pane))) {
        if (owner_set->pane_layout.valid) {
            if (const PaneLayoutEntry* entry =
                    owner_set->pane_layout.Find(pane->id)) {
                if (entry->grid.valid && entry->grid.columns != 0 &&
                    entry->grid.rows != 0) {
                    initial_columns = entry->grid.columns;
                    initial_rows = entry->grid.rows;
                }
            }
        }
    }
    pane->worker = std::move(worker);
    pane->grid_columns = initial_columns;
    pane->grid_rows = initial_rows;
    pane->frame_gate = session::SessionFrameGate{};
    pane->frame_gate.Reset(pane->grid_columns, pane->grid_rows);
    pane->stop_pending = false;
    pane->close_after_stop = false;
    pane->input_enabled = true;
    pane->frame_apply_failed = false;
    pane->frame_error.clear();
    pane->input_failed = false;
    pane->last_state = session::SessionState::kIdle;
    pane->last_frame.reset();
    pane->read_only = false;
    pane->pending_input.clear();
    pane->pending_high_surrogate = 0;
    ClearTmuxProbeStateForPane(pane);
    if (pane == FocusedSessionPane()) {
        RefreshTmuxProbeScheduling(hwnd_, true);
    }
    if (pane == active_tab_) {
        ResetScrollState();
        UpdateMenuState(menu_);
        InvalidateStatusBar();
    }
    return true;
}

session::SessionObserver* AppWindow::pane_observer_for_testing(
    std::uint32_t pane_id) noexcept {
    return FindSessionPane(pane_id);
}

HWND AppWindow::pane_notify_target_for_testing(
    std::uint32_t pane_id) const noexcept {
    const SessionTab* pane = FindSessionPane(pane_id);
    return pane != nullptr ? pane->notify_target_for_testing() : nullptr;
}

std::size_t AppWindow::pane_count_for_tab_for_testing(
    std::uint32_t tab_id) const noexcept {
    if (const TabPaneSet* set = FindTabPaneSet(tab_id)) {
        if (set->group != nullptr) {
            return set->group->tree().pane_count();
        }
    }
    return FindSessionTab(tab_id) != nullptr ? 1 : 0;
}

std::uint32_t AppWindow::focused_pane_id_for_tab_for_testing(
    std::uint32_t tab_id) const noexcept {
    if (const TabPaneSet* set = FindTabPaneSet(tab_id)) {
        if (set->group != nullptr) {
            return set->group->tree().focused_pane_id();
        }
    }
    return FindSessionTab(tab_id) != nullptr ? tab_id : 0;
}

std::uint32_t AppWindow::pane_owner_tab_id_for_testing(
    std::uint32_t pane_id) const noexcept {
    return PaneOwnerTabIdForId(pane_id);
}

RECT AppWindow::pane_rect_for_testing(std::uint32_t tab_id,
                                      std::uint32_t pane_id) const noexcept {
    RECT rect{};
    const TabPaneSet* set = FindTabPaneSet(tab_id);
    if (set == nullptr || !set->pane_layout.valid) {
        return rect;
    }
    const PaneLayoutEntry* entry = set->pane_layout.Find(pane_id);
    return entry != nullptr ? entry->rect : rect;
}

render::GridLayout AppWindow::pane_grid_for_testing(
    std::uint32_t tab_id, std::uint32_t pane_id) const noexcept {
    const TabPaneSet* set = FindTabPaneSet(tab_id);
    if (set == nullptr || !set->pane_layout.valid) {
        return render::GridLayout{};
    }
    const PaneLayoutEntry* entry = set->pane_layout.Find(pane_id);
    return entry != nullptr ? entry->grid : render::GridLayout{};
}

std::size_t AppWindow::pane_divider_count_for_testing(
    std::uint32_t tab_id) const noexcept {
    const TabPaneSet* set = FindTabPaneSet(tab_id);
    if (set == nullptr || !set->pane_layout.valid) {
        return 0;
    }
    return set->pane_layout.dividers.size();
}

RECT AppWindow::pane_divider_rect_for_testing(std::uint32_t tab_id,
                                              std::size_t index) const noexcept {
    RECT rect{};
    const TabPaneSet* set = FindTabPaneSet(tab_id);
    if (set == nullptr || !set->pane_layout.valid ||
        index >= set->pane_layout.dividers.size()) {
        return rect;
    }
    return set->pane_layout.dividers[index];
}

std::uint32_t AppWindow::active_focused_pane_id_for_testing() const noexcept {
    return ActiveFocusedPaneId();
}

void AppWindow::set_pane_text_snapshot_for_testing(
    std::uint32_t pane_id, render::TextSnapshot snapshot) noexcept {
    SessionTab* pane = FindSessionPane(pane_id);
    if (pane == nullptr) {
        return;
    }
    pane->text_snapshot = std::move(snapshot);
    pane->has_screen_snapshot = false;
    pane->missing_glyph_prompt = false;
    if (hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void AppWindow::set_pane_missing_glyph_prompt_for_testing(
    std::uint32_t pane_id, bool prompt) noexcept {
    SessionTab* pane = FindSessionPane(pane_id);
    if (pane == nullptr) {
        return;
    }
    pane->missing_glyph_prompt = prompt;
    if (hwnd_ != nullptr) {
        InvalidateStatusBar();
    }
}

void AppWindow::set_pane_cursor_for_testing(std::uint32_t pane_id,
                                            unsigned row, unsigned col,
                                            bool visible, bool blink,
                                            std::uint8_t shape) noexcept {
    SessionTab* pane = FindSessionPane(pane_id);
    if (pane == nullptr) {
        return;
    }
    pane->cursor.row = row;
    pane->cursor.col = col;
    pane->cursor.visible = visible;
    pane->cursor.blink = blink;
    pane->cursor.shape = shape;
    cursor_blink_on_ = true;
    UpdateCursorBlink();
    if (hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void AppWindow::set_pane_selection_line_for_testing(
    std::uint32_t pane_id, std::uint64_t line_id, unsigned first_column,
    unsigned last_column) noexcept {
    SessionTab* pane = FindSessionPane(pane_id);
    if (pane == nullptr) {
        return;
    }
    pane->visible_line_ids.clear();
    pane->selection.Clear();
    pane->selection_alternate = false;
    if (line_id != 0) {
        pane->visible_line_ids.push_back(line_id);
        pane->selection.Begin(terminal::TextPoint{line_id, first_column});
        pane->selection.ExtendTo(terminal::TextPoint{line_id, last_column});
    }
    if (pane == FocusedSessionPane()) {
        RefreshSelectionSpans();
    }
    if (hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void AppWindow::set_pane_scroll_for_testing(std::uint32_t pane_id,
                                            int max_offset, int target_offset,
                                            bool alt_screen) noexcept {
    SessionTab* pane = FindSessionPane(pane_id);
    if (pane == nullptr) {
        return;
    }
    pane->scroll_max_offset = std::max(0, max_offset);
    pane->scroll_target_offset = std::max(0, target_offset);
    pane->alt_screen = alt_screen;
    pane->alternate_scroll = false;
    if (hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

app::ScrollbarGeometry AppWindow::scrollbar_geometry_for_pane_for_testing(
    std::uint32_t pane_id) const noexcept {
    const SessionTab* pane = FindSessionPane(pane_id);
    const render::GridLayout* grid = GridForPane(pane);
    if (pane == nullptr || grid == nullptr) {
        return {};
    }
    return ScrollbarGeometryForPane(*pane, *grid);
}
#endif

void AppWindow::SetFontSizePoints(float points) {
    const float clamped = std::clamp(
        points, render::kMinFontSizePoints, render::kMaxFontSizePoints);
    if (clamped == font_points_) {
        return;
    }

    // P1-08c: the composition anchor/layout is tied to cell metrics. Cancel
    // before rebuilding metrics so no old candidate box survives the reflow.
    CancelImeComposition();

    // P1-04d-1 fixed rebuild order: glyph indices/faces are style-specific but
    // the cache and grid are tied to the current font size, so clear before
    // recomputing metrics and reflowing the static sample.
    font_points_ = clamped;
    // P1-04d-2: font-size changes may change which faces cover a PUA cell.
    // P4-07 P3-3: every pane owns a glyph prompt, so clear them all.
    ClearAllPaneMissingGlyphPrompts();
    text_chain_.ClearGlyphCache();
    RebuildCellMetrics();
    if (hwnd_ != nullptr) {
        UpdateLayout(hwnd_);
        SyncSessionGrid(hwnd_);
        ClearActivePaneSelections();
        UpdateMenuState(menu_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    } else {
        ClearActivePaneSelections();
    }
}

void AppWindow::FormatStartupFontError() noexcept {
    const render::FontChainStatus& chain_status = text_chain_.status();
    const HRESULT error =
        chain_status.error == S_OK ? E_FAIL : chain_status.error;
    const unsigned long code = static_cast<unsigned long>(error);

    if (error == E_OUTOFMEMORY) {
        swprintf_s(
            startup_error_,
            std::size(startup_error_),
            L"sutty 无法启动：内存不足，无法初始化字体链（0x%08lX）。\n"
            L"请释放内存后重新启动。",
            code);
        return;
    }
    if (error == E_INVALIDARG) {
        swprintf_s(
            startup_error_,
            std::size(startup_error_),
            L"sutty 无法启动：字体链配置为空或无效（0x%08lX）。\n"
            L"请恢复默认字体设置后重新启动。",
            code);
        return;
    }
    if (!chain_status.metric_font_ready) {
        swprintf_s(
            startup_error_,
            std::size(startup_error_),
            L"sutty 无法启动：无法建立终端网格所需的等宽字体度量（0x%08lX）。\n"
            L"请安装 Consolas 或 Courier New，然后重新启动 sutty。",
            code);
        return;
    }

    swprintf_s(
        startup_error_,
        std::size(startup_error_),
        L"sutty 无法启动：字体链初始化失败（0x%08lX）。\n"
        L"请检查系统 DirectWrite 字体组件后重新启动。",
        code);
}

bool AppWindow::StartFailurePromptAllowed(HWND foreground) const noexcept {
#ifdef SUTTY_D2D_TEST_HOOKS
    if (suppress_modal_for_testing_) {
        return false;
    }
    if (force_start_failure_prompt_for_testing_) {
        return true;
    }
#endif
    return hwnd_ != nullptr && foreground == hwnd_;
}

void AppWindow::MaybePromptStartFailure(
    HWND hwnd,
    const session::SessionStatus& status) {
    if (status.end_reason != session::SessionEndReason::kStartFailed ||
        Session().start_failure_prompted) {
        return;
    }
    // Mark the one-shot before checking focus: a background start failure is
    // reported in the status bar only and must not pop later on activation.
    Session().start_failure_prompted = true;
    if (!StartFailurePromptAllowed(GetForegroundWindow())) {
        return;
    }

    std::wstring text;
    try {
        text = session::BuildStartFailureText(status);
    } catch (...) {
        // The one-shot flag is already consumed. Under allocation pressure,
        // skip the modal rather than unwind through the notification path.
        return;
    }
    if (text.empty()) {
        return;
    }
    ModalScope modal(&modal_depth_);
    MessageBoxW(hwnd, text.c_str(), L"sutty session", MB_OK | MB_ICONERROR);
}

// Appends the user-facing connection identity to the status line. RC-05-3:
// the caller passes the effective cwd (fresh tmux probe path, falling back to
// OSC 7 and finally "cwd not reported" when neither is available).
static void AppendSessionContext(wchar_t* buffer,
                          std::size_t size,
                          const SessionTab* tab,
                          const std::string& cwd_utf8) {
    if (buffer == nullptr || size == 0 || tab == nullptr ||
        tab->connection_host.empty()) {
        return;
    }
    std::wstring cwd;
    try {
        if (!cwd_utf8.empty()) {
            Utf8ToClipboardText(cwd_utf8, &cwd);
        }
    } catch (...) {
        cwd.clear();
    }
    const wchar_t* user_text =
        tab->connection_user.empty() ? L"-" : tab->connection_user.c_str();
    const wchar_t* cwd_text = cwd.empty() ? L"cwd not reported" : cwd.c_str();
    const std::size_t used = wcslen(buffer);
    // Reserve room for the optional tmux compatibility hint appended after
    // the connection context; when tmux mode is off the output is unchanged.
    if (used + 230 >= size) {
        return;
    }
    const wchar_t* separator = used == 0 ? L"" : L"  ";
    swprintf_s(buffer + used,
               size - used,
               L"%ls%.*ls@%.*ls:%hu  %.*ls",
               separator,
               24,
               user_text,
               48,
               tab->connection_host.c_str(),
               tab->connection_port,
               64,
               cwd_text);
}

void AppWindow::FormatStatusText(wchar_t* buffer, std::size_t size) const noexcept {
    if (buffer == nullptr || size == 0) {
        return;
    }
    buffer[0] = L'\0';
    const SessionTab* focused = FocusedSessionPane();
    const SessionTab& pane = focused != nullptr ? *focused : Session();
    const render::GridLayout* focused_grid = GridForPane(focused);
    const unsigned status_columns =
        focused_grid != nullptr && focused_grid->valid &&
                focused_grid->columns != 0
            ? focused_grid->columns
            : (pane.grid_columns != 0 ? pane.grid_columns : grid_layout_.columns);
    const unsigned status_rows =
        focused_grid != nullptr && focused_grid->valid &&
                focused_grid->rows != 0
            ? focused_grid->rows
            : (pane.grid_rows != 0 ? pane.grid_rows : grid_layout_.rows);
    if (!text_chain_.ready()) {
        // SUT-31 / ADR-016 §5: a missing font chain must not look ready. Keep
        // the HRESULT visible so the placeholder grid has an actionable cause.
        const render::FontChainStatus& chain_status = text_chain_.status();
        const HRESULT error =
            chain_status.error == S_OK ? E_FAIL : chain_status.error;
        swprintf_s(
            buffer,
            size,
            L"STATUS: font chain unavailable (0x%08lX)",
            static_cast<unsigned long>(error));
    } else if (!edit_status_.empty()) {
        if (swprintf_s(
                buffer,
                size,
                L"STATUS: %ls",
                edit_status_.c_str()) <= 0) {
            swprintf_s(buffer, size, L"STATUS: edit failed");
        }
    } else if (AnyActivePaneMissingGlyph()) {
        swprintf_s(
            buffer,
            size,
            L"STATUS: missing glyphs — install a Powerline font "
            L"(P2-08)  font=%.0fpt",
            static_cast<double>(font_points_));
    } else if (pane.worker != nullptr) {
        try {
            const session::SessionStatus status = pane.worker->status();
            const std::string effective_cwd = EffectiveCwdForPane(
                pane, status.current_directory, TmuxProbeNowMs());
            std::wstring end_text;
            try {
                end_text = session::BuildEndReasonText(
                    status, status_columns, status_rows);
            } catch (...) {
                // FormatStatusText is noexcept and runs inside WM_PAINT; an
                // allocation failure must degrade to the fallback line rather
                // than terminate the process.
                end_text.clear();
            }
            const wchar_t* state_name = session::SessionStateName(status.state);
            if (!end_text.empty()) {
                // P1-09a-2: terminal reasons own the status bar; the text is
                // built from structured fields only and never from detail.
                if (pane.alt_screen && !pane.tmux_compat_enabled) {
                    // P1-09a-3: without tmux compatibility mode, selection/copy
                    // stay unavailable on the alternate screen even after a
                    // read-only disconnect.
                    swprintf_s(buffer, size,
                               L"%ls  copy unavailable on alt screen",
                               end_text.c_str());
                } else {
                    swprintf_s(buffer, size, L"%ls", end_text.c_str());
                }
            } else if (status.state == session::SessionState::kReconnecting) {
                const unsigned attempt =
                    status.reconnect_attempt == 0
                        ? 1u
                        : static_cast<unsigned>(status.reconnect_attempt);
                const unsigned max_attempts =
                    status.reconnect_max_attempts == 0
                        ? 5u
                        : static_cast<unsigned>(status.reconnect_max_attempts);
                swprintf_s(buffer, size,
                           L"STATUS: connection lost — reconnecting %u/%u",
                           attempt, max_attempts);
                AppendSessionContext(
                    buffer, size, &pane, effective_cwd);
            } else if (status.state == session::SessionState::kDisconnected) {
                swprintf_s(
                    buffer,
                    size,
                    L"STATUS: connection lost — auto reconnect stopped; "
                    L"Session > Reconnect");
                AppendSessionContext(
                    buffer, size, &pane, effective_cwd);
            } else if (status.state == session::SessionState::kFailed) {
                // A failed state without a recognized reason must still avoid
                // leaking error.detail.
                swprintf_s(
                    buffer,
                    size,
                    L"STATUS: session failed  grid=%ux%u  %ls",
                    status_columns,
                    status_rows,
                    session::SessionErrorCodeName(status.error.code));
            } else if (pane.frame_apply_failed) {
                swprintf_s(
                    buffer,
                    size,
                    L"STATUS: session %ls  grid=%ux%u  frame rejected",
                    state_name,
                    status_columns,
                    status_rows);
                AppendSessionContext(
                    buffer, size, &pane, effective_cwd);
            } else if (pane.input_failed) {
                swprintf_s(
                    buffer,
                    size,
                    L"STATUS: session %ls  grid=%ux%u  input retry pending",
                    state_name,
                    status_columns,
                    status_rows);
                AppendSessionContext(
                    buffer, size, &pane, effective_cwd);
            } else {
                // Normal running state: keep the bar quiet and show only the
                // connection identity and remote working directory. Technical
                // state/font telemetry is reserved for failure branches above.
                AppendSessionContext(
                    buffer, size, &pane, effective_cwd);
                AppendTmuxCompatStatus(buffer, size);
            }
        } catch (...) {
            swprintf_s(buffer, size, L"STATUS: session state unavailable");
        }
    } else {
        // Idle startup has no actionable status; leave the bar empty instead
        // of repeating "STATUS: ready / grid / font" noise.
        buffer[0] = L'\0';
    }
}

std::wstring AppWindow::BuildStatusText() const {
    wchar_t status_text[512] = L"";
    FormatStatusText(status_text, std::size(status_text));
    return status_text;
}

void AppWindow::SyncRendererSize(HWND hwnd) {
    RECT client{};
    if (GetClientRect(hwnd, &client) == FALSE) {
        return;
    }

    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    if (width <= 0 || height <= 0) {
        renderer_.DiscardTarget();
        return;
    }

    renderer_.Resize(static_cast<unsigned>(width), static_cast<unsigned>(height));
}

void AppWindow::ApplyMinimumSize(HWND hwnd, MINMAXINFO* info) const {
    if (info == nullptr) {
        return;
    }

    RECT rect{0, 0, shell_metrics_.minimum_client_width, shell_metrics_.minimum_client_height};
    const BOOL has_menu = GetMenu(hwnd) != nullptr;
    if (AdjustWindowRectEx(&rect, kWindowStyle, has_menu, 0) == FALSE) {
        return;
    }

    info->ptMinTrackSize.x = rect.right - rect.left;
    info->ptMinTrackSize.y = rect.bottom - rect.top;
}

bool AppWindow::RefreshHighContrast() {
    HIGHCONTRASTW high_contrast{};
    high_contrast.cbSize = sizeof(high_contrast);
    const bool enabled =
        SystemParametersInfoW(
            SPI_GETHIGHCONTRAST, sizeof(high_contrast), &high_contrast, 0) != FALSE &&
        (high_contrast.dwFlags & HCF_HIGHCONTRASTON) != 0;
    if (enabled == high_contrast_) {
        // Keep the process-wide paint flag in sync even when this window's
        // cached value already matches (for example after a test seam).
        g_high_contrast = enabled;
        return false;
    }
    high_contrast_ = enabled;
    g_high_contrast = enabled;
    return true;
}

#ifdef SUTTY_D2D_TEST_HOOKS
bool AppWindow::high_contrast_enabled_for_testing() const noexcept {
    return high_contrast_;
}

void AppWindow::set_high_contrast_for_testing(bool enabled) noexcept {
    high_contrast_ = enabled;
    g_high_contrast = enabled;
    if (hwnd_ != nullptr) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

COLORREF AppWindow::high_contrast_canvas_for_testing() const noexcept {
    return HighContrastColor(kCanvasColor);
}

COLORREF AppWindow::high_contrast_default_ink_for_testing() const noexcept {
    return HighContrastColor(kDefaultForegroundColor);
}

COLORREF AppWindow::high_contrast_tab_for_testing() const noexcept {
    return HighContrastColor(kTabActiveColor);
}

COLORREF AppWindow::high_contrast_status_for_testing() const noexcept {
    return HighContrastColor(kStatusBarColor);
}
#endif

bool AppWindow::RefreshDpi(HWND hwnd) {
    const win32::DpiMetrics updated = win32::DpiMetrics::QuerySystem();
    if (updated.dpi_x == dpi_.dpi_x && updated.dpi_y == dpi_.dpi_y) {
        return false;
    }

    // P1-08c: DPI changes rebuild cell metrics/grid; cancel before the old
    // composition anchor and candidate point become stale.
    CancelImeComposition();

    const win32::DpiMetrics previous_dpi = dpi_;
    const ShellMetrics previous_shell = shell_metrics_;
    try {
        dpi_ = updated;
        shell_metrics_ = ComputeShellMetrics(dpi_);
        RebuildTextFont();
        RebuildCellMetrics();
    } catch (...) {
        // CAND-02: a font-family copy can fail while rebuilding the GDI font.
        // Restore the old DPI/shell metrics and rebuild the old handles so the
        // window never stays on a new DPI with a null/partial font.
        dpi_ = previous_dpi;
        shell_metrics_ = previous_shell;
        try {
            RebuildTextFont();
            RebuildCellMetrics();
        } catch (...) {
        }
        throw;
    }
    // P4-07 P3-3: DPI changes alter glyph rasterisation for every pane; clear
    // all per-pane prompt flags before the layout/repaint recomputes them.
    ClearAllPaneMissingGlyphPrompts();

    if (hwnd == nullptr || IsIconic(hwnd) != FALSE) {
        return true;
    }

    // SUT-26: one settings change must trigger one layout pass. When the
    // DPI-implied outer size differs, SetWindowPos sends WM_SIZE synchronously
    // and the WM_SIZE handler already lays out, resizes the renderer and
    // invalidates. Only when the size does not change do we do that work here;
    // on SetWindowPos failure we fall back to the same explicit path.
    const auto layout_here = [this, hwnd]() {
        UpdateLayout(hwnd);
        SyncRendererSize(hwnd);
        SyncSessionGrid(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    };

    RECT client{};
    if (GetClientRect(hwnd, &client) == FALSE) {
        layout_here();
        return true;
    }

    const int client_width = client.right - client.left;
    const int client_height = client.bottom - client.top;
    const int target_width = std::max(client_width, shell_metrics_.minimum_client_width);
    const int target_height = std::max(client_height, shell_metrics_.minimum_client_height);
    if (target_width <= 0 || target_height <= 0) {
        layout_here();
        return true;
    }

    RECT window_rect{0, 0, target_width, target_height};
    const BOOL has_menu = GetMenu(hwnd) != nullptr;
    if (AdjustWindowRectEx(&window_rect, kWindowStyle, has_menu, 0) == FALSE) {
        layout_here();
        return true;
    }
    if (window_rect.right <= window_rect.left || window_rect.bottom <= window_rect.top) {
        layout_here();
        return true;
    }

    RECT current{};
    if (GetWindowRect(hwnd, &current) == FALSE) {
        // R8: without a comparable outer rect we cannot tell whether
        // SetWindowPos would send WM_SIZE, so lay out explicitly instead of
        // risking a DPI change with no layout pass.
        layout_here();
        return true;
    }

    const int current_width = current.right - current.left;
    const int current_height = current.bottom - current.top;
    if (current_width == window_rect.right - window_rect.left &&
        current_height == window_rect.bottom - window_rect.top) {
        layout_here();
        return true;
    }

    if (SetWindowPos(
            hwnd,
            nullptr,
            0,
            0,
            window_rect.right - window_rect.left,
            window_rect.bottom - window_rect.top,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) == FALSE) {
        layout_here();
    }
    return true;
}

void AppWindow::RecoverD2D(HWND hwnd) {
    if (hwnd == nullptr || !d2d_enabled_) {
        return;
    }
    if (renderer_.state() != render::RendererState::kUnavailable) {
        return;
    }

    RECT client{};
    if (GetClientRect(hwnd, &client) == FALSE) {
        return;
    }
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    if (width <= 0 || height <= 0) {
        return;
    }

    if (renderer_.TryRecover(
            hwnd, static_cast<unsigned>(width), static_cast<unsigned>(height))) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

bool AppWindow::MenuCommandEnabled(CommandId command) const noexcept {
    switch (command) {
    case CommandId::kEditCopy:
        // P1-07b-4: Copy is enabled only for a live selection. The worker and
        // clipboard may still fail at invocation time; those paths retain the
        // selection and surface a safe status message.
        {
            const SessionTab* focused = FocusedSessionPane();
            return focused != nullptr && focused->selection.HasSelection();
        }
    case CommandId::kEditPaste:
        // P1-07c-2: Paste follows the same live-input gate as WM_CHAR. A
        // stopping/stopped session must not read the clipboard or enqueue.
        return SessionInputAllowed();
    case CommandId::kEditFind:
        // P4-07 P4-2: search follows the focused pane and keeps the P3-01d
        // primary-screen-only gate for that pane.
        {
            const SessionTab* pane = FocusedSessionPane();
            return pane != nullptr && pane->worker != nullptr &&
                   !pane->stop_pending && !pane->alt_screen;
        }
    case CommandId::kEditToggleAutoSuggest:
        return true;
    case CommandId::kViewAlternateScrollWheel:
        return true;
    case CommandId::kEditShowSuggestions:
        return FocusedSessionPane() != nullptr;
    case CommandId::kFileNewSession:
        // P2-06c-1: menu entries share the same live-worker gate as + and the
        // tab context menu. BuildMenu runs before hwnd_ exists; WM_INITMENUPOPUP
        // refreshes the item once the window is live.
        return CanStartNewSession();
    case CommandId::kSessionSplitRight:
        // Accelerators bypass the grayed menu state; re-check the directional
        // 2x2 model gate so a third column/row is ignored without a dialog.
        return CanSplitActivePane(SplitDirection::kRight);
    case CommandId::kSessionSplitDown:
        return CanSplitActivePane(SplitDirection::kBottom);
    case CommandId::kSessionDuplicateNewTab:
        return CanDuplicateConnection();
    case CommandId::kSessionDuplicateSplitRight:
        return CanDuplicateConnectionSplit(SplitDirection::kRight);
    case CommandId::kSessionDuplicateSplitDown:
        return CanDuplicateConnectionSplit(SplitDirection::kBottom);
    case CommandId::kSessionTogglePaneMaximize:
        return CanTogglePaneMaximize();
    case CommandId::kSessionClosePane:
        return CanCloseActivePane();
    case CommandId::kSessionTmuxCompat:
        // RC-05-2: a per-pane toggle, available while the focused pane's
        // worker is running; the check mark is refreshed by UpdateMenuState.
        return CanToggleTmuxCompatForFocusedPane();
    case CommandId::kSessionReconnect:
        // P2-07d / P4-07 P4-2: manual reconnect applies to the focused pane
        // and is valid only after automatic backoff has exhausted.
        {
            const SessionTab* pane = FocusedSessionPane();
            if (pane == nullptr || pane->worker == nullptr ||
                pane->stop_pending) {
                return false;
            }
            try {
                return pane->worker->status().state ==
                       session::SessionState::kDisconnected;
            } catch (...) {
                return false;
            }
        }
    case CommandId::kViewIncreaseFont:
        return font_points_ < render::kMaxFontSizePoints;
    case CommandId::kViewDecreaseFont:
        return font_points_ > render::kMinFontSizePoints;
    case CommandId::kSessionDisconnect:
        {
            const SessionTab* pane = FocusedSessionPane();
            if (pane == nullptr || pane->worker == nullptr ||
                pane->stop_pending) {
                return false;
            }
            try {
                return !IsTerminalSessionState(pane->worker->status().state);
            } catch (...) {
                return false;
            }
        }
    default:
        return IsCommandEnabled(command);
    }
}

HMENU AppWindow::BuildMenu() {
    HMENU root = CreateMenu();
    if (root == nullptr) {
        return nullptr;
    }

    for (std::size_t menu_index = 0; menu_index < kMenuCount; ++menu_index) {
        const MenuSpec& spec = kMenus[menu_index];
        HMENU popup = CreatePopupMenu();
        if (popup == nullptr) {
            DestroyMenu(root);
            return nullptr;
        }

        for (std::size_t command_index = 0; command_index < spec.command_count; ++command_index) {
            const CommandSpec& command = spec.commands[command_index];
            if (command.separator_before) {
                if (AppendMenuW(popup, MF_SEPARATOR, 0, nullptr) == FALSE) {
                    DestroyMenu(popup);
                    DestroyMenu(root);
                    return nullptr;
                }
            }
            UINT flags =
                MF_STRING | (MenuCommandEnabled(command.id) ? MF_ENABLED : MF_GRAYED);
            if (command.id == CommandId::kSessionTmuxCompat &&
                TmuxCompatCheckedForFocusedPane()) {
                flags |= MF_CHECKED;
            }
            if (command.id == CommandId::kEditToggleAutoSuggest &&
                history_popup_auto_show_) {
                flags |= MF_CHECKED;
            }
            if (command.id == CommandId::kViewAlternateScrollWheel &&
                alternate_scroll_wheel_enabled_) {
                flags |= MF_CHECKED;
            }
            if (command.id == CommandId::kSessionTogglePaneMaximize &&
                ActivePaneIsMaximized()) {
                flags |= MF_CHECKED;
            }
            const std::wstring menu_text = CommandMenuText(command);
            if (AppendMenuW(
                    popup,
                    flags,
                    static_cast<UINT>(command.id),
                    menu_text.c_str()) == FALSE) {
                DestroyMenu(popup);
                DestroyMenu(root);
                return nullptr;
            }
        }

        if (AppendMenuW(
                root,
                MF_POPUP | MF_STRING,
                reinterpret_cast<UINT_PTR>(popup),
                spec.label) == FALSE) {
            DestroyMenu(popup);
            DestroyMenu(root);
            return nullptr;
        }
    }

    return root;
}

void AppWindow::UpdateMenuState(HMENU menu) {
    if (menu == nullptr) {
        return;
    }

    for (std::size_t menu_index = 0; menu_index < kMenuCount; ++menu_index) {
        const MenuSpec& spec = kMenus[menu_index];
        for (std::size_t command_index = 0; command_index < spec.command_count; ++command_index) {
            const CommandSpec& command = spec.commands[command_index];
            const UINT flags =
                MF_BYCOMMAND | (MenuCommandEnabled(command.id) ? MF_ENABLED : MF_GRAYED);
            EnableMenuItem(menu, static_cast<UINT>(command.id), flags);
            if (command.id == CommandId::kSessionTmuxCompat) {
                CheckMenuItem(menu, static_cast<UINT>(command.id),
                              static_cast<UINT>(
                                  MF_BYCOMMAND |
                                  (TmuxCompatCheckedForFocusedPane()
                                       ? MF_CHECKED
                                       : MF_UNCHECKED)));
            }
            if (command.id == CommandId::kEditToggleAutoSuggest) {
                CheckMenuItem(menu, static_cast<UINT>(command.id),
                              static_cast<UINT>(
                                  MF_BYCOMMAND |
                                  (history_popup_auto_show_ ? MF_CHECKED
                                                            : MF_UNCHECKED)));
            }
            if (command.id == CommandId::kViewAlternateScrollWheel) {
                CheckMenuItem(menu, static_cast<UINT>(command.id),
                              static_cast<UINT>(
                                  MF_BYCOMMAND |
                                  (alternate_scroll_wheel_enabled_
                                       ? MF_CHECKED
                                       : MF_UNCHECKED)));
            }
            if (command.id == CommandId::kSessionTogglePaneMaximize) {
                CheckMenuItem(menu, static_cast<UINT>(command.id),
                              static_cast<UINT>(
                                  MF_BYCOMMAND |
                                  (ActivePaneIsMaximized()
                                       ? MF_CHECKED
                                       : MF_UNCHECKED)));
            }
        }
    }
}

void AppWindow::HandleCommand(HWND hwnd, WPARAM wparam) {
    const UINT notification = HIWORD(wparam);
    if (notification > 1) {
        return;
    }
    const CommandId command = static_cast<CommandId>(LOWORD(wparam));
    if (modal_depth_ > 0 &&
        (command == CommandId::kSessionSplitRight ||
         command == CommandId::kSessionSplitDown ||
         command == CommandId::kSessionClosePane ||
         command == CommandId::kSessionTmuxCompat ||
         command == CommandId::kSessionDuplicateNewTab ||
         command == CommandId::kSessionDuplicateSplitRight ||
         command == CommandId::kSessionDuplicateSplitDown ||
         command == CommandId::kSessionTogglePaneMaximize)) {
        // Modal dialogs (connection, host-key, about/help) suppress pane
        // commands even if a queued accelerator/menu message arrives.
        return;
    }

    // P1-08d-1: menu commands and accelerators are user intent. Cancel the
    // current composition before dispatching a command that may change focus,
    // font metrics, or the session lifecycle.
    CancelImeComposition();

    switch (command) {
    case CommandId::kEditCopy:
        CopySelectionToClipboard();
        break;
    case CommandId::kEditPaste:
        PasteFromClipboard();
        break;
    case CommandId::kEditFind:
        OpenSearch(hwnd);
        break;
    case CommandId::kEditToggleAutoSuggest:
        ToggleHistoryPopupAutoShow();
        break;
    case CommandId::kViewAlternateScrollWheel:
        ToggleAlternateScrollWheel();
        break;
    case CommandId::kEditShowSuggestions:
        ShowCommandSuggestionsForFocusedPane();
        break;
    case CommandId::kFileNewSession:
        // Accelerators bypass the grayed menu state. Re-check the live-worker
        // capacity before opening the connection dialog.
        if (!CanStartNewSession()) {
            SetEditStatus(L"当前无法新建会话");
            InvalidateStatusBar();
            break;
        }
        // P4-07 P4-2: collect connection info first; cancel or failure leaves
        // existing tabs and focus untouched.
        StartNewSessionFromDialog();
        break;
    case CommandId::kFileExit:
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        break;
    case CommandId::kSessionSplitRight:
        // Accelerators bypass the grayed menu state; re-check the model gate
        // so the 4-pane limit ignores the command without a dialog or toast.
        if (CanSplitActivePane(SplitDirection::kRight)) {
            StartSplitPaneFromDialog(SplitDirection::kRight);
        }
        break;
    case CommandId::kSessionSplitDown:
        if (CanSplitActivePane(SplitDirection::kBottom)) {
            StartSplitPaneFromDialog(SplitDirection::kBottom);
        }
        break;
    case CommandId::kSessionDuplicateNewTab:
        if (!CanStartNewSession()) {
            SetEditStatus(kLiveSessionCapacityStatus);
            InvalidateStatusBar();
        } else if (CanDuplicateConnection()) {
            DuplicateFocusedConnectionNewTab();
        } else {
            SetEditStatus(L"当前无法复制连接");
            InvalidateStatusBar();
        }
        break;
    case CommandId::kSessionDuplicateSplitRight:
        if (CanDuplicateConnectionSplit(SplitDirection::kRight)) {
            DuplicateFocusedConnectionSplit(SplitDirection::kRight);
        } else if (LiveSessionCount() >= session::kMaxLiveSessions) {
            SetEditStatus(kLiveSessionCapacityStatus);
            InvalidateStatusBar();
        }
        break;
    case CommandId::kSessionDuplicateSplitDown:
        if (CanDuplicateConnectionSplit(SplitDirection::kBottom)) {
            DuplicateFocusedConnectionSplit(SplitDirection::kBottom);
        } else if (LiveSessionCount() >= session::kMaxLiveSessions) {
            SetEditStatus(kLiveSessionCapacityStatus);
            InvalidateStatusBar();
        }
        break;
    case CommandId::kSessionTogglePaneMaximize:
        (void)TogglePaneMaximize();
        break;
    case CommandId::kSessionClosePane:
        if (CanCloseActivePane()) {
            CloseFocusedPane();
        }
        break;
    case CommandId::kSessionTmuxCompat:
        ToggleTmuxCompatForFocusedPane(hwnd);
        break;
    case CommandId::kViewIncreaseFont:
        SetFontSizePoints(font_points_ + render::kFontSizeStepPoints);
        break;
    case CommandId::kViewDecreaseFont:
        SetFontSizePoints(font_points_ - render::kFontSizeStepPoints);
        break;
    case CommandId::kViewResetFont:
        SetFontSizePoints(render::kDefaultFontSizePoints);
        break;
    case CommandId::kSessionReconnect: {
        SessionTab* pane = FocusedSessionPane();
        bool requested = false;
        try {
            if (pane != nullptr && pane->worker != nullptr &&
                !pane->stop_pending) {
                requested = pane->worker->RequestReconnect();
            }
        } catch (...) {
            requested = false;
        }
        if (!requested) {
            SetEditStatus(L"当前会话无法重新连接");
            InvalidateStatusBar();
        } else {
            UpdateMenuState(menu_);
            InvalidateStatusBar();
            if (hwnd != nullptr) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        break;
    }
    case CommandId::kSessionDisconnect:
        BeginSessionStop(hwnd, false);
        break;
    case CommandId::kHelpAbout:
        ShowAbout(hwnd);
        break;
    case CommandId::kHelpTopics:
        ShowHelp(hwnd);
        break;
    default:
        break;
    }
}

void AppWindow::ShowAbout(HWND hwnd) {
    if (hwnd == nullptr || IsIconic(hwnd) != FALSE || modal_depth_ > 0) {
        return;
    }
    ModalScope modal(&modal_depth_);

    const std::wstring body = BuildAboutBody();
    const std::wstring summary =
        BuildAboutSummaryText(QueryOsVersion(), InfoDialogDpi(hwnd));

    InfoDialogOptions options;
    options.title = kAboutDialogTitle;
    options.body = body.c_str();
    options.copy_text = summary.c_str();
    options.clipboard = clipboard_.get();
    options.width_dlu = 300;
    options.height_dlu = 215;
    ShowInfoDialog(hwnd, options);
}

void AppWindow::ShowHelp(HWND hwnd) {
    if (hwnd == nullptr || IsIconic(hwnd) != FALSE || modal_depth_ > 0) {
        return;
    }
    ModalScope modal(&modal_depth_);

    const std::wstring body = BuildHelpBody();
    InfoDialogOptions options;
    options.title = kHelpDialogTitle;
    options.body = body.c_str();
    options.clipboard = nullptr;
    options.width_dlu = 300;
    options.height_dlu = 295;
    ShowInfoDialog(hwnd, options);
}

void AppWindow::SchedulePaintRetry(HWND hwnd) {
    if (hwnd == nullptr) {
        return;
    }

    ++paint_retry_count_;
    if (paint_retry_count_ <= 1) {
        // Preserve the existing transient-failure behavior: one immediate
        // retry so a single allocation hiccup is invisible.
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    if (paint_retry_timer_active_) {
        return;
    }

    paint_retry_delay_ms_ = PaintRetryDelayFor(paint_retry_count_);
    if (SetTimer(hwnd, kPaintRetryTimerId, paint_retry_delay_ms_, nullptr) != 0) {
        paint_retry_timer_active_ = true;
        return;
    }

    // SetTimer failure is exceptional; keep the body retrying rather than
    // silently parking the window. The next paint will attempt again.
    paint_retry_delay_ms_ = 0;
    InvalidateRect(hwnd, nullptr, FALSE);
}

void AppWindow::ResetPaintRetry(HWND hwnd) noexcept {
    if (paint_retry_timer_active_ && hwnd != nullptr) {
        KillTimer(hwnd, kPaintRetryTimerId);
    }
    paint_retry_timer_active_ = false;
    paint_retry_count_ = 0;
    paint_retry_delay_ms_ = 0;
}

void AppWindow::OnPaint(HWND hwnd) {
    if (!session_drain_timer_active_) {
        PollSessionMailbox(hwnd);
        if (hwnd == nullptr || IsWindow(hwnd) == FALSE) {
            return;
        }
    }
    PAINTSTRUCT paint{};
    HDC dc = BeginPaint(hwnd, &paint);
    if (dc == nullptr) {
        return;
    }
    PaintScope paint_scope(hwnd, &paint);

#ifdef SUTTY_D2D_TEST_HOOKS
    LARGE_INTEGER perf_frequency{};
    QueryPerformanceFrequency(&perf_frequency);
    const auto now_ms = [&perf_frequency]() -> double {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        if (perf_frequency.QuadPart <= 0) {
            return 0.0;
        }
        return static_cast<double>(counter.QuadPart) * 1000.0 /
               static_cast<double>(perf_frequency.QuadPart);
    };
    const double paint_started_ms = now_ms();
    PaintPhaseBreakdown phase_breakdown;
#endif

    RECT client{};
    if (GetClientRect(hwnd, &client) != FALSE && !layout_.valid) {
        UpdateLayout(hwnd);
    }

    bool d2d_painted = false;
    bool retry = false;
    bool gdi_painted = false;
    if (layout_.valid && d2d_enabled_ && renderer_.state() != render::RendererState::kUnavailable) {
        if (!renderer_.ready() && renderer_.state() == render::RendererState::kNoTarget) {
            SyncRendererSize(hwnd);
        }

        if (renderer_.ready() && renderer_.BeginFrame()) {
            D2DFrameScope frame_scope(renderer_);
#ifdef SUTTY_D2D_TEST_HOOKS
            double phase_start_ms = now_ms();
#endif
            PaintD2DShell();
#ifdef SUTTY_D2D_TEST_HOOKS
            phase_breakdown.shell_ms = now_ms() - phase_start_ms;
            phase_start_ms = now_ms();
#endif
            PaneRenderView pane_views[kMaxPanesPerTab]{};
            const unsigned pane_view_count =
                CollectActivePaneViews(pane_views, kMaxPanesPerTab);
            const bool clip_panes = pane_view_count > 1;
            bool all_text_ok = true;
            bool all_composition_ok = true;
            bool all_cursor_ok = true;
#ifdef SUTTY_D2D_TEST_HOOKS
            const auto mark_phase = [&](double* total) {
                const double now = now_ms();
                *total += now - phase_start_ms;
                phase_start_ms = now;
            };
#endif
            for (unsigned view_index = 0; view_index < pane_view_count;
                 ++view_index) {
                PaneRenderView& view = pane_views[view_index];
                const bool clipped =
                    clip_panes && view.clip.right > view.clip.left &&
                    view.clip.bottom > view.clip.top &&
                    renderer_.PushClip(ToD2DRect(view.clip));

                render::TextRunBuildResult text_build;
                bool text_built = false;
                bool text_ok = true;
                if (view.pane != nullptr && view.grid != nullptr &&
                    view.grid->valid) {
                    text_ok = PrepareD2DText(*view.pane, *view.grid,
                                             &text_build, &text_built);
                }
                all_text_ok = all_text_ok && text_ok;
#ifdef SUTTY_D2D_TEST_HOOKS
                mark_phase(&phase_breakdown.text_build_ms);
                phase_breakdown.text_runs +=
                    static_cast<unsigned>(text_build.runs.size());
                phase_breakdown.text_backgrounds +=
                    static_cast<unsigned>(text_build.backgrounds.size());
                phase_breakdown.text_decorations +=
                    static_cast<unsigned>(text_build.decorations.size());
                phase_breakdown.text_tofu_boxes +=
                    static_cast<unsigned>(text_build.tofu_boxes.size());
                phase_breakdown.text_blank_cells += text_build.blank_cells;
                phase_breakdown.text_non_blank_cells += text_build.non_blank_cells;
                for (const render::TextRun& run : text_build.runs) {
                    phase_breakdown.text_glyphs +=
                        static_cast<unsigned>(run.glyph_indices.size());
                    phase_breakdown.brush_binds +=
                        run.synthetic_bold ? 2u : 1u;
                }
                phase_breakdown.brush_binds +=
                    static_cast<unsigned>(text_build.backgrounds.size()) +
                    static_cast<unsigned>(text_build.decorations.size()) +
                    static_cast<unsigned>(text_build.tofu_boxes.size());
#endif
                // Cell backgrounds sit above the canvas but below selection and
                // search overlays; the glyph layer then paints on top of both.
                if (text_built) {
                    PaintD2DBackgrounds(text_build);
                }
#ifdef SUTTY_D2D_TEST_HOOKS
                mark_phase(&phase_breakdown.background_ms);
#endif
                if (view.pane != nullptr && view.grid != nullptr &&
                    view.grid->valid) {
                    if (view.focused) {
                        PaintD2DSelection(*view.grid, selection_spans_);
                    } else if (view.pane->selection.HasSelection()) {
                        try {
                            const std::vector<SelectionSpan> spans =
                                BuildSelectionSpansForPane(*view.pane,
                                                           *view.grid);
                            PaintD2DSelection(*view.grid, spans);
                        } catch (...) {
                            // Overlay failure must not hide terminal glyphs.
                        }
                    }
                    if (search_visible_ && view.pane != nullptr &&
                        (search_pane_id_ == 0
                             ? view.primary
                             : view.pane->id == search_pane_id_)) {
                        PaintD2DSearch(*view.grid, search_spans_);
                    }
                }
#ifdef SUTTY_D2D_TEST_HOOKS
                mark_phase(&phase_breakdown.overlay_ms);
#endif
                if (text_built) {
                    DrawD2DTextBuild(text_build);
                }
#ifdef SUTTY_D2D_TEST_HOOKS
                mark_phase(&phase_breakdown.text_draw_ms);
#endif
                if (view.focused && view.grid != nullptr && view.grid->valid) {
                    const bool composition_ok =
                        PaintD2DComposition(*view.grid);
                    all_composition_ok =
                        all_composition_ok && composition_ok;
                }
#ifdef SUTTY_D2D_TEST_HOOKS
                mark_phase(&phase_breakdown.composition_ms);
#endif
                if (view.focused && view.pane != nullptr &&
                    view.grid != nullptr && view.grid->valid) {
                    const bool cursor_ok =
                        PaintD2DCursor(*view.pane, *view.grid);
                    all_cursor_ok = all_cursor_ok && cursor_ok;
                }
#ifdef SUTTY_D2D_TEST_HOOKS
                mark_phase(&phase_breakdown.cursor_ms);
#endif
                if (view.pane != nullptr && view.grid != nullptr &&
                    view.grid->valid) {
                    PaintD2DScrollbar(*view.pane, *view.grid);
                }
#ifdef SUTTY_D2D_TEST_HOOKS
                mark_phase(&phase_breakdown.scrollbar_ms);
#endif
                if (clipped) {
                    renderer_.PopClip();
                }
            }
            PaintD2DHistoryPopup();
            const render::FrameResult result = frame_scope.End();
#ifdef SUTTY_D2D_TEST_HOOKS
            phase_breakdown.present_ms = now_ms() - phase_start_ms;
#endif
            if (result == render::FrameResult::kOk) {
                d2d_painted = true;
                if (!all_text_ok || !all_composition_ok || !all_cursor_ok) {
                    // The frame is still presented; keep the damage dirty and
                    // ask for one more paint so a transient allocation failure
                    // cannot leave the body permanently blank.
                    grid_damage_.MarkAll();
                    retry = true;
                } else {
                    grid_damage_.Clear();
                }
                // SUT-37: a plain GetDC has the full client clip, unlike the
                // BeginPaint DC whose clip is the update region. Using it
                // avoids relying on GDI clip-region reset semantics on Win7.
#ifdef SUTTY_D2D_TEST_HOOKS
                const double text_start_ms = now_ms();
#endif
                HDC text_dc = GetDC(hwnd);
                if (text_dc != nullptr) {
                    PaintText(text_dc);
                    ReleaseDC(hwnd, text_dc);
                } else {
                    PaintText(dc);
                }
#ifdef SUTTY_D2D_TEST_HOOKS
                phase_breakdown.gdi_text_ms = now_ms() - text_start_ms;
#endif
            } else if (result == render::FrameResult::kRetry) {
                grid_damage_.MarkAll();
                retry = true;
            }
        }
    }

    if (!d2d_painted && !retry) {
#ifdef SUTTY_D2D_TEST_HOOKS
        const double fallback_start_ms = now_ms();
#endif
        PaintGdiShell(dc, client);
        const bool gdi_panes_ok = PaintGdiGrid(dc);
        PaintGdiHistoryPopupBackground(dc);
        PaintText(dc);
        if (gdi_panes_ok) {
            grid_damage_.Clear();
            gdi_painted = true;
        } else {
            // AUD-89: a pane skipped because SaveDC/IntersectClipRect failed
            // is blank this frame; keep damage dirty and retry instead of
            // reporting a successful paint.
            grid_damage_.MarkAll();
            retry = true;
        }
#ifdef SUTTY_D2D_TEST_HOOKS
        phase_breakdown.fallback_ms = now_ms() - fallback_start_ms;
#endif
    }

#ifdef SUTTY_D2D_TEST_HOOKS
    phase_breakdown.total_ms = now_ms() - paint_started_ms;
    last_paint_phase_breakdown_ = phase_breakdown;
#endif
    paint_scope.End();

    if (retry) {
        SchedulePaintRetry(hwnd);
    } else if (d2d_painted || gdi_painted) {
        ResetPaintRetry(hwnd);
    }
}

void AppWindow::PaintD2DShell() {
    RECT client{};
    if (GetClientRect(hwnd_, &client) == FALSE || !layout_.valid) {
        return;
    }

    FillD2DRectColor(renderer_, client, kBackgroundColor);
    FillD2DRectColor(renderer_, layout_.canvas, kCanvasColor);
    if (const PaneLayout* pane_layout = ActivePaneLayout()) {
        for (const RECT& divider : pane_layout->dividers) {
            if (divider.right > divider.left && divider.bottom > divider.top) {
                FillD2DRectColor(renderer_, divider, kDividerColor);
            }
        }
    }
    FillD2DRectColor(renderer_, layout_.tab_strip, TabStripFaceColor());
    if (layout_.search_bar.right > layout_.search_bar.left) {
        FillD2DRectColor(renderer_, layout_.search_bar, kSearchBarColor);
    }
    FillD2DRectColor(renderer_, layout_.status_bar, StatusBarFaceColor());

    RECT tab_divider = layout_.tab_strip;
    tab_divider.top = std::max(tab_divider.top, tab_divider.bottom - 1);
    FillD2DRectColor(renderer_, tab_divider, TabStripBorderColor());
    PaintD2DTabStrip();

    RECT status_divider = layout_.status_bar;
    status_divider.bottom = std::min(status_divider.bottom, status_divider.top + 1);
    FillD2DRectColor(renderer_, status_divider, StatusBarBorderColor());
}

AppWindow::TabStripMetrics AppWindow::ComputeTabStripMetrics(
    std::size_t tab_count) const noexcept {
    TabStripMetrics metrics;
    if (!layout_.valid || tab_count == 0) {
        return metrics;
    }
    const RECT strip = layout_.tab_strip;
    const int strip_width = strip.right - strip.left;
    if (strip_width <= 0 || strip.bottom <= strip.top) {
        return metrics;
    }

    const int padding = std::max(0, dpi_.ScaleDip(kTabStripPaddingDip));
    const int gap = std::max(0, dpi_.ScaleDip(kTabGapDip));
    const int min_width = std::max(1, dpi_.ScaleDip(kTabMinWidthDip));
    const int max_width = std::max(min_width, dpi_.ScaleDip(kTabMaxWidthDip));
    const RECT new_rect = TabNewButtonRect();
    const int new_width =
        new_rect.right > new_rect.left ? new_rect.right - new_rect.left : 0;
    const int new_reserve = new_width > 0 ? new_width + gap : 0;
    const int base_left = strip.left + padding;
    const int base_usable =
        std::max(0, strip_width - padding * 2 - new_reserve);
    if (base_usable <= 0) {
        return metrics;
    }
    const int right_edge =
        new_rect.right > new_rect.left ? new_rect.left - gap
                                       : strip.right - padding;
    if (right_edge <= base_left) {
        return metrics;
    }

    const long long gap_total =
        tab_count > 1
            ? static_cast<long long>(gap) *
                  static_cast<long long>(tab_count - 1)
            : 0;
    // The fixed stack page is a rendering/memory bound; a tab count above it
    // requires scrolling even if a very wide window could physically fit more.
    const long long required_min =
        static_cast<long long>(tab_count) * min_width + gap_total;
    metrics.overflow =
        tab_count > kMaxTabStripSlots || required_min > base_usable;

    const int arrow_width = std::max(0, dpi_.ScaleDip(kTabScrollButtonWidthDip));
    const int arrow_reserve =
        metrics.overflow ? (arrow_width + gap) * 2 : 0;
    const int usable = std::max(0, base_usable - arrow_reserve);
    int width = static_cast<int>(
        (static_cast<long long>(usable) - gap_total) /
        static_cast<long long>(tab_count));
    width = std::min(max_width, std::max(min_width, width));

    metrics.tab_width = width;
    metrics.gap = gap;
    if (metrics.overflow) {
        metrics.left_limit = base_left + arrow_width + gap;
        metrics.right_limit = right_edge - arrow_width - gap;
    } else {
        metrics.left_limit = base_left;
        metrics.right_limit = right_edge;
    }
    if (metrics.right_limit <= metrics.left_limit || width <= 0) {
        metrics.overflow = true;
        return metrics;
    }

    int x = metrics.left_limit;
    while (metrics.fit_count < tab_count &&
           metrics.fit_count < kMaxTabStripSlots) {
        if (static_cast<long long>(x) + width > metrics.right_limit) {
            break;
        }
        ++metrics.fit_count;
        x += width + gap;
    }
    // If the viewport is narrower than one minimum-width tab, there is nothing
    // to scroll; report overflow so callers do not claim a usable page.
    metrics.overflow = metrics.overflow || metrics.fit_count == 0;
    metrics.valid = true;
    return metrics;
}

std::size_t AppWindow::TabStripScrollMax() const noexcept {
    const std::size_t total = VisibleSessionTabCount();
    const TabStripMetrics metrics = ComputeTabStripMetrics(total);
    if (!metrics.valid || total <= metrics.fit_count) {
        return 0;
    }
    return total - metrics.fit_count;
}

std::size_t AppWindow::EffectiveTabStripScroll() const noexcept {
    const std::size_t max_scroll = TabStripScrollMax();
    return std::min(tab_strip_scroll_, max_scroll);
}

void AppWindow::ClampTabStripScroll() noexcept {
    tab_strip_scroll_ = std::min(tab_strip_scroll_, TabStripScrollMax());
    if (tab_strip_scroll_ == 0) {
        // Do not retain a stale high-resolution wheel remainder after a
        // resize/close collapsed the scroll range.
        tab_strip_wheel_remainder_ = 0;
        tab_strip_hwheel_remainder_ = 0;
    }
}

void AppWindow::EnsureActiveTabVisible() noexcept {
    if (!layout_.valid || active_tab_ == nullptr || active_tab_->id == 0) {
        tab_strip_scroll_ = 0;
        return;
    }
    const std::size_t total = VisibleSessionTabCount();
    const TabStripMetrics metrics = ComputeTabStripMetrics(total);
    if (!metrics.valid || metrics.fit_count == 0 ||
        total <= metrics.fit_count) {
        tab_strip_scroll_ = 0;
        return;
    }

    std::size_t active_ordinal = total;
    std::size_t ordinal = 0;
    for (const auto& tab : tabs_) {
        if (tab == nullptr || tab->id == 0 || tab->closing) {
            continue;
        }
        if (tab.get() == active_tab_) {
            active_ordinal = ordinal;
            break;
        }
        ++ordinal;
    }
    if (active_ordinal == total) {
        return;
    }

    const std::size_t max_scroll = total - metrics.fit_count;
    std::size_t start = std::min(tab_strip_scroll_, max_scroll);
    if (active_ordinal < start) {
        start = active_ordinal;
    } else if (active_ordinal >= start + metrics.fit_count) {
        start = active_ordinal - metrics.fit_count + 1;
    }
    start = std::min(start, max_scroll);

    if (start != tab_strip_scroll_) {
        tab_strip_scroll_ = start;
        tab_strip_wheel_remainder_ = 0;
        tab_strip_hwheel_remainder_ = 0;
        InvalidateTabStrip();
    }
}

bool AppWindow::ScrollTabStripBy(int delta) noexcept {
    if (delta == 0 || !layout_.valid) {
        return false;
    }
    const std::size_t max_scroll = TabStripScrollMax();
    if (max_scroll == 0) {
        tab_strip_scroll_ = 0;
        return false;
    }
    const std::size_t current = EffectiveTabStripScroll();
    const long long target =
        static_cast<long long>(current) + static_cast<long long>(delta);
    const std::size_t clamped =
        static_cast<std::size_t>(std::clamp<long long>(
            target, 0, static_cast<long long>(max_scroll)));
    if (clamped == current && clamped == tab_strip_scroll_) {
        return false;
    }
    tab_strip_scroll_ = clamped;
    // A button click that reaches a boundary still owns the press, but the
    // accumulated wheel remainder must not delay the next explicit move.
    tab_strip_wheel_remainder_ = 0;
    tab_strip_hwheel_remainder_ = 0;
    InvalidateTabStrip();
    return true;
}

void AppWindow::InvalidateTabStrip() noexcept {
    if (hwnd_ == nullptr || !layout_.valid) {
        return;
    }
    const RECT strip = layout_.tab_strip;
    if (strip.right > strip.left && strip.bottom > strip.top) {
        InvalidateRect(hwnd_, &strip, FALSE);
    }
}

bool AppWindow::TabStripHasOverflow() const noexcept {
    return ComputeTabStripMetrics(VisibleSessionTabCount()).overflow;
}

RECT AppWindow::TabScrollButtonRect(bool right) const noexcept {
    if (!layout_.valid || !TabStripHasOverflow()) {
        return RECT{};
    }
    const RECT strip = layout_.tab_strip;
    const int padding = std::max(0, dpi_.ScaleDip(kTabStripPaddingDip));
    const int gap = std::max(0, dpi_.ScaleDip(kTabGapDip));
    const int width = std::max(0, dpi_.ScaleDip(kTabScrollButtonWidthDip));
    if (width <= 0) {
        return RECT{};
    }
    const RECT new_rect = TabNewButtonRect();
    const int right_edge =
        new_rect.right > new_rect.left ? new_rect.left - gap
                                       : strip.right - padding;
    RECT rect{};
    rect.top = strip.top;
    rect.bottom = strip.bottom;
    if (right) {
        rect.right = right_edge;
        rect.left = right_edge - width;
    } else {
        rect.left = strip.left + padding;
        rect.right = rect.left + width;
    }
    if (rect.right <= rect.left || rect.left < strip.left ||
        rect.right > strip.right) {
        return RECT{};
    }
    return rect;
}

bool AppWindow::HitTestTabScrollButton(int x, int y,
                                       bool* right) const noexcept {
    const POINT point{x, y};
    const RECT left = TabScrollButtonRect(false);
    if (left.right > left.left && PtInRect(&left, point) != FALSE) {
        if (right != nullptr) {
            *right = false;
        }
        return true;
    }
    const RECT right_rect = TabScrollButtonRect(true);
    if (right_rect.right > right_rect.left &&
        PtInRect(&right_rect, point) != FALSE) {
        if (right != nullptr) {
            *right = true;
        }
        return true;
    }
    return false;
}

bool AppWindow::HandleTabStripWheel(WPARAM wparam, LPARAM lparam,
                                    bool horizontal) noexcept {
    if (hwnd_ == nullptr || !layout_.valid) {
        return false;
    }
    POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    if (ScreenToClient(hwnd_, &point) == FALSE) {
        return false;
    }
    if (PtInRect(&layout_.tab_strip, point) == FALSE) {
        return false;
    }
    // Do not consume Ctrl+wheel here; leave it to the established wheel/font
    // routing so the tab strip does not steal the zoom shortcut.
    if ((GET_KEYSTATE_WPARAM(wparam) & MK_CONTROL) != 0) {
        return false;
    }

    const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
    if (delta == 0) {
        return true;
    }
    if (TabStripScrollMax() == 0) {
        tab_strip_wheel_remainder_ = 0;
        tab_strip_hwheel_remainder_ = 0;
        return true;
    }

    int& remainder =
        horizontal ? tab_strip_hwheel_remainder_ : tab_strip_wheel_remainder_;
    remainder += delta;
    const int notches = remainder / WHEEL_DELTA;
    remainder %= WHEEL_DELTA;
    if (notches != 0) {
        // Vertical wheel up means "previous" tabs. Horizontal wheel follows
        // Windows' sign convention: positive delta scrolls right/next.
        ScrollTabStripBy(horizontal ? notches : -notches);
    }
    return true;
}

std::size_t AppWindow::LayoutTabStrip(
    TabStripSlot* slots,
    std::size_t capacity) const noexcept {
    if (slots == nullptr || capacity == 0 || !layout_.valid) {
        return 0;
    }
    const RECT strip = layout_.tab_strip;
    if (strip.right <= strip.left || strip.bottom <= strip.top) {
        return 0;
    }

    std::size_t total = 0;
    for (const auto& tab : tabs_) {
        if (tab != nullptr && tab->id != 0 && !tab->closing) {
            ++total;
        }
    }
    if (total == 0) {
        return 0;
    }

    const TabStripMetrics metrics = ComputeTabStripMetrics(total);
    if (!metrics.valid || metrics.fit_count == 0) {
        return 0;
    }
    const std::size_t max_scroll =
        total > metrics.fit_count ? total - metrics.fit_count : 0;
    const std::size_t start = std::min(tab_strip_scroll_, max_scroll);

    std::size_t ordinal = 0;
    std::size_t visible = 0;
    int x = metrics.left_limit;
    for (const auto& tab : tabs_) {
        if (tab == nullptr || tab->id == 0 || tab->closing) {
            continue;
        }
        if (ordinal < start) {
            ++ordinal;
            continue;
        }
        ++ordinal;
        if (visible == capacity || visible == metrics.fit_count) {
            break;
        }
        TabStripSlot& slot = slots[visible];
        slot.tab = tab.get();
        slot.active = active_tab_ == tab.get();
        const SessionTab* title_pane = TabFocusPane(*tab);
        const std::wstring& title =
            title_pane != nullptr ? title_pane->title : tab->title;
        if (!title.empty()) {
            wcsncpy_s(slot.title, std::size(slot.title), title.c_str(),
                      _TRUNCATE);
        } else if (title_pane != nullptr &&
                   !title_pane->connection_host.empty()) {
            wcsncpy_s(slot.title, std::size(slot.title),
                      title_pane->connection_host.c_str(), _TRUNCATE);
        } else {
            swprintf_s(slot.title, std::size(slot.title), L"Session %u",
                       tab->id);
        }
        RECT rect{};
        rect.left = x;
        rect.top = strip.top;
        rect.right = x + metrics.tab_width;
        rect.bottom = strip.bottom;
        slot.rect = rect;
        const int close_width = std::max(0, dpi_.ScaleDip(kTabCloseWidthDip));
        if (close_width > 0 && rect.right - rect.left >= close_width) {
            slot.close_rect = rect;
            slot.close_rect.left =
                std::max<LONG>(rect.left, rect.right - close_width);
        } else {
            slot.close_rect = RECT{};
        }
        ++visible;
        x += metrics.tab_width + metrics.gap;
    }
    return visible;
}

#ifdef SUTTY_D2D_TEST_HOOKS
std::wstring AppWindow::tab_title_for_testing(std::uint32_t id) const {
    const SessionTab* tab = FindSessionTab(id);
    if (tab == nullptr) {
        return std::wstring();
    }
    const SessionTab* pane = TabFocusPane(*tab);
    if (pane != nullptr && !pane->title.empty()) {
        return pane->title;
    }
    if (pane != nullptr && !pane->connection_host.empty()) {
        return pane->connection_host;
    }
    wchar_t fallback[32] = L"";
    swprintf_s(fallback, std::size(fallback), L"Session %u", tab->id);
    return fallback;
}
#endif

RECT AppWindow::TabNewButtonRect() const noexcept {
    if (!layout_.valid) {
        return RECT{};
    }
    const RECT strip = layout_.tab_strip;
    const int padding = std::max(0, dpi_.ScaleDip(kTabStripPaddingDip));
    const int width = std::max(0, dpi_.ScaleDip(kTabNewButtonWidthDip));
    if (width <= 0 || strip.right - strip.left <= padding * 2) {
        return RECT{};
    }
    RECT rect{};
    rect.left = strip.right - padding - width;
    rect.top = strip.top;
    rect.right = strip.right - padding;
    rect.bottom = strip.bottom;
    if (rect.left < strip.left + padding || rect.right <= rect.left) {
        return RECT{};
    }
    return rect;
}

bool AppWindow::HitTestNewSessionButton(int x, int y) const noexcept {
    const RECT rect = TabNewButtonRect();
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return false;
    }
    const POINT point{x, y};
    return PtInRect(&rect, point) != FALSE;
}

bool AppWindow::HitTestTabClose(int x, int y,
                                std::uint32_t* id) const noexcept {
    if (!layout_.valid) {
        return false;
    }
    const POINT point{x, y};
    TabStripSlot slots[kMaxTabStripSlots]{};
    const std::size_t count = LayoutTabStrip(slots, std::size(slots));
    for (std::size_t i = 0; i < count; ++i) {
        if (slots[i].tab == nullptr ||
            slots[i].close_rect.right <= slots[i].close_rect.left) {
            continue;
        }
        if (PtInRect(&slots[i].close_rect, point) != FALSE) {
            if (id != nullptr) {
                *id = slots[i].tab->id;
            }
            return true;
        }
    }
    return false;
}

std::uint32_t AppWindow::HitTestTabStrip(int x, int y) const noexcept {
    if (!layout_.valid) {
        return 0;
    }
    const POINT point{x, y};
    if (PtInRect(&layout_.tab_strip, point) == FALSE) {
        return 0;
    }
    TabStripSlot slots[kMaxTabStripSlots]{};
    const std::size_t count = LayoutTabStrip(slots, std::size(slots));
    for (std::size_t i = 0; i < count; ++i) {
        if (slots[i].tab != nullptr &&
            PtInRect(&slots[i].rect, point) != FALSE) {
            return slots[i].tab->id;
        }
    }
    return 0;
}

void AppWindow::PaintD2DTabStrip() {
    TabStripSlot slots[kMaxTabStripSlots]{};
    const std::size_t count = LayoutTabStrip(slots, std::size(slots));
    for (std::size_t i = 0; i < count; ++i) {
        const TabStripSlot& slot = slots[i];
        if (slot.rect.right <= slot.rect.left ||
            slot.rect.bottom <= slot.rect.top) {
            continue;
        }
        if (!slot.active) {
            continue;
        }
        FillD2DRectColor(renderer_, slot.rect, TabActiveFaceColor());
        const int border = std::max(1, dpi_.ScaleDip(1));
        const COLORREF border_color = TabStripBorderColor();
        RECT top{slot.rect.left, slot.rect.top, slot.rect.right,
                 slot.rect.top + border};
        RECT bottom{slot.rect.left, slot.rect.bottom - border,
                    slot.rect.right, slot.rect.bottom};
        RECT left{slot.rect.left, slot.rect.top, slot.rect.left + border,
                  slot.rect.bottom};
        RECT right{slot.rect.right - border, slot.rect.top, slot.rect.right,
                   slot.rect.bottom};
        FillD2DRectColor(renderer_, top, border_color);
        FillD2DRectColor(renderer_, bottom, border_color);
        FillD2DRectColor(renderer_, left, border_color);
        FillD2DRectColor(renderer_, right, border_color);
    }
}

void AppWindow::PaintD2DSelection(
    const render::GridLayout& grid,
    const std::vector<SelectionSpan>& spans) {
    if (!grid.valid || spans.empty()) {
        return;
    }

    // P1-04c-3 seam: spans are already resolved to grid rows/columns. Clamp
    // them to the grid here so a bad/test-only span cannot paint into the shell.
    for (const SelectionSpan& span : spans) {
        if (span.row >= grid.rows ||
            span.first_column >= grid.columns ||
            span.column_count == 0) {
            continue;
        }
        const unsigned columns =
            std::min(span.column_count, grid.columns - span.first_column);
        RECT rect = grid.CellRect(span.row, span.first_column);
        rect.right = rect.left +
                     static_cast<LONG>(columns * grid.cell_width);
        FillD2DRectColor(renderer_, rect, kSelectionFillColor, kSelectionOpacity);
    }
}

void AppWindow::PaintD2DSearch(
    const render::GridLayout& grid,
    const std::vector<SearchHighlightSpan>& spans) {
    if (!search_visible_ || !grid.valid || spans.empty()) {
        return;
    }
    for (const SearchHighlightSpan& span : spans) {
        RECT rect = grid.CellRect(span.row, span.first_column);
        rect.right = rect.left + static_cast<LONG>(
                                     span.column_count * grid.cell_width);
        FillD2DRectColor(
            renderer_, rect,
            span.current ? kSearchCurrentFillColor : kSearchFillColor,
            span.current ? kSearchCurrentOpacity : kSearchOpacity);
        const int border =
            span.current ? std::max(2, dpi_.ScaleDip(2))
                         : std::max(1, dpi_.ScaleDip(1));
        const COLORREF border_color = span.current
                                          ? kSearchCurrentBorderColor
                                          : kSearchBorderColor;
        RECT top{rect.left, rect.top, rect.right, rect.top + border};
        RECT bottom{rect.left, rect.bottom - border, rect.right, rect.bottom};
        RECT left{rect.left, rect.top, rect.left + border, rect.bottom};
        RECT right{rect.right - border, rect.top, rect.right, rect.bottom};
        const float border_opacity = span.current ? 1.0f : 0.95f;
        FillD2DRectColor(renderer_, top, border_color, border_opacity);
        FillD2DRectColor(renderer_, bottom, border_color, border_opacity);
        FillD2DRectColor(renderer_, left, border_color, border_opacity);
        FillD2DRectColor(renderer_, right, border_color, border_opacity);
    }
}

void AppWindow::PaintD2DScrollbar(const SessionTab& pane,
                                  const render::GridLayout& grid) {
    if (!layout_.valid || !grid.valid) {
        return;
    }

    const app::ScrollbarGeometry geometry =
        ScrollbarGeometryForPane(pane, grid);
    if (!geometry.visible) {
        return;
    }

    FillD2DRectColor(renderer_, ToRect(geometry.track), kScrollbarTrackColor);
    FillD2DRectColor(renderer_, ToRect(geometry.thumb), kScrollbarThumbColor);
}

bool AppWindow::PrepareD2DText(const SessionTab& pane,
                               const render::GridLayout& grid,
                               render::TextRunBuildResult* out,
                               bool* built) noexcept {
    if (built != nullptr) {
        *built = false;
    }
    if (out == nullptr) {
        return false;
    }
    try {
        if (!layout_.valid || !grid.valid || pane.text_snapshot.rows.empty() ||
            !text_chain_.ready() || !cell_metrics_.valid) {
            return true;
        }

        render::TextRunBuilder builder;
        if (!builder.Build(
                pane.text_snapshot,
                text_chain_,
                cell_metrics_,
                grid,
                out)) {
            // A rejected build is a data/state condition, not an allocation
            // failure; retrying the same frame would only spin.
            return true;
        }
        if (built != nullptr) {
            *built = true;
        }

        // P1-04d-2: a successful build with missing glyphs raises the status-bar
        // prompt once. Each pane owns its own flag; the status bar aggregates.
        if (out->missing_glyphs > 0) {
            if (!pane.missing_glyph_prompt) {
                const_cast<SessionTab&>(pane).missing_glyph_prompt = true;
                // SUT-30: the D2D pass may be the only invalidated area. Ask for
                // a status-bar pass so the prompt cannot stay hidden until an
                // unrelated shell invalidation happens.
                if (hwnd_ != nullptr && layout_.valid) {
                    InvalidateRect(hwnd_, &layout_.status_bar, FALSE);
                }
            }
        }
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    } catch (const std::length_error&) {
        return false;
    }
}

void AppWindow::PaintD2DBackgrounds(
    const render::TextRunBuildResult& built) noexcept {
    // Row-merged cell backgrounds sit under selection/search overlays, glyphs,
    // decorations and tofu boxes. The canvas fill has already happened in the
    // frame pass, so an unset background simply keeps showing the canvas.
    for (const render::TextBackground& background : built.backgrounds) {
        renderer_.FillRect(background.rect, background.color);
    }
}

bool AppWindow::PaintD2DComposition(
    const render::GridLayout& grid) noexcept {
    try {
        if (!ime_active_ || ime_text_.empty() || !layout_.valid ||
            !grid.valid || !text_chain_.ready() || !cell_metrics_.valid) {
            return true;
        }
        if (ime_layout_.rows.empty()) {
            if (!RebuildImeLayout()) {
                return false;
            }
            if (ime_layout_.rows.empty()) {
                return true;
            }
        }

        const CompositionRow& first_row = ime_layout_.rows.front();
        const unsigned first_grid_row = first_row.row;
        const unsigned last_grid_row =
            ime_layout_.rows.back().row;

        const unsigned row_count =
            last_grid_row >= first_grid_row
                ? last_grid_row - first_grid_row + 1
                : 0;
        if (row_count == 0 || grid.columns == 0) {
            return true;
        }

        render::TextSnapshot snapshot;
        snapshot.rows.resize(row_count);
        for (const CompositionRow& row : ime_layout_.rows) {
            if (row.row < first_grid_row || row.row >= first_grid_row + row_count) {
                continue;
            }
            render::TextRow& target = snapshot.rows[row.row - first_grid_row];
            // Use the full grid width so TextRunBuilder's baseline x already
            // includes the anchor column. A wrapped continuation row starts at
            // column 0 and must not inherit the first row's anchor offset.
            target.cells.resize(grid.columns);
            for (const CompositionCell& cell : row.cells) {
                if (cell.column >= grid.columns) {
                    continue;
                }
                render::TextCell& target_cell = target.cells[cell.column];
                target_cell.cluster = cell.cluster;
                target_cell.width_cells = cell.width_cells;
                target_cell.color = ToD2DColor(kCompositionTextColor);
                target_cell.underline = true;
                // A wide lead is followed by a tail slot so TextRunBuilder
                // advances naturally and never emits a second glyph.
                if (cell.width_cells == 2 &&
                    cell.column + 1 < grid.columns) {
                    render::TextCell& tail = target.cells[cell.column + 1];
                    tail.cluster.clear();
                    tail.width_cells = 0;
                }
            }
        }

        render::GridLayout composition_grid = grid;
        composition_grid.rows = row_count;
        composition_grid.columns = grid.columns;

        render::TextRunBuildResult built;
        render::TextRunBuilder builder;
        if (!builder.Build(
                snapshot, text_chain_, cell_metrics_, composition_grid, &built)) {
            // Bad local state is not an allocation failure; a retry would spin.
            return true;
        }

        // Opaque background: the committed terminal row underneath must not
        // show through the pinyin/CJK preview. Fill only after the run build
        // succeeds so a bad local snapshot cannot erase the terminal text
        // without replacing it.
        for (const CompositionRow& row : ime_layout_.rows) {
            if (row.row >= grid.rows ||
                row.first_column >= grid.columns ||
                row.column_count == 0) {
                continue;
            }
            const unsigned visible_columns = std::min(
                row.column_count, grid.columns - row.first_column);
            RECT rect = grid.CellRect(row.row, row.first_column);
            rect.right = rect.left + static_cast<LONG>(
                visible_columns * grid.cell_width);
            FillD2DRectColor(renderer_, rect, kCanvasColor);
        }

        const float dy = static_cast<float>(grid.cell_height) *
                         static_cast<float>(first_grid_row);

        for (render::TextRun& text_run : built.runs) {
            if (text_run.face.Get() == nullptr ||
                text_run.glyph_indices.empty() ||
                text_run.glyph_advances.size() != text_run.glyph_indices.size() ||
                text_run.glyph_offsets.size() != text_run.glyph_indices.size()) {
                continue;
            }
            DWRITE_GLYPH_RUN glyph_run{};
            glyph_run.fontFace = text_run.face.Get();
            glyph_run.fontEmSize = text_run.font_em_size;
            glyph_run.glyphCount =
                static_cast<UINT32>(text_run.glyph_indices.size());
            glyph_run.glyphIndices = text_run.glyph_indices.data();
            glyph_run.glyphAdvances = text_run.glyph_advances.data();
            glyph_run.glyphOffsets = text_run.glyph_offsets.data();
            glyph_run.isSideways = FALSE;
            glyph_run.bidiLevel = 0;
            D2D1_POINT_2F origin = text_run.baseline_origin;
            origin.y += dy;
            renderer_.DrawGlyphRun(glyph_run, origin, text_run.color);
            if (text_run.synthetic_bold) {
                D2D1_POINT_2F bold_origin = origin;
                bold_origin.x += 1.0f;
                renderer_.DrawGlyphRun(glyph_run, bold_origin, text_run.color);
            }
        }

        for (render::TextDecoration decoration : built.decorations) {
            decoration.rect.top += dy;
            decoration.rect.bottom += dy;
            renderer_.FillRect(decoration.rect, decoration.color);
        }
        for (render::TextTofuBox tofu : built.tofu_boxes) {
            tofu.rect.top += dy;
            tofu.rect.bottom += dy;
            renderer_.DrawRect(tofu.rect, tofu.color, 1.0f);
        }

        // A bar, not the normal block cursor. caret_column may equal columns
        // as the "full row" sentinel; draw that bar on the right grid edge.
        if (ime_layout_.caret_row < grid.rows) {
            const unsigned caret_column = std::min(
                ime_layout_.caret_column,
                grid.columns == 0 ? 0u : grid.columns - 1);
            RECT caret_rect =
                grid.CellRect(ime_layout_.caret_row, caret_column);
            float left = static_cast<float>(caret_rect.left);
            if (ime_layout_.caret_at_right_edge ||
                ime_layout_.caret_column >= grid.columns) {
                left = static_cast<float>(caret_rect.right) - 2.0f;
            }
            const float top = static_cast<float>(caret_rect.top) + 2.0f;
            const float bottom =
                static_cast<float>(caret_rect.bottom) - 2.0f;
            renderer_.FillRect(
                D2D1::RectF(left, top, left + 2.0f, bottom),
                ToD2DColor(kCompositionCaretColor));
        }
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    } catch (const std::length_error&) {
        return false;
    }
}

void AppWindow::DrawD2DTextBuild(const render::TextRunBuildResult& built) {
    for (const render::TextRun& text_run : built.runs) {
        if (text_run.face.Get() == nullptr || text_run.glyph_indices.empty() ||
            text_run.glyph_advances.size() != text_run.glyph_indices.size() ||
            text_run.glyph_offsets.size() != text_run.glyph_indices.size()) {
            continue;
        }

        DWRITE_GLYPH_RUN glyph_run{};
        glyph_run.fontFace = text_run.face.Get();
        glyph_run.fontEmSize = text_run.font_em_size;
        glyph_run.glyphCount = static_cast<UINT32>(text_run.glyph_indices.size());
        glyph_run.glyphIndices = text_run.glyph_indices.data();
        glyph_run.glyphAdvances = text_run.glyph_advances.data();
        glyph_run.glyphOffsets = text_run.glyph_offsets.data();
        glyph_run.isSideways = FALSE;
        glyph_run.bidiLevel = 0;
        renderer_.DrawGlyphRun(glyph_run, text_run.baseline_origin, text_run.color);
        // P1-04c-4: missing exact Bold face -> redraw the same normal-face run
        // one DIP to the right. Decorations and tofu are deliberately outside
        // this loop, so they stay single-pass.
        if (text_run.synthetic_bold) {
            D2D1_POINT_2F offset_origin = text_run.baseline_origin;
            offset_origin.x += 1.0f;
            renderer_.DrawGlyphRun(glyph_run, offset_origin, text_run.color);
        }
    }

    // P1-04c-1: underline and strikethrough are filled rectangles, not font
    // decorations, so fallback faces and shaped clusters share the same grid.
    for (const render::TextDecoration& decoration : built.decorations) {
        renderer_.FillRect(decoration.rect, decoration.color);
    }

    // P1-04b-4: missing cells stay visible as 1-DIP hollow tofu boxes.
    for (const render::TextTofuBox& tofu : built.tofu_boxes) {
        renderer_.DrawRect(tofu.rect, tofu.color, 1.0f);
    }
}

bool AppWindow::BuildD2DCursorText(const SessionTab& pane,
                                   const render::GridLayout& grid,
                                   render::TextRunBuildResult* out) {
    if (out == nullptr || !grid.valid || !text_chain_.ready() ||
        !cell_metrics_.valid || pane.cursor.row >= pane.text_snapshot.rows.size()) {
        return false;
    }

    const render::TextRow& row = pane.text_snapshot.rows[pane.cursor.row];
    if (pane.cursor.col >= row.cells.size()) {
        return false;
    }
    const render::TextCell& source = row.cells[pane.cursor.col];
    if (source.width_cells == 0 || source.width_cells > 2 || source.cluster.empty() ||
        (source.width_cells == 2 && pane.cursor.col + 1 >= grid.columns)) {
        return false;
    }

    // Build the cell at the grid origin, then shift it back to the cursor. This
    // reuses the exact shaping/run/decoration path without drawing neighbours.
    render::TextSnapshot single;
    single.rows.resize(1);
    single.rows[0].cells.resize(1);
    single.rows[0].cells[0] = source;
    single.rows[0].cells[0].color = ToD2DColor(kCursorTextColor);
    // P3-04b-1: the cursor-cell background was already painted by the body
    // build; repainting it here would cover the block cursor fill.
    single.rows[0].cells[0].background_set = false;

    render::TextRunBuilder builder;
    if (!builder.Build(single, text_chain_, cell_metrics_, grid, out)) {
        return false;
    }

    const float dx = static_cast<float>(pane.cursor.col) *
                     static_cast<float>(grid.cell_width);
    const float dy = static_cast<float>(pane.cursor.row) *
                     static_cast<float>(grid.cell_height);
    for (render::TextRun& run : out->runs) {
        run.baseline_origin.x += dx;
        run.baseline_origin.y += dy;
    }
    for (render::TextDecoration& decoration : out->decorations) {
        decoration.rect = D2D1::RectF(
            decoration.rect.left + dx,
            decoration.rect.top + dy,
            decoration.rect.right + dx,
            decoration.rect.bottom + dy);
    }
    for (render::TextTofuBox& tofu : out->tofu_boxes) {
        tofu.rect = D2D1::RectF(
            tofu.rect.left + dx,
            tofu.rect.top + dy,
            tofu.rect.right + dx,
            tofu.rect.bottom + dy);
    }
    return true;
}

bool AppWindow::PaintD2DCursor(const SessionTab& pane,
                               const render::GridLayout& grid) noexcept {
    try {
        if (!layout_.valid || !grid.valid || !pane.cursor.visible) {
            return true;
        }
        // P1-08b: while an IME preview is visible (or a result is about to be
        // committed) the inline composition caret is the only caret. Keep the
        // normal block for START before the first COMPSTR and for an empty or
        // truncated preview, so a suppressed system composition window cannot
        // leave the user with no caret at all.
        if (ime_result_pending_ || !ime_layout_.rows.empty()) {
            return true;
        }

        // The IME overlay owns the caret while composing; otherwise the timer
        // phase decides whether the remote cursor is visible this frame.
        if (!cursor_blink_on_) {
            return true;
        }

        RECT cell = grid.CellRect(pane.cursor.row, pane.cursor.col);
        if (cell.right <= cell.left || cell.bottom <= cell.top) {
            return true;
        }

        // A wide glyph owns two cells; the cursor block and repainted glyph must
        // cover the same span. Wide tails have width_cells == 0 and stay one cell.
        if (pane.cursor.row < pane.text_snapshot.rows.size() &&
            pane.cursor.col < pane.text_snapshot.rows[pane.cursor.row].cells.size()) {
            const render::TextCell& source =
                pane.text_snapshot.rows[pane.cursor.row].cells[pane.cursor.col];
            if (source.width_cells == 2 && pane.cursor.col + 1 < grid.columns) {
                cell.right += static_cast<LONG>(grid.cell_width);
            }
        }

        const std::uint8_t shape = NormalizeCursorShape(pane.cursor.shape);
        RECT fill = cell;
        if (shape == kCursorShapeUnderline) {
            const int thickness =
                CursorBandThickness(static_cast<int>(cell.bottom - cell.top));
            fill.top = std::max(cell.top, cell.bottom - thickness);
        } else if (shape == kCursorShapeBarLeft) {
            const int thickness =
                CursorBandThickness(static_cast<int>(cell.right - cell.left));
            fill.right = std::min(cell.right, cell.left + thickness);
        }
        FillD2DRectColor(renderer_, fill, kCursorFillColor);

        if (shape == kCursorShapeBlock) {
            render::TextRunBuildResult cursor_text;
            if (BuildD2DCursorText(pane, grid, &cursor_text)) {
                DrawD2DTextBuild(cursor_text);
            }

            RECT border = cell;
            border.bottom = border.top + 1;
            FillD2DRectColor(renderer_, border, kCursorBorderColor);

            border = cell;
            border.top = border.bottom - 1;
            FillD2DRectColor(renderer_, border, kCursorBorderColor);

            border = cell;
            border.right = border.left + 1;
            FillD2DRectColor(renderer_, border, kCursorBorderColor);

            border = cell;
            border.left = border.right - 1;
            FillD2DRectColor(renderer_, border, kCursorBorderColor);
        }
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    } catch (const std::length_error&) {
        return false;
    }
}

void AppWindow::FillRectColor(HDC dc, const RECT& rect, COLORREF color) {
    if (dc == nullptr || rect.right <= rect.left || rect.bottom <= rect.top) {
        return;
    }
    color = HighContrastColor(color);
    HBRUSH brush = BrushFor(color);
    if (brush != nullptr) {
        FillRect(dc, &rect, brush);
    }
}

HBRUSH AppWindow::BrushFor(COLORREF color) {
    for (int index = 0; index < kBrushCacheSize; ++index) {
        if (brushes_[index].brush != nullptr && brushes_[index].color == color) {
            return brushes_[index].brush;
        }
    }
    int slot = -1;
    for (int index = 0; index < kBrushCacheSize; ++index) {
        if (brushes_[index].brush == nullptr) {
            slot = index;
            break;
        }
    }
    if (slot < 0) {
        // F-05 adds selection and scrollbar colours to the GDI path. Keep the
        // fixed cache bounded by evicting one entry instead of silently
        // dropping the brush, which would make those layers invisible.
        slot = 0;
        DeleteObject(static_cast<HGDIOBJ>(brushes_[slot].brush));
        brushes_[slot] = BrushEntry{};
    }

    HBRUSH created = CreateSolidBrush(color);
    if (created != nullptr) {
        brushes_[slot].color = color;
        brushes_[slot].brush = created;
    }
    return created;
}

void AppWindow::ReleaseBrushes() {
    for (int index = 0; index < kBrushCacheSize; ++index) {
        if (brushes_[index].brush != nullptr) {
            DeleteObject(static_cast<HGDIOBJ>(brushes_[index].brush));
            brushes_[index] = BrushEntry{};
        }
    }
}

#ifdef SUTTY_D2D_TEST_HOOKS
int AppWindow::brush_cache_count_for_testing() const noexcept {
    int count = 0;
    for (int index = 0; index < kBrushCacheSize; ++index) {
        if (brushes_[index].brush != nullptr) {
            ++count;
        }
    }
    return count;
}

void AppWindow::layout_for_testing() {
    if (hwnd_ != nullptr) {
        UpdateLayout(hwnd_);
    }
}

void AppWindow::paint_gdi_for_testing(HDC dc) {
    RECT client{};
    if (hwnd_ == nullptr || dc == nullptr || GetClientRect(hwnd_, &client) == FALSE) {
        return;
    }
    PaintGdiShell(dc, client);
    PaintGdiGrid(dc);
}

bool AppWindow::mark_dirty_rows_for_testing(
    unsigned first_row,
    unsigned last_row) noexcept {
    if (hwnd_ == nullptr || !layout_.valid || !grid_layout_.valid ||
        !grid_damage_valid_ || first_row > last_row ||
        last_row >= grid_layout_.rows) {
        return false;
    }
    for (unsigned row = first_row; row <= last_row; ++row) {
        grid_damage_.MarkRow(row);
        RECT row_rect = grid_layout_.RowRect(row);
        if (InvalidateRect(hwnd_, &row_rect, FALSE) == FALSE) {
            return false;
        }
    }
    return true;
}

float AppWindow::set_font_size_for_testing(float points) {
    SetFontSizePoints(points);
    return font_points_;
}
#endif

void AppWindow::RebuildTextFont() {
    HFONT previous = text_font_;
    HFONT previous_new_tab = new_tab_font_;
    text_font_ = nullptr;
    new_tab_font_ = nullptr;

    // DEFAULT_GUI_FONT is sized for the system DPI. Normalise it to 96 DPI and
    // then scale to this window's metrics so the deterministic-DPI test/probe
    // path and a real DPI change agree. Keep the stock negative-lfHeight
    // convention: the sign carries the character-height meaning.
    LOGFONTW logfont{};
    HFONT stock = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    if (stock != nullptr &&
        GetObjectW(stock, static_cast<int>(sizeof(logfont)), &logfont) ==
            static_cast<int>(sizeof(logfont))) {
        const LOGFONTW base_logfont = logfont;
        int system_dpi = dpi_.dpi_y;
        const win32::DpiMetrics system = win32::DpiMetrics::QuerySystem();
        if (system.dpi_y > 0) {
            system_dpi = system.dpi_y;
        }
        if (system_dpi > 0 && dpi_.dpi_y > 0) {
            const int source_height =
                logfont.lfHeight < 0 ? -logfont.lfHeight : logfont.lfHeight;
            const int scaled_height = MulDiv(source_height, dpi_.dpi_y, system_dpi);
            if (scaled_height > 0) {
                logfont.lfHeight =
                    logfont.lfHeight < 0 ? -scaled_height : scaled_height;
                if (logfont.lfWidth != 0) {
                    logfont.lfWidth = MulDiv(logfont.lfWidth, dpi_.dpi_y, system_dpi);
                }
                text_font_ = CreateFontIndirectW(&logfont);
            }
            // Larger "+" glyph for the tab strip while keeping the stock face
            // and DPI scale consistent with the rest of the shell chrome.
            LOGFONTW plus_logfont = base_logfont;
            const int plus_height = MulDiv(18, dpi_.dpi_y, 72);
            if (plus_height > 0) {
                plus_logfont.lfHeight = -plus_height;
                plus_logfont.lfWidth = 0;
                plus_logfont.lfWeight = FW_BOLD;
                new_tab_font_ = CreateFontIndirectW(&plus_logfont);
            }
        }
    }

    if (previous != nullptr) {
        DeleteObject(static_cast<HGDIOBJ>(previous));
    }
    if (previous_new_tab != nullptr) {
        DeleteObject(static_cast<HGDIOBJ>(previous_new_tab));
    }
}

void AppWindow::RebuildCellMetrics() {
    render::FontMetrics metrics;
    const unsigned dpi_y = static_cast<unsigned>(std::max(0, dpi_.dpi_y));
    if (text_chain_.ComputeMetrics(font_points_, dpi_y, &metrics)) {
        cell_metrics_ = metrics;
        RebuildGdiGridFont();
        return;
    }
    cell_metrics_ = render::FontMetrics{};
    RebuildGdiGridFont();
}

void AppWindow::RebuildGdiGridFont() {
    HFONT previous = gdi_grid_font_;

    LOGFONTW logfont{};
    int height_px = 0;
    if (cell_metrics_.valid && cell_metrics_.em_px > 0.0f) {
        height_px = static_cast<int>(std::lround(cell_metrics_.em_px));
    } else {
        const float dpi_y = static_cast<float>(std::max(1, dpi_.dpi_y));
        height_px = static_cast<int>(
            std::lround(font_points_ * dpi_y / 72.0f));
    }
    logfont.lfHeight = -std::max(1, height_px);
    logfont.lfWeight = FW_NORMAL;
    logfont.lfCharSet = DEFAULT_CHARSET;
    logfont.lfOutPrecision = OUT_TT_PRECIS;
    logfont.lfQuality = ANTIALIASED_QUALITY;
    logfont.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;

    std::wstring family = text_chain_.status().metric_family;
#ifdef SUTTY_D2D_TEST_HOOKS
    ThrowIfGdiFontFamilyCopyFailureForTesting();
#endif
    if (family.empty()) {
        family = L"Consolas";
    }
    if (family.size() >= LF_FACESIZE) {
        family.resize(LF_FACESIZE - 1);
    }
    std::wmemcpy(logfont.lfFaceName, family.c_str(), family.size());
    logfont.lfFaceName[family.size()] = L'\0';

    gdi_grid_font_ = CreateFontIndirectW(&logfont);
    if (previous != nullptr) {
        DeleteObject(static_cast<HGDIOBJ>(previous));
    }
}

void AppWindow::PaintGdiShell(HDC dc, const RECT& client) {
    FillRectColor(dc, client, kBackgroundColor);
    if (layout_.valid) {
        FillRectColor(dc, layout_.canvas, kCanvasColor);
        if (const PaneLayout* pane_layout = ActivePaneLayout()) {
            for (const RECT& divider : pane_layout->dividers) {
                if (divider.right > divider.left && divider.bottom > divider.top) {
                    FillRectColor(dc, divider, kDividerColor);
                }
            }
        }
        FillRectColor(dc, layout_.tab_strip, TabStripFaceColor());
        if (layout_.search_bar.right > layout_.search_bar.left) {
            FillRectColor(dc, layout_.search_bar, kSearchBarColor);
        }
        FillRectColor(dc, layout_.status_bar, StatusBarFaceColor());

        RECT tab_divider = layout_.tab_strip;
        tab_divider.top = std::max(tab_divider.top, tab_divider.bottom - 1);
        FillRectColor(dc, tab_divider, TabStripBorderColor());
        PaintGdiTabStrip(dc);

        RECT status_divider = layout_.status_bar;
        status_divider.bottom = std::min(status_divider.bottom, status_divider.top + 1);
        FillRectColor(dc, status_divider, StatusBarBorderColor());
    }
}

void AppWindow::PaintGdiTabStrip(HDC dc) {
    if (dc == nullptr) {
        return;
    }
    TabStripSlot slots[kMaxTabStripSlots]{};
    const std::size_t count = LayoutTabStrip(slots, std::size(slots));
    for (std::size_t i = 0; i < count; ++i) {
        const TabStripSlot& slot = slots[i];
        if (slot.rect.right <= slot.rect.left ||
            slot.rect.bottom <= slot.rect.top || !slot.active) {
            continue;
        }
        FillRectColor(dc, slot.rect, TabActiveFaceColor());
        const int border = std::max(1, dpi_.ScaleDip(1));
        const COLORREF border_color = TabStripBorderColor();
        RECT top{slot.rect.left, slot.rect.top, slot.rect.right,
                 slot.rect.top + border};
        RECT bottom{slot.rect.left, slot.rect.bottom - border,
                    slot.rect.right, slot.rect.bottom};
        RECT left{slot.rect.left, slot.rect.top, slot.rect.left + border,
                  slot.rect.bottom};
        RECT right{slot.rect.right - border, slot.rect.top, slot.rect.right,
                   slot.rect.bottom};
        FillRectColor(dc, top, border_color);
        FillRectColor(dc, bottom, border_color);
        FillRectColor(dc, left, border_color);
        FillRectColor(dc, right, border_color);
    }
}

bool AppWindow::PaintGdiGrid(HDC dc) {
    if (dc == nullptr || !layout_.valid) {
        return false;
    }

    PaneRenderView views[kMaxPanesPerTab]{};
    const unsigned view_count =
        CollectActivePaneViews(views, kMaxPanesPerTab);
    const bool clip_panes = view_count > 1;
    bool all_painted = true;
    // F-05: the GDI path mirrors the D2D layer order. Cell backgrounds sit
    // above the shell, selection/search overlays sit above them, text sits
    // above the overlays, and the scrollbar/cursor are painted last so they
    // can cover the outermost cells. Each pane is clipped to its own rect.
    for (unsigned i = 0; i < view_count; ++i) {
        const PaneRenderView& view = views[i];
        if (view.pane == nullptr || view.grid == nullptr ||
            !view.grid->valid) {
            continue;
        }
        int saved = 0;
        if (clip_panes) {
            saved = SaveDC(dc);
            if (saved == 0) {
                all_painted = false;
                continue;
            }
            if (IntersectClipRect(dc, view.clip.left, view.clip.top,
                                  view.clip.right, view.clip.bottom) == 0) {
                all_painted = false;
                RestoreDC(dc, saved);
                continue;
            }
        }
        PaintGdiBackgrounds(dc, *view.pane, *view.grid);
        if (view.focused) {
            PaintGdiSelection(dc, *view.grid, selection_spans_);
        } else if (view.pane->selection.HasSelection()) {
            try {
                const std::vector<SelectionSpan> spans =
                    BuildSelectionSpansForPane(*view.pane, *view.grid);
                PaintGdiSelection(dc, *view.grid, spans);
            } catch (...) {
                // Overlay failure must not hide terminal glyphs.
            }
        }
        if (search_visible_ &&
            (search_pane_id_ == 0 ? view.primary
                                  : view.pane->id == search_pane_id_)) {
            PaintGdiSearch(dc, *view.grid, search_spans_);
        }
        PaintGdiTextGrid(dc, *view.pane, *view.grid);
        PaintGdiScrollbar(dc, *view.pane, *view.grid);
        if (view.focused) {
            PaintGdiCursor(dc, *view.pane, *view.grid);
        }
        if (clip_panes) {
            RestoreDC(dc, saved);
        }
    }
    return all_painted;
}

void AppWindow::PaintGdiBackgrounds(HDC dc, const SessionTab& pane,
                                    const render::GridLayout& grid) {
    if (dc == nullptr || !grid.valid ||
        pane.text_snapshot.rows.empty()) {
        return;
    }

    const unsigned row_count = std::min(
        grid.rows,
        static_cast<unsigned>(pane.text_snapshot.rows.size()));
    for (unsigned row = 0; row < row_count; ++row) {
        const render::TextRow& text_row = pane.text_snapshot.rows[row];
        const unsigned column_count =
            std::min(grid.columns,
                     static_cast<unsigned>(text_row.cells.size()));
        unsigned column = 0;
        while (column < column_count) {
            const render::TextCell& cell = text_row.cells[column];
            if (!cell.background_set || cell.width_cells == 0) {
                ++column;
                continue;
            }

            const COLORREF color = ToGdiColor(cell.background);
            const unsigned run_start = column;
            unsigned run_columns =
                std::min(cell.width_cells, column_count - column);
            column += run_columns;
            // GDI has no alpha; merge adjacent same-colour cells into one
            // fill so a full-width background costs a single FillRect.
            while (column < column_count) {
                const render::TextCell& next = text_row.cells[column];
                if (!next.background_set || next.width_cells == 0 ||
                    ToGdiColor(next.background) != color) {
                    break;
                }
                const unsigned width =
                    std::min(next.width_cells, column_count - column);
                run_columns += width;
                column += width;
            }

            RECT rect = grid.CellRect(row, run_start);
            rect.right = rect.left +
                         static_cast<LONG>(run_columns *
                                           grid.cell_width);
            FillRectColor(dc, rect, color);
        }
    }
}

void AppWindow::PaintGdiSelection(
    HDC dc, const render::GridLayout& grid,
    const std::vector<SelectionSpan>& spans) {
    if (dc == nullptr || !grid.valid || spans.empty()) {
        return;
    }

    for (const SelectionSpan& span : spans) {
        if (span.row >= grid.rows ||
            span.first_column >= grid.columns ||
            span.column_count == 0) {
            continue;
        }
        const unsigned columns =
            std::min(span.column_count, grid.columns - span.first_column);
        RECT rect = grid.CellRect(span.row, span.first_column);
        rect.right = rect.left +
                     static_cast<LONG>(columns * grid.cell_width);
        FillRectColor(dc, rect, kGdiSelectionFillColor);
    }
}

void AppWindow::PaintGdiSearch(
    HDC dc, const render::GridLayout& grid,
    const std::vector<SearchHighlightSpan>& spans) {
    if (dc == nullptr || !search_visible_ || !grid.valid || spans.empty()) {
        return;
    }
    for (const SearchHighlightSpan& span : spans) {
        RECT rect = grid.CellRect(span.row, span.first_column);
        rect.right = rect.left + static_cast<LONG>(
                                     span.column_count * grid.cell_width);
        FillRectColor(dc, rect, span.current ? kGdiSearchCurrentFillColor
                                             : kGdiSearchFillColor);
        const int border =
            span.current ? std::max(2, dpi_.ScaleDip(2))
                         : std::max(1, dpi_.ScaleDip(1));
        const COLORREF border_color = span.current
                                          ? kGdiSearchCurrentBorderColor
                                          : kGdiSearchBorderColor;
        RECT top{rect.left, rect.top, rect.right, rect.top + border};
        RECT bottom{rect.left, rect.bottom - border, rect.right, rect.bottom};
        RECT left{rect.left, rect.top, rect.left + border, rect.bottom};
        RECT right{rect.right - border, rect.top, rect.right, rect.bottom};
        FillRectColor(dc, top, border_color);
        FillRectColor(dc, bottom, border_color);
        FillRectColor(dc, left, border_color);
        FillRectColor(dc, right, border_color);
    }
}

void AppWindow::PaintGdiTextGrid(HDC dc, const SessionTab& pane,
                                 const render::GridLayout& grid) {
    if (dc == nullptr || !grid.valid || pane.text_snapshot.rows.empty()) {
        return;
    }

    const int grid_left = static_cast<int>(grid.origin_x);
    const int grid_top = static_cast<int>(grid.origin_y);
    const int grid_right =
        grid_left + static_cast<int>(grid.columns * grid.cell_width);
    const int grid_bottom =
        grid_top + static_cast<int>(grid.rows * grid.cell_height);
    if (grid_right <= grid_left || grid_bottom <= grid_top) {
        return;
    }

    const int saved = SaveDC(dc);
    if (saved == 0) {
        return;
    }
    IntersectClipRect(dc, grid_left, grid_top, grid_right, grid_bottom);
    SetBkMode(dc, TRANSPARENT);
    SetTextAlign(dc, TA_LEFT | TA_BASELINE);

    HFONT font = gdi_grid_font_ != nullptr
                     ? gdi_grid_font_
                     : (text_font_ != nullptr
                            ? text_font_
                            : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT)));
    HGDIOBJ old_font = SelectObject(dc, font);

    const int baseline_offset =
        cell_metrics_.valid && cell_metrics_.baseline > 0
            ? cell_metrics_.baseline
            : static_cast<int>(grid.cell_height * 3 / 4);
    const unsigned row_count =
        std::min(grid.rows, static_cast<unsigned>(pane.text_snapshot.rows.size()));
    for (unsigned row = 0; row < row_count; ++row) {
        const int baseline =
            grid_top + static_cast<int>(row * grid.cell_height) + baseline_offset;
        const render::TextRow& text_row = pane.text_snapshot.rows[row];
        const unsigned column_count =
            std::min(grid.columns, static_cast<unsigned>(text_row.cells.size()));
        for (unsigned column = 0; column < column_count; ++column) {
            const render::TextCell& cell = text_row.cells[column];
            if (cell.cluster.empty() || cell.width_cells == 0) {
                continue;
            }
            const unsigned width_cells =
                std::min(cell.width_cells, grid.columns - column);
            RECT cell_rect = grid.CellRect(row, column);
            cell_rect.right =
                cell_rect.left + static_cast<LONG>(width_cells * grid.cell_width);
            SetTextColor(dc, HighContrastColor(ToGdiColor(cell.color)));
            ExtTextOutW(
                dc,
                cell_rect.left,
                baseline,
                ETO_CLIPPED,
                &cell_rect,
                cell.cluster.c_str(),
                static_cast<UINT>(cell.cluster.size()),
                nullptr);
        }
    }

    SelectObject(dc, old_font);
    RestoreDC(dc, saved);
}

void AppWindow::PaintGdiScrollbar(HDC dc, const SessionTab& pane,
                                  const render::GridLayout& grid) {
    if (dc == nullptr || !layout_.valid || !grid.valid) {
        return;
    }

    const app::ScrollbarGeometry geometry =
        ScrollbarGeometryForPane(pane, grid);
    if (!geometry.visible) {
        return;
    }
    FillRectColor(dc, ToRect(geometry.track), kScrollbarTrackColor);
    FillRectColor(dc, ToRect(geometry.thumb), kScrollbarThumbColor);
}

void AppWindow::PaintGdiCursor(HDC dc, const SessionTab& pane,
                               const render::GridLayout& grid) {
    if (dc == nullptr || !grid.valid || !pane.cursor.visible ||
        !cursor_blink_on_ || pane.cursor.row >= grid.rows ||
        pane.cursor.col >= grid.columns) {
        return;
    }

    const RECT cell = grid.CellRect(pane.cursor.row, pane.cursor.col);
    if (cell.right <= cell.left || cell.bottom <= cell.top) {
        return;
    }

    const std::uint8_t shape = NormalizeCursorShape(pane.cursor.shape);
    RECT fill = cell;
    if (shape == kCursorShapeUnderline) {
        const int thickness =
            CursorBandThickness(static_cast<int>(cell.bottom - cell.top));
        fill.top = std::max(cell.top, cell.bottom - thickness);
    } else if (shape == kCursorShapeBarLeft) {
        const int thickness =
            CursorBandThickness(static_cast<int>(cell.right - cell.left));
        fill.right = std::min(cell.right, cell.left + thickness);
    }
    FillRectColor(dc, fill, kCursorFillColor);

    if (shape != kCursorShapeBlock) {
        return;
    }

    RECT border = cell;
    border.bottom = border.top + 1;
    FillRectColor(dc, border, kCursorBorderColor);

    border = cell;
    border.top = border.bottom - 1;
    FillRectColor(dc, border, kCursorBorderColor);

    border = cell;
    border.right = border.left + 1;
    FillRectColor(dc, border, kCursorBorderColor);

    border = cell;
    border.left = border.right - 1;
    FillRectColor(dc, border, kCursorBorderColor);
}

void AppWindow::PaintText(HDC dc) {
    if (dc == nullptr) {
        return;
    }

    SetBkMode(dc, TRANSPARENT);
    HFONT font = text_font_ != nullptr ? text_font_
                                       : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    HGDIOBJ old_font = SelectObject(dc, font);
    if (layout_.valid) {
        TabStripSlot slots[kMaxTabStripSlots]{};
        const std::size_t tab_count = LayoutTabStrip(slots, std::size(slots));
        const RECT new_rect = TabNewButtonRect();
        if (tab_count > 0) {
            const int tab_padding = dpi_.ScaleDip(10);
            for (std::size_t i = 0; i < tab_count; ++i) {
                if (slots[i].tab == nullptr) {
                    continue;
                }
                RECT title_rect = slots[i].rect;
                if (slots[i].close_rect.right > slots[i].close_rect.left) {
                    title_rect.right = slots[i].close_rect.left;
                }
                DrawTextLabel(
                    dc,
                    title_rect,
                    slots[i].title,
                    slots[i].active ? TabActiveInkColor() : TabInactiveInkColor(),
                    tab_padding,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS |
                        DT_NOPREFIX);
                if (slots[i].close_rect.right > slots[i].close_rect.left) {
                    DrawTextLabel(
                        dc,
                        slots[i].close_rect,
                        L"\x00D7",
                        slots[i].active ? TabActiveInkColor() : TabInactiveInkColor(),
                        0,
                        DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                }
            }
        }
        if (new_rect.right > new_rect.left &&
            new_rect.bottom > new_rect.top) {
            HGDIOBJ plus_old_font = SelectObject(
                dc, new_tab_font_ != nullptr ? new_tab_font_ : font);
            DrawTextLabel(
                dc,
                new_rect,
                L"+",
                TabControlInkColor(CanStartNewSession()),
                0,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, plus_old_font);
        }

        // P2-01b-5b: edge paging affordances exist only while tabs overflow.
        // Boundary buttons stay drawn but muted, matching the + disabled state
        // so the control does not disappear or move after every scroll step.
        if (TabStripHasOverflow()) {
            const std::size_t scroll = EffectiveTabStripScroll();
            const std::size_t max_scroll = TabStripScrollMax();
            DrawTextLabel(
                dc,
                TabScrollButtonRect(false),
                L"<",
                TabControlInkColor(scroll > 0),
                0,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            DrawTextLabel(
                dc,
                TabScrollButtonRect(true),
                L">",
                TabControlInkColor(scroll < max_scroll),
                0,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        PaintSearchBar(dc);

        wchar_t status_text[512] = L"";
        FormatStatusText(status_text, std::size(status_text));
        DrawTextLabel(
            dc,
            layout_.status_bar,
            status_text,
            StatusBarInkColor(),
            dpi_.ScaleDip(4),
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        PaintHistoryPopupText(dc);
    }
    SelectObject(dc, old_font);
}

}  // namespace sutty
