#include "scrollback.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace sutty::terminal {

namespace {

bool SameColor(const Color& a, const Color& b)
{
    return a.type == b.type && a.index == b.index && a.red == b.red &&
           a.green == b.green && a.blue == b.blue;
}

bool SameStyle(const CellStyle& a, const CellStyle& b)
{
    return a.bold == b.bold && a.underline == b.underline && a.italic == b.italic &&
           a.blink == b.blink && a.reverse == b.reverse && a.conceal == b.conceal &&
           a.strike == b.strike && a.font == b.font &&
           a.double_width_line == b.double_width_line &&
           a.double_height == b.double_height && a.small == b.small &&
           a.baseline == b.baseline && SameColor(a.foreground, b.foreground) &&
           SameColor(a.background, b.background);
}

bool DefaultStyle(const CellStyle& style)
{
    return SameStyle(style, CellStyle{});
}

void AppendUtf8(std::string& out, std::uint32_t codepoint)
{
    if (codepoint <= 0x7Fu) {
        out.push_back(static_cast<char>(codepoint));
        return;
    }
    if (codepoint <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (codepoint >> 6)));
        out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
        return;
    }
    if (codepoint <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (codepoint >> 12)));
        out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
        return;
    }
    out.push_back(static_cast<char>(0xF0u | (codepoint >> 18)));
    out.push_back(static_cast<char>(0x80u | ((codepoint >> 12) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
}

std::string WideToUtf8(const std::wstring& text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        std::uint32_t codepoint = static_cast<std::uint32_t>(text[i]);
        if constexpr (sizeof(wchar_t) == 2) {
            if (codepoint >= 0xD800u && codepoint <= 0xDBFFu && i + 1 < text.size()) {
                const std::uint32_t low = static_cast<std::uint32_t>(text[i + 1]);
                if (low >= 0xDC00u && low <= 0xDFFFu) {
                    codepoint = 0x10000u + ((codepoint - 0xD800u) << 10) +
                                (low - 0xDC00u);
                    ++i;
                }
            }
        }
        if (codepoint > 0x10FFFFu ||
            (codepoint >= 0xD800u && codepoint <= 0xDFFFu)) {
            codepoint = 0xFFFDu;
        }
        AppendUtf8(out, codepoint);
    }
    return out;
}

void AppendUtf16(std::wstring& out, std::uint32_t codepoint)
{
    if (codepoint <= 0xFFFFu) {
        out.push_back(static_cast<wchar_t>(codepoint));
        return;
    }
    codepoint -= 0x10000u;
    out.push_back(static_cast<wchar_t>(0xD800u + (codepoint >> 10)));
    out.push_back(static_cast<wchar_t>(0xDC00u + (codepoint & 0x3FFu)));
}

std::wstring Utf8ToWide(const std::string& text, std::size_t offset,
                        std::size_t length)
{
    std::wstring out;
    if (offset > text.size()) {
        return out;
    }
    const std::size_t end = std::min(text.size(), offset + length);
    std::size_t i = offset;
    while (i < end) {
        const unsigned char first = static_cast<unsigned char>(text[i]);
        std::uint32_t codepoint = 0xFFFDu;
        std::size_t bytes = 1;
        if (first < 0x80u) {
            codepoint = first;
        } else if ((first & 0xE0u) == 0xC0u && i + 1 < end) {
            codepoint = (static_cast<std::uint32_t>(first & 0x1Fu) << 6) |
                        static_cast<unsigned char>(text[i + 1]) & 0x3Fu;
            bytes = 2;
        } else if ((first & 0xF0u) == 0xE0u && i + 2 < end) {
            codepoint = (static_cast<std::uint32_t>(first & 0x0Fu) << 12) |
                        (static_cast<unsigned char>(text[i + 1]) & 0x3Fu) << 6 |
                        (static_cast<unsigned char>(text[i + 2]) & 0x3Fu);
            bytes = 3;
        } else if ((first & 0xF8u) == 0xF0u && i + 3 < end) {
            codepoint = (static_cast<std::uint32_t>(first & 0x07u) << 18) |
                        (static_cast<unsigned char>(text[i + 1]) & 0x3Fu) << 12 |
                        (static_cast<unsigned char>(text[i + 2]) & 0x3Fu) << 6 |
                        (static_cast<unsigned char>(text[i + 3]) & 0x3Fu);
            bytes = 4;
        }
        AppendUtf16(out, codepoint);
        i += bytes;
    }
    return out;
}

Cell BlankCell()
{
    Cell cell;
    cell.cluster = L" ";
    cell.width_cells = 1;
    return cell;
}

}  // namespace

std::size_t HistoryLine::retained_bytes() const noexcept
{
    return sizeof(HistoryLine) + text.capacity() + widths.capacity() +
           lengths.capacity() + styles.capacity() * sizeof(HistoryStyleRun);
}

Scrollback::Scrollback(std::size_t max_lines, std::size_t byte_budget)
{
    if (max_lines == 0 || max_lines > kHardMaxLines || byte_budget == 0 ||
        byte_budget > kHardMaxByteBudget) {
        throw std::invalid_argument("Scrollback limits out of range");
    }
    max_lines_ = max_lines;
    byte_budget_ = byte_budget;
}

bool Scrollback::SetLimits(std::size_t max_lines, std::size_t byte_budget) noexcept
{
    if (max_lines == 0 || max_lines > kHardMaxLines || byte_budget == 0 ||
        byte_budget > kHardMaxByteBudget) {
        return false;
    }
    max_lines_ = max_lines;
    byte_budget_ = byte_budget;
    EvictUntilWithinLimits();
    return true;
}

bool Scrollback::Push(std::uint64_t line_id, unsigned cols,
                      const std::vector<Cell>& cells)
{
    if (line_id == 0 || cols == 0 || cells.empty()) {
        return false;
    }

    HistoryLine line;
    line.line_id = line_id;
    line.cols = cols;

    const std::size_t count = std::min(cells.size(), static_cast<std::size_t>(cols));
    std::vector<std::uint8_t> widths(count, 0);
    std::vector<std::uint8_t> lengths(count, 0);
    std::size_t last_plus_one = 0;
    std::string text;
    text.reserve(count);

    for (std::size_t i = 0; i < count; ++i) {
        const Cell& cell = cells[i];
        const unsigned width = cell.width_cells > 2 ? 2 : cell.width_cells;
        widths[i] = static_cast<std::uint8_t>(width);

        const bool blank = width == 0 ||
                           ((width == 1) &&
                            (cell.cluster.empty() || cell.cluster == L" "));
        if (width != 0 || !DefaultStyle(cell.style)) {
            last_plus_one = i + 1;
        }
        if (width == 2 && i + 1 < count) {
            widths[i + 1] = 0;
            last_plus_one = std::max(last_plus_one, i + 2);
        }

        if (!blank && width != 0) {
            const std::string utf8 = WideToUtf8(cell.cluster);
            if (utf8.size() > 255u) {
                return false;
            }
            if (!utf8.empty()) {
                text.append(utf8);
                lengths[i] = static_cast<std::uint8_t>(utf8.size());
            }
        }
    }

    line.widths.assign(widths.begin(), widths.begin() +
                                          static_cast<std::ptrdiff_t>(last_plus_one));
    line.lengths.assign(lengths.begin(), lengths.begin() +
                                            static_cast<std::ptrdiff_t>(last_plus_one));

    for (std::size_t i = 0; i < last_plus_one; ++i) {
        const CellStyle& style = cells[i].style;
        if (DefaultStyle(style)) {
            continue;
        }
        if (!line.styles.empty() && line.styles.back().end_col == i &&
            SameStyle(line.styles.back().style, style)) {
            line.styles.back().end_col = static_cast<std::uint32_t>(i + 1);
        } else {
            HistoryStyleRun run;
            run.start_col = static_cast<std::uint32_t>(i);
            run.end_col = static_cast<std::uint32_t>(i + 1);
            run.style = style;
            line.styles.push_back(std::move(run));
        }
    }

    line.text = std::move(text);

    const std::size_t line_bytes = line.retained_bytes();
    if (line_bytes > byte_budget_) {
        // The new row cannot fit even an empty history. Drop only this row;
        // the existing history is still valid and within budget.
        return false;
    }

    while (!lines_.empty() &&
           (lines_.size() >= max_lines_ ||
            retained_bytes_ + line_bytes > byte_budget_)) {
        EvictOldest();
    }

    retained_bytes_ += line_bytes;
    lines_.push_back(std::move(line));
    ++total_pushes_;
    return true;
}

bool Scrollback::Pop(unsigned cols, std::vector<Cell>* cells,
                     std::uint64_t* line_id)
{
    if (lines_.empty() || cells == nullptr || cols == 0) {
        return false;
    }

    const HistoryLine& line = lines_.back();
    std::vector<Cell> decoded;
    if (!DecodeLine(line, cols, &decoded)) {
        return false;
    }

    const std::size_t line_bytes = line.retained_bytes();
    const std::uint64_t id = line.line_id;
    lines_.pop_back();
    retained_bytes_ = retained_bytes_ >= line_bytes ? retained_bytes_ - line_bytes : 0;
    *cells = std::move(decoded);
    if (line_id != nullptr) {
        *line_id = id;
    }
    return true;
}

bool Scrollback::Decode(std::size_t index, unsigned cols,
                        std::vector<Cell>* cells, std::uint64_t* line_id) const
{
    if (index >= lines_.size() || cells == nullptr || cols == 0) {
        return false;
    }

    const HistoryLine& line = lines_[index];
    std::vector<Cell> decoded;
    if (!DecodeLine(line, cols, &decoded)) {
        return false;
    }
    *cells = std::move(decoded);
    if (line_id != nullptr) {
        *line_id = line.line_id;
    }
    return true;
}

void Scrollback::Clear() noexcept
{
    lines_.clear();
    retained_bytes_ = 0;
}

ScrollbackStats Scrollback::stats() const noexcept
{
    ScrollbackStats out;
    out.lines = lines_.size();
    out.bytes = retained_bytes_;
    out.total_pushes = total_pushes_;
    out.evictions = evictions_;
    return out;
}

const HistoryLine* Scrollback::line(std::size_t index) const noexcept
{
    if (index >= lines_.size()) {
        return nullptr;
    }
    return &lines_[index];
}

bool Scrollback::DecodeLine(const HistoryLine& line, unsigned cols,
                            std::vector<Cell>* cells) const
{
    if (cells == nullptr || cols == 0) {
        return false;
    }

    std::vector<Cell> out(static_cast<std::size_t>(cols), BlankCell());
    const std::size_t stored = std::min(line.widths.size(),
                                        static_cast<std::size_t>(cols));
    std::size_t text_offset = 0;
    // Push stores style runs in ascending, non-overlapping column order, so a
    // monotonic cursor is enough while DecodeLine walks columns left-to-right.
    std::size_t style_index = 0;

    for (std::size_t col = 0; col < stored; ++col) {
        while (style_index < line.styles.size() &&
               col >= line.styles[style_index].end_col) {
            ++style_index;
        }

        const std::uint8_t width = line.widths[col];
        const std::size_t length = col < line.lengths.size() ? line.lengths[col] : 0;
        Cell cell;
        if (width == 0) {
            cell.width_cells = 0;
        } else if (width >= 2 && col + 1 >= static_cast<std::size_t>(cols)) {
            // Never leave half of a double-width glyph at the right edge.
            cell = BlankCell();
        } else {
            cell.width_cells = width >= 2 ? 2 : 1;
            if (length > 0) {
                cell.cluster = Utf8ToWide(line.text, text_offset, length);
            }
            if (cell.cluster.empty()) {
                cell.cluster = L" ";
            }
        }
        if (style_index < line.styles.size() &&
            col >= line.styles[style_index].start_col) {
            cell.style = line.styles[style_index].style;
        }
        out[col] = std::move(cell);
        text_offset += length;
    }

    *cells = std::move(out);
    return true;
}

void Scrollback::EvictOldest() noexcept
{
    if (lines_.empty()) {
        return;
    }
    const std::size_t bytes = lines_.front().retained_bytes();
    lines_.pop_front();
    retained_bytes_ = retained_bytes_ >= bytes ? retained_bytes_ - bytes : 0;
    ++evictions_;
}

void Scrollback::EvictUntilWithinLimits() noexcept
{
    while (!lines_.empty() &&
           (lines_.size() > max_lines_ || retained_bytes_ > byte_budget_)) {
        EvictOldest();
    }
}

}  // namespace sutty::terminal
