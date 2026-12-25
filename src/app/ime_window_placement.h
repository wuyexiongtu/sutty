#pragma once

#include <cstddef>

#include "ime_composition.h"

namespace sutty {

// P1-08c: pure client-area placement for the IMM32 composition and candidate
// windows. It deliberately has no HWND, IMM32 or render dependency; the caller
// supplies the physical-pixel grid and client dimensions.
struct ImeWindowPoint {
    int x = 0;
    int y = 0;
};

struct ImePlacementGrid {
    int origin_x = 0;
    int origin_y = 0;
    unsigned cell_width = 0;
    unsigned cell_height = 0;
    unsigned columns = 0;
    unsigned rows = 0;
    int client_width = 0;
    int client_height = 0;
};

struct ImeWindowPlacement {
    ImeWindowPoint composition;
    ImeWindowPoint candidate;
    bool candidate_above = false;
};

// Uses the first composition row for the composition point and the composition
// caret for the candidate point. When the caret is on the last grid row, or
// the candidate point would cross the client bottom, the candidate is moved one
// cell above the caret. All points are clamped to the client rectangle.
//
// The real candidate window height belongs to the IME. One cell is the
// deterministic "above" offset here; P1-08c-5 corrects it against the real
// Microsoft Pinyin candidate window if needed.
bool ComputeImeWindowPlacement(
    const CompositionLayout& layout,
    unsigned anchor_row,
    unsigned anchor_column,
    const ImePlacementGrid& grid,
    ImeWindowPlacement* out) noexcept;

}  // namespace sutty
