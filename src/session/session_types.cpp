#include "session_types.h"

#include <new>

namespace sutty::session {
namespace {
bool g_fail_next_start_failure_text_for_testing = false;
}

void SessionError::Clear() noexcept {
    code = SessionErrorCode::kNone;
    detail.clear();
    ssh_stage = ssh::SshStage::kNone;
    ssh_source = ssh::SshErrorSource::kNone;
    ssh_failure = ssh::SshFailureKind::kNone;
    ssh_code = 0;
    ssh_role = ssh::SshConnectionRole::kTarget;
    ssh_jump_index = 0;
    ssh_jump_count = 0;
    ssh_proxy_index = 0;
    ssh_proxy_count = 0;
    terminal_code = terminal::TerminalErrorCode::kNone;
}

const wchar_t* SessionStateName(SessionState state) noexcept {
    switch (state) {
    case SessionState::kIdle:
        return L"idle";
    case SessionState::kStarting:
        return L"starting";
    case SessionState::kRunning:
        return L"running";
    case SessionState::kReconnecting:
        return L"reconnecting";
    case SessionState::kDisconnected:
        return L"disconnected";
    case SessionState::kStopping:
        return L"stopping";
    case SessionState::kClosed:
        return L"closed";
    case SessionState::kFailed:
        return L"failed";
    }
    return L"unknown";
}

const wchar_t* SessionErrorCodeName(SessionErrorCode code) noexcept {
    switch (code) {
    case SessionErrorCode::kNone:
        return L"none";
    case SessionErrorCode::kInvalidArgument:
        return L"invalid_argument";
    case SessionErrorCode::kNotInitialized:
        return L"not_initialized";
    case SessionErrorCode::kQueueFull:
        return L"queue_full";
    case SessionErrorCode::kBusy:
        return L"busy";
    case SessionErrorCode::kSshFailure:
        return L"ssh_failure";
    case SessionErrorCode::kTerminalFailure:
        return L"terminal_failure";
    case SessionErrorCode::kAllocationFailure:
        return L"allocation_failure";
    case SessionErrorCode::kStopped:
        return L"stopped";
    case SessionErrorCode::kCapacity:
        return L"capacity";
    }
    return L"unknown";
}

const wchar_t* SessionEndReasonName(SessionEndReason reason) noexcept {
    switch (reason) {
    case SessionEndReason::kNone:
        return L"none";
    case SessionEndReason::kUserStop:
        return L"user-stop";
    case SessionEndReason::kRemoteClosed:
        return L"remote-closed";
    case SessionEndReason::kTransportLost:
        return L"transport-lost";
    case SessionEndReason::kStartFailed:
        return L"start-failed";
    case SessionEndReason::kTerminalFailed:
        return L"terminal-failed";
    case SessionEndReason::kInternalFailure:
        return L"internal-failure";
    }
    return L"unknown";
}

SessionEndReason StartFailureReason(SessionErrorCode code) noexcept {
    return code == SessionErrorCode::kAllocationFailure
               ? SessionEndReason::kInternalFailure
               : SessionEndReason::kStartFailed;
}

namespace {

const wchar_t* TargetStagePhrase(ssh::SshStage stage,
                                 ssh::SshFailureKind failure) noexcept {
    if (failure == ssh::SshFailureKind::kDnsCapacity) {
        return L"DNS resolver busy \u2014 try again later";
    }
    if (failure == ssh::SshFailureKind::kDnsTimeout) {
        return L"DNS lookup timed out \u2014 check network or DNS settings";
    }
    if (failure == ssh::SshFailureKind::kDnsAllocation) {
        return L"not enough memory for DNS lookup";
    }
    switch (stage) {
    case ssh::SshStage::kConfig:
        return L"invalid configuration";
    case ssh::SshStage::kDns:
        return L"host not found";
    case ssh::SshStage::kTcpConnect:
        return L"cannot reach host";
    case ssh::SshStage::kProxyConnect:
        return L"cannot reach proxy";
    case ssh::SshStage::kProxyAuth:
        return L"proxy authentication failed";
    case ssh::SshStage::kProxyResponse:
        return L"proxy rejected connection";
    case ssh::SshStage::kProxyProtocol:
        return L"proxy protocol error";
    case ssh::SshStage::kHandshake:
        return L"handshake failed";
    case ssh::SshStage::kHostKeyUnknown:
        return L"host key is not trusted";
    case ssh::SshStage::kHostKeyChanged:
        return L"host key changed";
    case ssh::SshStage::kAuth:
        return L"authentication failed";
    case ssh::SshStage::kDirectTcpip:
        return L"direct-tcpip failed";
    case ssh::SshStage::kBridge:
        return L"bridge failed";
    case ssh::SshStage::kChannel:
        return L"shell channel failed";
    case ssh::SshStage::kPty:
        return L"shell setup failed";
    case ssh::SshStage::kIo:
        return L"I/O error";
    case ssh::SshStage::kTimeout:
        return L"connection timed out";
    case ssh::SshStage::kClosed:
        return L"remote closed";
    case ssh::SshStage::kNone:
        return L"unknown error";
    }
    return L"unknown error";
}

const wchar_t* JumpStagePhrase(ssh::SshStage stage,
                               ssh::SshFailureKind failure) noexcept {
    if (failure == ssh::SshFailureKind::kDnsCapacity) {
        return L"jump DNS resolver busy \u2014 try again later";
    }
    if (failure == ssh::SshFailureKind::kDnsTimeout) {
        return L"jump DNS lookup timed out \u2014 check network or DNS settings";
    }
    if (failure == ssh::SshFailureKind::kDnsAllocation) {
        return L"not enough memory for jump DNS lookup";
    }
    switch (stage) {
    case ssh::SshStage::kConfig:
        return L"invalid jump configuration";
    case ssh::SshStage::kDns:
        return L"jump host not found";
    case ssh::SshStage::kTcpConnect:
        return L"cannot reach jump host";
    case ssh::SshStage::kProxyConnect:
        return L"cannot reach jump proxy";
    case ssh::SshStage::kProxyAuth:
        return L"jump proxy authentication failed";
    case ssh::SshStage::kProxyResponse:
        return L"jump proxy rejected connection";
    case ssh::SshStage::kProxyProtocol:
        return L"jump proxy protocol error";
    case ssh::SshStage::kHandshake:
        return L"jump handshake failed";
    case ssh::SshStage::kHostKeyUnknown:
        return L"jump host key is not trusted";
    case ssh::SshStage::kHostKeyChanged:
        return L"jump host key changed";
    case ssh::SshStage::kAuth:
        return L"jump host authentication failed";
    case ssh::SshStage::kDirectTcpip:
        return L"jump direct-tcpip failed";
    case ssh::SshStage::kBridge:
        return L"jump bridge failed";
    case ssh::SshStage::kChannel:
        return L"jump shell channel failed";
    case ssh::SshStage::kPty:
        return L"jump shell setup failed";
    case ssh::SshStage::kIo:
        return L"jump I/O error";
    case ssh::SshStage::kTimeout:
        return L"jump connection timed out";
    case ssh::SshStage::kClosed:
        return L"jump host closed";
    case ssh::SshStage::kNone:
        return L"unknown jump error";
    }
    return L"unknown jump error";
}

const wchar_t* SshStagePhrase(ssh::SshStage stage,
                              ssh::SshConnectionRole role,
                              ssh::SshFailureKind failure) noexcept {
    return role == ssh::SshConnectionRole::kJump
               ? JumpStagePhrase(stage, failure)
               : TargetStagePhrase(stage, failure);
}

void AppendGrid(std::wstring* text, unsigned columns, unsigned rows) {
    text->append(L"  grid=");
    text->append(std::to_wstring(columns));
    text->append(L"x");
    text->append(std::to_wstring(rows));
}

std::wstring SshLocationText(const SessionError& error) {
    std::wstring location;
    if (error.ssh_role == ssh::SshConnectionRole::kJump &&
        error.ssh_jump_index > 0) {
        if (error.ssh_jump_count > 1 ||
            (error.ssh_proxy_index > 0 && error.ssh_proxy_count > 1)) {
            location = L"jump ";
            location += std::to_wstring(error.ssh_jump_index);
            location += L"/";
            location += std::to_wstring(error.ssh_jump_count);
        }
    } else if (error.ssh_jump_count > 1 &&
               error.ssh_role == ssh::SshConnectionRole::kTarget) {
        location = L"target via ";
        location += std::to_wstring(error.ssh_jump_count);
        location += L" jumps";
    }
    if (error.ssh_proxy_index > 0 && error.ssh_proxy_count > 1) {
        if (!location.empty()) {
            location += L" ";
        } else if (error.ssh_role == ssh::SshConnectionRole::kTarget) {
            location = L"target ";
        } else {
            location = L"jump ";
        }
        location += L"proxy ";
        location += std::to_wstring(error.ssh_proxy_index);
        location += L"/";
        location += std::to_wstring(error.ssh_proxy_count);
    }
    return location;
}

void AppendSshLocationTokens(std::wstring* text, const SessionError& error) {
    if (error.ssh_role != ssh::SshConnectionRole::kTarget) {
        text->append(L" role=");
        text->append(ssh::SshConnectionRoleName(error.ssh_role));
    }
    if (error.ssh_jump_count > 1) {
        if (error.ssh_role == ssh::SshConnectionRole::kJump &&
            error.ssh_jump_index > 0) {
            text->append(L" hop=");
            text->append(std::to_wstring(error.ssh_jump_index));
            text->append(L"/");
            text->append(std::to_wstring(error.ssh_jump_count));
        } else if (error.ssh_role == ssh::SshConnectionRole::kTarget) {
            text->append(L" via=");
            text->append(std::to_wstring(error.ssh_jump_count));
        }
    }
    if (error.ssh_proxy_index > 0 && error.ssh_proxy_count > 1) {
        text->append(L" proxy=");
        text->append(std::to_wstring(error.ssh_proxy_index));
        text->append(L"/");
        text->append(std::to_wstring(error.ssh_proxy_count));
    }
}

}  // namespace

std::wstring BuildEndReasonText(const SessionStatus& status, unsigned columns,
                                unsigned rows) {
    if (status.state != SessionState::kClosed &&
        status.state != SessionState::kFailed) {
        return std::wstring{};
    }

    std::wstring text;
    switch (status.end_reason) {
    case SessionEndReason::kRemoteClosed:
        text = L"STATUS: disconnected \u2014 remote closed";
        AppendGrid(&text, columns, rows);
        text.append(L"  read-only");
        break;
    case SessionEndReason::kTransportLost: {
        const std::wstring location = SshLocationText(status.error);
        text = L"STATUS: connection lost \u2014 ";
        if (!location.empty()) {
            text.append(location);
            text.append(L": ");
            text.append(TargetStagePhrase(status.error.ssh_stage,
                                          status.error.ssh_failure));
        } else {
            text.append(SshStagePhrase(status.error.ssh_stage,
                                       status.error.ssh_role,
                                       status.error.ssh_failure));
        }
        AppendGrid(&text, columns, rows);
        text.append(L"  read-only");
        break;
    }
    case SessionEndReason::kStartFailed: {
        const std::wstring location = SshLocationText(status.error);
        text = L"STATUS: connect failed \u2014 ";
        if (!location.empty()) {
            text.append(location);
            text.append(L": ");
            text.append(TargetStagePhrase(status.error.ssh_stage,
                                          status.error.ssh_failure));
        } else {
            text.append(SshStagePhrase(status.error.ssh_stage,
                                       status.error.ssh_role,
                                       status.error.ssh_failure));
        }
        AppendGrid(&text, columns, rows);
        break;
    }
    case SessionEndReason::kTerminalFailed:
        text = L"STATUS: session failed \u2014 terminal model error";
        AppendGrid(&text, columns, rows);
        text.append(L"  read-only");
        break;
    case SessionEndReason::kInternalFailure:
        text = L"STATUS: session failed \u2014 internal error";
        AppendGrid(&text, columns, rows);
        text.append(L"  read-only");
        break;
    case SessionEndReason::kUserStop:
    case SessionEndReason::kNone:
        break;
    }
    return text;
}

void FailNextStartFailureTextForTesting() noexcept {
    g_fail_next_start_failure_text_for_testing = true;
}

std::wstring BuildStartFailureText(const SessionStatus& status) {
    if (g_fail_next_start_failure_text_for_testing) {
        g_fail_next_start_failure_text_for_testing = false;
        throw std::bad_alloc();
    }
    if (status.end_reason != SessionEndReason::kStartFailed) {
        return std::wstring{};
    }

    std::wstring text = L"connect failed \u2014 ";
    const std::wstring location = SshLocationText(status.error);
    if (!location.empty()) {
        text.append(location);
        text.append(L": ");
        text.append(TargetStagePhrase(status.error.ssh_stage,
                                      status.error.ssh_failure));
    } else {
        text.append(SshStagePhrase(status.error.ssh_stage,
                                   status.error.ssh_role,
                                   status.error.ssh_failure));
    }
    text.append(L"\nstage=");
    text.append(ssh::SshStageName(status.error.ssh_stage));
    text.append(L" source=");
    text.append(ssh::SshErrorSourceName(status.error.ssh_source));
    text.append(L" code=");
    text.append(std::to_wstring(status.error.ssh_code));
    AppendSshLocationTokens(&text, status.error);
    return text;
}

void SessionFrameGate::Reset(unsigned columns, unsigned rows) noexcept {
    columns_ = columns;
    rows_ = rows;
}

bool SessionFrameGate::Accept(const FrameSnapshot& frame) noexcept {
    if (frame.generation == 0 || frame.generation <= last_generation_ ||
        frame.screen.cols != columns_ || frame.screen.rows != rows_) {
        return false;
    }
    last_generation_ = frame.generation;
    return true;
}

}  // namespace sutty::session
