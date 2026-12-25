#pragma once

#include "scrollback.h"
#include "terminal_types.h"

#include <vterm.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace sutty::terminal {

// Internal libvterm adapter. It owns the C objects and translates screen
// callbacks into product damage/cursor/mode state. The public ScreenModel
// header does not include this file.
class VTermEngine {
public:
    VTermEngine(unsigned rows, unsigned cols);
    ~VTermEngine();

    VTermEngine(const VTermEngine&) = delete;
    VTermEngine& operator=(const VTermEngine&) = delete;

    // Feeds a chunk and drains any libvterm query response into `response`.
    // The response is replaced, not appended, and may be empty. A null
    // response drains the buffer without exposing it.
    bool Feed(std::string_view bytes, std::string* response);
    // Encodes one non-text key using libvterm's current terminal modes.
    // `sequence` is replaced, not appended, and may be empty for a no-op key.
    bool EncodeKey(const KeyEvent& event, std::string* sequence);
    // Encodes one mouse action using libvterm's current mouse mode/protocol.
    // Coordinates are 0-based cells and must lie inside the current screen.
    // A move/button no-op still succeeds with an empty sequence.
    bool EncodeMouse(const MouseEvent& event, std::string* sequence);
    bool Resize(unsigned rows, unsigned cols);
    void Reset();

    // Reads one screen cell. Returns false only when the position is outside
    // the current screen or libvterm rejects the query.
    bool CellAt(unsigned row, unsigned column, Cell* out) const;

    // True when the row is an automatic soft-wrap continuation of the row
    // above it. Hard newlines and secondary prompts are not continuations.
    bool line_continuation(unsigned row) const noexcept;

    Cursor cursor() const noexcept;
    unsigned rows() const noexcept { return rows_; }
    unsigned cols() const noexcept { return cols_; }
    bool alt_screen() const noexcept { return alt_screen_; }
    bool reverse() const noexcept { return reverse_; }
    std::uint8_t mouse_mode() const noexcept { return mouse_mode_; }
    // DEC private mode 2004 ("bracketed paste"). libvterm keeps the bit in
    // its state but exposes no public getter in 0.3.3; this adapter reads the
    // pinned implementation's state directly.
    bool bracketed_paste() const noexcept;
    // DEC private mode 1007 ("alternate scroll"). Parsed by this adapter from
    // the raw stream because libvterm 0.3.3 does not expose this mode.
    bool alternate_scroll() const noexcept { return alternate_scroll_; }
    // Last OSC 7 (file://host/path) working directory reported by the shell.
    // Empty until the shell emits it; the bytes are UTF-8.
    std::string current_directory_utf8() const { return current_directory_utf8_; }

    // Primary-screen line ids. first_live is the id of the top visible row;
    // same-height resize keeps the bottom id stable across push/pop.
    std::uint64_t first_live_line_id() const noexcept {
        return first_live_line_id_;
    }
    std::uint64_t next_line_id() const noexcept { return next_line_id_; }

    std::size_t scrollback_size() const noexcept { return scrollback_.size(); }
    ScrollbackStats scrollback_stats() const noexcept;
    bool SetScrollbackLimits(std::size_t max_lines, std::size_t byte_budget);
    void ClearScrollback() noexcept;
    const Scrollback& scrollback() const noexcept { return scrollback_; }
    Scrollback& scrollback() noexcept { return scrollback_; }

    ScreenDamage TakeDamage();

private:
    static int OnDamage(VTermRect rect, void* user);
    static int OnMoveRect(VTermRect dest, VTermRect src, void* user);
    static int OnMoveCursor(VTermPos pos, VTermPos oldpos, int visible, void* user);
    static int OnSetTermProp(VTermProp prop, VTermValue* value, void* user);
    static int OnBell(void* user);
    static int OnResize(int rows, int cols, void* user);
    static int OnScrollbackPush(int cols, const VTermScreenCell* cells, void* user);
    static int OnScrollbackPop(int cols, VTermScreenCell* cells, void* user);
    static int OnScrollbackClear(void* user);
    static int OnOsc(int command, VTermStringFragment frag, void* user);
    void FinishOsc7();
    void ScanAlternateScrollModes(std::string_view bytes) noexcept;
    void FinishCsiMode(unsigned char final_byte) noexcept;
    void ResetAlternateScrollState() noexcept;

    void MarkRows(int first_row, int end_row);
    void MarkAll();
    void DrainOutput(std::string* response);
    void UpdateNextLineId() noexcept;

    VTerm* vt_ = nullptr;
    VTermScreen* screen_ = nullptr;
    VTermState* state_ = nullptr;
    unsigned rows_ = 0;
    unsigned cols_ = 0;
    Cursor cursor_;
    bool alt_screen_ = false;
    bool reverse_ = false;
    std::uint8_t mouse_mode_ = 0;
    std::uint64_t first_live_line_id_ = 1;
    std::uint64_t next_line_id_ = 1;
    Scrollback scrollback_;
    ScreenDamage damage_;
    std::string current_directory_utf8_;
    char osc7_buffer_[2048]{};
    std::size_t osc7_length_ = 0;
    bool osc7_overflow_ = false;

    enum class ModeParseState : std::uint8_t {
        kGround,
        kEscape,
        kCsi,
        kOsc,
        kOscEscape,
        kString,
        kStringEscape,
    };
    ModeParseState mode_parse_state_ = ModeParseState::kGround;
    char csi_params_[64]{};
    std::size_t csi_params_length_ = 0;
    bool csi_private_ = false;
    bool csi_invalid_ = false;
    bool csi_first_ = true;
    bool alternate_scroll_ = false;
};

}  // namespace sutty::terminal
