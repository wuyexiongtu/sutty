#include "session_bootstrap.h"

#include <windows.h>

#include <cerrno>
#include <cstdint>
#include <cwchar>
#include <limits>
#include <string>
#include <utility>

namespace sutty {
namespace {

bool ReadEnvironmentValue(
    const wchar_t* name,
    std::wstring* value,
    bool* present,
    std::wstring* error) {
    if (value == nullptr || present == nullptr || error == nullptr) {
        return false;
    }
    value->clear();
    *present = false;

    SetLastError(ERROR_SUCCESS);
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) {
        const DWORD last_error = GetLastError();
        if (last_error == ERROR_ENVVAR_NOT_FOUND || last_error == ERROR_SUCCESS) {
            return true;
        }
        error->assign(L"无法读取环境变量 ");
        error->append(name);
        return false;
    }

    try {
        std::wstring buffer(required, L'\0');
        SetLastError(ERROR_SUCCESS);
        const DWORD written =
            GetEnvironmentVariableW(name, buffer.data(), required);
        if (written == 0) {
            const DWORD last_error = GetLastError();
            if (required == 1 && last_error == ERROR_SUCCESS) {
                return true;
            }
            error->assign(L"环境变量读取失败：");
            error->append(name);
            return false;
        }
        if (written >= required) {
            error->assign(L"环境变量读取失败：");
            error->append(name);
            return false;
        }
        buffer.resize(written);
        *present = !buffer.empty();
        *value = std::move(buffer);
        return true;
    } catch (...) {
        error->assign(L"环境变量分配失败：");
        error->append(name);
        return false;
    }
}

bool ParsePort(const std::wstring& text, std::uint16_t* port, std::wstring* error) {
    if (port == nullptr || error == nullptr) {
        return false;
    }
    errno = 0;
    wchar_t* end = nullptr;
    const unsigned long parsed = std::wcstoul(text.c_str(), &end, 10);
    if (errno != 0 || end == text.c_str() || *end != L'\0' || parsed == 0 ||
        parsed > std::numeric_limits<std::uint16_t>::max()) {
        *error = L"SUTTY_SSH_PORT 必须是 1..65535 的整数";
        return false;
    }
    *port = static_cast<std::uint16_t>(parsed);
    return true;
}

}  // namespace

SessionBootstrap LoadSessionBootstrapFromEnvironment() {
    SessionBootstrap result;

    std::wstring host;
    std::wstring user;
    std::wstring key;
    std::wstring key_public;
    std::wstring term;
    std::wstring port_text;
    bool has_host = false;
    bool has_user = false;
    bool has_key = false;
    bool has_key_public = false;
    bool has_term = false;
    bool has_port = false;

    const auto read = [&result](
                          const wchar_t* name,
                          std::wstring* value,
                          bool* present) {
        return ReadEnvironmentValue(name, value, present, &result.error);
    };

    if (!read(L"SUTTY_SSH_HOST", &host, &has_host) ||
        !read(L"SUTTY_SSH_USER", &user, &has_user) ||
        !read(L"SUTTY_SSH_KEY", &key, &has_key) ||
        !read(L"SUTTY_SSH_KEY_PUB", &key_public, &has_key_public) ||
        !read(L"SUTTY_SSH_TERM", &term, &has_term) ||
        !read(L"SUTTY_SSH_PORT", &port_text, &has_port)) {
        return result;
    }

    const bool any = has_host || has_user || has_key || has_key_public ||
                     has_term || has_port;
    if (!any) {
        return result;
    }

    if (!has_host || !has_user || !has_key) {
        result.error =
            L"单会话引导需要 SUTTY_SSH_HOST、SUTTY_SSH_USER 和 SUTTY_SSH_KEY；"
            L"密码/口令不在 P1-06b 支持范围内。";
        return result;
    }

    result.config.endpoint.host = std::move(host);
    result.config.endpoint.user = std::move(user);
    if (has_port) {
        if (!ParsePort(port_text, &result.config.endpoint.port, &result.error)) {
            return result;
        }
    }

    if (has_term) {
        result.config.terminal.term = std::move(term);
    }
    result.config.auth.method = ssh::SshAuthMethod::kPublicKey;
    result.config.auth.private_key_path = std::move(key);
    if (has_key_public) {
        result.config.auth.public_key_path = std::move(key_public);
    }

    ssh::SshError validation_error;
    if (!ssh::ValidateSshSessionConfig(result.config, &validation_error)) {
        result.error = L"SSH 引导配置无效：";
        result.error.append(ssh::FormatSshError(validation_error));
        result.config.ClearSecrets();
        return result;
    }

    result.configured = true;
    return result;
}

}  // namespace sutty
