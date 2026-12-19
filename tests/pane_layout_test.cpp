#include "pane_layout.h"

#include <algorithm>
#include <cstdio>

namespace {

bool Check(bool condition, const char* name, bool* ok) {
    if (!condition) {
        std::printf("FAIL %s\n", name);
        *ok = false;
    }
    return condition;
}

bool SameRect(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right &&
           a.bottom == b.bottom;
}

bool SameGrid(const sutty::render::GridLayout& a,
              const sutty::render::GridLayout& b) {
    return a.valid == b.valid && SameRect(a.canvas, b.canvas) &&
           a.cell_width == b.cell_width && a.cell_height == b.cell_height &&
           a.columns == b.columns && a.rows == b.rows &&
           a.origin_x == b.origin_x && a.origin_y == b.origin_y;
}

long long Area(const RECT& rect) {
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return 0;
    }
    return static_cast<long long>(rect.right - rect.left) *
           static_cast<long long>(rect.bottom - rect.top);
}

bool Overlap(const RECT& a, const RECT& b) {
    const int left = std::max(a.left, b.left);
    const int top = std::max(a.top, b.top);
    const int right = std::min(a.right, b.right);
    const int bottom = std::min(a.bottom, b.bottom);
    return right > left && bottom > top;
}

}  // namespace

int main() {
    using sutty::ComputePaneLayout;
    using sutty::PaneLayout;
    using sutty::PaneLayoutEntry;
    using sutty::PaneTree;
    using sutty::SplitAxis;
    using sutty::win32::DpiMetrics;

    bool ok = true;
    const RECT canvas{0, 36, 1000, 636};
    const DpiMetrics dpi96{96, 96};

    // 1. Empty tree rejected; single pane equals legacy canvas/grid exactly.
    PaneTree empty_tree;
    const PaneLayout empty_layout =
        ComputePaneLayout(canvas, empty_tree, dpi96, 8, 16);
    Check(!empty_layout.valid && empty_layout.entries.empty() &&
              empty_layout.dividers.empty(),
          "empty_rejected", &ok);

    PaneTree single(11);
    const PaneLayout single_layout =
        ComputePaneLayout(canvas, single, dpi96, 8, 16);
    const sutty::render::GridLayout legacy =
        sutty::render::ComputeGridLayout(canvas, 8, 16);
    Check(single_layout.valid && single_layout.entries.size() == 1 &&
              single_layout.dividers.empty(),
          "single_shape", &ok);
    if (single_layout.entries.size() == 1) {
        const PaneLayoutEntry& entry = single_layout.entries[0];
        Check(entry.pane_id == 11 && SameRect(entry.rect, canvas),
              "single_rect", &ok);
        Check(SameGrid(entry.grid, legacy), "single_grid_identical", &ok);
        Check(single_layout.Find(11) == &entry &&
                  single_layout.Find(99) == nullptr,
              "single_find", &ok);
    }

    // 2. Two columns: divider 1 px at 96 DPI, floor half, remainder to second.
    PaneTree two(11);
    Check(two.Split(SplitAxis::kColumns, 12), "two_split", &ok);
    const PaneLayout two_layout =
        ComputePaneLayout(canvas, two, dpi96, 8, 16);
    Check(two_layout.valid && two_layout.entries.size() == 2 &&
              two_layout.dividers.size() == 1,
          "two_shape", &ok);
    if (two_layout.entries.size() == 2 && two_layout.dividers.size() == 1) {
        const PaneLayoutEntry& left = two_layout.entries[0];
        const PaneLayoutEntry& right = two_layout.entries[1];
        Check(left.pane_id == 11 && right.pane_id == 12, "two_order", &ok);
        Check(SameRect(left.rect, RECT{0, 36, 499, 636}), "two_left", &ok);
        Check(SameRect(two_layout.dividers[0], RECT{499, 36, 500, 636}),
              "two_divider", &ok);
        Check(SameRect(right.rect, RECT{500, 36, 1000, 636}), "two_right", &ok);
        Check(Area(left.rect) + Area(two_layout.dividers[0]) +
                      Area(right.rect) ==
                  Area(canvas),
              "two_fill_exactly", &ok);
        Check(left.grid.valid && left.grid.columns == 62 &&
                  left.grid.rows == 37 && left.grid.origin_x == 1 &&
                  left.grid.origin_y == 40 && SameRect(left.grid.canvas, left.rect),
              "two_left_grid", &ok);
        Check(right.grid.valid && right.grid.columns == 62 &&
                  right.grid.rows == 37 && right.grid.origin_x == 502 &&
                  right.grid.origin_y == 40 &&
                  SameRect(right.grid.canvas, right.rect),
              "two_right_grid", &ok);
    }

    // 3. Four panes: 2x2 grid (columns root, rows in both columns).
    PaneTree four(11);
    Check(four.Split(SplitAxis::kColumns, 12), "four_split1", &ok);
    Check(four.Split(SplitAxis::kRows, 13), "four_split2", &ok);
    Check(four.SetFocus(11), "four_focus_left", &ok);
    Check(four.Split(SplitAxis::kRows, 14), "four_split3", &ok);
    Check(four.pane_count() == 4, "four_count", &ok);
    const PaneLayout four_layout =
        ComputePaneLayout(canvas, four, dpi96, 8, 16);
    Check(four_layout.valid && four_layout.entries.size() == 4 &&
              four_layout.dividers.size() == 3,
          "four_shape", &ok);
    if (four_layout.entries.size() == 4 && four_layout.dividers.size() == 3) {
        const auto& e = four_layout.entries;
        Check(e[0].pane_id == 11 && e[1].pane_id == 14 &&
                  e[2].pane_id == 12 && e[3].pane_id == 13,
              "four_order", &ok);
        Check(SameRect(e[0].rect, RECT{0, 36, 499, 335}), "four_p11", &ok);
        Check(SameRect(e[1].rect, RECT{0, 336, 499, 636}), "four_p14", &ok);
        Check(SameRect(four_layout.dividers[0], RECT{499, 36, 500, 636}),
              "four_root_divider", &ok);
        Check(SameRect(four_layout.dividers[1], RECT{0, 335, 499, 336}),
              "four_left_rows_divider", &ok);
        Check(SameRect(e[2].rect, RECT{500, 36, 1000, 335}), "four_p12", &ok);
        Check(SameRect(e[3].rect, RECT{500, 336, 1000, 636}), "four_p13", &ok);
        Check(SameRect(four_layout.dividers[2], RECT{500, 335, 1000, 336}),
              "four_right_rows_divider", &ok);

        long long total = Area(canvas);
        long long occupied = 0;
        for (const auto& entry : e) {
            occupied += Area(entry.rect);
        }
        for (const RECT& divider : four_layout.dividers) {
            occupied += Area(divider);
            Check(divider.left >= canvas.left && divider.right <= canvas.right &&
                      divider.top >= canvas.top &&
                      divider.bottom <= canvas.bottom,
                  "four_divider_in_canvas", &ok);
        }
        Check(occupied == total, "four_fill_exactly", &ok);
        bool pair_overlap = false;
        for (std::size_t i = 0; i < e.size(); ++i) {
            for (std::size_t j = i + 1; j < e.size(); ++j) {
                pair_overlap = pair_overlap || Overlap(e[i].rect, e[j].rect);
            }
        }
        Check(!pair_overlap, "four_no_pane_overlap", &ok);
        for (const auto& entry : e) {
            Check(entry.grid.valid &&
                      SameRect(entry.grid.canvas, entry.rect) &&
                      entry.grid.columns ==
                          static_cast<unsigned>((entry.rect.right -
                                                 entry.rect.left) /
                                                8) &&
                      entry.grid.rows ==
                          static_cast<unsigned>((entry.rect.bottom -
                                                 entry.rect.top) /
                                                16),
                  "four_pane_grid", &ok);
        }
    }

    // 4. DPI-scaled divider thickness and cell metrics at 96/120/168 DPI.
    const DpiMetrics dpi120{120, 120};
    const DpiMetrics dpi168{168, 168};
    Check(sutty::PaneDividerThickness(SplitAxis::kColumns, dpi96) == 1 &&
              sutty::PaneDividerThickness(SplitAxis::kColumns, dpi120) == 1 &&
              sutty::PaneDividerThickness(SplitAxis::kColumns, dpi168) == 2,
          "divider_thickness_columns", &ok);
    Check(sutty::PaneDividerThickness(SplitAxis::kRows, dpi96) == 1 &&
              sutty::PaneDividerThickness(SplitAxis::kRows, dpi120) == 1 &&
              sutty::PaneDividerThickness(SplitAxis::kRows, dpi168) == 2,
          "divider_thickness_rows", &ok);

    const RECT dpi_canvas{0, 0, 802, 402};
    PaneTree dpi_two(11);
    Check(dpi_two.Split(SplitAxis::kRows, 12), "dpi_split", &ok);
    const PaneLayout layout168 =
        ComputePaneLayout(dpi_canvas, dpi_two, dpi168, 14, 28);
    Check(layout168.valid && layout168.entries.size() == 2 &&
              layout168.dividers.size() == 1,
          "dpi168_shape", &ok);
    if (layout168.entries.size() == 2 && layout168.dividers.size() == 1) {
        // Height 402, divider 2, usable 400, first=200, second=200.
        Check(SameRect(layout168.entries[0].rect, RECT{0, 0, 802, 200}),
              "dpi168_top", &ok);
        Check(SameRect(layout168.dividers[0], RECT{0, 200, 802, 202}),
              "dpi168_divider", &ok);
        Check(SameRect(layout168.entries[1].rect, RECT{0, 202, 802, 402}),
              "dpi168_bottom", &ok);
        Check(layout168.entries[0].grid.columns == 57 &&
                  layout168.entries[0].grid.rows == 7 &&
                  layout168.entries[1].grid.columns == 57 &&
                  layout168.entries[1].grid.rows == 7,
              "dpi168_grid_metrics", &ok);
    }
    const PaneLayout layout120 =
        ComputePaneLayout(dpi_canvas, dpi_two, dpi120, 10, 20);
    if (layout120.valid && layout120.entries.size() == 2) {
        // Divider still 1 px; usable 401; first 200, second 201.
        Check(SameRect(layout120.entries[0].rect, RECT{0, 0, 802, 200}),
              "dpi120_top", &ok);
        Check(SameRect(layout120.entries[1].rect, RECT{0, 201, 802, 402}),
              "dpi120_bottom", &ok);
        Check(layout120.entries[0].grid.columns == 80 &&
                  layout120.entries[0].grid.rows == 10 &&
                  layout120.entries[1].grid.columns == 80 &&
                  layout120.entries[1].grid.rows == 10,
              "dpi120_grid_metrics", &ok);
    } else {
        Check(false, "dpi120_shape", &ok);
    }

    // 5. Multi-pane minimum grid is 1x1; single-pane retains legacy invalid.
    const RECT tiny_single_canvas{0, 0, 12, 12};
    PaneTree tiny_single(11);
    const PaneLayout tiny_single_layout =
        ComputePaneLayout(tiny_single_canvas, tiny_single, dpi96, 8, 16);
    Check(tiny_single_layout.entries.size() == 1 &&
              !tiny_single_layout.entries[0].grid.valid,
          "tiny_single_legacy_invalid", &ok);

    const RECT tiny{0, 0, 12, 30};
    PaneTree tiny_multi(11);
    Check(tiny_multi.Split(SplitAxis::kColumns, 12), "tiny_split", &ok);
    const PaneLayout tiny_multi_layout =
        ComputePaneLayout(tiny, tiny_multi, dpi96, 8, 16);
    Check(tiny_multi_layout.valid && tiny_multi_layout.entries.size() == 2,
          "tiny_multi_valid", &ok);
    for (const auto& entry : tiny_multi_layout.entries) {
        Check(entry.grid.valid && entry.grid.columns == 1 &&
                  entry.grid.rows == 1 &&
                  SameRect(entry.grid.canvas, entry.rect),
              "tiny_multi_min_one", &ok);
    }
    if (tiny_multi_layout.entries.size() == 2) {
        Check(tiny_multi_layout.entries[0].rect.right == 5 &&
                  tiny_multi_layout.entries[1].rect.left == 6,
              "tiny_multi_widths", &ok);
        Check(tiny_multi_layout.entries[0].grid.origin_x == -1 &&
                  tiny_multi_layout.entries[1].grid.origin_x == 5 &&
                  tiny_multi_layout.entries[0].grid.origin_y == 7 &&
                  tiny_multi_layout.entries[1].grid.origin_y == 7,
              "tiny_multi_centered", &ok);
    }

    if (ok) {
        std::printf("pane_layout=ok\n");
    }
    return ok ? 0 : 1;
}