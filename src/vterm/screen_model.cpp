#include "screen_model.h"

#include "vterm_engine.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace sutty::terminal {

namespace {

constexpr unsigned kMaxDimension = 10000;

#ifdef SUTTY_SCREEN_MODEL_TEST_HOOKS
std::atomic<bool> g_fail_next_feed_allocation{false};
#endif

bool Fail(TerminalError* error, TerminalErrorCode code, const wchar_t* detail)
{
    if (error != nullptr) {
        error->code = code;
        error->detail = detail;
    }
    return false;
}

bool FailInvalidArgument(TerminalError* error, const wchar_t* detail)
{
    return Fail(error, TerminalErrorCode::kInvalidArgument, detail);
}

bool FailNotInitialized(TerminalError* error)
{
    return Fail(error, TerminalErrorCode::kNotInitialized,
                L"terminal engine is not initialized");
}

bool FailAllocation(TerminalError* error)
{
    return Fail(error, TerminalErrorCode::kAllocationFailure,
                L"terminal allocation failed");
}

bool ValidDimensions(unsigned rows, unsigned cols)
{
    return rows > 0 && cols > 0 && rows <= kMaxDimension && cols <= kMaxDimension;
}

Cell BlankCell()
{
    Cell cell;
    cell.cluster = L" ";
    cell.width_cells = 1;
    return cell;
}

bool IsBlankCell(const Cell& cell)
{
    return cell.width_cells != 0 &&
           (cell.cluster.empty() || cell.cluster == L" ");
}

void AppendBlankWidth(unsigned width, std::string* out)
{
    out->append(width >= 2 ? 2u : 1u, ' ');
}

void AppendCluster(const std::wstring& cluster, std::string* out);

struct SearchLineView {
    std::string text;
    std::string folded_text;
    std::vector<std::size_t> cluster_start;
    std::vector<std::size_t> cluster_end;
    std::vector<unsigned> cluster_column;
    std::vector<unsigned> cluster_width;
    std::vector<std::uint8_t> is_cluster_start;
    std::vector<std::uint8_t> is_cluster_end;
};

void FoldAscii(std::string* text)
{
    for (char& ch : *text) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch + ('a' - 'A'));
        }
    }
}

bool IsBlankCluster(std::string_view cluster) noexcept
{
    for (char ch : cluster) {
        if (ch != ' ') {
            return false;
        }
    }
    return true;
}

void AppendSearchCluster(std::string_view cluster, unsigned column, unsigned width,
                         SearchLineView* out)
{
    const std::size_t start = out->text.size();
    out->text.append(cluster);
    out->cluster_start.push_back(start);
    out->cluster_end.push_back(out->text.size());
    out->cluster_column.push_back(column);
    out->cluster_width.push_back(width);
}

void FinishSearchLine(SearchLineView* out)
{
    std::size_t content_end = out->cluster_end.size();
    while (content_end > 0 &&
           IsBlankCluster(std::string_view(out->text).substr(
               out->cluster_start[content_end - 1],
               out->cluster_end[content_end - 1] -
                   out->cluster_start[content_end - 1]))) {
        --content_end;
    }
    if (content_end < out->cluster_end.size()) {
        const std::size_t keep_bytes =
            content_end == 0 ? 0 : out->cluster_end[content_end - 1];
        out->text.resize(keep_bytes);
        out->cluster_start.resize(content_end);
        out->cluster_end.resize(content_end);
        out->cluster_column.resize(content_end);
        out->cluster_width.resize(content_end);
    }

    out->folded_text = out->text;
    FoldAscii(&out->folded_text);
    out->is_cluster_start.assign(out->text.size() + 1, 0);
    out->is_cluster_end.assign(out->text.size() + 1, 0);
    for (std::size_t i = 0; i < out->cluster_start.size(); ++i) {
        out->is_cluster_start[out->cluster_start[i]] = 1;
        out->is_cluster_end[out->cluster_end[i]] = 1;
    }
}

bool BuildHistorySearchLine(const HistoryLine& line, unsigned cols,
                            SearchLineView* out)
{
    if (out == nullptr) {
        return false;
    }
    *out = SearchLineView{};

    std::size_t text_offset = 0;
    unsigned column = 0;
    for (unsigned col = 0; col < cols; ++col) {
        const unsigned width =
            col < line.widths.size() ? std::min<unsigned>(line.widths[col], 2) : 1;
        if (width == 0) {
            continue;
        }
        const std::size_t length =
            col < line.lengths.size() ? line.lengths[col] : 0;
        if (length == 0) {
            std::string spaces(width, ' ');
            AppendSearchCluster(spaces, column, width, out);
        } else {
            if (text_offset > line.text.size() ||
                length > line.text.size() - text_offset) {
                return false;
            }
            AppendSearchCluster(
                std::string_view(line.text).substr(text_offset, length), column,
                width, out);
            text_offset += length;
        }
        column += width;
    }
    FinishSearchLine(out);
    return true;
}

bool BuildLiveSearchLine(const std::vector<Cell>& cells, unsigned cols,
                         SearchLineView* out)
{
    if (out == nullptr) {
        return false;
    }
    *out = SearchLineView{};

    const Cell blank_cell = BlankCell();
    unsigned column = 0;
    for (unsigned col = 0; col < cols; ++col) {
        const Cell& cell = col < cells.size() ? cells[col] : blank_cell;
        const unsigned width = cell.width_cells > 2 ? 2 : cell.width_cells;
        if (width == 0) {
            continue;
        }
        std::string cluster;
        if (cell.cluster.empty() ||
            (width == 1 && cell.cluster == L" ") ||
            (width == 2 && cell.cluster == L" ")) {
            cluster.assign(width, ' ');
        } else {
            AppendCluster(cell.cluster, &cluster);
        }
        if (cluster.empty()) {
            cluster.assign(width, ' ');
        }
        AppendSearchCluster(cluster, column, width, out);
        column += width;
    }
    FinishSearchLine(out);
    return true;
}

void SearchLineViewFor(const SearchLineView& line, const std::string& query,
                       bool match_case, std::size_t match_offset,
                       std::size_t max_matches, std::uint64_t line_id,
                       TextSearchResult* out)
{
    std::string folded_query = query;
    if (!match_case) {
        FoldAscii(&folded_query);
    }
    const std::string& haystack = match_case ? line.text : line.folded_text;
    const std::string& needle = match_case ? query : folded_query;
    std::size_t pos = 0;
    while (pos < haystack.size()) {
        const std::size_t found = haystack.find(needle, pos);
        if (found == std::string::npos) {
            break;
        }
        const std::size_t end = found + needle.size();
        if (end <= haystack.size() && line.is_cluster_start[found] != 0 &&
            line.is_cluster_end[end] != 0) {
            const auto start_it = std::lower_bound(
                line.cluster_start.begin(), line.cluster_start.end(), found);
            const auto end_it = std::lower_bound(
                line.cluster_end.begin(), line.cluster_end.end(), end);
            if (start_it != line.cluster_start.end() &&
                end_it != line.cluster_end.end() && *start_it == found &&
                *end_it == end) {
                const std::size_t start_index = static_cast<std::size_t>(
                    start_it - line.cluster_start.begin());
                const std::size_t end_index = static_cast<std::size_t>(
                    end_it - line.cluster_end.begin());
                if (start_index < line.cluster_column.size() &&
                    end_index < line.cluster_column.size()) {
                    ++out->total_matches;
                    if (out->total_matches > match_offset &&
                        out->matches.size() < max_matches) {
                        TextMatch match;
                        match.line_id = line_id;
                        match.start_column = line.cluster_column[start_index];
                        match.end_column = line.cluster_column[end_index] +
                                           line.cluster_width[end_index];
                        out->matches.push_back(match);
                    }
                }
            }
        }
        pos = found + std::max<std::size_t>(1, needle.size());
    }
}

void AppendUtf8Codepoint(std::uint32_t codepoint, std::string* out)
{
    if (codepoint <= 0x7Fu) {
        out->push_back(static_cast<char>(codepoint));
        return;
    }
    if (codepoint <= 0x7FFu) {
        out->push_back(static_cast<char>(0xC0u | (codepoint >> 6)));
        out->push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
        return;
    }
    if (codepoint <= 0xFFFFu) {
        out->push_back(static_cast<char>(0xE0u | (codepoint >> 12)));
        out->push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
        return;
    }
    out->push_back(static_cast<char>(0xF0u | (codepoint >> 18)));
    out->push_back(static_cast<char>(0x80u | ((codepoint >> 12) & 0x3Fu)));
    out->push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
    out->push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
}

void AppendCluster(const std::wstring& cluster, std::string* out)
{
    for (std::size_t i = 0; i < cluster.size(); ++i) {
        std::uint32_t codepoint = static_cast<std::uint32_t>(cluster[i]);
        if constexpr (sizeof(wchar_t) == 2) {
            if (codepoint >= 0xD800u && codepoint <= 0xDBFFu &&
                i + 1 < cluster.size()) {
                const std::uint32_t low =
                    static_cast<std::uint32_t>(cluster[i + 1]);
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
        AppendUtf8Codepoint(codepoint, out);
    }
}

void AppendCellText(const Cell& cell, std::string* out)
{
    if (cell.width_cells == 0) {
        return;
    }
    if (IsBlankCell(cell)) {
        AppendBlankWidth(cell.width_cells, out);
        return;
    }
    AppendCluster(cell.cluster, out);
}

unsigned TrimmedCellEnd(const std::vector<Cell>& cells, unsigned start,
                        unsigned end)
{
    unsigned content_end = end;
    while (content_end > start && IsBlankCell(cells[content_end - 1])) {
        --content_end;
    }
    return content_end;
}

void AppendLiveLine(const VTermEngine& engine, unsigned row, unsigned start,
                    unsigned end, std::string* out)
{
    const unsigned cols = engine.cols();
    std::vector<Cell> cells(cols);
    for (unsigned column = 0; column < cols; ++column) {
        Cell cell;
        if (!engine.CellAt(row, column, &cell)) {
            cell = BlankCell();
        }
        cells[column] = std::move(cell);
    }

    const unsigned content_end = TrimmedCellEnd(cells, start, end);
    for (unsigned column = start; column < content_end; ++column) {
        AppendCellText(cells[column], out);
    }
}

bool HistoryCellBlank(const HistoryLine& line, unsigned column)
{
    if (column >= line.widths.size()) {
        return true;
    }
    if (line.widths[column] == 0) {
        return false;
    }
    return column >= line.lengths.size() || line.lengths[column] == 0;
}

bool AppendHistoryLine(const HistoryLine& line, unsigned start, unsigned end,
                       std::string* out)
{
    unsigned content_end = end;
    while (content_end > start && HistoryCellBlank(line, content_end - 1)) {
        --content_end;
    }

    std::size_t text_offset = 0;
    for (unsigned column = 0; column < start; ++column) {
        if (column < line.lengths.size()) {
            text_offset += line.lengths[column];
        }
    }

    for (unsigned column = start; column < content_end; ++column) {
        const std::uint8_t width =
            column < line.widths.size() ? line.widths[column] : 1;
        const std::size_t length =
            column < line.lengths.size() ? line.lengths[column] : 0;
        if (width == 0) {
            continue;
        }
        if (length == 0) {
            AppendBlankWidth(width, out);
            continue;
        }
        if (text_offset > line.text.size() ||
            length > line.text.size() - text_offset) {
            return false;
        }
        out->append(line.text, text_offset, length);
        text_offset += length;
    }
    return true;
}

}  // namespace

struct ScreenModel::Impl {
    Impl(unsigned rows, unsigned cols) : engine(rows, cols) {}

    VTermEngine engine;
};

ScreenModel::ScreenModel(unsigned rows, unsigned cols)
{
    if (!ValidDimensions(rows, cols)) {
        return;
    }

    try {
        impl_ = std::make_unique<Impl>(rows, cols);
    } catch (...) {
        impl_.reset();
    }
}

ScreenModel::~ScreenModel() = default;

bool ScreenModel::Feed(std::string_view bytes, TerminalError* error)
{
    return FeedWithResponse(bytes, nullptr, error);
}

bool ScreenModel::FeedWithResponse(std::string_view bytes,
                                   std::string* response,
                                   TerminalError* error)
{
    if (response != nullptr) {
        response->clear();
    }
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }
    if (bytes.empty()) {
        return true;
    }

    try {
#ifdef SUTTY_SCREEN_MODEL_TEST_HOOKS
        if (g_fail_next_feed_allocation.exchange(false,
                                                 std::memory_order_relaxed)) {
            throw std::bad_alloc();
        }
#endif
        if (!impl_->engine.Feed(bytes, response)) {
            return Fail(error, TerminalErrorCode::kFeedRejected,
                        L"libvterm rejected part of the input buffer");
        }
        return true;
    } catch (const std::bad_alloc&) {
        return FailAllocation(error);
    } catch (...) {
        return Fail(error, TerminalErrorCode::kFeedRejected,
                    L"terminal feed failed");
    }
}

#ifdef SUTTY_SCREEN_MODEL_TEST_HOOKS
void ScreenModel::SetNextFeedAllocationFailureForTest(bool fail)
{
    g_fail_next_feed_allocation.store(fail, std::memory_order_relaxed);
}
#endif

bool ScreenModel::EncodeKey(const KeyEvent& event, std::string* sequence,
                            TerminalError* error)
{
    if (sequence != nullptr) {
        sequence->clear();
    }
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }
    if (event.key == Key::kNone) {
        return Fail(error, TerminalErrorCode::kInvalidArgument,
                    L"key event has no key identity");
    }

    try {
        if (!impl_->engine.EncodeKey(event, sequence)) {
            return Fail(error, TerminalErrorCode::kInvalidArgument,
                        L"libvterm rejected the key encoding");
        }
        return true;
    } catch (const std::bad_alloc&) {
        return FailAllocation(error);
    } catch (...) {
        return Fail(error, TerminalErrorCode::kInvalidArgument,
                    L"key encoding failed");
    }
}

bool ScreenModel::EncodeMouse(const MouseEvent& event, std::string* sequence,
                              TerminalError* error)
{
    if (sequence != nullptr) {
        sequence->clear();
    }
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }
    if (event.action != MouseAction::kMove &&
        event.button == MouseButton::kNone) {
        return Fail(error, TerminalErrorCode::kInvalidArgument,
                    L"mouse button event has no button identity");
    }

    try {
        if (!impl_->engine.EncodeMouse(event, sequence)) {
            return Fail(error, TerminalErrorCode::kInvalidArgument,
                        L"libvterm rejected the mouse encoding");
        }
        return true;
    } catch (const std::bad_alloc&) {
        return FailAllocation(error);
    } catch (...) {
        return Fail(error, TerminalErrorCode::kInvalidArgument,
                    L"mouse encoding failed");
    }
}

bool ScreenModel::Resize(unsigned rows, unsigned cols, TerminalError* error)
{
    if (!ValidDimensions(rows, cols)) {
        return FailInvalidArgument(error, L"terminal dimensions are out of range");
    }
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }

    try {
        if (!impl_->engine.Resize(rows, cols)) {
            return Fail(error, TerminalErrorCode::kNotInitialized,
                        L"terminal resize failed");
        }
        return true;
    } catch (...) {
        return FailAllocation(error);
    }
}

bool ScreenModel::Reset(TerminalError* error)
{
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }

    try {
        impl_->engine.Reset();
        return true;
    } catch (...) {
        return FailAllocation(error);
    }
}

bool ScreenModel::Snapshot(ScreenSnapshot* out, TerminalError* error) const
{
    return BuildSnapshot(0, out, error);
}

bool ScreenModel::SnapshotAt(int top_offset, ScreenSnapshot* out,
                             TerminalError* error) const
{
    return BuildSnapshot(top_offset, out, error);
}

bool ScreenModel::BuildSnapshot(int top_offset, ScreenSnapshot* out,
                                TerminalError* error) const
{
    if (out == nullptr) {
        return FailInvalidArgument(error, L"snapshot output is null");
    }
    *out = ScreenSnapshot{};
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }
    if (top_offset < 0) {
        return FailInvalidArgument(error, L"snapshot offset must be non-negative");
    }

    try {
        ScreenSnapshot snapshot;
        snapshot.rows = impl_->engine.rows();
        snapshot.cols = impl_->engine.cols();
        snapshot.alt_screen = impl_->engine.alt_screen();
        snapshot.reverse = impl_->engine.reverse();
        snapshot.mouse_mode = impl_->engine.mouse_mode();
        snapshot.alternate_scroll = impl_->engine.alternate_scroll();
        snapshot.bracketed_paste = impl_->engine.bracketed_paste();
        snapshot.cursor = impl_->engine.cursor();

        int offset = 0;
        const std::size_t history_size = impl_->engine.scrollback_size();
        if (!snapshot.alt_screen && top_offset > 0 && history_size > 0) {
            offset = std::min(top_offset, static_cast<int>(history_size));
        }
        snapshot.scroll_offset = offset;
        if (offset > 0) {
            snapshot.cursor.visible = false;
        }
        snapshot.lines.resize(snapshot.rows);

        for (unsigned row = 0; row < snapshot.rows; ++row) {
            SnapshotRow& line = snapshot.lines[row];
            const int relative = static_cast<int>(row) - offset;
            if (relative >= 0) {
                if (relative < static_cast<int>(snapshot.rows)) {
                    line.line_id = snapshot.alt_screen
                                       ? 0
                                       : impl_->engine.first_live_line_id() +
                                             static_cast<std::uint64_t>(relative);
                    line.continuation =
                        !snapshot.alt_screen &&
                        impl_->engine.line_continuation(
                            static_cast<unsigned>(relative));
                    line.cells.resize(snapshot.cols);
                    for (unsigned column = 0; column < snapshot.cols; ++column) {
                        Cell cell;
                        if (!impl_->engine.CellAt(
                                static_cast<unsigned>(relative), column, &cell)) {
                            cell = BlankCell();
                        }
                        line.cells[column] = std::move(cell);
                    }
                }
                continue;
            }

            const std::size_t history_index = history_size -
                                              static_cast<std::size_t>(offset) +
                                              static_cast<std::size_t>(row);
            std::vector<Cell> cells;
            std::uint64_t line_id = 0;
            if (impl_->engine.scrollback().Decode(
                    history_index, snapshot.cols, &cells, &line_id)) {
                line.cells = std::move(cells);
                line.line_id = line_id;
            } else {
                line.cells.assign(snapshot.cols, BlankCell());
                line.line_id = 0;
            }
        }

        *out = std::move(snapshot);
        return true;
    } catch (...) {
        *out = ScreenSnapshot{};
        return FailAllocation(error);
    }
}

bool ScreenModel::CopyText(const TextRange& range, std::string* utf8,
                           TerminalError* error) const
{
    if (utf8 == nullptr) {
        return FailInvalidArgument(error, L"copy output is null");
    }
    utf8->clear();
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }

    try {
        const VTermEngine& engine = impl_->engine;
        if (engine.alt_screen()) {
            return FailInvalidArgument(
                error, L"copy is unavailable on the alternate screen");
        }
        const unsigned rows = engine.rows();
        const unsigned cols = engine.cols();
        if (rows == 0 || cols == 0) {
            return FailNotInitialized(error);
        }
        if (range.start.line_id == 0 || range.end.line_id == 0) {
            return FailInvalidArgument(error, L"copy range has no line id");
        }
        if (range.start.line_id > range.end.line_id) {
            return FailInvalidArgument(error, L"copy range is reversed");
        }
        if (range.start.column >= cols || range.end.column > cols) {
            return FailInvalidArgument(error, L"copy range is outside the grid");
        }
        if ((range.rectangular ||
             range.start.line_id == range.end.line_id) &&
            range.start.column >= range.end.column) {
            return FailInvalidArgument(error, L"copy range is empty");
        }

        const Scrollback& history = engine.scrollback();
        const std::size_t history_size = history.size();
        const std::uint64_t max_lines =
            static_cast<std::uint64_t>(rows) +
            static_cast<std::uint64_t>(history_size);
        if (range.end.line_id - range.start.line_id >= max_lines) {
            return FailInvalidArgument(error, L"copy range is too large");
        }

        const std::uint64_t first_live = engine.first_live_line_id();
        const HistoryLine* oldest =
            history_size > 0 ? history.line(0) : nullptr;
        const HistoryLine* newest =
            history_size > 0 ? history.line(history_size - 1) : nullptr;
        if (history_size > 0 && (oldest == nullptr || newest == nullptr)) {
            return FailInvalidArgument(error, L"copy history is unavailable");
        }

        std::string result;
        std::uint64_t line_id = range.start.line_id;
        for (;;) {
            const bool first = line_id == range.start.line_id;
            const bool last = line_id == range.end.line_id;
            const unsigned start_column =
                (range.rectangular || first) ? range.start.column : 0;
            const unsigned end_column =
                (range.rectangular || last) ? range.end.column : cols;
            if (!first) {
                result.push_back('\n');
            }

            if (line_id >= first_live) {
                const std::uint64_t relative = line_id - first_live;
                if (relative >= rows) {
                    return FailInvalidArgument(
                        error, L"copy range references a missing line");
                }
                AppendLiveLine(engine, static_cast<unsigned>(relative),
                               start_column, end_column, &result);
            } else {
                if (history_size == 0 || line_id < oldest->line_id ||
                    line_id > newest->line_id) {
                    return FailInvalidArgument(
                        error, L"copy range references an evicted line");
                }
                const std::size_t index =
                    static_cast<std::size_t>(line_id - oldest->line_id);
                const HistoryLine* line =
                    index < history_size ? history.line(index) : nullptr;
                if (line == nullptr || line->line_id != line_id ||
                    !AppendHistoryLine(*line, start_column, end_column,
                                       &result)) {
                    return FailInvalidArgument(
                        error, L"copy range references an unavailable line");
                }
            }

            if (last) {
                break;
            }
            ++line_id;
        }

        // A blank final row contributes no text and must not leave a trailing
        // separator in the copied value.
        while (!result.empty() && result.back() == '\n') {
            result.pop_back();
        }
        *utf8 = std::move(result);
        return true;
    } catch (...) {
        utf8->clear();
        return FailAllocation(error);
    }
}

bool ScreenModel::FindText(std::wstring_view query, std::size_t max_matches,
                           TextSearchResult* out, TerminalError* error) const
{
    return FindText(query, max_matches, 0, out, error);
}

bool ScreenModel::FindText(std::wstring_view query, std::size_t max_matches,
                           std::size_t match_offset, TextSearchResult* out,
                           TerminalError* error) const
{
    return FindText(query, max_matches, match_offset, false, out, error);
}

bool ScreenModel::FindText(std::wstring_view query, std::size_t max_matches,
                           std::size_t match_offset, bool match_case,
                           TextSearchResult* out, TerminalError* error) const
{
    if (out == nullptr) {
        return FailInvalidArgument(error, L"search output is null");
    }
    *out = TextSearchResult{};
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }
    if (query.empty()) {
        return FailInvalidArgument(error, L"search query is empty");
    }
    if (query.size() > kMaxSearchQueryUnits) {
        return FailInvalidArgument(error, L"search query is too long");
    }
    if (max_matches == 0) {
        return FailInvalidArgument(error, L"search match limit is zero");
    }

    try {
        const VTermEngine& engine = impl_->engine;
        if (engine.alt_screen()) {
            return FailInvalidArgument(
                error, L"search is unavailable on the alternate screen");
        }
        const unsigned rows = engine.rows();
        const unsigned cols = engine.cols();
        if (rows == 0 || cols == 0) {
            return FailNotInitialized(error);
        }

        std::wstring query_text(query);
        std::string query_bytes;
        AppendCluster(query_text, &query_bytes);

        const Scrollback& history = engine.scrollback();
        const std::size_t history_size = history.size();
        for (std::size_t index = 0; index < history_size; ++index) {
            const HistoryLine* history_line = history.line(index);
            if (history_line == nullptr || history_line->line_id == 0) {
                continue;
            }
            SearchLineView line;
            if (!BuildHistorySearchLine(*history_line, cols, &line)) {
                continue;
            }
            SearchLineViewFor(line, query_bytes, match_case, match_offset,
                              max_matches, history_line->line_id, out);
        }

        const std::uint64_t first_live = engine.first_live_line_id();
        for (unsigned row = 0; row < rows; ++row) {
            std::vector<Cell> cells(cols, BlankCell());
            for (unsigned column = 0; column < cols; ++column) {
                Cell cell;
                if (engine.CellAt(row, column, &cell)) {
                    cells[column] = std::move(cell);
                }
            }
            const std::uint64_t line_id =
                first_live + static_cast<std::uint64_t>(row);
            if (line_id == 0) {
                continue;
            }
            SearchLineView line;
            if (!BuildLiveSearchLine(cells, cols, &line)) {
                continue;
            }
            SearchLineViewFor(line, query_bytes, match_case, match_offset,
                              max_matches, line_id, out);
        }

        out->truncated =
            out->total_matches > match_offset + out->matches.size();
        return true;
    } catch (...) {
        *out = TextSearchResult{};
        return FailAllocation(error);
    }
}

bool ScreenModel::FindLineOffset(std::uint64_t line_id, unsigned margin_rows,
                                 int* top_offset,
                                 TerminalError* error) const
{
    if (top_offset == nullptr) {
        return FailInvalidArgument(error, L"line offset output is null");
    }
    *top_offset = 0;
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }
    if (impl_->engine.alt_screen()) {
        return FailInvalidArgument(
            error, L"line reveal is unavailable on the alternate screen");
    }
    if (line_id == 0) {
        return FailInvalidArgument(error, L"line id is invalid");
    }

    try {
        const unsigned rows = impl_->engine.rows();
        const std::uint64_t first_live = impl_->engine.first_live_line_id();
        if (line_id >= first_live &&
            line_id - first_live < static_cast<std::uint64_t>(rows)) {
            return true;
        }

        const Scrollback& history = impl_->engine.scrollback();
        const std::size_t history_size = history.size();
        if (history_size == 0) {
            return FailInvalidArgument(error, L"line is no longer retained");
        }
        const HistoryLine* oldest = history.line(0);
        const HistoryLine* newest = history.line(history_size - 1);
        if (oldest == nullptr || newest == nullptr ||
            line_id < oldest->line_id || line_id > newest->line_id) {
            return FailInvalidArgument(error, L"line is no longer retained");
        }

        const std::uint64_t index = line_id - oldest->line_id;
        if (index >= static_cast<std::uint64_t>(history_size)) {
            return FailInvalidArgument(error, L"line is no longer retained");
        }
        const HistoryLine* target = history.line(static_cast<std::size_t>(index));
        if (target == nullptr || target->line_id != line_id) {
            return FailInvalidArgument(error, L"line is no longer retained");
        }

        const std::uint64_t max_margin =
            rows > 0 ? static_cast<std::uint64_t>(rows - 1) : 0;
        const std::uint64_t margin =
            std::min<std::uint64_t>(margin_rows, max_margin);
        const std::uint64_t desired =
            static_cast<std::uint64_t>(history_size) - index + margin;
        *top_offset = static_cast<int>(
            std::min<std::uint64_t>(desired, history_size));
        return true;
    } catch (...) {
        return FailAllocation(error);
    }
}

std::uint64_t ScreenModel::first_live_line_id() const noexcept
{
    return impl_ == nullptr ? 0 : impl_->engine.first_live_line_id();
}

std::uint64_t ScreenModel::oldest_history_line_id() const noexcept
{
    if (impl_ == nullptr) {
        return 0;
    }
    const Scrollback& history = impl_->engine.scrollback();
    const HistoryLine* oldest = history.line(0);
    return oldest == nullptr ? 0 : oldest->line_id;
}

std::string ScreenModel::current_directory_utf8() const
{
    if (impl_ == nullptr) {
        return std::string{};
    }
    return impl_->engine.current_directory_utf8();
}

namespace {

bool CopyVisibleTextImpl(const ScreenSnapshot& snapshot,
                         const TextRange& range, bool allow_alt_screen,
                         std::string* utf8, TerminalError* error)
{
    if (utf8 == nullptr) {
        return FailInvalidArgument(error, L"copy output is null");
    }
    utf8->clear();
    if (snapshot.rows == 0 || snapshot.cols == 0 ||
        snapshot.lines.size() != snapshot.rows) {
        return Fail(error, TerminalErrorCode::kNotInitialized,
                    L"visible snapshot is unavailable");
    }
    if (snapshot.alt_screen && !allow_alt_screen) {
        return FailInvalidArgument(
            error, L"copy is unavailable on the alternate screen");
    }
    if (range.start.line_id == 0 || range.end.line_id == 0) {
        return FailInvalidArgument(error, L"copy range has no line id");
    }
    if (range.start.line_id > range.end.line_id) {
        return FailInvalidArgument(error, L"copy range is reversed");
    }
    if (range.start.column >= snapshot.cols ||
        range.end.column > snapshot.cols) {
        return FailInvalidArgument(error, L"copy range is outside the grid");
    }
    if ((range.rectangular ||
         range.start.line_id == range.end.line_id) &&
        range.start.column >= range.end.column) {
        return FailInvalidArgument(error, L"copy range is empty");
    }

    std::size_t start_index = 0;
    while (start_index < snapshot.lines.size() &&
           snapshot.lines[start_index].line_id != range.start.line_id) {
        ++start_index;
    }
    if (start_index == snapshot.lines.size()) {
        return FailInvalidArgument(
            error, L"selection is outside the visible screen");
    }
    std::size_t end_index = start_index;
    while (end_index < snapshot.lines.size() &&
           snapshot.lines[end_index].line_id != range.end.line_id) {
        ++end_index;
    }
    if (end_index == snapshot.lines.size() || end_index < start_index) {
        return FailInvalidArgument(
            error, L"selection is outside the visible screen");
    }

    try {
        // A range is only valid when every covered row is present in the
        // retained snapshot and the ids are contiguous. Never fall back to a
        // partial copy when the selection reaches into scrollback.
        for (std::size_t index = start_index; index <= end_index; ++index) {
            if (snapshot.lines[index].cells.size() < snapshot.cols) {
                return FailInvalidArgument(
                    error, L"selection is outside the visible screen");
            }
            if (index > start_index &&
                snapshot.lines[index].line_id !=
                    snapshot.lines[index - 1].line_id + 1) {
                return FailInvalidArgument(
                    error, L"selection is outside the visible screen");
            }
        }

        std::string result;
        for (std::size_t index = start_index; index <= end_index; ++index) {
            const bool first = index == start_index;
            const bool last = index == end_index;
            const unsigned start_column =
                (range.rectangular || first) ? range.start.column : 0;
            const unsigned end_column =
                (range.rectangular || last) ? range.end.column : snapshot.cols;
            if (!first) {
                result.push_back('\n');
            }

            const SnapshotRow& line = snapshot.lines[index];
            const unsigned content_end =
                TrimmedCellEnd(line.cells, start_column, end_column);
            for (unsigned column = start_column; column < content_end;
                 ++column) {
                AppendCellText(line.cells[column], &result);
            }
        }

        while (!result.empty() && result.back() == '\n') {
            result.pop_back();
        }
        *utf8 = std::move(result);
        return true;
    } catch (...) {
        utf8->clear();
        return FailAllocation(error);
    }
}

}  // namespace

bool CopyVisibleText(const ScreenSnapshot& snapshot, const TextRange& range,
                     std::string* utf8, TerminalError* error)
{
    return CopyVisibleTextImpl(snapshot, range, false, utf8, error);
}

bool CopyVisibleTextOnAlternateScreen(const ScreenSnapshot& snapshot,
                                      const TextRange& range,
                                      std::string* utf8, TerminalError* error)
{
    return CopyVisibleTextImpl(snapshot, range, true, utf8, error);
}

bool ScreenModel::TakeDamage(ScreenDamage* out, TerminalError* error)
{
    if (out == nullptr) {
        return FailInvalidArgument(error, L"damage output is null");
    }
    out->Clear();
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }

    try {
        *out = impl_->engine.TakeDamage();
        return true;
    } catch (...) {
        out->Clear();
        return FailAllocation(error);
    }
}

bool ScreenModel::ClearScrollback(TerminalError* error)
{
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }
    impl_->engine.ClearScrollback();
    return true;
}

bool ScreenModel::SetScrollbackLimits(std::size_t max_lines, std::size_t byte_budget,
                                      TerminalError* error)
{
    if (max_lines == 0 || max_lines > kHardMaxScrollbackLines ||
        byte_budget == 0 || byte_budget > kHardMaxScrollbackBytes) {
        return FailInvalidArgument(error, L"scrollback limits are out of range");
    }
    if (impl_ == nullptr) {
        return FailNotInitialized(error);
    }

    try {
        if (!impl_->engine.SetScrollbackLimits(max_lines, byte_budget)) {
            return FailInvalidArgument(error, L"scrollback limits were rejected");
        }
        return true;
    } catch (...) {
        return FailAllocation(error);
    }
}

ScrollbackStats ScreenModel::scrollback_stats() const
{
    return impl_ != nullptr ? impl_->engine.scrollback_stats() : ScrollbackStats{};
}

unsigned ScreenModel::rows() const noexcept
{
    return impl_ != nullptr ? impl_->engine.rows() : 0;
}

unsigned ScreenModel::cols() const noexcept
{
    return impl_ != nullptr ? impl_->engine.cols() : 0;
}

bool ScreenModel::alt_screen() const noexcept
{
    return impl_ != nullptr && impl_->engine.alt_screen();
}

bool ScreenModel::bracketed_paste() const noexcept
{
    return impl_ != nullptr && impl_->engine.bracketed_paste();
}

bool ScreenModel::alternate_scroll() const noexcept
{
    return impl_ != nullptr && impl_->engine.alternate_scroll();
}

Cursor ScreenModel::cursor() const noexcept
{
    return impl_ != nullptr ? impl_->engine.cursor() : Cursor{};
}

}  // namespace sutty::terminal
