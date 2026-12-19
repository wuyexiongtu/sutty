#include "connection_chain.h"

#include <winsock2.h>
#include <windows.h>

#include <string>
#include <utility>
#include <vector>

namespace sutty::ssh {
namespace {

void SetError(SshError* error,
              SshStage stage,
              SshErrorSource source,
              int code,
              std::wstring detail,
              SshFailureKind failure = SshFailureKind::kNone) {
    if (error == nullptr) {
        return;
    }
    error->Clear();
    error->stage = stage;
    error->source = source;
    error->failure = failure;
    error->code = code;
    error->detail = std::move(detail);
}

std::string WideToUtf8(std::wstring_view text) {
    if (text.empty()) {
        return std::string();
    }
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                         text.data(),
                                         static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return std::string();
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                            static_cast<int>(text.size()), out.data(), size,
                            nullptr, nullptr) <= 0) {
        return std::string();
    }
    return out;
}

bool IsProxyStage(SshStage stage) noexcept {
    return stage == SshStage::kProxyConnect ||
           stage == SshStage::kProxyAuth ||
           stage == SshStage::kProxyResponse ||
           stage == SshStage::kProxyProtocol;
}

void ApplyNodeLocation(SshError* error, SshConnectionRole role,
                       std::uint8_t jump_index, std::uint8_t jump_count) {
    if (error == nullptr) {
        return;
    }
    if (role == SshConnectionRole::kJump) {
        error->role = SshConnectionRole::kJump;
    }
    error->jump_index = jump_index;
    error->jump_count = jump_count;
}

void ApplyProxyLocation(SshError* error, std::uint8_t proxy_index,
                        std::uint8_t proxy_count) {
    if (error == nullptr) {
        return;
    }
    if (error->proxy_count == 0 && proxy_count != 0) {
        error->proxy_count = proxy_count;
    }
    if (error->proxy_index == 0 && proxy_index != 0) {
        error->proxy_index = proxy_index;
    }
}

void SetTcpError(SshError* error,
                 const sutty::net::TcpConnectOutcome& outcome) {
    const bool dns_stage = outcome.stage == sutty::net::TcpStage::Dns;
    if (outcome.status == sutty::net::TcpStatus::Timeout) {
        const std::wstring stage = dns_stage ? L"DNS" : L"TCP connect";
        SetError(error, SshStage::kTimeout, SshErrorSource::kWinsock,
                 WSAETIMEDOUT, stage + L" timed out",
                 dns_stage ? SshFailureKind::kDnsTimeout
                           : SshFailureKind::kNone);
        return;
    }

    std::wstring detail = sutty::net::Utf8ToWide(outcome.detail);
    if (dns_stage) {
        SshFailureKind failure = SshFailureKind::kDnsResolve;
        if (detail == L"resolver capacity exhausted") {
            failure = SshFailureKind::kDnsCapacity;
        } else if (detail == L"resolver allocation failed") {
            failure = SshFailureKind::kDnsAllocation;
        }
        std::wstring message = L"DNS resolution failed";
        if (!detail.empty()) {
            message += L": ";
            message += detail;
        }
        SetError(error, SshStage::kDns, SshErrorSource::kWinsock,
                 outcome.nativeError, std::move(message), failure);
        return;
    }

    std::wstring message = L"TCP connect failed";
    if (!detail.empty()) {
        message += L": ";
        message += detail;
    }
    message += L" attempts=";
    message += std::to_wstring(outcome.attempts);
    SetError(error, SshStage::kTcpConnect, SshErrorSource::kWinsock,
             outcome.nativeError, std::move(message));
}

#ifdef SUTTY_CONNECTION_CHAIN_TEST_HOOKS
std::function<void()> g_proxy_chain_challenge_retry_hook_for_test;
#endif

}  // namespace

#ifdef SUTTY_CONNECTION_CHAIN_TEST_HOOKS
void SetProxyChainChallengeRetryHookForTest(std::function<void()> hook) {
    g_proxy_chain_challenge_retry_hook_for_test = std::move(hook);
}
#endif

void SetChainProxyError(SshError* error,
                        const ProxyConnectResult& result,
                        SshConnectionRole role,
                        std::uint8_t proxy_index,
                        std::uint8_t proxy_count) {
    SshStage stage = SshStage::kProxyConnect;
    SshErrorSource source = SshErrorSource::kWinsock;
    const wchar_t* fallback = L"proxy connection failed";

    switch (result.failure) {
        case ProxyConnectFailure::kConfig:
            stage = SshStage::kConfig;
            source = SshErrorSource::kConfig;
            fallback = L"proxy configuration is invalid";
            break;
        case ProxyConnectFailure::kAuth:
            stage = SshStage::kProxyAuth;
            source = SshErrorSource::kProxy;
            fallback = L"proxy authentication failed";
            break;
        case ProxyConnectFailure::kResponse:
            stage = SshStage::kProxyResponse;
            source = SshErrorSource::kProxy;
            fallback = L"proxy rejected the connection";
            break;
        case ProxyConnectFailure::kProtocol:
            stage = SshStage::kProxyProtocol;
            source = SshErrorSource::kProxy;
            fallback = L"proxy protocol error";
            break;
        case ProxyConnectFailure::kConnect:
        case ProxyConnectFailure::kNone:
            break;
    }

    std::wstring detail = sutty::net::Utf8ToWide(result.detail);
    if (detail.empty()) {
        detail = fallback;
    }
    SetError(error, stage, source, result.code, std::move(detail));
    if (error != nullptr) {
        error->role = role;
        if (IsProxyStage(stage)) {
            error->proxy_index = proxy_index;
            error->proxy_count = proxy_count;
        }
    }
}

bool ConnectChainBaseTcp(const std::wstring& host,
                         std::uint16_t port,
                         sutty::net::Clock::time_point deadline,
                         const std::atomic<bool>* connect_cancel,
                         bool dialing_first_proxy,
                         sutty::net::UniqueSocket* out_socket,
                         SshError* error) {
    if (out_socket == nullptr) {
        SetError(error, SshStage::kConfig, SshErrorSource::kInternal, 0,
                 L"chain base socket output is null");
        return false;
    }
    const std::string host_utf8 = WideToUtf8(host);
    if (host_utf8.empty()) {
        // Invalid host text is a configuration error on both direct and
        // proxy-dial paths; keep the classification explicit.
        SetError(error, SshStage::kConfig, SshErrorSource::kInternal, 0,
                 L"host is not valid UTF-8");
        return false;
    }

    const sutty::net::TcpConnectOutcome outcome =
        sutty::net::ConnectTcpDeadline(host_utf8, port, deadline,
                                       connect_cancel);
    if (!outcome.ok()) {
        if (!dialing_first_proxy) {
            SetTcpError(error, outcome);
            return false;
        }
        std::wstring message = L"proxy connect failed";
        if (!outcome.detail.empty()) {
            message += L": ";
            message += sutty::net::Utf8ToWide(outcome.detail);
        }
        if (outcome.status == sutty::net::TcpStatus::Timeout) {
            SetError(error, SshStage::kProxyConnect,
                     SshErrorSource::kWinsock, WSAETIMEDOUT,
                     std::move(message));
        } else {
            SetError(error, SshStage::kProxyConnect,
                     SshErrorSource::kWinsock, outcome.nativeError,
                     std::move(message));
        }
        return false;
    }
    out_socket->Reset(outcome.socket);
    return true;
}

bool DialThroughProxyChain(const SshProxyChainConfig& chain,
                           const std::wstring& target_host,
                           std::uint16_t target_port,
                           sutty::net::Clock::time_point deadline,
                           const ChainBaseConnect& base_connect,
                           SshConnectionRole error_role,
                           sutty::net::UniqueSocket* out_socket,
                           SshError* error,
                           std::uint8_t jump_index,
                           std::uint8_t jump_count) {
    if (out_socket == nullptr) {
        SetError(error, SshStage::kConfig, SshErrorSource::kInternal, 0,
                 L"chain socket output is null");
        ApplyNodeLocation(error, error_role, jump_index, jump_count);
        return false;
    }
    out_socket->Close();
    if (!base_connect) {
        SetError(error, SshStage::kConfig, SshErrorSource::kInternal, 0,
                 L"chain base connector is not set");
        ApplyNodeLocation(error, error_role, jump_index, jump_count);
        return false;
    }
    if (chain.proxies.empty()) {
        const bool ok = base_connect(target_host, target_port, deadline,
                                     out_socket, error);
        if (!ok) {
            ApplyNodeLocation(error, error_role, jump_index, jump_count);
        }
        return ok;
    }

    const std::size_t count = chain.proxies.size();
    std::vector<std::string> proxy_hosts(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (chain.proxies[i].type == SshProxyType::kNone) {
            SetError(error, SshStage::kConfig, SshErrorSource::kConfig,
                     ERROR_INVALID_PARAMETER,
                     L"proxy chain contains an empty hop");
            ApplyNodeLocation(error, error_role, jump_index, jump_count);
            return false;
        }
        proxy_hosts[i] = WideToUtf8(chain.proxies[i].host);
        if (proxy_hosts[i].empty()) {
            SetError(error, SshStage::kConfig, SshErrorSource::kConfig,
                     ERROR_INVALID_PARAMETER,
                     L"proxy host is not valid UTF-8");
            ApplyNodeLocation(error, error_role, jump_index, jump_count);
            return false;
        }
    }

    const std::string target_utf8 = WideToUtf8(target_host);
    if (target_utf8.empty()) {
        SetError(error, SshStage::kConfig, SshErrorSource::kConfig,
                 ERROR_INVALID_PARAMETER,
                 L"host is not valid UTF-8");
        ApplyNodeLocation(error, error_role, jump_index, jump_count);
        return false;
    }

    // Each HTTP proxy may answer the first CONNECT without credentials with
    // 407 + Basic challenge. Learn those challenges across chain attempts and
    // retry from the base bearer so every challenge gets a fresh socket.
    std::vector<bool> http_basic_challenged(count, false);
    std::vector<bool> send_http_basic(count, false);
    ProxyConnectResult last_failure;
    std::uint8_t last_failure_index = 1;

    const std::uint8_t total_proxies = static_cast<std::uint8_t>(count);
    for (std::size_t round = 0; round <= count; ++round) {
        sutty::net::UniqueSocket socket;
        if (!base_connect(chain.proxies.front().host,
                          chain.proxies.front().port, deadline, &socket,
                          error)) {
            if (error != nullptr && !error->ok()) {
                // Bridge/direct-tcpip failures already carry the inner hop
                // that failed; only an unannotated base error belongs to this
                // node's first proxy.
                if (error->jump_index == 0) {
                    ApplyNodeLocation(error, error_role, jump_index,
                                      jump_count);
                }
                if (IsProxyStage(error->stage)) {
                    ApplyProxyLocation(error, 1, total_proxies);
                }
            }
            return false;
        }

        bool retry_chain = false;
        for (std::size_t i = 0; i < count; ++i) {
            const SshProxyConfig& proxy = chain.proxies[i];
            const std::string& next_host =
                (i + 1 < count) ? proxy_hosts[i + 1] : target_utf8;
            const int next_port = static_cast<int>(
                (i + 1 < count) ? chain.proxies[i + 1].port : target_port);

            const std::uint8_t proxy_number =
                static_cast<std::uint8_t>(i + 1);
            ProxyConnectResult result;
            std::unique_ptr<ProxyConnector> connector;
            if (proxy.type == SshProxyType::kHttpConnect) {
                connector = CreateHttpConnectProxyConnector(proxy, &result);
                if (!connector) {
                    SetChainProxyError(error, result, error_role,
                                       proxy_number, total_proxies);
                    ApplyNodeLocation(error, error_role, jump_index,
                                      jump_count);
                    return false;
                }
                result = connector->ConnectOver(std::move(socket), next_host,
                                                next_port, deadline,
                                                send_http_basic[i]);
                if (!result.ok() && result.failure == ProxyConnectFailure::kAuth &&
                    result.code == 407 && result.basic_challenge &&
                    !send_http_basic[i] && !http_basic_challenged[i]) {
                    http_basic_challenged[i] = true;
                    send_http_basic[i] = true;
                    last_failure = std::move(result);
                    last_failure_index = proxy_number;
                    retry_chain = true;
                    break;
                }
            } else if (proxy.type == SshProxyType::kSocks5) {
                connector = CreateSocks5ProxyConnector(proxy, &result);
                if (!connector) {
                    SetChainProxyError(error, result, error_role,
                                       proxy_number, total_proxies);
                    ApplyNodeLocation(error, error_role, jump_index,
                                      jump_count);
                    return false;
                }
                result = connector->ConnectOver(std::move(socket), next_host,
                                                next_port, deadline, false);
            } else {
                SetError(error, SshStage::kConfig, SshErrorSource::kConfig,
                         ERROR_INVALID_PARAMETER,
                         L"proxy type is not supported");
                ApplyNodeLocation(error, error_role, jump_index, jump_count);
                return false;
            }

            if (!result.ok()) {
                SetChainProxyError(error, result, error_role, proxy_number,
                                   total_proxies);
                ApplyNodeLocation(error, error_role, jump_index, jump_count);
                return false;
            }
            socket = std::move(result.socket);
        }

        if (retry_chain) {
#ifdef SUTTY_CONNECTION_CHAIN_TEST_HOOKS
            if (g_proxy_chain_challenge_retry_hook_for_test) {
                g_proxy_chain_challenge_retry_hook_for_test();
            }
#endif
            if (sutty::net::RemainingMilliseconds(deadline) <= 0) {
                ProxyConnectResult budget_exhausted;
                budget_exhausted.failure = ProxyConnectFailure::kConnect;
                budget_exhausted.code = WSAETIMEDOUT;
                budget_exhausted.timed_out = true;
                budget_exhausted.detail = "proxy connect timed out";
                SetChainProxyError(error, budget_exhausted, error_role,
                                   last_failure_index, total_proxies);
                ApplyNodeLocation(error, error_role, jump_index, jump_count);
                return false;
            }
            continue;
        }
        *out_socket = std::move(socket);
        return true;
    }

    SetChainProxyError(error, last_failure, error_role, last_failure_index,
                       total_proxies);
    ApplyNodeLocation(error, error_role, jump_index, jump_count);
    return false;
}

}  // namespace sutty::ssh