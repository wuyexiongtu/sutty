#pragma once

#include <cstddef>
#include <cstdint>

namespace sutty::diagnostics {

// P1-09b: diagnostics are a bounded, Debug-only side channel. Records contain
// only fixed enum/ integer fields. There is deliberately no string payload, so
// SshError.detail (which is never printed by UI either) cannot reach stderr.
inline constexpr std::size_t kMaxDiagnosticLines = 512;
// Keep one slot for the one-time suppression line.
inline constexpr std::size_t kMaxNormalDiagnosticLines = kMaxDiagnosticLines - 1;
inline constexpr std::size_t kMaxDiagnosticLineLength = 160;

// P2-09a: three explicit severity levels. There is no file sink and no
// runtime-configurable threshold; Release builds compile the whole channel
// out. kUnspecified means the formatter derives the level from the event.
enum class Level : std::uint8_t {
    kUnspecified = 0,
    kInfo,
    kWarn,
    kError,
};

enum class Event : std::uint8_t {
    kSessionStart = 0,
    kSessionRunning,
    kSessionEnd,
    kSessionStartFailed,
    kSessionTransportLost,
    kSessionTerminalFailed,
    // P2-07c-2: fixed reconnect lifecycle events. Attempt/delay are recorded
    // without host, credentials or terminal bytes.
    kSessionReconnectStart,
    kSessionReconnectAttempt,
    kSessionReconnectSuccess,
    kSessionReconnectExhausted,
    kSessionReconnectCancel,
    // AUD-02: worker thread join failed; the worker object cannot safely
    // continue destruction while the thread may still be running.
    kSessionWorkerJoinFailed,
    // AUD-48: the UI mailbox drain timer could not be armed; WM_PAINT now
    // drains the mailbox instead.
    kUiSessionDrainTimerFailed,
    // AUD-14 follow-up: an input event was dropped because the terminal model
    // rejected it as stale. Emitted once per session on the first drop; the
    // running total lives in SessionStatus::dropped_input_events.
    kSessionInputDropped,
};

enum class EndReason : std::uint8_t {
    kNone = 0,
    kUserStop,
    kRemoteClosed,
    kTransportLost,
    kStartFailed,
    kTerminalFailed,
    kInternalFailure,
};

enum class ErrorCode : std::uint8_t {
    kNone = 0,
    kInvalidArgument,
    kNotInitialized,
    kQueueFull,
    kBusy,
    kSshFailure,
    kTerminalFailure,
    kAllocationFailure,
    kStopped,
    // P2-06a-1: session capacity limit; distinct from worker busy.
    kCapacity,
};

enum class SshStage : std::uint8_t {
    kNone = 0,
    kConfig,
    kDns,
    kTcpConnect,
    kProxyConnect,
    kProxyAuth,
    kProxyResponse,
    kProxyProtocol,
    kHandshake,
    kHostKeyUnknown,
    kHostKeyChanged,
    kAuth,
    kDirectTcpip,
    kBridge,
    kChannel,
    kPty,
    kIo,
    kTimeout,
    kClosed,
};

enum class SshSource : std::uint8_t {
    kNone = 0,
    kConfig,
    kWinsock,
    kLibssh2,
    kProxy,
    kInternal,
};

// P2-05a-0: which SSH hop produced a diagnostic. Target is omitted from the
// formatted line.
enum class SshRole : std::uint8_t {
    kTarget = 0,
    kJump,
};

enum class TerminalCode : std::uint8_t {
    kNone = 0,
    kInvalidArgument,
    kNotInitialized,
    kFeedRejected,
    kAllocationFailure,
};

struct Record {
    // P2-09a: set only when a producer needs to override the event-derived
    // level. Normal call sites leave this kUnspecified.
    Level level = Level::kUnspecified;
    Event event = Event::kSessionEnd;
    EndReason reason = EndReason::kNone;
    ErrorCode error = ErrorCode::kNone;
    SshStage stage = SshStage::kNone;
    SshSource source = SshSource::kNone;
    SshRole role = SshRole::kTarget;
    // RC-04-3 chain position mirror (0 = not applicable). Formatted with the
    // same hop/via/proxy tokens as FormatSshError.
    std::uint8_t jump_index = 0;
    std::uint8_t jump_count = 0;
    std::uint8_t proxy_index = 0;
    std::uint8_t proxy_count = 0;
    TerminalCode terminal_code = TerminalCode::kNone;
    int code = 0;
    // P2-07c-2 reconnect events: 1-based attempt and the production delay
    // scheduled before that attempt. Both stay 0 for unrelated events.
    std::uint32_t attempt = 0;
    std::uint32_t delay_ms = 0;
};

using Sink = void (*)(void* context, const char* line, std::size_t length);

// Pure formatter used by tests and Emit. Returns the line length, or 0 when the
// record cannot be represented within capacity. Output is ASCII and bounded by
// kMaxDiagnosticLineLength.
std::size_t FormatDiagnostic(const Record& record, char* output,
                             std::size_t capacity) noexcept;

#if defined(SUTTY_DIAGNOSTICS)
inline constexpr bool kEnabled = true;

// Writes at most kMaxNormalDiagnosticLines event lines, then one
// "sutty: diag suppressed=<n>" line. Further events only increase the counter.
// The record is formatted while the diagnostics lock is held, but the sink is
// invoked outside the lock on a single drainer thread, so it may block without
// stalling other Emit callers (it must still not re-enter Emit synchronously).
void Emit(const Record& record) noexcept;
void SetSinkForTesting(Sink sink, void* context) noexcept;
void ResetForTesting() noexcept;
#else
inline constexpr bool kEnabled = false;

inline void Emit(const Record&) noexcept {}
inline void SetSinkForTesting(Sink, void*) noexcept {}
inline void ResetForTesting() noexcept {}
#endif

}  // namespace sutty::diagnostics
