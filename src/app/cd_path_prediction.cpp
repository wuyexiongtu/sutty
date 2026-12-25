#include "cd_path_prediction.h"

#include <algorithm>
#include <cstdint>

namespace sutty::app {
namespace {

bool IsLineSpace(wchar_t value) noexcept {
    return value == L' ' || value == L'\t';
}

std::wstring QuotePosixSegment(std::wstring_view segment);

bool IsControlWide(wchar_t value) noexcept {
    return value < 0x20 || value == 0x7F ||
           (value >= 0x80 && value <= 0x9F);
}

bool IsHighSurrogateWide(wchar_t value) noexcept {
    return value >= 0xD800 && value <= 0xDBFF;
}

bool IsLowSurrogateWide(wchar_t value) noexcept {
    return value >= 0xDC00 && value <= 0xDFFF;
}

std::size_t CodepointCountWide(std::wstring_view text) noexcept {
    std::size_t count = 0;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (IsHighSurrogateWide(text[index]) && index + 1 < text.size() &&
            IsLowSurrogateWide(text[index + 1])) {
            ++index;
        }
        ++count;
    }
    return count;
}

std::size_t CodepointIndexForUtf16Offset(std::wstring_view text,
                                         std::size_t offset) noexcept {
    if (offset > text.size()) {
        offset = text.size();
    }
    std::size_t count = 0;
    std::size_t index = 0;
    while (index < offset) {
        if (IsHighSurrogateWide(text[index]) && index + 1 < offset &&
            IsLowSurrogateWide(text[index + 1])) {
            index += 2;
        } else {
            ++index;
        }
        ++count;
    }
    return count;
}

std::size_t Utf16OffsetForCodepointWide(std::wstring_view text,
                                        std::size_t codepoint) noexcept {
    std::size_t offset = 0;
    std::size_t count = 0;
    while (offset < text.size() && count < codepoint) {
        if (IsHighSurrogateWide(text[offset]) && offset + 1 < text.size() &&
            IsLowSurrogateWide(text[offset + 1])) {
            offset += 2;
        } else {
            ++offset;
        }
        ++count;
    }
    return offset;
}

// Contract §5.2: path prediction only runs on simple single-command lines.
// Expansion, globs, braces, command substitution (via $ or backticks) and
// shell operators are rejected anywhere in the line, including inside quotes.
bool HasUnsupportedShellSyntax(std::wstring_view line) noexcept {
    for (const wchar_t value : line) {
        if (value == L'\t') {
            continue;
        }
        if (IsControlWide(value)) {
            return true;
        }
        switch (value) {
            case L'$':
            case L'`':
            case L'*':
            case L'?':
            case L'[':
            case L']':
            case L'{':
            case L'}':
            case L'|':
            case L'&':
            case L';':
            case L'<':
            case L'>':
            case L'(':
            case L')':
            case L'!':
            case L'#':
                return true;
            default:
                break;
        }
    }
    return false;
}

struct ShellToken {
    std::size_t begin_u16 = 0;
    std::size_t end_u16 = 0;
    std::size_t begin_cp = 0;
    std::size_t end_cp = 0;
    std::wstring raw;
    std::wstring decoded;
    bool simple = true;
};

void AppendNextCodepoint(std::wstring_view text, std::size_t* position,
                         std::wstring* out) {
    const std::size_t index = *position;
    if (index >= text.size()) {
        return;
    }
    out->push_back(text[index]);
    if (IsHighSurrogateWide(text[index]) && index + 1 < text.size() &&
        IsLowSurrogateWide(text[index + 1])) {
        out->push_back(text[index + 1]);
        *position = index + 2;
    } else {
        *position = index + 1;
    }
}

bool TokenizeArguments(std::wstring_view line, std::size_t start_u16,
                       std::vector<ShellToken>* tokens) {
    tokens->clear();
    std::size_t pos = start_u16;
    while (pos < line.size()) {
        while (pos < line.size() && IsLineSpace(line[pos])) {
            ++pos;
        }
        if (pos >= line.size()) {
            break;
        }
        ShellToken token;
        token.begin_u16 = pos;
        token.begin_cp = CodepointIndexForUtf16Offset(line, pos);
        wchar_t quote = 0;
        while (pos < line.size()) {
            const wchar_t value = line[pos];
            if (quote == 0) {
                if (IsLineSpace(value)) {
                    break;
                }
                if (value == L'\'' || value == L'"') {
                    token.simple = false;
                    quote = value;
                    ++pos;
                    continue;
                }
                if (value == L'\\') {
                    token.simple = false;
                    ++pos;
                    if (pos >= line.size()) {
                        return false;
                    }
                    AppendNextCodepoint(line, &pos, &token.decoded);
                    continue;
                }
                AppendNextCodepoint(line, &pos, &token.decoded);
            } else if (quote == L'\'') {
                if (value == L'\'') {
                    quote = 0;
                    ++pos;
                } else {
                    AppendNextCodepoint(line, &pos, &token.decoded);
                }
            } else {
                if (value == L'"') {
                    quote = 0;
                    ++pos;
                } else if (value == L'\\') {
                    ++pos;
                    if (pos >= line.size()) {
                        return false;
                    }
                    // POSIX double quotes: '\' escapes only $, `, ", \ and
                    // newline; before other characters the '\' is literal.
                    const wchar_t next = line[pos];
                    if (next == L'\n') {
                        ++pos;  // Line continuation removes both chars.
                    } else if (next == L'$' || next == L'`' || next == L'"' ||
                               next == L'\\') {
                        AppendNextCodepoint(line, &pos, &token.decoded);
                    } else {
                        token.decoded.push_back(L'\\');
                    }
                } else {
                    AppendNextCodepoint(line, &pos, &token.decoded);
                }
            }
        }
        if (quote != 0) {
            return false;
        }
        token.end_u16 = pos;
        token.end_cp = CodepointIndexForUtf16Offset(line, pos);
        token.raw = std::wstring(line.substr(
            token.begin_u16, token.end_u16 - token.begin_u16));
        tokens->push_back(std::move(token));
    }
    return true;
}

std::wstring DecodeTokenRawPrefix(std::wstring_view raw,
                                  std::size_t raw_codepoint_limit) {
    std::wstring out;
    std::size_t pos = 0;
    std::size_t count = 0;
    wchar_t quote = 0;
    while (pos < raw.size() && count < raw_codepoint_limit) {
        const wchar_t value = raw[pos];
        if (quote == 0) {
            if (value == L'\'' || value == L'"') {
                quote = value;
                ++pos;
                ++count;
            } else if (value == L'\\') {
                ++pos;
                ++count;
                if (pos >= raw.size() || count >= raw_codepoint_limit) {
                    break;
                }
                AppendNextCodepoint(raw, &pos, &out);
                ++count;
            } else {
                AppendNextCodepoint(raw, &pos, &out);
                ++count;
            }
        } else if (quote == L'\'') {
            if (value == L'\'') {
                quote = 0;
                ++pos;
            } else {
                AppendNextCodepoint(raw, &pos, &out);
            }
            ++count;
        } else {
            if (value == L'"') {
                quote = 0;
                ++pos;
                ++count;
            } else if (value == L'\\') {
                ++pos;
                ++count;
                if (pos >= raw.size() || count >= raw_codepoint_limit) {
                    break;
                }
                const wchar_t next = raw[pos];
                if (next == L'\n') {
                    ++pos;
                    ++count;
                    continue;
                }
                if (next == L'$' || next == L'`' || next == L'"' ||
                    next == L'\\') {
                    AppendNextCodepoint(raw, &pos, &out);
                    ++count;
                } else {
                    // Keep literal '\' and leave `next` for next iteration.
                    out.push_back(L'\\');
                }
            } else {
                AppendNextCodepoint(raw, &pos, &out);
                ++count;
            }
        }
    }
    return out;
}

bool ValidateDecodedPathQuery(std::wstring_view arg) {
    if (arg.empty()) {
        return true;
    }
    for (std::size_t index = 0; index < arg.size(); ++index) {
        const wchar_t value = arg[index];
        if (IsControlWide(value)) {
            return false;
        }
        if (value == L'~') {
            if (index != 0 || arg.size() < 2 || arg[1] != L'/') {
                return false;
            }
        }
    }
    return true;
}

std::wstring FormatDecodedDirectoryPrefix(std::wstring_view directory) {
    if (directory.empty()) {
        return {};
    }
    std::wstring out;
    std::size_t pos = 0;
    if (directory.front() == L'/') {
        out.push_back(L'/');
        pos = 1;
    }
    bool first = true;
    while (pos < directory.size()) {
        const std::size_t slash = directory.find(L'/', pos);
        const std::size_t end =
            slash == std::wstring_view::npos ? directory.size() : slash;
        const std::wstring_view segment = directory.substr(pos, end - pos);
        if (!segment.empty()) {
            if (segment == L"." || segment == L".." ||
                (first && directory.front() != L'/' && segment == L"~")) {
                out.append(segment);
            } else {
                out.append(QuotePosixSegment(segment));
            }
            out.push_back(L'/');
        }
        first = false;
        if (slash == std::wstring_view::npos) {
            break;
        }
        pos = slash + 1;
    }
    if (out.empty() && directory.front() == L'/') {
        out.push_back(L'/');
    }
    return out;
}

bool IsAsciiAlphaNumeric(wchar_t value) noexcept {
    return (value >= L'0' && value <= L'9') ||
           (value >= L'A' && value <= L'Z') ||
           (value >= L'a' && value <= L'z');
}

bool IsDisallowedPathAscii(wchar_t value) noexcept {
    switch (static_cast<unsigned int>(value)) {
        case 0x20:  // space
        case 0x22:  // "
        case 0x24:  // $
        case 0x26:  // &
        case 0x27:  // '
        case 0x28:  // (
        case 0x29:  // )
        case 0x2A:  // *
        case 0x3B:  // ;
        case 0x3C:  // <
        case 0x3E:  // >
        case 0x3F:  // ?
        case 0x5B:  // [
        case 0x5C:  // backslash
        case 0x5D:  // ]
        case 0x60:  // `
        case 0x7B:  // {
        case 0x7C:  // |
        case 0x7D:  // }
        case 0x21:  // !
        case 0x23:  // #
            return true;
        default:
            return false;
    }
}

bool IsValidPathChar(wchar_t value) noexcept {
    if (IsControlWide(value)) {
        return false;
    }
    if (value < 0x80) {
        return !IsDisallowedPathAscii(value) && !IsLineSpace(value);
    }
    return true;
}

bool HasControl(std::wstring_view text) noexcept {
    for (const wchar_t value : text) {
        if (IsControlWide(value)) {
            return true;
        }
    }
    return false;
}


bool NormalizeAbsolutePath(std::wstring_view path, std::wstring* out) {
    if (path.empty() || path.front() != L'/') {
        return false;
    }
    std::vector<std::wstring> segments;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = path.find(L'/', start);
        const std::size_t length =
            (end == std::wstring_view::npos ? path.size() : end) - start;
        if (length > 0) {
            const std::wstring_view part = path.substr(start, length);
            if (part != L".") {
                if (part == L"..") {
                    if (!segments.empty()) {
                        segments.pop_back();
                    }
                } else {
                    segments.emplace_back(part);
                }
            }
        }
        if (end == std::wstring_view::npos) {
            break;
        }
        start = end + 1;
    }
    std::wstring normalized = L"/";
    for (std::size_t index = 0; index < segments.size(); ++index) {
        if (index != 0) {
            normalized.push_back(L'/');
        }
        normalized.append(segments[index]);
    }
    *out = std::move(normalized);
    return true;
}

std::wstring NormalizeRelativePath(std::wstring_view path) {
    std::vector<std::wstring> segments;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = path.find(L'/', start);
        const std::size_t length =
            (end == std::wstring_view::npos ? path.size() : end) - start;
        if (length > 0) {
            const std::wstring_view part = path.substr(start, length);
            if (part != L".") {
                if (part == L"..") {
                    if (!segments.empty() && segments.back() != L"..") {
                        segments.pop_back();
                    } else {
                        segments.emplace_back(part);
                    }
                } else {
                    segments.emplace_back(part);
                }
            }
        }
        if (end == std::wstring_view::npos) {
            break;
        }
        start = end + 1;
    }
    std::wstring normalized;
    for (std::size_t index = 0; index < segments.size(); ++index) {
        if (index != 0) {
            normalized.push_back(L'/');
        }
        normalized.append(segments[index]);
    }
    return normalized;
}

bool NormalizeCwd(std::wstring_view cwd, std::wstring* out) {
    if (cwd.empty() || cwd.front() != L'/' || HasControl(cwd)) {
        return false;
    }
    return NormalizeAbsolutePath(cwd, out);
}

bool ValidateCdArgument(std::wstring_view arg) {
    if (arg.empty()) {
        return true;
    }
    if (arg.front() == L'-') {
        return false;
    }
    if (arg == L"~") {
        return false;
    }
    for (std::size_t index = 0; index < arg.size(); ++index) {
        const wchar_t value = arg[index];
        if (!IsValidPathChar(value)) {
            return false;
        }
        if (value == L'~') {
            if (index != 0 || arg.size() < 2 || arg[1] != L'/') {
                return false;
            }
        }
    }
    return true;
}

bool DecodeStrictUtf8(std::string_view bytes, std::wstring* out) {
    std::wstring decoded;
    decoded.reserve(bytes.size());
    std::size_t index = 0;
    while (index < bytes.size()) {
        const auto first = static_cast<unsigned char>(bytes[index]);
        std::uint32_t codepoint = 0;
        std::size_t extra = 0;
        if (first < 0x80) {
            codepoint = first;
        } else if (first >= 0xC2 && first <= 0xDF) {
            codepoint = first & 0x1Fu;
            extra = 1;
        } else if (first >= 0xE0 && first <= 0xEF) {
            codepoint = first & 0x0Fu;
            extra = 2;
        } else if (first >= 0xF0 && first <= 0xF4) {
            codepoint = first & 0x07u;
            extra = 3;
        } else {
            return false;
        }
        if (index + extra >= bytes.size()) {
            return false;
        }
        for (std::size_t i = 1; i <= extra; ++i) {
            const auto next = static_cast<unsigned char>(bytes[index + i]);
            if ((next & 0xC0u) != 0x80u) {
                return false;
            }
            codepoint = (codepoint << 6) | (next & 0x3Fu);
        }
        if (extra == 2) {
            if (codepoint < 0x800 ||
                (codepoint >= 0xD800 && codepoint <= 0xDFFF)) {
                return false;
            }
        } else if (extra == 3) {
            if (codepoint < 0x10000 || codepoint > 0x10FFFF) {
                return false;
            }
        }
        if (codepoint <= 0xFFFF) {
            decoded.push_back(static_cast<wchar_t>(codepoint));
        } else {
            const std::uint32_t adjusted = codepoint - 0x10000;
            decoded.push_back(
                static_cast<wchar_t>(0xD800 + (adjusted >> 10)));
            decoded.push_back(
                static_cast<wchar_t>(0xDC00 + (adjusted & 0x3FF)));
        }
        index += extra + 1;
    }
    *out = std::move(decoded);
    return true;
}

bool WideUtf8ByteLength(std::wstring_view text, std::size_t* length) {
    std::size_t total = 0;
    for (std::size_t index = 0; index < text.size(); ++index) {
        const wchar_t value = text[index];
        if (value >= 0xD800 && value <= 0xDBFF) {
            if (index + 1 >= text.size() || text[index + 1] < 0xDC00 ||
                text[index + 1] > 0xDFFF) {
                return false;
            }
            total += 4;
            ++index;
        } else if (value >= 0xDC00 && value <= 0xDFFF) {
            return false;
        } else if (value < 0x80) {
            total += 1;
        } else if (value < 0x800) {
            total += 2;
        } else {
            total += 3;
        }
    }
    *length = total;
    return true;
}

bool IsValidDirectoryName(std::wstring_view name) {
    if (name.empty() || name == L"." || name == L"..") {
        return false;
    }
    if (name.find(L'/') != std::wstring_view::npos || HasControl(name)) {
        return false;
    }
    std::size_t bytes = 0;
    return WideUtf8ByteLength(name, &bytes) &&
           bytes <= kCdPredictionMaxNameBytes;
}

struct PathCommandSpec {
    std::wstring_view name;
    bool allow_files;
    bool multi_path;
    std::size_t leading_non_path_args;
};

const PathCommandSpec* LookupPathCommand(std::wstring_view name) noexcept {
    static constexpr PathCommandSpec kCommands[] = {
        {L"cd", false, false, 0},      {L"pushd", false, false, 0},
        {L"ls", true, false, 0},       {L"cat", true, false, 0},
        {L"less", true, false, 0},     {L"more", true, false, 0},
        {L"head", true, false, 0},     {L"tail", true, false, 0},
        {L"vi", true, false, 0},       {L"vim", true, false, 0},
        {L"nano", true, false, 0},     {L"stat", true, false, 0},
        {L"cp", true, true, 0},        {L"mv", true, true, 0},
        {L"rm", true, true, 0},        {L"ln", true, true, 0},
        {L"touch", true, true, 0},     {L"chmod", true, true, 1},
        {L"chown", true, true, 1},     {L"chgrp", true, true, 1},
    };
    for (const PathCommandSpec& spec : kCommands) {
        if (name == spec.name) {
            return &spec;
        }
    }
    return nullptr;
}

// Parses a line whose first token is exactly `command` followed by whitespace,
// returning the raw argument after skipping spaces/tabs.
bool SplitPathCommandLine(std::wstring_view line,
                          std::wstring_view command,
                          std::wstring_view* arg_out) noexcept {
    std::size_t begin = 0;
    while (begin < line.size() && IsLineSpace(line[begin])) {
        ++begin;
    }
    const std::wstring_view trimmed = line.substr(begin);
    if (trimmed.size() <= command.size() ||
        trimmed.compare(0, command.size(), command) != 0 ||
        !IsLineSpace(trimmed[command.size()])) {
        return false;
    }
    std::size_t pos = command.size() + 1;
    while (pos < trimmed.size() && IsLineSpace(trimmed[pos])) {
        ++pos;
    }
    if (arg_out != nullptr) {
        *arg_out = trimmed.substr(pos);
    }
    return true;
}

bool NeedsPosixQuote(std::wstring_view segment) {
    if (segment.empty()) {
        return true;
    }
    const wchar_t first = segment.front();
    if (first == L'~' || first == L'#' || first == L'!') {
        return true;
    }
    for (const wchar_t value : segment) {
        if (IsControlWide(value)) {
            return true;
        }
        if (value >= 0x80) {
            continue;
        }
        if (IsAsciiAlphaNumeric(value)) {
            continue;
        }
        switch (value) {
            case L'_':
            case L'.':
            case L'+':
            case L'-':
            case L'@':
            case L',':
            case L':':
            case L'%':
                continue;
            default:
                return true;
        }
    }
    return false;
}

std::wstring QuotePosixSegment(std::wstring_view segment) {
    if (!NeedsPosixQuote(segment)) {
        return std::wstring(segment);
    }
    std::wstring quoted;
    quoted.reserve(segment.size() + 2);
    quoted.push_back(L'\'');
    for (const wchar_t value : segment) {
        if (value == L'\'') {
            quoted.append(L"'\\''");
        } else {
            quoted.push_back(value);
        }
    }
    quoted.push_back(L'\'');
    return quoted;
}

bool FormatPathTokenReplacement(const CdPathParseResult& parse,
                                std::wstring_view entry_name,
                                bool is_directory,
                                std::wstring* replacement) {
    if (replacement == nullptr) {
        return false;
    }
    replacement->clear();
    if (!parse.active || parse.root == CdPathRoot::kNone ||
        parse.command.empty() || !IsValidDirectoryName(entry_name)) {
        return false;
    }
    try {
        const std::wstring quoted = QuotePosixSegment(entry_name);
        std::wstring expression;
        // Contract §5.2: only a top-level token starting with '-' needs ./
        // (directory_part empty, candidate basename begins with '-').
        if (parse.directory_part.empty() && entry_name.front() == L'-') {
            expression = L"./";
        }
        expression.append(parse.directory_part);
        expression.append(quoted);
        if (is_directory) {
            expression.push_back(L'/');
        }
        *replacement = std::move(expression);
        return true;
    } catch (...) {
        replacement->clear();
        return false;
    }
}

bool ParseHistoryPathForCommand(std::wstring_view command,
                                std::wstring_view command_name,
                                std::wstring* path_out) {
    if (HasControl(command)) {
        return false;
    }
    std::wstring_view tail;
    if (!SplitPathCommandLine(command, command_name, &tail)) {
        return false;
    }
    if (tail.empty() || tail.front() == L'-') {
        return false;
    }
    if (tail.front() == L'\'' || tail.front() == L'"') {
        const wchar_t quote = tail.front();
        if (tail.size() < 3 || tail.back() != quote) {
            return false;
        }
        const std::wstring_view inner =
            tail.substr(1, tail.size() - 2);
        if (inner.empty()) {
            return false;
        }
        for (const wchar_t value : inner) {
            if (IsControlWide(value) || value == L'\'' || value == L'"' ||
                value == L'\\' || value == L'$' || value == 0x60 ||
                value == L';' || value == L'|' || value == L'&' ||
                value == L'<' || value == L'>' || value == L'(' ||
                value == L')' || value == L'{' || value == L'}' ||
                value == L'[' || value == L']' || value == L'*' ||
                value == L'?' || value == L'!' || value == L'#') {
                return false;
            }
        }
        *path_out = std::wstring(inner);
        return true;
    }
    for (const wchar_t value : tail) {
        if (!IsValidPathChar(value)) {
            return false;
        }
    }
    *path_out = std::wstring(tail);
    return true;
}

// History entries for multi-path commands are accepted only when every
// argument is a simple unquoted token: leading non-path arguments (mode/owner)
// must be valid, leading '-' options and shell metacharacters are rejected.
bool ParseMultiPathHistory(std::wstring_view command,
                           std::wstring_view command_name,
                           std::size_t leading_non_path_args,
                           std::vector<std::wstring>* path_args) {
    path_args->clear();
    if (HasControl(command)) {
        return false;
    }
    std::wstring_view tail;
    if (!SplitPathCommandLine(command, command_name, &tail) ||
        tail.empty()) {
        return false;
    }
    std::vector<std::wstring_view> tokens;
    std::size_t pos = 0;
    while (pos < tail.size()) {
        while (pos < tail.size() && IsLineSpace(tail[pos])) {
            ++pos;
        }
        if (pos >= tail.size()) {
            break;
        }
        const std::size_t start = pos;
        while (pos < tail.size() && !IsLineSpace(tail[pos])) {
            ++pos;
        }
        tokens.push_back(tail.substr(start, pos - start));
    }
    if (tokens.size() <= leading_non_path_args) {
        return false;
    }
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const std::wstring_view token = tokens[index];
        if (token.empty() || token.front() == L'-') {
            return false;
        }
        if (index < leading_non_path_args) {
            for (const wchar_t value : token) {
                if (!IsValidPathChar(value)) {
                    return false;
                }
            }
            continue;
        }
        if (!ValidateCdArgument(token)) {
            return false;
        }
        path_args->emplace_back(token);
    }
    return !path_args->empty();
}

bool LastPathSegmentName(std::wstring_view path, std::wstring* last_out) {
    bool found = false;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = path.find(L'/', start);
        const std::size_t length =
            (end == std::wstring_view::npos ? path.size() : end) - start;
        if (length > 0) {
            const std::wstring_view part = path.substr(start, length);
            if (part != L"." && part != L".." && part != L"~") {
                *last_out = std::wstring(part);
                found = true;
            }
        }
        if (end == std::wstring_view::npos) {
            break;
        }
        start = end + 1;
    }
    return found;
}

bool ParseCdHistoryPath(std::wstring_view command, std::wstring* path_out) {
    return ParseHistoryPathForCommand(command, L"cd", path_out);
}

void CollectPathSegmentNames(std::wstring_view path,
                             std::unordered_set<std::wstring>* names) {
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = path.find(L'/', start);
        const std::size_t length =
            (end == std::wstring_view::npos ? path.size() : end) - start;
        if (length > 0) {
            const std::wstring_view part = path.substr(start, length);
            if (part != L"." && part != L".." && part != L"~") {
                names->emplace(part);
            }
        }
        if (end == std::wstring_view::npos) {
            break;
        }
        start = end + 1;
    }
}

bool ExtractHistoryLastSegment(std::wstring_view command,
                               std::wstring_view command_name,
                               std::wstring* last_out) {
    const PathCommandSpec* spec = LookupPathCommand(command_name);
    if (spec != nullptr && spec->multi_path) {
        std::vector<std::wstring> args;
        if (!ParseMultiPathHistory(command, command_name,
                                   spec->leading_non_path_args, &args)) {
            return false;
        }
        return LastPathSegmentName(args.back(), last_out);
    }
    std::wstring path;
    if (!ParseHistoryPathForCommand(command, command_name, &path)) {
        return false;
    }
    return LastPathSegmentName(path, last_out);
}

bool ExtractCdLastSegment(std::wstring_view command, std::wstring* last_out) {
    return ExtractHistoryLastSegment(command, L"cd", last_out);
}

std::vector<CdSuggestionItem> BuildPathSuggestionItemsImpl(
    const CdPathParseResult& parse,
    const std::vector<CdPathEntry>& entries,
    const std::unordered_set<std::wstring>& history_path_names,
    const std::vector<std::wstring>& history_matches) {
    std::vector<CdSuggestionItem> items;
    std::unordered_set<std::wstring> displayed_names;
    if (parse.active) {
        std::vector<CdPathEntry> listed;
        std::unordered_set<std::wstring> seen_listed;
        for (const CdPathEntry& entry : entries) {
            if (!parse.allow_files && !entry.is_directory) {
                continue;
            }
            // Contract §5.2: hidden entries are listed only when the query
            // basename itself starts with '.'.
            if (!entry.name.empty() && entry.name.front() == L'.' &&
                (parse.prefix.empty() || parse.prefix.front() != L'.')) {
                continue;
            }
            if (!IsValidDirectoryName(entry.name) ||
                entry.name.size() < parse.prefix.size() ||
                entry.name.compare(0, parse.prefix.size(), parse.prefix) != 0) {
                continue;
            }
            if (seen_listed.insert(entry.name).second) {
                listed.push_back(entry);
            }
        }
        std::sort(listed.begin(), listed.end(),
                  [](const CdPathEntry& left, const CdPathEntry& right) {
                      if (left.name != right.name) {
                          return left.name < right.name;
                      }
                      return left.is_directory && !right.is_directory;
                  });
        std::vector<CdPathEntry> history_group;
        std::vector<CdPathEntry> other_group;
        for (const CdPathEntry& entry : listed) {
            if (history_path_names.find(entry.name) !=
                history_path_names.end()) {
                history_group.push_back(entry);
            } else {
                other_group.push_back(entry);
            }
        }
        auto append_entry = [&](const CdPathEntry& entry, bool in_history) {
            if (items.size() >= kCdPredictionMaxItems) {
                return;
            }
            std::wstring replacement;
            if (!FormatPathTokenReplacement(parse, entry.name,
                                            entry.is_directory,
                                            &replacement)) {
                return;
            }
            const std::wstring prefix =
                parse.command_prefix.empty()
                    ? parse.command + L" "
                    : parse.command_prefix;
            std::wstring fill = prefix + replacement;
            std::wstring display = fill;
            if (entry.is_directory && !display.empty() &&
                display.back() == L'/') {
                display.pop_back();
            }
            items.push_back(CdSuggestionItem{
                entry.is_directory ? CdSuggestionKind::kDirectory
                                   : CdSuggestionKind::kFile,
                std::move(display),
                std::move(fill),
                in_history,
                std::move(replacement),
            });
            displayed_names.insert(entry.name);
        };
        for (const CdPathEntry& entry : history_group) {
            append_entry(entry, true);
        }
        for (const CdPathEntry& entry : other_group) {
            append_entry(entry, false);
        }
    }

    const std::wstring_view history_command =
        parse.command.empty() ? std::wstring_view(L"cd")
                              : std::wstring_view(parse.command);
    std::unordered_set<std::wstring> seen_history;
    for (const std::wstring& command : history_matches) {
        if (items.size() >= kCdPredictionMaxItems) {
            break;
        }
        if (command.empty() || !seen_history.insert(command).second) {
            continue;
        }
        std::wstring last;
        if (ExtractHistoryLastSegment(command, history_command, &last) &&
            displayed_names.find(last) != displayed_names.end()) {
            continue;
        }
        items.push_back(CdSuggestionItem{
            CdSuggestionKind::kHistoryCommand,
            command,
            command,
            false,
            {},
        });
    }
    return items;
}

}  // namespace

CdPathParseResult ParseCdPathPredictionLine(
    std::wstring_view line,
    std::wstring_view current_directory,
    std::size_t cursor_codepoint_index) {
    CdPathParseResult result;
    try {
        std::wstring cwd;
        if (!NormalizeCwd(current_directory, &cwd)) {
            return result;
        }
        if (line.empty() || HasUnsupportedShellSyntax(line)) {
            return result;
        }
        std::size_t command_begin = 0;
        while (command_begin < line.size() &&
               IsLineSpace(line[command_begin])) {
            ++command_begin;
        }
        if (command_begin >= line.size()) {
            return result;
        }
        std::size_t command_end = command_begin;
        while (command_end < line.size() &&
               !IsLineSpace(line[command_end])) {
            ++command_end;
        }
        // A bare command with no following whitespace is not a completion
        // context; the user has not started arguments yet.
        if (command_end >= line.size()) {
            return result;
        }
        const PathCommandSpec* spec = LookupPathCommand(
            line.substr(command_begin, command_end - command_begin));
        if (spec == nullptr) {
            return result;
        }
        result.command = std::wstring(spec->name);
        result.allow_files = spec->allow_files;

        std::vector<ShellToken> tokens;
        if (!TokenizeArguments(line, command_end, &tokens)) {
            return result;
        }
        const std::size_t total_codepoints = CodepointCountWide(line);
        std::size_t cursor = cursor_codepoint_index;
        if (cursor == static_cast<std::size_t>(-1) ||
            cursor > total_codepoints) {
            cursor = total_codepoints;
        }

        std::size_t current_index = tokens.size();
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (tokens[index].begin_cp <= cursor &&
                cursor <= tokens[index].end_cp) {
                current_index = index;
                break;
            }
        }
        ShellToken synthetic_token;
        const ShellToken* current = nullptr;
        if (current_index < tokens.size()) {
            current = &tokens[current_index];
        } else {
            const std::size_t cursor_u16 =
                Utf16OffsetForCodepointWide(line, cursor);
            bool trailing_whitespace = cursor_u16 > command_end;
            if (trailing_whitespace) {
                for (std::size_t pos = cursor_u16; pos < line.size(); ++pos) {
                    if (!IsLineSpace(line[pos])) {
                        trailing_whitespace = false;
                        break;
                    }
                }
            }
            if (!trailing_whitespace) {
                return result;
            }
            synthetic_token.begin_u16 = cursor_u16;
            synthetic_token.end_u16 = cursor_u16;
            synthetic_token.begin_cp = cursor;
            synthetic_token.end_cp = cursor;
            synthetic_token.simple = true;
            current_index = tokens.size();
            current = &synthetic_token;
        }

        // Options never produce path candidates; later normal arguments still
        // can. Option detection uses the decoded token so quoted "-x" is also
        // treated conservatively as an option.
        if (!current->decoded.empty() && current->decoded.front() == L'-') {
            return result;
        }

        std::size_t leading_non_path_remaining =
            spec->leading_non_path_args;
        std::size_t prior_path_arguments = 0;
        for (std::size_t index = 0; index < current_index; ++index) {
            const ShellToken& token = tokens[index];
            if (!token.decoded.empty() && token.decoded.front() == L'-') {
                continue;
            }
            if (leading_non_path_remaining > 0) {
                if (token.decoded.empty() ||
                    !ValidateDecodedPathQuery(token.decoded)) {
                    return result;
                }
                --leading_non_path_remaining;
                continue;
            }
            if (token.decoded.empty() ||
                !ValidateDecodedPathQuery(token.decoded)) {
                return result;
            }
            ++prior_path_arguments;
        }
        // The current token is still the chmod/chown/chgrp mode/owner.
        if (leading_non_path_remaining > 0) {
            return result;
        }
        // Keep the existing single-path limit for cd/pushd/read-only tools.
        if (!spec->multi_path && prior_path_arguments > 0) {
            return result;
        }

        std::wstring decoded_prefix;
        if (current_index < tokens.size()) {
            std::size_t raw_codepoint_limit =
                cursor >= current->begin_cp ? cursor - current->begin_cp : 0;
            const std::size_t raw_codepoints =
                CodepointCountWide(current->raw);
            if (raw_codepoint_limit > raw_codepoints) {
                raw_codepoint_limit = raw_codepoints;
            }
            decoded_prefix =
                DecodeTokenRawPrefix(current->raw, raw_codepoint_limit);
        }
        if (!ValidateDecodedPathQuery(decoded_prefix)) {
            return result;
        }

        result.token_begin = current->begin_cp;
        result.token_end = current->end_cp;
        result.replacement_query = decoded_prefix;
        result.command_prefix = std::wstring(
            line.substr(0, current->begin_u16));

        if (decoded_prefix.empty()) {
            result.active = true;
            result.root = CdPathRoot::kCwd;
            result.query_directory = cwd;
            return result;
        }

        const std::size_t slash = decoded_prefix.rfind(L'/');
        const std::wstring_view directory_dec =
            slash == std::wstring::npos
                ? std::wstring_view{}
                : std::wstring_view(decoded_prefix).substr(0, slash + 1);
        result.prefix = slash == std::wstring::npos
                            ? decoded_prefix
                            : decoded_prefix.substr(slash + 1);

        const std::size_t cursor_u16 =
            Utf16OffsetForCodepointWide(line, cursor);
        if (current->simple && cursor_u16 >= current->begin_u16 &&
            cursor_u16 <= current->end_u16) {
            // Preserve repeated slashes, "./", "../" and "~/" exactly as typed.
            const std::wstring_view raw_prefix = line.substr(
                current->begin_u16, cursor_u16 - current->begin_u16);
            const std::size_t raw_slash = raw_prefix.rfind(L'/');
            if (raw_slash != std::wstring_view::npos) {
                result.directory_part = std::wstring(
                    raw_prefix.substr(0, raw_slash + 1));
            }
        } else if (!directory_dec.empty()) {
            result.directory_part =
                FormatDecodedDirectoryPrefix(directory_dec);
        }

        if (decoded_prefix.front() == L'/') {
            std::wstring directory(directory_dec);
            if (!NormalizeAbsolutePath(directory, &result.query_directory)) {
                return CdPathParseResult{};
            }
            result.active = true;
            result.root = CdPathRoot::kAbsolute;
            return result;
        }

        if (decoded_prefix.size() >= 2 && decoded_prefix[0] == L'~' &&
            decoded_prefix[1] == L'/') {
            std::wstring relative;
            if (directory_dec.size() >= 2) {
                relative = std::wstring(directory_dec.substr(2));
            }
            result.active = true;
            result.root = CdPathRoot::kHome;
            result.query_directory = NormalizeRelativePath(relative);
            return result;
        }

        if (!directory_dec.empty()) {
            if (!NormalizeAbsolutePath(cwd + L"/" +
                                           std::wstring(directory_dec),
                                       &result.query_directory)) {
                return CdPathParseResult{};
            }
        } else {
            result.query_directory = cwd;
        }
        result.active = true;
        result.root = CdPathRoot::kCwd;
        return result;
    } catch (...) {
        return CdPathParseResult{};
    }
}

std::wstring CdPredictionDirectoryKey(const CdPathParseResult& parse) {
    try {
        switch (parse.root) {
            case CdPathRoot::kCwd:
                return L"cwd:" + parse.query_directory;
            case CdPathRoot::kHome:
                return L"home:" + parse.query_directory;
            case CdPathRoot::kAbsolute:
                return L"abs:" + parse.query_directory;
            case CdPathRoot::kNone:
                break;
        }
    } catch (...) {
    }
    return {};
}

std::vector<CdPathEntry> ParsePathListing(std::string_view raw) {
    std::vector<CdPathEntry> entries;
    try {
        std::unordered_set<std::wstring> seen_names;
        std::size_t start = 0;
        while (start <= raw.size()) {
            const std::size_t end = raw.find('\n', start);
            std::string_view line = raw.substr(
                start,
                (end == std::string_view::npos ? raw.size() : end) - start);
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1);
            }
            if (!line.empty()) {
                bool is_directory = false;
                if (line.back() == '/') {
                    line.remove_suffix(1);
                    is_directory = true;
                }
                if (!line.empty() &&
                    line.size() <= kCdPredictionMaxNameBytes &&
                    line.find('/') == std::string_view::npos) {
                    std::wstring name;
                    if (DecodeStrictUtf8(line, &name) &&
                        IsValidDirectoryName(name) &&
                        seen_names.insert(name).second) {
                        entries.push_back(
                            CdPathEntry{std::move(name), is_directory});
                    }
                }
            }
            if (end == std::string_view::npos) {
                break;
            }
            start = end + 1;
        }
        std::sort(entries.begin(), entries.end(),
                  [](const CdPathEntry& left, const CdPathEntry& right) {
                      if (left.name != right.name) {
                          return left.name < right.name;
                      }
                      return left.is_directory && !right.is_directory;
                  });
        if (entries.size() > kCdPredictionMaxEntries) {
            entries.resize(kCdPredictionMaxEntries);
        }
    } catch (...) {
        entries.clear();
    }
    return entries;
}

std::vector<std::wstring> ParseCdDirectoryListing(std::string_view raw) {
    std::vector<std::wstring> directories;
    try {
        const std::vector<CdPathEntry> entries = ParsePathListing(raw);
        for (const CdPathEntry& entry : entries) {
            if (entry.is_directory) {
                directories.push_back(entry.name);
            }
        }
    } catch (...) {
        directories.clear();
    }
    return directories;
}

std::unordered_set<std::wstring> ExtractHistoryDirectoryNames(
    const std::vector<std::wstring>& history_entries) {
    std::unordered_set<std::wstring> names;
    try {
        for (const std::wstring& command : history_entries) {
            std::wstring path;
            if (!ParseCdHistoryPath(command, &path)) {
                continue;
            }
            CollectPathSegmentNames(path, &names);
        }
    } catch (...) {
        names.clear();
    }
    return names;
}

std::unordered_set<std::wstring> ExtractHistoryPathNames(
    const std::vector<std::wstring>& history_entries,
    std::wstring_view command) {
    if (command.empty() || command == L"cd") {
        return ExtractHistoryDirectoryNames(history_entries);
    }
    std::unordered_set<std::wstring> names;
    try {
        const PathCommandSpec* spec = LookupPathCommand(command);
        for (const std::wstring& entry : history_entries) {
            if (spec != nullptr && spec->multi_path) {
                std::vector<std::wstring> args;
                if (!ParseMultiPathHistory(
                        entry, command, spec->leading_non_path_args,
                        &args)) {
                    continue;
                }
                for (const std::wstring& arg : args) {
                    CollectPathSegmentNames(arg, &names);
                }
                continue;
            }
            std::wstring path;
            if (!ParseHistoryPathForCommand(entry, command, &path)) {
                continue;
            }
            CollectPathSegmentNames(path, &names);
        }
    } catch (...) {
        names.clear();
    }
    return names;
}

bool FormatPathFillCommand(const CdPathParseResult& parse,
                           std::wstring_view entry_name,
                           bool is_directory,
                           std::wstring* fill_command) {
    if (fill_command == nullptr) {
        return false;
    }
    fill_command->clear();
    try {
        std::wstring replacement;
        if (!FormatPathTokenReplacement(parse, entry_name, is_directory,
                                        &replacement)) {
            return false;
        }
        const std::wstring prefix =
            parse.command_prefix.empty()
                ? parse.command + L" "
                : parse.command_prefix;
        *fill_command = prefix + replacement;
        return true;
    } catch (...) {
        fill_command->clear();
        return false;
    }
}

bool FormatCdDirectoryFillCommand(const CdPathParseResult& parse,
                                  std::wstring_view directory_name,
                                  std::wstring* fill_command) {
    CdPathParseResult cd_parse = parse;
    cd_parse.command = L"cd";
    cd_parse.command_prefix = L"cd ";
    return FormatPathFillCommand(cd_parse, directory_name, true,
                                 fill_command);
}

std::vector<CdSuggestionItem> BuildPathSuggestionItems(
    const CdPathParseResult& parse,
    const std::vector<CdPathEntry>& entries,
    const std::unordered_set<std::wstring>& history_path_names,
    const std::vector<std::wstring>& history_matches) {
    try {
        return BuildPathSuggestionItemsImpl(
            parse, entries, history_path_names, history_matches);
    } catch (...) {
        return {};
    }
}

std::vector<CdSuggestionItem> BuildCdSuggestionItems(
    const CdPathParseResult& parse,
    const std::vector<std::wstring>& directory_names,
    const std::unordered_set<std::wstring>& history_directory_names,
    const std::vector<std::wstring>& history_matches) {
    try {
        std::vector<CdPathEntry> entries;
        entries.reserve(directory_names.size());
        for (const std::wstring& name : directory_names) {
            entries.push_back(CdPathEntry{name, true});
        }
        return BuildPathSuggestionItemsImpl(
            parse, entries, history_directory_names, history_matches);
    } catch (...) {
        return {};
    }
}

}  // namespace sutty::app