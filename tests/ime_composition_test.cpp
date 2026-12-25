// P1-08b: pure composition layout contracts. The tests cover cluster
// segmentation, fallback widths, wide-cluster wrapping, bottom truncation and
// UTF-16 cursor mapping without an HWND or a real font chain.

#include "ime_composition.h"

#include <cstdio>
#include <string>

namespace {

using sutty::BuildCompositionLayout;
using sutty::CompositionCell;
using sutty::CompositionLayout;
using sutty::CompositionRow;
using sutty::CompositionWidthContext;
using sutty::FallbackCompositionWidth;

bool Check(bool condition, const char* label) {
    if (!condition) {
        std::printf("ime_composition check=%s result=failed\n", label);
    }
    return condition;
}

unsigned ResolveTwoCells(void*, const std::wstring&) noexcept {
    return 2;
}

const CompositionCell* FindCell(const CompositionLayout& layout,
                                unsigned row,
                                unsigned column) {
    for (const CompositionRow& layout_row : layout.rows) {
        if (layout_row.row != row) {
            continue;
        }
        for (const CompositionCell& cell : layout_row.cells) {
            if (cell.column == column) {
                return &cell;
            }
        }
    }
    return nullptr;
}

bool HasRow(const CompositionLayout& layout, unsigned row) {
    for (const CompositionRow& layout_row : layout.rows) {
        if (layout_row.row == row) {
            return true;
        }
    }
    return false;
}

}  // namespace

int main() {
    bool ok = true;

    // Invalid grids are rejected and do not leave a partial layout behind.
    {
        CompositionLayout layout;
        layout.rows.push_back(CompositionRow{});
        ok &= Check(!BuildCompositionLayout(
                        L"a", 0, 0, 0, 0, 1, CompositionWidthContext{}, &layout),
                    "zero_columns_rejected");
        ok &= Check(layout.rows.empty(), "zero_columns_no_rows");
        layout.rows.push_back(CompositionRow{});
        ok &= Check(!BuildCompositionLayout(
                        L"a", 0, 1, 0, 1, 1, CompositionWidthContext{}, &layout),
                    "anchor_row_rejected");
        ok &= Check(layout.rows.empty(), "anchor_row_no_rows");
        layout.rows.push_back(CompositionRow{});
        ok &= Check(!BuildCompositionLayout(
                        L"a", 0, 0, 1, 1, 1, CompositionWidthContext{}, &layout),
                    "anchor_column_rejected");
        ok &= Check(layout.rows.empty(), "anchor_column_no_rows");
    }

    // Empty composition: no overlay rows, caret remains at the anchor.
    {
        CompositionLayout layout;
        ok &= Check(BuildCompositionLayout(
                        L"", 0, 2, 3, 10, 5, CompositionWidthContext{}, &layout),
                    "empty_build");
        ok &= Check(layout.rows.empty(), "empty_no_rows");
        ok &= Check(layout.caret_row == 2 && layout.caret_column == 3,
                    "empty_caret_anchor");
        ok &= Check(!layout.truncated, "empty_not_truncated");
    }

    // ASCII pinyin: five 1-cell clusters and a caret after the last one.
    {
        CompositionLayout layout;
        ok &= Check(BuildCompositionLayout(
                        L"zhong", 5, 1, 2, 10, 2, CompositionWidthContext{},
                        &layout),
                    "ascii_build");
        ok &= Check(layout.rows.size() == 1, "ascii_one_row");
        ok &= Check(layout.rows[0].row == 1 && layout.rows[0].first_column == 2,
                    "ascii_anchor_cell");
        ok &= Check(layout.rows[0].cells.size() == 5, "ascii_five_clusters");
        ok &= Check(layout.rows[0].column_count == 5, "ascii_five_columns");
        for (unsigned index = 0; index < 5; ++index) {
            const CompositionCell* cell = FindCell(layout, 1, 2 + index);
            ok &= Check(cell != nullptr && cell->width_cells == 1,
                        "ascii_cell_width");
        }
        ok &= Check(layout.caret_row == 1 && layout.caret_column == 7,
                    "ascii_caret_end");
    }

    // CJK: two 2-cell clusters; the caret lands after the second cluster.
    {
        CompositionLayout layout;
        ok &= Check(BuildCompositionLayout(
                        L"\u4E2D\u6587", 2, 0, 0, 6, 2,
                        CompositionWidthContext{}, &layout),
                    "cjk_build");
        ok &= Check(layout.rows.size() == 1, "cjk_one_row");
        ok &= Check(layout.rows[0].cells.size() == 2, "cjk_two_clusters");
        ok &= Check(layout.rows[0].cells[0].width_cells == 2 &&
                        layout.rows[0].cells[1].width_cells == 2,
                    "cjk_wide_cells");
        ok &= Check(layout.rows[0].cells[0].column == 0 &&
                        layout.rows[0].cells[1].column == 2,
                    "cjk_columns");
        ok &= Check(layout.caret_row == 0 && layout.caret_column == 4,
                    "cjk_caret_end");
    }

    // Japanese and Korean wide clusters follow the same 2-cell rule.
    {
        CompositionLayout layout;
        ok &= Check(BuildCompositionLayout(
                        L"\u65E5\u672C\u8A9E", 3, 0, 0, 8, 1,
                        CompositionWidthContext{}, &layout),
                    "ja_build");
        ok &= Check(layout.rows.size() == 1 && layout.rows[0].cells.size() == 3,
                    "ja_three_clusters");
        ok &= Check(layout.rows[0].cells[0].width_cells == 2 &&
                        layout.rows[0].cells[2].width_cells == 2,
                    "ja_wide_cells");
        ok &= Check(layout.caret_column == 6, "ja_caret_end");
    }
    {
        CompositionLayout layout;
        ok &= Check(BuildCompositionLayout(
                        L"\uD55C\uAD6D\uC5B4", 3, 0, 0, 8, 1,
                        CompositionWidthContext{}, &layout),
                    "ko_build");
        ok &= Check(layout.rows.size() == 1 && layout.rows[0].cells.size() == 3,
                    "ko_three_clusters");
        ok &= Check(layout.rows[0].cells[0].width_cells == 2 &&
                        layout.rows[0].cells[2].width_cells == 2,
                    "ko_wide_cells");
        ok &= Check(layout.caret_column == 6, "ko_caret_end");
    }

    // A wide cluster at the last column moves to the next row as a whole.
    {
        CompositionLayout layout;
        ok &= Check(BuildCompositionLayout(
                        L"\u4E2D\u6587", 2, 0, 3, 4, 3,
                        CompositionWidthContext{}, &layout),
                    "wide_wrap_build");
        ok &= Check(layout.rows.size() == 1 && layout.rows[0].row == 1,
                    "wide_wrap_row");
        ok &= Check(layout.rows[0].first_column == 0,
                    "wide_wrap_first_column");
        ok &= Check(layout.rows[0].cells[0].column == 0 &&
                        layout.rows[0].cells[1].column == 2,
                    "wide_wrap_columns");
        ok &= Check(layout.caret_row == 2 && layout.caret_column == 0,
                    "wide_wrap_caret_next_row");
    }

    // Bottom overflow truncates instead of growing the grid or scrolling.
    {
        CompositionLayout layout;
        ok &= Check(BuildCompositionLayout(
                        L"abc", 3, 0, 0, 2, 1, CompositionWidthContext{},
                        &layout),
                    "bottom_build");
        ok &= Check(layout.rows.size() == 1, "bottom_one_row");
        ok &= Check(layout.rows[0].cells.size() == 2, "bottom_truncated_cells");
        ok &= Check(layout.truncated, "bottom_truncated_flag");
        ok &= Check(layout.caret_row == 0 && layout.caret_column == 1 &&
                        layout.caret_at_right_edge,
                    "bottom_caret_clamped");
    }

    // Surrogate pairs stay one cluster; a cursor inside the pair snaps to its
    // end rather than splitting the scalar.
    {
        CompositionLayout layout;
        ok &= Check(BuildCompositionLayout(
                        L"\xD83D\xDE00", 1, 0, 0, 4, 2,
                        CompositionWidthContext{}, &layout),
                    "surrogate_build");
        ok &= Check(layout.rows.size() == 1 &&
                        layout.rows[0].cells.size() == 1,
                    "surrogate_one_cluster");
        ok &= Check(layout.rows[0].cells[0].cluster.size() == 2,
                    "surrogate_two_code_units");
        ok &= Check(layout.rows[0].cells[0].width_cells == 2,
                    "surrogate_wide_fallback");
        ok &= Check(layout.caret_row == 0 && layout.caret_column == 2,
                    "surrogate_caret_after_cluster");
    }

    // A combining mark belongs to the previous cluster and adds no cell.
    {
        CompositionLayout layout;
        ok &= Check(BuildCompositionLayout(
                        L"e\u0301", 2, 0, 0, 4, 2,
                        CompositionWidthContext{}, &layout),
                    "combining_build");
        ok &= Check(layout.rows.size() == 1 &&
                        layout.rows[0].cells.size() == 1,
                    "combining_one_cluster");
        ok &= Check(layout.rows[0].cells[0].cluster.size() == 2,
                    "combining_cluster_units");
        ok &= Check(layout.rows[0].cells[0].width_cells == 1,
                    "combining_base_width");
        ok &= Check(layout.caret_row == 0 && layout.caret_column == 1,
                    "combining_caret_after_cluster");
    }

    // The font-chain resolver wins over the Unicode fallback.
    {
        CompositionLayout layout;
        CompositionWidthContext width;
        width.resolve = &ResolveTwoCells;
        ok &= Check(BuildCompositionLayout(
                        L"ab", 2, 0, 0, 6, 1, width, &layout),
                    "resolver_build");
        ok &= Check(layout.rows.size() == 1 &&
                        layout.rows[0].cells.size() == 2,
                    "resolver_two_cells");
        ok &= Check(layout.rows[0].cells[0].width_cells == 2 &&
                        layout.rows[0].cells[1].width_cells == 2,
                    "resolver_width_override");
        ok &= Check(layout.caret_column == 4, "resolver_caret");
    }

    // Middle cursor offset maps to the cell after the selected prefix.
    {
        CompositionLayout layout;
        ok &= Check(BuildCompositionLayout(
                        L"zhong", 2, 0, 0, 10, 1,
                        CompositionWidthContext{}, &layout),
                    "cursor_build");
        ok &= Check(layout.caret_row == 0 && layout.caret_column == 2,
                    "cursor_middle");
    }

    // Fallback width contract for common East Asian and combining inputs.
    ok &= Check(FallbackCompositionWidth(L"a") == 1, "fallback_ascii");
    ok &= Check(FallbackCompositionWidth(L"\u4E2D") == 2, "fallback_cjk");
    ok &= Check(FallbackCompositionWidth(L"\u0301") == 1, "fallback_mark");

    if (!ok) {
        std::printf("ime_composition exit=1\n");
        return 1;
    }
    std::printf("ime_composition wrap=1 truncate=1 cursor=1 exit=0\n");
    return 0;
}
