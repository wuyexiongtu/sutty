#include "shared_history.h"

#include <algorithm>
#include <new>

#include "command_history.h"

namespace sutty::app {
namespace {

#ifdef SUTTY_D2D_TEST_HOOKS
bool g_fail_next_shared_record_for_testing = false;
#endif

bool IsSharedHistorySpace(wchar_t value) noexcept {
    return value == L' ' || value == L'\t' || value == L'\r' ||
           value == L'\n' || value == L'\f' || value == L'\v';
}

std::wstring TrimSharedCommand(std::wstring_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && IsSharedHistorySpace(text[begin])) {
        ++begin;
    }
    while (end > begin && IsSharedHistorySpace(text[end - 1])) {
        --end;
    }
    return std::wstring(text.substr(begin, end - begin));
}

wchar_t LowerAsciiHostChar(wchar_t value) noexcept {
    return value >= L'A' && value <= L'Z'
               ? static_cast<wchar_t>(value - L'A' + L'a')
               : value;
}

}  // namespace

std::wstring SharedHistoryStore::MakeKey(std::wstring_view user,
                                          std::wstring_view host,
                                          std::uint16_t port) {
    std::wstring key;
    key.reserve(user.size() + host.size() + 8);
    key.append(user.data(), user.size());
    key.push_back(L'\n');
    for (const wchar_t value : host) {
        key.push_back(LowerAsciiHostChar(value));
    }
    key.push_back(L'\n');
    key += std::to_wstring(port);
    return key;
}

bool SharedHistoryStore::Record(std::wstring_view user,
                                std::wstring_view host,
                                std::uint16_t port,
                                std::wstring_view command) noexcept {
    try {
        std::wstring key = MakeKey(user, host, port);
        return RecordByKey(key, command);
    } catch (...) {
        // Memory failure keeps the previous snapshot and never reaches input.
        return false;
    }
}

bool SharedHistoryStore::RecordByKey(std::wstring_view key,
                                     std::wstring_view command) noexcept {
    if (key.empty()) {
        return false;
    }
    try {
        std::wstring trimmed = TrimSharedCommand(command);
        if (trimmed.empty() || trimmed.size() > kMaxTrackedCommandLine) {
            return false;
        }
        std::wstring normalized = NormalizeHistorySpaces(trimmed);

        const auto existing = targets_.find(std::wstring(key));
        if (existing == targets_.end()) {
            Snapshot next;
            next.entries.push_back(std::move(trimmed));
            next.normalized.push_back(std::move(normalized));
            next.revision = 1;
#ifdef SUTTY_D2D_TEST_HOOKS
            if (g_fail_next_shared_record_for_testing) {
                g_fail_next_shared_record_for_testing = false;
                throw std::bad_alloc();
            }
#endif
            targets_.emplace(std::wstring(key), std::move(next));
            return true;
        }

        std::vector<std::wstring> next_entries = existing->second.entries;
        std::vector<std::wstring> next_normalized = existing->second.normalized;
        const auto duplicate =
            std::find(next_entries.begin(), next_entries.end(), trimmed);
        if (duplicate != next_entries.end()) {
            const std::size_t index =
                static_cast<std::size_t>(duplicate - next_entries.begin());
            next_entries.erase(next_entries.begin() +
                               static_cast<std::ptrdiff_t>(index));
            if (index < next_normalized.size()) {
                next_normalized.erase(
                    next_normalized.begin() + static_cast<std::ptrdiff_t>(index));
            }
        }
        while (next_entries.size() >= kMaxCommandHistoryRemoteEntries) {
            next_entries.pop_back();
            if (!next_normalized.empty()) {
                next_normalized.pop_back();
            }
        }
        next_entries.insert(next_entries.begin(), std::move(trimmed));
        next_normalized.insert(next_normalized.begin(), std::move(normalized));
        const std::uint64_t next_revision = existing->second.revision + 1;
#ifdef SUTTY_D2D_TEST_HOOKS
        if (g_fail_next_shared_record_for_testing) {
            g_fail_next_shared_record_for_testing = false;
            throw std::bad_alloc();
        }
#endif
        existing->second.entries.swap(next_entries);
        existing->second.normalized.swap(next_normalized);
        existing->second.revision = next_revision;
        return true;
    } catch (...) {
        // Memory failure keeps the previous snapshot and never reaches input.
        return false;
    }
}

const SharedHistoryStore::Snapshot* SharedHistoryStore::Find(
    std::wstring_view user, std::wstring_view host,
    std::uint16_t port) const noexcept {
    try {
        return FindByKey(MakeKey(user, host, port));
    } catch (...) {
        return nullptr;
    }
}

const SharedHistoryStore::Snapshot* SharedHistoryStore::FindByKey(
    std::wstring_view key) const noexcept {
    if (key.empty()) {
        return nullptr;
    }
    try {
        const auto it = targets_.find(std::wstring(key));
        return it != targets_.end() ? &it->second : nullptr;
    } catch (...) {
        return nullptr;
    }
}

std::uint64_t SharedHistoryStore::TargetRevisionByKey(
    std::wstring_view key) const noexcept {
    const Snapshot* snapshot = FindByKey(key);
    return snapshot != nullptr ? snapshot->revision : 0;
}

std::size_t SharedHistoryStore::EntryCount(std::wstring_view user,
                                           std::wstring_view host,
                                           std::uint16_t port) const noexcept {
    const Snapshot* snapshot = Find(user, host, port);
    return snapshot != nullptr ? snapshot->entries.size() : 0;
}

std::size_t SharedHistoryStore::EntryCountByKey(
    std::wstring_view key) const noexcept {
    const Snapshot* snapshot = FindByKey(key);
    return snapshot != nullptr ? snapshot->entries.size() : 0;
}

void SharedHistoryStore::Clear() noexcept {
    targets_.clear();
}

#ifdef SUTTY_D2D_TEST_HOOKS
void FailNextSharedHistoryRecordForTesting() noexcept {
    g_fail_next_shared_record_for_testing = true;
}
#endif

}  // namespace sutty::app