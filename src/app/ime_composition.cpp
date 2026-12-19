#include "ime_composition.h"

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <utility>

namespace sutty {
namespace {

constexpr std::uint32_t kReplacementCharacter = 0xFFFDu;

bool IsHighSurrogate(wchar_t value) noexcept {
    return value >= 0xD800 && value <= 0xDBFF;
}

bool IsLowSurrogate(wchar_t value) noexcept {
    return value >= 0xDC00 && value <= 0xDFFF;
}

bool DecodeScalar(
    std::wstring_view text,
    std::size_t offset,
    std::uint32_t* codepoint,
    std::size_t* units) noexcept {
    if (codepoint == nullptr || units == nullptr || offset >= text.size()) {
        return false;
    }

    const wchar_t first = text[offset];
    if (IsHighSurrogate(first) && offset + 1 < text.size() &&
        IsLowSurrogate(text[offset + 1])) {
        *codepoint = 0x10000u +
                     ((static_cast<std::uint32_t>(first) - 0xD800u) << 10u) +
                     (static_cast<std::uint32_t>(text[offset + 1]) - 0xDC00u);
        *units = 2;
        return true;
    }

    if (IsHighSurrogate(first) || IsLowSurrogate(first)) {
        *codepoint = kReplacementCharacter;
        *units = 1;
        return true;
    }

    *codepoint = static_cast<std::uint32_t>(first);
    *units = 1;
    return true;
}

void AppendCodepoint(std::wstring* text, std::uint32_t codepoint) {
    if (text == nullptr) {
        return;
    }
    if (codepoint <= 0xFFFFu) {
        text->push_back(static_cast<wchar_t>(codepoint));
        return;
    }

    codepoint -= 0x10000u;
    text->push_back(static_cast<wchar_t>(0xD800u + (codepoint >> 10u)));
    text->push_back(static_cast<wchar_t>(0xDC00u + (codepoint & 0x3FFu)));
}

bool IsCombiningMark(std::uint32_t cp) noexcept {
    // Common combining/diacritic blocks. The table deliberately stays local to
    // this model so a composition can be laid out without ICU or a font.
    return (cp >= 0x0300u && cp <= 0x036Fu) ||
           (cp >= 0x0483u && cp <= 0x0489u) ||
           (cp >= 0x0591u && cp <= 0x05BDu) || cp == 0x05BFu ||
           (cp >= 0x05C1u && cp <= 0x05C2u) ||
           (cp >= 0x05C4u && cp <= 0x05C5u) || cp == 0x05C7u ||
           (cp >= 0x0610u && cp <= 0x061Au) ||
           (cp >= 0x064Bu && cp <= 0x065Fu) || cp == 0x0670u ||
           (cp >= 0x06D6u && cp <= 0x06DCu) ||
           (cp >= 0x06DFu && cp <= 0x06E4u) ||
           (cp >= 0x06E7u && cp <= 0x06E8u) ||
           (cp >= 0x06EAu && cp <= 0x06EDu) || cp == 0x0711u ||
           (cp >= 0x0730u && cp <= 0x074Au) ||
           (cp >= 0x07A6u && cp <= 0x07B0u) ||
           (cp >= 0x07EBu && cp <= 0x07F3u) ||
           (cp >= 0x0816u && cp <= 0x0819u) ||
           (cp >= 0x081Bu && cp <= 0x0823u) ||
           (cp >= 0x0825u && cp <= 0x0827u) ||
           (cp >= 0x0829u && cp <= 0x082Du) ||
           (cp >= 0x0859u && cp <= 0x085Bu) ||
           (cp >= 0x08D3u && cp <= 0x08E1u) ||
           (cp >= 0x08E3u && cp <= 0x0902u) || cp == 0x093Au ||
           cp == 0x093Cu || (cp >= 0x0941u && cp <= 0x0948u) ||
           cp == 0x094Du || (cp >= 0x0951u && cp <= 0x0957u) ||
           (cp >= 0x0962u && cp <= 0x0963u) || cp == 0x0981u ||
           cp == 0x09BCu || (cp >= 0x09C1u && cp <= 0x09C4u) ||
           cp == 0x09CDu || (cp >= 0x09E2u && cp <= 0x09E3u) ||
           (cp >= 0x0A01u && cp <= 0x0A02u) || cp == 0x0A3Cu ||
           (cp >= 0x0A41u && cp <= 0x0A42u) ||
           (cp >= 0x0A47u && cp <= 0x0A48u) ||
           (cp >= 0x0A4Bu && cp <= 0x0A4Du) || cp == 0x0A51u ||
           (cp >= 0x0A70u && cp <= 0x0A71u) || cp == 0x0A75u ||
           (cp >= 0x0A81u && cp <= 0x0A82u) || cp == 0x0ABCu ||
           (cp >= 0x0AC1u && cp <= 0x0AC5u) ||
           (cp >= 0x0AC7u && cp <= 0x0AC8u) || cp == 0x0ACDu ||
           (cp >= 0x0AE2u && cp <= 0x0AE3u) || cp == 0x0B01u ||
           cp == 0x0B3Cu || cp == 0x0B3Fu ||
           (cp >= 0x0B41u && cp <= 0x0B44u) || cp == 0x0B4Du ||
           cp == 0x0B56u || (cp >= 0x0B62u && cp <= 0x0B63u) ||
           cp == 0x0B82u || cp == 0x0BC0u || cp == 0x0BCDu ||
           cp == 0x0C00u || cp == 0x0C04u ||
           (cp >= 0x0C3Eu && cp <= 0x0C40u) ||
           (cp >= 0x0C46u && cp <= 0x0C48u) ||
           (cp >= 0x0C4Au && cp <= 0x0C4Du) ||
           (cp >= 0x0C55u && cp <= 0x0C56u) ||
           (cp >= 0x0C62u && cp <= 0x0C63u) || cp == 0x0C81u ||
           cp == 0x0CBCu || cp == 0x0CBFu || cp == 0x0CC6u ||
           (cp >= 0x0CCCu && cp <= 0x0CCDu) ||
           (cp >= 0x0CE2u && cp <= 0x0CE3u) || cp == 0x0D01u ||
           (cp >= 0x0D41u && cp <= 0x0D44u) || cp == 0x0D4Du ||
           (cp >= 0x0D62u && cp <= 0x0D63u) || cp == 0x0E31u ||
           (cp >= 0x0E34u && cp <= 0x0E3Au) ||
           (cp >= 0x0E47u && cp <= 0x0E4Eu) || cp == 0x0EB1u ||
           (cp >= 0x0EB4u && cp <= 0x0EB9u) ||
           (cp >= 0x0EBBu && cp <= 0x0EBCu) ||
           (cp >= 0x0EC8u && cp <= 0x0ECDu) ||
           (cp >= 0x0F18u && cp <= 0x0F19u) || cp == 0x0F35u ||
           cp == 0x0F37u || cp == 0x0F39u ||
           (cp >= 0x0F71u && cp <= 0x0F7Eu) ||
           (cp >= 0x0F80u && cp <= 0x0F84u) ||
           (cp >= 0x0F86u && cp <= 0x0F87u) ||
           (cp >= 0x0F8Du && cp <= 0x0F97u) ||
           (cp >= 0x0F99u && cp <= 0x0FBCu) || cp == 0x0FC6u ||
           (cp >= 0x102Du && cp <= 0x1030u) ||
           (cp >= 0x1032u && cp <= 0x1037u) ||
           (cp >= 0x1039u && cp <= 0x103Au) ||
           (cp >= 0x103Du && cp <= 0x103Eu) ||
           (cp >= 0x1058u && cp <= 0x1059u) ||
           (cp >= 0x105Eu && cp <= 0x1060u) ||
           (cp >= 0x1071u && cp <= 0x1074u) || cp == 0x1082u ||
           (cp >= 0x1085u && cp <= 0x1086u) || cp == 0x108Du ||
           cp == 0x109Du || (cp >= 0x135Du && cp <= 0x135Fu) ||
           (cp >= 0x1712u && cp <= 0x1714u) ||
           (cp >= 0x1732u && cp <= 0x1734u) ||
           (cp >= 0x1752u && cp <= 0x1753u) ||
           (cp >= 0x1772u && cp <= 0x1773u) ||
           (cp >= 0x17B4u && cp <= 0x17B5u) ||
           (cp >= 0x17B7u && cp <= 0x17BDu) || cp == 0x17C6u ||
           (cp >= 0x17C9u && cp <= 0x17D3u) || cp == 0x17DDu ||
           (cp >= 0x180Bu && cp <= 0x180Du) || cp == 0x18A9u ||
           (cp >= 0x1920u && cp <= 0x1922u) ||
           (cp >= 0x1927u && cp <= 0x1928u) || cp == 0x1932u ||
           (cp >= 0x1939u && cp <= 0x193Bu) ||
           (cp >= 0x1A17u && cp <= 0x1A18u) || cp == 0x1A1Bu ||
           cp == 0x1A56u || (cp >= 0x1A58u && cp <= 0x1A5Eu) ||
           cp == 0x1A60u || cp == 0x1A62u ||
           (cp >= 0x1A65u && cp <= 0x1A6Cu) ||
           (cp >= 0x1A73u && cp <= 0x1A7Cu) || cp == 0x1A7Fu ||
           (cp >= 0x1AB0u && cp <= 0x1AFFu) ||
           (cp >= 0x1B00u && cp <= 0x1B03u) || cp == 0x1B34u ||
           (cp >= 0x1B36u && cp <= 0x1B3Au) || cp == 0x1B3Cu ||
           cp == 0x1B42u || (cp >= 0x1B6Bu && cp <= 0x1B73u) ||
           (cp >= 0x1B80u && cp <= 0x1B81u) ||
           (cp >= 0x1BA2u && cp <= 0x1BA5u) ||
           (cp >= 0x1BA8u && cp <= 0x1BA9u) ||
           (cp >= 0x1BABu && cp <= 0x1BADu) || cp == 0x1BE6u ||
           (cp >= 0x1BE8u && cp <= 0x1BE9u) || cp == 0x1BEDu ||
           (cp >= 0x1BEFu && cp <= 0x1BF1u) ||
           (cp >= 0x1C2Cu && cp <= 0x1C33u) ||
           (cp >= 0x1C36u && cp <= 0x1C37u) ||
           (cp >= 0x1CD0u && cp <= 0x1CD2u) ||
           (cp >= 0x1CD4u && cp <= 0x1CE0u) ||
           (cp >= 0x1CE2u && cp <= 0x1CE8u) || cp == 0x1CEDu ||
           cp == 0x1CF4u || (cp >= 0x1CF8u && cp <= 0x1CF9u) ||
           (cp >= 0x1DC0u && cp <= 0x1DFFu) ||
           (cp >= 0x20D0u && cp <= 0x20FFu) ||
           (cp >= 0x302Au && cp <= 0x302Fu) ||
           (cp >= 0x3099u && cp <= 0x309Au) ||
           (cp >= 0xFE20u && cp <= 0xFE2Fu);
}

bool IsVariationSelector(std::uint32_t cp) noexcept {
    return (cp >= 0xFE00u && cp <= 0xFE0Fu) ||
           (cp >= 0xE0100u && cp <= 0xE01EFu);
}

bool IsEmojiModifier(std::uint32_t cp) noexcept {
    return cp >= 0x1F3FBu && cp <= 0x1F3FFu;
}

bool IsRegionalIndicator(std::uint32_t cp) noexcept {
    return cp >= 0x1F1E6u && cp <= 0x1F1FFu;
}

bool IsWideCodepoint(std::uint32_t cp) noexcept {
    return (cp >= 0x1100u && cp <= 0x115Fu) ||
           (cp >= 0x2E80u && cp <= 0xA4CFu) ||
           (cp >= 0xAC00u && cp <= 0xD7A3u) ||
           (cp >= 0xF900u && cp <= 0xFAFFu) ||
           (cp >= 0xFE10u && cp <= 0xFE19u) ||
           (cp >= 0xFE30u && cp <= 0xFE6Fu) ||
           (cp >= 0xFF00u && cp <= 0xFF60u) ||
           (cp >= 0xFFE0u && cp <= 0xFFE6u) ||
           (cp >= 0x1F1E6u && cp <= 0x1F1FFu) ||
           (cp >= 0x1F300u && cp <= 0x1FAFFu) ||
           cp == 0x1F004u || cp == 0x1F0CFu || cp == 0x1F18Eu ||
           (cp >= 0x1F191u && cp <= 0x1F19Au) ||
           (cp >= 0x1F200u && cp <= 0x1F320u) ||
           (cp >= 0x20000u && cp <= 0x3FFFDu);
}

struct Cluster {
    std::wstring text;
    std::uint32_t base = kReplacementCharacter;
    std::size_t start = 0;
    std::size_t end = 0;
    unsigned scalar_count = 0;
};

std::vector<Cluster> SplitClusters(std::wstring_view text) {
    std::vector<Cluster> clusters;
    bool join_next = false;

    for (std::size_t offset = 0; offset < text.size();) {
        std::uint32_t cp = kReplacementCharacter;
        std::size_t units = 1;
        if (!DecodeScalar(text, offset, &cp, &units)) {
            break;
        }

        const bool regional_pair =
            !clusters.empty() && IsRegionalIndicator(cp) &&
            clusters.back().scalar_count == 1 &&
            IsRegionalIndicator(clusters.back().base);
        const bool continuation =
            !clusters.empty() &&
            (join_next || IsCombiningMark(cp) ||
             IsVariationSelector(cp) || IsEmojiModifier(cp) ||
             cp == 0x200Du || regional_pair);

        if (!continuation) {
            Cluster cluster;
            cluster.base = cp;
            cluster.start = offset;
            clusters.push_back(std::move(cluster));
        }

        Cluster& cluster = clusters.back();
        AppendCodepoint(&cluster.text, cp);
        cluster.end = offset + units;
        ++cluster.scalar_count;

        if (cp == 0x200Du) {
            join_next = true;
        } else if (join_next) {
            join_next = false;
        }
        offset += units;
    }

    return clusters;
}

unsigned WidthFor(
    const Cluster& cluster,
    CompositionWidthContext width) noexcept {
    if (width.resolve != nullptr) {
        const unsigned resolved = width.resolve(width.context, cluster.text);
        if (resolved != 0) {
            return resolved > 2 ? 2 : resolved;
        }
    }
    return FallbackCompositionWidth(cluster.text);
}

}  // namespace

unsigned FallbackCompositionWidth(const std::wstring& cluster) noexcept {
    if (cluster.empty()) {
        return 1;
    }

    std::uint32_t cp = kReplacementCharacter;
    std::size_t units = 1;
    if (!DecodeScalar(cluster, 0, &cp, &units)) {
        return 1;
    }
    if (IsCombiningMark(cp) || IsVariationSelector(cp) ||
        IsEmojiModifier(cp) || cp == 0x200Du) {
        return 1;
    }
    return IsWideCodepoint(cp) ? 2 : 1;
}

bool BuildCompositionLayout(
    const std::wstring& text,
    std::size_t cursor_utf16,
    unsigned anchor_row,
    unsigned anchor_column,
    unsigned columns,
    unsigned rows,
    CompositionWidthContext width,
    CompositionLayout* out) {
    if (out == nullptr) {
        return false;
    }
    *out = CompositionLayout{};
    if (columns == 0 || rows == 0) {
        return false;
    }

    out->anchor_row = anchor_row;
    out->anchor_column = anchor_column;
    out->caret_row = anchor_row;
    out->caret_column = anchor_column;
    if (anchor_row >= rows || anchor_column >= columns) {
        return false;
    }

    const std::size_t cursor = std::min(cursor_utf16, text.size());
    if (text.empty()) {
        return true;
    }

    const std::vector<Cluster> clusters = SplitClusters(text);
    unsigned row = anchor_row;
    unsigned column = anchor_column;
    bool caret_set = false;

    for (const Cluster& cluster : clusters) {
        unsigned width_cells = WidthFor(cluster, width);
        if (width_cells == 0) {
            width_cells = 1;
        }
        if (width_cells > columns) {
            out->truncated = true;
            break;
        }

        if (column >= columns) {
            if (row + 1 >= rows) {
                out->truncated = true;
                break;
            }
            ++row;
            column = 0;
        }
        if (width_cells == 2 && column + 1 >= columns) {
            if (row + 1 >= rows) {
                out->truncated = true;
                break;
            }
            ++row;
            column = 0;
        }

        if (!caret_set && cursor <= cluster.start) {
            out->caret_row = row;
            out->caret_column = column;
            out->caret_at_right_edge = false;
            caret_set = true;
        }

        if (out->rows.empty() || out->rows.back().row != row) {
            CompositionRow layout_row;
            layout_row.row = row;
            layout_row.first_column = column;
            out->rows.push_back(std::move(layout_row));
        }
        CompositionRow& layout_row = out->rows.back();
        CompositionCell cell;
        cell.cluster = cluster.text;
        cell.column = column;
        cell.width_cells = width_cells;
        layout_row.cells.push_back(std::move(cell));
        layout_row.column_count =
            column - layout_row.first_column + width_cells;

        unsigned after_row = row;
        unsigned after_column = column + width_cells;
        bool after_edge = false;
        if (after_column >= columns) {
            if (row + 1 < rows) {
                after_row = row + 1;
                after_column = 0;
            } else {
                // Keep columns as the "full line" sentinel so a following
                // cluster is truncated instead of overwriting the last cell.
                after_column = columns;
                after_edge = true;
            }
        }

        if (!caret_set && cursor > cluster.start && cursor <= cluster.end) {
            out->caret_row = after_row;
            out->caret_column = after_column;
            out->caret_at_right_edge = after_edge;
            caret_set = true;
        }

        row = after_row;
        column = after_column;
    }

    if (!caret_set) {
        out->caret_row = row;
        out->caret_column = column;
        if (out->caret_column >= columns) {
            out->caret_column = columns - 1;
            out->caret_at_right_edge = true;
        }
    }
    return true;
}

}  // namespace sutty
