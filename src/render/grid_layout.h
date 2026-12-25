#pragma once

#include <windows.h>

#include <cstdint>
#include <vector>

namespace sutty::render {

// P1-03b placeholder cell metrics in DIP. The caller converts them to physical
// pixels before calling ComputeGridLayout; P1-04 replaces this source with
// real font metrics without changing the grid API.
inline constexpr int kPlaceholderCellWidthDip = 8;
inline constexpr int kPlaceholderCellHeightDip = 16;

// Pure physical-pixel grid geometry. It has no D2D, DPI, or AppWindow
// dependency so layout and damage behavior can be tested in isolation.
struct GridLayout {
    RECT canvas{};
    unsigned cell_width = 0;
    unsigned cell_height = 0;
    unsigned columns = 0;
    unsigned rows = 0;
    int origin_x = 0;
    int origin_y = 0;
    bool valid = false;

    bool Contains(unsigned row, unsigned col) const noexcept;
    RECT CellRect(unsigned row, unsigned col) const noexcept;
    RECT RowRect(unsigned row) const noexcept;
};

struct GridCursor {
    unsigned row = 0;
    unsigned col = 0;
    bool visible = true;
    // F-12: keep the remote DECSCUSR/DECTCEM style alongside the position.
    // shape follows libvterm: 1=block, 2=underline, 3=bar-left.
    bool blink = true;
    std::uint8_t shape = 1;
};

// Returns valid=false when the canvas is empty, a cell dimension is zero, or
// the canvas cannot hold at least one full row and column. The grid is
// centered in the canvas; no additional padding is applied.
GridLayout ComputeGridLayout(
    const RECT& canvas,
    unsigned cell_width,
    unsigned cell_height) noexcept;

// Row-level dirty state for P1-03b. It drives InvalidateRect row rectangles;
// WM_PAINT still draws a complete D2D frame because target retention is not a
// correctness guarantee.
class GridDamage {
public:
    // Returns false when the row allocation fails. On failure the previous
    // dirty-row state is preserved so callers can fall back to a full repaint.
    bool Reset(unsigned rows);
    void MarkAll() noexcept;
    void MarkRow(unsigned row) noexcept;
    void Clear() noexcept;

    bool empty() const noexcept;
    bool full() const noexcept;
    bool IsRowDirty(unsigned row) const noexcept;
    unsigned dirty_row_count() const noexcept;

private:
    std::vector<unsigned char> dirty_rows_;
    unsigned dirty_row_count_ = 0;
};

#if defined(SUTTY_GRID_DAMAGE_TEST_HOOKS)
// Test-only failure injection for the next GridDamage::Reset call. The throw
// happens inside Reset's allocation guard and must not escape to the caller.
void FailNextGridDamageResetForTesting(bool fail) noexcept;
#endif

}  // namespace sutty::render
