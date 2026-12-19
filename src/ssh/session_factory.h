#pragma once

#include "session.h"

#include <memory>

namespace sutty::ssh {

// UI/worker entry point. The concrete libssh2-backed class stays private to
// src/ssh so callers do not acquire a dependency on libssh2 headers.
std::unique_ptr<SshSession> CreateSshSession();

}  // namespace sutty::ssh
