#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace sutty::app {

// Classification of the first dangerous code point found in pasted text.
enum class PasteControlKind : std::uint8_t {
    kNone = 0,
    kC0,
    kDel,
    kC1,
    kEscape,
};

// Pure result of scanning normalized UTF-8 clipboard text. The scanner never
// allocates and never throws; invalid UTF-8 bytes are skipped so that a caller
// which already validated the text cannot be surprised here.
struct PasteSafetyInfo {
    bool multiline = false;
    bool control_chars = false;
    bool has_escape = false;
    // Empty text reports 0 lines; otherwise the number of '\n' plus one.
    std::size_t line_count = 0;
    // C0 (except TAB/LF), DEL, C1 and ESC. ESC is also counted separately.
    std::size_t control_count = 0;
    std::size_t escape_count = 0;
    std::uint32_t first_control = 0;
    PasteControlKind first_kind = PasteControlKind::kNone;
};

// Scans text that has already been normalized for the PTY: line breaks are
// '\r' (the clipboard normalizer emits CR) or '\n', and a CRLF pair counts as
// one break. '\t' is allowed; everything else in C0, plus DEL and C1, is a
// control character. With bracketed paste enabled control characters are
// literal payload, so a single-line paste never asks; a multi-line paste only
// asks when it also carries control characters.
PasteSafetyInfo ClassifyPaste(std::string_view utf8) noexcept;

bool PasteNeedsConfirmation(const PasteSafetyInfo& info,
                            bool bracketed_paste) noexcept;

const char* PasteControlKindName(PasteControlKind kind) noexcept;

}  // namespace sutty::app
