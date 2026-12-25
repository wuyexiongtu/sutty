#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "host_key_trust.h"
#include "socket_handle.h"

namespace sutty::ssh {

// P1-05a-1 owns the stable session contract. P1-05a-3 adds the concrete
// libssh2-backed session without exposing libssh2 types here.
enum class SshAuthMethod : std::uint8_t {
    kPassword = 0,
    kPublicKey,
    kKeyboardInteractive,
};

enum class SshStage : std::uint8_t {
    kNone = 0,
    kConfig,
    kDns,
    kTcpConnect,
    // P2-04a-0 freezes the proxy failure taxonomy. Proxy DNS/TCP failures use
    // kProxyConnect; authentication/authorization failures use kProxyAuth;
    // a syntactically valid but rejected request uses kProxyResponse; malformed
    // proxy protocol data uses kProxyProtocol.
    kProxyConnect,
    kProxyAuth,
    kProxyResponse,
    kProxyProtocol,
    kHandshake,
    kHostKeyUnknown,
    kHostKeyChanged,
    kAuth,
    // P2-05a-0 jump-only stages. kDirectTcpip covers opening the jump
    // channel and kBridge covers the local loopback listener/pump. Target
    // sessions keep using kChannel/kPty/kIo for their own lifecycle.
    kDirectTcpip,
    kBridge,
    kChannel,
    kPty,
    kIo,
    kTimeout,
    kClosed,
};

// P2-05a-0 identifies which hop produced an SshError. The default target role
// preserves every pre-P2-05 message and log format.
enum class SshConnectionRole : std::uint8_t {
    kTarget = 0,
    kJump,
};

enum class SshErrorSource : std::uint8_t {
    kNone = 0,
    kConfig,
    kWinsock,
    kLibssh2,
    kProxy,
    kInternal,
};

// Stable user-facing DNS failure classes. The transport maps resolver outcomes
// once; the session/UI layer must not parse error.detail to choose a phrase.
enum class SshFailureKind : std::uint8_t {
    kNone = 0,
    kDnsTimeout,
    kDnsCapacity,
    kDnsAllocation,
    kDnsResolve,
};

enum class SshProxyType : std::uint8_t {
    kNone = 0,
    kHttpConnect,
    kSocks5,
};

enum class SshProxyAuthMethod : std::uint8_t {
    kNone = 0,
    kUsernamePassword,
};

// P2-04a-0 transport-only proxy contract. Proxy credentials are memory-only and
// must never be written to a file, registry or diagnostic detail. A kNone proxy
// ignores the remaining fields; callers should still clear stale secrets.
struct SshProxyConfig {
    SshProxyConfig() = default;
    SshProxyConfig(const SshProxyConfig&) = default;
    SshProxyConfig& operator=(const SshProxyConfig&) = default;
    SshProxyConfig(SshProxyConfig&& other) noexcept;
    SshProxyConfig& operator=(SshProxyConfig&& other) noexcept;

    SshProxyType type = SshProxyType::kNone;
    std::wstring host;
    std::uint16_t port = 0;
    SshProxyAuthMethod auth_method = SshProxyAuthMethod::kNone;
    std::wstring username;
    std::wstring password;

    // Zeroes password before clearing it.
    void ClearSecrets() noexcept;
    ~SshProxyConfig() { ClearSecrets(); }
};

struct SshError {
    // Default target preserves every pre-P2-05 message and log format.
    SshConnectionRole role = SshConnectionRole::kTarget;
    // RC-04-3: 1-based failing node/proxy location. 0 means unset/target for
    // jump_index and non-proxy for proxy_index; counts are 0 when not a chain.
    std::uint8_t jump_index = 0;
    std::uint8_t jump_count = 0;
    std::uint8_t proxy_index = 0;
    std::uint8_t proxy_count = 0;
    SshStage stage = SshStage::kNone;
    SshErrorSource source = SshErrorSource::kNone;
    SshFailureKind failure = SshFailureKind::kNone;
    int code = 0;
    // Safe diagnostic text only. Passwords, passphrases and key material must
    // never be placed here; the UI can display this field directly.
    std::wstring detail;

    bool ok() const noexcept { return stage == SshStage::kNone; }
    void Clear() noexcept;
};

const wchar_t* SshStageName(SshStage stage) noexcept;
const wchar_t* SshConnectionRoleName(SshConnectionRole role) noexcept;
const wchar_t* SshAuthMethodName(SshAuthMethod method) noexcept;
const wchar_t* SshProxyTypeName(SshProxyType type) noexcept;
const wchar_t* SshProxyAuthMethodName(SshProxyAuthMethod method) noexcept;
const wchar_t* SshErrorSourceName(SshErrorSource source) noexcept;
const wchar_t* SshFailureKindName(SshFailureKind failure) noexcept;

// Returns an empty string for an OK error. Format: stage=<name>
// source=<name> code=<n> [role=jump] [detail=<text>]. role is omitted for the
// target role so pre-P2-05 diagnostics remain byte-compatible.
std::wstring FormatSshError(const SshError& error);

// Called for keyboard-interactive challenges. prompts may be empty. On true,
// responses must contain exactly one response per prompt; on false the
// session reports SshStage::kAuth.
using SshKeyboardInteractiveCallback = std::function<bool(
    const std::wstring& name,
    const std::wstring& instruction,
    const std::vector<std::wstring>& prompts,
    std::vector<std::wstring>* responses)>;

// Three-state result for an explicit host-key decision. kReject maps to
// host_key_unknown; kChanged maps to host_key_changed and must not overwrite a
// previously trusted in-memory key.
enum class SshHostKeyVerdict : std::uint8_t {
    kAccept = 0,
    kReject,
    kChanged,
};

// Called on the transport's owning thread after the SSH handshake and before
// authentication. Return kAccept only after the caller has accepted the host
// key. The callback must not access UI objects directly; the worker/UI bridge
// is responsible for marshaling a decision. P2-03a-3 requires this callback for
// every successful transport connection; there is no known_hosts fallback.
using SshHostKeyVerifier = std::function<SshHostKeyVerdict(
    const HostKeyInfo& host_key)>;

// P2-07b-1 transport keepalive. Production defaults are frozen by
// docs/p2-07-contract.md and are not exposed in the connection UI.
struct SshKeepAliveConfig {
    std::uint32_t idle_ms = 30000;
    std::uint32_t interval_ms = 5000;
    std::uint32_t retry_count = 3;
};

// RC-04-0 chain limits (docs/post-rc/rc-04-0-contract.md): at most four SSH
// jump hops and four proxy hops across the whole chain.
constexpr std::size_t kMaxSshJumpHops = 4;
constexpr std::size_t kMaxSshProxyHops = 4;

struct SshProxyChainConfig {
    SshProxyChainConfig() = default;
    SshProxyChainConfig(const SshProxyChainConfig&) = default;
    SshProxyChainConfig& operator=(const SshProxyChainConfig&) = default;
    SshProxyChainConfig(SshProxyChainConfig&& other) noexcept;
    SshProxyChainConfig& operator=(SshProxyChainConfig&& other) noexcept;
    ~SshProxyChainConfig() { ClearSecrets(); }

    // Ordered ingress proxies. Empty means direct; each entry must be HTTP
    // CONNECT or SOCKS5 (kNone entries are rejected by validation).
    std::vector<SshProxyConfig> proxies;

    // Zeroes every proxy password before clearing the vector.
    void ClearSecrets() noexcept;
};

// Transport-only configuration. DNS, TCP, handshake, host-key decision and the
// connection deadline do not depend on credentials or pty settings.
struct SshEndpointConfig {
    std::wstring host;
    std::uint16_t port = 22;
    std::wstring user;
    // P2-05a-0 logical/physical split. host/port remain the identity used for
    // host-key trust and user text; an empty dial_host or zero dial_port falls
    // back to host/port. A jump target sets both to 127.0.0.1 and the bridge
    // port without changing the logical target identity.
    std::wstring dial_host;
    std::uint16_t dial_port = 0;
    // RC-04-1 ordered ingress proxy chain; empty preserves the direct path.
    SshProxyChainConfig proxy_chain;
    // Required for a successful connection. The callback replaces the removed
    // known_hosts lookup; the app supplies an in-memory trust/UI bridge.
    SshHostKeyVerifier host_key_verifier;
    unsigned connect_timeout_ms = 10000;
    SshKeepAliveConfig keepalive;
    // P4-03b-2: optional cooperative cancel polled while the TCP dial is in
    // progress. Null by default so tests and one-shot probes keep the old
    // behaviour; the session worker points it at its own stop flag so a window
    // close aborts a pending connect instead of waiting out the budget.
    const std::atomic<bool>* connect_cancel = nullptr;

    // Zeroes ingress proxy credentials; the endpoint remains reusable for
    // non-secret fields such as host/port/user.
    void ClearSecrets() noexcept;
};

// Terminal settings are kept separate so Connect() can finish host-key
// verification before the UI asks for credentials. P1-05a-4 consumes this
// when opening the pty/shell.
struct SshTerminalConfig {
    std::wstring term = L"xterm-256color";
    unsigned columns = 80;
    unsigned rows = 24;
};

struct SshAuthConfig {
    SshAuthConfig() = default;
    SshAuthConfig(const SshAuthConfig&) = default;
    SshAuthConfig& operator=(const SshAuthConfig&) = default;
    SshAuthConfig(SshAuthConfig&& other) noexcept;
    SshAuthConfig& operator=(SshAuthConfig&& other) noexcept;

    SshAuthMethod method = SshAuthMethod::kPassword;
    std::wstring password;
    std::wstring private_key_path;
    // Optional; when empty the implementation may derive <key>.pub.
    std::wstring public_key_path;
    std::wstring passphrase;
    SshKeyboardInteractiveCallback keyboard_interactive;

    // Zeroes the secret-bearing strings before clearing them. Call on every
    // terminal path, including authentication failure.
    void ClearSecrets() noexcept;
    ~SshAuthConfig() { ClearSecrets(); }
};

// RC-04-1 jump hop: one ordered SSH jump between the local host and the
// target. Every hop has its own endpoint (including an optional ingress proxy
// chain), authentication, host-key verifier and connection deadline.
struct SshJumpHopConfig {
    SshJumpHopConfig() = default;
    SshJumpHopConfig(const SshJumpHopConfig&) = default;
    SshJumpHopConfig& operator=(const SshJumpHopConfig&) = default;
    SshJumpHopConfig(SshJumpHopConfig&& other) noexcept;
    SshJumpHopConfig& operator=(SshJumpHopConfig&& other) noexcept;
    ~SshJumpHopConfig() { ClearSecrets(); }

    SshEndpointConfig endpoint;
    SshAuthConfig auth;

    // Zeroes jump password/passphrase and jump-entry proxy passwords.
    void ClearSecrets() noexcept;
};

// Legacy single-hop draft/validation envelope retained for ConnectionDraft
// and pre-RC-04 callers. Runtime chains use SshSessionConfig::jumps.
struct SshJumpConfig {
    SshJumpConfig() = default;
    SshJumpConfig(const SshJumpConfig&) = default;
    SshJumpConfig& operator=(const SshJumpConfig&) = default;
    SshJumpConfig(SshJumpConfig&& other) noexcept;
    SshJumpConfig& operator=(SshJumpConfig&& other) noexcept;

    bool enabled = false;
    SshEndpointConfig endpoint;
    SshAuthConfig auth;

    // Zeroes the jump password/passphrase and jump-entry proxy passwords.
    void ClearSecrets() noexcept;
    ~SshJumpConfig() { ClearSecrets(); }
};

// Aggregate used by headless/CLI callers. SshSession::Connect() receives the
// endpoint and terminal separately; Authenticate() receives auth separately.
struct SshSessionConfig {
    SshSessionConfig() = default;
    ~SshSessionConfig() { ClearSecrets(); }

    // Secrets must have exactly one owner. Callers that need to reuse a
    // configuration must build or move another one, not copy this aggregate.
    SshSessionConfig(const SshSessionConfig&) = delete;
    SshSessionConfig& operator=(const SshSessionConfig&) = delete;
    SshSessionConfig(SshSessionConfig&& other) noexcept;
    SshSessionConfig& operator=(SshSessionConfig&& other) noexcept;

    SshEndpointConfig endpoint;
    SshTerminalConfig terminal;
    SshAuthConfig auth;
    // RC-04-1 ordered jump hops, local-to-remote. Empty means no jump.
    std::vector<SshJumpHopConfig> jumps;

    void ClearSecrets() noexcept {
        // Wipe credentials in place; jump hops and proxy topology are kept so
        // callers can inspect the redacted configuration safely.
        endpoint.ClearSecrets();
        auth.ClearSecrets();
        for (SshJumpHopConfig& jump : jumps) {
            jump.ClearSecrets();
        }
    }
};

// Validates one section at a time. On failure, error is set to
// stage=kConfig/source=kConfig; error may be null. Returned error text never
// includes a password or passphrase.
bool ValidateSshEndpointConfig(const SshEndpointConfig& endpoint,
                               SshError* error);
bool ValidateSshProxyConfig(const SshProxyConfig& proxy, SshError* error);
bool ValidateSshProxyChainConfig(const SshProxyChainConfig& chain,
                                 SshError* error);
bool ValidateSshJumpHopConfig(const SshJumpHopConfig& jump, SshError* error);
bool ValidateSshJumpConfig(const SshJumpConfig& jump, SshError* error);
bool ValidateSshTerminalConfig(const SshTerminalConfig& terminal,
                               SshError* error);
bool ValidateSshAuthConfig(const SshAuthConfig& auth, SshError* error);

// Convenience aggregate validation for headless/CLI callers.
bool ValidateSshSessionConfig(const SshSessionConfig& config, SshError* error);

enum class SshSessionState : std::uint8_t {
    kIdle = 0,
    kConnecting,
    kConnected,
    kAuthenticating,
    kAuthenticated,
    // OpenShell() succeeded: channel, pty and login shell are usable.
    kShell,
    kClosed,
    kFailed,
};

// Poll never consumes channel data. closed means the channel reached EOF or
// was closed locally. timeout means a positive wait expired without stdout,
// stderr or close readiness; writable is a level flag and may be true in the
// same result. timeout_ms must be >= 0; zero is non-blocking and reports
// timeout=false because no wait was requested.
struct SshPollResult {
    bool stdout_readable = false;
    bool stderr_readable = false;
    bool writable = false;
    bool closed = false;
    bool timeout = false;
};

// The UI/worker layer depends on this interface, not on libssh2 types. All
// methods must be called on the owning session thread; Close() is idempotent.
// Default read-only exec deadline used by the legacy six-argument overload.
inline constexpr std::uint32_t kReadOnlyCommandDefaultTimeoutMs = 3000;

class SshSession {
public:
    virtual ~SshSession() = default;

    // Connect performs DNS/TCP/handshake and the explicit host-key decision.
    // It does not send credentials; call Authenticate() after the host key is
    // accepted. The endpoint must provide a host_key_verifier.
    virtual bool Connect(const SshEndpointConfig& endpoint,
                         const SshTerminalConfig& terminal,
                         SshError* error) = 0;
    // RC-04-2: adopt a connected stream produced by a jump/proxy chain.
    // Implementations that cannot adopt preconnected streams fail closed; the
    // real libssh2 session overrides this.
    virtual bool ConnectWithSocket(const SshEndpointConfig& endpoint,
                                   const SshTerminalConfig& terminal,
                                   sutty::net::UniqueSocket socket,
                                   int remaining_timeout_ms,
                                   SshError* error);
    virtual bool Authenticate(const SshAuthConfig& auth, SshError* error) = 0;
    // Requires kAuthenticated and opens exactly one shell channel. It is
    // idempotent while the session is already in kShell; no second channel is
    // created. On success the state becomes kShell. A retryable pty/shell
    // failure releases the channel and returns to kAuthenticated; a transport-
    // level timeout or I/O failure closes the transport and moves to kFailed.
    virtual bool OpenShell(SshError* error) = 0;
    // Requires kShell. Both dimensions must be non-zero and fit in int; the
    // remote window-change is only considered successful when the local size is
    // updated. A non-fatal failure leaves the shell open and the local size
    // unchanged; a transport-level failure closes the session and sets kFailed.
    virtual bool Resize(unsigned columns, unsigned rows, SshError* error) = 0;
    // Requires kShell. ProbeLiveness asks the peer for a new channel and waits
    // for its confirmation with a bounded timeout; a confirmation proves that
    // the transport still carries round-trips. A refusal from the peer still
    // proves liveness. Implementations without a real transport return true.
    virtual bool ProbeLiveness(SshError* error) {
        if (error != nullptr) {
            error->Clear();
        }
        return true;
    }
    // Requires kShell. Poll reports readiness without consuming channel data.
    // timeout_ms < 0 is a configuration error; 0 is non-blocking. ReadStdout
    // and ReadStderr return the bytes consumed; zero means would-block or EOF,
    // which the caller distinguishes with SshPollResult::closed.
    virtual SshPollResult Poll(int timeout_ms, SshError* error) = 0;
    // Requires kShell. Zero with no error means would-block or EOF. A null
    // buffer with capacity > 0 is a configuration error.
    virtual std::size_t ReadStdout(char* buffer, std::size_t capacity, SshError* error) = 0;
    virtual std::size_t ReadStderr(char* buffer, std::size_t capacity, SshError* error) = 0;
    // Requires kShell and is all-or-error. A false result does not promise how
    // many bytes were sent; callers must not blindly replay the same buffer.
    // A zero-size write is a successful no-op. A null data pointer with
    // size > 0 is a configuration error.
    virtual bool Write(const char* data, std::size_t size, SshError* error) = 0;
    // Requires kShell and opens an independent exec channel without writing to
    // the interactive shell channel. The command is read-only by caller
    // contract; the session enforces only bounded output and deadlines.
    // stdout_text is required and cleared first; truncated and exit_status are
    // optional. On success stdout_text holds at most max_output_bytes bytes,
    // truncated reports whether further bytes were omitted, and exit_status is
    // the remote exec status (0 when unavailable). On failure stdout_text is
    // cleared, truncated is false and exit_status is 0. A channel refusal,
    // ordinary exec/read failure, or local deadline timeout that releases the
    // auxiliary channel cleanly leaves the shell usable; a channel-release
    // failure or transport-level failure closes the session and sets kFailed.
    // Implementations without exec support return false with
    // ERROR_CALL_NOT_IMPLEMENTED (120) and leave the session state unchanged.
    virtual bool ExecuteReadOnlyCommand(std::string_view command,
                                        std::size_t max_output_bytes,
                                        std::string* stdout_text,
                                        bool* truncated,
                                        int* exit_status,
                                        SshError* error) {
        (void)command;
        (void)max_output_bytes;
        if (stdout_text != nullptr) {
            stdout_text->clear();
        }
        if (truncated != nullptr) {
            *truncated = false;
        }
        if (exit_status != nullptr) {
            *exit_status = 0;
        }
        if (error != nullptr) {
            error->stage = SshStage::kChannel;
            error->source = SshErrorSource::kInternal;
            error->code = 120;
            error->detail = L"read-only command is not supported";
        }
        return false;
    }

    // Caller-specified deadline overload (RC-02). timeout_ms must be positive
    // and bounds the whole read-only exec (channel open through output read).
    // The default forwards to the legacy overload above so existing test
    // doubles remain source-compatible; Libssh2Session enforces the deadline
    // on every blocking libssh2 call and leaves the interactive shell usable
    // after a timeout.
    virtual bool ExecuteReadOnlyCommand(std::string_view command,
                                        std::size_t max_output_bytes,
                                        std::uint32_t timeout_ms,
                                        std::string* stdout_text,
                                        bool* truncated,
                                        int* exit_status,
                                        SshError* error) {
        (void)timeout_ms;
        return ExecuteReadOnlyCommand(command, max_output_bytes, stdout_text,
                                      truncated, exit_status, error);
    }
    // Idempotent. Closes channel resources before the transport and leaves the
    // session in kClosed; all subsequent operations other than Close() reject.
    virtual void Close() noexcept = 0;
    virtual SshSessionState state() const noexcept = 0;
};

}  // namespace sutty::ssh
