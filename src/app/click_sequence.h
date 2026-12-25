#pragma once

#include <cstdint>

#include "terminal_types.h"

namespace sutty::app {

// P3-02b-1: deterministic click-chain state for the active tab. The window owns
// one instance; tests can drive it without sleeping for the system double-click
// interval. A double-click message always promotes to click 2; the next press
// within the interval and on the same base cell promotes to click 3 and resets.
class ClickSequence {
public:
    void Reset() noexcept {
        count_ = 0;
        last_tick_ = 0;
        last_cell_ = {};
    }

    unsigned Press(std::uint64_t now_ms, terminal::TextPoint cell,
                   bool double_click, std::uint32_t double_click_ms) noexcept {
        if (double_click) {
            count_ = 2;
            last_tick_ = now_ms;
            last_cell_ = cell;
            return count_;
        }

        const bool same_cell =
            count_ != 0 && cell.line_id == last_cell_.line_id &&
            cell.column == last_cell_.column;
        const bool timely = count_ != 0 && now_ms >= last_tick_ &&
                            now_ms - last_tick_ <= double_click_ms;
        if (count_ == 2 && same_cell && timely) {
            Reset();
            return 3;
        }

        count_ = 1;
        last_tick_ = now_ms;
        last_cell_ = cell;
        return count_;
    }

    unsigned count() const noexcept { return count_; }

private:
    std::uint8_t count_ = 0;
    std::uint64_t last_tick_ = 0;
    terminal::TextPoint last_cell_{};
};

}  // namespace sutty::app
