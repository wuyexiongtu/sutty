#pragma once

#include <string>
#include <string_view>

#include "session_types.h"

namespace sutty::session {

// RC-05: builds the fixed read-only tmux state probe command. The script is
// embedded in a single-quoted /bin/sh -c argument parsed by the remote login
// shell, so it deliberately contains no single quotes. It never accepts user
// input, never writes tmux configuration, and fails closed when tmux is
// missing, no server/client exists, or more than one client is attached.
std::string BuildTmuxStateQueryCommand();

// RC-05: parses the five-field TAB-separated stdout line produced by the
// fixed probe. A valid response is exactly one line with one trailing '\n'
// (preceded by an optional '\r'), at most kTmuxProbeMaxBytes bytes, and
// fields pane_id, pane_current_command, pane_current_path, pane_in_mode and
// pane_dead. On success result is populated (ok=true, client_count=1) and
// request_id/error handling remains with the caller. On failure result is
// left unchanged and the caller must publish a fail-closed result.
bool ParseTmuxStateOutput(std::string_view output, TmuxStateResult* result);

}  // namespace sutty::session