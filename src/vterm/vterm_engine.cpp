#include "vterm_engine.h"
#include "vterm_internal.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>

namespace sutty::terminal {

namespace {

constexpr unsigned kMaxDimension = 10000;
// libvterm's output buffer is 4096 bytes and silently drops output when full.
// Feed in small slices so dense terminal queries cannot overflow it between
// drains.
constexpr std::size_t kFeedSliceBytes = 256;

VTermKey ToVTermKey(Key key)
{
    switch (key) {
    case Key::kEnter:
        return VTERM_KEY_ENTER;
    case Key::kTab:
        return VTERM_KEY_TAB;
    case Key::kBackspace:
        return VTERM_KEY_BACKSPACE;
    case Key::kEscape:
        return VTERM_KEY_ESCAPE;
    case Key::kUp:
        return VTERM_KEY_UP;
    case Key::kDown:
        return VTERM_KEY_DOWN;
    case Key::kLeft:
        return VTERM_KEY_LEFT;
    case Key::kRight:
        return VTERM_KEY_RIGHT;
    case Key::kInsert:
        return VTERM_KEY_INS;
    case Key::kDelete:
        return VTERM_KEY_DEL;
    case Key::kHome:
        return VTERM_KEY_HOME;
    case Key::kEnd:
        return VTERM_KEY_END;
    case Key::kPageUp:
        return VTERM_KEY_PAGEUP;
    case Key::kPageDown:
        return VTERM_KEY_PAGEDOWN;
    default:
        break;
    }

    if (key >= Key::kF1 && key <= Key::kF12) {
        const int index =
            static_cast<int>(key) - static_cast<int>(Key::kF1) + 1;
        return static_cast<VTermKey>(VTERM_KEY_FUNCTION(index));
    }
    return VTERM_KEY_NONE;
}

VTermModifier ToVTermModifier(bool shift, bool control, bool alt)
{
    int modifier = 0;
    if (shift) {
        modifier |= VTERM_MOD_SHIFT;
    }
    if (control) {
        modifier |= VTERM_MOD_CTRL;
    }
    if (alt) {
        modifier |= VTERM_MOD_ALT;
    }
    return static_cast<VTermModifier>(modifier);
}

VTermModifier ToVTermModifier(const KeyEvent& event)
{
    return ToVTermModifier(event.shift, event.control, event.alt);
}

VTermModifier ToVTermModifier(const MouseEvent& event)
{
    return ToVTermModifier(event.shift, event.control, event.alt);
}

VTermEngine* From(void* user)
{
    return static_cast<VTermEngine*>(user);
}

void AppendUtf16(std::wstring& text, std::uint32_t codepoint)
{
    if (codepoint <= 0xFFFFu) {
        text.push_back(static_cast<wchar_t>(codepoint));
        return;
    }

    codepoint -= 0x10000u;
    text.push_back(static_cast<wchar_t>(0xD800u + (codepoint >> 10)));
    text.push_back(static_cast<wchar_t>(0xDC00u + (codepoint & 0x3FFu)));
}

Color ColorFromVTerm(const VTermColor& color)
{
    Color out;
    if (VTERM_COLOR_IS_DEFAULT_FG(&color)) {
        out.type = ColorType::kDefaultForeground;
    } else if (VTERM_COLOR_IS_DEFAULT_BG(&color)) {
        out.type = ColorType::kDefaultBackground;
    } else if (VTERM_COLOR_IS_INDEXED(&color)) {
        out.type = ColorType::kIndexed;
        out.index = color.indexed.idx;
    } else {
        out.type = ColorType::kRgb;
        out.red = color.rgb.red;
        out.green = color.rgb.green;
        out.blue = color.rgb.blue;
    }
    return out;
}

CellStyle StyleFromVTerm(const VTermScreenCell& raw, bool global_reverse)
{
    CellStyle style;
    style.bold = raw.attrs.bold != 0;
    style.underline = static_cast<std::uint8_t>(raw.attrs.underline);
    style.italic = raw.attrs.italic != 0;
    style.blink = raw.attrs.blink != 0;
    // libvterm exports attrs.reverse with the screen's global reverse already
    // XORed in (screen.c: vterm_screen_get_cell). Normalize it back to the
    // real cell-level SGR 7/27 bit; ConvertScreenCell applies DECSCNM once.
    style.reverse = (raw.attrs.reverse != 0) ^ global_reverse;
    style.conceal = raw.attrs.conceal != 0;
    style.strike = raw.attrs.strike != 0;
    style.font = static_cast<std::uint8_t>(raw.attrs.font);
    style.double_width_line = raw.attrs.dwl != 0;
    style.double_height = static_cast<std::uint8_t>(raw.attrs.dhl);
    style.small = raw.attrs.small != 0;
    style.baseline = static_cast<std::uint8_t>(raw.attrs.baseline);
    style.foreground = ColorFromVTerm(raw.fg);
    style.background = ColorFromVTerm(raw.bg);
    return style;
}

Cell CellFromVTerm(const VTermScreenCell& raw, bool global_reverse)
{
    Cell cell;
    cell.style = StyleFromVTerm(raw, global_reverse);

    // libvterm uses U+FFFFFFFF as the continuation sentinel for the trailing
    // cell of a double-width glyph. It is not text.
    if (raw.chars[0] == 0xFFFFFFFFu) {
        cell.width_cells = 0;
        return cell;
    }

    for (int i = 0; i < VTERM_MAX_CHARS_PER_CELL; ++i) {
        const std::uint32_t codepoint = raw.chars[i];
        if (codepoint == 0 || codepoint == 0xFFFFFFFFu) {
            break;
        }
        AppendUtf16(cell.cluster, codepoint);
    }

    const int width = static_cast<int>(raw.width);
    if (width <= 0) {
        cell.width_cells = 0;
        cell.cluster.clear();
        return cell;
    }

    cell.width_cells = width >= 2 ? 2 : 1;
    if (cell.cluster.empty()) {
        cell.cluster = L" ";
    }
    return cell;
}

VTermColor ColorToVTerm(const Color& color)
{
    VTermColor out{};
    switch (color.type) {
    case ColorType::kDefaultForeground:
        out.type = VTERM_COLOR_DEFAULT_FG;
        break;
    case ColorType::kDefaultBackground:
        out.type = VTERM_COLOR_DEFAULT_BG;
        break;
    case ColorType::kIndexed:
        out.type = VTERM_COLOR_INDEXED;
        out.indexed.idx = color.index;
        break;
    case ColorType::kRgb:
        out.type = VTERM_COLOR_RGB;
        out.rgb.red = color.red;
        out.rgb.green = color.green;
        out.rgb.blue = color.blue;
        break;
    }
    return out;
}

bool NextCodepoint(const std::wstring& text, std::size_t* index,
                   std::uint32_t* codepoint)
{
    if (index == nullptr || codepoint == nullptr || *index >= text.size()) {
        return false;
    }

    std::uint32_t value = static_cast<std::uint32_t>(text[*index]);
    ++(*index);
    if constexpr (sizeof(wchar_t) == 2) {
        if (value >= 0xD800u && value <= 0xDBFFu && *index < text.size()) {
            const std::uint32_t low = static_cast<std::uint32_t>(text[*index]);
            if (low >= 0xDC00u && low <= 0xDFFFu) {
                value = 0x10000u + ((value - 0xD800u) << 10) + (low - 0xDC00u);
                ++(*index);
            }
        }
    }
    if (value > 0x10FFFFu || (value >= 0xD800u && value <= 0xDFFFu)) {
        value = 0xFFFDu;
    }
    *codepoint = value;
    return true;
}

VTermScreenCell VTermCellFromCell(const Cell& source)
{
    VTermScreenCell dest{};
    dest.fg.type = VTERM_COLOR_DEFAULT_FG;
    dest.bg.type = VTERM_COLOR_DEFAULT_BG;

    if (source.width_cells == 0) {
        dest.chars[0] = 0xFFFFFFFFu;
        dest.width = 0;
    } else {
        std::size_t index = 0;
        int count = 0;
        while (count < VTERM_MAX_CHARS_PER_CELL &&
               NextCodepoint(source.cluster, &index, &dest.chars[count])) {
            ++count;
        }
        dest.width = source.width_cells >= 2 ? 2 : 1;
    }

    const CellStyle& style = source.style;
    dest.attrs.bold = style.bold ? 1u : 0u;
    dest.attrs.underline = style.underline;
    dest.attrs.italic = style.italic ? 1u : 0u;
    dest.attrs.blink = style.blink ? 1u : 0u;
    dest.attrs.reverse = style.reverse ? 1u : 0u;
    dest.attrs.conceal = style.conceal ? 1u : 0u;
    dest.attrs.strike = style.strike ? 1u : 0u;
    dest.attrs.font = style.font & 0x0Fu;
    dest.attrs.dwl = style.double_width_line ? 1u : 0u;
    dest.attrs.dhl = style.double_height & 0x03u;
    dest.attrs.small = style.small ? 1u : 0u;
    dest.attrs.baseline = style.baseline & 0x03u;
    dest.fg = ColorToVTerm(style.foreground);
    dest.bg = ColorToVTerm(style.background);
    return dest;
}

}  // namespace

VTermEngine::VTermEngine(unsigned rows, unsigned cols)
    : rows_(rows), cols_(cols)
{
    if (rows == 0 || cols == 0 || rows > kMaxDimension || cols > kMaxDimension) {
        throw std::invalid_argument("VTermEngine requires 1..10000 rows and cols");
    }

    vt_ = vterm_new(static_cast<int>(rows), static_cast<int>(cols));
    if (vt_ == nullptr) {
        throw std::runtime_error("vterm_new failed");
    }

    vterm_set_utf8(vt_, 1);

    screen_ = vterm_obtain_screen(vt_);
    state_ = vterm_obtain_state(vt_);
    if (screen_ == nullptr || state_ == nullptr) {
        vterm_free(vt_);
        vt_ = nullptr;
        screen_ = nullptr;
        state_ = nullptr;
        throw std::runtime_error("vterm screen/state allocation failed");
    }

    static const VTermScreenCallbacks callbacks = {
        &VTermEngine::OnDamage,
        &VTermEngine::OnMoveRect,
        &VTermEngine::OnMoveCursor,
        &VTermEngine::OnSetTermProp,
        &VTermEngine::OnBell,
        &VTermEngine::OnResize,
        &VTermEngine::OnScrollbackPush,
        &VTermEngine::OnScrollbackPop,
        &VTermEngine::OnScrollbackClear,
    };

    vterm_screen_enable_altscreen(screen_, 1);
    vterm_screen_set_callbacks(screen_, &callbacks, this);
    // OSC 7 (file://host/path) is not a screen property. libvterm forwards
    // unrecognised OSC strings here, which lets the shell report its cwd
    // without the adapter parsing the raw byte stream.
    static const VTermStateFallbacks fallbacks = [] {
        VTermStateFallbacks value{};
        value.osc = &VTermEngine::OnOsc;
        return value;
    }();
    vterm_screen_set_unrecognised_fallbacks(screen_, &fallbacks, this);
    vterm_screen_set_damage_merge(screen_, VTERM_DAMAGE_ROW);
    vterm_screen_reset(screen_, 1);

    cursor_.row = 0;
    cursor_.column = 0;
    cursor_.visible = true;
    cursor_.blink = true;
    cursor_.shape = 1;
    first_live_line_id_ = 1;
    next_line_id_ = static_cast<std::uint64_t>(rows_) + 1;
    damage_.rows.assign(rows_, 0);
    damage_.full = true;
}

VTermEngine::~VTermEngine()
{
    if (vt_ != nullptr) {
        vterm_free(vt_);
        vt_ = nullptr;
        screen_ = nullptr;
        state_ = nullptr;
    }
}

bool VTermEngine::Feed(std::string_view bytes, std::string* response)
{
    if (response != nullptr) {
        response->clear();
    }
    if (vt_ == nullptr || screen_ == nullptr) {
        return false;
    }

    std::size_t consumed_total = 0;
    while (consumed_total < bytes.size()) {
        const std::size_t remaining = bytes.size() - consumed_total;
        const std::size_t slice = std::min(remaining, kFeedSliceBytes);
        const char* chunk = bytes.data() + consumed_total;
        const std::size_t consumed = vterm_input_write(vt_, chunk, slice);
        if (consumed > 0) {
            ScanAlternateScrollModes(std::string_view(chunk, consumed));
        }
        DrainOutput(response);
        consumed_total += consumed;
        if (consumed < slice) {
            break;
        }
    }
    vterm_screen_flush_damage(screen_);
    return consumed_total == bytes.size();
}

bool VTermEngine::EncodeKey(const KeyEvent& event, std::string* sequence)
{
    if (sequence != nullptr) {
        sequence->clear();
    }
    if (vt_ == nullptr || screen_ == nullptr) {
        return false;
    }

    const VTermKey key = ToVTermKey(event.key);
    if (key == VTERM_KEY_NONE) {
        return false;
    }
    vterm_keyboard_key(vt_, key, ToVTermModifier(event));
    DrainOutput(sequence);
    return true;
}

bool VTermEngine::EncodeMouse(const MouseEvent& event, std::string* sequence)
{
    if (sequence != nullptr) {
        sequence->clear();
    }
    if (vt_ == nullptr || screen_ == nullptr ||
        event.row >= rows_ || event.column >= cols_) {
        return false;
    }

    const int button = static_cast<int>(event.button);
    if (event.action != MouseAction::kMove &&
        (button < static_cast<int>(MouseButton::kLeft) ||
         button > static_cast<int>(MouseButton::kWheelDown))) {
        return false;
    }

    // libvterm tracks the last mouse position for button events. Move first so
    // press/release and drag reports all carry the current cell.
    vterm_mouse_move(vt_, static_cast<int>(event.row),
                     static_cast<int>(event.column),
                     ToVTermModifier(event));
    if (event.action != MouseAction::kMove) {
        vterm_mouse_button(vt_, button,
                           event.action == MouseAction::kButtonDown,
                           ToVTermModifier(event));
    }
    DrainOutput(sequence);
    return true;
}

bool VTermEngine::bracketed_paste() const noexcept
{
    return state_ != nullptr && state_->mode.bracketpaste != 0;
}

bool VTermEngine::Resize(unsigned rows, unsigned cols)
{
    if (vt_ == nullptr || screen_ == nullptr) {
        return false;
    }
    if (rows == 0 || cols == 0 || rows > kMaxDimension || cols > kMaxDimension) {
        return false;
    }

    vterm_set_size(vt_, static_cast<int>(rows), static_cast<int>(cols));
    rows_ = rows;
    cols_ = cols;
    vterm_screen_flush_damage(screen_);
    UpdateNextLineId();
    MarkAll();
    return true;
}

void VTermEngine::ResetAlternateScrollState() noexcept
{
    alternate_scroll_ = false;
    mode_parse_state_ = ModeParseState::kGround;
    csi_params_length_ = 0;
    csi_private_ = false;
    csi_invalid_ = false;
    csi_first_ = true;
}

void VTermEngine::ScanAlternateScrollModes(std::string_view bytes) noexcept
{
    for (const char raw : bytes) {
        const unsigned char ch = static_cast<unsigned char>(raw);
        switch (mode_parse_state_) {
        case ModeParseState::kGround:
            if (ch == 0x1Bu) {
                mode_parse_state_ = ModeParseState::kEscape;
            }
            break;
        case ModeParseState::kEscape:
            if (ch == '[') {
                mode_parse_state_ = ModeParseState::kCsi;
                csi_params_length_ = 0;
                csi_private_ = false;
                csi_invalid_ = false;
                csi_first_ = true;
            } else if (ch == ']') {
                mode_parse_state_ = ModeParseState::kOsc;
            } else if (ch == 'P' || ch == 'X' || ch == '^' || ch == '_') {
                mode_parse_state_ = ModeParseState::kString;
            } else if (ch == 'c') {
                // RIS (ESC c) resets the terminal modes.
                alternate_scroll_ = false;
                mode_parse_state_ = ModeParseState::kGround;
            } else if (ch == 0x1Bu) {
                mode_parse_state_ = ModeParseState::kEscape;
            } else {
                mode_parse_state_ = ModeParseState::kGround;
            }
            break;
        case ModeParseState::kCsi:
            if (ch == 0x1Bu) {
                mode_parse_state_ = ModeParseState::kEscape;
            } else if (ch < 0x20u || ch == 0x7Fu) {
                // Ignore C0 controls and DEL inside a CSI sequence.
            } else if (ch >= 0x40u && ch <= 0x7Eu) {
                FinishCsiMode(ch);
                mode_parse_state_ = ModeParseState::kGround;
            } else if (csi_first_) {
                csi_first_ = false;
                if (ch == '?') {
                    csi_private_ = true;
                } else {
                    csi_invalid_ = true;
                }
            } else if (!csi_private_ ||
                       !((ch >= '0' && ch <= '9') || ch == ';')) {
                csi_invalid_ = true;
            } else if (csi_params_length_ >= sizeof(csi_params_)) {
                csi_invalid_ = true;
            } else {
                csi_params_[csi_params_length_++] = static_cast<char>(ch);
            }
            break;
        case ModeParseState::kOsc:
            if (ch == 0x07u) {
                mode_parse_state_ = ModeParseState::kGround;
            } else if (ch == 0x1Bu) {
                mode_parse_state_ = ModeParseState::kOscEscape;
            }
            break;
        case ModeParseState::kOscEscape:
            if (ch == '\\') {
                mode_parse_state_ = ModeParseState::kGround;
            } else if (ch != 0x1Bu) {
                mode_parse_state_ = ModeParseState::kOsc;
            }
            break;
        case ModeParseState::kString:
            if (ch == 0x1Bu) {
                mode_parse_state_ = ModeParseState::kStringEscape;
            }
            break;
        case ModeParseState::kStringEscape:
            if (ch == '\\') {
                mode_parse_state_ = ModeParseState::kGround;
            } else if (ch != 0x1Bu) {
                mode_parse_state_ = ModeParseState::kString;
            }
            break;
        }
    }
}

void VTermEngine::FinishCsiMode(unsigned char final_byte) noexcept
{
    if (!csi_private_ || csi_invalid_ ||
        (final_byte != 'h' && final_byte != 'l')) {
        return;
    }

    bool has_1007 = false;
    bool has_alt_screen_exit = false;
    std::size_t index = 0;
    while (index < csi_params_length_) {
        while (index < csi_params_length_ && csi_params_[index] == ';') {
            ++index;
        }
        if (index >= csi_params_length_) {
            break;
        }
        int value = 0;
        bool has_digit = false;
        while (index < csi_params_length_ &&
               csi_params_[index] >= '0' && csi_params_[index] <= '9') {
            has_digit = true;
            if (value < 1000000) {
                value = value * 10 + (csi_params_[index] - '0');
            }
            ++index;
        }
        if (!has_digit) {
            return;
        }
        if (value == 1007) {
            has_1007 = true;
        }
        if (final_byte == 'l' &&
            (value == 47 || value == 1047 || value == 1049)) {
            has_alt_screen_exit = true;
        }
        if (index < csi_params_length_ && csi_params_[index] != ';') {
            return;
        }
    }

    if (has_1007) {
        alternate_scroll_ = final_byte == 'h';
    }
    if (has_alt_screen_exit) {
        // Leaving the alternate screen resets DECSET 1007 to off.
        alternate_scroll_ = false;
    }
}

void VTermEngine::Reset()
{
    if (screen_ == nullptr) {
        return;
    }

    vterm_screen_reset(screen_, 1);
    vterm_screen_flush_damage(screen_);

    alt_screen_ = false;
    reverse_ = false;
    mouse_mode_ = 0;
    cursor_.row = 0;
    cursor_.column = 0;
    cursor_.visible = true;
    cursor_.blink = true;
    cursor_.shape = 1;
    scrollback_.Clear();
    current_directory_utf8_.clear();
    osc7_length_ = 0;
    osc7_overflow_ = false;
    ResetAlternateScrollState();
    first_live_line_id_ = 1;
    next_line_id_ = static_cast<std::uint64_t>(rows_) + 1;
    DrainOutput(nullptr);
    MarkAll();
}

bool VTermEngine::CellAt(unsigned row, unsigned column, Cell* out) const
{
    if (out == nullptr || screen_ == nullptr || row >= rows_ || column >= cols_) {
        return false;
    }

    VTermPos pos{};
    pos.row = static_cast<int>(row);
    pos.col = static_cast<int>(column);
    VTermScreenCell raw{};
    if (!vterm_screen_get_cell(screen_, pos, &raw)) {
        return false;
    }

    *out = CellFromVTerm(raw, reverse_);
    return true;
}

bool VTermEngine::line_continuation(unsigned row) const noexcept
{
    if (state_ == nullptr || row >= rows_) {
        return false;
    }
    const VTermLineInfo* info =
        vterm_state_get_lineinfo(state_, static_cast<int>(row));
    return info != nullptr && info->continuation != 0;
}

Cursor VTermEngine::cursor() const noexcept
{
    Cursor out = cursor_;
    if (state_ != nullptr) {
        VTermPos pos{};
        vterm_state_get_cursorpos(state_, &pos);
        if (pos.row >= 0) {
            out.row = static_cast<unsigned>(pos.row);
        }
        if (pos.col >= 0) {
            out.column = static_cast<unsigned>(pos.col);
        }
    }

    if (rows_ > 0 && out.row >= rows_) {
        out.row = rows_ - 1;
    }
    if (cols_ > 0 && out.column >= cols_) {
        out.column = cols_ - 1;
    }
    return out;
}

ScreenDamage VTermEngine::TakeDamage()
{
    ScreenDamage out = std::move(damage_);
    damage_ = ScreenDamage{};
    damage_.rows.assign(rows_, 0);
    return out;
}

ScrollbackStats VTermEngine::scrollback_stats() const noexcept
{
    return scrollback_.stats();
}

bool VTermEngine::SetScrollbackLimits(std::size_t max_lines,
                                      std::size_t byte_budget)
{
    if (!scrollback_.SetLimits(max_lines, byte_budget)) {
        return false;
    }
    MarkAll();
    return true;
}

void VTermEngine::ClearScrollback() noexcept
{
    scrollback_.Clear();
    MarkAll();
}

void VTermEngine::UpdateNextLineId() noexcept
{
    const std::uint64_t bottom_next =
        first_live_line_id_ + static_cast<std::uint64_t>(rows_);
    if (bottom_next > next_line_id_) {
        next_line_id_ = bottom_next;
    }
}

void VTermEngine::MarkRows(int first_row, int end_row)
{
    if (damage_.full) {
        return;
    }
    if (damage_.rows.size() < rows_) {
        damage_.full = true;
        damage_.rows.clear();
        return;
    }

    const int first = std::max(0, first_row);
    const int last = std::min(end_row, static_cast<int>(rows_));
    for (int row = first; row < last; ++row) {
        damage_.rows[static_cast<std::size_t>(row)] = 1;
    }
}

void VTermEngine::MarkAll()
{
    // Never allocate from a libvterm C callback.
    damage_.full = true;
    damage_.rows.clear();
}

void VTermEngine::DrainOutput(std::string* response)
{
    if (vt_ == nullptr) {
        return;
    }

    char buffer[256];
    for (;;) {
        const std::size_t count =
            vterm_output_read(vt_, buffer, sizeof(buffer));
        if (count == 0) {
            break;
        }
        if (response != nullptr) {
            response->append(buffer, count);
        }
    }
}

int VTermEngine::OnDamage(VTermRect rect, void* user)
{
    From(user)->MarkRows(rect.start_row, rect.end_row);
    return 1;
}

int VTermEngine::OnMoveRect(VTermRect dest, VTermRect src, void* user)
{
    (void)src;
    From(user)->MarkRows(dest.start_row, dest.end_row);
    return 1;
}

int VTermEngine::OnMoveCursor(VTermPos pos, VTermPos oldpos, int visible, void* user)
{
    auto* self = From(user);
    self->MarkRows(oldpos.row, oldpos.row + 1);
    self->MarkRows(pos.row, pos.row + 1);

    if (pos.row >= 0) {
        self->cursor_.row = static_cast<unsigned>(pos.row);
    }
    if (pos.col >= 0) {
        self->cursor_.column = static_cast<unsigned>(pos.col);
    }
    self->cursor_.visible = visible != 0;
    return 1;
}

int VTermEngine::OnSetTermProp(VTermProp prop, VTermValue* value, void* user)
{
    auto* self = From(user);
    if (value == nullptr) {
        return 0;
    }

    switch (prop) {
    case VTERM_PROP_CURSORVISIBLE:
        self->cursor_.visible = value->boolean != 0;
        self->MarkRows(static_cast<int>(self->cursor_.row),
                       static_cast<int>(self->cursor_.row) + 1);
        break;
    case VTERM_PROP_CURSORBLINK:
        self->cursor_.blink = value->boolean != 0;
        self->MarkRows(static_cast<int>(self->cursor_.row),
                       static_cast<int>(self->cursor_.row) + 1);
        break;
    case VTERM_PROP_ALTSCREEN:
        self->alt_screen_ = value->boolean != 0;
        self->MarkAll();
        break;
    case VTERM_PROP_REVERSE:
        self->reverse_ = value->boolean != 0;
        self->MarkAll();
        break;
    case VTERM_PROP_CURSORSHAPE:
        self->cursor_.shape = static_cast<std::uint8_t>(value->number);
        self->MarkRows(static_cast<int>(self->cursor_.row),
                       static_cast<int>(self->cursor_.row) + 1);
        break;
    case VTERM_PROP_MOUSE:
        self->mouse_mode_ = static_cast<std::uint8_t>(value->number);
        break;
    default:
        break;
    }
    return 1;
}

int VTermEngine::OnBell(void* user)
{
    (void)user;
    return 1;
}

int VTermEngine::OnOsc(int command, VTermStringFragment frag, void* user)
{
    auto* self = From(user);
    if (command != 7 || self == nullptr || frag.str == nullptr) {
        return 1;
    }

    try {
        if (frag.initial) {
            self->osc7_length_ = 0;
            self->osc7_overflow_ = false;
        }
        if (!self->osc7_overflow_) {
            if (frag.len > sizeof(self->osc7_buffer_) - self->osc7_length_ - 1) {
                self->osc7_overflow_ = true;
                self->osc7_length_ = 0;
            } else {
                std::memcpy(self->osc7_buffer_ + self->osc7_length_, frag.str,
                            frag.len);
                self->osc7_length_ += frag.len;
                self->osc7_buffer_[self->osc7_length_] = '\0';
            }
        }
        if (frag.final && !self->osc7_overflow_) {
            self->FinishOsc7();
        }
    } catch (...) {
        self->osc7_overflow_ = true;
    }
    return 1;
}

void VTermEngine::FinishOsc7()
{
    std::string_view raw(osc7_buffer_, osc7_length_);
    constexpr std::string_view kScheme = "file://";
    if (raw.rfind(kScheme, 0) != 0) {
        return;
    }
    raw.remove_prefix(kScheme.size());

    const std::size_t slash = raw.find('/');
    if (slash == std::string_view::npos) {
        return;
    }
    raw.remove_prefix(slash);

    std::string path;
    path.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != '%') {
            path.push_back(raw[i]);
            continue;
        }
        if (i + 2 >= raw.size()) {
            return;
        }
        const auto hex = [](char value) -> int {
            if (value >= '0' && value <= '9') {
                return value - '0';
            }
            if (value >= 'a' && value <= 'f') {
                return value - 'a' + 10;
            }
            if (value >= 'A' && value <= 'F') {
                return value - 'A' + 10;
            }
            return -1;
        };
        const int high = hex(raw[i + 1]);
        const int low = hex(raw[i + 2]);
        if (high < 0 || low < 0) {
            return;
        }
        path.push_back(static_cast<char>((high << 4) | low));
        i += 2;
    }

    if (!path.empty() && path.size() <= 1024) {
        current_directory_utf8_ = std::move(path);
    }
}

int VTermEngine::OnResize(int rows, int cols, void* user)
{
    auto* self = From(user);
    if (rows > 0) {
        self->rows_ = static_cast<unsigned>(rows);
    }
    if (cols > 0) {
        self->cols_ = static_cast<unsigned>(cols);
    }
    self->MarkAll();
    return 0;
}

int VTermEngine::OnScrollbackPush(int cols, const VTermScreenCell* cells, void* user)
{
    auto* self = From(user);
    if (cells == nullptr || cols <= 0) {
        return 1;
    }

    // Consume the line id even if the row is dropped for memory reasons. A
    // gap is preferable to reusing an id that a later snapshot may expose.
    const std::uint64_t line_id = self->first_live_line_id_++;
    // An alt-screen resize still pushes primary rows, but libvterm reads the
    // cells from the active (alt) buffer, so only the id is trustworthy.
    if (!self->alt_screen_) {
        try {
            std::vector<Cell> row;
            row.reserve(static_cast<std::size_t>(cols));
            for (int col = 0; col < cols; ++col) {
                row.push_back(CellFromVTerm(cells[col], self->reverse_));
            }
            (void)self->scrollback_.Push(line_id, static_cast<unsigned>(cols), row);
        } catch (...) {
            // libvterm callbacks must not let an allocation failure cross the C
            // boundary. The primary screen still scrolls and damage is full.
        }
    }
    self->UpdateNextLineId();
    self->MarkAll();
    return 1;
}

int VTermEngine::OnScrollbackPop(int cols, VTermScreenCell* cells, void* user)
{
    auto* self = From(user);
    if (cells == nullptr || cols <= 0 || self->scrollback_.size() == 0) {
        return 0;
    }

    // Backfill only when history is contiguous with the live top. Across a
    // gap (dropped or alt-screen push) the restored id would mislabel every
    // row below it, so refuse and let libvterm blank-fill the new rows.
    const HistoryLine* newest =
        self->scrollback_.line(self->scrollback_.size() - 1);
    if (newest == nullptr ||
        newest->line_id + 1 != self->first_live_line_id_) {
        return 0;
    }

    try {
        std::vector<Cell> row;
        std::uint64_t line_id = 0;
        if (!self->scrollback_.Pop(static_cast<unsigned>(cols), &row, &line_id)) {
            return 0;
        }
        if (line_id > 0) {
            self->first_live_line_id_ = line_id;
        } else if (self->first_live_line_id_ > 1) {
            --self->first_live_line_id_;
        }
        for (int col = 0; col < cols; ++col) {
            cells[col] = VTermCellFromCell(row[static_cast<std::size_t>(col)]);
        }
        self->UpdateNextLineId();
        self->MarkAll();
        return 1;
    } catch (...) {
        return 0;
    }
}

int VTermEngine::OnScrollbackClear(void* user)
{
    auto* self = From(user);
    try {
        self->scrollback_.Clear();
    } catch (...) {
        // Clear only destroys vector storage and should not throw; keep the
        // callback non-throwing even if an implementation detail changes.
    }
    self->MarkAll();
    return 1;
}

}  // namespace sutty::terminal
