#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sutty::terminal {

// Product-facing colour contract. libvterm types stay inside vterm_engine.cpp.
enum class ColorType : std::uint8_t {
    kDefaultForeground = 0,
    kDefaultBackground,
    kIndexed,
    kRgb,
};

struct Color {
    ColorType type = ColorType::kDefaultForeground;
    std::uint8_t index = 0;
    std::uint8_t red = 0;
    std::uint8_t green = 0;
    std::uint8_t blue = 0;
};

// Attributes are kept wider than the current render::TextCell so P3-04 can
// consume double-width/double-height and underline styles without changing
// the ScreenModel snapshot contract.
struct CellStyle {
    bool bold = false;
    std::uint8_t underline = 0;
    bool italic = false;
    bool blink = false;
    bool reverse = false;
    bool conceal = false;
    bool strike = false;
    std::uint8_t font = 0;
    bool double_width_line = false;
    std::uint8_t double_height = 0;
    bool small = false;
    std::uint8_t baseline = 0;
    Color foreground{ColorType::kDefaultForeground};
    Color background{ColorType::kDefaultBackground};
};

// Transient cell used while converting a libvterm row. It is not the storage
// format for scrollback; P1-06a stores history as UTF-8 text + style runs.
struct Cell {
    std::wstring cluster;
    std::uint8_t width_cells = 1;
    CellStyle style;
};

struct Cursor {
    unsigned row = 0;
    unsigned column = 0;
    bool visible = true;
    bool blink = true;
    std::uint8_t shape = 1;
};

// Product-facing key identity for non-text keys. Text input continues through
// WM_CHAR; this enum is for keys whose VT encoding depends on terminal modes
// (for example DECCKM). libvterm stays out of the public contract.
enum class Key : std::uint16_t {
    kNone = 0,
    kEnter,
    kTab,
    kBackspace,
    kEscape,
    kUp,
    kDown,
    kLeft,
    kRight,
    kInsert,
    kDelete,
    kHome,
    kEnd,
    kPageUp,
    kPageDown,
    kF1,
    kF2,
    kF3,
    kF4,
    kF5,
    kF6,
    kF7,
    kF8,
    kF9,
    kF10,
    kF11,
    kF12,
};

// Physical modifier state for one key event. AltGr must be filtered by the
// caller so it remains character input rather than turning into Alt+key.
struct KeyEvent {
    Key key = Key::kNone;
    bool shift = false;
    bool control = false;
    bool alt = false;
};

// Product-facing mouse identity. Button values intentionally match libvterm's
// vterm_mouse_button numbering so the worker can pass them through unchanged.
enum class MouseButton : std::uint8_t {
    kNone = 0,
    kLeft = 1,
    kMiddle = 2,
    kRight = 3,
    kWheelUp = 4,
    kWheelDown = 5,
};

enum class MouseAction : std::uint8_t {
    kMove = 0,
    kButtonDown,
    kButtonUp,
};

// One mouse event in 0-based terminal cell coordinates. The worker encodes it
// against the live terminal mode/protocol; the UI never writes wire bytes.
struct MouseEvent {
    MouseAction action = MouseAction::kMove;
    MouseButton button = MouseButton::kNone;
    unsigned row = 0;
    unsigned column = 0;
    bool shift = false;
    bool control = false;
    bool alt = false;
};

struct SnapshotRow {
    std::vector<Cell> cells;
    // Absolute line id. Primary-screen rows are stable across scrolling;
    // alternate-screen rows use 0 because they are not selection anchors.
    std::uint64_t line_id = 0;
    // libvterm flow-continuation flag: true when this row is the automatic
    // soft-wrap continuation of the previous row (not a hard newline / PS2).
    bool continuation = false;
};

// Value snapshot published to the UI. P1-06a copies only the visible rows;
// the full scrollback is never materialised here.
struct ScreenSnapshot {
    unsigned rows = 0;
    unsigned cols = 0;
    bool alt_screen = false;
    bool reverse = false;
    std::uint8_t mouse_mode = 0;
    // DEC private mode 1007 ("alternate scroll"): while on the alternate
    // screen, mouse wheel notches are translated into Up/Down keys.
    bool alternate_scroll = false;
    // True while the remote application has DEC private mode 2004 enabled.
    // The UI must wrap clipboard paste with the 200~/201~ boundary when set.
    bool bracketed_paste = false;
    Cursor cursor;
    int scroll_offset = 0;
    std::vector<SnapshotRow> lines;
};

// P1-07b: selection/copy address. line_id is the absolute primary-screen line
// id from SnapshotRow; 0 means the row is not selectable (for example alt
// screen). column is a 0-based cell column.
struct TextPoint {
    std::uint64_t line_id = 0;
    unsigned column = 0;
};

// Half-open [start, end) range. end.column is exclusive, so the focus cell is
// represented by end.column = focus.column + 1 unless focus.column is already
// the maximum unsigned value. In rectangular (block) mode, start.line_id and
// end.line_id are the inclusive top/bottom lines and [start.column,
// end.column) is applied to every covered line.
struct TextRange {
    TextPoint start{};
    TextPoint end{};
    bool rectangular = false;
};

// P3-01b: one literal search hit in a primary-screen line. end_column is
// exclusive and covers the full cell width of the last matched cluster.
struct TextMatch {
    std::uint64_t line_id = 0;
    unsigned start_column = 0;
    unsigned end_column = 0;
};

// P3-01b: capped search output. total_matches counts all hits even when the
// caller's max_matches limit stored only a prefix; matches are ordered by
// line_id and then start_column.
struct TextSearchResult {
    std::vector<TextMatch> matches;
    std::size_t total_matches = 0;
    bool truncated = false;
};

inline constexpr std::size_t kMaxSearchQueryUnits = 256;

// Row-level dirty set. P1-06a may repaint a whole frame; P1-06b can consume
// this without changing the snapshot contract.
struct ScreenDamage {
    bool full = false;
    std::vector<std::uint8_t> rows;

    bool empty() const noexcept {
        if (full) {
            return false;
        }
        for (std::uint8_t row : rows) {
            if (row != 0) {
                return false;
            }
        }
        return true;
    }

    void MarkAll(unsigned row_count) {
        (void)row_count;
        full = true;
        rows.clear();
    }

    void MarkRow(unsigned row) {
        if (row >= rows.size()) {
            rows.resize(static_cast<std::size_t>(row) + 1);
        }
        rows[row] = 1;
    }

    void Clear() noexcept {
        full = false;
        rows.clear();
    }
};

struct ScrollbackStats {
    std::size_t lines = 0;
    std::size_t bytes = 0;
    std::uint64_t total_pushes = 0;
    std::uint64_t evictions = 0;
};

enum class TerminalErrorCode : std::uint8_t {
    kNone = 0,
    kInvalidArgument,
    kNotInitialized,
    kFeedRejected,
    kAllocationFailure,
};

struct TerminalError {
    TerminalErrorCode code = TerminalErrorCode::kNone;
    // Safe diagnostic text only. Never contains terminal bytes, credentials,
    // passwords or key material.
    std::wstring detail;

    bool ok() const noexcept { return code == TerminalErrorCode::kNone; }
    void Clear() noexcept;
};

const wchar_t* TerminalErrorCodeName(TerminalErrorCode code) noexcept;

// P1-09a-3: copy a half-open range from the retained visible snapshot without
// consulting the live model. Every line_id in [start, end] must match a row in
// the snapshot; ranges that reach into scrollback fail instead of being
// partially copied. Rules match ScreenModel::CopyText: skip width_cells==0
// tails, trim trailing blank cells per line, join lines with '\n', emit UTF-8.
bool CopyVisibleText(const ScreenSnapshot& snapshot, const TextRange& range,
                     std::string* utf8, TerminalError* error = nullptr);

// RC-06-4: explicit tmux-compatible alternate-screen copy path. It shares the
// visible-text extraction rules above but accepts an alternate-screen snapshot;
// generic CopyVisibleText keeps rejecting alt screens.
bool CopyVisibleTextOnAlternateScreen(const ScreenSnapshot& snapshot,
                                      const TextRange& range,
                                      std::string* utf8,
                                      TerminalError* error = nullptr);

}  // namespace sutty::terminal
