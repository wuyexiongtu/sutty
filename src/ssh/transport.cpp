#include "transport.h"

#include "connection_chain.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <libssh2.h>

#include <chrono>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>

#include "host_key_trust.h"
#include "net_deadline.h"
#include "proxy_connector.h"
#include "release_retry.h"
#include "socket_handle.h"
#include "sutty/diagnostics.h"

namespace sutty::ssh {
namespace {

using Clock = sutty::net::Clock;

namespace diag = ::sutty::diagnostics;

constexpr int kFallbackFreeTimeoutMs = 5000;

void EmitSessionFreeFailure(int code) noexcept {
    diag::Record record;
    record.level = diag::Level::kError;
    record.event = diag::Event::kSessionTransportLost;
    record.stage = diag::SshStage::kHandshake;
    record.source = diag::SshSource::kLibssh2;
    record.code = code;
    diag::Emit(record);
}

void SetError(SshError* error, SshStage stage, SshErrorSource source, int code,
              std::wstring detail,
              SshFailureKind failure = SshFailureKind::kNone) {
    if (error == nullptr) {
        return;
    }
    error->stage = stage;
    error->source = source;
    error->failure = failure;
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
        detail += sutty::net::Utf8ToWide(
            std::string_view(message, static_cast<std::size_t>(message_length)));
    }
    return detail;
}

void SetLibssh2Error(SshError* error, SshStage fallback,
                     _LIBSSH2_SESSION* session, const wchar_t* action) {
    int code = 0;
    if (session != nullptr) {
        char* message = nullptr;
        int message_length = 0;
        code = libssh2_session_last_error(session, &message, &message_length, 0);
    }
    const SshStage stage =
        code == LIBSSH2_ERROR_TIMEOUT ? SshStage::kTimeout : fallback;
    SetError(error, stage, SshErrorSource::kLibssh2, code,
             Libssh2Detail(session, action));
}

class Runtime {
public:
    static Runtime& Instance() {
        // Intentionally leaked so a static SshTransport can still release after
        // the CRT begins destroying function-local statics.
        static Runtime* runtime = new Runtime();
        return *runtime;
    }

    bool Acquire(SshError* error) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (refs_ > 0) {
            ++refs_;
            return true;
        }

        WSADATA data{};
        const int wsa = WSAStartup(MAKEWORD(2, 2), &data);
        if (wsa != 0) {
            SetError(error, SshStage::kConfig, SshErrorSource::kWinsock, wsa,
                     L"WSAStartup failed");
            return false;
        }

        const int libssh2 = libssh2_init(0);
        if (libssh2 != 0) {
            WSACleanup();
            SetError(error, SshStage::kHandshake, SshErrorSource::kLibssh2,
                     libssh2, L"libssh2_init failed");
            return false;
        }

        ++refs_;
        return true;
    }

    void Release() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (refs_ == 0) {
            return;
        }
        --refs_;
        if (refs_ == 0) {
            libssh2_exit();
            WSACleanup();
        }
    }

private:
    std::mutex mutex_;
    std::size_t refs_ = 0;
};

}  // namespace

struct SshTransport::Impl {
    sutty::net::UniqueSocket socket;
    _LIBSSH2_SESSION* session = nullptr;
    bool handshake_complete = false;
    bool connected = false;
    bool runtime_acquired = false;
    std::wstring host;
    std::uint16_t port = 22;
    Clock::time_point deadline{};
    sutty::net::TcpKeepAliveResult keepalive_result;
};

SshTransport::SshTransport() noexcept = default;
SshTransport::~SshTransport() { Close(); }

bool SshTransport::Connect(const SshEndpointConfig& endpoint, SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    Close();
    keepalive_result_ = {};

    if (!ValidateSshEndpointConfig(endpoint, error)) {
        return false;
    }

    impl_ = std::make_unique<Impl>();
    if (!Runtime::Instance().Acquire(error)) {
        Close();
        return false;
    }
    impl_->runtime_acquired = true;

    const std::wstring& dial_host =
        endpoint.dial_host.empty() ? endpoint.host : endpoint.dial_host;
    const std::uint16_t dial_port =
        endpoint.dial_port == 0 ? endpoint.port : endpoint.dial_port;
    const auto deadline = Clock::now() + std::chrono::milliseconds(
                                             endpoint.connect_timeout_ms);
    impl_->deadline = deadline;

    const bool has_proxy = !endpoint.proxy_chain.proxies.empty();
    ChainBaseConnect base = [&endpoint, has_proxy](
                                const std::wstring& host,
                                std::uint16_t port, Clock::time_point dial_deadline,
                                sutty::net::UniqueSocket* socket,
                                SshError* dial_error) {
        return ConnectChainBaseTcp(host, port, dial_deadline,
                                   endpoint.connect_cancel, has_proxy, socket,
                                   dial_error);
    };
    sutty::net::UniqueSocket socket;
    if (!DialThroughProxyChain(endpoint.proxy_chain, dial_host, dial_port,
                               deadline, base, SshConnectionRole::kTarget,
                               &socket, error)) {
        Close();
        return false;
    }
    impl_->socket = std::move(socket);
    return CompleteHandshake(endpoint, error);
}

bool SshTransport::ConnectWithSocket(const SshEndpointConfig& endpoint,
                                     sutty::net::UniqueSocket socket,
                                     int remaining_timeout_ms,
                                     SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    Close();
    keepalive_result_ = {};

    if (!ValidateSshEndpointConfig(endpoint, error)) {
        return false;
    }
    if (!socket.valid()) {
        SetError(error, SshStage::kConfig, SshErrorSource::kInternal,
                 ERROR_INVALID_HANDLE,
                 L"preconnected transport socket is not connected");
        return false;
    }

    impl_ = std::make_unique<Impl>();
    if (!Runtime::Instance().Acquire(error)) {
        Close();
        return false;
    }
    impl_->runtime_acquired = true;
    if (remaining_timeout_ms <= 0) {
        SetError(error, SshStage::kTimeout, SshErrorSource::kInternal, 0,
                 L"deadline expired before SSH handshake");
        Close();
        return false;
    }
    impl_->deadline =
        Clock::now() + std::chrono::milliseconds(remaining_timeout_ms);
    impl_->socket = std::move(socket);
    return CompleteHandshake(endpoint, error);
}

bool SshTransport::CompleteHandshake(const SshEndpointConfig& endpoint,
                                     SshError* error) {
    impl_->host = endpoint.host;
    impl_->port = endpoint.port;

    sutty::net::TcpKeepAliveConfig keepalive;
    keepalive.idle_ms = endpoint.keepalive.idle_ms;
    keepalive.interval_ms = endpoint.keepalive.interval_ms;
    keepalive.retry_count = endpoint.keepalive.retry_count;
    impl_->keepalive_result =
        sutty::net::ConfigureTcpKeepAlive(impl_->socket.get(), keepalive);
    keepalive_result_ = impl_->keepalive_result;

    impl_->session = libssh2_session_init();
    if (impl_->session == nullptr) {
        SetError(error, SshStage::kHandshake, SshErrorSource::kInternal, 0,
                 L"libssh2_session_init failed");
        Close();
        return false;
    }

    libssh2_session_set_blocking(impl_->session, 1);
    const int remaining = sutty::net::RemainingMilliseconds(impl_->deadline);
    if (remaining <= 0) {
        SetError(error, SshStage::kTimeout, SshErrorSource::kInternal, 0,
                 L"deadline expired before SSH handshake");
        Close();
        return false;
    }
    libssh2_session_set_timeout(impl_->session, remaining);

    if (libssh2_session_handshake(impl_->session, impl_->socket.get()) != 0) {
        SetLibssh2Error(error, SshStage::kHandshake, impl_->session,
                        L"SSH handshake failed");
        Close();
        return false;
    }
    impl_->handshake_complete = true;

    std::size_t key_length = 0;
    int key_type = 0;
    const char* key =
        libssh2_session_hostkey(impl_->session, &key_length, &key_type);
    if (key == nullptr) {
        SetLibssh2Error(error, SshStage::kHandshake, impl_->session,
                        L"server returned no host key");
        Close();
        return false;
    }
    if (key_length == 0) {
        SetError(error, SshStage::kHandshake, SshErrorSource::kInternal, 0,
                 L"server returned an empty host key");
        Close();
        return false;
    }

    // P2-03a-3: the transport no longer reads known_hosts. Every successful
    // connection must receive an explicit decision from the caller's in-memory
    // trust/UI bridge. An empty verifier fails closed at the host-key stage;
    // callers that only exercise DNS/TCP/handshake failures may omit it because
    // they never reach this point.
    if (!endpoint.host_key_verifier) {
        SetError(error, SshStage::kHostKeyUnknown, SshErrorSource::kConfig, 0,
                 L"host key verifier is required");
        Close();
        return false;
    }

    if (!IsSupportedHostKeyType(key_type)) {
        SetError(error, SshStage::kHandshake, SshErrorSource::kInternal, 0,
                 L"server returned an unsupported host key type");
        Close();
        return false;
    }

    HostKeyInfo host_key;
    host_key.host = endpoint.host;
    host_key.port = endpoint.port;
    host_key.key_type = HostKeyTypeName(key_type);
    host_key.key_blob.assign(key, key_length);

    SshHostKeyVerdict verdict = SshHostKeyVerdict::kReject;
    try {
        verdict = endpoint.host_key_verifier(host_key);
    } catch (...) {
        SetError(error, SshStage::kHostKeyUnknown,
                 SshErrorSource::kInternal, 0,
                 L"host key verifier failed");
        Close();
        return false;
    }
    if (verdict == SshHostKeyVerdict::kChanged) {
        SetError(error, SshStage::kHostKeyChanged,
                 SshErrorSource::kInternal, 0,
                 L"host key differs from the trusted in-memory key");
        Close();
        return false;
    }
    if (verdict != SshHostKeyVerdict::kAccept) {
        SetError(error, SshStage::kHostKeyUnknown,
                 SshErrorSource::kInternal, 0,
                 L"host key was rejected by the verifier");
        Close();
        return false;
    }
    // Host-key confirmation is interactive. A slow user decision must not
    // consume the network budget for authentication, otherwise accepting a
    // fingerprint after the connect deadline would fail with a timeout.
    impl_->deadline = Clock::now() + std::chrono::milliseconds(
                                             endpoint.connect_timeout_ms);
    impl_->connected = true;
    return true;
}

void SshTransport::Close() noexcept {
    if (!impl_) {
        return;
    }

    // Keep the non-secret keepalive outcome for diagnostics even when a later
    // handshake fails and the socket is released.
    keepalive_result_ = impl_->keepalive_result;

    if (impl_->session != nullptr) {
        libssh2_session_set_blocking(impl_->session, 1);
        libssh2_session_set_timeout(impl_->session, 1000);
        if (impl_->handshake_complete) {
            // A failed disconnect is not allowed to skip session_free: the
            // local allocation must still be reclaimed even when the peer has
            // already gone away.
            (void)libssh2_session_disconnect(
                impl_->session, "sutty transport closed");
        }
        auto release_session = [](void* value) {
            return libssh2_session_free(
                static_cast<LIBSSH2_SESSION*>(value));
        };
        const detail::ReleaseAttempt release =
            detail::RetryRelease(impl_->session, release_session, 2);
        if (!release.released) {
            // Close the socket before retrying so session_free cannot block on
            // peer I/O, then give the retry a longer timeout and record the
            // final failure instead of silently keeping the session memory.
            impl_->socket.Close();
            libssh2_session_set_timeout(impl_->session,
                                        kFallbackFreeTimeoutMs);
            const detail::ReleaseAttempt fallback =
                detail::RetryRelease(impl_->session, release_session, 2);
            if (!fallback.released) {
                EmitSessionFreeFailure(fallback.last_error);
            }
        }
        impl_->session = nullptr;
    }
    impl_->socket.Close();

    if (impl_->runtime_acquired) {
        Runtime::Instance().Release();
        impl_->runtime_acquired = false;
    }
    impl_.reset();
}

bool SshTransport::connected() const noexcept {
    return impl_ != nullptr && impl_->connected;
}

_LIBSSH2_SESSION* SshTransport::session() const noexcept {
    if (impl_ == nullptr || !impl_->connected) {
        return nullptr;
    }
    return impl_->session;
}

int SshTransport::remaining_timeout_ms() const noexcept {
    if (impl_ == nullptr || !impl_->connected) {
        return 0;
    }
    return sutty::net::RemainingMilliseconds(impl_->deadline);
}

std::uintptr_t SshTransport::socket() const noexcept {
    if (impl_ == nullptr || !impl_->connected ||
        impl_->socket.get() == INVALID_SOCKET) {
        return 0;
    }
    return static_cast<std::uintptr_t>(impl_->socket.get());
}

const sutty::net::TcpKeepAliveResult& SshTransport::keepalive_result()
    const noexcept {
    return keepalive_result_;
}

}  // namespace sutty::ssh
