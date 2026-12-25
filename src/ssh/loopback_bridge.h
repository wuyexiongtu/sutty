#pragma once

#include "session.h"

#include <cstdint>
#include <memory>

namespace sutty::ssh {

class SshJumpTunnel;

// P2-05a-2 production single-hop loopback bridge. OpenDirectTcpip is performed
// by Start() on the caller thread; after Start() the bridge owns the
// direct-tcpip channel and a single thread owns the listener, accepted target
// socket and jump channel for the rest of the bridge lifetime.
// AUD-15/ADR-013 lifetime contract: the bridge borrows the jump tunnel's
// libssh2 session/socket as raw pointers; the tunnel must outlive the bridge.
// Destroy in order: StopAndJoin() (or destroy) the bridge first, then Close()
// the tunnel. Closing the tunnel while the bridge lives is a use-after-free.
class LoopbackBridge final {
public:
    LoopbackBridge() noexcept;
    ~LoopbackBridge();

    LoopbackBridge(const LoopbackBridge&) = delete;
    LoopbackBridge& operator=(const LoopbackBridge&) = delete;

    // Opens direct-tcpip from the authenticated jump session to
    // target_host:target_port, binds 127.0.0.1:0 with listen(1), then starts
    // one bridge thread. The target must connect to local_port() within five
    // seconds. On failure the channel/listener/thread are all released and
    // error is role=jump with stage kDirectTcpip or kBridge. The tunnel must
    // stay open until this bridge is stopped/joined or destroyed (ADR-013).
    bool Start(const SshJumpTunnel& tunnel,
               const std::wstring& target_host,
               std::uint16_t target_port,
               SshError* error);

    // Stops the bridge and joins its thread. It is idempotent and safe only
    // from the owner/worker thread; it never closes a socket used by the
    // bridge thread. After join the direct-tcpip channel is closed/free.
    void StopAndJoin() noexcept;

    // Block until the bridge thread finishes or timeout_ms expires. On
    // success/failure the joined channel is released. On timeout error is
    // role=jump/stage=kBridge; the caller must still call StopAndJoin().
    bool WaitAndJoin(unsigned timeout_ms, SshError* error);

    std::uint16_t local_port() const noexcept;
    bool active() const noexcept;
    bool finished() const noexcept;
    bool success() const noexcept;

    // Thread-safe snapshot of the terminal bridge error. Empty while active
    // or after a successful bridge.
    SshError error() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sutty::ssh
