#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sutty::app {

inline constexpr std::size_t kMaxCommandHistoryEntries = 200;
inline constexpr std::size_t kMaxCommandHistoryRemoteEntries = 2000;
inline constexpr std::size_t kMaxCommandHistoryMatches = 64;
inline constexpr std::size_t kMaxTrackedCommandLine = 4096;

// Collapses every whitespace run to one ASCII space and trims both ends.
// Matching is case-sensitive and contiguous on the collapsed text, so the
// client query can occur anywhere in a history command while spacing
// differences (including repeated spaces) do not block a match.
std::wstring NormalizeHistorySpaces(std::wstring_view text);

bool HistoryCommandMatches(std::wstring_view query,
                           std::wstring_view command);

// Per-pane, in-memory command history and simple typed-line tracker. The UI
// feeds printable text/IME commits/paste here only after the input bytes were
// accepted for the PTY, so failed input cannot invent history or desync the
// backspace count used to replace a typed line with a selected history item.
class CommandHistory final {
public:
    CommandHistory() = default;

    // Feeds typed/committed/pasted text. CR/LF submits the current line;
    // backspace edits it; other control characters clear tracking because the
    // remote line editor (or completion) changed the line out of band.
    void AppendText(std::wstring_view text);

    void Backspace();
    void Submit();
    // The remote line is now empty (fresh prompt, alt-screen round trip,
    // reconnect): tracking restarts from an empty known line.
    void ResetCurrentLine();
    // the remote line may still hold text, but local tracking can no
    // longer describe it (mouse click moved the cursor, line-editing key,
    // completion). While unknown, typing/backspace keep it unknown, nothing is
    // recorded on submit, and Up/Down recall / Tab fill are disabled until the
    // shell line is cleared (CR/LF or ResetCurrentLine).
    void InvalidateCurrentLine();
    bool line_unknown() const noexcept { return line_unknown_; }

    // Records one completed command (trimmed); existing identical entries move
    // to newest. Empty commands are ignored.
    void Record(std::wstring_view command);

    // Replaces the remote-history snapshot. Entries must be newest-first;
    // exact duplicates keep the newest occurrence and the list is capped at
    // kMaxCommandHistoryRemoteEntries. Query() merges this snapshot after the
    // current session's entries and de-duplicates the combined visible list.
    void SetRemoteEntries(std::vector<std::wstring> entries_newest_first);
    void ClearRemoteEntries();
    std::size_t remote_entry_count() const noexcept {
        return remote_entries_.size();
    }
    // bumped whenever the local or remote snapshot changes so callers
    // can cache derived data (for example extracted cd path names) per
    // snapshot instead of rebuilding it on every keystroke.
    std::uint64_t revision() const noexcept { return revision_; }
    const std::vector<std::wstring>& remote_entries() const noexcept {
        return remote_entries_;
    }

    // Newest-first matching entries capped at kMaxCommandHistoryMatches.
    // Current-session entries rank ahead of the remote snapshot.
    std::vector<std::wstring> Query(std::wstring_view input) const;

    // Full merged newest-first history list (same ordering, de-duplication and
    // cap as Query) for Up/Down recall on an empty command line.
    std::vector<std::wstring> RecentEntries() const;

    void ReplaceCurrentLine(std::wstring_view command);

    const std::wstring& current_line() const noexcept { return current_line_; }
    const std::vector<std::wstring>& entries() const noexcept { return entries_; }

    // Number of Unicode scalar values in the current tracked line, matching
    // the number of DEL bytes a shell line editor needs to erase it.
    std::size_t EraseCountForCurrentLine() const noexcept;

private:
    std::vector<std::wstring> QueryNormalized(
        std::wstring_view normalized_query) const;

    std::vector<std::wstring> entries_;
    // Parallel to entries_; rebuilt only when Record() changes the local list
    // so Query does not renormalize every local entry per key.
    std::vector<std::wstring> entries_normalized_;
    std::vector<std::wstring> remote_entries_;
    // Parallel to remote_entries_; pre-normalized once per snapshot to keep
    // per-keystroke filtering allocation-light.
    std::vector<std::wstring> remote_normalized_;
    std::wstring current_line_;
    bool line_unknown_ = false;
    std::uint64_t revision_ = 0;
};

#ifdef SUTTY_D2D_TEST_HOOKS
void FailNextCommandHistoryRecordNormalizeForTesting() noexcept;
void FailNextCommandHistoryReplaceLineForTesting() noexcept;
#endif

}  // namespace sutty::app