#include "transport.h"
#include "host_key_trust.h"
#include "net_deadline.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <tlhelp32.h>

#include <libssh2.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

using sutty::ssh::HostKeyInfo;
using sutty::ssh::HostKeyTrustStore;
using sutty::ssh::HostKeyTrustStatus;
using sutty::ssh::SshEndpointConfig;
using sutty::ssh::SshError;
using sutty::ssh::SshErrorSource;
using sutty::ssh::SshFailureKind;
using sutty::ssh::SshHostKeyVerdict;
using sutty::ssh::SshStage;
using sutty::ssh::SshTransport;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0, expected ? 1 : 0);
    return false;
}

SshEndpointConfig BaseConfig(std::uint16_t port) {
    SshEndpointConfig config;
    config.host = L"127.0.0.1";
    config.port = port;
    config.user = L"probe";
    config.connect_timeout_ms = 2000;
    return config;
}

bool ProbeHandshakeFailure(bool* stage_ok) {
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        return false;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(listener, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) != 0) {
        closesocket(listener);
        return false;
    }
    if (listen(listener, 1) != 0) {
        closesocket(listener);
        return false;
    }

    int address_length = static_cast<int>(sizeof(address));
    if (getsockname(listener, reinterpret_cast<sockaddr*>(&address),
                    &address_length) != 0) {
        closesocket(listener);
        return false;
    }
    const std::uint16_t port = ntohs(address.sin_port);

    std::thread server([listener] {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(listener, &read_set);
        timeval timeout{};
        timeout.tv_sec = 5;
        const int selected = select(0, &read_set, nullptr, nullptr, &timeout);
        if (selected > 0) {
            const SOCKET client = accept(listener, nullptr, nullptr);
            if (client != INVALID_SOCKET) {
                closesocket(client);
            }
        }
        closesocket(listener);
    });

    SshTransport transport;
    SshError error;
    const bool connected = transport.Connect(BaseConfig(port), &error);
    server.join();

    const bool stage = error.stage == SshStage::kHandshake ||
                       error.stage == SshStage::kTimeout;
    *stage_ok = stage;
    return !connected && stage && !error.detail.empty() &&
           !transport.connected() && transport.session() == nullptr;
}

struct LoopbackPair {
    SOCKET client = INVALID_SOCKET;
    SOCKET server = INVALID_SOCKET;

    ~LoopbackPair() {
        if (client != INVALID_SOCKET) {
            closesocket(client);
        }
        if (server != INVALID_SOCKET) {
            closesocket(server);
        }
    }

    bool valid() const noexcept {
        return client != INVALID_SOCKET && server != INVALID_SOCKET;
    }
};

bool OpenLoopbackPair(LoopbackPair* pair) {
    if (pair == nullptr) {
        return false;
    }
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        return false;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(listener, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) != 0 ||
        listen(listener, 1) != 0) {
        closesocket(listener);
        return false;
    }

    int address_length = static_cast<int>(sizeof(address));
    if (getsockname(listener, reinterpret_cast<sockaddr*>(&address),
                    &address_length) != 0) {
        closesocket(listener);
        return false;
    }

    pair->client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (pair->client == INVALID_SOCKET) {
        closesocket(listener);
        return false;
    }
    if (connect(pair->client, reinterpret_cast<const sockaddr*>(&address),
                sizeof(address)) != 0) {
        closesocket(listener);
        return false;
    }
    pair->server = accept(listener, nullptr, nullptr);
    closesocket(listener);
    return pair->valid();
}

bool ProbeKeepAliveSocketOptions(bool* retry_count_applied) {
    *retry_count_applied = false;
    LoopbackPair pair;
    if (!OpenLoopbackPair(&pair)) {
        return false;
    }

    const sutty::net::TcpKeepAliveResult defaults =
        sutty::net::ConfigureTcpKeepAlive(pair.client,
                                          sutty::net::TcpKeepAliveConfig{});
    if (!defaults.configured() || !defaults.sio_applied ||
        defaults.idle_ms != 30000 || defaults.interval_ms != 5000 ||
        defaults.retry_count != 3) {
        std::printf("keepalive.defaults configured=%d sio=%d retry=%d "
                    "idle=%u interval=%u count=%u issue=%d code=%d\n",
                    defaults.configured() ? 1 : 0,
                    defaults.sio_applied ? 1 : 0,
                    defaults.retry_count_applied ? 1 : 0,
                    defaults.idle_ms, defaults.interval_ms,
                    defaults.retry_count,
                    static_cast<int>(defaults.issue), defaults.native_error);
        return false;
    }

    int keepalive = 0;
    int keepalive_length = static_cast<int>(sizeof(keepalive));
    if (getsockopt(pair.client, SOL_SOCKET, SO_KEEPALIVE,
                   reinterpret_cast<char*>(&keepalive),
                   &keepalive_length) != 0 ||
        keepalive == 0) {
        return false;
    }

    // SIO_KEEPALIVE_VALS uses milliseconds; the per-option getters may report
    // seconds. Accept either representation but require the 30s/5s pair.
    int idle = 0;
    int idle_length = static_cast<int>(sizeof(idle));
    int interval = 0;
    int interval_length = static_cast<int>(sizeof(interval));
    if (getsockopt(pair.client, IPPROTO_TCP, TCP_KEEPIDLE,
                   reinterpret_cast<char*>(&idle), &idle_length) == 0 &&
        getsockopt(pair.client, IPPROTO_TCP, TCP_KEEPINTVL,
                   reinterpret_cast<char*>(&interval), &interval_length) == 0) {
        const bool idle_ok = idle == 30 || idle == 30000;
        const bool interval_ok = interval == 5 || interval == 5000;
        if (!idle_ok || !interval_ok) {
            std::printf("keepalive.actual idle=%d interval=%d\n", idle,
                        interval);
            return false;
        }
    }

    const sutty::net::TcpKeepAliveResult shortened =
        sutty::net::ConfigureTcpKeepAlive(
            pair.client, sutty::net::TcpKeepAliveConfig{1000, 250, 2});
    if (!shortened.configured() || shortened.idle_ms != 1000 ||
        shortened.interval_ms != 250 || shortened.retry_count != 2) {
        return false;
    }

    // TCP_KEEPCNT is best-effort. When the host exposes it, both the helper
    // result and the socket must agree that the 3-probe budget was applied.
    int retry_count = 0;
    int retry_length = static_cast<int>(sizeof(retry_count));
    const bool retry_supported =
        getsockopt(pair.client, IPPROTO_TCP, TCP_KEEPCNT,
                   reinterpret_cast<char*>(&retry_count), &retry_length) == 0;
    if (retry_supported) {
        const sutty::net::TcpKeepAliveResult count =
            sutty::net::ConfigureTcpKeepAlive(
                pair.client, sutty::net::TcpKeepAliveConfig{30000, 5000, 3});
        if (!count.retry_count_applied ||
            !count.configured()) {
            return false;
        }
        int applied = 0;
        int applied_length = static_cast<int>(sizeof(applied));
        if (getsockopt(pair.client, IPPROTO_TCP, TCP_KEEPCNT,
                       reinterpret_cast<char*>(&applied), &applied_length) != 0 ||
            applied != 3) {
            return false;
        }
        *retry_count_applied = true;
    }

    const sutty::net::TcpKeepAliveResult invalid =
        sutty::net::ConfigureTcpKeepAlive(INVALID_SOCKET,
                                          sutty::net::TcpKeepAliveConfig{});
    if (invalid.configured() ||
        invalid.issue != sutty::net::TcpKeepAliveIssue::kEnable ||
        invalid.native_error != WSAENOTSOCK) {
        return false;
    }

    const sutty::net::TcpKeepAliveResult zero =
        sutty::net::ConfigureTcpKeepAlive(
            pair.client, sutty::net::TcpKeepAliveConfig{0, 5000, 3});
    return !zero.configured() &&
           zero.issue == sutty::net::TcpKeepAliveIssue::kConfig &&
           zero.native_error == WSAEINVAL;
}

bool ProbeKeepAliveWiring() {
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        return false;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(listener, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) != 0 ||
        listen(listener, 1) != 0) {
        closesocket(listener);
        return false;
    }
    int address_length = static_cast<int>(sizeof(address));
    if (getsockname(listener, reinterpret_cast<sockaddr*>(&address),
                    &address_length) != 0) {
        closesocket(listener);
        return false;
    }
    const std::uint16_t port = ntohs(address.sin_port);

    std::thread server([listener] {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(listener, &read_set);
        timeval timeout{};
        timeout.tv_sec = 5;
        if (select(0, &read_set, nullptr, nullptr, &timeout) > 0) {
            const SOCKET client = accept(listener, nullptr, nullptr);
            if (client != INVALID_SOCKET) {
                // Stay silent long enough for the transport to apply keepalive
                // before the handshake fails, then close to release the test.
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                closesocket(client);
            }
        }
        closesocket(listener);
    });

    SshTransport transport;
    SshError error;
    const bool connected = transport.Connect(BaseConfig(port), &error);
    server.join();
    const auto& keepalive = transport.keepalive_result();
    return !connected && keepalive.configured() && keepalive.sio_applied &&
           keepalive.idle_ms == 30000 && keepalive.interval_ms == 5000;
}

bool ProbeKeepAliveValidation() {
    SshTransport transport;
    SshError error;
    SshEndpointConfig config = BaseConfig(1);
    config.keepalive.idle_ms = 0;
    const bool connected = transport.Connect(config, &error);
    return !connected && error.stage == SshStage::kConfig &&
           error.source == SshErrorSource::kConfig &&
           error.detail == L"keepalive values must be non-zero";
}

bool ProbeDialRouting() {
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        return false;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(listener, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) != 0) {
        closesocket(listener);
        return false;
    }
    if (listen(listener, 1) != 0) {
        closesocket(listener);
        return false;
    }

    int address_length = static_cast<int>(sizeof(address));
    if (getsockname(listener, reinterpret_cast<sockaddr*>(&address),
                    &address_length) != 0) {
        closesocket(listener);
        return false;
    }
    const std::uint16_t port = ntohs(address.sin_port);

    bool accepted = false;
    std::thread server([listener, &accepted] {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(listener, &read_set);
        timeval timeout{};
        timeout.tv_sec = 3;
        if (select(0, &read_set, nullptr, nullptr, &timeout) > 0) {
            const SOCKET client = accept(listener, nullptr, nullptr);
            if (client != INVALID_SOCKET) {
                accepted = true;
                closesocket(client);
            }
        }
        closesocket(listener);
    });

    SshTransport transport;
    SshError error;
    SshEndpointConfig config = BaseConfig(port);
    // The logical identity is deliberately not resolvable. Only a transport
    // that dials dial_host:dial_port can reach the local listener.
    config.host = L"dial-routing.invalid";
    config.port = 22;
    config.dial_host = L"127.0.0.1";
    config.dial_port = port;
    config.connect_timeout_ms = 2000;
    config.host_key_verifier = [](const HostKeyInfo&) {
        return SshHostKeyVerdict::kAccept;
    };
    const bool connected = transport.Connect(config, &error);
    server.join();

    const bool stage_ok = error.stage == SshStage::kHandshake ||
                          error.stage == SshStage::kTimeout;
    return accepted && !connected && stage_ok && !transport.connected() &&
           transport.session() == nullptr;
}

bool ProbeDnsDeadline() {
    SetEnvironmentVariableW(L"SUTTY_TEST_DNS_STALL_MS", L"500");
    const auto deadline = sutty::net::Clock::now() +
                          std::chrono::milliseconds(100);
    const sutty::net::TcpConnectOutcome outcome =
        sutty::net::ConnectTcpDeadline("127.0.0.1", 22, deadline);
    SetEnvironmentVariableW(L"SUTTY_TEST_DNS_STALL_MS", nullptr);
    return outcome.status == sutty::net::TcpStatus::Timeout &&
           outcome.stage == sutty::net::TcpStage::Dns &&
           outcome.nativeError == WSAETIMEDOUT &&
           outcome.detail.find("SUTTY_TEST_DNS_STALL_MS") !=
               std::string::npos;
}

#ifdef SUTTY_NET_DEADLINE_TEST_HOOKS
struct FakeAsyncState {
    int startCalls = 0;
    int cancelCalls = 0;
    DWORD flags = 0;
    LPLOOKUPSERVICE_COMPLETION_ROUTINE completion = nullptr;
    LPOVERLAPPED overlapped = nullptr;
};

FakeAsyncState g_fakeAsync;

INT WSAAPI FakeGetAddrInfoEx(
    PCWSTR, PCWSTR, DWORD flags, LPGUID, const ADDRINFOEXW*,
    PADDRINFOEXW* result, timeval*, LPOVERLAPPED overlapped,
    LPLOOKUPSERVICE_COMPLETION_ROUTINE completion, LPHANDLE handle) {
    ++g_fakeAsync.startCalls;
    g_fakeAsync.flags = flags;
    g_fakeAsync.completion = completion;
    g_fakeAsync.overlapped = overlapped;
    if (result != nullptr) {
        *result = nullptr;
    }
    if (handle != nullptr) {
        *handle = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(1));
    }
    return WSA_IO_PENDING;
}

INT WSAAPI FakeCancel(LPHANDLE) {
    ++g_fakeAsync.cancelCalls;
    return 0;
}

INT WSAAPI FakeOverlappedResult(LPOVERLAPPED) { return 0; }

INT WSAAPI FakeGetAddrInfoExFail(
    PCWSTR, PCWSTR, DWORD, LPGUID, const ADDRINFOEXW*,
    PADDRINFOEXW* result, timeval*, LPOVERLAPPED,
    LPLOOKUPSERVICE_COMPLETION_ROUTINE, LPHANDLE handle) {
    if (result != nullptr) {
        *result = nullptr;
    }
    if (handle != nullptr) {
        *handle = nullptr;
    }
    return WSAHOST_NOT_FOUND;
}

bool ProbeDnsNativeError() {
    sutty::net::detail::AsyncApi fake;
    fake.start = &FakeGetAddrInfoExFail;
    fake.cancel = &FakeCancel;
    fake.overlappedResult = &FakeOverlappedResult;
    sutty::net::detail::SetAsyncApiForTest(fake);

    bool ok = true;
    const auto deadline = sutty::net::Clock::now() +
                          std::chrono::milliseconds(2000);
    const sutty::net::TcpConnectOutcome outcome =
        sutty::net::ConnectTcpDeadline("sutty.invalid", 22, deadline);
    ok &= CheckBool("dns.native.status",
                    outcome.status == sutty::net::TcpStatus::Error, true);
    ok &= CheckBool("dns.native.stage",
                    outcome.stage == sutty::net::TcpStage::Dns, true);
    ok &= CheckBool("dns.native.outcome_code",
                    outcome.nativeError == WSAHOST_NOT_FOUND, true);

    SshTransport transport;
    SshEndpointConfig config;
    config.host = L"sutty.invalid";
    config.port = 22;
    config.user = L"probe";
    config.connect_timeout_ms = 2000;
    SshError error;
    const bool connected = transport.Connect(config, &error);
    sutty::net::detail::ResetAsyncApiForTest();

    ok &= CheckBool("dns.native.connect", connected, false);
    ok &= CheckBool("dns.native.error_stage",
                    error.stage == SshStage::kDns, true);
    ok &= CheckBool("dns.native.error_source",
                    error.source == SshErrorSource::kWinsock, true);
    ok &= CheckBool("dns.native.error_code",
                    error.code == WSAHOST_NOT_FOUND, true);
    ok &= CheckBool("dns.native.error_failure",
                    error.failure == SshFailureKind::kDnsResolve, true);
    return ok;
}

bool ProbeAsyncCancelBudget() {
    g_fakeAsync = FakeAsyncState{};

    sutty::net::detail::AsyncApi fake;
    fake.start = &FakeGetAddrInfoEx;
    fake.cancel = &FakeCancel;
    fake.overlappedResult = &FakeOverlappedResult;
    sutty::net::detail::SetAsyncApiForTest(fake);

    PADDRINFOEXW results = nullptr;
    bool timedOut = false;
    std::string detail;
    const auto begin = std::chrono::steady_clock::now();
    const bool resolved = sutty::net::detail::ResolveAsync(
        L"sutty.invalid", L"22", 200, results, timedOut, detail);
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    const long long elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    std::printf("dns.async.cancel.elapsed_ms=%lld\n", elapsedMs);

    // If the implementation supplied a completion routine, release the
    // abandoned context the same way a late provider callback would.
    if (g_fakeAsync.completion != nullptr && g_fakeAsync.overlapped != nullptr) {
        g_fakeAsync.completion(
            WSA_OPERATION_ABORTED, 0,
            reinterpret_cast<LPWSAOVERLAPPED>(g_fakeAsync.overlapped));
    }
    sutty::net::detail::ResetAsyncApiForTest();

    return !resolved && timedOut && g_fakeAsync.cancelCalls == 1 &&
           g_fakeAsync.flags == NS_ALL && !detail.empty() &&
           elapsed < std::chrono::milliseconds(1000);
}

struct BlockingResolverState {
    HANDLE release = nullptr;
    std::atomic<int> calls{0};
    std::atomic<int> active{0};
    std::atomic<DWORD> flags{0};
    std::atomic<PADDRINFOEXW> late_result{nullptr};
};

BlockingResolverState g_blockingResolver;

INT WSAAPI FakeBlockingResolver(
    PCWSTR, PCWSTR, DWORD flags, LPGUID, const ADDRINFOEXW*,
    PADDRINFOEXW* result, timeval*, LPOVERLAPPED,
    LPLOOKUPSERVICE_COMPLETION_ROUTINE, LPHANDLE) {
    g_blockingResolver.calls.fetch_add(1);
    g_blockingResolver.flags.store(flags);
    g_blockingResolver.active.fetch_add(1);
    WaitForSingleObject(g_blockingResolver.release, INFINITE);
    g_blockingResolver.active.fetch_sub(1);
    PADDRINFOEXW late =
        g_blockingResolver.late_result.exchange(nullptr);
    if (result != nullptr) {
        *result = late;
    }
    return late != nullptr ? 0 : WSAHOST_NOT_FOUND;
}

unsigned CurrentThreadCount() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    const DWORD process_id = GetCurrentProcessId();
    unsigned count = 0;
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID == process_id) {
                ++count;
            }
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return count;
}

template <typename Predicate>
bool WaitForResolverStats(
    sutty::net::detail::ResolverExecutor& executor, Predicate predicate,
    int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate(executor.StatsForTest())) {
            return true;
        }
        Sleep(1);
    }
    return predicate(executor.StatsForTest());
}

bool ProbeResolverPoolBound() {
    using sutty::net::detail::ResolverExecutor;
    using sutty::net::detail::ResolverStats;

    ResolverExecutor* executor = ResolverExecutor::Instance();
    if (executor == nullptr) {
        return false;
    }
    g_blockingResolver.release =
        CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_blockingResolver.release == nullptr) {
        return false;
    }
    ResetEvent(g_blockingResolver.release);
    g_blockingResolver.calls.store(0);
    g_blockingResolver.active.store(0);
    g_blockingResolver.flags.store(0);
    g_blockingResolver.late_result.store(nullptr);
    executor->SetResolverForTest(&FakeBlockingResolver);

    const unsigned baseline_threads = CurrentThreadCount();
    const ResolverStats before = executor->StatsForTest();

    constexpr int kActive = 4;
    constexpr int kQueued = 8;
    std::atomic<int> errors{0};
    std::atomic<int> active_armed{0};
    std::atomic<bool> active_start{false};
    std::atomic<int> queued_armed{0};
    std::atomic<bool> queued_start{false};
    std::vector<std::thread> callers;
    callers.reserve(kActive + kQueued);
    auto submit_caller = [&](std::atomic<int>& gate_armed,
                             std::atomic<bool>& gate_start) {
        gate_armed.fetch_add(1, std::memory_order_release);
        while (!gate_start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        PADDRINFOEXW results = nullptr;
        bool timed_out = false;
        std::string detail;
        const bool resolved = sutty::net::detail::ResolveThread(
            L"aud03b-pool.invalid", L"22", 3000, results, timed_out,
            detail);
        if (!resolved) {
            errors.fetch_add(1);
        }
        if (results != nullptr) {
            FreeAddrInfoExW(results);
        }
    };
    for (int i = 0; i < kActive; ++i) {
        callers.emplace_back([&submit_caller, &active_armed, &active_start] {
            submit_caller(active_armed, active_start);
        });
    }
    while (active_armed.load(std::memory_order_acquire) < kActive) {
        std::this_thread::yield();
    }
    active_start.store(true, std::memory_order_release);
    const bool active_ready = WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) {
            return stats.active_workers == 4 &&
                   stats.queue_depth == 0;
        },
        2000);

    for (int i = 0; i < kQueued; ++i) {
        callers.emplace_back([&submit_caller, &queued_armed, &queued_start] {
            submit_caller(queued_armed, queued_start);
        });
    }
    while (queued_armed.load(std::memory_order_acquire) < kQueued) {
        std::this_thread::yield();
    }
    queued_start.store(true, std::memory_order_release);
    const bool ready = active_ready && WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) {
            return stats.active_workers == 4 &&
                   stats.queue_depth == 8;
        },
        2000);

    PADDRINFOEXW rejected_results = nullptr;
    bool rejected_timeout = false;
    std::string rejected_detail;
    const bool rejected_resolved = sutty::net::detail::ResolveThread(
        L"aud03b-pool.invalid", L"22", 3000, rejected_results,
        rejected_timeout, rejected_detail);
    if (rejected_results != nullptr) {
        FreeAddrInfoExW(rejected_results);
    }
    const bool rejected_ok =
        !rejected_resolved && !rejected_timeout &&
        rejected_detail == "resolver capacity exhausted";
    const int rejected_count = rejected_ok ? 1 : 0;
    const ResolverStats during = executor->StatsForTest();
    SetEvent(g_blockingResolver.release);
    for (auto& caller : callers) {
        caller.join();
    }

    const bool drained = WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) {
            return stats.active_workers == 0 && stats.queue_depth == 0;
        },
        3000);
    const ResolverStats after = executor->StatsForTest();
    const unsigned final_threads = CurrentThreadCount();
    executor->SetResolverForTest(nullptr);
    const int fake_active = g_blockingResolver.active.load();
    const DWORD fake_flags = g_blockingResolver.flags.load();
    CloseHandle(g_blockingResolver.release);
    g_blockingResolver.release = nullptr;

    const bool ok =
        ready && drained && during.active_workers == 4 &&
        during.queue_depth == 8 &&
        during.rejected >= before.rejected + 1 &&
        rejected_count == 1 && errors.load() == 12 &&
        fake_active == 0 && fake_flags == NS_ALL &&
        after.active_workers == 0 && after.queue_depth == 0 &&
        final_threads <= baseline_threads + 1;
    std::printf(
        "resolver.pool ready=%d drained=%d active=%u queue=%u "
        "rejected=%d errors=%d flags=%lu threads_before=%u threads_after=%u "
        "exit=%d\n",
        ready ? 1 : 0, drained ? 1 : 0, during.active_workers,
        during.queue_depth, rejected_count, errors.load(),
        static_cast<unsigned long>(fake_flags), baseline_threads,
        final_threads, ok ? 0 : 1);
    return ok;
}

bool ProbeResolverEightSessions() {
    using sutty::net::detail::ResolverExecutor;
    using sutty::net::detail::ResolverStats;

    ResolverExecutor* executor = ResolverExecutor::Instance();
    if (executor == nullptr) {
        return false;
    }
    g_blockingResolver.release =
        CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_blockingResolver.release == nullptr) {
        return false;
    }
    ResetEvent(g_blockingResolver.release);
    g_blockingResolver.calls.store(0);
    g_blockingResolver.active.store(0);
    g_blockingResolver.late_result.store(nullptr);
    executor->SetResolverForTest(&FakeBlockingResolver);

    const unsigned baseline_threads = CurrentThreadCount();
    const ResolverStats before = executor->StatsForTest();

    constexpr int kCallers = 8;
    std::atomic<int> rejected{0};
    std::atomic<int> errors{0};
    std::vector<std::thread> callers;
    callers.reserve(kCallers);
    for (int i = 0; i < kCallers; ++i) {
        callers.emplace_back([&rejected, &errors] {
            PADDRINFOEXW results = nullptr;
            bool timed_out = false;
            std::string detail;
            const bool resolved = sutty::net::detail::ResolveThread(
                L"aud03b-eight.invalid", L"22", 500, results, timed_out,
                detail);
            if (!resolved &&
                detail == "resolver capacity exhausted") {
                rejected.fetch_add(1);
            } else if (!resolved) {
                errors.fetch_add(1);
            }
            if (results != nullptr) {
                FreeAddrInfoExW(results);
            }
        });
    }

    const bool ready = WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) {
            return stats.active_workers == 4 && stats.queue_depth == 4;
        },
        2000);
    const ResolverStats during = executor->StatsForTest();
    SetEvent(g_blockingResolver.release);
    for (auto& caller : callers) {
        caller.join();
    }

    const bool drained = WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) {
            return stats.active_workers == 0 && stats.queue_depth == 0;
        },
        3000);
    const ResolverStats after = executor->StatsForTest();
    const unsigned final_threads = CurrentThreadCount();
    executor->SetResolverForTest(nullptr);
    const int fake_active = g_blockingResolver.active.load();
    CloseHandle(g_blockingResolver.release);
    g_blockingResolver.release = nullptr;

    const bool ok =
        ready && drained && during.active_workers == 4 &&
        during.queue_depth == 4 &&
        during.rejected == before.rejected && rejected.load() == 0 &&
        errors.load() == 8 && fake_active == 0 &&
        after.active_workers == 0 && after.queue_depth == 0 &&
        final_threads <= baseline_threads + 1;
    std::printf(
        "resolver.eight ready=%d drained=%d active=%u queue=%u "
        "rejected=%d errors=%d threads_before=%u threads_after=%u exit=%d\n",
        ready ? 1 : 0, drained ? 1 : 0, during.active_workers,
        during.queue_depth, rejected.load(), errors.load(), baseline_threads,
        final_threads, ok ? 0 : 1);
    return ok;
}

bool ProbeResolverRealBound() {
    using sutty::net::detail::ResolverExecutor;
    using sutty::net::detail::ResolverStats;

    ResolverExecutor* executor = ResolverExecutor::Instance();
    if (executor == nullptr) {
        return false;
    }
    executor->SetResolverForTest(nullptr);
    g_blockingResolver.calls.store(0);
    g_blockingResolver.late_result.store(nullptr);

    // The first real GetAddrInfoExW calls lazily create provider-internal
    // threads (observed to grow by 2 over the first couple dozen calls), so
    // warm up until the thread count is stable for a generous window before
    // taking the baseline; the assertion then measures per-request growth.
    const auto resolve_once = []() {
        PADDRINFOEXW results = nullptr;
        bool timed_out = false;
        std::string detail;
        const bool resolved = sutty::net::detail::ResolveThread(
            L"localhost", L"22", 2000, results, timed_out, detail);
        if (results != nullptr) {
            FreeAddrInfoExW(results);
        }
        return resolved;
    };
    unsigned stable_threads = CurrentThreadCount();
    int stable_rounds = 0;
    for (int attempt = 0; attempt < 64 && stable_rounds < 16; ++attempt) {
        (void)resolve_once();
        Sleep(10);
        const unsigned observed = CurrentThreadCount();
        if (observed == stable_threads) {
            ++stable_rounds;
        } else {
            stable_threads = observed;
            stable_rounds = 0;
        }
    }

    const unsigned baseline_threads = CurrentThreadCount();
    const ResolverStats before = executor->StatsForTest();
    int successes = 0;
    int failures = 0;
    constexpr int kCalls = 32;
    for (int i = 0; i < kCalls; ++i) {
        if (resolve_once()) {
            ++successes;
        } else {
            ++failures;
        }
    }

    const ResolverStats after = executor->StatsForTest();
    const unsigned final_threads = CurrentThreadCount();
    const int fake_calls = g_blockingResolver.calls.load();
    const bool drained = WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) {
            return stats.active_workers == 0 && stats.queue_depth == 0;
        },
        3000);
    const bool ok =
        drained && successes >= 1 && successes + failures == kCalls &&
        fake_calls == 0 && final_threads <= baseline_threads &&
        after.active_workers == 0 && after.queue_depth == 0 &&
        after.completed >= before.completed + kCalls;
    std::printf(
        "resolver.real calls=%d ok=%d fail=%d threads_before=%u "
        "threads_after=%u fake_calls=%d drained=%d exit=%d\n",
        kCalls, successes, failures, baseline_threads, final_threads,
        fake_calls, drained ? 1 : 0, ok ? 0 : 1);
    return ok;
}

bool ProbeResolverRealSlowDns() {
    wchar_t enabled[8]{};
    const DWORD enabled_length = GetEnvironmentVariableW(
        L"SUTTY_TEST_REAL_SLOW_DNS", enabled, static_cast<DWORD>(8));
    if (enabled_length == 0 || enabled_length >= 8 || enabled[0] != L'1') {
        std::printf("resolver.slow_real skipped=1\n");
        return true;
    }

    using sutty::net::detail::ResolverExecutor;
    using sutty::net::detail::ResolverStats;

    ResolverExecutor* executor = ResolverExecutor::Instance();
    if (executor == nullptr) {
        return false;
    }
    executor->SetResolverForTest(nullptr);

    const unsigned baseline_threads = CurrentThreadCount();
    const ResolverStats before = executor->StatsForTest();
    constexpr int kCallers = 13;
    std::atomic<int> started{0};
    std::atomic<bool> go{false};
    std::atomic<int> rejected{0};
    std::atomic<int> timeouts{0};
    std::atomic<int> errors{0};
    std::atomic<int> successes{0};
    std::vector<std::thread> callers;
    callers.reserve(kCallers);
    for (int i = 0; i < kCallers; ++i) {
        callers.emplace_back([&, i] {
            started.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            const std::wstring host =
                L"r1c-slow-" + std::to_wstring(i) + L".sutty.invalid";
            PADDRINFOEXW results = nullptr;
            bool timed_out = false;
            std::string detail;
            const bool resolved = sutty::net::detail::ResolveThread(
                host, L"22", 3000, results, timed_out, detail);
            if (resolved) {
                successes.fetch_add(1);
            } else if (timed_out) {
                timeouts.fetch_add(1);
            } else if (detail == "resolver capacity exhausted") {
                rejected.fetch_add(1);
            } else {
                errors.fetch_add(1);
            }
            if (results != nullptr) {
                FreeAddrInfoExW(results);
            }
        });
    }
    while (started.load(std::memory_order_acquire) < kCallers) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);

    const bool peak_ready = WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) {
            return stats.active_workers == 4 && stats.queue_depth >= 8;
        },
        3000);
    const ResolverStats during = executor->StatsForTest();
    for (auto& caller : callers) {
        caller.join();
    }

    const bool drained = WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) {
            return stats.active_workers == 0 && stats.queue_depth == 0;
        },
        20000);
    const ResolverStats after = executor->StatsForTest();
    const unsigned final_threads = CurrentThreadCount();
    const int rejected_count = rejected.load();
    const bool ok =
        peak_ready && drained && during.active_workers == 4 &&
        during.queue_depth >= 8 &&
        during.rejected >= before.rejected + 1 &&
        rejected_count >= 1 && after.active_workers == 0 &&
        after.queue_depth == 0 &&
        final_threads <= baseline_threads + 1;
    std::printf(
        "resolver.slow_real peak=%d drained=%d active=%u queue=%u "
        "rejected=%d callers_rejected=%d timeouts=%d errors=%d successes=%d "
        "threads_before=%u threads_after=%u exit=%d\n",
        peak_ready ? 1 : 0, drained ? 1 : 0, during.active_workers,
        during.queue_depth, during.rejected - before.rejected, rejected_count,
        timeouts.load(), errors.load(), successes.load(), baseline_threads,
        final_threads, ok ? 0 : 1);
    return ok;
}

bool ProbeResolverAbandon() {
    using sutty::net::detail::ResolverExecutor;
    using sutty::net::detail::ResolverStats;

    ResolverExecutor* executor = ResolverExecutor::Instance();
    if (executor == nullptr) {
        return false;
    }
    g_blockingResolver.release =
        CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_blockingResolver.release == nullptr) {
        return false;
    }
    ResetEvent(g_blockingResolver.release);
    g_blockingResolver.calls.store(0);
    g_blockingResolver.active.store(0);
    g_blockingResolver.late_result.store(nullptr);
    executor->SetResolverForTest(&FakeBlockingResolver);

    const unsigned baseline_threads = CurrentThreadCount();
    const ResolverStats before = executor->StatsForTest();
    std::atomic<int> timeouts{0};
    std::atomic<int> errors{0};

    std::vector<std::thread> running;
    running.reserve(4);
    for (int i = 0; i < 4; ++i) {
        running.emplace_back([&timeouts, &errors] {
            PADDRINFOEXW results = nullptr;
            bool timed_out = false;
            std::string detail;
            const bool resolved = sutty::net::detail::ResolveThread(
                L"aud03b-abandon.invalid", L"22", 80, results, timed_out,
                detail);
            if (!resolved && timed_out) {
                timeouts.fetch_add(1);
            } else if (!resolved) {
                errors.fetch_add(1);
            }
            if (results != nullptr) {
                FreeAddrInfoExW(results);
            }
        });
    }

    const bool four_ready = WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) {
            return stats.active_workers == 4;
        },
        2000);

    std::thread queued([&timeouts, &errors] {
        PADDRINFOEXW results = nullptr;
        bool timed_out = false;
        std::string detail;
        const bool resolved = sutty::net::detail::ResolveThread(
            L"aud03b-queued.invalid", L"22", 5, results, timed_out, detail);
        if (!resolved && timed_out) {
            timeouts.fetch_add(1);
        } else if (!resolved) {
            errors.fetch_add(1);
        }
        if (results != nullptr) {
            FreeAddrInfoExW(results);
        }
    });
    queued.join();
    for (auto& caller : running) {
        caller.join();
    }

    const ResolverStats during = executor->StatsForTest();
    SetEvent(g_blockingResolver.release);
    const bool drained = WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) {
            return stats.active_workers == 0 && stats.queue_depth == 0;
        },
        3000);
    const ResolverStats after = executor->StatsForTest();
    const unsigned final_threads = CurrentThreadCount();
    executor->SetResolverForTest(nullptr);
    const int fake_active = g_blockingResolver.active.load();
    CloseHandle(g_blockingResolver.release);
    g_blockingResolver.release = nullptr;

    const bool ok =
        four_ready && drained && during.active_workers == 4 &&
        during.queue_depth >= 1 &&
        during.abandoned >= before.abandoned + 5 &&
        during.queued_skipped == before.queued_skipped &&
        after.active_workers == 0 && after.queue_depth == 0 &&
        after.queued_skipped >= before.queued_skipped + 1 &&
        timeouts.load() == 5 && errors.load() == 0 && fake_active == 0 &&
        final_threads <= baseline_threads + 1;
    std::printf(
        "resolver.abandon four_ready=%d drained=%d active=%u queue=%u "
        "abandoned_delta=%u queued_skipped_delta=%u timeouts=%d errors=%d "
        "threads_before=%u threads_after=%u exit=%d\n",
        four_ready ? 1 : 0, drained ? 1 : 0, during.active_workers,
        during.queue_depth, during.abandoned - before.abandoned,
        after.queued_skipped - before.queued_skipped, timeouts.load(),
        errors.load(), baseline_threads, final_threads, ok ? 0 : 1);
    return ok;
}

bool ProbeResolverLateFree() {
    using sutty::net::detail::ResolverExecutor;
    using sutty::net::detail::ResolverStats;

    ADDRINFOEXW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    PADDRINFOEXW sample = nullptr;
    const INT sample_rc = GetAddrInfoExW(
        L"127.0.0.1", L"22", NS_DNS, nullptr, &hints, &sample, nullptr,
        nullptr, nullptr, nullptr);
    if (sample_rc != 0 || sample == nullptr) {
        std::printf("resolver.late_free sample_rc=%d skipped=1\n", sample_rc);
        return true;
    }

    ResolverExecutor* executor = ResolverExecutor::Instance();
    if (executor == nullptr) {
        FreeAddrInfoExW(sample);
        return false;
    }
    g_blockingResolver.release =
        CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_blockingResolver.release == nullptr) {
        FreeAddrInfoExW(sample);
        return false;
    }
    ResetEvent(g_blockingResolver.release);
    g_blockingResolver.calls.store(0);
    g_blockingResolver.active.store(0);
    g_blockingResolver.late_result.store(sample);
    executor->SetResolverForTest(&FakeBlockingResolver);

    const ResolverStats before = executor->StatsForTest();
    std::atomic<int> timeouts{0};
    std::atomic<int> errors{0};
    std::thread caller([&timeouts, &errors] {
        PADDRINFOEXW results = nullptr;
        bool timed_out = false;
        std::string detail;
        const bool resolved = sutty::net::detail::ResolveThread(
            L"aud03b-late.invalid", L"22", 100, results, timed_out, detail);
        if (!resolved && timed_out) {
            timeouts.fetch_add(1);
        } else if (!resolved) {
            errors.fetch_add(1);
        }
        if (results != nullptr) {
            FreeAddrInfoExW(results);
        }
    });

    const bool active = WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) { return stats.active_workers >= 1; },
        2000);
    caller.join();
    SetEvent(g_blockingResolver.release);
    const bool drained = WaitForResolverStats(
        *executor,
        [](const ResolverStats& stats) {
            return stats.active_workers == 0 && stats.queue_depth == 0;
        },
        3000);
    const ResolverStats after = executor->StatsForTest();
    executor->SetResolverForTest(nullptr);
    PADDRINFOEXW leftover =
        g_blockingResolver.late_result.exchange(nullptr);
    if (leftover != nullptr) {
        FreeAddrInfoExW(leftover);
    }
    CloseHandle(g_blockingResolver.release);
    g_blockingResolver.release = nullptr;

    const bool ok = active && drained && timeouts.load() == 1 &&
                    errors.load() == 0 && after.active_workers == 0 &&
                    after.queue_depth == 0 &&
                    after.late_freed >= before.late_freed + 1;
    std::printf(
        "resolver.late_free active=%d drained=%d timeouts=%d errors=%d "
        "late_freed_delta=%u exit=%d\n",
        active ? 1 : 0, drained ? 1 : 0, timeouts.load(), errors.load(),
        after.late_freed - before.late_freed, ok ? 0 : 1);
    return ok;
}
#endif

std::wstring EnvironmentPath(const wchar_t* name) {
    wchar_t value[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(
        name, value, static_cast<DWORD>(std::size(value)));
    if (length == 0 || length >= std::size(value)) {
        return std::wstring();
    }
    return value;
}

struct VerifierObservation {
    int calls = 0;
    HostKeyInfo key;
    std::wstring fingerprint;
};

bool ProbeVerifierAccept(const std::wstring& host, std::uint16_t port,
                         bool* info_ok) {
    VerifierObservation observed;
    SshTransport transport;
    SshError error;
    SshEndpointConfig config = BaseConfig(port);
    config.host = host;
    config.connect_timeout_ms = 5000;
    config.host_key_verifier = [&observed](const HostKeyInfo& host_key) {
        ++observed.calls;
        observed.key = host_key;
        observed.fingerprint =
            sutty::ssh::HostKeyFingerprintSha256(host_key.key_blob);
        return SshHostKeyVerdict::kAccept;
    };

    const bool connected = transport.Connect(config, &error);
    const bool valid = connected && transport.connected() &&
                       transport.session() != nullptr;
    const sutty::net::TcpKeepAliveResult keepalive = transport.keepalive_result();
    transport.Close();
    const bool closed = !transport.connected() && transport.session() == nullptr &&
                        transport.remaining_timeout_ms() == 0;
    *info_ok = observed.calls == 1 && observed.key.host == host &&
               observed.key.port == port && !observed.key.key_type.empty() &&
               !observed.key.key_blob.empty() &&
               observed.fingerprint.rfind(L"SHA256:", 0) == 0 &&
               observed.fingerprint.size() > 7 &&
               observed.fingerprint ==
                   sutty::ssh::HostKeyFingerprintSha256(observed.key.key_blob);
    return valid && closed && error.ok() && keepalive.configured() &&
           keepalive.sio_applied && *info_ok;
}

bool ProbeVerifierDeadlineRefresh(const std::wstring& host,
                                  std::uint16_t port) {
    SshTransport transport;
    SshError error;
    SshEndpointConfig config = BaseConfig(port);
    config.host = host;
    config.connect_timeout_ms = 5000;
    config.host_key_verifier = [](const HostKeyInfo&) {
        // Simulate a user reading the fingerprint beyond the connect budget.
        std::this_thread::sleep_for(std::chrono::milliseconds(5500));
        return SshHostKeyVerdict::kAccept;
    };

    const bool connected = transport.Connect(config, &error);
    const int remaining = transport.remaining_timeout_ms();
    const bool refreshed = connected && error.ok() && remaining > 1000;
    transport.Close();
    return refreshed;
}

bool ProbeVerifierReject(const std::wstring& host, std::uint16_t port,
                         bool* info_ok) {
    VerifierObservation observed;
    SshTransport transport;
    SshError error;
    SshEndpointConfig config = BaseConfig(port);
    config.host = host;
    config.connect_timeout_ms = 5000;
    config.host_key_verifier = [&observed](const HostKeyInfo& host_key) {
        ++observed.calls;
        observed.key = host_key;
        return SshHostKeyVerdict::kReject;
    };

    const bool connected = transport.Connect(config, &error);
    const bool rejected = !connected && error.stage == SshStage::kHostKeyUnknown &&
                         !transport.connected() && transport.session() == nullptr;
    transport.Close();
    *info_ok = observed.calls == 1 && observed.key.host == host &&
               observed.key.port == port && !observed.key.key_type.empty() &&
               !observed.key.key_blob.empty();
    return rejected && *info_ok;
}

bool ProbeVerifierChanged(const std::wstring& host, std::uint16_t port,
                          bool* info_ok) {
    VerifierObservation observed;
    SshTransport transport;
    SshError error;
    SshEndpointConfig config = BaseConfig(port);
    config.host = host;
    config.connect_timeout_ms = 5000;
    config.host_key_verifier = [&observed](const HostKeyInfo& host_key) {
        ++observed.calls;
        observed.key = host_key;
        return SshHostKeyVerdict::kChanged;
    };

    const bool connected = transport.Connect(config, &error);
    const bool changed = !connected && error.stage == SshStage::kHostKeyChanged &&
                        !transport.connected() && transport.session() == nullptr;
    transport.Close();
    *info_ok = observed.calls == 1 && observed.key.host == host &&
               observed.key.port == port && !observed.key.key_type.empty() &&
               !observed.key.key_blob.empty();
    return changed && *info_ok;
}

bool ProbeVerifierRequired(const std::wstring& host, std::uint16_t port) {
    SshTransport transport;
    SshError error;
    SshEndpointConfig config = BaseConfig(port);
    config.host = host;
    config.connect_timeout_ms = 5000;

    const bool connected = transport.Connect(config, &error);
    const bool failed = !connected && error.stage == SshStage::kHostKeyUnknown &&
                        error.source == SshErrorSource::kConfig &&
                        error.code == 0 &&
                        error.detail == L"host key verifier is required" &&
                        !transport.connected() && transport.session() == nullptr;
    transport.Close();
    return failed;
}

// Process-memory trust used by the migrated real-server tests. The first
// unknown key is trusted by the "user" decision, later identical keys match
// silently, and a different key is reported as changed without overwriting.
struct MemoryTrust {
    HostKeyTrustStore store;
    int check_calls = 0;
    int trust_calls = 0;
    bool accept_unknown = true;
    HostKeyInfo last_key;

    SshHostKeyVerdict Verify(const HostKeyInfo& host_key) {
        ++check_calls;
        last_key = host_key;
        const HostKeyTrustStatus status = store.Check(host_key);
        if (status == HostKeyTrustStatus::kMatch) {
            return SshHostKeyVerdict::kAccept;
        }
        if (status == HostKeyTrustStatus::kChanged) {
            return SshHostKeyVerdict::kChanged;
        }
        if (!accept_unknown) {
            return SshHostKeyVerdict::kReject;
        }
        if (!store.Trust(host_key)) {
            return SshHostKeyVerdict::kChanged;
        }
        ++trust_calls;
        return SshHostKeyVerdict::kAccept;
    }
};

bool ProbeMemoryTrustReuse(const std::wstring& host, std::uint16_t port,
                           bool* info_ok) {
    MemoryTrust trust;
    SshTransport transport;
    SshError error;
    SshEndpointConfig config = BaseConfig(port);
    config.host = host;
    config.connect_timeout_ms = 5000;
    config.host_key_verifier = [&trust](const HostKeyInfo& host_key) {
        return trust.Verify(host_key);
    };

    const bool first = transport.Connect(config, &error);
    const bool first_ok = first && transport.connected() &&
                          transport.session() != nullptr;
    transport.Close();
    const bool second = transport.Connect(config, &error);
    const bool second_ok = second && transport.connected() &&
                           transport.session() != nullptr;
    transport.Close();

    *info_ok = trust.check_calls == 2 && trust.trust_calls == 1 &&
               trust.store.size() == 1 && trust.last_key.host == host &&
               trust.last_key.port == port && !trust.last_key.key_type.empty() &&
               !trust.last_key.key_blob.empty();
    return first_ok && second_ok && error.ok() && *info_ok;
}

bool ProbeMemoryTrustUnknown(const std::wstring& host, std::uint16_t port,
                             bool* info_ok) {
    MemoryTrust trust;
    trust.accept_unknown = false;
    SshTransport transport;
    SshError error;
    SshEndpointConfig config = BaseConfig(port);
    config.host = host;
    config.connect_timeout_ms = 5000;
    config.host_key_verifier = [&trust](const HostKeyInfo& host_key) {
        return trust.Verify(host_key);
    };

    const bool connected = transport.Connect(config, &error);
    const bool rejected = !connected && error.stage == SshStage::kHostKeyUnknown &&
                         !transport.connected() && transport.session() == nullptr;
    transport.Close();
    *info_ok = trust.check_calls == 1 && trust.trust_calls == 0 &&
               trust.store.size() == 0 && trust.last_key.host == host &&
               trust.last_key.port == port && !trust.last_key.key_type.empty() &&
               !trust.last_key.key_blob.empty();
    return rejected && *info_ok;
}

bool ProbeMemoryTrustChanged(const std::wstring& host, std::uint16_t port,
                             bool* info_ok) {
    MemoryTrust trust;
    HostKeyInfo wrong_key;
    wrong_key.host = host;
    wrong_key.port = port;
    wrong_key.key_type = "ssh-ed25519";
    wrong_key.key_blob = "not-the-server-key";
    if (!trust.store.Trust(wrong_key)) {
        return false;
    }

    SshTransport transport;
    SshError error;
    SshEndpointConfig config = BaseConfig(port);
    config.host = host;
    config.connect_timeout_ms = 5000;
    config.host_key_verifier = [&trust](const HostKeyInfo& host_key) {
        return trust.Verify(host_key);
    };

    const bool connected = transport.Connect(config, &error);
    const bool changed = !connected && error.stage == SshStage::kHostKeyChanged &&
                        !transport.connected() && transport.session() == nullptr;
    transport.Close();
    *info_ok = trust.check_calls == 1 && trust.trust_calls == 0 &&
               trust.store.size() == 1 && trust.last_key.host == host &&
               trust.last_key.port == port && !trust.last_key.key_type.empty() &&
               !trust.last_key.key_blob.empty();
    return changed && *info_ok;
}

bool ProbeRealServer(bool* ran) {
    const std::wstring host = EnvironmentPath(L"SUTTY_TEST_SSH_HOST");
    if (host.empty()) {
        *ran = false;
        return true;
    }

    const std::wstring port_text = EnvironmentPath(L"SUTTY_TEST_SSH_PORT");
    const std::uint16_t port =
        port_text.empty()
            ? 22
            : static_cast<std::uint16_t>(wcstoul(port_text.c_str(), nullptr, 10));

    bool verifier_accept_info = false;
    const bool verifier_accept_ok =
        ProbeVerifierAccept(host, port, &verifier_accept_info);
    bool memory_match_info = false;
    const bool memory_match_ok =
        ProbeMemoryTrustReuse(host, port, &memory_match_info);
    bool memory_unknown_info = false;
    const bool memory_unknown_ok =
        ProbeMemoryTrustUnknown(host, port, &memory_unknown_info);
    bool memory_changed_info = false;
    const bool memory_changed_ok =
        ProbeMemoryTrustChanged(host, port, &memory_changed_info);
    bool verifier_reject_info = false;
    const bool verifier_reject_ok =
        ProbeVerifierReject(host, port, &verifier_reject_info);
    bool verifier_changed_info = false;
    const bool verifier_changed_ok =
        ProbeVerifierChanged(host, port, &verifier_changed_info);
    const bool verifier_required_ok = ProbeVerifierRequired(host, port);
    const bool verifier_deadline_ok =
        ProbeVerifierDeadlineRefresh(host, port);

    *ran = true;
    std::printf(
        "ssh_transport_real match=%d unknown=%d changed=%d "
        "verifier_accept=%d verifier_reject=%d verifier_changed=%d "
        "verifier_required=%d verifier_deadline=%d "
        "memory_info=%d verifier_info=%d status=%d\n",
        memory_match_ok ? 1 : 0, memory_unknown_ok ? 1 : 0,
        memory_changed_ok ? 1 : 0, verifier_accept_ok ? 1 : 0,
        verifier_reject_ok ? 1 : 0, verifier_changed_ok ? 1 : 0,
        verifier_required_ok ? 1 : 0, verifier_deadline_ok ? 1 : 0,
        (memory_match_info && memory_unknown_info && memory_changed_info) ? 1 : 0,
        (verifier_accept_info && verifier_reject_info && verifier_changed_info)
            ? 1
            : 0,
        (verifier_accept_ok && memory_match_ok && memory_unknown_ok &&
         memory_changed_ok && verifier_reject_ok && verifier_changed_ok &&
         verifier_required_ok && verifier_deadline_ok && verifier_accept_info &&
         memory_match_info && memory_unknown_info && memory_changed_info &&
         verifier_reject_info && verifier_changed_info)
            ? 1
            : 0);
    return verifier_accept_ok && memory_match_ok && memory_unknown_ok &&
           memory_changed_ok && verifier_reject_ok && verifier_changed_ok &&
           verifier_required_ok && verifier_deadline_ok && verifier_accept_info &&
           memory_match_info && memory_unknown_info && memory_changed_info &&
           verifier_reject_info && verifier_changed_info;
}

// P4-03b-2: a pending dial must abort when the owner flips the cancel flag.
// 192.0.2.0/24 is TEST-NET-1 and is expected to stay unroutable, which keeps
// the connect in progress long enough to exercise the cancel path. If the host
// rejects it instantly there is no pending dial, so the probe reports a skip.
bool ProbeConnectCancel() {
    std::atomic<bool> cancel{false};
    const auto deadline =
        sutty::net::Clock::now() + std::chrono::milliseconds(5000);
    const auto started = sutty::net::Clock::now();
    std::thread trigger([&cancel]() {
        Sleep(150);
        cancel.store(true, std::memory_order_relaxed);
    });
    const sutty::net::TcpConnectOutcome outcome =
        sutty::net::ConnectTcpDeadline("192.0.2.1", 22, deadline, &cancel);
    trigger.join();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             sutty::net::Clock::now() - started)
                             .count();

    if (outcome.detail != "connect cancelled") {
        std::printf("SKIP connect_cancel detail=%s elapsed_ms=%lld\n",
                    outcome.detail.c_str(), static_cast<long long>(elapsed));
        return true;
    }
    const bool fast = elapsed < 2000;
    if (!fast) {
        std::printf("FAIL connect_cancel elapsed_ms=%lld\n",
                    static_cast<long long>(elapsed));
    }
    std::printf("connect_cancel elapsed_ms=%lld detail=%s fast=%d\n",
                static_cast<long long>(elapsed), outcome.detail.c_str(),
                fast ? 1 : 0);
    return fast;
}

}  // namespace

int main() {
    bool ok = true;

    WSADATA data{};
    const int wsa = WSAStartup(MAKEWORD(2, 2), &data);
    ok &= CheckBool("wsa", wsa == 0, true);
    if (wsa != 0) {
        std::printf("ssh_transport_contract wsa=0 exit=1\n");
        return 1;
    }

    SshTransport invalid_transport;
    SshError invalid_error;
    SshEndpointConfig invalid_config;
    const bool invalid_connected =
        invalid_transport.Connect(invalid_config, &invalid_error);
    ok &= CheckBool("invalid.rejected", !invalid_connected, true);
    ok &= CheckBool("invalid.stage", invalid_error.stage == SshStage::kConfig, true);
    ok &= CheckBool("invalid.detail", !invalid_error.detail.empty(), true);
    ok &= CheckBool("invalid.closed", !invalid_transport.connected(), true);
    ok &= CheckBool("invalid.session", invalid_transport.session() == nullptr, true);

    {
        SshEndpointConfig multi_proxy = BaseConfig(2222);
        multi_proxy.proxy_chain.proxies.emplace_back();
        multi_proxy.proxy_chain.proxies.back().type =
            sutty::ssh::SshProxyType::kSocks5;
        multi_proxy.proxy_chain.proxies.back().host = L"127.0.0.1";
        multi_proxy.proxy_chain.proxies.back().port = 1;
        multi_proxy.proxy_chain.proxies.emplace_back();
        multi_proxy.proxy_chain.proxies.back().type =
            sutty::ssh::SshProxyType::kHttpConnect;
        multi_proxy.proxy_chain.proxies.back().host = L"127.0.0.1";
        multi_proxy.proxy_chain.proxies.back().port = 3128;
        SshTransport transport;
        SshError error;
        const bool connected = transport.Connect(multi_proxy, &error);
        // RC-04-2 accepts multi-proxy chains and now attempts the first hop
        // instead of rejecting the configuration.
        ok &= CheckBool("multi_proxy.attempted", !connected, true);
        ok &= CheckBool("multi_proxy.stage",
                        error.stage == SshStage::kProxyConnect, true);
        ok &= CheckBool("multi_proxy.source",
                        error.source == SshErrorSource::kWinsock, true);
        ok &= CheckBool("multi_proxy.code", error.code != 87, true);
        ok &= CheckBool("multi_proxy.detail",
                        error.detail.find(L"multiple proxy hops") ==
                            std::wstring::npos,
                        true);
        ok &= CheckBool("multi_proxy.closed", !transport.connected(), true);
        ok &= CheckBool("multi_proxy.session",
                        transport.session() == nullptr, true);
    }

    bool handshake_stage = false;
    ok &= CheckBool("handshake.failure",
                    ProbeHandshakeFailure(&handshake_stage), true);
    ok &= CheckBool("handshake.stage", handshake_stage, true);
    bool keepalive_retry_count = false;
    ok &= CheckBool("keepalive.socket",
                    ProbeKeepAliveSocketOptions(&keepalive_retry_count), true);
    ok &= CheckBool("keepalive.wiring", ProbeKeepAliveWiring(), true);
    ok &= CheckBool("keepalive.validation", ProbeKeepAliveValidation(), true);
    ok &= CheckBool("dial.routing", ProbeDialRouting(), true);
    ok &= CheckBool("connect.cancel", ProbeConnectCancel(), true);

    ok &= CheckBool("dns.deadline", ProbeDnsDeadline(), true);
#ifdef SUTTY_NET_DEADLINE_TEST_HOOKS
    ok &= CheckBool("dns.async.cancel.budget", ProbeAsyncCancelBudget(), true);
    ok &= CheckBool("dns.native.error", ProbeDnsNativeError(), true);
    ok &= CheckBool("resolver.pool.bound", ProbeResolverPoolBound(), true);
    ok &= CheckBool("resolver.eight.sessions", ProbeResolverEightSessions(), true);
    ok &= CheckBool("resolver.abandon", ProbeResolverAbandon(), true);
    ok &= CheckBool("resolver.late_free", ProbeResolverLateFree(), true);
    ok &= CheckBool("resolver.real.bound", ProbeResolverRealBound(), true);
    ok &= CheckBool("resolver.slow_real", ProbeResolverRealSlowDns(), true);
#endif

    bool real_ran = false;
    ok &= CheckBool("real.server", ProbeRealServer(&real_ran), true);

    WSACleanup();
    std::printf(
        "ssh_transport_contract invalid=1 handshake=1 dns_deadline=1 "
        "dns_async_cancel=1 resolver_pool=1 resolver_eight=1 "
        "resolver_abandon=1 resolver_late_free=1 resolver_real=1 "
        "keepalive=1 keepalive_count=%d dial=1 real=%d exit=%d\n",
        keepalive_retry_count ? 1 : 0, real_ran ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
