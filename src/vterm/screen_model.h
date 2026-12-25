#pragma once

#include "terminal_types.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace sutty::terminal {

// P1-06a product terminal model. It is single-threaded: the owner (UI test,
// then the P1-06b worker) calls every mutating and reading method on one
// thread. The public header deliberately does not expose vterm.h.
class ScreenModel {
public:
    static constexpr std::size_t kDefaultScrollbackLines = 5000;
    static constexpr std::size_t kHardMaxScrollbackLines = 20000;
    static constexpr std::size_t kDefaultScrollbackBytes = 8u * 1024u * 1024u;
    static constexpr std::size_t kHardMaxScrollbackBytes = 32u * 1024u * 1024u;

    explicit ScreenModel(unsigned rows, unsigned cols);
    ~ScreenModel();

    ScreenModel(const ScreenModel&) = delete;
    ScreenModel& operator=(const ScreenModel&) = delete;

#ifdef SUTTY_SCREEN_MODEL_TEST_HOOKS
    // Test-only injection used to verify exception-to-error-code mapping.
    static void SetNextFeedAllocationFailureForTest(bool fail);
#endif

    // Accepts arbitrary byte chunks. False means the model rejected the feed,
    // the engine was not initialized, or an allocation failed; the caller must
    // reset/recreate rather than blindly replay the same buffer.
    bool Feed(std::string_view bytes, TerminalError* error = nullptr);

    // Same as Feed, but also returns the terminal's query response bytes
    // (DA/DSR/etc.) in `response`. The response is replaced on every call and
    // is only meaningful when the call succeeds. The caller must route these
    // bytes back to the remote PTY; using Feed() drains the response without
    // exposing it.
    bool FeedWithResponse(std::string_view bytes, std::string* response,
                          TerminalError* error = nullptr);

    // Encodes one non-text key against the model's current terminal modes.
    // The returned sequence is replaced on every call and may be empty for a
    // no-op. Callers must write it to the remote PTY; unsupported keys return
    // false with kInvalidArgument.
    bool EncodeKey(const KeyEvent& event, std::string* sequence,
                   TerminalError* error = nullptr);

    // Encodes one mouse action against the model's current mouse mode and
    // protocol (X10/UTF-8/SGR/RXVT). Coordinates are 0-based cells; the output
    // is replaced and may be empty when the active mode does not report it.
    bool EncodeMouse(const MouseEvent& event, std::string* sequence,
                     TerminalError* error = nullptr);

    bool Resize(unsigned rows, unsigned cols, TerminalError* error = nullptr);
    bool Reset(TerminalError* error = nullptr);

    // Snapshot the live bottom (offset 0) or scroll up into primary history.
    // Output is only written on success; on failure it is left empty.
    bool Snapshot(ScreenSnapshot* out, TerminalError* error = nullptr) const;
    bool SnapshotAt(int top_offset, ScreenSnapshot* out,
                    TerminalError* error = nullptr) const;

    // Copies a primary-screen half-open [start, end) text range as UTF-8.
    // Only complete rows in the retained primary screen/history are accepted.
    // The output is written only on success; on failure it is left empty.
    bool CopyText(const TextRange& range, std::string* utf8,
                  TerminalError* error = nullptr) const;

    // P3-01b/R-08: searches retained primary-screen history and the live
    // primary grid for literal text. Matching is per line and cell-cluster
    // based; ASCII letters are compared case-insensitively, other code points
    // are exact. The alternate screen is rejected. Matches are ordered by line
    // id and column. At most max_matches are stored, while total_matches counts
    // every hit. match_offset selects the first global hit to store, so callers
    // can page past the 1,000-match UI cap; truncated means hits remain after
    // this page.
    bool FindText(std::wstring_view query, std::size_t max_matches,
                  TextSearchResult* out, TerminalError* error = nullptr) const;
    bool FindText(std::wstring_view query, std::size_t max_matches,
                  std::size_t match_offset, TextSearchResult* out,
                  TerminalError* error = nullptr) const;
    // match_case=false folds ASCII letters on both sides (legacy behavior);
    // match_case=true compares the stored line text verbatim.
    bool FindText(std::wstring_view query, std::size_t max_matches,
                  std::size_t match_offset, bool match_case,
                  TextSearchResult* out,
                  TerminalError* error = nullptr) const;

    // P3-01c: maps a retained primary-screen line id to a top_offset. A live
    // line maps to 0; a history line is placed margin_rows below the top when
    // there is enough older history, otherwise clamped to the oldest row.
    // Rejects the alternate screen and line ids outside the retained range.
    bool FindLineOffset(std::uint64_t line_id, unsigned margin_rows,
                        int* top_offset,
                        TerminalError* error = nullptr) const;
    std::uint64_t first_live_line_id() const noexcept;
    std::uint64_t oldest_history_line_id() const noexcept;
    // Last OSC 7 path reported by the remote shell, in UTF-8. Empty until the
    // shell emits it.
    std::string current_directory_utf8() const;

    // Consumes the dirty rows since the previous call.
    bool TakeDamage(ScreenDamage* out, TerminalError* error = nullptr);

    bool ClearScrollback(TerminalError* error = nullptr);
    bool SetScrollbackLimits(std::size_t max_lines, std::size_t byte_budget,
                             TerminalError* error = nullptr);
    ScrollbackStats scrollback_stats() const;

    unsigned rows() const noexcept;
    unsigned cols() const noexcept;
    bool alt_screen() const noexcept;
    // Latest DEC private mode 2004 state parsed by this model. The worker
    // keeps a thread-safe copy updated immediately after every Feed so the
    // UI can consult the live mode before a published frame is drained.
    bool bracketed_paste() const noexcept;
    // DEC private mode 1007 ("alternate scroll") state parsed by the adapter.
    bool alternate_scroll() const noexcept;
    Cursor cursor() const noexcept;

private:
    bool BuildSnapshot(int top_offset, ScreenSnapshot* out,
                       TerminalError* error) const;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sutty::terminal
