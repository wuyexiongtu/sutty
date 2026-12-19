#include "host_key_trust.h"

#include <windows.h>
#include <bcrypt.h>

#include <libssh2.h>

#include <array>
#include <limits>
#include <utility>

namespace sutty::ssh {
namespace {

constexpr std::size_t kSha256Bytes = 32;

std::wstring NormalizeHost(const std::wstring& host) {
    std::wstring normalized = host;
    for (wchar_t& character : normalized) {
        if (character >= L'A' && character <= L'Z') {
            character = static_cast<wchar_t>(character - L'A' + L'a');
        }
    }
    return normalized;
}

bool IsValid(const HostKeyInfo& info) {
    return !info.host.empty() && info.port != 0 && !info.key_type.empty() &&
           !info.key_blob.empty();
}

std::string Base64NoPadding(const unsigned char* data, std::size_t size) {
    static const char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string encoded;
    encoded.reserve(((size + 2) / 3) * 4);
    for (std::size_t offset = 0; offset < size; offset += 3) {
        const unsigned int b0 = data[offset];
        const unsigned int b1 =
            offset + 1 < size ? data[offset + 1] : 0;
        const unsigned int b2 =
            offset + 2 < size ? data[offset + 2] : 0;
        const unsigned int value = (b0 << 16) | (b1 << 8) | b2;
        encoded.push_back(kAlphabet[(value >> 18) & 0x3f]);
        encoded.push_back(kAlphabet[(value >> 12) & 0x3f]);
        encoded.push_back(offset + 1 < size ? kAlphabet[(value >> 6) & 0x3f]
                                            : '=');
        encoded.push_back(offset + 2 < size ? kAlphabet[value & 0x3f] : '=');
    }
    while (!encoded.empty() && encoded.back() == '=') {
        encoded.pop_back();
    }
    return encoded;
}

bool Sha256(std::string_view input,
            std::array<unsigned char, kSha256Bytes>* digest) {
    if (digest == nullptr || input.size() > std::numeric_limits<ULONG>::max()) {
        return false;
    }

    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    const NTSTATUS open_status = BCryptOpenAlgorithmProvider(
        &algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    if (open_status >= 0) {
        const NTSTATUS create_status =
            BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
        if (create_status >= 0) {
            const ULONG input_size = static_cast<ULONG>(input.size());
            const PUCHAR input_bytes = reinterpret_cast<PUCHAR>(
                const_cast<char*>(input.data()));
            const NTSTATUS hash_status =
                input_size == 0
                    ? 0
                    : BCryptHashData(hash, input_bytes, input_size, 0);
            if (hash_status >= 0) {
                const NTSTATUS finish_status = BCryptFinishHash(
                    hash, digest->data(), static_cast<ULONG>(digest->size()), 0);
                ok = finish_status >= 0;
            }
        }
    }

    if (hash != nullptr) {
        BCryptDestroyHash(hash);
    }
    if (algorithm != nullptr) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
    }
    return ok;
}

}  // namespace

const wchar_t* HostKeyTrustStatusName(HostKeyTrustStatus status) noexcept {
    switch (status) {
        case HostKeyTrustStatus::kMatch:
            return L"match";
        case HostKeyTrustStatus::kUnknown:
            return L"unknown";
        case HostKeyTrustStatus::kChanged:
            return L"changed";
    }
    return L"unknown";
}

std::string HostKeyTypeName(int host_key_type) {
    switch (host_key_type) {
        case LIBSSH2_HOSTKEY_TYPE_RSA:
            return "ssh-rsa";
        case LIBSSH2_HOSTKEY_TYPE_DSS:
            return "ssh-dss";
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:
            return "ecdsa-sha2-nistp256";
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:
            return "ecdsa-sha2-nistp384";
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:
            return "ecdsa-sha2-nistp521";
        case LIBSSH2_HOSTKEY_TYPE_ED25519:
            return "ssh-ed25519";
        case LIBSSH2_HOSTKEY_TYPE_UNKNOWN:
        default:
            return "unknown";
    }
}

bool IsSupportedHostKeyType(int host_key_type) noexcept {
    switch (host_key_type) {
        case LIBSSH2_HOSTKEY_TYPE_RSA:
        case LIBSSH2_HOSTKEY_TYPE_DSS:
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:
        case LIBSSH2_HOSTKEY_TYPE_ED25519:
            return true;
        case LIBSSH2_HOSTKEY_TYPE_UNKNOWN:
        default:
            return false;
    }
}

std::wstring HostKeyFingerprintSha256(std::string_view key_blob) {
    if (key_blob.empty()) {
        return std::wstring();
    }
    std::array<unsigned char, kSha256Bytes> digest{};
    if (!Sha256(key_blob, &digest)) {
        return std::wstring();
    }
    std::wstring fingerprint = L"SHA256:";
    const std::string encoded =
        Base64NoPadding(digest.data(), digest.size());
    fingerprint.append(encoded.begin(), encoded.end());
    return fingerprint;
}

bool HostKeyTrustStore::EndpointKey::operator<(
    const EndpointKey& other) const {
    if (host != other.host) {
        return host < other.host;
    }
    return port < other.port;
}

HostKeyTrustStatus HostKeyTrustStore::Check(const HostKeyInfo& info) const {
    if (!IsValid(info)) {
        return HostKeyTrustStatus::kUnknown;
    }
    const EndpointKey key{NormalizeHost(info.host), info.port};
    std::lock_guard<std::mutex> lock(mutex_);
    const auto entry = records_.find(key);
    if (entry == records_.end()) {
        return HostKeyTrustStatus::kUnknown;
    }
    if (entry->second.key_type == info.key_type &&
        entry->second.key_blob == info.key_blob) {
        return HostKeyTrustStatus::kMatch;
    }
    return HostKeyTrustStatus::kChanged;
}

bool HostKeyTrustStore::Trust(const HostKeyInfo& info) {
    if (!IsValid(info)) {
        return false;
    }
    const EndpointKey key{NormalizeHost(info.host), info.port};
    std::lock_guard<std::mutex> lock(mutex_);
    const auto entry = records_.find(key);
    if (entry != records_.end()) {
        return entry->second.key_type == info.key_type &&
               entry->second.key_blob == info.key_blob;
    }
    records_.emplace(key, Record{info.key_type, info.key_blob});
    return true;
}

void HostKeyTrustStore::Clear() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    records_.clear();
}

std::size_t HostKeyTrustStore::size() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_.size();
}

}  // namespace sutty::ssh
