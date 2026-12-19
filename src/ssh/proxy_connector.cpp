#include "proxy_connector.h"

#include "sutty/secure_wipe.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <new>
#include <string_view>
#include <utility>

namespace sutty::ssh {
namespace {

constexpr std::size_t kMaxProxyHeaderBytes = 16 * 1024;
constexpr int kConfigInvalidArgument = 87;  // ERROR_INVALID_PARAMETER

bool IsBlank(std::wstring_view value) noexcept {
    return value.find_first_not_of(L" \t\r\n") == std::wstring_view::npos;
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

// Callers use this for request/credential buffers that must not survive on the
// heap after a failed or successful proxy handshake.
class SecretString {
public:
    SecretString() = default;
    ~SecretString() { secure::WipeString(value); }

    SecretString(const SecretString&) = delete;
    SecretString& operator=(const SecretString&) = delete;

    std::string value;
};

void Base64EncodeInto(std::string_view input, std::string& encoded) {
    static const char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    encoded.clear();
    encoded.reserve(((input.size() + 2) / 3) * 4);
    for (std::size_t offset = 0; offset < input.size(); offset += 3) {
        const unsigned int b0 = static_cast<unsigned char>(input[offset]);
        const unsigned int b1 =
            offset + 1 < input.size()
                ? static_cast<unsigned int>(
                      static_cast<unsigned char>(input[offset + 1]))
                : 0;
        const unsigned int b2 =
            offset + 2 < input.size()
                ? static_cast<unsigned int>(
                      static_cast<unsigned char>(input[offset + 2]))
                : 0;
        const unsigned int value = (b0 << 16) | (b1 << 8) | b2;
        encoded.push_back(kAlphabet[(value >> 18) & 0x3f]);
        encoded.push_back(kAlphabet[(value >> 12) & 0x3f]);
        encoded.push_back(offset + 1 < input.size()
                              ? kAlphabet[(value >> 6) & 0x3f]
                              : '=');
        encoded.push_back(offset + 2 < input.size()
                              ? kAlphabet[value & 0x3f]
                              : '=');
    }
}

ProxyConnectResult Failure(ProxyConnectFailure failure, int code,
                           int attempts, std::string detail,
                           bool timed_out = false) {
    ProxyConnectResult result;
    result.failure = failure;
    result.code = code;
    result.attempts = attempts;
    result.timed_out = timed_out;
    result.detail = std::move(detail);
    return result;
}

bool BuildAuthority(std::string_view host, int port, std::string* authority,
                    std::string* detail) {
    if (host.empty()) {
        *detail = "target host is empty";
        return false;
    }
    if (host.find('\0') != std::string_view::npos ||
        host.find('\r') != std::string_view::npos ||
        host.find('\n') != std::string_view::npos) {
        *detail = "target host contains control characters";
        return false;
    }
    if (std::any_of(host.begin(), host.end(), [](char character) {
            const unsigned char value = static_cast<unsigned char>(character);
            return value <= 0x20 || value == 0x7f;
        })) {
        *detail = "target host contains control characters";
        return false;
    }
    if (host.front() == '[' || host.back() == ']' ||
        host.find('[') != std::string_view::npos ||
        host.find(']') != std::string_view::npos) {
        if (host.size() < 3 || host.front() != '[' || host.back() != ']') {
            *detail = "target host has unbalanced brackets";
            return false;
        }
    }
    if (port <= 0 || port > 65535) {
        *detail = "target port is outside 1..65535";
        return false;
    }

    std::string normalized(host);
    if (normalized.front() != '[' && normalized.find(':') != std::string::npos) {
        normalized.insert(normalized.begin(), '[');
        normalized.push_back(']');
    }
    *authority = normalized + ":" + std::to_string(port);
    return true;
}

std::string HexByte(int value) {
    char text[5]{};
    std::snprintf(text, sizeof(text), "0x%02X",
                  static_cast<unsigned int>(value) & 0xff);
    return text;
}

const char* Socks5RepName(int rep) {
    switch (rep) {
        case 0x00:
            return "succeeded";
        case 0x01:
            return "general_failure";
        case 0x02:
            return "connection_not_allowed";
        case 0x03:
            return "network_unreachable";
        case 0x04:
            return "host_unreachable";
        case 0x05:
            return "connection_refused";
        case 0x06:
            return "ttl_expired";
        case 0x07:
            return "command_not_supported";
        case 0x08:
            return "address_type_not_supported";
        default:
            return "unknown";
    }
}

const char* Socks5AuthStatusName(int status) {
    switch (status) {
        case 0x00:
            return "succeeded";
        case 0x01:
            return "failure";
        default:
            return "unknown";
    }
}

bool BuildSocks5Target(std::string_view host, int port, std::string* encoded,
                       std::string* detail) {
    if (host.empty()) {
        *detail = "target host is empty";
        return false;
    }
    if (std::any_of(host.begin(), host.end(), [](char character) {
            const unsigned char value = static_cast<unsigned char>(character);
            return value <= 0x20 || value == 0x7f;
        })) {
        *detail = "target host contains control characters";
        return false;
    }
    if (port <= 0 || port > 65535) {
        *detail = "target port is outside 1..65535";
        return false;
    }

    std::string target(host);
    bool bracketed = false;
    if (target.find('[') != std::string::npos ||
        target.find(']') != std::string::npos) {
        if (target.size() < 3 || target.front() != '[' ||
            target.back() != ']' || target.find('[', 1) != std::string::npos ||
            target.find(']') != target.size() - 1) {
            *detail = "target host has unbalanced brackets";
            return false;
        }
        target = target.substr(1, target.size() - 2);
        bracketed = true;
        if (target.empty()) {
            *detail = "target host has an empty IPv6 literal";
            return false;
        }
    }

    std::string ipv6_text = target;
    const std::size_t scope = target.find('%');
    if (scope != std::string::npos) {
        if (scope == 0 || scope + 1 >= target.size()) {
            *detail = "target host has an invalid IPv6 scope";
            return false;
        }
        for (std::size_t index = scope + 1; index < target.size(); ++index) {
            const unsigned char value =
                static_cast<unsigned char>(target[index]);
            if (value < '0' || value > '9') {
                *detail = "target host has an invalid IPv6 scope";
                return false;
            }
        }
        ipv6_text = target.substr(0, scope);
    }

    in_addr address4{};
    if (!bracketed &&
        inet_pton(AF_INET, ipv6_text.c_str(), &address4) == 1) {
        encoded->clear();
        encoded->push_back(1);
        encoded->append(reinterpret_cast<const char*>(&address4),
                        sizeof(address4));
        return true;
    }

    in6_addr address6{};
    if (inet_pton(AF_INET6, ipv6_text.c_str(), &address6) == 1) {
        encoded->clear();
        encoded->push_back(4);
        encoded->append(reinterpret_cast<const char*>(&address6),
                        sizeof(address6));
        return true;
    }

    if (bracketed) {
        *detail = "target host has an invalid IPv6 literal";
        return false;
    }
    if (target.find(':') != std::string::npos) {
        *detail = "target host has an invalid IPv6 literal";
        return false;
    }
    if (target.find('%') != std::string::npos) {
        *detail = "target host has an invalid IPv6 scope";
        return false;
    }
    if (target.size() > 255) {
        *detail = "target domain exceeds 255 bytes";
        return false;
    }

    encoded->clear();
    encoded->push_back(3);
    encoded->push_back(static_cast<char>(target.size()));
    encoded->append(target);
    return true;
}

void AppendPort(std::string* encoded, int port) {
    encoded->push_back(static_cast<char>((port >> 8) & 0xff));
    encoded->push_back(static_cast<char>(port & 0xff));
}

bool SetBlocking(SOCKET socket, bool blocking, std::string* detail) {
    u_long mode = blocking ? 0 : 1;
    if (ioctlsocket(socket, FIONBIO, &mode) != 0) {
        *detail = "proxy socket mode=" + std::to_string(WSAGetLastError());
        return false;
    }
    return true;
}

bool WaitSocket(SOCKET socket, bool for_read, int timeout_ms, int* code,
                std::string* detail, bool* timed_out) {
    fd_set read_set;
    fd_set write_set;
    FD_ZERO(&read_set);
    FD_ZERO(&write_set);
    if (for_read) {
        FD_SET(socket, &read_set);
    } else {
        FD_SET(socket, &write_set);
    }
    timeval timeout{};
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;
    const int selected =
        select(0, for_read ? &read_set : nullptr,
               for_read ? nullptr : &write_set, nullptr, &timeout);
    if (selected > 0) {
        return true;
    }
    if (selected == 0) {
        *timed_out = true;
        *code = WSAETIMEDOUT;
        *detail = "proxy socket wait timed out";
        return false;
    }
    *code = WSAGetLastError();
    *detail = "proxy select=" + std::to_string(*code);
    return false;
}

bool ReadExact(SOCKET socket, std::size_t count,
               sutty::net::Clock::time_point deadline, std::string* data,
               int* code, std::string* detail, bool* timed_out) {
    data->clear();
    data->reserve(count);
    char buffer[4096];
    while (data->size() < count) {
        const int remaining = sutty::net::RemainingMilliseconds(deadline);
        if (remaining <= 0) {
            *timed_out = true;
            *code = WSAETIMEDOUT;
            *detail = "proxy response timed out";
            return false;
        }
        const int chunk = static_cast<int>(std::min<std::size_t>(
            count - data->size(), sizeof(buffer)));
        const int received = recv(socket, buffer, chunk, 0);
        if (received > 0) {
            data->append(buffer, static_cast<std::size_t>(received));
            continue;
        }
        if (received == 0) {
            *code = 0;
            *detail = "proxy closed during response";
            return false;
        }
        const int error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK) {
            *code = error;
            *detail = "proxy response recv=" + std::to_string(error);
            return false;
        }
        if (!WaitSocket(socket, true, remaining, code, detail, timed_out)) {
            return false;
        }
    }
    return true;
}

bool SendAll(SOCKET socket, std::string_view data,
             sutty::net::Clock::time_point deadline, int* code,
             std::string* detail, bool* timed_out) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const int remaining = sutty::net::RemainingMilliseconds(deadline);
        if (remaining <= 0) {
            *timed_out = true;
            *code = WSAETIMEDOUT;
            *detail = "proxy request send timed out";
            return false;
        }
        const int chunk = static_cast<int>(
            std::min<std::size_t>(data.size() - offset, 16384));
        const int sent = send(socket, data.data() + offset, chunk, 0);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent == 0) {
            *code = 0;
            *detail = "proxy request send returned 0";
            return false;
        }
        const int error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK) {
            *code = error;
            *detail = "proxy request send=" + std::to_string(error);
            return false;
        }
        if (!WaitSocket(socket, false, remaining, code, detail, timed_out)) {
            return false;
        }
    }
    return true;
}

bool ConsumeExact(SOCKET socket, std::size_t count,
                  sutty::net::Clock::time_point deadline, int* code,
                  std::string* detail, bool* timed_out) {
    char buffer[4096];
    while (count > 0) {
        const int remaining = sutty::net::RemainingMilliseconds(deadline);
        if (remaining <= 0) {
            *timed_out = true;
            *code = WSAETIMEDOUT;
            *detail = "proxy response consume timed out";
            return false;
        }
        const int chunk = static_cast<int>(
            std::min<std::size_t>(count, sizeof(buffer)));
        const int received = recv(socket, buffer, chunk, 0);
        if (received > 0) {
            count -= static_cast<std::size_t>(received);
            continue;
        }
        if (received == 0) {
            *code = 0;
            *detail = "proxy closed while consuming response";
            return false;
        }
        const int error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK) {
            *code = error;
            *detail = "proxy response consume=" + std::to_string(error);
            return false;
        }
        if (!WaitSocket(socket, true, remaining, code, detail, timed_out)) {
            return false;
        }
    }
    return true;
}

bool ReadProxyHeaders(SOCKET socket, sutty::net::Clock::time_point deadline,
                      std::string* headers, ProxyConnectFailure* failure,
                      int* code, std::string* detail, bool* timed_out) {
    headers->clear();
    *failure = ProxyConnectFailure::kConnect;
    // 16 KiB is too close to the default analyzer stack budget; keep this
    // bounded buffer off the stack and fail closed if allocation fails.
    std::unique_ptr<char[]> peek_buffer(
        new (std::nothrow) char[kMaxProxyHeaderBytes]);
    if (!peek_buffer) {
        *code = ERROR_NOT_ENOUGH_MEMORY;
        *detail = "proxy header buffer allocation failed";
        return false;
    }
    while (true) {
        const int remaining = sutty::net::RemainingMilliseconds(deadline);
        if (remaining <= 0) {
            *timed_out = true;
            *code = WSAETIMEDOUT;
            *detail = "proxy response timed out";
            return false;
        }

        const int available =
            recv(socket, peek_buffer.get(),
                 static_cast<int>(kMaxProxyHeaderBytes), MSG_PEEK);
        if (available > 0) {
            const std::string_view peeked(
                peek_buffer.get(), static_cast<std::size_t>(available));
            const std::size_t end = peeked.find("\r\n\r\n");
            if (end != std::string_view::npos) {
                const std::size_t length = end + 4;
                if (!ConsumeExact(socket, length, deadline, code, detail,
                                  timed_out)) {
                    return false;
                }
                headers->assign(peeked.data(), length);
                return true;
            }
            if (static_cast<std::size_t>(available) >= kMaxProxyHeaderBytes) {
                *failure = ProxyConnectFailure::kProtocol;
                *code = 0;
                *detail = "proxy response header exceeds 16384 bytes";
                return false;
            }
            // The peek keeps the bytes available. Wait briefly for the rest of
            // the header instead of spinning on a readable socket.
            Sleep(1);
            continue;
        }
        if (available == 0) {
            *code = 0;
            *detail = "proxy closed before response";
            return false;
        }
        const int error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK) {
            *code = error;
            *detail = "proxy response recv=" + std::to_string(error);
            return false;
        }
        if (!WaitSocket(socket, true, remaining, code, detail, timed_out)) {
            return false;
        }
    }
}

bool ParseHttpStatus(std::string_view headers, int* status,
                     std::string* detail) {
    const std::size_t line_end = headers.find("\r\n");
    if (line_end == std::string_view::npos) {
        *detail = "proxy response has no HTTP status line";
        return false;
    }
    const std::string_view line = headers.substr(0, line_end);
    if (line.rfind("HTTP/", 0) != 0 || line.size() < 8 ||
        line[5] < '0' || line[5] > '9' || line[6] != '.' ||
        line[7] < '0' || line[7] > '9') {
        *detail = "proxy response has an invalid HTTP status line";
        return false;
    }
    const std::size_t first_space = line.find(' ');
    if (first_space == std::string_view::npos) {
        *detail = "proxy response is missing the HTTP status code";
        return false;
    }
    const std::size_t code_start = line.find_first_not_of(' ', first_space);
    if (code_start == std::string_view::npos ||
        code_start + 3 > line.size()) {
        *detail = "proxy response is missing the HTTP status code";
        return false;
    }
    for (std::size_t index = code_start; index < code_start + 3; ++index) {
        if (line[index] < '0' || line[index] > '9') {
            *detail = "proxy response has an invalid HTTP status code";
            return false;
        }
    }
    if (code_start + 3 < line.size() && line[code_start + 3] != ' ') {
        *detail = "proxy response has an invalid HTTP status code";
        return false;
    }
    *status = (line[code_start] - '0') * 100 +
              (line[code_start + 1] - '0') * 10 +
              (line[code_start + 2] - '0');
    if (*status < 100 || *status > 999) {
        *detail = "proxy response has an invalid HTTP status code";
        return false;
    }
    return true;
}

std::string_view TrimAsciiWhitespace(std::string_view value) {
    while (!value.empty() &&
           (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
    }
    while (!value.empty() &&
           (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1);
    }
    return value;
}

bool AsciiEqualsIgnoreCase(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        char a = left[index];
        char b = right[index];
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<char>(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = static_cast<char>(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

bool HeaderChallengesBasic(std::string_view headers) {
    std::size_t position = headers.find("\r\n");
    if (position == std::string_view::npos) {
        return false;
    }
    position += 2;
    while (position < headers.size()) {
        const std::size_t line_end = headers.find("\r\n", position);
        if (line_end == std::string_view::npos) {
            break;
        }
        const std::string_view line =
            headers.substr(position, line_end - position);
        position = line_end + 2;
        if (line.empty()) {
            break;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            continue;
        }
        if (!AsciiEqualsIgnoreCase(
                TrimAsciiWhitespace(line.substr(0, colon)),
                "Proxy-Authenticate")) {
            continue;
        }
        std::string_view value =
            TrimAsciiWhitespace(line.substr(colon + 1));
        while (!value.empty()) {
            const std::size_t scheme_end = value.find_first_of(" \t,");
            const std::string_view scheme =
                scheme_end == std::string_view::npos
                    ? value
                    : value.substr(0, scheme_end);
            if (AsciiEqualsIgnoreCase(scheme, "Basic")) {
                return true;
            }
            bool in_quotes = false;
            std::size_t index = 0;
            for (; index < value.size(); ++index) {
                const char character = value[index];
                if (character == '"' &&
                    (index == 0 || value[index - 1] != '\\')) {
                    in_quotes = !in_quotes;
                } else if (character == ',' && !in_quotes) {
                    break;
                }
            }
            if (index >= value.size()) {
                break;
            }
            value = TrimAsciiWhitespace(value.substr(index + 1));
        }
    }
    return false;
}

class HttpConnectProxyConnector final : public ProxyConnector {
public:
    HttpConnectProxyConnector(std::string proxy_host, std::uint16_t proxy_port,
                              bool use_auth, std::string username,
                              std::string password)
        : proxy_host_(std::move(proxy_host)),
          proxy_port_(proxy_port),
          use_auth_(use_auth),
          username_(std::move(username)),
          password_(std::move(password)) {}

    ~HttpConnectProxyConnector() override {
        secure::WipeString(password_);
    }

    HttpConnectProxyConnector(const HttpConnectProxyConnector&) = delete;
    HttpConnectProxyConnector& operator=(const HttpConnectProxyConnector&) =
        delete;

    ProxyConnectResult Connect(const std::string& target_host,
                               int target_port,
                               sutty::net::Clock::time_point deadline) override {
        std::string authority;
        std::string detail;
        if (!BuildAuthority(target_host, target_port, &authority, &detail)) {
            return Failure(ProxyConnectFailure::kConfig,
                           kConfigInvalidArgument, 0, std::move(detail));
        }

        bool retried_with_auth = false;
        for (;;) {
            sutty::net::UniqueSocket socket;
            int attempts = 0;
            ProxyConnectResult connect_failure;
            if (!OpenProxyConnection(&socket, deadline, &attempts,
                                     &connect_failure)) {
                return connect_failure;
            }
            ProxyConnectResult result = Exchange(
                std::move(socket), authority, deadline,
                use_auth_ && retried_with_auth, attempts);
            // Challenge-first Basic: never send credentials proactively.
            // Retry at most once on a fresh connection after an explicit Basic
            // challenge; many proxies close the connection after 407.
            if (!result.ok() && result.failure == ProxyConnectFailure::kAuth &&
                result.code == 407 && result.basic_challenge && use_auth_ &&
                !retried_with_auth) {
                retried_with_auth = true;
                continue;
            }
            return result;
        }
    }

    ProxyConnectResult ConnectOver(
        sutty::net::UniqueSocket connected_socket,
        const std::string& target_host, int target_port,
        sutty::net::Clock::time_point deadline,
        bool send_http_basic_auth) override {
        std::string authority;
        std::string detail;
        if (!BuildAuthority(target_host, target_port, &authority, &detail)) {
            return Failure(ProxyConnectFailure::kConfig,
                           kConfigInvalidArgument, 0, std::move(detail));
        }
        if (!connected_socket.valid()) {
            return Failure(ProxyConnectFailure::kConnect,
                           ERROR_INVALID_HANDLE, 0,
                           "proxy stream socket is not connected");
        }
        if (sutty::net::RemainingMilliseconds(deadline) <= 0) {
            return Failure(ProxyConnectFailure::kConnect, WSAETIMEDOUT, 0,
                           "proxy connect budget exhausted", true);
        }
        detail.clear();
        if (!SetBlocking(connected_socket.get(), false, &detail)) {
            return Failure(ProxyConnectFailure::kConnect, 0, 0,
                           std::move(detail));
        }
        int receive_buffer = static_cast<int>(kMaxProxyHeaderBytes * 4);
        setsockopt(connected_socket.get(), SOL_SOCKET, SO_RCVBUF,
                   reinterpret_cast<const char*>(&receive_buffer),
                   sizeof(receive_buffer));
        return Exchange(std::move(connected_socket), authority, deadline,
                        send_http_basic_auth && use_auth_, 0);
    }

private:
    void BuildRequest(bool include_auth, const std::string& authority,
                      SecretString* request) const {
        constexpr std::string_view kConnectPrefix = "CONNECT ";
        constexpr std::string_view kHttpVersion = " HTTP/1.1\r\nHost: ";
        constexpr std::string_view kKeepAlive =
            "\r\nProxy-Connection: Keep-Alive\r\n";
        constexpr std::string_view kAuthorization =
            "Proxy-Authorization: Basic ";
        constexpr std::string_view kCrlf = "\r\n";
        const std::size_t credential_size =
            include_auth ? username_.size() + 1 + password_.size()
                         : static_cast<std::size_t>(0);
        const std::size_t token_size =
            include_auth ? ((credential_size + 2) / 3) * 4
                         : static_cast<std::size_t>(0);
        request->value.clear();
        request->value.reserve(
            kConnectPrefix.size() + authority.size() + kHttpVersion.size() +
            authority.size() + kKeepAlive.size() +
            (include_auth ? kAuthorization.size() + token_size + kCrlf.size()
                          : 0) +
            kCrlf.size());
        request->value.append(kConnectPrefix);
        request->value.append(authority);
        request->value.append(kHttpVersion);
        request->value.append(authority);
        request->value.append(kKeepAlive);
        if (include_auth) {
            SecretString credentials;
            credentials.value.reserve(credential_size);
            credentials.value.append(username_);
            credentials.value.push_back(':');
            credentials.value.append(password_);
            SecretString token;
            Base64EncodeInto(credentials.value, token.value);
            request->value.append(kAuthorization);
            request->value.append(token.value);
            request->value.append(kCrlf);
        }
        request->value.append(kCrlf);
    }

    ProxyConnectResult Exchange(sutty::net::UniqueSocket socket,
                                const std::string& authority,
                                sutty::net::Clock::time_point deadline,
                                bool include_auth,
                                int attempts) {
        SecretString request;
        BuildRequest(include_auth, authority, &request);
        int code = 0;
        bool timed_out = false;
        std::string detail;
        if (!SendAll(socket.get(), request.value, deadline, &code, &detail,
                     &timed_out)) {
            return Failure(ProxyConnectFailure::kConnect, code, attempts,
                           std::move(detail), timed_out);
        }
        secure::WipeString(request.value);

        std::string headers;
        ProxyConnectFailure read_failure = ProxyConnectFailure::kConnect;
        if (!ReadProxyHeaders(socket.get(), deadline, &headers, &read_failure,
                              &code, &detail, &timed_out)) {
            return Failure(read_failure, code, attempts, std::move(detail),
                           timed_out);
        }

        int status = 0;
        if (!ParseHttpStatus(headers, &status, &detail)) {
            return Failure(ProxyConnectFailure::kProtocol, 0, attempts,
                           std::move(detail));
        }

        const bool basic_challenge =
            status == 407 && use_auth_ && HeaderChallengesBasic(headers);
        if (status < 200 || status >= 300) {
            const ProxyConnectFailure failure =
                status == 407 ? ProxyConnectFailure::kAuth
                              : ProxyConnectFailure::kResponse;
            ProxyConnectResult result = Failure(
                failure, status, attempts, "proxy_status=" + std::to_string(status));
            result.basic_challenge = basic_challenge;
            return result;
        }

        if (!SetBlocking(socket.get(), true, &detail)) {
            return Failure(ProxyConnectFailure::kConnect, 0, attempts,
                           std::move(detail));
        }

        ProxyConnectResult result;
        result.socket = std::move(socket);
        result.code = status;
        result.attempts = attempts;
        return result;
    }

    bool OpenProxyConnection(sutty::net::UniqueSocket* out_socket,
                             sutty::net::Clock::time_point deadline,
                             int* out_attempts,
                             ProxyConnectResult* failure) {
        if (sutty::net::RemainingMilliseconds(deadline) <= 0) {
            *failure = Failure(ProxyConnectFailure::kConnect, WSAETIMEDOUT, 0,
                               "proxy connect budget exhausted", true);
            return false;
        }
        const sutty::net::TcpConnectOutcome proxy_outcome =
            sutty::net::ConnectTcpDeadline(proxy_host_, proxy_port_, deadline);
        if (!proxy_outcome.ok()) {
            std::string message = "proxy connect failed";
            if (!proxy_outcome.detail.empty()) {
                message += ": ";
                message += proxy_outcome.detail;
            }
            if (proxy_outcome.status == sutty::net::TcpStatus::Timeout) {
                *failure = Failure(ProxyConnectFailure::kConnect,
                                   WSAETIMEDOUT, proxy_outcome.attempts,
                                   std::move(message), true);
            } else {
                *failure = Failure(ProxyConnectFailure::kConnect,
                                   proxy_outcome.nativeError,
                                   proxy_outcome.attempts,
                                   std::move(message));
            }
            return false;
        }
        out_socket->Reset(proxy_outcome.socket);
        *out_attempts = proxy_outcome.attempts;
        std::string blocking_detail;
        if (!SetBlocking(out_socket->get(), false, &blocking_detail)) {
            *failure = Failure(ProxyConnectFailure::kConnect, 0, *out_attempts,
                               std::move(blocking_detail));
            return false;
        }
        // Win7 may cap MSG_PEEK at the default 8 KiB receive buffer. Keep the
        // 16 KiB header limit observable in one peek so oversized proxy
        // responses fail as kProtocol instead of looking like a closed peer.
        int receive_buffer = static_cast<int>(kMaxProxyHeaderBytes * 4);
        setsockopt(out_socket->get(), SOL_SOCKET, SO_RCVBUF,
                   reinterpret_cast<const char*>(&receive_buffer),
                   sizeof(receive_buffer));
        return true;
    }

    std::string proxy_host_;
    std::uint16_t proxy_port_ = 0;
    bool use_auth_ = false;
    std::string username_;
    std::string password_;
};

class Socks5ProxyConnector final : public ProxyConnector {
public:
    Socks5ProxyConnector(std::string proxy_host, std::uint16_t proxy_port,
                         bool use_auth, std::string username,
                         std::string password)
        : proxy_host_(std::move(proxy_host)),
          proxy_port_(proxy_port),
          use_auth_(use_auth),
          username_(std::move(username)),
          password_(std::move(password)) {}

    ~Socks5ProxyConnector() override {
        secure::WipeString(password_);
    }

    Socks5ProxyConnector(const Socks5ProxyConnector&) = delete;
    Socks5ProxyConnector& operator=(const Socks5ProxyConnector&) = delete;

    ProxyConnectResult Connect(const std::string& target_host,
                               int target_port,
                               sutty::net::Clock::time_point deadline) override {
        std::string target;
        std::string detail;
        if (!BuildSocks5Target(target_host, target_port, &target, &detail)) {
            return Failure(ProxyConnectFailure::kConfig,
                           kConfigInvalidArgument, 0, std::move(detail));
        }
        if (use_auth_ &&
            (username_.empty() || password_.empty() ||
             username_.size() > 255 || password_.size() > 255)) {
            return Failure(ProxyConnectFailure::kConfig,
                           kConfigInvalidArgument, 0,
                           "SOCKS5 credentials are invalid");
        }
        if (sutty::net::RemainingMilliseconds(deadline) <= 0) {
            return Failure(ProxyConnectFailure::kConnect, WSAETIMEDOUT, 0,
                           "proxy connect budget exhausted", true);
        }

        const sutty::net::TcpConnectOutcome proxy_outcome =
            sutty::net::ConnectTcpDeadline(proxy_host_, proxy_port_, deadline);
        if (!proxy_outcome.ok()) {
            std::string message = "proxy connect failed";
            if (!proxy_outcome.detail.empty()) {
                message += ": ";
                message += proxy_outcome.detail;
            }
            if (proxy_outcome.status == sutty::net::TcpStatus::Timeout) {
                return Failure(ProxyConnectFailure::kConnect, WSAETIMEDOUT,
                               proxy_outcome.attempts, std::move(message),
                               true);
            }
            return Failure(ProxyConnectFailure::kConnect,
                           proxy_outcome.nativeError, proxy_outcome.attempts,
                           std::move(message));
        }

        sutty::net::UniqueSocket socket;
        socket.Reset(proxy_outcome.socket);
        const int attempts = proxy_outcome.attempts;
        if (!SetBlocking(socket.get(), false, &detail)) {
            return Failure(ProxyConnectFailure::kConnect, 0, attempts,
                           std::move(detail));
        }

        return Exchange(std::move(socket), target, target_port, deadline,
                        attempts);
    }

    ProxyConnectResult ConnectOver(
        sutty::net::UniqueSocket connected_socket,
        const std::string& target_host, int target_port,
        sutty::net::Clock::time_point deadline,
        bool /*send_http_basic_auth*/) override {
        std::string target;
        std::string detail;
        if (!BuildSocks5Target(target_host, target_port, &target, &detail)) {
            return Failure(ProxyConnectFailure::kConfig,
                           kConfigInvalidArgument, 0, std::move(detail));
        }
        if (use_auth_ &&
            (username_.empty() || password_.empty() ||
             username_.size() > 255 || password_.size() > 255)) {
            return Failure(ProxyConnectFailure::kConfig,
                           kConfigInvalidArgument, 0,
                           "SOCKS5 credentials are invalid");
        }
        if (!connected_socket.valid()) {
            return Failure(ProxyConnectFailure::kConnect,
                           ERROR_INVALID_HANDLE, 0,
                           "proxy stream socket is not connected");
        }
        if (sutty::net::RemainingMilliseconds(deadline) <= 0) {
            return Failure(ProxyConnectFailure::kConnect, WSAETIMEDOUT, 0,
                           "proxy connect budget exhausted", true);
        }
        detail.clear();
        if (!SetBlocking(connected_socket.get(), false, &detail)) {
            return Failure(ProxyConnectFailure::kConnect, 0, 0,
                           std::move(detail));
        }
        return Exchange(std::move(connected_socket), target, target_port,
                        deadline, 0);
    }

private:
    ProxyConnectResult Exchange(sutty::net::UniqueSocket socket,
                                const std::string& target,
                                int target_port,
                                sutty::net::Clock::time_point deadline,
                                int attempts) {
        int code = 0;
        bool timed_out = false;
        std::string detail;
        std::string greeting;
        greeting.push_back(0x05);
        greeting.push_back(use_auth_ ? 0x02 : 0x01);
        greeting.push_back(0x00);
        if (use_auth_) {
            greeting.push_back(0x02);
        }
        if (!SendAll(socket.get(), greeting, deadline, &code, &detail,
                     &timed_out)) {
            return Failure(ProxyConnectFailure::kConnect, code, attempts,
                           std::move(detail), timed_out);
        }

        std::string method;
        if (!ReadExact(socket.get(), 2, deadline, &method, &code, &detail,
                       &timed_out)) {
            return Failure(ProxyConnectFailure::kConnect, code, attempts,
                           std::move(detail), timed_out);
        }
        if (method[0] != 0x05) {
            return Failure(ProxyConnectFailure::kProtocol, 0, attempts,
                           "invalid SOCKS5 version in method reply");
        }
        const int method_code = static_cast<unsigned char>(method[1]);
        if (method_code == 0x02) {
            if (!use_auth_) {
                return Failure(ProxyConnectFailure::kAuth, 0x02, attempts,
                               "SOCKS5 proxy requires username/password");
            }
            SecretString auth;
            auth.value.reserve(3 + username_.size() + password_.size());
            auth.value.push_back(0x01);
            auth.value.push_back(static_cast<char>(username_.size()));
            auth.value.append(username_);
            auth.value.push_back(static_cast<char>(password_.size()));
            auth.value.append(password_);
            if (!SendAll(socket.get(), auth.value, deadline, &code, &detail,
                         &timed_out)) {
                return Failure(ProxyConnectFailure::kConnect, code, attempts,
                               std::move(detail), timed_out);
            }

            std::string auth_reply;
            if (!ReadExact(socket.get(), 2, deadline, &auth_reply, &code,
                           &detail, &timed_out)) {
                return Failure(ProxyConnectFailure::kConnect, code, attempts,
                               std::move(detail), timed_out);
            }
            if (auth_reply[0] != 0x01) {
                return Failure(ProxyConnectFailure::kProtocol, 0, attempts,
                               "invalid SOCKS5 auth reply version");
            }
            const int auth_status =
                static_cast<unsigned char>(auth_reply[1]);
            if (auth_status != 0x00) {
                return Failure(
                    ProxyConnectFailure::kAuth, auth_status, attempts,
                    "socks5_auth_status=" + HexByte(auth_status) + " (" +
                        Socks5AuthStatusName(auth_status) + ")");
            }
        } else if (method_code == 0xFF) {
            return Failure(ProxyConnectFailure::kAuth, 0xFF, attempts,
                           "socks5_method=0xFF");
        } else if (method_code != 0x00) {
            return Failure(ProxyConnectFailure::kAuth, method_code, attempts,
                           "unsupported SOCKS5 auth method " +
                               HexByte(method_code));
        }

        std::string request;
        request.push_back(0x05);
        request.push_back(0x01);
        request.push_back(0x00);
        request.append(target);
        AppendPort(&request, target_port);
        if (!SendAll(socket.get(), request, deadline, &code, &detail,
                     &timed_out)) {
            return Failure(ProxyConnectFailure::kConnect, code, attempts,
                           std::move(detail), timed_out);
        }

        std::string reply;
        if (!ReadExact(socket.get(), 4, deadline, &reply, &code, &detail,
                       &timed_out)) {
            return Failure(ProxyConnectFailure::kConnect, code, attempts,
                           std::move(detail), timed_out);
        }
        if (reply[0] != 0x05 || reply[2] != 0x00) {
            return Failure(ProxyConnectFailure::kProtocol, 0, attempts,
                           "invalid SOCKS5 reply header");
        }
        const int rep = static_cast<unsigned char>(reply[1]);
        if (rep != 0x00) {
            return Failure(ProxyConnectFailure::kResponse, rep, attempts,
                           "socks5_rep=" + HexByte(rep) + " (" +
                               Socks5RepName(rep) + ")");
        }
        const int bound_atyp = static_cast<unsigned char>(reply[3]);
        std::string bound_address;
        if (bound_atyp == 0x01) {
            if (!ReadExact(socket.get(), 4, deadline, &bound_address, &code,
                           &detail, &timed_out)) {
                return Failure(ProxyConnectFailure::kConnect, code, attempts,
                               std::move(detail), timed_out);
            }
        } else if (bound_atyp == 0x04) {
            if (!ReadExact(socket.get(), 16, deadline, &bound_address, &code,
                           &detail, &timed_out)) {
                return Failure(ProxyConnectFailure::kConnect, code, attempts,
                               std::move(detail), timed_out);
            }
        } else if (bound_atyp == 0x03) {
            std::string length_byte;
            if (!ReadExact(socket.get(), 1, deadline, &length_byte, &code,
                           &detail, &timed_out)) {
                return Failure(ProxyConnectFailure::kConnect, code, attempts,
                               std::move(detail), timed_out);
            }
            const std::size_t domain_length =
                static_cast<unsigned char>(length_byte[0]);
            if (domain_length == 0) {
                return Failure(ProxyConnectFailure::kProtocol, 0, attempts,
                               "empty SOCKS5 bound domain");
            }
            if (!ReadExact(socket.get(), domain_length, deadline,
                           &bound_address, &code, &detail, &timed_out)) {
                return Failure(ProxyConnectFailure::kConnect, code, attempts,
                               std::move(detail), timed_out);
            }
        } else {
            return Failure(ProxyConnectFailure::kProtocol, 0, attempts,
                           "unsupported SOCKS5 bound address type");
        }

        std::string bound_port;
        if (!ReadExact(socket.get(), 2, deadline, &bound_port, &code, &detail,
                       &timed_out)) {
            return Failure(ProxyConnectFailure::kConnect, code, attempts,
                           std::move(detail), timed_out);
        }
        if (!SetBlocking(socket.get(), true, &detail)) {
            return Failure(ProxyConnectFailure::kConnect, 0, attempts,
                           std::move(detail));
        }

        ProxyConnectResult result;
        result.socket = std::move(socket);
        result.attempts = attempts;
        return result;
    }

    std::string proxy_host_;
    std::uint16_t proxy_port_ = 0;
    bool use_auth_ = false;
    std::string username_;
    std::string password_;
};

}  // namespace

std::unique_ptr<ProxyConnector> CreateHttpConnectProxyConnector(
    const SshProxyConfig& proxy, ProxyConnectResult* error) {
    if (error != nullptr) {
        *error = ProxyConnectResult{};
    }

    if (proxy.type != SshProxyType::kHttpConnect) {
        if (error != nullptr) {
            *error = Failure(ProxyConnectFailure::kConfig,
                             kConfigInvalidArgument, 0,
                             "proxy type is not HTTP CONNECT");
        }
        return nullptr;
    }
    if (IsBlank(proxy.host)) {
        if (error != nullptr) {
            *error = Failure(ProxyConnectFailure::kConfig,
                             kConfigInvalidArgument, 0,
                             "proxy host is empty");
        }
        return nullptr;
    }
    if (proxy.port == 0) {
        if (error != nullptr) {
            *error = Failure(ProxyConnectFailure::kConfig,
                             kConfigInvalidArgument, 0,
                             "proxy port is zero");
        }
        return nullptr;
    }

    const std::string host = WideToUtf8(proxy.host);
    if (host.empty()) {
        if (error != nullptr) {
            *error = Failure(ProxyConnectFailure::kConfig,
                             kConfigInvalidArgument, 0,
                             "proxy host is not valid UTF-8");
        }
        return nullptr;
    }

    std::string username;
    SecretString password;
    bool use_auth = false;
    switch (proxy.auth_method) {
        case SshProxyAuthMethod::kNone:
            break;
        case SshProxyAuthMethod::kUsernamePassword:
            if (IsBlank(proxy.username)) {
                if (error != nullptr) {
                    *error = Failure(ProxyConnectFailure::kConfig,
                                     kConfigInvalidArgument, 0,
                                     "proxy username is empty");
                }
                return nullptr;
            }
            if (proxy.password.empty()) {
                if (error != nullptr) {
                    *error = Failure(ProxyConnectFailure::kConfig,
                                     kConfigInvalidArgument, 0,
                                     "proxy password is empty");
                }
                return nullptr;
            }
            username = WideToUtf8(proxy.username);
            if (username.empty()) {
                if (error != nullptr) {
                    *error = Failure(ProxyConnectFailure::kConfig,
                                     kConfigInvalidArgument, 0,
                                     "proxy username is not valid UTF-8");
                }
                return nullptr;
            }
            password.value = WideToUtf8(proxy.password);
            if (password.value.empty()) {
                if (error != nullptr) {
                    *error = Failure(ProxyConnectFailure::kConfig,
                                     kConfigInvalidArgument, 0,
                                     "proxy password is not valid UTF-8");
                }
                return nullptr;
            }
            use_auth = true;
            break;
        default:
            if (error != nullptr) {
                *error = Failure(
                    ProxyConnectFailure::kConfig, kConfigInvalidArgument, 0,
                    "unknown proxy authentication method");
            }
            return nullptr;
    }

    return std::make_unique<HttpConnectProxyConnector>(
        host, proxy.port, use_auth, std::move(username), std::move(password.value));
}

std::unique_ptr<ProxyConnector> CreateSocks5ProxyConnector(
    const SshProxyConfig& proxy, ProxyConnectResult* error) {
    if (error != nullptr) {
        *error = ProxyConnectResult{};
    }

    if (proxy.type != SshProxyType::kSocks5) {
        if (error != nullptr) {
            *error = Failure(ProxyConnectFailure::kConfig,
                             kConfigInvalidArgument, 0,
                             "proxy type is not SOCKS5");
        }
        return nullptr;
    }
    if (IsBlank(proxy.host)) {
        if (error != nullptr) {
            *error = Failure(ProxyConnectFailure::kConfig,
                             kConfigInvalidArgument, 0,
                             "proxy host is empty");
        }
        return nullptr;
    }
    if (proxy.port == 0) {
        if (error != nullptr) {
            *error = Failure(ProxyConnectFailure::kConfig,
                             kConfigInvalidArgument, 0,
                             "proxy port is zero");
        }
        return nullptr;
    }

    const std::string host = WideToUtf8(proxy.host);
    if (host.empty()) {
        if (error != nullptr) {
            *error = Failure(ProxyConnectFailure::kConfig,
                             kConfigInvalidArgument, 0,
                             "proxy host is not valid UTF-8");
        }
        return nullptr;
    }

    std::string username;
    SecretString password;
    bool use_auth = false;
    switch (proxy.auth_method) {
        case SshProxyAuthMethod::kNone:
            break;
        case SshProxyAuthMethod::kUsernamePassword:
            if (IsBlank(proxy.username)) {
                if (error != nullptr) {
                    *error = Failure(ProxyConnectFailure::kConfig,
                                     kConfigInvalidArgument, 0,
                                     "proxy username is empty");
                }
                return nullptr;
            }
            if (proxy.password.empty()) {
                if (error != nullptr) {
                    *error = Failure(ProxyConnectFailure::kConfig,
                                     kConfigInvalidArgument, 0,
                                     "proxy password is empty");
                }
                return nullptr;
            }
            username = WideToUtf8(proxy.username);
            if (username.empty()) {
                if (error != nullptr) {
                    *error = Failure(ProxyConnectFailure::kConfig,
                                     kConfigInvalidArgument, 0,
                                     "proxy username is not valid UTF-8");
                }
                return nullptr;
            }
            password.value = WideToUtf8(proxy.password);
            if (password.value.empty()) {
                if (error != nullptr) {
                    *error = Failure(ProxyConnectFailure::kConfig,
                                     kConfigInvalidArgument, 0,
                                     "proxy password is not valid UTF-8");
                }
                return nullptr;
            }
            if (username.size() > 255 || password.value.size() > 255) {
                secure::WipeString(password.value);
                if (error != nullptr) {
                    *error = Failure(ProxyConnectFailure::kConfig,
                                     kConfigInvalidArgument, 0,
                                     "SOCKS5 credentials exceed 255 bytes");
                }
                return nullptr;
            }
            use_auth = true;
            break;
        default:
            if (error != nullptr) {
                *error = Failure(
                    ProxyConnectFailure::kConfig, kConfigInvalidArgument, 0,
                    "unknown proxy authentication method");
            }
            return nullptr;
    }

    return std::make_unique<Socks5ProxyConnector>(
        host, proxy.port, use_auth, std::move(username), std::move(password.value));
}

}  // namespace sutty::ssh
