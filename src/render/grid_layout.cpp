#include "grid_layout.h"

#include <algorithm>
#include <new>
#include <stdexcept>

namespace sutty::render {

#if defined(SUTTY_GRID_DAMAGE_TEST_HOOKS)
namespace {
bool g_fail_next_reset_for_testing = false;
}  // namespace

void FailNextGridDamageResetForTesting(bool fail) noexcept {
    g_fail_next_reset_for_testing = fail;
}
#endif

bool GridLayout::Contains(unsigned row, unsigned col) const noexcept {
    return valid && row < rows && col < columns;
}

RECT GridLayout::CellRect(unsigned row, unsigned col) const noexcept {
    if (!Contains(row, col)) {
        return RECT{};
    }

    const long long left = static_cast<long long>(origin_x) +
                           static_cast<long long>(col) * cell_width;
    const long long top = static_cast<long long>(origin_y) +
                          static_cast<long long>(row) * cell_height;
    return RECT{
        static_cast<LONG>(left),
        static_cast<LONG>(top),
        static_cast<LONG>(left + static_cast<long long>(cell_width)),
        static_cast<LONG>(top + static_cast<long long>(cell_height))};
}

RECT GridLayout::RowRect(unsigned row) const noexcept {
    if (!Contains(row, 0)) {
        return RECT{};
    }

    const long long left = origin_x;
    const long long top = static_cast<long long>(origin_y) +
                          static_cast<long long>(row) * cell_height;
    const long long right = left + static_cast<long long>(columns) * cell_width;
    return RECT{
        static_cast<LONG>(left),
        static_cast<LONG>(top),
        static_cast<LONG>(right),
        static_cast<LONG>(top + static_cast<long long>(cell_height))};
}

GridLayout ComputeGridLayout(
    const RECT& canvas,
    unsigned cell_width,
    unsigned cell_height) noexcept {
    GridLayout layout;
    layout.canvas = canvas;
    layout.cell_width = cell_width;
    layout.cell_height = cell_height;

    const long long canvas_width =
        static_cast<long long>(canvas.right) - static_cast<long long>(canvas.left);
    const long long canvas_height =
        static_cast<long long>(canvas.bottom) - static_cast<long long>(canvas.top);

    if (canvas_width <= 0 || canvas_height <= 0 || cell_width == 0 || cell_height == 0) {
        return layout;
    }

    const long long columns = canvas_width / static_cast<long long>(cell_width);
    const long long rows = canvas_height / static_cast<long long>(cell_height);
    if (columns <= 0 || rows <= 0) {
        return layout;
    }

    layout.columns = static_cast<unsigned>(columns);
    layout.rows = static_cast<unsigned>(rows);

    const long long grid_width = columns * static_cast<long long>(cell_width);
    const long long grid_height = rows * static_cast<long long>(cell_height);
    layout.origin_x = static_cast<int>(
        static_cast<long long>(canvas.left) + (canvas_width - grid_width) / 2);
    layout.origin_y = static_cast<int>(
        static_cast<long long>(canvas.top) + (canvas_height - grid_height) / 2);
    layout.valid = true;
    return layout;
}

bool GridDamage::Reset(unsigned rows) {
    std::vector<unsigned char> updated;
    try {
#if defined(SUTTY_GRID_DAMAGE_TEST_HOOKS)
        if (g_fail_next_reset_for_testing) {
            g_fail_next_reset_for_testing = false;
            throw std::bad_alloc();
        }
#endif
        updated.assign(rows, 0);
    } catch (const std::bad_alloc&) {
        return false;
    } catch (const std::length_error&) {
        return false;
    }

    dirty_rows_.swap(updated);
    dirty_row_count_ = 0;
    return true;
}

void GridDamage::MarkAll() noexcept {
    if (dirty_rows_.empty()) {
        dirty_row_count_ = 0;
        return;
    }

    std::fill(
        dirty_rows_.begin(), dirty_rows_.end(), static_cast<unsigned char>(1));
    dirty_row_count_ = static_cast<unsigned>(dirty_rows_.size());
}

void GridDamage::MarkRow(unsigned row) noexcept {
    if (row >= static_cast<unsigned>(dirty_rows_.size()) || dirty_rows_[row] != 0) {
        return;
    }

    dirty_rows_[row] = 1;
    ++dirty_row_count_;
}

void GridDamage::Clear() noexcept {
    std::fill(
        dirty_rows_.begin(), dirty_rows_.end(), static_cast<unsigned char>(0));
    dirty_row_count_ = 0;
}

bool GridDamage::empty() const noexcept {
    return dirty_row_count_ == 0;
}

bool GridDamage::full() const noexcept {
    return dirty_row_count_ != 0 &&
           dirty_row_count_ == static_cast<unsigned>(dirty_rows_.size());
}

bool GridDamage::IsRowDirty(unsigned row) const noexcept {
    return row < static_cast<unsigned>(dirty_rows_.size()) && dirty_rows_[row] != 0;
}

unsigned GridDamage::dirty_row_count() const noexcept {
    return dirty_row_count_;
}

}  // namespace sutty::render
