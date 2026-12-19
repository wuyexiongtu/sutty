#pragma once

#include <string>

namespace sutty::session {

// Builds the fixed read-only exec command used to fetch a remote shell
// history snapshot. The command is evaluated by the remote login shell and
// delegates to /bin/sh so bash/zsh/fish logins share one POSIX script.
std::string BuildRemoteHistoryQueryCommand();

}  // namespace sutty::session