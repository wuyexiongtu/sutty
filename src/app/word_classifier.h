#pragma once

#include "terminal_types.h"

namespace sutty::app {

// P3-02b-2: product word classification. Uses CT_CTYPE3 so accented letters,
// CJK ideographs/kana and digits are words without a locale-dependent table.
bool IsWordCell(const terminal::Cell& cell) noexcept;

}  // namespace sutty::app
