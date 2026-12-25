#include "command_history.h"

#include <algorithm>
#include <new>
#include <unordered_set>

#include "shared_history.h"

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

std::size_t CodepointCount(std::wstring_view text) noexcept {
    std::size_t count = 0;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (IsHighSurrogate(text[index]) && index + 1 < text.size() &&
            IsLowSurrogate(text[index + 1])) {
            ++index;
        }
        ++count;
    }
    return count;
}

std::size_t Utf16OffsetForCodepoint(std::wstring_view text,
                                    std::size_t codepoint_index) noexcept {
    std::size_t offset = 0;
    std::size_t codepoint = 0;
    while (offset < text.size() && codepoint < codepoint_index) {
        if (IsHighSurrogate(text[offset]) && offset + 1 < text.size() &&
            IsLowSurrogate(text[offset + 1])) {
            offset += 2;
        } else {
            ++offset;
        }
        ++codepoint;
    }
    return offset;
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
    for (std::size_t index = 0; index < text.size(); ++index) {
        const wchar_t value = text[index];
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
        if (value == 0x01) {
            MoveCursorHome();
            continue;
        }
        if (value == 0x05) {
            MoveCursorEnd();
            continue;
        }
        if (value == 0x02) {
            MoveCursorLeft();
            continue;
        }
        if (value == 0x06) {
            MoveCursorRight();
            continue;
        }
        if (value == 0x04) {
            // Ctrl+D at end of line (or on an unknown line) may trigger shell
            // completion/EOF semantics; only a known mid-line delete is safe.
            if (line_unknown_ ||
                cursor_codepoint_index_ >= CodepointCount(current_line_)) {
                InvalidateCurrentLine();
            } else {
                DeleteForward();
            }
            continue;
        }
        if (value < 0x20) {
            // Tab completion, Ctrl+U/K/W and escape sequences can all change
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
        std::size_t units = 1;
        if (IsHighSurrogate(value) && index + 1 < text.size() &&
            IsLowSurrogate(text[index + 1])) {
            units = 2;
        }
        if (current_line_.size() + units > kMaxTrackedCommandLine) {
            InvalidateCurrentLine();
            index += units - 1;
            continue;
        }
        try {
            const std::size_t offset =
                Utf16OffsetForCodepoint(current_line_,
                                        cursor_codepoint_index_);
            if (units == 2) {
                current_line_.insert(offset, text, index, 2);
            } else {
                current_line_.insert(offset, 1, value);
            }
            // Recompute from the UTF-16 prefix so a surrogate pair split
            // across two AppendText calls still counts as one cursor step.
            cursor_codepoint_index_ = CodepointCount(
                std::wstring_view(current_line_)
                    .substr(0, offset + units));
        } catch (...) {
            InvalidateCurrentLine();
            return;
        }
        index += units - 1;
    }
}

void CommandHistory::Backspace() {
    if (line_unknown_ || cursor_codepoint_index_ == 0) {
        return;
    }
    const std::size_t offset =
        Utf16OffsetForCodepoint(current_line_, cursor_codepoint_index_);
    if (offset == 0) {
        cursor_codepoint_index_ = 0;
        return;
    }
    std::size_t erase_begin = offset - 1;
    if (erase_begin > 0 && IsHighSurrogate(current_line_[erase_begin - 1]) &&
        IsLowSurrogate(current_line_[offset - 1])) {
        --erase_begin;
    }
    current_line_.erase(erase_begin, offset - erase_begin);
    --cursor_codepoint_index_;
}

bool CommandHistory::DeleteForward() noexcept {
    if (line_unknown_) {
        return false;
    }
    const std::size_t offset =
        Utf16OffsetForCodepoint(current_line_, cursor_codepoint_index_);
    if (offset >= current_line_.size()) {
        return false;
    }
    std::size_t units = 1;
    if (IsHighSurrogate(current_line_[offset]) &&
        offset + 1 < current_line_.size() &&
        IsLowSurrogate(current_line_[offset + 1])) {
        units = 2;
    }
    current_line_.erase(offset, units);
    return true;
}

bool CommandHistory::MoveCursorLeft() noexcept {
    if (line_unknown_ || cursor_codepoint_index_ == 0) {
        return false;
    }
    --cursor_codepoint_index_;
    return true;
}

bool CommandHistory::MoveCursorRight() noexcept {
    if (line_unknown_ ||
        cursor_codepoint_index_ >= CodepointCount(current_line_)) {
        return false;
    }
    ++cursor_codepoint_index_;
    return true;
}

void CommandHistory::MoveCursorHome() noexcept {
    if (line_unknown_) {
        return;
    }
    cursor_codepoint_index_ = 0;
}

void CommandHistory::MoveCursorEnd() noexcept {
    if (line_unknown_) {
        return;
    }
    cursor_codepoint_index_ = CodepointCount(current_line_);
}

void CommandHistory::Submit() {
    if (line_unknown_) {
        // The submitted command is not the tracked text; do not record it.
        current_line_.clear();
        cursor_codepoint_index_ = 0;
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
    cursor_codepoint_index_ = 0;
}

void CommandHistory::ResetCurrentLine() {
    current_line_.clear();
    cursor_codepoint_index_ = 0;
    line_unknown_ = false;
}

void CommandHistory::InvalidateCurrentLine() {
    current_line_.clear();
    cursor_codepoint_index_ = 0;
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
        // AUD-98: keep a parallel normalized copy so per-keystroke queries do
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
        // FULL-03: commit both parallel views only after every allocation has
        // succeeded, so a failed Record leaves the old snapshot intact.
        entries_.swap(next_entries);
        entries_normalized_.swap(next_normalized);
        ++revision_;
        // RC-06-3: a successfully committed local record also enters the
        // process-local shared target history. A shared allocation failure is
        // absorbed by SharedHistoryStore and leaves the local record intact.
        if (shared_history_ != nullptr && !shared_history_key_.empty()) {
            if (shared_history_->RecordByKey(shared_history_key_,
                                             entries_.back())) {
                shared_history_seen_revision_ =
                    shared_history_->TargetRevisionByKey(
                        shared_history_key_);
            }
        }
    } catch (...) {
        // History is an enhancement; allocation failure must not unwind the
        // input path.
    }
}

bool CommandHistory::SetSharedHistory(SharedHistoryStore* store,
                                      std::wstring_view user,
                                      std::wstring_view host,
                                      std::uint16_t port) noexcept {
    try {
        if (store == nullptr || host.empty() || port == 0) {
            ClearSharedHistory();
            return true;
        }
        std::wstring next_key = SharedHistoryStore::MakeKey(user, host, port);
        const std::uint64_t next_seen =
            store->TargetRevisionByKey(next_key);
        shared_history_ = store;
        shared_history_key_.swap(next_key);
        shared_history_seen_revision_ = next_seen;
        ++revision_;
        return true;
    } catch (...) {
        shared_history_ = nullptr;
        shared_history_key_.clear();
        shared_history_seen_revision_ = 0;
        ++revision_;
        return false;
    }
}

void CommandHistory::ClearSharedHistory() noexcept {
    if (shared_history_ != nullptr || !shared_history_key_.empty()) {
        shared_history_ = nullptr;
        shared_history_key_.clear();
        shared_history_seen_revision_ = 0;
        ++revision_;
    }
}

std::uint64_t CommandHistory::revision() const noexcept {
    if (shared_history_ != nullptr && !shared_history_key_.empty()) {
        const std::uint64_t shared_revision =
            shared_history_->TargetRevisionByKey(shared_history_key_);
        if (shared_revision != shared_history_seen_revision_) {
            shared_history_seen_revision_ = shared_revision;
            ++revision_;
        }
    }
    return revision_;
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

std::vector<std::wstring> CommandHistory::MergedEntriesForPathExtraction()
    const noexcept {
    try {
        const SharedHistoryStore::Snapshot* shared = nullptr;
        if (shared_history_ != nullptr && !shared_history_key_.empty()) {
            shared = shared_history_->FindByKey(shared_history_key_);
        }
        const std::size_t shared_count =
            shared != nullptr ? shared->entries.size() : 0;
        std::vector<std::wstring> merged;
        merged.reserve(entries_.size() + shared_count +
                       remote_entries_.size());
        std::unordered_set<std::wstring> seen;
        seen.reserve(merged.capacity() * 2 + 1);
        auto append_unique = [&](const std::wstring& command) {
            if (!command.empty() && seen.insert(command).second) {
                merged.push_back(command);
            }
        };
        for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
            append_unique(*it);
        }
        for (std::size_t index = 0; index < shared_count; ++index) {
            append_unique(shared->entries[index]);
        }
        for (const std::wstring& command : remote_entries_) {
            append_unique(command);
        }
        return merged;
    } catch (...) {
        return {};
    }
}

std::vector<std::wstring> CommandHistory::QueryNormalized(
    std::wstring_view normalized_query) const {
    std::vector<std::wstring> matches;
    try {
        const SharedHistoryStore::Snapshot* shared = nullptr;
        if (shared_history_ != nullptr && !shared_history_key_.empty()) {
            shared = shared_history_->FindByKey(shared_history_key_);
        }
        const std::size_t shared_count =
            shared != nullptr
                ? std::min(shared->entries.size(), shared->normalized.size())
                : 0;
        matches.reserve(std::min(entries_.size() + shared_count +
                                     remote_entries_.size(),
                                 kMaxCommandHistoryMatches));
        // AUD-98: hash-set de-duplication instead of a linear std::find over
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
        if (shared != nullptr) {
            for (std::size_t index = 0; index < shared_count; ++index) {
                if (consider(shared->entries[index],
                             shared->normalized[index])) {
                    return matches;
                }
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
        cursor_codepoint_index_ = CodepointCount(current_line_);
        line_unknown_ = false;
    } catch (...) {
        InvalidateCurrentLine();
    }
}

bool CommandHistory::CanReplaceCodepointRange(
    std::size_t begin, std::size_t end,
    std::wstring_view replacement) const noexcept {
    if (line_unknown_ || begin > end) {
        return false;
    }
    const std::size_t line_codepoints = CodepointCount(current_line_);
    if (end > line_codepoints) {
        return false;
    }
    const std::size_t begin_offset =
        Utf16OffsetForCodepoint(current_line_, begin);
    const std::size_t end_offset =
        Utf16OffsetForCodepoint(current_line_, end);
    if (end_offset < begin_offset) {
        return false;
    }
    const std::size_t next_size =
        current_line_.size() - (end_offset - begin_offset) +
        replacement.size();
    return next_size <= kMaxTrackedCommandLine;
}

bool CommandHistory::ReplaceCodepointRange(
    std::size_t begin, std::size_t end,
    std::wstring_view replacement) noexcept {
    if (!CanReplaceCodepointRange(begin, end, replacement)) {
        return false;
    }
    try {
        const std::size_t begin_offset =
            Utf16OffsetForCodepoint(current_line_, begin);
        const std::size_t end_offset =
            Utf16OffsetForCodepoint(current_line_, end);
        std::wstring next;
        next.reserve(current_line_.size() - (end_offset - begin_offset) +
                     replacement.size());
        next.append(current_line_, 0, begin_offset);
        next.append(replacement.data(), replacement.size());
        next.append(current_line_, end_offset, std::wstring::npos);
        if (next.size() > kMaxTrackedCommandLine) {
            return false;
        }
        current_line_.swap(next);
        cursor_codepoint_index_ = begin + CodepointCount(replacement);
        line_unknown_ = false;
        return true;
    } catch (...) {
        return false;
    }
}

std::size_t CommandHistory::EraseCountForCurrentLine() const noexcept {
    if (line_unknown_) {
        return 0;
    }
    return CodepointCount(current_line_);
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