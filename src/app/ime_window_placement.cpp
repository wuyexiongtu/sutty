#include "ime_window_placement.h"

#include <algorithm>

namespace sutty {
namespace {

int ClampClientCoordinate(long long value, int extent) noexcept {
    if (extent <= 0) {
        return 0;
    }
    return static_cast<int>(
        std::clamp<long long>(value, 0, static_cast<long long>(extent) - 1));
}

unsigned ClampGridIndex(unsigned value, unsigned extent) noexcept {
    return extent == 0 ? 0 : std::min(value, extent - 1);
}

}  // namespace

bool ComputeImeWindowPlacement(
    const CompositionLayout& layout,
    unsigned anchor_row,
    unsigned anchor_column,
    const ImePlacementGrid& grid,
    ImeWindowPlacement* out) noexcept {
    if (out == nullptr) {
        return false;
    }
    *out = ImeWindowPlacement{};

    if (grid.cell_width == 0 || grid.cell_height == 0 ||
        grid.columns == 0 || grid.rows == 0 ||
        grid.client_width <= 0 || grid.client_height <= 0) {
        return false;
    }

    const long long cell_width = grid.cell_width;
    const long long cell_height = grid.cell_height;

    unsigned composition_row = ClampGridIndex(anchor_row, grid.rows);
    unsigned composition_column =
        ClampGridIndex(anchor_column, grid.columns);
    unsigned caret_row = composition_row;
    unsigned caret_column = composition_column;

    if (!layout.rows.empty()) {
        const CompositionRow& first = layout.rows.front();
        composition_row = ClampGridIndex(first.row, grid.rows);
        composition_column = ClampGridIndex(first.first_column, grid.columns);
        caret_row = ClampGridIndex(layout.caret_row, grid.rows);
        // caret_column may equal columns as the "full row" sentinel; keep it
        // so the candidate x clamps to the client right edge.
        caret_column = layout.caret_column;
    }

    const long long composition_x =
        static_cast<long long>(grid.origin_x) +
        static_cast<long long>(composition_column) * cell_width;
    const long long composition_y =
        static_cast<long long>(grid.origin_y) +
        static_cast<long long>(composition_row) * cell_height;

    const long long caret_x = static_cast<long long>(grid.origin_x) +
                              static_cast<long long>(caret_column) * cell_width;
    const long long caret_top =
        static_cast<long long>(grid.origin_y) +
        static_cast<long long>(caret_row) * cell_height;
    const long long caret_bottom = caret_top + cell_height;

    // Candidate height is IME-owned. Use the last grid row or a point that
    // crosses the client bottom as the deterministic trigger for moving it
    // above the caret; the real IME is checked in P1-08c-5.
    const bool candidate_above =
        caret_row + 1 >= grid.rows || caret_bottom >= grid.client_height;
    const long long candidate_y =
        candidate_above ? caret_top - cell_height : caret_bottom;

    out->composition = ImeWindowPoint{
        ClampClientCoordinate(composition_x, grid.client_width),
        ClampClientCoordinate(composition_y, grid.client_height)};
    out->candidate = ImeWindowPoint{
        ClampClientCoordinate(caret_x, grid.client_width),
        ClampClientCoordinate(candidate_y, grid.client_height)};
    out->candidate_above = candidate_above;
    return true;
}

}  // namespace sutty
