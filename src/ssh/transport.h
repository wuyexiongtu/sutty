#pragma once

#include "session.h"
#include "socket_handle.h"
#include "tcp_keepalive.h"

#include <cstdint>
#include <memory>

struct _LIBSSH2_SESSION;

namespace sutty::ssh {

// P1-05a-2 transport boundary: DNS, bounded TCP, libssh2 handshake and the
// explicit host-key decision. It deliberately does not authenticate or open a
// channel; P1-05a-3/4 build the SshSession implementation on top of it.
class SshTransport {
public:
    SshTransport() noexcept;
    ~SshTransport();

    SshTransport(const SshTransport&) = delete;
    SshTransport& operator=(const SshTransport&) = delete;

    // Resets any previous transport, then resolves, connects, handshakes and
    // verifies the host key. No credentials are sent. On failure the socket
    // and libssh2 session are always released.
    bool Connect(const SshEndpointConfig& endpoint, SshError* error);

    // RC-04-2: adopt an already connected stream whose peer is endpoint (for
    // example a chained proxy/jump result). Skips endpoint proxy dialing and
    // uses remaining_timeout_ms for the SSH handshake and host-key decision;
    // after the host key is accepted the full endpoint connect_timeout_ms is
    // restored for authentication. Endpoint host/port remain the host-key
    // identity.
    bool ConnectWithSocket(const SshEndpointConfig& endpoint,
                           sutty::net::UniqueSocket socket,
                           int remaining_timeout_ms,
                           SshError* error);

    // Idempotent and safe to call from the owning thread.
    void Close() noexcept;

    // True only after a successful handshake and an accepted host key.
    bool connected() const noexcept;

    // For P1-05a-3 auth and P1-05a-4 channel setup. Null unless connected().
    _LIBSSH2_SESSION* session() const noexcept;

    // Remaining absolute connection deadline, in milliseconds. Zero when not
    // connected or already expired. P1-05a-3 uses this before authentication;
    // P1-05a-4 will use it before channel/pty setup.
    int remaining_timeout_ms() const noexcept;

    // Native Winsock socket value for P2-05a-2's bridge select. Zero when not
    // connected. The transport retains ownership; callers must not close it.
    std::uintptr_t socket() const noexcept;

    // P2-07b-1: last keepalive configuration outcome. Retained across Close so
    // a failed handshake can still be diagnosed without socket contents.
    const sutty::net::TcpKeepAliveResult& keepalive_result() const noexcept;

private:
    bool CompleteHandshake(const SshEndpointConfig& endpoint, SshError* error);

    struct Impl;
    sutty::net::TcpKeepAliveResult keepalive_result_;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sutty::ssh
