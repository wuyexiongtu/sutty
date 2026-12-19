#include "host_key_prompt.h"

#include <algorithm>
#include <new>
#include <utility>

namespace sutty {
namespace {

std::wstring NormalizeEndpointHost(const std::wstring& host) {
    std::wstring normalized = host;
    for (wchar_t& character : normalized) {
        if (character >= L'A' && character <= L'Z') {
            character = static_cast<wchar_t>(character - L'A' + L'a');
        }
    }
    return normalized;
}

bool SameKey(const ssh::HostKeyInfo& left, const ssh::HostKeyInfo& right) {
    return left.key_type == right.key_type && left.key_blob == right.key_blob;
}

bool ValidKey(const ssh::HostKeyInfo& host_key) {
    return !host_key.host.empty() && host_key.port != 0 &&
           !host_key.key_type.empty() && !host_key.key_blob.empty();
}

#ifdef SUTTY_D2D_TEST_HOOKS
bool g_fail_next_trust_for_testing = false;
bool g_fail_next_pending_info_copy_for_testing = false;
#endif

}  // namespace

#ifdef SUTTY_D2D_TEST_HOOKS
void FailNextHostKeyTrustForTesting() noexcept {
    g_fail_next_trust_for_testing = true;
}
#endif

HostKeyPromptBroker::~HostKeyPromptBroker() {
    CancelAll();
}

bool HostKeyPromptBroker::EndpointKey::operator<(
    const EndpointKey& other) const {
    if (host != other.host) {
        return host < other.host;
    }
    return port < other.port;
}

ssh::SshHostKeyVerdict HostKeyPromptBroker::Request(
    const ssh::HostKeyInfo& host_key,
    std::uint32_t tab_id,
    const Poster& poster) {
    if (!ValidKey(host_key)) {
        return ssh::SshHostKeyVerdict::kReject;
    }

    std::unique_lock<std::mutex> lock(mutex_);
    const ssh::HostKeyTrustStatus status = store_.Check(host_key);
    if (status == ssh::HostKeyTrustStatus::kMatch) {
        return ssh::SshHostKeyVerdict::kAccept;
    }
    if (status == ssh::HostKeyTrustStatus::kChanged) {
        return ssh::SshHostKeyVerdict::kChanged;
    }

    const EndpointKey endpoint{NormalizeEndpointHost(host_key.host),
                               host_key.port};
    const auto pending = pending_.find(endpoint);
    if (pending != pending_.end()) {
        // Concurrent connections to the same endpoint share one prompt only
        // when they present the same key. A different key is a conflict, not a
        // second prompt opportunity.
        if (!SameKey(pending->second->host_key, host_key)) {
            return ssh::SshHostKeyVerdict::kChanged;
        }
        std::shared_ptr<Waiter> waiter;
        try {
            waiter = std::make_shared<Waiter>();
            waiter->tab_id = tab_id;
            pending->second->waiters.push_back(waiter);
        } catch (...) {
            return ssh::SshHostKeyVerdict::kReject;
        }
        pending->second->cv.wait(lock, [&waiter] { return waiter->done; });
        return waiter->verdict;
    }

    std::shared_ptr<Waiter> waiter;
    std::shared_ptr<Entry> entry;
    try {
        waiter = std::make_shared<Waiter>();
        waiter->tab_id = tab_id;
        entry = std::make_shared<Entry>();
        entry->id = next_request_id_++;
        entry->endpoint = endpoint;
        entry->host_key = host_key;
        entry->owner_tab_id = tab_id;
        entry->waiters.push_back(waiter);
        pending_.emplace(endpoint, entry);
    } catch (...) {
        return ssh::SshHostKeyVerdict::kReject;
    }
    const std::uint64_t request_id = entry->id;
    ++prompt_count_;
    lock.unlock();

    bool posted = false;
    try {
        posted = poster != nullptr && poster(request_id, tab_id, entry->host_key);
    } catch (...) {
        posted = false;
    }
    if (!posted) {
        Resolve(request_id, false);
    }

    lock.lock();
    entry->cv.wait(lock, [&waiter] { return waiter->done; });
    return waiter->verdict;
}

bool HostKeyPromptBroker::ResolveLocked(
    const std::shared_ptr<Entry>& entry, bool accepted) {
    if (!entry || entry->resolved) {
        return false;
    }
    entry->resolved = true;
    entry->verdict = accepted ? ssh::SshHostKeyVerdict::kAccept
                              : ssh::SshHostKeyVerdict::kReject;
    if (accepted) {
        try {
#ifdef SUTTY_D2D_TEST_HOOKS
            if (g_fail_next_trust_for_testing) {
                g_fail_next_trust_for_testing = false;
                throw std::bad_alloc();
            }
#endif
            if (!store_.Trust(entry->host_key)) {
                // A conflicting record must win over this accepted prompt. This
                // is a defensive branch for a race that Request's store check
                // normally prevents; it still must not overwrite the old key.
                entry->verdict = ssh::SshHostKeyVerdict::kChanged;
            }
        } catch (...) {
            entry->verdict = ssh::SshHostKeyVerdict::kReject;
        }
    }
    for (const auto& waiter : entry->waiters) {
        waiter->done = true;
        waiter->verdict = entry->verdict;
    }
    entry->cv.notify_all();
    pending_.erase(entry->endpoint);
    return true;
}

std::shared_ptr<HostKeyPromptBroker::Entry>
HostKeyPromptBroker::FindLocked(std::uint64_t request_id) const {
    for (const auto& pair : pending_) {
        if (pair.second != nullptr && pair.second->id == request_id) {
            return pair.second;
        }
    }
    return nullptr;
}

bool HostKeyPromptBroker::Resolve(std::uint64_t request_id, bool accepted) {
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        return ResolveLocked(FindLocked(request_id), accepted);
    } catch (...) {
        return false;
    }
}

void HostKeyPromptBroker::CancelTab(std::uint32_t tab_id) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = pending_.begin(); it != pending_.end();) {
        const std::shared_ptr<Entry>& entry = it->second;
        if (entry == nullptr) {
            pending_.erase(it++);
            continue;
        }
        if (entry->resolved) {
            pending_.erase(it++);
            continue;
        }
        if (entry->owner_tab_id == tab_id) {
            // ResolveLocked erases this endpoint; advance before erasing.
            ++it;
            ResolveLocked(entry, false);
            continue;
        }
        for (const auto& waiter : entry->waiters) {
            if (waiter != nullptr && !waiter->done && waiter->tab_id == tab_id) {
                waiter->done = true;
                waiter->verdict = ssh::SshHostKeyVerdict::kReject;
            }
        }
        entry->cv.notify_all();
        ++it;
    }
}

void HostKeyPromptBroker::CancelAll() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = pending_.begin(); it != pending_.end();) {
        const std::shared_ptr<Entry>& entry = it->second;
        ++it;
        if (entry == nullptr) {
            continue;
        }
        ResolveLocked(entry, false);
    }
    pending_.clear();
}

bool HostKeyPromptBroker::PendingInfo(std::uint64_t request_id,
                                     ssh::HostKeyInfo* host_key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::shared_ptr<Entry> entry = FindLocked(request_id);
    if (entry == nullptr || entry->resolved) {
        return false;
    }
    if (host_key != nullptr) {
#ifdef SUTTY_D2D_TEST_HOOKS
        if (g_fail_next_pending_info_copy_for_testing) {
            g_fail_next_pending_info_copy_for_testing = false;
            throw std::bad_alloc();
        }
#endif
        *host_key = entry->host_key;
    }
    return true;
}

bool HostKeyPromptBroker::HasPending() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return !pending_.empty();
}

std::size_t HostKeyPromptBroker::pending_count_for_testing() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_.size();
}

std::size_t HostKeyPromptBroker::waiter_count_for_testing() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t count = 0;
    for (const auto& pair : pending_) {
        if (pair.second != nullptr) {
            count += pair.second->waiters.size();
        }
    }
    return count;
}

std::size_t HostKeyPromptBroker::prompt_count_for_testing() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return prompt_count_;
}

std::size_t HostKeyPromptBroker::trust_size_for_testing() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return store_.size();
}

void HostKeyPromptBroker::ResetForTesting() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = pending_.begin(); it != pending_.end();) {
        const std::shared_ptr<Entry>& entry = it->second;
        ++it;
        if (entry != nullptr) {
            ResolveLocked(entry, false);
        }
    }
    pending_.clear();
    store_.Clear();
    prompt_count_ = 0;
    next_request_id_ = 1;
}

}  // namespace sutty

#ifdef SUTTY_D2D_TEST_HOOKS
namespace sutty {
void FailNextHostKeyPendingInfoCopyForTesting() noexcept {
    g_fail_next_pending_info_copy_for_testing = true;
}
}  // namespace sutty
#endif
