#include "pane_layout.h"

#include <algorithm>
#include <limits>

namespace sutty {
namespace {

RECT MakeRect(int left, int top, int right, int bottom) noexcept {
    RECT rect{};
    rect.left = left;
    rect.top = top;
    rect.right = right;
    rect.bottom = bottom;
    return rect;
}

struct SplitRects {
    RECT first{};
    RECT second{};
    RECT divider{};
    bool has_divider = false;
};

SplitRects SplitParentRect(const RECT& parent,
                           SplitAxis axis,
                           int ratio_permille,
                           const win32::DpiMetrics& dpi) noexcept {
    SplitRects result;
    const int left = parent.left;
    const int top = parent.top;
    const int right = parent.right;
    const int bottom = parent.bottom;
    const int clamped_ratio = std::clamp(ratio_permille, 0, 1000);

    if (axis == SplitAxis::kColumns) {
        const int width = std::max(0, right - left);
        const int divider = std::min(width, std::max(1, PaneDividerThickness(axis, dpi)));
        const int usable = std::max(0, width - divider);
        const int first_size = static_cast<int>(
            (static_cast<long long>(usable) * clamped_ratio) / 1000);
        const int divider_left = left + first_size;
        result.first = MakeRect(left, top, divider_left, bottom);
        result.divider = MakeRect(divider_left, top, divider_left + divider, bottom);
        result.second =
            MakeRect(divider_left + divider, top, right, bottom);
        result.has_divider = width > 0 && divider > 0 && bottom > top;
        return result;
    }

    const int height = std::max(0, bottom - top);
    const int divider = std::min(height, std::max(1, PaneDividerThickness(axis, dpi)));
    const int usable = std::max(0, height - divider);
    const int first_size = static_cast<int>(
        (static_cast<long long>(usable) * clamped_ratio) / 1000);
    const int divider_top = top + first_size;
    result.first = MakeRect(left, top, right, divider_top);
    result.divider = MakeRect(left, divider_top, right, divider_top + divider);
    result.second = MakeRect(left, divider_top + divider, right, bottom);
    result.has_divider = height > 0 && divider > 0 && right > left;
    return result;
}

render::GridLayout ComputePaneGrid(const RECT& rect,
                                   unsigned cell_width,
                                   unsigned cell_height,
                                   bool force_min_one) {
    render::GridLayout grid =
        render::ComputeGridLayout(rect, cell_width, cell_height);
    if (grid.valid || !force_min_one || cell_width == 0 || cell_height == 0) {
        return grid;
    }
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
        return grid;
    }
    grid.canvas = rect;
    grid.cell_width = cell_width;
    grid.cell_height = cell_height;
    grid.columns = 1;
    grid.rows = 1;
    grid.origin_x = rect.left + (width - static_cast<int>(cell_width)) / 2;
    grid.origin_y = rect.top + (height - static_cast<int>(cell_height)) / 2;
    grid.valid = true;
    return grid;
}

void LayoutNode(const PaneNode* node,
                const RECT& rect,
                const win32::DpiMetrics& dpi,
                unsigned cell_width,
                unsigned cell_height,
                bool multi_pane,
                std::uint32_t path_bits,
                unsigned path_depth,
                PaneLayout* layout) {
    if (node == nullptr || layout == nullptr) {
        return;
    }
    if (node->leaf) {
        PaneLayoutEntry entry;
        entry.pane_id = node->pane_id;
        entry.rect = rect;
        entry.grid =
            ComputePaneGrid(rect, cell_width, cell_height, multi_pane);
        layout->entries.push_back(entry);
        return;
    }
    const SplitRects split =
        SplitParentRect(rect, node->axis, node->ratio_permille, dpi);
    if (split.has_divider) {
        layout->dividers.push_back(split.divider);
        PaneDividerInfo info;
        info.rect = split.divider;
        info.parent_rect = rect;
        info.axis = node->axis;
        info.path_bits = path_bits;
        info.path_depth = path_depth;
        info.ratio_permille = node->ratio_permille;
        info.thickness = node->axis == SplitAxis::kColumns
                             ? split.divider.right - split.divider.left
                             : split.divider.bottom - split.divider.top;
        layout->divider_infos.push_back(info);
    }
    LayoutNode(node->first.get(), split.first, dpi, cell_width, cell_height,
               multi_pane, (path_bits << 1u), path_depth + 1u, layout);
    LayoutNode(node->second.get(), split.second, dpi, cell_width, cell_height,
               multi_pane, (path_bits << 1u) | 1u, path_depth + 1u, layout);
}

}  // namespace

int PaneDividerThickness(SplitAxis axis, const win32::DpiMetrics& dpi) noexcept {
    const int scaled = axis == SplitAxis::kColumns ? dpi.ScaleDipX(kPaneDividerDip)
                                                   : dpi.ScaleDipY(kPaneDividerDip);
    return std::max(1, scaled);
}

PaneLayout ComputePaneLayout(const RECT& canvas,
                             const PaneTree& tree,
                             const win32::DpiMetrics& dpi,
                             unsigned cell_width,
                             unsigned cell_height) {
    PaneLayout layout;
    if (tree.empty() || !tree.IsValid() || tree.root() == nullptr) {
        return layout;
    }
    const bool multi_pane = tree.pane_count() > 1;
    LayoutNode(tree.root(), canvas, dpi, cell_width, cell_height, multi_pane, 0u,
               0u, &layout);
    layout.valid = !layout.entries.empty();
    return layout;
}

}  // namespace sutty