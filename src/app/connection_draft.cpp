#include "connection_draft.h"

#include <windows.h>

#include "sutty/secure_wipe.h"

#include <atomic>
#include <cerrno>
#include <cwchar>
#include <limits>
#include <new>
#include <string_view>
#include <utility>

namespace sutty {
namespace {

#ifdef SUTTY_D2D_TEST_HOOKS
std::atomic<bool> g_fail_next_validation_message_for_testing{false};
#endif

constexpr std::wstring_view kWhitespace = L" \t\r\n";
constexpr std::size_t kMaxHostLength = 253;
constexpr std::size_t kMaxUserLength = 64;
constexpr std::size_t kMaxChainNodes =
    ssh::kMaxSshJumpHops + ssh::kMaxSshProxyHops;

bool IsBlank(std::wstring_view value) noexcept {
    return value.find_first_not_of(kWhitespace) == std::wstring_view::npos;
}

bool HasControlCharacter(std::wstring_view value) noexcept {
    for (const wchar_t ch : value) {
        const unsigned int code = static_cast<unsigned int>(ch);
        if (code <= 0x1Fu || (code >= 0x7Fu && code <= 0x9Fu)) {
            return true;
        }
    }
    return false;
}

bool Reject(ConnectionDraftError* error, ConnectionDraftField field,
            const wchar_t* message) {
#ifdef SUTTY_D2D_TEST_HOOKS
    if (g_fail_next_validation_message_for_testing.exchange(
            false, std::memory_order_acq_rel)) {
        throw std::bad_alloc();
    }
#endif
    if (error != nullptr) {
        error->field = field;
        error->message = message;
    }
    return false;
}

bool RejectNode(ConnectionDraftError* error, ConnectionDraftField field,
                const wchar_t* message, std::size_t index) {
    Reject(error, field, message);
    if (error != nullptr) {
        error->chain_node = true;
        error->chain_index = index;
    }
    return false;
}

std::wstring_view Trim(std::wstring_view value) noexcept {
    const std::size_t first = value.find_first_not_of(kWhitespace);
    if (first == std::wstring_view::npos) {
        return {};
    }
    const std::size_t last = value.find_last_not_of(kWhitespace);
    return value.substr(first, last - first + 1);
}

bool ValidateProxyNode(const ssh::SshProxyConfig& proxy,
                       ConnectionDraftError* error, std::size_t index) {
    switch (proxy.type) {
        case ssh::SshProxyType::kHttpConnect:
        case ssh::SshProxyType::kSocks5:
            break;
        case ssh::SshProxyType::kNone:
            return RejectNode(error, ConnectionDraftField::kProxyType,
                              L"代理类型无效，请选择 HTTP CONNECT 或 SOCKS5",
                              index);
        default:
            return RejectNode(error, ConnectionDraftField::kProxyType,
                              L"未知的代理类型", index);
    }
    if (IsBlank(proxy.host)) {
        return RejectNode(error, ConnectionDraftField::kProxyHost,
                          L"代理主机不能为空", index);
    }
    if (HasControlCharacter(proxy.host)) {
        return RejectNode(error, ConnectionDraftField::kProxyHost,
                          L"代理主机不能包含控制字符", index);
    }
    if (proxy.host.size() > kMaxHostLength) {
        return RejectNode(error, ConnectionDraftField::kProxyHost,
                          L"代理主机名不能超过 253 个字符", index);
    }
    if (proxy.port == 0) {
        return RejectNode(error, ConnectionDraftField::kProxyPort,
                          L"代理端口必须在 1..65535 范围内", index);
    }
    switch (proxy.auth_method) {
        case ssh::SshProxyAuthMethod::kNone:
            return true;
        case ssh::SshProxyAuthMethod::kUsernamePassword:
            if (IsBlank(proxy.username)) {
                return RejectNode(error, ConnectionDraftField::kProxyUsername,
                                  L"代理用户名不能为空", index);
            }
            if (HasControlCharacter(proxy.username)) {
                return RejectNode(error, ConnectionDraftField::kProxyUsername,
                                  L"代理用户名不能包含控制字符", index);
            }
            if (proxy.username.size() > kMaxUserLength) {
                return RejectNode(error, ConnectionDraftField::kProxyUsername,
                                  L"代理用户名不能超过 64 个字符", index);
            }
            if (proxy.password.empty()) {
                return RejectNode(error, ConnectionDraftField::kProxyPassword,
                                  L"代理密码不能为空", index);
            }
            return true;
        default:
            return RejectNode(error, ConnectionDraftField::kProxyAuthMethod,
                              L"未知的代理认证方式", index);
    }
}

bool ValidateJumpNode(const ssh::SshJumpHopConfig& jump,
                      ConnectionDraftError* error, std::size_t index) {
    if (IsBlank(jump.endpoint.host)) {
        return RejectNode(error, ConnectionDraftField::kJumpHost,
                          L"跳板主机不能为空", index);
    }
    if (HasControlCharacter(jump.endpoint.host)) {
        return RejectNode(error, ConnectionDraftField::kJumpHost,
                          L"跳板主机不能包含控制字符", index);
    }
    if (jump.endpoint.host.size() > kMaxHostLength) {
        return RejectNode(error, ConnectionDraftField::kJumpHost,
                          L"跳板主机名不能超过 253 个字符", index);
    }
    if (jump.endpoint.port == 0) {
        return RejectNode(error, ConnectionDraftField::kJumpPort,
                          L"跳板端口必须在 1..65535 范围内", index);
    }
    if (IsBlank(jump.endpoint.user)) {
        return RejectNode(error, ConnectionDraftField::kJumpUser,
                          L"跳板用户名不能为空", index);
    }
    if (HasControlCharacter(jump.endpoint.user)) {
        return RejectNode(error, ConnectionDraftField::kJumpUser,
                          L"跳板用户名不能包含控制字符", index);
    }
    if (jump.endpoint.user.size() > kMaxUserLength) {
        return RejectNode(error, ConnectionDraftField::kJumpUser,
                          L"跳板用户名不能超过 64 个字符", index);
    }
    switch (jump.auth.method) {
        case ssh::SshAuthMethod::kPassword:
            if (jump.auth.password.empty()) {
                return RejectNode(error, ConnectionDraftField::kJumpPassword,
                                  L"跳板密码不能为空", index);
            }
            return true;
        case ssh::SshAuthMethod::kPublicKey:
            if (IsBlank(jump.auth.private_key_path)) {
                return RejectNode(error, ConnectionDraftField::kJumpPrivateKey,
                                  L"跳板私钥路径不能为空", index);
            }
            return true;
        case ssh::SshAuthMethod::kKeyboardInteractive:
            return RejectNode(
                error, ConnectionDraftField::kJumpAuthMethod,
                L"当前连接对话框不支持跳板 keyboard-interactive 认证；请改用密码或公钥",
                index);
        default:
            return RejectNode(error, ConnectionDraftField::kJumpAuthMethod,
                              L"未知的跳板认证方式", index);
    }
}

}  // namespace

ConnectionChainNode::ConnectionChainNode(ConnectionChainNode&& other) noexcept
    : kind(other.kind),
      proxy(std::move(other.proxy)),
      jump(std::move(other.jump)) {
    other.ClearSecrets();
}

ConnectionChainNode& ConnectionChainNode::operator=(
    ConnectionChainNode&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    ClearSecrets();
    kind = other.kind;
    proxy = std::move(other.proxy);
    jump = std::move(other.jump);
    other.ClearSecrets();
    return *this;
}

void ConnectionChainNode::ClearSecrets() noexcept {
    proxy.ClearSecrets();
    jump.ClearSecrets();
}

ConnectionDraft::~ConnectionDraft() {
    ClearSecrets();
}

ConnectionDraft::ConnectionDraft(ConnectionDraft&& other) noexcept
    : host(std::move(other.host)),
      port(other.port),
      user(std::move(other.user)),
      auth_method(other.auth_method),
      password(std::move(other.password)),
      private_key_path(std::move(other.private_key_path)),
      public_key_path(std::move(other.public_key_path)),
      passphrase(std::move(other.passphrase)),
      chain(std::move(other.chain)) {
    other.ClearSecrets();
}

ConnectionDraft& ConnectionDraft::operator=(ConnectionDraft&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    ClearSecrets();
    host = std::move(other.host);
    port = other.port;
    user = std::move(other.user);
    auth_method = other.auth_method;
    password = std::move(other.password);
    private_key_path = std::move(other.private_key_path);
    public_key_path = std::move(other.public_key_path);
    passphrase = std::move(other.passphrase);
    chain = std::move(other.chain);
    other.ClearSecrets();
    return *this;
}

void ConnectionDraft::ClearSecrets() noexcept {
    secure::WipeWideString(password);
    secure::WipeWideString(passphrase);
    for (ConnectionChainNode& node : chain) {
        node.ClearSecrets();
    }
}

bool ParseConnectionPort(const std::wstring& text, std::uint16_t* port,
                         ConnectionDraftError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (port == nullptr) {
        return Reject(error, ConnectionDraftField::kPort,
                      L"内部错误：端口输出为空");
    }

    const std::wstring_view trimmed = Trim(text);
    if (trimmed.empty()) {
        return Reject(error, ConnectionDraftField::kPort, L"端口不能为空");
    }

    const std::wstring value(trimmed);
    errno = 0;
    wchar_t* end = nullptr;
    const unsigned long parsed = std::wcstoul(value.c_str(), &end, 10);
    if (errno == ERANGE || errno != 0 || end == value.c_str() ||
        end != value.c_str() + value.size() || parsed == 0 ||
        parsed > std::numeric_limits<std::uint16_t>::max()) {
        return Reject(error, ConnectionDraftField::kPort,
                      L"端口必须是 1..65535 的整数");
    }

    *port = static_cast<std::uint16_t>(parsed);
    return true;
}

bool ValidateConnectionDraft(const ConnectionDraft& draft,
                             ConnectionDraftError* error) {
    if (error != nullptr) {
        error->Clear();
    }

    if (IsBlank(draft.host)) {
        return Reject(error, ConnectionDraftField::kHost, L"主机不能为空");
    }
    if (HasControlCharacter(draft.host)) {
        return Reject(error, ConnectionDraftField::kHost,
                      L"主机不能包含控制字符");
    }
    if (draft.host.size() > kMaxHostLength) {
        return Reject(error, ConnectionDraftField::kHost,
                      L"主机名不能超过 253 个字符");
    }
    if (draft.port == 0) {
        return Reject(error, ConnectionDraftField::kPort,
                      L"端口必须在 1..65535 范围内");
    }
    if (IsBlank(draft.user)) {
        return Reject(error, ConnectionDraftField::kUser, L"用户名不能为空");
    }
    if (HasControlCharacter(draft.user)) {
        return Reject(error, ConnectionDraftField::kUser,
                      L"用户名不能包含控制字符");
    }
    if (draft.user.size() > kMaxUserLength) {
        return Reject(error, ConnectionDraftField::kUser,
                      L"用户名不能超过 64 个字符");
    }

    switch (draft.auth_method) {
        case ssh::SshAuthMethod::kPassword:
        case ssh::SshAuthMethod::kPublicKey:
            break;
        case ssh::SshAuthMethod::kKeyboardInteractive:
            return Reject(
                error, ConnectionDraftField::kAuthMethod,
                L"当前连接对话框不支持 keyboard-interactive 认证；请改用密码或公钥");
        default:
            return Reject(error, ConnectionDraftField::kAuthMethod,
                          L"未知的认证方式");
    }

    std::size_t jump_count = 0;
    std::size_t proxy_count = 0;
    for (const ConnectionChainNode& node : draft.chain) {
        if (node.kind == ConnectionChainNodeKind::kJump) {
            ++jump_count;
        } else if (node.kind == ConnectionChainNodeKind::kProxy) {
            ++proxy_count;
        } else {
            return Reject(error, ConnectionDraftField::kChain,
                          L"连接链包含未知节点类型");
        }
    }
    if (draft.chain.size() > kMaxChainNodes) {
        return Reject(error, ConnectionDraftField::kChain,
                      L"连接链最多包含 8 个节点");
    }
    if (jump_count > ssh::kMaxSshJumpHops) {
        return Reject(error, ConnectionDraftField::kChain,
                      L"SSH 跳板最多支持 4 个");
    }
    if (proxy_count > ssh::kMaxSshProxyHops) {
        return Reject(error, ConnectionDraftField::kChain,
                      L"代理最多支持 4 个");
    }

    for (std::size_t i = 0; i < draft.chain.size(); ++i) {
        const ConnectionChainNode& node = draft.chain[i];
        const bool valid =
            node.kind == ConnectionChainNodeKind::kJump
                ? ValidateJumpNode(node.jump, error, i)
                : ValidateProxyNode(node.proxy, error, i);
        if (!valid) {
            return false;
        }
    }

    switch (draft.auth_method) {
        case ssh::SshAuthMethod::kPassword:
            if (draft.password.empty()) {
                return Reject(error, ConnectionDraftField::kPassword,
                              L"密码不能为空");
            }
            break;
        case ssh::SshAuthMethod::kPublicKey:
            if (IsBlank(draft.private_key_path)) {
                return Reject(error, ConnectionDraftField::kPrivateKey,
                              L"私钥路径不能为空");
            }
            break;
        case ssh::SshAuthMethod::kKeyboardInteractive:
        default:
            return false;
    }

    return true;
}

bool BuildSshSessionConfig(ConnectionDraft draft,
                           ssh::SshSessionConfig* config,
                           ConnectionDraftError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    if (config == nullptr) {
        draft.ClearSecrets();
        return Reject(error, ConnectionDraftField::kNone,
                      L"内部错误：输出配置为空");
    }

    if (!ValidateConnectionDraft(draft, error)) {
        config->ClearSecrets();
        *config = ssh::SshSessionConfig{};
        draft.ClearSecrets();
        return false;
    }

    ssh::SshSessionConfig built;
    built.endpoint.host = std::wstring(Trim(draft.host));
    built.endpoint.port = draft.port;
    built.endpoint.user = std::move(draft.user);
    built.auth.method = draft.auth_method;

    // Consecutive proxy nodes are the ingress proxy chain of the next SSH
    // node; proxies after the last jump chain to the target.
    ssh::SshProxyChainConfig pending_proxies;
    for (ConnectionChainNode& node : draft.chain) {
        if (node.kind == ConnectionChainNodeKind::kProxy) {
            pending_proxies.proxies.emplace_back();
            ssh::SshProxyConfig& dst = pending_proxies.proxies.back();
            ssh::SshProxyConfig& src = node.proxy;
            dst.type = src.type;
            dst.host = std::wstring(Trim(src.host));
            dst.port = src.port;
            dst.auth_method = src.auth_method;
            if (src.auth_method ==
                ssh::SshProxyAuthMethod::kUsernamePassword) {
                dst.username = std::move(src.username);
                dst.password = std::move(src.password);
            }
            continue;
        }

        built.jumps.emplace_back();
        ssh::SshJumpHopConfig& hop = built.jumps.back();
        hop.endpoint.host = std::wstring(Trim(node.jump.endpoint.host));
        hop.endpoint.port = node.jump.endpoint.port;
        hop.endpoint.user = std::move(node.jump.endpoint.user);
        hop.endpoint.proxy_chain = std::move(pending_proxies);
        pending_proxies = ssh::SshProxyChainConfig{};
        hop.auth.method = node.jump.auth.method;
        switch (node.jump.auth.method) {
            case ssh::SshAuthMethod::kPassword:
                hop.auth.password = std::move(node.jump.auth.password);
                break;
            case ssh::SshAuthMethod::kPublicKey:
                hop.auth.private_key_path =
                    std::move(node.jump.auth.private_key_path);
                hop.auth.public_key_path =
                    std::move(node.jump.auth.public_key_path);
                hop.auth.passphrase = std::move(node.jump.auth.passphrase);
                break;
            case ssh::SshAuthMethod::kKeyboardInteractive:
            default:
                // ValidateConnectionDraft() already rejects these methods.
                draft.ClearSecrets();
                return Reject(error, ConnectionDraftField::kJumpAuthMethod,
                              L"未知的跳板认证方式");
        }
    }
    built.endpoint.proxy_chain = std::move(pending_proxies);

    switch (draft.auth_method) {
        case ssh::SshAuthMethod::kPassword:
            built.auth.password = std::move(draft.password);
            break;
        case ssh::SshAuthMethod::kPublicKey:
            built.auth.private_key_path = std::move(draft.private_key_path);
            built.auth.public_key_path = std::move(draft.public_key_path);
            built.auth.passphrase = std::move(draft.passphrase);
            break;
        case ssh::SshAuthMethod::kKeyboardInteractive:
        default:
            // ValidateConnectionDraft() already rejects these methods.
            draft.ClearSecrets();
            return Reject(error, ConnectionDraftField::kAuthMethod,
                          L"未知的认证方式");
    }

    // Clear any secrets already held by the caller's output before replacing
    // it. This keeps a stale password from surviving a rebuild.
    config->ClearSecrets();
    *config = std::move(built);
    draft.ClearSecrets();
    return true;
}

bool SshConfigHasReusableCredentials(
    const ssh::SshSessionConfig& config) noexcept {
    const auto proxy_ok = [](const ssh::SshProxyConfig& proxy) noexcept {
        if (proxy.type != ssh::SshProxyType::kHttpConnect &&
            proxy.type != ssh::SshProxyType::kSocks5) {
            return false;
        }
        if (IsBlank(proxy.host) || proxy.host.size() > kMaxHostLength ||
            proxy.port == 0 || HasControlCharacter(proxy.host)) {
            return false;
        }
        if (proxy.auth_method == ssh::SshProxyAuthMethod::kNone) {
            return true;
        }
        if (proxy.auth_method !=
            ssh::SshProxyAuthMethod::kUsernamePassword) {
            return false;
        }
        return !IsBlank(proxy.username) &&
               proxy.username.size() <= kMaxUserLength &&
               !HasControlCharacter(proxy.username) &&
               !proxy.password.empty();
    };
    const auto endpoint_ok = [&proxy_ok](
                                 const ssh::SshEndpointConfig& endpoint) {
        if (IsBlank(endpoint.host) || endpoint.host.size() > kMaxHostLength ||
            HasControlCharacter(endpoint.host) || endpoint.port == 0 ||
            IsBlank(endpoint.user) || endpoint.user.size() > kMaxUserLength ||
            HasControlCharacter(endpoint.user)) {
            return false;
        }
        for (const ssh::SshProxyConfig& proxy :
             endpoint.proxy_chain.proxies) {
            if (!proxy_ok(proxy)) {
                return false;
            }
        }
        return true;
    };
    const auto auth_ok = [](const ssh::SshAuthConfig& auth) noexcept {
        switch (auth.method) {
            case ssh::SshAuthMethod::kPassword:
                return !auth.password.empty();
            case ssh::SshAuthMethod::kPublicKey:
                return !IsBlank(auth.private_key_path);
            case ssh::SshAuthMethod::kKeyboardInteractive:
            default:
                return false;
        }
    };

    if (!endpoint_ok(config.endpoint) || !auth_ok(config.auth)) {
        return false;
    }
    for (const ssh::SshJumpHopConfig& jump : config.jumps) {
        if (!endpoint_ok(jump.endpoint) || !auth_ok(jump.auth)) {
            return false;
        }
    }
    return true;
}

ConnectionDraft MakePrefillDraftFromSshConfig(
    const ssh::SshSessionConfig& config) {
    ConnectionDraft draft;
    draft.host = config.endpoint.host;
    draft.port = config.endpoint.port;
    draft.user = config.endpoint.user;
    draft.auth_method = config.auth.method;
    draft.private_key_path = config.auth.private_key_path;
    draft.public_key_path = config.auth.public_key_path;

    const auto append_proxy = [&draft](const ssh::SshProxyConfig& proxy) {
        ConnectionChainNode node;
        node.kind = ConnectionChainNodeKind::kProxy;
        node.proxy.type = proxy.type;
        node.proxy.host = proxy.host;
        node.proxy.port = proxy.port;
        node.proxy.auth_method = proxy.auth_method;
        if (proxy.auth_method ==
            ssh::SshProxyAuthMethod::kUsernamePassword) {
            node.proxy.username = proxy.username;
        }
        draft.chain.push_back(std::move(node));
    };

    for (const ssh::SshJumpHopConfig& jump : config.jumps) {
        for (const ssh::SshProxyConfig& proxy :
             jump.endpoint.proxy_chain.proxies) {
            append_proxy(proxy);
        }
        ConnectionChainNode node;
        node.kind = ConnectionChainNodeKind::kJump;
        node.jump.endpoint.host = jump.endpoint.host;
        node.jump.endpoint.port = jump.endpoint.port;
        node.jump.endpoint.user = jump.endpoint.user;
        node.jump.auth.method = jump.auth.method;
        node.jump.auth.private_key_path = jump.auth.private_key_path;
        node.jump.auth.public_key_path = jump.auth.public_key_path;
        draft.chain.push_back(std::move(node));
    }
    for (const ssh::SshProxyConfig& proxy :
         config.endpoint.proxy_chain.proxies) {
        append_proxy(proxy);
    }
    return draft;
}

#ifdef SUTTY_D2D_TEST_HOOKS
void FailNextConnectionDraftValidationMessageForTesting() noexcept {
    g_fail_next_validation_message_for_testing.store(
        true, std::memory_order_release);
}
#endif

}  // namespace sutty