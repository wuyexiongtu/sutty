#pragma once

#include <cstdint>

#include "terminal_types.h"

namespace sutty::app {

struct WordRange {
    unsigned first_column = 0;
    unsigned last_column = 0;
};

// Returns true when a selectable cell exists and writes the maximal word range
// on that row. The predicate is applied only to base cells; continuation cells
// (width_cells == 0) are skipped. A separator selects its single base cluster.
using WordCellPredicate = bool (*)(const terminal::Cell& cell) noexcept;

bool FindWordRange(const terminal::ScreenSnapshot& screen, unsigned row,
                   unsigned column, WordCellPredicate is_word,
                   WordRange* out) noexcept;

}  // namespace sutty::app
