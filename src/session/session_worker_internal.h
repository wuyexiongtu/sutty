#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

#include "session_worker.h"

namespace sutty::session::detail {

inline constexpr unsigned kReconnectMaxAttempts = 5;

// REV-02: failure-path bridge error collection shares one fixed wait budget
// across the remaining bridges instead of spending it per bridge. Exposed for
// deterministic worst-case timing tests; production uses the same helper.
inline constexpr unsigned kBridgeFailureWaitBudgetMs = 500;

inline unsigned BridgeFailureWaitSliceMs(int remaining_ms,
                                         std::size_t remaining_bridges) noexcept {
    if (remaining_ms <= 0 || remaining_bridges == 0) {
        return 0;
    }
    const std::size_t slice =
        static_cast<std::size_t>(remaining_ms) / remaining_bridges;
    return slice == 0 ? 0 : static_cast<unsigned>(slice);
}

// P2-07c-1: one factory call produces one fresh SSH session. The worker owns
// each result until Close/reconnect; production wraps ssh::CreateSshSession().
using SshSessionFactory =
    std::function<std::unique_ptr<ssh::SshSession>()>;

// Internal seam for deterministic worker tests. Production callers use
// CreateSessionWorker(); this overload lets a test provide a fake SshSession
// without changing the public worker contract.
struct SessionWorkerTestHooks {
    std::atomic<bool> auth_secrets_cleared{false};
    std::atomic<unsigned> publish_interval_ms{kPublishIntervalMs};
    std::atomic<std::uint64_t> published_frames{0};
    // F-13: deterministically fail the synchronous Start() setup paths.
    // The real allocation/thread creation can fail under memory pressure, but
    // tests need a stable trigger to verify secrets are cleared before return.
    std::atomic<bool> fail_model_allocation{false};
    std::atomic<bool> fail_worker_thread{false};
    // P1-09a-1: deterministic end-reason coverage. When set, the next stdout
    // read fails with kTerminalFailure / kAllocationFailure instead of feeding
    // the model; production callers never set these.
    std::atomic<bool> fail_terminal_feed{false};
    std::atomic<bool> fail_allocation{false};
    // F-06: deterministically fail the local ScreenModel resize. The fake SSH
    // session cannot make ScreenModel::Resize itself fail, so this hook stands
    // in for the arena/grid allocation failure that leaves the worker on the
    // old model. Production callers never set it.
    std::atomic<bool> fail_terminal_resize{false};
    // P2-07c-1: request one synthetic transport loss on the worker thread.
    // P2-07c-2 consumes it through the same backoff path as a real Poll error,
    // so the real jump test can exercise recovery without killing the server.
    // P2-07d will add the production manual-reconnect entry point.
    std::atomic<bool> reconnect_requested{false};
    std::atomic<unsigned> reconnect_attempts{0};
    std::atomic<int> reconnect_last_ok{-1};
    // P2-07c-2: tests scale the production 1/2/4/8/8s waits without changing
    // the schedule published in status. Production uses 1.
    std::atomic<unsigned> reconnect_delay_scale{1};
    // Records the production delay scheduled before each 1-based attempt.
    // The worker fills slot attempt-1; tests read them after exhaustion.
    std::array<std::atomic<unsigned>, kReconnectMaxAttempts> reconnect_delays{};
    // P2-07c-1: force the post-reconnect ScreenModel::Reset to fail without
    // relying on arena exhaustion. Production callers never set it.
    std::atomic<bool> fail_terminal_reset{false};
    // P3-01c follow-up: deterministically exercise the reveal failure path
    // without racing real scrollback eviction. Production callers never set it.
    std::atomic<bool> fail_next_reveal{false};
    // R-06: fail the make_shared<SearchResult> publish step once.
    std::atomic<bool> fail_next_search_publish{false};
    // RC-02: deterministic cd prediction timing hooks. Production callers pass
    // nullptr and use the frozen constants directly. Tests may shorten/disable
    // debounce and advance the cache/debounce clock without sleeping.
    std::atomic<unsigned> cd_prediction_debounce_ms{kCdPredictionDebounceMs};
    std::atomic<long long> cd_prediction_clock_offset_ms{0};
};

// Compatibility seam for existing tests that provide exactly one fake. The
// wrapper factory returns that session on the first call and null afterwards.
std::unique_ptr<SessionWorker> CreateSessionWorkerWithSshSession(
    ssh::SshSessionConfig config,
    std::unique_ptr<ssh::SshSession> ssh_session,
    SessionObserver* observer,
    SessionWorkerTestHooks* test_hooks = nullptr);

// P2-07c-1 reconnect-capable seam: the factory is called for the initial
// session and again for every rebuild.
std::unique_ptr<SessionWorker> CreateSessionWorkerWithSshSessionFactory(
    ssh::SshSessionConfig config,
    SshSessionFactory ssh_session_factory,
    SessionObserver* observer,
    SessionWorkerTestHooks* test_hooks = nullptr);

}  // namespace sutty::session::detail
