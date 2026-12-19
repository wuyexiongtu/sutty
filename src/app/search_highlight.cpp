#include "search_highlight.h"

#include <algorithm>

namespace sutty {

std::vector<SearchHighlightSpan> BuildSearchHighlightSpans(
    const std::vector<terminal::TextMatch>& matches,
    const std::vector<std::uint64_t>& visible_line_ids,
    std::size_t current_index,
    unsigned rows,
    unsigned columns) {
    std::vector<SearchHighlightSpan> spans;
    spans.reserve(matches.size());
    const unsigned visible_rows = std::min(
        rows, static_cast<unsigned>(visible_line_ids.size()));
    for (std::size_t index = 0; index < matches.size(); ++index) {
        const terminal::TextMatch& match = matches[index];
        unsigned row = 0;
        bool found = false;
        for (; row < visible_rows; ++row) {
            if (visible_line_ids[row] == match.line_id) {
                found = true;
                break;
            }
        }
        if (!found || columns == 0 || match.start_column >= columns ||
            match.end_column <= match.start_column) {
            continue;
        }
        SearchHighlightSpan span;
        span.row = row;
        span.first_column = match.start_column;
        span.column_count =
            std::min(match.end_column, columns) - match.start_column;
        span.current = index == current_index;
        spans.push_back(span);
    }
    return spans;
}

}  // namespace sutty
