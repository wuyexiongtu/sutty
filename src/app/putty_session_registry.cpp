#include "putty_session_registry.h"

#include <limits>
#include <string>
#include <utility>

namespace sutty {
namespace {

constexpr const wchar_t* kHostNameValue = L"HostName";
constexpr const wchar_t* kPortNumberValue = L"PortNumber";
constexpr const wchar_t* kUserNameValue = L"UserName";
constexpr const wchar_t* kPublicKeyFileValue = L"PublicKeyFile";
constexpr std::size_t kMaxStringValueBytes = 64u * 1024u;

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

PuttySessionReadResult MakeError(PuttySessionReadError error,
                                 const wchar_t* message = nullptr) {
    PuttySessionReadResult result;
    result.error = error;
    if (message != nullptr && message[0] != L'\0') {
        result.message = message;
    }
    return result;
}

struct OpenedKey {
    const putty_session_registry_internal::RegistryApi* api = nullptr;
    HKEY key = nullptr;

    ~OpenedKey() {
        if (key != nullptr && api != nullptr && api->close_key != nullptr) {
            api->close_key(key);
        }
    }
};

enum class ValueStatus {
    kOk,
    kMissing,
    kAccessDenied,
    kRegistryError,
    kInvalidType,
    kTooLarge,
};

struct ValueRead {
    ValueStatus status = ValueStatus::kOk;
    std::wstring text;
};

ValueRead QueryStringValue(
    const putty_session_registry_internal::RegistryApi& api, HKEY key,
    const wchar_t* value_name) noexcept {
    ValueRead result;
    try {
        DWORD type = 0;
        DWORD bytes = 0;
        LONG status =
            api.query_value(key, value_name, nullptr, &type, nullptr, &bytes);
        if (status == ERROR_FILE_NOT_FOUND) {
            result.status = ValueStatus::kMissing;
            return result;
        }
        if (status == ERROR_ACCESS_DENIED) {
            result.status = ValueStatus::kAccessDenied;
            return result;
        }
        if (status != ERROR_SUCCESS) {
            result.status = ValueStatus::kRegistryError;
            return result;
        }
        if (type != REG_SZ) {
            result.status = ValueStatus::kInvalidType;
            return result;
        }
        if (bytes % sizeof(wchar_t) != 0) {
            result.status = ValueStatus::kInvalidType;
            return result;
        }
        if (bytes > kMaxStringValueBytes) {
            result.status = ValueStatus::kTooLarge;
            return result;
        }
        if (bytes == 0) {
            return result;
        }

        const std::size_t chars = bytes / sizeof(wchar_t);
        std::wstring buffer(chars + 1, L'\0');
        DWORD read_bytes = bytes;
        status = api.query_value(
            key, value_name, nullptr, &type,
            reinterpret_cast<LPBYTE>(buffer.data()), &read_bytes);
        if (status == ERROR_MORE_DATA) {
            result.status = ValueStatus::kTooLarge;
            return result;
        }
        if (status == ERROR_ACCESS_DENIED) {
            result.status = ValueStatus::kAccessDenied;
            return result;
        }
        if (status != ERROR_SUCCESS) {
            result.status = ValueStatus::kRegistryError;
            return result;
        }
        if (type != REG_SZ || read_bytes > bytes ||
            read_bytes % sizeof(wchar_t) != 0) {
            result.status = ValueStatus::kInvalidType;
            return result;
        }
        buffer.resize(read_bytes / sizeof(wchar_t));
        const std::size_t nul = buffer.find(L'\0');
        if (nul != std::wstring::npos) {
            buffer.resize(nul);
        }
        result.text = std::move(buffer);
        return result;
    } catch (...) {
        result.text.clear();
        result.status = ValueStatus::kRegistryError;
        return result;
    }
}

ValueStatus QueryDwordValue(
    const putty_session_registry_internal::RegistryApi& api, HKEY key,
    const wchar_t* value_name, DWORD* out) noexcept {
    if (out == nullptr) {
        return ValueStatus::kRegistryError;
    }
    *out = 0;
    DWORD type = 0;
    DWORD bytes = 0;
    LONG status =
        api.query_value(key, value_name, nullptr, &type, nullptr, &bytes);
    if (status == ERROR_FILE_NOT_FOUND) {
        return ValueStatus::kMissing;
    }
    if (status == ERROR_ACCESS_DENIED) {
        return ValueStatus::kAccessDenied;
    }
    if (status != ERROR_SUCCESS) {
        return ValueStatus::kRegistryError;
    }
    if (type != REG_DWORD || bytes != sizeof(DWORD)) {
        return ValueStatus::kInvalidType;
    }

    DWORD value = 0;
    DWORD read_bytes = sizeof(value);
    status = api.query_value(
        key, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(&value),
        &read_bytes);
    if (status == ERROR_ACCESS_DENIED) {
        return ValueStatus::kAccessDenied;
    }
    if (status != ERROR_SUCCESS) {
        return ValueStatus::kRegistryError;
    }
    if (type != REG_DWORD || read_bytes != sizeof(DWORD)) {
        return ValueStatus::kInvalidType;
    }
    *out = value;
    return ValueStatus::kOk;
}

PuttySessionReadError ErrorCodeForStatus(ValueStatus status) noexcept {
    switch (status) {
        case ValueStatus::kAccessDenied:
            return PuttySessionReadError::kAccessDenied;
        case ValueStatus::kInvalidType:
        case ValueStatus::kTooLarge:
            return PuttySessionReadError::kInvalidData;
        case ValueStatus::kOk:
        case ValueStatus::kMissing:
        default:
            return PuttySessionReadError::kRegistryError;
    }
}

const wchar_t* MessageForValueFailure(ValueStatus status) noexcept {
    switch (status) {
        case ValueStatus::kAccessDenied:
            return L"无法读取 PuTTY 会话：访问被拒绝";
        case ValueStatus::kInvalidType:
            return L"PuTTY 会话字段类型无效";
        case ValueStatus::kTooLarge:
            return L"PuTTY 会话字段过长";
        default:
            return L"读取 PuTTY 会话失败";
    }
}

}  // namespace

void PuttySessionInfo::Clear() noexcept {
    host.clear();
    port = kDefaultPuttyPort;
    user.clear();
    public_key_file.clear();
}

bool EncodePuttySessionKey(std::wstring_view session_name,
                           std::wstring* encoded) noexcept {
    if (encoded == nullptr) {
        return false;
    }
    encoded->clear();
    if (session_name.empty()) {
        return true;
    }
    if (session_name.size() >
        static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return false;
    }
    try {
        const int input_chars = static_cast<int>(session_name.size());
        const int utf8_len = WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, session_name.data(), input_chars,
            nullptr, 0, nullptr, nullptr);
        if (utf8_len <= 0) {
            return false;
        }
        std::string utf8(static_cast<std::size_t>(utf8_len), '\0');
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                session_name.data(), input_chars, utf8.data(),
                                utf8_len, nullptr, nullptr) != utf8_len) {
            return false;
        }

        static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
        std::wstring out;
        out.reserve(utf8.size());
        for (std::size_t index = 0; index < utf8.size(); ++index) {
            const unsigned char byte =
                static_cast<unsigned char>(utf8[index]);
            const bool escape =
                (index == 0 && byte == '.') || byte == ' ' || byte == '%' ||
                byte == '*' || byte == '?' || byte == '\\' || byte < 0x20 ||
                byte > 0x7e;
            if (escape) {
                out.push_back(L'%');
                out.push_back(kHex[(byte >> 4) & 0x0fu]);
                out.push_back(kHex[byte & 0x0fu]);
            } else {
                out.push_back(static_cast<wchar_t>(byte));
            }
        }
        *encoded = std::move(out);
        return true;
    } catch (...) {
        encoded->clear();
        return false;
    }
}

PuttySessionReadResult ReadPuttySession(std::wstring_view session_name,
                                        PuttySessionInfo* info) noexcept {
    const putty_session_registry_internal::RegistryApi api{
        &RegOpenKeyExW, &RegQueryValueExW, &RegCloseKey};
    return putty_session_registry_internal::ReadPuttySessionWithApi(
        api, HKEY_CURRENT_USER, kPuttySessionsRegistryPath, session_name, info);
}

void ApplyPuttySessionOverrides(const LaunchOptions& options,
                                PuttySessionInfo* info) noexcept {
    if (info == nullptr) {
        return;
    }
    if (options.has_port) {
        info->port = options.port;
    }
    if (options.has_user) {
        try {
            info->user = options.user;
        } catch (...) {
            // Never keep the registry user if the command-line override could
            // not be copied; the caller will treat the empty user as missing.
            info->user.clear();
        }
    }
}

namespace putty_session_registry_internal {

PuttySessionReadResult ReadPuttySessionWithApi(
    const RegistryApi& api, HKEY root, std::wstring_view sessions_path,
    std::wstring_view session_name, PuttySessionInfo* info) noexcept {
    if (info != nullptr) {
        info->Clear();
    }
    if (info == nullptr) {
        return MakeError(PuttySessionReadError::kInvalidData,
                         L"内部错误：会话输出为空");
    }
    if (api.open_key == nullptr || api.query_value == nullptr ||
        api.close_key == nullptr) {
        return MakeError(PuttySessionReadError::kRegistryError,
                         L"读取 PuTTY 会话注册表失败");
    }
    if (session_name.empty() || IsBlank(session_name) ||
        HasControlCharacter(session_name) ||
        session_name.size() > kMaxPuttySessionNameLength) {
        return MakeError(PuttySessionReadError::kInvalidSessionName,
                         L"PuTTY 会话名无效");
    }

    try {
        std::wstring encoded;
        if (!EncodePuttySessionKey(session_name, &encoded) ||
            encoded.empty() || encoded.size() > kMaxPuttySessionNameLength) {
            return MakeError(PuttySessionReadError::kInvalidSessionName,
                             L"PuTTY 会话名编码后无效或过长");
        }

        std::wstring subkey(sessions_path);
        if (!subkey.empty() && subkey.back() != L'\\') {
            subkey.push_back(L'\\');
        }
        subkey += encoded;

        HKEY key = nullptr;
        const LONG open_status =
            api.open_key(root, subkey.c_str(), 0, KEY_READ, &key);
        if (open_status != ERROR_SUCCESS) {
            if (open_status == ERROR_FILE_NOT_FOUND) {
                return MakeError(PuttySessionReadError::kNotFound,
                                 L"找不到 PuTTY 会话");
            }
            if (open_status == ERROR_ACCESS_DENIED) {
                return MakeError(PuttySessionReadError::kAccessDenied,
                                 L"无法读取 PuTTY 会话：访问被拒绝");
            }
            return MakeError(PuttySessionReadError::kRegistryError,
                             L"读取 PuTTY 会话注册表失败");
        }
        OpenedKey opened{&api, key};

        PuttySessionInfo parsed;

        ValueRead host_read =
            QueryStringValue(api, key, kHostNameValue);
        if (host_read.status != ValueStatus::kOk) {
            if (host_read.status == ValueStatus::kMissing) {
                return MakeError(PuttySessionReadError::kInvalidData,
                                 L"PuTTY 会话缺少 HostName");
            }
            return MakeError(ErrorCodeForStatus(host_read.status),
                             MessageForValueFailure(host_read.status));
        }
        if (IsBlank(host_read.text) || HasControlCharacter(host_read.text)) {
            return MakeError(PuttySessionReadError::kInvalidData,
                             L"PuTTY 会话 HostName 无效");
        }
        parsed.host = std::move(host_read.text);

        DWORD port_value = 0;
        const ValueStatus port_status = QueryDwordValue(
            api, key, kPortNumberValue, &port_value);
        if (port_status == ValueStatus::kMissing) {
            parsed.port = kDefaultPuttyPort;
        } else if (port_status != ValueStatus::kOk) {
            return MakeError(ErrorCodeForStatus(port_status),
                             MessageForValueFailure(port_status));
        } else if (port_value == 0 || port_value > 65535u) {
            return MakeError(PuttySessionReadError::kInvalidData,
                             L"PuTTY 会话 PortNumber 超出 1..65535");
        } else {
            parsed.port = static_cast<std::uint16_t>(port_value);
        }

        ValueRead user_read =
            QueryStringValue(api, key, kUserNameValue);
        if (user_read.status == ValueStatus::kMissing) {
            parsed.user.clear();
        } else if (user_read.status != ValueStatus::kOk) {
            return MakeError(ErrorCodeForStatus(user_read.status),
                             MessageForValueFailure(user_read.status));
        } else if (HasControlCharacter(user_read.text)) {
            return MakeError(PuttySessionReadError::kInvalidData,
                             L"PuTTY 会话 UserName 包含控制字符");
        } else {
            parsed.user = std::move(user_read.text);
        }

        ValueRead key_read =
            QueryStringValue(api, key, kPublicKeyFileValue);
        if (key_read.status == ValueStatus::kMissing) {
            parsed.public_key_file.clear();
        } else if (key_read.status != ValueStatus::kOk) {
            return MakeError(ErrorCodeForStatus(key_read.status),
                             MessageForValueFailure(key_read.status));
        } else if (HasControlCharacter(key_read.text)) {
            return MakeError(PuttySessionReadError::kInvalidData,
                             L"PuTTY 会话 PublicKeyFile 包含控制字符");
        } else {
            parsed.public_key_file = std::move(key_read.text);
        }

        *info = std::move(parsed);
        return PuttySessionReadResult{};
    } catch (...) {
        info->Clear();
        PuttySessionReadResult result;
        result.error = PuttySessionReadError::kRegistryError;
        return result;
    }
}

}  // namespace putty_session_registry_internal

}  // namespace sutty