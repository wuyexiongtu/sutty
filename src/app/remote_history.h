#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "session_types.h"

namespace sutty::app {

// Parsed remote history snapshot. Entries are newest-first and capped at
// kRemoteHistoryMaxEntries; truncated is true when older entries were dropped.
// Parsing is UTF-8 tolerant: malformed byte sequences become U+FFFD.
struct RemoteHistoryParseResult {
    std::vector<std::wstring> entries;
    bool truncated = false;
};

// UTF-8 decoder used by every history parser. Invalid/truncated sequences are
// replaced deterministically with U+FFFD instead of throwing or dropping data.
std::wstring DecodeHistoryUtf8(std::string_view raw);

RemoteHistoryParseResult ParseBashHistory(std::string_view raw);
RemoteHistoryParseResult ParseZshHistory(std::string_view raw);
RemoteHistoryParseResult ParseFishHistory(std::string_view raw);

// Dispatches on the shell identified by the remote exec protocol. Unsupported
// and unknown shells produce an empty, non-truncated result.
RemoteHistoryParseResult ParseRemoteHistory(
    session::RemoteHistoryShell shell,
    std::string_view raw);

}  // namespace sutty::app