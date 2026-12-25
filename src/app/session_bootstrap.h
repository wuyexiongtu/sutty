#pragma once

#include <string>

#include "session.h"

namespace sutty {

// P1-06b product bootstrap. The short-lived P1-06b UI intentionally has no
// connection dialog or persistence; a single public-key session is configured
// through the SUTTY_SSH_* environment variables. Passwords and passphrases are
// deliberately not accepted here (P2-02/P1-08 own them).
struct SessionBootstrap {
    bool configured = false;
    ssh::SshSessionConfig config;
    // Empty when configured is true or when no SUTTY_SSH_* variable was set.
    // Contains safe, user-facing text only.
    std::wstring error;
};

SessionBootstrap LoadSessionBootstrapFromEnvironment();

}  // namespace sutty
