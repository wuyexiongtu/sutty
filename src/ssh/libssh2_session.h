#pragma once

#include "session.h"
#include "transport.h"

struct _LIBSSH2_CHANNEL;

namespace sutty::ssh {

// P1-05a-3 concrete session. This header deliberately exposes no libssh2
// types; the transport stays a value member so its lifetime and tests remain
// independent from the session lifecycle.
class Libssh2Session final : public SshSession {
public:
    Libssh2Session() noexcept;
    ~Libssh2Session() override;

    Libssh2Session(const Libssh2Session&) = delete;
    Libssh2Session& operator=(const Libssh2Session&) = delete;

    bool Connect(const SshEndpointConfig& endpoint,
                 const SshTerminalConfig& terminal,
                 SshError* error) override;
    bool ConnectWithSocket(const SshEndpointConfig& endpoint,
                           const SshTerminalConfig& terminal,
                           sutty::net::UniqueSocket socket,
                           int remaining_timeout_ms,
                           SshError* error) override;
    bool Authenticate(const SshAuthConfig& auth, SshError* error) override;
    bool OpenShell(SshError* error) override;
    bool Resize(unsigned columns, unsigned rows, SshError* error) override;
    bool ProbeLiveness(SshError* error) override;
    SshPollResult Poll(int timeout_ms, SshError* error) override;
    std::size_t ReadStdout(char* buffer,
                           std::size_t capacity,
                           SshError* error) override;
    std::size_t ReadStderr(char* buffer,
                           std::size_t capacity,
                           SshError* error) override;
    bool Write(const char* data, std::size_t size, SshError* error) override;
    bool ExecuteReadOnlyCommand(std::string_view command,
                                std::size_t max_output_bytes,
                                std::string* stdout_text,
                                bool* truncated,
                                int* exit_status,
                                SshError* error) override;
    bool ExecuteReadOnlyCommand(std::string_view command,
                                std::size_t max_output_bytes,
                                std::uint32_t timeout_ms,
                                std::string* stdout_text,
                                bool* truncated,
                                int* exit_status,
                                SshError* error) override;
    void Close() noexcept override;
    SshSessionState state() const noexcept override;

    // P2-05a-1 internal accessor: the authenticated jump transport session.
    // Null unless the transport is connected.
    _LIBSSH2_SESSION* session() const noexcept;
    std::uintptr_t socket() const noexcept;
    int remaining_timeout_ms() const noexcept;

private:
    static bool Unsupported(SshError* error,
                            SshStage stage,
                            const wchar_t* detail);
    static bool RejectInvalidState(SshError* error,
                                   SshStage stage,
                                   const wchar_t* detail);
    static bool RejectInvalidArgument(SshError* error,
                                      SshStage stage,
                                      const wchar_t* detail);
    bool FailIo(int code, const wchar_t* action, SshError* error);
    bool CloseChannel() noexcept;

    SshTransport transport_;
    SshEndpointConfig endpoint_;
    SshTerminalConfig terminal_;
    _LIBSSH2_CHANNEL* channel_ = nullptr;
    SshSessionState state_ = SshSessionState::kIdle;
};

}  // namespace sutty::ssh
