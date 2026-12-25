#pragma once

#include <cstdint>
#include <string_view>

namespace sutty {
namespace app {

// RC-05-2: frozen tmux compatibility gate. The predicate is deliberately pure
// so both the window layer and unit tests share one exact definition.
struct TmuxCompatGateInput {
    bool alt_screen = false;
    bool tmux_compat_enabled = false;
    bool probe_ok = false;
    std::uint8_t client_count = 0;
    std::string_view pane_current_command;
    bool pane_in_mode = false;
    bool pane_dead = false;
    bool probe_fresh = false;
};

// First-phase allowlist frozen by docs/post-rc/rc-05-0-contract.md §5.
bool IsTmuxShellCommand(std::string_view command) noexcept;

// allow_shell_assist =
//     !alt_screen
//     || (tmux_compat_enabled && probe_ok && client_count == 1 &&
//         probe_fresh && IsTmuxShellCommand(pane_current_command) &&
//         !pane_in_mode && !pane_dead)
bool AllowShellAssist(const TmuxCompatGateInput& input) noexcept;

}  // namespace app
}  // namespace sutty