#include "terminal_view_model.h"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace sutty::app {
namespace {

bool Contains(const ViewRect& rect, int x, int y) noexcept {
    return x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom;
}

}  // namespace

ScrollbarGeometry ComputeScrollbarGeometry(
    const ScrollbarLayoutInput& input) noexcept {
    ScrollbarGeometry geometry;
    geometry.track = input.track;
    geometry.scroll_max_offset = std::max(0, input.scroll_max_offset);

    if (input.width_px <= 0 || input.rows == 0 ||
        input.scroll_max_offset <= 0 || input.track.Empty()) {
        return geometry;
    }

    geometry.track.left = std::max(
        geometry.track.left,
        geometry.track.right - input.width_px);
    if (geometry.track.Empty()) {
        return geometry;
    }

    const int track_height = geometry.track.Height();
    const long long content_rows =
        static_cast<long long>(input.rows) + input.scroll_max_offset;
    if (content_rows <= 0) {
        return geometry;
    }

    // Round to the nearest physical pixel, then honour the minimum thumb size.
    // A very short track wins over the minimum so the thumb never overflows.
    const long long scaled =
        (static_cast<long long>(track_height) * input.rows +
         content_rows / 2) /
        content_rows;
    const int minimum = std::max(1, input.min_thumb_px);
    const int thumb_height = std::min(
        track_height,
        std::max(minimum, static_cast<int>(scaled)));
    const int travel = track_height - thumb_height;
    const int max_offset = input.scroll_max_offset;
    const int offset = std::clamp(input.scroll_offset, 0, max_offset);

    // Offset 0 is bottom-follow; max is the top of history.
    const long long thumb_offset =
        (static_cast<long long>(travel) * (max_offset - offset) +
         max_offset / 2) /
        max_offset;

    geometry.visible = true;
    geometry.thumb = ViewRect{
        geometry.track.left,
        geometry.track.top + static_cast<int>(thumb_offset),
        geometry.track.right,
        geometry.track.top + static_cast<int>(thumb_offset) + thumb_height};
    geometry.thumb_travel = travel;
    return geometry;
}

ScrollbarHit HitTestScrollbar(
    const ScrollbarGeometry& geometry,
    int x,
    int y) noexcept {
    if (!geometry.visible || !Contains(geometry.track, x, y)) {
        return ScrollbarHit::kNone;
    }
    if (Contains(geometry.thumb, x, y)) {
        return ScrollbarHit::kThumb;
    }
    return y < geometry.thumb.top ? ScrollbarHit::kTrackAbove
                                  : ScrollbarHit::kTrackBelow;
}

int ScrollbarOffsetFromThumbTop(
    const ScrollbarGeometry& geometry,
    int thumb_top) noexcept {
    if (!geometry.visible || geometry.scroll_max_offset <= 0 ||
        geometry.thumb_travel <= 0) {
        return 0;
    }

    const int relative_top = std::clamp(
        thumb_top - geometry.track.top, 0, geometry.thumb_travel);
    const int from_bottom = geometry.thumb_travel - relative_top;
    return static_cast<int>(
        (static_cast<long long>(geometry.scroll_max_offset) * from_bottom +
         geometry.thumb_travel / 2) /
        geometry.thumb_travel);
}

bool SelectionModel::ValidPoint(
    const terminal::TextPoint& point) noexcept {
    return point.line_id != 0;
}

void SelectionModel::Clear() noexcept {
    anchor_ = {};
    focus_ = {};
    rectangular_ = false;
}

void SelectionModel::Begin(terminal::TextPoint point, bool rectangular) noexcept {
    if (!ValidPoint(point)) {
        Clear();
        return;
    }
    anchor_ = point;
    focus_ = point;
    rectangular_ = rectangular;
}

void SelectionModel::ExtendTo(terminal::TextPoint point) noexcept {
    if (!ValidPoint(point)) {
        Clear();
        return;
    }
    if (!HasAnchor()) {
        Begin(point);
        return;
    }
    focus_ = point;
}

bool SelectionModel::HasAnchor() const noexcept {
    return ValidPoint(anchor_);
}

bool SelectionModel::HasSelection() const noexcept {
    if (!ValidPoint(anchor_) || !ValidPoint(focus_)) {
        return false;
    }

    terminal::TextPoint start{};
    terminal::TextPoint finish{};
    NormalizedPoints(&start, &finish);
    if (start.line_id != finish.line_id) {
        return true;
    }

    // A single-cell selection is valid. The maximum unsigned column has no
    // representable exclusive end, so it cannot form an empty one-cell range.
    if (start.column != finish.column) {
        return true;
    }
    return start.column != std::numeric_limits<unsigned>::max();
}

void SelectionModel::NormalizedPoints(
    terminal::TextPoint* start,
    terminal::TextPoint* finish) const noexcept {
    const bool forward =
        anchor_.line_id < focus_.line_id ||
        (anchor_.line_id == focus_.line_id &&
         anchor_.column <= focus_.column);
    *start = forward ? anchor_ : focus_;
    *finish = forward ? focus_ : anchor_;
}

terminal::TextRange SelectionModel::range() const noexcept {
    terminal::TextRange result{};
    if (!HasSelection()) {
        return result;
    }

    if (rectangular_) {
        result.start.line_id = std::min(anchor_.line_id, focus_.line_id);
        result.end.line_id = std::max(anchor_.line_id, focus_.line_id);
        result.start.column = std::min(anchor_.column, focus_.column);
        result.end.column = std::max(anchor_.column, focus_.column);
    } else {
        NormalizedPoints(&result.start, &result.end);
    }
    result.rectangular = rectangular_;
    if (result.end.column != std::numeric_limits<unsigned>::max()) {
        ++result.end.column;
    }
    return result;
}

std::vector<ViewSpan> SelectionModel::SpansFor(
    const std::vector<std::uint64_t>& visible_line_ids,
    unsigned columns) const {
    std::vector<ViewSpan> spans;
    if (columns == 0 || !HasSelection()) {
        return spans;
    }

    const terminal::TextRange selected = range();
    if (selected.start.line_id == 0 || selected.end.line_id == 0) {
        return spans;
    }

    for (std::size_t row = 0; row < visible_line_ids.size(); ++row) {
        const std::uint64_t line_id = visible_line_ids[row];
        if (line_id == 0 || line_id < selected.start.line_id ||
            line_id > selected.end.line_id) {
            continue;
        }

        unsigned first_column = 0;
        unsigned end_column = columns;
        if (selected.rectangular) {
            first_column = selected.start.column;
            end_column = selected.end.column;
        } else if (selected.start.line_id == selected.end.line_id) {
            if (line_id != selected.start.line_id) {
                continue;
            }
            first_column = selected.start.column;
            end_column = selected.end.column;
        } else if (line_id == selected.start.line_id) {
            first_column = selected.start.column;
        } else if (line_id == selected.end.line_id) {
            end_column = selected.end.column;
        }

        first_column = std::min(first_column, columns);
        end_column = std::min(end_column, columns);
        if (first_column >= end_column) {
            continue;
        }
        spans.push_back(ViewSpan{
            static_cast<unsigned>(row),
            first_column,
            end_column - first_column});
    }
    return spans;
}

}  // namespace sutty::app
