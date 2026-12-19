#include "connection_chain.h"
#include "proxy_connector.h"
#include "transport.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <libssh2.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using sutty::net::Clock;
using sutty::ssh::HostKeyInfo;
using sutty::ssh::ProxyConnectFailure;
using sutty::ssh::ProxyConnectResult;
using sutty::ssh::ProxyConnector;
using sutty::ssh::SshEndpointConfig;

sutty::ssh::SshProxyConfig& FirstProxy(sutty::ssh::SshEndpointConfig& endpoint) {
    if (endpoint.proxy_chain.proxies.empty()) {
        endpoint.proxy_chain.proxies.emplace_back();
    }
    return endpoint.proxy_chain.proxies.front();
}

using sutty::ssh::SshError;
using sutty::ssh::SshErrorSource;
using sutty::ssh::SshHostKeyVerdict;
using sutty::ssh::SshProxyAuthMethod;
using sutty::ssh::SshProxyConfig;
using sutty::ssh::SshProxyType;
using sutty::ssh::SshStage;
using sutty::ssh::SshTransport;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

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

bool Utf8ToWide(std::string_view text, std::wstring* wide) {
    if (wide == nullptr) {
        return false;
    }
    wide->clear();
    if (text.empty()) {
        return true;
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
        static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return false;
    }
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                            static_cast<int>(text.size()), result.data(),
                            length) != length) {
        return false;
    }
    *wide = std::move(result);
    return true;
}

bool SendAll(SOCKET socket, std::string_view data) {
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

bool ReadHeader(SOCKET socket, std::string* header) {
    if (header == nullptr) {
        return false;
    }
    header->clear();
    char buffer[4096];
    while (header->size() < 16 * 1024) {
        const int received = recv(socket, buffer, sizeof(buffer), 0);
        if (received <= 0) {
            return false;
        }
        header->append(buffer, static_cast<std::size_t>(received));
        if (header->find("\r\n\r\n") != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool ReadExact(SOCKET socket, std::size_t count, std::string* data) {
    if (data == nullptr) {
        return false;
    }
    data->clear();
    char buffer[256];
    while (data->size() < count) {
        const int received = recv(
            socket, buffer,
            static_cast<int>(std::min<std::size_t>(
                count - data->size(), sizeof(buffer))),
            0);
        if (received <= 0) {
            return false;
        }
        data->append(buffer, static_cast<std::size_t>(received));
    }
    return true;
}

bool Base64Decode(std::string_view input, std::string* output) {
    output->clear();
    int value = 0;
    int bits = -8;
    for (const char character : input) {
        if (character == '=') {
            break;
        }
        int digit = -1;
        if (character >= 'A' && character <= 'Z') {
            digit = character - 'A';
        } else if (character >= 'a' && character <= 'z') {
            digit = character - 'a' + 26;
        } else if (character >= '0' && character <= '9') {
            digit = character - '0' + 52;
        } else if (character == '+') {
            digit = 62;
        } else if (character == '/') {
            digit = 63;
        }
        if (digit < 0) {
            return false;
        }
        value = (value << 6) + digit;
        bits += 6;
        if (bits >= 0) {
            output->push_back(
                static_cast<char>((value >> bits) & 0xff));
            bits -= 8;
        }
    }
    return true;
}

std::uint16_t BindEphemeralPort(SOCKET* listener) {
    *listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (*listener == INVALID_SOCKET) {
        return 0;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(*listener, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) != 0) {
        closesocket(*listener);
        *listener = INVALID_SOCKET;
        return 0;
    }
    int length = static_cast<int>(sizeof(address));
    if (getsockname(*listener, reinterpret_cast<sockaddr*>(&address),
                    &length) != 0) {
        closesocket(*listener);
        *listener = INVALID_SOCKET;
        return 0;
    }
    return ntohs(address.sin_port);
}

std::uint16_t BindAndClosePort() {
    SOCKET listener = INVALID_SOCKET;
    const std::uint16_t port = BindEphemeralPort(&listener);
    if (listener != INVALID_SOCKET) {
        closesocket(listener);
    }
    return port;
}

SOCKET ConnectTcp(const std::string& host, std::uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* results = nullptr;
    const std::string service = std::to_string(port);
    if (getaddrinfo(host.c_str(), service.c_str(), &hints, &results) != 0) {
        return INVALID_SOCKET;
    }

    SOCKET connected = INVALID_SOCKET;
    for (addrinfo* address = results; address != nullptr;
         address = address->ai_next) {
        const SOCKET candidate =
            socket(address->ai_family, address->ai_socktype,
                   address->ai_protocol);
        if (candidate == INVALID_SOCKET) {
            continue;
        }
        if (connect(candidate, address->ai_addr,
                    static_cast<int>(address->ai_addrlen)) == 0) {
            connected = candidate;
            break;
        }
        closesocket(candidate);
    }
    freeaddrinfo(results);
    return connected;
}

void Tunnel(SOCKET first, SOCKET second) {
    char buffer[16384];
    while (true) {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(first, &read_set);
        FD_SET(second, &read_set);
        timeval timeout{};
        timeout.tv_sec = 1;
        const int selected =
            select(0, &read_set, nullptr, nullptr, &timeout);
        if (selected == 0) {
            continue;
        }
        if (selected == SOCKET_ERROR) {
            return;
        }
        if (FD_ISSET(first, &read_set)) {
            const int received = recv(first, buffer, sizeof(buffer), 0);
            if (received <= 0 || !SendAll(second, std::string_view(
                                                 buffer,
                                                 static_cast<std::size_t>(
                                                     received)))) {
                return;
            }
        }
        if (FD_ISSET(second, &read_set)) {
            const int received = recv(second, buffer, sizeof(buffer), 0);
            if (received <= 0 || !SendAll(first, std::string_view(
                                                  buffer,
                                                  static_cast<std::size_t>(
                                                      received)))) {
                return;
            }
        }
    }
}

class TestServer {
public:
    using Handler = std::function<void(SOCKET, TestServer&)>;

    TestServer() = default;
    ~TestServer() { Stop(); }

    TestServer(const TestServer&) = delete;
    TestServer& operator=(const TestServer&) = delete;

    bool Start(Handler handler, int max_connections = 1) {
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

        thread_ = std::thread([this, handler = std::move(handler),
                               max_connections] {
            for (int served = 0;
                 served < max_connections &&
                 !stop_.load(std::memory_order_relaxed);
                 ++served) {
                SOCKET client = INVALID_SOCKET;
                while (!stop_.load(std::memory_order_relaxed)) {
                    fd_set read_set;
                    FD_ZERO(&read_set);
                    FD_SET(listener_, &read_set);
                    timeval timeout{};
                    timeout.tv_sec = 0;
                    timeout.tv_usec = 100000;
                    const int selected = select(0, &read_set, nullptr, nullptr,
                                                &timeout);
                    if (selected == 0) {
                        continue;
                    }
                    if (selected == SOCKET_ERROR) {
                        break;
                    }
                    client = accept(listener_, nullptr, nullptr);
                    if (client != INVALID_SOCKET) {
                        break;
                    }
                }
                if (client == INVALID_SOCKET) {
                    break;
                }
                const DWORD receive_timeout_ms = 2000;
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                           reinterpret_cast<const char*>(&receive_timeout_ms),
                           sizeof(receive_timeout_ms));
                accepted_.fetch_add(1, std::memory_order_relaxed);
                handler(client, *this);
                closesocket(client);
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

    void SetRequest(std::string request) {
        std::lock_guard<std::mutex> lock(mutex_);
        request_ = std::move(request);
    }

    std::string Request() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return request_;
    }

    void AddRequest(std::string request) {
        std::lock_guard<std::mutex> lock(mutex_);
        requests_.push_back(std::move(request));
    }

    std::vector<std::string> Requests() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return requests_;
    }

    int accepted() const noexcept {
        return accepted_.load(std::memory_order_relaxed);
    }

private:
    SOCKET listener_ = INVALID_SOCKET;
    std::uint16_t port_ = 0;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> done_{false};
    std::atomic<int> accepted_{0};
    mutable std::mutex mutex_;
    std::string request_;
    std::vector<std::string> requests_;
};

ProxyConnectResult ConnectHttp(const SshProxyConfig& proxy,
                               std::string_view target_host, int target_port,
                               int timeout_ms) {
    ProxyConnectResult factory_error;
    auto connector = sutty::ssh::CreateHttpConnectProxyConnector(
        proxy, &factory_error);
    if (!connector) {
        return factory_error;
    }
    return connector->Connect(std::string(target_host), target_port,
                              Clock::now() +
                                  std::chrono::milliseconds(timeout_ms));
}

ProxyConnectResult ConnectSocks5(const SshProxyConfig& proxy,
                                 const std::string& target_host, int target_port,
                                 int timeout_ms) {
    ProxyConnectResult factory_error;
    auto connector = sutty::ssh::CreateSocks5ProxyConnector(proxy,
                                                            &factory_error);
    if (!connector) {
        return factory_error;
    }
    return connector->Connect(target_host, target_port,
                              Clock::now() +
                                  std::chrono::milliseconds(timeout_ms));
}

bool ReadSocks5Greeting(SOCKET socket, std::string* greeting) {
    std::string head;
    if (!ReadExact(socket, 2, &head) || head[0] != 0x05) {
        return false;
    }
    const std::size_t method_count =
        static_cast<unsigned char>(head[1]);
    if (method_count == 0) {
        return false;
    }
    std::string methods;
    if (!ReadExact(socket, method_count, &methods)) {
        return false;
    }
    greeting->assign(head);
    greeting->append(methods);
    return true;
}

bool SendSocks5Method(SOCKET socket, int method) {
    std::string reply;
    reply.push_back(0x05);
    reply.push_back(static_cast<char>(method & 0xff));
    return SendAll(socket, reply);
}

bool SendSocks5AuthReply(SOCKET socket, int status) {
    std::string reply;
    reply.push_back(0x01);
    reply.push_back(static_cast<char>(status & 0xff));
    return SendAll(socket, reply);
}

bool ReadSocks5Auth(SOCKET socket, std::string* username,
                    std::string* password) {
    std::string head;
    if (!ReadExact(socket, 2, &head) || head[0] != 0x01) {
        return false;
    }
    const std::size_t username_length =
        static_cast<unsigned char>(head[1]);
    if (username_length == 0 ||
        !ReadExact(socket, username_length, username)) {
        return false;
    }
    std::string length_byte;
    if (!ReadExact(socket, 1, &length_byte)) {
        return false;
    }
    const std::size_t password_length =
        static_cast<unsigned char>(length_byte[0]);
    if (password_length == 0 ||
        !ReadExact(socket, password_length, password)) {
        return false;
    }
    return true;
}

bool ReadSocks5Connect(SOCKET socket, int* atyp, std::string* address,
                       int* port) {
    std::string head;
    if (!ReadExact(socket, 3, &head) || head[0] != 0x05 || head[1] != 0x01 ||
        head[2] != 0x00) {
        return false;
    }
    std::string atyp_byte;
    if (!ReadExact(socket, 1, &atyp_byte)) {
        return false;
    }
    *atyp = static_cast<unsigned char>(atyp_byte[0]);
    if (*atyp == 0x01) {
        if (!ReadExact(socket, 4, address)) {
            return false;
        }
    } else if (*atyp == 0x04) {
        if (!ReadExact(socket, 16, address)) {
            return false;
        }
    } else if (*atyp == 0x03) {
        std::string length_byte;
        if (!ReadExact(socket, 1, &length_byte)) {
            return false;
        }
        const std::size_t length =
            static_cast<unsigned char>(length_byte[0]);
        if (length == 0 || !ReadExact(socket, length, address)) {
            return false;
        }
    } else {
        return false;
    }
    std::string port_bytes;
    if (!ReadExact(socket, 2, &port_bytes)) {
        return false;
    }
    *port = (static_cast<unsigned char>(port_bytes[0]) << 8) |
            static_cast<unsigned char>(port_bytes[1]);
    return true;
}

std::string Socks5Reply(int rep, int atyp, const std::string& address,
                        int port) {
    std::string reply;
    reply.push_back(0x05);
    reply.push_back(static_cast<char>(rep & 0xff));
    reply.push_back(0x00);
    reply.push_back(static_cast<char>(atyp & 0xff));
    reply.append(address);
    reply.push_back(static_cast<char>((port >> 8) & 0xff));
    reply.push_back(static_cast<char>(port & 0xff));
    return reply;
}

bool SendSocks5Success(SOCKET socket) {
    const std::string bound_ipv4("\x7f\x00\x00\x01", 4);
    return SendAll(socket, Socks5Reply(0x00, 0x01, bound_ipv4, 0x1234));
}

void EchoSocks5(SOCKET socket) {
    char buffer[256];
    while (true) {
        const int received = recv(socket, buffer, sizeof(buffer), 0);
        if (received <= 0) {
            return;
        }
        if (!SendAll(socket, std::string_view(
                                 buffer, static_cast<std::size_t>(received)))) {
            return;
        }
    }
}

std::wstring ToWide(std::string_view text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return std::wstring();
    }
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(),
                        static_cast<int>(text.size()), result.data(), length);
    return result;
}

bool ProbeHttpSuccess() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer& owner) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            owner.SetRequest(request);
            if (!SendAll(client,
                         "HTTP/1.1 200 Connection Established\r\n"
                         "Proxy-Agent: sutty-test\r\n\r\n")) {
                return;
            }
            char buffer[256];
            while (true) {
                const int received = recv(client, buffer, sizeof(buffer), 0);
                if (received <= 0) {
                    return;
                }
                if (!SendAll(client,
                             std::string_view(buffer,
                                              static_cast<std::size_t>(
                                                  received)))) {
                    return;
                }
            }
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1", 2222, 2000);
    const bool ok = result.ok() && result.code == 200 && result.socket.valid();
    const std::string request = server.Request();
    const bool request_ok =
        request.find("CONNECT 127.0.0.1:2222 HTTP/1.1\r\n") !=
            std::string::npos &&
        request.find("Host: 127.0.0.1:2222\r\n") != std::string::npos &&
        request.find("Proxy-Authorization:") == std::string::npos;
    bool echo_ok = false;
    if (ok) {
        echo_ok = SendAll(result.socket.get(), "PING");
        std::string echoed;
        echo_ok = echo_ok && ReadExact(result.socket.get(), 4, &echoed) &&
                  echoed == "PING";
    }
    result.socket.Close();
    server.Stop();
    return ok && request_ok && echo_ok;
}

bool ProbeHttpBasicAuth(bool* credential_ok, bool* challenge_first_ok) {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer& owner) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            owner.AddRequest(request);
            if (owner.accepted() == 1) {
                SendAll(client,
                        "HTTP/1.1 407 Proxy Authentication Required\r\n"
                        "Proxy-Authenticate: Basic realm=\"sutty\"\r\n"
                        "Content-Length: 0\r\n"
                        "Connection: close\r\n\r\n");
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                return;
            }
            SendAll(client,
                    "HTTP/1.1 200 Connection Established\r\n"
                    "Proxy-Agent: sutty-test\r\n\r\n");
        }, 2)) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy.username = L"用户";
    proxy.password = L"päss:word";

    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1", 2222, 2000);
    server.WaitDone(1000);
    const std::vector<std::string> requests = server.Requests();
    *challenge_first_ok =
        requests.size() == 2 && server.accepted() == 2 &&
        requests[0].find("Proxy-Authorization:") == std::string::npos &&
        requests[1].find("Proxy-Authorization: Basic ") != std::string::npos;
    bool encoded_ok = false;
    if (requests.size() >= 2) {
        const std::string& request = requests[1];
        const std::string prefix = "Proxy-Authorization: Basic ";
        const std::size_t start = request.find(prefix);
        if (start != std::string::npos) {
            const std::size_t end = request.find("\r\n", start + prefix.size());
            if (end != std::string::npos) {
                const std::string token =
                    request.substr(start + prefix.size(),
                                   end - start - prefix.size());
                std::string decoded;
                encoded_ok = Base64Decode(token, &decoded);
                const std::string expected =
                    WideToUtf8(proxy.username) + ":" + WideToUtf8(proxy.password);
                *credential_ok = encoded_ok && decoded == expected;
            }
        }
    }
    const bool ok = result.ok() && *credential_ok && *challenge_first_ok &&
                    result.detail.find("päss") == std::string::npos;
    result.socket.Close();
    server.Stop();
    return ok;
}

bool ProbeHttpNoChallengeDoesNotSendCredentials() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer& owner) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            owner.SetRequest(request);
            SendAll(client,
                    "HTTP/1.1 200 Connection Established\r\n"
                    "Proxy-Agent: sutty-test\r\n\r\n");
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy.username = L"user";
    proxy.password = L"secret-value";

    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1", 2222, 2000);
    const std::string request = server.Request();
    const bool ok =
        result.ok() && server.accepted() == 1 &&
        request.find("Proxy-Authorization:") == std::string::npos &&
        result.detail.find("secret-value") == std::string::npos;
    result.socket.Close();
    server.Stop();
    return ok;
}

bool ProbeHttpNonBasicChallenge() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer& owner) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            owner.SetRequest(request);
            SendAll(client,
                    "HTTP/1.1 407 Proxy Authentication Required\r\n"
                    "Proxy-Authenticate: Digest realm=\"sutty\", nonce=\"abc\"\r\n"
                    "Content-Length: 0\r\n"
                    "Connection: close\r\n\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy.username = L"user";
    proxy.password = L"secret-value";

    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1", 2222, 2000);
    const std::string request = server.Request();
    const bool ok =
        result.failure == ProxyConnectFailure::kAuth &&
        result.code == 407 && !result.socket.valid() &&
        server.accepted() == 1 &&
        request.find("Proxy-Authorization:") == std::string::npos &&
        result.detail.find("secret-value") == std::string::npos;
    server.Stop();
    return ok;
}

bool ProbeHttpBasicRejected() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer& owner) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            owner.AddRequest(request);
            SendAll(client,
                    "HTTP/1.1 407 Proxy Authentication Required\r\n"
                    "Proxy-Authenticate: Basic realm=\"sutty\"\r\n"
                    "Content-Length: 0\r\n"
                    "Connection: close\r\n\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }, 2)) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy.username = L"user";
    proxy.password = L"secret-value";

    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1", 2222, 2000);
    server.WaitDone(1000);
    const std::vector<std::string> requests = server.Requests();
    const bool ok =
        result.failure == ProxyConnectFailure::kAuth &&
        result.code == 407 && !result.socket.valid() &&
        server.accepted() == 2 && requests.size() == 2 &&
        requests[0].find("Proxy-Authorization:") == std::string::npos &&
        requests[1].find("Proxy-Authorization: Basic ") != std::string::npos &&
        result.detail.find("secret-value") == std::string::npos;
    server.Stop();
    return ok;
}

bool ProbeHttpFailureStatus(int response_status,
                            ProxyConnectFailure expected_failure) {
    TestServer server;
    if (!server.Start([response_status](SOCKET client, TestServer& owner) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            owner.SetRequest(request);
            const std::string response =
                "HTTP/1.1 " + std::to_string(response_status) + " Failure\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n\r\n";
            SendAll(client, response);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy.username = L"user";
    proxy.password = L"secret-value";

    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1", 2222, 2000);
    const bool ok = result.failure == expected_failure &&
                    result.code == response_status &&
                    !result.socket.valid() &&
                    result.detail.find("secret-value") == std::string::npos &&
                    result.detail.find("user") == std::string::npos;
    server.Stop();
    return ok;
}

bool ProbeHttpMalformed() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            SendAll(client, "NOT-HTTP 200 OK\r\n\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1", 2222, 2000);
    const bool ok = result.failure == ProxyConnectFailure::kProtocol &&
                    result.code == 0 && !result.socket.valid() &&
                    !result.detail.empty();
    server.Stop();
    return ok;
}

bool ProbeHttpHeaderLimit() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            std::string body = "HTTP/1.1 200 OK\r\nX-Pad: ";
            body.append(20000, 'A');
            body += "\r\n\r\n";
            SendAll(client, body);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1", 2222, 2000);
    const bool ok = result.failure == ProxyConnectFailure::kProtocol &&
                    result.code == 0 && !result.socket.valid() &&
                    result.detail.find("16384") != std::string::npos;
    server.Stop();
    return ok;
}

bool ProbeHttpSplitHeaderAndPreservedBytes() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            SendAll(client, "HTTP/1.1 200 Connection Established\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            SendAll(client, "Proxy-Agent: split\r\n\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            SendAll(client, "SSH-2.0-preserved\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1", 2222, 2000);
    bool preserved = false;
    std::string bytes;
    const bool connected = result.ok();
    if (connected) {
        preserved = ReadExact(result.socket.get(), 19, &bytes) &&
                    bytes == "SSH-2.0-preserved\r\n";
    }
    result.socket.Close();
    server.Stop();
    return connected && preserved;
}

bool ProbeHttpTimeout() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string request;
            ReadHeader(client, &request);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1", 2222, 100);
    const bool ok = result.failure == ProxyConnectFailure::kConnect &&
                    result.timed_out && result.code == WSAETIMEDOUT &&
                    !result.socket.valid();
    server.Stop();
    return ok;
}

bool ProbeHttpUnreachable() {
    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = BindAndClosePort();
    if (proxy.port == 0) {
        return false;
    }
    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1", 2222, 1000);
    // A freshly closed loopback port may yield either WSAECONNREFUSED or
    // WSAETIMEDOUT on Windows; both must stay in the proxy transport stage and
    // must never fall back to a direct target connection.
    return result.failure == ProxyConnectFailure::kConnect &&
           !result.socket.valid() && !result.detail.empty();
}

bool ProbeHttpConfigAndNoNetwork() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string request;
            ReadHeader(client, &request);
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result =
        ConnectHttp(proxy, "127.0.0.1\r\nX-Injected: 1", 2222, 2000);
    const bool rejected =
        result.failure == ProxyConnectFailure::kConfig &&
        result.code == ERROR_INVALID_PARAMETER && !result.socket.valid();
    server.Stop();
    return rejected && server.accepted() == 0;
}

bool ProbeFactoryValidation() {
    ProxyConnectResult error;
    SshProxyConfig proxy;
    proxy.type = SshProxyType::kNone;
    const bool none_rejected =
        !sutty::ssh::CreateHttpConnectProxyConnector(proxy, &error) &&
        error.failure == ProxyConnectFailure::kConfig;

    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L" ";
    const bool blank_rejected =
        !sutty::ssh::CreateHttpConnectProxyConnector(proxy, &error) &&
        error.failure == ProxyConnectFailure::kConfig;

    proxy.host = L"127.0.0.1";
    proxy.port = 0;
    const bool port_rejected =
        !sutty::ssh::CreateHttpConnectProxyConnector(proxy, &error) &&
        error.failure == ProxyConnectFailure::kConfig;

    proxy.port = 8080;
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    const bool user_rejected =
        !sutty::ssh::CreateHttpConnectProxyConnector(proxy, &error) &&
        error.failure == ProxyConnectFailure::kConfig;

    return none_rejected && blank_rejected && port_rejected && user_rejected;
}

bool ProbeSocks5Success() {
    TestServer server;
    bool greeting_ok = false;
    bool connect_ok = false;
    if (!server.Start([&](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            greeting_ok = greeting == std::string("\x05\x01\x00", 3);
            if (!SendSocks5Method(client, 0x00)) {
                return;
            }
            int atyp = 0;
            std::string address;
            int port = 0;
            if (!ReadSocks5Connect(client, &atyp, &address, &port)) {
                return;
            }
            connect_ok = atyp == 1 && address.size() == 4 &&
                         static_cast<unsigned char>(address[0]) == 0x7f &&
                         static_cast<unsigned char>(address[1]) == 0x00 &&
                         static_cast<unsigned char>(address[2]) == 0x00 &&
                         static_cast<unsigned char>(address[3]) == 0x01 &&
                         port == 2222;
            if (!SendSocks5Success(client)) {
                return;
            }
            EchoSocks5(client);
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kSocks5;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result =
        ConnectSocks5(proxy, "127.0.0.1", 2222, 2000);
    const bool connected = result.ok();
    bool echo_ok = false;
    if (connected) {
        echo_ok = SendAll(result.socket.get(), "PING");
        std::string echoed;
        echo_ok = echo_ok && ReadExact(result.socket.get(), 4, &echoed) &&
                  echoed == "PING";
    }
    result.socket.Close();
    server.Stop();
    return connected && greeting_ok && connect_ok && echo_ok;
}

bool ProbeSocks5Auth() {
    SshProxyConfig proxy;
    proxy.type = SshProxyType::kSocks5;
    proxy.host = L"127.0.0.1";
    proxy.port = 0;
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy.username = L"用户";
    proxy.password = L"päss:word";
    const std::string expected_user = WideToUtf8(proxy.username);
    const std::string expected_password = WideToUtf8(proxy.password);

    TestServer server;
    bool greeting_ok = false;
    bool auth_ok = false;
    bool connect_ok = false;
    if (!server.Start([&](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            greeting_ok = greeting == std::string("\x05\x02\x00\x02", 4);
            if (!SendSocks5Method(client, 0x02)) {
                return;
            }
            std::string username;
            std::string password;
            if (!ReadSocks5Auth(client, &username, &password)) {
                return;
            }
            auth_ok = username == expected_user && password == expected_password;
            if (!SendSocks5AuthReply(client, 0x00)) {
                return;
            }
            int atyp = 0;
            std::string address;
            int port = 0;
            if (!ReadSocks5Connect(client, &atyp, &address, &port)) {
                return;
            }
            connect_ok = atyp == 3 && address == "example.com" && port == 2222;
            if (!SendSocks5Success(client)) {
                return;
            }
            EchoSocks5(client);
        })) {
        return false;
    }
    proxy.port = server.port();

    ProxyConnectResult result =
        ConnectSocks5(proxy, "example.com", 2222, 2000);
    const bool connected = result.ok();
    bool echo_ok = false;
    if (connected) {
        echo_ok = SendAll(result.socket.get(), "PING");
        std::string echoed;
        echo_ok = echo_ok && ReadExact(result.socket.get(), 4, &echoed) &&
                  echoed == "PING";
    }
    result.socket.Close();
    server.Stop();
    return connected && greeting_ok && auth_ok && connect_ok && echo_ok &&
           result.detail.find("päss") == std::string::npos;
}

bool ProbeSocks5ServerSelectsNoAuth() {
    SshProxyConfig proxy;
    proxy.type = SshProxyType::kSocks5;
    proxy.host = L"127.0.0.1";
    proxy.port = 0;
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy.username = L"user";
    proxy.password = L"secret-value";

    TestServer server;
    bool greeting_ok = false;
    bool connect_ok = false;
    if (!server.Start([&](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            greeting_ok = greeting == std::string("\x05\x02\x00\x02", 4);
            if (!SendSocks5Method(client, 0x00)) {
                return;
            }
            int atyp = 0;
            std::string address;
            int port = 0;
            if (!ReadSocks5Connect(client, &atyp, &address, &port)) {
                return;
            }
            connect_ok = atyp == 1 && address.size() == 4 && port == 2222;
            if (!SendSocks5Success(client)) {
                return;
            }
            EchoSocks5(client);
        })) {
        return false;
    }
    proxy.port = server.port();

    ProxyConnectResult result =
        ConnectSocks5(proxy, "127.0.0.1", 2222, 2000);
    const bool connected = result.ok();
    bool echo_ok = false;
    if (connected) {
        echo_ok = SendAll(result.socket.get(), "PING");
        std::string echoed;
        echo_ok = echo_ok && ReadExact(result.socket.get(), 4, &echoed) &&
                  echoed == "PING";
    }
    result.socket.Close();
    server.Stop();
    return connected && greeting_ok && connect_ok && echo_ok;
}

bool ProbeSocks5MethodFailure(int method, const char* expected_detail) {
    TestServer server;
    bool greeting_ok = false;
    if (!server.Start([&](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            greeting_ok = greeting == std::string("\x05\x01\x00", 3);
            SendSocks5Method(client, method);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kSocks5;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result =
        ConnectSocks5(proxy, "127.0.0.1", 2222, 2000);
    const bool ok = greeting_ok && result.failure == ProxyConnectFailure::kAuth &&
                    result.code == method && !result.socket.valid() &&
                    result.detail.find(expected_detail) != std::string::npos;
    server.Stop();
    return ok;
}

bool ProbeSocks5AuthFailure(int status) {
    TestServer server;
    bool greeting_ok = false;
    bool auth_ok = false;
    if (!server.Start([&](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            greeting_ok = greeting == std::string("\x05\x02\x00\x02", 4);
            if (!SendSocks5Method(client, 0x02)) {
                return;
            }
            std::string username;
            std::string password;
            if (!ReadSocks5Auth(client, &username, &password)) {
                return;
            }
            auth_ok = username == "user" && password == "secret-value";
            SendSocks5AuthReply(client, status);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kSocks5;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy.username = L"user";
    proxy.password = L"secret-value";
    ProxyConnectResult result =
        ConnectSocks5(proxy, "127.0.0.1", 2222, 2000);
    char expected[32]{};
    std::snprintf(expected, sizeof(expected), "socks5_auth_status=0x%02X",
                  status & 0xff);
    const bool ok = greeting_ok && auth_ok &&
                    result.failure == ProxyConnectFailure::kAuth &&
                    result.code == status && !result.socket.valid() &&
                    result.detail.find(expected) != std::string::npos &&
                    result.detail.find("secret-value") == std::string::npos;
    server.Stop();
    return ok;
}

bool ProbeSocks5RepFailures() {
    bool ok = true;
    for (int rep = 1; rep <= 8; ++rep) {
        TestServer server;
        if (!server.Start([rep](SOCKET client, TestServer&) {
                std::string greeting;
                if (!ReadSocks5Greeting(client, &greeting)) {
                    return;
                }
                if (!SendSocks5Method(client, 0x00)) {
                    return;
                }
                int atyp = 0;
                std::string address;
                int port = 0;
                if (!ReadSocks5Connect(client, &atyp, &address, &port)) {
                    return;
                }
                const std::string bound_ipv4("\x7f\x00\x00\x01", 4);
                SendAll(client, Socks5Reply(rep, 0x01, bound_ipv4, 0x1234));
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            })) {
            return false;
        }

        SshProxyConfig proxy;
        proxy.type = SshProxyType::kSocks5;
        proxy.host = L"127.0.0.1";
        proxy.port = server.port();
        ProxyConnectResult result =
            ConnectSocks5(proxy, "127.0.0.1", 2222, 2000);
        char expected[32]{};
        std::snprintf(expected, sizeof(expected), "socks5_rep=0x%02X", rep);
        ok = ok && result.failure == ProxyConnectFailure::kResponse &&
             result.code == rep && !result.socket.valid() &&
             result.detail.find(expected) != std::string::npos;
        server.Stop();
    }
    return ok;
}

bool ProbeSocks5ProtocolFailure(int kind) {
    TestServer server;
    bool request_seen = false;
    if (!server.Start([kind, &request_seen](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            if (kind == 0) {
                SendAll(client, std::string("\x04\x00", 2));
                return;
            }
            if (!SendSocks5Method(client, 0x00)) {
                return;
            }
            int atyp = 0;
            std::string address;
            int port = 0;
            if (!ReadSocks5Connect(client, &atyp, &address, &port)) {
                return;
            }
            request_seen = true;
            if (kind == 1) {
                SendAll(client, std::string("\x04\x00\x00\x01", 4));
            } else if (kind == 2) {
                SendAll(client, std::string("\x05\x00\x01\x01", 4));
            } else {
                SendAll(client, std::string("\x05\x00\x00\x02", 4));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kSocks5;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result =
        ConnectSocks5(proxy, "127.0.0.1", 2222, 2000);
    const bool ok = result.failure == ProxyConnectFailure::kProtocol &&
                    !result.socket.valid() && (kind == 0 || request_seen);
    server.Stop();
    return ok;
}

bool ProbeSocks5SplitBoundPreserved() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            if (!SendSocks5Method(client, 0x00)) {
                return;
            }
            int atyp = 0;
            std::string address;
            int port = 0;
            if (!ReadSocks5Connect(client, &atyp, &address, &port)) {
                return;
            }
            SendAll(client, std::string("\x05\x00\x00\x01", 4));
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            const std::string bound = std::string("\x7f\x00\x00\x01\x30\x39", 6) +
                                      "SSH-2.0-preserved\r\n";
            SendAll(client, bound);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kSocks5;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result =
        ConnectSocks5(proxy, "127.0.0.1", 2222, 2000);
    const bool connected = result.ok();
    bool preserved = false;
    std::string bytes;
    if (connected) {
        preserved = ReadExact(result.socket.get(), 19, &bytes) &&
                    bytes == "SSH-2.0-preserved\r\n";
    }
    result.socket.Close();
    server.Stop();
    return connected && preserved;
}

bool ProbeSocks5TargetEncoding(const std::string& host, int expected_atyp,
                               const std::string& expected_address) {
    TestServer server;
    bool request_ok = false;
    if (!server.Start([&](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            if (!SendSocks5Method(client, 0x00)) {
                return;
            }
            int atyp = 0;
            std::string address;
            int port = 0;
            if (!ReadSocks5Connect(client, &atyp, &address, &port)) {
                return;
            }
            request_ok = atyp == expected_atyp &&
                         address == expected_address && port == 2222;
            SendSocks5Success(client);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kSocks5;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result = ConnectSocks5(proxy, host, 2222, 2000);
    const bool ok = result.ok() && request_ok;
    result.socket.Close();
    server.Stop();
    return ok;
}

bool ProbeSocks5ConfigAndNoNetwork() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string greeting;
            ReadSocks5Greeting(client, &greeting);
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kSocks5;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();

    const std::string long_domain(256, 'a');
    const std::string malformed_ipv6 = "[foo[bar]]";
    const std::string bracketed_ipv4 = "[127.0.0.1]";
    const std::string host_with_port = "[::1]:22";
    const std::string control_host = "127.0.0.1\r\nX-Injected: 1";
    bool ok = true;
    for (const auto& target :
         {std::string(), control_host, malformed_ipv6, bracketed_ipv4,
          host_with_port, long_domain}) {
        ProxyConnectResult result = ConnectSocks5(proxy, target, 2222, 2000);
        ok = ok && result.failure == ProxyConnectFailure::kConfig &&
             result.code == 87 && !result.socket.valid();
    }
    ProxyConnectResult port_result =
        ConnectSocks5(proxy, "127.0.0.1", 0, 2000);
    ok = ok && port_result.failure == ProxyConnectFailure::kConfig &&
         port_result.code == 87 && !port_result.socket.valid();
    server.Stop();
    return ok && server.accepted() == 0;
}

bool ProbeSocks5Unreachable() {
    SshProxyConfig proxy;
    proxy.type = SshProxyType::kSocks5;
    proxy.host = L"127.0.0.1";
    proxy.port = BindAndClosePort();
    if (proxy.port == 0) {
        return false;
    }
    ProxyConnectResult result =
        ConnectSocks5(proxy, "127.0.0.1", 2222, 1000);
    return result.failure == ProxyConnectFailure::kConnect &&
           !result.socket.valid() && !result.detail.empty();
}

bool ProbeSocks5Timeout() {
    TestServer server;
    if (!server.Start([](SOCKET, TestServer&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kSocks5;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    ProxyConnectResult result =
        ConnectSocks5(proxy, "127.0.0.1", 2222, 100);
    const bool ok = result.failure == ProxyConnectFailure::kConnect &&
                    result.timed_out && result.code == WSAETIMEDOUT &&
                    !result.socket.valid();
    server.Stop();
    return ok;
}

bool ProbeSocks5FactoryValidation() {
    ProxyConnectResult error;
    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    const bool wrong_type =
        !sutty::ssh::CreateSocks5ProxyConnector(proxy, &error) &&
        error.failure == ProxyConnectFailure::kConfig;

    proxy.type = SshProxyType::kSocks5;
    proxy.host = L" ";
    const bool blank_host =
        !sutty::ssh::CreateSocks5ProxyConnector(proxy, &error) &&
        error.failure == ProxyConnectFailure::kConfig;

    proxy.host = L"127.0.0.1";
    proxy.port = 0;
    const bool zero_port =
        !sutty::ssh::CreateSocks5ProxyConnector(proxy, &error) &&
        error.failure == ProxyConnectFailure::kConfig;

    proxy.port = 1080;
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    const bool missing_user =
        !sutty::ssh::CreateSocks5ProxyConnector(proxy, &error) &&
        error.failure == ProxyConnectFailure::kConfig;

    proxy.username = L"user";
    const bool missing_password =
        !sutty::ssh::CreateSocks5ProxyConnector(proxy, &error) &&
        error.failure == ProxyConnectFailure::kConfig;

    proxy.password = L"secret";
    proxy.username = std::wstring(256, L'u');
    const bool long_user =
        !sutty::ssh::CreateSocks5ProxyConnector(proxy, &error) &&
        error.failure == ProxyConnectFailure::kConfig;

    proxy.username = L"user";
    proxy.password = std::wstring(256, L'p');
    const bool long_password =
        !sutty::ssh::CreateSocks5ProxyConnector(proxy, &error) &&
        error.failure == ProxyConnectFailure::kConfig;

    return wrong_type && blank_host && zero_port && missing_user &&
           missing_password && long_user && long_password;
}

SshEndpointConfig ProxyEndpoint(std::uint16_t proxy_port,
                                SshProxyType proxy_type) {
    SshEndpointConfig endpoint;
    endpoint.host = L"127.0.0.1";
    endpoint.port = 2222;
    endpoint.user = L"probe";
    endpoint.connect_timeout_ms = 500;
    FirstProxy(endpoint).type = proxy_type;
    FirstProxy(endpoint).host = L"127.0.0.1";
    FirstProxy(endpoint).port = proxy_port;
    endpoint.host_key_verifier = [](const HostKeyInfo&) {
        return SshHostKeyVerdict::kAccept;
    };
    return endpoint;
}

bool ProbeTransportProxyFailureStage(SshStage expected_stage,
                                     SshErrorSource expected_source,
                                     int expected_code) {
    TestServer server;
    if (!server.Start([expected_code](SOCKET client, TestServer& owner) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            owner.SetRequest(request);
            if (expected_code == 407) {
                SendAll(client,
                        "HTTP/1.1 407 Proxy Authentication Required\r\n"
                        "Proxy-Authenticate: Basic realm=\"sutty\"\r\n\r\n");
            } else if (expected_code == 502) {
                SendAll(client, "HTTP/1.1 502 Bad Gateway\r\n\r\n");
            } else {
                SendAll(client, "NOT-HTTP 200 OK\r\n\r\n");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }

    SshTransport transport;
    SshError error;
    const SshEndpointConfig endpoint =
        ProxyEndpoint(server.port(), SshProxyType::kHttpConnect);
    const bool connected = transport.Connect(endpoint, &error);
    const bool ok = !connected && error.stage == expected_stage &&
                    error.source == expected_source &&
                    error.code == expected_code &&
                    !transport.connected() && transport.session() == nullptr &&
                    error.detail.find(L"secret-value") == std::wstring::npos;
    server.Stop();
    return ok;
}

bool ProbeTransportProxyTimeout() {
    TestServer server;
    if (!server.Start([](SOCKET, TestServer&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
    })) {
        return false;
    }
    SshTransport transport;
    SshError error;
    const SshEndpointConfig endpoint =
        ProxyEndpoint(server.port(), SshProxyType::kHttpConnect);
    const bool connected = transport.Connect(endpoint, &error);
    const bool ok = !connected && error.stage == SshStage::kProxyConnect &&
                    error.source == SshErrorSource::kWinsock &&
                    error.code == WSAETIMEDOUT && !transport.connected();
    server.Stop();
    return ok;
}

bool ProbeTransportSocks5MethodFailure() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            SendSocks5Method(client, 0xFF);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }
    SshTransport transport;
    SshError error;
    const SshEndpointConfig endpoint =
        ProxyEndpoint(server.port(), SshProxyType::kSocks5);
    const bool connected = transport.Connect(endpoint, &error);
    const bool ok = !connected && error.stage == SshStage::kProxyAuth &&
                    error.source == SshErrorSource::kProxy &&
                    error.code == 0xFF && !transport.connected() &&
                    transport.session() == nullptr;
    server.Stop();
    return ok;
}

bool ProbeTransportSocks5RepFailure() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            if (!SendSocks5Method(client, 0x00)) {
                return;
            }
            int atyp = 0;
            std::string address;
            int port = 0;
            if (!ReadSocks5Connect(client, &atyp, &address, &port)) {
                return;
            }
            const std::string bound_ipv4("\x7f\x00\x00\x01", 4);
            SendAll(client, Socks5Reply(0x05, 0x01, bound_ipv4, 0x1234));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }
    SshTransport transport;
    SshError error;
    const SshEndpointConfig endpoint =
        ProxyEndpoint(server.port(), SshProxyType::kSocks5);
    const bool connected = transport.Connect(endpoint, &error);
    const bool ok = !connected && error.stage == SshStage::kProxyResponse &&
                    error.source == SshErrorSource::kProxy &&
                    error.code == 0x05 && !transport.connected();
    server.Stop();
    return ok;
}

bool ProbeTransportSocks5ProtocolFailure() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            SendAll(client, std::string("\x04\x00", 2));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        })) {
        return false;
    }
    SshTransport transport;
    SshError error;
    const SshEndpointConfig endpoint =
        ProxyEndpoint(server.port(), SshProxyType::kSocks5);
    const bool connected = transport.Connect(endpoint, &error);
    const bool ok = !connected && error.stage == SshStage::kProxyProtocol &&
                    error.source == SshErrorSource::kProxy && error.code == 0 &&
                    !transport.connected();
    server.Stop();
    return ok;
}

bool ProbeTransportSocks5Unreachable() {
    SshTransport transport;
    SshError error;
    const SshEndpointConfig endpoint =
        ProxyEndpoint(BindAndClosePort(), SshProxyType::kSocks5);
    const bool connected = transport.Connect(endpoint, &error);
    return !connected && error.stage == SshStage::kProxyConnect &&
           error.source == SshErrorSource::kWinsock &&
           !transport.connected();
}

bool ProbeTransportSocks5EntersHandshake() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            if (!SendSocks5Method(client, 0x00)) {
                return;
            }
            int atyp = 0;
            std::string address;
            int port = 0;
            if (!ReadSocks5Connect(client, &atyp, &address, &port)) {
                return;
            }
            if (!SendSocks5Success(client)) {
                return;
            }
            SendAll(client, "SSH-2.0-sutty-test\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        })) {
        return false;
    }
    SshTransport transport;
    SshError error;
    const SshEndpointConfig endpoint =
        ProxyEndpoint(server.port(), SshProxyType::kSocks5);
    const bool connected = transport.Connect(endpoint, &error);
    const bool ok = !connected &&
                    (error.stage == SshStage::kHandshake ||
                     error.stage == SshStage::kTimeout) &&
                    !transport.connected();
    server.Stop();
    return ok;
}

bool ProbeTransport200EntersHandshake() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer&) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            SendAll(client, "HTTP/1.1 200 Connection Established\r\n\r\n");
            SendAll(client, "SSH-2.0-sutty-test\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        })) {
        return false;
    }
    SshTransport transport;
    SshError error;
    const SshEndpointConfig endpoint =
        ProxyEndpoint(server.port(), SshProxyType::kHttpConnect);
    const bool connected = transport.Connect(endpoint, &error);
    const bool ok = !connected &&
                    (error.stage == SshStage::kHandshake ||
                     error.stage == SshStage::kTimeout) &&
                    !transport.connected();
    server.Stop();
    return ok;
}

std::wstring EnvironmentValue(const wchar_t* name) {
    wchar_t value[512]{};
    const DWORD length = GetEnvironmentVariableW(
        name, value, static_cast<DWORD>(std::size(value)));
    if (length == 0 || length >= std::size(value)) {
        return std::wstring();
    }
    return value;
}

bool ProbeRealHttpProxyTransport(bool* ran) {
    const std::wstring target_host = EnvironmentValue(L"SUTTY_TEST_SSH_HOST");
    if (target_host.empty()) {
        *ran = false;
        return true;
    }
    *ran = true;

    const std::wstring target_port_text =
        EnvironmentValue(L"SUTTY_TEST_SSH_PORT");
    const std::uint16_t target_port =
        target_port_text.empty()
            ? 22
            : static_cast<std::uint16_t>(
                  wcstoul(target_port_text.c_str(), nullptr, 10));
    const std::string target_host_utf8 = WideToUtf8(target_host);
    if (target_host_utf8.empty() || target_port == 0) {
        return false;
    }

    TestServer server;
    if (!server.Start([target_host_utf8, target_port](SOCKET client,
                                                     TestServer&) {
            std::string request;
            if (!ReadHeader(client, &request)) {
                return;
            }
            const SOCKET upstream = ConnectTcp(target_host_utf8, target_port);
            if (upstream == INVALID_SOCKET) {
                SendAll(client, "HTTP/1.1 502 Bad Gateway\r\n\r\n");
                return;
            }
            if (!SendAll(client,
                         "HTTP/1.1 200 Connection Established\r\n\r\n")) {
                closesocket(upstream);
                return;
            }
            Tunnel(client, upstream);
            closesocket(upstream);
        })) {
        return false;
    }

    SshTransport transport;
    SshError error;
    SshEndpointConfig endpoint;
    endpoint.host = target_host;
    endpoint.port = target_port;
    endpoint.user = L"probe";
    endpoint.connect_timeout_ms = 5000;
    FirstProxy(endpoint).type = SshProxyType::kHttpConnect;
    FirstProxy(endpoint).host = L"127.0.0.1";
    FirstProxy(endpoint).port = server.port();
    endpoint.host_key_verifier = [](const HostKeyInfo&) {
        return SshHostKeyVerdict::kAccept;
    };

    const bool connected = transport.Connect(endpoint, &error);
    const bool ok = connected && transport.connected() &&
                    transport.session() != nullptr && error.ok();
    if (!ok) {
        const std::wstring formatted = sutty::ssh::FormatSshError(error);
        std::printf("real.http.debug connected=%d transport=%d stage=%d source=%d "
                    "code=%d detail=%s\n",
                    connected ? 1 : 0, transport.connected() ? 1 : 0,
                    static_cast<int>(error.stage),
                    static_cast<int>(error.source), error.code,
                    WideToUtf8(formatted).c_str());
    }
    transport.Close();
    server.Stop();
    return ok;
}

bool ProbeRealSocks5ProxyTransport(bool* ran) {
    const std::wstring target_host = EnvironmentValue(L"SUTTY_TEST_SSH_HOST");
    if (target_host.empty()) {
        *ran = false;
        return true;
    }
    *ran = true;

    const std::wstring target_port_text =
        EnvironmentValue(L"SUTTY_TEST_SSH_PORT");
    const std::uint16_t target_port =
        target_port_text.empty()
            ? 22
            : static_cast<std::uint16_t>(
                  wcstoul(target_port_text.c_str(), nullptr, 10));
    const std::string target_host_utf8 = WideToUtf8(target_host);
    if (target_host_utf8.empty() || target_port == 0) {
        return false;
    }

    TestServer server;
    if (!server.Start([target_host_utf8, target_port](SOCKET client,
                                                     TestServer&) {
            std::string greeting;
            if (!ReadSocks5Greeting(client, &greeting)) {
                return;
            }
            if (!SendSocks5Method(client, 0x00)) {
                return;
            }
            int atyp = 0;
            std::string address;
            int port = 0;
            if (!ReadSocks5Connect(client, &atyp, &address, &port)) {
                return;
            }
            const SOCKET upstream = ConnectTcp(target_host_utf8, target_port);
            if (upstream == INVALID_SOCKET) {
                const std::string bound_ipv4("\x7f\x00\x00\x01", 4);
                SendAll(client, Socks5Reply(0x05, 0x01, bound_ipv4, 0));
                return;
            }
            if (!SendSocks5Success(client)) {
                closesocket(upstream);
                return;
            }
            Tunnel(client, upstream);
            closesocket(upstream);
        })) {
        return false;
    }

    SshTransport transport;
    SshError error;
    SshEndpointConfig endpoint;
    endpoint.host = target_host;
    endpoint.port = target_port;
    endpoint.user = L"probe";
    endpoint.connect_timeout_ms = 5000;
    FirstProxy(endpoint).type = SshProxyType::kSocks5;
    FirstProxy(endpoint).host = L"127.0.0.1";
    FirstProxy(endpoint).port = server.port();
    endpoint.host_key_verifier = [](const HostKeyInfo&) {
        return SshHostKeyVerdict::kAccept;
    };

    const bool connected = transport.Connect(endpoint, &error);
    const bool ok = connected && transport.connected() &&
                    transport.session() != nullptr && error.ok();
    if (!ok) {
        const std::wstring formatted = sutty::ssh::FormatSshError(error);
        std::printf("real.socks5.debug connected=%d transport=%d stage=%d "
                    "source=%d code=%d detail=%s\n",
                    connected ? 1 : 0, transport.connected() ? 1 : 0,
                    static_cast<int>(error.stage),
                    static_cast<int>(error.source), error.code,
                    WideToUtf8(formatted).c_str());
    }
    transport.Close();
    server.Stop();
    return ok;
}

struct ExternalProxyOptions {
    SshProxyType type = SshProxyType::kNone;
    std::string proxy_host;
    std::uint16_t proxy_port = 0;
    std::string target_host;
    std::uint16_t target_port = 0;
    std::string username;
    std::string password;
    std::string expect = "success";
    std::string expect_source;
    int expect_code = -1;
    unsigned timeout_ms = 5000;
};

void PrintExternalUsage() {
    std::printf(
        "usage: sutty_proxy_connector_contract_test --external "
        "--type http|socks5 --proxy-host HOST --proxy-port PORT "
        "--target-host HOST --target-port PORT "
        "[--user USER --pass PASS] "
        "[--expect success|proxy_connect|proxy_auth|proxy_response|"
        "proxy_protocol] [--expect-source SOURCE] [--expect-code CODE] "
        "[--timeout-ms MS]\n");
}

bool ParsePort(const char* text, std::uint16_t* value) {
    if (text == nullptr || *text == '\0' || value == nullptr) {
        return false;
    }
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(text, &end, 10);
    if (end == text || *end != '\0' || parsed == 0 || parsed > 65535) {
        return false;
    }
    *value = static_cast<std::uint16_t>(parsed);
    return true;
}

bool ParseExternalOptions(int argc, char** argv, ExternalProxyOptions* options,
                          std::string* error) {
    if (options == nullptr || error == nullptr) {
        return false;
    }
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto value = [&](std::string* out) {
            if (i + 1 >= argc) {
                *error = arg + " requires a value";
                return false;
            }
            *out = argv[++i];
            return true;
        };

        if (arg == "--type") {
            std::string type;
            if (!value(&type)) {
                return false;
            }
            if (type == "http") {
                options->type = SshProxyType::kHttpConnect;
            } else if (type == "socks5") {
                options->type = SshProxyType::kSocks5;
            } else {
                *error = "--type must be http or socks5";
                return false;
            }
        } else if (arg == "--proxy-host") {
            if (!value(&options->proxy_host)) {
                return false;
            }
        } else if (arg == "--proxy-port") {
            std::string text;
            if (!value(&text)) {
                return false;
            }
            if (!ParsePort(text.c_str(), &options->proxy_port)) {
                *error = "--proxy-port must be 1..65535";
                return false;
            }
        } else if (arg == "--target-host") {
            if (!value(&options->target_host)) {
                return false;
            }
        } else if (arg == "--target-port") {
            std::string text;
            if (!value(&text)) {
                return false;
            }
            if (!ParsePort(text.c_str(), &options->target_port)) {
                *error = "--target-port must be 1..65535";
                return false;
            }
        } else if (arg == "--user") {
            if (!value(&options->username)) {
                return false;
            }
        } else if (arg == "--pass") {
            if (!value(&options->password)) {
                return false;
            }
        } else if (arg == "--expect") {
            if (!value(&options->expect)) {
                return false;
            }
        } else if (arg == "--expect-source") {
            if (!value(&options->expect_source)) {
                return false;
            }
        } else if (arg == "--expect-code") {
            std::string text;
            if (!value(&text)) {
                return false;
            }
            char* end = nullptr;
            const long code = std::strtol(text.c_str(), &end, 10);
            if (end == text.c_str() || *end != '\0' || code < 0) {
                *error = "--expect-code must be a non-negative integer";
                return false;
            }
            options->expect_code = static_cast<int>(code);
        } else if (arg == "--timeout-ms") {
            std::string text;
            if (!value(&text)) {
                return false;
            }
            char* end = nullptr;
            const unsigned long timeout = std::strtoul(text.c_str(), &end, 10);
            if (end == text.c_str() || *end != '\0' || timeout == 0 ||
                timeout > 60000) {
                *error = "--timeout-ms must be 1..60000";
                return false;
            }
            options->timeout_ms = static_cast<unsigned>(timeout);
        } else {
            *error = "unknown argument " + arg;
            return false;
        }
    }

    if (options->type == SshProxyType::kNone || options->proxy_host.empty() ||
        options->proxy_port == 0 || options->target_host.empty() ||
        options->target_port == 0) {
        *error = "type, proxy endpoint and target endpoint are required";
        return false;
    }
    return true;
}

bool ProbeExternalProxy(const ExternalProxyOptions& options) {
    std::wstring proxy_host;
    std::wstring target_host;
    std::wstring username;
    std::wstring password;
    if (!Utf8ToWide(options.proxy_host, &proxy_host) ||
        !Utf8ToWide(options.target_host, &target_host) ||
        !Utf8ToWide(options.username, &username) ||
        !Utf8ToWide(options.password, &password)) {
        std::printf("external invalid_utf8\n");
        return false;
    }

    SshEndpointConfig endpoint;
    endpoint.host = target_host;
    endpoint.port = options.target_port;
    endpoint.user = L"probe";
    endpoint.connect_timeout_ms = options.timeout_ms;
    FirstProxy(endpoint).type = options.type;
    FirstProxy(endpoint).host = proxy_host;
    FirstProxy(endpoint).port = options.proxy_port;
    if (!username.empty()) {
        FirstProxy(endpoint).auth_method = SshProxyAuthMethod::kUsernamePassword;
        FirstProxy(endpoint).username = username;
        FirstProxy(endpoint).password = password;
    }
    endpoint.host_key_verifier = [](const HostKeyInfo&) {
        return SshHostKeyVerdict::kAccept;
    };

    SshTransport transport;
    SshError error;
    const auto started = std::chrono::steady_clock::now();
    const bool connected = transport.Connect(endpoint, &error);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    const bool success = connected && transport.connected() &&
                         transport.session() != nullptr && error.ok();
    const std::string stage =
        success ? "success" : WideToUtf8(sutty::ssh::SshStageName(error.stage));
    const std::string source =
        success ? "none" : WideToUtf8(sutty::ssh::SshErrorSourceName(error.source));

    bool matched = options.expect == stage;
    if (!options.expect_source.empty() &&
        options.expect_source != source) {
        matched = false;
    }
    if (options.expect_code >= 0 && options.expect_code != error.code) {
        matched = false;
    }

    std::printf(
        "external type=%s proxy=%s:%u target=%s:%u expect=%s actual=%s "
        "stage=%s source=%s code=%d elapsed_ms=%lld matched=%d\n",
        options.type == SshProxyType::kHttpConnect ? "http" : "socks5",
        options.proxy_host.c_str(), static_cast<unsigned>(options.proxy_port),
        options.target_host.c_str(), static_cast<unsigned>(options.target_port),
        options.expect.c_str(), stage.c_str(), stage.c_str(), source.c_str(),
        error.code, static_cast<long long>(elapsed.count()),
        matched ? 1 : 0);
    transport.Close();
    return matched;
}

bool ProbeProxyChainChallengeBudgetExhausted() {
    TestServer server;
    if (!server.Start([](SOCKET client, TestServer& server) {
            std::string header;
            if (!ReadHeader(client, &header)) {
                return;
            }
            server.AddRequest(header);
            SendAll(client,
                    "HTTP/1.1 407 Proxy Authentication Required\r\n"
                    "Proxy-Authenticate: Basic realm=\"proxy\"\r\n"
                    "Content-Length: 0\r\n"
                    "Connection: close\r\n\r\n");
        })) {
        return false;
    }

    SshProxyConfig proxy;
    proxy.type = SshProxyType::kHttpConnect;
    proxy.host = L"127.0.0.1";
    proxy.port = server.port();
    proxy.auth_method = SshProxyAuthMethod::kUsernamePassword;
    proxy.username = L"user";
    proxy.password = L"pass";
    sutty::ssh::SshProxyChainConfig chain;
    chain.proxies.push_back(proxy);

    const auto deadline = Clock::now() + std::chrono::milliseconds(500);
    sutty::ssh::SetProxyChainChallengeRetryHookForTest([deadline]() {
        const auto past_deadline =
            deadline + std::chrono::milliseconds(2);
        while (Clock::now() < past_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    sutty::net::UniqueSocket socket;
    SshError error;
    const sutty::ssh::ChainBaseConnect base_connect =
        [](const std::wstring& host, std::uint16_t port,
           Clock::time_point base_deadline,
           sutty::net::UniqueSocket* out_socket, SshError* base_error) {
            return sutty::ssh::ConnectChainBaseTcp(
                host, port, base_deadline, nullptr, true, out_socket,
                base_error);
        };
    const bool connected = sutty::ssh::DialThroughProxyChain(
        chain, L"target.example.test", 22, deadline, base_connect,
        sutty::ssh::SshConnectionRole::kJump, &socket, &error, 2, 3);
    sutty::ssh::SetProxyChainChallengeRetryHookForTest(nullptr);

    const std::vector<std::string> requests = server.Requests();
    const bool ok =
        !connected && !socket.valid() &&
        error.stage == SshStage::kProxyConnect &&
        error.source == SshErrorSource::kWinsock &&
        error.code == WSAETIMEDOUT &&
        error.role == sutty::ssh::SshConnectionRole::kJump &&
        error.jump_index == 2 && error.jump_count == 3 &&
        error.proxy_index == 1 && error.proxy_count == 1 &&
        server.accepted() == 1 && requests.size() == 1 &&
        requests[0].find("CONNECT target.example.test:22 ") == 0 &&
        requests[0].find("Proxy-Authorization") == std::string::npos;
    if (!ok) {
        std::printf(
            "FAIL chain.challenge_budget_exhausted connected=%d stage=%s "
            "source=%s code=%d role=%d jump=%u/%u proxy=%u/%u "
            "accepted=%d requests=%zu\n",
            connected ? 1 : 0,
            WideToUtf8(sutty::ssh::SshStageName(error.stage)).c_str(),
            WideToUtf8(sutty::ssh::SshErrorSourceName(error.source)).c_str(),
            error.code, static_cast<int>(error.role),
            static_cast<unsigned>(error.jump_index),
            static_cast<unsigned>(error.jump_count),
            static_cast<unsigned>(error.proxy_index),
            static_cast<unsigned>(error.proxy_count), server.accepted(),
            requests.size());
    }
    server.Stop();
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    WSADATA data{};
    const int wsa = WSAStartup(MAKEWORD(2, 2), &data);
    if (wsa != 0) {
        std::printf("proxy_connector_contract wsa=%d exit=1\n", wsa);
        return 1;
    }

    if (argc > 1) {
        if (std::string(argv[1]) != "--external") {
            PrintExternalUsage();
            WSACleanup();
            return 2;
        }
        ExternalProxyOptions options;
        std::string error;
        if (!ParseExternalOptions(argc, argv, &options, &error)) {
            std::printf("external parse_error=%s\n", error.c_str());
            PrintExternalUsage();
            WSACleanup();
            return 2;
        }
        const bool external_ok = ProbeExternalProxy(options);
        WSACleanup();
        return external_ok ? 0 : 1;
    }

    bool ok = true;
    ok &= CheckBool("http.success", ProbeHttpSuccess(), true);

    bool credential_ok = false;
    bool challenge_first_ok = false;
    ok &= CheckBool("http.basic_auth",
                    ProbeHttpBasicAuth(&credential_ok, &challenge_first_ok),
                    true);
    ok &= CheckBool("http.basic_auth.decode", credential_ok, true);
    ok &= CheckBool("http.basic_auth.challenge_first", challenge_first_ok,
                    true);
    ok &= CheckBool("http.basic_auth.no_preemptive",
                    ProbeHttpNoChallengeDoesNotSendCredentials(), true);
    ok &= CheckBool("http.basic_auth.non_basic_challenge",
                    ProbeHttpNonBasicChallenge(), true);
    ok &= CheckBool("http.basic_auth.rejected", ProbeHttpBasicRejected(), true);

    ok &= CheckBool("http.407",
                    ProbeHttpFailureStatus(
                        407, ProxyConnectFailure::kAuth),
                    true);
    ok &= CheckBool("http.502",
                    ProbeHttpFailureStatus(
                        502, ProxyConnectFailure::kResponse),
                    true);
    ok &= CheckBool("http.malformed", ProbeHttpMalformed(), true);
    ok &= CheckBool("http.header_limit", ProbeHttpHeaderLimit(), true);
    ok &= CheckBool("http.split_and_preserve",
                    ProbeHttpSplitHeaderAndPreservedBytes(), true);
    ok &= CheckBool("http.timeout", ProbeHttpTimeout(), true);
    ok &= CheckBool("http.unreachable", ProbeHttpUnreachable(), true);
    ok &= CheckBool("http.config_no_network",
                    ProbeHttpConfigAndNoNetwork(), true);
    ok &= CheckBool("factory.validation", ProbeFactoryValidation(), true);

    ok &= CheckBool("socks5.success", ProbeSocks5Success(), true);
    ok &= CheckBool("socks5.auth", ProbeSocks5Auth(), true);
    ok &= CheckBool("socks5.server_selects_no_auth",
                    ProbeSocks5ServerSelectsNoAuth(), true);
    ok &= CheckBool("socks5.method_rejected_ff",
                    ProbeSocks5MethodFailure(0xFF, "socks5_method=0xFF"), true);
    ok &= CheckBool("socks5.method_unsupported",
                    ProbeSocks5MethodFailure(0x01, "0x01"), true);
    ok &= CheckBool("socks5.auth_failure", ProbeSocks5AuthFailure(0x01),
                    true);
    ok &= CheckBool("socks5.auth_status_unknown",
                    ProbeSocks5AuthFailure(0x02), true);
    ok &= CheckBool("socks5.rep_matrix", ProbeSocks5RepFailures(), true);
    ok &= CheckBool("socks5.protocol_method_version",
                    ProbeSocks5ProtocolFailure(0), true);
    ok &= CheckBool("socks5.protocol_reply_version",
                    ProbeSocks5ProtocolFailure(1), true);
    ok &= CheckBool("socks5.protocol_rsv",
                    ProbeSocks5ProtocolFailure(2), true);
    ok &= CheckBool("socks5.protocol_bound_atyp",
                    ProbeSocks5ProtocolFailure(3), true);
    ok &= CheckBool("socks5.split_bound", ProbeSocks5SplitBoundPreserved(),
                    true);

    const std::string ipv4 = std::string("\x7f\x00\x00\x01", 4);
    const std::string ipv6_loopback = std::string(15, '\0') + '\x01';
    const std::string ipv6_link_local =
        std::string("\xfe\x80", 2) + std::string(13, '\0') + '\x01';
    ok &= CheckBool("socks5.target_ipv4",
                    ProbeSocks5TargetEncoding("127.0.0.1", 1, ipv4), true);
    ok &= CheckBool("socks5.target_domain",
                    ProbeSocks5TargetEncoding("example.com", 3,
                                              "example.com"), true);
    ok &= CheckBool("socks5.target_ipv6",
                    ProbeSocks5TargetEncoding("::1", 4, ipv6_loopback), true);
    ok &= CheckBool("socks5.target_ipv6_bracketed",
                    ProbeSocks5TargetEncoding("[::1]", 4, ipv6_loopback), true);
    ok &= CheckBool("socks5.target_ipv6_scope",
                    ProbeSocks5TargetEncoding("[fe80::1%21]", 4,
                                              ipv6_link_local), true);
    ok &= CheckBool("socks5.config_no_network",
                    ProbeSocks5ConfigAndNoNetwork(), true);
    ok &= CheckBool("socks5.unreachable", ProbeSocks5Unreachable(), true);
    ok &= CheckBool("socks5.timeout", ProbeSocks5Timeout(), true);
    ok &= CheckBool("socks5.factory_validation",
                    ProbeSocks5FactoryValidation(), true);

    ok &= CheckBool("transport.407",
                    ProbeTransportProxyFailureStage(
                        SshStage::kProxyAuth, SshErrorSource::kProxy, 407),
                    true);
    ok &= CheckBool("transport.502",
                    ProbeTransportProxyFailureStage(
                        SshStage::kProxyResponse, SshErrorSource::kProxy, 502),
                    true);
    ok &= CheckBool("transport.malformed",
                    ProbeTransportProxyFailureStage(
                        SshStage::kProxyProtocol, SshErrorSource::kProxy, 0),
                    true);
    ok &= CheckBool("transport.proxy_timeout",
                    ProbeTransportProxyTimeout(), true);
    ok &= CheckBool("transport.socks5_method",
                    ProbeTransportSocks5MethodFailure(), true);
    ok &= CheckBool("transport.socks5_rep",
                    ProbeTransportSocks5RepFailure(), true);
    ok &= CheckBool("transport.socks5_protocol",
                    ProbeTransportSocks5ProtocolFailure(), true);
    ok &= CheckBool("transport.socks5_unreachable",
                    ProbeTransportSocks5Unreachable(), true);
    ok &= CheckBool("chain.challenge_budget_exhausted",
                    ProbeProxyChainChallengeBudgetExhausted(), true);
    ok &= CheckBool("transport.socks5_handshake",
                    ProbeTransportSocks5EntersHandshake(), true);
    ok &= CheckBool("transport.200_handshake",
                    ProbeTransport200EntersHandshake(), true);

    bool real_ran = false;
    ok &= CheckBool("transport.real_http_proxy",
                    ProbeRealHttpProxyTransport(&real_ran), true);
    bool real_socks5_ran = false;
    ok &= CheckBool("transport.real_socks5_proxy",
                    ProbeRealSocks5ProxyTransport(&real_socks5_ran), true);

    WSACleanup();
    std::printf(
        "proxy_connector_contract success=1 basic=1 failures=1 "
        "socks5=1 transport=1 real=%d real_socks5=%d exit=%d\n",
        real_ran ? 1 : 0, real_socks5_ran ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
