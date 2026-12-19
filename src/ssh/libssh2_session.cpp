#include "libssh2_session.h"

#include <windows.h>

#include <libssh2.h>

#include <climits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#include "keyboard_interactive.h"
#include "net_deadline.h"
#include "win_file.h"

namespace sutty::ssh {
namespace {

constexpr int kConfigInvalidArgument = 87;  // ERROR_INVALID_PARAMETER
constexpr int kWriteTimeoutMs = 5000;
constexpr int kResizeTimeoutMs = 5000;
constexpr int kProbeCloseTimeoutMs = 500;
// The legacy overload uses kReadOnlyCommandDefaultTimeoutMs (3000 ms).
constexpr std::size_t kMaxReadOnlyCommandBytes = 8192;
constexpr std::size_t kMaxPrivateKeyFileBytes = 4u * 1024u * 1024u;
constexpr std::size_t kMaxPublicKeyFileBytes = 1u * 1024u * 1024u;

void SetError(SshError* error,
              SshStage stage,
              SshErrorSource source,
              int code,
              std::wstring detail) {
    if (error == nullptr) {
        return;
    }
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
        detail += sutty::net::Utf8ToWide(
            std::string_view(message, static_cast<std::size_t>(message_length)));
    }
    return detail;
}

void SetLibssh2Error(SshError* error,
                     SshStage stage,
                     _LIBSSH2_SESSION* session,
                     int code,
                     const wchar_t* action) {
    SetError(error, stage, SshErrorSource::kLibssh2, code,
             Libssh2Detail(session, action));
}

bool WideToUtf8(std::wstring_view text, std::string* output) {
    if (output == nullptr || text.empty() ||
        text.size() > static_cast<std::size_t>(INT_MAX)) {
        return false;
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
        nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        return false;
    }

    std::string converted(static_cast<std::size_t>(length), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
        converted.data(), length, nullptr, nullptr);
    if (written != length) {
        return false;
    }
    *output = std::move(converted);
    return true;
}

// The password must not remain in a normal std::string allocation after the
// call. The buffer owns exactly the UTF-8 bytes and zeroes them in Reset().
class SecureUtf8Buffer {
public:
    SecureUtf8Buffer() = default;
    ~SecureUtf8Buffer() { Reset(); }

    SecureUtf8Buffer(const SecureUtf8Buffer&) = delete;
    SecureUtf8Buffer& operator=(const SecureUtf8Buffer&) = delete;

    bool Assign(std::wstring_view text) {
        if (text.empty() || text.size() > static_cast<std::size_t>(INT_MAX)) {
            return false;
        }
        const int length = WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
            static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
        if (length <= 0) {
            return false;
        }

        auto buffer = std::unique_ptr<char[]>(
            new (std::nothrow) char[static_cast<std::size_t>(length) + 1]);
        if (!buffer) {
            return false;
        }
        const int written = WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
            static_cast<int>(text.size()), buffer.get(), length, nullptr,
            nullptr);
        if (written != length) {
            SecureZeroMemory(buffer.get(), static_cast<std::size_t>(length) + 1);
            return false;
        }
        buffer[length] = '\0';

        Reset();
        data_ = std::move(buffer);
        size_ = static_cast<std::size_t>(length);
        return true;
    }

    const char* data() const noexcept { return data_.get(); }
    const char* c_str() const noexcept { return data_.get(); }
    unsigned int size() const noexcept {
        return static_cast<unsigned int>(size_);
    }

    void Reset() noexcept {
        if (data_) {
            SecureZeroMemory(data_.get(), size_ + 1);
            data_.reset();
            size_ = 0;
        }
    }

private:
    std::unique_ptr<char[]> data_;
    std::size_t size_ = 0;
};

// Owns raw key bytes and zeroes the allocation on destruction. The key is
// loaded through a wide path and kept out of libssh2's ANSI fopen path.
class SecureBytes {
public:
    SecureBytes() = default;
    ~SecureBytes() { Reset(); }

    SecureBytes(const SecureBytes&) = delete;
    SecureBytes& operator=(const SecureBytes&) = delete;

    void Assign(std::string&& bytes) noexcept {
        Reset();
        data_.swap(bytes);
        bytes.clear();
    }

    const char* data() const noexcept { return data_.data(); }
    std::size_t size() const noexcept { return data_.size(); }

    void Reset() noexcept {
        if (!data_.empty()) {
            SecureZeroMemory(data_.data(), data_.size());
        }
        data_.clear();
    }

private:
    std::string data_;
};

void SetFileReadError(SshError* error, const wchar_t* action,
                      DWORD win32_error) {
    SetError(error, SshStage::kAuth, SshErrorSource::kConfig,
             static_cast<int>(win32_error),
             std::wstring(action) + L" could not be read (Win32 " +
                 std::to_wstring(win32_error) + L")");
}

bool IsRetryableAuthError(int code, bool public_key) {
    switch (code) {
        case LIBSSH2_ERROR_AUTHENTICATION_FAILED:
        case LIBSSH2_ERROR_PASSWORD_EXPIRED:
        case LIBSSH2_ERROR_METHOD_NOT_SUPPORTED:
        case LIBSSH2_ERROR_EAGAIN:
            return true;
        case LIBSSH2_ERROR_FILE:
        case LIBSSH2_ERROR_PUBLICKEY_UNVERIFIED:
            return public_key;
        default:
            return false;
    }
}

bool IsTimeoutError(int code) {
    return code == LIBSSH2_ERROR_TIMEOUT ||
           code == LIBSSH2_ERROR_SOCKET_TIMEOUT;
}

bool IsFatalChannelError(int code) {
    switch (code) {
        case LIBSSH2_ERROR_TIMEOUT:
        case LIBSSH2_ERROR_SOCKET_TIMEOUT:
        case LIBSSH2_ERROR_SOCKET_NONE:
        case LIBSSH2_ERROR_SOCKET_SEND:
        case LIBSSH2_ERROR_SOCKET_RECV:
        case LIBSSH2_ERROR_SOCKET_DISCONNECT:
        case LIBSSH2_ERROR_BAD_SOCKET:
        case LIBSSH2_ERROR_PROTO:
            return true;
        default:
            return false;
    }
}

SshStage FatalAuthStage(int code) {
    return IsTimeoutError(code) ? SshStage::kTimeout : SshStage::kIo;
}

}  // namespace

Libssh2Session::Libssh2Session() noexcept = default;

Libssh2Session::~Libssh2Session() { Close(); }

bool Libssh2Session::Unsupported(SshError* error,
                                 SshStage stage,
                                 const wchar_t* detail) {
    SetError(error, stage, SshErrorSource::kInternal,
             ERROR_CALL_NOT_IMPLEMENTED, detail);
    return false;
}

bool Libssh2Session::RejectInvalidState(SshError* error,
                                        SshStage stage,
                                        const wchar_t* detail) {
    SetError(error, stage, SshErrorSource::kInternal, ERROR_INVALID_STATE,
             detail);
    return false;
}

bool Libssh2Session::RejectInvalidArgument(SshError* error,
                                           SshStage stage,
                                           const wchar_t* detail) {
    SetError(error, stage, SshErrorSource::kConfig, kConfigInvalidArgument,
             detail);
    return false;
}

bool Libssh2Session::Connect(const SshEndpointConfig& endpoint,
                             const SshTerminalConfig& terminal,
                             SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    Close();
    state_ = SshSessionState::kConnecting;

    if (!ValidateSshEndpointConfig(endpoint, error) ||
        !ValidateSshTerminalConfig(terminal, error)) {
        state_ = SshSessionState::kFailed;
        return false;
    }

    if (!transport_.Connect(endpoint, error)) {
        state_ = SshSessionState::kFailed;
        return false;
    }

    endpoint_ = endpoint;
    terminal_ = terminal;
    state_ = SshSessionState::kConnected;
    return true;
}

bool Libssh2Session::ConnectWithSocket(const SshEndpointConfig& endpoint,
                                       const SshTerminalConfig& terminal,
                                       sutty::net::UniqueSocket socket,
                                       int remaining_timeout_ms,
                                       SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    Close();
    state_ = SshSessionState::kConnecting;

    if (!ValidateSshEndpointConfig(endpoint, error) ||
        !ValidateSshTerminalConfig(terminal, error)) {
        state_ = SshSessionState::kFailed;
        return false;
    }

    if (!transport_.ConnectWithSocket(endpoint, std::move(socket),
                                      remaining_timeout_ms, error)) {
        state_ = SshSessionState::kFailed;
        return false;
    }

    endpoint_ = endpoint;
    terminal_ = terminal;
    state_ = SshSessionState::kConnected;
    return true;
}

bool Libssh2Session::Authenticate(const SshAuthConfig& auth, SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }

    if (state_ == SshSessionState::kAuthenticated) {
        return true;
    }
    if (state_ == SshSessionState::kAuthenticating) {
        SetError(error, SshStage::kAuth, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"authentication is already in progress");
        return false;
    }
    if (state_ == SshSessionState::kShell) {
        SetError(error, SshStage::kAuth, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"session already has an open shell");
        return false;
    }
    if (state_ != SshSessionState::kConnected) {
        SetError(error, SshStage::kAuth, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"session is not connected");
        return false;
    }

    if (!ValidateSshAuthConfig(auth, error)) {
        return false;
    }

    _LIBSSH2_SESSION* session = transport_.session();
    if (session == nullptr) {
        SetError(error, SshStage::kAuth, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"transport session is not available");
        return false;
    }

    std::string user;
    if (!WideToUtf8(endpoint_.user, &user)) {
        SetError(error, SshStage::kAuth, SshErrorSource::kConfig,
                 kConfigInvalidArgument, L"user is not valid UTF-8");
        return false;
    }

    auto begin = [&]() -> bool {
        const int remaining = transport_.remaining_timeout_ms();
        if (remaining <= 0) {
            SetError(error, SshStage::kTimeout, SshErrorSource::kInternal,
                     ERROR_TIMEOUT,
                     L"connection deadline expired before authentication");
            Close();
            state_ = SshSessionState::kFailed;
            return false;
        }
        libssh2_session_set_timeout(session, remaining);
        state_ = SshSessionState::kAuthenticating;
        return true;
    };

    auto finish = [&](int result, const wchar_t* action,
                      bool public_key) -> bool {
        if (result == 0 && libssh2_userauth_authenticated(session) != 0) {
            state_ = SshSessionState::kAuthenticated;
            return true;
        }

        if (result == 0) {
            SetError(error, SshStage::kAuth, SshErrorSource::kLibssh2,
                     LIBSSH2_ERROR_AUTHENTICATION_FAILED,
                     L"authentication returned success but the session is not authenticated");
            state_ = SshSessionState::kConnected;
            return false;
        }

        if (IsRetryableAuthError(result, public_key)) {
            SetLibssh2Error(error, SshStage::kAuth, session, result, action);
            state_ = SshSessionState::kConnected;
            return false;
        }

        SetLibssh2Error(error, FatalAuthStage(result), session, result, action);
        Close();
        state_ = SshSessionState::kFailed;
        return false;
    };

    switch (auth.method) {
        case SshAuthMethod::kPassword: {
            SecureUtf8Buffer password;
            if (!password.Assign(auth.password)) {
                SetError(error, SshStage::kAuth, SshErrorSource::kConfig,
                         kConfigInvalidArgument,
                         L"password is not valid UTF-8");
                return false;
            }
            if (!begin()) {
                return false;
            }
            const int result = libssh2_userauth_password_ex(
                session, user.c_str(), static_cast<unsigned int>(user.size()),
                password.data(), password.size(), nullptr);
            return finish(result, L"password authentication failed", false);
        }
        case SshAuthMethod::kPublicKey: {
            std::wstring public_key_path = auth.public_key_path;
            if (public_key_path.empty()) {
                public_key_path = auth.private_key_path;
                public_key_path += L".pub";
            }

            std::string private_key_bytes;
            DWORD private_key_error = ERROR_SUCCESS;
            if (!ReadWidePathFile(auth.private_key_path,
                                  kMaxPrivateKeyFileBytes, &private_key_bytes,
                                  &private_key_error)) {
                SetFileReadError(error, L"private key path", private_key_error);
                return false;
            }
            SecureBytes private_key;
            private_key.Assign(std::move(private_key_bytes));

            std::string public_key_data;
            DWORD public_key_error = ERROR_SUCCESS;
            if (!ReadWidePathFile(public_key_path, kMaxPublicKeyFileBytes,
                                  &public_key_data, &public_key_error)) {
                SetFileReadError(error, L"public key path", public_key_error);
                return false;
            }

            SecureUtf8Buffer passphrase;
            if (!auth.passphrase.empty() &&
                !passphrase.Assign(auth.passphrase)) {
                SetError(error, SshStage::kAuth, SshErrorSource::kConfig,
                         kConfigInvalidArgument,
                         L"passphrase is not valid UTF-8");
                return false;
            }
            if (!begin()) {
                return false;
            }

            char* methods = libssh2_userauth_list(
                session, user.c_str(), static_cast<unsigned int>(user.size()));
            if (methods != nullptr &&
                std::string(methods).find("publickey") == std::string::npos) {
                SetError(error, SshStage::kAuth, SshErrorSource::kLibssh2,
                         LIBSSH2_ERROR_METHOD_NOT_SUPPORTED,
                         L"publickey authentication is not offered by the server");
                state_ = SshSessionState::kConnected;
                return false;
            }

            const char* passphrase_text =
                auth.passphrase.empty() ? nullptr : passphrase.c_str();
            const bool has_public_key = !public_key_data.empty();
            const char* public_key_text =
                has_public_key ? public_key_data.data() : nullptr;
            const std::size_t public_key_length =
                has_public_key ? public_key_data.size()
                               : static_cast<std::size_t>(0);
            const int result = libssh2_userauth_publickey_frommemory(
                session, user.c_str(), user.size(), public_key_text,
                public_key_length, private_key.data(), private_key.size(),
                passphrase_text);
            return finish(result, L"publickey authentication failed", true);
        }
        case SshAuthMethod::kKeyboardInteractive: {
            if (!begin()) {
                return false;
            }
            const wchar_t* bridge_failure = nullptr;
            const int result =
                detail::RunKeyboardInteractiveAuthentication(
                    session, user.c_str(),
                    static_cast<unsigned int>(user.size()),
                    auth.keyboard_interactive, &bridge_failure);
            if (bridge_failure != nullptr) {
                SetError(error, SshStage::kAuth, SshErrorSource::kInternal,
                         ERROR_INVALID_DATA, bridge_failure);
                state_ = SshSessionState::kConnected;
                return false;
            }
            return finish(result,
                          L"keyboard-interactive authentication failed", false);
        }
        default:
            SetError(error, SshStage::kAuth, SshErrorSource::kInternal,
                     ERROR_INVALID_PARAMETER, L"unknown authentication method");
            return false;
    }
}

bool Libssh2Session::OpenShell(SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (state_ == SshSessionState::kShell) {
        if (channel_ != nullptr) {
            return true;
        }
        return RejectInvalidState(error, SshStage::kChannel,
                                  L"shell state is inconsistent");
    }
    if (state_ != SshSessionState::kAuthenticated) {
        switch (state_) {
            case SshSessionState::kAuthenticating:
                return RejectInvalidState(
                    error, SshStage::kChannel,
                    L"cannot open a shell while authentication is in progress");
            case SshSessionState::kClosed:
                return RejectInvalidState(
                    error, SshStage::kChannel,
                    L"cannot open a shell after session close");
            case SshSessionState::kFailed:
                return RejectInvalidState(
                    error, SshStage::kChannel,
                    L"cannot open a shell after session failure");
            default:
                return RejectInvalidState(
                    error, SshStage::kChannel,
                    L"cannot open a shell before authentication succeeds");
        }
    }

    _LIBSSH2_SESSION* session = transport_.session();
    if (session == nullptr) {
        SetError(error, SshStage::kChannel, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"transport session is not available");
        Close();
        state_ = SshSessionState::kFailed;
        return false;
    }

    libssh2_session_set_blocking(session, 1);

    auto deadline_failure = [&](SshStage stage,
                                const wchar_t* detail) -> bool {
        SetError(error, stage, SshErrorSource::kInternal, ERROR_TIMEOUT, detail);
        Close();
        state_ = SshSessionState::kFailed;
        return false;
    };

    auto libssh2_failure = [&](SshStage stage,
                               int code,
                               const wchar_t* action) -> bool {
        SetLibssh2Error(error, stage, session, code, action);
        const bool channel_released = CloseChannel();
        if (!channel_released || IsFatalChannelError(code)) {
            Close();
            state_ = SshSessionState::kFailed;
        } else {
            state_ = SshSessionState::kAuthenticated;
        }
        return false;
    };

    std::string term;
    if (!WideToUtf8(terminal_.term, &term)) {
        SetError(error, SshStage::kPty, SshErrorSource::kConfig,
                 kConfigInvalidArgument, L"terminal type is not valid UTF-8");
        state_ = SshSessionState::kAuthenticated;
        return false;
    }
    if (terminal_.columns > static_cast<unsigned>(INT_MAX) ||
        terminal_.rows > static_cast<unsigned>(INT_MAX)) {
        SetError(error, SshStage::kPty, SshErrorSource::kConfig,
                 kConfigInvalidArgument, L"pty dimensions are too large");
        state_ = SshSessionState::kAuthenticated;
        return false;
    }

    int remaining = transport_.remaining_timeout_ms();
    if (remaining <= 0) {
        return deadline_failure(
            SshStage::kChannel,
            L"connection deadline expired before channel open");
    }
    libssh2_session_set_timeout(session, remaining);

    _LIBSSH2_CHANNEL* channel = libssh2_channel_open_session(session);
    if (channel == nullptr) {
        char* message = nullptr;
        int message_length = 0;
        const int code = libssh2_session_last_error(
            session, &message, &message_length, 0);
        return libssh2_failure(SshStage::kChannel, code,
                               L"channel open failed");
    }
    channel_ = channel;

    remaining = transport_.remaining_timeout_ms();
    if (remaining <= 0) {
        return deadline_failure(
            SshStage::kPty,
            L"connection deadline expired before pty request");
    }
    libssh2_session_set_timeout(session, remaining);
    const int pty_rc = libssh2_channel_request_pty_ex(
        channel_, term.c_str(), static_cast<int>(term.size()), nullptr, 0,
        static_cast<int>(terminal_.columns),
        static_cast<int>(terminal_.rows), 0, 0);
    if (pty_rc != 0) {
        return libssh2_failure(SshStage::kPty, pty_rc,
                               L"pty request failed");
    }

    remaining = transport_.remaining_timeout_ms();
    if (remaining <= 0) {
        return deadline_failure(
            SshStage::kChannel,
            L"connection deadline expired before shell startup");
    }
    libssh2_session_set_timeout(session, remaining);
    const int shell_rc =
        libssh2_channel_process_startup(channel_, "shell", 5, nullptr, 0);
    if (shell_rc != 0) {
        return libssh2_failure(SshStage::kChannel, shell_rc,
                               L"shell startup failed");
    }

    const int extended_rc = libssh2_channel_handle_extended_data2(
        channel_, LIBSSH2_CHANNEL_EXTENDED_DATA_NORMAL);
    if (extended_rc != 0) {
        return libssh2_failure(SshStage::kChannel, extended_rc,
                               L"extended data setup failed");
    }
    state_ = SshSessionState::kShell;
    return true;
}

bool Libssh2Session::FailIo(int code,
                            const wchar_t* action,
                            SshError* error) {
    SetLibssh2Error(error, SshStage::kIo, transport_.session(), code, action);
    Close();
    state_ = SshSessionState::kFailed;
    return false;
}

bool Libssh2Session::Resize(unsigned columns,
                            unsigned rows,
                            SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (state_ != SshSessionState::kShell) {
        switch (state_) {
            case SshSessionState::kClosed:
                return RejectInvalidState(
                    error, SshStage::kPty,
                    L"cannot resize a shell after session close");
            case SshSessionState::kFailed:
                return RejectInvalidState(
                    error, SshStage::kPty,
                    L"cannot resize a shell after session failure");
            default:
                return RejectInvalidState(error, SshStage::kPty,
                                          L"shell is not open");
        }
    }
    if (columns == 0) {
        return RejectInvalidArgument(error, SshStage::kPty,
                                     L"pty columns are zero");
    }
    if (rows == 0) {
        return RejectInvalidArgument(error, SshStage::kPty,
                                     L"pty rows are zero");
    }
    if (columns > static_cast<unsigned>(INT_MAX) ||
        rows > static_cast<unsigned>(INT_MAX)) {
        return RejectInvalidArgument(error, SshStage::kPty,
                                     L"pty dimensions are too large");
    }

    _LIBSSH2_SESSION* session = transport_.session();
    if (channel_ == nullptr || session == nullptr) {
        SetError(error, SshStage::kPty, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"shell channel is not open");
        Close();
        state_ = SshSessionState::kFailed;
        return false;
    }

    libssh2_session_set_blocking(session, 1);
    libssh2_session_set_timeout(session, kResizeTimeoutMs);
    const int resize_rc = libssh2_channel_request_pty_size_ex(
        channel_, static_cast<int>(columns), static_cast<int>(rows), 0, 0);
    libssh2_session_set_blocking(session, 0);
    if (resize_rc != 0) {
        SetLibssh2Error(error, SshStage::kPty, session, resize_rc,
                        L"pty resize failed");
        // CHANNEL_CLOSED is intentionally non-fatal here: after remote EOF the
        // session stays kShell so the caller can still observe Poll().closed
        // and then drive Close().
        if (IsFatalChannelError(resize_rc)) {
            Close();
            state_ = SshSessionState::kFailed;
        }
        return false;
    }

    terminal_.columns = columns;
    terminal_.rows = rows;
    return true;
}

bool Libssh2Session::ProbeLiveness(SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (state_ != SshSessionState::kShell) {
        SetError(error, SshStage::kIo, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"cannot probe a non-shell session");
        return false;
    }
    _LIBSSH2_SESSION* session = transport_.session();
    if (channel_ == nullptr || session == nullptr) {
        SetError(error, SshStage::kIo, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"shell channel is not open");
        return false;
    }

    // A channel open is the smallest libssh2 request whose result requires a
    // peer round-trip. Window-change requests are fire-and-forget: their local
    // success proves only that bytes entered the socket buffer.
    const long previous_timeout = libssh2_session_get_timeout(session);
    libssh2_session_set_blocking(session, 1);
    libssh2_session_set_timeout(session, kResizeTimeoutMs);
    LIBSSH2_CHANNEL* probe = libssh2_channel_open_session(session);
    const int probe_rc =
        probe == nullptr
            ? libssh2_session_last_error(session, nullptr, nullptr, 0)
            : 0;

    if (probe != nullptr) {
        // The open was confirmed by the peer, so liveness is already proven.
        // Keep the 500ms probe close budget through channel_free so a busy
        // peer cannot stretch the probe back to the long open timeout.
        libssh2_session_set_timeout(session, kProbeCloseTimeoutMs);
        (void)libssh2_channel_close(probe);
        const int free_rc = libssh2_channel_free(probe);
        libssh2_session_set_timeout(session, previous_timeout);
        libssh2_session_set_blocking(session, 0);
        if (free_rc != 0) {
            // Keep the failed channel from accumulating on the session.
            SetError(error, SshStage::kIo, SshErrorSource::kInternal, free_rc,
                     L"liveness probe channel release failed");
            Close();
            state_ = SshSessionState::kFailed;
            return false;
        }
        return true;
    }
    libssh2_session_set_timeout(session, previous_timeout);
    libssh2_session_set_blocking(session, 0);

    if (probe_rc == LIBSSH2_ERROR_CHANNEL_FAILURE ||
        probe_rc == LIBSSH2_ERROR_CHANNEL_REQUEST_DENIED) {
        // The peer answered and refused the extra channel (for example its
        // MaxSessions limit). The transport itself is alive.
        return true;
    }

    const bool transport_loss =
        probe_rc == LIBSSH2_ERROR_TIMEOUT ||
        probe_rc == LIBSSH2_ERROR_SOCKET_TIMEOUT ||
        probe_rc == LIBSSH2_ERROR_SOCKET_SEND ||
        probe_rc == LIBSSH2_ERROR_SOCKET_RECV ||
        probe_rc == LIBSSH2_ERROR_SOCKET_DISCONNECT ||
        probe_rc == LIBSSH2_ERROR_BAD_SOCKET ||
        probe_rc == LIBSSH2_ERROR_SOCKET_NONE ||
        probe_rc == LIBSSH2_ERROR_PROTO ||
        probe_rc == LIBSSH2_ERROR_DECRYPT ||
        probe_rc == LIBSSH2_ERROR_INVALID_MAC;
    if (!transport_loss) {
        // Local allocation/state errors say nothing about the peer.
        return true;
    }

    SetLibssh2Error(error, SshStage::kIo, session, probe_rc,
                    L"liveness probe failed");
    Close();
    state_ = SshSessionState::kFailed;
    return false;
}

SshPollResult Libssh2Session::Poll(int timeout_ms, SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (state_ != SshSessionState::kShell) {
        switch (state_) {
            case SshSessionState::kClosed:
                RejectInvalidState(error, SshStage::kIo,
                                   L"cannot poll a shell after session close");
                break;
            case SshSessionState::kFailed:
                RejectInvalidState(error, SshStage::kIo,
                                   L"cannot poll a shell after session failure");
                break;
            default:
                RejectInvalidState(error, SshStage::kIo,
                                   L"shell is not open");
                break;
        }
        return SshPollResult{};
    }
    if (timeout_ms < 0) {
        RejectInvalidArgument(error, SshStage::kIo,
                              L"poll timeout is negative");
        return SshPollResult{};
    }

    _LIBSSH2_SESSION* session = transport_.session();
    if (channel_ == nullptr || session == nullptr) {
        SetError(error, SshStage::kIo, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"shell channel is not open");
        Close();
        state_ = SshSessionState::kFailed;
        return SshPollResult{};
    }

    libssh2_session_set_blocking(session, 0);
    LIBSSH2_POLLFD descriptor{};
    descriptor.type = LIBSSH2_POLLFD_CHANNEL;
    descriptor.fd.channel = channel_;
    descriptor.events = LIBSSH2_POLLFD_POLLIN | LIBSSH2_POLLFD_POLLEXT;

    const int poll_rc = libssh2_poll(&descriptor, 1,
                                     static_cast<long>(timeout_ms));
    if (poll_rc < 0) {
        if (poll_rc == LIBSSH2_ERROR_EAGAIN) {
            return SshPollResult{};
        }
        if (poll_rc == LIBSSH2_ERROR_CHANNEL_CLOSED) {
            SshPollResult closed;
            closed.closed = true;
            return closed;
        }
        FailIo(poll_rc, L"channel poll failed", error);
        return SshPollResult{};
    }

    SshPollResult result;
    if (poll_rc == 0) {
        result.timeout = timeout_ms > 0;
    } else {
        result.stdout_readable =
            (descriptor.revents & LIBSSH2_POLLFD_POLLIN) != 0;
        result.stderr_readable =
            (descriptor.revents & LIBSSH2_POLLFD_POLLEXT) != 0;
        result.closed =
            (descriptor.revents &
             (LIBSSH2_POLLFD_CHANNEL_CLOSED |
              LIBSSH2_POLLFD_SESSION_CLOSED)) != 0;
    }

    if (libssh2_channel_eof(channel_) != 0) {
        result.closed = true;
    }
    if (result.closed) {
        result.timeout = false;
        result.writable = false;
    } else {
        result.writable = libssh2_channel_window_write(channel_) > 0;
    }
    return result;
}

std::size_t Libssh2Session::ReadStdout(char* buffer,
                                       std::size_t capacity,
                                       SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (state_ != SshSessionState::kShell) {
        switch (state_) {
            case SshSessionState::kClosed:
                RejectInvalidState(
                    error, SshStage::kIo,
                    L"cannot read a shell after session close");
                break;
            case SshSessionState::kFailed:
                RejectInvalidState(
                    error, SshStage::kIo,
                    L"cannot read a shell after session failure");
                break;
            default:
                RejectInvalidState(error, SshStage::kIo,
                                   L"shell is not open");
                break;
        }
        return 0;
    }
    if (buffer == nullptr && capacity > 0) {
        RejectInvalidArgument(error, SshStage::kIo,
                              L"read buffer is null");
        return 0;
    }
    if (capacity == 0) {
        return 0;
    }

    _LIBSSH2_SESSION* session = transport_.session();
    if (channel_ == nullptr || session == nullptr) {
        SetError(error, SshStage::kIo, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"shell channel is not open");
        Close();
        state_ = SshSessionState::kFailed;
        return 0;
    }

    libssh2_session_set_blocking(session, 0);
    const ssize_t read_rc =
        libssh2_channel_read_ex(channel_, 0, buffer, capacity);
    if (read_rc > 0) {
        return static_cast<std::size_t>(read_rc);
    }
    if (read_rc == 0 || read_rc == LIBSSH2_ERROR_EAGAIN ||
        read_rc == LIBSSH2_ERROR_CHANNEL_CLOSED) {
        return 0;
    }

    FailIo(static_cast<int>(read_rc), L"stdout read failed", error);
    return 0;
}

std::size_t Libssh2Session::ReadStderr(char* buffer,
                                       std::size_t capacity,
                                       SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (state_ != SshSessionState::kShell) {
        switch (state_) {
            case SshSessionState::kClosed:
                RejectInvalidState(
                    error, SshStage::kIo,
                    L"cannot read a shell after session close");
                break;
            case SshSessionState::kFailed:
                RejectInvalidState(
                    error, SshStage::kIo,
                    L"cannot read a shell after session failure");
                break;
            default:
                RejectInvalidState(error, SshStage::kIo,
                                   L"shell is not open");
                break;
        }
        return 0;
    }
    if (buffer == nullptr && capacity > 0) {
        RejectInvalidArgument(error, SshStage::kIo,
                              L"read buffer is null");
        return 0;
    }
    if (capacity == 0) {
        return 0;
    }

    _LIBSSH2_SESSION* session = transport_.session();
    if (channel_ == nullptr || session == nullptr) {
        SetError(error, SshStage::kIo, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"shell channel is not open");
        Close();
        state_ = SshSessionState::kFailed;
        return 0;
    }

    libssh2_session_set_blocking(session, 0);
    const ssize_t read_rc = libssh2_channel_read_ex(
        channel_, SSH_EXTENDED_DATA_STDERR, buffer, capacity);
    if (read_rc > 0) {
        return static_cast<std::size_t>(read_rc);
    }
    if (read_rc == 0 || read_rc == LIBSSH2_ERROR_EAGAIN ||
        read_rc == LIBSSH2_ERROR_CHANNEL_CLOSED) {
        return 0;
    }

    FailIo(static_cast<int>(read_rc), L"stderr read failed", error);
    return 0;
}

bool Libssh2Session::Write(const char* data,
                           std::size_t size,
                           SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (state_ != SshSessionState::kShell) {
        switch (state_) {
            case SshSessionState::kClosed:
                return RejectInvalidState(
                    error, SshStage::kIo,
                    L"cannot write a shell after session close");
            case SshSessionState::kFailed:
                return RejectInvalidState(
                    error, SshStage::kIo,
                    L"cannot write a shell after session failure");
            default:
                return RejectInvalidState(error, SshStage::kIo,
                                          L"shell is not open");
        }
    }
    if (data == nullptr && size > 0) {
        return RejectInvalidArgument(error, SshStage::kIo,
                                     L"write data is null");
    }
    if (size == 0) {
        return true;
    }

    _LIBSSH2_SESSION* session = transport_.session();
    if (channel_ == nullptr || session == nullptr) {
        SetError(error, SshStage::kIo, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"shell channel is not open");
        Close();
        state_ = SshSessionState::kFailed;
        return false;
    }

    libssh2_session_set_blocking(session, 0);
    const ULONGLONG deadline = GetTickCount64() + kWriteTimeoutMs;
    std::size_t written = 0;
    while (written < size) {
        const ssize_t write_rc = libssh2_channel_write_ex(
            channel_, 0, data + written, size - written);
        if (write_rc > 0) {
            written += static_cast<std::size_t>(write_rc);
            continue;
        }
        if (write_rc == 0 || write_rc == LIBSSH2_ERROR_EAGAIN) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                SetError(error, SshStage::kIo, SshErrorSource::kInternal,
                         ERROR_TIMEOUT, L"shell write timed out");
                Close();
                state_ = SshSessionState::kFailed;
                return false;
            }

            LIBSSH2_POLLFD descriptor{};
            descriptor.type = LIBSSH2_POLLFD_CHANNEL;
            descriptor.fd.channel = channel_;
            descriptor.events = LIBSSH2_POLLFD_POLLOUT;
            const int wait_rc = libssh2_poll(
                &descriptor, 1, static_cast<long>(deadline - now));
            if (wait_rc == 0) {
                SetError(error, SshStage::kIo, SshErrorSource::kInternal,
                         ERROR_TIMEOUT, L"shell write timed out");
                Close();
                state_ = SshSessionState::kFailed;
                return false;
            }
            if (wait_rc < 0) {
                return FailIo(wait_rc, L"write wait failed", error);
            }
            if ((descriptor.revents &
                 (LIBSSH2_POLLFD_CHANNEL_CLOSED |
                  LIBSSH2_POLLFD_SESSION_CLOSED)) != 0) {
                return FailIo(LIBSSH2_ERROR_CHANNEL_CLOSED,
                              L"write failed", error);
            }
            continue;
        }
        return FailIo(static_cast<int>(write_rc), L"write failed", error);
    }
    return true;
}

bool Libssh2Session::ExecuteReadOnlyCommand(std::string_view command,
                                            std::size_t max_output_bytes,
                                            std::string* stdout_text,
                                            bool* truncated,
                                            int* exit_status,
                                            SshError* error) {
    return ExecuteReadOnlyCommand(
        command, max_output_bytes, kReadOnlyCommandDefaultTimeoutMs,
        stdout_text, truncated, exit_status, error);
}

bool Libssh2Session::ExecuteReadOnlyCommand(std::string_view command,
                                            std::size_t max_output_bytes,
                                            std::uint32_t timeout_ms,
                                            std::string* stdout_text,
                                            bool* truncated,
                                            int* exit_status,
                                            SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (stdout_text != nullptr) {
        stdout_text->clear();
    }
    if (truncated != nullptr) {
        *truncated = false;
    }
    if (exit_status != nullptr) {
        *exit_status = 0;
    }

    if (state_ != SshSessionState::kShell) {
        switch (state_) {
            case SshSessionState::kClosed:
                RejectInvalidState(
                    error, SshStage::kChannel,
                    L"cannot exec a read-only command after session close");
                break;
            case SshSessionState::kFailed:
                RejectInvalidState(
                    error, SshStage::kChannel,
                    L"cannot exec a read-only command after session failure");
                break;
            default:
                RejectInvalidState(error, SshStage::kChannel,
                                   L"shell is not open");
                break;
        }
        return false;
    }

    _LIBSSH2_SESSION* session = transport_.session();
    if (channel_ == nullptr || session == nullptr) {
        SetError(error, SshStage::kChannel, SshErrorSource::kInternal,
                 ERROR_INVALID_STATE, L"shell channel is not open");
        Close();
        state_ = SshSessionState::kFailed;
        return false;
    }
    if (stdout_text == nullptr) {
        return RejectInvalidArgument(error, SshStage::kChannel,
                                     L"read-only command output buffer is null");
    }
    if (command.empty()) {
        return RejectInvalidArgument(error, SshStage::kChannel,
                                     L"read-only command is empty");
    }
    if (command.size() > kMaxReadOnlyCommandBytes) {
        return RejectInvalidArgument(error, SshStage::kChannel,
                                     L"read-only command is too long");
    }
    if (max_output_bytes == 0) {
        return RejectInvalidArgument(error, SshStage::kChannel,
                                     L"read-only command output limit is zero");
    }
    if (timeout_ms == 0) {
        return RejectInvalidArgument(error, SshStage::kChannel,
                                     L"read-only command timeout is zero");
    }

    const long previous_timeout = libssh2_session_get_timeout(session);
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    const auto arm_timeout = [&]() -> bool {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) {
            return false;
        }
        const ULONGLONG remaining = deadline - now;
        libssh2_session_set_timeout(
            session,
            remaining > static_cast<ULONGLONG>(LONG_MAX)
                ? LONG_MAX
                : static_cast<long>(remaining));
        return true;
    };
    const auto restore_mode = [&]() {
        libssh2_session_set_timeout(session, previous_timeout);
        libssh2_session_set_blocking(session, 0);
    };
    const auto set_timeout_error = [&]() {
        SetError(error, SshStage::kIo, SshErrorSource::kInternal,
                 ERROR_TIMEOUT, L"read-only command timed out");
    };
    const auto release_channel = [&](_LIBSSH2_CHANNEL* channel) -> int {
        libssh2_session_set_timeout(session, kProbeCloseTimeoutMs);
        (void)libssh2_channel_close(channel);
        return libssh2_channel_free(channel);
    };
    const auto finish_release = [&](_LIBSSH2_CHANNEL* channel) -> bool {
        const int free_rc = release_channel(channel);
        restore_mode();
        if (free_rc != 0) {
            if (error == nullptr || error->ok()) {
                SetError(error, SshStage::kIo, SshErrorSource::kInternal,
                         free_rc,
                         L"read-only command channel release failed");
            }
            Close();
            state_ = SshSessionState::kFailed;
            return false;
        }
        return true;
    };
    const auto is_fatal_transport_error = [](int code) {
        // A blocking timeout is local to this ancillary request and leaves the
        // session available for the interactive shell. Socket/protocol errors
        // mean the transport itself is no longer trustworthy.
        return code != LIBSSH2_ERROR_TIMEOUT && IsFatalChannelError(code);
    };

    libssh2_session_set_blocking(session, 1);
    if (!arm_timeout()) {
        restore_mode();
        set_timeout_error();
        return false;
    }
    _LIBSSH2_CHANNEL* exec_channel =
        libssh2_channel_open_session(session);
    if (exec_channel == nullptr) {
        const int code =
            libssh2_session_last_error(session, nullptr, nullptr, 0);
        SetLibssh2Error(error, SshStage::kChannel, session, code,
                        L"read-only command channel open failed");
        restore_mode();
        if (is_fatal_transport_error(code)) {
            Close();
            state_ = SshSessionState::kFailed;
        }
        return false;
    }
    // Keep stderr out of the history stream; the query script is read-only
    // and redirects its own diagnostics.
    (void)libssh2_channel_handle_extended_data2(
        exec_channel, LIBSSH2_CHANNEL_EXTENDED_DATA_IGNORE);

    if (!arm_timeout()) {
        set_timeout_error();
        finish_release(exec_channel);
        return false;
    }
    const int startup_rc = libssh2_channel_process_startup(
        exec_channel, "exec", 4, command.data(),
        static_cast<unsigned int>(command.size()));
    if (startup_rc != 0) {
        const int code =
            libssh2_session_last_error(session, nullptr, nullptr, 0);
        SetLibssh2Error(error, SshStage::kChannel, session, code,
                        L"read-only command startup failed");
        if (is_fatal_transport_error(code)) {
            restore_mode();
            Close();
            state_ = SshSessionState::kFailed;
            return false;
        }
        finish_release(exec_channel);
        return false;
    }

    std::string output;
    output.reserve(max_output_bytes < 4096u ? max_output_bytes : 4096u);
    bool output_truncated = false;
    char chunk[4096];
    for (;;) {
        if (!arm_timeout()) {
            set_timeout_error();
            finish_release(exec_channel);
            return false;
        }
        const ssize_t read_rc = libssh2_channel_read_ex(
            exec_channel, 0, chunk, sizeof(chunk));
        if (read_rc > 0) {
            const std::size_t received =
                static_cast<std::size_t>(read_rc);
            const std::size_t room = max_output_bytes - output.size();
            const std::size_t take =
                received < room ? received : room;
            if (take > 0) {
                output.append(chunk, take);
            }
            if (take < received) {
                output_truncated = true;
            }
            continue;
        }
        if (read_rc == 0) {
            break;
        }
        if (read_rc == LIBSSH2_ERROR_EAGAIN) {
            Sleep(1);
            continue;
        }
        const int code = static_cast<int>(read_rc);
        if (code == LIBSSH2_ERROR_TIMEOUT ||
            code == LIBSSH2_ERROR_SOCKET_TIMEOUT) {
            set_timeout_error();
            finish_release(exec_channel);
            return false;
        }
        SetLibssh2Error(error, SshStage::kIo, session, code,
                        L"read-only command read failed");
        if (is_fatal_transport_error(code)) {
            restore_mode();
            Close();
            state_ = SshSessionState::kFailed;
            return false;
        }
        finish_release(exec_channel);
        return false;
    }

    const int status = libssh2_channel_get_exit_status(exec_channel);
    const int free_rc = release_channel(exec_channel);
    restore_mode();
    if (free_rc != 0) {
        SetError(error, SshStage::kIo, SshErrorSource::kInternal, free_rc,
                 L"read-only command channel release failed");
        Close();
        state_ = SshSessionState::kFailed;
        return false;
    }

    *stdout_text = std::move(output);
    if (truncated != nullptr) {
        *truncated = output_truncated;
    }
    if (exit_status != nullptr && status >= 0) {
        *exit_status = status;
    }
    return true;
}

bool Libssh2Session::CloseChannel() noexcept {
    if (channel_ == nullptr) {
        return true;
    }
    _LIBSSH2_SESSION* session = transport_.session();
    if (session == nullptr) {
        // The owning session is already gone; the pointer cannot be freed
        // independently.
        channel_ = nullptr;
        return false;
    }
    libssh2_session_set_blocking(session, 1);
    libssh2_session_set_timeout(session, 1000);
    (void)libssh2_channel_close(channel_);
    const int free_rc = libssh2_channel_free(channel_);
    if (free_rc == 0) {
        channel_ = nullptr;
        return true;
    }
    // Keep channel_ until Close() hands the session to session_free. Losing
    // the pointer here would make the failed free unrecoverable.
    return false;
}

void Libssh2Session::Close() noexcept {
    if (state_ == SshSessionState::kClosed && channel_ == nullptr) {
        return;
    }

    CloseChannel();
    // Even when channel_free failed, transport Close() frees the owning
    // session; libssh2 then reclaims every channel still linked to it.
    transport_.Close();
    channel_ = nullptr;
    endpoint_.ClearSecrets();
    endpoint_ = SshEndpointConfig{};
    terminal_ = SshTerminalConfig{};
    state_ = SshSessionState::kClosed;
}

SshSessionState Libssh2Session::state() const noexcept { return state_; }

_LIBSSH2_SESSION* Libssh2Session::session() const noexcept {
    return transport_.session();
}

std::uintptr_t Libssh2Session::socket() const noexcept {
    return transport_.socket();
}

int Libssh2Session::remaining_timeout_ms() const noexcept {
    return transport_.remaining_timeout_ms();
}

}  // namespace sutty::ssh
