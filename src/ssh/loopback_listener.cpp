#include "loopback_listener.h"

#include <windows.h>
#include <winsock2.h>

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <string>

#include "net_deadline.h"

namespace sutty::ssh::detail {
namespace {

void SetBridgeError(SshError* error,
                    SshErrorSource source,
                    int code,
                    std::wstring detail) {
    if (error == nullptr) {
        return;
    }
    error->role = SshConnectionRole::kJump;
    error->stage = SshStage::kBridge;
    error->source = source;
    error->code = code;
    error->detail = std::move(detail);
}

void DrainWakeSocket(SOCKET wake_read) noexcept {
    if (wake_read == INVALID_SOCKET) {
        return;
    }
    char buffer[64];
    while (true) {
        const int read = recv(wake_read, buffer, static_cast<int>(sizeof(buffer)), 0);
        if (read > 0) {
            continue;
        }
        break;
    }
}

}  // namespace

bool LoopbackListener::Start(SshError* error) {
    Close();
    port_ = 0;

    SOCKET raw = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (raw == INVALID_SOCKET) {
        const int code = WSAGetLastError();
        SetBridgeError(error, SshErrorSource::kWinsock, code,
                       L"loopback socket failed (" + std::to_wstring(code) + L")");
        return false;
    }
    sutty::net::UniqueSocket listener;
    listener.Reset(raw);

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(listener.get(), reinterpret_cast<sockaddr*>(&address),
             static_cast<int>(sizeof(address))) == SOCKET_ERROR) {
        const int code = WSAGetLastError();
        SetBridgeError(error, SshErrorSource::kWinsock, code,
                       L"loopback bind failed (" + std::to_wstring(code) + L")");
        return false;
    }
    if (listen(listener.get(), 1) == SOCKET_ERROR) {
        const int code = WSAGetLastError();
        SetBridgeError(error, SshErrorSource::kWinsock, code,
                       L"loopback listen failed (" + std::to_wstring(code) +
                           L")");
        return false;
    }

    // The bridge thread accepts through select, so the listener must never
    // block the stop path between select and accept.
    u_long nonBlocking = 1;
    if (ioctlsocket(listener.get(), FIONBIO, &nonBlocking) != 0) {
        const int code = WSAGetLastError();
        SetBridgeError(error, SshErrorSource::kWinsock, code,
                       L"loopback nonblocking failed (" + std::to_wstring(code) +
                           L")");
        return false;
    }

    sockaddr_in bound{};
    int boundLength = static_cast<int>(sizeof(bound));
    if (getsockname(listener.get(), reinterpret_cast<sockaddr*>(&bound),
                    &boundLength) == SOCKET_ERROR) {
        const int code = WSAGetLastError();
        SetBridgeError(error, SshErrorSource::kWinsock, code,
                       L"loopback getsockname failed (" + std::to_wstring(code) +
                           L")");
        return false;
    }
    const std::uint16_t port =
        static_cast<std::uint16_t>(ntohs(bound.sin_port));
    if (port == 0) {
        SetBridgeError(error, SshErrorSource::kInternal,
                       ERROR_INVALID_STATE, L"loopback port is zero");
        return false;
    }

    listener_ = std::move(listener);
    port_ = port;
    return true;
}

bool LoopbackListener::AcceptOnce(unsigned timeout_ms,
                                  const std::atomic<bool>& stop,
                                  SOCKET wake_read,
                                  sutty::net::UniqueSocket* accepted,
                                  SshError* error) {
    if (accepted == nullptr || !listener_.valid()) {
        SetBridgeError(error, SshErrorSource::kInternal,
                       ERROR_INVALID_STATE, L"loopback listener is not active");
        return false;
    }

    // From this point the bridge thread owns the listener. The local owner
    // closes it on every return path, including accept success.
    sutty::net::UniqueSocket listener = std::move(listener_);
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);

    while (!stop.load()) {
        const long long remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())
                .count();
        if (remaining <= 0) {
            SetBridgeError(error, SshErrorSource::kInternal, ERROR_TIMEOUT,
                           L"bridge accept timeout");
            return false;
        }

        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(listener.get(), &readSet);
        if (wake_read != INVALID_SOCKET) {
            FD_SET(wake_read, &readSet);
        }

        timeval wait{};
        const unsigned wait_ms =
            static_cast<unsigned>(std::min<long long>(remaining, 100));
        wait.tv_sec = static_cast<long>(wait_ms / 1000);
        wait.tv_usec = static_cast<long>((wait_ms % 1000) * 1000);
        const int selected = select(0, &readSet, nullptr, nullptr, &wait);
        if (selected == SOCKET_ERROR) {
            if (stop.load()) {
                SetBridgeError(error, SshErrorSource::kInternal,
                               ERROR_OPERATION_ABORTED,
                               L"bridge accept stopped");
                return false;
            }
            const int code = WSAGetLastError();
            SetBridgeError(error, SshErrorSource::kWinsock, code,
                           L"bridge accept select failed (" +
                               std::to_wstring(code) + L")");
            return false;
        }

        if (wake_read != INVALID_SOCKET && FD_ISSET(wake_read, &readSet)) {
            DrainWakeSocket(wake_read);
            if (stop.load()) {
                SetBridgeError(error, SshErrorSource::kInternal,
                               ERROR_OPERATION_ABORTED,
                               L"bridge accept stopped");
                return false;
            }
        }
        if (selected == 0 || !FD_ISSET(listener.get(), &readSet)) {
            continue;
        }

        SOCKET raw = accept(listener.get(), nullptr, nullptr);
        if (raw == INVALID_SOCKET) {
            const int code = WSAGetLastError();
            if (code == WSAEWOULDBLOCK || code == WSAEINTR) {
                continue;
            }
            if (stop.load()) {
                SetBridgeError(error, SshErrorSource::kInternal,
                               ERROR_OPERATION_ABORTED,
                               L"bridge accept stopped");
                return false;
            }
            SetBridgeError(error, SshErrorSource::kWinsock, code,
                           L"bridge accept failed (" + std::to_wstring(code) +
                               L")");
            return false;
        }

        // Accept exactly once and stop listening before the bridge starts
        // carrying bytes. The listener is closed by this local owner on the
        // bridge thread, never by StopAndJoin on another thread.
        listener.Close();

        u_long nonBlocking = 1;
        if (ioctlsocket(raw, FIONBIO, &nonBlocking) != 0) {
            const int code = WSAGetLastError();
            closesocket(raw);
            SetBridgeError(error, SshErrorSource::kWinsock, code,
                           L"bridge accepted socket nonblocking failed (" +
                               std::to_wstring(code) + L")");
            return false;
        }

        sutty::net::UniqueSocket local;
        local.Reset(raw);
        *accepted = std::move(local);
        return true;
    }

    SetBridgeError(error, SshErrorSource::kInternal, ERROR_OPERATION_ABORTED,
                   L"bridge accept stopped");
    return false;
}

void LoopbackListener::Close() noexcept {
    listener_.Close();
}

}  // namespace sutty::ssh::detail
