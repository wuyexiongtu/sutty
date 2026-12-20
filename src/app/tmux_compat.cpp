#include "tmux_compat.h"

namespace sutty {
namespace app {
namespace {

constexpr std::string_view kTmuxShellCommands[] = {
    "sh", "bash", "dash", "zsh", "fish", "ksh",
    "ksh93", "mksh", "ash", "tcsh", "csh",
};

}  // namespace

bool IsTmuxShellCommand(std::string_view command) noexcept {
    if (command.empty()) {
        return false;
    }
    for (const std::string_view allowed : kTmuxShellCommands) {
        if (command == allowed) {
            return true;
        }
    }
    return false;
}

bool AllowShellAssist(const TmuxCompatGateInput& input) noexcept {
    if (!input.alt_screen) {
        return true;
    }
    return input.tmux_compat_enabled && input.probe_ok &&
           input.client_count == 1 && input.probe_fresh &&
           IsTmuxShellCommand(input.pane_current_command) &&
           !input.pane_in_mode && !input.pane_dead;
}

}  // namespace app
}  // namespace sutty