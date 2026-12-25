#include "sutty/diagnostics.h"

#include <cstdio>
#include <cstring>

#include <windows.h>

namespace sutty::diagnostics {

namespace {

const char* EventName(Event event) noexcept
{
    switch (event) {
    case Event::kSessionStart:
        return "session.start";
    case Event::kSessionRunning:
        return "session.running";
    case Event::kSessionEnd:
        return "session.end";
    case Event::kSessionStartFailed:
        return "session.start-failed";
    case Event::kSessionTransportLost:
        return "session.transport-lost";
    case Event::kSessionTerminalFailed:
        return "session.terminal-failed";
    case Event::kSessionReconnectStart:
        return "session.reconnect-start";
    case Event::kSessionReconnectAttempt:
        return "session.reconnect-attempt";
    case Event::kSessionReconnectSuccess:
        return "session.reconnect-success";
    case Event::kSessionReconnectExhausted:
        return "session.reconnect-exhausted";
    case Event::kSessionReconnectCancel:
        return "session.reconnect-cancel";
    case Event::kSessionWorkerJoinFailed:
        return "session.worker-join-failed";
    case Event::kUiSessionDrainTimerFailed:
        return "ui.session-drain-timer-failed";
    case Event::kSessionInputDropped:
        return "session.input-dropped";
    }
    return "session.unknown";
}

const char* EndReasonName(EndReason reason) noexcept
{
    switch (reason) {
    case EndReason::kNone:
        return "none";
    case EndReason::kUserStop:
        return "user-stop";
    case EndReason::kRemoteClosed:
        return "remote-closed";
    case EndReason::kTransportLost:
        return "transport-lost";
    case EndReason::kStartFailed:
        return "start-failed";
    case EndReason::kTerminalFailed:
        return "terminal-failed";
    case EndReason::kInternalFailure:
        return "internal-failure";
    }
    return "unknown";
}

const char* ErrorCodeName(ErrorCode code) noexcept
{
    switch (code) {
    case ErrorCode::kNone:
        return "none";
    case ErrorCode::kInvalidArgument:
        return "invalid_argument";
    case ErrorCode::kNotInitialized:
        return "not_initialized";
    case ErrorCode::kQueueFull:
        return "queue_full";
    case ErrorCode::kBusy:
        return "busy";
    case ErrorCode::kSshFailure:
        return "ssh_failure";
    case ErrorCode::kTerminalFailure:
        return "terminal_failure";
    case ErrorCode::kAllocationFailure:
        return "allocation_failure";
    case ErrorCode::kStopped:
        return "stopped";
    case ErrorCode::kCapacity:
        return "capacity";
    }
    return "unknown";
}

const char* SshStageName(SshStage stage) noexcept
{
    switch (stage) {
    case SshStage::kNone:
        return "none";
    case SshStage::kConfig:
        return "config";
    case SshStage::kDns:
        return "dns";
    case SshStage::kTcpConnect:
        return "tcp_connect";
    case SshStage::kProxyConnect:
        return "proxy_connect";
    case SshStage::kProxyAuth:
        return "proxy_auth";
    case SshStage::kProxyResponse:
        return "proxy_response";
    case SshStage::kProxyProtocol:
        return "proxy_protocol";
    case SshStage::kHandshake:
        return "handshake";
    case SshStage::kHostKeyUnknown:
        return "host_key_unknown";
    case SshStage::kHostKeyChanged:
        return "host_key_changed";
    case SshStage::kAuth:
        return "auth";
    case SshStage::kDirectTcpip:
        return "direct_tcpip";
    case SshStage::kBridge:
        return "bridge";
    case SshStage::kChannel:
        return "channel";
    case SshStage::kPty:
        return "pty";
    case SshStage::kIo:
        return "io";
    case SshStage::kTimeout:
        return "timeout";
    case SshStage::kClosed:
        return "closed";
    }
    return "unknown";
}

const char* SshSourceName(SshSource source) noexcept
{
    switch (source) {
    case SshSource::kNone:
        return "none";
    case SshSource::kConfig:
        return "config";
    case SshSource::kWinsock:
        return "winsock";
    case SshSource::kLibssh2:
        return "libssh2";
    case SshSource::kProxy:
        return "proxy";
    case SshSource::kInternal:
        return "internal";
    }
    return "unknown";
}

const char* TerminalCodeName(TerminalCode code) noexcept
{
    switch (code) {
    case TerminalCode::kNone:
        return "none";
    case TerminalCode::kInvalidArgument:
        return "invalid-argument";
    case TerminalCode::kNotInitialized:
        return "not-initialized";
    case TerminalCode::kFeedRejected:
        return "feed-rejected";
    case TerminalCode::kAllocationFailure:
        return "allocation-failure";
    }
    return "unknown";
}

const char* LevelName(Level level) noexcept
{
    switch (level) {
    case Level::kInfo:
        return "info";
    case Level::kWarn:
        return "warn";
    case Level::kError:
        return "error";
    case Level::kUnspecified:
        break;
    }
    return "info";
}

std::size_t AppendSshLocation(const Record& record, char* output,
                              std::size_t capacity) noexcept
{
    if (output == nullptr || capacity == 0) {
        return 0;
    }
    output[0] = '\0';
    int written = 0;
    if (record.jump_count > 1) {
        if (record.role == SshRole::kJump && record.jump_index > 0) {
            written = std::snprintf(
                output, capacity, " hop=%u/%u",
                static_cast<unsigned>(record.jump_index),
                static_cast<unsigned>(record.jump_count));
        } else if (record.role == SshRole::kTarget) {
            written = std::snprintf(
                output, capacity, " via=%u",
                static_cast<unsigned>(record.jump_count));
        }
    }
    if (written < 0) {
        output[0] = '\0';
        return 0;
    }
    std::size_t used = static_cast<std::size_t>(written);
    if (used >= capacity) {
        output[0] = '\0';
        return 0;
    }
    if (record.proxy_index > 0 && record.proxy_count > 1) {
        const int proxy_written = std::snprintf(
            output + used, capacity - used, " proxy=%u/%u",
            static_cast<unsigned>(record.proxy_index),
            static_cast<unsigned>(record.proxy_count));
        if (proxy_written < 0 ||
            used + static_cast<std::size_t>(proxy_written) >= capacity) {
            output[used] = '\0';
            return used;
        }
        used += static_cast<std::size_t>(proxy_written);
    }
    return used;
}

Level EffectiveLevel(const Record& record) noexcept
{
    if (record.level != Level::kUnspecified) {
        return record.level;
    }

    switch (record.event) {
    case Event::kSessionStart:
    case Event::kSessionRunning:
    case Event::kSessionReconnectStart:
    case Event::kSessionReconnectAttempt:
    case Event::kSessionReconnectSuccess:
    case Event::kSessionReconnectCancel:
        return Level::kInfo;
    case Event::kSessionTransportLost:
        return Level::kWarn;
    case Event::kSessionReconnectExhausted:
    case Event::kSessionStartFailed:
    case Event::kSessionTerminalFailed:
    case Event::kSessionWorkerJoinFailed:
        return Level::kError;
    case Event::kUiSessionDrainTimerFailed:
        return Level::kWarn;
    case Event::kSessionInputDropped:
        return Level::kWarn;
    case Event::kSessionEnd:
        if (record.reason == EndReason::kTransportLost) {
            return Level::kWarn;
        }
        if (record.reason == EndReason::kStartFailed ||
            record.reason == EndReason::kTerminalFailed ||
            record.reason == EndReason::kInternalFailure ||
            record.error != ErrorCode::kNone) {
            return Level::kError;
        }
        return Level::kInfo;
    }
    return Level::kInfo;
}

// A diagnostics sink must never throw or allocate on the worker path. The test
// sink is installed only by tests; production writes to the parent console.
SRWLOCK g_lock = SRWLOCK_INIT;
std::size_t g_normal_lines = 0;
std::size_t g_suppressed = 0;
bool g_suppression_written = false;
bool g_console_attempted = false;
bool g_console_attached = false;
bool g_console_owned = false;
HANDLE g_console = nullptr;
Sink g_sink = nullptr;
void* g_sink_context = nullptr;

// AUD-72: formatted lines are queued under g_lock and written by a single
// drainer outside the lock, so a blocking WriteFile or sink cannot stall other
// Emit callers. At most kMaxDiagnosticLines lines are ever emitted, so the
// fixed ring buffer cannot overflow and no allocation is needed.
struct PendingLine {
    char text[kMaxDiagnosticLineLength] = {};
    std::size_t length = 0;
    Sink sink = nullptr;
    void* context = nullptr;
};

PendingLine g_pending[kMaxDiagnosticLines];
std::size_t g_pending_head = 0;
std::size_t g_pending_tail = 0;
std::size_t g_pending_count = 0;
bool g_drain_active = false;

void ReleaseConsole() noexcept
{
    if (g_console_owned && g_console != nullptr &&
        g_console != INVALID_HANDLE_VALUE) {
        SetStdHandle(STD_ERROR_HANDLE, nullptr);
        CloseHandle(g_console);
    }
    g_console = nullptr;
    g_console_owned = false;
    if (g_console_attached) {
        g_console_attached = false;
        FreeConsole();
    }
}

struct ConsoleCleanup {
    ~ConsoleCleanup() noexcept { ReleaseConsole(); }
};

ConsoleCleanup g_console_cleanup;

void OpenConsole() noexcept
{
    const HANDLE existing = GetStdHandle(STD_ERROR_HANDLE);
    if (existing != nullptr && existing != INVALID_HANDLE_VALUE) {
        g_console = existing;
        return;
    }

    // AUD-38: AttachConsole does not populate GetStdHandle for a GUI process,
    // so open CONOUT$ directly. Only a console we attached is freed on exit.
    g_console_attached = AttachConsole(ATTACH_PARENT_PROCESS) != FALSE;
    const HANDLE console = CreateFileA(
        "CONOUT$",
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (console == nullptr || console == INVALID_HANDLE_VALUE) {
        g_console = g_console_attached ? GetStdHandle(STD_ERROR_HANDLE) : nullptr;
        return;
    }

    g_console = console;
    g_console_owned = true;
    SetStdHandle(STD_ERROR_HANDLE, console);
}

void WriteDefault(const char* line, std::size_t length) noexcept
{
    if (!g_console_attempted) {
        g_console_attempted = true;
        OpenConsole();
    }
    if (g_console == nullptr || g_console == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD written = 0;
    WriteFile(g_console, line, static_cast<DWORD>(length), &written, nullptr);
    const char newline = '\n';
    WriteFile(g_console, &newline, 1, &written, nullptr);
}

void WriteLine(Sink sink, void* context, const char* line, std::size_t length) noexcept
{
    if (sink != nullptr) {
        sink(context, line, length);
        return;
    }
    WriteDefault(line, length);
}

void DrainPending() noexcept
{
    for (;;) {
        PendingLine line;
        AcquireSRWLockExclusive(&g_lock);
        if (g_pending_count == 0) {
            // Process-wide single drainer: clearing the flag under g_lock
            // guarantees a producer either sees it and takes over, or its line
            // was already visible to the check above.
            g_drain_active = false;
            ReleaseSRWLockExclusive(&g_lock);
            return;
        }
        line = g_pending[g_pending_head];
        g_pending_head = (g_pending_head + 1) % kMaxDiagnosticLines;
        --g_pending_count;
        ReleaseSRWLockExclusive(&g_lock);
        WriteLine(line.sink, line.context, line.text, line.length);
    }
}

}  // namespace

std::size_t FormatDiagnostic(const Record& record, char* output,
                             std::size_t capacity) noexcept
{
    if (output == nullptr || capacity == 0) {
        return 0;
    }

    int written = 0;
    const char* level = LevelName(EffectiveLevel(record));
    char location[48] = {};
    const bool ssh_event = record.event == Event::kSessionStartFailed ||
                           record.event == Event::kSessionTransportLost;
    if (ssh_event) {
        AppendSshLocation(record, location, sizeof(location));
    }
    switch (record.event) {
    case Event::kSessionStart:
    case Event::kSessionRunning:
        written = std::snprintf(output, capacity, "sutty: level=%s %s",
                                level, EventName(record.event));
        break;
    case Event::kSessionEnd:
        written = std::snprintf(output, capacity,
                                "sutty: level=%s %s reason=%s error=%s",
                                level, EventName(record.event),
                                EndReasonName(record.reason),
                                ErrorCodeName(record.error));
        break;
    case Event::kSessionStartFailed:
        written = std::snprintf(
            output, capacity,
            "sutty: level=%s %s reason=start-failed stage=%s source=%s code=%d%s%s",
            level, EventName(record.event), SshStageName(record.stage),
            SshSourceName(record.source), record.code,
            record.role == SshRole::kTarget ? "" : " role=jump", location);
        break;
    case Event::kSessionTransportLost:
        written = std::snprintf(output, capacity,
                                "sutty: level=%s %s stage=%s source=%s code=%d%s%s",
                                level, EventName(record.event),
                                SshStageName(record.stage),
                                SshSourceName(record.source), record.code,
                                record.role == SshRole::kTarget
                                    ? ""
                                    : " role=jump",
                                location);
        break;
    case Event::kSessionTerminalFailed:
        written = std::snprintf(output, capacity,
                                "sutty: level=%s %s code=%s",
                                level, EventName(record.event),
                                TerminalCodeName(record.terminal_code));
        break;
    case Event::kSessionReconnectStart:
        written = std::snprintf(output, capacity,
                                "sutty: level=%s %s attempt=%u delay_ms=%u",
                                level, EventName(record.event),
                                static_cast<unsigned>(record.attempt),
                                static_cast<unsigned>(record.delay_ms));
        break;
    case Event::kSessionReconnectAttempt:
    case Event::kSessionReconnectSuccess:
    case Event::kSessionReconnectExhausted:
        written = std::snprintf(output, capacity,
                                "sutty: level=%s %s attempt=%u",
                                level, EventName(record.event),
                                static_cast<unsigned>(record.attempt));
        break;
    case Event::kSessionReconnectCancel:
        written = std::snprintf(output, capacity, "sutty: level=%s %s",
                                level, EventName(record.event));
        break;
    case Event::kUiSessionDrainTimerFailed:
        written = std::snprintf(output, capacity, "sutty: level=%s %s",
                                level, EventName(record.event));
        break;
    case Event::kSessionWorkerJoinFailed:
        written = std::snprintf(output, capacity,
                                "sutty: level=%s %s code=%d",
                                level, EventName(record.event), record.code);
        break;
    case Event::kSessionInputDropped:
        // AUD-84: the first dropped (stale) input per session must stay
        // visible in the log; include the terminal code that rejected it.
        written = std::snprintf(output, capacity,
                                "sutty: level=%s %s code=%s",
                                level, EventName(record.event),
                                TerminalCodeName(record.terminal_code));
        break;
    }

    if (written < 0 || static_cast<std::size_t>(written) >= capacity) {
        return 0;
    }
    return static_cast<std::size_t>(written);
}

#if defined(SUTTY_DIAGNOSTICS)

void Emit(const Record& record) noexcept
{
    char line[kMaxDiagnosticLineLength] = {};
    const std::size_t length =
        FormatDiagnostic(record, line, sizeof(line));
    if (length == 0) {
        return;
    }

    char output[kMaxDiagnosticLineLength] = {};
    std::size_t output_length = 0;
    bool should_drain = false;

    AcquireSRWLockExclusive(&g_lock);
    if (g_suppression_written) {
        ++g_suppressed;
        ReleaseSRWLockExclusive(&g_lock);
        return;
    }

    if (g_normal_lines < kMaxNormalDiagnosticLines) {
        ++g_normal_lines;
        std::memcpy(output, line, length);
        output_length = length;
    } else {
        // The next event would exceed the total line cap. Consume it into the
        // suppression counter and write exactly one replacement line.
        ++g_suppressed;
        const int written = std::snprintf(
            output, sizeof(output), "sutty: diag suppressed=%llu",
            static_cast<unsigned long long>(g_suppressed));
        if (written > 0 &&
            static_cast<std::size_t>(written) < sizeof(output)) {
            output_length = static_cast<std::size_t>(written);
        }
        g_suppression_written = true;
    }

    if (output_length != 0 && g_pending_count < kMaxDiagnosticLines) {
        PendingLine& pending = g_pending[g_pending_tail];
        std::memcpy(pending.text, output, output_length);
        pending.length = output_length;
        pending.sink = g_sink;
        pending.context = g_sink_context;
        g_pending_tail = (g_pending_tail + 1) % kMaxDiagnosticLines;
        ++g_pending_count;
        if (!g_drain_active) {
            g_drain_active = true;
            should_drain = true;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);

    if (should_drain) {
        DrainPending();
    }
}

void SetSinkForTesting(Sink sink, void* context) noexcept
{
    AcquireSRWLockExclusive(&g_lock);
    g_sink = sink;
    g_sink_context = context;
    ReleaseSRWLockExclusive(&g_lock);
}

void ResetForTesting() noexcept
{
    AcquireSRWLockExclusive(&g_lock);
    g_normal_lines = 0;
    g_suppressed = 0;
    g_suppression_written = false;
    g_sink = nullptr;
    g_sink_context = nullptr;
    g_pending_head = 0;
    g_pending_tail = 0;
    g_pending_count = 0;
    ReleaseSRWLockExclusive(&g_lock);
}

#endif

}  // namespace sutty::diagnostics
