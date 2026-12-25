#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sutty::app {

class SharedHistoryStore;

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
    // backspace/delete and cursor keys edit the line at the tracked Unicode
    // code-point cursor; Ctrl+A/E/B/F/D mirror the shell line-editing keys;
    // other control characters clear tracking because the remote line editor
    // (or completion) changed the line out of band.
    void AppendText(std::wstring_view text);

    void Backspace();
    bool DeleteForward() noexcept;
    bool MoveCursorLeft() noexcept;
    bool MoveCursorRight() noexcept;
    void MoveCursorHome() noexcept;
    void MoveCursorEnd() noexcept;
    // Code-point index in [0, EraseCountForCurrentLine()] while the line is
    // known; always 0 while line_unknown() is true.
    std::size_t cursor_codepoint_index() const noexcept {
        return cursor_codepoint_index_;
    }
    void Submit();
    // The remote line is now empty (fresh prompt, alt-screen round trip,
    // reconnect): tracking restarts from an empty known line.
    void ResetCurrentLine();
    // AUD-83: the remote line may still hold text, but local tracking can no
    // longer describe it (mouse click moved the cursor, line-editing key,
    // completion). While unknown, typing/backspace keep it unknown, nothing is
    // recorded on submit, and Up/Down recall / Tab fill are disabled until the
    // shell line is cleared (CR/LF or ResetCurrentLine).
    void InvalidateCurrentLine();
    bool line_unknown() const noexcept { return line_unknown_; }

    // Records one completed command (trimmed); existing identical entries move
    // to newest. Empty commands are ignored.
    void Record(std::wstring_view command);

    // RC-06-3: binds this pane to the process-local shared store for its SSH
    // target. Record() writes the trimmed command to the shared target and
    // Query()/RecentEntries() merge local -> shared -> remote. Passing nullptr
    // or binding a target with an empty host/zero port disables sharing.
    // Allocation failure disables sharing for this pane without affecting input.
    bool SetSharedHistory(SharedHistoryStore* store, std::wstring_view user,
                          std::wstring_view host, std::uint16_t port) noexcept;
    void ClearSharedHistory() noexcept;
    bool shared_history_enabled() const noexcept {
        return shared_history_ != nullptr && !shared_history_key_.empty();
    }

    // Replaces the remote-history snapshot. Entries must be newest-first;
    // exact duplicates keep the newest occurrence and the list is capped at
    // kMaxCommandHistoryRemoteEntries. Query() merges this snapshot after the
    // current session's entries and shared target history, and de-duplicates
    // the combined visible list.
    void SetRemoteEntries(std::vector<std::wstring> entries_newest_first);
    void ClearRemoteEntries();
    std::size_t remote_entry_count() const noexcept {
        return remote_entries_.size();
    }
    // AUD-98: bumped whenever the local, shared-target or remote snapshot
    // changes so callers can cache derived data (for example extracted cd path
    // names) per snapshot instead of rebuilding it on every keystroke.
    std::uint64_t revision() const noexcept;
    const std::vector<std::wstring>& remote_entries() const noexcept {
        return remote_entries_;
    }

    // Newest-first matching entries capped at kMaxCommandHistoryMatches.
    // Current-session entries rank ahead of shared target history, which ranks
    // ahead of the remote snapshot.
    std::vector<std::wstring> Query(std::wstring_view input) const;

    // Full merged newest-first history list (same ordering, de-duplication and
    // cap as Query) for Up/Down recall on an empty command line.
    std::vector<std::wstring> RecentEntries() const;

    // Full de-duplicated merge source for cd path-name extraction (local
    // newest-first, then shared newest-first, then remote newest-first).
    // Not capped at kMaxCommandHistoryMatches; returns empty on OOM.
    std::vector<std::wstring> MergedEntriesForPathExtraction() const noexcept;

    void ReplaceCurrentLine(std::wstring_view command);

    // RC-06-2: replaces the Unicode code-point range [begin, end) with
    // replacement text and leaves the cursor at the end of the inserted text.
    // Does not mutate the line when the range is invalid, the line is unknown
    // or the result would exceed kMaxTrackedCommandLine.
    bool CanReplaceCodepointRange(std::size_t begin, std::size_t end,
                                  std::wstring_view replacement) const noexcept;
    bool ReplaceCodepointRange(std::size_t begin, std::size_t end,
                               std::wstring_view replacement) noexcept;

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
    // (AUD-98), so Query() does not renormalize every local entry per key.
    std::vector<std::wstring> entries_normalized_;
    std::vector<std::wstring> remote_entries_;
    // Parallel to remote_entries_; pre-normalized once per snapshot to keep
    // per-keystroke filtering allocation-light.
    std::vector<std::wstring> remote_normalized_;
    SharedHistoryStore* shared_history_ = nullptr;
    std::wstring shared_history_key_;
    mutable std::uint64_t shared_history_seen_revision_ = 0;
    std::wstring current_line_;
    std::size_t cursor_codepoint_index_ = 0;
    bool line_unknown_ = false;
    mutable std::uint64_t revision_ = 0;
};

#ifdef SUTTY_D2D_TEST_HOOKS
void FailNextCommandHistoryRecordNormalizeForTesting() noexcept;
void FailNextCommandHistoryReplaceLineForTesting() noexcept;
#endif

}  // namespace sutty::app