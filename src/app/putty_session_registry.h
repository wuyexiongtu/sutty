#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "launch_options.h"

namespace sutty {

// Stock PuTTY registry root used by WinSCP's default integration. Custom
// WinSCP "PuTTY registry key" overrides are intentionally not supported.
inline constexpr wchar_t kPuttySessionsRegistryPath[] =
    L"Software\\SimonTatham\\PuTTY\\Sessions";

inline constexpr std::size_t kMaxPuttySessionNameLength = 255;
inline constexpr std::uint16_t kDefaultPuttyPort = 22;

enum class PuttySessionReadError : std::uint8_t {
    kNone = 0,
    kInvalidSessionName,
    kNotFound,
    kAccessDenied,
    kRegistryError,
    kInvalidData,
};

struct PuttySessionInfo {
    std::wstring host;
    std::uint16_t port = kDefaultPuttyPort;
    std::wstring user;
    std::wstring public_key_file;

    void Clear() noexcept;
};

struct PuttySessionReadResult {
    PuttySessionReadError error = PuttySessionReadError::kNone;
    // User-facing text only. It never contains credentials or password data.
    std::wstring message;

    bool ok() const noexcept { return error == PuttySessionReadError::kNone; }
};

// Escapes a session name into the exact subkey name PuTTY uses. Space, '%',
// '*', '?' and '\' become uppercase %XX; bytes outside 0x20..0x7e are also
// escaped; a leading '.' becomes %2E. Non-ASCII names are converted to UTF-8
// before byte-wise escaping. Returns false on invalid Unicode or allocation
// failure.
bool EncodePuttySessionKey(std::wstring_view session_name,
                           std::wstring* encoded) noexcept;

// Reads HKCU\Software\SimonTatham\PuTTY\Sessions\<encoded name> with KEY_READ
// only. HostName is required; PortNumber defaults to 22 when absent;
// UserName/PublicKeyFile default to empty when absent. Nothing is written and
// no registry value is expanded. On failure *info is cleared.
PuttySessionReadResult ReadPuttySession(std::wstring_view session_name,
                                        PuttySessionInfo* info) noexcept;

// Applies PuTTY-compatible command-line overrides (-P/-l) over values read
// from the registry. Absent switches keep the registry value; -l "" produces
// an explicit empty user because LaunchOptions::has_user is true.
void ApplyPuttySessionOverrides(const LaunchOptions& options,
                                PuttySessionInfo* info) noexcept;

namespace putty_session_registry_internal {

struct RegistryApi {
    LONG(WINAPI* open_key)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY) = nullptr;
    LONG(WINAPI* query_value)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE,
                              LPDWORD) = nullptr;
    LONG(WINAPI* close_key)(HKEY) = nullptr;
};

// Deterministic, injectable read-only registry path for tests and callers that
// need an isolated root (for example the real Win32 API over a temporary test
// key). Production callers use ReadPuttySession().
PuttySessionReadResult ReadPuttySessionWithApi(
    const RegistryApi& api, HKEY root, std::wstring_view sessions_path,
    std::wstring_view session_name, PuttySessionInfo* info) noexcept;

}  // namespace putty_session_registry_internal

}  // namespace sutty