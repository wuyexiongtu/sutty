#include "session_factory.h"
#include "keyboard_interactive.h"

#include <windows.h>
#include <psapi.h>

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cwchar>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace {

using sutty::ssh::HostKeyInfo;
using sutty::ssh::SshAuthConfig;
using sutty::ssh::SshAuthMethod;
using sutty::ssh::SshEndpointConfig;
using sutty::ssh::SshError;
using sutty::ssh::SshErrorSource;
using sutty::ssh::SshHostKeyVerdict;
using sutty::ssh::SshHostKeyVerifier;
using sutty::ssh::SshKeyboardInteractiveCallback;
using sutty::ssh::SshPollResult;
using sutty::ssh::SshSessionState;
using sutty::ssh::SshStage;
using sutty::ssh::SshTerminalConfig;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

bool CheckSize(const char* label, std::size_t actual, std::size_t expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%llu expected=%llu\n", label,
                static_cast<unsigned long long>(actual),
                static_cast<unsigned long long>(expected));
    return false;
}

bool CheckErrorCode(const char* label, const SshError& error, int expected) {
    if (error.code == expected) {
        return true;
    }
    std::printf("FAIL %s.code actual=%d expected=%d\n", label, error.code,
                expected);
    return false;
}

bool CheckError(const char* label,
                const SshError& error,
                SshStage stage,
                SshErrorSource source,
                const wchar_t* detail_marker) {
    bool ok = true;
    ok &= CheckBool((std::string(label) + ".stage").c_str(),
                    error.stage == stage, true);
    ok &= CheckBool((std::string(label) + ".source").c_str(),
                    error.source == source, true);
    ok &= CheckBool((std::string(label) + ".detail_present").c_str(),
                    !error.detail.empty(), true);
    if (detail_marker != nullptr) {
        ok &= CheckBool(
            (std::string(label) + ".detail_marker").c_str(),
            error.detail.find(detail_marker) != std::wstring::npos, true);
    }
    return ok;
}

std::wstring Environment(const wchar_t* name) {
    wchar_t value[1024]{};
    const DWORD length = GetEnvironmentVariableW(
        name, value, static_cast<DWORD>(std::size(value)));
    if (length == 0 || length >= std::size(value)) {
        return {};
    }
    return std::wstring(value, length);
}

std::uint16_t EnvironmentPortValue(const wchar_t* name,
                                   std::uint16_t fallback) {
    const std::wstring text = Environment(name);
    if (text.empty()) {
        return fallback;
    }
    wchar_t* end = nullptr;
    const unsigned long value = std::wcstoul(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != L'\0' || value == 0 || value > 65535) {
        return 0;
    }
    return static_cast<std::uint16_t>(value);
}

std::uint16_t EnvironmentPort() {
    return EnvironmentPortValue(L"SUTTY_TEST_SSH_PORT", 22);
}

SshHostKeyVerifier AcceptAnyHostKey() {
    return [](const HostKeyInfo&) { return SshHostKeyVerdict::kAccept; };
}

SshEndpointConfig BaseEndpoint() {
    SshEndpointConfig endpoint;
    endpoint.host = L"example.test";
    endpoint.user = L"alice";
    endpoint.host_key_verifier = AcceptAnyHostKey();
    return endpoint;
}

SshTerminalConfig BaseTerminal() {
    return SshTerminalConfig{};
}

bool TestLifecycle() {
    bool ok = true;
    auto session = sutty::ssh::CreateSshSession();
    ok &= CheckBool("factory.non_null", session != nullptr, true);
    if (!session) {
        return false;
    }
    ok &= CheckBool("factory.initial_state",
                    session->state() == SshSessionState::kIdle, true);

    SshError preserved;
    preserved.stage = SshStage::kAuth;
    preserved.source = SshErrorSource::kInternal;
    preserved.code = 7;
    preserved.detail = L"keep";
    session->Close();
    ok &= CheckBool("close.state",
                    session->state() == SshSessionState::kClosed, true);
    ok &= CheckBool("close.preserves_caller_error",
                    preserved.stage == SshStage::kAuth &&
                        preserved.detail == L"keep",
                    true);

    session->Close();
    ok &= CheckBool("close.idempotent",
                    session->state() == SshSessionState::kClosed, true);
    return ok;
}

bool TestInvalidConfig() {
    bool ok = true;
    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        return false;
    }

    SshEndpointConfig endpoint = BaseEndpoint();
    endpoint.host.clear();
    SshError error;
    error.stage = SshStage::kAuth;
    error.source = SshErrorSource::kLibssh2;
    error.code = -1;
    error.detail = L"stale";
    ok &= CheckBool("invalid.endpoint.return",
                    session->Connect(endpoint, BaseTerminal(), &error), false);
    ok &= CheckBool("invalid.endpoint.state",
                    session->state() == SshSessionState::kFailed, true);
    ok &= CheckError("invalid.endpoint", error, SshStage::kConfig,
                     SshErrorSource::kConfig, L"host");
    ok &= CheckBool("invalid.endpoint.error_cleared",
                    error.detail.find(L"stale") == std::wstring::npos, true);

    endpoint = BaseEndpoint();
    SshTerminalConfig terminal = BaseTerminal();
    terminal.columns = 0;
    ok &= CheckBool("invalid.terminal.return",
                    session->Connect(endpoint, terminal, &error), false);
    ok &= CheckBool("invalid.terminal.state",
                    session->state() == SshSessionState::kFailed, true);
    ok &= CheckError("invalid.terminal", error, SshStage::kConfig,
                     SshErrorSource::kConfig, L"columns");

    session->Close();
    ok &= CheckBool("invalid.close",
                    session->state() == SshSessionState::kClosed, true);
    return ok;
}

bool TestStubs() {
    bool ok = true;
    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        return false;
    }

    SshError error;
    ok &= CheckBool("stub.authenticate.return",
                    session->Authenticate(SshAuthConfig{}, &error), false);
    ok &= CheckError("stub.authenticate", error, SshStage::kAuth,
                     SshErrorSource::kInternal, L"not connected");
    ok &= CheckBool("stub.authenticate.state",
                    session->state() == SshSessionState::kIdle, true);

    ok &= CheckBool("stub.shell.return", session->OpenShell(&error), false);
    ok &= CheckError("stub.shell", error, SshStage::kChannel,
                     SshErrorSource::kInternal, L"before authentication");
    ok &= CheckErrorCode("stub.shell", error, ERROR_INVALID_STATE);
    ok &= CheckBool("stub.shell.state",
                    session->state() == SshSessionState::kIdle, true);

    ok &= CheckBool("stub.resize.return",
                    session->Resize(100, 30, &error), false);
    ok &= CheckError("stub.resize", error, SshStage::kPty,
                     SshErrorSource::kInternal, L"shell is not open");
    ok &= CheckErrorCode("stub.resize", error, ERROR_INVALID_STATE);

    const SshPollResult poll = session->Poll(0, &error);
    ok &= CheckBool("stub.poll.stdout", poll.stdout_readable, false);
    ok &= CheckBool("stub.poll.stderr", poll.stderr_readable, false);
    ok &= CheckBool("stub.poll.writable", poll.writable, false);
    ok &= CheckBool("stub.poll.closed", poll.closed, false);
    ok &= CheckBool("stub.poll.timeout", poll.timeout, false);
    ok &= CheckError("stub.poll", error, SshStage::kIo,
                     SshErrorSource::kInternal, L"shell is not open");
    ok &= CheckErrorCode("stub.poll", error, ERROR_INVALID_STATE);

    char buffer[8]{};
    ok &= CheckSize("stub.read_stdout",
                    session->ReadStdout(buffer, sizeof(buffer), &error), 0);
    ok &= CheckError("stub.read_stdout", error, SshStage::kIo,
                     SshErrorSource::kInternal, L"shell is not open");
    ok &= CheckErrorCode("stub.read_stdout", error, ERROR_INVALID_STATE);
    ok &= CheckSize("stub.read_stderr",
                    session->ReadStderr(buffer, sizeof(buffer), &error), 0);
    ok &= CheckError("stub.read_stderr", error, SshStage::kIo,
                     SshErrorSource::kInternal, L"shell is not open");
    ok &= CheckErrorCode("stub.read_stderr", error, ERROR_INVALID_STATE);
    ok &= CheckBool("stub.write.return", session->Write("x", 1, &error), false);
    ok &= CheckError("stub.write", error, SshStage::kIo,
                     SshErrorSource::kInternal, L"shell is not open");
    ok &= CheckErrorCode("stub.write", error, ERROR_INVALID_STATE);

    std::string exec_output = "stale";
    bool exec_truncated = true;
    int exec_exit_status = 7;
    ok &= CheckBool(
        "stub.exec.idle.return",
        session->ExecuteReadOnlyCommand("echo hi", 64, &exec_output,
                                        &exec_truncated, &exec_exit_status,
                                        &error),
        false);
    ok &= CheckError("stub.exec.idle", error, SshStage::kChannel,
                     SshErrorSource::kInternal, L"shell is not open");
    ok &= CheckErrorCode("stub.exec.idle", error, ERROR_INVALID_STATE);
    ok &= CheckBool("stub.exec.idle.output_cleared", exec_output.empty(),
                    true);
    ok &= CheckBool("stub.exec.idle.truncated_reset", exec_truncated, false);
    ok &= CheckBool("stub.exec.idle.exit_reset", exec_exit_status == 0, true);
    ok &= CheckBool("stub.exec.idle.state",
                    session->state() == SshSessionState::kIdle, true);
    exec_output = "stale";
    exec_truncated = true;
    exec_exit_status = 7;
    ok &= CheckBool(
        "stub.exec.idle.timeout_return",
        session->ExecuteReadOnlyCommand("echo hi", 64, 500u, &exec_output,
                                        &exec_truncated, &exec_exit_status,
                                        &error),
        false);
    ok &= CheckError("stub.exec.idle.timeout", error, SshStage::kChannel,
                     SshErrorSource::kInternal, L"shell is not open");
    ok &= CheckErrorCode("stub.exec.idle.timeout", error, ERROR_INVALID_STATE);
    ok &= CheckBool("stub.exec.idle.timeout_output_cleared",
                    exec_output.empty(), true);
    ok &= CheckBool("stub.exec.idle.timeout_truncated_reset", exec_truncated,
                    false);
    ok &= CheckBool("stub.exec.idle.timeout_exit_reset", exec_exit_status == 0,
                    true);

    session->Close();
    ok &= CheckBool("stub.close.state",
                    session->state() == SshSessionState::kClosed, true);

    ok &= CheckBool("stub.closed.shell.return", session->OpenShell(&error),
                    false);
    ok &= CheckError("stub.closed.shell", error, SshStage::kChannel,
                     SshErrorSource::kInternal, L"after session close");
    ok &= CheckErrorCode("stub.closed.shell", error, ERROR_INVALID_STATE);
    ok &= CheckBool("stub.closed.resize.return",
                    session->Resize(100, 30, &error), false);
    ok &= CheckError("stub.closed.resize", error, SshStage::kPty,
                     SshErrorSource::kInternal, L"after session close");
    ok &= CheckBool("stub.closed.poll.closed",
                    session->Poll(0, &error).closed, false);
    ok &= CheckError("stub.closed.poll", error, SshStage::kIo,
                     SshErrorSource::kInternal, L"after session close");
    ok &= CheckSize("stub.closed.read_stdout",
                    session->ReadStdout(buffer, sizeof(buffer), &error), 0);
    ok &= CheckError("stub.closed.read_stdout", error, SshStage::kIo,
                     SshErrorSource::kInternal, L"after session close");
    ok &= CheckBool("stub.closed.write.return",
                    session->Write("x", 1, &error), false);
    ok &= CheckError("stub.closed.write", error, SshStage::kIo,
                     SshErrorSource::kInternal, L"after session close");
    ok &= CheckBool("stub.closed.state",
                    session->state() == SshSessionState::kClosed, true);
    exec_output = "stale";
    exec_truncated = true;
    exec_exit_status = 7;
    ok &= CheckBool(
        "stub.exec.closed.return",
        session->ExecuteReadOnlyCommand("echo hi", 64, &exec_output,
                                        &exec_truncated, &exec_exit_status,
                                        &error),
        false);
    ok &= CheckError("stub.exec.closed", error, SshStage::kChannel,
                     SshErrorSource::kInternal,
                     L"cannot exec a read-only command after session close");
    ok &= CheckErrorCode("stub.exec.closed", error, ERROR_INVALID_STATE);
    ok &= CheckBool("stub.exec.closed.output_cleared", exec_output.empty(),
                    true);
    ok &= CheckBool("stub.exec.closed.state",
                    session->state() == SshSessionState::kClosed, true);
    exec_output = "stale";
    exec_truncated = true;
    exec_exit_status = 7;
    ok &= CheckBool(
        "stub.exec.closed.timeout_return",
        session->ExecuteReadOnlyCommand("echo hi", 64, 500u, &exec_output,
                                        &exec_truncated, &exec_exit_status,
                                        &error),
        false);
    ok &= CheckError("stub.exec.closed.timeout", error, SshStage::kChannel,
                     SshErrorSource::kInternal,
                     L"cannot exec a read-only command after session close");
    ok &= CheckErrorCode("stub.exec.closed.timeout", error,
                         ERROR_INVALID_STATE);
    ok &= CheckBool("stub.exec.closed.timeout_output_cleared",
                    exec_output.empty(), true);
    ok &= CheckBool("stub.exec.closed.timeout_state",
                    session->state() == SshSessionState::kClosed, true);

    session->Close();
    ok &= CheckBool("stub.double_close.state",
                    session->state() == SshSessionState::kClosed, true);
    return ok;
}

bool TestPasswordStateErrors() {
    bool ok = true;
    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        return false;
    }

    SshAuthConfig auth;
    auth.password = L"secret";
    SshError error;
    ok &= CheckBool("password.idle.return",
                    session->Authenticate(auth, &error), false);
    ok &= CheckError("password.idle", error, SshStage::kAuth,
                     SshErrorSource::kInternal, L"not connected");
    ok &= CheckBool("password.idle.state",
                    session->state() == SshSessionState::kIdle, true);

    session->Close();
    ok &= CheckBool("password.closed.return",
                    session->Authenticate(auth, &error), false);
    ok &= CheckError("password.closed", error, SshStage::kAuth,
                     SshErrorSource::kInternal, L"not connected");
    ok &= CheckBool("password.closed.state",
                    session->state() == SshSessionState::kClosed, true);
    auth.ClearSecrets();
    return ok;
}

bool TestKeyboardInteractiveBridge() {
    bool ok = true;

    {
        int calls = 0;
        std::wstring seen_name;
        std::wstring seen_instruction;
        std::vector<std::wstring> seen_prompts;
        SshKeyboardInteractiveCallback callback =
            [&](const std::wstring& name, const std::wstring& instruction,
                const std::vector<std::wstring>& prompts,
                std::vector<std::wstring>* responses) {
                ++calls;
                seen_name = name;
                seen_instruction = instruction;
                seen_prompts = prompts;
                responses->assign(prompts.size(), L"päss");
                return true;
            };

        sutty::ssh::detail::KeyboardInteractiveContext context;
        context.callback = &callback;
        void* context_pointer = &context;
        void** abstract = &context_pointer;

        const char prompt_text[] = "Password: ";
        LIBSSH2_USERAUTH_KBDINT_PROMPT prompt{};
        prompt.text = reinterpret_cast<unsigned char*>(
            const_cast<char*>(prompt_text));
        prompt.length = sizeof(prompt_text) - 1;
        LIBSSH2_USERAUTH_KBDINT_RESPONSE response{};
        sutty::ssh::detail::KeyboardInteractiveCallback(
            "PAM", 3, "Verification", 12, 1, &prompt, &response, abstract);

        const std::string expected = "päss";
        ok &= CheckBool("kbd.one.failure_free", context.failure == nullptr,
                        true);
        ok &= CheckBool("kbd.one.callback", calls == 1, true);
        ok &= CheckBool("kbd.one.name", seen_name == L"PAM", true);
        ok &= CheckBool("kbd.one.instruction",
                        seen_instruction == L"Verification", true);
        ok &= CheckBool(
            "kbd.one.prompt",
            seen_prompts.size() == 1 && seen_prompts[0] == L"Password: ", true);
        ok &= CheckSize("kbd.one.length", response.length, expected.size());
        ok &= CheckBool(
            "kbd.one.text",
            response.text != nullptr &&
                std::string(response.text, response.length) == expected,
            true);
        if (response.text != nullptr) {
            SecureZeroMemory(response.text,
                             static_cast<std::size_t>(response.length) + 1);
            std::free(response.text);
        }
    }

    {
        int calls = 0;
        SshKeyboardInteractiveCallback callback =
            [&](const std::wstring&, const std::wstring&,
                const std::vector<std::wstring>& prompts,
                std::vector<std::wstring>* responses) {
                ++calls;
                if (prompts.size() == 3) {
                    responses->assign({L"a", L"", L"三"});
                }
                return true;
            };
        sutty::ssh::detail::KeyboardInteractiveContext context;
        context.callback = &callback;
        void* context_pointer = &context;
        void** abstract = &context_pointer;
        const char first[] = "first";
        const char third[] = "口令";
        LIBSSH2_USERAUTH_KBDINT_PROMPT prompts[3]{};
        prompts[0].text =
            reinterpret_cast<unsigned char*>(const_cast<char*>(first));
        prompts[0].length = sizeof(first) - 1;
        prompts[1].text = nullptr;
        prompts[1].length = 0;
        prompts[2].text =
            reinterpret_cast<unsigned char*>(const_cast<char*>(third));
        prompts[2].length = sizeof(third) - 1;
        LIBSSH2_USERAUTH_KBDINT_RESPONSE responses[3]{};
        sutty::ssh::detail::KeyboardInteractiveCallback(
            "PAM", 3, "Info", 4, 3, prompts, responses, abstract);

        ok &= CheckBool("kbd.three.failure_free",
                        context.failure == nullptr, true);
        ok &= CheckBool("kbd.three.callback", calls == 1, true);
        ok &= CheckBool(
            "kbd.three.first",
            responses[0].text != nullptr &&
                std::string(responses[0].text, responses[0].length) == "a",
            true);
        ok &= CheckBool(
            "kbd.three.empty",
            responses[1].text != nullptr && responses[1].length == 0 &&
                responses[1].text[0] == '\0',
            true);
        ok &= CheckBool(
            "kbd.three.third",
            responses[2].text != nullptr &&
                std::string(responses[2].text, responses[2].length) == "三",
            true);
        for (LIBSSH2_USERAUTH_KBDINT_RESPONSE& response : responses) {
            if (response.text != nullptr) {
                SecureZeroMemory(response.text,
                                 static_cast<std::size_t>(response.length) + 1);
                std::free(response.text);
                response.text = nullptr;
            }
        }
    }

    {
        int calls = 0;
        SshKeyboardInteractiveCallback callback =
            [&](const std::wstring&, const std::wstring&,
                const std::vector<std::wstring>&,
                std::vector<std::wstring>*) {
                ++calls;
                return true;
            };
        sutty::ssh::detail::KeyboardInteractiveContext context;
        context.callback = &callback;
        void* context_pointer = &context;
        void** abstract = &context_pointer;
        const unsigned char invalid_name[] = {0xFF};
        sutty::ssh::detail::KeyboardInteractiveCallback(
            reinterpret_cast<const char*>(invalid_name), 1, nullptr, 0, 0,
            nullptr, nullptr, abstract);
        ok &= CheckBool("kbd.invalid_name.failure",
                        context.failure != nullptr, true);
        ok &= CheckBool("kbd.invalid_name.not_called", calls == 0, true);
    }

    {
        int calls = 0;
        SshKeyboardInteractiveCallback callback =
            [&](const std::wstring&, const std::wstring&,
                const std::vector<std::wstring>&,
                std::vector<std::wstring>*) {
                ++calls;
                return true;
            };
        sutty::ssh::detail::KeyboardInteractiveContext context;
        context.callback = &callback;
        void* context_pointer = &context;
        void** abstract = &context_pointer;
        const unsigned char invalid_instruction[] = {0xFF};
        sutty::ssh::detail::KeyboardInteractiveCallback(
            "PAM", 3,
            reinterpret_cast<const char*>(invalid_instruction), 1, 0, nullptr,
            nullptr, abstract);
        ok &= CheckBool("kbd.invalid_instruction.failure",
                        context.failure != nullptr, true);
        ok &= CheckBool("kbd.invalid_instruction.not_called", calls == 0,
                        true);
    }

    {
        int calls = 0;
        bool empty = false;
        SshKeyboardInteractiveCallback callback =
            [&](const std::wstring&, const std::wstring&,
                const std::vector<std::wstring>& prompts,
                std::vector<std::wstring>* responses) {
                ++calls;
                empty = prompts.empty();
                responses->clear();
                return true;
            };
        sutty::ssh::detail::KeyboardInteractiveContext context;
        context.callback = &callback;
        void* context_pointer = &context;
        void** abstract = &context_pointer;
        sutty::ssh::detail::KeyboardInteractiveCallback(
            nullptr, 0, nullptr, 0, 0, nullptr, nullptr, abstract);
        ok &= CheckBool("kbd.zero.failure_free", context.failure == nullptr,
                        true);
        ok &= CheckBool("kbd.zero.callback", calls == 1, true);
        ok &= CheckBool("kbd.zero.empty_prompts", empty, true);
    }

    {
        int calls = 0;
        SshKeyboardInteractiveCallback callback =
            [&](const std::wstring&, const std::wstring&,
                const std::vector<std::wstring>&,
                std::vector<std::wstring>*) {
                ++calls;
                return false;
            };
        sutty::ssh::detail::KeyboardInteractiveContext context;
        context.callback = &callback;
        void* context_pointer = &context;
        void** abstract = &context_pointer;
        LIBSSH2_USERAUTH_KBDINT_PROMPT prompt{};
        LIBSSH2_USERAUTH_KBDINT_RESPONSE response{};
        sutty::ssh::detail::KeyboardInteractiveCallback(
            nullptr, 0, nullptr, 0, 1, &prompt, &response, abstract);
        ok &= CheckBool("kbd.reject.failure",
                        context.failure != nullptr, true);
        ok &= CheckBool("kbd.reject.callback", calls == 1, true);
        ok &= CheckBool("kbd.reject.no_buffer", response.text == nullptr,
                        true);
    }

    {
        SshKeyboardInteractiveCallback callback =
            [](const std::wstring&, const std::wstring&,
               const std::vector<std::wstring>&,
               std::vector<std::wstring>* responses) {
                responses->clear();
                return true;
            };
        sutty::ssh::detail::KeyboardInteractiveContext context;
        context.callback = &callback;
        void* context_pointer = &context;
        void** abstract = &context_pointer;
        LIBSSH2_USERAUTH_KBDINT_PROMPT prompt{};
        LIBSSH2_USERAUTH_KBDINT_RESPONSE response{};
        sutty::ssh::detail::KeyboardInteractiveCallback(
            nullptr, 0, nullptr, 0, 1, &prompt, &response, abstract);
        ok &= CheckBool(
            "kbd.mismatch.failure",
            context.failure != nullptr &&
                std::wstring(context.failure).find(L"mismatched") !=
                    std::wstring::npos,
            true);
        ok &= CheckBool("kbd.mismatch.no_buffer", response.text == nullptr,
                        true);
    }

    {
        int calls = 0;
        SshKeyboardInteractiveCallback callback =
            [&](const std::wstring&, const std::wstring&,
                const std::vector<std::wstring>&,
                std::vector<std::wstring>* responses) {
                ++calls;
                responses->assign(1, L"x");
                return true;
            };
        sutty::ssh::detail::KeyboardInteractiveContext context;
        context.callback = &callback;
        void* context_pointer = &context;
        void** abstract = &context_pointer;
        const unsigned char invalid_prompt[] = {0xFF};
        LIBSSH2_USERAUTH_KBDINT_PROMPT prompt{};
        prompt.text = const_cast<unsigned char*>(invalid_prompt);
        prompt.length = 1;
        LIBSSH2_USERAUTH_KBDINT_RESPONSE response{};
        sutty::ssh::detail::KeyboardInteractiveCallback(
            nullptr, 0, nullptr, 0, 1, &prompt, &response, abstract);
        ok &= CheckBool("kbd.invalid_prompt.failure",
                        context.failure != nullptr, true);
        ok &= CheckBool("kbd.invalid_prompt.not_called", calls == 0, true);
        ok &= CheckBool("kbd.invalid_prompt.no_buffer",
                        response.text == nullptr, true);
    }

    {
        SshKeyboardInteractiveCallback callback =
            [](const std::wstring&, const std::wstring&,
               const std::vector<std::wstring>&,
               std::vector<std::wstring>* responses) {
                responses->assign(1, std::wstring(1, static_cast<wchar_t>(0xD800)));
                return true;
            };
        sutty::ssh::detail::KeyboardInteractiveContext context;
        context.callback = &callback;
        void* context_pointer = &context;
        void** abstract = &context_pointer;
        LIBSSH2_USERAUTH_KBDINT_PROMPT prompt{};
        LIBSSH2_USERAUTH_KBDINT_RESPONSE response{};
        sutty::ssh::detail::KeyboardInteractiveCallback(
            nullptr, 0, nullptr, 0, 1, &prompt, &response, abstract);
        ok &= CheckBool("kbd.invalid_response.failure",
                        context.failure != nullptr, true);
        ok &= CheckBool("kbd.invalid_response.no_buffer",
                        response.text == nullptr, true);
    }

    {
        SshKeyboardInteractiveCallback callback =
            [](const std::wstring&, const std::wstring&,
               const std::vector<std::wstring>&,
               std::vector<std::wstring>*) -> bool {
                throw 1;
            };
        sutty::ssh::detail::KeyboardInteractiveContext context;
        context.callback = &callback;
        void* context_pointer = &context;
        void** abstract = &context_pointer;
        LIBSSH2_USERAUTH_KBDINT_PROMPT prompt{};
        LIBSSH2_USERAUTH_KBDINT_RESPONSE response{};
        sutty::ssh::detail::KeyboardInteractiveCallback(
            nullptr, 0, nullptr, 0, 1, &prompt, &response, abstract);
        ok &= CheckBool("kbd.throwing_callback.failure",
                        context.failure != nullptr, true);
        ok &= CheckBool("kbd.throwing_callback.no_buffer",
                        response.text == nullptr, true);
    }

    {
        int calls = 0;
        SshKeyboardInteractiveCallback callback =
            [&](const std::wstring&, const std::wstring&,
                const std::vector<std::wstring>&,
                std::vector<std::wstring>*) {
                ++calls;
                return true;
            };
        sutty::ssh::detail::KeyboardInteractiveContext context;
        context.callback = &callback;
        context.failure = L"prior failure";
        void* context_pointer = &context;
        void** abstract = &context_pointer;
        LIBSSH2_USERAUTH_KBDINT_PROMPT prompt{};
        LIBSSH2_USERAUTH_KBDINT_RESPONSE response{};
        char sentinel = '\0';
        response.text = &sentinel;
        response.length = 9;
        sutty::ssh::detail::KeyboardInteractiveCallback(
            nullptr, 0, nullptr, 0, 1, &prompt, &response, abstract);
        ok &= CheckBool("kbd.prior_failure.failure",
                        context.failure != nullptr, true);
        ok &= CheckBool("kbd.prior_failure.not_called", calls == 0, true);
        ok &= CheckBool("kbd.prior_failure.cleared",
                        response.text == nullptr && response.length == 0, true);
    }

    {
        sutty::ssh::detail::KeyboardInteractiveContext context;
        void* context_pointer = &context;
        void** abstract = &context_pointer;
        LIBSSH2_USERAUTH_KBDINT_PROMPT prompt{};
        LIBSSH2_USERAUTH_KBDINT_RESPONSE response{};
        sutty::ssh::detail::KeyboardInteractiveCallback(
            nullptr, 0, nullptr, 0, 1, &prompt, &response, abstract);
        ok &= CheckBool("kbd.missing_callback.failure",
                        context.failure != nullptr, true);
        ok &= CheckBool("kbd.missing_callback.no_buffer",
                        response.text == nullptr, true);
    }

    return ok;
}

bool TestRealConnect(bool* ran) {
    *ran = false;
    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    if (host.empty() || user.empty()) {
        return true;
    }

    const std::uint16_t port = EnvironmentPort();
    if (port == 0) {
        std::printf("real.port_invalid=1\n");
        return false;
    }
    *ran = true;

    SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = port;
    endpoint.user = user;
    endpoint.host_key_verifier = AcceptAnyHostKey();
    endpoint.connect_timeout_ms = 10000;

    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        return false;
    }
    SshError error;
    const bool connected =
        session->Connect(endpoint, BaseTerminal(), &error);
    bool ok = true;
    ok &= CheckBool("real.connect", connected, true);
    ok &= CheckBool("real.state",
                    session->state() == SshSessionState::kConnected,
                    true);
    ok &= CheckBool("real.error_ok", error.ok(), true);
    if (!connected) {
        std::printf("real.failure=%ls\n", sutty::ssh::FormatSshError(error).c_str());
    }

    SshError auth_error;
    SshAuthConfig empty_auth;
    ok &= CheckBool("real.empty_auth.return",
                    session->Authenticate(empty_auth, &auth_error), false);
    ok &= CheckError("real.empty_auth", auth_error, SshStage::kConfig,
                     SshErrorSource::kConfig, L"password");
    ok &= CheckBool("real.empty_auth.state",
                    session->state() == SshSessionState::kConnected, true);

    SshAuthConfig public_key;
    public_key.method = SshAuthMethod::kPublicKey;
    ok &= CheckBool("real.public_key_config.return",
                    session->Authenticate(public_key, &auth_error), false);
    ok &= CheckError("real.public_key_config", auth_error, SshStage::kConfig,
                     SshErrorSource::kConfig, L"private key path");
    ok &= CheckBool("real.public_key_config.state",
                    session->state() == SshSessionState::kConnected, true);

    session->Close();
    ok &= CheckBool("real.close",
                    session->state() == SshSessionState::kClosed, true);
    std::printf("real=1\n");
    return ok;
}

bool TestRealPassword(bool* ran) {
    *ran = false;
    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    std::wstring password = Environment(L"SUTTY_TEST_SSH_PASSWORD");
    if (host.empty() || user.empty() ||
        password.empty()) {
        return true;
    }

    const std::uint16_t port = EnvironmentPort();
    if (port == 0) {
        std::printf("real_auth.port_invalid=1\n");
        return false;
    }
    *ran = true;

    SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = port;
    endpoint.user = user;
    endpoint.host_key_verifier = AcceptAnyHostKey();
    endpoint.connect_timeout_ms = 10000;

    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        return false;
    }

    SshError error;
    const bool connected =
        session->Connect(endpoint, BaseTerminal(), &error);
    bool ok = true;
    ok &= CheckBool("real_auth.connect", connected, true);
    if (!connected) {
        std::printf("real_auth.connect_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        session->Close();
        return false;
    }

    SshAuthConfig empty_auth;
    ok &= CheckBool("real_auth.empty.return",
                    session->Authenticate(empty_auth, &error), false);
    ok &= CheckError("real_auth.empty", error, SshStage::kConfig,
                     SshErrorSource::kConfig, L"password");
    ok &= CheckBool("real_auth.empty.state",
                    session->state() == SshSessionState::kConnected, true);

    SshAuthConfig public_key;
    public_key.method = SshAuthMethod::kPublicKey;
    ok &= CheckBool("real_auth.public_key_config.return",
                    session->Authenticate(public_key, &error), false);
    ok &= CheckError("real_auth.public_key_config", error, SshStage::kConfig,
                     SshErrorSource::kConfig, L"private key path");
    ok &= CheckBool("real_auth.public_key_config.state",
                    session->state() == SshSessionState::kConnected, true);

    SshAuthConfig invalid_utf8;
    invalid_utf8.password.assign(1, static_cast<wchar_t>(0xD800));
    ok &= CheckBool("real_auth.invalid_utf8.return",
                    session->Authenticate(invalid_utf8, &error), false);
    ok &= CheckError("real_auth.invalid_utf8", error, SshStage::kAuth,
                     SshErrorSource::kConfig, L"UTF-8");
    ok &= CheckBool("real_auth.invalid_utf8.state",
                    session->state() == SshSessionState::kConnected, true);

    SshAuthConfig unicode_wrong;
    unicode_wrong.password = L"口令-WRONG";
    ok &= CheckBool("real_auth.unicode_wrong.return",
                    session->Authenticate(unicode_wrong, &error), false);
    ok &= CheckError("real_auth.unicode_wrong", error, SshStage::kAuth,
                     SshErrorSource::kLibssh2, nullptr);
    ok &= CheckBool("real_auth.unicode_wrong.state",
                    session->state() == SshSessionState::kConnected, true);

    SshAuthConfig wrong;
    wrong.password = L"WRONG_PASSWORD_MARKER";
    ok &= CheckBool("real_auth.wrong.return",
                    session->Authenticate(wrong, &error), false);
    ok &= CheckError("real_auth.wrong", error, SshStage::kAuth,
                     SshErrorSource::kLibssh2, nullptr);
    ok &= CheckBool(
        "real_auth.wrong.no_secret_leak",
        error.detail.find(L"WRONG_PASSWORD_MARKER") == std::wstring::npos,
        true);
    const std::wstring wrong_password_formatted =
        sutty::ssh::FormatSshError(error);
    ok &= CheckBool(
        "real_auth.wrong.no_secret_in_format",
        wrong_password_formatted.find(L"WRONG_PASSWORD_MARKER") ==
            std::wstring::npos,
        true);
    ok &= CheckBool("real_auth.wrong.state",
                    session->state() == SshSessionState::kConnected, true);

    SshAuthConfig good;
    good.password = password;
    ok &= CheckBool("real_auth.password.return",
                    session->Authenticate(good, &error), true);
    ok &= CheckBool("real_auth.password.state",
                    session->state() == SshSessionState::kAuthenticated, true);
    ok &= CheckBool("real_auth.password.error_ok", error.ok(), true);

    ok &= CheckBool("real_auth.repeat.return",
                    session->Authenticate(good, &error), true);
    ok &= CheckBool("real_auth.repeat.state",
                    session->state() == SshSessionState::kAuthenticated, true);

    session->Close();
    ok &= CheckBool("real_auth.close",
                    session->state() == SshSessionState::kClosed, true);

    good.ClearSecrets();
    if (!password.empty()) {
        SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
    }
    std::printf("real_auth=1\n");
    return ok;
}

bool TestRealShell(bool* ran) {
    *ran = false;
    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    std::wstring password = Environment(L"SUTTY_TEST_SSH_PASSWORD");
    if (host.empty() || user.empty() ||
        password.empty()) {
        return true;
    }

    const std::uint16_t port = EnvironmentPort();
    if (port == 0) {
        std::printf("real_shell.port_invalid=1\n");
        return false;
    }
    *ran = true;

    SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = port;
    endpoint.user = user;
    endpoint.host_key_verifier = AcceptAnyHostKey();
    endpoint.connect_timeout_ms = 10000;

    auto clear_password = [&]() {
        if (!password.empty()) {
            SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
        }
    };

    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        clear_password();
        return false;
    }

    SshError error;
    const bool connected =
        session->Connect(endpoint, BaseTerminal(), &error);
    bool ok = true;
    ok &= CheckBool("real_shell.connect", connected, true);
    if (!connected) {
        std::printf("real_shell.connect_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        session->Close();
        clear_password();
        return false;
    }

    SshAuthConfig auth;
    auth.password = password;
    auto clear_auth = [&]() {
        auth.ClearSecrets();
        clear_password();
    };

    const bool authenticated = session->Authenticate(auth, &error);
    ok &= CheckBool("real_shell.auth.return", authenticated, true);
    ok &= CheckBool("real_shell.auth.state",
                    session->state() == SshSessionState::kAuthenticated, true);
    if (!authenticated) {
        std::printf("real_shell.auth_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        session->Close();
        clear_auth();
        return false;
    }

    ok &= CheckBool("real_shell.open.return",
                    session->OpenShell(&error), true);
    ok &= CheckBool("real_shell.open.error_ok", error.ok(), true);
    ok &= CheckBool("real_shell.open.state",
                    session->state() == SshSessionState::kShell, true);
    ok &= CheckBool("real_shell.repeat.return",
                    session->OpenShell(&error), true);
    ok &= CheckBool("real_shell.repeat.state",
                    session->state() == SshSessionState::kShell, true);

    bool io_ok = true;
    auto drain_stdout = [&](std::string* output) {
        for (;;) {
            char buffer[1024];
            const std::size_t read =
                session->ReadStdout(buffer, sizeof(buffer), &error);
            if (!error.ok()) {
                return false;
            }
            if (read == 0) {
                return true;
            }
            if (output != nullptr) {
                output->append(buffer, read);
            }
        }
    };
    auto read_until = [&](const char* marker, std::string* output) {
        const ULONGLONG deadline = GetTickCount64() + 5000;
        while (GetTickCount64() < deadline) {
            const SshPollResult poll = session->Poll(200, &error);
            if (!error.ok()) {
                std::printf("real_shell.io.poll_failure=%ls\n",
                            sutty::ssh::FormatSshError(error).c_str());
                return false;
            }
            if (poll.closed) {
                return false;
            }
            if (!poll.stdout_readable) {
                continue;
            }
            char buffer[1024];
            const std::size_t read =
                session->ReadStdout(buffer, sizeof(buffer), &error);
            if (!error.ok()) {
                std::printf("real_shell.io.read_failure=%ls\n",
                            sutty::ssh::FormatSshError(error).c_str());
                return false;
            }
            if (read > 0) {
                output->append(buffer, read);
                if (output->find(marker) != std::string::npos) {
                    return true;
                }
            }
        }
        return false;
    };

    io_ok &= drain_stdout(nullptr);
    const std::string command = "printf 'SUTTY_A42_%s\\n' OK\n";
    io_ok &= CheckBool("real_shell.io.write.return",
                       session->Write(command.data(), command.size(), &error),
                       true);
    io_ok &= CheckBool("real_shell.io.write.error_ok", error.ok(), true);

    SshPollResult readable{};
    bool saw_readable = false;
    const ULONGLONG readable_deadline = GetTickCount64() + 5000;
    while (GetTickCount64() < readable_deadline) {
        readable = session->Poll(200, &error);
        io_ok &= CheckBool("real_shell.io.readable.error_ok", error.ok(), true);
        if (!error.ok() || readable.closed) {
            break;
        }
        if (readable.stdout_readable) {
            saw_readable = true;
            break;
        }
    }
    io_ok &= CheckBool("real_shell.io.poll.stdout_readable", saw_readable,
                       true);
    char first_buffer[256];
    const std::size_t first_read =
        session->ReadStdout(first_buffer, sizeof(first_buffer), &error);
    io_ok &= CheckBool("real_shell.io.poll.error_ok", error.ok(), true);
    io_ok &= CheckBool("real_shell.io.poll.does_not_consume", first_read > 0,
                       true);
    std::string shell_output(first_buffer, first_read);
    io_ok &= CheckBool("real_shell.io.command_output",
                       read_until("SUTTY_A42_OK", &shell_output), true);
    io_ok &= CheckBool("real_shell.io.command_output_visible",
                       shell_output.find("SUTTY_A42_OK") != std::string::npos,
                       true);

    const std::string cat_command =
        "printf 'SUTTY_CAT_%s\\n' OK | cat\n";
    io_ok &= CheckBool("real_shell.io.cat.write",
                       session->Write(cat_command.data(), cat_command.size(),
                                      &error),
                       true);
    std::string cat_output;
    io_ok &= CheckBool("real_shell.io.cat.output",
                       read_until("SUTTY_CAT_OK", &cat_output), true);
    io_ok &= CheckBool("real_shell.io.cat.output_visible",
                       cat_output.find("SUTTY_CAT_OK") != std::string::npos,
                       true);

    io_ok &= drain_stdout(nullptr);
    char drained_probe[16];
    io_ok &= CheckSize("real_shell.io.read.would_block",
                       session->ReadStdout(drained_probe,
                                           sizeof(drained_probe), &error),
                       0);
    io_ok &= CheckBool("real_shell.io.read.would_block.error_ok", error.ok(),
                       true);

    SshPollResult idle{};
    bool got_idle = false;
    ULONGLONG idle_elapsed = 0;
    for (int attempt = 0; attempt < 20; ++attempt) {
        const ULONGLONG started = GetTickCount64();
        idle = session->Poll(200, &error);
        idle_elapsed = GetTickCount64() - started;
        io_ok &= CheckBool("real_shell.io.idle.error_ok", error.ok(), true);
        if (!error.ok() || idle.closed) {
            break;
        }
        if (idle.timeout) {
            got_idle = true;
            break;
        }
        if (idle.stdout_readable && !drain_stdout(nullptr)) {
            break;
        }
    }
    io_ok &= CheckBool("real_shell.io.poll.timeout", got_idle, true);
    io_ok &= CheckBool("real_shell.io.poll.timeout_waited",
                       idle_elapsed >= 150, true);
    io_ok &= CheckBool("real_shell.io.poll.writable", idle.writable, true);

    const ULONGLONG zero_started = GetTickCount64();
    const SshPollResult zero = session->Poll(0, &error);
    const ULONGLONG zero_elapsed = GetTickCount64() - zero_started;
    io_ok &= CheckBool("real_shell.io.poll.zero.error_ok", error.ok(), true);
    io_ok &= CheckBool("real_shell.io.poll.zero.timeout", zero.timeout, false);
    io_ok &= CheckBool("real_shell.io.poll.zero.closed", zero.closed, false);
    io_ok &= CheckBool("real_shell.io.poll.zero.nonblocking",
                       zero_elapsed < 200, true);

    const ULONGLONG negative_started = GetTickCount64();
    const SshPollResult negative = session->Poll(-1, &error);
    const ULONGLONG negative_elapsed = GetTickCount64() - negative_started;
    io_ok &= CheckBool("real_shell.io.poll.negative.return",
                       negative.stdout_readable || negative.stderr_readable ||
                           negative.writable || negative.closed ||
                           negative.timeout,
                       false);
    io_ok &= CheckBool("real_shell.io.poll.negative.nonblocking",
                       negative_elapsed < 200, true);
    io_ok &= CheckError("real_shell.io.poll.negative", error, SshStage::kIo,
                        SshErrorSource::kConfig, L"negative");
    io_ok &= CheckErrorCode("real_shell.io.poll.negative", error,
                            ERROR_INVALID_PARAMETER);

    char probe[64];
    io_ok &= CheckSize("real_shell.io.read.zero_capacity",
                       session->ReadStdout(probe, 0, &error), 0);
    io_ok &= CheckBool("real_shell.io.read.zero_capacity.error_ok",
                       error.ok(), true);
    io_ok &= CheckSize("real_shell.io.read.null",
                       session->ReadStdout(nullptr, 1, &error), 0);
    io_ok &= CheckError("real_shell.io.read.null", error, SshStage::kIo,
                        SshErrorSource::kConfig, L"null");
    io_ok &= CheckErrorCode("real_shell.io.read.null", error,
                            ERROR_INVALID_PARAMETER);

    io_ok &= CheckBool("real_shell.io.write.zero",
                       session->Write(nullptr, 0, &error), true);
    io_ok &= CheckBool("real_shell.io.write.zero.error_ok", error.ok(), true);
    io_ok &= CheckBool("real_shell.io.write.null",
                       session->Write(nullptr, 1, &error), false);
    io_ok &= CheckError("real_shell.io.write.null", error, SshStage::kIo,
                        SshErrorSource::kConfig, L"null");
    io_ok &= CheckErrorCode("real_shell.io.write.null", error,
                            ERROR_INVALID_PARAMETER);

    char stderr_buffer[64];
    const std::size_t stderr_read =
        session->ReadStderr(stderr_buffer, sizeof(stderr_buffer), &error);
    io_ok &= CheckBool("real_shell.io.stderr.error_ok", error.ok(), true);
    io_ok &= CheckBool("real_shell.io.stderr.no_stdout_mix", stderr_read == 0,
                       true);

    ok &= io_ok;
    if (io_ok) {
        std::printf("real_shell_io=1\n");
    }

    bool resize_ok = true;
    auto run_pty_size = [&](const char* tag, const char* expected) {
        const std::string size_command =
            std::string("printf 'SIZE%s_%s\\n' ") + tag + " \"$(stty size)\"\n";
        resize_ok &= CheckBool((std::string("real_shell.resize.write.") + tag)
                                   .c_str(),
                               session->Write(size_command.data(),
                                              size_command.size(), &error),
                               true);
        std::string output;
        resize_ok &= CheckBool((std::string("real_shell.resize.output.") + tag)
                                   .c_str(),
                               read_until(expected, &output), true);
        return output;
    };

    resize_ok &= drain_stdout(nullptr);
    const std::string size_before = run_pty_size("0", "SIZE0_24 80");
    resize_ok &= CheckBool("real_shell.resize.initial_visible",
                           size_before.find("SIZE0_24 80") != std::string::npos,
                           true);

    resize_ok &= CheckBool("real_shell.resize.zero_columns.return",
                           session->Resize(0, 30, &error), false);
    resize_ok &= CheckError("real_shell.resize.zero_columns", error,
                            SshStage::kPty, SshErrorSource::kConfig,
                            L"zero");
    resize_ok &= CheckErrorCode("real_shell.resize.zero_columns", error,
                                ERROR_INVALID_PARAMETER);
    resize_ok &= CheckBool("real_shell.resize.zero_columns.state",
                           session->state() == SshSessionState::kShell, true);

    resize_ok &= CheckBool("real_shell.resize.zero_rows.return",
                           session->Resize(100, 0, &error), false);
    resize_ok &= CheckError("real_shell.resize.zero_rows", error,
                            SshStage::kPty, SshErrorSource::kConfig,
                            L"zero");
    resize_ok &= CheckErrorCode("real_shell.resize.zero_rows", error,
                                ERROR_INVALID_PARAMETER);
    resize_ok &= CheckBool("real_shell.resize.zero_rows.state",
                           session->state() == SshSessionState::kShell, true);

    resize_ok &= CheckBool("real_shell.resize.too_large.return",
                           session->Resize(0xFFFFFFFFu, 30, &error), false);
    resize_ok &= CheckError("real_shell.resize.too_large", error,
                            SshStage::kPty, SshErrorSource::kConfig,
                            L"large");
    resize_ok &= CheckErrorCode("real_shell.resize.too_large", error,
                                ERROR_INVALID_PARAMETER);
    resize_ok &= CheckBool("real_shell.resize.too_large.state",
                           session->state() == SshSessionState::kShell, true);

    const std::string size_after_failures = run_pty_size("2", "SIZE2_24 80");
    resize_ok &= CheckBool(
        "real_shell.resize.failure_does_not_change_remote",
        size_after_failures.find("SIZE2_24 80") != std::string::npos, true);

    resize_ok &= CheckBool("real_shell.resize.return",
                           session->Resize(100, 30, &error), true);
    resize_ok &= CheckBool("real_shell.resize.error_ok", error.ok(), true);
    resize_ok &= CheckBool("real_shell.resize.state",
                           session->state() == SshSessionState::kShell, true);
    const std::string size_after = run_pty_size("1", "SIZE1_30 100");
    resize_ok &= CheckBool("real_shell.resize.remote_visible",
                           size_after.find("SIZE1_30 100") != std::string::npos,
                           true);

    resize_ok &= CheckBool("real_shell.resize.second.return",
                           session->Resize(120, 40, &error), true);
    const std::string size_second = run_pty_size("3", "SIZE3_40 120");
    resize_ok &= CheckBool("real_shell.resize.second.remote_visible",
                           size_second.find("SIZE3_40 120") !=
                               std::string::npos,
                           true);

    resize_ok &= drain_stdout(nullptr);
    resize_ok &= CheckBool("real_shell.eof.write",
                           session->Write("exit\n", 5, &error), true);
    bool eof_closed = false;
    const ULONGLONG eof_deadline = GetTickCount64() + 5000;
    while (GetTickCount64() < eof_deadline) {
        const SshPollResult poll = session->Poll(200, &error);
        resize_ok &= CheckBool("real_shell.eof.poll.error_ok", error.ok(),
                               true);
        if (!error.ok()) {
            break;
        }
        if (poll.closed) {
            eof_closed = true;
            break;
        }
        if (poll.stdout_readable && !drain_stdout(nullptr)) {
            break;
        }
    }
    resize_ok &= CheckBool("real_shell.eof.closed", eof_closed, true);
    resize_ok &= CheckBool("real_shell.eof.state_still_shell",
                           session->state() == SshSessionState::kShell, true);

    char eof_buffer[16];
    resize_ok &= CheckSize("real_shell.eof.read_stdout",
                           session->ReadStdout(eof_buffer, sizeof(eof_buffer),
                                               &error),
                           0);
    resize_ok &= CheckBool("real_shell.eof.read_stdout.error_ok", error.ok(),
                           true);
    resize_ok &= CheckSize("real_shell.eof.read_stderr",
                           session->ReadStderr(eof_buffer, sizeof(eof_buffer),
                                               &error),
                           0);
    resize_ok &= CheckBool("real_shell.eof.read_stderr.error_ok", error.ok(),
                           true);

    ok &= resize_ok;
    if (resize_ok) {
        std::printf("real_shell_resize_eof=1\n");
    }

    session->Close();
    ok &= CheckBool("real_shell.close",
                    session->state() == SshSessionState::kClosed, true);
    session->Close();
    ok &= CheckBool("real_shell.close.idempotent",
                    session->state() == SshSessionState::kClosed, true);
    const SshPollResult closed_poll = session->Poll(0, &error);
    ok &= CheckBool("real_shell.closed.poll.flags",
                    closed_poll.stdout_readable ||
                        closed_poll.stderr_readable || closed_poll.writable ||
                        closed_poll.closed || closed_poll.timeout,
                    false);
    ok &= CheckError("real_shell.closed.poll", error, SshStage::kIo,
                     SshErrorSource::kInternal, L"after session close");
    ok &= CheckErrorCode("real_shell.closed.poll", error,
                         ERROR_INVALID_STATE);
    ok &= CheckBool("real_shell.closed.resize.return",
                    session->Resize(80, 24, &error), false);
    ok &= CheckError("real_shell.closed.resize", error, SshStage::kPty,
                     SshErrorSource::kInternal, L"after session close");
    ok &= CheckErrorCode("real_shell.closed.resize", error,
                         ERROR_INVALID_STATE);

    clear_auth();
    std::printf("real_shell=1\n");
    return ok;
}

bool TestRealPtyDenied(bool* ran) {
    *ran = false;
    const std::wstring denied_port_text =
        Environment(L"SUTTY_TEST_SSH_PTY_DENIED_PORT");
    if (denied_port_text.empty()) {
        return true;
    }

    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    std::wstring password = Environment(L"SUTTY_TEST_SSH_PASSWORD");
    if (host.empty() || user.empty() ||
        password.empty()) {
        return true;
    }

    const std::uint16_t port =
        EnvironmentPortValue(L"SUTTY_TEST_SSH_PTY_DENIED_PORT", 0);
    if (port == 0) {
        std::printf("real_pty_denied.port_invalid=1\n");
        return false;
    }
    *ran = true;

    SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = port;
    endpoint.user = user;
    endpoint.host_key_verifier = AcceptAnyHostKey();
    endpoint.connect_timeout_ms = 10000;

    auto clear_password = [&]() {
        if (!password.empty()) {
            SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
        }
    };

    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        clear_password();
        return false;
    }

    SshError error;
    bool ok = true;
    const bool connected =
        session->Connect(endpoint, BaseTerminal(), &error);
    ok &= CheckBool("real_pty_denied.connect", connected, true);
    if (!connected) {
        std::printf("real_pty_denied.connect_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        session->Close();
        clear_password();
        return false;
    }

    SshAuthConfig auth;
    auth.password = password;
    auto clear_auth = [&]() {
        auth.ClearSecrets();
        clear_password();
    };

    const bool authenticated = session->Authenticate(auth, &error);
    ok &= CheckBool("real_pty_denied.auth.return", authenticated, true);
    ok &= CheckBool("real_pty_denied.auth.state",
                    session->state() == SshSessionState::kAuthenticated, true);
    if (!authenticated) {
        std::printf("real_pty_denied.auth_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        session->Close();
        clear_auth();
        return false;
    }

    ok &= CheckBool("real_pty_denied.open.return",
                    session->OpenShell(&error), false);
    ok &= CheckError("real_pty_denied.open", error, SshStage::kPty,
                     SshErrorSource::kLibssh2, L"pty request failed");
    ok &= CheckBool("real_pty_denied.open.state",
                    session->state() == SshSessionState::kAuthenticated, true);

    ok &= CheckBool("real_pty_denied.retry.return",
                    session->OpenShell(&error), false);
    ok &= CheckBool("real_pty_denied.retry.state",
                    session->state() == SshSessionState::kAuthenticated, true);

    session->Close();
    ok &= CheckBool("real_pty_denied.close",
                    session->state() == SshSessionState::kClosed, true);

    clear_auth();
    std::printf("real_pty_denied=1\n");
    return ok;
}

bool TestRealKeyboardInteractive(bool* ran) {
    *ran = false;
    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    std::wstring password = Environment(L"SUTTY_TEST_SSH_PASSWORD");
    if (host.empty() || user.empty() ||
        password.empty()) {
        return true;
    }

    const std::uint16_t port = EnvironmentPort();
    if (port == 0) {
        std::printf("real_keyboard.port_invalid=1\n");
        return false;
    }
    *ran = true;

    SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = port;
    endpoint.user = user;
    endpoint.host_key_verifier = AcceptAnyHostKey();
    endpoint.connect_timeout_ms = 10000;

    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        return false;
    }
    SshError error;
    if (!session->Connect(endpoint, BaseTerminal(), &error)) {
        std::printf("real_keyboard.connect_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        session->Close();
        return false;
    }

    bool ok = true;
    SshAuthConfig missing;
    missing.method = SshAuthMethod::kKeyboardInteractive;
    ok &= CheckBool("real_keyboard.missing.return",
                    session->Authenticate(missing, &error), false);
    ok &= CheckError("real_keyboard.missing", error, SshStage::kConfig,
                     SshErrorSource::kConfig, L"callback");
    ok &= CheckBool("real_keyboard.missing.state",
                    session->state() == SshSessionState::kConnected, true);

    int wrong_calls = 0;
    SshAuthConfig wrong;
    wrong.method = SshAuthMethod::kKeyboardInteractive;
    wrong.keyboard_interactive = [&](
        const std::wstring&, const std::wstring&,
        const std::vector<std::wstring>& prompts,
        std::vector<std::wstring>* responses) {
        ++wrong_calls;
        responses->assign(prompts.size(), L"WRONG_KBD_MARKER");
        return true;
    };
    ok &= CheckBool("real_keyboard.wrong.return",
                    session->Authenticate(wrong, &error), false);
    ok &= CheckError("real_keyboard.wrong", error, SshStage::kAuth,
                     SshErrorSource::kLibssh2, nullptr);
    ok &= CheckBool("real_keyboard.wrong.callback_called", wrong_calls >= 1,
                    true);
    ok &= CheckBool(
        "real_keyboard.wrong.no_secret_leak",
        error.detail.find(L"WRONG_KBD_MARKER") == std::wstring::npos, true);
    const std::wstring wrong_keyboard_formatted =
        sutty::ssh::FormatSshError(error);
    ok &= CheckBool(
        "real_keyboard.wrong.no_secret_in_format",
        wrong_keyboard_formatted.find(L"WRONG_KBD_MARKER") ==
            std::wstring::npos,
        true);
    ok &= CheckBool("real_keyboard.wrong.state",
                    session->state() == SshSessionState::kConnected, true);

    SshAuthConfig rejected;
    rejected.method = SshAuthMethod::kKeyboardInteractive;
    rejected.keyboard_interactive = [](
        const std::wstring&, const std::wstring&,
        const std::vector<std::wstring>&,
        std::vector<std::wstring>*) {
        return false;
    };
    ok &= CheckBool("real_keyboard.rejected.return",
                    session->Authenticate(rejected, &error), false);
    ok &= CheckError("real_keyboard.rejected", error, SshStage::kAuth,
                     SshErrorSource::kInternal, L"rejected");
    ok &= CheckBool("real_keyboard.rejected.state",
                    session->state() == SshSessionState::kConnected, true);

    int good_calls = 0;
    int good_zero_prompt_calls = 0;
    std::size_t good_prompts = 0;
    bool reentrant_called = false;
    bool reentrant_return = true;
    bool reentrant_state_visible = false;
    SshError reentrant_error;
    SshAuthConfig good;
    good.method = SshAuthMethod::kKeyboardInteractive;
    good.keyboard_interactive = [&](
        const std::wstring&, const std::wstring&,
        const std::vector<std::wstring>& prompts,
        std::vector<std::wstring>* responses) {
        ++good_calls;
        if (!reentrant_called) {
            reentrant_called = true;
            reentrant_state_visible =
                session->state() == SshSessionState::kAuthenticating;
            SshAuthConfig nested;
            reentrant_return =
                session->Authenticate(nested, &reentrant_error);
        }
        if (prompts.empty()) {
            ++good_zero_prompt_calls;
        }
        if (prompts.size() > good_prompts) {
            good_prompts = prompts.size();
        }
        responses->assign(prompts.size(), password);
        return true;
    };
    ok &= CheckBool("real_keyboard.good.return",
                    session->Authenticate(good, &error), true);
    ok &= CheckBool("real_keyboard.good.state",
                    session->state() == SshSessionState::kAuthenticated, true);
    ok &= CheckBool("real_keyboard.good.error_ok", error.ok(), true);
    ok &= CheckBool("real_keyboard.good.callback_called", good_calls >= 1,
                    true);
    ok &= CheckBool("real_keyboard.reentrant.called", reentrant_called, true);
    ok &= CheckBool("real_keyboard.reentrant.state_visible",
                    reentrant_state_visible, true);
    ok &= CheckBool("real_keyboard.reentrant.return", reentrant_return, false);
    ok &= CheckError("real_keyboard.reentrant", reentrant_error,
                     SshStage::kAuth, SshErrorSource::kInternal,
                     L"in progress");
    ok &= CheckBool("real_keyboard.reentrant.outer_success",
                    session->state() == SshSessionState::kAuthenticated, true);
    std::printf("real_keyboard.prompts=%llu zero=%d\n",
                static_cast<unsigned long long>(good_prompts),
                good_zero_prompt_calls);

    const int good_calls_before_repeat = good_calls;
    ok &= CheckBool("real_keyboard.repeat.return",
                    session->Authenticate(good, &error), true);
    ok &= CheckBool("real_keyboard.repeat.state",
                    session->state() == SshSessionState::kAuthenticated, true);
    ok &= CheckBool("real_keyboard.repeat.no_callback",
                    good_calls == good_calls_before_repeat, true);

    session->Close();
    ok &= CheckBool("real_keyboard.close",
                    session->state() == SshSessionState::kClosed, true);
    if (!password.empty()) {
        SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
    }
    std::printf("real_keyboard=1\n");
    return ok;
}

bool TestRealAuthTimeout(bool* ran) {
    *ran = false;
    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    std::wstring password = Environment(L"SUTTY_TEST_SSH_PASSWORD");
    if (host.empty() || user.empty() ||
        password.empty()) {
        return true;
    }

    const std::uint16_t port = EnvironmentPort();
    if (port == 0) {
        std::printf("real_timeout.port_invalid=1\n");
        return false;
    }
    *ran = true;

    constexpr unsigned kTimeoutBudgetMs = 2000;
    SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = port;
    endpoint.user = user;
    endpoint.host_key_verifier = AcceptAnyHostKey();
    endpoint.connect_timeout_ms = kTimeoutBudgetMs;

    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        return false;
    }
    SshError error;
    if (!session->Connect(endpoint, BaseTerminal(), &error)) {
        std::printf("real_timeout.connect_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        session->Close();
        return false;
    }

    // Let the transport's absolute deadline expire before Authenticate. This
    // must be rejected by the begin() budget guard before any credential call.
    Sleep(kTimeoutBudgetMs + 300);

    SshAuthConfig auth;
    auth.password = password;
    bool ok = true;
    ok &= CheckBool("real_timeout.return",
                    session->Authenticate(auth, &error), false);
    ok &= CheckError("real_timeout", error, SshStage::kTimeout,
                     SshErrorSource::kInternal, L"deadline");
    ok &= CheckBool("real_timeout.code", error.code == ERROR_TIMEOUT, true);
    ok &= CheckBool("real_timeout.state",
                    session->state() == SshSessionState::kFailed, true);

    SshError retry_error;
    ok &= CheckBool("real_timeout.retry",
                    session->Authenticate(auth, &retry_error), false);
    ok &= CheckError("real_timeout.retry_error", retry_error,
                     SshStage::kAuth, SshErrorSource::kInternal,
                     L"not connected");
    ok &= CheckBool("real_timeout.retry_state",
                    session->state() == SshSessionState::kFailed, true);

    session->Close();
    ok &= CheckBool("real_timeout.close",
                    session->state() == SshSessionState::kClosed, true);

    auth.ClearSecrets();
    if (!password.empty()) {
        SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
    }
    std::printf("real_timeout.code=%d\n", error.code);
    std::printf("real_timeout=1\n");
    return ok;
}

bool TestRealAuthStall(bool* ran) {
    *ran = false;
    const std::wstring host = Environment(L"SUTTY_TEST_SSH_STALL_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_STALL_USER");
    std::wstring password = Environment(L"SUTTY_TEST_SSH_STALL_PASSWORD");
    if (host.empty() || user.empty() ||
        password.empty()) {
        return true;
    }

    const std::wstring port_text = Environment(L"SUTTY_TEST_SSH_STALL_PORT");
    wchar_t* end = nullptr;
    const unsigned long port_value =
        std::wcstoul(port_text.c_str(), &end, 10);
    if (port_text.empty() || end == port_text.c_str() || *end != L'\0' ||
        port_value == 0 || port_value > 65535) {
        std::printf("real_auth_stall.port_invalid=1\n");
        return false;
    }
    *ran = true;

    SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = static_cast<std::uint16_t>(port_value);
    endpoint.user = user;
    endpoint.host_key_verifier = AcceptAnyHostKey();
    endpoint.connect_timeout_ms = 2000;

    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        return false;
    }
    SshError error;
    if (!session->Connect(endpoint, BaseTerminal(), &error)) {
        std::printf("real_auth_stall.connect_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        session->Close();
        return false;
    }

    SshAuthConfig auth;
    auth.password = password;
    bool ok = true;
    ok &= CheckBool("real_auth_stall.return",
                    session->Authenticate(auth, &error), false);
    ok &= CheckError("real_auth_stall", error, SshStage::kTimeout,
                     SshErrorSource::kLibssh2, nullptr);
    const bool timeout_code =
        error.code == LIBSSH2_ERROR_TIMEOUT ||
        error.code == LIBSSH2_ERROR_SOCKET_TIMEOUT;
    ok &= CheckBool("real_auth_stall.code", timeout_code, true);
    const std::wstring formatted = sutty::ssh::FormatSshError(error);
    ok &= CheckBool(
        "real_auth_stall.no_secret",
        error.detail.find(password) == std::wstring::npos &&
            formatted.find(password) == std::wstring::npos,
        true);
    ok &= CheckBool("real_auth_stall.state",
                    session->state() == SshSessionState::kFailed, true);

    SshError retry_error;
    ok &= CheckBool("real_auth_stall.retry",
                    session->Authenticate(auth, &retry_error), false);
    ok &= CheckError("real_auth_stall.retry_error", retry_error,
                     SshStage::kAuth, SshErrorSource::kInternal,
                     L"not connected");
    ok &= CheckBool("real_auth_stall.retry_state",
                    session->state() == SshSessionState::kFailed, true);

    session->Close();
    ok &= CheckBool("real_auth_stall.close",
                    session->state() == SshSessionState::kClosed, true);

    auth.ClearSecrets();
    if (!password.empty()) {
        SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
    }
    std::printf("real_auth_stall.code=%d\n", error.code);
    std::printf("real_auth_stall=1\n");
    return ok;
}

bool TestRealAuthDrop(bool* ran) {
    *ran = false;
    const std::wstring host = Environment(L"SUTTY_TEST_SSH_DROP_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_DROP_USER");
    std::wstring password = Environment(L"SUTTY_TEST_SSH_DROP_PASSWORD");
    if (host.empty() || user.empty() ||
        password.empty()) {
        return true;
    }

    const std::wstring port_text = Environment(L"SUTTY_TEST_SSH_DROP_PORT");
    wchar_t* end = nullptr;
    const unsigned long port_value =
        std::wcstoul(port_text.c_str(), &end, 10);
    if (port_text.empty() || end == port_text.c_str() || *end != L'\0' ||
        port_value == 0 || port_value > 65535) {
        std::printf("real_auth_drop.port_invalid=1\n");
        return false;
    }
    *ran = true;

    SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = static_cast<std::uint16_t>(port_value);
    endpoint.user = user;
    endpoint.host_key_verifier = AcceptAnyHostKey();
    endpoint.connect_timeout_ms = 5000;

    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        return false;
    }
    SshError error;
    if (!session->Connect(endpoint, BaseTerminal(), &error)) {
        std::printf("real_auth_drop.connect_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        session->Close();
        return false;
    }

    SshAuthConfig auth;
    auth.password = password;
    bool ok = true;
    ok &= CheckBool("real_auth_drop.return",
                    session->Authenticate(auth, &error), false);
    ok &= CheckError("real_auth_drop", error, SshStage::kIo,
                     SshErrorSource::kLibssh2, nullptr);
    const bool timeout_code =
        error.code == LIBSSH2_ERROR_TIMEOUT ||
        error.code == LIBSSH2_ERROR_SOCKET_TIMEOUT;
    ok &= CheckBool("real_auth_drop.non_timeout_code",
                    error.code != 0 && !timeout_code, true);
    const std::wstring formatted = sutty::ssh::FormatSshError(error);
    ok &= CheckBool(
        "real_auth_drop.no_secret",
        error.detail.find(password) == std::wstring::npos &&
            formatted.find(password) == std::wstring::npos,
        true);
    ok &= CheckBool("real_auth_drop.state",
                    session->state() == SshSessionState::kFailed, true);

    SshError retry_error;
    ok &= CheckBool("real_auth_drop.retry",
                    session->Authenticate(auth, &retry_error), false);
    ok &= CheckError("real_auth_drop.retry_error", retry_error,
                     SshStage::kAuth, SshErrorSource::kInternal,
                     L"not connected");
    ok &= CheckBool("real_auth_drop.retry_state",
                    session->state() == SshSessionState::kFailed, true);

    session->Close();
    ok &= CheckBool("real_auth_drop.close",
                    session->state() == SshSessionState::kClosed, true);

    auth.ClearSecrets();
    if (!password.empty()) {
        SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
    }
    std::printf("real_auth_drop.code=%d\n", error.code);
    std::printf("real_auth_drop=1\n");
    return ok;
}

bool TestRealPublicKey(bool* ran) {
    *ran = false;
    if (!Environment(L"SUTTY_TEST_SSH_PUBKEY_DISABLED").empty()) {
        return true;
    }
    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    const std::wstring key = Environment(L"SUTTY_TEST_SSH_KEY");
    const std::wstring encrypted_key =
        Environment(L"SUTTY_TEST_SSH_ENCRYPTED_KEY");
    std::wstring passphrase =
        Environment(L"SUTTY_TEST_SSH_KEY_PASSPHRASE");
    if (host.empty() || user.empty() || key.empty()) {
        return true;
    }

    const std::uint16_t port = EnvironmentPort();
    if (port == 0) {
        std::printf("real_pubkey.port_invalid=1\n");
        return false;
    }
    *ran = true;

    SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = port;
    endpoint.user = user;
    endpoint.host_key_verifier = AcceptAnyHostKey();
    endpoint.connect_timeout_ms = 10000;

    bool ok = true;
    auto connect = [&]() -> std::unique_ptr<sutty::ssh::SshSession> {
        auto session = sutty::ssh::CreateSshSession();
        if (!session) {
            return nullptr;
        }
        SshError connect_error;
        if (!session->Connect(endpoint, BaseTerminal(), &connect_error)) {
            std::printf("real_pubkey.connect_failure=%ls\n",
                        sutty::ssh::FormatSshError(connect_error).c_str());
            return nullptr;
        }
        return session;
    };

    auto plain = connect();
    if (!plain) {
        return false;
    }

    SshError error;
    SshAuthConfig invalid_path;
    invalid_path.method = SshAuthMethod::kPublicKey;
    invalid_path.private_key_path.assign(1, static_cast<wchar_t>(0xD800));
    ok &= CheckBool("real_pubkey.invalid_path.return",
                    plain->Authenticate(invalid_path, &error), false);
    ok &= CheckError("real_pubkey.invalid_path", error, SshStage::kAuth,
                     SshErrorSource::kConfig, L"private key path");
    ok &= CheckBool("real_pubkey.invalid_path.state",
                    plain->state() == SshSessionState::kConnected, true);

    SshAuthConfig invalid_public_path;
    invalid_public_path.method = SshAuthMethod::kPublicKey;
    invalid_public_path.private_key_path = key;
    invalid_public_path.public_key_path.assign(
        1, static_cast<wchar_t>(0xD800));
    ok &= CheckBool("real_pubkey.invalid_public_path.return",
                    plain->Authenticate(invalid_public_path, &error), false);
    ok &= CheckError("real_pubkey.invalid_public_path", error,
                     SshStage::kAuth, SshErrorSource::kConfig,
                     L"public key path");
    ok &= CheckBool("real_pubkey.invalid_public_path.state",
                    plain->state() == SshSessionState::kConnected, true);

    SshAuthConfig plain_auth;
    plain_auth.method = SshAuthMethod::kPublicKey;
    plain_auth.private_key_path = key;
    const bool plain_ok = plain->Authenticate(plain_auth, &error);
    ok &= CheckBool("real_pubkey.plain.return", plain_ok, true);
    if (!plain_ok) {
        std::printf("real_pubkey.plain_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
    }
    ok &= CheckBool("real_pubkey.plain.state",
                    plain->state() == SshSessionState::kAuthenticated, true);
    ok &= CheckBool("real_pubkey.plain.error_ok", error.ok(), true);
    ok &= CheckBool("real_pubkey.plain.repeat",
                    plain->Authenticate(plain_auth, &error), true);
    ok &= CheckBool("real_pubkey.plain.repeat_state",
                    plain->state() == SshSessionState::kAuthenticated, true);
    plain->Close();
    ok &= CheckBool("real_pubkey.plain.close",
                    plain->state() == SshSessionState::kClosed, true);

    // An empty .pub file must take the derive-from-private-key path instead of
    // passing a non-null pointer with zero length into libssh2.
    wchar_t temp_dir[MAX_PATH]{};
    const DWORD temp_length =
        GetTempPathW(static_cast<DWORD>(std::size(temp_dir)), temp_dir);
    if (temp_length > 0 && temp_length < std::size(temp_dir)) {
        const std::wstring empty_public =
            std::wstring(temp_dir) + L"sutty-empty-public-" +
            std::to_wstring(GetCurrentProcessId()) + L".pub";
        HANDLE empty_file =
            CreateFileW(empty_public.c_str(), GENERIC_WRITE, 0, nullptr,
                        CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
        const bool created = empty_file != INVALID_HANDLE_VALUE;
        if (created) {
            CloseHandle(empty_file);
        }
        ok &= CheckBool("real_pubkey.empty_public.created", created, true);
        if (created) {
            auto derived = connect();
            if (derived) {
                SshAuthConfig derived_auth;
                derived_auth.method = SshAuthMethod::kPublicKey;
                derived_auth.private_key_path = key;
                derived_auth.public_key_path = empty_public;
                const bool derived_ok =
                    derived->Authenticate(derived_auth, &error);
                ok &= CheckBool("real_pubkey.empty_public.return", derived_ok,
                                true);
                if (!derived_ok) {
                    std::printf("real_pubkey.empty_public_failure=%ls\n",
                                sutty::ssh::FormatSshError(error).c_str());
                }
                ok &= CheckBool("real_pubkey.empty_public.state",
                                derived->state() ==
                                    SshSessionState::kAuthenticated,
                                true);
                derived_auth.ClearSecrets();
                derived->Close();
            } else {
                ok = false;
            }
            DeleteFileW(empty_public.c_str());
        }
    }

    bool encrypted_ran = false;
    if (!encrypted_key.empty() && !passphrase.empty()) {
        encrypted_ran = true;
        auto encrypted = connect();
        if (!encrypted) {
            return false;
        }
        SshAuthConfig encrypted_auth;
        encrypted_auth.method = SshAuthMethod::kPublicKey;
        encrypted_auth.private_key_path = encrypted_key;
        encrypted_auth.public_key_path = encrypted_key + L".pub";
        encrypted_auth.passphrase = passphrase;
        ok &= CheckBool("real_pubkey.encrypted.return",
                        encrypted->Authenticate(encrypted_auth, &error),
                        true);
        ok &= CheckBool("real_pubkey.encrypted.state",
                        encrypted->state() == SshSessionState::kAuthenticated,
                        true);
        ok &= CheckBool("real_pubkey.encrypted.error_ok", error.ok(), true);
        encrypted_auth.ClearSecrets();
        encrypted->Close();
        ok &= CheckBool("real_pubkey.encrypted.close",
                        encrypted->state() == SshSessionState::kClosed, true);

        auto wrong = connect();
        if (!wrong) {
            return false;
        }
        SshAuthConfig wrong_auth;
        wrong_auth.method = SshAuthMethod::kPublicKey;
        wrong_auth.private_key_path = encrypted_key;
        wrong_auth.public_key_path = encrypted_key + L".pub";
        wrong_auth.passphrase = L"WRONG_PASSPHRASE_MARKER";
        ok &= CheckBool("real_pubkey.wrong_passphrase.return",
                        wrong->Authenticate(wrong_auth, &error), false);
        ok &= CheckError("real_pubkey.wrong_passphrase", error, SshStage::kAuth,
                         SshErrorSource::kLibssh2, nullptr);
        ok &= CheckBool(
            "real_pubkey.wrong_passphrase.no_secret_leak",
            error.detail.find(L"WRONG_PASSPHRASE_MARKER") ==
                std::wstring::npos,
            true);
        const std::wstring wrong_passphrase_formatted =
            sutty::ssh::FormatSshError(error);
        ok &= CheckBool(
            "real_pubkey.wrong_passphrase.no_secret_in_format",
            wrong_passphrase_formatted.find(L"WRONG_PASSPHRASE_MARKER") ==
                std::wstring::npos,
            true);
        ok &= CheckBool("real_pubkey.wrong_passphrase.state",
                        wrong->state() == SshSessionState::kConnected, true);
        wrong_auth.ClearSecrets();
        wrong->Close();

        auto invalid_passphrase = connect();
        if (!invalid_passphrase) {
            return false;
        }
        SshAuthConfig invalid_auth;
        invalid_auth.method = SshAuthMethod::kPublicKey;
        invalid_auth.private_key_path = encrypted_key;
        invalid_auth.passphrase.assign(1, static_cast<wchar_t>(0xD800));
        ok &= CheckBool("real_pubkey.invalid_passphrase.return",
                        invalid_passphrase->Authenticate(invalid_auth, &error),
                        false);
        ok &= CheckError("real_pubkey.invalid_passphrase", error,
                         SshStage::kAuth, SshErrorSource::kConfig, L"passphrase");
        ok &= CheckBool("real_pubkey.invalid_passphrase.state",
                        invalid_passphrase->state() ==
                            SshSessionState::kConnected,
                        true);
        invalid_auth.ClearSecrets();
        invalid_passphrase->Close();
    }

    auto missing = connect();
    if (!missing) {
        return false;
    }
    SshAuthConfig missing_auth;
    missing_auth.method = SshAuthMethod::kPublicKey;
    missing_auth.private_key_path = key + L".missing";
    ok &= CheckBool("real_pubkey.missing.return",
                    missing->Authenticate(missing_auth, &error), false);
    // Missing local key files are config errors, not libssh2 failures.
    ok &= CheckError("real_pubkey.missing", error, SshStage::kAuth,
                     SshErrorSource::kConfig, L"private key path");
    ok &= CheckBool("real_pubkey.missing.state",
                    missing->state() == SshSessionState::kConnected, true);
    missing->Close();

    if (!passphrase.empty()) {
        SecureZeroMemory(passphrase.data(),
                         passphrase.size() * sizeof(wchar_t));
    }
    std::printf("real_pubkey=1\n");
    if (encrypted_ran) {
        std::printf("real_pubkey_enc=1\n");
    }
    return ok;
}

bool TestRealPublicKeyDisabled(bool* ran) {
    *ran = false;
    if (Environment(L"SUTTY_TEST_SSH_PUBKEY_DISABLED").empty()) {
        return true;
    }

    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    const std::wstring key = Environment(L"SUTTY_TEST_SSH_KEY");
    if (host.empty() || user.empty() || key.empty()) {
        std::printf("real_pubkey_disabled.skip=1\n");
        return true;
    }

    const std::uint16_t port = EnvironmentPort();
    if (port == 0) {
        std::printf("real_pubkey_disabled.port_invalid=1\n");
        return false;
    }
    *ran = true;

    SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = port;
    endpoint.user = user;
    endpoint.host_key_verifier = AcceptAnyHostKey();
    endpoint.connect_timeout_ms = 10000;

    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        return false;
    }
    SshError error;
    if (!session->Connect(endpoint, BaseTerminal(), &error)) {
        std::printf("real_pubkey_disabled.connect_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        session->Close();
        return false;
    }

    SshAuthConfig auth;
    auth.method = SshAuthMethod::kPublicKey;
    auth.private_key_path = key;
    bool ok = true;
    ok &= CheckBool("real_pubkey_disabled.return",
                    session->Authenticate(auth, &error), false);
    ok &= CheckError("real_pubkey_disabled", error, SshStage::kAuth,
                     SshErrorSource::kLibssh2, L"not offered");
    ok &= CheckBool("real_pubkey_disabled.state",
                    session->state() == SshSessionState::kConnected, true);
    std::printf("real_pubkey_disabled.detail=%ls\n", error.detail.c_str());
    session->Close();
    std::printf("real_pubkey_disabled=1\n");
    return ok;
}

}  // namespace

bool TestRealSoak(bool* ran) {
    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    const std::wstring key = Environment(L"SUTTY_TEST_SSH_KEY");
    const std::wstring count_text =
        Environment(L"SUTTY_TEST_SSH_SOAK_COUNT");
    if (host.empty() || user.empty() || key.empty() || count_text.empty()) {
        return true;
    }
    wchar_t* end = nullptr;
    const unsigned long parsed = std::wcstoul(count_text.c_str(), &end, 10);
    if (end == count_text.c_str() || parsed == 0) {
        std::printf("real_soak.count_invalid=1\n");
        return false;
    }
    const std::uint16_t port = EnvironmentPort();
    if (port == 0) {
        std::printf("real_soak.port_invalid=1\n");
        return false;
    }
    *ran = true;

    SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = port;
    endpoint.user = user;
    endpoint.host_key_verifier = AcceptAnyHostKey();
    endpoint.connect_timeout_ms = 5000;
    SshAuthConfig auth;
    auth.method = SshAuthMethod::kPublicKey;
    auth.private_key_path = key;

    PROCESS_MEMORY_COUNTERS_EX before{};
    DWORD handles_before = 0;
    if (!GetProcessMemoryInfo(
            GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&before),
            sizeof(before)) ||
        !GetProcessHandleCount(GetCurrentProcess(), &handles_before)) {
        std::printf("real_soak.baseline_failed=1\n");
        return false;
    }

    const unsigned long cycles = parsed;
    bool ok = true;
    for (unsigned long cycle = 0; cycle < cycles; ++cycle) {
        auto session = sutty::ssh::CreateSshSession();
        SshError error;
        bool cycle_ok = session != nullptr;
        if (session != nullptr) {
            cycle_ok &= session->Connect(endpoint, BaseTerminal(), &error);
            cycle_ok &= session->Authenticate(auth, &error);
            cycle_ok &= session->OpenShell(&error);
            cycle_ok &= session->ProbeLiveness(&error);
            session->Close();
        }
        if (!cycle_ok) {
            std::printf("real_soak.cycle=%lu failed=%ls\n", cycle + 1,
                        sutty::ssh::FormatSshError(error).c_str());
            ok = false;
            break;
        }
        if ((cycle + 1) % 100 == 0) {
            PROCESS_MEMORY_COUNTERS_EX sample{};
            DWORD handles = 0;
            GetProcessMemoryInfo(
                GetCurrentProcess(),
                reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&sample),
                sizeof(sample));
            GetProcessHandleCount(GetCurrentProcess(), &handles);
            std::printf("real_soak.progress=%lu handles=%lu private=%llu\n",
                        cycle + 1, handles,
                        static_cast<unsigned long long>(
                            sample.PrivateUsage));
        }
    }

    PROCESS_MEMORY_COUNTERS_EX after{};
    DWORD handles_after = 0;
    GetProcessMemoryInfo(GetCurrentProcess(),
                         reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&after),
                         sizeof(after));
    GetProcessHandleCount(GetCurrentProcess(), &handles_after);
    const bool bounded_handles =
        handles_after <= handles_before + 32;
    const bool bounded_private =
        after.PrivateUsage <= before.PrivateUsage + 8u * 1024u * 1024u;
    ok &= bounded_handles && bounded_private;
    std::printf(
        "real_soak cycles=%lu handles=%lu->%lu private=%llu->%llu "
        "bounded=%d\n",
        cycles, handles_before, handles_after,
        static_cast<unsigned long long>(before.PrivateUsage),
        static_cast<unsigned long long>(after.PrivateUsage),
        (ok && bounded_handles && bounded_private) ? 1 : 0);
    std::printf("real_soak=1\n");
    return ok;
}

int main() {
    bool ok = true;
    bool real_ran = false;
    bool auth_ran = false;
    bool shell_ran = false;
    bool pty_denied_ran = false;
    bool keyboard_ran = false;
    bool timeout_ran = false;
    bool stall_ran = false;
    bool drop_ran = false;
    bool pubkey_ran = false;
    bool pubkey_disabled_ran = false;
    bool soak_ran = false;
    ok &= TestLifecycle();
    ok &= TestInvalidConfig();
    ok &= TestStubs();
    ok &= TestPasswordStateErrors();
    ok &= TestKeyboardInteractiveBridge();
    ok &= TestRealConnect(&real_ran);
    ok &= TestRealPassword(&auth_ran);
    ok &= TestRealShell(&shell_ran);
    ok &= TestRealPtyDenied(&pty_denied_ran);
    ok &= TestRealKeyboardInteractive(&keyboard_ran);
    ok &= TestRealAuthTimeout(&timeout_ran);
    ok &= TestRealAuthStall(&stall_ran);
    ok &= TestRealAuthDrop(&drop_ran);
    ok &= TestRealPublicKey(&pubkey_ran);
    ok &= TestRealPublicKeyDisabled(&pubkey_disabled_ran);
    ok &= TestRealSoak(&soak_ran);

    std::printf(
        "libssh2_session_contract lifecycle=1 invalid=1 stub=1 auth=%d shell=%d pty_denied=%d keyboard=%d timeout=%d stall=%d drop=%d pubkey=%d pubkey_disabled=%d soak=%d real=%d exit=%d\n",
        auth_ran ? 1 : 0, shell_ran ? 1 : 0, pty_denied_ran ? 1 : 0,
        keyboard_ran ? 1 : 0, timeout_ran ? 1 : 0, stall_ran ? 1 : 0,
        drop_ran ? 1 : 0, pubkey_ran ? 1 : 0, pubkey_disabled_ran ? 1 : 0,
        soak_ran ? 1 : 0, real_ran ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
