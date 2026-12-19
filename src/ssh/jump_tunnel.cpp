#include "jump_tunnel.h"

#include <windows.h>

#include <new>
#include <string>
#include <utility>

#include "libssh2_session.h"

namespace sutty::ssh {
namespace {

void SetJumpError(SshError* error,
                  SshStage stage,
                  SshErrorSource source,
                  int code,
                  std::wstring detail) {
    if (error == nullptr) {
        return;
    }
    error->role = SshConnectionRole::kJump;
    error->stage = stage;
    error->source = source;
    error->code = code;
    error->detail = std::move(detail);
}

void MarkJumpRole(SshError* error) noexcept {
    if (error != nullptr) {
        error->role = SshConnectionRole::kJump;
    }
}

}  // namespace

struct SshJumpTunnel::Impl {
    Libssh2Session session;
};

SshJumpTunnel::SshJumpTunnel() noexcept = default;

SshJumpTunnel::~SshJumpTunnel() { Close(); }

bool SshJumpTunnel::Open(const SshJumpHopConfig& jump, SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    Close();

    if (!ValidateSshJumpHopConfig(jump, error)) {
        MarkJumpRole(error);
        return false;
    }

    impl_.reset(new (std::nothrow) Impl());
    if (!impl_) {
        SetJumpError(error, SshStage::kConfig, SshErrorSource::kInternal,
                     ERROR_NOT_ENOUGH_MEMORY,
                     L"jump tunnel allocation failed");
        return false;
    }

    // The jump hop never opens a pty or shell; this default is required only by
    // the reusable Libssh2Session::Connect() validation path.
    const SshTerminalConfig terminal{};
    if (!impl_->session.Connect(jump.endpoint, terminal, error)) {
        MarkJumpRole(error);
        Close();
        return false;
    }
    if (!impl_->session.Authenticate(jump.auth, error)) {
        MarkJumpRole(error);
        Close();
        return false;
    }
    return true;
}

bool SshJumpTunnel::OpenWithSocket(const SshJumpHopConfig& jump,
                                   sutty::net::UniqueSocket socket,
                                   int remaining_timeout_ms,
                                   SshError* error) {
    if (error != nullptr) {
        error->Clear();
    }
    Close();

    if (!ValidateSshJumpHopConfig(jump, error)) {
        MarkJumpRole(error);
        return false;
    }

    impl_.reset(new (std::nothrow) Impl());
    if (!impl_) {
        SetJumpError(error, SshStage::kConfig, SshErrorSource::kInternal,
                     ERROR_NOT_ENOUGH_MEMORY,
                     L"jump tunnel allocation failed");
        return false;
    }

    const SshTerminalConfig terminal{};
    if (!impl_->session.ConnectWithSocket(jump.endpoint, terminal,
                                          std::move(socket),
                                          remaining_timeout_ms, error)) {
        MarkJumpRole(error);
        Close();
        return false;
    }
    if (!impl_->session.Authenticate(jump.auth, error)) {
        MarkJumpRole(error);
        Close();
        return false;
    }
    return true;
}

void SshJumpTunnel::Close() noexcept {
    impl_.reset();
}

bool SshJumpTunnel::opened() const noexcept {
    return impl_ != nullptr &&
           impl_->session.state() == SshSessionState::kAuthenticated;
}

_LIBSSH2_SESSION* SshJumpTunnel::session() const noexcept {
    return opened() ? impl_->session.session() : nullptr;
}

std::uintptr_t SshJumpTunnel::socket() const noexcept {
    return opened() ? impl_->session.socket() : 0;
}

int SshJumpTunnel::remaining_timeout_ms() const noexcept {
    return opened() ? impl_->session.remaining_timeout_ms() : 0;
}

}  // namespace sutty::ssh
