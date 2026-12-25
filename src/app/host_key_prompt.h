#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "host_key_trust.h"
#include "session.h"

namespace sutty {

// P2-03a-2b: process-memory host-key decision coordinator.
//
// The transport calls Request() from its worker thread. The first request for
// an unknown host:port invokes Poster once; all other requests for the same
// endpoint wait for that prompt. A decision is shared by every waiter.
// Changed keys never prompt and never overwrite the trusted record.
//
// Poster must only marshal the request to the UI (for example, PostMessage),
// then return true. It must not wait for the user. Request() owns the wait and
// returns only after Resolve() or CancelTab()/CancelAll() wakes it.
class HostKeyPromptBroker final {
public:
    using Poster = std::function<bool(std::uint64_t request_id,
                                      std::uint32_t tab_id,
                                      const ssh::HostKeyInfo& host_key)>;

    HostKeyPromptBroker() = default;
    ~HostKeyPromptBroker();

    HostKeyPromptBroker(const HostKeyPromptBroker&) = delete;
    HostKeyPromptBroker& operator=(const HostKeyPromptBroker&) = delete;

    // Returns kAccept for an already trusted key, kChanged for a conflicting
    // key, and otherwise waits for one shared confirmation. Invalid input is
    // rejected without prompting. Exceptions from Poster are treated as a
    // canceled prompt; they never escape.
    ssh::SshHostKeyVerdict Request(const ssh::HostKeyInfo& host_key,
                                   std::uint32_t tab_id,
                                   const Poster& poster);

    // Resolves one pending prompt. Accepting inserts the key into the in-memory
    // store before waking every waiter; rejecting wakes every waiter with
    // kReject. Returns false for an unknown or already resolved request.
    bool Resolve(std::uint64_t request_id, bool accepted);

    // A tab close cancels that tab's waiter. If the tab owns the prompt, the
    // whole shared prompt is canceled; otherwise the prompt continues for the
    // remaining waiters.
    void CancelTab(std::uint32_t tab_id) noexcept;

    // Window teardown and test cleanup path. Every pending request is rejected
    // and every waiter is woken.
    void CancelAll() noexcept;

    // UI message lookup. Returns false if the request was already resolved or
    // canceled before the posted message was dispatched.
    bool PendingInfo(std::uint64_t request_id, ssh::HostKeyInfo* host_key) const;

    bool HasPending() const noexcept;
    std::size_t pending_count_for_testing() const noexcept;
    std::size_t waiter_count_for_testing() const noexcept;
    std::size_t prompt_count_for_testing() const noexcept;
    std::size_t trust_size_for_testing() const noexcept;
    void ResetForTesting() noexcept;

private:
    struct EndpointKey {
        std::wstring host;
        std::uint16_t port = 22;

        bool operator<(const EndpointKey& other) const;
    };

    struct Waiter {
        std::uint32_t tab_id = 0;
        bool done = false;
        ssh::SshHostKeyVerdict verdict = ssh::SshHostKeyVerdict::kReject;
    };

    struct Entry {
        std::uint64_t id = 0;
        EndpointKey endpoint;
        ssh::HostKeyInfo host_key;
        std::uint32_t owner_tab_id = 0;
        bool resolved = false;
        ssh::SshHostKeyVerdict verdict = ssh::SshHostKeyVerdict::kReject;
        std::condition_variable cv;
        std::vector<std::shared_ptr<Waiter>> waiters;
    };

    bool ResolveLocked(const std::shared_ptr<Entry>& entry, bool accepted);
    std::shared_ptr<Entry> FindLocked(std::uint64_t request_id) const;

    mutable std::mutex mutex_;
    ssh::HostKeyTrustStore store_;
    std::map<EndpointKey, std::shared_ptr<Entry>> pending_;
    std::uint64_t next_request_id_ = 1;
    std::size_t prompt_count_ = 0;
};

#ifdef SUTTY_D2D_TEST_HOOKS
void FailNextHostKeyTrustForTesting() noexcept;
void FailNextHostKeyPendingInfoCopyForTesting() noexcept;
#endif

}  // namespace sutty
