#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "terminal_types.h"

namespace sutty {

// P3-01d-2: a search match resolved to the current viewport. The painter only
// consumes rows/columns; it never re-scans the scrollback on the UI thread.
struct SearchHighlightSpan {
    unsigned row = 0;
    unsigned first_column = 0;
    unsigned column_count = 0;
    bool current = false;
};

// Maps TextMatch line ids to visible row indexes via visible_line_ids. Matches
// outside the viewport and columns outside the grid are skipped/clamped.
// current_index is the index in matches; out-of-range means no current span.
std::vector<SearchHighlightSpan> BuildSearchHighlightSpans(
    const std::vector<terminal::TextMatch>& matches,
    const std::vector<std::uint64_t>& visible_line_ids,
    std::size_t current_index,
    unsigned rows,
    unsigned columns);

}  // namespace sutty
