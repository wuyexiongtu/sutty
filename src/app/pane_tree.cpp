#include "pane_tree.h"

#include <algorithm>
#include <utility>

namespace sutty {
namespace {

bool IsValidAxis(SplitAxis axis) noexcept {
    return axis == SplitAxis::kColumns || axis == SplitAxis::kRows;
}

bool ContainsRec(const PaneNode* node, std::uint32_t pane_id) noexcept {
    if (node == nullptr || pane_id == 0) {
        return false;
    }
    if (node->leaf) {
        return node->pane_id == pane_id;
    }
    return ContainsRec(node->first.get(), pane_id) ||
           ContainsRec(node->second.get(), pane_id);
}

std::uint32_t FirstLeafId(const PaneNode* node) noexcept {
    while (node != nullptr) {
        if (node->leaf) {
            return node->pane_id;
        }
        node = node->first.get();
    }
    return 0;
}

struct PaneExtent {
    int columns = 0;
    int rows = 0;
};

int MaxInt(int a, int b) noexcept {
    return a > b ? a : b;
}

PaneExtent CombineExtent(SplitAxis axis, PaneExtent first,
                         PaneExtent second) noexcept {
    if (axis == SplitAxis::kColumns) {
        return PaneExtent{first.columns + second.columns,
                          MaxInt(first.rows, second.rows)};
    }
    return PaneExtent{MaxInt(first.columns, second.columns),
                      first.rows + second.rows};
}

PaneExtent ExtentRec(const PaneNode* node) noexcept {
    if (node == nullptr) {
        return PaneExtent{};
    }
    if (node->leaf) {
        return PaneExtent{1, 1};
    }
    return CombineExtent(node->axis, ExtentRec(node->first.get()),
                         ExtentRec(node->second.get()));
}

// Computes the resulting column/row extent as if the focused leaf were split
// along `axis`. The leaf itself becomes a two-cell subtree along that axis.
PaneExtent SplitExtentRec(const PaneNode* node,
                          std::uint32_t focused_pane_id,
                          SplitAxis axis,
                          bool* found) noexcept {
    if (node == nullptr) {
        return PaneExtent{};
    }
    if (node->leaf) {
        if (node->pane_id == focused_pane_id) {
            *found = true;
            return axis == SplitAxis::kColumns ? PaneExtent{2, 1}
                                               : PaneExtent{1, 2};
        }
        return PaneExtent{1, 1};
    }
    const PaneExtent first =
        SplitExtentRec(node->first.get(), focused_pane_id, axis, found);
    const PaneExtent second =
        SplitExtentRec(node->second.get(), focused_pane_id, axis, found);
    return CombineExtent(node->axis, first, second);
}

bool SplitRec(std::unique_ptr<PaneNode>& slot,
              std::uint32_t focused_pane_id,
              SplitAxis axis,
              std::uint32_t new_pane_id) {
    if (slot == nullptr) {
        return false;
    }
    PaneNode* node = slot.get();
    if (node->leaf) {
        if (node->pane_id != focused_pane_id) {
            return false;
        }
        auto internal = std::make_unique<PaneNode>();
        internal->leaf = false;
        internal->axis = axis;
        internal->ratio_permille = kDefaultSplitRatioPermille;
        internal->last_focused_pane_id = new_pane_id;

        auto first = std::make_unique<PaneNode>();
        first->pane_id = node->pane_id;
        first->last_focused_pane_id = node->pane_id;
        auto second = std::make_unique<PaneNode>();
        second->pane_id = new_pane_id;
        second->last_focused_pane_id = new_pane_id;

        internal->first = std::move(first);
        internal->second = std::move(second);
        slot = std::move(internal);
        return true;
    }
    if (SplitRec(node->first, focused_pane_id, axis, new_pane_id)) {
        node->last_focused_pane_id = new_pane_id;
        return true;
    }
    if (SplitRec(node->second, focused_pane_id, axis, new_pane_id)) {
        node->last_focused_pane_id = new_pane_id;
        return true;
    }
    return false;
}

bool FocusRec(PaneNode* node, std::uint32_t pane_id) noexcept {
    if (node == nullptr) {
        return false;
    }
    if (node->leaf) {
        return node->pane_id == pane_id;
    }
    if (FocusRec(node->first.get(), pane_id) ||
        FocusRec(node->second.get(), pane_id)) {
        node->last_focused_pane_id = pane_id;
        return true;
    }
    return false;
}

// Removes a leaf. If the removed leaf's parent loses one child, the remaining
// sibling is promoted into the parent slot and becomes the new focus target.
bool CloseRec(std::unique_ptr<PaneNode>& slot,
              std::uint32_t pane_id,
              std::uint32_t* new_focus) {
    if (slot == nullptr) {
        return false;
    }
    PaneNode* node = slot.get();
    if (node->leaf) {
        return false;
    }
    auto promote_sibling = [&](std::unique_ptr<PaneNode>& sibling) {
        std::unique_ptr<PaneNode> promoted = std::move(sibling);
        const std::uint32_t remembered = promoted->last_focused_pane_id;
        *new_focus = ContainsRec(promoted.get(), remembered)
                         ? remembered
                         : FirstLeafId(promoted.get());
        slot = std::move(promoted);
    };
    if (node->first != nullptr && node->first->leaf &&
        node->first->pane_id == pane_id) {
        promote_sibling(node->second);
        return true;
    }
    if (node->second != nullptr && node->second->leaf &&
        node->second->pane_id == pane_id) {
        promote_sibling(node->first);
        return true;
    }
    if (CloseRec(node->first, pane_id, new_focus) ||
        CloseRec(node->second, pane_id, new_focus)) {
        node->last_focused_pane_id = *new_focus;
        return true;
    }
    return false;
}

bool ValidateRec(const PaneNode* node,
                 std::uint32_t* ids,
                 std::size_t* count) noexcept {
    if (node == nullptr || ids == nullptr || count == nullptr) {
        return false;
    }
    if (node->leaf) {
        if (node->pane_id == 0 || node->last_focused_pane_id != node->pane_id ||
            node->first != nullptr || node->second != nullptr) {
            return false;
        }
        if (*count >= kMaxPanesPerTab) {
            return false;
        }
        for (std::size_t i = 0; i < *count; ++i) {
            if (ids[i] == node->pane_id) {
                return false;
            }
        }
        ids[(*count)++] = node->pane_id;
        return true;
    }
    if (node->pane_id != 0 || !IsValidAxis(node->axis) ||
        node->ratio_permille < kMinSplitRatioPermille ||
        node->ratio_permille > kMaxSplitRatioPermille ||
        node->first == nullptr || node->second == nullptr) {
        return false;
    }
    if (!ValidateRec(node->first.get(), ids, count) ||
        !ValidateRec(node->second.get(), ids, count)) {
        return false;
    }
    if (node->last_focused_pane_id == 0 ||
        !ContainsRec(node, node->last_focused_pane_id)) {
        return false;
    }
    return true;
}

}  // namespace

SplitAxis SplitAxisForDirection(SplitDirection direction) noexcept {
    return direction == SplitDirection::kBottom ? SplitAxis::kRows
                                                : SplitAxis::kColumns;
}

PaneTree::PaneTree(std::uint32_t initial_pane_id) {
    Initialize(initial_pane_id);
}

bool PaneTree::Initialize(std::uint32_t initial_pane_id) {
    if (root_ != nullptr || initial_pane_id == 0) {
        return false;
    }
    auto root = std::make_unique<PaneNode>();
    root->pane_id = initial_pane_id;
    root->last_focused_pane_id = initial_pane_id;
    root_ = std::move(root);
    pane_count_ = 1;
    focused_pane_id_ = initial_pane_id;
    return true;
}

bool PaneTree::Contains(std::uint32_t pane_id) const noexcept {
    return ContainsRec(root_.get(), pane_id);
}

bool PaneTree::CanSplit(SplitAxis axis) const noexcept {
    if (root_ == nullptr || focused_pane_id_ == 0 || !IsValidAxis(axis) ||
        pane_count_ < 1 || pane_count_ >= kMaxPanesPerTab) {
        return false;
    }
    bool found = false;
    const PaneExtent extent = SplitExtentRec(root_.get(), focused_pane_id_,
                                             axis, &found);
    return found && extent.columns <= kMaxPaneColumnsPerTab &&
           extent.rows <= kMaxPaneRowsPerTab;
}

bool PaneTree::CanSplit() const noexcept {
    return CanSplit(SplitAxis::kColumns) || CanSplit(SplitAxis::kRows);
}

bool PaneTree::CanClosePane() const noexcept {
    return root_ != nullptr && focused_pane_id_ != 0 && pane_count_ > 1;
}

bool PaneTree::SetFocus(std::uint32_t pane_id) noexcept {
    if (pane_id == 0 || !Contains(pane_id)) {
        return false;
    }
    if (!FocusRec(root_.get(), pane_id)) {
        return false;
    }
    focused_pane_id_ = pane_id;
    return true;
}

bool PaneTree::Split(SplitAxis axis, std::uint32_t new_pane_id) {
    if (new_pane_id == 0 || !IsValidAxis(axis) || !CanSplit(axis) ||
        Contains(new_pane_id)) {
        return false;
    }
    if (!SplitRec(root_, focused_pane_id_, axis, new_pane_id)) {
        return false;
    }
    ++pane_count_;
    focused_pane_id_ = new_pane_id;
    return true;
}

bool PaneTree::SetSplitRatio(std::uint32_t path_bits, unsigned depth,
                             int ratio_permille) noexcept {
    if (root_ == nullptr || depth > 8) {
        return false;
    }
    PaneNode* node = root_.get();
    for (unsigned i = 0; i < depth; ++i) {
        if (node == nullptr || node->leaf) {
            return false;
        }
        const unsigned shift = depth - 1u - i;
        const bool second = ((path_bits >> shift) & 1u) != 0;
        node = second ? node->second.get() : node->first.get();
    }
    if (node == nullptr || node->leaf || !IsValidAxis(node->axis)) {
        return false;
    }
    node->ratio_permille =
        std::clamp(ratio_permille, kMinSplitRatioPermille,
                   kMaxSplitRatioPermille);
    return true;
}

bool PaneTree::CloseFocusedPane(std::uint32_t pane_id) {
    if (pane_id == 0 || pane_id != focused_pane_id_ || !CanClosePane()) {
        return false;
    }
    std::uint32_t new_focus = 0;
    if (!CloseRec(root_, pane_id, &new_focus) || new_focus == 0 ||
        !Contains(new_focus)) {
        return false;
    }
    --pane_count_;
    focused_pane_id_ = new_focus;
    return true;
}

bool PaneTree::ClosePane(std::uint32_t pane_id) {
    if (pane_id == 0 || !CanClosePane() || !Contains(pane_id)) {
        return false;
    }
    if (pane_id == focused_pane_id_) {
        return CloseFocusedPane(pane_id);
    }
    const std::uint32_t previous_focus = focused_pane_id_;
    std::uint32_t promoted_focus = 0;
    if (!CloseRec(root_, pane_id, &promoted_focus) || promoted_focus == 0) {
        return false;
    }
    // CloseRec updates ancestors along the removed leaf's path as if that leaf
    // owned focus. Re-apply the unchanged focus so the active pane and its
    // remembered path remain authoritative. previous_focus was validated above
    // and differs from pane_id, so it is still present after the removal.
    (void)FocusRec(root_.get(), previous_focus);
    --pane_count_;
    focused_pane_id_ = previous_focus;
    return true;
}

bool PaneTree::IsValid() const noexcept {
    if (root_ == nullptr) {
        return pane_count_ == 0 && focused_pane_id_ == 0;
    }
    std::uint32_t ids[kMaxPanesPerTab] = {};
    std::size_t count = 0;
    if (!ValidateRec(root_.get(), ids, &count)) {
        return false;
    }
    if (count != pane_count_ || count == 0 || count > kMaxPanesPerTab) {
        return false;
    }
    const PaneExtent extent = ExtentRec(root_.get());
    if (extent.columns > kMaxPaneColumnsPerTab ||
        extent.rows > kMaxPaneRowsPerTab) {
        return false;
    }
    return focused_pane_id_ != 0 && Contains(focused_pane_id_);
}

TabGroup::TabGroup(std::uint32_t tab_id, std::uint32_t first_pane_id)
    : tab_id_(tab_id), tree_(first_pane_id) {
    if (tab_id == 0) {
        tree_ = PaneTree();
    }
}

}  // namespace sutty