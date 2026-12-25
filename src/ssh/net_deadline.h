#pragma once

// Product copy of the bounded DNS/TCP connection helper proven in P0-04.
// The deadline is absolute and starts before name resolution. Keep this
// header independent of the spike tree; src/ssh is the only consumer in
// P1-05a.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>

namespace sutty::net {

using Clock = std::chrono::steady_clock;

inline int RemainingMilliseconds(Clock::time_point deadline) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                               deadline - Clock::now())
                               .count();
    if (remaining <= 0) {
        return 0;
    }
    return static_cast<int>(std::min<long long>(remaining, 600000));
}

inline std::wstring Utf8ToWide(std::string_view text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return std::wstring();
    }
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        result.data(), length);
    return result;
}

enum class TcpStatus {
    Ok,
    Timeout,
    Error,
};

enum class TcpStage {
    None,
    Dns,
    Connect,
};

struct TcpConnectOutcome {
    TcpStatus status = TcpStatus::Error;
    TcpStage stage = TcpStage::Connect;
    SOCKET socket = INVALID_SOCKET;
    int nativeError = 0;
    int attempts = 0;
    std::string detail;

    bool ok() const {
        return status == TcpStatus::Ok && socket != INVALID_SOCKET;
    }
};

namespace detail {

inline void SetNativeError(int* nativeError, int value) noexcept {
    if (nativeError != nullptr) {
        *nativeError = value;
    }
}

class AddressList {
public:
    AddressList() = default;
    ~AddressList() { Reset(); }

    AddressList(const AddressList&) = delete;
    AddressList& operator=(const AddressList&) = delete;

    void Reset() {
        if (head_ != nullptr) {
            FreeAddrInfoExW(head_);
            head_ = nullptr;
        }
    }

    PADDRINFOEXW Get() const { return head_; }
    void Set(PADDRINFOEXW head) {
        Reset();
        head_ = head;
    }

private:
    PADDRINFOEXW head_ = nullptr;
};

using GetAddrInfoExStartFn = INT(WSAAPI*)(
    PCWSTR, PCWSTR, DWORD, LPGUID, const ADDRINFOEXW*, PADDRINFOEXW*,
    timeval*, LPOVERLAPPED, LPLOOKUPSERVICE_COMPLETION_ROUTINE, LPHANDLE);
using GetAddrInfoExCancelFn = INT(WSAAPI*)(LPHANDLE);
using GetAddrInfoExOverlappedResultFn = INT(WSAAPI*)(LPOVERLAPPED);

struct AsyncApi {
    GetAddrInfoExStartFn start = nullptr;
    GetAddrInfoExCancelFn cancel = nullptr;
    GetAddrInfoExOverlappedResultFn overlappedResult = nullptr;

    bool Available() const {
        return start != nullptr && cancel != nullptr &&
               overlappedResult != nullptr;
    }
};

inline AsyncApi LoadAsyncApi() {
    AsyncApi result;
    HMODULE ws2 = GetModuleHandleW(L"ws2_32.dll");
    if (ws2 == nullptr) {
        return result;
    }
    result.start = &GetAddrInfoExW;
    result.cancel = reinterpret_cast<GetAddrInfoExCancelFn>(
        GetProcAddress(ws2, "GetAddrInfoExCancel"));
    result.overlappedResult = reinterpret_cast<GetAddrInfoExOverlappedResultFn>(
        GetProcAddress(ws2, "GetAddrInfoExOverlappedResult"));
    return result;
}

inline AsyncApi& MutableAsyncApi() {
    static AsyncApi api = LoadAsyncApi();
    return api;
}

inline const AsyncApi& GetAsyncApi() { return MutableAsyncApi(); }

#ifdef SUTTY_NET_DEADLINE_TEST_HOOKS
inline void SetAsyncApiForTest(const AsyncApi& api) { MutableAsyncApi() = api; }
inline void ResetAsyncApiForTest() { MutableAsyncApi() = LoadAsyncApi(); }
#endif

struct AsyncResolveContext {
    OVERLAPPED overlapped{};
    std::mutex mutex;
    std::condition_variable completedCv;
    PADDRINFOEXW results = nullptr;
    INT result = 0;
    bool completed = false;
    bool abandoned = false;
};

inline void CALLBACK ResolveCompletion(DWORD error, DWORD,
                                      LPWSAOVERLAPPED overlapped) {
    auto* context = reinterpret_cast<AsyncResolveContext*>(overlapped);
    if (context == nullptr) {
        return;
    }
    PADDRINFOEXW orphanedResults = nullptr;
    bool freeContext = false;
    {
        std::lock_guard<std::mutex> lock(context->mutex);
        context->completed = true;
        context->result = static_cast<INT>(error);
        if (context->abandoned) {
            orphanedResults = context->results;
            context->results = nullptr;
            freeContext = true;
        }
        context->completedCv.notify_all();
    }
    if (freeContext) {
        if (orphanedResults != nullptr) {
            FreeAddrInfoExW(orphanedResults);
        }
        delete context;
    }
}

inline bool ResolveAsync(const std::wstring& host, const std::wstring& service,
                         int timeoutMs, PADDRINFOEXW& results,
                         bool& timedOut, std::string& detail,
                         int* nativeError = nullptr) {
    const AsyncApi& api = GetAsyncApi();
    if (!api.Available()) {
        SetNativeError(nativeError, WSAEINVAL);
        return false;
    }

    // The context is shared with the provider's completion routine. On a
    // timeout the caller marks it abandoned and returns; the completion
    // routine frees the context and any late results when the provider
    // eventually releases them.
    AsyncResolveContext* context = nullptr;
    try {
        context = new AsyncResolveContext{};
    } catch (const std::bad_alloc&) {
        detail = "resolver allocation failed";
        SetNativeError(nativeError, WSAENOBUFS);
        return false;
    }
    if (context == nullptr) {
        detail = "resolver allocation failed";
        SetNativeError(nativeError, WSAENOBUFS);
        return false;
    }

    ADDRINFOEXW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    HANDLE nameHandle = nullptr;
    // NS_ALL (0) covers hosts, LLMNR and NetBIOS like getaddrinfo; NS_DNS
    // would bypass the hosts file.
    const INT start = api.start(
        host.c_str(), service.c_str(), NS_ALL, nullptr, &hints,
        &context->results, nullptr, &context->overlapped, &ResolveCompletion,
        &nameHandle);
    if (start == 0) {
        results = context->results;
        delete context;
        return true;
    }
    if (start != WSA_IO_PENDING) {
        delete context;
        detail = "GetAddrInfoExW=" + std::to_string(start);
        SetNativeError(nativeError, start);
        return false;
    }

    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(context->mutex);
        finished = context->completedCv.wait_for(
            lock, std::chrono::milliseconds(timeoutMs),
            [context] { return context->completed; });
        if (finished) {
            results = context->results;
            const INT result = context->result;
            context->results = nullptr;
            lock.unlock();
            delete context;
            if (result != 0) {
                if (results != nullptr) {
                    FreeAddrInfoExW(results);
                    results = nullptr;
                }
                detail = "GetAddrInfoExW async=" + std::to_string(result);
                SetNativeError(nativeError, result);
                return false;
            }
            return true;
        }
    }

    timedOut = true;
    INT cancelResult = -1;
    if (nameHandle != nullptr) {
        cancelResult = api.cancel(&nameHandle);
    }

    PADDRINFOEXW lateResults = nullptr;
    INT lateResult = 0;
    bool completedAfterCancel = false;
    {
        std::lock_guard<std::mutex> lock(context->mutex);
        context->abandoned = true;
        if (context->completed) {
            completedAfterCancel = true;
            lateResults = context->results;
            context->results = nullptr;
            lateResult = context->result;
        }
    }

    if (completedAfterCancel) {
        delete context;
        if (lateResult == 0 && lateResults != nullptr) {
            results = lateResults;
            timedOut = false;
            return true;
        }
        if (lateResults != nullptr) {
            FreeAddrInfoExW(lateResults);
        }
        detail = "GetAddrInfoExW canceled=" + std::to_string(lateResult);
        SetNativeError(nativeError,
                       lateResult != 0 ? lateResult : WSAHOST_NOT_FOUND);
        return false;
    }

    // The provider owns the context until its completion routine runs. Do not
    // wait another fixed interval: the caller's deadline has already elapsed.
    detail = nameHandle != nullptr
                 ? "GetAddrInfoExW cancel requested=" +
                       std::to_string(cancelResult)
                 : "GetAddrInfoExW cancel unavailable";
    SetNativeError(nativeError, WSAETIMEDOUT);
    return false;
}

using ResolverFn = GetAddrInfoExStartFn;

struct ResolverJob {
    std::mutex mutex;
    std::condition_variable completed;
    std::wstring host;
    std::wstring service;
    PADDRINFOEXW results = nullptr;
    INT rc = 0;
    bool done = false;
    bool abandoned = false;
};

struct ResolverStats {
    unsigned active_workers = 0;
    unsigned queue_depth = 0;
    unsigned peak_queue = 0;
    unsigned rejected = 0;
    unsigned abandoned = 0;
    unsigned completed = 0;
    unsigned queued_skipped = 0;
    unsigned late_freed = 0;
};

// Win7 cannot cancel a synchronous GetAddrInfoExW call. Keep a fixed number of
// resolver threads for the process lifetime and bound the pending queue; when
// every worker is stuck, new requests fail fast instead of creating more
// detached threads. The singleton is intentionally never destroyed: joining a
// resolver blocked inside the OS would hang process exit.
class ResolverExecutor {
public:
    static constexpr unsigned kWorkerCount = 4;
    static constexpr unsigned kQueueCapacity = 8;

    static ResolverExecutor* Instance() {
        static ResolverExecutor* instance = []() -> ResolverExecutor* {
            return new (std::nothrow) ResolverExecutor();
        }();
        return instance;
    }

    bool Submit(std::shared_ptr<ResolverJob> job) {
        if (!job) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!available_ || queue_.size() >= kQueueCapacity) {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        queue_.push_back(std::move(job));
        const unsigned depth = static_cast<unsigned>(queue_.size());
        queue_depth_.store(depth, std::memory_order_relaxed);
        unsigned peak = peak_queue_.load(std::memory_order_relaxed);
        while (depth > peak &&
               !peak_queue_.compare_exchange_weak(
                   peak, depth, std::memory_order_relaxed)) {
        }
        queue_cv_.notify_one();
        return true;
    }

    void NoteCallerTimeout() noexcept {
        abandoned_.fetch_add(1, std::memory_order_relaxed);
    }

#ifdef SUTTY_NET_DEADLINE_TEST_HOOKS
    void SetResolverForTest(ResolverFn resolver) noexcept {
        resolver_.store(resolver != nullptr ? resolver : &GetAddrInfoExW,
                        std::memory_order_relaxed);
    }

    ResolverStats StatsForTest() const noexcept {
        ResolverStats stats;
        stats.active_workers = active_.load(std::memory_order_relaxed);
        stats.queue_depth = queue_depth_.load(std::memory_order_relaxed);
        stats.peak_queue = peak_queue_.load(std::memory_order_relaxed);
        stats.rejected = rejected_.load(std::memory_order_relaxed);
        stats.abandoned = abandoned_.load(std::memory_order_relaxed);
        stats.completed = completed_.load(std::memory_order_relaxed);
        stats.queued_skipped =
            queued_skipped_.load(std::memory_order_relaxed);
        stats.late_freed = late_freed_.load(std::memory_order_relaxed);
        return stats;
    }
#endif

private:
    ResolverExecutor() { StartWorkers(); }
    ~ResolverExecutor() = delete;

    ResolverExecutor(const ResolverExecutor&) = delete;
    ResolverExecutor& operator=(const ResolverExecutor&) = delete;

    void StartWorkers() {
        for (unsigned i = 0; i < kWorkerCount; ++i) {
            try {
                std::thread([this] { WorkerLoop(); }).detach();
                ++worker_count_;
            } catch (...) {
                break;
            }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        available_ = worker_count_ > 0;
    }

    void WorkerLoop() {
        for (;;) {
            std::shared_ptr<ResolverJob> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                queue_cv_.wait(lock, [this] { return !queue_.empty(); });
                job = std::move(queue_.front());
                queue_.pop_front();
                queue_depth_.store(static_cast<unsigned>(queue_.size()),
                                   std::memory_order_relaxed);
            }

            bool abandoned = false;
            {
                std::lock_guard<std::mutex> lock(job->mutex);
                abandoned = job->abandoned;
            }
            if (abandoned) {
                {
                    std::lock_guard<std::mutex> lock(job->mutex);
                    job->rc = WSA_OPERATION_ABORTED;
                    job->done = true;
                }
                job->completed.notify_all();
                queued_skipped_.fetch_add(1, std::memory_order_relaxed);
                completed_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            active_.fetch_add(1, std::memory_order_relaxed);
            ADDRINFOEXW hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            hints.ai_protocol = IPPROTO_TCP;

            PADDRINFOEXW resolved = nullptr;
            const ResolverFn resolver =
                resolver_.load(std::memory_order_relaxed);
            const INT rc =
                resolver != nullptr
                    ? resolver(job->host.c_str(), job->service.c_str(), NS_ALL,
                               nullptr, &hints, &resolved, nullptr, nullptr,
                               nullptr, nullptr)
                    : WSAHOST_NOT_FOUND;
            CompleteJob(job, rc, resolved);
            active_.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    void CompleteJob(const std::shared_ptr<ResolverJob>& job, INT rc,
                     PADDRINFOEXW results) {
        PADDRINFOEXW orphaned = nullptr;
        {
            std::lock_guard<std::mutex> lock(job->mutex);
            job->rc = rc;
            job->results = results;
            if (job->abandoned) {
                orphaned = job->results;
                job->results = nullptr;
            }
            job->done = true;
            job->completed.notify_all();
        }
        if (orphaned != nullptr) {
            FreeAddrInfoExW(orphaned);
            late_freed_.fetch_add(1, std::memory_order_relaxed);
        }
        completed_.fetch_add(1, std::memory_order_relaxed);
    }

    std::mutex mutex_;
    std::condition_variable queue_cv_;
    std::deque<std::shared_ptr<ResolverJob>> queue_;
    std::atomic<ResolverFn> resolver_{&GetAddrInfoExW};
    bool available_ = false;
    unsigned worker_count_ = 0;

    std::atomic<unsigned> active_{0};
    std::atomic<unsigned> queue_depth_{0};
    std::atomic<unsigned> peak_queue_{0};
    std::atomic<unsigned> rejected_{0};
    std::atomic<unsigned> abandoned_{0};
    std::atomic<unsigned> completed_{0};
    std::atomic<unsigned> queued_skipped_{0};
    std::atomic<unsigned> late_freed_{0};
};

inline bool ResolveThread(const std::wstring& host,
                          const std::wstring& service, int timeoutMs,
                          PADDRINFOEXW& results, bool& timedOut,
                          std::string& detail,
                          int* nativeError = nullptr) {
    results = nullptr;
    timedOut = false;

    std::shared_ptr<ResolverJob> job;
    try {
        job = std::make_shared<ResolverJob>();
        job->host = host;
        job->service = service;
    } catch (...) {
        detail = "resolver allocation failed";
        SetNativeError(nativeError, WSAENOBUFS);
        return false;
    }

    ResolverExecutor* executor = ResolverExecutor::Instance();
    if (executor == nullptr || !executor->Submit(job)) {
        detail = "resolver capacity exhausted";
        SetNativeError(nativeError, WSAENOBUFS);
        return false;
    }

    std::unique_lock<std::mutex> lock(job->mutex);
    const bool finished = job->completed.wait_for(
        lock, std::chrono::milliseconds(timeoutMs),
        [&job] { return job->done; });
    if (!finished && !job->done) {
        job->abandoned = true;
        timedOut = true;
        detail = "resolver thread timeout";
        SetNativeError(nativeError, WSAETIMEDOUT);
        executor->NoteCallerTimeout();
        return false;
    }

    if (job->rc != 0) {
        if (job->results != nullptr) {
            FreeAddrInfoExW(job->results);
            job->results = nullptr;
        }
        detail = "GetAddrInfoExW=" + std::to_string(job->rc);
        SetNativeError(nativeError, job->rc);
        return false;
    }

    results = job->results;
    job->results = nullptr;
    return true;
}

#ifdef SUTTY_NET_DEADLINE_TEST_HOOKS
inline bool ForceSyncDnsForTest() {
    wchar_t raw[8]{};
    const DWORD length = GetEnvironmentVariableW(
        L"SUTTY_TEST_FORCE_SYNC_DNS", raw, static_cast<DWORD>(8));
    return length > 0 && length < 8 && raw[0] == L'1';
}
#endif

inline bool Resolve(const std::string& host, int port, int timeoutMs,
                    PADDRINFOEXW& results, bool& timedOut,
                    std::string& detail, int* nativeError = nullptr) {
    if (timeoutMs <= 0) {
        timedOut = true;
        detail = "DNS deadline expired";
        SetNativeError(nativeError, WSAETIMEDOUT);
        return false;
    }

    const std::wstring wideHost = Utf8ToWide(host);
    if (wideHost.empty()) {
        detail = "host conversion failed";
        SetNativeError(nativeError, WSAEINVAL);
        return false;
    }
    const std::wstring service = std::to_wstring(port);

    bool forceSyncDns = false;
#ifdef SUTTY_NET_DEADLINE_TEST_HOOKS
    forceSyncDns = ForceSyncDnsForTest();
#endif
    if (!forceSyncDns && GetAsyncApi().Available()) {
        return ResolveAsync(wideHost, service, timeoutMs, results, timedOut,
                            detail, nativeError);
    }
    return ResolveThread(wideHost, service, timeoutMs, results, timedOut,
                         detail, nativeError);
}

inline int PollWrite(SOCKET socket, int timeoutMs) {
    fd_set writeSet;
    fd_set exceptSet;
    FD_ZERO(&writeSet);
    FD_ZERO(&exceptSet);
    FD_SET(socket, &writeSet);
    FD_SET(socket, &exceptSet);
    timeval timeout{};
    timeout.tv_sec = timeoutMs / 1000;
    timeout.tv_usec = (timeoutMs % 1000) * 1000;
    return select(0, nullptr, &writeSet, &exceptSet, &timeout);
}

inline bool SetBlocking(SOCKET socket, bool blocking) {
    u_long mode = blocking ? 0 : 1;
    return ioctlsocket(socket, FIONBIO, &mode) == 0;
}

} // namespace detail

#ifdef SUTTY_NET_DEADLINE_TEST_HOOKS
// Test-only deterministic slow-DNS hook. Real resolution still uses the
// bounded GetAddrInfoExW path; this lets the regression consume the absolute
// deadline without depending on an external DNS server.
inline bool ApplyDnsTestStall(Clock::time_point deadline, std::string& detail) {
    wchar_t raw[32]{};
    const DWORD length = GetEnvironmentVariableW(
        L"SUTTY_TEST_DNS_STALL_MS", raw, static_cast<DWORD>(32));
    if (length == 0 || length >= 32) {
        return false;
    }
    const int stallMs = static_cast<int>(wcstol(raw, nullptr, 10));
    if (stallMs <= 0) {
        return false;
    }
    const auto until = Clock::now() + std::chrono::milliseconds(stallMs);
    while (Clock::now() < until && Clock::now() < deadline) {
        Sleep(1);
    }
    if (Clock::now() >= deadline) {
        detail = "SUTTY_TEST_DNS_STALL_MS consumed DNS deadline";
        return true;
    }
    return false;
}
#endif

inline TcpConnectOutcome ConnectTcpDeadline(const std::string& host, int port,
                                             Clock::time_point deadline,
                                             const std::atomic<bool>* cancel = nullptr) {
    TcpConnectOutcome outcome;
    const int initialRemaining = RemainingMilliseconds(deadline);
    if (initialRemaining <= 0) {
        outcome.status = TcpStatus::Timeout;
        outcome.stage = TcpStage::Dns;
        outcome.nativeError = WSAETIMEDOUT;
        outcome.detail = "deadline expired before DNS";
        return outcome;
    }
#ifdef SUTTY_NET_DEADLINE_TEST_HOOKS
    if (ApplyDnsTestStall(deadline, outcome.detail)) {
        outcome.status = TcpStatus::Timeout;
        outcome.stage = TcpStage::Dns;
        outcome.nativeError = WSAETIMEDOUT;
        return outcome;
    }
#endif

    detail::AddressList addresses;
    PADDRINFOEXW resolved = nullptr;
    bool dnsTimedOut = false;
    int nativeError = 0;
    std::string dnsDetail;
    if (!detail::Resolve(host, port, initialRemaining, resolved, dnsTimedOut,
                         dnsDetail, &nativeError)) {
        outcome.stage = TcpStage::Dns;
        outcome.detail = dnsDetail;
        if (dnsTimedOut || Clock::now() >= deadline) {
            outcome.status = TcpStatus::Timeout;
            outcome.nativeError = WSAETIMEDOUT;
        } else {
            outcome.status = TcpStatus::Error;
            outcome.nativeError =
                nativeError != 0 ? nativeError : WSAHOST_NOT_FOUND;
        }
        return outcome;
    }
    addresses.Set(resolved);

    PADDRINFOEXW head = addresses.Get();
    if (head == nullptr) {
        outcome.status = TcpStatus::Error;
        outcome.stage = TcpStage::Dns;
        outcome.nativeError = WSAHOST_NOT_FOUND;
        outcome.detail = "no addresses returned";
        return outcome;
    }

    int lastError = 0;
    std::string lastDetail;
    for (PADDRINFOEXW address = head; address != nullptr;
         address = address->ai_next) {
        const int remaining = RemainingMilliseconds(deadline);
        if (remaining <= 0) {
            outcome.status = TcpStatus::Timeout;
            outcome.stage = TcpStage::Connect;
            outcome.detail = "connect budget exhausted";
            return outcome;
        }

        ++outcome.attempts;
        SOCKET candidate = ::socket(address->ai_family, address->ai_socktype,
                                    address->ai_protocol);
        if (candidate == INVALID_SOCKET) {
            lastError = WSAGetLastError();
            lastDetail = "socket=" + std::to_string(lastError);
            continue;
        }

        if (!detail::SetBlocking(candidate, false)) {
            lastError = WSAGetLastError();
            lastDetail = "ioctlsocket=" + std::to_string(lastError);
            closesocket(candidate);
            continue;
        }

        int connectResult = ::connect(
            candidate, address->ai_addr,
            static_cast<int>(address->ai_addrlen));
        if (connectResult != 0) {
            const int connectError = WSAGetLastError();
            if (connectError != WSAEWOULDBLOCK &&
                connectError != WSAEINPROGRESS) {
                lastError = connectError;
                lastDetail = "connect=" + std::to_string(connectError);
                closesocket(candidate);
                continue;
            }

            const int waitRemaining = RemainingMilliseconds(deadline);
            if (waitRemaining <= 0) {
                closesocket(candidate);
                outcome.status = TcpStatus::Timeout;
                outcome.stage = TcpStage::Connect;
                outcome.detail = "connect budget exhausted";
                return outcome;
            }
            // Poll in slices so a cooperative cancel (window close) can abort
            // the dial without waiting for the whole connect budget.
            int selected = 0;
            for (;;) {
                const int slice = RemainingMilliseconds(deadline);
                if (slice <= 0) {
                    selected = 0;
                    break;
                }
                selected = detail::PollWrite(candidate, slice < 50 ? slice : 50);
                if (selected != 0) {
                    break;
                }
                if (cancel != nullptr &&
                    cancel->load(std::memory_order_relaxed)) {
                    closesocket(candidate);
                    outcome.status = TcpStatus::Timeout;
                    outcome.stage = TcpStage::Connect;
                    outcome.nativeError = WSAEINTR;
                    outcome.detail = "connect cancelled";
                    return outcome;
                }
            }
            if (selected == 0) {
                closesocket(candidate);
                outcome.status = TcpStatus::Timeout;
                outcome.stage = TcpStage::Connect;
                outcome.detail = "connect timeout";
                return outcome;
            }
            if (selected == SOCKET_ERROR) {
                lastError = WSAGetLastError();
                lastDetail = "select=" + std::to_string(lastError);
                closesocket(candidate);
                continue;
            }
        }

        int socketError = 0;
        int socketErrorLength = static_cast<int>(sizeof(socketError));
        if (getsockopt(candidate, SOL_SOCKET, SO_ERROR,
                       reinterpret_cast<char*>(&socketError),
                       &socketErrorLength) != 0) {
            lastError = WSAGetLastError();
            lastDetail = "getsockopt=" + std::to_string(lastError);
            closesocket(candidate);
            continue;
        }
        if (socketError != 0) {
            lastError = socketError;
            lastDetail = "connect_error=" + std::to_string(socketError);
            closesocket(candidate);
            continue;
        }

        if (!detail::SetBlocking(candidate, true)) {
            lastError = WSAGetLastError();
            lastDetail = "ioctlsocket=" + std::to_string(lastError);
            closesocket(candidate);
            continue;
        }

        outcome.status = TcpStatus::Ok;
        outcome.stage = TcpStage::None;
        outcome.socket = candidate;
        outcome.nativeError = 0;
        outcome.detail.clear();
        return outcome;
    }

    outcome.status = TcpStatus::Error;
    outcome.stage = TcpStage::Connect;
    outcome.nativeError = lastError;
    outcome.detail = lastDetail.empty() ? "no usable address" : lastDetail;
    return outcome;
}

inline const char* TcpStageName(TcpStage stage) {
    switch (stage) {
    case TcpStage::Dns:
        return "dns";
    case TcpStage::Connect:
        return "tcp_connect";
    case TcpStage::None:
    default:
        return "none";
    }
}

} // namespace sutty::net
