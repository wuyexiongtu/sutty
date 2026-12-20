#include "tmux_probe.h"

#include <cstddef>
#include <utility>

namespace sutty::session {

namespace {

bool IsValidPaneId(std::string_view value) noexcept {
    if (value.size() < 2 || value.front() != '%') {
        return false;
    }
    for (std::size_t i = 1; i < value.size(); ++i) {
        if (value[i] < '0' || value[i] > '9') {
            return false;
        }
    }
    return true;
}

bool HasControlChar(std::string_view value) noexcept {
    for (const unsigned char byte : value) {
        if (byte < 0x20u || byte == 0x7Fu) {
            return true;
        }
    }
    return false;
}

bool ParseBinaryFlag(std::string_view value) noexcept {
    return value == "0" || value == "1";
}

}  // namespace

std::string BuildTmuxStateQueryCommand() {
    // Keep the script free of single quotes so it can be safely embedded in
    // /bin/sh -c '...' regardless of the remote login shell's quoting rules.
    std::string script;
    script += "command -v tmux >/dev/null 2>&1 || exit 127; ";
    script += "unset TMUX TMUX_PANE; ";
    script +=
        "fmt=$(printf \"#{pane_id}\\t#{pane_current_command}\\t"
        "#{pane_current_path}\\t#{pane_in_mode}\\t#{pane_dead}\"); ";
    script +=
        "clients=$(tmux list-clients -F \"$fmt\" 2>/dev/null) || exit 1; ";
    script += "if [ -z \"$clients\" ]; then exit 2; fi; ";
    script += "case \"$clients\" in *\"\n\"*) exit 3 ;; esac; ";
    script += "printf \"%s\\n\" \"$clients\"";
    return "/bin/sh -c '" + script + "'";
}

bool ParseTmuxStateOutput(std::string_view output, TmuxStateResult* result) {
    if (result == nullptr || output.empty() ||
        output.size() > kTmuxProbeMaxBytes) {
        return false;
    }
    // The fixed probe always terminates its one-line response with '\n'.
    // A missing terminator means truncation or a foreign response.
    if (output.back() != '\n') {
        return false;
    }
    output.remove_suffix(1);
    if (!output.empty() && output.back() == '\r') {
        output.remove_suffix(1);
    }
    if (output.find_first_of("\r\n") != std::string_view::npos) {
        return false;
    }

    const std::size_t first_tab = output.find('\t');
    if (first_tab == std::string_view::npos) {
        return false;
    }
    const std::size_t second_tab = output.find('\t', first_tab + 1);
    if (second_tab == std::string_view::npos) {
        return false;
    }
    const std::size_t last_tab = output.rfind('\t');
    if (last_tab <= second_tab) {
        return false;
    }
    const std::size_t previous_tab = output.rfind('\t', last_tab - 1);
    if (previous_tab <= second_tab) {
        return false;
    }

    const std::string_view pane_id = output.substr(0, first_tab);
    const std::string_view command =
        output.substr(first_tab + 1, second_tab - first_tab - 1);
    const std::string_view path =
        output.substr(second_tab + 1, previous_tab - second_tab - 1);
    const std::string_view in_mode =
        output.substr(previous_tab + 1, last_tab - previous_tab - 1);
    const std::string_view dead = output.substr(last_tab + 1);

    if (!IsValidPaneId(pane_id) || HasControlChar(command) ||
        !ParseBinaryFlag(in_mode) || !ParseBinaryFlag(dead)) {
        return false;
    }

    // Allocate before mutating result so a bad_alloc or parse failure leaves
    // the caller's result untouched.
    std::string parsed_id(pane_id);
    std::string parsed_command(command);
    std::string parsed_path(path);
    const bool parsed_in_mode = in_mode == "1";
    const bool parsed_dead = dead == "1";

    result->ok = true;
    result->client_count = 1;
    result->pane_id = std::move(parsed_id);
    result->pane_current_command = std::move(parsed_command);
    result->pane_current_path = std::move(parsed_path);
    result->pane_in_mode = parsed_in_mode;
    result->pane_dead = parsed_dead;
    result->error.Clear();
    return true;
}

}  // namespace sutty::session