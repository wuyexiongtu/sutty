#include "known_hosts.h"

// EXPERIMENTAL / NON-PRODUCTION: retained for historical file-based tests.
// Production authentication uses the in-memory TOFU verifier; see the module
// comment in known_hosts.h and README "主机密钥信任（当前 MVP）".

#include <winsock2.h>
#include <windows.h>

#include <libssh2.h>

#include <string>
#include <string_view>
#include <utility>

#include "net_deadline.h"
#include "win_file.h"

namespace sutty::ssh {
namespace {

constexpr std::size_t kMaxKnownHostsBytes = 16u * 1024u * 1024u;

std::string WideToUtf8(std::wstring_view text) {
    if (text.empty()) {
        return std::string();
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
        nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        return std::string();
    }
    std::string result(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                        static_cast<int>(text.size()), result.data(), length,
                        nullptr, nullptr);
    return result;
}

int KnownHostKeyType(int host_key_type) {
    switch (host_key_type) {
        case LIBSSH2_HOSTKEY_TYPE_RSA:
            return LIBSSH2_KNOWNHOST_KEY_SSHRSA;
        case LIBSSH2_HOSTKEY_TYPE_DSS:
            return LIBSSH2_KNOWNHOST_KEY_SSHDSS;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:
            return LIBSSH2_KNOWNHOST_KEY_ECDSA_256;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:
            return LIBSSH2_KNOWNHOST_KEY_ECDSA_384;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:
            return LIBSSH2_KNOWNHOST_KEY_ECDSA_521;
        case LIBSSH2_HOSTKEY_TYPE_ED25519:
            return LIBSSH2_KNOWNHOST_KEY_ED25519;
        default:
            return LIBSSH2_KNOWNHOST_KEY_UNKNOWN;
    }
}

std::wstring Libssh2Detail(_LIBSSH2_SESSION* session, const wchar_t* action) {
    std::wstring detail(action);
    if (session == nullptr) {
        detail += L": no libssh2 session";
        return detail;
    }

    char* message = nullptr;
    int message_length = 0;
    const int code =
        libssh2_session_last_error(session, &message, &message_length, 0);
    detail += L": libssh2=";
    detail += std::to_wstring(code);
    if (message != nullptr && message_length > 0) {
        detail += L" ";
        detail += sutty::net::Utf8ToWide(
            std::string_view(message, static_cast<std::size_t>(message_length)));
    }
    return detail;
}

void SetError(SshError* error, SshStage stage, SshErrorSource source,
              int code, std::wstring detail) {
    if (error == nullptr) {
        return;
    }
    error->stage = stage;
    error->source = source;
    error->code = code;
    error->detail = std::move(detail);
}

bool FeedKnownHosts(_LIBSSH2_KNOWNHOSTS* known_hosts, _LIBSSH2_SESSION* session,
                    const std::string& contents, SshError* error) {
    std::size_t offset = 0;
    while (offset < contents.size()) {
        const std::size_t newline = contents.find('\n', offset);
        const std::size_t end =
            newline == std::string::npos ? contents.size() : newline;
        std::string line = contents.substr(offset, end - offset);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        // readline treats empty/comment lines as no-ops. Skip them here to
        // avoid copying large comment blocks through the parser.
        if (!line.empty() && line.front() != '#') {
            // libssh2_knownhost_readline expects the terminating newline when
            // it receives a length, mirroring its readfile(fgets) path. Add
            // one back after normalizing CRLF above.
            line.push_back('\n');
            if (libssh2_knownhost_readline(
                    known_hosts, line.data(), line.size(),
                    LIBSSH2_KNOWNHOST_FILE_OPENSSH) != 0) {
                SetError(error, SshStage::kHandshake, SshErrorSource::kLibssh2,
                         libssh2_session_last_errno(session),
                         Libssh2Detail(session, L"knownhost_readline failed"));
                return false;
            }
        }

        if (newline == std::string::npos) {
            break;
        }
        offset = newline + 1;
    }
    return true;
}

}  // namespace

const wchar_t* KnownHostStatusName(KnownHostStatus status) noexcept {
    switch (status) {
        case KnownHostStatus::kMatch:
            return L"match";
        case KnownHostStatus::kUnknown:
            return L"unknown";
        case KnownHostStatus::kChanged:
            return L"changed";
        case KnownHostStatus::kError:
            return L"error";
    }
    return L"error";
}

std::wstring KnownHostToken(const std::wstring& host, std::uint16_t port) {
    std::wstring bare = host;
    if (bare.size() >= 2 && bare.front() == L'[' && bare.back() == L']') {
        bare = bare.substr(1, bare.size() - 2);
    }
    if (port == 22) {
        return bare;
    }
    return L"[" + bare + L"]:" + std::to_wstring(port);
}

std::wstring DefaultKnownHostsPath() {
    const DWORD required =
        GetEnvironmentVariableW(L"USERPROFILE", nullptr, 0);
    if (required > 0) {
        std::wstring profile(static_cast<std::size_t>(required), L'\0');
        const DWORD copied = GetEnvironmentVariableW(
            L"USERPROFILE", profile.data(), static_cast<DWORD>(profile.size()));
        if (copied > 0 && copied < profile.size()) {
            profile.resize(static_cast<std::size_t>(copied));
            return profile + L"\\.ssh\\known_hosts";
        }
    }
    return L"known_hosts";
}

KnownHosts::~KnownHosts() { Close(); }

bool KnownHosts::Load(_LIBSSH2_SESSION* session, const std::wstring& path,
                      SshError* error) {
    Close();
    if (error != nullptr) {
        error->Clear();
    }
    if (session == nullptr) {
        SetError(error, SshStage::kHandshake, SshErrorSource::kInternal, 0,
                 L"known_hosts: no libssh2 session");
        return false;
    }

    session_ = session;
    known_hosts_ = libssh2_knownhost_init(session);
    if (known_hosts_ == nullptr) {
        SetError(error, SshStage::kHandshake, SshErrorSource::kLibssh2,
                 libssh2_session_last_errno(session),
                 Libssh2Detail(session, L"knownhost_init failed"));
        Close();
        return false;
    }

    std::string contents;
    DWORD read_error = ERROR_SUCCESS;
    if (!ReadWidePathFile(path, kMaxKnownHostsBytes, &contents, &read_error)) {
        if (read_error == ERROR_FILE_NOT_FOUND ||
            read_error == ERROR_PATH_NOT_FOUND) {
            // An absent file is an empty database, not an I/O failure. Strict
            // policy turns the subsequent check into host_key_unknown.
            return true;
        }
        SetError(error, SshStage::kHandshake, SshErrorSource::kInternal,
                 static_cast<int>(read_error),
                 L"known_hosts: file read failed: " + path);
        Close();
        return false;
    }

    if (!FeedKnownHosts(known_hosts_, session, contents, error)) {
        Close();
        return false;
    }
    return true;
}

KnownHostStatus KnownHosts::Check(const std::wstring& host, std::uint16_t port,
                                  const char* key, std::size_t key_length,
                                  int host_key_type, SshError* error) const {
    if (error != nullptr) {
        error->Clear();
    }
    if (key == nullptr || key_length == 0) {
        SetError(error, SshStage::kHandshake, SshErrorSource::kInternal, 0,
                 L"host key is empty");
        return KnownHostStatus::kError;
    }
    if (known_hosts_ == nullptr) {
        SetError(error, SshStage::kHandshake, SshErrorSource::kInternal, 0,
                 L"known_hosts is not loaded");
        return KnownHostStatus::kError;
    }

    const int known_key_type = KnownHostKeyType(host_key_type);
    if (known_key_type == LIBSSH2_KNOWNHOST_KEY_UNKNOWN) {
        SetError(error, SshStage::kHandshake, SshErrorSource::kInternal, 0,
                 L"unsupported host key type");
        return KnownHostStatus::kError;
    }

    const std::string host_token = WideToUtf8(KnownHostToken(host, port));
    if (host_token.empty()) {
        SetError(error, SshStage::kHandshake, SshErrorSource::kInternal, 0,
                 L"host name conversion failed");
        return KnownHostStatus::kError;
    }

    // Keep the input host type PLAIN for both plain and OpenSSH `|1|salt|hash`
    // entries. libssh2 stores hashed entries as SHA1 and, when the input is
    // PLAIN, hashes the supplied host token with the stored salt before
    // comparing. Passing LIBSSH2_KNOWNHOST_TYPE_SHA1 here would make
    // libssh2_knownhost_check reject the check as unsupported input and turn
    // an existing hashed entry into MISMATCH.
    const int type_mask = LIBSSH2_KNOWNHOST_TYPE_PLAIN |
                          LIBSSH2_KNOWNHOST_KEYENC_RAW | known_key_type;
    struct libssh2_knownhost* entry = nullptr;
    const int result = libssh2_knownhost_check(
        known_hosts_, host_token.c_str(), key, key_length, type_mask, &entry);
    switch (result) {
        case LIBSSH2_KNOWNHOST_CHECK_MATCH:
            return KnownHostStatus::kMatch;
        case LIBSSH2_KNOWNHOST_CHECK_MISMATCH:
            return KnownHostStatus::kChanged;
        case LIBSSH2_KNOWNHOST_CHECK_NOTFOUND:
            return KnownHostStatus::kUnknown;
        default:
            SetError(error, SshStage::kHandshake, SshErrorSource::kLibssh2,
                     libssh2_session_last_errno(session_),
                     Libssh2Detail(session_, L"knownhost_check failed"));
            return KnownHostStatus::kError;
    }
}

void KnownHosts::Close() noexcept {
    if (known_hosts_ != nullptr) {
        libssh2_knownhost_free(known_hosts_);
        known_hosts_ = nullptr;
    }
    session_ = nullptr;
}

}  // namespace sutty::ssh
