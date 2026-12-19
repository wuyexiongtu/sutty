#pragma once

// Test-owned terminal body fixture. The production pre-connect tab is blank,
// so rendering tests must inject the ASCII/CJK cells they want to measure.

#include "app_window.h"

#include <string>
#include <utility>

namespace sutty::test {

inline render::TextSnapshot MakeTextFixture(unsigned rows, unsigned columns) {
    render::TextSnapshot snapshot;
    snapshot.rows.resize(rows);
    for (render::TextRow& row : snapshot.rows) {
        row.cells.resize(columns);
    }

    if (rows > 1 && columns > 0) {
        render::TextRow& row = snapshot.rows[1];
        const unsigned ascii_cells = columns > 10 ? 8u : (columns > 2 ? columns - 2 : 0u);
        for (unsigned column = 0; column < ascii_cells; ++column) {
            row.cells[column].cluster.assign(1, static_cast<wchar_t>(L'A' + column));
            row.cells[column].width_cells = 1;
        }
        if (columns > ascii_cells + 1) {
            render::TextCell& cjk = row.cells[ascii_cells];
            cjk.cluster = L"中";
            cjk.width_cells = 2;
            row.cells[ascii_cells + 1].cluster.clear();
            row.cells[ascii_cells + 1].width_cells = 0;
        }
    }
    if (rows > 2 && columns > 0) {
        const std::wstring text = L"Terminal text fixture 0123456789";
        render::TextRow& row = snapshot.rows[2];
        for (unsigned column = 0; column < columns && column < text.size(); ++column) {
            row.cells[column].cluster.assign(1, text[column]);
            row.cells[column].width_cells = 1;
        }
    }
    return snapshot;
}

inline bool InjectTextFixture(AppWindow& window) {
    if (!window.grid_valid()) {
        return false;
    }
    window.set_text_snapshot_for_testing(
        MakeTextFixture(window.grid_rows(), window.grid_columns()));
    return true;
}

}  // namespace sutty::test