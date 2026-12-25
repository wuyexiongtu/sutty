#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace sutty {

// P4-07 P1-1: pure split-pane model for one tab. Each leaf identifies an
// independent session pane; internal nodes split their area into two children.
// This model carries no HWND/worker state so layout, focus and lifecycle rules
// can be verified deterministically.
enum class SplitAxis {
    kColumns,  // left | right, separated by a vertical divider
    kRows,     // top / bottom, separated by a horizontal divider
};

enum class SplitDirection {
    kRight,   // split focused pane side by side, new pane on the right
    kBottom,  // split focused pane top/bottom, new pane below
};

inline constexpr std::size_t kMaxPanesPerTab = 4;
inline constexpr int kMaxPaneColumnsPerTab = 2;
inline constexpr int kMaxPaneRowsPerTab = 2;
inline constexpr int kDefaultSplitRatioPermille = 500;
inline constexpr int kMinSplitRatioPermille = 50;
inline constexpr int kMaxSplitRatioPermille = 950;

SplitAxis SplitAxisForDirection(SplitDirection direction) noexcept;

struct PaneNode {
    bool leaf = true;
    std::uint32_t pane_id = 0;
    SplitAxis axis = SplitAxis::kColumns;
    int ratio_permille = kDefaultSplitRatioPermille;
    // Pane that most recently held focus inside this subtree. Used to restore
    // a sensible focus target when a leaf is closed and its sibling promoted.
    std::uint32_t last_focused_pane_id = 0;
    std::unique_ptr<PaneNode> first;
    std::unique_ptr<PaneNode> second;
};

class PaneTree final {
public:
    PaneTree() = default;
    explicit PaneTree(std::uint32_t initial_pane_id);
    ~PaneTree() = default;
    PaneTree(const PaneTree&) = delete;
    PaneTree& operator=(const PaneTree&) = delete;
    PaneTree(PaneTree&&) noexcept = default;
    PaneTree& operator=(PaneTree&&) noexcept = default;

    // Initializes an empty tree with one leaf. Fails for pane_id == 0 or if the
    // tree already has a root.
    bool Initialize(std::uint32_t initial_pane_id);

    bool empty() const noexcept { return root_ == nullptr; }
    std::size_t pane_count() const noexcept { return pane_count_; }
    std::uint32_t focused_pane_id() const noexcept { return focused_pane_id_; }
    const PaneNode* root() const noexcept { return root_.get(); }

    bool Contains(std::uint32_t pane_id) const noexcept;
    // P4-1 layout constraint: every horizontal band holds at most two panes
    // and every vertical band holds at most two panes (2x2 quadrants max).
    // Directional checks reject splitting a pane when it would create a third
    // column or a third row; the no-argument overload reports whether either
    // direction is currently allowed.
    bool CanSplit(SplitAxis axis) const noexcept;
    bool CanSplit() const noexcept;
    bool CanClosePane() const noexcept;
    // Focus may move to any existing pane; this updates every ancestor's
    // last_focused_pane_id so later closes promote to a deterministic target.
    bool SetFocus(std::uint32_t pane_id) noexcept;

    // Splits the focused leaf into two equal halves: the existing pane stays in
    // `first` and the new pane occupies `second`, becoming focused. Fails when
    // the tree is empty, already has kMaxPanesPerTab leaves, the resulting
    // layout would exceed two columns or two rows, or new_pane_id is
    // zero/duplicate. On failure the tree is unchanged.
    bool Split(SplitAxis axis, std::uint32_t new_pane_id);

    // RC-06-6b: updates the split ratio of the internal node addressed by a
    // root-relative path (bit 0 = first, bit 1 = second, depth bits total).
    // The ratio is clamped to [kMinSplitRatioPermille, kMaxSplitRatioPermille].
    // Fails for invalid paths, out-of-range depths or leaf targets.
    bool SetSplitRatio(std::uint32_t path_bits, unsigned depth,
                       int ratio_permille) noexcept;

    // Closes the focused leaf and promotes its sibling subtree in place. The
    // new focus is the sibling subtree's last-focused leaf (or its first
    // left-to-right leaf if history is missing). Fails for a non-focused pane,
    // unknown pane, or the last remaining pane (closing the tab owns that case).
    bool CloseFocusedPane(std::uint32_t pane_id);
    // Closes any live leaf. Closing the focused leaf promotes its sibling and
    // moves focus; closing a background leaf keeps the current focus and focus
    // history intact. Fails for unknown pane or the last remaining pane.
    bool ClosePane(std::uint32_t pane_id);

    // Structural invariant check used by tests and the UI before publishing a
    // new tree. Checks leaf count, unique non-zero ids, binary nodes, and that
    // focused/last-focused ids refer to panes inside their subtrees.
    bool IsValid() const noexcept;

private:
    std::unique_ptr<PaneNode> root_;
    std::size_t pane_count_ = 0;
    std::uint32_t focused_pane_id_ = 0;
};

// One terminal tab: a stable tab id plus its split-pane tree. The tab id is
// independent of pane ids and survives every split/close operation.
class TabGroup final {
public:
    TabGroup(std::uint32_t tab_id, std::uint32_t first_pane_id);

    std::uint32_t id() const noexcept { return tab_id_; }
    bool valid() const noexcept {
        return tab_id_ != 0 && !tree_.empty() && tree_.IsValid();
    }
    PaneTree& tree() noexcept { return tree_; }
    const PaneTree& tree() const noexcept { return tree_; }

    bool CanSplit(SplitDirection direction) const noexcept {
        return tree_.CanSplit(SplitAxisForDirection(direction));
    }
    bool Split(SplitDirection direction, std::uint32_t new_pane_id) {
        return tree_.Split(SplitAxisForDirection(direction), new_pane_id);
    }
    bool CloseFocusedPane(std::uint32_t pane_id) {
        return tree_.CloseFocusedPane(pane_id);
    }
    bool ClosePane(std::uint32_t pane_id) {
        return tree_.ClosePane(pane_id);
    }
    bool SetFocus(std::uint32_t pane_id) noexcept {
        return tree_.SetFocus(pane_id);
    }

private:
    std::uint32_t tab_id_ = 0;
    PaneTree tree_;
};

}  // namespace sutty