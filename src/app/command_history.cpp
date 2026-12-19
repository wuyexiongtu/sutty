#include "command_history.h"

#include <algorithm>
#include <new>
#include <unordered_set>

namespace sutty::app {
namespace {

#ifdef SUTTY_D2D_TEST_HOOKS
bool g_fail_next_record_normalize_for_testing = false;
bool g_fail_next_replace_line_for_testing = false;
#endif

bool IsHistorySpace(wchar_t value) noexcept {
    return value == L' ' || value == L'\t' || value == L'\r' ||
           value == L'\n' || value == L'\f' || value == L'\v';
}

bool IsHighSurrogate(wchar_t value) noexcept {
    return value >= 0xD800u && value <= 0xDBFFu;
}

bool IsLowSurrogate(wchar_t value) noexcept {
    return value >= 0xDC00u && value <= 0xDFFFu;
}

std::wstring TrimCommand(std::wstring_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && IsHistorySpace(text[begin])) {
        ++begin;
    }
    while (end > begin && IsHistorySpace(text[end - 1])) {
        --end;
    }
    return std::wstring(text.substr(begin, end - begin));
}

}  // namespace

std::wstring NormalizeHistorySpaces(std::wstring_view text) {
    std::wstring normalized;
    normalized.reserve(text.size());
    bool pending_space = false;
    for (const wchar_t value : text) {
        if (IsHistorySpace(value)) {
            if (!normalized.empty()) {
                pending_space = true;
            }
            continue;
        }
        if (pending_space) {
            normalized.push_back(L' ');
            pending_space = false;
        }
        normalized.push_back(value);
    }
    return normalized;
}

bool HistoryCommandMatches(std::wstring_view query,
                           std::wstring_view command) {
    const std::wstring normalized_query = NormalizeHistorySpaces(query);
    if (normalized_query.empty()) {
        return false;
    }
    const std::wstring normalized_command = NormalizeHistorySpaces(command);
    return normalized_command.find(normalized_query) != std::wstring::npos;
}

void CommandHistory::AppendText(std::wstring_view text) {
    for (const wchar_t value : text) {
        if (value == L'\r' || value == L'\n') {
            Submit();
            continue;
        }
        if (value == L'\b' || value == 0x7f) {
            Backspace();
            continue;
        }
        if (value == 0x03) {
            // Ctrl+C aborts the current shell line and yields a fresh prompt.
            ResetCurrentLine();
            continue;
        }
        if (value < 0x20) {
            // Tab completion, Ctrl+U/W and escape sequences can all change
            // the remote line without passing through the local tracker.
            InvalidateCurrentLine();
            continue;
        }
        if (line_unknown_) {
            // The remote line still has untracked content; keep it unknown
            // until the next submit/reset instead of appending to a prefix we
            // can no longer trust.
            continue;
        }
        if (current_line_.size() >= kMaxTrackedCommandLine) {
            InvalidateCurrentLine();
            continue;
        }
        try {
            current_line_.push_back(value);
        } catch (...) {
            InvalidateCurrentLine();
            return;
        }
    }
}

void CommandHistory::Backspace() {
    if (line_unknown_) {
        return;
    }
    if (current_line_.empty()) {
        return;
    }
    if (current_line_.size() >= 2 &&
        IsHighSurrogate(current_line_[current_line_.size() - 2]) &&
        IsLowSurrogate(current_line_[current_line_.size() - 1])) {
        current_line_.resize(current_line_.size() - 2);
    } else {
        current_line_.pop_back();
    }
}

void CommandHistory::Submit() {
    if (line_unknown_) {
        // The submitted command is not the tracked text; do not record it.
        current_line_.clear();
        line_unknown_ = false;
        return;
    }
    if (!current_line_.empty()) {
        try {
            std::wstring command = TrimCommand(current_line_);
            if (!command.empty()) {
                Record(command);
            }
        } catch (...) {
            // History must never break input delivery.
        }
    }
    current_line_.clear();
}

void CommandHistory::ResetCurrentLine() {
    current_line_.clear();
    line_unknown_ = false;
}

void CommandHistory::InvalidateCurrentLine() {
    current_line_.clear();
    line_unknown_ = true;
}

void CommandHistory::Record(std::wstring_view command) {
    try {
        std::wstring trimmed = TrimCommand(command);
        if (trimmed.empty()) {
            return;
        }
        std::vector<std::wstring> next_entries = entries_;
        next_entries.erase(
            std::remove(next_entries.begin(), next_entries.end(), trimmed),
            next_entries.end());
        next_entries.push_back(std::move(trimmed));
        if (next_entries.size() > kMaxCommandHistoryEntries) {
            next_entries.erase(
                next_entries.begin(),
                next_entries.begin() +
                    static_cast<std::ptrdiff_t>(
                        next_entries.size() - kMaxCommandHistoryEntries));
        }
        // keep a parallel normalized copy so per-keystroke queries do
        // not renormalize the whole local history.
#ifdef SUTTY_D2D_TEST_HOOKS
        if (g_fail_next_record_normalize_for_testing) {
            g_fail_next_record_normalize_for_testing = false;
            throw std::bad_alloc();
        }
#endif
        std::vector<std::wstring> next_normalized;
        next_normalized.reserve(next_entries.size());
        for (const std::wstring& entry : next_entries) {
            next_normalized.push_back(NormalizeHistorySpaces(entry));
        }
        // commit both parallel views only after every allocation has
        // succeeded, so a failed Record leaves the old snapshot intact.
        entries_.swap(next_entries);
        entries_normalized_.swap(next_normalized);
        ++revision_;
    } catch (...) {
        // History is an enhancement; allocation failure must not unwind the
        // input path.
    }
}

std::vector<std::wstring> CommandHistory::Query(
    std::wstring_view input) const {
    try {
        const std::wstring normalized_query = NormalizeHistorySpaces(input);
        if (normalized_query.empty()) {
            return {};
        }
        return QueryNormalized(normalized_query);
    } catch (...) {
        return {};
    }
}

std::vector<std::wstring> CommandHistory::RecentEntries() const {
    return QueryNormalized(std::wstring_view{});
}

std::vector<std::wstring> CommandHistory::QueryNormalized(
    std::wstring_view normalized_query) const {
    std::vector<std::wstring> matches;
    try {
        matches.reserve(
            std::min(entries_.size() + remote_entries_.size(),
                     kMaxCommandHistoryMatches));
        // hash-set de-duplication instead of a linear std::find over
        // the accumulated matches for every history entry.
        std::unordered_set<std::wstring> seen;
        seen.reserve(matches.capacity() * 2 + 1);
        auto consider = [&](const std::wstring& command,
                            const std::wstring& normalized) -> bool {
            if (!normalized_query.empty() &&
                normalized.find(normalized_query) == std::wstring::npos) {
                return false;
            }
            if (!seen.insert(command).second) {
                return false;
            }
            matches.push_back(command);
            return matches.size() >= kMaxCommandHistoryMatches;
        };

        const std::size_t local_count =
            std::min(entries_.size(), entries_normalized_.size());
        for (std::size_t index = local_count; index > 0; --index) {
            if (consider(entries_[index - 1],
                         entries_normalized_[index - 1])) {
                return matches;
            }
        }
        const std::size_t remote_count =
            std::min(remote_entries_.size(), remote_normalized_.size());
        for (std::size_t index = 0; index < remote_count; ++index) {
            if (consider(remote_entries_[index], remote_normalized_[index])) {
                break;
            }
        }
    } catch (...) {
        matches.clear();
    }
    return matches;
}

void CommandHistory::SetRemoteEntries(
    std::vector<std::wstring> entries_newest_first) {
    try {
        std::vector<std::wstring> cleaned;
        std::vector<std::wstring> normalized;
        cleaned.reserve(
            std::min(entries_newest_first.size(),
                     kMaxCommandHistoryRemoteEntries));
        normalized.reserve(cleaned.capacity());
        std::unordered_set<std::wstring> seen;
        seen.reserve(cleaned.capacity());
        for (std::wstring& command : entries_newest_first) {
            if (cleaned.size() >= kMaxCommandHistoryRemoteEntries) {
                break;
            }
            std::wstring normalized_command = NormalizeHistorySpaces(command);
            if (normalized_command.empty()) {
                continue;
            }
            if (!seen.insert(command).second) {
                continue;
            }
            cleaned.push_back(std::move(command));
            normalized.push_back(std::move(normalized_command));
        }
        remote_entries_ = std::move(cleaned);
        remote_normalized_ = std::move(normalized);
        ++revision_;
    } catch (...) {
        // Keep the previous snapshot if allocation fails.
    }
}

void CommandHistory::ClearRemoteEntries() {
    if (!remote_entries_.empty() || !remote_normalized_.empty()) {
        ++revision_;
    }
    remote_entries_.clear();
    remote_normalized_.clear();
}

void CommandHistory::ReplaceCurrentLine(std::wstring_view command) {
    try {
#ifdef SUTTY_D2D_TEST_HOOKS
        if (g_fail_next_replace_line_for_testing) {
            g_fail_next_replace_line_for_testing = false;
            throw std::bad_alloc();
        }
#endif
        if (command.size() > kMaxTrackedCommandLine) {
            InvalidateCurrentLine();
            return;
        }
        current_line_.assign(command.data(), command.size());
        line_unknown_ = false;
    } catch (...) {
        InvalidateCurrentLine();
    }
}

std::size_t CommandHistory::EraseCountForCurrentLine() const noexcept {
    if (line_unknown_) {
        return 0;
    }
    std::size_t count = 0;
    for (std::size_t index = 0; index < current_line_.size(); ++index) {
        if (IsHighSurrogate(current_line_[index]) &&
            index + 1 < current_line_.size() &&
            IsLowSurrogate(current_line_[index + 1])) {
            ++index;
        }
        ++count;
    }
    return count;
}

#ifdef SUTTY_D2D_TEST_HOOKS
void FailNextCommandHistoryRecordNormalizeForTesting() noexcept {
    g_fail_next_record_normalize_for_testing = true;
}

void FailNextCommandHistoryReplaceLineForTesting() noexcept {
    g_fail_next_replace_line_for_testing = true;
}
#endif

}  // namespace sutty::app