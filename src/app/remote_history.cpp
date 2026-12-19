#include "remote_history.h"

#include <algorithm>
#include <cstdint>

#include "command_history.h"

namespace sutty::app {
namespace {

static_assert(kMaxCommandHistoryRemoteEntries ==
                  session::kRemoteHistoryMaxEntries,
              "remote history entry cap must match the session contract");

bool IsAsciiDigit(wchar_t value) noexcept {
    return value >= L'0' && value <= L'9';
}

bool IsUtf8Continuation(unsigned char value) noexcept {
    return (value & 0xC0u) == 0x80u;
}

void AppendCodePoint(std::uint32_t codepoint, std::wstring* out) {
    if (codepoint <= 0xFFFFu) {
        if (codepoint >= 0xD800u && codepoint <= 0xDFFFu) {
            out->push_back(static_cast<wchar_t>(0xFFFD));
        } else {
            out->push_back(static_cast<wchar_t>(codepoint));
        }
        return;
    }
    if (codepoint > 0x10FFFFu) {
        out->push_back(static_cast<wchar_t>(0xFFFD));
        return;
    }
    const std::uint32_t adjusted = codepoint - 0x10000u;
    out->push_back(static_cast<wchar_t>(0xD800u + (adjusted >> 10u)));
    out->push_back(static_cast<wchar_t>(0xDC00u + (adjusted & 0x3FFu)));
}

std::vector<std::wstring> SplitLines(std::wstring_view text) {
    std::vector<std::wstring> lines;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t end = text.find(L'\n', start);
        const std::size_t line_end = end == std::wstring_view::npos
                                         ? text.size()
                                         : end;
        std::wstring_view line = text.substr(start, line_end - start);
        if (!line.empty() && line.back() == L'\r') {
            line.remove_suffix(1);
        }
        lines.emplace_back(line);
        if (end == std::wstring_view::npos) {
            break;
        }
        start = end + 1;
    }
    return lines;
}

bool IsBlank(std::wstring_view line) {
    return NormalizeHistorySpaces(line).empty();
}

bool IsBashTimestamp(std::wstring_view line) {
    if (line.size() < 2 || line.front() != L'#') {
        return false;
    }
    for (std::size_t index = 1; index < line.size(); ++index) {
        if (!IsAsciiDigit(line[index])) {
            return false;
        }
    }
    return true;
}

bool StripZshExtendedPrefix(std::wstring_view line,
                            std::wstring* command) {
    if (line.size() < 5 || line[0] != L':' || line[1] != L' ') {
        return false;
    }
    std::size_t index = 2;
    if (index < line.size() && line[index] == L'-') {
        ++index;
    }
    const std::size_t begin_start = index;
    while (index < line.size() && IsAsciiDigit(line[index])) {
        ++index;
    }
    if (index == begin_start || index >= line.size() || line[index] != L':') {
        return false;
    }
    ++index;
    const std::size_t elapsed_start = index;
    while (index < line.size() && IsAsciiDigit(line[index])) {
        ++index;
    }
    if (index == elapsed_start || index >= line.size() ||
        line[index] != L';') {
        return false;
    }
    *command = std::wstring(line.substr(index + 1));
    return true;
}

bool EndsWithContinuationBackslash(const std::wstring& command) {
    if (command.empty() || command.back() != L'\\') {
        return false;
    }
    std::size_t backslashes = 0;
    for (std::size_t index = command.size(); index > 0; --index) {
        if (command[index - 1] != L'\\') {
            break;
        }
        ++backslashes;
    }
    return (backslashes % 2u) == 1u;
}

std::wstring UnescapeFishCommand(std::wstring_view value) {
    std::wstring decoded;
    decoded.reserve(value.size());
    for (std::size_t index = 0; index < value.size(); ++index) {
        const wchar_t value_char = value[index];
        if (value_char != L'\\' || index + 1 >= value.size()) {
            decoded.push_back(value_char);
            continue;
        }
        const wchar_t escaped = value[++index];
        switch (escaped) {
        case L'n':
            decoded.push_back(L'\n');
            break;
        case L'r':
            decoded.push_back(L'\r');
            break;
        case L't':
            decoded.push_back(L'\t');
            break;
        case L'\\':
            decoded.push_back(L'\\');
            break;
        default:
            // Unknown escapes are kept literal so commands containing Windows
            // or shell backslashes are not silently rewritten.
            decoded.push_back(L'\\');
            decoded.push_back(escaped);
            break;
        }
    }
    return decoded;
}

RemoteHistoryParseResult FinalizeChronological(
    std::vector<std::wstring>&& chronological,
    bool already_truncated) {
    RemoteHistoryParseResult result;
    result.truncated = already_truncated;
    std::size_t start = 0;
    if (chronological.size() > kMaxCommandHistoryRemoteEntries) {
        start = chronological.size() - kMaxCommandHistoryRemoteEntries;
        result.truncated = true;
    }
    const std::size_t count = chronological.size() - start;
    result.entries.reserve(count);
    for (std::size_t offset = 0; offset < count; ++offset) {
        const std::size_t index =
            chronological.size() - 1 - offset;
        if (index < start) {
            break;
        }
        result.entries.push_back(std::move(chronological[index]));
    }
    return result;
}

std::wstring DecodeFile(std::string_view raw) {
    std::wstring decoded = DecodeHistoryUtf8(raw);
    if (!decoded.empty() && decoded.front() == static_cast<wchar_t>(0xFEFF)) {
        decoded.erase(0, 1);
    }
    return decoded;
}

}  // namespace

std::wstring DecodeHistoryUtf8(std::string_view raw) {
    std::wstring decoded;
    decoded.reserve(raw.size());
    std::size_t index = 0;
    while (index < raw.size()) {
        const unsigned char first =
            static_cast<unsigned char>(raw[index]);
        if (first < 0x80u) {
            decoded.push_back(static_cast<wchar_t>(first));
            ++index;
            continue;
        }
        std::size_t sequence_length = 0;
        std::uint32_t codepoint = 0;
        if (first >= 0xC2u && first <= 0xDFu) {
            sequence_length = 2;
            codepoint = first & 0x1Fu;
        } else if (first >= 0xE0u && first <= 0xEFu) {
            sequence_length = 3;
            codepoint = first & 0x0Fu;
        } else if (first >= 0xF0u && first <= 0xF4u) {
            sequence_length = 4;
            codepoint = first & 0x07u;
        } else {
            decoded.push_back(static_cast<wchar_t>(0xFFFD));
            ++index;
            continue;
        }

        if (index + sequence_length > raw.size()) {
            // Truncated trailing sequence: one replacement for the maximal
            // incomplete subpart consumed at EOF.
            decoded.push_back(static_cast<wchar_t>(0xFFFD));
            break;
        }

        bool valid = true;
        std::size_t consumed = 0;
        for (std::size_t offset = 1; offset < sequence_length; ++offset) {
            const unsigned char next =
                static_cast<unsigned char>(raw[index + offset]);
            if (!IsUtf8Continuation(next)) {
                valid = false;
                consumed = offset;
                break;
            }
            codepoint = (codepoint << 6u) |
                        static_cast<std::uint32_t>(next & 0x3Fu);
        }
        if (!valid) {
            decoded.push_back(static_cast<wchar_t>(0xFFFD));
            index += consumed;
            continue;
        }
        const std::uint32_t minimum =
            sequence_length == 2
                ? 0x80u
                : (sequence_length == 3 ? 0x800u : 0x10000u);
        if (codepoint < minimum || codepoint > 0x10FFFFu ||
            (codepoint >= 0xD800u && codepoint <= 0xDFFFu)) {
            decoded.push_back(static_cast<wchar_t>(0xFFFD));
            index += sequence_length;
            continue;
        }
        AppendCodePoint(codepoint, &decoded);
        index += sequence_length;
    }
    return decoded;
}

RemoteHistoryParseResult ParseBashHistory(std::string_view raw) {
    const std::wstring text = DecodeFile(raw);
    std::vector<std::wstring> commands;
    for (std::wstring& line : SplitLines(text)) {
        if (line.empty() || IsBlank(line)) {
            continue;
        }
        if (IsBashTimestamp(line)) {
            continue;
        }
        commands.push_back(std::move(line));
    }
    return FinalizeChronological(std::move(commands), false);
}

RemoteHistoryParseResult ParseZshHistory(std::string_view raw) {
    const std::wstring text = DecodeFile(raw);
    std::vector<std::wstring> commands;
    bool saw_extended = false;
    for (std::wstring& line : SplitLines(text)) {
        if (line.empty()) {
            continue;
        }
        std::wstring command;
        if (StripZshExtendedPrefix(line, &command)) {
            saw_extended = true;
            if (!command.empty() && !IsBlank(command)) {
                commands.push_back(std::move(command));
            }
            continue;
        }
        if (saw_extended && !commands.empty() &&
            EndsWithContinuationBackslash(commands.back())) {
            commands.back().pop_back();
            commands.back().push_back(L'\n');
            commands.back().append(line);
            continue;
        }
        if (!IsBlank(line)) {
            commands.push_back(std::move(line));
        }
    }
    return FinalizeChronological(std::move(commands), false);
}

RemoteHistoryParseResult ParseFishHistory(std::string_view raw) {
    const std::wstring text = DecodeFile(raw);
    std::vector<std::wstring> commands;
    for (std::wstring& line : SplitLines(text)) {
        std::size_t first = 0;
        while (first < line.size() &&
               (line[first] == L' ' || line[first] == L'\t')) {
            ++first;
        }
        if (line.compare(first, 6, L"- cmd:") != 0) {
            continue;
        }
        std::size_t value_start = first + 6;
        if (value_start < line.size() && line[value_start] == L' ') {
            ++value_start;
        }
        std::wstring command =
            UnescapeFishCommand(std::wstring_view(line).substr(value_start));
        if (!command.empty() && !IsBlank(command)) {
            commands.push_back(std::move(command));
        }
    }
    return FinalizeChronological(std::move(commands), false);
}

RemoteHistoryParseResult ParseRemoteHistory(
    session::RemoteHistoryShell shell,
    std::string_view raw) {
    switch (shell) {
    case session::RemoteHistoryShell::kBash:
        return ParseBashHistory(raw);
    case session::RemoteHistoryShell::kZsh:
        return ParseZshHistory(raw);
    case session::RemoteHistoryShell::kFish:
        return ParseFishHistory(raw);
    case session::RemoteHistoryShell::kUnsupported:
    case session::RemoteHistoryShell::kUnknown:
        return RemoteHistoryParseResult{};
    }
    return RemoteHistoryParseResult{};
}

}  // namespace sutty::app