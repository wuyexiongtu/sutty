// RC-05-2: pure contract for the frozen tmux compatibility gate.
#include "tmux_compat.h"

#include <cstdio>
#include <string_view>

namespace {

int g_failures = 0;

void Check(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    ++g_failures;
}

sutty::app::TmuxCompatGateInput ValidAltInput() {
    sutty::app::TmuxCompatGateInput input;
    input.alt_screen = true;
    input.tmux_compat_enabled = true;
    input.probe_ok = true;
    input.client_count = 1;
    input.pane_current_command = "bash";
    input.pane_in_mode = false;
    input.pane_dead = false;
    input.probe_fresh = true;
    return input;
}

}  // namespace

int main() {
    using sutty::app::AllowShellAssist;
    using sutty::app::IsTmuxShellCommand;
    using sutty::app::TmuxCompatGateInput;

    const std::string_view allowed[] = {
        "sh", "bash", "dash", "zsh", "fish", "ksh",
        "ksh93", "mksh", "ash", "tcsh", "csh",
    };
    for (const std::string_view shell : allowed) {
        Check("allowed_shell", IsTmuxShellCommand(shell), true);
    }
    Check("unknown_shell", IsTmuxShellCommand("vim"), false);
    Check("empty_shell", IsTmuxShellCommand(""), false);
    Check("uppercase_shell", IsTmuxShellCommand("BASH"), false);
    Check("path_shell", IsTmuxShellCommand("/bin/bash"), false);
    Check("space_shell", IsTmuxShellCommand("bash "), false);

    // Non-alt-screen keeps existing shell assist unconditionally.
    TmuxCompatGateInput plain;
    plain.alt_screen = false;
    Check("non_alt_off", AllowShellAssist(plain), true);
    plain.tmux_compat_enabled = false;
    plain.probe_ok = false;
    Check("non_alt_fail_closed_still_allowed", AllowShellAssist(plain), true);

    Check("alt_all_allow", AllowShellAssist(ValidAltInput()), true);

    {
        TmuxCompatGateInput input = ValidAltInput();
        input.tmux_compat_enabled = false;
        Check("alt_mode_off", AllowShellAssist(input), false);
    }
    {
        TmuxCompatGateInput input = ValidAltInput();
        input.probe_ok = false;
        Check("alt_probe_failed", AllowShellAssist(input), false);
    }
    {
        TmuxCompatGateInput input = ValidAltInput();
        input.client_count = 0;
        Check("alt_zero_clients", AllowShellAssist(input), false);
    }
    {
        TmuxCompatGateInput input = ValidAltInput();
        input.client_count = 2;
        Check("alt_multi_clients", AllowShellAssist(input), false);
    }
    {
        TmuxCompatGateInput input = ValidAltInput();
        input.probe_fresh = false;
        Check("alt_stale_probe", AllowShellAssist(input), false);
    }
    {
        TmuxCompatGateInput input = ValidAltInput();
        input.pane_current_command = "vim";
        Check("alt_non_shell", AllowShellAssist(input), false);
    }
    {
        TmuxCompatGateInput input = ValidAltInput();
        input.pane_current_command = "sleep";
        Check("alt_sleep", AllowShellAssist(input), false);
    }
    {
        TmuxCompatGateInput input = ValidAltInput();
        input.pane_in_mode = true;
        Check("alt_copy_mode", AllowShellAssist(input), false);
    }
    {
        TmuxCompatGateInput input = ValidAltInput();
        input.pane_dead = true;
        Check("alt_dead_pane", AllowShellAssist(input), false);
    }
    for (const std::string_view shell : allowed) {
        TmuxCompatGateInput input = ValidAltInput();
        input.pane_current_command = shell;
        Check("allow_each_shell", AllowShellAssist(input), true);
    }

    if (g_failures != 0) {
        std::printf("tmux_compat contract exit=1 failures=%d\n", g_failures);
        return 1;
    }
    std::printf("tmux_compat contract exit=0\n");
    return 0;
}