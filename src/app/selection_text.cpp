#include "selection_text.h"

#include <algorithm>

namespace sutty::app {

namespace {

bool ValidBaseColumn(const terminal::SnapshotRow& row, unsigned* column) noexcept
{
    if (column == nullptr || *column >= row.cells.size()) {
        return false;
    }
    while (*column > 0 && row.cells[*column].width_cells == 0) {
        --*column;
    }
    return row.cells[*column].width_cells != 0;
}

unsigned CellEnd(const terminal::Cell& cell, unsigned column,
                 unsigned cell_count) noexcept
{
    const unsigned width =
        cell.width_cells == 0 ? 1u : static_cast<unsigned>(cell.width_cells);
    const unsigned end = column + width - 1;
    return std::min(end, cell_count - 1);
}

}  // namespace

bool FindWordRange(const terminal::ScreenSnapshot& screen, unsigned row,
                   unsigned column, WordCellPredicate is_word,
                   WordRange* out) noexcept
{
    if (is_word == nullptr || out == nullptr || row >= screen.lines.size()) {
        return false;
    }

    const terminal::SnapshotRow& snapshot_row = screen.lines[row];
    if (!ValidBaseColumn(snapshot_row, &column)) {
        return false;
    }

    const unsigned cell_count = static_cast<unsigned>(snapshot_row.cells.size());
    const unsigned base_end = CellEnd(snapshot_row.cells[column], column, cell_count);
    if (!is_word(snapshot_row.cells[column])) {
        out->first_column = column;
        out->last_column = base_end;
        return true;
    }

    unsigned first = column;
    while (first > 0) {
        unsigned previous = first - 1;
        if (!ValidBaseColumn(snapshot_row, &previous)) {
            break;
        }
        if (!is_word(snapshot_row.cells[previous])) {
            break;
        }
        first = previous;
    }

    unsigned last = base_end;
    while (last + 1 < cell_count) {
        unsigned next = last + 1;
        if (!ValidBaseColumn(snapshot_row, &next)) {
            break;
        }
        if (!is_word(snapshot_row.cells[next])) {
            break;
        }
        last = CellEnd(snapshot_row.cells[next], next, cell_count);
    }

    out->first_column = first;
    out->last_column = last;
    return true;
}

}  // namespace sutty::app
