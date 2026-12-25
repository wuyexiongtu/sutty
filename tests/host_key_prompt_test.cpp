#include "host_key_prompt.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>

namespace {

using sutty::HostKeyPromptBroker;
using sutty::ssh::HostKeyInfo;
using sutty::ssh::SshHostKeyVerdict;

HostKeyInfo Key(const wchar_t* host, std::uint16_t port,
                const char* key_type, const char* blob) {
    HostKeyInfo key;
    key.host = host;
    key.port = port;
    key.key_type = key_type;
    key.key_blob = blob;
    return key;
}

bool WaitFor(const std::function<bool()>& predicate, unsigned timeout_ms = 3000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

bool AcceptNow(HostKeyPromptBroker* broker, const HostKeyInfo& key,
               std::uint32_t tab_id, std::uint64_t* request_id,
               std::size_t* prompt_calls) {
    return broker->Request(
               key, tab_id,
               [broker, request_id, prompt_calls](
                   std::uint64_t id, std::uint32_t, const HostKeyInfo&) {
                   *request_id = id;
                   ++*prompt_calls;
                   return broker->Resolve(id, true);
               }) == SshHostKeyVerdict::kAccept;
}

bool RunSinglePromptAccept() {
    HostKeyPromptBroker broker;
    const HostKeyInfo key =
        Key(L"Example.Test", 22, "ssh-ed25519", "blob-a");
    std::atomic<int> started{0};
    std::atomic<std::uint64_t> request_id{0};
    std::atomic<std::size_t> prompt_calls{0};
    SshHostKeyVerdict verdict = SshHostKeyVerdict::kReject;
    std::thread thread([&] {
        ++started;
        verdict = broker.Request(
            key, 1,
            [&request_id, &prompt_calls](std::uint64_t id, std::uint32_t,
                                         const HostKeyInfo&) {
                request_id.store(id);
                ++prompt_calls;
                return true;
            });
    });
    const bool pending_seen = WaitFor([&] {
        return started.load() == 1 && request_id.load() != 0 &&
               broker.pending_count_for_testing() == 1;
    });
    HostKeyInfo observed;
    const bool pending_was_visible =
        pending_seen && broker.PendingInfo(request_id.load(), &observed);
    if (pending_seen) {
        broker.Resolve(request_id.load(), true);
    } else {
        // Never leave the worker blocked if this assertion path times out.
        broker.CancelAll();
    }
    thread.join();
    const bool ok = verdict == SshHostKeyVerdict::kAccept &&
                    pending_was_visible && observed.host == key.host &&
                    observed.port == key.port &&
                    observed.key_type == key.key_type &&
                    observed.key_blob == key.key_blob &&
                    prompt_calls.load() == 1 &&
                    broker.prompt_count_for_testing() == 1 &&
                    broker.trust_size_for_testing() == 1 &&
                    !broker.HasPending();
    if (!ok) {
        std::printf("FAIL single_prompt_accept accepted=%d prompts=%zu trust=%zu pending=%d\n",
                    verdict == SshHostKeyVerdict::kAccept ? 1 : 0,
                    broker.prompt_count_for_testing(),
                    broker.trust_size_for_testing(), broker.HasPending() ? 1 : 0);
    }
    return ok;
}

bool RunReuseDoesNotPrompt() {
    HostKeyPromptBroker broker;
    const HostKeyInfo key =
        Key(L"reuse.example", 50022, "ssh-rsa", "blob-reuse");
    std::uint64_t first_id = 0;
    std::size_t first_calls = 0;
    const bool first = AcceptNow(&broker, key, 1, &first_id, &first_calls);
    const std::size_t after_first = broker.prompt_count_for_testing();
    std::size_t second_calls = 0;
    const SshHostKeyVerdict second = broker.Request(
        key, 2,
        [&second_calls](std::uint64_t, std::uint32_t, const HostKeyInfo&) {
            ++second_calls;
            return true;
        });
    const bool ok = first && second == SshHostKeyVerdict::kAccept &&
                    first_calls == 1 && second_calls == 0 &&
                    broker.prompt_count_for_testing() == after_first &&
                    broker.trust_size_for_testing() == 1;
    if (!ok) {
        std::printf("FAIL reuse second_calls=%zu prompts=%zu\n", second_calls,
                    broker.prompt_count_for_testing());
    }
    return ok;
}

bool RunConcurrentSameKeyOnePrompt() {
    HostKeyPromptBroker broker;
    const HostKeyInfo key =
        Key(L"shared.example", 22, "ssh-ed25519", "blob-shared");
    std::atomic<int> started{0};
    std::atomic<std::uint64_t> request_id{0};
    std::atomic<std::size_t> prompt_calls{0};
    SshHostKeyVerdict first = SshHostKeyVerdict::kReject;
    SshHostKeyVerdict second = SshHostKeyVerdict::kReject;
    std::thread first_thread([&] {
        ++started;
        first = broker.Request(
            key, 11,
            [&request_id, &prompt_calls](std::uint64_t id, std::uint32_t,
                                         const HostKeyInfo&) {
                request_id.store(id);
                ++prompt_calls;
                return true;
            });
    });
    // Establish the prompt owner first; then a second concurrent request to
    // the same endpoint must join it instead of showing another prompt.
    const bool leader_entered =
        WaitFor([&] { return request_id.load() != 0; });
    std::thread second_thread([&] {
        ++started;
        second = broker.Request(
            key, 12,
            [&prompt_calls](std::uint64_t, std::uint32_t, const HostKeyInfo&) {
                ++prompt_calls;
                return true;
            });
    });
    const bool both_entered = leader_entered && WaitFor([&] {
        return started.load() == 2 && broker.waiter_count_for_testing() == 2;
    });
    std::uint64_t id = request_id.load();
    if (both_entered && id != 0) {
        broker.Resolve(id, true);
    }
    if (id == 0 || !both_entered) {
        broker.CancelAll();
    }
    first_thread.join();
    second_thread.join();
    const bool ok = both_entered && id != 0 && prompt_calls.load() == 1 &&
                    broker.prompt_count_for_testing() == 1 &&
                    first == SshHostKeyVerdict::kAccept &&
                    second == SshHostKeyVerdict::kAccept &&
                    broker.trust_size_for_testing() == 1 &&
                    !broker.HasPending();
    if (!ok) {
        std::printf("FAIL concurrent_same_entered=%d id=%llu prompts=%zu first=%d second=%d\n",
                    both_entered ? 1 : 0,
                    static_cast<unsigned long long>(id),
                    broker.prompt_count_for_testing(),
                    static_cast<int>(first), static_cast<int>(second));
    }
    return ok;
}

bool RunChangedAfterTrust() {
    HostKeyPromptBroker broker;
    const HostKeyInfo trusted =
        Key(L"changed.example", 22, "ssh-ed25519", "blob-old");
    std::uint64_t id = 0;
    std::size_t calls = 0;
    const bool accepted = AcceptNow(&broker, trusted, 1, &id, &calls);
    const HostKeyInfo changed =
        Key(L"changed.example", 22, "ssh-ed25519", "blob-new");
    std::size_t changed_calls = 0;
    const SshHostKeyVerdict changed_verdict = broker.Request(
        changed, 2,
        [&changed_calls](std::uint64_t, std::uint32_t, const HostKeyInfo&) {
            ++changed_calls;
            return true;
        });
    const bool ok = accepted && changed_verdict == SshHostKeyVerdict::kChanged &&
                    changed_calls == 0 && broker.trust_size_for_testing() == 1 &&
                    broker.prompt_count_for_testing() == 1;
    if (!ok) {
        std::printf("FAIL changed_after_trust accepted=%d changed_calls=%zu verdict=%d\n",
                    accepted ? 1 : 0, changed_calls,
                    static_cast<int>(changed_verdict));
    }
    return ok;
}

bool RunConflictingKeyWhilePending() {
    HostKeyPromptBroker broker;
    const HostKeyInfo first_key =
        Key(L"conflict.example", 22, "ssh-ed25519", "blob-first");
    const HostKeyInfo second_key =
        Key(L"conflict.example", 22, "ssh-ed25519", "blob-second");
    std::atomic<int> started{0};
    std::atomic<std::uint64_t> request_id{0};
    std::atomic<std::size_t> prompt_calls{0};
    SshHostKeyVerdict first = SshHostKeyVerdict::kReject;
    std::thread first_thread([&] {
        ++started;
        first = broker.Request(
            first_key, 1,
            [&request_id, &prompt_calls](std::uint64_t id, std::uint32_t,
                                         const HostKeyInfo&) {
                request_id.store(id);
                ++prompt_calls;
                return true;
            });
    });
    WaitFor([&] { return started.load() == 1 && request_id.load() != 0; });
    std::size_t second_calls = 0;
    const SshHostKeyVerdict second = broker.Request(
        second_key, 2,
        [&second_calls](std::uint64_t, std::uint32_t, const HostKeyInfo&) {
            ++second_calls;
            return true;
        });
    if (request_id.load() != 0) {
        broker.Resolve(request_id.load(), true);
    } else {
        broker.CancelAll();
    }
    first_thread.join();
    const bool ok = prompt_calls.load() == 1 && second_calls == 0 &&
                    second == SshHostKeyVerdict::kChanged &&
                    first == SshHostKeyVerdict::kAccept &&
                    broker.prompt_count_for_testing() == 1;
    if (!ok) {
        std::printf("FAIL conflict_pending prompt=%zu second_calls=%zu second=%d first=%d\n",
                    prompt_calls.load(), second_calls,
                    static_cast<int>(second), static_cast<int>(first));
    }
    return ok;
}

bool RunFollowerCancelWakesOnlyItself() {
    HostKeyPromptBroker broker;
    const HostKeyInfo key =
        Key(L"cancel.example", 22, "ssh-ed25519", "blob-cancel");
    std::atomic<int> started{0};
    std::atomic<std::uint64_t> request_id{0};
    SshHostKeyVerdict leader = SshHostKeyVerdict::kAccept;
    SshHostKeyVerdict follower = SshHostKeyVerdict::kAccept;
    std::thread leader_thread([&] {
        ++started;
        leader = broker.Request(
            key, 1,
            [&request_id](std::uint64_t id, std::uint32_t, const HostKeyInfo&) {
                request_id.store(id);
                return true;
            });
    });
    // Make the first request deterministically the prompt owner.
    const bool leader_entered =
        WaitFor([&] { return request_id.load() != 0; });
    std::thread follower_thread([&] {
        ++started;
        follower = broker.Request(
            key, 2,
            [](std::uint64_t, std::uint32_t, const HostKeyInfo&) { return true; });
    });
    const bool both_entered = leader_entered && WaitFor([&] {
        return started.load() == 2 && broker.waiter_count_for_testing() == 2;
    });
    if (both_entered) {
        broker.CancelTab(2);
    } else {
        broker.CancelAll();
    }
    follower_thread.join();
    const bool leader_still_pending =
        both_entered && broker.pending_count_for_testing() == 1 &&
        request_id.load() != 0;
    if (request_id.load() != 0) {
        broker.Resolve(request_id.load(), true);
    } else {
        broker.CancelAll();
    }
    leader_thread.join();
    const bool ok = both_entered && leader_still_pending &&
                    follower == SshHostKeyVerdict::kReject &&
                    leader == SshHostKeyVerdict::kAccept &&
                    broker.trust_size_for_testing() == 1;
    if (!ok) {
        std::printf("FAIL follower_cancel entered=%d pending_after=%zu follower=%d leader=%d\n",
                    both_entered ? 1 : 0, broker.pending_count_for_testing(),
                    static_cast<int>(follower), static_cast<int>(leader));
    }
    return ok;
}

bool RunLeaderCancelWakesAll() {
    HostKeyPromptBroker broker;
    const HostKeyInfo key =
        Key(L"leader-cancel.example", 22, "ssh-ed25519", "blob-leader");
    std::atomic<int> started{0};
    std::atomic<std::uint64_t> request_id{0};
    SshHostKeyVerdict leader = SshHostKeyVerdict::kAccept;
    SshHostKeyVerdict follower = SshHostKeyVerdict::kAccept;
    std::thread leader_thread([&] {
        ++started;
        leader = broker.Request(
            key, 1,
            [&request_id](std::uint64_t id, std::uint32_t, const HostKeyInfo&) {
                request_id.store(id);
                return true;
            });
    });
    const bool leader_entered =
        WaitFor([&] { return request_id.load() != 0; });
    std::thread follower_thread([&] {
        ++started;
        follower = broker.Request(
            key, 2,
            [](std::uint64_t, std::uint32_t, const HostKeyInfo&) { return true; });
    });
    const bool both_entered = leader_entered && WaitFor([&] {
        return started.load() == 2 && broker.waiter_count_for_testing() == 2;
    });
    if (both_entered) {
        broker.CancelTab(1);
    } else {
        broker.CancelAll();
    }
    leader_thread.join();
    follower_thread.join();
    const bool ok = both_entered && leader == SshHostKeyVerdict::kReject &&
                    follower == SshHostKeyVerdict::kReject &&
                    broker.pending_count_for_testing() == 0 &&
                    broker.trust_size_for_testing() == 0;
    if (!ok) {
        std::printf("FAIL leader_cancel entered=%d leader=%d follower=%d pending=%zu\n",
                    both_entered ? 1 : 0, static_cast<int>(leader),
                    static_cast<int>(follower),
                    broker.pending_count_for_testing());
    }
    return ok;
}

bool RunPosterFailureAndInvalidInput() {
    HostKeyPromptBroker broker;
    const HostKeyInfo key =
        Key(L"failure.example", 22, "ssh-ed25519", "blob-failure");
    std::size_t calls = 0;
    const SshHostKeyVerdict failed = broker.Request(
        key, 1,
        [&calls](std::uint64_t, std::uint32_t, const HostKeyInfo&) {
            ++calls;
            return false;
        });
    HostKeyInfo invalid;
    invalid.host = L"invalid.example";
    invalid.port = 22;
    std::size_t invalid_calls = 0;
    const SshHostKeyVerdict rejected = broker.Request(
        invalid, 2,
        [&invalid_calls](std::uint64_t, std::uint32_t, const HostKeyInfo&) {
            ++invalid_calls;
            return true;
        });
    const bool ok = failed == SshHostKeyVerdict::kReject && calls == 1 &&
                    rejected == SshHostKeyVerdict::kReject &&
                    invalid_calls == 0 && !broker.HasPending() &&
                    broker.trust_size_for_testing() == 0;
    if (!ok) {
        std::printf("FAIL poster_failure calls=%zu invalid_calls=%zu\n", calls,
                    invalid_calls);
    }
    return ok;
}

bool RunCancelAllWakesEveryWaiter() {
    HostKeyPromptBroker broker;
    const HostKeyInfo key =
        Key(L"all.example", 22, "ssh-ed25519", "blob-all");
    std::atomic<int> started{0};
    SshHostKeyVerdict first = SshHostKeyVerdict::kAccept;
    SshHostKeyVerdict second = SshHostKeyVerdict::kAccept;
    std::thread first_thread([&] {
        ++started;
        first = broker.Request(
            key, 1,
            [](std::uint64_t, std::uint32_t, const HostKeyInfo&) { return true; });
    });
    std::thread second_thread([&] {
        ++started;
        second = broker.Request(
            key, 2,
            [](std::uint64_t, std::uint32_t, const HostKeyInfo&) { return true; });
    });
    const bool both_entered = WaitFor([&] {
        return started.load() == 2 && broker.waiter_count_for_testing() == 2;
    });
    broker.CancelAll();
    first_thread.join();
    second_thread.join();
    const bool ok = both_entered && first == SshHostKeyVerdict::kReject &&
                    second == SshHostKeyVerdict::kReject &&
                    broker.pending_count_for_testing() == 0 &&
                    broker.trust_size_for_testing() == 0;
    if (!ok) {
        std::printf(
            "FAIL cancel_all entered=%d first=%d second=%d pending=%zu trust=%zu\n",
            both_entered ? 1 : 0, static_cast<int>(first),
            static_cast<int>(second), broker.pending_count_for_testing(),
            broker.trust_size_for_testing());
    }
    return ok;
}

// AUD-04: ResetForTesting is a noexcept cleanup path. A pending prompt that
// was never accepted must be rejected and must not be written to the trust
// store. This is the direct regression guard for the audited terminate chain.
bool RunResetForTestingDoesNotTrust() {
    HostKeyPromptBroker broker;
    const HostKeyInfo key =
        Key(L"reset.example", 22, "ssh-ed25519", "blob-reset");
    std::atomic<int> started{0};
    SshHostKeyVerdict verdict = SshHostKeyVerdict::kAccept;
    std::thread thread([&] {
        ++started;
        verdict = broker.Request(
            key, 7,
            [](std::uint64_t, std::uint32_t, const HostKeyInfo&) { return true; });
    });
    const bool entered = WaitFor([&] {
        return started.load() == 1 && broker.pending_count_for_testing() == 1;
    });
    broker.ResetForTesting();
    thread.join();
    const bool ok = entered && verdict == SshHostKeyVerdict::kReject &&
                    broker.pending_count_for_testing() == 0 &&
                    broker.trust_size_for_testing() == 0;
    if (!ok) {
        std::printf("FAIL reset entered=%d verdict=%d pending=%zu trust=%zu\n",
                    entered ? 1 : 0, static_cast<int>(verdict),
                    broker.pending_count_for_testing(),
                    broker.trust_size_for_testing());
    }
    return ok;
}

}  // namespace

int wmain() {
    const bool single = RunSinglePromptAccept();
    const bool reuse = RunReuseDoesNotPrompt();
    const bool concurrent = RunConcurrentSameKeyOnePrompt();
    const bool changed = RunChangedAfterTrust();
    const bool conflict = RunConflictingKeyWhilePending();
    const bool follower_cancel = RunFollowerCancelWakesOnlyItself();
    const bool leader_cancel = RunLeaderCancelWakesAll();
    const bool failure = RunPosterFailureAndInvalidInput();
    const bool cancel_all = RunCancelAllWakesEveryWaiter();
    const bool reset = RunResetForTestingDoesNotTrust();
    const bool ok = single && reuse && concurrent && changed && conflict &&
                    follower_cancel && leader_cancel && failure && cancel_all &&
                    reset;
    std::printf(
        "host_key_prompt single=%d reuse=%d concurrent=%d changed=%d "
        "conflict=%d follower_cancel=%d leader_cancel=%d failure=%d "
        "cancel_all=%d reset=%d exit=%d\n",
        single ? 1 : 0, reuse ? 1 : 0, concurrent ? 1 : 0, changed ? 1 : 0,
        conflict ? 1 : 0, follower_cancel ? 1 : 0, leader_cancel ? 1 : 0,
        failure ? 1 : 0, cancel_all ? 1 : 0, reset ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
