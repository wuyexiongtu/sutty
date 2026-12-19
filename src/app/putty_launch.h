#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "connection_draft.h"
#include "putty_session_registry.h"

namespace sutty {

// Classification of the registry PublicKeyFile value for WinSCP/PuTTY startup.
enum class PuttyKeyFileSupport : std::uint8_t {
    kNone = 0,
    kSupported,
    // PuTTY's .ppk private-key format is not parsed by libssh2 or sutty in this
    // round. Such sessions fall back to the pre-filled dialog with a notice.
    kPpkUnsupported,
};

// Pure, in-memory launch plan derived from a PuTTY registry session. sutty
// never accepts passwords or passphrases from command-line arguments or pipes,
// so every PuTTY-compatible launch stops at the pre-filled connection dialog.
struct PuttyLaunchPlan {
    ConnectionDraft draft;
    PuttyKeyFileSupport key_file_support = PuttyKeyFileSupport::kNone;
    // Initial focus preference for the connection dialog.
    bool focus_password = false;
    // Non-empty only for the .ppk fallback; shown in the dialog's message line.
    std::wstring initial_notice;

    void Clear() noexcept;
};

// True when path (after trimming ASCII whitespace) ends with ".ppk",
// case-insensitively. No file is opened or probed.
bool IsPuttyPpkPath(std::wstring_view path) noexcept;

// Builds the launch plan:
// - No PublicKeyFile: password authentication; pre-filled password dialog with
//   password focus.
// - Supported key file (non-.ppk): public-key authentication with
//   private_key_path filled; pre-filled dialog asks for the passphrase.
// - .ppk key file: falls back to the pre-filled password dialog with a notice
//   explaining that PuTTY .ppk keys are unsupported. Nothing is converted or
//   written to disk and the .ppk file is not parsed.
void BuildPuttyLaunchPlan(const PuttySessionInfo& session,
                          PuttyLaunchPlan* plan);

}  // namespace sutty