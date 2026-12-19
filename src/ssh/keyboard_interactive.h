#pragma once

#include <libssh2.h>

#include <string>

#include "session.h"

namespace sutty::ssh::detail {

// libssh2 keeps the callback context in its session abstract pointer. The
// bridge swaps that pointer only for the duration of one authentication call.
struct KeyboardInteractiveContext {
    const SshKeyboardInteractiveCallback* callback = nullptr;
    // Static, non-secret diagnostic; never prompt or response text.
    const wchar_t* failure = nullptr;
};

// libssh2 C callback. Exposed in this internal header so the bridge can be
// tested without a live server. It never lets a C++ exception escape.
void KeyboardInteractiveCallback(
    const char* name,
    int name_length,
    const char* instruction,
    int instruction_length,
    int prompt_count,
    const LIBSSH2_USERAUTH_KBDINT_PROMPT* prompts,
    LIBSSH2_USERAUTH_KBDINT_RESPONSE* responses,
    void** abstract);

// Installs the callback context, invokes libssh2, and restores the previous
// abstract pointer even on failure. On bridge failure, failure_reason points
// to a static diagnostic that must not be formatted with prompt/response data.
int RunKeyboardInteractiveAuthentication(
    _LIBSSH2_SESSION* session,
    const char* user,
    unsigned int user_length,
    const SshKeyboardInteractiveCallback& callback,
    const wchar_t** failure_reason) noexcept;

}  // namespace sutty::ssh::detail
