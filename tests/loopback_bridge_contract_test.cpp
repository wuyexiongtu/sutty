#include "jump_tunnel.h"
#include "loopback_bridge.h"
#include "loopback_listener.h"
#include "socket_handle.h"

#include <windows.h>
#include <winsock2.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <string>
#include <thread>

namespace {

using sutty::ssh::HostKeyInfo;
using sutty::ssh::LoopbackBridge;
using sutty::ssh::SshAuthMethod;
using sutty::ssh::SshConnectionRole;
using sutty::ssh::SshError;
using sutty::ssh::SshErrorSource;
using sutty::ssh::SshHostKeyVerdict;
using sutty::ssh::SshJumpHopConfig;
using sutty::ssh::SshJumpTunnel;
using sutty::ssh::SshStage;
using sutty::ssh::detail::LoopbackListener;
using sutty::net::UniqueSocket;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

bool CheckError(const char* label,
                const SshError& error,
                SshStage stage,
                SshErrorSource source) {
    bool ok = true;
    ok &= CheckBool((std::string(label) + ".stage").c_str(),
                    error.stage == stage, true);
    ok &= CheckBool((std::string(label) + ".source").c_str(),
                    error.source == source, true);
    ok &= CheckBool((std::string(label) + ".role").c_str(),
                    error.role == SshConnectionRole::kJump, true);
    return ok;
}

class WsaGuard {
public:
    WsaGuard() {
        WSADATA data{};
        started_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~WsaGuard() {
        if (started_) {
            WSACleanup();
        }
    }

    bool started() const noexcept { return started_; }

private:
    bool started_ = false;
};

SOCKET ConnectLoopback(std::uint16_t port, unsigned timeout_ms) {
    SOCKET raw = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (raw == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }

    u_long nonBlocking = 1;
    if (ioctlsocket(raw, FIONBIO, &nonBlocking) != 0) {
        closesocket(raw);
        return INVALID_SOCKET;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    const int result = connect(raw, reinterpret_cast<sockaddr*>(&address),
                               static_cast<int>(sizeof(address)));
    if (result != 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
        closesocket(raw);
        return INVALID_SOCKET;
    }

    fd_set writeSet;
    FD_ZERO(&writeSet);
    FD_SET(raw, &writeSet);
    timeval wait{};
    wait.tv_sec = static_cast<long>(timeout_ms / 1000);
    wait.tv_usec = static_cast<long>((timeout_ms % 1000) * 1000);
    if (select(0, nullptr, &writeSet, nullptr, &wait) <= 0) {
        closesocket(raw);
        return INVALID_SOCKET;
    }

    int socketError = 0;
    int length = static_cast<int>(sizeof(socketError));
    if (getsockopt(raw, SOL_SOCKET, SO_ERROR,
                   reinterpret_cast<char*>(&socketError), &length) != 0 ||
        socketError != 0) {
        closesocket(raw);
        return INVALID_SOCKET;
    }

    u_long blocking = 0;
    ioctlsocket(raw, FIONBIO, &blocking);
    return raw;
}

bool PortIsAccepting(std::uint16_t port) {
    SOCKET socket = ConnectLoopback(port, 50);
    if (socket == INVALID_SOCKET) {
        return false;
    }
    closesocket(socket);
    return true;
}

bool BindPort(std::uint16_t port) {
    SOCKET raw = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (raw == INVALID_SOCKET) {
        return false;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    const bool bound =
        bind(raw, reinterpret_cast<sockaddr*>(&address),
             static_cast<int>(sizeof(address))) == 0;
    closesocket(raw);
    return bound;
}

std::wstring Environment(const wchar_t* name) {
    wchar_t value[1024]{};
    const DWORD length = GetEnvironmentVariableW(
        name, value, static_cast<DWORD>(std::size(value)));
    if (length == 0 || length >= std::size(value)) {
        return {};
    }
    return std::wstring(value, length);
}

std::uint16_t EnvironmentPort(const wchar_t* name,
                              std::uint16_t fallback,
                              bool* valid) {
    const std::wstring text = Environment(name);
    if (text.empty()) {
        *valid = true;
        return fallback;
    }
    wchar_t* end = nullptr;
    const unsigned long value = std::wcstoul(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != L'\0' || value == 0 || value > 65535) {
        *valid = false;
        return 0;
    }
    *valid = true;
    return static_cast<std::uint16_t>(value);
}

bool TestListenerAcceptOnce() {
    LoopbackListener listener;
    SshError error;
    bool ok = CheckBool("listener.start", listener.Start(&error), true);
    const std::uint16_t port = listener.port();
    ok &= CheckBool("listener.port", port != 0, true);

    std::atomic<bool> stop{false};
    UniqueSocket accepted;
    SshError accept_error;
    bool accepted_ok = false;
    std::thread accept_thread([&]() {
        accepted_ok = listener.AcceptOnce(1000, stop, INVALID_SOCKET,
                                          &accepted, &accept_error);
    });

    SOCKET client = ConnectLoopback(port, 1000);
    ok &= CheckBool("listener.client", client != INVALID_SOCKET, true);
    accept_thread.join();
    ok &= CheckBool("listener.accept", accepted_ok, true);
    ok &= CheckBool("listener.local", accepted.valid(), true);
    ok &= CheckBool("listener.port_retained", listener.port() == port, true);
    ok &= CheckBool("listener.closed_after_accept", PortIsAccepting(port),
                    false);

    // A second AcceptOnce must reject a listener that already ended.
    UniqueSocket second;
    SshError second_error;
    ok &= CheckBool("listener.second_accept",
                    listener.AcceptOnce(100, stop, INVALID_SOCKET, &second,
                                        &second_error),
                    false);
    ok &= CheckBool("listener.second_role",
                    second_error.role == SshConnectionRole::kJump, true);

    accepted.Close();
    if (client != INVALID_SOCKET) {
        closesocket(client);
    }
    listener.Close();
    return ok;
}

bool TestListenerTimeout() {
    LoopbackListener listener;
    SshError error;
    bool ok = CheckBool("timeout.start", listener.Start(&error), true);
    const std::uint16_t port = listener.port();
    std::atomic<bool> stop{false};
    UniqueSocket accepted;
    SshError accept_error;
    const auto began = std::chrono::steady_clock::now();
    ok &= CheckBool("timeout.accept",
                    listener.AcceptOnce(60, stop, INVALID_SOCKET, &accepted,
                                        &accept_error),
                    false);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - began)
                             .count();
    ok &= CheckBool("timeout.bounded", elapsed < 1000, true);
    ok &= CheckError("timeout.error", accept_error, SshStage::kBridge,
                     SshErrorSource::kInternal);
    ok &= CheckBool("timeout.code", accept_error.code == ERROR_TIMEOUT, true);
    ok &= CheckBool("timeout.detail",
                    accept_error.detail.find(L"timeout") !=
                        std::wstring::npos,
                    true);
    ok &= CheckBool("timeout.port_closed", PortIsAccepting(port), false);
    ok &= CheckBool("timeout.port_released", BindPort(port), true);
    return ok;
}

bool TestListenerStop() {
    LoopbackListener listener;
    SshError error;
    bool ok = CheckBool("stop.start", listener.Start(&error), true);
    const std::uint16_t port = listener.port();
    std::atomic<bool> stop{false};
    UniqueSocket accepted;
    SshError accept_error;
    bool accept_ok = true;
    std::thread accept_thread([&]() {
        accept_ok = listener.AcceptOnce(2000, stop, INVALID_SOCKET, &accepted,
                                        &accept_error);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto began = std::chrono::steady_clock::now();
    stop.store(true);
    accept_thread.join();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - began)
                             .count();
    ok &= CheckBool("stop.accept", accept_ok, false);
    ok &= CheckBool("stop.bounded", elapsed < 1000, true);
    ok &= CheckError("stop.error", accept_error, SshStage::kBridge,
                     SshErrorSource::kInternal);
    ok &= CheckBool("stop.port_closed", PortIsAccepting(port), false);
    ok &= CheckBool("stop.port_released", BindPort(port), true);
    return ok;
}

bool TestListenerWakeEmptyDatagram() {
    SOCKET wake = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (wake == INVALID_SOCKET) {
        return false;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(wake, reinterpret_cast<sockaddr*>(&address),
             static_cast<int>(sizeof(address))) != 0) {
        closesocket(wake);
        return false;
    }
    // A blocking wake socket turns a continued recv after an empty datagram
    // into a stall; the receive timeout only bounds that failure mode.
    DWORD receive_timeout = 500;
    setsockopt(wake, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&receive_timeout),
               static_cast<int>(sizeof(receive_timeout)));
    int length = static_cast<int>(sizeof(address));
    if (getsockname(wake, reinterpret_cast<sockaddr*>(&address), &length) !=
        0) {
        closesocket(wake);
        return false;
    }

    LoopbackListener listener;
    SshError error;
    bool ok = CheckBool("wake.start", listener.Start(&error), true);
    if (!ok) {
        closesocket(wake);
        return false;
    }

    const char wake_byte = 1;
    if (sendto(wake, &wake_byte, 0, 0,
               reinterpret_cast<const sockaddr*>(&address),
               static_cast<int>(sizeof(address))) == SOCKET_ERROR) {
        closesocket(wake);
        listener.Close();
        return false;
    }

    std::atomic<bool> stop{false};
    UniqueSocket accepted;
    SshError accept_error;
    const auto began = std::chrono::steady_clock::now();
    const bool accepted_ok =
        listener.AcceptOnce(80, stop, wake, &accepted, &accept_error);
    const long long elapsed = std::chrono::duration_cast<
                                  std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - began)
                                  .count();
    closesocket(wake);

    ok &= CheckBool("wake.accept", accepted_ok, false);
    ok &= CheckBool("wake.bounded", elapsed < 350, true);
    ok &= CheckError("wake.error", accept_error, SshStage::kBridge,
                     SshErrorSource::kInternal);
    ok &= CheckBool("wake.code", accept_error.code == ERROR_TIMEOUT, true);
    return ok;
}

bool TestBridgeValidation() {
    SshJumpTunnel tunnel;
    LoopbackBridge bridge;
    SshError error;
    bool ok = CheckBool("validate.empty",
                        bridge.Start(tunnel, L"", 22, &error), false);
    ok &= CheckError("validate.empty_error", error, SshStage::kDirectTcpip,
                     SshErrorSource::kConfig);
    ok &= CheckBool("validate.empty_port", bridge.local_port() == 0, true);
    ok &= CheckBool("validate.empty_inactive", bridge.active(), false);

    SshError port_error;
    ok &= CheckBool("validate.port",
                    bridge.Start(tunnel, L"target.example", 0, &port_error),
                    false);
    ok &= CheckError("validate.port_error", port_error,
                     SshStage::kDirectTcpip, SshErrorSource::kConfig);
    ok &= CheckBool("validate.port_code", port_error.code == 87, true);

    SshError unopened_error;
    ok &= CheckBool("validate.unopened",
                    bridge.Start(tunnel, L"target.example", 22,
                                 &unopened_error),
                    false);
    ok &= CheckError("validate.unopened_error", unopened_error,
                     SshStage::kDirectTcpip, SshErrorSource::kInternal);
    ok &= CheckBool("validate.unopened_detail",
                    unopened_error.detail.find(L"authenticated") !=
                        std::wstring::npos,
                    true);
    ok &= CheckBool("validate.unopened_inactive", bridge.active(), false);
    ok &= CheckBool("validate.unopened_finished", bridge.finished(), false);

    SshError wait_error;
    ok &= CheckBool("validate.wait", bridge.WaitAndJoin(10, &wait_error),
                    false);
    ok &= CheckError("validate.wait_error", wait_error, SshStage::kBridge,
                     SshErrorSource::kInternal);
    bridge.StopAndJoin();
    return ok;
}

bool TestReleaseIdempotent() {
    LoopbackBridge bridge;
    bridge.StopAndJoin();
    bridge.StopAndJoin();
    bool ok = CheckBool("idem.inactive", bridge.active(), false);
    ok &= CheckBool("idem.finished", bridge.finished(), false);
    ok &= CheckBool("idem.success", bridge.success(), false);
    ok &= CheckBool("idem.port", bridge.local_port() == 0, true);
    SshError error;
    ok &= CheckBool("idem.wait", bridge.WaitAndJoin(10, &error), false);
    bridge.StopAndJoin();
    bridge.StopAndJoin();
    ok &= CheckBool("idem.wait_finished", bridge.finished(), false);
    ok &= CheckBool("idem.wait_inactive", bridge.active(), false);
    return ok;
}

// AUD-30: a repeated release must not ioctlsocket a handle recycled after the
// tunnel closed. Nonblocking recv reports WSAEWOULDBLOCK; a polluted blocking
// socket reports WSAETIMEDOUT under SO_RCVTIMEO instead.
bool RecycledHandleUntouched(LoopbackBridge& bridge,
                             std::uintptr_t stale_handle) {
    if (stale_handle == 0) {
        return true;
    }
    UniqueSocket recycled;
    for (int attempt = 0; attempt < 32; ++attempt) {
        SOCKET raw = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (raw == INVALID_SOCKET) {
            return false;
        }
        if (static_cast<std::uintptr_t>(raw) == stale_handle) {
            recycled.Reset(raw);
            break;
        }
        closesocket(raw);
    }
    if (!recycled.valid()) {
        std::printf("real.recycle_skipped=1\n");
        return true;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(recycled.get(), reinterpret_cast<sockaddr*>(&address),
             static_cast<int>(sizeof(address))) != 0) {
        return false;
    }
    u_long nonBlocking = 1;
    if (ioctlsocket(recycled.get(), FIONBIO, &nonBlocking) != 0) {
        return false;
    }
    DWORD timeout = 200;
    setsockopt(recycled.get(), SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<char*>(&timeout),
               static_cast<int>(sizeof(timeout)));
    bridge.StopAndJoin();
    char buffer[8];
    const int received = recv(recycled.get(), buffer,
                              static_cast<int>(sizeof(buffer)), 0);
    const int code = WSAGetLastError();
    return received == SOCKET_ERROR && code == WSAEWOULDBLOCK;
}

bool TestRealBridge(bool* ran, bool* timeout_ran) {
    *ran = false;
    *timeout_ran = false;
    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    const std::wstring key = Environment(L"SUTTY_TEST_SSH_KEY");
    const std::wstring password = Environment(L"SUTTY_TEST_SSH_PASSWORD");
    if (host.empty() || user.empty() || (key.empty() && password.empty())) {
        return true;
    }

    bool valid = true;
    const std::uint16_t jump_port = EnvironmentPort(
        L"SUTTY_TEST_SSH_PORT", 22, &valid);
    std::uint16_t target_port = EnvironmentPort(
        L"SUTTY_TEST_TARGET_PORT", jump_port, &valid);
    std::wstring target_host = Environment(L"SUTTY_TEST_TARGET_HOST");
    if (target_host.empty()) {
        target_host = L"127.0.0.1";
    }
    if (!valid || jump_port == 0 || target_port == 0) {
        std::printf("real.port_invalid=1\n");
        return false;
    }
    *ran = true;

    SshJumpHopConfig jump;
    jump.endpoint.host = host;
    jump.endpoint.port = jump_port;
    jump.endpoint.user = user;
    jump.endpoint.connect_timeout_ms = 30000;
    jump.endpoint.host_key_verifier = [](const HostKeyInfo&) {
        return SshHostKeyVerdict::kAccept;
    };
    if (!key.empty()) {
        jump.auth.method = SshAuthMethod::kPublicKey;
        jump.auth.private_key_path = key;
    } else {
        jump.auth.method = SshAuthMethod::kPassword;
        jump.auth.password = password;
    }

    SshJumpTunnel tunnel;
    SshError error;
    if (!tunnel.Open(jump, &error)) {
        std::printf("real.jump_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        return false;
    }
    bool ok = CheckBool("real.tunnel", tunnel.opened(), true);

    LoopbackBridge bridge;
    SshError start_error;
    const bool started = bridge.Start(tunnel, target_host, target_port,
                                      &start_error);
    ok &= CheckBool("real.start", started, true);
    if (!started) {
        std::printf("real.start_failure=%ls\n",
                    sutty::ssh::FormatSshError(start_error).c_str());
        tunnel.Close();
        return false;
    }

    const std::uint16_t local_port = bridge.local_port();
    ok &= CheckBool("real.local_port", local_port != 0, true);
    ok &= CheckBool("real.active", bridge.active(), true);

    SOCKET client = ConnectLoopback(local_port, 2000);
    ok &= CheckBool("real.client_connect", client != INVALID_SOCKET, true);
    if (client != INVALID_SOCKET) {
        DWORD timeout = 5000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<char*>(&timeout),
                   static_cast<int>(sizeof(timeout)));

        char banner[512]{};
        const int read = recv(client, banner,
                              static_cast<int>(sizeof(banner) - 1), 0);
        ok &= CheckBool("real.banner_read", read > 0, true);
        ok &= CheckBool("real.banner_ssh",
                        read > 8 && std::string(banner, 8) == "SSH-2.0-",
                        true);

        const char probe[] = "SSH-2.0-SuttyBridgeProbe\r\n";
        const int sent = send(client, probe,
                              static_cast<int>(sizeof(probe) - 1), 0);
        ok &= CheckBool("real.probe_sent", sent > 0, true);

        char reply[256];
        const int reply_read = recv(client, reply,
                                    static_cast<int>(sizeof(reply)), 0);
        ok &= CheckBool("real.kex_reply", reply_read > 0, true);
        closesocket(client);
    }

    SshError wait_error;
    const bool joined = bridge.WaitAndJoin(6000, &wait_error);
    ok &= CheckBool("real.wait", joined, true);
    if (!joined) {
        std::printf("real.wait_failure=%ls\n",
                    sutty::ssh::FormatSshError(wait_error).c_str());
    }
    ok &= CheckBool("real.success", bridge.success(), true);
    ok &= CheckBool("real.inactive", bridge.active(), false);
    ok &= CheckBool("real.port_closed", PortIsAccepting(local_port), false);
    ok &= CheckBool("real.tunnel_after_bridge", tunnel.opened(), true);

    // P2-05c-4a: cancel an active bridge before any target client connects.
    // StopAndJoin must wake the accept wait, release the one-shot listener and
    // leave the jump tunnel usable for the next bridge.
    LoopbackBridge cancel_bridge;
    SshError cancel_start_error;
    const bool cancel_started =
        cancel_bridge.Start(tunnel, target_host, target_port,
                            &cancel_start_error);
    ok &= CheckBool("real.cancel_start", cancel_started, true);
    if (cancel_started) {
        const std::uint16_t cancel_port = cancel_bridge.local_port();
        cancel_bridge.StopAndJoin();
        ok &= CheckBool("real.cancel_inactive", cancel_bridge.active(), false);
        ok &= CheckBool("real.cancel_port_closed",
                        PortIsAccepting(cancel_port), false);
        ok &= CheckBool("real.cancel_port_released", BindPort(cancel_port),
                        true);
        ok &= CheckBool("real.cancel_tunnel_after", tunnel.opened(), true);
    }

    // A direct-tcpip failure must be a jump-role direct_tcpip error and must
    // never create a local listener.
    LoopbackBridge failure_bridge;
    SshError failure_error;
    ok &= CheckBool("real.direct_failure",
                    failure_bridge.Start(tunnel, L"127.0.0.1", 1,
                                         &failure_error),
                    false);
    ok &= CheckError("real.direct_error", failure_error,
                     SshStage::kDirectTcpip, SshErrorSource::kLibssh2);
    ok &= CheckBool("real.direct_port", failure_bridge.local_port() == 0,
                    true);
    ok &= CheckBool("real.direct_inactive", failure_bridge.active(), false);

    // Five-second accept timeout: no local target joins this bridge.
    LoopbackBridge timeout_bridge;
    SshError timeout_start_error;
    const bool timeout_started =
        timeout_bridge.Start(tunnel, target_host, target_port,
                             &timeout_start_error);
    ok &= CheckBool("real.timeout_start", timeout_started, true);
    if (timeout_started) {
        *timeout_ran = true;
        const std::uint16_t timeout_port = timeout_bridge.local_port();
        SshError timeout_error;
        const bool timeout_joined =
            timeout_bridge.WaitAndJoin(7000, &timeout_error);
        ok &= CheckBool("real.timeout_join", timeout_joined, false);
        ok &= CheckError("real.timeout_error", timeout_error,
                         SshStage::kBridge, SshErrorSource::kInternal);
        ok &= CheckBool("real.timeout_detail",
                        timeout_error.detail.find(L"timeout") !=
                            std::wstring::npos,
                        true);
        ok &= CheckBool("real.timeout_port_closed",
                        PortIsAccepting(timeout_port), false);
        timeout_bridge.StopAndJoin();
    }

    // AUD-30: WaitAndJoin already released the resources; StopAndJoin and the
    // destructor repeat the release and must keep the terminal state intact.
    const std::uintptr_t stale_jump_handle = tunnel.socket();
    bridge.StopAndJoin();
    bridge.StopAndJoin();
    ok &= CheckBool("real.repeat_success", bridge.success(), true);
    ok &= CheckBool("real.repeat_finished", bridge.finished(), true);
    ok &= CheckBool("real.repeat_inactive", bridge.active(), false);
    ok &= CheckBool("real.repeat_tunnel", tunnel.opened(), true);

    tunnel.Close();
    ok &= CheckBool("real.recycle_untouched",
                    RecycledHandleUntouched(bridge, stale_jump_handle), true);
    return ok;
}

}  // namespace

int wmain() {
    WsaGuard wsa;
    if (!wsa.started()) {
        std::printf("loopback_bridge local=0 real=0 exit=1\n");
        return 1;
    }

    bool real_ran = false;
    bool timeout_ran = false;
    bool ok = true;
    ok &= TestListenerAcceptOnce();
    ok &= TestListenerTimeout();
    ok &= TestListenerWakeEmptyDatagram();
    ok &= TestListenerStop();
    ok &= TestBridgeValidation();
    ok &= TestReleaseIdempotent();
    ok &= TestRealBridge(&real_ran, &timeout_ran);

    std::printf(
        "loopback_bridge local=1 real=%d accept_timeout=%d exit=%d\n",
        real_ran ? 1 : 0, timeout_ran ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
