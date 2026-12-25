#pragma once

#include "session.h"
#include "socket_handle.h"

#include <atomic>
#include <cstdint>

namespace sutty::ssh::detail {

// P2-05a-2 internal listener. The caller binds/listens on its thread, then
// transfers ownership to the single bridge thread, which is the only thread
// allowed to accept or close the listening socket. Binding on the caller is
// necessary so the bridge port can be reported before the target connects.
class LoopbackListener final {
public:
    LoopbackListener() noexcept = default;
    ~LoopbackListener() { Close(); }

    LoopbackListener(const LoopbackListener&) = delete;
    LoopbackListener& operator=(const LoopbackListener&) = delete;

    // Binds 127.0.0.1:0 and calls listen(1). On failure the listener is closed
    // and error is role=jump/stage=kBridge.
    bool Start(SshError* error);

    // Valid after a successful Start and retained after Close for diagnostics.
    std::uint16_t port() const noexcept { return port_; }

    // Accepts exactly once. The listener is closed on every return path.
    // wake_read may be INVALID_SOCKET; when valid, a readable wake socket
    // interrupts select so StopAndJoin can end an accept wait promptly.
    bool AcceptOnce(unsigned timeout_ms,
                    const std::atomic<bool>& stop,
                    SOCKET wake_read,
                    sutty::net::UniqueSocket* accepted,
                    SshError* error);

    // Idempotent. Only call when no bridge thread is accepting.
    void Close() noexcept;

private:
    sutty::net::UniqueSocket listener_;
    std::uint16_t port_ = 0;
};

}  // namespace sutty::ssh::detail
