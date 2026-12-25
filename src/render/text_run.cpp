#include "text_run.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <new>
#include <stdexcept>
#include <utility>

namespace sutty::render {
namespace {

#ifdef SUTTY_D2D_TEST_HOOKS
unsigned g_fail_builds_remaining_for_testing = 0;
bool g_fail_build_length_for_testing = false;
unsigned g_build_call_count_for_testing = 0;
unsigned g_fail_build_number_for_testing = 0;
bool g_fail_build_number_length_for_testing = false;
#endif

bool SameColor(const D2D1_COLOR_F& left, const D2D1_COLOR_F& right) noexcept {
    constexpr float kEpsilon = 0.0001f;
    return std::fabs(left.r - right.r) <= kEpsilon &&
           std::fabs(left.g - right.g) <= kEpsilon &&
           std::fabs(left.b - right.b) <= kEpsilon &&
           std::fabs(left.a - right.a) <= kEpsilon;
}

UINT32 BaseCodepoint(const std::wstring& cluster) noexcept {
    if (cluster.empty()) {
        return 0;
    }

    const wchar_t first = cluster[0];
    if (first >= 0xD800 && first <= 0xDBFF && cluster.size() >= 2) {
        const wchar_t second = cluster[1];
        if (second >= 0xDC00 && second <= 0xDFFF) {
            return 0x10000 +
                   ((static_cast<UINT32>(first) - 0xD800) << 10) +
                   (static_cast<UINT32>(second) - 0xDC00);
        }
    }
    return static_cast<UINT32>(first);
}

bool SameRunAttributes(
    const TextRun& run,
    const TextCell& cell,
    bool synthetic_bold,
    bool italic_fallback) noexcept {
    return SameColor(run.color, cell.color) &&
           run.bold == cell.bold &&
           run.italic == cell.italic &&
           run.underline == cell.underline &&
           run.strikethrough == cell.strikethrough &&
           run.synthetic_bold == synthetic_bold &&
           run.italic_fallback == italic_fallback;
}

bool CanMerge(
    const TextRun* current,
    IDWriteFontFace* face,
    const TextCell& cell,
    float x,
    bool synthetic_bold,
    bool italic_fallback) noexcept {
    return current != nullptr &&
           current->face.Get() == face &&
           SameRunAttributes(*current, cell, synthetic_bold, italic_fallback) &&
           std::fabs(current->baseline_origin.x + current->advance_width - x) <=
               0.01f;
}

TextRun MakeRun(
    IDWriteFontFace* face,
    const FontMetrics& metrics,
    const TextCell& cell,
    float x,
    float y,
    bool synthetic_bold,
    bool italic_fallback) noexcept {
    TextRun run;
    run.face = face;
    run.font_em_size = metrics.em_px;
    run.baseline_origin = D2D1::Point2F(x, y);
    run.color = cell.color;
    run.bold = cell.bold;
    run.italic = cell.italic;
    run.underline = cell.underline;
    run.strikethrough = cell.strikethrough;
    run.synthetic_bold = synthetic_bold;
    run.italic_fallback = italic_fallback;
    return run;
}

void AppendGlyph(
    TextRun* run,
    UINT16 glyph_index,
    float advance,
    DWRITE_GLYPH_OFFSET offset) {
    run->glyph_indices.push_back(glyph_index);
    run->glyph_advances.push_back(advance);
    run->glyph_offsets.push_back(offset);
}

void AppendShapedGlyphs(TextRun* run, const ShapedCluster& shaped, float x_scale) {
    for (std::size_t i = 0; i < shaped.glyph_indices.size(); ++i) {
        DWRITE_GLYPH_OFFSET offset = shaped.glyph_offsets[i];
        // Keep vertical mark positioning in font units. Only the horizontal
        // grid fit is rescaled to the terminal cell width.
        offset.advanceOffset *= x_scale;
        AppendGlyph(
            run,
            shaped.glyph_indices[i],
            shaped.glyph_advances[i] * x_scale,
            offset);
    }
}

void AddTofuBox(
    TextRunBuildResult* out,
    const TextCell& cell,
    const GridLayout& grid,
    std::size_t row,
    std::size_t column) {
    const float cell_width = static_cast<float>(grid.cell_width);
    const float cell_height = static_cast<float>(grid.cell_height);
    const float left = static_cast<float>(grid.origin_x) +
                       static_cast<float>(column) * cell_width;
    const float top = static_cast<float>(grid.origin_y) +
                      static_cast<float>(row) * cell_height;
    const float width = cell_width * static_cast<float>(std::max(1u, cell.width_cells));
    const float inset_x = std::min(1.0f, width * 0.25f);
    const float inset_y = std::min(1.0f, cell_height * 0.25f);
    const D2D1_RECT_F rect = D2D1::RectF(
        left + inset_x,
        top + inset_y,
        left + width - inset_x,
        top + cell_height - inset_y);
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return;
    }
    out->tofu_boxes.push_back(TextTofuBox{rect, cell.color});
}

void AddRunDecoration(
    TextRunBuildResult* out,
    const TextRun& run,
    const FontMetrics& metrics,
    const GridLayout& grid,
    TextDecorationKind kind) {
    if (run.advance_width <= 0.0f || grid.cell_height == 0) {
        return;
    }

    const int offset = kind == TextDecorationKind::kUnderline
                           ? metrics.underline_offset
                           : metrics.strikethrough_offset;
    const unsigned requested_thickness =
        kind == TextDecorationKind::kUnderline ? metrics.underline_thickness
                                               : metrics.strikethrough_thickness;
    const float row_top =
        run.baseline_origin.y - static_cast<float>(metrics.baseline);
    const float row_bottom = row_top + static_cast<float>(grid.cell_height);
    float thickness = static_cast<float>(std::max(1u, requested_thickness));
    thickness = std::min(thickness, static_cast<float>(grid.cell_height));
    float top = run.baseline_origin.y + static_cast<float>(offset);
    if (top + thickness > row_bottom) {
        top = row_bottom - thickness;
    }
    if (top < row_top) {
        top = row_top;
    }

    const D2D1_RECT_F rect = D2D1::RectF(
        run.baseline_origin.x,
        top,
        run.baseline_origin.x + run.advance_width,
        top + thickness);
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return;
    }
    out->decorations.push_back(TextDecoration{kind, rect, run.color});
}

}  // namespace

bool TextRunBuilder::Build(
    const TextSnapshot& snapshot,
    TextChain& chain,
    const FontMetrics& metrics,
    const GridLayout& grid,
    TextRunBuildResult* out) const {
#ifdef SUTTY_D2D_TEST_HOOKS
    const unsigned build_number = ++g_build_call_count_for_testing;
    if (g_fail_build_number_for_testing != 0 &&
        build_number == g_fail_build_number_for_testing) {
        g_fail_build_number_for_testing = 0;
        const bool length_error = g_fail_build_number_length_for_testing;
        g_fail_build_number_length_for_testing = false;
        if (length_error) {
            throw std::length_error("injected TextRunBuilder allocation failure");
        }
        throw std::bad_alloc();
    }
    if (g_fail_builds_remaining_for_testing > 0) {
        --g_fail_builds_remaining_for_testing;
        const bool length_error = g_fail_build_length_for_testing;
        g_fail_build_length_for_testing = false;
        if (length_error) {
            throw std::length_error("injected TextRunBuilder allocation failure");
        }
        throw std::bad_alloc();
    }
#endif
    if (out == nullptr || !chain.ready() || !metrics.valid || !grid.valid ||
        grid.cell_width == 0 || grid.cell_height == 0 ||
        metrics.cell_width != grid.cell_width ||
        metrics.cell_height != grid.cell_height) {
        return false;
    }

    out->runs.clear();
    out->backgrounds.clear();
    out->decorations.clear();
    out->tofu_boxes.clear();
    out->missing_glyphs = 0;

    // P3-04b-1: merge same-colour adjacent cell backgrounds into one
    // rectangle per run. Runs never span rows; a default background
    // (background_set=false) breaks the run. Wide tails are skipped because
    // the lead cell already covers their width.
    const std::size_t row_count =
        std::min(snapshot.rows.size(), static_cast<std::size_t>(grid.rows));
    const float cell_width = static_cast<float>(grid.cell_width);
    const float cell_height = static_cast<float>(grid.cell_height);
    for (std::size_t row = 0; row < row_count; ++row) {
        const TextRow& text_row = snapshot.rows[row];
        const std::size_t column_count =
            std::min(text_row.cells.size(), static_cast<std::size_t>(grid.columns));
        const float top = static_cast<float>(grid.origin_y) +
                          static_cast<float>(row) * cell_height;
        // Sentinel: an index equal to the vector size means "no open run".
        std::size_t open_run = out->backgrounds.size();
        for (std::size_t column = 0; column < column_count; ++column) {
            const TextCell& cell = text_row.cells[column];
            if (cell.width_cells == 0) {
                continue;
            }
            if (!cell.background_set) {
                open_run = out->backgrounds.size();
                continue;
            }
            // AUD-70: a malformed width larger than the widest legal cell is
            // clamped to one column so a bad span never overruns neighbours.
            const unsigned span =
                cell.width_cells > 2 ? 1u : std::max(1u, cell.width_cells);
            const float left = static_cast<float>(grid.origin_x) +
                               static_cast<float>(column) * cell_width;
            if (open_run < out->backgrounds.size() &&
                SameColor(out->backgrounds[open_run].color, cell.background) &&
                std::fabs(out->backgrounds[open_run].rect.right - left) <=
                    0.01f) {
                // Recompute the right edge from the column so long runs do
                // not accumulate float drift.
                out->backgrounds[open_run].rect.right =
                    left + static_cast<float>(span) * cell_width;
            } else {
                out->backgrounds.push_back(TextBackground{
                    D2D1::RectF(
                        left,
                        top,
                        left + static_cast<float>(span) * cell_width,
                        top + cell_height),
                    cell.background});
                open_run = out->backgrounds.size() - 1;
            }
        }
    }

    for (std::size_t row = 0; row < row_count; ++row) {
        const TextRow& text_row = snapshot.rows[row];
        const std::size_t column_count =
            std::min(text_row.cells.size(), static_cast<std::size_t>(grid.columns));
        TextRun* current = nullptr;

        for (std::size_t column = 0; column < column_count; ++column) {
            const TextCell& cell = text_row.cells[column];
            if (cell.width_cells == 0) {
                // Wide-glyph tail: the lead cell already advanced the run.
                continue;
            }
            if (cell.width_cells > 2) {
                // AUD-70: render a bounded tofu placeholder and keep building
                // the remaining cells instead of failing the whole frame.
                ++out->missing_glyphs;
                TextCell placeholder = cell;
                placeholder.width_cells = 1;
                AddTofuBox(out, placeholder, grid, row, column);
                current = nullptr;
                continue;
            }
            if (cell.cluster.empty()) {
                // A real gap terminates the current run so the next cell starts
                // at a new origin instead of being merged across blank space.
                current = nullptr;
                continue;
            }
#ifdef SUTTY_D2D_TEST_HOOKS
            if (cell.cluster == L" ") {
                ++out->blank_cells;
            } else {
                ++out->non_blank_cells;
            }
#endif

            const float x = static_cast<float>(grid.origin_x) +
                            static_cast<float>(column) *
                                static_cast<float>(grid.cell_width);
            const float y = static_cast<float>(grid.origin_y) +
                            static_cast<float>(row) *
                                static_cast<float>(grid.cell_height) +
                            static_cast<float>(metrics.baseline);
            const float advance = static_cast<float>(grid.cell_width) *
                                  static_cast<float>(cell.width_cells);

            if (cell.cluster.size() == 1) {
                const UINT32 codepoint = BaseCodepoint(cell.cluster);
                if (codepoint == 0) {
                    current = nullptr;
                    continue;
                }

                GlyphMatch glyph;
                if (!chain.ResolveGlyph(
                        codepoint,
                        GlyphStyle{cell.bold, cell.italic},
                        &glyph)) {
                    ++out->missing_glyphs;
                    AddTofuBox(out, cell, grid, row, column);
                    current = nullptr;
                    continue;
                }

                if (CanMerge(
                        current,
                        glyph.face.Get(),
                        cell,
                        x,
                        glyph.synthetic_bold,
                        glyph.italic_fallback)) {
                    AppendGlyph(
                        current,
                        glyph.glyph_index,
                        advance,
                        DWRITE_GLYPH_OFFSET{0.0f, 0.0f});
                    current->advance_width += advance;
                } else {
                    out->runs.push_back(
                        MakeRun(
                            glyph.face.Get(),
                            metrics,
                            cell,
                            x,
                            y,
                            glyph.synthetic_bold,
                            glyph.italic_fallback));
                    current = &out->runs.back();
                    AppendGlyph(
                        current,
                        glyph.glyph_index,
                        advance,
                        DWRITE_GLYPH_OFFSET{0.0f, 0.0f});
                    current->advance_width = advance;
                }
                continue;
            }

            // P1-04b-4: multi-code-unit clusters stay one cell and one face.
            ShapedCluster shaped;
            if (!chain.ShapeCluster(
                    cell.cluster,
                    metrics.em_px,
                    GlyphStyle{cell.bold, cell.italic},
                    &shaped)) {
                ++out->missing_glyphs;
                AddTofuBox(out, cell, grid, row, column);
                current = nullptr;
                continue;
            }

            float natural_advance = 0.0f;
            for (float glyph_advance : shaped.glyph_advances) {
                natural_advance += glyph_advance;
            }
            if (!(natural_advance > 0.0f)) {
                ++out->missing_glyphs;
                AddTofuBox(out, cell, grid, row, column);
                current = nullptr;
                continue;
            }
            const float x_scale = advance / natural_advance;

            if (!CanMerge(
                    current,
                    shaped.face.Get(),
                    cell,
                    x,
                    shaped.synthetic_bold,
                    shaped.italic_fallback)) {
                out->runs.push_back(
                    MakeRun(
                        shaped.face.Get(),
                        metrics,
                        cell,
                        x,
                        y,
                        shaped.synthetic_bold,
                        shaped.italic_fallback));
                current = &out->runs.back();
            }
            // Defensive: CanMerge(nullptr, ...) is false, so the branch above
            // always creates a run when no current run exists.
            if (current == nullptr) {
                ++out->missing_glyphs;
                AddTofuBox(out, cell, grid, row, column);
                continue;
            }
            AppendShapedGlyphs(current, shaped, x_scale);
            current->shaped = true;
            current->advance_width += advance;
        }
    }

    for (const TextRun& run : out->runs) {
        if (run.underline) {
            AddRunDecoration(
                out, run, metrics, grid, TextDecorationKind::kUnderline);
        }
        if (run.strikethrough) {
            AddRunDecoration(
                out, run, metrics, grid, TextDecorationKind::kStrikethrough);
        }
    }

    return true;
}

bool BuildTextRuns(
    const TextSnapshot& snapshot,
    TextChain& chain,
    const FontMetrics& metrics,
    const GridLayout& grid,
    TextRunBuildResult* out) {
    return TextRunBuilder{}.Build(snapshot, chain, metrics, grid, out);
}

#ifdef SUTTY_D2D_TEST_HOOKS
void TextRunBuilder::FailNextBuildForTesting(bool length_error) noexcept {
    ++g_fail_builds_remaining_for_testing;
    if (length_error) {
        g_fail_build_length_for_testing = true;
    }
}

void TextRunBuilder::FailBuildNumberForTesting(
    unsigned build_number,
    bool length_error) noexcept {
    g_fail_build_number_for_testing = build_number;
    g_fail_build_number_length_for_testing = length_error;
}

void TextRunBuilder::FailBuildsForTesting(
    unsigned count,
    bool length_error) noexcept {
    g_fail_builds_remaining_for_testing = count;
    g_fail_build_length_for_testing = length_error;
}

void TextRunBuilder::ResetBuildTrackingForTesting() noexcept {
    g_fail_builds_remaining_for_testing = 0;
    g_fail_build_length_for_testing = false;
    g_build_call_count_for_testing = 0;
    g_fail_build_number_for_testing = 0;
    g_fail_build_number_length_for_testing = false;
}

unsigned TextRunBuilder::BuildCallCountForTesting() noexcept {
    return g_build_call_count_for_testing;
}
#endif

}  // namespace sutty::render
