#include "host_key_trust.h"

#include <libssh2.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using sutty::ssh::HostKeyInfo;
using sutty::ssh::HostKeyTrustStatus;
using sutty::ssh::HostKeyTrustStore;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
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

bool CheckString(const char* label, const std::string& actual,
                 const std::string& expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%s expected=%s\n", label, actual.c_str(),
                expected.c_str());
    return false;
}

HostKeyInfo MakeInfo(const wchar_t* host, std::uint16_t port,
                     const char* key_type, std::string blob) {
    HostKeyInfo info;
    info.host = host;
    info.port = port;
    info.key_type = key_type;
    info.key_blob = std::move(blob);
    return info;
}

void WaitForStart(std::atomic<int>* ready, const std::atomic<bool>& start) {
    ready->fetch_add(1, std::memory_order_release);
    while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
}

bool CheckStoreContract() {
    bool ok = true;
    HostKeyTrustStore store;
    const std::string blob_a(16, 'A');
    const std::string blob_b(16, 'B');

    HostKeyInfo info = MakeInfo(L"Example.Test", 22, "ssh-ed25519", blob_a);
    HostKeyInfo empty;
    ok &= CheckBool("empty.unknown",
                    store.Check(empty) == HostKeyTrustStatus::kUnknown, true);
    ok &= CheckBool("empty.reject", store.Trust(empty), false);
    ok &= CheckBool("empty.size", store.size() == 0, true);

    ok &= CheckBool("unknown.first",
                    store.Check(info) == HostKeyTrustStatus::kUnknown, true);
    ok &= CheckBool("trust.insert", store.Trust(info), true);
    ok &= CheckBool("trust.size", store.size() == 1, true);
    ok &= CheckBool("match.reuse",
                    store.Check(info) == HostKeyTrustStatus::kMatch, true);
    ok &=
        CheckBool("match.case",
                  store.Check(MakeInfo(L"EXAMPLE.TEST", 22, "ssh-ed25519", blob_a)) ==
                      HostKeyTrustStatus::kMatch,
                  true);
    ok &= CheckBool(
        "unknown.port",
        store.Check(MakeInfo(L"example.test", 2222, "ssh-ed25519", blob_a)) ==
            HostKeyTrustStatus::kUnknown,
        true);
    ok &= CheckBool(
        "unknown.host",
        store.Check(MakeInfo(L"other.test", 22, "ssh-ed25519", blob_a)) ==
            HostKeyTrustStatus::kUnknown,
        true);

    // Key type and blob are separate dimensions. Either difference must
    // report kChanged; an implementation that compares only the blob or only
    // the type would pass the other check but fail this one.
    ok &= CheckBool(
        "changed.type",
        store.Check(MakeInfo(L"example.test", 22, "ssh-rsa", blob_a)) ==
            HostKeyTrustStatus::kChanged,
        true);
    ok &= CheckBool(
        "changed.blob",
        store.Check(MakeInfo(L"example.test", 22, "ssh-ed25519", blob_b)) ==
            HostKeyTrustStatus::kChanged,
        true);

    // A conflicting key must not overwrite the first trusted key.
    ok &= CheckBool(
        "trust.conflict",
        store.Trust(MakeInfo(L"example.test", 22, "ssh-ed25519", blob_b)),
        false);
    ok &= CheckBool("conflict.size", store.size() == 1, true);
    ok &= CheckBool(
        "conflict.keeps.first",
        store.Check(MakeInfo(L"example.test", 22, "ssh-ed25519", blob_a)) ==
            HostKeyTrustStatus::kMatch,
        true);
    ok &= CheckBool(
        "trust.identical",
        store.Trust(MakeInfo(L"example.test", 22, "ssh-ed25519", blob_a)),
        true);
    ok &= CheckBool("identical.size", store.size() == 1, true);
    ok &= CheckBool("invalid.port", store.Trust(MakeInfo(L"example.test", 0,
                                                         "ssh-ed25519", blob_a)),
                    false);
    ok &= CheckBool("invalid.type", store.Trust(MakeInfo(L"example.test", 22, "",
                                                         blob_a)),
                    false);
    ok &= CheckBool("invalid.blob", store.Trust(MakeInfo(L"example.test", 22,
                                                         "ssh-ed25519", std::string())),
                    false);

    store.Clear();
    ok &= CheckBool("clear.size", store.size() == 0, true);
    ok &= CheckBool("clear.unknown",
                    store.Check(info) == HostKeyTrustStatus::kUnknown, true);
    return ok;
}

bool CheckFingerprintAndNames() {
    bool ok = true;
    ok &= CheckWide(
        "fingerprint.abc", sutty::ssh::HostKeyFingerprintSha256("abc"),
        L"SHA256:ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0");
    const std::string zero_blob(32, '\0');
    ok &= CheckWide(
        "fingerprint.zeros", sutty::ssh::HostKeyFingerprintSha256(zero_blob),
        L"SHA256:Zmh6rfhivXdsj8GLjp+OIAiXFIVu4jOzkCpZHQ1fKSU");
    ok &= CheckBool("fingerprint.empty",
                    sutty::ssh::HostKeyFingerprintSha256(std::string_view())
                        .empty(),
                    true);
    ok &= CheckString("type.rsa",
                      sutty::ssh::HostKeyTypeName(LIBSSH2_HOSTKEY_TYPE_RSA),
                      "ssh-rsa");
    ok &= CheckString("type.dss",
                      sutty::ssh::HostKeyTypeName(LIBSSH2_HOSTKEY_TYPE_DSS),
                      "ssh-dss");
    ok &= CheckString(
        "type.ecdsa256",
        sutty::ssh::HostKeyTypeName(LIBSSH2_HOSTKEY_TYPE_ECDSA_256),
        "ecdsa-sha2-nistp256");
    ok &= CheckString(
        "type.ecdsa384",
        sutty::ssh::HostKeyTypeName(LIBSSH2_HOSTKEY_TYPE_ECDSA_384),
        "ecdsa-sha2-nistp384");
    ok &= CheckString(
        "type.ecdsa521",
        sutty::ssh::HostKeyTypeName(LIBSSH2_HOSTKEY_TYPE_ECDSA_521),
        "ecdsa-sha2-nistp521");
    ok &= CheckString(
        "type.ed25519",
        sutty::ssh::HostKeyTypeName(LIBSSH2_HOSTKEY_TYPE_ED25519),
        "ssh-ed25519");
    ok &= CheckString("type.unknown",
                      sutty::ssh::HostKeyTypeName(LIBSSH2_HOSTKEY_TYPE_UNKNOWN),
                      "unknown");
    ok &= CheckBool(
        "type.supported.rsa",
        sutty::ssh::IsSupportedHostKeyType(LIBSSH2_HOSTKEY_TYPE_RSA), true);
    ok &= CheckBool(
        "type.supported.dss",
        sutty::ssh::IsSupportedHostKeyType(LIBSSH2_HOSTKEY_TYPE_DSS), true);
    ok &= CheckBool(
        "type.supported.ecdsa256",
        sutty::ssh::IsSupportedHostKeyType(LIBSSH2_HOSTKEY_TYPE_ECDSA_256),
        true);
    ok &= CheckBool(
        "type.supported.ecdsa384",
        sutty::ssh::IsSupportedHostKeyType(LIBSSH2_HOSTKEY_TYPE_ECDSA_384),
        true);
    ok &= CheckBool(
        "type.supported.ecdsa521",
        sutty::ssh::IsSupportedHostKeyType(LIBSSH2_HOSTKEY_TYPE_ECDSA_521),
        true);
    ok &= CheckBool(
        "type.supported.ed25519",
        sutty::ssh::IsSupportedHostKeyType(LIBSSH2_HOSTKEY_TYPE_ED25519), true);
    ok &= CheckBool(
        "type.supported.unknown",
        sutty::ssh::IsSupportedHostKeyType(LIBSSH2_HOSTKEY_TYPE_UNKNOWN), false);
    ok &= CheckBool("type.supported.invalid",
                    sutty::ssh::IsSupportedHostKeyType(-1), false);
    ok &= CheckWide("status.match",
                    sutty::ssh::HostKeyTrustStatusName(
                        HostKeyTrustStatus::kMatch),
                    L"match");
    ok &= CheckWide("status.unknown",
                    sutty::ssh::HostKeyTrustStatusName(
                        HostKeyTrustStatus::kUnknown),
                    L"unknown");
    ok &= CheckWide("status.changed",
                    sutty::ssh::HostKeyTrustStatusName(
                        HostKeyTrustStatus::kChanged),
                    L"changed");
    return ok;
}

bool CheckConcurrentSameKey() {
    HostKeyTrustStore store;
    const std::string blob(32, 'S');
    const HostKeyInfo info = MakeInfo(L"same.test", 22, "ssh-ed25519", blob);
    constexpr int kThreads = 8;
    std::atomic<int> ready{0};
    std::atomic<bool> start{false};
    std::atomic<int> trusted{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int index = 0; index < kThreads; ++index) {
        threads.emplace_back([&store, &info, &ready, &start, &trusted] {
            WaitForStart(&ready, start);
            if (store.Trust(info)) {
                trusted.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads) {
        std::this_thread::yield();
    }
    start.store(true, std::memory_order_release);
    for (std::thread& thread : threads) {
        thread.join();
    }
    return CheckBool("concurrent.same.trusted", trusted.load() == kThreads,
                     true) &&
           CheckBool("concurrent.same.size", store.size() == 1, true) &&
           CheckBool("concurrent.same.match",
                     store.Check(info) == HostKeyTrustStatus::kMatch, true);
}

bool CheckConcurrentConflict() {
    HostKeyTrustStore store;
    constexpr int kThreads = 8;
    std::atomic<int> ready{0};
    std::atomic<bool> start{false};
    std::vector<unsigned char> results(kThreads, 0);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int index = 0; index < kThreads; ++index) {
        threads.emplace_back([&store, &ready, &start, &results, index] {
            WaitForStart(&ready, start);
            const std::string blob(32, static_cast<char>('A' + index));
            results[static_cast<std::size_t>(index)] =
                store.Trust(MakeInfo(L"race.test", 22, "ssh-ed25519", blob))
                    ? 1
                    : 0;
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads) {
        std::this_thread::yield();
    }
    start.store(true, std::memory_order_release);
    for (std::thread& thread : threads) {
        thread.join();
    }

    int inserted = 0;
    int winner = -1;
    for (int index = 0; index < kThreads; ++index) {
        if (results[static_cast<std::size_t>(index)] != 0) {
            ++inserted;
            winner = index;
        }
    }
    bool ok = CheckBool("concurrent.conflict.inserted", inserted == 1, true);
    ok &= CheckBool("concurrent.conflict.size", store.size() == 1, true);
    if (winner < 0) {
        return false;
    }
    const std::string winning_blob(32, static_cast<char>('A' + winner));
    ok &= CheckBool(
        "concurrent.conflict.winner",
        store.Check(MakeInfo(L"race.test", 22, "ssh-ed25519", winning_blob)) ==
            HostKeyTrustStatus::kMatch,
        true);
    for (int index = 0; index < kThreads; ++index) {
        if (index == winner) {
            continue;
        }
        const std::string losing_blob(32, static_cast<char>('A' + index));
        ok &= CheckBool(
            "concurrent.conflict.loser",
            store.Check(MakeInfo(L"race.test", 22, "ssh-ed25519", losing_blob)) ==
                HostKeyTrustStatus::kChanged,
            true);
    }
    return ok;
}

}  // namespace

int main() {
    const bool store_ok = CheckStoreContract();
    const bool fingerprint_ok = CheckFingerprintAndNames();
    const bool concurrency_ok =
        CheckConcurrentSameKey() && CheckConcurrentConflict();
    const bool ok = store_ok && fingerprint_ok && concurrency_ok;
    std::printf(
        "host_key_trust store=%d fingerprint=%d concurrency=%d exit=%d\n",
        store_ok ? 1 : 0, fingerprint_ok ? 1 : 0, concurrency_ok ? 1 : 0,
        ok ? 0 : 1);
    return ok ? 0 : 1;
}
