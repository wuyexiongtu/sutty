#include "ime_composition.h"
#include "ime_window_placement.h"

#include <cstdio>
#include <string>

namespace {

bool Check(bool condition, const char* name) {
    std::printf("%s=%d ", name, condition ? 1 : 0);
    return condition;
}

sutty::ImePlacementGrid MakeGrid(int origin_x,
                                 int origin_y,
                                 unsigned cell_width,
                                 unsigned cell_height,
                                 unsigned columns,
                                 unsigned rows,
                                 int client_width,
                                 int client_height) {
    sutty::ImePlacementGrid grid;
    grid.origin_x = origin_x;
    grid.origin_y = origin_y;
    grid.cell_width = cell_width;
    grid.cell_height = cell_height;
    grid.columns = columns;
    grid.rows = rows;
    grid.client_width = client_width;
    grid.client_height = client_height;
    return grid;
}

sutty::CompositionLayout BuildLayout(const std::wstring& text,
                                     std::size_t cursor,
                                     unsigned anchor_row,
                                     unsigned anchor_column,
                                     unsigned columns,
                                     unsigned rows) {
    sutty::CompositionLayout layout;
    sutty::CompositionWidthContext width;
    const bool built = sutty::BuildCompositionLayout(
        text, cursor, anchor_row, anchor_column, columns, rows, width, &layout);
    if (!built) {
        layout = sutty::CompositionLayout{};
    }
    return layout;
}

}  // namespace

int main() {
    bool ok = true;
    std::printf("ime_window_placement ");

    // 80x24 at 96 DPI: composition starts at the anchor cell, candidate sits
    // at the caret cell's bottom-left.
    {
        const sutty::CompositionLayout layout =
            BuildLayout(L"zhong", 5, 2, 3, 80, 24);
        sutty::ImeWindowPlacement placement;
        const bool built = sutty::ComputeImeWindowPlacement(
            layout, 2, 3, MakeGrid(0, 0, 8, 16, 80, 24, 640, 384),
            &placement);
        ok &= Check(built, "basic_built");
        ok &= Check(placement.composition.x == 24 &&
                        placement.composition.y == 32,
                    "basic_composition");
        ok &= Check(placement.candidate.x == 64 &&
                        placement.candidate.y == 48,
                    "basic_candidate");
        ok &= Check(!placement.candidate_above, "basic_below");
    }

    // Empty preview still has a stable anchor for START.
    {
        sutty::ImeWindowPlacement placement;
        const bool built = sutty::ComputeImeWindowPlacement(
            sutty::CompositionLayout{}, 4, 5,
            MakeGrid(0, 0, 8, 16, 80, 24, 640, 384), &placement);
        ok &= Check(built, "empty_built");
        ok &= Check(placement.composition.x == 40 &&
                        placement.composition.y == 64,
                    "empty_composition");
        ok &= Check(placement.candidate.x == 40 &&
                        placement.candidate.y == 80,
                    "empty_candidate");
        ok &= Check(!placement.candidate_above, "empty_below");
    }

    // Last grid row: move the candidate one cell above the caret.
    {
        sutty::ImeWindowPlacement placement;
        const bool built = sutty::ComputeImeWindowPlacement(
            sutty::CompositionLayout{}, 23, 5,
            MakeGrid(0, 0, 8, 16, 80, 24, 640, 384), &placement);
        ok &= Check(built, "last_row_built");
        ok &= Check(placement.composition.y == 368, "last_row_composition");
        ok &= Check(placement.candidate_above, "last_row_above");
        ok &= Check(placement.candidate.y == 352, "last_row_candidate");
    }

    // Right-edge sentinel (caret_column == columns) and wrapped composition.
    {
        sutty::CompositionLayout layout;
        sutty::CompositionRow row;
        row.row = 5;
        row.first_column = 79;
        row.column_count = 1;
        sutty::CompositionCell cell;
        cell.cluster = L"z";
        cell.column = 79;
        cell.width_cells = 1;
        row.cells.push_back(cell);
        layout.rows.push_back(row);
        layout.caret_row = 5;
        layout.caret_column = 80;
        layout.caret_at_right_edge = true;

        sutty::ImeWindowPlacement placement;
        const bool built = sutty::ComputeImeWindowPlacement(
            layout, 5, 79, MakeGrid(0, 0, 8, 16, 80, 24, 640, 384),
            &placement);
        ok &= Check(built, "right_edge_built");
        ok &= Check(placement.composition.x == 632, "right_edge_composition");
        ok &= Check(placement.candidate.x == 639, "right_edge_candidate");
    }

    {
        sutty::CompositionLayout layout;
        sutty::CompositionRow row;
        row.row = 1;
        row.first_column = 0;
        row.column_count = 2;
        sutty::CompositionCell cell;
        cell.cluster = L"中";
        cell.column = 0;
        cell.width_cells = 2;
        row.cells.push_back(cell);
        layout.rows.push_back(row);
        layout.caret_row = 1;
        layout.caret_column = 2;

        sutty::ImeWindowPlacement placement;
        const bool built = sutty::ComputeImeWindowPlacement(
            layout, 0, 9, MakeGrid(5, 7, 10, 20, 10, 5, 120, 120),
            &placement);
        ok &= Check(built, "wrap_built");
        ok &= Check(placement.composition.x == 5 &&
                        placement.composition.y == 27,
                    "wrap_composition");
        ok &= Check(placement.candidate.x == 25 &&
                        placement.candidate.y == 47,
                    "wrap_candidate");
    }

    // 200x50 at 168 DPI: bottom/right edge clamps and moves above.
    {
        sutty::ImeWindowPlacement placement;
        const bool built = sutty::ComputeImeWindowPlacement(
            sutty::CompositionLayout{}, 49, 199,
            MakeGrid(12, 10, 15, 33, 200, 50, 3000, 1650), &placement);
        ok &= Check(built, "wide_built");
        ok &= Check(placement.composition.x == 2997 &&
                        placement.composition.y == 1627,
                    "wide_composition");
        ok &= Check(placement.candidate_above, "wide_above");
        ok &= Check(placement.candidate.x == 2997 &&
                        placement.candidate.y == 1594,
                    "wide_candidate");
    }

    // A non-last row can still cross the client bottom when the grid starts
    // below the visible client origin; the point must be clamped and moved up.
    {
        sutty::ImeWindowPlacement placement;
        const bool built = sutty::ComputeImeWindowPlacement(
            sutty::CompositionLayout{}, 22, 0,
            MakeGrid(0, 300, 8, 16, 80, 24, 640, 384), &placement);
        ok &= Check(built, "cross_bottom_built");
        ok &= Check(placement.candidate_above, "cross_bottom_above");
        ok &= Check(placement.composition.y == 383, "cross_bottom_clamp");
        ok &= Check(placement.candidate.y == 383, "cross_candidate_clamp");
    }

    // Invalid grids are rejected and never leave a stale placement behind.
    {
        sutty::ImeWindowPlacement placement;
        placement.composition = sutty::ImeWindowPoint{99, 99};
        const bool built = sutty::ComputeImeWindowPlacement(
            sutty::CompositionLayout{}, 0, 0,
            MakeGrid(0, 0, 0, 16, 80, 24, 640, 384), &placement);
        ok &= Check(!built, "invalid_rejected");
        ok &= Check(placement.composition.x == 0 &&
                        placement.composition.y == 0,
                    "invalid_cleared");
        ok &= Check(!sutty::ComputeImeWindowPlacement(
                        sutty::CompositionLayout{}, 0, 0,
                        MakeGrid(0, 0, 8, 16, 80, 24, 640, 384), nullptr),
                    "null_rejected");
    }

    std::printf("exit=%d\n", ok ? 0 : 1);
    return ok ? 0 : 1;
}
