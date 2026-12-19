#include <windows.h>

#include <cstdio>
#include <cwchar>

#include "connection_dialog.h"

int wmain(int argc, wchar_t** argv) {
    const bool public_key =
        argc > 1 && std::wcscmp(argv[1], L"--publickey") == 0;
    const bool proxy = argc > 1 && std::wcscmp(argv[1], L"--proxy") == 0;

    sutty::ConnectionDraft draft;
    draft.host = L"example.com";
    draft.port = 22;
    draft.user = L"demo";
    if (public_key) {
        draft.auth_method = sutty::ssh::SshAuthMethod::kPublicKey;
        draft.private_key_path = L"C:\\keys\\id_rsa";
        draft.passphrase = L"secret";
    } else {
        draft.auth_method = sutty::ssh::SshAuthMethod::kPassword;
        draft.password = L"secret";
    }
    if (proxy) {
        sutty::ConnectionChainNode node;
        node.kind = sutty::ConnectionChainNodeKind::kProxy;
        node.proxy.type = sutty::ssh::SshProxyType::kSocks5;
        node.proxy.host = L"127.0.0.1";
        node.proxy.port = 1080;
        node.proxy.auth_method =
            sutty::ssh::SshProxyAuthMethod::kUsernamePassword;
        node.proxy.username = L"proxy-user";
        node.proxy.password = L"proxy-secret";
        draft.chain.push_back(std::move(node));
    }

    const sutty::ConnectionDialogResult result =
        sutty::ShowConnectionDialog(nullptr, &draft);
    const sutty::ssh::SshProxyConfig empty_proxy;
    const sutty::ssh::SshProxyConfig& first_proxy =
        draft.chain.empty() ? empty_proxy : draft.chain.front().proxy;
    std::wprintf(L"connection_dialog_probe outcome=%d host=%s user=%s port=%u "
                 L"chain=%zu proxy=%d proxyhost=%s proxyport=%u error=%s "
                 L"exit=%d\n",
                 static_cast<int>(result.outcome), draft.host.c_str(),
                 draft.user.c_str(), static_cast<unsigned>(draft.port),
                 draft.chain.size(),
                 static_cast<int>(first_proxy.type),
                 first_proxy.host.c_str(),
                 static_cast<unsigned>(first_proxy.port),
                 result.error.c_str(),
                 result.outcome == sutty::ConnectionDialogOutcome::kFailed ? 1
                                                                         : 0);
    return result.outcome == sutty::ConnectionDialogOutcome::kFailed ? 1 : 0;
}