#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

namespace sutty::ssh {

// In-memory TOFU state for one process. This layer deliberately has no file,
// registry, UI or transport dependency: the transport supplies the host key,
// the UI decides whether to trust it, and the store only remembers the
// decision for the current process.
enum class HostKeyTrustStatus : std::uint8_t {
    kMatch = 0,
    kUnknown,
    kChanged,
};

const wchar_t* HostKeyTrustStatusName(HostKeyTrustStatus status) noexcept;

// Display name for libssh2's LIBSSH2_HOSTKEY_TYPE_* value. The value is passed
// as an int so this header stays independent of libssh2 headers.
std::string HostKeyTypeName(int host_key_type);

// True only for libssh2 host key types the transport can verify and trust.
// Unknown or future type values must be rejected before the trust lookup.
bool IsSupportedHostKeyType(int host_key_type) noexcept;

// Returns OpenSSH's SHA256 base64 form, without padding: "SHA256:<base64>".
// Empty input or a platform hash failure returns an empty string. The
// fingerprint is display-only; equality/inequality decisions must use the
// complete key_type and key_blob fields below.
std::wstring HostKeyFingerprintSha256(std::string_view key_blob);

// Host is matched case-insensitively for ASCII. Port distinguishes endpoints,
// so example.test:22 and example.test:2222 never share a trust record.
struct HostKeyInfo {
    std::wstring host;
    std::uint16_t port = 22;
    // Canonical OpenSSH algorithm name, for example "ssh-ed25519".
    std::string key_type;
    // The raw host key returned by libssh2_session_hostkey().
    std::string key_blob;
    // RC-04-3: chain position for UI prompts. 0 = not a chained node (legacy
    // single-host text). jump_index is 0 for the target and 1..4 for jumps.
    std::uint8_t jump_index = 0;
    std::uint8_t jump_count = 0;
};

// Thread-safe, process-memory-only trust table. Records are keyed by
// host + port; a record is a match only when both key_type and key_blob are
// byte-for-byte equal. Any difference is kChanged and is never overwritten.
//
// This store does not coordinate prompt ownership. Concurrent UI prompting and
// waiting for another tab's decision belong to the P2-03a-2 prompt bridge.
class HostKeyTrustStore {
public:
    HostKeyTrustStore() = default;
    ~HostKeyTrustStore() = default;

    HostKeyTrustStore(const HostKeyTrustStore&) = delete;
    HostKeyTrustStore& operator=(const HostKeyTrustStore&) = delete;

    // kUnknown means no record exists for host + port. kChanged means a
    // record exists but its key_type or key_blob differs. Invalid input
    // (empty host/key_type/key_blob or port 0) is reported as kUnknown;
    // transport validation must reject it before asking the UI.
    HostKeyTrustStatus Check(const HostKeyInfo& info) const;

    // Inserts a record only when host + port has no record. Returns true when
    // the record is inserted or an identical record already exists. Returns
    // false for invalid input or a conflicting record; a conflict never
    // replaces the existing record.
    bool Trust(const HostKeyInfo& info);

    // Drops every record. Safe to call while other threads are checking or
    // trusting; this is the process-exit and test reset path.
    void Clear() noexcept;

    std::size_t size() const noexcept;

private:
    struct EndpointKey {
        std::wstring host;
        std::uint16_t port = 22;

        bool operator<(const EndpointKey& other) const;
    };

    struct Record {
        std::string key_type;
        std::string key_blob;
    };

    mutable std::mutex mutex_;
    std::map<EndpointKey, Record> records_;
};

}  // namespace sutty::ssh
