#include "paste_safety.h"

#include <cstdint>
#include <cstdio>
#include <string_view>

using sutty::app::ClassifyPaste;
using sutty::app::PasteControlKind;
using sutty::app::PasteNeedsConfirmation;
using sutty::app::PasteSafetyInfo;

namespace {

bool Expect(const char* name, const PasteSafetyInfo& info, bool multiline,
            bool control, std::size_t lines, std::size_t controls,
            std::uint32_t first, PasteControlKind kind) {
    const bool ok = info.multiline == multiline &&
                    info.control_chars == control &&
                    info.line_count == lines &&
                    info.control_count == controls &&
                    info.first_control == first && info.first_kind == kind;
    if (!ok) {
        std::printf("paste_safety_case=%s exit=1\n", name);
    }
    return ok;
}

bool TestPlainText() {
    const PasteSafetyInfo empty = ClassifyPaste(std::string_view());
    const PasteSafetyInfo single = ClassifyPaste("abc");
    const PasteSafetyInfo tabs = ClassifyPaste("a\tb");
    const PasteSafetyInfo cjk = ClassifyPaste("\xE4\xB8\xAD\xE6\x96\x87");
    const PasteSafetyInfo emoji = ClassifyPaste("\xF0\x9F\x98\x80");
    return Expect("empty", empty, false, false, 0, 0, 0, PasteControlKind::kNone) &&
           Expect("single", single, false, false, 1, 0, 0, PasteControlKind::kNone) &&
           Expect("tabs", tabs, false, false, 1, 0, 0, PasteControlKind::kNone) &&
           Expect("cjk", cjk, false, false, 1, 0, 0, PasteControlKind::kNone) &&
           Expect("emoji", emoji, false, false, 1, 0, 0, PasteControlKind::kNone);
}

bool TestMultiline() {
    const PasteSafetyInfo two = ClassifyPaste("a\nb");
    const PasteSafetyInfo trailing = ClassifyPaste("abc\n");
    const PasteSafetyInfo many = ClassifyPaste("1\n2\n3\n4");
    // The clipboard normalizer emits CR, so CR must be a line break, and a
    // CRLF pair must still count once.
    const PasteSafetyInfo cr_two = ClassifyPaste("a\rb");
    const PasteSafetyInfo crlf_pair = ClassifyPaste("a\r\nb");
    const PasteSafetyInfo cr_trailing = ClassifyPaste("abc\r");
    return Expect("two_lines", two, true, false, 2, 0, 0, PasteControlKind::kNone) &&
           Expect("trailing_newline", trailing, true, false, 2, 0, 0, PasteControlKind::kNone) &&
           Expect("four_lines", many, true, false, 4, 0, 0, PasteControlKind::kNone) &&
           Expect("cr_two_lines", cr_two, true, false, 2, 0, 0, PasteControlKind::kNone) &&
           Expect("crlf_one_break", crlf_pair, true, false, 2, 0, 0, PasteControlKind::kNone) &&
           Expect("cr_trailing", cr_trailing, true, false, 2, 0, 0, PasteControlKind::kNone);
}

bool TestControlCharacters() {
    const PasteSafetyInfo c0 = ClassifyPaste(std::string_view("\x00", 1));
    const PasteSafetyInfo del = ClassifyPaste(std::string_view("\x7F", 1));
    const PasteSafetyInfo c1 = ClassifyPaste("\xC2\x85");
    const PasteSafetyInfo esc = ClassifyPaste("a\x1b[31mb");
    const PasteSafetyInfo mixed = ClassifyPaste(std::string_view("a\x1b" "b\x00" "c", 5));
    return Expect("nul", c0, false, true, 1, 1, 0x00, PasteControlKind::kC0) &&
           Expect("del", del, false, true, 1, 1, 0x7F, PasteControlKind::kDel) &&
           Expect("c1_nel", c1, false, true, 1, 1, 0x85, PasteControlKind::kC1) &&
           Expect("escape", esc, false, true, 1, 1, 0x1B, PasteControlKind::kEscape) &&
           Expect("mixed", mixed, false, true, 1, 2, 0x1B, PasteControlKind::kEscape);
}

bool TestInvalidUtf8() {
    const PasteSafetyInfo truncated = ClassifyPaste(std::string_view("\xE4\xB8", 2));
    const PasteSafetyInfo lone = ClassifyPaste(std::string_view("\xFF", 1));
    const PasteSafetyInfo overlong = ClassifyPaste(std::string_view("\xC0\x80", 2));
    return Expect("truncated", truncated, false, false, 1, 0, 0, PasteControlKind::kNone) &&
           Expect("lone_ff", lone, false, false, 1, 0, 0, PasteControlKind::kNone) &&
           Expect("overlong", overlong, false, false, 1, 0, 0, PasteControlKind::kNone);
}

bool TestConfirmationMatrix() {
    const PasteSafetyInfo plain = ClassifyPaste("abc");
    const PasteSafetyInfo multi = ClassifyPaste("a\nb");
    const PasteSafetyInfo cr_multi = ClassifyPaste("a\rb");
    const PasteSafetyInfo control = ClassifyPaste("a\x1b" "b");
    const PasteSafetyInfo multi_control = ClassifyPaste("a\x1b" "\nb");
    const bool ok =
        !PasteNeedsConfirmation(plain, false) &&
        !PasteNeedsConfirmation(plain, true) &&
        PasteNeedsConfirmation(multi, false) &&
        !PasteNeedsConfirmation(multi, true) &&
        PasteNeedsConfirmation(cr_multi, false) &&
        !PasteNeedsConfirmation(cr_multi, true) &&
        PasteNeedsConfirmation(control, false) &&
        !PasteNeedsConfirmation(control, true) &&
        PasteNeedsConfirmation(multi_control, false) &&
        PasteNeedsConfirmation(multi_control, true);
    if (!ok) {
        std::printf("paste_safety_case=confirm_matrix exit=1\n");
    }
    return ok;
}

bool TestKindNames() {
    const bool ok =
        std::string_view(sutty::app::PasteControlKindName(PasteControlKind::kC0)) == "C0" &&
        std::string_view(sutty::app::PasteControlKindName(PasteControlKind::kDel)) == "DEL" &&
        std::string_view(sutty::app::PasteControlKindName(PasteControlKind::kC1)) == "C1" &&
        std::string_view(sutty::app::PasteControlKindName(PasteControlKind::kEscape)) == "ESC" &&
        std::string_view(sutty::app::PasteControlKindName(PasteControlKind::kNone)) == "none";
    if (!ok) {
        std::printf("paste_safety_case=kind_names exit=1\n");
    }
    return ok;
}

}  // namespace

int main() {
    const bool plain = TestPlainText();
    const bool multiline = TestMultiline();
    const bool control = TestControlCharacters();
    const bool invalid = TestInvalidUtf8();
    const bool confirm = TestConfirmationMatrix();
    const bool names = TestKindNames();
    const bool pass = plain && multiline && control && invalid && confirm && names;
    std::printf(
        "paste_safety plain=%d multiline=%d control=%d invalid=%d confirm=%d "
        "names=%d exit=%d\n",
        plain ? 1 : 0, multiline ? 1 : 0, control ? 1 : 0, invalid ? 1 : 0,
        confirm ? 1 : 0, names ? 1 : 0, pass ? 0 : 1);
    return pass ? 0 : 1;
}
