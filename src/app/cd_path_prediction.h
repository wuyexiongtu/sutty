#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace sutty::app {

inline constexpr std::size_t kCdPredictionMaxEntries = 200;
inline constexpr std::size_t kCdPredictionMaxItems = 64;
inline constexpr std::size_t kCdPredictionMaxNameBytes = 255;

enum class CdPathRoot {
    kNone,
    kCwd,
    kHome,
    kAbsolute,
};

// Result of parsing the current tracked line as a single supported path
// command (`cd`, `pushd`, or one of the read-only commands listed in
// ParseCdPathPredictionLine) with one simple path argument. directory_part
// preserves the typed style (for example "docs/", "../", "~/") for filling a
// selected entry, while query_directory is the normalized directory to list:
// absolute for kCwd/kAbsolute, relative to $HOME for kHome.
struct CdPathParseResult {
    bool active = false;
    CdPathRoot root = CdPathRoot::kNone;
    std::wstring query_directory;
    std::wstring directory_part;
    std::wstring prefix;
    // RC-06-2: current token range [token_begin, token_end) in Unicode
    // code-point indexes, and the decoded token text before the cursor used
    // for query resolution. token_begin <= cursor <= token_end defines whether
    // a path mention is active; an empty trailing token has begin == end.
    std::size_t token_begin = 0;
    std::size_t token_end = 0;
    std::wstring replacement_query;
    // Canonical command token (for example "cd", "cat" or "cp").
    std::wstring command = L"cd";
    // Raw text before the current path token (for display / full-line fill).
    std::wstring command_prefix;
    // True for read-only/file-management commands that accept files and dirs.
    bool allow_files = false;
};

// Pure parser for path prediction. Supports `cd`/`pushd` (one path,
// directories only), read-only commands `ls`, `cat`, `less`, `more`, `head`,
// `tail`, `vi`, `vim`, `nano`, `stat` (one path, files and dirs), and
// file-management commands `cp`, `mv`, `rm`, `ln`, `touch`, `chmod`, `chown`,
// `chgrp` (multiple path arguments; chmod/chown/chgrp skip their first
// mode/owner argument). Options beginning with '-' never produce path
// candidates; later normal arguments still can. Simple quotes and backslash
// escapes are supported; unclosed quotes, shell expansion/globs/operators and
// control characters make the whole line path-inactive.
// cursor_codepoint_index is the tracked line cursor in Unicode code points;
// npos means the end of the line.
CdPathParseResult ParseCdPathPredictionLine(
    std::wstring_view line,
    std::wstring_view current_directory,
    std::size_t cursor_codepoint_index = static_cast<std::size_t>(-1));

// Stable cache key for the resolved query directory:
// "cwd:<abs>", "home:<relative>", "abs:<abs>", or empty when inactive.
std::wstring CdPredictionDirectoryKey(const CdPathParseResult& parse);

struct CdPathEntry {
    std::wstring name;
    bool is_directory = false;
};

// Parses `ls -1p` output into valid, de-duplicated file and directory entries
// sorted by name (UTF-16 code-unit order) and capped at kCdPredictionMaxEntries.
// Entries ending with '/' are directories; strict UTF-8, no C0/DEL/C1 controls,
// basename length <= 255 bytes and no embedded '/' are required.
std::vector<CdPathEntry> ParsePathListing(std::string_view raw);

// Compatibility wrapper returning only directory names from ParsePathListing.
std::vector<std::wstring> ParseCdDirectoryListing(std::string_view raw);

// Extracts directory names from single `cd <path>` entries in merged history.
// Quoted literals are supported; options, variable/command expansion, globs,
// operators and multi-argument commands are ignored. `.`, `..`, empty and `~`
// segments are excluded; matching is case-sensitive.
std::unordered_set<std::wstring> ExtractHistoryDirectoryNames(
    const std::vector<std::wstring>& history_entries);

// Extracts path segment names from simple single-path history entries for a
// supported command. For `cd` this matches ExtractHistoryDirectoryNames;
// quoted literals are supported; options, expansion, globs, operators and
// multi-argument commands are ignored. Matching is case-sensitive.
std::unordered_set<std::wstring> ExtractHistoryPathNames(
    const std::vector<std::wstring>& history_entries,
    std::wstring_view command);

// Builds the full safe command line used when accepting a directory item.
// Preserves parse.directory_part style, appends '/' and uses POSIX single
// quotes when the directory name needs quoting. Returns false and clears out
// for inactive parse results or invalid directory names.
bool FormatCdDirectoryFillCommand(const CdPathParseResult& parse,
                                  std::wstring_view directory_name,
                                  std::wstring* fill_command);

// Generic fill formatter for a listed file or directory entry. Keeps the
// parsed command and directory_part style, quotes when needed, prefixes a
// leading '-' with "./" when directory_part is empty, and appends '/' only
// for directories.
bool FormatPathFillCommand(const CdPathParseResult& parse,
                           std::wstring_view entry_name,
                           bool is_directory,
                           std::wstring* fill_command);

enum class CdSuggestionKind {
    kDirectory,
    kFile,
    kHistoryCommand,
};

struct CdSuggestionItem {
    CdSuggestionKind kind = CdSuggestionKind::kHistoryCommand;
    // For directory items, the complete `cd <path>` display line without a
    // trailing '/'; for history items, the original history command text.
    std::wstring display;
    // Complete line for display/full-line fill (history commands use the full
    // line; path items use command_prefix + replacement).
    std::wstring fill_command;
    // True only when the listed path entry's name is in history_path_names.
    bool in_history_directory = false;
    // RC-06-2: path token replacement text (directory_part + quoted entry;
    // empty for history commands). Accepting a path item replaces only
    // [parse.token_begin, parse.token_end) with this text.
    std::wstring replacement;
};

// Builds the merged popup list from typed path entries: entries present in
// history (name ascending), other listed entries (name ascending), then
// remaining history matches in input order after de-duplication. Total items
// are capped at kCdPredictionMaxItems. When parse is inactive, only
// de-duplicated history items are produced.
std::vector<CdSuggestionItem> BuildPathSuggestionItems(
    const CdPathParseResult& parse,
    const std::vector<CdPathEntry>& entries,
    const std::unordered_set<std::wstring>& history_path_names,
    const std::vector<std::wstring>& history_matches);

// Compatibility wrapper for directory-only listings.
std::vector<CdSuggestionItem> BuildCdSuggestionItems(
    const CdPathParseResult& parse,
    const std::vector<std::wstring>& directory_names,
    const std::unordered_set<std::wstring>& history_directory_names,
    const std::vector<std::wstring>& history_matches);

}  // namespace sutty::app