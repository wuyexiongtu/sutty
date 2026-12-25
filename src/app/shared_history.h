#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace sutty::app {

// RC-06-3: process-local shared command history. It lives only in memory for
// the lifetime of its owner (AppWindow in production), never writes files,
// registry, temp directories or logs, and is not destroyed when a pane closes.
// Access is expected on the UI thread only.
class SharedHistoryStore final {
public:
    struct Snapshot {
        // Newest-first, capped at kMaxCommandHistoryRemoteEntries.
        std::vector<std::wstring> entries;
        // Parallel to entries; normalized once when the snapshot changes.
        std::vector<std::wstring> normalized;
        // Bumped on every successful Record for this target.
        std::uint64_t revision = 0;
    };

    SharedHistoryStore() = default;

    // Contract key: user + "\n" + lowercase(host) + "\n" + decimal(port).
    static std::wstring MakeKey(std::wstring_view user,
                                std::wstring_view host,
                                std::uint16_t port);

    // Trims command; ignores empty input and rejects commands longer than
    // kMaxTrackedCommandLine. Existing identical commands move to newest; the
    // per-target list is capped at kMaxCommandHistoryRemoteEntries. Allocation
    // failure leaves the previous snapshot untouched and returns false.
    bool Record(std::wstring_view user, std::wstring_view host,
                std::uint16_t port, std::wstring_view command) noexcept;

    // Same semantics as Record() using a key precomputed by MakeKey().
    bool RecordByKey(std::wstring_view key,
                     std::wstring_view command) noexcept;

    const Snapshot* Find(std::wstring_view user, std::wstring_view host,
                         std::uint16_t port) const noexcept;
    const Snapshot* FindByKey(std::wstring_view key) const noexcept;

    std::uint64_t TargetRevisionByKey(std::wstring_view key) const noexcept;
    std::size_t EntryCount(std::wstring_view user, std::wstring_view host,
                           std::uint16_t port) const noexcept;
    std::size_t EntryCountByKey(std::wstring_view key) const noexcept;

    void Clear() noexcept;

private:
    std::map<std::wstring, Snapshot> targets_;
};

#ifdef SUTTY_D2D_TEST_HOOKS
void FailNextSharedHistoryRecordForTesting() noexcept;
#endif

}  // namespace sutty::app