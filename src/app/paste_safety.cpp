#include "paste_safety.h"

namespace sutty::app {

namespace {

constexpr std::uint32_t kReplacementSentinel = 0xFFFFFFFFu;

// Decodes one UTF-8 code point starting at index. Returns the number of bytes
// consumed (at least 1). Invalid sequences consume a single byte and yield the
// sentinel so that they are never classified as control characters.
std::size_t DecodeUtf8(std::string_view text, std::size_t index,
                       std::uint32_t* code_point) noexcept
{
    const auto byte = [&text](std::size_t at) noexcept -> std::uint8_t {
        return static_cast<std::uint8_t>(text[at]);
    };

    const std::uint8_t first = byte(index);
    if (first < 0x80) {
        *code_point = first;
        return 1;
    }

    std::size_t extra = 0;
    std::uint32_t value = 0;
    std::uint32_t minimum = 0;
    if (first >= 0xC2 && first <= 0xDF) {
        extra = 1;
        value = first & 0x1Fu;
        minimum = 0x80u;
    } else if (first >= 0xE0 && first <= 0xEF) {
        extra = 2;
        value = first & 0x0Fu;
        minimum = 0x800u;
    } else if (first >= 0xF0 && first <= 0xF4) {
        extra = 3;
        value = first & 0x07u;
        minimum = 0x10000u;
    } else {
        *code_point = kReplacementSentinel;
        return 1;
    }

    if (index + extra >= text.size()) {
        *code_point = kReplacementSentinel;
        return 1;
    }
    for (std::size_t offset = 1; offset <= extra; ++offset) {
        const std::uint8_t next = byte(index + offset);
        if ((next & 0xC0) != 0x80) {
            *code_point = kReplacementSentinel;
            return 1;
        }
        value = (value << 6) | (next & 0x3Fu);
    }
    if (value < minimum || value > 0x10FFFFu ||
        (value >= 0xD800u && value <= 0xDFFFu)) {
        *code_point = kReplacementSentinel;
        return 1;
    }
    *code_point = value;
    return extra + 1;
}

bool ClassifyControl(std::uint32_t code_point,
                     PasteControlKind* kind) noexcept
{
    if (code_point == 0x1B) {
        *kind = PasteControlKind::kEscape;
        return true;
    }
    if (code_point == 0x09 || code_point == 0x0A || code_point == 0x0D) {
        return false;
    }
    if (code_point < 0x20) {
        *kind = PasteControlKind::kC0;
        return true;
    }
    if (code_point == 0x7F) {
        *kind = PasteControlKind::kDel;
        return true;
    }
    if (code_point >= 0x80 && code_point <= 0x9F) {
        *kind = PasteControlKind::kC1;
        return true;
    }
    return false;
}

}  // namespace

PasteSafetyInfo ClassifyPaste(std::string_view utf8) noexcept
{
    PasteSafetyInfo info;
    if (utf8.empty()) {
        return info;
    }

    info.line_count = 1;
    std::size_t index = 0;
    while (index < utf8.size()) {
        std::uint32_t code_point = 0;
        index += DecodeUtf8(utf8, index, &code_point);
        if (code_point == kReplacementSentinel) {
            continue;
        }
        if (code_point == 0x0A || code_point == 0x0D) {
            // Clipboard normalization emits '\r' for every line break, so CR
            // must count as a line break rather than a C0 control. A CRLF pair
            // is still one break.
            ++info.line_count;
            if (code_point == 0x0D && index < utf8.size() &&
                static_cast<unsigned char>(utf8[index]) == 0x0A) {
                ++index;
            }
            continue;
        }
        PasteControlKind kind = PasteControlKind::kNone;
        if (!ClassifyControl(code_point, &kind)) {
            continue;
        }
        if (!info.control_chars) {
            info.first_control = code_point;
            info.first_kind = kind;
        }
        info.control_chars = true;
        ++info.control_count;
        if (kind == PasteControlKind::kEscape) {
            info.has_escape = true;
            ++info.escape_count;
        }
    }
    info.multiline = info.line_count > 1;
    return info;
}

bool PasteNeedsConfirmation(const PasteSafetyInfo& info,
                            bool bracketed_paste) noexcept
{
    if (!bracketed_paste && info.control_chars) {
        return true;
    }
    if (info.multiline && (!bracketed_paste || info.control_chars)) {
        return true;
    }
    return false;
}

const char* PasteControlKindName(PasteControlKind kind) noexcept
{
    switch (kind) {
        case PasteControlKind::kC0:
            return "C0";
        case PasteControlKind::kDel:
            return "DEL";
        case PasteControlKind::kC1:
            return "C1";
        case PasteControlKind::kEscape:
            return "ESC";
        case PasteControlKind::kNone:
            break;
    }
    return "none";
}

}  // namespace sutty::app
