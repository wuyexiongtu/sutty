#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

#include "host_key_trust.h"

namespace sutty {

// P2-03a-2b: native, process-scoped host-key confirmation. The prompt is
// display-only; it never reads or writes known_hosts, the registry or the
// filesystem. The default button is Cancel.
enum class HostKeyDialogResult : std::uint8_t {
    kAccepted = 0,
    kCanceled,
    kFailed,
};

// Builds the user-visible body. It contains the original host and port, the
// OpenSSH key type and the SHA-256 fingerprint. It never contains credentials.
std::wstring BuildHostKeyPromptText(const ssh::HostKeyInfo& host_key);

// Uses MB_DEFBUTTON2: Enter and Escape both take the cancel path. Accepting
// requires an explicit click or keyboard selection of the non-default button.
constexpr DWORD kHostKeyDialogFlags =
    MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2;

HostKeyDialogResult ShowHostKeyDialog(HWND owner,
                                      const ssh::HostKeyInfo& host_key);

}  // namespace sutty
