#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace sutty {

// P1-08b: pure IME composition layout. It has no HWND, IMM32, D2D or font-chain
// dependency; the caller supplies a physical-pixel width resolver when the
// font chain can distinguish 1-cell and 2-cell clusters.
struct CompositionCell {
    std::wstring cluster;
    unsigned column = 0;
    unsigned width_cells = 1;
};

struct CompositionRow {
    unsigned row = 0;
    unsigned first_column = 0;
    // Number of grid columns occupied from first_column, including the second
    // column of a wide cluster.
    unsigned column_count = 0;
    std::vector<CompositionCell> cells;
};

struct CompositionLayout {
    unsigned anchor_row = 0;
    unsigned anchor_column = 0;
    std::vector<CompositionRow> rows;
    // caret_column can equal columns when the caret is just past the last cell;
    // caret_at_right_edge tells the painter to draw it at the last cell's right
    // edge instead of outside the grid.
    unsigned caret_row = 0;
    unsigned caret_column = 0;
    bool caret_at_right_edge = false;
    bool truncated = false;
};

// Returns 0 when the resolver cannot decide; the model then falls back to the
// Unicode East Asian width table. Any other value is clamped to 1 or 2 cells.
using CompositionWidthResolver =
    unsigned (*)(void* context, const std::wstring& cluster) noexcept;

struct CompositionWidthContext {
    void* context = nullptr;
    CompositionWidthResolver resolve = nullptr;
};

// Lays out one composition string from the anchor cell. UTF-16 cursor offsets
// are clamped to text.size(); a cursor inside a grapheme cluster snaps to the
// cluster end. A wide cluster never straddles a row boundary. When the next
// cluster would exceed rows, layout stops with truncated=true and the terminal
// is never scrolled.
bool BuildCompositionLayout(
    const std::wstring& text,
    std::size_t cursor_utf16,
    unsigned anchor_row,
    unsigned anchor_column,
    unsigned columns,
    unsigned rows,
    CompositionWidthContext width,
    CompositionLayout* out);

// Unicode fallback used when the font-chain resolver is unavailable. The base
// scalar of a cluster decides East Asian wide (2) versus narrow/ambiguous (1);
// a combining mark at the start of a cluster is treated as one narrow cell.
unsigned FallbackCompositionWidth(const std::wstring& cluster) noexcept;

}  // namespace sutty
