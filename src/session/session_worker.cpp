#include "session_worker.h"

#include "connection_chain.h"
#include "jump_tunnel.h"
#include "loopback_bridge.h"
#include "remote_history_query.h"
#include "session_worker_internal.h"
#include "tmux_probe.h"
#include "screen_model.h"
#include "session_factory.h"
#include "sutty/diagnostics.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace sutty::session {

namespace {

constexpr int kPollTimeoutMs = 20;
constexpr unsigned kIdleWaitMs = 20;
constexpr std::size_t kReadChunkBytes = 4096;
constexpr std::size_t kMaxReadBytesPerCycle = 64u * 1024u;
constexpr std::size_t kMaxStderrBytesPerCycle = 16u * 1024u;
constexpr std::size_t kMaxInputCommandsPerCycle = 64;
constexpr std::uint32_t kReconnectDelaysMs[detail::kReconnectMaxAttempts] = {
    1000, 2000, 4000, 8000, 8000};

bool IsTerminal(SessionState state) noexcept {
    return state == SessionState::kClosed || state == SessionState::kFailed;
}

int ScrollMaxOffset(terminal::ScrollbackStats stats) noexcept {
    constexpr std::size_t kIntMax =
        static_cast<std::size_t>(std::numeric_limits<int>::max());
    return static_cast<int>(std::min(stats.lines, kIntMax));
}

bool AcceptsInput(SessionState state) noexcept {
    return state == SessionState::kStarting || state == SessionState::kRunning;
}

bool AcceptsLocalView(SessionState state) noexcept {
    return AcceptsInput(state) || state == SessionState::kReconnecting ||
           state == SessionState::kDisconnected;
}

bool IsReconnectState(SessionState state) noexcept {
    return state == SessionState::kReconnecting ||
           state == SessionState::kDisconnected;
}

void ClearError(SessionError* error) noexcept {
    if (error != nullptr) {
        error->Clear();
    }
}

bool Fail(SessionError* error, SessionErrorCode code, std::wstring detail) {
    if (error != nullptr) {
        error->code = code;
        error->detail = std::move(detail);
    }
    return false;
}

bool FailWith(SessionError* error, const SessionError& failure) {
    if (error != nullptr) {
        *error = failure;
    }
    return false;
}

void ApplySshNodeLocation(ssh::SshError* error,
                          ssh::SshConnectionRole role,
                          std::uint8_t jump_index,
                          std::uint8_t jump_count) {
    if (error == nullptr || error->ok()) {
        return;
    }
    error->role = role;
    if (role == ssh::SshConnectionRole::kTarget) {
        error->jump_index = 0;
    } else if (jump_index != 0) {
        error->jump_index = jump_index;
    }
    error->jump_count = jump_count;
}

std::wstring SshFailureDetail(const wchar_t* action, const ssh::SshError& error) {
    std::wstring detail(action);
    detail += L": ";
    detail += ssh::FormatSshError(error);
    return detail;
}

bool ParseRemoteHistoryPayload(std::string_view stdout_text,
                               RemoteHistoryResult* result) {
    if (result == nullptr) {
        return false;
    }
    const std::size_t newline = stdout_text.find('\n');
    if (newline == std::string_view::npos) {
        return false;
    }
    const std::string_view line = stdout_text.substr(0, newline);
    if (line.size() < kRemoteHistoryProtocolPrefix.size() ||
        line.substr(0, kRemoteHistoryProtocolPrefix.size()) !=
            kRemoteHistoryProtocolPrefix) {
        return false;
    }
    const std::string_view shell =
        line.substr(kRemoteHistoryProtocolPrefix.size());
    if (shell == "bash") {
        result->shell = RemoteHistoryShell::kBash;
    } else if (shell == "zsh") {
        result->shell = RemoteHistoryShell::kZsh;
    } else if (shell == "fish") {
        result->shell = RemoteHistoryShell::kFish;
    } else if (shell == "unsupported") {
        if (newline + 1 != stdout_text.size()) {
            return false;
        }
        result->shell = RemoteHistoryShell::kUnsupported;
        result->raw.clear();
        return true;
    } else {
        return false;
    }

    const std::string_view raw = stdout_text.substr(newline + 1);
    if (raw.size() > kRemoteHistoryMaxBytes) {
        result->raw.assign(raw.data(), kRemoteHistoryMaxBytes);
        result->truncated = true;
    } else {
        result->raw.assign(raw.data(), raw.size());
    }
    return true;
}

constexpr std::size_t kMaxCdDirectoryPathBytes = 4096;
constexpr std::size_t kMaxCdDirectoryCommandBytes = 8000;

bool IsValidCdDirectoryQuery(const CdDirectoryQuery& query) noexcept {
    if (query.directory.size() > kMaxCdDirectoryPathBytes) {
        return false;
    }
    for (const unsigned char value : query.directory) {
        if (value == 0 || value < 0x20u || value == 0x7Fu) {
            return false;
        }
    }
    switch (query.root) {
        case CdDirectoryQueryRoot::kCwd:
        case CdDirectoryQueryRoot::kAbsolute:
            return !query.directory.empty() && query.directory.front() == '/';
        case CdDirectoryQueryRoot::kHome:
            return query.directory.empty() ||
                   query.directory.front() != '/';
    }
    return false;
}

std::string ShellSingleQuote(std::string_view text) {
    std::string quoted;
    quoted.push_back('\'');
    for (const char value : text) {
        if (value == '\'') {
            quoted += "'\\''";
        } else {
            quoted.push_back(value);
        }
    }
    quoted.push_back('\'');
    return quoted;
}

std::string BuildCdDirectoryQueryCommand(const CdDirectoryQuery& query) {
    std::string command = "/bin/sh -c '";
    command +=
        "d=\"$1\"; if [ \"$2\" = 1 ]; then d=\"$HOME/$1\"; fi; "
        "exec ls -1pA \"$d\"";
    command += "' sh ";
    command += ShellSingleQuote(query.directory);
    command += query.root == CdDirectoryQueryRoot::kHome ? " 1" : " 0";
    return command;
}

std::string CdDirectoryCacheKey(const CdDirectoryQuery& query) {
    switch (query.root) {
        case CdDirectoryQueryRoot::kCwd:
            return "cwd:" + query.directory;
        case CdDirectoryQueryRoot::kHome:
            return "home:" + query.directory;
        case CdDirectoryQueryRoot::kAbsolute:
            return "abs:" + query.directory;
    }
    return {};
}

SessionError SshSessionError(SessionErrorCode code, const wchar_t* action,
                             const ssh::SshError& ssh_error) {
    SessionError error;
    error.code = code;
    error.detail = SshFailureDetail(action, ssh_error);
    error.ssh_stage = ssh_error.stage;
    error.ssh_source = ssh_error.source;
    error.ssh_failure = ssh_error.failure;
    error.ssh_code = ssh_error.code;
    error.ssh_role = ssh_error.role;
    error.ssh_jump_index = ssh_error.jump_index;
    error.ssh_jump_count = ssh_error.jump_count;
    error.ssh_proxy_index = ssh_error.proxy_index;
    error.ssh_proxy_count = ssh_error.proxy_count;
    return error;
}

std::wstring TerminalFailureDetail(const terminal::TerminalError& error) {
    std::wstring detail = terminal::TerminalErrorCodeName(error.code);
    if (!error.detail.empty()) {
        detail += L": ";
        detail += error.detail;
    }
    return detail;
}

SessionError TerminalSessionError(const terminal::TerminalError& error) {
    SessionError failure{SessionErrorCode::kTerminalFailure,
                         TerminalFailureDetail(error)};
    failure.terminal_code = error.code;
    return failure;
}

namespace diag = ::sutty::diagnostics;

diag::EndReason DiagnosticEndReason(SessionEndReason reason) noexcept {
    switch (reason) {
    case SessionEndReason::kNone:
        return diag::EndReason::kNone;
    case SessionEndReason::kUserStop:
        return diag::EndReason::kUserStop;
    case SessionEndReason::kRemoteClosed:
        return diag::EndReason::kRemoteClosed;
    case SessionEndReason::kTransportLost:
        return diag::EndReason::kTransportLost;
    case SessionEndReason::kStartFailed:
        return diag::EndReason::kStartFailed;
    case SessionEndReason::kTerminalFailed:
        return diag::EndReason::kTerminalFailed;
    case SessionEndReason::kInternalFailure:
        return diag::EndReason::kInternalFailure;
    }
    return diag::EndReason::kNone;
}

diag::ErrorCode DiagnosticErrorCode(SessionErrorCode code) noexcept {
    switch (code) {
    case SessionErrorCode::kNone:
        return diag::ErrorCode::kNone;
    case SessionErrorCode::kInvalidArgument:
        return diag::ErrorCode::kInvalidArgument;
    case SessionErrorCode::kNotInitialized:
        return diag::ErrorCode::kNotInitialized;
    case SessionErrorCode::kQueueFull:
        return diag::ErrorCode::kQueueFull;
    case SessionErrorCode::kBusy:
        return diag::ErrorCode::kBusy;
    case SessionErrorCode::kSshFailure:
        return diag::ErrorCode::kSshFailure;
    case SessionErrorCode::kTerminalFailure:
        return diag::ErrorCode::kTerminalFailure;
    case SessionErrorCode::kAllocationFailure:
        return diag::ErrorCode::kAllocationFailure;
    case SessionErrorCode::kStopped:
        return diag::ErrorCode::kStopped;
    case SessionErrorCode::kCapacity:
        return diag::ErrorCode::kCapacity;
    }
    return diag::ErrorCode::kNone;
}

diag::SshStage DiagnosticSshStage(ssh::SshStage stage) noexcept {
    switch (stage) {
    case ssh::SshStage::kNone:
        return diag::SshStage::kNone;
    case ssh::SshStage::kConfig:
        return diag::SshStage::kConfig;
    case ssh::SshStage::kDns:
        return diag::SshStage::kDns;
    case ssh::SshStage::kTcpConnect:
        return diag::SshStage::kTcpConnect;
    case ssh::SshStage::kProxyConnect:
        return diag::SshStage::kProxyConnect;
    case ssh::SshStage::kProxyAuth:
        return diag::SshStage::kProxyAuth;
    case ssh::SshStage::kProxyResponse:
        return diag::SshStage::kProxyResponse;
    case ssh::SshStage::kProxyProtocol:
        return diag::SshStage::kProxyProtocol;
    case ssh::SshStage::kHandshake:
        return diag::SshStage::kHandshake;
    case ssh::SshStage::kHostKeyUnknown:
        return diag::SshStage::kHostKeyUnknown;
    case ssh::SshStage::kHostKeyChanged:
        return diag::SshStage::kHostKeyChanged;
    case ssh::SshStage::kAuth:
        return diag::SshStage::kAuth;
    case ssh::SshStage::kDirectTcpip:
        return diag::SshStage::kDirectTcpip;
    case ssh::SshStage::kBridge:
        return diag::SshStage::kBridge;
    case ssh::SshStage::kChannel:
        return diag::SshStage::kChannel;
    case ssh::SshStage::kPty:
        return diag::SshStage::kPty;
    case ssh::SshStage::kIo:
        return diag::SshStage::kIo;
    case ssh::SshStage::kTimeout:
        return diag::SshStage::kTimeout;
    case ssh::SshStage::kClosed:
        return diag::SshStage::kClosed;
    }
    return diag::SshStage::kNone;
}

diag::SshSource DiagnosticSshSource(ssh::SshErrorSource source) noexcept {
    switch (source) {
    case ssh::SshErrorSource::kNone:
        return diag::SshSource::kNone;
    case ssh::SshErrorSource::kConfig:
        return diag::SshSource::kConfig;
    case ssh::SshErrorSource::kWinsock:
        return diag::SshSource::kWinsock;
    case ssh::SshErrorSource::kLibssh2:
        return diag::SshSource::kLibssh2;
    case ssh::SshErrorSource::kProxy:
        return diag::SshSource::kProxy;
    case ssh::SshErrorSource::kInternal:
        return diag::SshSource::kInternal;
    }
    return diag::SshSource::kNone;
}

diag::SshRole DiagnosticSshRole(ssh::SshConnectionRole role) noexcept {
    switch (role) {
    case ssh::SshConnectionRole::kTarget:
        return diag::SshRole::kTarget;
    case ssh::SshConnectionRole::kJump:
        return diag::SshRole::kJump;
    }
    return diag::SshRole::kTarget;
}

diag::TerminalCode DiagnosticTerminalCode(
    terminal::TerminalErrorCode code) noexcept {
    switch (code) {
    case terminal::TerminalErrorCode::kNone:
        return diag::TerminalCode::kNone;
    case terminal::TerminalErrorCode::kInvalidArgument:
        return diag::TerminalCode::kInvalidArgument;
    case terminal::TerminalErrorCode::kNotInitialized:
        return diag::TerminalCode::kNotInitialized;
    case terminal::TerminalErrorCode::kFeedRejected:
        return diag::TerminalCode::kFeedRejected;
    case terminal::TerminalErrorCode::kAllocationFailure:
        return diag::TerminalCode::kAllocationFailure;
    }
    return diag::TerminalCode::kNone;
}

void EmitSessionStart() noexcept {
    diag::Record record;
    record.event = diag::Event::kSessionStart;
    diag::Emit(record);
}

void EmitSessionRunning() noexcept {
    diag::Record record;
    record.event = diag::Event::kSessionRunning;
    diag::Emit(record);
}

// Emits the optional failure-specific detail first, then the mandatory terminal
// event. This is the only path that writes session.end.
void EmitSessionEnd(const SessionError& error,
                    SessionEndReason reason) noexcept {
    diag::Record detail;
    if (reason == SessionEndReason::kStartFailed) {
        detail.event = diag::Event::kSessionStartFailed;
        detail.reason = diag::EndReason::kStartFailed;
        detail.stage = DiagnosticSshStage(error.ssh_stage);
        detail.source = DiagnosticSshSource(error.ssh_source);
        detail.role = DiagnosticSshRole(error.ssh_role);
        detail.jump_index = error.ssh_jump_index;
        detail.jump_count = error.ssh_jump_count;
        detail.proxy_index = error.ssh_proxy_index;
        detail.proxy_count = error.ssh_proxy_count;
        detail.code = error.ssh_code;
        diag::Emit(detail);
    } else if (reason == SessionEndReason::kTransportLost) {
        detail.event = diag::Event::kSessionTransportLost;
        detail.stage = DiagnosticSshStage(error.ssh_stage);
        detail.source = DiagnosticSshSource(error.ssh_source);
        detail.role = DiagnosticSshRole(error.ssh_role);
        detail.jump_index = error.ssh_jump_index;
        detail.jump_count = error.ssh_jump_count;
        detail.proxy_index = error.ssh_proxy_index;
        detail.proxy_count = error.ssh_proxy_count;
        detail.code = error.ssh_code;
        diag::Emit(detail);
    } else if (reason == SessionEndReason::kTerminalFailed) {
        detail.event = diag::Event::kSessionTerminalFailed;
        detail.terminal_code = DiagnosticTerminalCode(error.terminal_code);
        diag::Emit(detail);
    }

    diag::Record end;
    end.event = diag::Event::kSessionEnd;
    end.reason = DiagnosticEndReason(reason);
    end.error = DiagnosticErrorCode(error.code);
    diag::Emit(end);
}

void EmitReconnectEvent(diag::Event event, std::uint32_t attempt = 0,
                        std::uint32_t delay_ms = 0) noexcept {
    diag::Record record;
    record.event = event;
    record.attempt = attempt;
    record.delay_ms = delay_ms;
    diag::Emit(record);
}

// AUD-02: a failed join is never recoverable in-place. Detaching would let a
// live worker access members after ~SessionWorkerImpl, so record the failure
// and terminate deliberately instead of falling through to ~std::thread.
// P4-03: the process-wide terminate handler (src/app/crash_handler.cpp) turns
// this into the contract exit code 3 without a CRT dialog.
void EmitWorkerJoinFailure(int code) noexcept {
    diag::Record record;
    record.level = diag::Level::kError;
    record.event = diag::Event::kSessionWorkerJoinFailed;
    record.code = code;
    diag::Emit(record);
}

// P1-09a-1: map a runtime failure to its end reason. Transport failures are
// the only SSH errors that can occur after the session reached kRunning; the
// start-phase SSH failures are mapped to kStartFailed by StartFailureReason.
SessionEndReason FailureReason(SessionErrorCode code) noexcept {
    switch (code) {
    case SessionErrorCode::kSshFailure:
        return SessionEndReason::kTransportLost;
    case SessionErrorCode::kTerminalFailure:
        return SessionEndReason::kTerminalFailed;
    case SessionErrorCode::kAllocationFailure:
        return SessionEndReason::kInternalFailure;
    default:
        return SessionEndReason::kInternalFailure;
    }
}

}  // namespace

static bool CopyConnectionFields(const ssh::SshSessionConfig& src,
                                 ssh::SshSessionConfig* dst) noexcept {
    if (dst == nullptr) {
        return false;
    }
    try {
        ssh::SshSessionConfig copied;
        copied.endpoint.host = src.endpoint.host;
        copied.endpoint.port = src.endpoint.port;
        copied.endpoint.user = src.endpoint.user;
        copied.endpoint.connect_timeout_ms = src.endpoint.connect_timeout_ms;
        copied.endpoint.keepalive = src.endpoint.keepalive;
        copied.endpoint.proxy_chain.proxies.reserve(
            src.endpoint.proxy_chain.proxies.size());
        for (const ssh::SshProxyConfig& proxy :
             src.endpoint.proxy_chain.proxies) {
            copied.endpoint.proxy_chain.proxies.push_back(proxy);
        }
        copied.terminal = src.terminal;
        copied.auth.method = src.auth.method;
        copied.auth.password = src.auth.password;
        copied.auth.private_key_path = src.auth.private_key_path;
        copied.auth.public_key_path = src.auth.public_key_path;
        copied.auth.passphrase = src.auth.passphrase;
        copied.jumps.reserve(src.jumps.size());
        for (const ssh::SshJumpHopConfig& jump : src.jumps) {
            ssh::SshJumpHopConfig hop;
            hop.endpoint.host = jump.endpoint.host;
            hop.endpoint.port = jump.endpoint.port;
            hop.endpoint.user = jump.endpoint.user;
            hop.endpoint.connect_timeout_ms = jump.endpoint.connect_timeout_ms;
            hop.endpoint.keepalive = jump.endpoint.keepalive;
            hop.endpoint.proxy_chain.proxies.reserve(
                jump.endpoint.proxy_chain.proxies.size());
            for (const ssh::SshProxyConfig& proxy :
                 jump.endpoint.proxy_chain.proxies) {
                hop.endpoint.proxy_chain.proxies.push_back(proxy);
            }
            hop.auth.method = jump.auth.method;
            hop.auth.password = jump.auth.password;
            hop.auth.private_key_path = jump.auth.private_key_path;
            hop.auth.public_key_path = jump.auth.public_key_path;
            hop.auth.passphrase = jump.auth.passphrase;
            copied.jumps.push_back(std::move(hop));
        }
        *dst = std::move(copied);
        return true;
    } catch (...) {
        dst->ClearSecrets();
        *dst = ssh::SshSessionConfig{};
        return false;
    }
}

class SessionWorkerImpl final : public SessionWorker {
public:
    SessionWorkerImpl(ssh::SshSessionConfig config,
                      detail::SshSessionFactory ssh_session_factory,
                      SessionObserver* observer,
                      detail::SessionWorkerTestHooks* test_hooks)
        : config_(std::move(config)),
          ssh_factory_(std::move(ssh_session_factory)),
          observer_(observer),
          test_hooks_(test_hooks) {
        // The retained copy tracks whether reconnect credentials are still
        // available; Finish/ClearAuthSecrets wipes only its secret fields.
        (void)CopyConnectionFields(config_, &retained_connection_);
    }

    ~SessionWorkerImpl() override {
        RequestStop();
        JoinThread();
        ResetJumpPathObjects();
        // F-13: cover workers that never reached Initialize(), where the
        // normal authentication/Finish paths never had a chance to clear the
        // password or passphrase copied into config_.
        ClearAuthSecrets();
    }

    SessionWorkerImpl(const SessionWorkerImpl&) = delete;
    SessionWorkerImpl& operator=(const SessionWorkerImpl&) = delete;

    bool Start(SessionError* error) override {
        ClearError(error);
        bool already_closed = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (start_called_) {
                if (IsTerminal(status_.state)) {
                    return Fail(error, SessionErrorCode::kStopped,
                                L"worker has already been started");
                }
                return Fail(error, SessionErrorCode::kBusy,
                            L"worker has already been started");
            }
            start_called_ = true;
            if (status_.state != SessionState::kIdle) {
                already_closed = true;
            }
        }
        if (already_closed) {
            ClearAuthSecrets();
            const SessionError failure{SessionErrorCode::kStopped,
                                       L"worker is already closed"};
            SetStartFailure(failure);
            return FailWith(error, failure);
        }

        ssh::SshError ssh_error;
        if (!ssh::ValidateSshSessionConfig(config_, &ssh_error)) {
            ClearAuthSecrets();
            const SessionError failure = SshSessionError(
                SessionErrorCode::kInvalidArgument,
                L"invalid SSH configuration", ssh_error);
            SetStartFailure(failure);
            return FailWith(error, failure);
        }
        if (config_.terminal.columns > kMaxTerminalDimension ||
            config_.terminal.rows > kMaxTerminalDimension) {
            ClearAuthSecrets();
            SessionError failure{
                SessionErrorCode::kInvalidArgument,
                L"terminal dimensions are out of range"};
            failure.ssh_stage = ssh::SshStage::kConfig;
            SetStartFailure(failure);
            return FailWith(error, failure);
        }
        ssh_ = CreateSshSessionInstance();
        if (!ssh_) {
            ClearAuthSecrets();
            const SessionError failure{
                SessionErrorCode::kNotInitialized,
                L"SSH session is not available"};
            SetStartFailure(failure);
            return FailWith(error, failure);
        }

        try {
            if (test_hooks_ != nullptr &&
                test_hooks_->fail_model_allocation.load()) {
                throw std::bad_alloc();
            }
            model_ = std::make_unique<terminal::ScreenModel>(
                config_.terminal.rows, config_.terminal.columns);
        } catch (...) {
            ClearAuthSecrets();
            const SessionError failure{
                SessionErrorCode::kAllocationFailure,
                L"terminal model allocation failed"};
            SetStartFailure(failure);
            return FailWith(error, failure);
        }
        if (!model_ || model_->rows() == 0 || model_->cols() == 0) {
            model_.reset();
            bracketed_paste_.store(false, std::memory_order_release);
            ClearAuthSecrets();
            const SessionError failure{
                SessionErrorCode::kAllocationFailure,
                L"terminal model initialization failed"};
            SetStartFailure(failure);
            return FailWith(error, failure);
        }

        bool stopped_before_start = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            status_.current_directory.clear();
            if (stop_requested_ || status_.state != SessionState::kIdle) {
                stopped_before_start = true;
                model_.reset();
                bracketed_paste_.store(false, std::memory_order_release);
            } else {
                status_.state = SessionState::kStarting;
            }
        }
        if (stopped_before_start) {
            ClearAuthSecrets();
            const SessionError failure{SessionErrorCode::kStopped,
                                       L"worker was stopped before start"};
            SetStartFailure(failure);
            return FailWith(error, failure);
        }

        try {
            if (test_hooks_ != nullptr &&
                test_hooks_->fail_worker_thread.load()) {
                throw std::bad_alloc();
            }
            thread_ = std::thread(&SessionWorkerImpl::Run, this);
        } catch (const std::bad_alloc&) {
            ClearAuthSecrets();
            const SessionError failure{
                SessionErrorCode::kAllocationFailure,
                L"worker thread allocation failed"};
            SetStartFailure(failure);
            return FailWith(error, failure);
        } catch (...) {
            ClearAuthSecrets();
            const SessionError failure{
                SessionErrorCode::kAllocationFailure,
                L"worker thread creation failed"};
            SetStartFailure(failure);
            return FailWith(error, failure);
        }
        return true;
    }

    void RequestStop() noexcept override {
        ClearObserver();
        bool clear_secrets = false;
        bool cancel_reconnect = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (IsTerminal(status_.state)) {
                CancelPendingCopyLocked();
                pending_search_.reset();
                search_result_.reset();
                search_notify_pending_ = false;
                pending_history_request_id_ = 0;
                history_result_ = RemoteHistoryResult{};
                history_result_valid_ = false;
                history_notify_pending_ = false;
                ClearCdPredictionLocked();
                ClearTmuxStateLocked();
                reveal_pending_ = false;
                reveal_request_id_ = 0;
                reveal_line_id_ = 0;
                reveal_margin_rows_ = 0;
                reveal_result_valid_ = false;
                reveal_notify_pending_ = false;
                line_bounds_valid_ = false;
                line_bounds_alt_ = false;
                cv_.notify_all();
                return;
            }
            stop_requested_ = true;
            connect_cancel_.store(true, std::memory_order_relaxed);
            manual_reconnect_requested_ = false;
            cancel_reconnect = IsReconnectState(status_.state);
            if (status_.state == SessionState::kIdle) {
                status_.state = SessionState::kClosed;
                status_.end_reason = SessionEndReason::kUserStop;
                // No worker thread will run Finish() for an idle worker.
                clear_secrets = true;
            } else {
                status_.state = SessionState::kStopping;
            }
            status_.reconnect_attempt = 0;
            status_.reconnect_max_attempts = 0;
            status_.reconnect_next_delay_ms = 0;
            input_queue_.clear();
            input_queue_bytes_ = 0;
            resize_pending_ = false;
            scroll_pending_ = false;
            scroll_target_ = 0;
            repaint_pending_ = false;
            presentation_full_pending_ = false;
            CancelPendingCopyLocked();
            pending_search_.reset();
            search_result_.reset();
            search_notify_pending_ = false;
            pending_history_request_id_ = 0;
            history_result_ = RemoteHistoryResult{};
            history_result_valid_ = false;
            history_notify_pending_ = false;
            ClearCdPredictionLocked();
            ClearTmuxStateLocked();
            reveal_pending_ = false;
            reveal_request_id_ = 0;
            reveal_line_id_ = 0;
            reveal_margin_rows_ = 0;
            reveal_result_valid_ = false;
            reveal_notify_pending_ = false;
            line_bounds_valid_ = false;
            line_bounds_alt_ = false;
            cv_.notify_all();
        }
        if (cancel_reconnect) {
            EmitReconnectEvent(diag::Event::kSessionReconnectCancel);
        }
        if (clear_secrets) {
            ClearAuthSecrets();
        }
    }

    bool RequestReconnect(SessionError* error) noexcept override {
        if (error != nullptr) {
            error->Clear();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_ ||
                status_.state != SessionState::kDisconnected) {
                if (error != nullptr) {
                    error->code = SessionErrorCode::kBusy;
                    error->detail = L"manual reconnect requires disconnected state";
                }
                return false;
            }
            manual_reconnect_requested_ = true;
            cv_.notify_all();
        }
        return true;
    }

    void SetPresentationActive(bool active) noexcept override {
        bool wake_worker = false;
        bool notify_search = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (presentation_active_ == active) {
                return;
            }
            presentation_active_ = active;
            if (active) {
                // Only a live worker needs a forced full repaint. kIdle is
                // covered by the initial full frame; terminal workers keep
                // their existing final frame for the UI to take.
                if (!stop_requested_ && !IsTerminal(status_.state) &&
                    (status_.state == SessionState::kStarting ||
                     status_.state == SessionState::kRunning)) {
                    presentation_full_pending_ = true;
                    // The old notification belonged to a background-era
                    // frame. Let the forced full frame issue a fresh wakeup.
                    frame_notify_pending_ = false;
                    wake_worker = true;
                }
                if ((search_result_ != nullptr ||
                     search_failure_request_id_ != 0) &&
                    ClaimSearchNotificationLocked()) {
                    notify_search = true;
                }
            } else {
                presentation_full_pending_ = false;
                // A worker parked on a full mailbox must resume reading even
                // though it will not publish another snapshot.
                wake_worker = true;
            }
        }
        if (wake_worker) {
            cv_.notify_all();
        }
        DeliverSearchNotification(notify_search);
    }

    bool WaitForStopped(unsigned timeout_ms) override {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto stopped = [this]() {
            return IsTerminal(status_.state);
        };
        if (stopped()) {
            return true;
        }
        if (timeout_ms == 0) {
            return false;
        }
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                            stopped);
    }

    bool PostInput(std::string_view utf8, SessionError* error) override {
        ClearError(error);
        if (utf8.empty()) {
            return true;
        }
        if (utf8.size() > kInputQueueMaxBytes) {
            return Fail(error, SessionErrorCode::kQueueFull,
                        L"input payload exceeds the queue byte limit");
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state == SessionState::kIdle) {
            return Fail(error, SessionErrorCode::kNotInitialized,
                        L"worker has not been started");
        }
        if (IsReconnectState(status_.state)) {
            return Fail(error, SessionErrorCode::kBusy,
                        L"worker is reconnecting");
        }
        if (!AcceptsInput(status_.state)) {
            return Fail(error, SessionErrorCode::kStopped,
                        L"worker is stopping or stopped");
        }
        if (input_queue_.size() >= kInputQueueMaxCommands ||
            input_queue_bytes_ > kInputQueueMaxBytes - utf8.size()) {
            return Fail(error, SessionErrorCode::kQueueFull,
                        L"input queue is full");
        }

        try {
            input_queue_.push_back(InputCommand{
                InputKind::kBytes, std::string(utf8), terminal::KeyEvent{}});
        } catch (...) {
            return Fail(error, SessionErrorCode::kAllocationFailure,
                        L"input queue allocation failed");
        }
        input_queue_bytes_ += utf8.size();
        cv_.notify_all();
        return true;
    }

    bool PostKey(const terminal::KeyEvent& key,
                 SessionError* error) override {
        ClearError(error);
        if (key.key == terminal::Key::kNone) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"key event has no key identity");
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state == SessionState::kIdle) {
            return Fail(error, SessionErrorCode::kNotInitialized,
                        L"worker has not been started");
        }
        if (IsReconnectState(status_.state)) {
            return Fail(error, SessionErrorCode::kBusy,
                        L"worker is reconnecting");
        }
        if (!AcceptsInput(status_.state)) {
            return Fail(error, SessionErrorCode::kStopped,
                        L"worker is stopping or stopped");
        }
        if (input_queue_.size() >= kInputQueueMaxCommands) {
            return Fail(error, SessionErrorCode::kQueueFull,
                        L"input queue is full");
        }

        try {
            input_queue_.push_back(InputCommand{
                InputKind::kKey, std::string(), key});
        } catch (...) {
            return Fail(error, SessionErrorCode::kAllocationFailure,
                        L"input queue allocation failed");
        }
        cv_.notify_all();
        return true;
    }

    bool PostKeyRepeated(const terminal::KeyEvent& key, std::size_t count,
                         SessionError* error) override {
        ClearError(error);
        if (key.key == terminal::Key::kNone) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"key event has no key identity");
        }
        if (count == 0) {
            return true;
        }
        if (count > kInputKeyRepeatMax) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"key repeat count is out of range");
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state == SessionState::kIdle) {
            return Fail(error, SessionErrorCode::kNotInitialized,
                        L"worker has not been started");
        }
        if (IsReconnectState(status_.state)) {
            return Fail(error, SessionErrorCode::kBusy,
                        L"worker is reconnecting");
        }
        if (!AcceptsInput(status_.state)) {
            return Fail(error, SessionErrorCode::kStopped,
                        L"worker is stopping or stopped");
        }
        if (input_queue_.size() >= kInputQueueMaxCommands) {
            return Fail(error, SessionErrorCode::kQueueFull,
                        L"input queue is full");
        }

        try {
            InputCommand command;
            command.kind = InputKind::kKey;
            command.key = key;
            command.key_repeat = count;
            input_queue_.push_back(std::move(command));
        } catch (...) {
            return Fail(error, SessionErrorCode::kAllocationFailure,
                        L"input queue allocation failed");
        }
        cv_.notify_all();
        return true;
    }

    bool PostMouse(const terminal::MouseEvent& mouse,
                   SessionError* error) override {
        ClearError(error);
        if (mouse.action != terminal::MouseAction::kMove &&
            (mouse.button == terminal::MouseButton::kNone ||
             mouse.button > terminal::MouseButton::kWheelDown)) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"mouse event has no valid button identity");
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state == SessionState::kIdle) {
            return Fail(error, SessionErrorCode::kNotInitialized,
                        L"worker has not been started");
        }
        if (IsReconnectState(status_.state)) {
            return Fail(error, SessionErrorCode::kBusy,
                        L"worker is reconnecting");
        }
        if (!AcceptsInput(status_.state)) {
            return Fail(error, SessionErrorCode::kStopped,
                        L"worker is stopping or stopped");
        }
        if (input_queue_.size() >= kInputQueueMaxCommands) {
            return Fail(error, SessionErrorCode::kQueueFull,
                        L"input queue is full");
        }

        try {
            input_queue_.push_back(InputCommand{
                InputKind::kMouse, std::string(), terminal::KeyEvent{}, mouse});
        } catch (...) {
            return Fail(error, SessionErrorCode::kAllocationFailure,
                        L"input queue allocation failed");
        }
        cv_.notify_all();
        return true;
    }

    bool PostResize(unsigned columns, unsigned rows,
                    SessionError* error) override {
        ClearError(error);
        if (columns == 0 || rows == 0 ||
            columns > kMaxTerminalDimension ||
            rows > kMaxTerminalDimension) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"terminal dimensions are out of range");
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state == SessionState::kIdle) {
            return Fail(error, SessionErrorCode::kNotInitialized,
                        L"worker has not been started");
        }
        if (IsReconnectState(status_.state)) {
            return Fail(error, SessionErrorCode::kBusy,
                        L"worker is reconnecting");
        }
        if (!AcceptsInput(status_.state)) {
            return Fail(error, SessionErrorCode::kStopped,
                        L"worker is stopping or stopped");
        }
        resize_pending_ = true;
        resize_columns_ = columns;
        resize_rows_ = rows;
        cv_.notify_all();
        return true;
    }

    bool PostScroll(int top_offset, SessionError* error) override {
        ClearError(error);
        if (top_offset < 0) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"scroll offset must be non-negative");
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state == SessionState::kIdle) {
            return Fail(error, SessionErrorCode::kNotInitialized,
                        L"worker has not been started");
        }
        if (!AcceptsLocalView(status_.state)) {
            return Fail(error, SessionErrorCode::kStopped,
                        L"worker is stopping or stopped");
        }
        scroll_pending_ = true;
        scroll_target_ = top_offset;
        cv_.notify_all();
        return true;
    }

    bool CopyText(const terminal::TextRange& range, std::string* utf8,
                  SessionError* error) override {
        ClearError(error);
        if (utf8 == nullptr) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"copy output is null");
        }
        utf8->clear();

        std::shared_ptr<CopyRequest> request;
        try {
            request = std::make_shared<CopyRequest>();
        } catch (...) {
            return Fail(error, SessionErrorCode::kAllocationFailure,
                        L"copy request allocation failed");
        }
        request->range = range;

        std::unique_lock<std::mutex> lock(mutex_);
        if (status_.state == SessionState::kIdle) {
            return Fail(error, SessionErrorCode::kNotInitialized,
                        L"worker has not been started");
        }
        if (status_.state == SessionState::kStarting) {
            return Fail(error, SessionErrorCode::kBusy,
                        L"worker is still starting");
        }
        if (!AcceptsLocalView(status_.state)) {
            return Fail(error, SessionErrorCode::kStopped,
                        L"worker is stopping or stopped");
        }
        if (pending_copy_) {
            return Fail(error, SessionErrorCode::kBusy,
                        L"another copy request is pending");
        }

        pending_copy_ = request;
        cv_.notify_all();

        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(kCopyTextTimeoutMs);
        while (!request->completed) {
            if (cv_.wait_until(lock, deadline) == std::cv_status::timeout) {
                break;
            }
        }
        if (!request->completed) {
            request->code = SessionErrorCode::kBusy;
            request->detail = L"copy request timed out";
            request->completed = true;
            if (pending_copy_ == request) {
                pending_copy_.reset();
            }
            return Fail(error, SessionErrorCode::kBusy,
                        L"copy request timed out");
        }
        if (request->code != SessionErrorCode::kNone) {
            return Fail(error, request->code, request->detail);
        }
        *utf8 = std::move(request->utf8);
        return true;
    }

    bool PostSearch(std::wstring_view query, std::uint64_t* request_id,
                    SessionError* error) override {
        return PostSearch(query, 0, request_id, error);
    }

    bool PostSearch(std::wstring_view query, std::size_t match_offset,
                    std::uint64_t* request_id,
                    SessionError* error) override {
        return PostSearch(query, match_offset, false, request_id, error);
    }

    bool PostSearch(std::wstring_view query, std::size_t match_offset,
                    bool match_case, std::uint64_t* request_id,
                    SessionError* error) override {
        ClearError(error);
        if (request_id == nullptr) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"search request id output is null");
        }
        *request_id = 0;
        if (query.empty()) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"search query is empty");
        }
        if (query.size() > terminal::kMaxSearchQueryUnits) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"search query is too long");
        }

        std::shared_ptr<SearchRequest> request;
        try {
            request = std::make_shared<SearchRequest>();
            request->query.assign(query.data(), query.size());
            request->match_offset = match_offset;
            request->match_case = match_case;
        } catch (...) {
            return Fail(error, SessionErrorCode::kAllocationFailure,
                        L"search request allocation failed");
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state == SessionState::kIdle) {
            return Fail(error, SessionErrorCode::kNotInitialized,
                        L"worker has not been started");
        }
        if (!AcceptsLocalView(status_.state)) {
            return Fail(error, SessionErrorCode::kStopped,
                        L"worker is stopping or stopped");
        }

        ++next_search_request_id_;
        if (next_search_request_id_ == 0) {
            ++next_search_request_id_;
        }
        request->request_id = next_search_request_id_;
        pending_search_ = std::move(request);
        // A newer query invalidates any result the UI has not consumed yet.
        search_result_.reset();
        search_failure_request_id_ = 0;
        search_notify_pending_ = false;
        *request_id = next_search_request_id_;
        cv_.notify_all();
        return true;
    }

    SearchResultPtr TakeSearchResult() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        SearchResultPtr result = std::move(search_result_);
        search_result_.reset();
        search_notify_pending_ = false;
        return result;
    }

    bool TakeSearchFailure(std::uint64_t* request_id) noexcept override {
        if (request_id == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (search_failure_request_id_ == 0) {
            return false;
        }
        *request_id = search_failure_request_id_;
        search_failure_request_id_ = 0;
        return true;
    }

    bool PostRemoteHistoryRequest(std::uint64_t* request_id,
                                  SessionError* error) override {
        ClearError(error);
        if (request_id == nullptr) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"remote history request id output is null");
        }
        *request_id = 0;

        std::lock_guard<std::mutex> lock(mutex_);
        switch (status_.state) {
            case SessionState::kIdle:
                return Fail(error, SessionErrorCode::kNotInitialized,
                            L"worker has not been started");
            case SessionState::kStarting:
            case SessionState::kReconnecting:
            case SessionState::kDisconnected:
                return Fail(error, SessionErrorCode::kBusy,
                            L"worker is not running");
            case SessionState::kStopping:
            case SessionState::kClosed:
            case SessionState::kFailed:
                return Fail(error, SessionErrorCode::kStopped,
                            L"worker is stopping or stopped");
            case SessionState::kRunning:
                break;
        }

        ++next_history_request_id_;
        if (next_history_request_id_ == 0) {
            ++next_history_request_id_;
        }
        pending_history_request_id_ = next_history_request_id_;
        // Latest-wins: a newer request discards any unconsumed older result.
        history_result_ = RemoteHistoryResult{};
        history_result_valid_ = false;
        history_notify_pending_ = false;
        *request_id = next_history_request_id_;
        cv_.notify_all();
        return true;
    }

    bool TakeRemoteHistoryResult(RemoteHistoryResult* out) noexcept override {
        if (out == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!history_result_valid_) {
            return false;
        }
        try {
            *out = std::move(history_result_);
        } catch (...) {
            history_result_valid_ = false;
            history_notify_pending_ = false;
            return false;
        }
        history_result_valid_ = false;
        history_notify_pending_ = false;
        return true;
    }

    bool PostCdDirectoryRequest(const CdDirectoryQuery& query,
                                std::uint64_t* request_id,
                                SessionError* error) override {
        ClearError(error);
        if (request_id == nullptr) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"cd directory request id output is null");
        }
        *request_id = 0;
        if (!IsValidCdDirectoryQuery(query)) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"cd directory query is invalid");
        }
        try {
            auto request = std::make_shared<PendingCdDirectoryRequest>();
            request->cache_key = CdDirectoryCacheKey(query);
            request->command = BuildCdDirectoryQueryCommand(query);
            if (request->cache_key.empty() || request->command.empty() ||
                request->command.size() > kMaxCdDirectoryCommandBytes) {
                return Fail(error, SessionErrorCode::kInvalidArgument,
                            L"cd directory query is too long");
            }
            request->due = CurrentCdTime() +
                           std::chrono::milliseconds(CdDebounceMs());

            std::lock_guard<std::mutex> lock(mutex_);
            switch (status_.state) {
                case SessionState::kIdle:
                    return Fail(error, SessionErrorCode::kNotInitialized,
                                L"worker has not been started");
                case SessionState::kStarting:
                case SessionState::kReconnecting:
                case SessionState::kDisconnected:
                    return Fail(error, SessionErrorCode::kBusy,
                                L"worker is not running");
                case SessionState::kStopping:
                case SessionState::kClosed:
                case SessionState::kFailed:
                    return Fail(error, SessionErrorCode::kStopped,
                                L"worker is stopping or stopped");
                case SessionState::kRunning:
                    break;
            }

            request->generation = cd_generation_;
            ++next_cd_directory_request_id_;
            if (next_cd_directory_request_id_ == 0) {
                ++next_cd_directory_request_id_;
            }
            request->request_id = next_cd_directory_request_id_;
            // Latest-wins: a newer request discards any unconsumed older result
            // and any older pending request that has not started executing.
            pending_cd_request_ = std::move(request);
            cd_result_ = CdDirectoryResult{};
            cd_result_valid_ = false;
            cd_notify_pending_ = false;
            *request_id = next_cd_directory_request_id_;
            cv_.notify_all();
            return true;
        } catch (...) {
            return Fail(error, SessionErrorCode::kAllocationFailure,
                        L"cd directory request allocation failed");
        }
    }

    bool TakeCdDirectoryResult(CdDirectoryResult* out) noexcept override {
        if (out == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!cd_result_valid_) {
            return false;
        }
        try {
            *out = std::move(cd_result_);
        } catch (...) {
            cd_result_valid_ = false;
            cd_notify_pending_ = false;
            return false;
        }
        cd_result_valid_ = false;
        cd_notify_pending_ = false;
        return true;
    }

    bool PostTmuxStateRequest(std::uint64_t* request_id,
                              SessionError* error) override {
        ClearError(error);
        if (request_id == nullptr) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"tmux state request id output is null");
        }
        *request_id = 0;

        std::lock_guard<std::mutex> lock(mutex_);
        switch (status_.state) {
            case SessionState::kIdle:
                return Fail(error, SessionErrorCode::kNotInitialized,
                            L"worker has not been started");
            case SessionState::kStarting:
            case SessionState::kReconnecting:
            case SessionState::kDisconnected:
                return Fail(error, SessionErrorCode::kBusy,
                            L"worker is not running");
            case SessionState::kStopping:
            case SessionState::kClosed:
            case SessionState::kFailed:
                return Fail(error, SessionErrorCode::kStopped,
                            L"worker is stopping or stopped");
            case SessionState::kRunning:
                break;
        }

        ++next_tmux_request_id_;
        if (next_tmux_request_id_ == 0) {
            ++next_tmux_request_id_;
        }
        pending_tmux_request_id_ = next_tmux_request_id_;
        // Latest-wins: a newer request discards any unconsumed older result.
        tmux_result_ = TmuxStateResult{};
        tmux_result_valid_ = false;
        tmux_notify_pending_ = false;
        *request_id = next_tmux_request_id_;
        cv_.notify_all();
        return true;
    }

    bool TakeTmuxStateResult(TmuxStateResult* out) noexcept override {
        if (out == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!tmux_result_valid_) {
            return false;
        }
        try {
            *out = std::move(tmux_result_);
        } catch (...) {
            tmux_result_valid_ = false;
            tmux_notify_pending_ = false;
            return false;
        }
        tmux_result_valid_ = false;
        tmux_notify_pending_ = false;
        return true;
    }

    bool TakeRevealResult(RevealResult* out) noexcept override {
        if (out == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!reveal_result_valid_) {
            return false;
        }
        try {
            *out = std::move(reveal_result_);
        } catch (...) {
            reveal_result_valid_ = false;
            return false;
        }
        reveal_result_valid_ = false;
        reveal_notify_pending_ = false;
        return true;
    }

    bool PostRevealLine(std::uint64_t line_id, unsigned margin_rows,
                        SessionError* error,
                        std::uint64_t* request_id) override {
        ClearError(error);
        if (request_id != nullptr) {
            *request_id = 0;
        }
        if (line_id == 0) {
            return Fail(error, SessionErrorCode::kInvalidArgument,
                        L"line id is invalid");
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state == SessionState::kIdle) {
            return Fail(error, SessionErrorCode::kNotInitialized,
                        L"worker has not been started");
        }
        if (!AcceptsLocalView(status_.state)) {
            return Fail(error, SessionErrorCode::kStopped,
                        L"worker is stopping or stopped");
        }
        if (line_bounds_valid_) {
            if (line_bounds_alt_) {
                return Fail(error, SessionErrorCode::kInvalidArgument,
                            L"line reveal is unavailable on the alternate screen");
            }
            if (line_id < retained_first_line_id_ ||
                line_id > retained_last_line_id_) {
                return Fail(error, SessionErrorCode::kInvalidArgument,
                            L"line is no longer retained");
            }
        }

        ++next_reveal_request_id_;
        if (next_reveal_request_id_ == 0) {
            ++next_reveal_request_id_;
        }
        reveal_request_id_ = next_reveal_request_id_;
        reveal_pending_ = true;
        reveal_line_id_ = line_id;
        reveal_margin_rows_ = margin_rows;
        // A newer request invalidates any result the UI has not consumed yet.
        reveal_result_valid_ = false;
        reveal_notify_pending_ = false;
        if (request_id != nullptr) {
            *request_id = reveal_request_id_;
        }
        cv_.notify_all();
        return true;
    }

    FrameSnapshotPtr TakeLatestFrame() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (frames_.empty()) {
            return nullptr;
        }
        FrameSnapshotPtr latest = frames_.back();
        frames_.clear();
        frame_notify_pending_ = false;
        cv_.notify_all();
        return latest;
    }

    bool bracketed_paste() const noexcept override {
        return bracketed_paste_.load(std::memory_order_acquire);
    }

    SessionStatus status() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return status_;
    }

private:
    enum class InitResult {
        kOk,
        kStopped,
        kFailed,
        kTerminalFailed,
    };

    enum class InitMode {
        kInitial,
        kReconnect,
    };

    enum class ReconnectResult {
        kOk,
        kStopped,
        kFailed,
        kTerminalFailed,
    };

    enum class RecoveryResult {
        kRecovered,
        kStopped,
        kFatal,
    };

    enum class PublishResult {
        kPublished,
        kFull,
        kThrottled,
        kFailed,
    };

    enum class PublishMode : std::uint8_t {
        kNormal,
        // Final close frame: the UI may be backgrounded, so it replaces the
        // newest pending frame without issuing kFrameReady.
        kFinal,
    };

    using PublishClock = std::chrono::steady_clock;

    enum class InputKind : std::uint8_t {
        kBytes = 0,
        kKey,
        kMouse,
    };

    struct InputCommand {
        InputKind kind = InputKind::kBytes;
        std::string bytes;
        terminal::KeyEvent key;
        terminal::MouseEvent mouse;
        std::size_t key_repeat = 1;
    };

    struct CopyRequest {
        terminal::TextRange range;
        std::string utf8;
        SessionErrorCode code = SessionErrorCode::kNone;
        const wchar_t* detail = L"";
        bool completed = false;
    };

    struct SearchRequest {
        std::uint64_t request_id = 0;
        std::wstring query;
        std::size_t match_offset = 0;
        bool match_case = false;
    };

    struct PendingCdDirectoryRequest {
        std::uint64_t request_id = 0;
        std::string cache_key;
        std::string command;
        std::chrono::steady_clock::time_point due{};
        std::uint64_t generation = 0;
    };

    struct CdDirectoryCacheEntry {
        std::string key;
        std::string raw;
        bool truncated = false;
        std::chrono::steady_clock::time_point stored_at{};
        std::uint64_t generation = 0;
        std::uint64_t last_used = 0;
    };

    void JoinThread() noexcept {
        if (!thread_.joinable()) {
            return;
        }
        // AUD-02: destroying the worker on its own thread would make join()
        // fail with resource_deadlock_would_occur. Catch that invariant in
        // Debug before attempting the join.
        assert(std::this_thread::get_id() != thread_.get_id());
        try {
            thread_.join();
        } catch (const std::system_error& error) {
            EmitWorkerJoinFailure(error.code().value());
            std::terminate();
        } catch (...) {
            EmitWorkerJoinFailure(0);
            std::terminate();
        }
    }

    void ClearObserver() noexcept {
        std::lock_guard<std::mutex> lock(observer_mutex_);
        observer_ = nullptr;
    }

    void CancelPendingCopyLocked() noexcept {
        if (!pending_copy_) {
            return;
        }
        if (!pending_copy_->completed) {
            pending_copy_->code = SessionErrorCode::kStopped;
            pending_copy_->detail = L"worker is stopping or stopped";
            pending_copy_->completed = true;
        }
        pending_copy_.reset();
    }

    bool Notify(SessionNotification notification) noexcept {
        std::lock_guard<std::mutex> lock(observer_mutex_);
        if (observer_ == nullptr) {
            return false;
        }
        return observer_->OnSessionNotification(notification);
    }

    bool StopRequested() {
        std::lock_guard<std::mutex> lock(mutex_);
        return stop_requested_;
    }

    void SetStartFailure(const SessionError& error) {
        bool emit_failure = false;
        bool emit_user_stop = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (status_.state == SessionState::kFailed) {
                return;
            }
            if (status_.state == SessionState::kClosed &&
                status_.end_reason != SessionEndReason::kNone &&
                status_.end_reason != SessionEndReason::kUserStop) {
                return;
            }
            if (status_.state == SessionState::kClosed ||
                status_.state == SessionState::kStopping) {
                status_.state = SessionState::kClosed;
                status_.end_reason = SessionEndReason::kUserStop;
                if (model_) {
                    model_.reset();
                }
                emit_user_stop = true;
            } else {
                status_.state = SessionState::kFailed;
                status_.error = error;
                status_.end_reason = StartFailureReason(error.code);
                if (model_) {
                    model_.reset();
                }
                emit_failure = true;
            }
        }
        bracketed_paste_.store(false, std::memory_order_release);
        if (emit_failure) {
            EmitSessionEnd(error, StartFailureReason(error.code));
        } else if (emit_user_stop) {
            EmitSessionEnd(SessionError{}, SessionEndReason::kUserStop);
        }
    }

    void SetStatusError(SessionErrorCode code, std::wstring detail) {
        std::lock_guard<std::mutex> lock(mutex_);
        // Do not carry SSH metadata from an earlier error into a non-SSH
        // terminal failure; each published error describes one failure only.
        status_.error.Clear();
        status_.error.code = code;
        status_.error.detail = std::move(detail);
    }

    std::unique_ptr<ssh::SshSession> CreateSshSessionInstance() noexcept {
        if (!ssh_factory_) {
            return nullptr;
        }
        try {
            return ssh_factory_();
        } catch (...) {
            return nullptr;
        }
    }

    void SetStatusError(const SessionError& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.error = error;
    }

    void MarkAuthCleared() noexcept {
        if (test_hooks_ == nullptr) {
            return;
        }
        const bool target_auth_cleared =
            config_.auth.password.empty() && config_.auth.passphrase.empty();
        bool jump_auth_cleared = true;
        bool proxies_cleared = true;
        for (const ssh::SshProxyConfig& proxy :
             config_.endpoint.proxy_chain.proxies) {
            proxies_cleared = proxies_cleared && proxy.password.empty();
        }
        for (const ssh::SshJumpHopConfig& jump : config_.jumps) {
            jump_auth_cleared =
                jump_auth_cleared && jump.auth.password.empty() &&
                jump.auth.passphrase.empty();
            for (const ssh::SshProxyConfig& proxy :
                 jump.endpoint.proxy_chain.proxies) {
                proxies_cleared =
                    proxies_cleared && proxy.password.empty();
            }
        }
        test_hooks_->auth_secrets_cleared.store(
            target_auth_cleared && jump_auth_cleared && proxies_cleared);
    }

    void ClearAuthSecrets() noexcept {
        {
            std::lock_guard<std::mutex> lock(connection_copy_mutex_);
            retained_connection_.ClearSecrets();
        }
        config_.ClearSecrets();
        MarkAuthCleared();
    }

    bool CopyConnectionConfig(ssh::SshSessionConfig* out) const noexcept override {
        if (out == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(connection_copy_mutex_);
        if (retained_connection_.endpoint.host.empty()) {
            return false;
        }
        return CopyConnectionFields(retained_connection_, out);
    }

    bool BridgeFailure(SessionError* failure) const {
        for (std::size_t i = jump_bridges_.size(); i-- > 0;) {
            const std::unique_ptr<ssh::LoopbackBridge>& bridge =
                jump_bridges_[i];
            if (bridge == nullptr || !bridge->finished() ||
                bridge->success()) {
                continue;
            }
            ssh::SshError bridge_error = bridge->error();
            if (bridge_error.ok()) {
                bridge_error.role = ssh::SshConnectionRole::kJump;
                bridge_error.stage = ssh::SshStage::kBridge;
                bridge_error.source = ssh::SshErrorSource::kInternal;
                bridge_error.code = ERROR_INVALID_STATE;
                bridge_error.detail =
                    L"jump bridge failed without a terminal error";
            }
            const std::size_t bridge_jump_count = jump_bridges_.size();
            if (bridge_jump_count > 1 && bridge_error.role == ssh::SshConnectionRole::kJump) {
                bridge_error.jump_index =
                    static_cast<std::uint8_t>(i + 1);
            }
            if (bridge_jump_count > 1) {
                bridge_error.jump_count =
                    static_cast<std::uint8_t>(bridge_jump_count);
            }
            *failure = SshSessionError(SessionErrorCode::kSshFailure,
                                       L"SSH jump bridge failed", bridge_error);
            return true;
        }
        return false;
    }

    bool UseBridgeFailure(SessionError* failure) const {
        SessionError bridge_failure;
        if (!BridgeFailure(&bridge_failure)) {
            return false;
        }
        if (failure != nullptr) {
            *failure = bridge_failure;
        }
        return true;
    }

    void WaitBridgesOnFailure() {
        std::size_t remaining_bridges = 0;
        for (const auto& bridge : jump_bridges_) {
            if (bridge != nullptr) {
                ++remaining_bridges;
            }
        }
        if (remaining_bridges == 0) {
            return;
        }
        const auto deadline =
            sutty::net::Clock::now() +
            std::chrono::milliseconds(detail::kBridgeFailureWaitBudgetMs);
        for (std::size_t i = jump_bridges_.size(); i-- > 0;) {
            if (jump_bridges_[i] == nullptr) {
                continue;
            }
            const unsigned slice_ms = detail::BridgeFailureWaitSliceMs(
                sutty::net::RemainingMilliseconds(deadline),
                remaining_bridges);
            --remaining_bridges;
            if (slice_ms == 0) {
                break;
            }
            ssh::SshError ignored;
            jump_bridges_[i]->WaitAndJoin(slice_ms, &ignored);
        }
    }

    void CloseJumpPath() noexcept {
        // ADR-013 and RC-04-2 lifetime order: release the target/session first
        // (caller), then for each jump from last to first stop the bridge that
        // carries downstream traffic before closing the jump tunnel it borrows.
        for (std::size_t i = jump_bridges_.size(); i-- > 0;) {
            if (jump_bridges_[i]) {
                jump_bridges_[i]->StopAndJoin();
            }
            if (i < jump_tunnels_.size() && jump_tunnels_[i]) {
                jump_tunnels_[i]->Close();
            }
        }
        for (std::size_t i = jump_tunnels_.size(); i-- > 0;) {
            if (i >= jump_bridges_.size() && jump_tunnels_[i]) {
                jump_tunnels_[i]->Close();
            }
        }
    }

    void ResetJumpPathObjects() noexcept {
        CloseJumpPath();
        jump_bridges_.clear();
        jump_tunnels_.clear();
    }

    void ClosePathForReconnect() noexcept {
        // Release the dead target first, then the bridge and jump objects. The
        // worker keeps config_ and model_ for the next attempt.
        if (ssh_) {
            ssh_->Close();
            ssh_.reset();
        }
        ResetJumpPathObjects();
    }

    void PrepareForRebuild() noexcept {
        bool notify_search = false;
        ClearedViewRequests cleared;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            input_queue_.clear();
            input_queue_bytes_ = 0;
            resize_pending_ = false;
            scroll_pending_ = false;
            scroll_target_ = 0;
            repaint_pending_ = false;
            presentation_full_pending_ = false;
            // A rebuilt model has a new line-id generation. In-flight search and
            // reveal results belong to the old model and must not be applied.
            cleared = ClearViewRequestsLocked(&notify_search);
            // P2-07c-2: leave pending_read/copy alone. A copy request is local
            // model work and remains valid while the transport is reconnecting.
        }
        cv_.notify_all();
        FailClearedViewRequests(cleared, notify_search);
    }

    bool EnterReconnecting(const SessionError& loss) {
        bool notify_search = false;
        ClearedViewRequests cleared;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_ || status_.state != SessionState::kRunning) {
                return false;
            }
            status_.state = SessionState::kReconnecting;
            status_.error = loss;
            status_.end_reason = SessionEndReason::kNone;
            status_.reconnect_attempt = 1;
            status_.reconnect_max_attempts = static_cast<std::uint8_t>(
                detail::kReconnectMaxAttempts);
            status_.reconnect_next_delay_ms = kReconnectDelaysMs[0];
            input_queue_.clear();
            input_queue_bytes_ = 0;
            resize_pending_ = false;
            scroll_pending_ = false;
            scroll_target_ = 0;
            repaint_pending_ = false;
            cleared = ClearViewRequestsLocked(&notify_search);
            // Leave pending_copy_ alone: local copy remains available after
            // the transport is lost. RequestStop still cancels it.
        }
        FailClearedViewRequests(cleared, notify_search);
        Notify(SessionNotification::kStateChanged);
        EmitReconnectEvent(diag::Event::kSessionReconnectStart, 1,
                           kReconnectDelaysMs[0]);
        // Release the dead sockets before the first backoff interval. The
        // retry still calls Initialize(kReconnect), which is idempotent when
        // ssh_/jump_tunnel_/loopback_bridge_ are already cleared.
        ClosePathForReconnect();
        return !StopRequested();
    }

    bool SetReconnectProgress(unsigned attempt, std::uint32_t delay_ms,
                              const SessionError& last_error) {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_ || status_.state != SessionState::kReconnecting) {
                return false;
            }
            status_.reconnect_attempt =
                static_cast<std::uint8_t>(attempt);
            status_.reconnect_max_attempts = static_cast<std::uint8_t>(
                detail::kReconnectMaxAttempts);
            status_.reconnect_next_delay_ms = delay_ms;
            status_.error = last_error;
            status_.end_reason = SessionEndReason::kNone;
            notify = true;
        }
        if (notify) {
            Notify(SessionNotification::kStateChanged);
        }
        return true;
    }

    bool BeginReconnectAttempt(unsigned attempt, const SessionError& last_error) {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_ || status_.state != SessionState::kReconnecting) {
                return false;
            }
            status_.reconnect_attempt =
                static_cast<std::uint8_t>(attempt);
            status_.reconnect_next_delay_ms = 0;
            status_.error = last_error;
            notify = true;
        }
        EmitReconnectEvent(diag::Event::kSessionReconnectAttempt, attempt);
        if (notify) {
            Notify(SessionNotification::kStateChanged);
        }
        return true;
    }

    bool EnterDisconnected(const SessionError& last_error) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_) {
                return false;
            }
            status_.state = SessionState::kDisconnected;
            status_.error = last_error;
            status_.end_reason = SessionEndReason::kNone;
            status_.reconnect_attempt = static_cast<std::uint8_t>(
                detail::kReconnectMaxAttempts);
            status_.reconnect_max_attempts = static_cast<std::uint8_t>(
                detail::kReconnectMaxAttempts);
            status_.reconnect_next_delay_ms = 0;
            input_queue_.clear();
            input_queue_bytes_ = 0;
            resize_pending_ = false;
            scroll_pending_ = false;
            scroll_target_ = 0;
            repaint_pending_ = false;
            pending_history_request_id_ = 0;
            history_result_ = RemoteHistoryResult{};
            history_result_valid_ = false;
            history_notify_pending_ = false;
            ClearCdPredictionLocked();
            ClearTmuxStateLocked();
        }
        EmitReconnectEvent(diag::Event::kSessionReconnectExhausted,
                           detail::kReconnectMaxAttempts);
        Notify(SessionNotification::kStateChanged);
        // Release the failed partial replacement path. The last frame stays in
        // ScreenModel and remains browseable/copyable in kDisconnected.
        ClosePathForReconnect();
        return true;
    }

    bool ShouldRetry(const SessionError& failure) const noexcept {
        switch (failure.code) {
        case SessionErrorCode::kSshFailure:
            // Host-key changes/rejections and invalid configuration are
            // terminal security/configuration failures, never retry fodder.
            return failure.ssh_stage != ssh::SshStage::kHostKeyUnknown &&
                   failure.ssh_stage != ssh::SshStage::kHostKeyChanged &&
                   failure.ssh_stage != ssh::SshStage::kConfig;
        case SessionErrorCode::kTerminalFailure:
        case SessionErrorCode::kAllocationFailure:
        case SessionErrorCode::kInvalidArgument:
        case SessionErrorCode::kNotInitialized:
        case SessionErrorCode::kCapacity:
            return false;
        case SessionErrorCode::kNone:
        case SessionErrorCode::kQueueFull:
        case SessionErrorCode::kBusy:
        case SessionErrorCode::kStopped:
            return false;
        }
        return false;
    }

    unsigned ReconnectWaitMs(std::uint32_t delay_ms) const noexcept {
        const unsigned scale = test_hooks_ != nullptr
                                   ? test_hooks_->reconnect_delay_scale.load(
                                         std::memory_order_relaxed)
                                   : 1;
        if (scale == 0) {
            return 0;
        }
        const std::uint64_t scaled =
            static_cast<std::uint64_t>(delay_ms) * scale;
        const std::uint64_t kMax =
            static_cast<std::uint64_t>(std::numeric_limits<unsigned>::max());
        return static_cast<unsigned>(std::min(scaled, kMax));
    }

    void ProcessLocalScroll() noexcept {
        SessionError ignored;
        // Scroll is a local view operation: during reconnect/disconnected it
        // only moves the retained ScreenModel and publishes a local frame.
        (void)ProcessScroll(&ignored);
    }

    void ProcessLocalView() {
        ProcessCopy();
        ProcessLocalScroll();
        ProcessSearch();
        SessionError ignored;
        (void)ProcessRevealLine(&ignored);
    }

    bool WaitForBackoff(unsigned attempt, std::uint32_t delay_ms) {
        if (test_hooks_ != nullptr && attempt >= 1 &&
            attempt <= detail::kReconnectMaxAttempts) {
            test_hooks_->reconnect_delays[attempt - 1].store(
                delay_ms, std::memory_order_relaxed);
        }

        const unsigned wait_ms = ReconnectWaitMs(delay_ms);
        if (wait_ms == 0) {
            ProcessLocalView();
            return !StopRequested();
        }
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(wait_ms);
        for (;;) {
            ProcessLocalView();
            if (StopRequested()) {
                return false;
            }
            {
                std::unique_lock<std::mutex> lock(mutex_);
                const bool woken = cv_.wait_until(lock, deadline, [this]() {
                    return stop_requested_ || pending_search_ ||
                           reveal_pending_ || pending_copy_ ||
                           scroll_pending_;
                });
                if (woken && stop_requested_) {
                    return false;
                }
                if (woken) {
                    continue;
                }
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return !StopRequested();
            }
        }
    }

    bool BeginManualReconnectAttempt() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_ ||
                status_.state != SessionState::kDisconnected ||
                !manual_reconnect_requested_) {
                return false;
            }
            manual_reconnect_requested_ = false;
            status_.state = SessionState::kReconnecting;
            status_.reconnect_attempt = 1;
            status_.reconnect_max_attempts = static_cast<std::uint8_t>(
                detail::kReconnectMaxAttempts);
            // Manual retry is immediate; the first attempt must not wait 1s.
            status_.reconnect_next_delay_ms = 0;
            status_.end_reason = SessionEndReason::kNone;
            input_queue_.clear();
            input_queue_bytes_ = 0;
            resize_pending_ = false;
            scroll_pending_ = false;
            scroll_target_ = 0;
            repaint_pending_ = false;
            // Keep status_.error: the UI continues to show the structured
            // reason that exhausted the previous budget until a new failure.
        }
        Notify(SessionNotification::kStateChanged);
        return !StopRequested();
    }

    bool WaitInDisconnected(bool* manual_requested) {
        *manual_requested = false;
        for (;;) {
            ProcessLocalView();
            if (StopRequested()) {
                return false;
            }
            std::unique_lock<std::mutex> lock(mutex_);
            if (manual_reconnect_requested_) {
                *manual_requested = true;
                return true;
            }
            const bool wake = cv_.wait_for(
                lock, std::chrono::milliseconds(kIdleWaitMs),
                [this]() {
                    return stop_requested_ || manual_reconnect_requested_ ||
                           pending_search_ || reveal_pending_ ||
                           pending_copy_ || scroll_pending_;
                });
            if (stop_requested_) {
                return false;
            }
            if (wake && manual_reconnect_requested_) {
                *manual_requested = true;
                return true;
            }
        }
    }

    InitResult Initialize(InitMode mode, SessionError* error) {
        std::size_t total_proxy_hops =
            config_.endpoint.proxy_chain.proxies.size();
        for (const ssh::SshJumpHopConfig& jump : config_.jumps) {
            total_proxy_hops += jump.endpoint.proxy_chain.proxies.size();
        }
        if (config_.jumps.size() > ssh::kMaxSshJumpHops ||
            total_proxy_hops > ssh::kMaxSshProxyHops) {
            ssh::SshError unsupported;
            unsupported.stage = ssh::SshStage::kConfig;
            unsupported.source = ssh::SshErrorSource::kConfig;
            unsupported.code = ERROR_INVALID_PARAMETER;
            unsupported.detail =
                L"connection chain exceeds RC-04 hop limits";
            *error = SshSessionError(SessionErrorCode::kSshFailure,
                                     L"SSH configuration unsupported",
                                     unsupported);
            return InitResult::kFailed;
        }

        // AUD-90: check stop_requested_ and re-arm connect_cancel_ under the
        // same mutex that RequestStop() uses to set both. Otherwise a stop
        // arriving between an unlocked check and the store would be undone.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_) {
                return InitResult::kStopped;
            }
            connect_cancel_.store(false, std::memory_order_relaxed);
        }
        // RC-04-3: every jump endpoint shares the worker cancel flag so a stop
        // during jump dial/handshake cancels the current and pending nodes.
        for (ssh::SshJumpHopConfig& jump : config_.jumps) {
            jump.endpoint.connect_cancel = &connect_cancel_;
        }

        if (mode == InitMode::kReconnect) {
            // Rebuild order mirrors CloseJumpPath: target first, then bridges
            // and jumps from last to first. The old ScreenModel and config
            // remain owner state.
            if (ssh_) {
                ssh_->Close();
                ssh_.reset();
            }
            ResetJumpPathObjects();
            PrepareForRebuild();
            ssh_ = CreateSshSessionInstance();
            if (!ssh_) {
                *error = SessionError{SessionErrorCode::kAllocationFailure,
                                      L"SSH session allocation failed"};
                return InitResult::kFailed;
            }
        }
        if (!ssh_) {
            *error = SessionError{SessionErrorCode::kNotInitialized,
                                  L"SSH session is not available"};
            return InitResult::kFailed;
        }

        ssh::SshError ssh_error;
        ssh::SshEndpointConfig target_endpoint = config_.endpoint;
        target_endpoint.connect_cancel = &connect_cancel_;
        ssh::SshTerminalConfig target_terminal = config_.terminal;
        if (mode == InitMode::kReconnect && model_) {
            target_terminal.columns = model_->cols();
            target_terminal.rows = model_->rows();
        }

        // Dial one node through the previous authenticated jump (if any) and
        // that node's ingress proxy chain. The bridge owns the direct-tcpip leg
        // until the node session takes over its loopback socket.
        auto dial_node_via_prev =
            [this](std::size_t prev_jump_index,
                   std::size_t jump_count,
                   std::uint8_t node_jump_index,
                   const ssh::SshEndpointConfig& node_endpoint,
                   ssh::SshConnectionRole role,
                   sutty::net::UniqueSocket* out_socket,
                   sutty::net::Clock::time_point* out_deadline,
                   ssh::SshError* dial_error) -> bool {
            const bool has_proxy =
                !node_endpoint.proxy_chain.proxies.empty();
            const std::uint8_t prev_hop =
                static_cast<std::uint8_t>(prev_jump_index + 1);
            const std::uint8_t total_hops =
                static_cast<std::uint8_t>(jump_count);
            ssh::ChainBaseConnect base =
                [this, prev_jump_index, has_proxy, prev_hop,
                 total_hops](
                    const std::wstring& host, std::uint16_t port,
                    sutty::net::Clock::time_point deadline,
                    sutty::net::UniqueSocket* socket,
                    ssh::SshError* base_error) -> bool {
                std::unique_ptr<ssh::LoopbackBridge>& bridge =
                    jump_bridges_[prev_jump_index];
                if (bridge) {
                    bridge->StopAndJoin();
                    bridge.reset();
                }
                try {
                    bridge = std::make_unique<ssh::LoopbackBridge>();
                } catch (...) {
                    if (base_error != nullptr) {
                        base_error->Clear();
                        base_error->role = ssh::SshConnectionRole::kJump;
                        base_error->jump_index = prev_hop;
                        base_error->jump_count = total_hops;
                        base_error->stage = ssh::SshStage::kConfig;
                        base_error->source = ssh::SshErrorSource::kInternal;
                        base_error->code = ERROR_NOT_ENOUGH_MEMORY;
                        base_error->detail =
                            L"jump bridge allocation failed";
                    }
                    return false;
                }
                if (!bridge->Start(*jump_tunnels_[prev_jump_index], host,
                                   port, base_error)) {
                    ApplySshNodeLocation(base_error,
                                         ssh::SshConnectionRole::kJump,
                                         prev_hop, total_hops);
                    bridge.reset();
                    return false;
                }
                const std::uint16_t local_port = bridge->local_port();
                if (local_port == 0) {
                    if (base_error != nullptr) {
                        base_error->Clear();
                        base_error->role = ssh::SshConnectionRole::kJump;
                        base_error->jump_index = prev_hop;
                        base_error->jump_count = total_hops;
                        base_error->stage = ssh::SshStage::kBridge;
                        base_error->source = ssh::SshErrorSource::kInternal;
                        base_error->code = ERROR_INVALID_STATE;
                        base_error->detail =
                            L"jump bridge did not publish a port";
                    }
                    bridge.reset();
                    return false;
                }
                if (!ssh::ConnectChainBaseTcp(L"127.0.0.1", local_port,
                                              deadline, &connect_cancel_,
                                              has_proxy, socket,
                                              base_error)) {
                    ApplySshNodeLocation(base_error,
                                         ssh::SshConnectionRole::kJump,
                                         prev_hop, total_hops);
                    ssh::SshError ignored;
                    bridge->WaitAndJoin(500, &ignored);
                    if (bridge && bridge->finished() && !bridge->success()) {
                        ssh::SshError bridge_error = bridge->error();
                        if (base_error != nullptr && !bridge_error.ok()) {
                            ApplySshNodeLocation(
                                &bridge_error,
                                ssh::SshConnectionRole::kJump,
                                prev_hop, total_hops);
                            *base_error = std::move(bridge_error);
                        }
                    }
                    return false;
                }
                return true;
            };

            const sutty::net::Clock::time_point deadline =
                sutty::net::Clock::now() +
                std::chrono::milliseconds(node_endpoint.connect_timeout_ms);
            const std::wstring& node_host = node_endpoint.dial_host.empty()
                                                ? node_endpoint.host
                                                : node_endpoint.dial_host;
            const std::uint16_t node_port =
                node_endpoint.dial_port == 0 ? node_endpoint.port
                                             : node_endpoint.dial_port;
            if (!ssh::DialThroughProxyChain(
                    node_endpoint.proxy_chain, node_host, node_port, deadline,
                    base, role, out_socket, dial_error, node_jump_index,
                    total_hops)) {
                return false;
            }
            if (out_deadline != nullptr) {
                *out_deadline = deadline;
            }
            return true;
        };

        const std::size_t jump_count = config_.jumps.size();
        jump_tunnels_.clear();
        jump_bridges_.clear();
        jump_tunnels_.resize(jump_count);
        jump_bridges_.resize(jump_count);

        if (jump_count > 0) {
            try {
                jump_tunnels_[0] = std::make_unique<ssh::SshJumpTunnel>();
            } catch (...) {
                *error = SessionError{SessionErrorCode::kAllocationFailure,
                                      L"jump path allocation failed"};
                return InitResult::kFailed;
            }
            if (!jump_tunnels_[0]->Open(config_.jumps[0], &ssh_error)) {
                if (StopRequested()) {
                    return InitResult::kStopped;
                }
                ApplySshNodeLocation(&ssh_error,
                                     ssh::SshConnectionRole::kJump, 1,
                                     static_cast<std::uint8_t>(jump_count));
                *error = SshSessionError(SessionErrorCode::kSshFailure,
                                         L"SSH jump connect failed", ssh_error);
                return InitResult::kFailed;
            }
            // P2-07c-1: jump credentials stay in the worker-owned config so a
            // later reconnect can reopen the same jump hosts. Finish clears
            // them.
            if (StopRequested()) {
                return InitResult::kStopped;
            }

            for (std::size_t i = 1; i < jump_count; ++i) {
                try {
                    jump_tunnels_[i] =
                        std::make_unique<ssh::SshJumpTunnel>();
                } catch (...) {
                    *error = SessionError{
                        SessionErrorCode::kAllocationFailure,
                        L"jump path allocation failed"};
                    return InitResult::kFailed;
                }
                sutty::net::UniqueSocket socket;
                sutty::net::Clock::time_point deadline{};
                if (!dial_node_via_prev(i - 1, jump_count,
                                        static_cast<std::uint8_t>(i + 1),
                                        config_.jumps[i].endpoint,
                                        ssh::SshConnectionRole::kJump,
                                        &socket, &deadline, &ssh_error)) {
                    if (StopRequested()) {
                        return InitResult::kStopped;
                    }
                    if (ssh_error.jump_count == 0) {
                        ApplySshNodeLocation(
                            &ssh_error, ssh::SshConnectionRole::kJump,
                            static_cast<std::uint8_t>(i + 1),
                            static_cast<std::uint8_t>(jump_count));
                    }
                    WaitBridgesOnFailure();
                    if (!UseBridgeFailure(error)) {
                        *error = SshSessionError(SessionErrorCode::kSshFailure,
                                                 L"SSH jump connect failed",
                                                 ssh_error);
                    }
                    return InitResult::kFailed;
                }
                if (StopRequested()) {
                    return InitResult::kStopped;
                }
                const int remaining =
                    sutty::net::RemainingMilliseconds(deadline);
                if (!jump_tunnels_[i]->OpenWithSocket(
                        config_.jumps[i], std::move(socket), remaining,
                        &ssh_error)) {
                    if (StopRequested()) {
                        return InitResult::kStopped;
                    }
                    ApplySshNodeLocation(
                        &ssh_error, ssh::SshConnectionRole::kJump,
                        static_cast<std::uint8_t>(i + 1),
                        static_cast<std::uint8_t>(jump_count));
                    WaitBridgesOnFailure();
                    if (!UseBridgeFailure(error)) {
                        *error = SshSessionError(SessionErrorCode::kSshFailure,
                                                 L"SSH jump connect failed",
                                                 ssh_error);
                    }
                    return InitResult::kFailed;
                }
                if (StopRequested()) {
                    return InitResult::kStopped;
                }
            }
        }

        if (jump_count == 0) {
            if (!ssh_->Connect(target_endpoint, target_terminal,
                               &ssh_error)) {
                if (StopRequested()) {
                    return InitResult::kStopped;
                }
                ApplySshNodeLocation(&ssh_error,
                                     ssh::SshConnectionRole::kTarget, 0,
                                     static_cast<std::uint8_t>(jump_count));
                *error = SshSessionError(SessionErrorCode::kSshFailure,
                                         L"SSH connect failed", ssh_error);
                return InitResult::kFailed;
            }
        } else {
            sutty::net::UniqueSocket socket;
            sutty::net::Clock::time_point deadline{};
            if (!dial_node_via_prev(jump_count - 1, jump_count, 0,
                                    target_endpoint,
                                    ssh::SshConnectionRole::kTarget, &socket,
                                    &deadline, &ssh_error)) {
                if (StopRequested()) {
                    return InitResult::kStopped;
                }
                // The bridge failure is asynchronous: if the target never
                // reached the local listener because a jump channel died,
                // surface that error instead of a misleading localhost text.
                WaitBridgesOnFailure();
                if (!UseBridgeFailure(error)) {
                    *error = SshSessionError(SessionErrorCode::kSshFailure,
                                             L"SSH connect failed", ssh_error);
                }
                return InitResult::kFailed;
            }
            const int remaining =
                sutty::net::RemainingMilliseconds(deadline);
            if (!ssh_->ConnectWithSocket(
                    target_endpoint, target_terminal, std::move(socket),
                    remaining, &ssh_error)) {
                if (StopRequested()) {
                    return InitResult::kStopped;
                }
                ApplySshNodeLocation(&ssh_error,
                                     ssh::SshConnectionRole::kTarget, 0,
                                     static_cast<std::uint8_t>(jump_count));
                WaitBridgesOnFailure();
                if (!UseBridgeFailure(error)) {
                    *error = SshSessionError(SessionErrorCode::kSshFailure,
                                             L"SSH connect failed", ssh_error);
                }
                return InitResult::kFailed;
            }
        }
        if (StopRequested()) {
            return InitResult::kStopped;
        }

        const bool authenticated =
            ssh_->Authenticate(config_.auth, &ssh_error);
        if (!authenticated) {
            if (StopRequested()) {
                return InitResult::kStopped;
            }
            ApplySshNodeLocation(&ssh_error, ssh::SshConnectionRole::kTarget,
                                 0, static_cast<std::uint8_t>(jump_count));
            if (!UseBridgeFailure(error)) {
                *error = SshSessionError(SessionErrorCode::kSshFailure,
                                         L"SSH authentication failed", ssh_error);
            }
            return InitResult::kFailed;
        }
        // P2-07c-1: credentials remain available for an in-place reconnect.
        // The worker-owned config is cleared only on Finish (stop/close).
        if (StopRequested()) {
            return InitResult::kStopped;
        }

        if (!ssh_->OpenShell(&ssh_error)) {
            if (StopRequested()) {
                return InitResult::kStopped;
            }
            ApplySshNodeLocation(&ssh_error, ssh::SshConnectionRole::kTarget,
                                 0, static_cast<std::uint8_t>(jump_count));
            if (!UseBridgeFailure(error)) {
                *error = SshSessionError(SessionErrorCode::kSshFailure,
                                         L"SSH shell open failed", ssh_error);
            }
            return InitResult::kFailed;
        }

        if (mode == InitMode::kReconnect) {
            if (!model_) {
                *error = SessionError{SessionErrorCode::kNotInitialized,
                                      L"terminal model is not available"};
                return InitResult::kFailed;
            }
            // Reapply the grid that survived the disconnect. Connect/OpenShell
            // already receives the current dimensions; this explicit resize
            // freezes the remote pty state before the screen is cleared.
            if (!ssh_->Resize(target_terminal.columns, target_terminal.rows,
                              &ssh_error)) {
                ApplySshNodeLocation(&ssh_error,
                                     ssh::SshConnectionRole::kTarget, 0,
                                     static_cast<std::uint8_t>(jump_count));
                if (!UseBridgeFailure(error)) {
                    *error = SshSessionError(SessionErrorCode::kSshFailure,
                                             L"SSH resize failed", ssh_error);
                }
                return InitResult::kFailed;
            }
            terminal::TerminalError terminal_error;
            if (test_hooks_ != nullptr &&
                test_hooks_->fail_terminal_reset.exchange(
                    false, std::memory_order_acq_rel)) {
                terminal_error.code =
                    terminal::TerminalErrorCode::kAllocationFailure;
                terminal_error.detail = L"terminal reset failed";
                *error = TerminalSessionError(terminal_error);
                return InitResult::kTerminalFailed;
            }
            if (!model_->Reset(&terminal_error)) {
                *error = TerminalSessionError(terminal_error);
                return InitResult::kTerminalFailed;
            }
            bracketed_paste_.store(model_->bracketed_paste(),
                                   std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                status_.current_directory.clear();
                ClearCdPredictionLocked();
            }
            view_top_offset_ = 0;
            last_scrollback_pushes_ =
                model_->scrollback_stats().total_pushes;
            config_.terminal = target_terminal;
        }
        return InitResult::kOk;
    }

    bool CanPublish() {
        std::lock_guard<std::mutex> lock(mutex_);
        return frames_.size() < kMaxPendingFrames;
    }

    bool PresentationActive() {
        std::lock_guard<std::mutex> lock(mutex_);
        return presentation_active_;
    }

    // A background worker keeps polling and feeding the model even when its
    // mailbox is full; only presentation publications are capped.
    bool CanReadTransport() {
        std::lock_guard<std::mutex> lock(mutex_);
        return !presentation_active_ ||
               frames_.size() < kMaxPendingFrames;
    }

    bool PublishThrottled() const noexcept {
        const unsigned interval_ms =
            test_hooks_ != nullptr
                ? test_hooks_->publish_interval_ms.load(
                      std::memory_order_relaxed)
                : kPublishIntervalMs;
        if (interval_ms == 0 ||
            last_publish_time_ == PublishClock::time_point{}) {
            return false;
        }
        return PublishClock::now() - last_publish_time_ <
               std::chrono::milliseconds(interval_ms);
    }

    // Keeps a scrolled primary view anchored when new history rows are pushed.
    // The first publication after a scroll request resets the push watermark,
    // so only output that arrives after that request moves the view.
    void UpdateScrollOffset(terminal::ScrollbackStats stats) {
        if (!model_) {
            return;
        }

        const bool alt = model_->alt_screen();
        const int max_offset = alt ? 0 : ScrollMaxOffset(stats);
        if (alt) {
            view_top_offset_ = 0;
        } else if (view_top_offset_ > 0 &&
                   stats.total_pushes > last_scrollback_pushes_) {
            const std::uint64_t delta =
                stats.total_pushes - last_scrollback_pushes_;
            const std::uint64_t capped_delta =
                std::min(delta, static_cast<std::uint64_t>(max_offset));
            const std::uint64_t requested =
                static_cast<std::uint64_t>(view_top_offset_) + capped_delta;
            view_top_offset_ = static_cast<int>(
                std::min(requested, static_cast<std::uint64_t>(max_offset)));
        }

        view_top_offset_ =
            std::max(0, std::min(view_top_offset_, max_offset));
        last_scrollback_pushes_ = stats.total_pushes;
    }

    void UpdateRetainedBounds(const terminal::ScreenSnapshot& screen) {
        bool valid = false;
        bool alt = screen.alt_screen;
        std::uint64_t first = 0;
        std::uint64_t last = 0;
        if (!alt && model_ != nullptr && screen.rows > 0) {
            const std::uint64_t live_first = model_->first_live_line_id();
            if (live_first != 0) {
                first = model_->oldest_history_line_id();
                if (first == 0) {
                    first = live_first;
                }
                last = live_first +
                       static_cast<std::uint64_t>(screen.rows) - 1;
                valid = first <= last;
            }
        }
        if (alt) {
            valid = true;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        line_bounds_valid_ = valid;
        line_bounds_alt_ = alt;
        retained_first_line_id_ = first;
        retained_last_line_id_ = last;
    }

    PublishResult PublishFrame(bool full_repaint, bool force,
                               SessionError* error,
                               bool replace_if_full = false,
                               PublishMode mode = PublishMode::kNormal) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (mode == PublishMode::kNormal &&
                (!presentation_active_ || stop_requested_)) {
                // Inactive workers still parse all transport bytes; only the
                // UI snapshot is deferred until the next activation.
                repaint_pending_ = true;
                return PublishResult::kThrottled;
            }
        }
        if (!force && PublishThrottled()) {
            return PublishResult::kThrottled;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (frames_.size() >= kMaxPendingFrames && !replace_if_full) {
                return PublishResult::kFull;
            }
        }

        const terminal::ScrollbackStats scroll_stats =
            model_ ? model_->scrollback_stats() : terminal::ScrollbackStats{};
        UpdateScrollOffset(scroll_stats);
        const bool alt_screen = model_ && model_->alt_screen();
        const int scroll_max_offset =
            alt_screen ? 0 : ScrollMaxOffset(scroll_stats);

        terminal::ScreenSnapshot screen;
        terminal::TerminalError terminal_error;
        bool snapshot_ok = false;
        if (model_) {
            if (view_top_offset_ > 0) {
                snapshot_ok = model_->SnapshotAt(view_top_offset_, &screen,
                                                 &terminal_error);
            } else {
                snapshot_ok = model_->Snapshot(&screen, &terminal_error);
            }
        }
        if (!snapshot_ok) {
            SetStatusError(SessionErrorCode::kTerminalFailure,
                           TerminalFailureDetail(terminal_error));
            *error = TerminalSessionError(terminal_error);
            return PublishResult::kFailed;
        }
        view_top_offset_ = screen.scroll_offset;
        UpdateRetainedBounds(screen);

        terminal::ScreenDamage damage;
        if (!model_->TakeDamage(&damage, &terminal_error)) {
            SetStatusError(SessionErrorCode::kTerminalFailure,
                           TerminalFailureDetail(terminal_error));
            *error = TerminalSessionError(terminal_error);
            return PublishResult::kFailed;
        }

        std::shared_ptr<FrameSnapshot> frame;
        try {
            frame = std::make_shared<FrameSnapshot>();
        } catch (...) {
            *error = SessionError{SessionErrorCode::kAllocationFailure,
                                  L"frame snapshot allocation failed"};
            return PublishResult::kFailed;
        }
        frame->screen = std::move(screen);
        frame->damage = std::move(damage);
        frame->full_repaint = full_repaint || frame->damage.full;
        frame->scroll_max_offset = scroll_max_offset;

        const FrameSnapshotPtr published = frame;
        bool notify_frame = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // Presentation may have been switched off while the snapshot was
            // being built. Suppress the normal publication entirely; the
            // final close path is allowed to retain one frame for a later
            // read-only switch.
            if (mode == PublishMode::kNormal &&
                (!presentation_active_ || stop_requested_)) {
                repaint_pending_ = true;
                return PublishResult::kThrottled;
            }
            if (frames_.size() >= kMaxPendingFrames) {
                if (!replace_if_full) {
                    return PublishResult::kFull;
                }
                // The final snapshot supersedes the newest unconsumed frame.
                // TakeLatestFrame() returns the back of the queue, so the
                // older pending frame does not need to be dropped.
                frames_.back() = published;
            } else {
                try {
                    frames_.push_back(published);
                } catch (...) {
                    *error = SessionError{SessionErrorCode::kAllocationFailure,
                                          L"frame mailbox allocation failed"};
                    return PublishResult::kFailed;
                }
            }
            frame->generation = ++status_.generation;
            if (presentation_active_) {
                notify_frame = !frame_notify_pending_;
                frame_notify_pending_ = true;
            }
            last_publish_time_ = PublishClock::now();
            cv_.notify_all();
        }

        if (test_hooks_ != nullptr) {
            test_hooks_->published_frames.fetch_add(1,
                                                     std::memory_order_relaxed);
        }
        if (notify_frame && PresentationActive() &&
            !Notify(SessionNotification::kFrameReady)) {
            std::lock_guard<std::mutex> lock(mutex_);
            frame_notify_pending_ = false;
        }
        return PublishResult::kPublished;
    }

    bool ProcessResize(SessionError* error) {
        unsigned columns = 0;
        unsigned rows = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!resize_pending_) {
                return true;
            }
            resize_pending_ = false;
            columns = resize_columns_;
            rows = resize_rows_;
        }

        terminal::TerminalError terminal_error;
        const auto fail_model_resize = [&]() {
            // F-06: a local ScreenModel resize failure leaves the worker on the
            // old grid. Continuing would let the UI keep a new grid/gate while
            // every subsequent old-size frame is rejected. End the session
            // explicitly instead; the UI surfaces kTerminalFailed rather than
            // freezing on a silently mismatched grid.
            const SessionError failure = TerminalSessionError(terminal_error);
            SetStatusError(failure);
            if (error != nullptr) {
                *error = failure;
            }
            return false;
        };
        if (test_hooks_ != nullptr &&
            test_hooks_->fail_terminal_resize.load(
                std::memory_order_relaxed)) {
            terminal_error.code =
                terminal::TerminalErrorCode::kAllocationFailure;
            terminal_error.detail = L"test-forced terminal resize failure";
            return fail_model_resize();
        }
        if (!model_->Resize(rows, columns, &terminal_error)) {
            return fail_model_resize();
        }
        // P2-07c-1: the worker-owned config follows the live grid so a rebuild
        // opens the remote pty at the size the user is actually viewing.
        config_.terminal.columns = columns;
        config_.terminal.rows = rows;
        // Resize may push/pop history. Treat that structural change as a new
        // baseline; PublishFrame will clamp the current offset rather than
        // applying the resize's own push count as output compensation.
        last_scrollback_pushes_ = model_->scrollback_stats().total_pushes;

        ssh::SshError ssh_error;
        const bool remote_ok = ssh_->Resize(columns, rows, &ssh_error);
        if (!remote_ok) {
            const SessionError ssh_failure = SshSessionError(
                SessionErrorCode::kSshFailure, L"SSH resize failed", ssh_error);
            SessionError bridge_failure;
            if (BridgeFailure(&bridge_failure)) {
                SetStatusError(bridge_failure);
                *error = bridge_failure;
                return false;
            }
            SetStatusError(ssh_failure);
            if (ssh_->state() == ssh::SshSessionState::kFailed) {
                *error = ssh_failure;
                return false;
            }
        }

        if (!PresentationActive()) {
            // Model and remote pty follow the resize; the visible snapshot is
            // deferred until the tab becomes active again.
            repaint_pending_ = true;
            return true;
        }
        if (!CanPublish()) {
            repaint_pending_ = true;
            return true;
        }
        const PublishResult publish =
            PublishFrame(true, true, error);
        if (publish == PublishResult::kFailed) {
            return false;
        }
        if (publish == PublishResult::kPublished) {
            repaint_pending_ = false;
        } else if (publish == PublishResult::kFull ||
                   publish == PublishResult::kThrottled) {
            repaint_pending_ = true;
        }
        return true;
    }

    bool ProcessScroll(SessionError* error) {
        int target = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!scroll_pending_) {
                return true;
            }
            scroll_pending_ = false;
            target = scroll_target_;
        }

        if (!model_) {
            return true;
        }

        const terminal::ScrollbackStats stats = model_->scrollback_stats();
        const int max_offset =
            model_->alt_screen() ? 0 : ScrollMaxOffset(stats);
        view_top_offset_ = std::max(0, std::min(target, max_offset));
        last_scrollback_pushes_ = stats.total_pushes;

        if (!PresentationActive()) {
            // Keep the requested view position; activation publishes the full
            // frame at that offset.
            repaint_pending_ = true;
            return true;
        }
        if (!CanPublish()) {
            repaint_pending_ = true;
            return true;
        }
        const PublishResult publish = PublishFrame(true, true, error);
        if (publish == PublishResult::kFailed) {
            return false;
        }
        if (publish == PublishResult::kPublished) {
            repaint_pending_ = false;
        } else if (publish == PublishResult::kFull ||
                   publish == PublishResult::kThrottled) {
            repaint_pending_ = true;
        }
        return true;
    }

    bool ProcessPresentationRepaint(SessionError* error) {
        bool request = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!presentation_full_pending_) {
                return true;
            }
            presentation_full_pending_ = false;
            request = presentation_active_ && !stop_requested_ &&
                      !IsTerminal(status_.state);
        }
        if (!request) {
            return true;
        }

        // Activation must replace even the newest unconsumed background
        // frame: the UI has missed every model change since it left.
        const PublishResult publish =
            PublishFrame(true, true, error, true);
        if (publish == PublishResult::kFailed) {
            return false;
        }
        if (publish == PublishResult::kPublished) {
            repaint_pending_ = false;
        } else if (publish == PublishResult::kFull ||
                   publish == PublishResult::kThrottled) {
            repaint_pending_ = true;
        }
        return true;
    }

    struct ClearedViewRequests {
        std::uint64_t reveal_id = 0;
        std::uint64_t reveal_line_id = 0;
        std::uint64_t history_id = 0;
    };

    bool ClaimSearchNotificationLocked() noexcept {
        if (!presentation_active_ || stop_requested_ ||
            IsTerminal(status_.state) || search_notify_pending_) {
            return false;
        }
        search_notify_pending_ = true;
        return true;
    }

    void DeliverSearchNotification(bool notify) noexcept {
        if (!notify) {
            return;
        }
        if (!Notify(SessionNotification::kSearchReady)) {
            std::lock_guard<std::mutex> lock(mutex_);
            search_notify_pending_ = false;
        }
    }

    ClearedViewRequests ClearViewRequestsLocked(bool* notify_search) noexcept {
        ClearedViewRequests cleared;
        if (notify_search != nullptr) {
            *notify_search = false;
        }
        std::uint64_t stale_search_id = 0;
        if (pending_search_) {
            stale_search_id = pending_search_->request_id;
        } else if (search_result_) {
            stale_search_id = search_result_->request_id;
        }
        pending_search_.reset();
        search_result_.reset();
        if (stale_search_id != 0) {
            search_failure_request_id_ = stale_search_id;
            if (notify_search != nullptr) {
                *notify_search = ClaimSearchNotificationLocked();
            }
        }
        if (reveal_pending_) {
            cleared.reveal_id = reveal_request_id_;
            cleared.reveal_line_id = reveal_line_id_;
        } else if (reveal_result_valid_) {
            cleared.reveal_id = reveal_result_.request_id;
            cleared.reveal_line_id = reveal_result_.line_id;
        }
        reveal_pending_ = false;
        reveal_request_id_ = 0;
        reveal_line_id_ = 0;
        reveal_margin_rows_ = 0;
        reveal_result_valid_ = false;
        reveal_notify_pending_ = false;
        if (pending_history_request_id_ != 0) {
            cleared.history_id = pending_history_request_id_;
        } else if (history_result_valid_) {
            cleared.history_id = history_result_.request_id;
        }
        pending_history_request_id_ = 0;
        history_result_ = RemoteHistoryResult{};
        history_result_valid_ = false;
        history_notify_pending_ = false;
        ClearCdPredictionLocked();
        ClearTmuxStateLocked();
        return cleared;
    }

    void FailClearedViewRequests(const ClearedViewRequests& cleared,
                                 bool notify_search) noexcept {
        DeliverSearchNotification(notify_search);
        if (cleared.history_id != 0) {
            try {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (stop_requested_ || IsTerminal(status_.state)) {
                        return;
                    }
                }
                RemoteHistoryResult failure;
                failure.request_id = cleared.history_id;
                failure.ok = false;
                failure.error.code = SessionErrorCode::kBusy;
                failure.error.detail =
                    L"connection state changed during remote history query";
                PublishHistoryResult(std::move(failure), false);
            } catch (...) {
            }
        }
        if (cleared.reveal_id == 0) {
            return;
        }
        try {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stop_requested_ || IsTerminal(status_.state)) {
                    return;
                }
            }
            SessionError failure{SessionErrorCode::kInvalidArgument,
                                 L"line is no longer retained"};
            PublishRevealResult(cleared.reveal_id, cleared.reveal_line_id,
                                false, 0, std::move(failure));
        } catch (...) {
        }
    }

    void ProcessCopy() {
        std::shared_ptr<CopyRequest> request;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!pending_copy_) {
                return;
            }
            request = pending_copy_;
        }

        std::string text;
        terminal::TerminalError terminal_error;
        bool copied = false;
        if (model_) {
            try {
                copied = model_->CopyText(request->range, &text,
                                          &terminal_error);
            } catch (...) {
                copied = false;
                terminal_error.code =
                    terminal::TerminalErrorCode::kAllocationFailure;
                terminal_error.detail = L"terminal copy failed";
            }
        }

        SessionErrorCode code = SessionErrorCode::kNone;
        const wchar_t* detail = L"";
        if (!copied) {
            if (model_ == nullptr) {
                code = SessionErrorCode::kNotInitialized;
                detail = L"terminal model is not available";
            } else if (terminal_error.code ==
                       terminal::TerminalErrorCode::kInvalidArgument) {
                code = SessionErrorCode::kInvalidArgument;
                detail = L"copy range is invalid or unavailable";
            } else if (terminal_error.code ==
                       terminal::TerminalErrorCode::kAllocationFailure) {
                code = SessionErrorCode::kAllocationFailure;
                detail = L"copy text allocation failed";
            } else {
                code = SessionErrorCode::kTerminalFailure;
                detail = L"terminal copy failed";
            }
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_copy_ != request) {
            return;
        }
        pending_copy_.reset();
        if (request->completed) {
            return;
        }
        if (copied) {
            try {
                request->utf8 = std::move(text);
            } catch (...) {
                code = SessionErrorCode::kAllocationFailure;
                detail = L"copy text allocation failed";
            }
        }
        request->code = code;
        request->detail = detail;
        request->completed = true;
        cv_.notify_all();
    }

    bool PublishHistoryResult(RemoteHistoryResult result,
                              bool require_running_latest) noexcept {
        try {
            bool notify = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stop_requested_ || IsTerminal(status_.state)) {
                    return false;
                }
                if (require_running_latest &&
                    (status_.state != SessionState::kRunning ||
                     pending_history_request_id_ != 0)) {
                    return false;
                }
                history_result_ = std::move(result);
                history_result_valid_ = true;
                if (!history_notify_pending_) {
                    history_notify_pending_ = true;
                    notify = true;
                }
            }
            if (notify && !Notify(SessionNotification::kHistoryReady)) {
                std::lock_guard<std::mutex> lock(mutex_);
                history_notify_pending_ = false;
            }
            return true;
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            history_result_valid_ = false;
            history_notify_pending_ = false;
            return false;
        }
    }

    void ProcessRemoteHistory() noexcept {
        std::uint64_t request_id = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (pending_history_request_id_ == 0 || stop_requested_ ||
                status_.state != SessionState::kRunning) {
                return;
            }
            request_id = pending_history_request_id_;
            pending_history_request_id_ = 0;
        }

        RemoteHistoryResult result;
        result.request_id = request_id;
        try {
            if (!ssh_) {
                result.ok = false;
                result.error.code = SessionErrorCode::kNotInitialized;
                result.error.detail = L"SSH session is not available";
            } else {
                const std::string command = BuildRemoteHistoryQueryCommand();
                std::string output;
                bool ssh_truncated = false;
                int exit_status = 0;
                ssh::SshError ssh_error;
                constexpr std::size_t kProtocolHeaderMargin = 64u;
                const bool executed = ssh_->ExecuteReadOnlyCommand(
                    command, kRemoteHistoryMaxBytes + kProtocolHeaderMargin,
                    kRemoteHistoryQueryTimeoutMs, &output, &ssh_truncated,
                    &exit_status, &ssh_error);
                if (!executed) {
                    result.ok = false;
                    result.truncated = false;
                    result.shell = RemoteHistoryShell::kUnknown;
                    result.raw.clear();
                    result.error = SshSessionError(
                        SessionErrorCode::kSshFailure,
                        L"remote history query failed", ssh_error);
                } else {
                    result.truncated = ssh_truncated;
                    if (!ParseRemoteHistoryPayload(output, &result)) {
                        result.ok = false;
                        result.truncated = false;
                        result.shell = RemoteHistoryShell::kUnknown;
                        result.raw.clear();
                        result.error.code = SessionErrorCode::kInvalidArgument;
                        result.error.detail =
                            L"remote history response was malformed";
                    } else {
                        result.ok = true;
                        result.error.Clear();
                    }
                }
            }
        } catch (...) {
            result.ok = false;
            result.truncated = false;
            result.shell = RemoteHistoryShell::kUnknown;
            result.raw.clear();
            try {
                result.error.code = SessionErrorCode::kAllocationFailure;
                result.error.detail = L"remote history query failed";
            } catch (...) {
                result.error.Clear();
            }
        }
        PublishHistoryResult(std::move(result), true);
    }

    unsigned CdDebounceMs() const noexcept {
        if (test_hooks_ != nullptr) {
            return test_hooks_->cd_prediction_debounce_ms.load(
                std::memory_order_relaxed);
        }
        return kCdPredictionDebounceMs;
    }

    std::chrono::steady_clock::time_point CurrentCdTime() const noexcept {
        auto now = std::chrono::steady_clock::now();
        if (test_hooks_ != nullptr) {
            now += std::chrono::milliseconds(
                test_hooks_->cd_prediction_clock_offset_ms.load(
                    std::memory_order_relaxed));
        }
        return now;
    }

    void ClearCdPredictionLocked() noexcept {
        pending_cd_request_.reset();
        cd_result_ = CdDirectoryResult{};
        cd_result_valid_ = false;
        cd_notify_pending_ = false;
        cd_cache_.clear();
        cd_cache_use_counter_ = 0;
        ++cd_generation_;
        if (cd_generation_ == 0) {
            ++cd_generation_;
        }
    }

    void ClearTmuxStateLocked() noexcept {
        pending_tmux_request_id_ = 0;
        tmux_result_ = TmuxStateResult{};
        tmux_result_valid_ = false;
        tmux_notify_pending_ = false;
    }

    bool LookupCdCacheLocked(const PendingCdDirectoryRequest& request,
                             std::chrono::steady_clock::time_point now,
                             CdDirectoryResult* out) {
        for (auto it = cd_cache_.begin(); it != cd_cache_.end(); ++it) {
            if (it->key != request.cache_key) {
                continue;
            }
            const bool fresh =
                it->generation == request.generation &&
                request.generation == cd_generation_ && now >= it->stored_at &&
                (now - it->stored_at) <
                    std::chrono::milliseconds(kCdPredictionCacheTtlMs);
            if (!fresh) {
                cd_cache_.erase(it);
                return false;
            }
            try {
                out->raw = it->raw;
            } catch (...) {
                cd_cache_.erase(it);
                return false;
            }
            out->request_id = request.request_id;
            out->ok = true;
            out->truncated = it->truncated;
            out->error.Clear();
            it->last_used = ++cd_cache_use_counter_;
            return true;
        }
        return false;
    }

    void InsertCdCacheLocked(const PendingCdDirectoryRequest& request,
                             std::string_view raw, bool truncated,
                             std::chrono::steady_clock::time_point now) {
        for (auto it = cd_cache_.begin(); it != cd_cache_.end(); ++it) {
            if (it->key == request.cache_key) {
                cd_cache_.erase(it);
                break;
            }
        }
        if (cd_cache_.size() >= kCdPredictionMaxCacheEntries) {
            auto victim = cd_cache_.begin();
            for (auto it = cd_cache_.begin(); it != cd_cache_.end(); ++it) {
                if (it->last_used < victim->last_used) {
                    victim = it;
                }
            }
            cd_cache_.erase(victim);
        }
        CdDirectoryCacheEntry entry;
        entry.key = request.cache_key;
        entry.raw.assign(raw.data(), raw.size());
        entry.truncated = truncated;
        entry.stored_at = now;
        entry.generation = request.generation;
        entry.last_used = ++cd_cache_use_counter_;
        cd_cache_.push_back(std::move(entry));
    }

    bool PublishCdDirectoryResult(CdDirectoryResult result,
                                  bool require_running_latest) noexcept {
        try {
            bool notify = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stop_requested_ || IsTerminal(status_.state)) {
                    return false;
                }
                if (require_running_latest &&
                    (status_.state != SessionState::kRunning ||
                     pending_cd_request_ != nullptr)) {
                    return false;
                }
                cd_result_ = std::move(result);
                cd_result_valid_ = true;
                if (!cd_notify_pending_) {
                    cd_notify_pending_ = true;
                    notify = true;
                }
            }
            if (notify && !Notify(SessionNotification::kCdDirectoryReady)) {
                std::lock_guard<std::mutex> lock(mutex_);
                cd_notify_pending_ = false;
            }
            return true;
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            cd_result_valid_ = false;
            cd_notify_pending_ = false;
            return false;
        }
    }

    void ProcessCdPrediction() noexcept {
        std::shared_ptr<PendingCdDirectoryRequest> request;
        CdDirectoryResult cached_result;
        bool cache_hit = false;
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!pending_cd_request_ || stop_requested_ ||
                status_.state != SessionState::kRunning ||
                pending_history_request_id_ != 0) {
                return;
            }
            const auto now = CurrentCdTime();
            if (LookupCdCacheLocked(*pending_cd_request_, now,
                                    &cached_result)) {
                request = pending_cd_request_;
                pending_cd_request_.reset();
                cache_hit = true;
            } else if (now >= pending_cd_request_->due) {
                request = std::move(pending_cd_request_);
                pending_cd_request_.reset();
            } else {
                return;
            }
        } catch (...) {
            return;
        }

        if (cache_hit) {
            PublishCdDirectoryResult(std::move(cached_result), true);
            return;
        }
        if (!request) {
            return;
        }

        CdDirectoryResult result;
        result.request_id = request->request_id;
        try {
            if (!ssh_) {
                result.ok = false;
                result.error.code = SessionErrorCode::kNotInitialized;
                result.error.detail = L"SSH session is not available";
            } else {
                std::string output;
                bool ssh_truncated = false;
                int exit_status = 0;
                ssh::SshError ssh_error;
                const bool executed = ssh_->ExecuteReadOnlyCommand(
                    request->command, kCdPredictionMaxOutputBytes,
                    kCdPredictionTimeoutMs, &output, &ssh_truncated,
                    &exit_status, &ssh_error);
                if (!executed) {
                    result.ok = false;
                    result.error = SshSessionError(
                        SessionErrorCode::kSshFailure,
                        L"remote directory query failed", ssh_error);
                } else if (exit_status != 0) {
                    result.ok = false;
                    result.error.code = SessionErrorCode::kSshFailure;
                    result.error.detail =
                        L"remote directory query failed";
                } else {
                    if (output.size() > kCdPredictionMaxOutputBytes) {
                        output.resize(kCdPredictionMaxOutputBytes);
                        ssh_truncated = true;
                    }
                    result.ok = true;
                    result.truncated = ssh_truncated;
                    result.raw = std::move(output);
                    result.error.Clear();
                }
            }
        } catch (...) {
            result.ok = false;
            result.truncated = false;
            result.raw.clear();
            try {
                result.error.code = SessionErrorCode::kAllocationFailure;
                result.error.detail = L"remote directory query failed";
            } catch (...) {
                result.error.Clear();
            }
        }
        if (!result.ok) {
            result.raw.clear();
            result.truncated = false;
        }

        try {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_ || status_.state != SessionState::kRunning ||
                pending_cd_request_ != nullptr ||
                request->generation != cd_generation_) {
                return;
            }
            if (result.ok) {
                try {
                    InsertCdCacheLocked(*request, result.raw,
                                        result.truncated, CurrentCdTime());
                } catch (...) {
                }
            }
        } catch (...) {
            return;
        }
        PublishCdDirectoryResult(std::move(result), true);
    }

    bool PublishTmuxStateResult(TmuxStateResult result,
                                bool require_running_latest) noexcept {
        try {
            bool notify = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stop_requested_ || IsTerminal(status_.state)) {
                    return false;
                }
                if (require_running_latest &&
                    (status_.state != SessionState::kRunning ||
                     pending_tmux_request_id_ != 0)) {
                    return false;
                }
                tmux_result_ = std::move(result);
                tmux_result_valid_ = true;
                if (!tmux_notify_pending_) {
                    tmux_notify_pending_ = true;
                    notify = true;
                }
            }
            if (notify && !Notify(SessionNotification::kTmuxStateReady)) {
                std::lock_guard<std::mutex> lock(mutex_);
                tmux_notify_pending_ = false;
            }
            return true;
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            tmux_result_valid_ = false;
            tmux_notify_pending_ = false;
            return false;
        }
    }

    void ProcessTmuxState() noexcept {
        std::uint64_t request_id = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (pending_tmux_request_id_ == 0 || stop_requested_ ||
                status_.state != SessionState::kRunning ||
                pending_history_request_id_ != 0 ||
                pending_cd_request_ != nullptr) {
                return;
            }
            request_id = pending_tmux_request_id_;
            pending_tmux_request_id_ = 0;
        }

        TmuxStateResult result;
        result.request_id = request_id;
        try {
            if (!ssh_) {
                result.ok = false;
                result.error.code = SessionErrorCode::kNotInitialized;
                result.error.detail = L"SSH session is not available";
            } else {
                const std::string command = BuildTmuxStateQueryCommand();
                std::string output;
                bool ssh_truncated = false;
                int exit_status = 0;
                ssh::SshError ssh_error;
                const bool executed = ssh_->ExecuteReadOnlyCommand(
                    command, kTmuxProbeMaxBytes, kTmuxProbeTimeoutMs, &output,
                    &ssh_truncated, &exit_status, &ssh_error);
                if (!executed) {
                    result.ok = false;
                    result.error = SshSessionError(
                        SessionErrorCode::kSshFailure,
                        L"tmux state probe failed", ssh_error);
                } else if (exit_status != 0) {
                    result.ok = false;
                    result.error.code = SessionErrorCode::kSshFailure;
                    result.error.detail = L"tmux state probe failed";
                } else if (ssh_truncated ||
                           output.size() > kTmuxProbeMaxBytes) {
                    result.ok = false;
                    result.error.code = SessionErrorCode::kInvalidArgument;
                    result.error.detail =
                        L"tmux state response was too large";
                } else if (!ParseTmuxStateOutput(output, &result)) {
                    result.ok = false;
                    result.error.code = SessionErrorCode::kInvalidArgument;
                    result.error.detail =
                        L"tmux state response was malformed";
                } else {
                    result.ok = true;
                    result.error.Clear();
                }
            }
        } catch (...) {
            result = TmuxStateResult{};
            result.request_id = request_id;
            result.ok = false;
            try {
                result.error.code = SessionErrorCode::kAllocationFailure;
                result.error.detail = L"tmux state probe failed";
            } catch (...) {
                result.error.Clear();
            }
        }
        PublishTmuxStateResult(std::move(result), true);
    }

    void ProcessSearch() {
        std::shared_ptr<SearchRequest> request;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            request = pending_search_;
        }
        if (!request) {
            return;
        }

        SearchResult result;
        result.request_id = request->request_id;
        result.match_offset = request->match_offset;
        terminal::TerminalError terminal_error;
        bool searched = false;
        if (model_) {
            try {
                searched = model_->FindText(request->query, kSearchMaxMatches,
                                            request->match_offset,
                                            request->match_case,
                                            &result.search, &terminal_error);
            } catch (...) {
                searched = false;
                terminal_error.code =
                    terminal::TerminalErrorCode::kAllocationFailure;
                terminal_error.detail = L"terminal search failed";
            }
        }

        if (!searched) {
            if (!model_) {
                result.error.code = SessionErrorCode::kNotInitialized;
                result.error.detail = L"terminal model is not available";
            } else if (terminal_error.code ==
                       terminal::TerminalErrorCode::kInvalidArgument) {
                result.error.code = SessionErrorCode::kInvalidArgument;
                result.error.detail =
                    L"search is unavailable on the alternate screen";
            } else if (terminal_error.code ==
                       terminal::TerminalErrorCode::kAllocationFailure) {
                result.error.code = SessionErrorCode::kAllocationFailure;
                result.error.detail = L"search allocation failed";
            } else {
                result.error.code = SessionErrorCode::kTerminalFailure;
                result.error.detail = L"terminal search failed";
            }
            result.error.terminal_code = terminal_error.code;
        }

        std::shared_ptr<const SearchResult> published;
        try {
            if (test_hooks_ != nullptr &&
                test_hooks_->fail_next_search_publish.exchange(false)) {
                throw std::bad_alloc();
            }
            published = std::make_shared<const SearchResult>(
                std::move(result));
        } catch (...) {
            // Do not retry the same request forever. Publish a compact failure
            // id through the existing kSearchReady wake-up; the UI clears
            // pending without needing a second allocation.
            bool notify = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stop_requested_ || pending_search_ != request) {
                    return;
                }
                pending_search_.reset();
                search_result_.reset();
                search_failure_request_id_ = request->request_id;
                notify = ClaimSearchNotificationLocked();
            }
            DeliverSearchNotification(notify);
            return;
        }

        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_ || pending_search_ != request) {
                return;
            }
            pending_search_.reset();
            search_result_ = std::move(published);
            notify = ClaimSearchNotificationLocked();
        }
        DeliverSearchNotification(notify);
    }

    void PublishRevealResult(std::uint64_t request_id, std::uint64_t line_id,
                             bool ok, int top_offset,
                             SessionError error) noexcept {
        try {
            RevealResult result;
            result.request_id = request_id;
            result.line_id = line_id;
            result.ok = ok;
            result.top_offset = top_offset;
            result.error = std::move(error);
            bool notify = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                reveal_result_ = std::move(result);
                reveal_result_valid_ = true;
                if (!reveal_notify_pending_) {
                    reveal_notify_pending_ = true;
                    notify = true;
                }
            }
            if (notify && !Notify(SessionNotification::kRevealReady)) {
                std::lock_guard<std::mutex> lock(mutex_);
                reveal_notify_pending_ = false;
            }
        } catch (...) {
            // The reveal still failed; dropping only the notification preserves
            // the unchanged view. The next request can retry.
        }
    }

    bool ProcessRevealLine(SessionError* error) {
        std::uint64_t line_id = 0;
        std::uint64_t request_id = 0;
        unsigned margin_rows = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!reveal_pending_) {
                return true;
            }
            reveal_pending_ = false;
            line_id = reveal_line_id_;
            request_id = reveal_request_id_;
            margin_rows = reveal_margin_rows_;
        }

        if (model_ == nullptr) {
            SessionError failure{SessionErrorCode::kNotInitialized,
                                 L"terminal model is unavailable"};
            PublishRevealResult(request_id, line_id, false, 0,
                                std::move(failure));
            return true;
        }

        int top_offset = 0;
        terminal::TerminalError terminal_error;
        const bool forced_failure =
            test_hooks_ != nullptr &&
            test_hooks_->fail_next_reveal.exchange(false);
        if (forced_failure) {
            terminal_error.code = terminal::TerminalErrorCode::kInvalidArgument;
            terminal_error.detail = L"line is no longer retained";
        }
        if (forced_failure ||
            !model_->FindLineOffset(line_id, margin_rows, &top_offset,
                                    &terminal_error)) {
            // The line may have been evicted between PostRevealLine and this
            // worker pass. Report the failure asynchronously; do not publish a
            // frame that would imply a successful jump.
            SessionError failure = TerminalSessionError(terminal_error);
            PublishRevealResult(request_id, line_id, false, 0,
                                std::move(failure));
            return true;
        }

        view_top_offset_ = top_offset;
        last_scrollback_pushes_ = model_->scrollback_stats().total_pushes;
        if (!PresentationActive()) {
            repaint_pending_ = true;
            PublishRevealResult(request_id, line_id, true, top_offset,
                                SessionError{});
            return true;
        }
        if (!CanPublish()) {
            repaint_pending_ = true;
            PublishRevealResult(request_id, line_id, true, top_offset,
                                SessionError{});
            return true;
        }
        const PublishResult publish = PublishFrame(true, true, error);
        if (publish == PublishResult::kFailed) {
            SessionError failure = error != nullptr ? *error
                                                    : SessionError{
                                                          SessionErrorCode::
                                                              kTerminalFailure,
                                                          L"reveal frame failed"};
            PublishRevealResult(request_id, line_id, false, 0,
                                std::move(failure));
            return false;
        }
        if (publish == PublishResult::kPublished) {
            repaint_pending_ = false;
        } else if (publish == PublishResult::kFull ||
                   publish == PublishResult::kThrottled) {
            repaint_pending_ = true;
        }
        PublishRevealResult(request_id, line_id, true, top_offset,
                            SessionError{});
        return true;
    }

    bool ProcessInput(SessionError* error) {
        for (std::size_t count = 0; count < kMaxInputCommandsPerCycle;
             ++count) {
            if (StopRequested()) {
                return true;
            }

            InputCommand command;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (input_queue_.empty()) {
                    return true;
                }
                command = std::move(input_queue_.front());
                input_queue_.pop_front();
                input_queue_bytes_ -= command.bytes.size();
            }

            std::string bytes = std::move(command.bytes);
            if (command.kind == InputKind::kBytes && !bytes.empty()) {
                // Coalesce byte input already queued in this cycle so fast
                // successive fragments (for example history recall followed
                // immediately by Ctrl+C) leave as one SSH channel write.
                constexpr std::size_t kCoalesceMaxBytes = 4096;
                while (bytes.size() < kCoalesceMaxBytes) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (input_queue_.empty()) {
                        break;
                    }
                    const InputCommand& next = input_queue_.front();
                    if (next.kind != InputKind::kBytes || next.bytes.empty() ||
                        bytes.size() + next.bytes.size() > kCoalesceMaxBytes) {
                        break;
                    }
                    try {
                        bytes.append(next.bytes);
                    } catch (...) {
                        error->code = SessionErrorCode::kAllocationFailure;
                        error->detail = L"coalesced input allocation failed";
                        return false;
                    }
                    input_queue_bytes_ -= next.bytes.size();
                    input_queue_.pop_front();
                }
            }
            if (command.kind == InputKind::kKey ||
                command.kind == InputKind::kMouse) {
                terminal::TerminalError terminal_error;
                const bool encoded =
                    command.kind == InputKind::kKey
                        ? model_->EncodeKey(command.key, &bytes, &terminal_error)
                        : model_->EncodeMouse(command.mouse, &bytes,
                                              &terminal_error);
                if (!encoded) {
                    // Stale UI input (e.g. a mouse cell outside a freshly
                    // shrunk grid) is dropped, not fatal; only a real engine
                    // failure ends the session.
                    if (terminal_error.code ==
                        terminal::TerminalErrorCode::kInvalidArgument) {
                        std::uint64_t dropped = 0;
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            dropped = ++status_.dropped_input_events;
                        }
                        // One record per session keeps the drop visible without
                        // letting a resize storm flood the log; the counter in
                        // SessionStatus carries the true total.
                        if (dropped == 1) {
                            diag::Record record;
                            record.event = diag::Event::kSessionInputDropped;
                            record.terminal_code =
                                DiagnosticTerminalCode(terminal_error.code);
                            diag::Emit(record);
                        }
                        continue;
                    }
                    *error = TerminalSessionError(terminal_error);
                    return false;
                }
            }
            if (bytes.empty()) {
                continue;
            }
            if (command.kind == InputKind::kKey && command.key_repeat > 1) {
                if (bytes.size() > kInputQueueMaxBytes / command.key_repeat) {
                    error->code = SessionErrorCode::kQueueFull;
                    error->detail =
                        L"repeated key payload exceeds the queue byte limit";
                    return false;
                }
                try {
                    std::string repeated;
                    repeated.reserve(bytes.size() * command.key_repeat);
                    for (std::size_t i = 0; i < command.key_repeat; ++i) {
                        repeated.append(bytes);
                    }
                    bytes = std::move(repeated);
                } catch (...) {
                    error->code = SessionErrorCode::kAllocationFailure;
                    error->detail = L"repeated key allocation failed";
                    return false;
                }
            }

            ssh::SshError ssh_error;
            if (!ssh_->Write(bytes.data(), bytes.size(), &ssh_error)) {
                if (!UseBridgeFailure(error)) {
                    *error = SshSessionError(SessionErrorCode::kSshFailure,
                                             L"SSH input write failed", ssh_error);
                }
                return false;
            }
        }
        return true;
    }

    bool ReadStdout(bool* read_any, SessionError* error) {
        std::size_t total = 0;
        while (total < kMaxReadBytesPerCycle) {
            if (test_hooks_ != nullptr &&
                test_hooks_->fail_allocation.load(std::memory_order_relaxed)) {
                *error = SessionError{SessionErrorCode::kAllocationFailure,
                                      L"fake allocation failure"};
                return false;
            }
            if (test_hooks_ != nullptr &&
                test_hooks_->fail_terminal_feed.load(std::memory_order_relaxed)) {
                terminal::TerminalError terminal_error;
                terminal_error.code = terminal::TerminalErrorCode::kFeedRejected;
                terminal_error.detail = L"fake terminal feed failure";
                *error = TerminalSessionError(terminal_error);
                return false;
            }
            char buffer[kReadChunkBytes];
            ssh::SshError ssh_error;
            const std::size_t remaining =
                kMaxReadBytesPerCycle - total;
            const std::size_t read =
                ssh_->ReadStdout(buffer, std::min(sizeof(buffer), remaining),
                                 &ssh_error);
            if (!ssh_error.ok()) {
                if (!UseBridgeFailure(error)) {
                    *error = SshSessionError(SessionErrorCode::kSshFailure,
                                             L"SSH stdout read failed", ssh_error);
                }
                return false;
            }
            if (read == 0) {
                return true;
            }

            terminal::TerminalError terminal_error;
            std::string response;
            if (!model_->FeedWithResponse(std::string_view(buffer, read),
                                          &response, &terminal_error)) {
                *error = TerminalSessionError(terminal_error);
                return false;
            }
            bracketed_paste_.store(model_->bracketed_paste(),
                                   std::memory_order_release);
            const std::string current_directory =
                model_->current_directory_utf8();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (status_.current_directory != current_directory) {
                    status_.current_directory = current_directory;
                    ClearCdPredictionLocked();
                }
            }
            if (!response.empty()) {
                ssh::SshError response_error;
                if (!ssh_->Write(response.data(), response.size(),
                                 &response_error)) {
                    *error = SshSessionError(
                        SessionErrorCode::kSshFailure,
                        L"SSH terminal response write failed", response_error);
                    return false;
                }
            }
            total += read;
            *read_any = true;
        }
        return true;
    }

    // Poll can report EOF while the channel still has buffered stdout (and
    // Poll may omit stdout_readable on the close event). Drain to empty before
    // publishing the final snapshot so the last remote output is not lost.
    bool DrainStdoutBeforeClose(bool* read_any, SessionError* error) {
        for (;;) {
            bool chunk_read = false;
            if (!ReadStdout(&chunk_read, error)) {
                return false;
            }
            if (!chunk_read) {
                return true;
            }
            *read_any = true;
        }
    }

    bool DrainStderr(SessionError* error) {
        std::size_t total = 0;
        while (total < kMaxStderrBytesPerCycle) {
            char buffer[kReadChunkBytes];
            ssh::SshError ssh_error;
            const std::size_t remaining =
                kMaxStderrBytesPerCycle - total;
            const std::size_t read =
                ssh_->ReadStderr(buffer, std::min(sizeof(buffer), remaining),
                                 &ssh_error);
            if (!ssh_error.ok()) {
                if (!UseBridgeFailure(error)) {
                    *error = SshSessionError(SessionErrorCode::kSshFailure,
                                             L"SSH stderr read failed", ssh_error);
                }
                return false;
            }
            if (read == 0) {
                return true;
            }
            total += read;
        }
        return true;
    }

    bool EnterRunning() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_) {
                return false;
            }
            status_.state = SessionState::kRunning;
            status_.error.Clear();
            status_.end_reason = SessionEndReason::kNone;
            status_.reconnect_attempt = 0;
            status_.reconnect_max_attempts = 0;
            status_.reconnect_next_delay_ms = 0;
            last_health_probe_ = std::chrono::steady_clock::now();
        }
        EmitSessionRunning();
        Notify(SessionNotification::kStateChanged);
        return true;
    }

    ReconnectResult RebuildSession(SessionError* error) {
        error->Clear();
        if (test_hooks_ != nullptr) {
            test_hooks_->reconnect_attempts.fetch_add(
                1, std::memory_order_relaxed);
        }
        const InitResult initialized =
            Initialize(InitMode::kReconnect, error);
        if (initialized == InitResult::kStopped) {
            return ReconnectResult::kStopped;
        }
        if (initialized == InitResult::kTerminalFailed) {
            if (test_hooks_ != nullptr) {
                test_hooks_->reconnect_last_ok.store(
                    0, std::memory_order_relaxed);
            }
            return ReconnectResult::kTerminalFailed;
        }
        if (initialized != InitResult::kOk) {
            if (test_hooks_ != nullptr) {
                test_hooks_->reconnect_last_ok.store(
                    0, std::memory_order_relaxed);
            }
            return ReconnectResult::kFailed;
        }

        const PublishResult publish =
            PublishFrame(true, true, error, true);
        if (publish == PublishResult::kFailed) {
            if (test_hooks_ != nullptr) {
                test_hooks_->reconnect_last_ok.store(
                    0, std::memory_order_relaxed);
            }
            return ReconnectResult::kFailed;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (publish == PublishResult::kPublished) {
                repaint_pending_ = false;
            } else {
                repaint_pending_ = true;
            }
            presentation_full_pending_ = !presentation_active_;
        }
        if (!EnterRunning()) {
            return ReconnectResult::kStopped;
        }
        if (test_hooks_ != nullptr) {
            test_hooks_->reconnect_last_ok.store(
                1, std::memory_order_relaxed);
        }
        return ReconnectResult::kOk;
    }

    RecoveryResult RecoverTransportLoss(const SessionError& loss,
                                        SessionError* error) {
        error->Clear();
        if (!EnterReconnecting(loss)) {
            return RecoveryResult::kStopped;
        }

        SessionError last_error = loss;
        bool manual = false;
        for (;;) {
            for (unsigned attempt = 1;
                 attempt <= detail::kReconnectMaxAttempts; ++attempt) {
                // Automatic recovery waits before every attempt. A manual
                // reconnect starts immediately; later attempts in that fresh
                // budget still use the configured 2/4/8/8s backoff.
                if (!manual || attempt != 1) {
                    const std::uint32_t delay_ms =
                        kReconnectDelaysMs[attempt - 1];
                    if (!WaitForBackoff(attempt, delay_ms)) {
                        return RecoveryResult::kStopped;
                    }
                }
                if (!BeginReconnectAttempt(attempt, last_error)) {
                    return RecoveryResult::kStopped;
                }

                const ReconnectResult reconnected = RebuildSession(error);
                if (reconnected == ReconnectResult::kOk) {
                    EmitReconnectEvent(diag::Event::kSessionReconnectSuccess,
                                       attempt);
                    return RecoveryResult::kRecovered;
                }
                if (reconnected == ReconnectResult::kStopped) {
                    return RecoveryResult::kStopped;
                }
                if (reconnected == ReconnectResult::kTerminalFailed) {
                    SetStatusError(*error);
                    return RecoveryResult::kFatal;
                }

                last_error = *error;
                if (!ShouldRetry(last_error)) {
                    SetStatusError(last_error);
                    return RecoveryResult::kFatal;
                }
                if (attempt == detail::kReconnectMaxAttempts) {
                    if (!EnterDisconnected(last_error)) {
                        return RecoveryResult::kStopped;
                    }
                    bool manual_requested = false;
                    if (!WaitInDisconnected(&manual_requested)) {
                        return RecoveryResult::kStopped;
                    }
                    if (!manual_requested ||
                        !BeginManualReconnectAttempt()) {
                        return RecoveryResult::kStopped;
                    }
                    manual = true;
                    // Restart the fresh five-attempt budget with attempt 1.
                    break;
                }

                const std::uint32_t next_delay_ms =
                    kReconnectDelaysMs[attempt];
                if (!SetReconnectProgress(attempt + 1, next_delay_ms,
                                         last_error)) {
                    return RecoveryResult::kStopped;
                }
            }
        }
        return RecoveryResult::kStopped;
    }

    bool ProbeAlive(SessionError* error) {
        if (ssh_ == nullptr) {
            return true;
        }
        const std::uint32_t interval_ms =
            config_.endpoint.keepalive.idle_ms;
        if (interval_ms == 0) {
            return true;
        }
        const auto now = std::chrono::steady_clock::now();
        if (last_health_probe_.time_since_epoch().count() != 0 &&
            now - last_health_probe_ <
                std::chrono::milliseconds(interval_ms)) {
            return true;
        }
        last_health_probe_ = now;

        // A channel-open requires a peer confirmation. Unlike a fire-and-forget
        // window-change, it cannot succeed merely by entering the local socket
        // buffer: a dead peer or dropped return path times out.
        ssh::SshError probe_error;
        if (!ssh_->ProbeLiveness(&probe_error)) {
            *error = SshSessionError(SessionErrorCode::kSshFailure,
                                     L"SSH liveness probe failed", probe_error);
            return false;
        }
        return true;
    }

    void WaitForWork(unsigned timeout_ms) noexcept {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms));
    }

    void RunLoop(SessionState* final_state, SessionError* final_error,
                 SessionEndReason* end_reason) {
        // Contract D1 rule 1: a concurrent user stop wins over any I/O failure
        // observed on the way out, so a close is never reported as a fault.
        const auto fail_end = [&]() {
            if (StopRequested()) {
                *final_state = SessionState::kClosed;
                final_error->Clear();
                *end_reason = SessionEndReason::kUserStop;
            } else {
                *final_state = SessionState::kFailed;
                *end_reason = FailureReason(final_error->code);
            }
        };
        // Runtime SSH failures after kRunning enter the P2-07c-2 backoff path.
        // Local terminal/allocation failures stay on the original fail_end
        // path and never initiate a reconnect. Returns true only when the
        // worker recovered to kRunning and the caller should continue.
        const auto recover_runtime = [&]() -> bool {
            if (final_error->code != SessionErrorCode::kSshFailure ||
                !ShouldRetry(*final_error)) {
                fail_end();
                return false;
            }
            SessionError loss = *final_error;
            const RecoveryResult recovered =
                RecoverTransportLoss(loss, final_error);
            if (recovered == RecoveryResult::kRecovered) {
                return true;
            }
            if (recovered == RecoveryResult::kStopped) {
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return false;
            }
            fail_end();
            return false;
        };
        for (;;) {
            if (StopRequested()) {
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return;
            }
            if (test_hooks_ != nullptr &&
                test_hooks_->reconnect_requested.exchange(
                    false, std::memory_order_acq_rel)) {
                // c-1/c-2 test seam: feed a synthetic transport loss through
                // the same backoff state machine as a real Poll error.
                SessionError loss;
                loss.code = SessionErrorCode::kSshFailure;
                loss.detail = L"test-forced transport loss";
                loss.ssh_stage = ssh::SshStage::kIo;
                loss.ssh_source = ssh::SshErrorSource::kInternal;
                loss.ssh_code = 1;
                const RecoveryResult recovered =
                    RecoverTransportLoss(loss, final_error);
                if (recovered == RecoveryResult::kRecovered) {
                    continue;
                }
                if (recovered == RecoveryResult::kFatal) {
                    fail_end();
                    return;
                }
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return;
            }
            if (UseBridgeFailure(final_error)) {
                if (!recover_runtime()) {
                    return;
                }
                continue;
            }

            if (!ProcessResize(final_error)) {
                if (!recover_runtime()) {
                    return;
                }
                continue;
            }
            if (StopRequested()) {
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return;
            }

            if (!ProcessScroll(final_error)) {
                fail_end();
                return;
            }
            if (StopRequested()) {
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return;
            }

            ProcessCopy();
            if (StopRequested()) {
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return;
            }

            ProcessSearch();
            if (StopRequested()) {
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return;
            }

            ProcessRemoteHistory();
            if (StopRequested()) {
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return;
            }
            ProcessCdPrediction();
            if (StopRequested()) {
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return;
            }
            ProcessTmuxState();
            if (StopRequested()) {
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return;
            }

            if (!ProcessRevealLine(final_error)) {
                fail_end();
                return;
            }

            if (!ProcessInput(final_error)) {
                if (!recover_runtime()) {
                    return;
                }
                continue;
            }
            if (StopRequested()) {
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return;
            }

            if (!ProcessPresentationRepaint(final_error)) {
                fail_end();
                return;
            }
            if (StopRequested()) {
                *end_reason = SessionEndReason::kUserStop;
                *final_state = SessionState::kClosed;
                return;
            }

            if (PresentationActive() && repaint_pending_ && CanPublish()) {
                const PublishResult publish =
                    PublishFrame(true, false, final_error);
                if (publish == PublishResult::kFailed) {
                    fail_end();
                    return;
                }
                if (publish == PublishResult::kPublished) {
                    repaint_pending_ = false;
                }
            }
            if (!ProbeAlive(final_error)) {
                if (!recover_runtime()) {
                    return;
                }
                continue;
            }
            if (!CanReadTransport()) {
                WaitForWork(kIdleWaitMs);
                continue;
            }

            ssh::SshError ssh_error;
            const ssh::SshPollResult poll =
                ssh_->Poll(kPollTimeoutMs, &ssh_error);
            if (!ssh_error.ok()) {
                // P2-07b-2: a dead keepalive socket surfaces here as a libssh2
                // poll/read I/O error. A normal idle timeout does not set
                // ssh_error, so this path is transport loss, not remote close.
                if (!UseBridgeFailure(final_error)) {
                    *final_error = SshSessionError(
                        SessionErrorCode::kSshFailure, L"SSH poll failed",
                        ssh_error);
                }
                if (!recover_runtime()) {
                    return;
                }
                continue;
            }

            bool read_any = false;
            if (poll.stdout_readable &&
                !ReadStdout(&read_any, final_error)) {
                if (!recover_runtime()) {
                    return;
                }
                continue;
            }
            if (poll.stderr_readable &&
                !DrainStderr(final_error)) {
                if (!recover_runtime()) {
                    return;
                }
                continue;
            }

            if (poll.closed) {
                SessionError bridge_failure;
                if (BridgeFailure(&bridge_failure)) {
                    *final_error = bridge_failure;
                    if (!recover_runtime()) {
                        return;
                    }
                    continue;
                }
                if (!DrainStdoutBeforeClose(&read_any, final_error)) {
                    if (!recover_runtime()) {
                        return;
                    }
                    continue;
                }
                if (read_any || repaint_pending_) {
                    const bool background = !PresentationActive();
                    const PublishResult publish = PublishFrame(
                        background, true, final_error, true,
                        PublishMode::kFinal);
                    if (publish == PublishResult::kFailed) {
                        fail_end();
                        return;
                    }
                    if (publish == PublishResult::kPublished) {
                        repaint_pending_ = false;
                    }
                }
                *end_reason = StopRequested() ? SessionEndReason::kUserStop
                                              : SessionEndReason::kRemoteClosed;
                *final_state = SessionState::kClosed;
                return;
            }

            if (read_any) {
                const PublishResult publish =
                    PublishFrame(false, false, final_error);
                if (publish == PublishResult::kFailed) {
                    fail_end();
                    return;
                }
                if (publish == PublishResult::kFull ||
                    publish == PublishResult::kThrottled) {
                    repaint_pending_ = true;
                }
            } else if (!poll.timeout && !poll.writable) {
                WaitForWork(5);
            }
        }
    }

    void Finish(SessionState final_state, SessionError final_error,
                SessionEndReason end_reason) noexcept {
        if (ssh_) {
            ssh_->Close();
        }
        ResetJumpPathObjects();
        ClearAuthSecrets();
        model_.reset();
        bracketed_paste_.store(false, std::memory_order_release);
        view_top_offset_ = 0;
        last_scrollback_pushes_ = 0;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            status_.state = final_state;
            status_.error = std::move(final_error);
            status_.end_reason = end_reason;
            status_.reconnect_attempt = 0;
            status_.reconnect_max_attempts = 0;
            status_.reconnect_next_delay_ms = 0;
            input_queue_.clear();
            input_queue_bytes_ = 0;
            resize_pending_ = false;
            scroll_pending_ = false;
            scroll_target_ = 0;
            repaint_pending_ = false;
            presentation_full_pending_ = false;
            CancelPendingCopyLocked();
            pending_search_.reset();
            search_result_.reset();
            search_notify_pending_ = false;
            pending_history_request_id_ = 0;
            history_result_ = RemoteHistoryResult{};
            history_result_valid_ = false;
            history_notify_pending_ = false;
            ClearCdPredictionLocked();
            ClearTmuxStateLocked();
            reveal_pending_ = false;
            reveal_request_id_ = 0;
            reveal_line_id_ = 0;
            reveal_margin_rows_ = 0;
            reveal_result_valid_ = false;
            reveal_notify_pending_ = false;
            line_bounds_valid_ = false;
            line_bounds_alt_ = false;
            cv_.notify_all();
        }
        Notify(SessionNotification::kStateChanged);
    }

    void Run() noexcept {
        SessionState final_state = SessionState::kClosed;
        SessionError final_error;
        SessionEndReason end_reason = SessionEndReason::kNone;

        EmitSessionStart();

        try {
            const InitResult initialized =
                Initialize(InitMode::kInitial, &final_error);
            if (initialized == InitResult::kFailed) {
                final_state = SessionState::kFailed;
                end_reason = StartFailureReason(final_error.code);
            } else if (initialized == InitResult::kTerminalFailed) {
                final_state = SessionState::kFailed;
                end_reason = SessionEndReason::kTerminalFailed;
            } else if (initialized == InitResult::kOk) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    // The initial frame is already a forced full snapshot.
                    // Clear only requests made before it; a false->true
                    // transition during the snapshot survives for RunLoop.
                    if (presentation_active_) {
                        presentation_full_pending_ = false;
                    }
                }
                const PublishResult initial_publish =
                    PublishFrame(true, true, &final_error);
                if (initial_publish == PublishResult::kFailed) {
                    final_state = SessionState::kFailed;
                    end_reason = FailureReason(final_error.code);
                } else if (!EnterRunning()) {
                    final_state = SessionState::kClosed;
                    end_reason = SessionEndReason::kUserStop;
                } else {
                    RunLoop(&final_state, &final_error, &end_reason);
                }
            } else {
                // Initialize() returned kStopped: the caller stopped the worker
                // before the session reached kRunning.
                end_reason = SessionEndReason::kUserStop;
            }
        } catch (const std::bad_alloc&) {
            final_state = SessionState::kFailed;
            final_error = SessionError{SessionErrorCode::kAllocationFailure,
                                       L"session worker allocation failed"};
            end_reason = SessionEndReason::kInternalFailure;
        } catch (...) {
            final_state = SessionState::kFailed;
            final_error = SessionError{SessionErrorCode::kSshFailure,
                                       L"session worker failed"};
            end_reason = SessionEndReason::kInternalFailure;
        }

        if (final_state == SessionState::kClosed &&
            end_reason == SessionEndReason::kNone) {
            end_reason = StopRequested() ? SessionEndReason::kUserStop
                                         : SessionEndReason::kRemoteClosed;
        }
        EmitSessionEnd(final_error, end_reason);
        Finish(final_state, std::move(final_error), end_reason);
    }

    ssh::SshSessionConfig config_;
    ssh::SshSessionConfig retained_connection_;
    mutable std::mutex connection_copy_mutex_;
    detail::SshSessionFactory ssh_factory_;
    std::unique_ptr<ssh::SshSession> ssh_;
    std::chrono::steady_clock::time_point last_health_probe_{};
    std::vector<std::unique_ptr<ssh::SshJumpTunnel>> jump_tunnels_;
    // One bridge per jump: index i carries the connection to the next node
    // (jump i+1 or the target), including that node's ingress proxy chain.
    std::vector<std::unique_ptr<ssh::LoopbackBridge>> jump_bridges_;
    std::unique_ptr<terminal::ScreenModel> model_;
    SessionObserver* observer_ = nullptr;
    detail::SessionWorkerTestHooks* test_hooks_ = nullptr;
    std::thread thread_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<InputCommand> input_queue_;
    std::size_t input_queue_bytes_ = 0;
    bool resize_pending_ = false;
    unsigned resize_columns_ = 0;
    unsigned resize_rows_ = 0;
    bool scroll_pending_ = false;
    int scroll_target_ = 0;
    std::shared_ptr<CopyRequest> pending_copy_;
    std::shared_ptr<SearchRequest> pending_search_;
    std::uint64_t next_search_request_id_ = 0;
    SearchResultPtr search_result_;
    std::uint64_t search_failure_request_id_ = 0;
    bool search_notify_pending_ = false;
    std::uint64_t pending_history_request_id_ = 0;
    std::uint64_t next_history_request_id_ = 0;
    RemoteHistoryResult history_result_;
    bool history_result_valid_ = false;
    bool history_notify_pending_ = false;
    std::shared_ptr<PendingCdDirectoryRequest> pending_cd_request_;
    std::uint64_t next_cd_directory_request_id_ = 0;
    std::uint64_t cd_generation_ = 1;
    CdDirectoryResult cd_result_;
    bool cd_result_valid_ = false;
    bool cd_notify_pending_ = false;
    std::vector<CdDirectoryCacheEntry> cd_cache_;
    std::uint64_t cd_cache_use_counter_ = 0;
    std::uint64_t pending_tmux_request_id_ = 0;
    std::uint64_t next_tmux_request_id_ = 0;
    TmuxStateResult tmux_result_;
    bool tmux_result_valid_ = false;
    bool tmux_notify_pending_ = false;
    bool reveal_pending_ = false;
    std::uint64_t reveal_request_id_ = 0;
    std::uint64_t next_reveal_request_id_ = 0;
    std::uint64_t reveal_line_id_ = 0;
    unsigned reveal_margin_rows_ = 0;
    RevealResult reveal_result_;
    bool reveal_result_valid_ = false;
    bool reveal_notify_pending_ = false;
    bool line_bounds_valid_ = false;
    bool line_bounds_alt_ = false;
    std::uint64_t retained_first_line_id_ = 0;
    std::uint64_t retained_last_line_id_ = 0;
    std::deque<FrameSnapshotPtr> frames_;
    bool frame_notify_pending_ = false;
    PublishClock::time_point last_publish_time_{};
    SessionStatus status_;
    bool start_called_ = false;
    bool stop_requested_ = false;
    // P4-03b-2: polled by the TCP dial so a close request can abort a pending
    // connect instead of blocking the join until the connect budget expires.
    std::atomic<bool> connect_cancel_{false};
    bool manual_reconnect_requested_ = false;
    std::atomic<bool> repaint_pending_{false};
    // P2-06b-1: presentation_active_ suppresses normal frame publication while
    // the worker keeps polling/parsing. presentation_full_pending_ requests one
    // forced, mailbox-replacing full frame when the tab becomes active again.
    bool presentation_active_ = true;
    bool presentation_full_pending_ = false;
    // UI-thread-readable copy of terminal DEC mode 2004. Kept outside mutex_
    // and updated by the worker right after each Feed/Reset so paste never
    // trusts a stale last_frame that the UI has not drained yet.
    std::atomic<bool> bracketed_paste_{false};

    // Worker-thread-only scroll view state.
    int view_top_offset_ = 0;
    std::uint64_t last_scrollback_pushes_ = 0;

    mutable std::mutex observer_mutex_;
};

std::unique_ptr<SessionWorker> CreateSessionWorker(
    ssh::SshSessionConfig config, SessionObserver* observer) {
    return detail::CreateSessionWorkerWithSshSessionFactory(
        std::move(config),
        []() -> std::unique_ptr<ssh::SshSession> {
            return ssh::CreateSshSession();
        },
        observer, nullptr);
}

namespace detail {

std::unique_ptr<SessionWorker> CreateSessionWorkerWithSshSession(
    ssh::SshSessionConfig config,
    std::unique_ptr<ssh::SshSession> ssh_session,
    SessionObserver* observer,
    SessionWorkerTestHooks* test_hooks) {
    auto one_shot =
        std::make_shared<std::unique_ptr<ssh::SshSession>>(std::move(ssh_session));
    SshSessionFactory factory =
        [one_shot]() -> std::unique_ptr<ssh::SshSession> {
            return std::move(*one_shot);
        };
    return CreateSessionWorkerWithSshSessionFactory(
        std::move(config), std::move(factory), observer, test_hooks);
}

std::unique_ptr<SessionWorker> CreateSessionWorkerWithSshSessionFactory(
    ssh::SshSessionConfig config,
    SshSessionFactory ssh_session_factory,
    SessionObserver* observer,
    SessionWorkerTestHooks* test_hooks) {
    try {
        return std::make_unique<SessionWorkerImpl>(
            std::move(config), std::move(ssh_session_factory), observer,
            test_hooks);
    } catch (...) {
        return nullptr;
    }
}

}  // namespace detail

}  // namespace sutty::session
