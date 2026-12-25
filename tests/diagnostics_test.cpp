#include "sutty/diagnostics.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

static_assert(std::is_trivially_copyable_v<sutty::diagnostics::Record>,
              "P2-09a: Record must not carry dynamic text payload");
static_assert(std::is_standard_layout_v<sutty::diagnostics::Record>,
              "P2-09a: Record must remain a fixed field channel");

namespace {

bool Check(bool condition, const char* label)
{
    if (!condition) {
        std::printf("FAIL %s\n", label);
    }
    return condition;
}

bool CheckLine(const char* label, const char* actual, const char* expected)
{
    const bool equal = actual != nullptr && std::strcmp(actual, expected) == 0;
    if (!equal) {
        std::printf("FAIL %s expected=[%s] actual=[%s]\n", label, expected,
                    actual != nullptr ? actual : "<null>");
    }
    return equal;
}

bool TestFormat()
{
    bool ok = true;
    char line[sutty::diagnostics::kMaxDiagnosticLineLength] = {};

    sutty::diagnostics::Record record;
    record = {};
    record.event = sutty::diagnostics::Event::kSessionEnd;
    record.reason = sutty::diagnostics::EndReason::kNone;
    record.error = sutty::diagnostics::ErrorCode::kCapacity;
    std::size_t length = sutty::diagnostics::FormatDiagnostic(
        record, line, sizeof(line));
    ok &= CheckLine("format.error.capacity", line,
                    "sutty: level=error session.end reason=none error=capacity");

    record = {};
    record.event = sutty::diagnostics::Event::kSessionStart;
    length = sutty::diagnostics::FormatDiagnostic(
        record, line, sizeof(line));
    ok &= Check(length == std::strlen("sutty: level=info session.start"),
                "format.start.length");
    ok &= CheckLine("format.start", line,
                    "sutty: level=info session.start");

    record = {};
    record.event = sutty::diagnostics::Event::kSessionRunning;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine("format.running", line,
                    "sutty: level=info session.running");

    record = {};
    record.event = sutty::diagnostics::Event::kSessionEnd;
    record.reason = sutty::diagnostics::EndReason::kRemoteClosed;
    record.error = sutty::diagnostics::ErrorCode::kNone;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine("format.end.remote", line,
                    "sutty: level=info session.end reason=remote-closed error=none");

    record = {};
    record.event = sutty::diagnostics::Event::kSessionStartFailed;
    record.reason = sutty::diagnostics::EndReason::kStartFailed;
    record.stage = sutty::diagnostics::SshStage::kTcpConnect;
    record.source = sutty::diagnostics::SshSource::kInternal;
    record.code = 5;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine(
        "format.start-failed", line,
        "sutty: level=error session.start-failed reason=start-failed stage=tcp_connect source=internal code=5");

    record = {};
    record.event = sutty::diagnostics::Event::kSessionTransportLost;
    record.stage = sutty::diagnostics::SshStage::kIo;
    record.source = sutty::diagnostics::SshSource::kLibssh2;
    record.code = -9;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine("format.transport", line,
                    "sutty: level=warn session.transport-lost stage=io source=libssh2 code=-9");

    struct ProxyStageCase {
        sutty::diagnostics::SshStage stage;
        const char* name;
    };
    const ProxyStageCase proxy_cases[] = {
        {sutty::diagnostics::SshStage::kProxyConnect, "proxy_connect"},
        {sutty::diagnostics::SshStage::kProxyAuth, "proxy_auth"},
        {sutty::diagnostics::SshStage::kProxyResponse, "proxy_response"},
        {sutty::diagnostics::SshStage::kProxyProtocol, "proxy_protocol"},
    };
    for (const auto& proxy_case : proxy_cases) {
        record = {};
        record.event = sutty::diagnostics::Event::kSessionTransportLost;
        record.stage = proxy_case.stage;
        record.source = sutty::diagnostics::SshSource::kProxy;
        record.code = 7;
        length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
        const std::string expected =
            std::string("sutty: level=warn session.transport-lost stage=") +
            proxy_case.name + " source=proxy code=7";
        ok &= CheckLine("format.proxy", line, expected.c_str());
    }

    struct JumpStageCase {
        sutty::diagnostics::SshStage stage;
        const char* name;
    };
    const JumpStageCase jump_cases[] = {
        {sutty::diagnostics::SshStage::kDirectTcpip, "direct_tcpip"},
        {sutty::diagnostics::SshStage::kBridge, "bridge"},
    };
    for (const auto& jump_case : jump_cases) {
        record = {};
        record.event = sutty::diagnostics::Event::kSessionStartFailed;
        record.stage = jump_case.stage;
        record.source = sutty::diagnostics::SshSource::kInternal;
        record.code = 7;
        length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
        const std::string expected =
            std::string("sutty: level=error session.start-failed reason=start-failed stage=") +
            jump_case.name + " source=internal code=7";
        ok &= CheckLine("format.jump", line, expected.c_str());
    }

    record = {};
    record.event = sutty::diagnostics::Event::kSessionStartFailed;
    record.stage = sutty::diagnostics::SshStage::kAuth;
    record.source = sutty::diagnostics::SshSource::kLibssh2;
    record.role = sutty::diagnostics::SshRole::kJump;
    record.code = -18;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine(
        "format.jump.role", line,
        "sutty: level=error session.start-failed reason=start-failed stage=auth source=libssh2 code=-18 role=jump");

    {
        sutty::diagnostics::Record location_record;
        location_record.event = sutty::diagnostics::Event::kSessionStartFailed;
        location_record.reason = sutty::diagnostics::EndReason::kStartFailed;
        location_record.stage = sutty::diagnostics::SshStage::kProxyAuth;
        location_record.source = sutty::diagnostics::SshSource::kProxy;
        location_record.role = sutty::diagnostics::SshRole::kJump;
        location_record.jump_index = 2;
        location_record.jump_count = 3;
        location_record.proxy_index = 2;
        location_record.proxy_count = 2;
        location_record.code = 407;
        length = sutty::diagnostics::FormatDiagnostic(
            location_record, line, sizeof(line));
        ok &= CheckLine(
            "start_failed_jump_proxy_location", line,
            "sutty: level=error session.start-failed reason=start-failed stage=proxy_auth source=proxy code=407 role=jump hop=2/3 proxy=2/2");
    }

    {
        sutty::diagnostics::Record via_record;
        via_record.event = sutty::diagnostics::Event::kSessionTransportLost;
        via_record.stage = sutty::diagnostics::SshStage::kAuth;
        via_record.source = sutty::diagnostics::SshSource::kLibssh2;
        via_record.role = sutty::diagnostics::SshRole::kTarget;
        via_record.jump_count = 2;
        via_record.code = -18;
        length = sutty::diagnostics::FormatDiagnostic(
            via_record, line, sizeof(line));
        ok &= CheckLine(
            "transport_lost_target_via_location", line,
            "sutty: level=warn session.transport-lost stage=auth source=libssh2 code=-18 via=2");
    }

    record = {};
    record.event = sutty::diagnostics::Event::kSessionTransportLost;
    record.stage = sutty::diagnostics::SshStage::kBridge;
    record.source = sutty::diagnostics::SshSource::kInternal;
    record.role = sutty::diagnostics::SshRole::kJump;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine(
        "format.jump.transport_lost", line,
        "sutty: level=warn session.transport-lost stage=bridge source=internal code=0 role=jump");

    record = {};
    record.event = sutty::diagnostics::Event::kSessionTerminalFailed;
    record.terminal_code =
        sutty::diagnostics::TerminalCode::kFeedRejected;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine("format.terminal", line,
                    "sutty: level=error session.terminal-failed code=feed-rejected");

    record = {};
    record.event = sutty::diagnostics::Event::kSessionEnd;
    record.reason = sutty::diagnostics::EndReason::kTransportLost;
    record.error = sutty::diagnostics::ErrorCode::kNone;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine(
        "format.end.transport", line,
        "sutty: level=warn session.end reason=transport-lost error=none");

    struct ReconnectCase {
        sutty::diagnostics::Event event;
        std::uint32_t attempt;
        std::uint32_t delay_ms;
        const char* expected;
    };
    const ReconnectCase reconnect_cases[] = {
        {sutty::diagnostics::Event::kSessionReconnectStart, 2, 250,
         "sutty: level=info session.reconnect-start attempt=2 delay_ms=250"},
        {sutty::diagnostics::Event::kSessionReconnectAttempt, 2, 0,
         "sutty: level=info session.reconnect-attempt attempt=2"},
        {sutty::diagnostics::Event::kSessionReconnectSuccess, 2, 0,
         "sutty: level=info session.reconnect-success attempt=2"},
        {sutty::diagnostics::Event::kSessionReconnectExhausted, 3, 0,
         "sutty: level=error session.reconnect-exhausted attempt=3"},
        {sutty::diagnostics::Event::kSessionReconnectCancel, 0, 0,
         "sutty: level=info session.reconnect-cancel"},
    };
    for (const auto& reconnect_case : reconnect_cases) {
        record = {};
        record.event = reconnect_case.event;
        record.attempt = reconnect_case.attempt;
        record.delay_ms = reconnect_case.delay_ms;
        length =
            sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
        ok &= CheckLine("format.reconnect", line, reconnect_case.expected);
    }

    record = {};
    record.event = sutty::diagnostics::Event::kSessionWorkerJoinFailed;
    record.code = 123;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine(
        "format.worker_join_failed", line,
        "sutty: level=error session.worker-join-failed code=123");

    record = {};
    record.event = sutty::diagnostics::Event::kUiSessionDrainTimerFailed;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine(
        "format.drain_timer_failed", line,
        "sutty: level=warn ui.session-drain-timer-failed");

    // AUD-84: the dropped-input event must produce a real line instead of
    // silently returning zero from FormatDiagnostic.
    record = {};
    record.event = sutty::diagnostics::Event::kSessionInputDropped;
    record.terminal_code = sutty::diagnostics::TerminalCode::kInvalidArgument;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine(
        "format.input_dropped", line,
        "sutty: level=warn session.input-dropped code=invalid-argument");

    // An explicit producer level overrides the event-derived default.
    record = {};
    record.event = sutty::diagnostics::Event::kSessionStart;
    record.level = sutty::diagnostics::Level::kWarn;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= CheckLine("format.level.override", line,
                    "sutty: level=warn session.start");

    // A formatter that cannot fit the full line must return 0, not truncate.
    record = {};
    record.event = sutty::diagnostics::Event::kSessionEnd;
    record.reason = sutty::diagnostics::EndReason::kInternalFailure;
    record.error = sutty::diagnostics::ErrorCode::kAllocationFailure;
    char tiny[8] = "bad";
    ok &= Check(sutty::diagnostics::FormatDiagnostic(record, tiny, sizeof(tiny)) == 0,
                "format.capacity.reject");
    ok &= Check(sutty::diagnostics::FormatDiagnostic(record, nullptr, 8) == 0,
                "format.null");
    ok &= Check(sutty::diagnostics::FormatDiagnostic(record, tiny, 0) == 0,
                "format.zero");

    // Every fixed line, including the worst-case enum names, stays under the
    // contract's 160-byte single-line bound.
    record = {};
    record.event = sutty::diagnostics::Event::kSessionEnd;
    record.reason = sutty::diagnostics::EndReason::kInternalFailure;
    record.error = sutty::diagnostics::ErrorCode::kAllocationFailure;
    length = sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= Check(length > 0 &&
                    length < sutty::diagnostics::kMaxDiagnosticLineLength,
                "format.length.bound");

    return ok;
}

bool TestNoSensitiveText()
{
    bool ok = true;
    char line[sutty::diagnostics::kMaxDiagnosticLineLength] = {};

    sutty::diagnostics::Record record;
    record.event = sutty::diagnostics::Event::kSessionTransportLost;
    record.stage = sutty::diagnostics::SshStage::kAuth;
    record.source = sutty::diagnostics::SshSource::kLibssh2;
    record.code = -18;
    const std::size_t length =
        sutty::diagnostics::FormatDiagnostic(record, line, sizeof(line));
    ok &= Check(length > 0, "sensitive.length");

    const std::string text(line, length);
    ok &= Check(text.find("password") == std::string::npos,
                "sensitive.password");
    ok &= Check(text.find("secret") == std::string::npos, "sensitive.secret");
    ok &= Check(text.find("passphrase") == std::string::npos,
                "sensitive.passphrase");
    ok &= Check(text.find("PRIVATE KEY") == std::string::npos,
                "sensitive.key");
    ok &= Check(text.find("BEGIN OPENSSH") == std::string::npos,
                "sensitive.openssh-key");
    ok &= Check(text.find("Authorization") == std::string::npos,
                "sensitive.authorization");
    ok &= Check(text.find("Basic ") == std::string::npos,
                "sensitive.basic-token");
    ok &= Check(text.find('\n') == std::string::npos, "sensitive.single-line");
    return ok;
}

#if defined(SUTTY_DIAGNOSTICS)

std::mutex g_capture_mutex;
std::vector<std::string> g_capture;

void CaptureSink(void*, const char* line, std::size_t length)
{
    std::lock_guard<std::mutex> lock(g_capture_mutex);
    g_capture.emplace_back(line, length);
}

std::size_t CaptureCount()
{
    std::lock_guard<std::mutex> lock(g_capture_mutex);
    return g_capture.size();
}

bool TestBoundedEmission()
{
    bool ok = true;
    sutty::diagnostics::ResetForTesting();
    g_capture.clear();
    sutty::diagnostics::SetSinkForTesting(&CaptureSink, nullptr);

    sutty::diagnostics::Record start;
    start.event = sutty::diagnostics::Event::kSessionStart;
    for (std::size_t i = 0;
         i < sutty::diagnostics::kMaxNormalDiagnosticLines; ++i) {
        sutty::diagnostics::Emit(start);
    }
    ok &= Check(CaptureCount() ==
                    sutty::diagnostics::kMaxNormalDiagnosticLines,
                "bounded.normal");

    // The 512th event is replaced by exactly one suppression line.
    sutty::diagnostics::Emit(start);
    ok &= Check(CaptureCount() == sutty::diagnostics::kMaxDiagnosticLines,
                "bounded.suppression");
    {
        std::lock_guard<std::mutex> lock(g_capture_mutex);
        ok &= Check(g_capture.back() == "sutty: diag suppressed=1",
                    "bounded.suppression.text");
    }

    // Everything after the suppression line is counted but never printed.
    for (std::size_t i = 0; i < 32; ++i) {
        sutty::diagnostics::Emit(start);
    }
    ok &= Check(CaptureCount() == sutty::diagnostics::kMaxDiagnosticLines,
                "bounded.after");

    sutty::diagnostics::ResetForTesting();
    g_capture.clear();
    return ok;
}

struct ReentrantSinkState
{
    bool called = false;
    bool reentered = false;
};

void ReentrantSink(void* context, const char*, std::size_t)
{
    auto* state = static_cast<ReentrantSinkState*>(context);
    state->called = true;
    if (!state->reentered) {
        // AUD-72: Emit must not hold the diagnostics lock while calling the
        // sink, otherwise this same-thread re-entry would deadlock.
        sutty::diagnostics::SetSinkForTesting(nullptr, nullptr);
        state->reentered = true;
    }
}

bool TestSinkOutsideLock()
{
    bool ok = true;
    sutty::diagnostics::ResetForTesting();
    ReentrantSinkState state;
    sutty::diagnostics::SetSinkForTesting(&ReentrantSink, &state);

    sutty::diagnostics::Record start;
    start.event = sutty::diagnostics::Event::kSessionStart;
    sutty::diagnostics::Emit(start);
    ok &= Check(state.called, "lock.sink_called");
    ok &= Check(state.reentered, "lock.sink_outside_lock");

    sutty::diagnostics::ResetForTesting();
    return ok;
}

bool TestConcurrentEmission()
{
    bool ok = true;
    sutty::diagnostics::ResetForTesting();
    g_capture.clear();
    sutty::diagnostics::SetSinkForTesting(&CaptureSink, nullptr);

    sutty::diagnostics::Record start;
    start.event = sutty::diagnostics::Event::kSessionRunning;
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([]() {
            sutty::diagnostics::Record record;
            record.event = sutty::diagnostics::Event::kSessionRunning;
            for (int n = 0; n < 64; ++n) {
                sutty::diagnostics::Emit(record);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    ok &= Check(CaptureCount() == sutty::diagnostics::kMaxDiagnosticLines,
                "thread.total");
    {
        std::lock_guard<std::mutex> lock(g_capture_mutex);
        ok &= Check(g_capture.back() == "sutty: diag suppressed=1",
                    "thread.suppression.text");
        bool all_ascii = true;
        for (const std::string& line : g_capture) {
            all_ascii &= line.find("sutty:") == 0;
        }
        ok &= Check(all_ascii, "thread.prefix");
    }

    sutty::diagnostics::ResetForTesting();
    g_capture.clear();
    return ok;
}

#endif

}  // namespace

int main()
{
    bool ok = true;

    ok &= TestFormat();
    ok &= TestNoSensitiveText();

#if defined(SUTTY_DIAGNOSTICS)
    ok &= sutty::diagnostics::kEnabled;
    ok &= TestBoundedEmission();
    ok &= TestSinkOutsideLock();
    ok &= TestConcurrentEmission();
    std::printf("diagnostics_contract enabled=1 exit=%d\n", ok ? 0 : 1);
#else
    ok &= !sutty::diagnostics::kEnabled;
    // Release call sites must inline to no-ops; no sink/output path exists.
    sutty::diagnostics::Emit({});
    std::printf("diagnostics_contract enabled=0 exit=%d\n", ok ? 0 : 1);
#endif
    return ok ? 0 : 1;
}
