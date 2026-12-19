#pragma once

#include "session.h"

#include <cstddef>
#include <cstdint>
#include <string>

struct _LIBSSH2_SESSION;
struct _LIBSSH2_KNOWNHOSTS;

namespace sutty::ssh {

enum class KnownHostStatus : std::uint8_t {
    kMatch = 0,
    kUnknown,
    kChanged,
    kError,
};

const wchar_t* KnownHostStatusName(KnownHostStatus status) noexcept;

// OpenSSH known_hosts host token: host for port 22, [host]:port otherwise.
std::wstring KnownHostToken(const std::wstring& host, std::uint16_t port);

// %USERPROFILE%\.ssh\known_hosts, or a relative known_hosts fallback when the
// profile directory is unavailable.
std::wstring DefaultKnownHostsPath();

// EXPERIMENTAL / NON-PRODUCTION: this file-based OpenSSH known_hosts reader
// is retained for historical contract tests only. The production Connect path
// uses the in-memory TOFU store (host_key_trust.* / host_key_prompt.*) and does
// not read or write known_hosts. Do not wire this module into authentication
// without a separate product-security decision and a persistent-trust design.
//
// Strict known_hosts checker. It only reads entries; it never appends or
// rewrites the file. The owning session must outlive this object.
class KnownHosts {
public:
    KnownHosts() = default;
    ~KnownHosts();

    KnownHosts(const KnownHosts&) = delete;
    KnownHosts& operator=(const KnownHosts&) = delete;

    // Loads an OpenSSH known_hosts file. A missing file is not an error: later
    // checks report kUnknown. A path that exists but cannot be parsed is an
    // error and leaves the checker empty.
    bool Load(_LIBSSH2_SESSION* session, const std::wstring& path, SshError* error);

    // key is the raw host key returned by libssh2_session_hostkey().
    KnownHostStatus Check(const std::wstring& host, std::uint16_t port,
                          const char* key, std::size_t key_length,
                          int host_key_type, SshError* error) const;

    void Close() noexcept;

private:
    _LIBSSH2_SESSION* session_ = nullptr;
    _LIBSSH2_KNOWNHOSTS* known_hosts_ = nullptr;
};

}  // namespace sutty::ssh
