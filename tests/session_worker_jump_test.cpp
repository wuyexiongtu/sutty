#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>

#pragma comment(lib, "iphlpapi.lib")

#include "session_worker.h"
#include "session_worker_internal.h"
#include "session_factory.h"
#include "sutty/diagnostics.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>


sutty::ssh::SshProxyConfig& FirstProxy(
    sutty::ssh::SshEndpointConfig& endpoint) {
    if (endpoint.proxy_chain.proxies.empty()) {
        endpoint.proxy_chain.proxies.emplace_back();
    }
    return endpoint.proxy_chain.proxies.front();
}

namespace {

using sutty::session::SessionEndReason;
using sutty::session::SessionError;
using sutty::session::SessionErrorCode;
using sutty::session::SessionNotification;
using sutty::session::SessionObserver;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;
using sutty::session::FrameSnapshot;
using sutty::session::FrameSnapshotPtr;
using sutty::ssh::SshErrorSource;
using sutty::ssh::SshProxyAuthMethod;
using sutty::ssh::SshProxyType;
using sutty::ssh::SshStage;

constexpr unsigned kStartWaitMs = 12000;
constexpr unsigned kStopWaitMs = 10000;

class QuietObserver final : public SessionObserver {
public:
    bool OnSessionNotification(SessionNotification) noexcept override { return true; }
};

enum class AuthMode {
    kAuto,
    kPublicKey,
    kPassword,
    kEncryptedKey,
};

struct AuthEnv {
    bool available = false;
    std::wstring key_path;
    std::wstring encrypted_key_path;
    std::wstring key_passphrase;
    std::wstring password;
};

struct ProxyEnv {
    bool available = false;
    bool invalid = false;
    SshProxyType type = SshProxyType::kNone;
    std::wstring host;
    std::uint16_t port = 0;
    SshProxyAuthMethod auth_method = SshProxyAuthMethod::kNone;
    std::wstring username;
    std::wstring password;
};

struct EndpointEnv {
    std::wstring host;
    std::uint16_t port = 0;
    std::wstring user;
    AuthEnv auth;
};

struct Env {
    bool available = false;
    EndpointEnv jump;
    EndpointEnv target;
    ProxyEnv proxy;
};

std::wstring FromUtf8(const char* text) {
    std::wstring wide;
    if (text == nullptr) {
        return wide;
    }
    for (const char* cursor = text; *cursor != '\0'; ++cursor) {
        wide.push_back(static_cast<wchar_t>(
            static_cast<unsigned char>(*cursor)));
    }
    return wide;
}

std::string ReadEnvString(const char* name) {
    char* value = nullptr;
    std::size_t length = 0;
    _dupenv_s(&value, &length, name);
    std::string result;
    if (value != nullptr) {
        result.assign(value);
        std::free(value);
    }
    return result;
}

AuthEnv ReadAuth(const char* key_name, const char* password_name,
                 const char* encrypted_key_name = nullptr,
                 const char* passphrase_name = nullptr) {
    AuthEnv auth;
    const std::string key = ReadEnvString(key_name);
    const std::string password = ReadEnvString(password_name);
    if (!key.empty()) {
        auth.key_path = FromUtf8(key.c_str());
    }
    if (!password.empty()) {
        auth.password = FromUtf8(password.c_str());
    }
    if (encrypted_key_name != nullptr) {
        const std::string encrypted = ReadEnvString(encrypted_key_name);
        if (!encrypted.empty()) {
            auth.encrypted_key_path = FromUtf8(encrypted.c_str());
        }
    }
    if (passphrase_name != nullptr) {
        const std::string passphrase = ReadEnvString(passphrase_name);
        if (!passphrase.empty()) {
            auth.key_passphrase = FromUtf8(passphrase.c_str());
        }
    }
    auth.available = !auth.key_path.empty() ||
                     !auth.encrypted_key_path.empty() || !auth.password.empty();
    return auth;
}

ProxyEnv ReadProxy() {
    ProxyEnv proxy;
    const std::string type = ReadEnvString("SUTTY_TEST_PROXY_TYPE");
    if (type.empty() || type == "none") {
        return proxy;
    }
    proxy.available = true;
    if (type == "http" || type == "http_connect") {
        proxy.type = SshProxyType::kHttpConnect;
    } else if (type == "socks5") {
        proxy.type = SshProxyType::kSocks5;
    } else {
        proxy.invalid = true;
        return proxy;
    }

    const std::string host = ReadEnvString("SUTTY_TEST_PROXY_HOST");
    if (host.empty()) {
        proxy.invalid = true;
        return proxy;
    }
    const std::string port_text = ReadEnvString("SUTTY_TEST_PROXY_PORT");
    const long port = std::strtol(port_text.c_str(), nullptr, 10);
    if (port <= 0 || port > 65535) {
        proxy.invalid = true;
        return proxy;
    }
    proxy.host = FromUtf8(host.c_str());
    proxy.port = static_cast<std::uint16_t>(port);

    const std::string username =
        ReadEnvString("SUTTY_TEST_PROXY_USER");
    const std::string password =
        ReadEnvString("SUTTY_TEST_PROXY_PASSWORD");
    if (!username.empty() || !password.empty()) {
        if (username.empty() || password.empty()) {
            proxy.invalid = true;
            return proxy;
        }
        proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
        proxy.username = FromUtf8(username.c_str());
        proxy.password = FromUtf8(password.c_str());
    }
    return proxy;
}

Env ReadEnv() {
    Env env;
    const std::string jump_host = ReadEnvString("SUTTY_TEST_SSH_HOST");
    const std::string jump_port_text = ReadEnvString("SUTTY_TEST_SSH_PORT");
    const std::string jump_user = ReadEnvString("SUTTY_TEST_SSH_USER");
    if (jump_host.empty() || jump_port_text.empty() || jump_user.empty()) {
        return env;
    }
    const long jump_port = std::strtol(jump_port_text.c_str(), nullptr, 10);
    if (jump_port <= 0 || jump_port > 65535) {
        return env;
    }
    env.jump.host = FromUtf8(jump_host.c_str());
    env.jump.user = FromUtf8(jump_user.c_str());
    env.jump.port = static_cast<std::uint16_t>(jump_port);
    env.jump.auth = ReadAuth(
        "SUTTY_TEST_SSH_KEY", "SUTTY_TEST_SSH_PASSWORD",
        "SUTTY_TEST_SSH_ENCRYPTED_KEY", "SUTTY_TEST_SSH_KEY_PASSPHRASE");
    if (!env.jump.auth.available) {
        return env;
    }

    // P2-05c requires a target that is reachable only through the jump VM's
    // loopback. Do not silently fall back to the jump port: that port is
    // reachable from the host and would invalidate the jump-path proof.
    const std::string target_port_text =
        ReadEnvString("SUTTY_TEST_TARGET_PORT");
    if (target_port_text.empty()) {
        return env;
    }
    const long target_port =
        std::strtol(target_port_text.c_str(), nullptr, 10);
    if (target_port <= 0 || target_port > 65535) {
        return env;
    }
    if (target_port == jump_port) {
        return env;
    }
    std::string target_host = ReadEnvString("SUTTY_TEST_TARGET_HOST");
    if (target_host.empty()) {
        target_host = "127.0.0.1";
    }
    std::string target_user = ReadEnvString("SUTTY_TEST_TARGET_USER");
    if (target_user.empty()) {
        target_user = jump_user;
    }
    env.target.host = FromUtf8(target_host.c_str());
    env.target.user = FromUtf8(target_user.c_str());
    env.target.port = static_cast<std::uint16_t>(target_port);
    env.target.auth = ReadAuth(
        "SUTTY_TEST_TARGET_KEY", "SUTTY_TEST_TARGET_PASSWORD",
        "SUTTY_TEST_TARGET_ENCRYPTED_KEY",
        "SUTTY_TEST_TARGET_KEY_PASSPHRASE");
    if (!env.target.auth.available) {
        env.target.auth = env.jump.auth;
    }
    env.proxy = ReadProxy();
    env.available = env.target.host == L"127.0.0.1" &&
                    env.target.auth.available;
    return env;
}

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

bool CheckInt(const char* label, int actual, int expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual, expected);
    return false;
}

bool ContainsW(const std::wstring& text, const std::wstring& needle) {
    return needle.empty() || text.find(needle) != std::wstring::npos;
}

template <typename Predicate>
bool WaitUntil(Predicate predicate, unsigned timeout_ms) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return predicate();
}

bool WaitForState(SessionWorker& worker, SessionState state,
                  unsigned timeout_ms = kStartWaitMs) {
    return WaitUntil([&worker, state] {
        return worker.status().state == state;
    }, timeout_ms);
}

template <typename Predicate>
FrameSnapshotPtr WaitForFrameIf(SessionWorker& worker, Predicate predicate,
                                unsigned timeout_ms = kStartWaitMs) {
    FrameSnapshotPtr found;
    WaitUntil([&worker, &predicate, &found] {
        FrameSnapshotPtr frame = worker.TakeLatestFrame();
        if (!frame || !predicate(*frame)) {
            return false;
        }
        found = std::move(frame);
        return true;
    }, timeout_ms);
    return found;
}

bool RecvExact(SOCKET socket, std::size_t count, std::string* data) {
    data->clear();
    char buffer[512];
    while (data->size() < count) {
        const int chunk = static_cast<int>(std::min<std::size_t>(
            count - data->size(), sizeof(buffer)));
        const int received = recv(socket, buffer, chunk, 0);
        if (received <= 0) {
            return false;
        }
        data->append(buffer, static_cast<std::size_t>(received));
    }
    return true;
}

bool SendSocketAll(SOCKET socket, std::string_view data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const int sent = send(socket, data.data() + offset,
                              static_cast<int>(data.size() - offset), 0);
        if (sent <= 0) {
            return false;
        }
        offset += static_cast<std::size_t>(sent);
    }
    return true;
}

bool ReadHttpHeaders(SOCKET socket, std::string* request) {
    request->clear();
    char buffer[1024];
    while (request->size() < 16 * 1024) {
        const int received = recv(socket, buffer, sizeof(buffer), 0);
        if (received <= 0) {
            return false;
        }
        request->append(buffer, static_cast<std::size_t>(received));
        if (request->find("\r\n\r\n") != std::string::npos) {
            return true;
        }
    }
    return false;
}

// A deliberately small scripted proxy. It accepts one connection, runs the
// supplied wire script, and then closes; the production connector still owns
// the real proxy handshake and error mapping.
class LocalProxyServer {
public:
    using Handler = std::function<void(SOCKET)>;

    LocalProxyServer() = default;
    ~LocalProxyServer() { Stop(); }

    LocalProxyServer(const LocalProxyServer&) = delete;
    LocalProxyServer& operator=(const LocalProxyServer&) = delete;

    bool Start(Handler handler) {
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET) {
            return false;
        }
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (bind(listener_, reinterpret_cast<const sockaddr*>(&address),
                 sizeof(address)) != 0) {
            closesocket(listener_);
            listener_ = INVALID_SOCKET;
            return false;
        }
        int length = static_cast<int>(sizeof(address));
        if (getsockname(listener_, reinterpret_cast<sockaddr*>(&address),
                        &length) != 0) {
            closesocket(listener_);
            listener_ = INVALID_SOCKET;
            return false;
        }
        port_ = ntohs(address.sin_port);
        if (listen(listener_, 1) != 0) {
            closesocket(listener_);
            listener_ = INVALID_SOCKET;
            return false;
        }

        thread_ = std::thread([this, handler = std::move(handler)] {
            while (!stop_.load(std::memory_order_relaxed)) {
                fd_set read_set;
                FD_ZERO(&read_set);
                FD_SET(listener_, &read_set);
                timeval timeout{};
                timeout.tv_sec = 0;
                timeout.tv_usec = 100000;
                const int selected =
                    select(0, &read_set, nullptr, nullptr, &timeout);
                if (selected == 0) {
                    continue;
                }
                if (selected == SOCKET_ERROR) {
                    break;
                }
                const SOCKET client = accept(listener_, nullptr, nullptr);
                if (client == INVALID_SOCKET) {
                    continue;
                }
                const DWORD receive_timeout_ms = 2000;
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                           reinterpret_cast<const char*>(&receive_timeout_ms),
                           sizeof(receive_timeout_ms));
                accepted_.fetch_add(1, std::memory_order_relaxed);
                handler(client);
                closesocket(client);
                done_.store(true, std::memory_order_relaxed);
                return;
            }
            done_.store(true, std::memory_order_relaxed);
        });
        return true;
    }

    std::uint16_t port() const noexcept { return port_; }

    bool WaitDone(int timeout_ms) {
        const auto deadline =
            std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeout_ms);
        while (!done_.load(std::memory_order_relaxed)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    int accepted() const noexcept {
        return accepted_.load(std::memory_order_relaxed);
    }

    void Stop() {
        stop_.store(true, std::memory_order_relaxed);
        if (thread_.joinable()) {
            thread_.join();
        }
        if (listener_ != INVALID_SOCKET) {
            closesocket(listener_);
            listener_ = INVALID_SOCKET;
        }
    }

private:
    SOCKET listener_ = INVALID_SOCKET;
    std::uint16_t port_ = 0;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> done_{false};
    std::atomic<int> accepted_{0};
};

struct ObservedHost {
    std::mutex mutex;
    std::wstring host;
    std::uint16_t port = 0;
    unsigned count = 0;

    std::wstring GetHost() {
        std::lock_guard<std::mutex> lock(mutex);
        return host;
    }

    std::uint16_t GetPort() {
        std::lock_guard<std::mutex> lock(mutex);
        return port;
    }

    unsigned Count() {
        std::lock_guard<std::mutex> lock(mutex);
        return count;
    }

    void Record(const sutty::ssh::HostKeyInfo& info) {
        std::lock_guard<std::mutex> lock(mutex);
        host = info.host;
        port = info.port;
        ++count;
    }
};

// P2-05c-4a: deterministic cancel point without poking worker internals.
// The host-key verifier runs on the worker thread, so calling RequestStop
// there proves cancellation at a real jump-path boundary rather than racing
// Start() from the test thread.
struct CancelTrigger {
    std::atomic<SessionWorker*> worker{nullptr};
    std::atomic<bool> at_jump{false};
    std::atomic<bool> at_target{false};
    std::atomic<bool> fired{false};
    std::atomic<long long> stop_ms{0};

    void Fire() {
        bool expected = false;
        if (!fired.compare_exchange_strong(expected, true)) {
            return;
        }
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        stop_ms.store(
            std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
        SessionWorker* target = worker.load();
        if (target != nullptr) {
            target->RequestStop();
        }
    }
};

long long NowMilliseconds() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

bool AddressInModule(const void* address, const wchar_t* module_name) {
    HMODULE module = GetModuleHandleW(module_name);
    if (module == nullptr || address == nullptr) {
        return false;
    }
    const auto* base = reinterpret_cast<const unsigned char*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    const auto* target = reinterpret_cast<const unsigned char*>(address);
    return target >= base &&
           target < base + nt->OptionalHeader.SizeOfImage;
}

bool ThreadStartsInNtdll(DWORD thread_id) {
    using NtQueryInformationThreadFn = LONG(NTAPI*)(
        HANDLE, ULONG, PVOID, ULONG, PULONG);
    static NtQueryInformationThreadFn query = [] {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll != nullptr
                   ? reinterpret_cast<NtQueryInformationThreadFn>(
                         GetProcAddress(ntdll, "NtQueryInformationThread"))
                   : nullptr;
    }();
    if (query == nullptr) {
        return false;
    }
    HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION, FALSE, thread_id);
    if (thread == nullptr) {
        return false;
    }
    void* start = nullptr;
    ULONG returned = 0;
    const LONG status =
        query(thread, 9, &start, sizeof(start), &returned);
    CloseHandle(thread);
    return status >= 0 && AddressInModule(start, L"ntdll.dll");
}

// Counts application/CRT-owned threads. Windows 7's system thread pool
// (ntdll!TppWorkerThread) lazily adds process-local workers when Winsock/
// GetAddrInfoExW completes async work; those OS infrastructure threads are
// outside the worker's lifecycle and their count fluctuates mid-run.
unsigned CurrentThreadCount() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return ~0u;
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    const DWORD process_id = GetCurrentProcessId();
    unsigned count = 0;
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID == process_id &&
                !ThreadStartsInNtdll(entry.th32ThreadID)) {
                ++count;
            }
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return count;
}

std::size_t CurrentListenerCount() {
    DWORD size = 0;
    DWORD result = GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET,
                                       TCP_TABLE_OWNER_PID_LISTENER, 0);
    if (result != ERROR_INSUFFICIENT_BUFFER) {
        return static_cast<std::size_t>(-1);
    }
    std::vector<unsigned char> buffer(size);
    auto* table =
        reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buffer.data());
    result = GetExtendedTcpTable(table, &size, FALSE, AF_INET,
                                 TCP_TABLE_OWNER_PID_LISTENER, 0);
    if (result != NO_ERROR) {
        return static_cast<std::size_t>(-1);
    }
    const DWORD process_id = GetCurrentProcessId();
    std::size_t count = 0;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        if (table->table[i].dwOwningPid == process_id) {
            ++count;
        }
    }
    return count;
}

DWORD CurrentHandleCount() {
    DWORD count = 0;
    return GetProcessHandleCount(GetCurrentProcess(), &count) ? count : 0;
}

bool WaitForResources(unsigned threads, std::size_t listeners,
                      unsigned timeout_ms = 4000) {
    return WaitUntil([threads, listeners] {
        return CurrentThreadCount() == threads &&
               CurrentListenerCount() == listeners;
    }, timeout_ms);
}

void FillAuth(sutty::ssh::SshAuthConfig* auth, const AuthEnv& env,
              AuthMode mode) {
    if (mode == AuthMode::kPassword) {
        auth->method = sutty::ssh::SshAuthMethod::kPassword;
        auth->password = env.password;
        return;
    }
    if (mode == AuthMode::kPublicKey) {
        auth->method = sutty::ssh::SshAuthMethod::kPublicKey;
        auth->private_key_path = env.key_path;
        return;
    }
    if (mode == AuthMode::kEncryptedKey) {
        auth->method = sutty::ssh::SshAuthMethod::kPublicKey;
        auth->private_key_path = env.encrypted_key_path;
        auth->passphrase = env.key_passphrase;
        return;
    }
    if (!env.key_path.empty()) {
        auth->method = sutty::ssh::SshAuthMethod::kPublicKey;
        auth->private_key_path = env.key_path;
    } else {
        auth->method = sutty::ssh::SshAuthMethod::kPassword;
        auth->password = env.password;
    }
}

void FillWrongPasswordAuth(sutty::ssh::SshAuthConfig* auth) {
    auth->ClearSecrets();
    auth->method = sutty::ssh::SshAuthMethod::kPassword;
    auth->password = L"p2-05c-c3-wrong-password";
    auth->private_key_path.clear();
    auth->public_key_path.clear();
    auth->passphrase.clear();
    auth->keyboard_interactive = nullptr;
}

void FillProxy(sutty::ssh::SshProxyConfig* proxy, const ProxyEnv& env) {
    proxy->type = env.type;
    proxy->host = env.host;
    proxy->port = env.port;
    proxy->auth_method = env.auth_method;
    proxy->username = env.username;
    proxy->password = env.password;
}

sutty::ssh::SshEndpointConfig JumpEndpoint(const Env& env) {
    sutty::ssh::SshEndpointConfig endpoint;
    endpoint.host = env.jump.host;
    endpoint.port = env.jump.port;
    endpoint.user = env.jump.user;
    endpoint.connect_timeout_ms = 5000;
    return endpoint;
}

sutty::ssh::SshSessionConfig MakeConfig(
    const Env& env, ObservedHost* target_observed, ObservedHost* jump_observed,
    bool bad_target_port, bool reject_target_host_key,
    AuthMode jump_auth_mode = AuthMode::kAuto,
    AuthMode target_auth_mode = AuthMode::kAuto,
    const ProxyEnv* jump_proxy = nullptr,
    CancelTrigger* cancel = nullptr) {
    sutty::ssh::SshSessionConfig config;
    config.endpoint.host = env.target.host;
    config.endpoint.port =
        bad_target_port ? 1 : env.target.port;
    config.endpoint.user = env.target.user;
    config.endpoint.connect_timeout_ms = 5000;
    config.endpoint.host_key_verifier =
        [target_observed, reject_target_host_key, cancel](
            const sutty::ssh::HostKeyInfo& info) {
            target_observed->Record(info);
            if (cancel != nullptr && cancel->at_target.load()) {
                cancel->Fire();
            }
            return reject_target_host_key
                       ? sutty::ssh::SshHostKeyVerdict::kReject
                       : sutty::ssh::SshHostKeyVerdict::kAccept;
        };
    config.terminal.term = L"xterm-256color";
    config.terminal.columns = 80;
    config.terminal.rows = 24;
    FillAuth(&config.auth, env.target.auth, target_auth_mode);

    config.jumps.emplace_back();
    sutty::ssh::SshJumpHopConfig& jump = config.jumps.back();
    jump.endpoint = JumpEndpoint(env);
    jump.endpoint.connect_timeout_ms = 5000;
    jump.endpoint.host_key_verifier =
        [jump_observed, cancel](const sutty::ssh::HostKeyInfo& info) {
            jump_observed->Record(info);
            if (cancel != nullptr && cancel->at_jump.load()) {
                cancel->Fire();
            }
            return sutty::ssh::SshHostKeyVerdict::kAccept;
        };
    FillAuth(&jump.auth, env.jump.auth, jump_auth_mode);
    if (jump_proxy != nullptr) {
        jump.endpoint.proxy_chain.proxies.emplace_back();
        FillProxy(&jump.endpoint.proxy_chain.proxies.back(), *jump_proxy);
    }
    return config;
}

bool RunSuccessCase(const Env& env,
                    AuthMode jump_auth_mode = AuthMode::kAuto,
                    AuthMode target_auth_mode = AuthMode::kAuto,
                    const ProxyEnv* jump_proxy = nullptr) {
    ObservedHost target_observed;
    ObservedHost jump_observed;
    QuietObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    sutty::ssh::SshSessionConfig config =
        MakeConfig(env, &target_observed, &jump_observed, false, false,
                   jump_auth_mode, target_auth_mode, jump_proxy);
    bool ok = CheckBool("real.target_proxy_none",
                        config.endpoint.proxy_chain.proxies.empty(),
                        true);
    if (jump_proxy != nullptr) {
        ok &= CheckBool("real.jump_proxy_type",
                        FirstProxy(config.jumps[0].endpoint).type == jump_proxy->type,
                        true);
        ok &= CheckBool("real.jump_proxy_host",
                        FirstProxy(config.jumps[0].endpoint).host == jump_proxy->host,
                        true);
        ok &= CheckInt("real.jump_proxy_port",
                       static_cast<int>(FirstProxy(config.jumps[0].endpoint).port),
                       static_cast<int>(jump_proxy->port));
        ok &= CheckBool(
            "real.jump_proxy_auth",
            FirstProxy(config.jumps[0].endpoint).auth_method ==
                jump_proxy->auth_method,
            true);
    }
    auto worker = sutty::session::detail::CreateSessionWorkerWithSshSession(
        std::move(config), sutty::ssh::CreateSshSession(), &observer, &hooks);
    ok &= CheckBool("real.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    SessionError start_error;
    ok &= CheckBool("real.start", worker->Start(&start_error), true);
    if (!start_error.ok()) {
        std::printf("real.start.detail=%ls\n", start_error.detail.c_str());
    }
    ok &= CheckBool("real.running",
                    WaitForState(*worker, SessionState::kRunning), true);
    if (worker->status().state != SessionState::kRunning) {
        const SessionStatus failed = worker->status();
        std::printf("real.running.state=%d error=%d role=%d stage=%d\n",
                    static_cast<int>(failed.state),
                    static_cast<int>(failed.error.code),
                    static_cast<int>(failed.error.ssh_role),
                    static_cast<int>(failed.error.ssh_stage));
        worker->RequestStop();
        worker->WaitForStopped(kStopWaitMs);
        return false;
    }

    ok &= CheckBool("real.jump_host",
                    jump_observed.Count() == 1 &&
                        jump_observed.GetHost() == env.jump.host,
                    true);
    ok &= CheckInt("real.jump_port",
                   static_cast<int>(jump_observed.GetPort()),
                   static_cast<int>(env.jump.port));
    // The bridge dials the jump VM's loopback, but the target host-key
    // decision must still see the logical target host and port.
    ok &= CheckBool("real.target_host",
                    target_observed.Count() == 1 &&
                        target_observed.GetHost() == env.target.host,
                    true);
    ok &= CheckInt("real.target_port",
                   static_cast<int>(target_observed.GetPort()),
                   static_cast<int>(env.target.port));
    ok &= CheckBool("real.target_loopback",
                    env.target.host == L"127.0.0.1", true);
    ok &= CheckBool("real.secrets_retained",
                    hooks.auth_secrets_cleared.load(), false);

    FrameSnapshotPtr frame = worker->TakeLatestFrame();
    ok &= CheckBool("real.frame", static_cast<bool>(frame), true);

    worker->RequestStop();
    ok &= CheckBool("real.stopped", worker->WaitForStopped(kStopWaitMs), true);
    ok &= CheckBool("real.secrets_cleared",
                    hooks.auth_secrets_cleared.load(), true);
    const SessionStatus status = worker->status();
    ok &= CheckInt("real.state", static_cast<int>(status.state),
                   static_cast<int>(SessionState::kClosed));
    ok &= CheckInt("real.end_reason", static_cast<int>(status.end_reason),
                   static_cast<int>(SessionEndReason::kUserStop));
    return ok;
}

// RC-04-2 real chain matrix. Gated by SUTTY_TEST_CHAIN_MATRIX=1 so the
// existing single-jump contract run stays unchanged unless the Ubuntu proxy
// fixtures (3128/3129/1080/1081) are expected to be available.
bool RunRc04ChainMatrix(const Env& env) {
    if (ReadEnvString("SUTTY_TEST_CHAIN_MATRIX") != "1") {
        return true;
    }
    bool ok = true;
    const std::wstring proxy_host = env.jump.host;

    auto add_proxy = [](sutty::ssh::SshProxyChainConfig& chain,
                        SshProxyType type, const std::wstring& host,
                        std::uint16_t port, bool auth) {
        chain.proxies.emplace_back();
        auto& proxy = chain.proxies.back();
        proxy.type = type;
        proxy.host = host;
        proxy.port = port;
        if (auth) {
            proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
            proxy.username = L"proxy-user";
            proxy.password = L"proxy-secret";
        }
    };

    auto make_config = [&](ObservedHost* target_observed,
                           ObservedHost* jump_observed) {
        sutty::ssh::SshSessionConfig config;
        config.endpoint.host = env.target.host;
        config.endpoint.port = env.target.port;
        config.endpoint.user = env.target.user;
        config.endpoint.connect_timeout_ms = 8000;
        config.endpoint.host_key_verifier =
            [target_observed](const sutty::ssh::HostKeyInfo& info) {
                target_observed->Record(info);
                return sutty::ssh::SshHostKeyVerdict::kAccept;
            };
        config.terminal.term = L"xterm-256color";
        config.terminal.columns = 80;
        config.terminal.rows = 24;
        FillAuth(&config.auth, env.target.auth, AuthMode::kAuto);
        (void)jump_observed;
        return config;
    };

    auto add_jump = [&](sutty::ssh::SshSessionConfig& config,
                        ObservedHost* jump_observed) {
        config.jumps.emplace_back();
        auto& jump = config.jumps.back();
        jump.endpoint = JumpEndpoint(env);
        jump.endpoint.connect_timeout_ms = 8000;
        jump.endpoint.host_key_verifier =
            [jump_observed](const sutty::ssh::HostKeyInfo& info) {
                jump_observed->Record(info);
                return sutty::ssh::SshHostKeyVerdict::kAccept;
            };
        FillAuth(&jump.auth, env.jump.auth, AuthMode::kAuto);
    };

    auto run_case = [&](const char* label,
                        sutty::ssh::SshSessionConfig config,
                        ObservedHost* target_observed,
                        ObservedHost* jump_observed,
                        unsigned expected_jumps) -> bool {
        bool case_ok = true;
        QuietObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker =
            sutty::session::detail::CreateSessionWorkerWithSshSession(
                std::move(config), sutty::ssh::CreateSshSession(), &observer,
                &hooks);
        case_ok &= CheckBool("chain.create", worker != nullptr, true);
        if (!worker) {
            return false;
        }
        SessionError start_error;
        case_ok &= CheckBool("chain.start", worker->Start(&start_error), true);
        if (!start_error.ok()) {
            std::printf("%s start_detail=%ls\n", label,
                        start_error.detail.c_str());
        }
        const bool running =
            WaitForState(*worker, SessionState::kRunning);
        if (!running) {
            const SessionStatus failed = worker->status();
            std::printf(
                "%s failed state=%d code=%d role=%d stage=%d ssh_code=%d detail=%ls\n",
                label, static_cast<int>(failed.state),
                static_cast<int>(failed.error.code),
                static_cast<int>(failed.error.ssh_role),
                static_cast<int>(failed.error.ssh_stage),
                failed.error.ssh_code, failed.error.detail.c_str());
        }
        case_ok &= CheckBool("chain.running", running, true);
        if (!running) {
            worker->RequestStop();
            worker->WaitForStopped(kStopWaitMs);
            return false;
        }
        case_ok &= CheckBool("chain.jump_count",
                             jump_observed->Count() == expected_jumps, true);
        case_ok &= CheckBool("chain.target_count",
                             target_observed->Count() == 1, true);
        if (jump_observed->Count() > 0) {
            case_ok &= CheckBool("chain.jump_host",
                                 jump_observed->GetHost() == env.jump.host,
                                 true);
            case_ok &= CheckInt("chain.jump_port",
                                static_cast<int>(jump_observed->GetPort()),
                                static_cast<int>(env.jump.port));
        }
        case_ok &= CheckBool("chain.target_host",
                             target_observed->GetHost() == env.target.host,
                             true);
        case_ok &= CheckInt("chain.target_port",
                            static_cast<int>(target_observed->GetPort()),
                            static_cast<int>(env.target.port));
        case_ok &= CheckBool("chain.frame",
                             static_cast<bool>(worker->TakeLatestFrame()),
                             true);
        worker->RequestStop();
        case_ok &= CheckBool("chain.stopped",
                             worker->WaitForStopped(kStopWaitMs), true);
        case_ok &= CheckBool("chain.secrets_cleared",
                             hooks.auth_secrets_cleared.load(), true);
        std::printf("chain_case %s ok=%d\n", label, case_ok ? 1 : 0);
        std::fflush(stdout);
        return case_ok;
    };

    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_jump(config, &jump_observed);
        ok &= run_case("jump2", std::move(config), &target_observed,
                       &jump_observed, 2);
    }
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kHttpConnect,
                  proxy_host, 3128, false);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kSocks5,
                  proxy_host, 1080, false);
        ok &= run_case("http_socks5", std::move(config), &target_observed,
                       &jump_observed, 0);
    }
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kHttpConnect,
                  proxy_host, 3128, false);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kHttpConnect,
                  proxy_host, 3129, true);
        ok &= run_case("http_challenge_retry", std::move(config),
                       &target_observed, &jump_observed, 0);
    }
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kSocks5,
                  proxy_host, 1081, true);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kHttpConnect,
                  proxy_host, 3129, true);
        ok &= run_case("socks5_auth_http_challenge_retry", std::move(config),
                       &target_observed, &jump_observed, 0);
    }
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_proxy(config.jumps[0].endpoint.proxy_chain,
                  SshProxyType::kHttpConnect, proxy_host, 3129, true);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kHttpConnect,
                  proxy_host, 3129, true);
        ok &= run_case("http_auth_jump_http_auth", std::move(config),
                       &target_observed, &jump_observed, 1);
    }
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_jump(config, &jump_observed);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kSocks5,
                  proxy_host, 1081, true);
        ok &= run_case("jump2_socks5_auth", std::move(config),
                       &target_observed, &jump_observed, 2);
    }
    // RC-04-5 §9.3: jump -> target ingress proxy -> target.
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kSocks5,
                  proxy_host, 1081, true);
        ok &= run_case("jump_socks5_auth", std::move(config),
                       &target_observed, &jump_observed, 1);
    }
    // RC-04-5 §9.3 deep chain (5 intermediate nodes):
    // HTTP Basic proxy -> jump1(password auth) -> SOCKS5 auth proxy ->
    // jump2(public-key auth) -> HTTP Basic proxy -> target.
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_proxy(config.jumps[0].endpoint.proxy_chain,
                  SshProxyType::kHttpConnect, proxy_host, 3129, true);
        add_jump(config, &jump_observed);
        add_proxy(config.jumps[1].endpoint.proxy_chain,
                  SshProxyType::kSocks5, proxy_host, 1081, true);
        FillAuth(&config.jumps[0].auth, env.jump.auth, AuthMode::kPassword);
        FillAuth(&config.jumps[1].auth, env.jump.auth, AuthMode::kPublicKey);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kHttpConnect,
                  proxy_host, 3129, true);
        ok &= run_case("deep5_mixed", std::move(config), &target_observed,
                       &jump_observed, 2);
    }

    // RC-04-3: cancel requested while the second jump verifies its host key
// stops the chain before the target is dialed and releases everything.
    {
        bool cancel_ok = true;
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_jump(config, &jump_observed);
        std::atomic<SessionWorker*> worker_ptr{nullptr};
        std::atomic<bool> fired{false};
        std::atomic<long long> stop_ms{0};
        config.jumps[1].endpoint.host_key_verifier =
            [&jump_observed, &worker_ptr, &fired, &stop_ms](
                const sutty::ssh::HostKeyInfo& info) {
                jump_observed.Record(info);
                bool expected = false;
                if (fired.compare_exchange_strong(expected, true)) {
                    const auto now =
                        std::chrono::steady_clock::now().time_since_epoch();
                    stop_ms.store(std::chrono::duration_cast<
                                      std::chrono::milliseconds>(now)
                                      .count());
                    if (SessionWorker* worker = worker_ptr.load()) {
                        worker->RequestStop();
                    }
                }
                return sutty::ssh::SshHostKeyVerdict::kAccept;
            };
        const unsigned baseline_threads = CurrentThreadCount();
        const std::size_t baseline_listeners = CurrentListenerCount();
        QuietObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker =
            sutty::session::detail::CreateSessionWorkerWithSshSession(
                std::move(config), sutty::ssh::CreateSshSession(), &observer,
                &hooks);
        cancel_ok &= CheckBool("chain_cancel.create", worker != nullptr, true);
        if (!worker) {
            ok = false;
        } else {
            worker_ptr.store(worker.get());
            SessionError start_error;
            cancel_ok &= CheckBool("chain_cancel.start",
                                   worker->Start(&start_error), true);
            cancel_ok &= CheckBool(
                "chain_cancel.closed",
                WaitForState(*worker, SessionState::kClosed, kStopWaitMs),
                true);
            const SessionStatus status = worker->status();
            cancel_ok &= CheckInt("chain_cancel.end_reason",
                                  static_cast<int>(status.end_reason),
                                  static_cast<int>(SessionEndReason::kUserStop));
            cancel_ok &= CheckBool("chain_cancel.fired", fired.load(), true);
            cancel_ok &= CheckInt("chain_cancel.jump_host_keys",
                                  static_cast<int>(jump_observed.Count()), 2);
            cancel_ok &= CheckInt("chain_cancel.target_host_keys",
                                  static_cast<int>(target_observed.Count()), 0);
            cancel_ok &= CheckBool(
                "chain_cancel.secrets_cleared",
                hooks.auth_secrets_cleared.load(), true);
            const long long stop_at = stop_ms.load();
            if (stop_at > 0) {
                cancel_ok &= CheckBool(
                    "chain_cancel.latency_bounded",
                    NowMilliseconds() - stop_at < 4000, true);
            }
            cancel_ok &= CheckBool(
                "chain_cancel.resources_released",
                WaitForResources(baseline_threads, baseline_listeners), true);
            worker->RequestStop();
            worker->WaitForStopped(kStopWaitMs);
        }
        std::printf("chain_lifecycle cancel ok=%d\n",
                    cancel_ok ? 1 : 0);
        std::fflush(stdout);
        ok &= cancel_ok;
    }

    // RC-04-3: in-place reconnect rebuilds the complete two-jump chain from
    // the first node (new sessions, bridges and listeners) while keeping the
    // tab's in-memory credentials until stop.
    {
        bool reconnect_ok = true;
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_jump(config, &jump_observed);
        const unsigned baseline_threads = CurrentThreadCount();
        const std::size_t baseline_listeners = CurrentListenerCount();
        QuietObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        hooks.reconnect_delay_scale.store(0, std::memory_order_relaxed);
        std::atomic<int> factory_calls{0};
        auto factory = [&factory_calls]() {
            factory_calls.fetch_add(1);
            return sutty::ssh::CreateSshSession();
        };
        auto worker =
            sutty::session::detail::CreateSessionWorkerWithSshSessionFactory(
                std::move(config), std::move(factory), &observer, &hooks);
        reconnect_ok &= CheckBool("chain_reconnect.create", worker != nullptr,
                                  true);
        if (!worker) {
            ok = false;
        } else {
            SessionError start_error;
            reconnect_ok &= CheckBool("chain_reconnect.start",
                                      worker->Start(&start_error), true);
            const bool running =
                WaitForState(*worker, SessionState::kRunning);
            reconnect_ok &= CheckBool("chain_reconnect.running", running, true);
            if (running) {
                reconnect_ok &= CheckInt("chain_reconnect.factory_initial",
                                         factory_calls.load(), 1);
                reconnect_ok &= CheckInt("chain_reconnect.jumps_initial",
                                         static_cast<int>(jump_observed.Count()),
                                         2);
                reconnect_ok &= CheckInt(
                    "chain_reconnect.target_initial",
                    static_cast<int>(target_observed.Count()), 1);
                hooks.reconnect_requested.store(true,
                                                std::memory_order_release);
                reconnect_ok &= CheckBool(
                    "chain_reconnect.completed",
                    WaitUntil([&hooks] {
                        return hooks.reconnect_last_ok.load(
                                   std::memory_order_relaxed) == 1 &&
                               hooks.reconnect_attempts.load(
                                   std::memory_order_relaxed) == 1;
                    }, 20000),
                    true);
                reconnect_ok &= CheckInt("chain_reconnect.factory_after",
                                         factory_calls.load(), 2);
                reconnect_ok &= CheckInt("chain_reconnect.jumps_after",
                                         static_cast<int>(jump_observed.Count()),
                                         4);
                reconnect_ok &= CheckInt(
                    "chain_reconnect.target_after",
                    static_cast<int>(target_observed.Count()), 2);
                reconnect_ok &= CheckBool(
                    "chain_reconnect.state_after",
                    worker->status().state == SessionState::kRunning, true);
                reconnect_ok &= CheckBool(
                    "chain_reconnect.secrets_retained",
                    hooks.auth_secrets_cleared.load(), false);
            }
            worker->RequestStop();
            reconnect_ok &= CheckBool(
                "chain_reconnect.stopped",
                worker->WaitForStopped(kStopWaitMs), true);
            reconnect_ok &= CheckBool(
                "chain_reconnect.secrets_cleared",
                hooks.auth_secrets_cleared.load(), true);
            reconnect_ok &= CheckBool(
                "chain_reconnect.resources_released",
                WaitForResources(baseline_threads, baseline_listeners), true);
        }
        std::printf("chain_lifecycle reconnect ok=%d\n",
                    reconnect_ok ? 1 : 0);
        std::fflush(stdout);
        ok &= reconnect_ok;
    }

    // RC-04-3: failure attribution and lifecycle cleanup on a real multi-hop
    // chain. Jump 2 authenticates with a wrong password; the error must name
    // jump 2/2 and stop before dialing the target.
    {
        bool failure_ok = true;
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_jump(config, &jump_observed);
        if (config.jumps[1].auth.password.empty()) {
            config.jumps[1].auth.method = sutty::ssh::SshAuthMethod::kPassword;
            config.jumps[1].auth.password = L"wrong-chain-password";
        } else {
            config.jumps[1].auth.password = L"wrong-chain-password";
        }
        const unsigned baseline_threads = CurrentThreadCount();
        const std::size_t baseline_listeners = CurrentListenerCount();
        QuietObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker =
            sutty::session::detail::CreateSessionWorkerWithSshSession(
                std::move(config), sutty::ssh::CreateSshSession(), &observer,
                &hooks);
        failure_ok &= CheckBool("jump2_auth.create", worker != nullptr, true);
        if (!worker) {
            ok = false;
        } else {
            SessionError start_error;
            failure_ok &= CheckBool("jump2_auth.started",
                                    worker->Start(&start_error), true);
            const bool failed =
                WaitForState(*worker, SessionState::kFailed);
            failure_ok &= CheckBool("jump2_auth.failed_state", failed, true);
            const SessionStatus status = worker->status();
            failure_ok &= CheckInt(
                "jump2_auth.stage",
                static_cast<int>(status.error.ssh_stage),
                static_cast<int>(sutty::ssh::SshStage::kAuth));
            failure_ok &= CheckInt(
                "jump2_auth.role",
                static_cast<int>(status.error.ssh_role),
                static_cast<int>(sutty::ssh::SshConnectionRole::kJump));
            failure_ok &= CheckInt("jump2_auth.jump_index",
                                   static_cast<int>(status.error.ssh_jump_index),
                                   2);
            failure_ok &= CheckInt("jump2_auth.jump_count",
                                   static_cast<int>(status.error.ssh_jump_count),
                                   2);
            failure_ok &= CheckInt(
                "jump2_auth.target_not_dialed",
                static_cast<int>(target_observed.Count()), 0);
            failure_ok &= CheckBool(
                "jump2_auth.secrets_cleared",
                hooks.auth_secrets_cleared.load(), true);
            failure_ok &= CheckBool(
                "jump2_auth.threads_clean",
                WaitForResources(baseline_threads, baseline_listeners), true);
            failure_ok &= CheckBool(
                "jump2_auth.listeners_clean",
                CurrentListenerCount() == baseline_listeners, true);
            worker->RequestStop();
            worker->WaitForStopped(kStopWaitMs);
        }
        std::printf("chain_failure jump2_auth ok=%d\n",
                    failure_ok ? 1 : 0);
        std::fflush(stdout);
        ok &= failure_ok;
    }

    // RC-04-3: target ingress chain fails on its first of two proxies; error
    // reports target proxy 1/2 and leaves no bridge/listener behind.
    {
        bool failure_ok = true;
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kHttpConnect,
                  L"127.0.0.1", 1, false);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kSocks5,
                  proxy_host, 1080, false);
        const unsigned baseline_threads = CurrentThreadCount();
        const std::size_t baseline_listeners = CurrentListenerCount();
        QuietObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker =
            sutty::session::detail::CreateSessionWorkerWithSshSession(
                std::move(config), sutty::ssh::CreateSshSession(), &observer,
                &hooks);
        failure_ok &= CheckBool("proxy_fail.create", worker != nullptr, true);
        if (!worker) {
            ok = false;
        } else {
            SessionError start_error;
            failure_ok &= CheckBool("proxy_fail.started",
                                    worker->Start(&start_error), true);
            const bool failed =
                WaitForState(*worker, SessionState::kFailed);
            failure_ok &= CheckBool("proxy_fail.failed_state", failed, true);
            const SessionStatus status = worker->status();
            failure_ok &= CheckInt(
                "proxy_fail.stage",
                static_cast<int>(status.error.ssh_stage),
                static_cast<int>(sutty::ssh::SshStage::kProxyConnect));
            failure_ok &= CheckInt(
                "proxy_fail.proxy_index",
                static_cast<int>(status.error.ssh_proxy_index), 1);
            failure_ok &= CheckInt(
                "proxy_fail.proxy_count",
                static_cast<int>(status.error.ssh_proxy_count), 2);
            failure_ok &= CheckBool(
                "proxy_fail.secrets_cleared",
                hooks.auth_secrets_cleared.load(), true);
            failure_ok &= CheckBool(
                "proxy_fail.threads_clean",
                WaitForResources(baseline_threads, baseline_listeners), true);
            failure_ok &= CheckBool(
                "proxy_fail.listeners_clean",
                CurrentListenerCount() == baseline_listeners, true);
            worker->RequestStop();
            worker->WaitForStopped(kStopWaitMs);
        }
        std::printf("chain_failure proxy_first ok=%d\n",
                    failure_ok ? 1 : 0);
        std::fflush(stdout);
        ok &= failure_ok;
    }

    // RC-04-5 §9.5/§9.6: attribution at every jump and proxy layer, public
    // FormatSshError tokens, user-facing text, secret cleanup and resource
    // release after a real multi-hop failure.
    auto format_session_error = [](const SessionError& error) {
        sutty::ssh::SshError ssh_error;
        ssh_error.role = error.ssh_role;
        ssh_error.jump_index = error.ssh_jump_index;
        ssh_error.jump_count = error.ssh_jump_count;
        ssh_error.proxy_index = error.ssh_proxy_index;
        ssh_error.proxy_count = error.ssh_proxy_count;
        ssh_error.stage = error.ssh_stage;
        ssh_error.source = error.ssh_source;
        ssh_error.failure = error.ssh_failure;
        ssh_error.code = error.ssh_code;
        ssh_error.detail = error.detail;
        return sutty::ssh::FormatSshError(ssh_error);
    };

    auto run_failure = [&](const char* label,
                           sutty::ssh::SshSessionConfig config,
                           ObservedHost* target_observed,
                           ObservedHost* jump_observed,
                           sutty::ssh::SshStage expected_stage,
                           sutty::ssh::SshConnectionRole expected_role,
                           int expected_jump_index, int expected_jump_count,
                           int expected_proxy_index, int expected_proxy_count,
                           int expected_jump_keys, int expected_target_keys,
                           const wchar_t* format_needle,
                           const wchar_t* ui_needle,
                           int expected_code = -1,
                           sutty::ssh::SshErrorSource expected_source =
                               sutty::ssh::SshErrorSource::kNone) -> bool {
        bool case_ok = true;
        const unsigned baseline_threads = CurrentThreadCount();
        const std::size_t baseline_listeners = CurrentListenerCount();
        const DWORD baseline_handles = CurrentHandleCount();
        QuietObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker =
            sutty::session::detail::CreateSessionWorkerWithSshSession(
                std::move(config), sutty::ssh::CreateSshSession(), &observer,
                &hooks);
        const std::string prefix(label);
        case_ok &= CheckBool((prefix + ".create").c_str(), worker != nullptr,
                             true);
        if (!worker) {
            return false;
        }
        SessionError start_error;
        case_ok &= CheckBool((prefix + ".start").c_str(),
                             worker->Start(&start_error), true);
        const bool failed =
            WaitForState(*worker, SessionState::kFailed, 20000);
        case_ok &= CheckBool((prefix + ".failed").c_str(), failed, true);
        const SessionStatus status = worker->status();
        case_ok &= CheckInt((prefix + ".error").c_str(),
                            static_cast<int>(status.error.code),
                            static_cast<int>(SessionErrorCode::kSshFailure));
        case_ok &= CheckInt(
            (prefix + ".end_reason").c_str(),
            static_cast<int>(status.end_reason),
            static_cast<int>(SessionEndReason::kStartFailed));
        case_ok &= CheckInt(
            (prefix + ".stage").c_str(),
            static_cast<int>(status.error.ssh_stage),
            static_cast<int>(expected_stage));
        case_ok &= CheckInt(
            (prefix + ".role").c_str(),
            static_cast<int>(status.error.ssh_role),
            static_cast<int>(expected_role));
        case_ok &= CheckInt(
            (prefix + ".jump_index").c_str(),
            static_cast<int>(status.error.ssh_jump_index),
            expected_jump_index);
        case_ok &= CheckInt(
            (prefix + ".jump_count").c_str(),
            static_cast<int>(status.error.ssh_jump_count),
            expected_jump_count);
        case_ok &= CheckInt(
            (prefix + ".proxy_index").c_str(),
            static_cast<int>(status.error.ssh_proxy_index),
            expected_proxy_index);
        case_ok &= CheckInt(
            (prefix + ".proxy_count").c_str(),
            static_cast<int>(status.error.ssh_proxy_count),
            expected_proxy_count);
        if (expected_code >= 0) {
            case_ok &= CheckInt((prefix + ".ssh_code").c_str(),
                                status.error.ssh_code, expected_code);
        }
        if (expected_source != sutty::ssh::SshErrorSource::kNone) {
            case_ok &= CheckInt(
                (prefix + ".source").c_str(),
                static_cast<int>(status.error.ssh_source),
                static_cast<int>(expected_source));
        }
        case_ok &= CheckInt(
            (prefix + ".jump_keys").c_str(),
            static_cast<int>(jump_observed->Count()), expected_jump_keys);
        case_ok &= CheckInt(
            (prefix + ".target_keys").c_str(),
            static_cast<int>(target_observed->Count()),
            expected_target_keys);
        const std::wstring format = format_session_error(status.error);
        const std::wstring ui = sutty::session::BuildStartFailureText(status);
        bool format_ok = true;
        const std::wstring format_needles(format_needle);
        std::size_t needle_start = 0;
        while (needle_start <= format_needles.size()) {
            const std::size_t separator =
                format_needles.find(L'|', needle_start);
            const std::wstring part = format_needles.substr(
                needle_start,
                separator == std::wstring::npos
                    ? std::wstring::npos
                    : separator - needle_start);
            if (!part.empty() && !ContainsW(format, part)) {
                format_ok = false;
            }
            if (separator == std::wstring::npos) {
                break;
            }
            needle_start = separator + 1;
        }
        case_ok &= CheckBool((prefix + ".format_tokens").c_str(), format_ok,
                             true);
        case_ok &= CheckBool((prefix + ".ui_text").c_str(),
                             ContainsW(ui, ui_needle), true);
        case_ok &= CheckBool(
            (prefix + ".no_secrets").c_str(),
            format.find(L"wrong-chain-password") == std::wstring::npos &&
                format.find(L"proxy-secret") == std::wstring::npos &&
                ui.find(L"wrong-chain-password") == std::wstring::npos &&
                ui.find(L"proxy-secret") == std::wstring::npos,
            true);
        case_ok &= CheckBool((prefix + ".secrets_cleared").c_str(),
                             hooks.auth_secrets_cleared.load(), true);
        const bool resources_released =
            WaitForResources(baseline_threads, baseline_listeners);
        case_ok &= CheckBool((prefix + ".resources_released").c_str(),
                             resources_released, true);
        if (!resources_released) {
            std::printf("%s resources threads=%u/%u listeners=%zu/%zu "
                        "handles=%lu/%lu\n",
                        label, CurrentThreadCount(), baseline_threads,
                        CurrentListenerCount(), baseline_listeners,
                        CurrentHandleCount(), baseline_handles);
        }
        case_ok &= CheckBool(
            (prefix + ".listeners_released").c_str(),
            CurrentListenerCount() == baseline_listeners, true);
        case_ok &= CheckBool(
            (prefix + ".handles_bounded").c_str(),
            CurrentHandleCount() <= baseline_handles + 4, true);
        worker->RequestStop();
        worker->WaitForStopped(kStopWaitMs);
        if (!case_ok) {
            std::printf(
                "%s detail state=%d role=%d stage=%d jump=%u/%u "
                "proxy=%u/%u format=%ls ui=%ls\n",
                label, static_cast<int>(status.state),
                static_cast<int>(status.error.ssh_role),
                static_cast<int>(status.error.ssh_stage),
                status.error.ssh_jump_index, status.error.ssh_jump_count,
                status.error.ssh_proxy_index, status.error.ssh_proxy_count,
                format.c_str(), ui.c_str());
        }
        std::printf("rc04_case %s ok=%d\n", label, case_ok ? 1 : 0);
        std::fflush(stdout);
        return case_ok;
    };

    // Jump 1 authentication failure: role=jump hop=1/2, jump 2/target not dialed.
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_jump(config, &jump_observed);
        FillWrongPasswordAuth(&config.jumps[0].auth);
        ok &= run_failure(
            "jump1_auth", std::move(config), &target_observed, &jump_observed,
            sutty::ssh::SshStage::kAuth, sutty::ssh::SshConnectionRole::kJump,
            1, 2, 0, 0, 1, 0, L"stage=auth", L"jump 1/2: authentication failed");
    }

    // Target authentication failure after two jumps: target via 2 jumps.
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_jump(config, &jump_observed);
        FillWrongPasswordAuth(&config.auth);
        ok &= run_failure(
            "target_auth_2jump", std::move(config), &target_observed,
            &jump_observed, sutty::ssh::SshStage::kAuth,
            sutty::ssh::SshConnectionRole::kTarget, 0, 2, 0, 0, 2, 1,
            L"stage=auth source=libssh2 code=-18 via=2",
            L"target via 2 jumps: authentication failed");
    }

    // Jump 1 ingress proxy 1/2 fails at TCP connect.
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_proxy(config.jumps[0].endpoint.proxy_chain,
                  SshProxyType::kHttpConnect, L"127.0.0.1", 1, false);
        add_proxy(config.jumps[0].endpoint.proxy_chain,
                  SshProxyType::kHttpConnect, proxy_host, 3128, false);
        add_jump(config, &jump_observed);
        ok &= run_failure(
            "jump1_proxy_first", std::move(config), &target_observed,
            &jump_observed, sutty::ssh::SshStage::kProxyConnect,
            sutty::ssh::SshConnectionRole::kJump, 1, 2, 1, 2, 0, 0,
            L"stage=proxy_connect source=winsock|role=jump hop=1/2 proxy=1/2",
            L"jump 1/2 proxy 1/2: cannot reach proxy",
            -1, sutty::ssh::SshErrorSource::kWinsock);
    }

    // Jump 2 ingress proxy 2/2 returns HTTP 502.
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_jump(config, &jump_observed);
        add_proxy(config.jumps[1].endpoint.proxy_chain,
                  SshProxyType::kHttpConnect, proxy_host, 3128, false);
        add_proxy(config.jumps[1].endpoint.proxy_chain,
                  SshProxyType::kHttpConnect, proxy_host, 22130, false);
        ok &= run_failure(
            "jump2_proxy_second", std::move(config), &target_observed,
            &jump_observed, sutty::ssh::SshStage::kProxyResponse,
            sutty::ssh::SshConnectionRole::kJump, 2, 2, 2, 2, 1, 0,
            L"stage=proxy_response source=proxy|role=jump hop=2/2 proxy=2/2",
            L"jump 2/2 proxy 2/2: proxy rejected connection",
            -1, sutty::ssh::SshErrorSource::kProxy);
    }

    // Target ingress proxy 2/2 (after two jumps) returns SOCKS5 REP=5.
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_jump(config, &jump_observed);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kHttpConnect,
                  proxy_host, 3128, false);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kSocks5,
                  proxy_host, 22132, false);
        ok &= run_failure(
            "target_proxy_second", std::move(config), &target_observed,
            &jump_observed, sutty::ssh::SshStage::kProxyResponse,
            sutty::ssh::SshConnectionRole::kTarget, 0, 2, 2, 2, 2, 0,
            L"stage=proxy_response source=proxy|via=2 proxy=2/2",
            L"target via 2 jumps proxy 2/2: proxy rejected connection",
            -1, sutty::ssh::SshErrorSource::kProxy);
    }

    // Target ingress proxy 2/2 stalls until the connect deadline expires.
    {
        ObservedHost target_observed;
        ObservedHost jump_observed;
        auto config = make_config(&target_observed, &jump_observed);
        config.endpoint.connect_timeout_ms = 2500;
        add_jump(config, &jump_observed);
        add_jump(config, &jump_observed);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kHttpConnect,
                  proxy_host, 3128, false);
        add_proxy(config.endpoint.proxy_chain, SshProxyType::kHttpConnect,
                  proxy_host, 22136, false);
        ok &= run_failure(
            "target_proxy_timeout", std::move(config), &target_observed,
            &jump_observed, sutty::ssh::SshStage::kProxyConnect,
            sutty::ssh::SshConnectionRole::kTarget, 0, 2, 2, 2, 2, 0,
            L"stage=proxy_connect source=winsock|via=2 proxy=2/2",
            L"target via 2 jumps proxy 2/2: cannot reach proxy",
            -1, sutty::ssh::SshErrorSource::kWinsock);
    }

    // Jump 1 TCP connect succeeds against a silent local listener, then the
    // SSH handshake deadline expires. The local listener is not part of the
    // worker's resources, so the baseline is taken after it starts.
    {
        LocalProxyServer stall;
        const bool stall_started = stall.Start([](SOCKET client) {
            (void)client;
            // Keep this handler thread alive while the worker waits for a
            // banner, then exits on deadline. The listener thread remains part
            // of the baseline until stall.Stop() below.
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        });
        bool stall_ok = CheckBool("jump1_timeout.listener", stall_started,
                                  true);
        if (stall_started) {
            ObservedHost target_observed;
            ObservedHost jump_observed;
            auto config = make_config(&target_observed, &jump_observed);
            add_jump(config, &jump_observed);
            add_jump(config, &jump_observed);
            config.jumps[0].endpoint.host = L"127.0.0.1";
            config.jumps[0].endpoint.port = stall.port();
            config.jumps[0].endpoint.connect_timeout_ms = 700;
            stall_ok &=
                run_failure("jump1_handshake_timeout", std::move(config),
                            &target_observed, &jump_observed,
                            sutty::ssh::SshStage::kTimeout,
                            sutty::ssh::SshConnectionRole::kJump, 1, 2, 0, 0,
                            0, 0,
                            L"stage=timeout source=libssh2|role=jump hop=1/2",
                            L"jump 1/2: connection timed out", -9,
                            sutty::ssh::SshErrorSource::kLibssh2);
        }
        stall.Stop();
        ok &= stall_ok;
    }

    // RC-04-5 §9.4: each jump and the target is prompted independently. A
    // rejection/change stops immediately and never dials later nodes.
    auto run_hostkey_failure =
        [&](const char* label, const char* fail_at,
            sutty::ssh::SshHostKeyVerdict verdict,
            sutty::ssh::SshStage expected_stage,
            const wchar_t* expected_format_location,
            const wchar_t* expected_ui_text) -> bool {
        bool case_ok = true;
        ObservedHost target_observed;
        ObservedHost jump_observed;
        std::mutex trace_mutex;
        std::vector<std::string> order;
        const std::string fail_step(fail_at);
        auto decide = [&](const std::string& step) {
            std::lock_guard<std::mutex> lock(trace_mutex);
            order.push_back(step);
            return step == fail_step
                       ? verdict
                       : sutty::ssh::SshHostKeyVerdict::kAccept;
        };
        auto install = [&](sutty::ssh::SshEndpointConfig& endpoint,
                           const char* step) {
            endpoint.host_key_verifier = [&, step](const sutty::ssh::HostKeyInfo&) {
                return decide(std::string(step));
            };
        };
        auto config = make_config(&target_observed, &jump_observed);
        add_jump(config, &jump_observed);
        add_jump(config, &jump_observed);
        install(config.jumps[0].endpoint, "jump1");
        install(config.jumps[1].endpoint, "jump2");
        install(config.endpoint, "target");

        const unsigned baseline_threads = CurrentThreadCount();
        const std::size_t baseline_listeners = CurrentListenerCount();
        const DWORD baseline_handles = CurrentHandleCount();
        QuietObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker =
            sutty::session::detail::CreateSessionWorkerWithSshSession(
                std::move(config), sutty::ssh::CreateSshSession(), &observer,
                &hooks);
        const std::string prefix(label);
        case_ok &= CheckBool((prefix + ".create").c_str(), worker != nullptr,
                             true);
        if (!worker) {
            return false;
        }
        SessionError start_error;
        case_ok &= CheckBool((prefix + ".start").c_str(),
                             worker->Start(&start_error), true);
        const bool failed =
            WaitForState(*worker, SessionState::kFailed, 20000);
        case_ok &= CheckBool((prefix + ".failed").c_str(), failed, true);
        const SessionStatus status = worker->status();
        const bool target_failed = fail_step == "target";
        const std::vector<std::string> expected_order =
            fail_step == "jump1"
                ? std::vector<std::string>{"jump1"}
                : fail_step == "jump2"
                      ? std::vector<std::string>{"jump1", "jump2"}
                      : std::vector<std::string>{"jump1", "jump2", "target"};
        std::vector<std::string> actual_order;
        {
            std::lock_guard<std::mutex> lock(trace_mutex);
            actual_order = order;
        }
        case_ok &= CheckInt(
            (prefix + ".stage").c_str(),
            static_cast<int>(status.error.ssh_stage),
            static_cast<int>(expected_stage));
        case_ok &= CheckInt(
            (prefix + ".role").c_str(),
            static_cast<int>(status.error.ssh_role),
            static_cast<int>(target_failed
                                 ? sutty::ssh::SshConnectionRole::kTarget
                                 : sutty::ssh::SshConnectionRole::kJump));
        case_ok &= CheckInt(
            (prefix + ".jump_index").c_str(),
            static_cast<int>(status.error.ssh_jump_index),
            fail_step == "jump1" ? 1 : fail_step == "jump2" ? 2 : 0);
        case_ok &= CheckInt(
            (prefix + ".jump_count").c_str(),
            static_cast<int>(status.error.ssh_jump_count), 2);
        case_ok &= CheckInt((prefix + ".proxy_index").c_str(),
                            static_cast<int>(status.error.ssh_proxy_index), 0);
        case_ok &= CheckInt((prefix + ".proxy_count").c_str(),
                            static_cast<int>(status.error.ssh_proxy_count), 0);
        case_ok &= CheckBool((prefix + ".prompt_order").c_str(),
                             actual_order == expected_order, true);
        const std::wstring format = format_session_error(status.error);
        const std::wstring ui = sutty::session::BuildStartFailureText(status);
        case_ok &= CheckBool((prefix + ".format_location").c_str(),
                             ContainsW(format, expected_format_location), true);
        case_ok &= CheckBool((prefix + ".ui_text").c_str(),
                             ContainsW(ui, expected_ui_text), true);
        case_ok &= CheckBool((prefix + ".secrets_cleared").c_str(),
                             hooks.auth_secrets_cleared.load(), true);
        case_ok &= CheckBool(
            (prefix + ".resources_released").c_str(),
            WaitForResources(baseline_threads, baseline_listeners), true);
        case_ok &= CheckBool(
            (prefix + ".listeners_released").c_str(),
            CurrentListenerCount() == baseline_listeners, true);
        case_ok &= CheckBool(
            (prefix + ".handles_bounded").c_str(),
            CurrentHandleCount() <= baseline_handles + 4, true);
        worker->RequestStop();
        worker->WaitForStopped(kStopWaitMs);
        if (!case_ok) {
            std::string actual_order_text;
            for (const std::string& step : actual_order) {
                actual_order_text += step + ",";
            }
            std::printf(
                "%s detail role=%d stage=%d jump=%u/%u order=%s format=%ls "
                "ui=%ls\n",
                label, static_cast<int>(status.error.ssh_role),
                static_cast<int>(status.error.ssh_stage),
                status.error.ssh_jump_index, status.error.ssh_jump_count,
                actual_order_text.c_str(), format.c_str(), ui.c_str());
        }
        std::printf("rc04_case %s ok=%d\n", label, case_ok ? 1 : 0);
        std::fflush(stdout);
        return case_ok;
    };

    ok &= run_hostkey_failure(
        "hostkey_jump1_reject", "jump1",
        sutty::ssh::SshHostKeyVerdict::kReject,
        sutty::ssh::SshStage::kHostKeyUnknown, L"role=jump hop=1/2",
        L"jump 1/2: host key is not trusted");
    ok &= run_hostkey_failure(
        "hostkey_jump2_changed", "jump2",
        sutty::ssh::SshHostKeyVerdict::kChanged,
        sutty::ssh::SshStage::kHostKeyChanged, L"role=jump hop=2/2",
        L"jump 2/2: host key changed");
    ok &= run_hostkey_failure(
        "hostkey_target_changed", "target",
        sutty::ssh::SshHostKeyVerdict::kChanged,
        sutty::ssh::SshStage::kHostKeyChanged, L"via=2",
        L"target via 2 jumps: host key changed");
    return ok;
}

bool RunReconnectCase(const Env& env) {
    ObservedHost target_observed;
    ObservedHost jump_observed;
    QuietObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.reconnect_delay_scale.store(0, std::memory_order_relaxed);
    std::atomic<int> factory_calls{0};
    sutty::ssh::SshSessionConfig config =
        MakeConfig(env, &target_observed, &jump_observed, false, false);
    auto factory = [&factory_calls]() {
        factory_calls.fetch_add(1);
        return sutty::ssh::CreateSshSession();
    };
    auto worker =
        sutty::session::detail::CreateSessionWorkerWithSshSessionFactory(
            std::move(config), std::move(factory), &observer, &hooks);
    bool ok = CheckBool("reconnect.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    const unsigned baseline_threads = CurrentThreadCount();
    const std::size_t baseline_listeners = CurrentListenerCount();
    SessionError start_error;
    ok &= CheckBool("reconnect.start", worker->Start(&start_error), true);
    ok &= CheckBool("reconnect.running",
                    WaitForState(*worker, SessionState::kRunning), true);
    if (worker->status().state != SessionState::kRunning) {
        worker->RequestStop();
        worker->WaitForStopped(kStopWaitMs);
        return false;
    }
    ok &= CheckInt("reconnect.factory_initial", factory_calls.load(), 1);

    FrameSnapshotPtr initial = WaitForFrameIf(*worker,
        [](const FrameSnapshot& frame) {
            return frame.full_repaint && frame.screen.rows == 24 &&
                   frame.screen.cols == 80;
        });
    ok &= CheckBool("reconnect.initial_frame", initial != nullptr, true);
    if (!initial) {
        worker->RequestStop();
        worker->WaitForStopped(kStopWaitMs);
        return false;
    }
    const std::uint64_t initial_generation = initial->generation;

    SessionError resize_error;
    ok &= CheckBool("reconnect.resize_post",
                    worker->PostResize(100, 30, &resize_error), true);
    FrameSnapshotPtr resized = WaitForFrameIf(*worker,
        [initial_generation](const FrameSnapshot& frame) {
            return frame.generation > initial_generation &&
                   frame.screen.rows == 30 && frame.screen.cols == 100;
        });
    ok &= CheckBool("reconnect.resize_frame", resized != nullptr, true);
    if (!resized) {
        worker->RequestStop();
        worker->WaitForStopped(kStopWaitMs);
        return false;
    }
    const std::uint64_t resized_generation = resized->generation;

    hooks.reconnect_requested.store(true, std::memory_order_release);
    ok &= CheckBool(
        "reconnect.completed",
        WaitUntil([&hooks] {
            return hooks.reconnect_last_ok.load(std::memory_order_relaxed) ==
                       1 &&
                   hooks.reconnect_attempts.load(std::memory_order_relaxed) ==
                       1;
        }, 20000),
        true);
    ok &= CheckInt("reconnect.factory_after", factory_calls.load(), 2);
    ok &= CheckBool("reconnect.state_after",
                    worker->status().state == SessionState::kRunning, true);
    ok &= CheckBool("reconnect.secret_retained",
                    hooks.auth_secrets_cleared.load(), false);

    FrameSnapshotPtr reconnected = WaitForFrameIf(*worker,
        [resized_generation](const FrameSnapshot& frame) {
            return frame.generation > resized_generation &&
                   frame.full_repaint && frame.screen.rows == 30 &&
                   frame.screen.cols == 100;
        });
    ok &= CheckBool("reconnect.full_frame", reconnected != nullptr, true);
    if (reconnected) {
        ok &= CheckInt("reconnect.frame_rows",
                       static_cast<int>(reconnected->screen.rows), 30);
        ok &= CheckInt("reconnect.frame_cols",
                       static_cast<int>(reconnected->screen.cols), 100);
    }

    worker->RequestStop();
    ok &= CheckBool("reconnect.stopped",
                    worker->WaitForStopped(kStopWaitMs), true);
    ok &= CheckBool("reconnect.secrets_cleared",
                    hooks.auth_secrets_cleared.load(), true);
    ok &= CheckBool(
        "reconnect.resources_released",
        WaitForResources(baseline_threads, baseline_listeners), true);
    return ok;
}

bool RunDirectBreakCase(const Env& env) {
    QuietObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.reconnect_delay_scale.store(1, std::memory_order_relaxed);
    std::atomic<int> factory_calls{0};

    sutty::ssh::SshSessionConfig config;
    config.endpoint.host = env.jump.host;
    config.endpoint.port = env.jump.port;
    config.endpoint.user = env.jump.user;
    config.endpoint.connect_timeout_ms = 5000;
    config.endpoint.keepalive.idle_ms = 1000;
    config.endpoint.keepalive.interval_ms = 1000;
    config.endpoint.keepalive.retry_count = 3;
    config.endpoint.host_key_verifier =
        [](const sutty::ssh::HostKeyInfo&) {
            return sutty::ssh::SshHostKeyVerdict::kAccept;
        };
    config.terminal.term = L"xterm-256color";
    config.terminal.columns = 80;
    config.terminal.rows = 24;
    FillAuth(&config.auth, env.jump.auth, AuthMode::kAuto);

    auto factory = [&factory_calls]() {
        factory_calls.fetch_add(1);
        return sutty::ssh::CreateSshSession();
    };
    auto worker =
        sutty::session::detail::CreateSessionWorkerWithSshSessionFactory(
            std::move(config), std::move(factory), &observer, &hooks);
    bool ok = CheckBool("real_break.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    ok &= CheckBool("real_break.start", worker->Start(nullptr), true);
    ok &= CheckBool("real_break.running",
                    WaitForState(*worker, SessionState::kRunning), true);
    if (worker->status().state != SessionState::kRunning) {
        worker->RequestStop();
        worker->WaitForStopped(kStopWaitMs);
        return false;
    }
    FrameSnapshotPtr initial = WaitForFrameIf(*worker,
        [](const FrameSnapshot& frame) {
            return frame.full_repaint && frame.screen.rows == 24 &&
                   frame.screen.cols == 80;
        });
    ok &= CheckBool("real_break.initial_frame", initial != nullptr, true);
    if (!initial) {
        worker->RequestStop();
        worker->WaitForStopped(kStopWaitMs);
        return false;
    }
    const std::uint64_t initial_generation = initial->generation;
    std::printf("real_break ready=1 baseline_generation=%llu\n",
                static_cast<unsigned long long>(initial_generation));
    std::fflush(stdout);

    ok &= CheckBool(
        "real_break.attempt_seen",
        WaitUntil([&hooks] {
            return hooks.reconnect_attempts.load(std::memory_order_relaxed) >=
                   1;
        }, 30000),
        true);
    ok &= CheckBool(
        "real_break.recovered",
        WaitForState(*worker, SessionState::kRunning, 45000), true);
    ok &= CheckBool("real_break.factory_after",
                    factory_calls.load() >= 2, true);
    FrameSnapshotPtr recovered = WaitForFrameIf(*worker,
        [initial_generation](const FrameSnapshot& frame) {
            return frame.generation > initial_generation &&
                   frame.full_repaint && frame.screen.rows == 24 &&
                   frame.screen.cols == 80;
        });
    ok &= CheckBool("real_break.full_frame", recovered != nullptr, true);
    std::printf("real_break attempts=%d factory=%d\n",
                hooks.reconnect_attempts.load(), factory_calls.load());
    std::fflush(stdout);

    worker->RequestStop();
    ok &= CheckBool("real_break.stopped",
                    worker->WaitForStopped(kStopWaitMs), true);
    return ok;
}

bool RunDirectTcpipFailureCase(const Env& env) {
    ObservedHost target_observed;
    ObservedHost jump_observed;
    QuietObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    sutty::ssh::SshSessionConfig config =
        MakeConfig(env, &target_observed, &jump_observed, true, false);
    auto worker = sutty::session::detail::CreateSessionWorkerWithSshSession(
        std::move(config), sutty::ssh::CreateSshSession(), &observer, &hooks);
    bool ok = CheckBool("failure.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    SessionError start_error;
    ok &= CheckBool("failure.start", worker->Start(&start_error), true);
    const bool failed = WaitUntil([&worker] {
        return worker->status().state == SessionState::kFailed;
    }, kStartWaitMs);
    ok &= CheckBool("failure.failed", failed, true);
    const SessionStatus status = worker->status();
    ok &= CheckInt("failure.error", static_cast<int>(status.error.code),
                   static_cast<int>(SessionErrorCode::kSshFailure));
    ok &= CheckInt("failure.role", static_cast<int>(status.error.ssh_role),
                   static_cast<int>(sutty::ssh::SshConnectionRole::kJump));
    ok &= CheckInt("failure.stage", static_cast<int>(status.error.ssh_stage),
                   static_cast<int>(sutty::ssh::SshStage::kDirectTcpip));
    ok &= CheckBool("failure.target_not_connected",
                    target_observed.Count() == 0, true);
    ok &= CheckBool("failure.secrets_cleared",
                    hooks.auth_secrets_cleared.load(), true);
    worker->RequestStop();
    worker->WaitForStopped(kStopWaitMs);
    return ok;
}

bool RunProxyRouteFailureCase(const Env& env, const ProxyEnv& proxy) {
    ProxyEnv dead_proxy = proxy;
    dead_proxy.port = 1;
    ObservedHost target_observed;
    ObservedHost jump_observed;
    QuietObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    sutty::ssh::SshSessionConfig config =
        MakeConfig(env, &target_observed, &jump_observed, false, false,
                   AuthMode::kAuto, AuthMode::kAuto, &dead_proxy);
    bool ok = CheckBool("proxy_route.target_proxy_none",
                        config.endpoint.proxy_chain.proxies.empty(),
                        true);
    ok &= CheckBool("proxy_route.jump_proxy_type",
                    FirstProxy(config.jumps[0].endpoint).type == dead_proxy.type, true);
    ok &= CheckInt("proxy_route.jump_proxy_port",
                   static_cast<int>(FirstProxy(config.jumps[0].endpoint).port), 1);
    auto worker = sutty::session::detail::CreateSessionWorkerWithSshSession(
        std::move(config), sutty::ssh::CreateSshSession(), &observer, &hooks);
    ok &= CheckBool("proxy_route.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    SessionError start_error;
    ok &= CheckBool("proxy_route.start", worker->Start(&start_error), true);
    const bool failed = WaitUntil([&worker] {
        return worker->status().state == SessionState::kFailed;
    }, kStartWaitMs);
    ok &= CheckBool("proxy_route.failed", failed, true);
    const SessionStatus status = worker->status();
    ok &= CheckInt("proxy_route.error", static_cast<int>(status.error.code),
                   static_cast<int>(SessionErrorCode::kSshFailure));
    ok &= CheckInt("proxy_route.role", static_cast<int>(status.error.ssh_role),
                   static_cast<int>(sutty::ssh::SshConnectionRole::kJump));
    ok &= CheckInt("proxy_route.stage", static_cast<int>(status.error.ssh_stage),
                   static_cast<int>(sutty::ssh::SshStage::kProxyConnect));
    ok &= CheckBool("proxy_route.jump_not_observed",
                    jump_observed.Count() == 0, true);
    ok &= CheckBool("proxy_route.target_not_observed",
                    target_observed.Count() == 0, true);
    ok &= CheckBool("proxy_route.secrets_cleared",
                    hooks.auth_secrets_cleared.load(), true);
    worker->RequestStop();
    worker->WaitForStopped(kStopWaitMs);
    return ok;
}

bool RunAuthFailureCase(const Env& env, bool jump_failure,
                        const char* case_name) {
    ObservedHost target_observed;
    ObservedHost jump_observed;
    QuietObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    sutty::ssh::SshSessionConfig config =
        MakeConfig(env, &target_observed, &jump_observed, false, false);
    if (jump_failure) {
        FillWrongPasswordAuth(&config.jumps[0].auth);
    } else {
        FillWrongPasswordAuth(&config.auth);
    }

    char label[96];
    auto check_bool = [&](const char* field, bool actual, bool expected) {
        std::snprintf(label, sizeof(label), "%s.%s", case_name, field);
        return CheckBool(label, actual, expected);
    };
    auto check_int = [&](const char* field, int actual, int expected) {
        std::snprintf(label, sizeof(label), "%s.%s", case_name, field);
        return CheckInt(label, actual, expected);
    };

    auto worker = sutty::session::detail::CreateSessionWorkerWithSshSession(
        std::move(config), sutty::ssh::CreateSshSession(), &observer, &hooks);
    bool ok = check_bool("create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    SessionError start_error;
    ok &= check_bool("start", worker->Start(&start_error), true);
    const bool failed = WaitUntil([&worker] {
        return worker->status().state == SessionState::kFailed;
    }, kStartWaitMs);
    ok &= check_bool("failed", failed, true);
    const SessionStatus status = worker->status();
    ok &= check_int("state", static_cast<int>(status.state),
                    static_cast<int>(SessionState::kFailed));
    ok &= check_int("end_reason", static_cast<int>(status.end_reason),
                    static_cast<int>(SessionEndReason::kStartFailed));
    ok &= check_int("error", static_cast<int>(status.error.code),
                    static_cast<int>(SessionErrorCode::kSshFailure));
    ok &= check_int(
        "role", static_cast<int>(status.error.ssh_role),
        static_cast<int>(jump_failure ? sutty::ssh::SshConnectionRole::kJump
                                      : sutty::ssh::SshConnectionRole::kTarget));
    ok &= check_int("stage", static_cast<int>(status.error.ssh_stage),
                    static_cast<int>(SshStage::kAuth));
    ok &= check_int("source", static_cast<int>(status.error.ssh_source),
                    static_cast<int>(SshErrorSource::kLibssh2));
    ok &= check_int("code", status.error.ssh_code, -18);
    ok &= check_int("jump_host_keys", static_cast<int>(jump_observed.Count()),
                    1);
    ok &= check_int("target_host_keys",
                    static_cast<int>(target_observed.Count()),
                    jump_failure ? 0 : 1);
    ok &= check_bool("secrets_cleared",
                     hooks.auth_secrets_cleared.load(), true);
    worker->RequestStop();
    worker->WaitForStopped(kStopWaitMs);
    return ok;
}

bool RunProxyFailureCase(const Env& env, const ProxyEnv& proxy,
                         const char* case_name, SshStage expected_stage,
                         SshErrorSource expected_source, int expected_code,
                         LocalProxyServer* server) {
    ObservedHost target_observed;
    ObservedHost jump_observed;
    QuietObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    sutty::ssh::SshSessionConfig config =
        MakeConfig(env, &target_observed, &jump_observed, false, false,
                   AuthMode::kAuto, AuthMode::kAuto, &proxy);

    char label[96];
    auto check_bool = [&](const char* field, bool actual, bool expected) {
        std::snprintf(label, sizeof(label), "%s.%s", case_name, field);
        return CheckBool(label, actual, expected);
    };
    auto check_int = [&](const char* field, int actual, int expected) {
        std::snprintf(label, sizeof(label), "%s.%s", case_name, field);
        return CheckInt(label, actual, expected);
    };

    bool ok = check_bool("target_proxy_none",
                         config.endpoint.proxy_chain.proxies.empty(),
                         true);
    ok &= check_bool("jump_proxy_type",
                     FirstProxy(config.jumps[0].endpoint).type == proxy.type, true);
    ok &= check_bool("jump_proxy_host",
                     FirstProxy(config.jumps[0].endpoint).host == proxy.host, true);
    ok &= check_int("jump_proxy_port",
                    static_cast<int>(FirstProxy(config.jumps[0].endpoint).port),
                    static_cast<int>(proxy.port));
    ok &= check_bool("jump_proxy_auth",
                     FirstProxy(config.jumps[0].endpoint).auth_method ==
                         proxy.auth_method,
                     true);

    auto worker = sutty::session::detail::CreateSessionWorkerWithSshSession(
        std::move(config), sutty::ssh::CreateSshSession(), &observer, &hooks);
    ok &= check_bool("create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    SessionError start_error;
    ok &= check_bool("start", worker->Start(&start_error), true);
    const bool failed = WaitUntil([&worker] {
        return worker->status().state == SessionState::kFailed;
    }, kStartWaitMs);
    ok &= check_bool("failed", failed, true);
    const SessionStatus status = worker->status();
    ok &= check_int("state", static_cast<int>(status.state),
                    static_cast<int>(SessionState::kFailed));
    ok &= check_int("end_reason", static_cast<int>(status.end_reason),
                    static_cast<int>(SessionEndReason::kStartFailed));
    ok &= check_int("error", static_cast<int>(status.error.code),
                    static_cast<int>(SessionErrorCode::kSshFailure));
    ok &= check_int("role", static_cast<int>(status.error.ssh_role),
                    static_cast<int>(sutty::ssh::SshConnectionRole::kJump));
    ok &= check_int("stage", static_cast<int>(status.error.ssh_stage),
                    static_cast<int>(expected_stage));
    ok &= check_int("source", static_cast<int>(status.error.ssh_source),
                    static_cast<int>(expected_source));
    ok &= check_int("code", status.error.ssh_code, expected_code);
    ok &= check_bool("jump_not_observed", jump_observed.Count() == 0, true);
    ok &= check_bool("target_not_observed",
                     target_observed.Count() == 0, true);
    ok &= check_bool("secrets_cleared",
                     hooks.auth_secrets_cleared.load(), true);
    if (server != nullptr) {
        ok &= check_int("server_accepted", server->accepted(), 1);
        ok &= check_bool("server_done", server->WaitDone(3000), true);
    }
    worker->RequestStop();
    worker->WaitForStopped(kStopWaitMs);
    return ok;
}

bool ReadSocks5Greeting(SOCKET socket) {
    std::string head;
    if (!RecvExact(socket, 2, &head) || head[0] != 0x05) {
        return false;
    }
    const std::size_t method_count =
        static_cast<unsigned char>(head[1]);
    if (method_count == 0) {
        return false;
    }
    std::string methods;
    return RecvExact(socket, method_count, &methods);
}

bool ReadSocks5Auth(SOCKET socket) {
    std::string head;
    if (!RecvExact(socket, 2, &head) || head[0] != 0x01) {
        return false;
    }
    const std::size_t username_length =
        static_cast<unsigned char>(head[1]);
    if (username_length == 0) {
        return false;
    }
    std::string username;
    if (!RecvExact(socket, username_length, &username)) {
        return false;
    }
    std::string length_byte;
    if (!RecvExact(socket, 1, &length_byte)) {
        return false;
    }
    const std::size_t password_length =
        static_cast<unsigned char>(length_byte[0]);
    if (password_length == 0) {
        return false;
    }
    std::string password;
    return RecvExact(socket, password_length, &password);
}

bool ReadSocks5Connect(SOCKET socket) {
    std::string head;
    if (!RecvExact(socket, 3, &head) || head[0] != 0x05 ||
        head[1] != 0x01 || head[2] != 0x00) {
        return false;
    }
    std::string atyp_byte;
    if (!RecvExact(socket, 1, &atyp_byte)) {
        return false;
    }
    const int atyp = static_cast<unsigned char>(atyp_byte[0]);
    std::string address;
    if (atyp == 0x01) {
        if (!RecvExact(socket, 4, &address)) {
            return false;
        }
    } else if (atyp == 0x04) {
        if (!RecvExact(socket, 16, &address)) {
            return false;
        }
    } else if (atyp == 0x03) {
        std::string length_byte;
        if (!RecvExact(socket, 1, &length_byte)) {
            return false;
        }
        const std::size_t length =
            static_cast<unsigned char>(length_byte[0]);
        if (length == 0 || !RecvExact(socket, length, &address)) {
            return false;
        }
    } else {
        return false;
    }
    std::string port;
    return RecvExact(socket, 2, &port);
}

bool SendSocks5Method(SOCKET socket, int method) {
    std::string reply;
    reply.push_back(0x05);
    reply.push_back(static_cast<char>(method & 0xff));
    return SendSocketAll(socket, reply);
}

bool SendSocks5AuthReply(SOCKET socket, int status) {
    std::string reply;
    reply.push_back(0x01);
    reply.push_back(static_cast<char>(status & 0xff));
    return SendSocketAll(socket, reply);
}

bool SendSocks5Reply(SOCKET socket, int rep) {
    std::string reply;
    reply.push_back(0x05);
    reply.push_back(static_cast<char>(rep & 0xff));
    reply.push_back(0x00);
    reply.push_back(0x01);
    reply.append(4, '\0');
    reply.append(2, '\0');
    return SendSocketAll(socket, reply);
}

void HttpProxyReplyHandler(SOCKET client, std::string_view response) {
    std::string request;
    if (ReadHttpHeaders(client, &request)) {
        SendSocketAll(client, response);
    }
}

void Socks5AuthRejectHandler(SOCKET client) {
    if (!ReadSocks5Greeting(client) || !SendSocks5Method(client, 0x02) ||
        !ReadSocks5Auth(client)) {
        return;
    }
    SendSocks5AuthReply(client, 0x01);
}

void Socks5ProtocolErrorHandler(SOCKET client) {
    if (!ReadSocks5Greeting(client)) {
        return;
    }
    std::string reply;
    reply.push_back(0x04);
    reply.push_back(0x00);
    SendSocketAll(client, reply);
}

void Socks5ResponseErrorHandler(SOCKET client) {
    if (!ReadSocks5Greeting(client) || !SendSocks5Method(client, 0x00) ||
        !ReadSocks5Connect(client)) {
        return;
    }
    SendSocks5Reply(client, 0x05);
}

ProxyEnv LocalProxy(SshProxyType type, std::uint16_t port) {
    ProxyEnv proxy;
    proxy.available = true;
    proxy.type = type;
    proxy.host = L"127.0.0.1";
    proxy.port = port;
    return proxy;
}

bool RunHttpProxyAuthFailureCase(const Env& env) {
    ProxyEnv wrong = env.proxy;
    wrong.password = L"p2-05c-c3-wrong-proxy-secret";
    return RunProxyFailureCase(env, wrong, "http_proxy_auth",
                               SshStage::kProxyAuth,
                               SshErrorSource::kProxy, 407, nullptr);
}

bool RunHttpProxyResponseFailureCase(const Env& env) {
    LocalProxyServer server;
    if (!server.Start([](SOCKET client) {
            HttpProxyReplyHandler(
                client,
                "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n");
        })) {
        return false;
    }
    const ProxyEnv proxy =
        LocalProxy(SshProxyType::kHttpConnect, server.port());
    return RunProxyFailureCase(env, proxy, "http_proxy_response",
                               SshStage::kProxyResponse,
                               SshErrorSource::kProxy, 403, &server);
}

bool RunHttpProxyProtocolFailureCase(const Env& env) {
    LocalProxyServer server;
    if (!server.Start([](SOCKET client) {
            HttpProxyReplyHandler(client, "NOT-HTTP\r\nX: y\r\n\r\n");
        })) {
        return false;
    }
    const ProxyEnv proxy =
        LocalProxy(SshProxyType::kHttpConnect, server.port());
    return RunProxyFailureCase(env, proxy, "http_proxy_protocol",
                               SshStage::kProxyProtocol,
                               SshErrorSource::kProxy, 0, &server);
}

bool RunSocks5ProxyAuthFailureCase(const Env& env) {
    LocalProxyServer server;
    if (!server.Start(Socks5AuthRejectHandler)) {
        return false;
    }
    ProxyEnv proxy =
        LocalProxy(SshProxyType::kSocks5, server.port());
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy.username = L"proxy-user";
    proxy.password = L"p2-05c-c3-socks-dummy-password";
    return RunProxyFailureCase(env, proxy, "socks5_proxy_auth",
                               SshStage::kProxyAuth,
                               SshErrorSource::kProxy, 1, &server);
}

bool RunSocks5ProxyResponseFailureCase(const Env& env) {
    LocalProxyServer server;
    if (!server.Start(Socks5ResponseErrorHandler)) {
        return false;
    }
    const ProxyEnv proxy =
        LocalProxy(SshProxyType::kSocks5, server.port());
    return RunProxyFailureCase(env, proxy, "socks5_proxy_response",
                               SshStage::kProxyResponse,
                               SshErrorSource::kProxy, 5, &server);
}

bool RunSocks5ProxyProtocolFailureCase(const Env& env) {
    LocalProxyServer server;
    if (!server.Start(Socks5ProtocolErrorHandler)) {
        return false;
    }
    const ProxyEnv proxy =
        LocalProxy(SshProxyType::kSocks5, server.port());
    return RunProxyFailureCase(env, proxy, "socks5_proxy_protocol",
                               SshStage::kProxyProtocol,
                               SshErrorSource::kProxy, 0, &server);
}

bool RunProxyFailureMatrix(const Env& env) {
    bool ok = true;
    int http_auth = -1;
    if (env.proxy.available &&
        env.proxy.type == SshProxyType::kHttpConnect &&
        env.proxy.auth_method == SshProxyAuthMethod::kUsernamePassword) {
        http_auth = RunHttpProxyAuthFailureCase(env) ? 1 : 0;
        ok &= http_auth == 1;
    }

    const int http_response =
        RunHttpProxyResponseFailureCase(env) ? 1 : 0;
    const int http_protocol =
        RunHttpProxyProtocolFailureCase(env) ? 1 : 0;
    const int socks_auth =
        RunSocks5ProxyAuthFailureCase(env) ? 1 : 0;
    const int socks_response =
        RunSocks5ProxyResponseFailureCase(env) ? 1 : 0;
    const int socks_protocol =
        RunSocks5ProxyProtocolFailureCase(env) ? 1 : 0;
    ok &= http_response == 1 && http_protocol == 1 && socks_auth == 1 &&
          socks_response == 1 && socks_protocol == 1;

    std::printf(
        "proxy_failure_matrix http_auth=%d http_response=%d "
        "http_protocol=%d socks_auth=%d socks_response=%d "
        "socks_protocol=%d\n",
        http_auth, http_response, http_protocol, socks_auth, socks_response,
        socks_protocol);
    return ok;
}

bool RunTargetHostKeyFailureCase(const Env& env) {
    ObservedHost target_observed;
    ObservedHost jump_observed;
    QuietObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    sutty::ssh::SshSessionConfig config =
        MakeConfig(env, &target_observed, &jump_observed, false, true);
    auto worker = sutty::session::detail::CreateSessionWorkerWithSshSession(
        std::move(config), sutty::ssh::CreateSshSession(), &observer, &hooks);
    bool ok = CheckBool("hostkey.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    SessionError start_error;
    ok &= CheckBool("hostkey.start", worker->Start(&start_error), true);
    const bool failed = WaitUntil([&worker] {
        return worker->status().state == SessionState::kFailed;
    }, kStartWaitMs);
    ok &= CheckBool("hostkey.failed", failed, true);
    const SessionStatus status = worker->status();
    ok &= CheckInt("hostkey.error", static_cast<int>(status.error.code),
                   static_cast<int>(SessionErrorCode::kSshFailure));
    ok &= CheckInt("hostkey.role", static_cast<int>(status.error.ssh_role),
                   static_cast<int>(sutty::ssh::SshConnectionRole::kTarget));
    ok &= CheckInt("hostkey.stage", static_cast<int>(status.error.ssh_stage),
                   static_cast<int>(sutty::ssh::SshStage::kHostKeyUnknown));
    ok &= CheckBool("hostkey.target_observed",
                    target_observed.Count() == 1, true);
    ok &= CheckBool("hostkey.secrets_cleared",
                    hooks.auth_secrets_cleared.load(), true);
    worker->RequestStop();
    worker->WaitForStopped(kStopWaitMs);
    return ok;
}

// P2-05c-4a: cancel is requested from a real host-key verifier. Jump-key
// cancellation must never reach the bridge/target; target-key cancellation
// has already exercised the bridge and target socket. Both must end as a
// user stop with all credentials cleared and no worker thread/listener left.
bool RunCancelAtHostKeyCase(const Env& env, bool at_jump,
                            long long* latency_ms) {
    *latency_ms = -1;
    ObservedHost target_observed;
    ObservedHost jump_observed;
    QuietObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    CancelTrigger cancel;
    cancel.at_jump.store(at_jump);
    cancel.at_target.store(!at_jump);
    sutty::ssh::SshSessionConfig config =
        MakeConfig(env, &target_observed, &jump_observed, false, false,
                   AuthMode::kAuto, AuthMode::kAuto, nullptr, &cancel);
    auto worker = sutty::session::detail::CreateSessionWorkerWithSshSession(
        std::move(config), sutty::ssh::CreateSshSession(), &observer, &hooks);
    const char* label = at_jump ? "cancel_jump" : "cancel_target";
    bool ok = CheckBool((std::string(label) + ".create").c_str(),
                        worker != nullptr, true);
    if (!worker) {
        return false;
    }

    const unsigned baseline_threads = CurrentThreadCount();
    const std::size_t baseline_listeners = CurrentListenerCount();
    const DWORD baseline_handles = CurrentHandleCount();
    cancel.worker.store(worker.get());

    SessionError start_error;
    ok &= CheckBool((std::string(label) + ".start").c_str(),
                    worker->Start(&start_error), true);
    const bool closed = WaitForState(*worker, SessionState::kClosed,
                                     kStopWaitMs);
    ok &= CheckBool((std::string(label) + ".closed").c_str(), closed, true);
    const SessionStatus status = worker->status();
    ok &= CheckInt((std::string(label) + ".state").c_str(),
                   static_cast<int>(status.state),
                   static_cast<int>(SessionState::kClosed));
    ok &= CheckInt((std::string(label) + ".end_reason").c_str(),
                   static_cast<int>(status.end_reason),
                   static_cast<int>(SessionEndReason::kUserStop));
    ok &= CheckInt((std::string(label) + ".error").c_str(),
                   static_cast<int>(status.error.code),
                   static_cast<int>(SessionErrorCode::kNone));
    ok &= CheckBool((std::string(label) + ".fired").c_str(),
                    cancel.fired.load(), true);
    ok &= CheckBool((std::string(label) + ".jump_host_keys").c_str(),
                    jump_observed.Count() == 1, true);
    if (at_jump) {
        ok &= CheckBool((std::string(label) + ".target_host_keys").c_str(),
                        target_observed.Count() == 0, true);
    } else {
        ok &= CheckBool((std::string(label) + ".target_host_keys").c_str(),
                        target_observed.Count() == 1, true);
    }
    ok &= CheckBool((std::string(label) + ".secrets_cleared").c_str(),
                    hooks.auth_secrets_cleared.load(), true);

    const long long stop_ms = cancel.stop_ms.load();
    if (stop_ms > 0) {
        *latency_ms = NowMilliseconds() - stop_ms;
        ok &= CheckBool((std::string(label) + ".latency_bounded").c_str(),
                        *latency_ms >= 0 && *latency_ms < 4000, true);
    }
    ok &= CheckBool((std::string(label) + ".threads_released").c_str(),
                    WaitForResources(baseline_threads, baseline_listeners),
                    true);
    ok &= CheckBool((std::string(label) + ".listeners_released").c_str(),
                    CurrentListenerCount() == baseline_listeners, true);
    const DWORD handles_after_stop = CurrentHandleCount();
    ok &= CheckBool((std::string(label) + ".handles_bounded").c_str(),
                    handles_after_stop <= baseline_handles + 4, true);

    worker->RequestStop();
    worker->WaitForStopped(kStopWaitMs);
    worker.reset();
    return ok;
}

bool RunRunningCancelCycle(const Env& env, unsigned baseline_threads,
                           std::size_t baseline_listeners) {
    ObservedHost target_observed;
    ObservedHost jump_observed;
    QuietObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    sutty::ssh::SshSessionConfig config =
        MakeConfig(env, &target_observed, &jump_observed, false, false);
    auto worker = sutty::session::detail::CreateSessionWorkerWithSshSession(
        std::move(config), sutty::ssh::CreateSshSession(), &observer, &hooks);
    bool ok = CheckBool("cancel_cycle.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    SessionError start_error;
    ok &= CheckBool("cancel_cycle.start", worker->Start(&start_error), true);
    ok &= CheckBool("cancel_cycle.running",
                    WaitForState(*worker, SessionState::kRunning), true);
    if (worker->status().state != SessionState::kRunning) {
        worker->RequestStop();
        worker->WaitForStopped(kStopWaitMs);
        return false;
    }
    FrameSnapshotPtr frame = worker->TakeLatestFrame();
    ok &= CheckBool("cancel_cycle.frame", static_cast<bool>(frame), true);
    ok &= CheckBool("cancel_cycle.secrets_retained",
                    hooks.auth_secrets_cleared.load(), false);

    worker->RequestStop();
    ok &= CheckBool("cancel_cycle.stopped",
                    worker->WaitForStopped(kStopWaitMs), true);
    ok &= CheckBool("cancel_cycle.secrets_cleared",
                    hooks.auth_secrets_cleared.load(), true);
    const SessionStatus status = worker->status();
    ok &= CheckInt("cancel_cycle.state", static_cast<int>(status.state),
                   static_cast<int>(SessionState::kClosed));
    ok &= CheckInt("cancel_cycle.end_reason",
                   static_cast<int>(status.end_reason),
                   static_cast<int>(SessionEndReason::kUserStop));
    ok &= CheckBool("cancel_cycle.threads_released",
                    WaitForResources(baseline_threads, baseline_listeners),
                    true);
    worker.reset();
    return ok;
}

// Eight real start/running/stop cycles are the same fan-out count as the
// Phase 2 gate. Resource counts are taken at rest so a thread, listener or
// handle retained by one worker cannot hide behind the next session.
bool RunCancelRunningCycles(const Env& env, unsigned cycles) {
    const unsigned baseline_threads = CurrentThreadCount();
    const std::size_t baseline_listeners = CurrentListenerCount();
    bool ok = CheckBool("cancel_cycle.baseline.threads",
                        baseline_threads != ~0u, true);
    ok &= CheckBool("cancel_cycle.baseline.listeners",
                    baseline_listeners != static_cast<std::size_t>(-1), true);
    if (!ok) {
        return false;
    }

    ok &= CheckBool("cancel_cycle.warmup",
                    RunRunningCancelCycle(env, baseline_threads,
                                          baseline_listeners), true);
    if (!ok) {
        return false;
    }
    const DWORD handles_before = CurrentHandleCount();
    for (unsigned i = 0; i < cycles; ++i) {
        ok &= CheckBool("cancel_cycle.run",
                        RunRunningCancelCycle(env, baseline_threads,
                                              baseline_listeners), true);
        if (!ok) {
            break;
        }
    }
    const DWORD handles_after = CurrentHandleCount();
    ok &= CheckBool("cancel_cycle.handles_bounded",
                    handles_after <= handles_before + 4, true);
    std::printf(
        "cancel_cycles warmup=1 cycles=%u threads=%u listeners=%zu "
        "handles_before=%lu handles_after=%lu handles_tolerance=4\n",
        cycles, baseline_threads, baseline_listeners, handles_before,
        handles_after);
    return ok;
}

bool RunCancelMatrix(const Env& env, int* jump_out, int* target_out,
                     int* cycles_out) {
    long long jump_ms = -1;
    long long target_ms = -1;
    const bool jump =
        RunCancelAtHostKeyCase(env, true, &jump_ms);
    const bool target =
        RunCancelAtHostKeyCase(env, false, &target_ms);
    const bool cycles = RunCancelRunningCycles(env, 8);
    *jump_out = jump ? 1 : 0;
    *target_out = target ? 1 : 0;
    *cycles_out = cycles ? 8 : 0;
    std::printf(
        "cancel_matrix jump_hostkey=%d target_hostkey=%d running_cycles=%d "
        "jump_ms=%lld target_ms=%lld\n",
        *jump_out, *target_out, *cycles_out, jump_ms, target_ms);
    return jump && target && cycles;
}

}  // namespace

int main() {
    const Env env = ReadEnv();
    if (!env.available) {
        // AUD-19: exit 77 matches SKIP_RETURN_CODE so CTest reports Skipped
        // instead of a fake PASS; never print exit=0 on the skip path.
        std::printf("session_worker_jump skip=1 real=0 reason=missing_env\n");
        return 77;
    }

    const bool failure_matrix_enabled =
        ReadEnvString("SUTTY_TEST_FAILURE_MATRIX") == "1";
    const bool cancel_matrix_enabled =
        ReadEnvString("SUTTY_TEST_CANCEL_MATRIX") == "1";
    const bool chain_matrix_enabled =
        ReadEnvString("SUTTY_TEST_CHAIN_MATRIX") == "1";
    WSADATA wsa_data{};
    bool wsa_started = false;
    if (failure_matrix_enabled || cancel_matrix_enabled ||
        chain_matrix_enabled) {
        if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
            std::printf("session_worker_jump wsa_startup=0 exit=1\n");
            return 1;
        }
        wsa_started = true;
    }

    bool ok = true;
    const bool success = RunSuccessCase(env);
    const bool real_reconnect = RunReconnectCase(env);
    int real_break = -1;
    if (ReadEnvString("SUTTY_TEST_REAL_BREAK") == "1") {
        real_break = RunDirectBreakCase(env) ? 1 : 0;
        std::printf("real_break result=%d\n", real_break);
    }
    const bool direct_tcpip = RunDirectTcpipFailureCase(env);
    const bool target_host_key = RunTargetHostKeyFailureCase(env);
    const bool loopback = success && env.target.host == L"127.0.0.1";

    const bool password_matrix =
        !env.jump.auth.key_path.empty() &&
        !env.jump.auth.password.empty() &&
        !env.target.auth.key_path.empty() &&
        !env.target.auth.password.empty();
    int auth_key_password = -1;
    int auth_password_key = -1;
    int auth_password_password = -1;
    if (password_matrix) {
        auth_key_password = RunSuccessCase(
            env, AuthMode::kPublicKey, AuthMode::kPassword) ? 1 : 0;
        auth_password_key = RunSuccessCase(
            env, AuthMode::kPassword, AuthMode::kPublicKey) ? 1 : 0;
        auth_password_password = RunSuccessCase(
            env, AuthMode::kPassword, AuthMode::kPassword) ? 1 : 0;
    }
    const bool auth_ok = !password_matrix ||
                         (auth_key_password == 1 &&
                          auth_password_key == 1 &&
                          auth_password_password == 1);

    const bool encrypted_matrix =
        !env.jump.auth.encrypted_key_path.empty() &&
        !env.jump.auth.key_passphrase.empty() &&
        !env.target.auth.key_path.empty() &&
        !env.target.auth.password.empty();
    int auth_encrypted_key = -1;
    int auth_encrypted_password = -1;
    bool encrypted_ok = true;
    if (encrypted_matrix) {
        auth_encrypted_key = RunSuccessCase(
            env, AuthMode::kEncryptedKey, AuthMode::kPublicKey) ? 1 : 0;
        auth_encrypted_password = RunSuccessCase(
            env, AuthMode::kEncryptedKey, AuthMode::kPassword) ? 1 : 0;
        encrypted_ok = auth_encrypted_key == 1 &&
                       auth_encrypted_password == 1;
    }

    bool proxy_ok = true;
    int proxy_case = -1;
    int proxy_success = -1;
    int proxy_route = -1;
    if (env.proxy.available) {
        proxy_case = 1;
        if (!env.proxy.invalid) {
            proxy_success =
                RunSuccessCase(env, AuthMode::kAuto, AuthMode::kAuto,
                               &env.proxy)
                    ? 1
                    : 0;
            proxy_route =
                RunProxyRouteFailureCase(env, env.proxy) ? 1 : 0;
        }
        proxy_ok = proxy_success == 1 && proxy_route == 1;
    }

    int proxy_auth_kk = -1;
    int proxy_auth_kp = -1;
    int proxy_auth_pk = -1;
    int proxy_auth_pp = -1;
    bool proxy_auth_ok = true;
    if (env.proxy.available && !env.proxy.invalid && password_matrix) {
        proxy_auth_kk = RunSuccessCase(
            env, AuthMode::kPublicKey, AuthMode::kPublicKey, &env.proxy)
            ? 1 : 0;
        proxy_auth_kp = RunSuccessCase(
            env, AuthMode::kPublicKey, AuthMode::kPassword, &env.proxy)
            ? 1 : 0;
        proxy_auth_pk = RunSuccessCase(
            env, AuthMode::kPassword, AuthMode::kPublicKey, &env.proxy)
            ? 1 : 0;
        proxy_auth_pp = RunSuccessCase(
            env, AuthMode::kPassword, AuthMode::kPassword, &env.proxy)
            ? 1 : 0;
        proxy_auth_ok = proxy_auth_kk == 1 && proxy_auth_kp == 1 &&
                        proxy_auth_pk == 1 && proxy_auth_pp == 1;
    }

    int proxy_auth_encrypted_key = -1;
    int proxy_auth_encrypted_password = -1;
    if (env.proxy.available && !env.proxy.invalid && encrypted_matrix) {
        proxy_auth_encrypted_key = RunSuccessCase(
            env, AuthMode::kEncryptedKey, AuthMode::kPublicKey, &env.proxy)
            ? 1 : 0;
        proxy_auth_encrypted_password = RunSuccessCase(
            env, AuthMode::kEncryptedKey, AuthMode::kPassword, &env.proxy)
            ? 1 : 0;
        encrypted_ok = encrypted_ok &&
                       proxy_auth_encrypted_key == 1 &&
                       proxy_auth_encrypted_password == 1;
    }

    int auth_jump_bad = -1;
    int auth_target_bad = -1;
    bool proxy_failure_ok = true;
    if (failure_matrix_enabled) {
        if (!env.jump.auth.password.empty()) {
            auth_jump_bad =
                RunAuthFailureCase(env, true, "auth_jump_bad") ? 1 : 0;
        }
        if (!env.target.auth.password.empty()) {
            auth_target_bad =
                RunAuthFailureCase(env, false, "auth_target_bad") ? 1 : 0;
        }
        proxy_failure_ok = RunProxyFailureMatrix(env);
    }
    const bool failure_matrix_ok =
        !failure_matrix_enabled ||
        ((auth_jump_bad != 0) && (auth_target_bad != 0) &&
         proxy_failure_ok);
    int cancel_jump = -1;
    int cancel_target = -1;
    int cancel_cycles = -1;
    const bool cancel_matrix_ok =
        !cancel_matrix_enabled ||
        RunCancelMatrix(env, &cancel_jump, &cancel_target, &cancel_cycles);
    const bool chain_matrix_ok = RunRc04ChainMatrix(env);
    if (ReadEnvString("SUTTY_TEST_CHAIN_MATRIX") == "1") {
        std::printf("rc04_chain matrix=%d\n", chain_matrix_ok ? 1 : 0);
    }

    ok = success && real_reconnect && direct_tcpip && target_host_key &&
         auth_ok && encrypted_ok && proxy_ok && proxy_auth_ok &&
         failure_matrix_ok && cancel_matrix_ok && chain_matrix_ok &&
         (real_break == -1 || real_break == 1);
    if (!env.proxy.available && !failure_matrix_enabled &&
        !cancel_matrix_enabled) {
        std::printf("session_worker_jump real=1 success=%d reconnect=%d "
                    "direct_tcpip=%d "
                    "target_host_key=%d loopback=%d auth_key_password=%d "
                    "auth_password_key=%d auth_password_password=%d "
                    "password_matrix=%d auth_encrypted_key=%d "
                    "auth_encrypted_password=%d proxy_auth_kk=%d "
                    "proxy_auth_kp=%d proxy_auth_pk=%d proxy_auth_pp=%d "
                    "proxy_auth_encrypted_key=%d "
                    "proxy_auth_encrypted_password=%d exit=%d\n",
                    success ? 1 : 0, real_reconnect ? 1 : 0,
                    direct_tcpip ? 1 : 0,
                    target_host_key ? 1 : 0, loopback ? 1 : 0,
                    auth_key_password, auth_password_key,
                    auth_password_password, password_matrix ? 1 : 0,
                    auth_encrypted_key, auth_encrypted_password,
                    proxy_auth_kk, proxy_auth_kp, proxy_auth_pk,
                    proxy_auth_pp, proxy_auth_encrypted_key,
                    proxy_auth_encrypted_password, ok ? 0 : 1);
    } else {
        std::printf(
            "session_worker_jump real=1 success=%d reconnect=%d "
            "direct_tcpip=%d "
            "target_host_key=%d loopback=%d auth_key_password=%d "
            "auth_password_key=%d auth_password_password=%d "
            "password_matrix=%d auth_encrypted_key=%d "
            "auth_encrypted_password=%d proxy_auth_kk=%d proxy_auth_kp=%d "
            "proxy_auth_pk=%d proxy_auth_pp=%d "
            "proxy_auth_encrypted_key=%d proxy_auth_encrypted_password=%d "
            "proxy_type=%ls proxy_auth=%ls "
            "proxy_invalid=%d proxy_case=%d proxy_success=%d "
            "proxy_route=%d failure_matrix=%d auth_jump_bad=%d "
            "auth_target_bad=%d proxy_failure=%d cancel_matrix=%d "
            "cancel_jump=%d cancel_target=%d cancel_cycles=%d exit=%d\n",
            success ? 1 : 0, real_reconnect ? 1 : 0,
            direct_tcpip ? 1 : 0,
            target_host_key ? 1 : 0, loopback ? 1 : 0,
            auth_key_password, auth_password_key, auth_password_password,
            password_matrix ? 1 : 0,
            auth_encrypted_key, auth_encrypted_password,
            proxy_auth_kk, proxy_auth_kp, proxy_auth_pk, proxy_auth_pp,
            proxy_auth_encrypted_key, proxy_auth_encrypted_password,
            sutty::ssh::SshProxyTypeName(env.proxy.type),
            sutty::ssh::SshProxyAuthMethodName(env.proxy.auth_method),
            env.proxy.invalid ? 1 : 0, proxy_case, proxy_success, proxy_route,
            failure_matrix_enabled ? 1 : 0, auth_jump_bad, auth_target_bad,
            proxy_failure_ok ? 1 : 0, cancel_matrix_enabled ? 1 : 0,
            cancel_jump, cancel_target, cancel_cycles, ok ? 0 : 1);
    }
    if (wsa_started) {
        WSACleanup();
    }
    return ok ? 0 : 1;
}
