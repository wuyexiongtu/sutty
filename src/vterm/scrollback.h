#pragma once

#include "terminal_types.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace sutty::terminal {

// One compressed primary-screen row. The text is the concatenation of the
// UTF-8 clusters; widths/lengths are parallel arrays indexed by cell column.
// A length of 0 means a blank cell (width 1) or a wide-cell continuation
// (width 0).
struct HistoryStyleRun {
    std::uint32_t start_col = 0;
    std::uint32_t end_col = 0;
    CellStyle style;
};

struct HistoryLine {
    std::uint64_t line_id = 0;
    std::uint32_t cols = 0;
    std::string text;
    std::vector<std::uint8_t> widths;
    std::vector<std::uint8_t> lengths;
    std::vector<HistoryStyleRun> styles;

    std::size_t retained_bytes() const noexcept;
};

// Fixed-capacity, byte-budgeted primary-screen history. It deliberately keeps
// text and style runs rather than a SnapshotCell per column. The class is
// single-threaded like ScreenModel and does not expose libvterm types.
class Scrollback {
public:
    static constexpr std::size_t kDefaultMaxLines = 5000;
    static constexpr std::size_t kHardMaxLines = 20000;
    static constexpr std::size_t kDefaultByteBudget = 8u * 1024u * 1024u;
    static constexpr std::size_t kHardMaxByteBudget = 32u * 1024u * 1024u;

    explicit Scrollback(
        std::size_t max_lines = kDefaultMaxLines,
        std::size_t byte_budget = kDefaultByteBudget);

    // Reconfigures the limits and evicts oldest rows until the new limits are
    // met. Returns false for zero/out-of-range values.
    bool SetLimits(std::size_t max_lines, std::size_t byte_budget) noexcept;

    // Appends one row. When full, the oldest rows are evicted. A row that
    // cannot fit even an empty history is dropped (returns false) without
    // modifying the existing history, rather than exceeding the byte budget.
    bool Push(std::uint64_t line_id, unsigned cols, const std::vector<Cell>& cells);

    // Removes and decodes the newest row. Output is only written on success;
    // the history is unchanged when decoding fails.
    bool Pop(unsigned cols, std::vector<Cell>* cells, std::uint64_t* line_id);

    // Decodes history index 0 (oldest retained) into a visible-width row.
    bool Decode(std::size_t index, unsigned cols, std::vector<Cell>* cells,
                std::uint64_t* line_id) const;

    void Clear() noexcept;

    std::size_t size() const noexcept { return lines_.size(); }
    std::size_t retained_bytes() const noexcept { return retained_bytes_; }
    std::size_t max_lines() const noexcept { return max_lines_; }
    std::size_t byte_budget() const noexcept { return byte_budget_; }
    ScrollbackStats stats() const noexcept;
    const HistoryLine* line(std::size_t index) const noexcept;

private:
    bool DecodeLine(const HistoryLine& line, unsigned cols,
                    std::vector<Cell>* cells) const;
    void EvictOldest() noexcept;
    void EvictUntilWithinLimits() noexcept;

    std::deque<HistoryLine> lines_;
    std::size_t max_lines_ = kDefaultMaxLines;
    std::size_t byte_budget_ = kDefaultByteBudget;
    std::size_t retained_bytes_ = 0;
    std::uint64_t total_pushes_ = 0;
    std::uint64_t evictions_ = 0;
};

}  // namespace sutty::terminal
