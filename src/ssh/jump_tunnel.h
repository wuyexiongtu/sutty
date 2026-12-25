#pragma once

#include "session.h"

#include <memory>

struct _LIBSSH2_SESSION;

namespace sutty::ssh {

// P2-05a-1 owns only the jump hop: transport, host-key verification and
// password/public-key authentication. It deliberately has no target endpoint
// or shell API, so a failed jump can never start the target connection.
class SshJumpTunnel final {
public:
    SshJumpTunnel() noexcept;
    ~SshJumpTunnel();

    SshJumpTunnel(const SshJumpTunnel&) = delete;
    SshJumpTunnel& operator=(const SshJumpTunnel&) = delete;

    // Opens the jump transport and authenticates the jump user. Every failure
    // is marked with SshConnectionRole::kJump. On failure the jump session is
    // closed before returning.
    bool Open(const SshJumpHopConfig& jump, SshError* error);

    // RC-04-2: open the jump transport over an already connected stream
    // (potentially through an earlier jump and this hop's ingress proxy chain).
    // remaining_timeout_ms covers this hop's SSH handshake/host-key decision;
    // authentication then gets the hop's full connect_timeout_ms budget.
    bool OpenWithSocket(const SshJumpHopConfig& jump,
                        sutty::net::UniqueSocket socket,
                        int remaining_timeout_ms,
                        SshError* error);

    // Idempotent; releases the jump transport and authentication state.
    // ADR-013: any LoopbackBridge started from this tunnel must be
    // StopAndJoin()'d or destroyed first; it borrows session()/socket().
    void Close() noexcept;

    // True only after the jump host key was accepted and the jump user is
    // authenticated.
    bool opened() const noexcept;

    // P2-05a-2 consumes this authenticated session to open direct-tcpip.
    // Null unless opened().
    _LIBSSH2_SESSION* session() const noexcept;

    // Native Winsock socket for P2-05a-2 bridge select. Zero unless opened().
    // The jump transport retains ownership.
    std::uintptr_t socket() const noexcept;

    // Remaining jump connection deadline for a-2's direct-tcpip open. Zero
    // unless opened() and the deadline has not expired.
    int remaining_timeout_ms() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sutty::ssh
