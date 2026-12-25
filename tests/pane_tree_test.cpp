#include "pane_tree.h"

#include <cstdio>

namespace {

bool Check(bool condition, const char* name, bool* ok) {
    if (!condition) {
        std::printf("FAIL %s\n", name);
        *ok = false;
    }
    return condition;
}

}  // namespace

int main() {
    using sutty::PaneNode;
    using sutty::PaneTree;
    using sutty::SplitAxis;
    using sutty::SplitDirection;
    using sutty::TabGroup;

    bool ok = true;

    // 1. Empty/initialization invariants and rejected inputs.
    PaneTree tree;
    Check(tree.empty(), "empty_tree", &ok);
    Check(tree.IsValid(), "empty_valid", &ok);
    Check(!tree.CanSplit(), "empty_no_split", &ok);
    Check(!tree.CanClosePane(), "empty_no_close", &ok);
    Check(!tree.Initialize(0), "init_zero_rejected", &ok);
    Check(tree.Initialize(11), "init_ok", &ok);
    Check(!tree.Initialize(12), "init_twice_rejected", &ok);
    Check(tree.IsValid(), "init_valid", &ok);
    Check(tree.pane_count() == 1 && tree.focused_pane_id() == 11,
          "init_count_focus", &ok);
    const PaneNode* root = tree.root();
    Check(root != nullptr && root->leaf && root->pane_id == 11 &&
              root->last_focused_pane_id == 11,
          "init_root_leaf", &ok);
    Check(tree.CanSplit() && tree.CanSplit(SplitAxis::kColumns) &&
              tree.CanSplit(SplitAxis::kRows) && !tree.CanClosePane(),
          "init_capabilities", &ok);
    Check(!tree.Split(SplitAxis::kColumns, 0), "split_zero_rejected", &ok);
    Check(!tree.Split(SplitAxis::kColumns, 11), "split_duplicate_rejected", &ok);
    Check(!tree.SetFocus(99), "focus_unknown_rejected", &ok);
    Check(!tree.CloseFocusedPane(11), "close_last_rejected", &ok);
    Check(!tree.CloseFocusedPane(99), "close_unknown_rejected", &ok);
    Check(tree.pane_count() == 1 && tree.focused_pane_id() == 11,
          "init_rejections_unchanged", &ok);

    // 2. Split right (columns): existing pane stays first, new pane is second
    // and focused.
    Check(tree.Split(SplitAxis::kColumns, 12), "split_right_ok", &ok);
    root = tree.root();
    Check(root != nullptr && !root->leaf && root->axis == SplitAxis::kColumns &&
              root->ratio_permille == sutty::kDefaultSplitRatioPermille &&
              root->first != nullptr && root->first->leaf &&
              root->first->pane_id == 11 && root->second != nullptr &&
              root->second->leaf && root->second->pane_id == 12,
          "split_right_structure", &ok);
    Check(root != nullptr && root->last_focused_pane_id == 12 &&
              tree.focused_pane_id() == 12 && tree.pane_count() == 2,
          "split_right_focus", &ok);
    Check(tree.IsValid(), "split_right_valid", &ok);

    // 2b. A second side-by-side split would create a third column: rejected.
    Check(tree.CanSplit(SplitAxis::kRows) &&
              !tree.CanSplit(SplitAxis::kColumns) && tree.CanSplit(),
          "two_columns_only_rows_allowed", &ok);
    Check(!tree.Split(SplitAxis::kColumns, 99), "third_column_rejected", &ok);
    Check(tree.pane_count() == 2 && tree.focused_pane_id() == 12 &&
              tree.IsValid(),
          "third_column_unchanged", &ok);

    // 3. Split down on the focused pane creates nested rows under second.
    Check(tree.Split(SplitAxis::kRows, 13), "split_down_ok", &ok);
    root = tree.root();
    Check(root != nullptr && root->axis == SplitAxis::kColumns &&
              root->last_focused_pane_id == 13 && root->first != nullptr &&
              root->first->leaf && root->first->pane_id == 11 &&
              root->second != nullptr && !root->second->leaf &&
              root->second->axis == SplitAxis::kRows &&
              root->second->first->pane_id == 12 &&
              root->second->second->pane_id == 13 &&
              root->second->last_focused_pane_id == 13,
          "split_down_structure", &ok);
    Check(tree.focused_pane_id() == 13 && tree.pane_count() == 3 &&
              tree.IsValid(),
          "split_down_focus", &ok);

    // 3b. Right-bottom leaf sits in the second row of the second column:
    // neither another row nor another column is allowed from here.
    Check(!tree.CanSplit(SplitAxis::kColumns) &&
              !tree.CanSplit(SplitAxis::kRows) && !tree.CanSplit(),
          "three_pane_corner_blocks_both", &ok);
    Check(!tree.Split(SplitAxis::kColumns, 98) &&
              !tree.Split(SplitAxis::kRows, 98) &&
              tree.pane_count() == 3 && tree.focused_pane_id() == 13 &&
              tree.IsValid(),
          "three_pane_corner_rejections_unchanged", &ok);
    // Focusing the full-height left pane only leaves a fourth bottom split.
    Check(tree.SetFocus(11), "focus_left_span", &ok);
    Check(tree.CanSplit(SplitAxis::kRows) &&
              !tree.CanSplit(SplitAxis::kColumns) && tree.CanSplit(),
          "left_span_only_rows_allowed", &ok);
    Check(!tree.Split(SplitAxis::kColumns, 14), "left_span_third_column_rejected",
          &ok);
    Check(tree.pane_count() == 3 && tree.focused_pane_id() == 11 &&
              tree.IsValid(),
          "left_span_rejection_unchanged", &ok);

    // 4. Fourth pane completes a 2x2 quad (columns root, rows in both columns);
    // further splits are rejected unchanged.
    Check(tree.Split(SplitAxis::kRows, 14), "split_fourth_ok", &ok);
    root = tree.root();
    Check(root != nullptr && !root->leaf && root->axis == SplitAxis::kColumns &&
              root->first != nullptr && !root->first->leaf &&
              root->first->axis == SplitAxis::kRows &&
              root->first->first->pane_id == 11 &&
              root->first->second->pane_id == 14 &&
              root->second != nullptr && !root->second->leaf &&
              root->second->axis == SplitAxis::kRows &&
              root->second->first->pane_id == 12 &&
              root->second->second->pane_id == 13,
          "fourth_quad_structure", &ok);
    Check(tree.pane_count() == sutty::kMaxPanesPerTab &&
              tree.focused_pane_id() == 14 && !tree.CanSplit() &&
              !tree.CanSplit(SplitAxis::kColumns) &&
              !tree.CanSplit(SplitAxis::kRows) && tree.CanClosePane() &&
              tree.IsValid(),
          "fourth_cap", &ok);
    Check(!tree.Split(SplitAxis::kColumns, 15), "fifth_rejected", &ok);
    Check(!tree.Split(SplitAxis::kRows, 16), "fifth_rejected_again", &ok);
    Check(tree.pane_count() == 4 && tree.focused_pane_id() == 14 &&
              tree.IsValid(),
          "fifth_unchanged", &ok);

    // 5. Focus history is recorded on every ancestor; closing a leaf promotes
    // its sibling subtree and restores that subtree's last focused pane.
    Check(tree.SetFocus(12), "focus_12_ok", &ok);
    root = tree.root();
    Check(tree.focused_pane_id() == 12 && root != nullptr &&
              root->last_focused_pane_id == 12 &&
              root->first != nullptr &&
              root->first->last_focused_pane_id == 14 &&
              root->second != nullptr &&
              root->second->last_focused_pane_id == 12,
          "focus_history_propagates", &ok);
    Check(tree.SetFocus(11), "focus_11_ok", &ok);
    Check(!tree.CloseFocusedPane(12), "close_nonfocused_rejected", &ok);
    Check(tree.pane_count() == 4 && tree.focused_pane_id() == 11,
          "close_nonfocused_unchanged", &ok);

    Check(tree.CloseFocusedPane(11), "close_11_ok", &ok);
    root = tree.root();
    Check(root != nullptr && !root->leaf && root->axis == SplitAxis::kColumns &&
              root->first != nullptr && root->first->leaf &&
              root->first->pane_id == 14 &&
              root->second != nullptr && !root->second->leaf &&
              root->second->axis == SplitAxis::kRows &&
              root->second->first->pane_id == 12 &&
              root->second->second->pane_id == 13,
          "close_promotes_sibling_leaf", &ok);
    Check(tree.pane_count() == 3 && tree.focused_pane_id() == 14 &&
              tree.IsValid(),
          "close_promotes_history_focus", &ok);

    // 6. Closing the left leaf promotes the right rows subtree and restores its
    // remembered focus; repeated closes collapse back to a single leaf.
    Check(tree.SetFocus(13) && tree.SetFocus(12) && tree.SetFocus(14),
          "focus_13_12_14_ok", &ok);
    Check(tree.CloseFocusedPane(14), "close_14_ok", &ok);
    root = tree.root();
    Check(root != nullptr && !root->leaf && root->axis == SplitAxis::kRows &&
              root->first->pane_id == 12 && root->second->pane_id == 13,
          "close_14_promotes_rows_subtree", &ok);
    Check(tree.pane_count() == 2 && tree.focused_pane_id() == 12 &&
              tree.IsValid(),
          "close_14_focus_12", &ok);
    Check(tree.CloseFocusedPane(12), "close_12_ok", &ok);
    root = tree.root();
    Check(root != nullptr && root->leaf && root->pane_id == 13 &&
              tree.pane_count() == 1 && tree.focused_pane_id() == 13 &&
              !tree.CanClosePane() && tree.IsValid(),
          "close_to_single", &ok);
    Check(!tree.CloseFocusedPane(13), "close_final_rejected", &ok);
    Check(tree.pane_count() == 1 && tree.IsValid(), "close_final_unchanged", &ok);

    // 7. TabGroup wraps a stable tab id and maps split directions to axes,
    // enforcing the 2x2 directional limit through the wrapper as well.
    TabGroup invalid_tab(0, 21);
    Check(!invalid_tab.valid(), "tab_zero_id_invalid", &ok);
    TabGroup invalid_pane(5, 0);
    Check(!invalid_pane.valid() && !invalid_pane.CanSplit(SplitDirection::kRight),
          "tab_zero_pane_invalid", &ok);
    Check(!invalid_pane.Split(SplitDirection::kRight, 22),
          "tab_invalid_split_rejected", &ok);

    TabGroup group(5, 21);
    Check(group.valid() && group.id() == 5 &&
              group.tree().pane_count() == 1 &&
              group.tree().focused_pane_id() == 21,
          "tab_init", &ok);
    Check(group.Split(SplitDirection::kRight, 22), "tab_split_right", &ok);
    Check(group.id() == 5 && group.tree().focused_pane_id() == 22 &&
              group.tree().root()->axis == SplitAxis::kColumns &&
              group.CanSplit(SplitDirection::kBottom) &&
              !group.CanSplit(SplitDirection::kRight) && group.valid(),
          "tab_right_axis", &ok);
    Check(group.Split(SplitDirection::kBottom, 23), "tab_split_bottom", &ok);
    Check(group.id() == 5 && group.tree().focused_pane_id() == 23 &&
              group.tree().root()->second->axis == SplitAxis::kRows &&
              group.tree().pane_count() == 3 && group.valid(),
          "tab_bottom_axis", &ok);
    Check(!group.CanSplit(SplitDirection::kRight) &&
              !group.CanSplit(SplitDirection::kBottom) &&
              !group.Split(SplitDirection::kRight, 24) &&
              !group.Split(SplitDirection::kBottom, 24) &&
              group.tree().pane_count() == 3 &&
              group.tree().focused_pane_id() == 23 && group.valid(),
          "tab_three_pane_corner_rejected", &ok);
    Check(group.SetFocus(21), "tab_focus_left_span", &ok);
    Check(group.CanSplit(SplitDirection::kBottom) &&
              !group.CanSplit(SplitDirection::kRight),
          "tab_left_span_directional", &ok);
    Check(!group.Split(SplitDirection::kRight, 24),
          "tab_third_column_rejected", &ok);
    Check(group.Split(SplitDirection::kBottom, 24), "tab_split_fourth", &ok);
    Check(group.tree().root()->first->axis == SplitAxis::kRows &&
              group.tree().root()->second->axis == SplitAxis::kRows &&
              group.tree().focused_pane_id() == 24,
          "tab_fourth_quad_structure", &ok);
    Check(!group.Split(SplitDirection::kBottom, 25), "tab_max_rejected", &ok);
    Check(!group.Split(SplitDirection::kBottom, 24), "tab_duplicate_rejected",
          &ok);
    Check(group.tree().pane_count() == 4 && group.tree().focused_pane_id() == 24 &&
              group.id() == 5 && group.valid(),
          "tab_max_unchanged", &ok);
    Check(group.SetFocus(21) && group.CloseFocusedPane(21),
          "tab_close_first", &ok);
    Check(group.id() == 5 && group.tree().focused_pane_id() == 24 &&
              group.tree().pane_count() == 3 && group.valid(),
          "tab_close_keeps_tab_id", &ok);

    // 8. ClosePane can remove a non-focused leaf without stealing focus, then
    // collapses the remaining leaves like the focused-close path.
    Check(!group.ClosePane(99), "tab_close_pane_unknown_rejected", &ok);
    Check(group.ClosePane(22), "tab_close_pane_background_ok", &ok);
    Check(group.tree().focused_pane_id() == 24 &&
              group.tree().pane_count() == 2 && group.valid() &&
              group.tree().root()->first->pane_id == 24 &&
              group.tree().root()->second->pane_id == 23,
          "tab_close_pane_keeps_focus", &ok);
    Check(group.ClosePane(24), "tab_close_pane_focused_ok", &ok);
    Check(group.tree().focused_pane_id() == 23 &&
              group.tree().pane_count() == 1 && group.valid(),
          "tab_close_pane_promotes_sibling", &ok);
    Check(!group.ClosePane(23), "tab_close_pane_last_rejected", &ok);
    Check(group.tree().pane_count() == 1 &&
              group.tree().focused_pane_id() == 23 && group.valid(),
          "tab_close_pane_last_unchanged", &ok);

    // 9. RC-06-6b: split ratio mutation with path addressing and clamping.
    PaneTree ratio_tree(31);
    Check(ratio_tree.Split(SplitAxis::kColumns, 32), "ratio_split_ok", &ok);
    Check(ratio_tree.SetSplitRatio(0u, 0u, 700) &&
              ratio_tree.root()->ratio_permille == 700 &&
              ratio_tree.IsValid(),
          "ratio_set_root", &ok);
    Check(ratio_tree.SetSplitRatio(0u, 0u, 5) &&
              ratio_tree.root()->ratio_permille ==
                  sutty::kMinSplitRatioPermille,
          "ratio_clamp_min", &ok);
    Check(ratio_tree.SetSplitRatio(0u, 0u, 999) &&
              ratio_tree.root()->ratio_permille ==
                  sutty::kMaxSplitRatioPermille,
          "ratio_clamp_max", &ok);
    Check(!ratio_tree.SetSplitRatio(0u, 1u, 600) &&
              !ratio_tree.SetSplitRatio(1u, 1u, 600) &&
              !ratio_tree.SetSplitRatio(0u, 9u, 600) &&
              ratio_tree.root()->ratio_permille ==
                  sutty::kMaxSplitRatioPermille,
          "ratio_bad_path_rejected", &ok);
    Check(ratio_tree.Split(SplitAxis::kRows, 33), "ratio_nested_split", &ok);
    Check(ratio_tree.SetSplitRatio(1u, 1u, 300) &&
              ratio_tree.root()->second->axis == SplitAxis::kRows &&
              ratio_tree.root()->second->ratio_permille == 300 &&
              ratio_tree.root()->ratio_permille ==
                  sutty::kMaxSplitRatioPermille && ratio_tree.IsValid(),
          "ratio_set_nested", &ok);

    std::printf("pane_tree_test max=%zu final_count=%zu valid=%d %s\n",
                sutty::kMaxPanesPerTab, group.tree().pane_count(),
                group.valid() ? 1 : 0, ok ? "pane_tree=ok" : "pane_tree=failed");
    return ok ? 0 : 1;
}