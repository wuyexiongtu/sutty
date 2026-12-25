#include "connection_draft.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <type_traits>
#include <utility>

namespace {

using sutty::BuildSshSessionConfig;
using sutty::MakePrefillDraftFromSshConfig;
using sutty::SshConfigHasReusableCredentials;
using sutty::ConnectionChainNode;
using sutty::ConnectionChainNodeKind;
using sutty::ConnectionDraft;
using sutty::ConnectionDraftError;
using sutty::ConnectionDraftField;
using sutty::ParseConnectionPort;
using sutty::ValidateConnectionDraft;
using sutty::ssh::SshAuthMethod;
using sutty::ssh::SshEndpointConfig;
using sutty::ssh::SshJumpHopConfig;
using sutty::ssh::SshProxyAuthMethod;
using sutty::ssh::SshProxyConfig;
using sutty::ssh::SshProxyType;
using sutty::ssh::SshSessionConfig;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

bool CheckInt(const char* label, int actual, int expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual, expected);
    return false;
}

bool CheckWide(const char* label, const std::wstring& actual,
               const wchar_t* expected) {
    if (actual == std::wstring(expected)) {
        return true;
    }
    std::printf("FAIL %s actual=%ls expected=%ls\n", label, actual.c_str(),
                expected);
    return false;
}

bool CheckField(const char* label, ConnectionDraftField actual,
                ConnectionDraftField expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label,
                static_cast<int>(actual), static_cast<int>(expected));
    return false;
}

ConnectionChainNode MakeProxyNode(SshProxyType type, const wchar_t* host,
                                  std::uint16_t port) {
    ConnectionChainNode node;
    node.kind = ConnectionChainNodeKind::kProxy;
    node.proxy.type = type;
    node.proxy.host = host;
    node.proxy.port = port;
    node.proxy.auth_method = SshProxyAuthMethod::kNone;
    return node;
}

ConnectionChainNode MakeJumpNode(const wchar_t* host, std::uint16_t port,
                                 const wchar_t* user) {
    ConnectionChainNode node;
    node.kind = ConnectionChainNodeKind::kJump;
    node.jump.endpoint.host = host;
    node.jump.endpoint.port = port;
    node.jump.endpoint.user = user;
    node.jump.auth.method = SshAuthMethod::kPassword;
    node.jump.auth.password = L"jump-secret";
    return node;
}

ConnectionDraft MakePasswordDraft() {
    ConnectionDraft draft;
    draft.host = L"example.test";
    draft.port = 2222;
    draft.user = L"alice";
    draft.auth_method = SshAuthMethod::kPassword;
    draft.password = L"correct horse battery staple";
    return draft;
}

ConnectionDraft MakePublicKeyDraft() {
    ConnectionDraft draft;
    draft.host = L"target.example.test";
    draft.port = 22;
    draft.user = L"bob";
    draft.auth_method = SshAuthMethod::kPublicKey;
    draft.private_key_path = L"C:\\keys\\id_ed25519";
    draft.public_key_path = L"C:\\keys\\id_ed25519.pub";
    draft.passphrase = L"key-passphrase";
    return draft;
}

ConnectionDraft MakeHttpProxyDraft() {
    ConnectionDraft draft = MakePasswordDraft();
    ConnectionChainNode node = MakeProxyNode(SshProxyType::kHttpConnect,
                                              L"proxy.example.test", 3128);
    node.proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    node.proxy.username = L"proxy-user";
    node.proxy.password = L"proxy-secret";
    draft.chain.push_back(std::move(node));
    return draft;
}

ConnectionDraft MakeSocks5ProxyDraft() {
    ConnectionDraft draft = MakePublicKeyDraft();
    draft.chain.push_back(
        MakeProxyNode(SshProxyType::kSocks5, L"socks.example.test", 1080));
    return draft;
}

ConnectionDraft MakeJumpPasswordDraft() {
    ConnectionDraft draft = MakePasswordDraft();
    draft.chain.push_back(
        MakeJumpNode(L"jump.example.test", 2222, L"jumper"));
    return draft;
}

ConnectionDraft MakeJumpPublicKeyDraft() {
    ConnectionDraft draft = MakePasswordDraft();
    ConnectionChainNode node =
        MakeJumpNode(L"jump.example.test", 2222, L"jumper");
    node.jump.auth.method = SshAuthMethod::kPublicKey;
    node.jump.auth.password.clear();
    node.jump.auth.private_key_path = L"C:\\keys\\jump_ed25519";
    node.jump.auth.public_key_path = L"C:\\keys\\jump_ed25519.pub";
    node.jump.auth.passphrase = L"jump-key-passphrase";
    draft.chain.push_back(std::move(node));
    return draft;
}

ConnectionDraft MakeJumpProxyDraft() {
    ConnectionDraft draft = MakeJumpPasswordDraft();
    ConnectionChainNode proxy = MakeProxyNode(
        SshProxyType::kHttpConnect, L"jump-proxy.example.test", 3128);
    proxy.proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy.proxy.username = L"jump-proxy-user";
    proxy.proxy.password = L"jump-proxy-secret";
    draft.chain.insert(draft.chain.begin(), std::move(proxy));
    return draft;
}

bool TestPortParsing() {
    bool ok = true;
    ConnectionDraftError error;
    std::uint16_t port = 0;

    ok &= CheckBool("port.valid.22",
                    ParseConnectionPort(L"22", &port, &error), true);
    ok &= CheckInt("port.valid.22.value", static_cast<int>(port), 22);
    ok &= CheckField("port.valid.error", error.field,
                     ConnectionDraftField::kNone);
    ok &= CheckBool("port.valid.trim",
                    ParseConnectionPort(L" \t2022\r\n", &port, &error), true);
    ok &= CheckInt("port.valid.trim.value", static_cast<int>(port), 2022);
    ok &= CheckBool("port.valid.max",
                    ParseConnectionPort(L"65535", &port, &error), true);
    ok &= CheckInt("port.valid.max.value", static_cast<int>(port), 65535);

    const wchar_t* invalid[] = {L"", L"   ", L"0", L"65536", L"22x", L"-1"};
    int invalid_index = 0;
    for (const wchar_t* text : invalid) {
        const std::uint16_t unchanged = 1234;
        port = unchanged;
        error.Clear();
        const bool rejected = !ParseConnectionPort(text, &port, &error);
        const std::string label =
            "port.invalid." + std::to_string(invalid_index++);
        ok &= CheckBool(label.c_str(), rejected, true);
        ok &= CheckBool((label + ".unchanged").c_str(), port == unchanged,
                        true);
        ok &= CheckField((label + ".field").c_str(), error.field,
                         ConnectionDraftField::kPort);
        ok &= CheckBool((label + ".message").c_str(), !error.message.empty(),
                        true);
    }
    ok &= CheckBool("port.null_output",
                    ParseConnectionPort(L"22", nullptr, &error), false);
    ok &= CheckField("port.null_output.field", error.field,
                     ConnectionDraftField::kPort);
    return ok;
}

bool TestValidation() {
    bool ok = true;
    ConnectionDraftError error;

    ConnectionDraft password = MakePasswordDraft();
    error.field = ConnectionDraftField::kHost;
    error.message = L"stale";
    error.chain_node = true;
    error.chain_index = 3;
    ok &= CheckBool("validate.password",
                    ValidateConnectionDraft(password, &error), true);
    ok &= CheckField("validate.password.field", error.field,
                     ConnectionDraftField::kNone);
    ok &= CheckBool("validate.password.message", error.message.empty(), true);
    ok &= CheckBool("validate.password.no_chain_node", error.chain_node,
                    false);
    ok &= CheckInt("validate.password.chain_index",
                   static_cast<int>(error.chain_index), 0);

    ConnectionDraft invalid = MakePasswordDraft();
    invalid.host = L" \t\r\n";
    ok &= CheckBool("validate.host",
                    ValidateConnectionDraft(invalid, &error), false);
    ok &= CheckField("validate.host.field", error.field,
                     ConnectionDraftField::kHost);
    invalid = MakePasswordDraft();
    invalid.user.clear();
    ok &= CheckBool("validate.user",
                    ValidateConnectionDraft(invalid, &error), false);
    ok &= CheckField("validate.user.field", error.field,
                     ConnectionDraftField::kUser);
    invalid = MakePasswordDraft();
    invalid.port = 0;
    ok &= CheckBool("validate.port",
                    ValidateConnectionDraft(invalid, &error), false);
    ok &= CheckField("validate.port.field", error.field,
                     ConnectionDraftField::kPort);
    invalid = MakePasswordDraft();
    invalid.password.clear();
    ok &= CheckBool("validate.password.empty",
                    ValidateConnectionDraft(invalid, &error), false);
    ok &= CheckField("validate.password.empty.field", error.field,
                     ConnectionDraftField::kPassword);

    const wchar_t control_codes[] = {0x00, 0x01, 0x1F, 0x7F, 0x80, 0x9F};
    int control_index = 0;
    for (const wchar_t code : control_codes) {
        ConnectionDraft host_control = MakePasswordDraft();
        host_control.host = L"ho";
        host_control.host.push_back(code);
        ok &= CheckBool(
            ("validate.host_control." + std::to_string(control_index)).c_str(),
            ValidateConnectionDraft(host_control, &error), false);
        ok &= CheckField("validate.host_control.field", error.field,
                         ConnectionDraftField::kHost);
        ++control_index;
    }

    ConnectionDraft ipv6 = MakePasswordDraft();
    ipv6.host = L"[2001:db8::1]";
    ipv6.user = L"user@example";
    ok &= CheckBool("validate.host_ipv6",
                    ValidateConnectionDraft(ipv6, &error), true);
    ConnectionDraft host_length = MakePasswordDraft();
    host_length.host = std::wstring(253, L'a');
    ok &= CheckBool("validate.host_length_max",
                    ValidateConnectionDraft(host_length, &error), true);
    host_length.host.push_back(L'a');
    ok &= CheckBool("validate.host_length_over",
                    ValidateConnectionDraft(host_length, &error), false);
    ok &= CheckField("validate.host_length_over.field", error.field,
                     ConnectionDraftField::kHost);
    ConnectionDraft user_length = MakePasswordDraft();
    user_length.user = std::wstring(64, L'u');
    ok &= CheckBool("validate.user_length_max",
                    ValidateConnectionDraft(user_length, &error), true);
    user_length.user.push_back(L'u');
    ok &= CheckBool("validate.user_length_over",
                    ValidateConnectionDraft(user_length, &error), false);
    ok &= CheckField("validate.user_length_over.field", error.field,
                     ConnectionDraftField::kUser);

    ConnectionDraft public_key = MakePublicKeyDraft();
    ok &= CheckBool("validate.publickey",
                    ValidateConnectionDraft(public_key, &error), true);
    public_key.private_key_path = L" ";
    ok &= CheckBool("validate.publickey.private_path",
                    ValidateConnectionDraft(public_key, &error), false);
    ok &= CheckField("validate.publickey.private_path.field", error.field,
                     ConnectionDraftField::kPrivateKey);
    ConnectionDraft keyboard = MakePasswordDraft();
    keyboard.auth_method = SshAuthMethod::kKeyboardInteractive;
    ok &= CheckBool("validate.keyboard",
                    ValidateConnectionDraft(keyboard, &error), false);
    ok &= CheckField("validate.keyboard.field", error.field,
                     ConnectionDraftField::kAuthMethod);
    ConnectionDraft unknown = MakePasswordDraft();
    unknown.auth_method = static_cast<SshAuthMethod>(99);
    ok &= CheckBool("validate.unknown_auth",
                    ValidateConnectionDraft(unknown, &error), false);
    ok &= CheckField("validate.unknown_auth.field", error.field,
                     ConnectionDraftField::kAuthMethod);

    ConnectionDraft proxy = MakeHttpProxyDraft();
    ok &= CheckBool("validate.proxy", ValidateConnectionDraft(proxy, &error),
                    true);
    ConnectionDraft proxy_unknown = MakeHttpProxyDraft();
    proxy_unknown.chain[0].proxy.type = static_cast<SshProxyType>(99);
    ok &= CheckBool("validate.proxy_unknown",
                    ValidateConnectionDraft(proxy_unknown, &error), false);
    ok &= CheckField("validate.proxy_unknown.field", error.field,
                     ConnectionDraftField::kProxyType);
    ok &= CheckBool("validate.proxy_unknown.chain_node", error.chain_node,
                    true);
    ok &= CheckInt("validate.proxy_unknown.chain_index",
                   static_cast<int>(error.chain_index), 0);
    ConnectionDraft proxy_host = MakeHttpProxyDraft();
    proxy_host.chain[0].proxy.host = L" \t";
    ok &= CheckBool("validate.proxy_host",
                    ValidateConnectionDraft(proxy_host, &error), false);
    ok &= CheckField("validate.proxy_host.field", error.field,
                     ConnectionDraftField::kProxyHost);
    ConnectionDraft proxy_port = MakeHttpProxyDraft();
    proxy_port.chain[0].proxy.port = 0;
    ok &= CheckBool("validate.proxy_port",
                    ValidateConnectionDraft(proxy_port, &error), false);
    ok &= CheckField("validate.proxy_port.field", error.field,
                     ConnectionDraftField::kProxyPort);
    ConnectionDraft proxy_user = MakeHttpProxyDraft();
    proxy_user.chain[0].proxy.username.clear();
    ok &= CheckBool("validate.proxy_user",
                    ValidateConnectionDraft(proxy_user, &error), false);
    ok &= CheckField("validate.proxy_user.field", error.field,
                     ConnectionDraftField::kProxyUsername);
    ConnectionDraft proxy_password = MakeHttpProxyDraft();
    proxy_password.chain[0].proxy.password.clear();
    ok &= CheckBool("validate.proxy_password",
                    ValidateConnectionDraft(proxy_password, &error), false);
    ok &= CheckField("validate.proxy_password.field", error.field,
                     ConnectionDraftField::kProxyPassword);
    ConnectionDraft proxy_auth = MakeHttpProxyDraft();
    proxy_auth.chain[0].proxy.auth_method =
        static_cast<SshProxyAuthMethod>(99);
    ok &= CheckBool("validate.proxy_auth",
                    ValidateConnectionDraft(proxy_auth, &error), false);
    ok &= CheckField("validate.proxy_auth.field", error.field,
                     ConnectionDraftField::kProxyAuthMethod);

    ConnectionDraft jump = MakeJumpPasswordDraft();
    ok &= CheckBool("validate.jump", ValidateConnectionDraft(jump, &error),
                    true);
    ConnectionDraft jump_host = MakeJumpPasswordDraft();
    jump_host.chain[0].jump.endpoint.host = L" \t";
    ok &= CheckBool("validate.jump_host",
                    ValidateConnectionDraft(jump_host, &error), false);
    ok &= CheckField("validate.jump_host.field", error.field,
                     ConnectionDraftField::kJumpHost);
    ConnectionDraft jump_port = MakeJumpPasswordDraft();
    jump_port.chain[0].jump.endpoint.port = 0;
    ok &= CheckBool("validate.jump_port",
                    ValidateConnectionDraft(jump_port, &error), false);
    ok &= CheckField("validate.jump_port.field", error.field,
                     ConnectionDraftField::kJumpPort);
    ConnectionDraft jump_user = MakeJumpPasswordDraft();
    jump_user.chain[0].jump.endpoint.user.clear();
    ok &= CheckBool("validate.jump_user",
                    ValidateConnectionDraft(jump_user, &error), false);
    ok &= CheckField("validate.jump_user.field", error.field,
                     ConnectionDraftField::kJumpUser);
    ConnectionDraft jump_keyboard = MakeJumpPasswordDraft();
    jump_keyboard.chain[0].jump.auth.method =
        SshAuthMethod::kKeyboardInteractive;
    ok &= CheckBool("validate.jump_keyboard",
                    ValidateConnectionDraft(jump_keyboard, &error), false);
    ok &= CheckField("validate.jump_keyboard.field", error.field,
                     ConnectionDraftField::kJumpAuthMethod);
    ConnectionDraft jump_password = MakeJumpPasswordDraft();
    jump_password.chain[0].jump.auth.password.clear();
    ok &= CheckBool("validate.jump_password",
                    ValidateConnectionDraft(jump_password, &error), false);
    ok &= CheckField("validate.jump_password.field", error.field,
                     ConnectionDraftField::kJumpPassword);
    ConnectionDraft jump_public = MakeJumpPublicKeyDraft();
    ok &= CheckBool("validate.jump_public",
                    ValidateConnectionDraft(jump_public, &error), true);
    jump_public.chain[0].jump.auth.private_key_path = L" ";
    ok &= CheckBool("validate.jump_public.private",
                    ValidateConnectionDraft(jump_public, &error), false);
    ok &= CheckField("validate.jump_public.private.field", error.field,
                     ConnectionDraftField::kJumpPrivateKey);

    ConnectionDraft jump_order = MakeJumpPasswordDraft();
    jump_order.chain[0].jump.endpoint.host.clear();
    jump_order.password.clear();
    ok &= CheckBool("validate.jump_before_target_password",
                    ValidateConnectionDraft(jump_order, &error), false);
    ok &= CheckField("validate.jump_before_target_password.field", error.field,
                     ConnectionDraftField::kJumpHost);
    ok &= CheckBool("validate.jump_before_target_password.chain",
                    error.chain_node, true);

    ConnectionDraft bad_second = MakeJumpProxyDraft();
    bad_second.chain[1].jump.endpoint.port = 0;
    ok &= CheckBool("validate.second_node",
                    ValidateConnectionDraft(bad_second, &error), false);
    ok &= CheckBool("validate.second_node.chain", error.chain_node, true);
    ok &= CheckInt("validate.second_node.index",
                   static_cast<int>(error.chain_index), 1);
    ok &= CheckField("validate.second_node.field", error.field,
                     ConnectionDraftField::kJumpPort);

    ConnectionDraft too_many_jumps = MakePasswordDraft();
    for (int i = 0; i < 5; ++i) {
        too_many_jumps.chain.push_back(
            MakeJumpNode(L"jump.test", 22, L"u"));
    }
    ok &= CheckBool("validate.max_jumps",
                    ValidateConnectionDraft(too_many_jumps, &error), false);
    ok &= CheckField("validate.max_jumps.field", error.field,
                     ConnectionDraftField::kChain);
    ConnectionDraft too_many_proxies = MakePasswordDraft();
    for (int i = 0; i < 5; ++i) {
        too_many_proxies.chain.push_back(
            MakeProxyNode(SshProxyType::kHttpConnect, L"proxy.test", 8080));
    }
    ok &= CheckBool("validate.max_proxies",
                    ValidateConnectionDraft(too_many_proxies, &error), false);
    ok &= CheckField("validate.max_proxies.field", error.field,
                     ConnectionDraftField::kChain);
    ConnectionDraft too_many_nodes = MakePasswordDraft();
    for (int i = 0; i < 5; ++i) {
        too_many_nodes.chain.push_back(
            MakeJumpNode(L"jump.test", 22, L"u"));
    }
    for (int i = 0; i < 4; ++i) {
        too_many_nodes.chain.push_back(
            MakeProxyNode(SshProxyType::kSocks5, L"proxy.test", 1080));
    }
    ok &= CheckBool("validate.max_nodes",
                    ValidateConnectionDraft(too_many_nodes, &error), false);
    ok &= CheckField("validate.max_nodes.field", error.field,
                     ConnectionDraftField::kChain);

    // Exactly 8 nodes (4 proxies + 4 jumps) is the accepted upper bound and
    // maps each proxy to the jump that follows it.
    ConnectionDraft max_nodes = MakePasswordDraft();
    for (int i = 0; i < 4; ++i) {
        max_nodes.chain.push_back(MakeProxyNode(
            i % 2 == 0 ? SshProxyType::kHttpConnect : SshProxyType::kSocks5,
            L"proxy.test", static_cast<std::uint16_t>(8080 + i)));
        max_nodes.chain.push_back(
            MakeJumpNode(L"jump.test", 22, L"u"));
    }
    ok &= CheckBool("validate.max_nodes.accepted",
                    ValidateConnectionDraft(max_nodes, &error), true);
    SshSessionConfig max_nodes_config;
    ok &= CheckBool("build.max_nodes",
                    BuildSshSessionConfig(std::move(max_nodes),
                                          &max_nodes_config, &error),
                    true);
    ok &= CheckInt("build.max_nodes.jumps",
                   static_cast<int>(max_nodes_config.jumps.size()), 4);
    ok &= CheckBool(
        "build.max_nodes.jump_proxies",
        max_nodes_config.jumps.size() == 4 &&
            max_nodes_config.jumps[0].endpoint.proxy_chain.proxies.size() ==
                1 &&
            max_nodes_config.jumps[1].endpoint.proxy_chain.proxies.size() ==
                1 &&
            max_nodes_config.jumps[2].endpoint.proxy_chain.proxies.size() ==
                1 &&
            max_nodes_config.jumps[3].endpoint.proxy_chain.proxies.size() ==
                1 &&
            max_nodes_config.endpoint.proxy_chain.proxies.empty(),
        true);

    const ConnectionDraft defaults;
    ok &= CheckInt("defaults.port", static_cast<int>(defaults.port), 22);
    ok &= CheckBool("defaults.auth",
                    defaults.auth_method == SshAuthMethod::kPassword, true);
    ok &= CheckBool("defaults.chain_empty", defaults.chain.empty(), true);
    return ok;
}

bool TestBuildPasswordAndPublicKey() {
    bool ok = true;
    ConnectionDraft draft = MakePasswordDraft();
    SshSessionConfig config;
    config.endpoint.host = L"stale-host";
    config.endpoint.user = L"stale-user";
    config.auth.password = L"stale-secret";
    ConnectionDraftError error;
    ok &= CheckBool("build.password",
                    BuildSshSessionConfig(std::move(draft), &config, &error),
                    true);
    ok &= CheckWide("build.password.host", config.endpoint.host,
                    L"example.test");
    ok &= CheckInt("build.password.port",
                   static_cast<int>(config.endpoint.port), 2222);
    ok &= CheckWide("build.password.user", config.endpoint.user, L"alice");
    ok &= CheckBool("build.password.method",
                    config.auth.method == SshAuthMethod::kPassword, true);
    ok &= CheckWide("build.password.secret", config.auth.password,
                    L"correct horse battery staple");
    ok &= CheckBool("build.password.verifier_empty",
                    !config.endpoint.host_key_verifier, true);
    ok &= CheckBool("build.password.target_proxy_empty",
                    config.endpoint.proxy_chain.proxies.empty(), true);
    ok &= CheckBool("build.password.jumps_empty", config.jumps.empty(), true);

    ConnectionDraft public_key = MakePublicKeyDraft();
    public_key.password = L"stale-password";
    ok &= CheckBool("build.publickey",
                    BuildSshSessionConfig(std::move(public_key), &config,
                                          &error),
                    true);
    ok &= CheckWide("build.publickey.host", config.endpoint.host,
                    L"target.example.test");
    ok &= CheckWide("build.publickey.user", config.endpoint.user, L"bob");
    ok &= CheckBool("build.publickey.method",
                    config.auth.method == SshAuthMethod::kPublicKey, true);
    ok &= CheckWide("build.publickey.private_key",
                    config.auth.private_key_path, L"C:\\keys\\id_ed25519");
    ok &= CheckWide("build.publickey.public_key", config.auth.public_key_path,
                    L"C:\\keys\\id_ed25519.pub");
    ok &= CheckWide("build.publickey.passphrase", config.auth.passphrase,
                    L"key-passphrase");
    ok &= CheckWide("build.publickey.password", config.auth.password, L"");
    return ok;
}

bool TestBuildProxyAndJump() {
    bool ok = true;
    SshSessionConfig config;
    ConnectionDraftError error;
    ConnectionDraft draft = MakeHttpProxyDraft();
    ok &= CheckBool("build.proxy",
                    BuildSshSessionConfig(std::move(draft), &config, &error),
                    true);
    ok &= CheckInt("build.proxy.count",
                   static_cast<int>(config.endpoint.proxy_chain.proxies.size()),
                   1);
    const SshProxyConfig& proxy = config.endpoint.proxy_chain.proxies.front();
    ok &= CheckInt("build.proxy.type", static_cast<int>(proxy.type),
                   static_cast<int>(SshProxyType::kHttpConnect));
    ok &= CheckWide("build.proxy.host", proxy.host, L"proxy.example.test");
    ok &= CheckInt("build.proxy.port", static_cast<int>(proxy.port), 3128);
    ok &= CheckInt("build.proxy.auth",
                   static_cast<int>(proxy.auth_method),
                   static_cast<int>(SshProxyAuthMethod::kUsernamePassword));
    ok &= CheckWide("build.proxy.username", proxy.username, L"proxy-user");
    ok &= CheckWide("build.proxy.password", proxy.password, L"proxy-secret");
    ok &= CheckBool("build.proxy.jumps_empty", config.jumps.empty(), true);

    draft = MakeSocks5ProxyDraft();
    ok &= CheckBool("build.socks5",
                    BuildSshSessionConfig(std::move(draft), &config, &error),
                    true);
    ok &= CheckInt("build.socks5.count",
                   static_cast<int>(config.endpoint.proxy_chain.proxies.size()),
                   1);
    ok &= CheckInt("build.socks5.type",
                   static_cast<int>(
                       config.endpoint.proxy_chain.proxies.front().type),
                   static_cast<int>(SshProxyType::kSocks5));
    ok &= CheckWide("build.socks5.host",
                    config.endpoint.proxy_chain.proxies.front().host,
                    L"socks.example.test");

    draft = MakeJumpProxyDraft();
    ok &= CheckBool("build.jump_proxy",
                    BuildSshSessionConfig(std::move(draft), &config, &error),
                    true);
    ok &= CheckInt("build.jump.count", static_cast<int>(config.jumps.size()),
                   1);
    ok &= CheckWide("build.jump.host", config.jumps[0].endpoint.host,
                    L"jump.example.test");
    ok &= CheckInt("build.jump.port",
                   static_cast<int>(config.jumps[0].endpoint.port), 2222);
    ok &= CheckWide("build.jump.user", config.jumps[0].endpoint.user,
                    L"jumper");
    ok &= CheckWide("build.jump.secret", config.jumps[0].auth.password,
                    L"jump-secret");
    ok &= CheckBool("build.jump.target_proxy_empty",
                    config.endpoint.proxy_chain.proxies.empty(), true);
    ok &= CheckInt("build.jump.proxy_count",
                   static_cast<int>(
                       config.jumps[0].endpoint.proxy_chain.proxies.size()),
                   1);
    const SshProxyConfig& jump_proxy =
        config.jumps[0].endpoint.proxy_chain.proxies.front();
    ok &= CheckWide("build.jump.proxy_host", jump_proxy.host,
                    L"jump-proxy.example.test");
    ok &= CheckWide("build.jump.proxy_secret", jump_proxy.password,
                    L"jump-proxy-secret");
    ok &= CheckWide("build.jump.target_password", config.auth.password,
                    L"correct horse battery staple");

    draft = MakeJumpPublicKeyDraft();
    ok &= CheckBool("build.jump_public",
                    BuildSshSessionConfig(std::move(draft), &config, &error),
                    true);
    ok &= CheckInt("build.jump_public.count",
                   static_cast<int>(config.jumps.size()), 1);
    ok &= CheckBool("build.jump_public.auth",
                    config.jumps[0].auth.method == SshAuthMethod::kPublicKey,
                    true);
    ok &= CheckWide("build.jump_public.private_key",
                    config.jumps[0].auth.private_key_path,
                    L"C:\\keys\\jump_ed25519");
    ok &= CheckWide("build.jump_public.public_key",
                    config.jumps[0].auth.public_key_path,
                    L"C:\\keys\\jump_ed25519.pub");
    ok &= CheckWide("build.jump_public.passphrase",
                    config.jumps[0].auth.passphrase, L"jump-key-passphrase");
    ok &= CheckWide("build.jump_public.password", config.jumps[0].auth.password,
                    L"");
    return ok;
}

bool TestBuildChainMapping() {
    bool ok = true;
    // Proxy1 -> Proxy2 -> Jump1 -> Proxy3 -> Jump2 -> Proxy4 -> Target
    ConnectionDraft draft = MakePasswordDraft();
    draft.chain.push_back(MakeProxyNode(SshProxyType::kHttpConnect,
                                         L"proxy1.test", 3128));
    draft.chain.push_back(MakeProxyNode(SshProxyType::kSocks5,
                                         L"proxy2.test", 1080));
    draft.chain.push_back(MakeJumpNode(L"jump1.test", 2201, L"j1"));
    draft.chain.push_back(MakeProxyNode(SshProxyType::kHttpConnect,
                                         L"proxy3.test", 3129));
    draft.chain.push_back(MakeJumpNode(L"jump2.test", 2202, L"j2"));
    draft.chain.push_back(MakeProxyNode(SshProxyType::kSocks5,
                                         L"proxy4.test", 1081));

    SshSessionConfig config;
    ConnectionDraftError error;
    ok &= CheckBool("build.chain",
                    BuildSshSessionConfig(std::move(draft), &config, &error),
                    true);
    ok &= CheckInt("build.chain.jumps", static_cast<int>(config.jumps.size()),
                   2);
    ok &= CheckWide("build.chain.jump1", config.jumps[0].endpoint.host,
                    L"jump1.test");
    ok &= CheckInt("build.chain.jump1.port",
                   static_cast<int>(config.jumps[0].endpoint.port), 2201);
    ok &= CheckInt("build.chain.jump1.proxies",
                   static_cast<int>(
                       config.jumps[0].endpoint.proxy_chain.proxies.size()),
                   2);
    ok &= CheckWide("build.chain.jump1.proxy1",
                    config.jumps[0].endpoint.proxy_chain.proxies[0].host,
                    L"proxy1.test");
    ok &= CheckWide("build.chain.jump1.proxy2",
                    config.jumps[0].endpoint.proxy_chain.proxies[1].host,
                    L"proxy2.test");
    ok &= CheckWide("build.chain.jump2", config.jumps[1].endpoint.host,
                    L"jump2.test");
    ok &= CheckInt("build.chain.jump2.port",
                   static_cast<int>(config.jumps[1].endpoint.port), 2202);
    ok &= CheckInt("build.chain.jump2.proxies",
                   static_cast<int>(
                       config.jumps[1].endpoint.proxy_chain.proxies.size()),
                   1);
    ok &= CheckWide("build.chain.jump2.proxy",
                    config.jumps[1].endpoint.proxy_chain.proxies[0].host,
                    L"proxy3.test");
    ok &= CheckInt("build.chain.target.proxies",
                   static_cast<int>(
                       config.endpoint.proxy_chain.proxies.size()),
                   1);
    ok &= CheckWide("build.chain.target.proxy",
                    config.endpoint.proxy_chain.proxies[0].host,
                    L"proxy4.test");
    ok &= CheckWide("build.chain.target", config.endpoint.host,
                    L"example.test");
    return ok;
}

bool TestBuildFailureAndSecrets() {
    bool ok = true;
    ConnectionDraft invalid = MakePasswordDraft();
    invalid.host.clear();
    SshSessionConfig config;
    config.endpoint.host = L"stale-host";
    config.auth.password = L"stale-secret";
    config.endpoint.proxy_chain.proxies.emplace_back();
    config.endpoint.proxy_chain.proxies.back().password = L"stale-proxy";
    ConnectionDraftError error;
    ok &= CheckBool("build.failure",
                    BuildSshSessionConfig(std::move(invalid), &config, &error),
                    false);
    ok &= CheckField("build.failure.field", error.field,
                     ConnectionDraftField::kHost);
    ok &= CheckWide("build.failure.host_reset", config.endpoint.host, L"");
    ok &= CheckWide("build.failure.secret_cleared", config.auth.password, L"");
    ok &= CheckBool("build.failure.proxy_empty",
                    config.endpoint.proxy_chain.proxies.empty(), true);
    ok &= CheckBool("build.failure.jumps_empty", config.jumps.empty(), true);

    ConnectionDraft jump_invalid = MakeJumpProxyDraft();
    jump_invalid.chain[1].jump.endpoint.host.clear();
    error.Clear();
    ok &= CheckBool("build.jump_failure",
                    BuildSshSessionConfig(std::move(jump_invalid), &config,
                                          &error),
                    false);
    ok &= CheckField("build.jump_failure.field", error.field,
                     ConnectionDraftField::kJumpHost);
    ok &= CheckBool("build.jump_failure.chain", error.chain_node, true);
    ok &= CheckInt("build.jump_failure.index",
                   static_cast<int>(error.chain_index), 1);

    ConnectionDraft draft = MakePasswordDraft();
    error.Clear();
    ok &= CheckBool("build.null_config",
                    BuildSshSessionConfig(std::move(draft), nullptr, &error),
                    false);
    ok &= CheckBool("build.null_config.message", !error.message.empty(), true);

    ConnectionDraft source = MakeJumpProxyDraft();
    source.password = L"move-target-password";
    source.chain[1].jump.auth.passphrase = L"move-jump-passphrase";
    source.chain[0].proxy.password = L"move-jump-proxy-password";
    source.ClearSecrets();
    ok &= CheckWide("secrets.target", source.password, L"");
    ok &= CheckWide("secrets.passphrase", source.passphrase, L"");
    ok &= CheckWide("secrets.jump_proxy",
                    source.chain[0].proxy.password, L"");
    ok &= CheckWide("secrets.jump", source.chain[1].jump.auth.password, L"");
    ok &= CheckWide("secrets.jump_passphrase",
                    source.chain[1].jump.auth.passphrase, L"");
    source.ClearSecrets();
    ok &= CheckWide("secrets.idempotent", source.password, L"");

    ConnectionDraft move_source = MakeJumpProxyDraft();
    move_source.password = L"move-target-password";
    move_source.chain[0].proxy.password = L"move-proxy-password";
    move_source.chain[1].jump.auth.password = L"move-jump-password";
    ConnectionDraft moved(std::move(move_source));
    ok &= CheckInt("chain_move.nodes", static_cast<int>(moved.chain.size()), 2);
    ok &= CheckWide("chain_move.target_password", moved.password,
                    L"move-target-password");
    ok &= CheckWide("chain_move.proxy_password",
                    moved.chain[0].proxy.password, L"move-proxy-password");
    ok &= CheckWide("chain_move.jump_password",
                    moved.chain[1].jump.auth.password, L"move-jump-password");
    ok &= CheckWide("chain_move.source_target", move_source.password, L"");
    ok &= CheckInt("chain_move.source_nodes",
                   static_cast<int>(move_source.chain.size()), 0);

    std::swap(moved.chain[0], moved.chain[1]);
    ok &= CheckInt("chain_swap.kind0",
                   static_cast<int>(moved.chain[0].kind),
                   static_cast<int>(ConnectionChainNodeKind::kJump));
    ok &= CheckWide("chain_swap.jump_password",
                    moved.chain[0].jump.auth.password, L"move-jump-password");
    ok &= CheckWide("chain_swap.proxy_password",
                    moved.chain[1].proxy.password, L"move-proxy-password");
    return ok;
}

bool TestHostTrimming() {
    bool ok = true;
    ConnectionDraft jump = MakeJumpProxyDraft();
    jump.host = L" target.example.test ";
    jump.chain[1].jump.endpoint.host = L"  jump.example.test  ";
    jump.chain[0].proxy.host = L"  proxy.example.test  ";
    SshSessionConfig config;
    ConnectionDraftError error;
    ok &= CheckBool("trim.build",
                    BuildSshSessionConfig(std::move(jump), &config, &error),
                    true);
    ok &= CheckWide("trim.target", config.endpoint.host,
                    L"target.example.test");
    ok &= CheckWide("trim.jump", config.jumps[0].endpoint.host,
                    L"jump.example.test");
    ok &= CheckWide("trim.proxy",
                    config.jumps[0].endpoint.proxy_chain.proxies[0].host,
                    L"proxy.example.test");
    return ok;
}

bool TestDuplicateHelpers() {
    bool ok = true;
    ConnectionDraft draft = MakeJumpProxyDraft();
    ConnectionChainNode target_proxy = MakeProxyNode(
        SshProxyType::kSocks5, L"target-proxy.example.test", 1080);
    target_proxy.proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    target_proxy.proxy.username = L"target-proxy-user";
    target_proxy.proxy.password = L"target-proxy-secret";
    draft.chain.push_back(std::move(target_proxy));

    SshSessionConfig config;
    ConnectionDraftError error;
    ok &= CheckBool("duplicate.build",
                    BuildSshSessionConfig(std::move(draft), &config, &error),
                    true);
    ok &= CheckBool("duplicate.reusable.true",
                    SshConfigHasReusableCredentials(config), true);

    ConnectionDraft prefill = MakePrefillDraftFromSshConfig(config);
    ok &= CheckWide("duplicate.prefill.host", prefill.host,
                    L"example.test");
    ok &= CheckWide("duplicate.prefill.user", prefill.user, L"alice");
    ok &= CheckInt("duplicate.prefill.port",
                   static_cast<int>(prefill.port), 2222);
    ok &= CheckBool("duplicate.prefill.no_target_secret",
                    prefill.password.empty() && prefill.passphrase.empty(),
                    true);
    ok &= CheckInt("duplicate.prefill.chain_size",
                   static_cast<int>(prefill.chain.size()), 3);
    if (prefill.chain.size() == 3) {
        ok &= CheckBool("duplicate.prefill.chain_order",
                        prefill.chain[0].kind ==
                                ConnectionChainNodeKind::kProxy &&
                            prefill.chain[1].kind ==
                                ConnectionChainNodeKind::kJump &&
                            prefill.chain[2].kind ==
                                ConnectionChainNodeKind::kProxy,
                        true);
        ok &= CheckWide("duplicate.prefill.jump_proxy", prefill.chain[0].proxy.host,
                        L"jump-proxy.example.test");
        ok &= CheckBool("duplicate.prefill.no_proxy_secret",
                        prefill.chain[0].proxy.password.empty() &&
                            prefill.chain[2].proxy.password.empty(),
                        true);
        ok &= CheckWide("duplicate.prefill.jump", prefill.chain[1].jump.endpoint.host,
                        L"jump.example.test");
        ok &= CheckBool("duplicate.prefill.no_jump_secret",
                        prefill.chain[1].jump.auth.password.empty(),
                        true);
        ok &= CheckWide("duplicate.prefill.target_proxy",
                        prefill.chain[2].proxy.host,
                        L"target-proxy.example.test");
    }

    config.auth.password.clear();
    ok &= CheckBool("duplicate.reusable.missing_target",
                    SshConfigHasReusableCredentials(config), false);
    config.auth.password = L"restored";
    config.jumps[0].endpoint.proxy_chain.proxies[0].password.clear();
    ok &= CheckBool("duplicate.reusable.missing_proxy",
                    SshConfigHasReusableCredentials(config), false);
    return ok;
}

}  // namespace

int main() {
    static_assert(!std::is_copy_constructible_v<ConnectionDraft>);
    static_assert(std::is_move_constructible_v<ConnectionDraft>);
    static_assert(!std::is_copy_constructible_v<ConnectionChainNode>);
    static_assert(std::is_move_constructible_v<ConnectionChainNode>);

    const bool port_ok = TestPortParsing();
    const bool validation_ok = TestValidation();
    const bool base_ok = TestBuildPasswordAndPublicKey();
    const bool proxy_jump_ok = TestBuildProxyAndJump();
    const bool chain_ok = TestBuildChainMapping();
    const bool failure_ok = TestBuildFailureAndSecrets();
    const bool trim_ok = TestHostTrimming();
    const bool duplicate_ok = TestDuplicateHelpers();
    const bool ok = port_ok && validation_ok && base_ok && proxy_jump_ok &&
                    chain_ok && failure_ok && trim_ok && duplicate_ok;
    std::printf(
        "connection_draft port=%d validation=%d base=%d proxy_jump=%d "
        "chain=%d failure_secrets=%d trim=%d duplicate=%d exit=%d\n",
        port_ok ? 1 : 0, validation_ok ? 1 : 0, base_ok ? 1 : 0,
        proxy_jump_ok ? 1 : 0, chain_ok ? 1 : 0, failure_ok ? 1 : 0,
        trim_ok ? 1 : 0, duplicate_ok ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}