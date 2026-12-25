#pragma once

// P2-04a-1 production HTTP CONNECT connector.
//
// The connector owns only the proxy leg: it connects to the proxy, sends the
// CONNECT request, consumes exactly the response headers, and returns the
// already-forwarded socket. SSH handshake and host-key verification remain in
// SshTransport. The reusable ProxyConnector interface is also intended for the
// P2-05 jump-host path.

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include "net_deadline.h"
#include "session.h"
#include "socket_handle.h"

namespace sutty::ssh {

enum class ProxyConnectFailure : std::uint8_t {
    kNone = 0,
    kConfig,
    kConnect,
    kAuth,
    kResponse,
    kProtocol,
};

// On success, socket owns the connected and forwarded socket. On failure,
// socket is invalid; detail is safe for diagnostics and never contains proxy
// credentials or the raw Proxy-Authorization value.
struct ProxyConnectResult {
    sutty::net::UniqueSocket socket;
    ProxyConnectFailure failure = ProxyConnectFailure::kNone;
    int code = 0;
    int attempts = 0;
    bool timed_out = false;
    // HTTP CONNECT only: true when a 407 response explicitly challenged Basic.
    // The direct Connect() path consumes this internally; chained dialing uses
    // it to retry from its base bearer with credentials on the challenged hop.
    bool basic_challenge = false;
    std::string detail;

    bool ok() const noexcept {
        return failure == ProxyConnectFailure::kNone && socket.valid();
    }
};

class ProxyConnector {
public:
    virtual ~ProxyConnector() = default;

    // target_host/target_port are the SSH endpoint, not the proxy endpoint.
    // deadline is absolute and covers proxy DNS, TCP, request write and
    // response-header read. The connector opens its own TCP connection to the
    // proxy.
    virtual ProxyConnectResult Connect(
        const std::string& target_host, int target_port,
        sutty::net::Clock::time_point deadline) = 0;

    // RC-04-2 chained dialing: run one proxy handshake over an already
    // connected stream whose peer is the proxy server. HTTP CONNECT sends
    // credentials only when send_http_basic_auth is true; a 407 Basic
    // challenge is returned as failure=kAuth/code=407/basic_challenge=true.
    // SOCKS5 ignores send_http_basic_auth and negotiates auth from the server
    // method reply as usual.
    virtual ProxyConnectResult ConnectOver(
        sutty::net::UniqueSocket connected_socket,
        const std::string& target_host, int target_port,
        sutty::net::Clock::time_point deadline,
        bool send_http_basic_auth) = 0;
};

// Returns null and fills error when the configuration is invalid. A successful
// factory call may still fail later; credentials are cleared when the returned
// connector is destroyed.
std::unique_ptr<ProxyConnector> CreateHttpConnectProxyConnector(
    const SshProxyConfig& proxy, ProxyConnectResult* error);

// Returns null and fills error when the configuration is invalid. SOCKS5
// accepts IPv4, domain and IPv6 targets; the deadline and credential handling
// match the HTTP connector.
std::unique_ptr<ProxyConnector> CreateSocks5ProxyConnector(
    const SshProxyConfig& proxy, ProxyConnectResult* error);

}  // namespace sutty::ssh
