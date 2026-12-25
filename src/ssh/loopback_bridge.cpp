#include "loopback_bridge.h"

#include <windows.h>
#include <winsock2.h>

#include <libssh2.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jump_tunnel.h"
#include "loopback_listener.h"
#include "net_deadline.h"
#include "release_retry.h"
#include "socket_handle.h"

namespace sutty::ssh {
namespace {

constexpr std::size_t kBridgeBufferLimit = 64 * 1024;
constexpr unsigned kAcceptTimeoutMs = 5 * 1000;
constexpr int kChannelCloseTimeoutMs = 1000;
constexpr int kBridgeSelectWaitMs = 100;

bool IsLocalReset(int code) noexcept {
    // A local terminal that closes with unread inbound bytes makes Winsock
    // report a reset. Treat it as an intentional local close: flush pending
    // writes to the SSH channel, send EOF, and finish without surfacing a
    // bridge failure.
    return code == WSAECONNRESET || code == WSAECONNABORTED;
}

void SetJumpError(SshError* error,
                  SshStage stage,
                  SshErrorSource source,
                  int code,
                  std::wstring detail) {
    if (error == nullptr) {
        return;
    }
    error->role = SshConnectionRole::kJump;
    error->stage = stage;
    error->source = source;
    error->code = code;
    error->detail = std::move(detail);
}

std::wstring Libssh2Detail(_LIBSSH2_SESSION* session, const wchar_t* action) {
    std::wstring detail(action);
    if (session == nullptr) {
        detail += L": no libssh2 session";
        return detail;
    }
    char* message = nullptr;
    int message_length = 0;
    const int code =
        libssh2_session_last_error(session, &message, &message_length, 0);
    detail += L": libssh2=";
    detail += std::to_wstring(code);
    if (message != nullptr && message_length > 0) {
        detail += L" ";
        detail += sutty::net::Utf8ToWide(std::string_view(
            message, static_cast<std::size_t>(message_length)));
    }
    return detail;
}

void SetLibssh2Error(SshError* error,
                     SshStage stage,
                     _LIBSSH2_SESSION* session,
                     int code,
                     const wchar_t* action) {
    SetJumpError(error, stage, SshErrorSource::kLibssh2, code,
                 Libssh2Detail(session, action));
}

bool WideToUtf8(std::wstring_view text, std::string* output) {
    if (output == nullptr || text.empty() ||
        text.size() > static_cast<std::size_t>(INT_MAX)) {
        return false;
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
        static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        return false;
    }
    std::string converted(static_cast<std::size_t>(length), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
        static_cast<int>(text.size()), converted.data(), length, nullptr,
        nullptr);
    if (written != length) {
        return false;
    }
    *output = std::move(converted);
    return true;
}

// Stop is delivered through a loopback UDP pair so the bridge select wakes
// immediately. No TCP listener/port is exposed for this control channel, and
// neither socket is shared with the jump or target data path.
class WakePair final {
public:
    bool Start(SshError* error) {
        Close();
        SOCKET read = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (read == INVALID_SOCKET) {
            const int code = WSAGetLastError();
            SetJumpError(error, SshStage::kBridge, SshErrorSource::kWinsock,
                         code,
                         L"bridge wake socket failed (" +
                             std::to_wstring(code) + L")");
            return false;
        }
        sutty::net::UniqueSocket readSocket;
        readSocket.Reset(read);

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (bind(readSocket.get(), reinterpret_cast<sockaddr*>(&address),
                 static_cast<int>(sizeof(address))) == SOCKET_ERROR) {
            const int code = WSAGetLastError();
            SetJumpError(error, SshStage::kBridge, SshErrorSource::kWinsock,
                         code,
                         L"bridge wake bind failed (" + std::to_wstring(code) +
                             L")");
            return false;
        }

        u_long nonBlocking = 1;
        if (ioctlsocket(readSocket.get(), FIONBIO, &nonBlocking) != 0) {
            const int code = WSAGetLastError();
            SetJumpError(error, SshStage::kBridge, SshErrorSource::kWinsock,
                         code,
                         L"bridge wake nonblocking failed (" +
                             std::to_wstring(code) + L")");
            return false;
        }

        sockaddr_in bound{};
        int boundLength = static_cast<int>(sizeof(bound));
        if (getsockname(readSocket.get(), reinterpret_cast<sockaddr*>(&bound),
                        &boundLength) == SOCKET_ERROR) {
            const int code = WSAGetLastError();
            SetJumpError(error, SshStage::kBridge, SshErrorSource::kWinsock,
                         code,
                         L"bridge wake getsockname failed (" +
                             std::to_wstring(code) + L")");
            return false;
        }
        address_ = bound;

        SOCKET write = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (write == INVALID_SOCKET) {
            const int code = WSAGetLastError();
            SetJumpError(error, SshStage::kBridge, SshErrorSource::kWinsock,
                         code,
                         L"bridge wake writer failed (" +
                             std::to_wstring(code) + L")");
            return false;
        }

        read_ = std::move(readSocket);
        write_.Reset(write);
        return true;
    }

    void Signal() noexcept {
        if (!write_.valid()) {
            return;
        }
        const char token = 1;
        sendto(write_.get(), &token, 1, 0,
               reinterpret_cast<const sockaddr*>(&address_),
               static_cast<int>(sizeof(address_)));
    }

    SOCKET read_socket() const noexcept { return read_.get(); }

    void Close() noexcept {
        read_.Close();
        write_.Close();
    }

private:
    sutty::net::UniqueSocket read_;
    sutty::net::UniqueSocket write_;
    sockaddr_in address_{};
};

void Append(std::vector<char>& buffer, const char* data, std::size_t size) {
    buffer.insert(buffer.end(), data, data + size);
}

void Consume(std::vector<char>& buffer, std::size_t size) {
    buffer.erase(buffer.begin(),
                 buffer.begin() + static_cast<std::ptrdiff_t>(size));
}

void DrainWake(SOCKET wake_read, const std::atomic<bool>& stop) noexcept {
    if (wake_read == INVALID_SOCKET) {
        return;
    }
    char buffer[64];
    while (true) {
        const int read = recv(wake_read, buffer, static_cast<int>(sizeof(buffer)),
                              0);
        if (read > 0) {
            continue;
        }
        break;
    }
    (void)stop;
}

}  // namespace

struct LoopbackBridge::Impl {
    detail::LoopbackListener listener;
    WakePair wake;
    _LIBSSH2_SESSION* session = nullptr;
    _LIBSSH2_CHANNEL* channel = nullptr;
    SOCKET jump_socket = INVALID_SOCKET;
    std::thread thread;
    std::atomic<bool> stop{false};
    std::atomic<bool> accepted{false};

    mutable std::mutex mutex;
    std::condition_variable finished_cv;
    bool finished = false;
    bool success = false;
    SshError terminal_error;

    bool active() const noexcept { return thread.joinable(); }

    void Finish(bool ok, const SshError& failure_error) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            finished = true;
            success = ok;
            terminal_error = failure_error;
            if (ok) {
                terminal_error.Clear();
            }
        }
        finished_cv.notify_all();
    }

    void ReleaseChannel() noexcept {
        if (channel == nullptr) {
            return;
        }
        if (session == nullptr) {
            channel = nullptr;
            return;
        }
        libssh2_session_set_blocking(session, 1);
        libssh2_session_set_timeout(session, kChannelCloseTimeoutMs);
        (void)libssh2_channel_send_eof(channel);
        (void)libssh2_channel_close(channel);
        auto release_channel = [](void* value) {
            return libssh2_channel_free(
                static_cast<LIBSSH2_CHANNEL*>(value));
        };
        // A failed free leaves the channel owned by libssh2. Retry a bounded
        // number of times; on persistent EAGAIN keep the pointer for the next
        // ReleaseResources call instead of silently losing it.
        const detail::ReleaseAttempt release =
            detail::RetryRelease(channel, release_channel, 3);
        if (release.released) {
            channel = nullptr;
        }
    }

    void ReleaseResources() noexcept {
        ReleaseChannel();
        listener.Close();
        wake.Close();
        if (jump_socket != INVALID_SOCKET) {
            // libssh2 owns the jump socket, but the bridge may have left it in
            // nonblocking mode. Restore blocking so the jump tunnel's Close()
            // can perform its normal libssh2 disconnect path.
            u_long blocking = 0;
            ioctlsocket(jump_socket, FIONBIO, &blocking);
        }
        // AUD-30: release is repeated by StopAndJoin/destructor after
        // WaitAndJoin; a stale handle value could already belong to an
        // unrelated socket. Keep session only while a channel free retry
        // is still pending.
        jump_socket = INVALID_SOCKET;
        if (channel == nullptr) {
            session = nullptr;
        }
    }

    void Run() {
        try {
            sutty::net::UniqueSocket local;
            SshError accept_error;
            if (!listener.AcceptOnce(kAcceptTimeoutMs, stop,
                                     wake.read_socket(), &local, &accept_error)) {
                Finish(false, accept_error);
                return;
            }

            accepted.store(true);
            // ReleaseResources restores the jump socket to blocking mode for
            // the tunnel's disconnect path. A restarted bridge reuses that
            // socket, so explicitly switch it back to nonblocking before the
            // pump calls libssh2 channel read/write.
            if (jump_socket != INVALID_SOCKET) {
                u_long nonblocking = 1;
                (void)ioctlsocket(jump_socket, FIONBIO, &nonblocking);
            }
            if (session != nullptr) {
                libssh2_session_set_blocking(session, 0);
            }

            SshError pump_error;
            const bool ok = Pump(local, &pump_error);
            Finish(ok, pump_error);
        } catch (...) {
            SshError caught;
            SetJumpError(&caught, SshStage::kBridge, SshErrorSource::kInternal,
                         ERROR_NOT_ENOUGH_MEMORY,
                         L"bridge worker allocation failed");
            Finish(false, caught);
        }
    }

    bool Pump(sutty::net::UniqueSocket& local, SshError* error) {
        std::vector<char> toRemote;
        std::vector<char> toLocal;
        bool localReadClosed = false;
        bool remoteReadClosed = false;
        bool localWriteClosed = false;
        bool remoteEofSent = false;

        while (true) {
            if (stop.load()) {
                SetJumpError(error, SshStage::kBridge,
                             SshErrorSource::kInternal,
                             ERROR_OPERATION_ABORTED, L"bridge stopped");
                return false;
            }

            if (!remoteReadClosed && toLocal.size() < kBridgeBufferLimit) {
                while (toLocal.size() < kBridgeBufferLimit) {
                    char buffer[4096];
                    const auto read = libssh2_channel_read(
                        channel, buffer, static_cast<int>(sizeof(buffer)));
                    if (read > 0) {
                        Append(toLocal, buffer, static_cast<std::size_t>(read));
                        continue;
                    }
                    if (read == 0) {
                        if (libssh2_channel_eof(channel) == 1) {
                            remoteReadClosed = true;
                        }
                        break;
                    }
                    if (read == LIBSSH2_ERROR_EAGAIN) {
                        break;
                    }
                    SetLibssh2Error(error, SshStage::kBridge, session,
                                    static_cast<int>(read),
                                    L"bridge channel read failed");
                    return false;
                }
            }

            while (!toLocal.empty()) {
                const int chunk = static_cast<int>(
                    std::min<std::size_t>(toLocal.size(), 8192));
                const int sent = send(local.get(), toLocal.data(), chunk, 0);
                if (sent > 0) {
                    Consume(toLocal, static_cast<std::size_t>(sent));
                    continue;
                }
                if (sent == 0) {
                    break;
                }
                const int code = WSAGetLastError();
                if (code == WSAEWOULDBLOCK) {
                    break;
                }
                if (IsLocalReset(code)) {
                    toLocal.clear();
                    localReadClosed = true;
                    localWriteClosed = true;
                    remoteReadClosed = true;
                    break;
                }
                SetJumpError(error, SshStage::kBridge, SshErrorSource::kWinsock,
                             code, L"bridge local send failed");
                return false;
            }

            if (remoteReadClosed && toLocal.empty() && !localWriteClosed) {
                if (shutdown(local.get(), SD_SEND) == SOCKET_ERROR) {
                    const int code = WSAGetLastError();
                    SetJumpError(error, SshStage::kBridge,
                                 SshErrorSource::kWinsock, code,
                                 L"bridge local shutdown failed");
                    return false;
                }
                localWriteClosed = true;
            }

            if (!localReadClosed && toRemote.size() < kBridgeBufferLimit) {
                while (toRemote.size() < kBridgeBufferLimit) {
                    char buffer[4096];
                    const int read = recv(local.get(), buffer,
                                          static_cast<int>(sizeof(buffer)), 0);
                    if (read > 0) {
                        Append(toRemote, buffer, static_cast<std::size_t>(read));
                        continue;
                    }
                    if (read == 0) {
                        localReadClosed = true;
                        break;
                    }
                    const int code = WSAGetLastError();
                    if (code == WSAEWOULDBLOCK) {
                        break;
                    }
                    if (IsLocalReset(code)) {
                        toLocal.clear();
                        localReadClosed = true;
                        localWriteClosed = true;
                        remoteReadClosed = true;
                        break;
                    }
                    SetJumpError(error, SshStage::kBridge,
                                 SshErrorSource::kWinsock, code,
                                 L"bridge local receive failed");
                    return false;
                }
            }

            while (!toRemote.empty()) {
                const auto written = libssh2_channel_write(
                    channel, toRemote.data(), toRemote.size());
                if (written > 0) {
                    Consume(toRemote, static_cast<std::size_t>(written));
                    continue;
                }
                if (written == 0 || written == LIBSSH2_ERROR_EAGAIN) {
                    break;
                }
                SetLibssh2Error(error, SshStage::kBridge, session,
                                static_cast<int>(written),
                                L"bridge channel write failed");
                return false;
            }

            if (localReadClosed && toRemote.empty() && !remoteEofSent) {
                const int result = libssh2_channel_send_eof(channel);
                if (result == 0) {
                    remoteEofSent = true;
                } else if (result != LIBSSH2_ERROR_EAGAIN) {
                    SetLibssh2Error(error, SshStage::kBridge, session, result,
                                    L"bridge channel EOF failed");
                    return false;
                }
            }

            if (remoteReadClosed && localReadClosed && toRemote.empty() &&
                toLocal.empty() && localWriteClosed && remoteEofSent) {
                return true;
            }

            fd_set readSet;
            fd_set writeSet;
            FD_ZERO(&readSet);
            FD_ZERO(&writeSet);
            // A full remote channel window keeps the TCP socket writable even
            // though libssh2_channel_write returns EAGAIN. Do not select on
            // jump socket writability in that case; wait for readability so the
            // incoming window adjust can be processed instead of busy-spinning.
            const bool channelWindowFull =
                !toRemote.empty() &&
                libssh2_channel_window_write(channel) == 0;
            const bool waitJumpRead =
                !remoteReadClosed && toLocal.size() < kBridgeBufferLimit;
            const bool waitJumpWrite =
                !toRemote.empty() ? !channelWindowFull
                                  : (localReadClosed && !remoteEofSent);
            const bool waitLocalRead =
                !localReadClosed && toRemote.size() < kBridgeBufferLimit;
            const bool waitLocalWrite = !toLocal.empty();
            if (waitJumpRead && jump_socket != INVALID_SOCKET) {
                FD_SET(jump_socket, &readSet);
            }
            if (waitJumpWrite && jump_socket != INVALID_SOCKET) {
                FD_SET(jump_socket, &writeSet);
            }
            if (waitLocalRead) {
                FD_SET(local.get(), &readSet);
            }
            if (waitLocalWrite) {
                FD_SET(local.get(), &writeSet);
            }
            if (wake.read_socket() != INVALID_SOCKET) {
                FD_SET(wake.read_socket(), &readSet);
            }

            timeval wait{};
            wait.tv_sec = 0;
            wait.tv_usec = kBridgeSelectWaitMs * 1000;
            const int selected =
                select(0, &readSet, &writeSet, nullptr, &wait);
            if (selected == SOCKET_ERROR) {
                if (stop.load()) {
                    SetJumpError(error, SshStage::kBridge,
                                 SshErrorSource::kInternal,
                                 ERROR_OPERATION_ABORTED, L"bridge stopped");
                    return false;
                }
                const int code = WSAGetLastError();
                SetJumpError(error, SshStage::kBridge, SshErrorSource::kWinsock,
                             code, L"bridge select failed");
                return false;
            }
            if (wake.read_socket() != INVALID_SOCKET &&
                FD_ISSET(wake.read_socket(), &readSet)) {
                DrainWake(wake.read_socket(), stop);
                if (stop.load()) {
                    SetJumpError(error, SshStage::kBridge,
                                 SshErrorSource::kInternal,
                                 ERROR_OPERATION_ABORTED, L"bridge stopped");
                    return false;
                }
            }
        }
    }
};

LoopbackBridge::LoopbackBridge() noexcept = default;
LoopbackBridge::~LoopbackBridge() { StopAndJoin(); }

bool LoopbackBridge::Start(const SshJumpTunnel& tunnel,
                           const std::wstring& target_host,
                           std::uint16_t target_port,
                           SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (target_host.empty()) {
        SetJumpError(error, SshStage::kDirectTcpip, SshErrorSource::kConfig,
                     ERROR_INVALID_PARAMETER, L"target host is empty");
        return false;
    }
    if (target_port == 0) {
        SetJumpError(error, SshStage::kDirectTcpip, SshErrorSource::kConfig,
                     ERROR_INVALID_PARAMETER, L"target port is zero");
        return false;
    }
    if (impl_ != nullptr && impl_->active()) {
        SetJumpError(error, SshStage::kBridge, SshErrorSource::kInternal,
                     ERROR_INVALID_STATE, L"bridge is already active");
        return false;
    }
    if (impl_ != nullptr) {
        StopAndJoin();
        impl_.reset();
    }

    if (!tunnel.opened()) {
        SetJumpError(error, SshStage::kDirectTcpip, SshErrorSource::kInternal,
                     ERROR_INVALID_STATE,
                     L"jump tunnel is not authenticated");
        return false;
    }
    _LIBSSH2_SESSION* session = tunnel.session();
    const std::uintptr_t jump_socket_value = tunnel.socket();
    if (session == nullptr || jump_socket_value == 0) {
        SetJumpError(error, SshStage::kDirectTcpip, SshErrorSource::kInternal,
                     ERROR_INVALID_STATE, L"jump session is not available");
        return false;
    }

    std::string target_host_utf8;
    if (!WideToUtf8(target_host, &target_host_utf8)) {
        SetJumpError(error, SshStage::kDirectTcpip, SshErrorSource::kConfig,
                     ERROR_INVALID_PARAMETER,
                     L"target host is not valid UTF-8");
        return false;
    }

    const int remaining = tunnel.remaining_timeout_ms();
    if (remaining <= 0) {
        SetJumpError(error, SshStage::kTimeout, SshErrorSource::kInternal,
                     ERROR_TIMEOUT,
                     L"connection deadline expired before direct-tcpip");
        return false;
    }

    impl_.reset(new (std::nothrow) Impl());
    if (!impl_) {
        SetJumpError(error, SshStage::kBridge, SshErrorSource::kInternal,
                     ERROR_NOT_ENOUGH_MEMORY, L"bridge allocation failed");
        return false;
    }
    impl_->session = session;
    impl_->jump_socket =
        static_cast<SOCKET>(static_cast<std::uintptr_t>(jump_socket_value));

    libssh2_session_set_blocking(session, 1);
    libssh2_session_set_timeout(session, remaining);
    impl_->channel = libssh2_channel_direct_tcpip_ex(
        session, target_host_utf8.c_str(), target_port, "127.0.0.1", 0);
    if (impl_->channel == nullptr) {
        const int code =
            libssh2_session_last_error(session, nullptr, nullptr, 0);
        SetLibssh2Error(error, SshStage::kDirectTcpip, session, code,
                        L"jump direct-tcpip failed");
        impl_.reset();
        return false;
    }

    if (!impl_->listener.Start(error)) {
        impl_->ReleaseChannel();
        impl_.reset();
        return false;
    }
    if (!impl_->wake.Start(error)) {
        impl_->ReleaseResources();
        impl_.reset();
        return false;
    }

    impl_->stop.store(false);
    impl_->accepted.store(false);
    try {
        impl_->thread = std::thread([impl = impl_.get()]() { impl->Run(); });
    } catch (...) {
        impl_->ReleaseResources();
        impl_.reset();
        SetJumpError(error, SshStage::kBridge, SshErrorSource::kInternal,
                     ERROR_NOT_ENOUGH_MEMORY, L"bridge thread creation failed");
        return false;
    }
    return true;
}

void LoopbackBridge::StopAndJoin() noexcept {
    if (!impl_) {
        return;
    }
    impl_->stop.store(true);
    impl_->wake.Signal();
    if (impl_->thread.joinable()) {
        impl_->thread.join();
    }
    impl_->ReleaseResources();
}

bool LoopbackBridge::WaitAndJoin(unsigned timeout_ms, SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (!impl_) {
        SetJumpError(error, SshStage::kBridge, SshErrorSource::kInternal,
                     ERROR_INVALID_STATE, L"bridge is not started");
        return false;
    }

    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        finished = impl_->finished_cv.wait_for(
            lock, std::chrono::milliseconds(timeout_ms),
            [this]() { return impl_->finished; });
    }
    if (finished) {
        if (impl_->thread.joinable()) {
            impl_->thread.join();
        }
        impl_->ReleaseResources();
    }
    if (!finished) {
        SetJumpError(error, SshStage::kBridge, SshErrorSource::kInternal,
                     ERROR_TIMEOUT, L"bridge did not finish in time");
        return false;
    }

    if (!impl_->success) {
        SshError terminal_error;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            terminal_error = impl_->terminal_error;
        }
        if (error != nullptr) {
            *error = terminal_error;
        }
        return false;
    }
    return true;
}

std::uint16_t LoopbackBridge::local_port() const noexcept {
    return impl_ != nullptr ? impl_->listener.port() : 0;
}

bool LoopbackBridge::active() const noexcept {
    return impl_ != nullptr && impl_->active();
}

bool LoopbackBridge::finished() const noexcept {
    if (!impl_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->finished;
}

bool LoopbackBridge::success() const noexcept {
    if (!impl_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->finished && impl_->success;
}

SshError LoopbackBridge::error() const noexcept {
    SshError result;
    if (!impl_) {
        return result;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    result = impl_->terminal_error;
    return result;
}

}  // namespace sutty::ssh
