#include "grid_layout.h"

#include <cstdio>
#include <string>

namespace {

bool CheckInt(const char* label, long long actual, long long expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%lld expected=%lld\n", label, actual, expected);
    return false;
}

bool CheckUnsigned(const char* label, unsigned actual, unsigned expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%u expected=%u\n", label, actual, expected);
    return false;
}

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0, expected ? 1 : 0);
    return false;
}

bool CheckRect(
    const char* label,
    const RECT& actual,
    int left,
    int top,
    int right,
    int bottom) {
    bool ok = true;
    ok &= CheckInt((std::string(label) + ".left").c_str(), actual.left, left);
    ok &= CheckInt((std::string(label) + ".top").c_str(), actual.top, top);
    ok &= CheckInt((std::string(label) + ".right").c_str(), actual.right, right);
    ok &= CheckInt((std::string(label) + ".bottom").c_str(), actual.bottom, bottom);
    return ok;
}

bool CheckGridCase(
    const char* label,
    const RECT& canvas,
    unsigned cell_width,
    unsigned cell_height,
    unsigned expected_columns,
    unsigned expected_rows,
    int expected_origin_x,
    int expected_origin_y) {
    const sutty::render::GridLayout layout =
        sutty::render::ComputeGridLayout(canvas, cell_width, cell_height);
    bool ok = true;

    ok &= CheckBool((std::string(label) + ".valid").c_str(), layout.valid, true);
    ok &= CheckUnsigned(
        (std::string(label) + ".columns").c_str(), layout.columns, expected_columns);
    ok &= CheckUnsigned((std::string(label) + ".rows").c_str(), layout.rows, expected_rows);
    ok &= CheckInt(
        (std::string(label) + ".origin_x").c_str(), layout.origin_x, expected_origin_x);
    ok &= CheckInt(
        (std::string(label) + ".origin_y").c_str(), layout.origin_y, expected_origin_y);
    ok &= CheckBool(
        (std::string(label) + ".contains.first").c_str(), layout.Contains(0, 0), true);
    ok &= CheckBool(
        (std::string(label) + ".contains.last").c_str(),
        layout.Contains(expected_rows - 1, expected_columns - 1),
        true);
    ok &= CheckBool(
        (std::string(label) + ".contains.row_oob").c_str(),
        layout.Contains(expected_rows, 0),
        false);
    ok &= CheckBool(
        (std::string(label) + ".contains.col_oob").c_str(),
        layout.Contains(0, expected_columns),
        false);

    ok &= CheckRect(
        (std::string(label) + ".cell.00").c_str(),
        layout.CellRect(0, 0),
        expected_origin_x,
        expected_origin_y,
        expected_origin_x + static_cast<int>(cell_width),
        expected_origin_y + static_cast<int>(cell_height));

    const RECT first_row = layout.RowRect(0);
    ok &= CheckRect(
        (std::string(label) + ".row.00").c_str(),
        first_row,
        expected_origin_x,
        expected_origin_y,
        expected_origin_x + static_cast<int>(expected_columns * cell_width),
        expected_origin_y + static_cast<int>(cell_height));

    const RECT last_row = layout.RowRect(expected_rows - 1);
    ok &= CheckRect(
        (std::string(label) + ".row.last").c_str(),
        last_row,
        expected_origin_x,
        expected_origin_y + static_cast<int>((expected_rows - 1) * cell_height),
        expected_origin_x + static_cast<int>(expected_columns * cell_width),
        expected_origin_y + static_cast<int>(expected_rows * cell_height));

    const RECT last_cell =
        layout.CellRect(expected_rows - 1, expected_columns - 1);
    ok &= CheckInt(
        (std::string(label) + ".last.right").c_str(), last_cell.right,
        expected_origin_x + static_cast<int>(expected_columns * cell_width));
    ok &= CheckInt(
        (std::string(label) + ".last.bottom").c_str(), last_cell.bottom,
        expected_origin_y + static_cast<int>(expected_rows * cell_height));

    for (unsigned row = 0; row < expected_rows; ++row) {
        for (unsigned col = 0; col < expected_columns; ++col) {
            if (!layout.Contains(row, col)) {
                std::printf("FAIL %s.contains.%u.%u\n", label, row, col);
                ok = false;
                continue;
            }
            const RECT cell = layout.CellRect(row, col);
            if (cell.left < canvas.left || cell.top < canvas.top ||
                cell.right > canvas.right || cell.bottom > canvas.bottom ||
                cell.left >= cell.right || cell.top >= cell.bottom) {
                std::printf("FAIL %s.cell_bounds.%u.%u\n", label, row, col);
                ok = false;
            }
        }
    }

    return ok;
}

bool CheckInvalidCases() {
    bool ok = true;

    const sutty::render::GridLayout zero_cell =
        sutty::render::ComputeGridLayout(RECT{0, 0, 100, 100}, 0, 16);
    ok &= CheckBool("invalid.zero_cell.valid", zero_cell.valid, false);
    ok &= CheckRect("invalid.zero_cell.cell", zero_cell.CellRect(0, 0), 0, 0, 0, 0);
    ok &= CheckRect("invalid.zero_cell.row", zero_cell.RowRect(0), 0, 0, 0, 0);

    const sutty::render::GridLayout zero_height =
        sutty::render::ComputeGridLayout(RECT{0, 0, 100, 100}, 8, 0);
    ok &= CheckBool("invalid.zero_height.valid", zero_height.valid, false);

    const sutty::render::GridLayout empty_canvas =
        sutty::render::ComputeGridLayout(RECT{0, 0, 0, 100}, 8, 16);
    ok &= CheckBool("invalid.empty_canvas.valid", empty_canvas.valid, false);

    const sutty::render::GridLayout reversed =
        sutty::render::ComputeGridLayout(RECT{100, 100, 0, 0}, 8, 16);
    ok &= CheckBool("invalid.reversed.valid", reversed.valid, false);

    const sutty::render::GridLayout too_small =
        sutty::render::ComputeGridLayout(RECT{0, 0, 7, 15}, 8, 16);
    ok &= CheckBool("invalid.too_small.valid", too_small.valid, false);
    ok &= CheckRect("invalid.too_small.cell", too_small.CellRect(0, 0), 0, 0, 0, 0);

    const sutty::render::GridLayout out_of_range =
        sutty::render::ComputeGridLayout(RECT{0, 0, 80, 48}, 8, 16);
    ok &= CheckBool("invalid.out_of_range.valid", out_of_range.valid, true);
    ok &= CheckRect("invalid.out_of_range.cell", out_of_range.CellRect(3, 0), 0, 0, 0, 0);
    ok &= CheckRect("invalid.out_of_range.row", out_of_range.RowRect(3), 0, 0, 0, 0);

    return ok;
}

bool CheckDamageResetFailure() {
    bool ok = true;
    sutty::render::GridDamage damage;

    ok &= CheckBool("damage.failure.reset_initial", damage.Reset(4), true);
    damage.MarkRow(1);
    ok &= CheckUnsigned("damage.failure.before_count", damage.dirty_row_count(), 1);

    sutty::render::FailNextGridDamageResetForTesting(true);
    ok &= CheckBool("damage.failure.reset_failed", damage.Reset(8), false);
    ok &= CheckUnsigned("damage.failure.count_preserved", damage.dirty_row_count(), 1);
    ok &= CheckBool("damage.failure.row_preserved", damage.IsRowDirty(1), true);
    ok &= CheckBool("damage.failure.old_capacity", damage.IsRowDirty(4), false);

    ok &= CheckBool("damage.failure.reset_recovered", damage.Reset(8), true);
    ok &= CheckUnsigned("damage.failure.after_count", damage.dirty_row_count(), 0);

    return ok;
}

bool CheckDamage() {
    bool ok = true;
    sutty::render::GridDamage damage;

    ok &= CheckBool("damage.initial.reset", damage.Reset(6), true);
    ok &= CheckBool("damage.initial.empty", damage.empty(), true);
    ok &= CheckBool("damage.initial.full", damage.full(), false);
    ok &= CheckUnsigned("damage.initial.count", damage.dirty_row_count(), 0);

    damage.MarkRow(3);
    ok &= CheckBool("damage.mark3.dirty", damage.IsRowDirty(3), true);
    ok &= CheckUnsigned("damage.mark3.count", damage.dirty_row_count(), 1);

    damage.MarkRow(3);
    ok &= CheckUnsigned("damage.mark3.duplicate", damage.dirty_row_count(), 1);

    damage.MarkRow(1);
    ok &= CheckUnsigned("damage.mark1.count", damage.dirty_row_count(), 2);

    damage.MarkRow(6);
    damage.MarkRow(100);
    ok &= CheckUnsigned("damage.mark_oob.count", damage.dirty_row_count(), 2);
    ok &= CheckBool("damage.mark_oob.dirty", damage.IsRowDirty(6), false);

    damage.MarkAll();
    ok &= CheckBool("damage.mark_all.full", damage.full(), true);
    ok &= CheckUnsigned("damage.mark_all.count", damage.dirty_row_count(), 6);
    for (unsigned row = 0; row < 6; ++row) {
        ok &= CheckBool(
            (std::string("damage.mark_all.row") + std::to_string(row)).c_str(),
            damage.IsRowDirty(row),
            true);
    }

    damage.Clear();
    ok &= CheckBool("damage.clear.empty", damage.empty(), true);
    ok &= CheckBool("damage.clear.full", damage.full(), false);
    ok &= CheckUnsigned("damage.clear.count", damage.dirty_row_count(), 0);
    ok &= CheckBool("damage.clear.row3", damage.IsRowDirty(3), false);

    damage.Reset(3);
    damage.MarkRow(0);
    ok &= CheckUnsigned("damage.reset.count", damage.dirty_row_count(), 1);
    ok &= CheckBool("damage.reset.full", damage.full(), false);
    ok &= CheckBool("damage.reset.old_row", damage.IsRowDirty(3), false);

    damage.Reset(1);
    damage.MarkAll();
    ok &= CheckBool("damage.one_row.full", damage.full(), true);

    damage.Reset(0);
    damage.MarkAll();
    ok &= CheckBool("damage.zero_rows.empty", damage.empty(), true);
    ok &= CheckBool("damage.zero_rows.full", damage.full(), false);
    damage.MarkRow(0);
    ok &= CheckUnsigned("damage.zero_rows.mark", damage.dirty_row_count(), 0);

    return ok;
}

}  // namespace

int main() {
    const RECT canvas_960 = RECT{0, 0, 960, 580};
    const RECT canvas_1120 = RECT{0, 0, 1120, 595};
    const RECT canvas_offset = RECT{10, 40, 495, 203};

    bool grid_ok = true;
    grid_ok &= CheckGridCase(
        "grid.960x580.8x16", canvas_960, 8, 16, 120, 36, 0, 2);
    grid_ok &= CheckGridCase(
        "grid.1120x595.14x28", canvas_1120, 14, 28, 80, 21, 0, 3);
    grid_ok &= CheckGridCase(
        "grid.offset.8x16", canvas_offset, 8, 16, 60, 10, 12, 41);
    grid_ok &= CheckInvalidCases();
    const bool damage_ok = CheckDamage();
    const bool reset_ok = CheckDamageResetFailure();
    const bool ok = grid_ok && damage_ok && reset_ok;

    std::printf(
        "grid_layout=%s damage=%s reset=%s exit=%d\n",
        grid_ok ? "ok" : "fail",
        damage_ok ? "ok" : "fail",
        reset_ok ? "ok" : "fail",
        ok ? 0 : 1);
    return ok ? 0 : 1;
}
