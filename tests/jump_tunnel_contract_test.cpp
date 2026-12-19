#include "jump_tunnel.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <string>

namespace {

using sutty::ssh::HostKeyInfo;
using sutty::ssh::SshAuthConfig;
using sutty::ssh::SshAuthMethod;
using sutty::ssh::SshConnectionRole;
using sutty::ssh::SshError;
using sutty::ssh::SshErrorSource;
using sutty::ssh::SshHostKeyVerdict;
using sutty::ssh::SshJumpHopConfig;
using sutty::ssh::SshJumpTunnel;
using sutty::ssh::SshStage;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

bool CheckError(const char* label,
                const SshError& error,
                SshStage stage,
                SshErrorSource source,
                const wchar_t* detail_marker) {
    bool ok = true;
    ok &= CheckBool((std::string(label) + ".stage").c_str(),
                    error.stage == stage, true);
    ok &= CheckBool((std::string(label) + ".source").c_str(),
                    error.source == source, true);
    ok &= CheckBool((std::string(label) + ".role").c_str(),
                    error.role == SshConnectionRole::kJump, true);
    if (detail_marker != nullptr) {
        ok &= CheckBool(
            (std::string(label) + ".detail").c_str(),
            error.detail.find(detail_marker) != std::wstring::npos, true);
    }
    return ok;
}

std::wstring Environment(const wchar_t* name) {
    wchar_t value[1024]{};
    const DWORD length =
        GetEnvironmentVariableW(name, value, static_cast<DWORD>(std::size(value)));
    if (length == 0 || length >= std::size(value)) {
        return {};
    }
    return std::wstring(value, length);
}

std::uint16_t EnvironmentPort() {
    const std::wstring text = Environment(L"SUTTY_TEST_SSH_PORT");
    if (text.empty()) {
        return 22;
    }
    wchar_t* end = nullptr;
    const unsigned long value = std::wcstoul(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != L'\0' || value == 0 || value > 65535) {
        return 0;
    }
    return static_cast<std::uint16_t>(value);
}

SshJumpHopConfig ValidJump() {
    SshJumpHopConfig jump;
    jump.endpoint.host = L"jump.example";
    jump.endpoint.port = 2222;
    jump.endpoint.user = L"jumper";
    jump.auth.method = SshAuthMethod::kPassword;
    jump.auth.password = L"jump-secret";
    return jump;
}

bool TestEmptyConfig() {
    SshJumpTunnel tunnel;
    SshJumpHopConfig jump;
    SshError error;
    bool ok = true;
    ok &= CheckBool("empty.open", tunnel.Open(jump, &error), false);
    ok &= CheckBool("empty.opened", tunnel.opened(), false);
    ok &= CheckBool("empty.session", tunnel.session() == nullptr, true);
    ok &= CheckError("empty.config", error, SshStage::kConfig,
                     SshErrorSource::kConfig, L"host is empty");
    ok &= CheckBool("empty.code", error.code == 87, true);
    return ok;
}

bool TestInvalidConfig() {
    bool ok = true;
    {
        SshJumpHopConfig jump = ValidJump();
        jump.endpoint.host = L" ";
        SshJumpTunnel tunnel;
        SshError error;
        ok &= CheckBool("invalid.host.open", tunnel.Open(jump, &error), false);
        ok &= CheckBool("invalid.host.opened", tunnel.opened(), false);
        ok &= CheckBool("invalid.host.session", tunnel.session() == nullptr, true);
        ok &= CheckError("invalid.host", error, SshStage::kConfig,
                         SshErrorSource::kConfig, L"host");
    }
    {
        SshJumpHopConfig jump = ValidJump();
        jump.auth.password.clear();
        SshJumpTunnel tunnel;
        SshError error;
        ok &= CheckBool("invalid.auth.open", tunnel.Open(jump, &error), false);
        ok &= CheckBool("invalid.auth.opened", tunnel.opened(), false);
        ok &= CheckError("invalid.auth", error, SshStage::kConfig,
                         SshErrorSource::kConfig, L"password");
    }
    return ok;
}

bool TestTcpFailure() {
    SshJumpHopConfig jump = ValidJump();
    jump.endpoint.host = L"127.0.0.1";
    jump.endpoint.port = 1;
    jump.endpoint.connect_timeout_ms = 500;
    SshJumpTunnel tunnel;
    SshError error;
    bool ok = true;
    ok &= CheckBool("tcp.open", tunnel.Open(jump, &error), false);
    ok &= CheckBool("tcp.opened", tunnel.opened(), false);
    ok &= CheckBool("tcp.session", tunnel.session() == nullptr, true);
    ok &= CheckBool("tcp.role", error.role == SshConnectionRole::kJump, true);
    ok &= CheckBool("tcp.stage", error.stage == SshStage::kTcpConnect ||
                                       error.stage == SshStage::kTimeout,
                    true);
    ok &= CheckBool("tcp.source", error.source == SshErrorSource::kWinsock,
                    true);
    ok &= CheckBool(
        "tcp.no_secret",
        sutty::ssh::FormatSshError(error).find(L"jump-secret") ==
            std::wstring::npos,
        true);
    tunnel.Close();
    ok &= CheckBool("tcp.close", tunnel.session() == nullptr, true);
    return ok;
}

bool TestRealJump(bool* ran) {
    *ran = false;
    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    const std::wstring key = Environment(L"SUTTY_TEST_SSH_KEY");
    const std::wstring password = Environment(L"SUTTY_TEST_SSH_PASSWORD");
    if (host.empty() || user.empty() || (key.empty() && password.empty())) {
        return true;
    }

    const std::uint16_t port = EnvironmentPort();
    if (port == 0) {
        std::printf("real.port_invalid=1\n");
        return false;
    }
    *ran = true;

    std::size_t verifier_calls = 0;
    std::wstring verifier_host;
    std::uint16_t verifier_port = 0;

    SshJumpHopConfig jump;
    jump.endpoint.host = host;
    jump.endpoint.port = port;
    jump.endpoint.user = user;
    jump.endpoint.connect_timeout_ms = 10000;
    jump.endpoint.host_key_verifier = [&](const HostKeyInfo& host_key) {
        ++verifier_calls;
        verifier_host = host_key.host;
        verifier_port = host_key.port;
        return SshHostKeyVerdict::kAccept;
    };
    if (!key.empty()) {
        jump.auth.method = SshAuthMethod::kPublicKey;
        jump.auth.private_key_path = key;
    } else {
        jump.auth.method = SshAuthMethod::kPassword;
        jump.auth.password = password;
    }

    bool ok = true;
    SshJumpTunnel tunnel;
    SshError error;
    const bool opened = tunnel.Open(jump, &error);
    ok &= CheckBool("real.open", opened, true);
    if (!opened) {
        std::printf("real.failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        return false;
    }
    ok &= CheckBool("real.opened", tunnel.opened(), true);
    ok &= CheckBool("real.session", tunnel.session() != nullptr, true);
    ok &= CheckBool("real.verifier_calls", verifier_calls == 1, true);
    ok &= CheckBool("real.verifier_host", verifier_host == host, true);
    ok &= CheckBool("real.verifier_port", verifier_port == port, true);
    tunnel.Close();
    ok &= CheckBool("real.close.opened", tunnel.opened(), false);
    ok &= CheckBool("real.close.session", tunnel.session() == nullptr, true);
    tunnel.Close();
    ok &= CheckBool("real.close.idempotent", tunnel.session() == nullptr, true);

    // Rejection must happen before authentication and must remain a jump-role
    // failure. This uses the same real jump endpoint but a rejecting verifier.
    SshJumpHopConfig rejected = std::move(jump);
    rejected.endpoint.host_key_verifier = [](const HostKeyInfo&) {
        return SshHostKeyVerdict::kReject;
    };
    SshJumpTunnel rejected_tunnel;
    SshError rejected_error;
    ok &= CheckBool("real.reject.open",
                    rejected_tunnel.Open(rejected, &rejected_error), false);
    ok &= CheckBool("real.reject.session",
                    rejected_tunnel.session() == nullptr, true);
    ok &= CheckError("real.reject", rejected_error, SshStage::kHostKeyUnknown,
                     SshErrorSource::kInternal, L"rejected");
    return ok;
}

}  // namespace

int wmain() {
    bool real_ran = false;
    bool ok = true;
    ok &= TestEmptyConfig();
    ok &= TestInvalidConfig();
    ok &= TestTcpFailure();
    ok &= TestRealJump(&real_ran);
    std::printf("jump_tunnel_contract local=1 real=%d exit=%d\n",
                real_ran ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
