#include "launch_options.h"

#include <cstddef>
#include <utility>

namespace sutty {
namespace {

constexpr std::size_t kMaxUserLength = 64;
constexpr std::size_t kMaxSessionLength = 255;

bool IsBlank(std::wstring_view value) noexcept {
    return value.find_first_not_of(L" \t\r\n") == std::wstring_view::npos;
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

bool StartsWith(std::wstring_view value, std::wstring_view prefix) noexcept {
    return value.size() >= prefix.size() &&
           value.compare(0, prefix.size(), prefix) == 0;
}


bool Reject(LaunchOptionsError* error, const wchar_t* message) {
    if (error != nullptr) {
        error->message = message;
    }
    return false;
}

bool ParsePort(std::wstring_view value, std::uint16_t* port) noexcept {
    if (value.empty() || value.size() > 5) {
        return false;
    }
    unsigned long parsed = 0;
    for (const wchar_t ch : value) {
        if (ch < L'0' || ch > L'9') {
            return false;
        }
        parsed = parsed * 10u + static_cast<unsigned long>(ch - L'0');
        if (parsed > 65535u) {
            return false;
        }
    }
    if (parsed == 0) {
        return false;
    }
    *port = static_cast<std::uint16_t>(parsed);
    return true;
}


bool ValidateUserValue(std::wstring_view value, LaunchOptionsError* error) {
    if (HasControlCharacter(value)) {
        return Reject(error, L"启动参数错误：用户名不能包含控制字符");
    }
    if (value.size() > kMaxUserLength) {
        return Reject(error, L"启动参数错误：用户名不能超过 64 个字符");
    }
    return true;
}

bool ValidateSessionValue(std::wstring_view value, LaunchOptionsError* error) {
    if (IsBlank(value)) {
        return Reject(error, L"启动参数错误：-load 会话名不能为空");
    }
    if (HasControlCharacter(value)) {
        return Reject(error, L"启动参数错误：-load 会话名不能包含控制字符");
    }
    if (value.size() > kMaxSessionLength) {
        return Reject(error, L"启动参数错误：-load 会话名过长");
    }
    return true;
}

}  // namespace

void LaunchOptions::Clear() noexcept {
    mode = LaunchMode::kDefault;
    port = 22;
    has_port = false;
    user.clear();
    has_user = false;
    putty_session.clear();
    has_putty_session = false;
    putty_ssh = false;
    ignored_password_args = false;
}

bool ParseLaunchOptions(const std::vector<std::wstring_view>& args,
                        LaunchOptions* options,
                        LaunchOptionsError* error) noexcept {
    if (error != nullptr) {
        error->Clear();
    }
    if (options == nullptr) {
        return Reject(error, L"内部错误：启动参数输出为空");
    }
    try {
        LaunchOptions parsed;
        bool saw_putty = false;
        const std::size_t count = args.size();
        for (std::size_t index = 0; index < count; ++index) {
            const std::wstring_view arg = args[index];
            auto require_value = [&](const wchar_t* missing_message)
                -> const std::wstring_view* {
                if (index + 1 >= count) {
                    Reject(error, missing_message);
                    return nullptr;
                }
                ++index;
                return &args[index];
            };

            if (arg == L"-load") {
                if (parsed.has_putty_session) {
                    return Reject(error, L"启动参数错误：-load 重复指定");
                }
                const std::wstring_view* value =
                    require_value(L"启动参数错误：-load 缺少会话名");
                if (value == nullptr) {
                    return false;
                }
                if (!ValidateSessionValue(*value, error)) {
                    return false;
                }
                parsed.putty_session = std::wstring(*value);
                parsed.has_putty_session = true;
                saw_putty = true;
                continue;
            }
            if (arg == L"-ssh") {
                parsed.putty_ssh = true;
                saw_putty = true;
                continue;
            }
            if (arg == L"-P") {
                if (parsed.has_port) {
                    return Reject(error, L"启动参数错误：-P 重复指定");
                }
                const std::wstring_view* value =
                    require_value(L"启动参数错误：-P 缺少端口");
                if (value == nullptr) {
                    return false;
                }
                std::uint16_t port = 0;
                if (!ParsePort(*value, &port)) {
                    return Reject(error,
                                  L"启动参数错误：-P 必须是 1..65535 的整数");
                }
                parsed.port = port;
                parsed.has_port = true;
                saw_putty = true;
                continue;
            }
            if (arg == L"-l") {
                if (parsed.has_user) {
                    return Reject(error, L"启动参数错误：-l 重复指定");
                }
                const std::wstring_view* value =
                    require_value(L"启动参数错误：-l 缺少用户名");
                if (value == nullptr) {
                    return false;
                }
                if (!ValidateUserValue(*value, error)) {
                    return false;
                }
                parsed.user = std::wstring(*value);
                parsed.has_user = true;
                saw_putty = true;
                continue;
            }
            // Password transport switches are ignored without reading,
            // copying, or echoing their values. For space-separated forms,
            // skip the following token unconditionally as the password value.
            // Startup continues normally and shows a non-fatal notice.
            const bool is_pwfile =
                arg == L"-pwfile" || StartsWith(arg, L"-pwfile=");
            const bool is_pw = arg == L"-pw" || StartsWith(arg, L"-pw=");
            const bool is_password =
                arg == L"--password" || StartsWith(arg, L"--password=");
            const bool is_pass =
                arg == L"--pass" || StartsWith(arg, L"--pass=");
            if (is_pwfile || is_pw || is_password || is_pass) {
                const bool has_inline_value =
                    arg.find(L'=') != std::wstring_view::npos;
                if (!has_inline_value && index + 1 < count) {
                    ++index;
                }
                parsed.ignored_password_args = true;
                continue;
            }

            return Reject(error, L"启动参数错误：不支持的参数");
        }

        if (saw_putty && !parsed.has_putty_session) {
            return Reject(error, L"启动参数错误：缺少 -load");
        }
        if (saw_putty) {
            parsed.mode = LaunchMode::kPuttyCompat;
        } else {
            parsed.mode = LaunchMode::kDefault;
        }
        *options = std::move(parsed);
        return true;
    } catch (...) {
        options->Clear();
        return Reject(error, L"内存不足");
    }
}

}  // namespace sutty