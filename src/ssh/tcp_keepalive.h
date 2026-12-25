#pragma once

// P2-07b-1: bounded TCP keepalive for an established SSH socket. The socket is
// still owned by the caller; this helper only changes socket options and never
// closes or replaces it.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>

#include <algorithm>
#include <cstdint>

namespace sutty::net {

// Production defaults are frozen by docs/p2-07-contract.md. Tests may pass
// shorter values through SshEndpointConfig::keepalive; the UI never exposes
// this object.
struct TcpKeepAliveConfig {
    std::uint32_t idle_ms = 30000;
    std::uint32_t interval_ms = 5000;
    std::uint32_t retry_count = 3;
};

enum class TcpKeepAliveIssue : std::uint8_t {
    kNone = 0,
    kConfig,
    kEnable,
    kTiming,
    kRetryCount,
};

struct TcpKeepAliveResult {
    bool so_keepalive = false;
    bool timing_applied = false;
    bool sio_applied = false;
    bool retry_count_applied = false;
    TcpKeepAliveIssue issue = TcpKeepAliveIssue::kNone;
    int native_error = 0;
    std::uint32_t idle_ms = 0;
    std::uint32_t interval_ms = 0;
    std::uint32_t retry_count = 0;

    // True only when the custom idle/interval pair is active. A failed
    // TCP_KEEPCNT is a warning and does not clear this flag.
    bool configured() const noexcept { return so_keepalive && timing_applied; }
};

inline const wchar_t* TcpKeepAliveIssueName(TcpKeepAliveIssue issue) noexcept {
    switch (issue) {
        case TcpKeepAliveIssue::kNone:
            return L"none";
        case TcpKeepAliveIssue::kConfig:
            return L"config";
        case TcpKeepAliveIssue::kEnable:
            return L"enable";
        case TcpKeepAliveIssue::kTiming:
            return L"timing";
        case TcpKeepAliveIssue::kRetryCount:
            return L"retry-count";
    }
    return L"unknown";
}

inline TcpKeepAliveResult ConfigureTcpKeepAlive(
    SOCKET socket, const TcpKeepAliveConfig& config) noexcept {
    TcpKeepAliveResult result;
    result.idle_ms = config.idle_ms;
    result.interval_ms = config.interval_ms;
    result.retry_count = config.retry_count;

    if (socket == INVALID_SOCKET) {
        result.issue = TcpKeepAliveIssue::kEnable;
        result.native_error = WSAENOTSOCK;
        return result;
    }
    if (config.idle_ms == 0 || config.interval_ms == 0 ||
        config.retry_count == 0) {
        result.issue = TcpKeepAliveIssue::kConfig;
        result.native_error = WSAEINVAL;
        return result;
    }

    BOOL enable = TRUE;
    if (setsockopt(socket, SOL_SOCKET, SO_KEEPALIVE,
                   reinterpret_cast<const char*>(&enable),
                   static_cast<int>(sizeof(enable))) != 0) {
        result.issue = TcpKeepAliveIssue::kEnable;
        result.native_error = WSAGetLastError();
        return result;
    }
    result.so_keepalive = true;

    // SIO_KEEPALIVE_VALS is the Windows-native millisecond form and is
    // available on Win7. It configures idle and probe interval together.
    tcp_keepalive values{};
    values.onoff = 1;
    values.keepalivetime = static_cast<ULONG>(config.idle_ms);
    values.keepaliveinterval = static_cast<ULONG>(config.interval_ms);
    DWORD bytes = 0;
    if (WSAIoctl(socket, SIO_KEEPALIVE_VALS,
                 &values, static_cast<DWORD>(sizeof(values)),
                 nullptr, 0, &bytes, nullptr, nullptr) == 0) {
        result.sio_applied = true;
        result.timing_applied = true;
    } else {
        // Fallback for environments that reject the ioctl. Both options are
        // required; a partial pair would leave one value at the system default.
        result.issue = TcpKeepAliveIssue::kTiming;
        result.native_error = WSAGetLastError();
        // TCP_KEEPIDLE/TCP_KEEPINTVL are seconds on Windows, unlike the
        // millisecond SIO_KEEPALIVE_VALS payload.
        const int idle = std::max(
            1, static_cast<int>((config.idle_ms + 999u) / 1000u));
        const int interval = std::max(
            1, static_cast<int>((config.interval_ms + 999u) / 1000u));
        if (setsockopt(socket, IPPROTO_TCP, TCP_KEEPIDLE,
                       reinterpret_cast<const char*>(&idle),
                       static_cast<int>(sizeof(idle))) == 0 &&
            setsockopt(socket, IPPROTO_TCP, TCP_KEEPINTVL,
                       reinterpret_cast<const char*>(&interval),
                       static_cast<int>(sizeof(interval))) == 0) {
            result.timing_applied = true;
        }
    }

    // TCP_KEEPCNT is not available on every Win7 service level. Treat it as
    // best-effort: the frozen 3-probe budget is enforced when the stack
    // supports it; otherwise the system default remains and the safe warning
    // is retained in the result.
    int retries = static_cast<int>(config.retry_count);
    if (setsockopt(socket, IPPROTO_TCP, TCP_KEEPCNT,
                   reinterpret_cast<const char*>(&retries),
                   static_cast<int>(sizeof(retries))) == 0) {
        result.retry_count_applied = true;
    } else if (result.issue == TcpKeepAliveIssue::kNone) {
        result.issue = TcpKeepAliveIssue::kRetryCount;
        result.native_error = WSAGetLastError();
    }
    return result;
}

}  // namespace sutty::net
