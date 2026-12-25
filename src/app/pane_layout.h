#pragma once

#include <windows.h>

#include <cstddef>
#include <vector>

#include "pane_tree.h"
#include "dpi.h"
#include "grid_layout.h"

namespace sutty {

// P4-07 P2-1: pure geometry for a tab's split-pane tree. One leaf fills the
// canvas without a divider (single-pane layout stays pixel-identical to the
// existing GridLayout); internal nodes split their rectangle by ratio with a
// DPI-scaled divider between children.
inline constexpr int kPaneDividerDip = 1;
inline constexpr int kPaneDividerHitSlopDip = 4;
inline constexpr int kPaneMinContentDip = 48;

struct PaneLayoutEntry {
    std::uint32_t pane_id = 0;
    RECT rect{};
    render::GridLayout grid{};
};

// RC-06-6b: divider metadata used for hit testing and ratio dragging.
struct PaneDividerInfo {
    RECT rect{};
    RECT parent_rect{};
    SplitAxis axis = SplitAxis::kColumns;
    std::uint32_t path_bits = 0;
    unsigned path_depth = 0;
    int ratio_permille = kDefaultSplitRatioPermille;
    int thickness = 1;
};

struct PaneLayout {
    std::vector<PaneLayoutEntry> entries;
    std::vector<RECT> dividers;
    std::vector<PaneDividerInfo> divider_infos;
    bool valid = false;

    const PaneLayoutEntry* Find(std::uint32_t pane_id) const noexcept {
        for (const PaneLayoutEntry& entry : entries) {
            if (entry.pane_id == pane_id) {
                return &entry;
            }
        }
        return nullptr;
    }
};

int PaneDividerThickness(SplitAxis axis, const win32::DpiMetrics& dpi) noexcept;

// Computes pane rectangles, divider rectangles and per-pane grids for `tree`
// inside `canvas`. Single-pane trees produce exactly one entry whose rect is
// `canvas` and whose grid equals render::ComputeGridLayout(canvas, ...).
// Multi-pane trees keep every positive-area pane at least 1x1 even when its
// rectangle is smaller than one cell.
PaneLayout ComputePaneLayout(const RECT& canvas,
                             const PaneTree& tree,
                             const win32::DpiMetrics& dpi,
                             unsigned cell_width,
                             unsigned cell_height);

}  // namespace sutty