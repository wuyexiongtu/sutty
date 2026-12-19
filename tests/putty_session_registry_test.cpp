#include "putty_session_registry.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <map>
#include <string>

namespace {

using sutty::ApplyPuttySessionOverrides;
using sutty::EncodePuttySessionKey;
using sutty::kDefaultPuttyPort;
using sutty::kPuttySessionsRegistryPath;
using sutty::LaunchOptions;
using sutty::LaunchMode;
using sutty::PuttySessionInfo;
using sutty::PuttySessionReadError;
using sutty::PuttySessionReadResult;
using sutty::putty_session_registry_internal::ReadPuttySessionWithApi;
using sutty::putty_session_registry_internal::RegistryApi;

const HKEY kFakeHandle =
    reinterpret_cast<HKEY>(static_cast<uintptr_t>(0x53555454));

int g_failures = 0;

void Check(bool condition, const char* label) {
    if (!condition) {
        ++g_failures;
        std::printf("FAIL %s\n", label);
    }
}

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
}

struct FakeValue {
    DWORD type = REG_SZ;
    DWORD dword = 0;
    std::wstring text;
};

struct FakeRegistryState {
    LONG open_status = ERROR_SUCCESS;
    LONG query_status = ERROR_SUCCESS;
    HKEY open_root = nullptr;
    DWORD open_options = 0xffffffffu;
    REGSAM open_sam = 0;
    std::wstring open_subkey;
    bool opened = false;
    bool closed = false;
    int open_calls = 0;
    int query_calls = 0;
    int close_calls = 0;
    std::map<std::wstring, FakeValue> values;
};

FakeRegistryState* g_fake = nullptr;

LONG WINAPI FakeOpenKey(HKEY root, LPCWSTR subkey, DWORD options, REGSAM sam,
                        PHKEY out) {
    if (g_fake == nullptr || out == nullptr) {
        return ERROR_INVALID_PARAMETER;
    }
    ++g_fake->open_calls;
    g_fake->open_root = root;
    g_fake->open_options = options;
    g_fake->open_sam = sam;
    g_fake->open_subkey = subkey != nullptr ? subkey : L"";
    if (g_fake->open_status != ERROR_SUCCESS) {
        return g_fake->open_status;
    }
    *out = kFakeHandle;
    g_fake->opened = true;
    return ERROR_SUCCESS;
}

LONG WINAPI FakeQueryValue(HKEY key, LPCWSTR name, LPDWORD,
                           LPDWORD type, LPBYTE data, LPDWORD size) {
    if (g_fake == nullptr || key != kFakeHandle || size == nullptr) {
        return ERROR_INVALID_HANDLE;
    }
    ++g_fake->query_calls;
    if (g_fake->query_status != ERROR_SUCCESS) {
        return g_fake->query_status;
    }
    const auto it = g_fake->values.find(name != nullptr ? name : L"");
    if (it == g_fake->values.end()) {
        return ERROR_FILE_NOT_FOUND;
    }
    const FakeValue& value = it->second;
    if (value.type == REG_SZ) {
        const DWORD bytes = static_cast<DWORD>(
            (value.text.size() + 1u) * sizeof(wchar_t));
        if (type != nullptr) {
            *type = REG_SZ;
        }
        if (data == nullptr) {
            *size = bytes;
            return ERROR_SUCCESS;
        }
        if (*size < bytes) {
            *size = bytes;
            return ERROR_MORE_DATA;
        }
        std::memcpy(data, value.text.c_str(), bytes);
        *size = bytes;
        return ERROR_SUCCESS;
    }
    if (type != nullptr) {
        *type = value.type;
    }
    if (data == nullptr) {
        *size = sizeof(DWORD);
        return ERROR_SUCCESS;
    }
    if (*size < sizeof(DWORD)) {
        *size = sizeof(DWORD);
        return ERROR_MORE_DATA;
    }
    std::memcpy(data, &value.dword, sizeof(DWORD));
    *size = sizeof(DWORD);
    return ERROR_SUCCESS;
}

LONG WINAPI FakeCloseKey(HKEY key) {
    if (g_fake == nullptr || key != kFakeHandle) {
        return ERROR_INVALID_HANDLE;
    }
    ++g_fake->close_calls;
    g_fake->closed = true;
    return ERROR_SUCCESS;
}

RegistryApi FakeApi() {
    return RegistryApi{&FakeOpenKey, &FakeQueryValue, &FakeCloseKey};
}

PuttySessionReadResult ReadFake(FakeRegistryState* state,
                                const wchar_t* session_name,
                                PuttySessionInfo* info) {
    g_fake = state;
    return ReadPuttySessionWithApi(FakeApi(), HKEY_CURRENT_USER,
                                   kPuttySessionsRegistryPath, session_name,
                                   info);
}

struct RealRegistryApi {
    static RegistryApi Api() {
        return RegistryApi{&RegOpenKeyExW, &RegQueryValueExW, &RegCloseKey};
    }
};

bool WriteRegString(HKEY key, const wchar_t* name, const std::wstring& value) {
    const DWORD bytes = static_cast<DWORD>(
        (value.size() + 1u) * sizeof(wchar_t));
    return RegSetValueExW(key, name, 0, REG_SZ,
                          reinterpret_cast<const BYTE*>(value.c_str()),
                          bytes) == ERROR_SUCCESS;
}

bool WriteRegDword(HKEY key, const wchar_t* name, DWORD value) {
    return RegSetValueExW(key, name, 0, REG_DWORD,
                          reinterpret_cast<const BYTE*>(&value),
                          sizeof(value)) == ERROR_SUCCESS;
}

void TestEncoding() {
    std::wstring encoded;
    Check(EncodePuttySessionKey(L"WinSCP temporary session", &encoded) &&
              encoded == L"WinSCP%20temporary%20session",
          "encode_space");
    Check(EncodePuttySessionKey(L"a%b*c?d\\e", &encoded) &&
              encoded == L"a%25b%2Ac%3Fd%5Ce",
          "encode_special");
    Check(EncodePuttySessionKey(L".hidden", &encoded) &&
              encoded == L"%2Ehidden",
          "encode_leading_dot");
    Check(EncodePuttySessionKey(L"a.b", &encoded) && encoded == L"a.b",
          "encode_inner_dot");
    Check(EncodePuttySessionKey(L"中文", &encoded) &&
              encoded == L"%E4%B8%AD%E6%96%87",
          "encode_utf8");
    Check(EncodePuttySessionKey(L"", &encoded) && encoded.empty(),
          "encode_empty");
    Check(!EncodePuttySessionKey(L"\xD800", &encoded), "encode_invalid_unicode");
    Check(!EncodePuttySessionKey(L"x", nullptr), "encode_null_output");
}

void TestSuccessfulRead() {
    FakeRegistryState fake;
    fake.values[L"HostName"] = FakeValue{REG_SZ, 0, L"example.com"};
    fake.values[L"PortNumber"] = FakeValue{REG_DWORD, 2222, L""};
    fake.values[L"UserName"] = FakeValue{REG_SZ, 0, L"alice"};
    fake.values[L"PublicKeyFile"] =
        FakeValue{REG_SZ, 0, L"C:\\Users\\alice\\key.ppk"};

    PuttySessionInfo info;
    const PuttySessionReadResult result =
        ReadFake(&fake, L"WinSCP temporary session", &info);
    Check(result.ok(), "success_status");
    Check(result.error == PuttySessionReadError::kNone, "success_error_none");
    Check(result.message.empty(), "success_message_empty");
    Check(info.host == L"example.com", "success_host");
    Check(info.port == 2222, "success_port");
    Check(info.user == L"alice", "success_user");
    Check(info.public_key_file == L"C:\\Users\\alice\\key.ppk",
          "success_keyfile");
    Check(fake.open_calls == 1, "success_open_once");
    Check(fake.open_root == HKEY_CURRENT_USER, "success_root_hkcu");
    Check(fake.open_options == 0, "success_open_options");
    Check(fake.open_sam == KEY_READ, "success_key_read_only");
    Check(fake.open_subkey ==
              L"Software\\SimonTatham\\PuTTY\\Sessions\\"
              L"WinSCP%20temporary%20session",
          "success_subkey");
    Check(fake.opened && fake.closed && fake.close_calls == 1,
          "success_close_once");
}

void TestDefaultsAndEncodedName() {
    FakeRegistryState fake;
    fake.values[L"HostName"] = FakeValue{REG_SZ, 0, L"host.example"};
    PuttySessionInfo info;
    const PuttySessionReadResult result =
        ReadFake(&fake, L"my server?*", &info);
    Check(result.ok(), "defaults_status");
    Check(info.host == L"host.example", "defaults_host");
    Check(info.port == kDefaultPuttyPort && info.port == 22, "defaults_port");
    Check(info.user.empty(), "defaults_user_empty");
    Check(info.public_key_file.empty(), "defaults_key_empty");
    Check(fake.open_subkey ==
              L"Software\\SimonTatham\\PuTTY\\Sessions\\my%20server%3F%2A",
          "defaults_encoded_subkey");
}

void TestMissingAndNameErrors() {
    FakeRegistryState fake;
    fake.open_status = ERROR_FILE_NOT_FOUND;
    PuttySessionInfo info;
    info.host = L"stale";
    info.port = 9999;
    info.user = L"stale";
    info.public_key_file = L"stale";
    PuttySessionReadResult result =
        ReadFake(&fake, L"WinSCP temporary session", &info);
    Check(result.error == PuttySessionReadError::kNotFound, "not_found_code");
    Check(Contains(result.message, L"找不到 PuTTY 会话"), "not_found_message");
    Check(info.host.empty() && info.port == 22 && info.user.empty() &&
              info.public_key_file.empty(),
          "not_found_info_cleared");
    Check(fake.query_calls == 0 && fake.close_calls == 0, "not_found_no_query");

    fake = FakeRegistryState{};
    fake.open_status = ERROR_ACCESS_DENIED;
    result = ReadFake(&fake, L"WinSCP temporary session", &info);
    Check(result.error == PuttySessionReadError::kAccessDenied,
          "open_access_denied_code");
    Check(Contains(result.message, L"访问被拒绝"),
          "open_access_denied_message");

    fake = FakeRegistryState{};
    fake.open_status = ERROR_INVALID_HANDLE;
    result = ReadFake(&fake, L"WinSCP temporary session", &info);
    Check(result.error == PuttySessionReadError::kRegistryError,
          "open_other_error_code");

    fake = FakeRegistryState{};
    result = ReadFake(&fake, L"", &info);
    Check(result.error == PuttySessionReadError::kInvalidSessionName,
          "empty_name");
    Check(fake.open_calls == 0, "empty_name_no_open");
    result = ReadFake(&fake, L"   ", &info);
    Check(result.error == PuttySessionReadError::kInvalidSessionName,
          "blank_name");
    result = ReadFake(&fake, L"bad\nname", &info);
    Check(result.error == PuttySessionReadError::kInvalidSessionName,
          "control_name");
    const std::wstring too_long(256, L'a');
    result = ReadFake(&fake, too_long.c_str(), &info);
    Check(result.error == PuttySessionReadError::kInvalidSessionName,
          "long_name");
    const std::wstring expands_too_long(100, L'中');
    result = ReadFake(&fake, expands_too_long.c_str(), &info);
    Check(result.error == PuttySessionReadError::kInvalidSessionName,
          "encoded_long_name");
    Check(fake.open_calls == 0, "invalid_names_no_open");

    result = ReadFake(&fake, L"WinSCP temporary session", nullptr);
    Check(result.error == PuttySessionReadError::kInvalidData,
          "null_info");
    const RegistryApi incomplete{&FakeOpenKey, nullptr, &FakeCloseKey};
    info.host = L"stale";
    result = ReadPuttySessionWithApi(incomplete, HKEY_CURRENT_USER,
                                     kPuttySessionsRegistryPath,
                                     L"WinSCP temporary session", &info);
    Check(result.error == PuttySessionReadError::kRegistryError,
          "incomplete_api");
    Check(info.host.empty(), "incomplete_api_clears_info");
}

void TestFieldValidation() {
    {
        FakeRegistryState fake;
        PuttySessionInfo info;
        info.host = L"stale";
        info.port = 9999;
        const PuttySessionReadResult result =
            ReadFake(&fake, L"WinSCP temporary session", &info);
        Check(result.error == PuttySessionReadError::kInvalidData,
              "missing_host_code");
        Check(Contains(result.message, L"HostName"), "missing_host_message");
        Check(info.host.empty() && info.port == 22, "missing_host_clears_info");
        Check(fake.closed, "missing_host_closes");
    }
    {
        FakeRegistryState fake;
        fake.values[L"HostName"] = FakeValue{REG_SZ, 0, L"   "};
        PuttySessionInfo info;
        const PuttySessionReadResult result =
            ReadFake(&fake, L"s", &info);
        Check(result.error == PuttySessionReadError::kInvalidData,
              "blank_host_code");
    }
    {
        FakeRegistryState fake;
        fake.values[L"HostName"] = FakeValue{REG_DWORD, 1, L""};
        PuttySessionInfo info;
        const PuttySessionReadResult result =
            ReadFake(&fake, L"s", &info);
        Check(result.error == PuttySessionReadError::kInvalidData,
              "host_type_code");
        Check(Contains(result.message, L"类型无效"), "host_type_message");
    }
    {
        FakeRegistryState fake;
        fake.values[L"HostName"] = FakeValue{REG_SZ, 0, L"h"};
        fake.values[L"PortNumber"] = FakeValue{REG_SZ, 0, L"22"};
        PuttySessionInfo info;
        const PuttySessionReadResult result =
            ReadFake(&fake, L"s", &info);
        Check(result.error == PuttySessionReadError::kInvalidData,
              "port_type_code");
    }
    for (const DWORD bad_port : {0u, 65536u}) {
        FakeRegistryState fake;
        fake.values[L"HostName"] = FakeValue{REG_SZ, 0, L"h"};
        fake.values[L"PortNumber"] = FakeValue{REG_DWORD, bad_port, L""};
        PuttySessionInfo info;
        const PuttySessionReadResult result =
            ReadFake(&fake, L"s", &info);
        Check(result.error == PuttySessionReadError::kInvalidData,
              "port_range_code");
        Check(Contains(result.message, L"PortNumber"),
              "port_range_message");
    }
    {
        FakeRegistryState fake;
        fake.values[L"HostName"] = FakeValue{REG_SZ, 0, L"h"};
        fake.values[L"UserName"] = FakeValue{REG_SZ, 0, L"bad\ruser"};
        PuttySessionInfo info;
        const PuttySessionReadResult result =
            ReadFake(&fake, L"s", &info);
        Check(result.error == PuttySessionReadError::kInvalidData,
              "user_control_code");
    }
    {
        FakeRegistryState fake;
        fake.values[L"HostName"] = FakeValue{REG_SZ, 0, L"h"};
        fake.values[L"PublicKeyFile"] =
            FakeValue{REG_SZ, 0, L"bad\nkey"};
        PuttySessionInfo info;
        const PuttySessionReadResult result =
            ReadFake(&fake, L"s", &info);
        Check(result.error == PuttySessionReadError::kInvalidData,
              "key_control_code");
    }
    {
        FakeRegistryState fake;
        FakeValue huge;
        huge.type = REG_SZ;
        huge.text.assign(40000u, L'x');
        fake.values[L"HostName"] = huge;
        PuttySessionInfo info;
        const PuttySessionReadResult result =
            ReadFake(&fake, L"s", &info);
        Check(result.error == PuttySessionReadError::kInvalidData,
              "too_large_code");
        Check(Contains(result.message, L"过长"), "too_large_message");
    }
    {
        FakeRegistryState fake;
        fake.values[L"HostName"] = FakeValue{REG_SZ, 0, L"h"};
        fake.query_status = ERROR_ACCESS_DENIED;
        PuttySessionInfo info;
        const PuttySessionReadResult result =
            ReadFake(&fake, L"s", &info);
        Check(result.error == PuttySessionReadError::kAccessDenied,
              "query_access_denied");
    }
}

void TestOverrides() {
    PuttySessionInfo base;
    base.host = L"host.example";
    base.port = 2222;
    base.user = L"alice";
    base.public_key_file = L"key.ppk";

    LaunchOptions options;
    PuttySessionInfo info = base;
    ApplyPuttySessionOverrides(options, &info);
    Check(info.port == 2222 && info.user == L"alice", "overrides_none");

    options.mode = LaunchMode::kPuttyCompat;
    options.has_port = true;
    options.port = 2222;
    options.has_user = true;
    options.user = L"demo";
    ApplyPuttySessionOverrides(options, &info);
    Check(info.host == L"host.example" && info.port == 2222 &&
              info.user == L"demo" &&
              info.public_key_file == L"key.ppk",
          "overrides_both");

    options.has_port = false;
    options.has_user = true;
    options.user.clear();
    info = base;
    ApplyPuttySessionOverrides(options, &info);
    Check(info.port == 2222 && info.user.empty(), "overrides_empty_user");

    PuttySessionInfo* null_info = nullptr;
    ApplyPuttySessionOverrides(options, null_info);
}

void TestRealWin32Registry() {
    wchar_t base_path[160] = {};
    std::swprintf(base_path,
                  sizeof(base_path) / sizeof(base_path[0]),
                  L"Software\\SuttyPuttyRegistryTest\\%lu_%llu",
                  GetCurrentProcessId(),
                  static_cast<unsigned long long>(GetTickCount64()));

    HKEY base_key = nullptr;
    LONG status = RegCreateKeyExW(HKEY_CURRENT_USER, base_path, 0, nullptr, 0,
                                   KEY_ALL_ACCESS, nullptr, &base_key, nullptr);
    Check(status == ERROR_SUCCESS, "real_create_base");
    if (status == ERROR_SUCCESS) {
        RegCloseKey(base_key);
    } else {
        return;
    }

    const std::wstring sessions_path =
        std::wstring(base_path) + L"\\Sessions";
    HKEY sessions_key = nullptr;
    status = RegCreateKeyExW(HKEY_CURRENT_USER, sessions_path.c_str(), 0,
                             nullptr, 0, KEY_ALL_ACCESS, nullptr, &sessions_key,
                             nullptr);
    Check(status == ERROR_SUCCESS, "real_create_sessions");
    if (status != ERROR_SUCCESS) {
        RegDeleteTreeW(HKEY_CURRENT_USER, base_path);
        return;
    }

    HKEY session_key = nullptr;
    status = RegCreateKeyExW(sessions_key, L"WinSCP%20temporary%20session", 0,
                             nullptr, 0, KEY_ALL_ACCESS, nullptr, &session_key,
                             nullptr);
    Check(status == ERROR_SUCCESS, "real_create_session");
    bool wrote = status == ERROR_SUCCESS;
    if (wrote) {
        wrote = WriteRegString(session_key, L"HostName", L"real.example") &&
                WriteRegDword(session_key, L"PortNumber", 2202) &&
                WriteRegString(session_key, L"UserName", L"real-user");
        RegCloseKey(session_key);
    }
    RegCloseKey(sessions_key);

    if (wrote) {
        PuttySessionInfo info;
        const PuttySessionReadResult result = ReadPuttySessionWithApi(
            RealRegistryApi::Api(), HKEY_CURRENT_USER, sessions_path.c_str(),
            L"WinSCP temporary session", &info);
        Check(result.ok(), "real_read_ok");
        Check(info.host == L"real.example", "real_read_host");
        Check(info.port == 2202, "real_read_port");
        Check(info.user == L"real-user", "real_read_user");
        Check(info.public_key_file.empty(), "real_read_missing_keyfile");
    }

    const LONG deleted = RegDeleteTreeW(HKEY_CURRENT_USER, base_path);
    Check(deleted == ERROR_SUCCESS, "real_cleanup");
}

}  // namespace

int main() {
    TestEncoding();
    TestSuccessfulRead();
    TestDefaultsAndEncodedName();
    TestMissingAndNameErrors();
    TestFieldValidation();
    TestOverrides();
    TestRealWin32Registry();

    const bool ok = g_failures == 0;
    std::printf("putty_session_registry failures=%d exit=%d\n", g_failures,
                ok ? 0 : 1);
    return ok ? 0 : 1;
}