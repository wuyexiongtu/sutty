#pragma once

#include <cstdint>
#include <vector>

#include "terminal_types.h"

namespace sutty::app {

// P1-07a-3: overlay scrollbar geometry. This module is deliberately free of
// windows.h so the thumb/track math can be reused by later selection tests.
inline constexpr int kScrollbarWidthDip = 10;
inline constexpr int kScrollbarMinThumbPx = 16;

struct ViewRect {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    int Width() const noexcept { return right - left; }
    int Height() const noexcept { return bottom - top; }
    bool Empty() const noexcept { return Width() <= 0 || Height() <= 0; }
};

struct ScrollbarLayoutInput {
    ViewRect track{};
    int width_px = 0;
    unsigned rows = 0;
    int scroll_offset = 0;
    int scroll_max_offset = 0;
    int min_thumb_px = kScrollbarMinThumbPx;
};

struct ScrollbarGeometry {
    bool visible = false;
    ViewRect track{};
    ViewRect thumb{};
    int scroll_max_offset = 0;
    int thumb_travel = 0;
};

enum class ScrollbarHit {
    kNone,
    kThumb,
    kTrackAbove,
    kTrackBelow,
};

// `scroll_max_offset` is measured from the bottom, so offset 0 puts the thumb
// at the bottom of the track and offset == max puts it at the top.
ScrollbarGeometry ComputeScrollbarGeometry(
    const ScrollbarLayoutInput& input) noexcept;

ScrollbarHit HitTestScrollbar(
    const ScrollbarGeometry& geometry,
    int x,
    int y) noexcept;

// Maps an absolute thumb-top position to the nearest scroll offset. The caller
// clamps the position to the track before calling when dragging outside.
int ScrollbarOffsetFromThumbTop(
    const ScrollbarGeometry& geometry,
    int thumb_top) noexcept;

// One contiguous selection run on a visible grid row. `row` is the snapshot
// row index, not an absolute line id. The caller converts this to the existing
// AppWindow SelectionSpan without making this module depend on app_window.h.
struct ViewSpan {
    unsigned row = 0;
    unsigned first_column = 0;
    unsigned column_count = 0;
};

// P1-07b: selection anchors are absolute line ids, so scrolling never changes
// the selection. The model is pure geometry/state: it never reads a screen,
// HWND or clipboard. Hit-testing and wide-cell snapping stay in AppWindow.
class SelectionModel {
public:
    void Clear() noexcept;

    // Starts a fresh selection. A line_id of 0 is not selectable and clears the
    // previous state. `rectangular` selects an Alt+drag block: line and column
    // bounds are normalized independently and every covered row uses the same
    // column interval.
    void Begin(terminal::TextPoint point, bool rectangular = false) noexcept;

    // Extends the current selection. With no valid anchor this behaves like
    // Begin, which is the "Shift+click without a selection" contract.
    void ExtendTo(terminal::TextPoint point) noexcept;

    bool HasAnchor() const noexcept;
    bool HasSelection() const noexcept;
    bool IsRectangular() const noexcept { return rectangular_; }

    terminal::TextPoint anchor() const noexcept { return anchor_; }
    terminal::TextPoint focus() const noexcept { return focus_; }

    // Normalized [start, end) range. Returns zeroes when there is no selection.
    terminal::TextRange range() const noexcept;

    // Emits at most one ViewSpan per visible row. Rows with line_id 0 are
    // skipped; columns beyond `columns` are clipped. Rectangular selections
    // emit the same column interval on every covered row. The visible ids are
    // in snapshot row order.
    std::vector<ViewSpan> SpansFor(
        const std::vector<std::uint64_t>& visible_line_ids,
        unsigned columns) const;

private:
    static bool ValidPoint(const terminal::TextPoint& point) noexcept;
    void NormalizedPoints(
        terminal::TextPoint* start,
        terminal::TextPoint* finish) const noexcept;

    terminal::TextPoint anchor_{};
    terminal::TextPoint focus_{};
    bool rectangular_ = false;
};

}  // namespace sutty::app
