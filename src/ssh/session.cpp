#include "session.h"

#include <windows.h>

#include "sutty/secure_wipe.h"

#include <string_view>
#include <utility>

namespace sutty::ssh {
namespace {

constexpr int kConfigInvalidArgument = 87;  // ERROR_INVALID_PARAMETER

bool IsBlank(std::wstring_view value) noexcept {
    return value.find_first_not_of(L" \t\r\n") == std::wstring_view::npos;
}

bool RejectConfig(SshError* error, const wchar_t* detail) {
    if (error != nullptr) {
        error->stage = SshStage::kConfig;
        error->source = SshErrorSource::kConfig;
        error->code = kConfigInvalidArgument;
        error->detail = detail;
    }
    return false;
}

}  // namespace

void SshError::Clear() noexcept {
    role = SshConnectionRole::kTarget;
    jump_index = 0;
    jump_count = 0;
    proxy_index = 0;
    proxy_count = 0;
    stage = SshStage::kNone;
    source = SshErrorSource::kNone;
    failure = SshFailureKind::kNone;
    code = 0;
    detail.clear();
}

bool SshSession::ConnectWithSocket(const SshEndpointConfig&,
                                   const SshTerminalConfig&,
                                   sutty::net::UniqueSocket,
                                   int,
                                   SshError* error) {
    if (error != nullptr) {
        error->Clear();
        error->stage = SshStage::kConfig;
        error->source = SshErrorSource::kInternal;
        error->code = ERROR_NOT_SUPPORTED;
        error->detail =
            L"this session does not support preconnected sockets";
    }
    return false;
}

const wchar_t* SshStageName(SshStage stage) noexcept {
    switch (stage) {
        case SshStage::kNone:
            return L"none";
        case SshStage::kConfig:
            return L"config";
        case SshStage::kDns:
            return L"dns";
        case SshStage::kTcpConnect:
            return L"tcp_connect";
        case SshStage::kProxyConnect:
            return L"proxy_connect";
        case SshStage::kProxyAuth:
            return L"proxy_auth";
        case SshStage::kProxyResponse:
            return L"proxy_response";
        case SshStage::kProxyProtocol:
            return L"proxy_protocol";
        case SshStage::kHandshake:
            return L"handshake";
        case SshStage::kHostKeyUnknown:
            return L"host_key_unknown";
        case SshStage::kHostKeyChanged:
            return L"host_key_changed";
        case SshStage::kAuth:
            return L"auth";
        case SshStage::kDirectTcpip:
            return L"direct_tcpip";
        case SshStage::kBridge:
            return L"bridge";
        case SshStage::kChannel:
            return L"channel";
        case SshStage::kPty:
            return L"pty";
        case SshStage::kIo:
            return L"io";
        case SshStage::kTimeout:
            return L"timeout";
        case SshStage::kClosed:
            return L"closed";
    }
    return L"unknown";
}

const wchar_t* SshConnectionRoleName(SshConnectionRole role) noexcept {
    switch (role) {
        case SshConnectionRole::kTarget:
            return L"target";
        case SshConnectionRole::kJump:
            return L"jump";
    }
    return L"unknown";
}

const wchar_t* SshAuthMethodName(SshAuthMethod method) noexcept {
    switch (method) {
        case SshAuthMethod::kPassword:
            return L"password";
        case SshAuthMethod::kPublicKey:
            return L"publickey";
        case SshAuthMethod::kKeyboardInteractive:
            return L"keyboard-interactive";
    }
    return L"unknown";
}

const wchar_t* SshProxyTypeName(SshProxyType type) noexcept {
    switch (type) {
        case SshProxyType::kNone:
            return L"none";
        case SshProxyType::kHttpConnect:
            return L"http_connect";
        case SshProxyType::kSocks5:
            return L"socks5";
    }
    return L"unknown";
}

const wchar_t* SshProxyAuthMethodName(SshProxyAuthMethod method) noexcept {
    switch (method) {
        case SshProxyAuthMethod::kNone:
            return L"none";
        case SshProxyAuthMethod::kUsernamePassword:
            return L"username_password";
    }
    return L"unknown";
}

const wchar_t* SshErrorSourceName(SshErrorSource source) noexcept {
    switch (source) {
        case SshErrorSource::kNone:
            return L"none";
        case SshErrorSource::kConfig:
            return L"config";
        case SshErrorSource::kWinsock:
            return L"winsock";
        case SshErrorSource::kLibssh2:
            return L"libssh2";
        case SshErrorSource::kProxy:
            return L"proxy";
        case SshErrorSource::kInternal:
            return L"internal";
    }
    return L"unknown";
}

const wchar_t* SshFailureKindName(SshFailureKind failure) noexcept {
    switch (failure) {
        case SshFailureKind::kNone:
            return L"none";
        case SshFailureKind::kDnsTimeout:
            return L"dns_timeout";
        case SshFailureKind::kDnsCapacity:
            return L"dns_capacity";
        case SshFailureKind::kDnsAllocation:
            return L"dns_allocation";
        case SshFailureKind::kDnsResolve:
            return L"dns_resolve";
    }
    return L"unknown";
}

std::wstring FormatSshError(const SshError& error) {
    if (error.ok()) {
        return std::wstring();
    }

    std::wstring text = L"stage=";
    text += SshStageName(error.stage);
    text += L" source=";
    text += SshErrorSourceName(error.source);
    text += L" code=";
    text += std::to_wstring(error.code);
    if (error.failure != SshFailureKind::kNone) {
        text += L" failure=";
        text += SshFailureKindName(error.failure);
    }
    if (error.role != SshConnectionRole::kTarget) {
        text += L" role=";
        text += SshConnectionRoleName(error.role);
    }
    if (error.jump_count > 1) {
        if (error.role == SshConnectionRole::kJump && error.jump_index > 0) {
            text += L" hop=";
            text += std::to_wstring(error.jump_index);
            text += L"/";
            text += std::to_wstring(error.jump_count);
        } else if (error.role == SshConnectionRole::kTarget) {
            text += L" via=";
            text += std::to_wstring(error.jump_count);
        }
    }
    if (error.proxy_index > 0 && error.proxy_count > 1) {
        text += L" proxy=";
        text += std::to_wstring(error.proxy_index);
        text += L"/";
        text += std::to_wstring(error.proxy_count);
    }
    if (!error.detail.empty()) {
        text += L" detail=";
        text += error.detail;
    }
    return text;
}

void SshProxyConfig::ClearSecrets() noexcept {
    secure::WipeWideString(password);
}

SshProxyConfig::SshProxyConfig(SshProxyConfig&& other) noexcept
    : type(other.type),
      host(std::move(other.host)),
      port(other.port),
      auth_method(other.auth_method),
      username(std::move(other.username)),
      password(std::move(other.password)) {
    other.ClearSecrets();
}

SshProxyConfig& SshProxyConfig::operator=(SshProxyConfig&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    // Wipe the overwritten password before the wstring releases its buffer.
    ClearSecrets();
    type = other.type;
    host = std::move(other.host);
    port = other.port;
    auth_method = other.auth_method;
    username = std::move(other.username);
    password = std::move(other.password);
    other.ClearSecrets();
    return *this;
}

void SshProxyChainConfig::ClearSecrets() noexcept {
    // Clear credentials in place only; the topology (proxy order and
    // endpoints) is configuration, not secret material.
    for (SshProxyConfig& proxy : proxies) {
        proxy.ClearSecrets();
    }
}

SshProxyChainConfig::SshProxyChainConfig(
    SshProxyChainConfig&& other) noexcept
    : proxies(std::move(other.proxies)) {
    other.ClearSecrets();
}

SshProxyChainConfig& SshProxyChainConfig::operator=(
    SshProxyChainConfig&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    ClearSecrets();
    proxies = std::move(other.proxies);
    other.ClearSecrets();
    return *this;
}

void SshEndpointConfig::ClearSecrets() noexcept {
    proxy_chain.ClearSecrets();
}

void SshAuthConfig::ClearSecrets() noexcept {
    secure::WipeWideString(password);
    secure::WipeWideString(passphrase);
}

SshAuthConfig::SshAuthConfig(SshAuthConfig&& other) noexcept
    : method(other.method),
      password(std::move(other.password)),
      private_key_path(std::move(other.private_key_path)),
      public_key_path(std::move(other.public_key_path)),
      passphrase(std::move(other.passphrase)),
      keyboard_interactive(std::move(other.keyboard_interactive)) {
    other.ClearSecrets();
}

SshAuthConfig& SshAuthConfig::operator=(SshAuthConfig&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    ClearSecrets();
    method = other.method;
    password = std::move(other.password);
    private_key_path = std::move(other.private_key_path);
    public_key_path = std::move(other.public_key_path);
    passphrase = std::move(other.passphrase);
    keyboard_interactive = std::move(other.keyboard_interactive);
    other.ClearSecrets();
    return *this;
}

void SshJumpHopConfig::ClearSecrets() noexcept {
    endpoint.ClearSecrets();
    auth.ClearSecrets();
}

SshJumpHopConfig::SshJumpHopConfig(SshJumpHopConfig&& other) noexcept
    : endpoint(std::move(other.endpoint)), auth(std::move(other.auth)) {
    other.ClearSecrets();
}

SshJumpHopConfig& SshJumpHopConfig::operator=(
    SshJumpHopConfig&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    ClearSecrets();
    endpoint = std::move(other.endpoint);
    auth = std::move(other.auth);
    other.ClearSecrets();
    return *this;
}

void SshJumpConfig::ClearSecrets() noexcept {
    endpoint.ClearSecrets();
    auth.ClearSecrets();
}

SshJumpConfig::SshJumpConfig(SshJumpConfig&& other) noexcept
    : enabled(other.enabled),
      endpoint(std::move(other.endpoint)),
      auth(std::move(other.auth)) {
    other.ClearSecrets();
}

SshJumpConfig& SshJumpConfig::operator=(SshJumpConfig&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    ClearSecrets();
    enabled = other.enabled;
    endpoint = std::move(other.endpoint);
    auth = std::move(other.auth);
    other.ClearSecrets();
    return *this;
}

SshSessionConfig::SshSessionConfig(SshSessionConfig&& other) noexcept
    : endpoint(std::move(other.endpoint)),
      terminal(std::move(other.terminal)),
      auth(std::move(other.auth)),
      jumps(std::move(other.jumps)) {
    other.ClearSecrets();
}

SshSessionConfig& SshSessionConfig::operator=(
    SshSessionConfig&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    ClearSecrets();
    endpoint = std::move(other.endpoint);
    terminal = std::move(other.terminal);
    auth = std::move(other.auth);
    jumps = std::move(other.jumps);
    other.ClearSecrets();
    return *this;
}

bool ValidateSshProxyConfig(const SshProxyConfig& proxy, SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }

    switch (proxy.type) {
        case SshProxyType::kNone:
            // A disabled proxy deliberately ignores stale optional fields.
            return true;
        case SshProxyType::kHttpConnect:
        case SshProxyType::kSocks5:
            break;
        default:
            return RejectConfig(error, L"unknown proxy type");
    }

    if (IsBlank(proxy.host)) {
        return RejectConfig(error, L"proxy host is empty");
    }
    if (proxy.port == 0) {
        return RejectConfig(error, L"proxy port is zero");
    }

    switch (proxy.auth_method) {
        case SshProxyAuthMethod::kNone:
            return true;
        case SshProxyAuthMethod::kUsernamePassword:
            if (IsBlank(proxy.username)) {
                return RejectConfig(error, L"proxy username is empty");
            }
            if (proxy.password.empty()) {
                return RejectConfig(error, L"proxy password is empty");
            }
            return true;
        default:
            return RejectConfig(error, L"unknown proxy authentication method");
    }
}

bool ValidateSshProxyChainConfig(const SshProxyChainConfig& chain,
                                 SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }

    if (chain.proxies.size() > kMaxSshProxyHops) {
        return RejectConfig(error, L"too many proxy hops");
    }
    for (const SshProxyConfig& proxy : chain.proxies) {
        if (proxy.type == SshProxyType::kNone) {
            return RejectConfig(error, L"proxy chain contains disabled proxy");
        }
        if (!ValidateSshProxyConfig(proxy, error)) {
            return false;
        }
    }
    return true;
}

bool ValidateSshEndpointConfig(const SshEndpointConfig& endpoint,
                               SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }

    if (IsBlank(endpoint.host)) {
        return RejectConfig(error, L"host is empty");
    }
    if (endpoint.port == 0) {
        return RejectConfig(error, L"port is zero");
    }
    if (IsBlank(endpoint.user)) {
        return RejectConfig(error, L"user is empty");
    }
    if (!endpoint.dial_host.empty() && IsBlank(endpoint.dial_host)) {
        return RejectConfig(error, L"dial host is blank");
    }
    if (endpoint.connect_timeout_ms == 0) {
        return RejectConfig(error, L"connect timeout is zero");
    }
    if (endpoint.keepalive.idle_ms == 0 ||
        endpoint.keepalive.interval_ms == 0 ||
        endpoint.keepalive.retry_count == 0) {
        return RejectConfig(error, L"keepalive values must be non-zero");
    }
    if (!ValidateSshProxyChainConfig(endpoint.proxy_chain, error)) {
        return false;
    }
    return true;
}

bool ValidateSshTerminalConfig(const SshTerminalConfig& terminal,
                               SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }

    if (IsBlank(terminal.term)) {
        return RejectConfig(error, L"term is empty");
    }
    if (terminal.columns == 0) {
        return RejectConfig(error, L"pty columns are zero");
    }
    if (terminal.rows == 0) {
        return RejectConfig(error, L"pty rows are zero");
    }
    return true;
}

bool ValidateSshAuthConfig(const SshAuthConfig& auth, SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }

    switch (auth.method) {
        case SshAuthMethod::kPassword:
            if (auth.password.empty()) {
                return RejectConfig(error, L"password is empty");
            }
            break;
        case SshAuthMethod::kPublicKey:
            if (IsBlank(auth.private_key_path)) {
                return RejectConfig(error, L"private key path is empty");
            }
            break;
        case SshAuthMethod::kKeyboardInteractive:
            if (!auth.keyboard_interactive) {
                return RejectConfig(error, L"keyboard-interactive callback is missing");
            }
            break;
        default:
            return RejectConfig(error, L"unknown authentication method");
    }

    return true;
}

bool ValidateSshJumpHopConfig(const SshJumpHopConfig& jump, SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }

    if (!ValidateSshEndpointConfig(jump.endpoint, error)) {
        return false;
    }
    return ValidateSshAuthConfig(jump.auth, error);
}

bool ValidateSshJumpConfig(const SshJumpConfig& jump, SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }

    if (!jump.enabled) {
        // A disabled jump deliberately ignores stale optional fields; secrets
        // are still cleared by SshJumpConfig::ClearSecrets().
        return true;
    }
    if (!ValidateSshEndpointConfig(jump.endpoint, error)) {
        return false;
    }
    return ValidateSshAuthConfig(jump.auth, error);
}

bool ValidateSshSessionConfig(const SshSessionConfig& config, SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }

    if (config.jumps.size() > kMaxSshJumpHops) {
        return RejectConfig(error, L"too many jump hops");
    }

    std::size_t proxy_hops = config.endpoint.proxy_chain.proxies.size();
    for (const SshJumpHopConfig& jump : config.jumps) {
        proxy_hops += jump.endpoint.proxy_chain.proxies.size();
        if (proxy_hops > kMaxSshProxyHops) {
            return RejectConfig(error, L"too many proxy hops");
        }
    }
    if (proxy_hops > kMaxSshProxyHops) {
        return RejectConfig(error, L"too many proxy hops");
    }

    if (!ValidateSshEndpointConfig(config.endpoint, error)) {
        return false;
    }
    for (const SshJumpHopConfig& jump : config.jumps) {
        if (!ValidateSshJumpHopConfig(jump, error)) {
            return false;
        }
    }
    if (!ValidateSshTerminalConfig(config.terminal, error)) {
        return false;
    }
    return ValidateSshAuthConfig(config.auth, error);
}

}  // namespace sutty::ssh
