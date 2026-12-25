#include "session.h"

#include <windows.h>

#include <cstdio>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace {

static_assert(!std::is_copy_constructible_v<sutty::ssh::SshSessionConfig>);
static_assert(!std::is_copy_assignable_v<sutty::ssh::SshSessionConfig>);
static_assert(std::is_move_constructible_v<sutty::ssh::SshSessionConfig>);
static_assert(std::is_move_assignable_v<sutty::ssh::SshSessionConfig>);
static_assert(std::is_nothrow_move_constructible_v<sutty::ssh::SshProxyConfig>);
static_assert(std::is_nothrow_move_assignable_v<sutty::ssh::SshProxyConfig>);
static_assert(std::is_nothrow_move_constructible_v<sutty::ssh::SshAuthConfig>);
static_assert(std::is_nothrow_move_assignable_v<sutty::ssh::SshAuthConfig>);
static_assert(std::is_nothrow_move_constructible_v<sutty::ssh::SshJumpConfig>);
static_assert(std::is_nothrow_move_assignable_v<sutty::ssh::SshJumpConfig>);
static_assert(std::is_nothrow_move_constructible_v<sutty::ssh::SshProxyChainConfig>);
static_assert(std::is_nothrow_move_assignable_v<sutty::ssh::SshProxyChainConfig>);
static_assert(std::is_nothrow_move_constructible_v<sutty::ssh::SshJumpHopConfig>);
static_assert(std::is_nothrow_move_assignable_v<sutty::ssh::SshJumpHopConfig>);
static_assert(std::is_nothrow_move_constructible_v<sutty::ssh::SshSessionConfig>);
static_assert(std::is_nothrow_move_assignable_v<sutty::ssh::SshSessionConfig>);

using sutty::ssh::SshAuthMethod;
using sutty::ssh::SshConnectionRole;
using sutty::ssh::SshEndpointConfig;
using sutty::ssh::SshError;
using sutty::ssh::SshErrorSource;
using sutty::ssh::SshProxyAuthMethod;
using sutty::ssh::SshProxyConfig;
using sutty::ssh::SshProxyType;
using sutty::ssh::SshEndpointConfig;

SshProxyConfig& FirstProxy(SshEndpointConfig& endpoint) {
    if (endpoint.proxy_chain.proxies.empty()) {
        endpoint.proxy_chain.proxies.emplace_back();
    }
    return endpoint.proxy_chain.proxies.front();
}

const SshProxyConfig& FirstProxy(const SshEndpointConfig& endpoint) {
    static const SshProxyConfig kEmpty;
    return endpoint.proxy_chain.proxies.empty() ? kEmpty
                                                : endpoint.proxy_chain.proxies.front();
}
using sutty::ssh::SshSessionConfig;
using sutty::ssh::SshStage;
using sutty::ssh::SshTerminalConfig;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0, expected ? 1 : 0);
    return false;
}

bool CheckWide(const char* label, const wchar_t* actual, const wchar_t* expected) {
    if (std::wstring(actual) == std::wstring(expected)) {
        return true;
    }
    std::printf("FAIL %s actual=%ls expected=%ls\n", label, actual, expected);
    return false;
}

SshSessionConfig BaseConfig() {
    SshSessionConfig config;
    config.endpoint.host = L"example.test";
    config.endpoint.user = L"alice";
    config.auth.method = SshAuthMethod::kPassword;
    config.auth.password = L"correct horse battery staple";
    return config;
}

SshSessionConfig JumpConfig() {
    SshSessionConfig config = BaseConfig();
    config.jumps.emplace_back();
    sutty::ssh::SshJumpHopConfig& jump = config.jumps.back();
    jump.endpoint.host = L"jump.test";
    jump.endpoint.user = L"jumper";
    jump.auth.method = SshAuthMethod::kPassword;
    jump.auth.password = L"jump-secret";
    return config;
}

SshProxyConfig ValidProxy(int id, wchar_t host_prefix = L'p') {
    SshProxyConfig proxy;
    proxy.type = (id % 2 == 0) ? SshProxyType::kSocks5
                               : SshProxyType::kHttpConnect;
    proxy.host = std::wstring(1, host_prefix) + L"proxy" +
                 std::to_wstring(id) + L".test";
    proxy.port = static_cast<std::uint16_t>(3000 + id);
    proxy.auth_method = SshProxyAuthMethod::kNone;
    return proxy;
}

void AddValidJump(SshSessionConfig& config, int id) {
    config.jumps.emplace_back();
    sutty::ssh::SshJumpHopConfig& jump = config.jumps.back();
    jump.endpoint.host = L"jump" + std::to_wstring(id) + L".test";
    jump.endpoint.port = static_cast<std::uint16_t>(2200 + id);
    jump.endpoint.user = L"jumper" + std::to_wstring(id);
    jump.auth.method = SshAuthMethod::kPassword;
    jump.auth.password = L"jump-secret-" + std::to_wstring(id);
}

bool RejectsConfig(const SshSessionConfig& config, const char* label) {
    SshError error;
    error.stage = SshStage::kAuth;
    error.source = SshErrorSource::kLibssh2;
    error.code = -1;
    error.detail = L"stale";

    const bool rejected = !sutty::ssh::ValidateSshSessionConfig(config, &error);
    bool ok = true;
    ok &= CheckBool((std::string(label) + ".rejected").c_str(), rejected, true);
    ok &= CheckBool(
        (std::string(label) + ".stage").c_str(), error.stage == SshStage::kConfig, true);
    ok &= CheckBool(
        (std::string(label) + ".source").c_str(),
        error.source == SshErrorSource::kConfig,
        true);
    ok &= CheckBool((std::string(label) + ".code").c_str(), error.code == 87, true);
    ok &= CheckBool(
        (std::string(label) + ".detail").c_str(), !error.detail.empty(), true);
    return ok;
}

bool RejectsEndpoint(const SshEndpointConfig& endpoint, const char* label) {
    SshError error;
    const bool rejected = !sutty::ssh::ValidateSshEndpointConfig(endpoint, &error);
    bool ok = true;
    ok &= CheckBool((std::string(label) + ".rejected").c_str(), rejected, true);
    ok &= CheckBool(
        (std::string(label) + ".stage").c_str(), error.stage == SshStage::kConfig, true);
    return ok;
}

bool RejectsTerminal(const SshTerminalConfig& terminal, const char* label) {
    SshError error;
    const bool rejected = !sutty::ssh::ValidateSshTerminalConfig(terminal, &error);
    bool ok = true;
    ok &= CheckBool((std::string(label) + ".rejected").c_str(), rejected, true);
    ok &= CheckBool(
        (std::string(label) + ".stage").c_str(), error.stage == SshStage::kConfig, true);
    return ok;
}

class DefaultExecSshSession final : public sutty::ssh::SshSession {
public:
    bool Connect(const SshEndpointConfig&, const SshTerminalConfig&,
                 SshError*) override {
        return false;
    }
    bool Authenticate(const sutty::ssh::SshAuthConfig&, SshError*) override {
        return false;
    }
    bool OpenShell(SshError*) override { return false; }
    bool Resize(unsigned, unsigned, SshError*) override { return false; }
    sutty::ssh::SshPollResult Poll(int, SshError*) override { return {}; }
    std::size_t ReadStdout(char*, std::size_t, SshError*) override {
        return 0;
    }
    std::size_t ReadStderr(char*, std::size_t, SshError*) override {
        return 0;
    }
    bool Write(const char*, std::size_t, SshError*) override { return false; }
    void Close() noexcept override {}
    sutty::ssh::SshSessionState state() const noexcept override {
        return sutty::ssh::SshSessionState::kIdle;
    }
};

}  // namespace

int main() {
    bool ok = true;

    const SshSessionConfig defaults;
    ok &= CheckBool("defaults.port", defaults.endpoint.port == 22, true);
    ok &= CheckBool("defaults.columns", defaults.terminal.columns == 80, true);
    ok &= CheckBool("defaults.rows", defaults.terminal.rows == 24, true);
    ok &= CheckBool(
        "defaults.term",
        std::wstring(defaults.terminal.term) == std::wstring(L"xterm-256color"),
        true);
    ok &= CheckBool("defaults.timeout", defaults.endpoint.connect_timeout_ms == 10000, true);
    ok &= CheckBool(
        "defaults.auth",
        defaults.auth.method == SshAuthMethod::kPassword,
        true);
    ok &= CheckBool(
        "defaults.verifier_empty", !defaults.endpoint.host_key_verifier, true);
    ok &= CheckBool(
        "defaults.proxy_type",
        FirstProxy(defaults.endpoint).type == SshProxyType::kNone,
        true);
    ok &= CheckBool("defaults.proxy_port", FirstProxy(defaults.endpoint).port == 0, true);
    ok &= CheckBool(
        "defaults.proxy_auth",
        FirstProxy(defaults.endpoint).auth_method == SshProxyAuthMethod::kNone,
        true);
    ok &= CheckBool("defaults.dial_host", defaults.endpoint.dial_host.empty(), true);
    ok &= CheckBool("defaults.dial_port", defaults.endpoint.dial_port == 0, true);
    ok &= CheckBool("defaults.jumps_empty", defaults.jumps.empty(), true);
    ok &= CheckBool(
        "defaults.role",
        SshError{}.role == SshConnectionRole::kTarget,
        true);

    const SshSessionConfig valid_config = BaseConfig();
    SshError valid_error;
    valid_error.stage = SshStage::kAuth;
    valid_error.source = SshErrorSource::kLibssh2;
    valid_error.code = -1;
    const bool valid = sutty::ssh::ValidateSshSessionConfig(valid_config, &valid_error);
    ok &= CheckBool("valid.accepted", valid, true);
    ok &= CheckBool("valid.error_cleared", valid_error.ok(), true);

    // Connect() consumes endpoint and terminal separately; auth is intentionally
    // absent from this check.
    SshError endpoint_error;
    ok &= CheckBool(
        "valid.endpoint_without_auth",
        sutty::ssh::ValidateSshEndpointConfig(valid_config.endpoint, &endpoint_error),
        true);
    ok &= CheckBool("valid.endpoint_error", endpoint_error.ok(), true);

    SshSessionConfig http_proxy = BaseConfig();
    FirstProxy(http_proxy.endpoint).type = SshProxyType::kHttpConnect;
    FirstProxy(http_proxy.endpoint).host = L"proxy.test";
    FirstProxy(http_proxy.endpoint).port = 8080;
    FirstProxy(http_proxy.endpoint).auth_method =
        SshProxyAuthMethod::kUsernamePassword;
    FirstProxy(http_proxy.endpoint).username = L"proxy-user";
    FirstProxy(http_proxy.endpoint).password = L"proxy-secret";
    SshError http_proxy_error;
    ok &= CheckBool(
        "valid.http_proxy",
        sutty::ssh::ValidateSshEndpointConfig(http_proxy.endpoint,
                                             &http_proxy_error),
        true);
    ok &= CheckBool("valid.http_proxy_error", http_proxy_error.ok(), true);

    SshProxyConfig socks5_proxy;
    socks5_proxy.type = SshProxyType::kSocks5;
    socks5_proxy.host = L"proxy.test";
    socks5_proxy.port = 1080;
    SshError socks5_error;
    ok &= CheckBool(
        "valid.socks5_noauth",
        sutty::ssh::ValidateSshProxyConfig(socks5_proxy, &socks5_error),
        true);
    ok &= CheckBool("valid.socks5_noauth_error", socks5_error.ok(), true);

    SshProxyConfig disabled_proxy;
    disabled_proxy.type = SshProxyType::kNone;
    disabled_proxy.host = L"stale.test";
    disabled_proxy.port = 3128;
    disabled_proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    disabled_proxy.username = L"stale-user";
    disabled_proxy.password = L"stale-secret";
    SshError disabled_error;
    ok &= CheckBool(
        "valid.disabled_proxy_ignores_fields",
        sutty::ssh::ValidateSshProxyConfig(disabled_proxy, &disabled_error),
        true);

    SshError jump_error;
    ok &= CheckBool(
        "valid.jump",
        sutty::ssh::ValidateSshSessionConfig(JumpConfig(), &jump_error),
        true);
    ok &= CheckBool("valid.jump_error", jump_error.ok(), true);

    sutty::ssh::SshJumpConfig disabled_legacy_jump;
    disabled_legacy_jump.enabled = false;
    disabled_legacy_jump.endpoint.host = L" ";
    disabled_legacy_jump.endpoint.user.clear();
    disabled_legacy_jump.auth.method = static_cast<SshAuthMethod>(99);
    SshError disabled_jump_error;
    ok &= CheckBool(
        "valid.disabled_jump_ignores_fields",
        sutty::ssh::ValidateSshJumpConfig(disabled_legacy_jump, &disabled_jump_error),
        true);
    ok &= CheckBool(
        "valid.disabled_jump_error", disabled_jump_error.ok(), true);

    SshSessionConfig dial_config = BaseConfig();
    dial_config.endpoint.dial_host = L"127.0.0.1";
    dial_config.endpoint.dial_port = 4567;
    SshError dial_error;
    ok &= CheckBool(
        "valid.dial_override",
        sutty::ssh::ValidateSshEndpointConfig(dial_config.endpoint, &dial_error),
        true);

    SshError role_name_error;
    ok &= CheckWide(
        "name.role_target",
        sutty::ssh::SshConnectionRoleName(SshConnectionRole::kTarget),
        L"target");
    ok &= CheckWide(
        "name.role_jump",
        sutty::ssh::SshConnectionRoleName(SshConnectionRole::kJump),
        L"jump");
    ok &= CheckWide(
        "name.direct_tcpip",
        sutty::ssh::SshStageName(SshStage::kDirectTcpip),
        L"direct_tcpip");
    ok &= CheckWide(
        "name.bridge",
        sutty::ssh::SshStageName(SshStage::kBridge),
        L"bridge");
    role_name_error.stage = SshStage::kAuth;
    role_name_error.role = SshConnectionRole::kJump;
    role_name_error.source = SshErrorSource::kLibssh2;
    role_name_error.code = -18;
    const std::wstring formatted_jump_role =
        sutty::ssh::FormatSshError(role_name_error);
    ok &= CheckBool(
        "format.jump_role",
        formatted_jump_role.find(L"role=jump") != std::wstring::npos,
        true);
    role_name_error.Clear();
    ok &= CheckBool(
        "clear.error_role",
        role_name_error.role == SshConnectionRole::kTarget,
        true);

    ok &= CheckWide(
        "name.proxy_type",
        sutty::ssh::SshProxyTypeName(SshProxyType::kHttpConnect),
        L"http_connect");
    ok &= CheckWide(
        "name.proxy_auth_method",
        sutty::ssh::SshProxyAuthMethodName(
            SshProxyAuthMethod::kUsernamePassword),
        L"username_password");
    ok &= CheckWide(
        "name.proxy_stage",
        sutty::ssh::SshStageName(SshStage::kProxyAuth),
        L"proxy_auth");
    ok &= CheckWide(
        "name.proxy_source",
        sutty::ssh::SshErrorSourceName(SshErrorSource::kProxy),
        L"proxy");

    SshError terminal_error;
    ok &= CheckBool(
        "valid.terminal",
        sutty::ssh::ValidateSshTerminalConfig(valid_config.terminal, &terminal_error),
        true);
    ok &= CheckBool("valid.terminal_error", terminal_error.ok(), true);

    SshSessionConfig rejected = BaseConfig();
    rejected.endpoint.host = L" \t\r\n";
    ok &= RejectsConfig(rejected, "reject.host");

    rejected = BaseConfig();
    rejected.endpoint.port = 0;
    ok &= RejectsConfig(rejected, "reject.port");

    rejected = BaseConfig();
    rejected.endpoint.user = L"";
    ok &= RejectsConfig(rejected, "reject.user");

    rejected = BaseConfig();
    rejected.terminal.term = L" ";
    ok &= RejectsConfig(rejected, "reject.term");

    rejected = BaseConfig();
    rejected.terminal.columns = 0;
    ok &= RejectsConfig(rejected, "reject.columns");

    rejected = BaseConfig();
    rejected.terminal.rows = 0;
    ok &= RejectsConfig(rejected, "reject.rows");

    rejected = BaseConfig();
    rejected.endpoint.connect_timeout_ms = 0;
    ok &= RejectsConfig(rejected, "reject.timeout");

    rejected = BaseConfig();
    rejected.auth.method = SshAuthMethod::kPassword;
    rejected.auth.password.clear();
    ok &= RejectsConfig(rejected, "reject.password");

    rejected = BaseConfig();
    rejected.auth.method = SshAuthMethod::kPublicKey;
    rejected.auth.private_key_path = L" \t";
    ok &= RejectsConfig(rejected, "reject.private_key");

    rejected = BaseConfig();
    rejected.auth.method = static_cast<SshAuthMethod>(99);
    ok &= RejectsConfig(rejected, "reject.method");

    rejected = BaseConfig();
    rejected.auth.method = SshAuthMethod::kKeyboardInteractive;
    rejected.auth.password.clear();
    ok &= RejectsConfig(rejected, "reject.keyboard_callback");

    rejected = BaseConfig();
    FirstProxy(rejected.endpoint).type = SshProxyType::kHttpConnect;
    FirstProxy(rejected.endpoint).port = 8080;
    ok &= RejectsConfig(rejected, "reject.proxy_host");

    rejected = BaseConfig();
    FirstProxy(rejected.endpoint).type = SshProxyType::kSocks5;
    FirstProxy(rejected.endpoint).host = L"proxy.test";
    ok &= RejectsConfig(rejected, "reject.proxy_port");

    rejected = BaseConfig();
    FirstProxy(rejected.endpoint).type = static_cast<SshProxyType>(99);
    ok &= RejectsConfig(rejected, "reject.proxy_type");

    rejected = BaseConfig();
    FirstProxy(rejected.endpoint).type = SshProxyType::kHttpConnect;
    FirstProxy(rejected.endpoint).host = L"proxy.test";
    FirstProxy(rejected.endpoint).port = 8080;
    FirstProxy(rejected.endpoint).auth_method =
        SshProxyAuthMethod::kUsernamePassword;
    FirstProxy(rejected.endpoint).password = L"proxy-secret";
    ok &= RejectsConfig(rejected, "reject.proxy_username");

    rejected = BaseConfig();
    FirstProxy(rejected.endpoint).type = SshProxyType::kSocks5;
    FirstProxy(rejected.endpoint).host = L"proxy.test";
    FirstProxy(rejected.endpoint).port = 1080;
    FirstProxy(rejected.endpoint).auth_method =
        SshProxyAuthMethod::kUsernamePassword;
    FirstProxy(rejected.endpoint).username = L"proxy-user";
    ok &= RejectsConfig(rejected, "reject.proxy_password");

    rejected = BaseConfig();
    FirstProxy(rejected.endpoint).type = SshProxyType::kSocks5;
    FirstProxy(rejected.endpoint).host = L"proxy.test";
    FirstProxy(rejected.endpoint).port = 1080;
    FirstProxy(rejected.endpoint).auth_method =
        static_cast<SshProxyAuthMethod>(99);
    ok &= RejectsConfig(rejected, "reject.proxy_auth_method");

    rejected = JumpConfig();
    rejected.jumps[0].endpoint.host = L" ";
    ok &= RejectsConfig(rejected, "reject.jump_host");

    rejected = JumpConfig();
    rejected.jumps[0].endpoint.port = 0;
    ok &= RejectsConfig(rejected, "reject.jump_port");

    rejected = JumpConfig();
    rejected.jumps[0].endpoint.user.clear();
    ok &= RejectsConfig(rejected, "reject.jump_user");

    rejected = JumpConfig();
    rejected.jumps[0].auth.password.clear();
    ok &= RejectsConfig(rejected, "reject.jump_password");

    rejected = JumpConfig();
    FirstProxy(rejected.jumps[0].endpoint).type = SshProxyType::kHttpConnect;
    FirstProxy(rejected.jumps[0].endpoint).host = L"jump-proxy.test";
    FirstProxy(rejected.jumps[0].endpoint).port = 3128;
    FirstProxy(rejected.jumps[0].endpoint).auth_method =
        SshProxyAuthMethod::kUsernamePassword;
    FirstProxy(rejected.jumps[0].endpoint).username = L"proxy-user";
    ok &= RejectsConfig(rejected, "reject.jump_proxy_password");

    SshSessionConfig jump_plus_target_proxy = JumpConfig();
    FirstProxy(jump_plus_target_proxy.endpoint).type = SshProxyType::kSocks5;
    FirstProxy(jump_plus_target_proxy.endpoint).host = L"target-proxy.test";
    FirstProxy(jump_plus_target_proxy.endpoint).port = 1080;
    SshError jump_target_proxy_error;
    ok &= CheckBool(
        "valid.jump_plus_target_proxy",
        sutty::ssh::ValidateSshSessionConfig(jump_plus_target_proxy,
                                             &jump_target_proxy_error),
        true);
    ok &= CheckBool("valid.jump_plus_target_proxy_error",
                    jump_target_proxy_error.ok(), true);

    SshEndpointConfig dial_endpoint = BaseConfig().endpoint;
    dial_endpoint.dial_host = L" \t";
    ok &= RejectsEndpoint(dial_endpoint, "endpoint.reject_dial_host");

    SshEndpointConfig endpoint = valid_config.endpoint;
    endpoint.user.clear();
    ok &= RejectsEndpoint(endpoint, "endpoint.reject_user");

    SshTerminalConfig terminal = valid_config.terminal;
    terminal.columns = 0;
    ok &= RejectsTerminal(terminal, "terminal.reject_columns");

    SshSessionConfig public_key = BaseConfig();
    public_key.auth.method = SshAuthMethod::kPublicKey;
    public_key.auth.private_key_path = L"id_ed25519";
    SshError public_key_error;
    ok &= CheckBool(
        "valid.public_key",
        sutty::ssh::ValidateSshSessionConfig(public_key, &public_key_error),
        true);
    ok &= CheckBool("valid.public_key_error", public_key_error.ok(), true);

    SshSessionConfig keyboard_interactive = BaseConfig();
    keyboard_interactive.auth.method = SshAuthMethod::kKeyboardInteractive;
    keyboard_interactive.auth.password.clear();
    keyboard_interactive.auth.keyboard_interactive = [](
        const std::wstring&,
        const std::wstring&,
        const std::vector<std::wstring>& prompts,
        std::vector<std::wstring>* responses) {
        responses->assign(prompts.size(), L"");
        return true;
    };
    SshError keyboard_error;
    ok &= CheckBool(
        "valid.keyboard_interactive",
        sutty::ssh::ValidateSshSessionConfig(keyboard_interactive, &keyboard_error),
        true);
    ok &= CheckBool("valid.keyboard_interactive_error", keyboard_error.ok(), true);

    SshSessionConfig secret_config = BaseConfig();
    secret_config.endpoint.user.clear();
    secret_config.auth.password = L"TOP_SECRET_PASSWORD";
    secret_config.auth.passphrase = L"TOP_SECRET_PASSPHRASE";
    SshError secret_error;
    const bool secret_rejected =
        !sutty::ssh::ValidateSshSessionConfig(secret_config, &secret_error);
    const std::wstring formatted_secret = sutty::ssh::FormatSshError(secret_error);
    const bool secret_leaked =
        secret_error.detail.find(L"TOP_SECRET") != std::wstring::npos ||
        formatted_secret.find(L"TOP_SECRET") != std::wstring::npos;
    ok &= CheckBool("secret.rejected", secret_rejected, true);
    ok &= CheckBool("secret.not_leaked", secret_leaked, false);

    SshSessionConfig proxy_secret_error_config = BaseConfig();
    FirstProxy(proxy_secret_error_config.endpoint).type = SshProxyType::kHttpConnect;
    FirstProxy(proxy_secret_error_config.endpoint).port = 8080;
    FirstProxy(proxy_secret_error_config.endpoint).password =
        L"TOP_SECRET_PROXY_PASSWORD";
    SshError proxy_secret_error;
    const bool proxy_secret_rejected = !sutty::ssh::ValidateSshEndpointConfig(
        proxy_secret_error_config.endpoint, &proxy_secret_error);
    const std::wstring formatted_proxy_secret =
        sutty::ssh::FormatSshError(proxy_secret_error);
    ok &= CheckBool("proxy_secret.rejected", proxy_secret_rejected, true);
    ok &= CheckBool(
        "proxy_secret.not_leaked",
        formatted_proxy_secret.find(L"TOP_SECRET") == std::wstring::npos,
        true);

    secret_config.ClearSecrets();
    ok &= CheckBool("clear.password", secret_config.auth.password.empty(), true);
    ok &= CheckBool("clear.passphrase", secret_config.auth.passphrase.empty(), true);
    ok &= CheckBool(
        "clear.method_preserved",
        secret_config.auth.method == SshAuthMethod::kPassword,
        true);

    SshSessionConfig proxy_secret = BaseConfig();
    FirstProxy(proxy_secret.endpoint).type = SshProxyType::kSocks5;
    FirstProxy(proxy_secret.endpoint).host = L"proxy.test";
    FirstProxy(proxy_secret.endpoint).port = 1080;
    FirstProxy(proxy_secret.endpoint).auth_method =
        SshProxyAuthMethod::kUsernamePassword;
    FirstProxy(proxy_secret.endpoint).username = L"proxy-user";
    FirstProxy(proxy_secret.endpoint).password = L"TOP_SECRET_PROXY_PASSWORD";
    proxy_secret.ClearSecrets();
    ok &= CheckBool(
        "clear.proxy_password",
        FirstProxy(proxy_secret.endpoint).password.empty(),
        true);
    ok &= CheckBool(
        "clear.proxy_type_preserved",
        FirstProxy(proxy_secret.endpoint).type == SshProxyType::kSocks5,
        true);
    ok &= CheckBool(
        "clear.proxy_username_preserved",
        FirstProxy(proxy_secret.endpoint).username == L"proxy-user",
        true);

    SshSessionConfig jump_secret = JumpConfig();
    jump_secret.jumps[0].auth.password = L"TOP_SECRET_JUMP_PASSWORD";
    jump_secret.jumps[0].auth.passphrase = L"TOP_SECRET_JUMP_PASSPHRASE";
    FirstProxy(jump_secret.jumps[0].endpoint).type = SshProxyType::kHttpConnect;
    FirstProxy(jump_secret.jumps[0].endpoint).host = L"jump-proxy.test";
    FirstProxy(jump_secret.jumps[0].endpoint).port = 3128;
    FirstProxy(jump_secret.jumps[0].endpoint).auth_method =
        SshProxyAuthMethod::kUsernamePassword;
    FirstProxy(jump_secret.jumps[0].endpoint).username = L"proxy-user";
    FirstProxy(jump_secret.jumps[0].endpoint).password = L"TOP_SECRET_JUMP_PROXY_PASSWORD";
    jump_secret.ClearSecrets();
    ok &= CheckBool(
        "clear.jump_password", jump_secret.jumps[0].auth.password.empty(), true);
    ok &= CheckBool(
        "clear.jump_passphrase", jump_secret.jumps[0].auth.passphrase.empty(), true);
    ok &= CheckBool(
        "clear.jump_proxy_password",
        FirstProxy(jump_secret.jumps[0].endpoint).password.empty(),
        true);
    ok &= CheckBool(
        "clear.jump_host_preserved",
        jump_secret.jumps[0].endpoint.host == L"jump.test",
        true);
    ok &= CheckBool(
        "clear.jump_proxy_type_preserved",
        FirstProxy(jump_secret.jumps[0].endpoint).type == SshProxyType::kHttpConnect,
        true);
    ok &= CheckBool(
        "clear.jump_proxy_username_preserved",
        FirstProxy(jump_secret.jumps[0].endpoint).username == L"proxy-user",
        true);

    SshEndpointConfig endpoint_secret = BaseConfig().endpoint;
    FirstProxy(endpoint_secret).type = SshProxyType::kHttpConnect;
    FirstProxy(endpoint_secret).password = L"TOP_SECRET_ENDPOINT_PASSWORD";
    endpoint_secret.ClearSecrets();
    ok &= CheckBool(
        "clear.endpoint_proxy_password",
        FirstProxy(endpoint_secret).password.empty(),
        true);

    SshError proxy_format_error;
    proxy_format_error.stage = SshStage::kProxyAuth;
    proxy_format_error.source = SshErrorSource::kProxy;
    proxy_format_error.code = 407;
    proxy_format_error.detail = L"HTTP 407";
    const std::wstring formatted_proxy =
        sutty::ssh::FormatSshError(proxy_format_error);
    ok &= CheckBool(
        "format.proxy_stage",
        formatted_proxy.find(L"stage=proxy_auth") != std::wstring::npos,
        true);
    ok &= CheckBool(
        "format.proxy_source",
        formatted_proxy.find(L"source=proxy") != std::wstring::npos,
        true);

    SshError clear_error;
    clear_error.role = SshConnectionRole::kJump;
    clear_error.jump_index = 2;
    clear_error.jump_count = 3;
    clear_error.proxy_index = 2;
    clear_error.proxy_count = 3;
    clear_error.stage = SshStage::kClosed;
    clear_error.source = SshErrorSource::kInternal;
    clear_error.code = 7;
    clear_error.detail = L"closed";
    clear_error.Clear();
    ok &= CheckBool("clear_error.ok", clear_error.ok(), true);
    ok &= CheckBool("clear_error.code", clear_error.code == 0, true);
    ok &= CheckBool("clear_error.detail", clear_error.detail.empty(), true);
    ok &= CheckBool("clear_error.location",
                    clear_error.jump_index == 0 &&
                        clear_error.jump_count == 0 &&
                        clear_error.proxy_index == 0 &&
                        clear_error.proxy_count == 0,
                    true);

    SshError located_error;
    located_error.role = SshConnectionRole::kJump;
    located_error.stage = SshStage::kProxyAuth;
    located_error.source = SshErrorSource::kProxy;
    located_error.code = 407;
    located_error.jump_index = 2;
    located_error.jump_count = 3;
    located_error.proxy_index = 2;
    located_error.proxy_count = 2;
    ok &= CheckWide(
        "format.jump_proxy_location",
        sutty::ssh::FormatSshError(located_error).c_str(),
        L"stage=proxy_auth source=proxy code=407 role=jump hop=2/3 proxy=2/2");

    SshError target_proxy_error;
    target_proxy_error.stage = SshStage::kProxyResponse;
    target_proxy_error.source = SshErrorSource::kProxy;
    target_proxy_error.code = 502;
    target_proxy_error.proxy_index = 2;
    target_proxy_error.proxy_count = 2;
    ok &= CheckWide(
        "format.target_proxy_location",
        sutty::ssh::FormatSshError(target_proxy_error).c_str(),
        L"stage=proxy_response source=proxy code=502 proxy=2/2");

    SshError target_via_error;
    target_via_error.stage = SshStage::kProxyAuth;
    target_via_error.source = SshErrorSource::kProxy;
    target_via_error.code = 407;
    target_via_error.jump_count = 2;
    target_via_error.proxy_index = 1;
    target_via_error.proxy_count = 1;
    ok &= CheckWide(
        "format.target_via_location",
        sutty::ssh::FormatSshError(target_via_error).c_str(),
        L"stage=proxy_auth source=proxy code=407 via=2");

    SshError single_legacy;
    single_legacy.role = SshConnectionRole::kJump;
    single_legacy.stage = SshStage::kAuth;
    single_legacy.source = SshErrorSource::kLibssh2;
    single_legacy.code = -18;
    single_legacy.jump_index = 1;
    single_legacy.jump_count = 1;
    single_legacy.proxy_index = 1;
    single_legacy.proxy_count = 1;
    ok &= CheckWide(
        "format.single_legacy_location",
        sutty::ssh::FormatSshError(single_legacy).c_str(),
        L"stage=auth source=libssh2 code=-18 role=jump");

    SshError format_error;
    format_error.stage = SshStage::kHostKeyChanged;
    format_error.source = SshErrorSource::kLibssh2;
    format_error.code = -18;
    format_error.detail = L"host key changed";
    const std::wstring formatted = sutty::ssh::FormatSshError(format_error);
    ok &= CheckBool(
        "format.stage",
        formatted.find(L"stage=host_key_changed") != std::wstring::npos,
        true);
    ok &= CheckBool(
        "format.source",
        formatted.find(L"source=libssh2") != std::wstring::npos,
        true);
    ok &= CheckBool(
        "format.detail",
        formatted.find(L"detail=host key changed") != std::wstring::npos,
        true);
    ok &= CheckBool(
        "format.ok_empty", sutty::ssh::FormatSshError(SshError()).empty(), true);

    ok &= CheckWide(
        "name.host_key_unknown",
        sutty::ssh::SshStageName(SshStage::kHostKeyUnknown),
        L"host_key_unknown");
    ok &= CheckWide(
        "name.host_key_changed",
        sutty::ssh::SshStageName(SshStage::kHostKeyChanged),
        L"host_key_changed");
    ok &= CheckWide(
        "name.auth",
        sutty::ssh::SshAuthMethodName(SshAuthMethod::kKeyboardInteractive),
        L"keyboard-interactive");
    ok &= CheckWide(
        "name.source",
        sutty::ssh::SshErrorSourceName(SshErrorSource::kLibssh2),
        L"libssh2");

    SshSessionConfig move_source = BaseConfig();
    move_source.auth.password = L"TOP_SECRET_MOVE_PASSWORD";
    move_source.auth.passphrase = L"TOP_SECRET_MOVE_PASSPHRASE";
    move_source.jumps.emplace_back();
    move_source.jumps.back().auth.password = L"TOP_SECRET_MOVE_JUMP";
    SshSessionConfig move_target = std::move(move_source);
    ok &= CheckBool("move.target_password",
                    move_target.auth.password == L"TOP_SECRET_MOVE_PASSWORD",
                    true);
    ok &= CheckBool(
        "move.target_passphrase",
        move_target.auth.passphrase == L"TOP_SECRET_MOVE_PASSPHRASE", true);
    ok &= CheckBool("move.target_jump",
                    move_target.jumps[0].auth.password == L"TOP_SECRET_MOVE_JUMP",
                    true);
    ok &= CheckBool("move.source_password_empty",
                    move_source.auth.password.empty(), true);
    ok &= CheckBool("move.source_passphrase_empty",
                    move_source.auth.passphrase.empty(), true);
    ok &= CheckBool("move.source_jump_empty",
                    move_source.jumps.empty() ||
                        move_source.jumps[0].auth.password.empty(),
                    true);

    SshProxyConfig proxy_target;
    proxy_target.type = SshProxyType::kSocks5;
    proxy_target.password = L"OLD_TARGET_PROXY_PASSWORD";
    SshProxyConfig proxy_source;
    proxy_source.type = SshProxyType::kHttpConnect;
    proxy_source.host = L"proxy.example";
    proxy_source.port = 8080;
    proxy_source.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy_source.username = L"proxy-user";
    proxy_source.password = L"NEW_SOURCE_PROXY_PASSWORD";
    proxy_target = std::move(proxy_source);
    ok &= CheckBool("move_assign.proxy_type",
                    proxy_target.type == SshProxyType::kHttpConnect, true);
    ok &= CheckBool("move_assign.proxy_host",
                    proxy_target.host == L"proxy.example", true);
    ok &= CheckBool("move_assign.proxy_port", proxy_target.port == 8080, true);
    ok &= CheckBool("move_assign.proxy_password",
                    proxy_target.password == L"NEW_SOURCE_PROXY_PASSWORD", true);
    ok &= CheckBool("move_assign.proxy_source_empty",
                    proxy_source.password.empty(), true);
    SshProxyConfig& proxy_self = proxy_target;
    proxy_target = std::move(proxy_self);
    ok &= CheckBool("move_assign.proxy_self",
                    proxy_target.password == L"NEW_SOURCE_PROXY_PASSWORD", true);

    SshSessionConfig assign_target = JumpConfig();
    FirstProxy(assign_target.endpoint).password = L"OLD_TARGET_PROXY_SECRET";
    assign_target.auth.passphrase = L"OLD_TARGET_PASSPHRASE";
    assign_target.jumps[0].auth.passphrase = L"OLD_TARGET_JUMP_PASSPHRASE";
    SshSessionConfig assign_source = JumpConfig();
    assign_source.auth.password = L"NEW_TARGET_PASSWORD";
    assign_source.auth.passphrase = L"NEW_TARGET_PASSPHRASE";
    FirstProxy(assign_source.endpoint).password = L"NEW_ENDPOINT_PROXY_PASSWORD";
    FirstProxy(assign_source.jumps[0].endpoint).password = L"NEW_JUMP_PROXY_PASSWORD";
    assign_source.jumps[0].auth.passphrase = L"NEW_JUMP_PASSPHRASE";
    assign_target = std::move(assign_source);
    ok &= CheckBool("move_assign.target_password",
                    assign_target.auth.password == L"NEW_TARGET_PASSWORD",
                    true);
    ok &= CheckBool("move_assign.target_passphrase",
                    assign_target.auth.passphrase == L"NEW_TARGET_PASSPHRASE",
                    true);
    ok &= CheckBool(
        "move_assign.target_proxy",
        FirstProxy(assign_target.endpoint).password == L"NEW_ENDPOINT_PROXY_PASSWORD",
        true);
    ok &= CheckBool(
        "move_assign.target_jump_proxy",
        FirstProxy(assign_target.jumps[0].endpoint).password ==
            L"NEW_JUMP_PROXY_PASSWORD",
        true);
    ok &= CheckBool(
        "move_assign.target_jump_passphrase",
        assign_target.jumps[0].auth.passphrase == L"NEW_JUMP_PASSPHRASE", true);
    ok &= CheckBool("move_assign.source_password",
                    assign_source.auth.password.empty(), true);
    ok &= CheckBool("move_assign.source_passphrase",
                    assign_source.auth.passphrase.empty(), true);
    ok &= CheckBool("move_assign.source_proxy",
                    FirstProxy(assign_source.endpoint).password.empty(), true);
    ok &= CheckBool("move_assign.source_jump_proxy",
                    assign_source.jumps.empty() ||
                        FirstProxy(assign_source.jumps[0].endpoint).password.empty(),
                    true);
    ok &= CheckBool("move_assign.source_jump_passphrase",
                    assign_source.jumps.empty() ||
                        assign_source.jumps[0].auth.passphrase.empty(),
                    true);
    SshSessionConfig& assign_self = assign_target;
    assign_target = std::move(assign_self);
    ok &= CheckBool("move_assign.self_password",
                    assign_target.auth.password == L"NEW_TARGET_PASSWORD", true);
    ok &= CheckBool(
        "move_assign.self_proxy",
        FirstProxy(assign_target.endpoint).password == L"NEW_ENDPOINT_PROXY_PASSWORD",
        true);

    DefaultExecSshSession default_session;
    SshError exec_error;
    std::string exec_output = "stale";
    bool exec_truncated = true;
    int exec_exit_status = 7;
    ok &= CheckBool(
        "default_exec.return",
        default_session.ExecuteReadOnlyCommand(
            "echo hi", 64, &exec_output, &exec_truncated, &exec_exit_status,
            &exec_error),
        false);
    ok &= CheckBool("default_exec.stage",
                    exec_error.stage == SshStage::kChannel, true);
    ok &= CheckBool("default_exec.source",
                    exec_error.source == SshErrorSource::kInternal, true);
    ok &= CheckBool("default_exec.code",
                    exec_error.code == ERROR_CALL_NOT_IMPLEMENTED, true);
    ok &= CheckWide("default_exec.detail", exec_error.detail.c_str(),
                    L"read-only command is not supported");
    ok &= CheckBool("default_exec.output_cleared", exec_output.empty(), true);
    ok &= CheckBool("default_exec.truncated_reset", exec_truncated, false);
    ok &= CheckBool("default_exec.exit_reset", exec_exit_status == 0, true);
    ok &= CheckBool("default_exec.state",
                    default_session.state() ==
                        sutty::ssh::SshSessionState::kIdle,
                    true);

    ok &= CheckBool("default_exec.timeout_ms",
                    sutty::ssh::kReadOnlyCommandDefaultTimeoutMs == 3000u,
                    true);
    exec_output = "stale";
    exec_truncated = true;
    exec_exit_status = 7;
    exec_error.Clear();
    ok &= CheckBool(
        "default_exec.timeout_return",
        default_session.ExecuteReadOnlyCommand(
            "echo hi", 64, 500u, &exec_output, &exec_truncated,
            &exec_exit_status, &exec_error),
        false);
    ok &= CheckBool("default_exec.timeout_stage",
                    exec_error.stage == SshStage::kChannel, true);
    ok &= CheckBool("default_exec.timeout_source",
                    exec_error.source == SshErrorSource::kInternal, true);
    ok &= CheckBool("default_exec.timeout_code",
                    exec_error.code == ERROR_CALL_NOT_IMPLEMENTED, true);
    ok &= CheckWide("default_exec.timeout_detail", exec_error.detail.c_str(),
                    L"read-only command is not supported");
    ok &= CheckBool("default_exec.timeout_output_cleared",
                    exec_output.empty(), true);
    ok &= CheckBool("default_exec.timeout_truncated_reset", exec_truncated,
                    false);
    ok &= CheckBool("default_exec.timeout_exit_reset",
                    exec_exit_status == 0, true);

    // RC-04-1: chained proxy/jump configuration, limits, secrets and moves.
    ok &= CheckBool("rc04.defaults_jumps_empty", defaults.jumps.empty(), true);
    ok &= CheckBool(
        "rc04.defaults_proxy_chain_empty",
        defaults.endpoint.proxy_chain.proxies.empty(), true);
    ok &= CheckBool("rc04.max_jump_hops", sutty::ssh::kMaxSshJumpHops == 4, true);
    ok &= CheckBool("rc04.max_proxy_hops", sutty::ssh::kMaxSshProxyHops == 4, true);

    SshSessionConfig four_jumps = BaseConfig();
    for (int i = 0; i < 4; ++i) {
        AddValidJump(four_jumps, i);
    }
    SshError four_jumps_error;
    ok &= CheckBool(
        "rc04.four_jumps_valid",
        sutty::ssh::ValidateSshSessionConfig(four_jumps, &four_jumps_error),
        true);
    ok &= CheckBool("rc04.four_jumps_error", four_jumps_error.ok(), true);

    SshSessionConfig five_jumps = BaseConfig();
    for (int i = 0; i < 5; ++i) {
        AddValidJump(five_jumps, i);
    }
    ok &= RejectsConfig(five_jumps, "rc04.reject_five_jumps");

    SshSessionConfig four_proxies = BaseConfig();
    AddValidJump(four_proxies, 0);
    AddValidJump(four_proxies, 1);
    four_proxies.endpoint.proxy_chain.proxies.push_back(ValidProxy(0, L't'));
    four_proxies.endpoint.proxy_chain.proxies.push_back(ValidProxy(1, L't'));
    four_proxies.jumps[0].endpoint.proxy_chain.proxies.push_back(ValidProxy(2));
    four_proxies.jumps[1].endpoint.proxy_chain.proxies.push_back(ValidProxy(3));
    SshError four_proxies_error;
    ok &= CheckBool(
        "rc04.four_proxies_distributed_valid",
        sutty::ssh::ValidateSshSessionConfig(four_proxies, &four_proxies_error),
        true);
    ok &= CheckBool("rc04.four_proxies_distributed_error",
                    four_proxies_error.ok(), true);

    SshSessionConfig five_proxies_built = BaseConfig();
    AddValidJump(five_proxies_built, 0);
    AddValidJump(five_proxies_built, 1);
    five_proxies_built.endpoint.proxy_chain.proxies.push_back(ValidProxy(0, L't'));
    five_proxies_built.endpoint.proxy_chain.proxies.push_back(ValidProxy(1, L't'));
    five_proxies_built.jumps[0].endpoint.proxy_chain.proxies.push_back(ValidProxy(2));
    five_proxies_built.jumps[1].endpoint.proxy_chain.proxies.push_back(ValidProxy(3));
    five_proxies_built.jumps[0].endpoint.proxy_chain.proxies.push_back(ValidProxy(4));
    ok &= RejectsConfig(five_proxies_built, "rc04.reject_five_proxies");

    sutty::ssh::SshProxyChainConfig rc04_too_many_in_chain;
    for (int i = 0; i < 5; ++i) {
        rc04_too_many_in_chain.proxies.push_back(ValidProxy(i));
    }
    SshError chain_error;
    ok &= CheckBool(
        "rc04.reject_chain_five",
        !sutty::ssh::ValidateSshProxyChainConfig(rc04_too_many_in_chain, &chain_error),
        true);
    ok &= CheckBool("rc04.reject_chain_five_stage",
                    chain_error.stage == SshStage::kConfig, true);

    SshEndpointConfig chain_with_disabled = BaseConfig().endpoint;
    chain_with_disabled.proxy_chain.proxies.push_back(ValidProxy(0));
    SshProxyConfig rc04_disabled_proxy;
    chain_with_disabled.proxy_chain.proxies.push_back(rc04_disabled_proxy);
    ok &= RejectsEndpoint(chain_with_disabled, "rc04.reject_chain_rc04_disabled_proxy");

    SshSessionConfig jump_with_chain = JumpConfig();
    jump_with_chain.jumps[0].endpoint.proxy_chain.proxies.push_back(ValidProxy(1));
    jump_with_chain.jumps[0].endpoint.proxy_chain.proxies.push_back(ValidProxy(2));
    FirstProxy(jump_with_chain.endpoint).type = SshProxyType::kSocks5;
    FirstProxy(jump_with_chain.endpoint).host = L"target-proxy.test";
    FirstProxy(jump_with_chain.endpoint).port = 1080;
    SshError jump_chain_error;
    ok &= CheckBool(
        "rc04.target_proxy_after_two_proxy_jump_valid",
        sutty::ssh::ValidateSshSessionConfig(jump_with_chain, &jump_chain_error),
        true);
    ok &= CheckBool("rc04.target_proxy_after_two_proxy_jump_error",
                    jump_chain_error.ok(), true);

    // ClearSecrets wipes every node and proxy password while keeping topology.
    SshSessionConfig clear_chain = BaseConfig();
    clear_chain.auth.password = L"TOP_TARGET_SECRET";
    clear_chain.auth.passphrase = L"TOP_TARGET_PASSPHRASE";
    AddValidJump(clear_chain, 0);
    AddValidJump(clear_chain, 1);
    clear_chain.endpoint.proxy_chain.proxies.push_back(ValidProxy(0, L't'));
    clear_chain.endpoint.proxy_chain.proxies[0].username = L"tproxy";
    clear_chain.endpoint.proxy_chain.proxies[0].password = L"TOP_TPROXY_SECRET";
    clear_chain.jumps[0].endpoint.proxy_chain.proxies.push_back(ValidProxy(1));
    clear_chain.jumps[0].endpoint.proxy_chain.proxies[0].username = L"jproxy";
    clear_chain.jumps[0].endpoint.proxy_chain.proxies[0].password =
        L"TOP_JPROXY_SECRET";
    clear_chain.jumps[1].auth.passphrase = L"TOP_J1_PASSPHRASE";
    clear_chain.ClearSecrets();
    ok &= CheckBool("rc04.clear_topology_jumps_preserved",
                    clear_chain.jumps.size() == 2, true);
    ok &= CheckBool("rc04.clear_topology_target_proxy_preserved",
                    clear_chain.endpoint.proxy_chain.proxies.size() == 1, true);
    ok &= CheckBool("rc04.clear_topology_jump_proxy_preserved",
                    clear_chain.jumps[0].endpoint.proxy_chain.proxies.size() == 1,
                    true);
    ok &= CheckBool("rc04.clear_target_password",
                    clear_chain.auth.password.empty(), true);
    ok &= CheckBool("rc04.clear_target_passphrase",
                    clear_chain.auth.passphrase.empty(), true);
    ok &= CheckBool("rc04.clear_target_proxy_password",
                    clear_chain.endpoint.proxy_chain.proxies[0].password.empty(),
                    true);
    ok &= CheckBool("rc04.clear_target_proxy_username_preserved",
                    clear_chain.endpoint.proxy_chain.proxies[0].username == L"tproxy",
                    true);
    ok &= CheckBool("rc04.clear_jump0_password",
                    clear_chain.jumps[0].auth.password.empty(), true);
    ok &= CheckBool("rc04.clear_jump0_proxy_password",
                    clear_chain.jumps[0].endpoint.proxy_chain.proxies[0].password.empty(),
                    true);
    ok &= CheckBool("rc04.clear_jump1_passphrase",
                    clear_chain.jumps[1].auth.passphrase.empty(), true);
    ok &= CheckBool("rc04.clear_jump_host_preserved",
                    clear_chain.jumps[1].endpoint.host == L"jump1.test", true);

    // Multi-node move keeps secrets only in the destination and wipes source.
    SshSessionConfig rc04_move_source = BaseConfig();
    rc04_move_source.auth.password = L"TOP_MOVE_TARGET_SECRET";
    AddValidJump(rc04_move_source, 0);
    AddValidJump(rc04_move_source, 1);
    rc04_move_source.endpoint.proxy_chain.proxies.push_back(ValidProxy(0, L't'));
    rc04_move_source.endpoint.proxy_chain.proxies[0].password = L"TOP_MOVE_TPROXY";
    rc04_move_source.jumps[0].endpoint.proxy_chain.proxies.push_back(ValidProxy(1));
    rc04_move_source.jumps[0].endpoint.proxy_chain.proxies[0].password =
        L"TOP_MOVE_JPROXY";
    SshSessionConfig rc04_move_target = BaseConfig();
    rc04_move_target.auth.password = L"OLD_TARGET_SECRET";
    FirstProxy(rc04_move_target.endpoint).password = L"OLD_PROXY_SECRET";
    rc04_move_target = std::move(rc04_move_source);
    ok &= CheckBool("rc04.move_assign_target_password",
                    rc04_move_target.auth.password == L"TOP_MOVE_TARGET_SECRET", true);
    ok &= CheckBool("rc04.move_assign_old_target_proxy_wiped",
                    FirstProxy(rc04_move_target.endpoint).password == L"TOP_MOVE_TPROXY",
                    true);
    ok &= CheckBool("rc04.move_assign_jump_count",
                    rc04_move_target.jumps.size() == 2, true);
    ok &= CheckBool("rc04.move_assign_jump1_password",
                    rc04_move_target.jumps[1].auth.password == L"jump-secret-1", true);
    ok &= CheckBool("rc04.move_assign_jump0_proxy_password",
                    rc04_move_target.jumps[0].endpoint.proxy_chain.proxies[0].password ==
                        L"TOP_MOVE_JPROXY",
                    true);
    ok &= CheckBool("rc04.move_assign_source_password_wiped",
                    rc04_move_source.auth.password.empty(), true);
    ok &= CheckBool("rc04.move_assign_source_jump_password_wiped",
                    rc04_move_source.jumps.empty() ||
                        rc04_move_source.jumps[0].auth.password.empty(),
                    true);
    SshSessionConfig move_ctor_target(std::move(rc04_move_target));
    ok &= CheckBool("rc04.move_ctor_jump_count",
                    move_ctor_target.jumps.size() == 2, true);
    ok &= CheckBool("rc04.move_ctor_jump0_proxy_password",
                    move_ctor_target.jumps[0].endpoint.proxy_chain.proxies[0].password ==
                        L"TOP_MOVE_JPROXY",
                    true);
    ok &= CheckBool("rc04.move_ctor_source_target_password_wiped",
                    rc04_move_target.auth.password.empty(), true);
    ok &= CheckBool("rc04.move_ctor_source_jump_password_wiped",
                    rc04_move_target.jumps.empty() ||
                        rc04_move_target.jumps[0].auth.password.empty(),
                    true);

    // Validation failures must never echo credentials from later hops/proxies.
    SshSessionConfig over_limit_secret = BaseConfig();
    for (int i = 0; i < 5; ++i) {
        AddValidJump(over_limit_secret, i);
    }
    over_limit_secret.jumps.back().auth.password = L"TOP_OVER_LIMIT_SECRET";
    SshError over_limit_error;
    const bool over_limit_rejected =
        !sutty::ssh::ValidateSshSessionConfig(over_limit_secret, &over_limit_error);
    const std::wstring over_limit_formatted =
        sutty::ssh::FormatSshError(over_limit_error);
    ok &= CheckBool("rc04.over_limit_secret_rejected", over_limit_rejected, true);
    ok &= CheckBool(
        "rc04.over_limit_secret_not_leaked",
        over_limit_error.detail.find(L"TOP_OVER_LIMIT") == std::wstring::npos &&
            over_limit_formatted.find(L"TOP_OVER_LIMIT") == std::wstring::npos,
        true);

    std::printf(
        "ssh_session_contract defaults=1 valid=1 reject=1 split=1 secret=1 clear=1 move=1 format=1 exec=1 rc04=1 exit=%d\n",
        ok ? 0 : 1);
    return ok ? 0 : 1;
}
