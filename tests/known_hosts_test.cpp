#include "known_hosts.h"

#include <winsock2.h>
#include <windows.h>

#include <libssh2.h>

#include <cstdio>
#include <string>

#include "win_file.h"

namespace {

using sutty::ssh::KnownHostStatus;
using sutty::ssh::KnownHosts;
using sutty::ssh::SshError;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0, expected ? 1 : 0);
    return false;
}

bool CheckWide(const char* label, const std::wstring& actual,
               const std::wstring& expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%ls expected=%ls\n", label, actual.c_str(),
                expected.c_str());
    return false;
}

std::string Base64Encode(const std::string& data) {
    static const char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    for (std::size_t i = 0; i < data.size(); i += 3) {
        const unsigned int b0 = static_cast<unsigned char>(data[i]);
        const unsigned int b1 =
            i + 1 < data.size() ? static_cast<unsigned char>(data[i + 1]) : 0;
        const unsigned int b2 =
            i + 2 < data.size() ? static_cast<unsigned char>(data[i + 2]) : 0;
        const unsigned int value = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kAlphabet[(value >> 18) & 0x3f]);
        out.push_back(kAlphabet[(value >> 12) & 0x3f]);
        out.push_back(i + 1 < data.size() ? kAlphabet[(value >> 6) & 0x3f] : '=');
        out.push_back(i + 2 < data.size() ? kAlphabet[value & 0x3f] : '=');
    }
    return out;
}

void AppendU32(std::string& out, unsigned value) {
    out.push_back(static_cast<char>((value >> 24) & 0xff));
    out.push_back(static_cast<char>((value >> 16) & 0xff));
    out.push_back(static_cast<char>((value >> 8) & 0xff));
    out.push_back(static_cast<char>(value & 0xff));
}

std::string RsaKey(char marker) {
    std::string key;
    AppendU32(key, 7);
    key += "ssh-rsa";
    AppendU32(key, 3);
    key += "\x01\x00\x01";
    AppendU32(key, 128);
    key.append(128, marker);
    return key;
}

// Writes bytes through CreateFileW so the test itself is not blocked by
// libssh2's ANSI fopen path when %TEMP% contains non-ASCII characters.
bool WriteFixtureBytes(const std::wstring& path, const std::string& contents) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const bool ok =
        contents.size() <= static_cast<std::size_t>(MAXDWORD) &&
        WriteFile(file, contents.data(), static_cast<DWORD>(contents.size()),
                  &written, nullptr) != 0 &&
        written == static_cast<DWORD>(contents.size());
    CloseHandle(file);
    return ok;
}

struct AppendDuringReadContext {
    const std::wstring* path = nullptr;
    bool appended = false;
    DWORD error = ERROR_SUCCESS;
};

// Deterministic concurrent-growth injection: append one byte after the first
// successful read chunk, then let ReadWidePathFile perform its final size
// re-check. This avoids timing races in the test.
void AppendDuringRead(void* raw_context) {
    auto* context = static_cast<AppendDuringReadContext*>(raw_context);
    if (context == nullptr || context->path == nullptr || context->appended) {
        return;
    }
    context->appended = true;
    HANDLE file = CreateFileW(
        context->path->c_str(), FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        context->error = GetLastError();
        return;
    }
    const char byte = 'X';
    DWORD written = 0;
    if (WriteFile(file, &byte, 1, &written, nullptr) == 0 ||
        written != 1) {
        context->error = GetLastError();
    }
    CloseHandle(file);
}

bool WriteKnownHostsFixture(const std::wstring& path,
                            const std::string& raw_key) {
    const std::string encoded = Base64Encode(raw_key);
    const std::string contents =
        "example.test ssh-rsa " + encoded + "\n" +
        "[example.test]:2222 ssh-rsa " + encoded + "\n";
    return WriteFixtureBytes(path, contents);
}

bool WriteHashedKnownHostsFixture(const std::wstring& path,
                                  const std::string& raw_key) {
    // Generated with OpenSSH 9.5 `ssh-keygen -H` from a plain fixture whose
    // host key is the deterministic RsaKey('A') above. Only the salt/hash
    // fields are fixed; the key is rebuilt so this remains tied to raw_key.
    const std::string encoded = Base64Encode(raw_key);
    const std::string contents =
        "|1|8J2SrdFMjdC+uDIn5EivzQzKKCw=|"
        "/dv5FkPGv+CPJrSKJTNN1Tqdx34= ssh-rsa " +
        encoded + "\n" +
        "|1|sQ8wA5fnk6v2AmtHqL/LS4Ev8ug=|"
        "lco4y22z5qv09B5WJz4iJIzxRaw= ssh-rsa " +
        encoded + "\n";
    return WriteFixtureBytes(path, contents);
}

std::wstring MakeTempFile() {
    wchar_t directory[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, directory) == 0) {
        return std::wstring();
    }
    wchar_t file[MAX_PATH]{};
    if (GetTempFileNameW(directory, L"sutty", 0, file) == 0) {
        return std::wstring();
    }
    return file;
}

struct SessionFixture {
    LIBSSH2_SESSION* session = nullptr;
    LIBSSH2_KNOWNHOSTS* known_hosts = nullptr;

    ~SessionFixture() {
        if (known_hosts != nullptr) {
            libssh2_knownhost_free(known_hosts);
        }
        if (session != nullptr) {
            libssh2_session_free(session);
        }
    }
};

}  // namespace

int main() {
    bool ok = true;

    ok &= CheckWide("token.default", sutty::ssh::KnownHostToken(L"example.test", 22),
                    L"example.test");
    ok &= CheckWide("token.port", sutty::ssh::KnownHostToken(L"example.test", 2222),
                    L"[example.test]:2222");
    ok &= CheckWide("token.ipv6",
                    sutty::ssh::KnownHostToken(L"2001:db8::1", 2222),
                    L"[2001:db8::1]:2222");
    ok &= CheckWide("token.bracketed",
                    sutty::ssh::KnownHostToken(L"[2001:db8::1]", 22),
                    L"2001:db8::1");
    ok &= CheckBool("token.status.match",
                    std::wstring(sutty::ssh::KnownHostStatusName(
                        KnownHostStatus::kMatch)) == L"match",
                    true);
    const std::wstring default_path = sutty::ssh::DefaultKnownHostsPath();
    ok &= CheckBool("default_path.nonempty", !default_path.empty(), true);
    ok &= CheckBool("default_path.suffix",
                    default_path.size() >= 11 &&
                        default_path.substr(default_path.size() - 11) ==
                            L"known_hosts",
                    true);

    const std::wstring known_hosts_path = MakeTempFile();
    ok &= CheckBool("temp.created", !known_hosts_path.empty(), true);
    if (known_hosts_path.empty()) {
        std::printf("known_hosts temp=0 exit=1\n");
        return 1;
    }

    const std::string raw_key = RsaKey('A');
    const std::string changed_key = RsaKey('B');

    ok &= CheckBool("libssh2.init", libssh2_init(0) == 0, true);
    SessionFixture fixture;
    fixture.session = libssh2_session_init();
    ok &= CheckBool("session.init", fixture.session != nullptr, true);
    if (fixture.session == nullptr) {
        DeleteFileW(known_hosts_path.c_str());
        std::printf("known_hosts session=0 exit=1\n");
        return 1;
    }
    fixture.known_hosts = libssh2_knownhost_init(fixture.session);
    ok &= CheckBool("knownhosts.init", fixture.known_hosts != nullptr, true);
    if (fixture.known_hosts == nullptr) {
        DeleteFileW(known_hosts_path.c_str());
        std::printf("known_hosts handle=0 exit=1\n");
        return 1;
    }

    const int entry_type = LIBSSH2_KNOWNHOST_TYPE_PLAIN |
                           LIBSSH2_KNOWNHOST_KEYENC_RAW |
                           LIBSSH2_KNOWNHOST_KEY_SSHRSA;
    ok &= CheckBool(
        "add.default",
        libssh2_knownhost_addc(fixture.known_hosts, "example.test", nullptr,
                               raw_key.data(), raw_key.size(), nullptr, 0,
                               entry_type, nullptr) == 0,
        true);
    ok &= CheckBool(
        "add.port",
        libssh2_knownhost_addc(fixture.known_hosts, "[example.test]:2222",
                               nullptr, raw_key.data(), raw_key.size(), nullptr, 0,
                               entry_type, nullptr) == 0,
        true);
    ok &= CheckBool("writefixture",
                    WriteKnownHostsFixture(known_hosts_path, raw_key), true);

    KnownHosts checker;
    SshError error;
    ok &= CheckBool("load.present",
                    checker.Load(fixture.session, known_hosts_path, &error), true);
    ok &= CheckBool("check.match",
                    checker.Check(L"example.test", 22, raw_key.data(),
                                  raw_key.size(), LIBSSH2_HOSTKEY_TYPE_RSA,
                                  &error) == KnownHostStatus::kMatch,
                    true);
    ok &= CheckBool("check.changed",
                    checker.Check(L"example.test", 22, changed_key.data(),
                                  changed_key.size(), LIBSSH2_HOSTKEY_TYPE_RSA,
                                  &error) == KnownHostStatus::kChanged,
                    true);
    ok &= CheckBool("check.other_host",
                    checker.Check(L"other.test", 22, raw_key.data(),
                                  raw_key.size(), LIBSSH2_HOSTKEY_TYPE_RSA,
                                  &error) == KnownHostStatus::kUnknown,
                    true);
    ok &= CheckBool("check.port",
                    checker.Check(L"example.test", 2222, raw_key.data(),
                                  raw_key.size(), LIBSSH2_HOSTKEY_TYPE_RSA,
                                  &error) == KnownHostStatus::kMatch,
                    true);

    // F-07: OpenSSH `HashKnownHosts yes` entries must match the same plain
    // host token. libssh2 hashes the input host with the stored salt when the
    // entry is SHA1, so the check must stay on its PLAIN input type (adding
    // LIBSSH2_KNOWNHOST_TYPE_SHA1 to the input mask would be rejected by
    // libssh2_knownhost_check).
    const std::wstring hashed_path = known_hosts_path + L"-hashed";
    DeleteFileW(hashed_path.c_str());
    bool hashed_ok = true;
    hashed_ok &= CheckBool("hashed.write",
                           WriteHashedKnownHostsFixture(hashed_path, raw_key),
                           true);
    KnownHosts hashed_checker;
    hashed_ok &=
        CheckBool("hashed.load",
                  hashed_checker.Load(fixture.session, hashed_path, &error),
                  true);
    hashed_ok &=
        CheckBool("hashed.match",
                  hashed_checker.Check(L"example.test", 22, raw_key.data(),
                                       raw_key.size(),
                                       LIBSSH2_HOSTKEY_TYPE_RSA,
                                       &error) == KnownHostStatus::kMatch,
                  true);
    hashed_ok &=
        CheckBool("hashed.port",
                  hashed_checker.Check(L"example.test", 2222, raw_key.data(),
                                       raw_key.size(),
                                       LIBSSH2_HOSTKEY_TYPE_RSA,
                                       &error) == KnownHostStatus::kMatch,
                  true);
    hashed_ok &=
        CheckBool("hashed.changed",
                  hashed_checker.Check(L"example.test", 22, changed_key.data(),
                                       changed_key.size(),
                                       LIBSSH2_HOSTKEY_TYPE_RSA,
                                       &error) == KnownHostStatus::kChanged,
                  true);
    hashed_ok &=
        CheckBool("hashed.other_host",
                  hashed_checker.Check(L"other.test", 22, raw_key.data(),
                                       raw_key.size(),
                                       LIBSSH2_HOSTKEY_TYPE_RSA,
                                       &error) == KnownHostStatus::kUnknown,
                  true);
    hashed_checker.Close();
    DeleteFileW(hashed_path.c_str());
    ok &= hashed_ok;
    ok &= CheckBool("check.empty",
                    checker.Check(L"example.test", 22, nullptr, 0,
                                  LIBSSH2_HOSTKEY_TYPE_RSA,
                                  &error) == KnownHostStatus::kError,
                    true);
    ok &= CheckBool("check.unsupported",
                    checker.Check(L"example.test", 22, raw_key.data(),
                                  raw_key.size(), LIBSSH2_HOSTKEY_TYPE_UNKNOWN,
                                  &error) == KnownHostStatus::kError,
                    true);

    // Regression for the P1 path-encoding bug: the file is copied through
    // Win32's wide API to a name containing non-ASCII characters. This must
    // load without using libssh2's ANSI fopen path.
    const std::wstring unicode_path = known_hosts_path + L"-中文";
    DeleteFileW(unicode_path.c_str());
    ok &= CheckBool("unicode.copy",
                    CopyFileW(known_hosts_path.c_str(), unicode_path.c_str(),
                              FALSE) != 0,
                    true);
    KnownHosts unicode_checker;
    ok &= CheckBool("unicode.load",
                    unicode_checker.Load(fixture.session, unicode_path, &error),
                    true);
    ok &= CheckBool("unicode.match",
                    unicode_checker.Check(L"example.test", 22, raw_key.data(),
                                          raw_key.size(),
                                          LIBSSH2_HOSTKEY_TYPE_RSA,
                                          &error) == KnownHostStatus::kMatch,
                    true);
    unicode_checker.Close();
    DeleteFileW(unicode_path.c_str());

    // Exercise the same wide-path reader used for private key bytes, with a
    // non-text payload and a non-ASCII file name.
    const std::wstring key_path = known_hosts_path + L"-key-中文";
    DeleteFileW(key_path.c_str());
    ok &= CheckBool("key.write", WriteFixtureBytes(key_path, raw_key), true);
    std::string key_bytes;
    DWORD key_error = ERROR_SUCCESS;
    ok &= CheckBool(
        "key.read",
        sutty::ssh::ReadWidePathFile(key_path, 8u * 1024u * 1024u, &key_bytes,
                                     &key_error),
        true);
    ok &= CheckBool("key.bytes", key_bytes == raw_key, true);
    DeleteFileW(key_path.c_str());

    // AUD-05: a writer may append after the initial size was captured. The
    // reader must not publish the stale, partial snapshot as a complete file.
    const std::wstring grow_path = known_hosts_path + L"-grow";
    DeleteFileW(grow_path.c_str());
    const std::string initial(128u * 1024u, 'K');
    ok &= CheckBool("grow.write", WriteFixtureBytes(grow_path, initial), true);
    std::string grow_bytes;
    DWORD grow_error = ERROR_SUCCESS;
    AppendDuringReadContext grow_context{&grow_path, false, ERROR_SUCCESS};
    const bool grow_rejected =
        !sutty::ssh::ReadWidePathFile(grow_path, 8u * 1024u * 1024u,
                                      &grow_bytes, &grow_error,
                                      AppendDuringRead, &grow_context);
    ok &= CheckBool("grow.injected",
                    grow_context.appended &&
                        grow_context.error == ERROR_SUCCESS,
                    true);
    ok &= CheckBool("grow.rejected", grow_rejected, true);
    ok &= CheckBool("grow.error", grow_error == ERROR_FILE_INVALID, true);
    ok &= CheckBool("grow.empty", grow_bytes.empty(), true);
    DeleteFileW(grow_path.c_str());

    checker.Close();

    KnownHosts unloaded;
    ok &= CheckBool("check.unloaded",
                    unloaded.Check(L"example.test", 22, raw_key.data(),
                                   raw_key.size(), LIBSSH2_HOSTKEY_TYPE_RSA,
                                   &error) == KnownHostStatus::kError,
                    true);

    const std::wstring missing_path = known_hosts_path + L".missing";
    DeleteFileW(missing_path.c_str());
    ok &= CheckBool("load.missing",
                    checker.Load(fixture.session, missing_path, &error), true);
    ok &= CheckBool("check.missing",
                    checker.Check(L"example.test", 22, raw_key.data(),
                                  raw_key.size(), LIBSSH2_HOSTKEY_TYPE_RSA,
                                  &error) == KnownHostStatus::kUnknown,
                    true);
    checker.Close();

    DeleteFileW(known_hosts_path.c_str());
    DeleteFileW(missing_path.c_str());
    std::printf(
        "known_hosts token=1 default=1 hashed=%d match=1 changed=1 missing=1 "
        "exit=%d\n",
        hashed_ok ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
