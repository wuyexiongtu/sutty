#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

#include "connection_draft.h"

namespace sutty {

enum class ConnectionDialogOutcome : std::uint8_t {
    kAccepted = 0,
    kCanceled,
    kFailed,
};

struct ConnectionDialogResult {
    ConnectionDialogOutcome outcome = ConnectionDialogOutcome::kFailed;
    // Infrastructure error only. Validation errors stay inside the dialog and
    // are shown next to the offending field.
    std::wstring error;
};

struct ConnectionDialogOptions {
    // When true and target password authentication is selected, initial focus
    // moves to the password edit (and is scrolled into view). Defaults to
    // focusing the host edit as before.
    bool focus_password = false;
    // Optional user-facing notice shown in the dialog's message line until the
    // user triggers another message/validation error (for example the WinSCP
    // .ppk fallback notice). Empty by default.
    std::wstring initial_notice;
};

// Shows a native modal connection dialog over owner. The input draft supplies
// initial field values (empty except the draft defaults); on kAccepted it
// contains the values entered by the user. On kCanceled or kFailed the draft
// is reset to its default state and any password/passphrase is zeroed. Nothing
// is written to disk or the registry.
ConnectionDialogResult ShowConnectionDialog(
    HWND owner, ConnectionDraft* draft,
    const ConnectionDialogOptions& options = {});

}  // namespace sutty
