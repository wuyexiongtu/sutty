#pragma once

// Small RAII owner for a Winsock socket. The transport and proxy connector
// transfer ownership through this type so every failure path closes exactly
// once, including early returns before libssh2 takes over the socket.

#include <winsock2.h>

namespace sutty::net {

class UniqueSocket {
public:
    UniqueSocket() noexcept = default;
    ~UniqueSocket() { Close(); }

    UniqueSocket(const UniqueSocket&) = delete;
    UniqueSocket& operator=(const UniqueSocket&) = delete;

    UniqueSocket(UniqueSocket&& other) noexcept : socket_(other.socket_) {
        other.socket_ = INVALID_SOCKET;
    }

    UniqueSocket& operator=(UniqueSocket&& other) noexcept {
        if (this != &other) {
            Close();
            socket_ = other.socket_;
            other.socket_ = INVALID_SOCKET;
        }
        return *this;
    }

    bool valid() const noexcept { return socket_ != INVALID_SOCKET; }
    SOCKET get() const noexcept { return socket_; }

    SOCKET Release() noexcept {
        const SOCKET socket = socket_;
        socket_ = INVALID_SOCKET;
        return socket;
    }

    void Reset(SOCKET socket) noexcept {
        Close();
        socket_ = socket;
    }

    void Close() noexcept {
        if (socket_ != INVALID_SOCKET) {
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
        }
    }

private:
    SOCKET socket_ = INVALID_SOCKET;
};

}  // namespace sutty::net
