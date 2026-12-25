#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

#include "net_deadline.h"
#include "proxy_connector.h"
#include "session.h"
#include "socket_handle.h"

namespace sutty::ssh {

// Base connection used by DialThroughProxyChain. The callback dials the first
// destination (the first ingress proxy, or the final target when the chain is
// empty) over whatever bearer is valid for the node: direct TCP locally, or a
// loopback bridge backed by the previous authenticated jump.
using ChainBaseConnect = std::function<bool(
    const std::wstring& host,
    std::uint16_t port,
    sutty::net::Clock::time_point deadline,
    sutty::net::UniqueSocket* socket,
    SshError* error)>;

// Connects a socket through an ordered ingress proxy chain. Proxies are
// applied from front to back on the same tunnel stream; the returned socket
// is ready for the final target. HTTP CONNECT credentials are only sent after
// that proxy explicitly returns a Basic challenge; a challenge restarts the
// chain from base_connect so the challenged proxy receives a fresh connection,
// matching the direct connector behaviour. All errors are marked with
// error_role.
bool DialThroughProxyChain(const SshProxyChainConfig& chain,
                           const std::wstring& target_host,
                           std::uint16_t target_port,
                           sutty::net::Clock::time_point deadline,
                           const ChainBaseConnect& base_connect,
                           SshConnectionRole error_role,
                           sutty::net::UniqueSocket* out_socket,
                           SshError* error,
                           std::uint8_t jump_index = 0,
                           std::uint8_t jump_count = 0);

// Direct TCP base connect with the same error mapping as SshTransport:
// when dialing_first_proxy is true, failures are reported at kProxyConnect /
// kWinsock; otherwise they retain the DNS/TCP/timeout taxonomy.
bool ConnectChainBaseTcp(const std::wstring& host,
                         std::uint16_t port,
                         sutty::net::Clock::time_point deadline,
                         const std::atomic<bool>* connect_cancel,
                         bool dialing_first_proxy,
                         sutty::net::UniqueSocket* out_socket,
                         SshError* error);

// Maps a ProxyConnectResult to SshError using the frozen P2-04 taxonomy and
// applies the requested role.
void SetChainProxyError(SshError* error,
                        const ProxyConnectResult& result,
                        SshConnectionRole role,
                        std::uint8_t proxy_index = 0,
                        std::uint8_t proxy_count = 0);

#ifdef SUTTY_CONNECTION_CHAIN_TEST_HOOKS
// Test-only seam invoked after a Basic challenge before the retry budget check.
void SetProxyChainChallengeRetryHookForTest(std::function<void()> hook);
#endif

}  // namespace sutty::ssh