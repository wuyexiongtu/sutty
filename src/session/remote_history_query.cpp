#include "remote_history_query.h"

#include "session_types.h"

namespace sutty::session {

std::string BuildRemoteHistoryQueryCommand() {
    // The script deliberately contains no single quotes: it is embedded in a
    // single-quoted /bin/sh -c argument parsed by the remote login shell.
    std::string script;
    script += "shell=${SHELL##*/}; ";
    script += "case \"$shell\" in ";
    script += "bash) hist=${HISTFILE:-\"$HOME/.bash_history\"};; ";
    script += "zsh) hist=${HISTFILE:-\"$HOME/.zsh_history\"};; ";
    script += "fish) hist=${XDG_DATA_HOME:-\"$HOME/.local/share\"}/fish/fish_history;; ";
    script += "*) printf \"";
    script += kRemoteHistoryProtocolPrefix;
    script += "unsupported\\n\"; exit 0;; esac; ";
    script += "printf \"";
    script += kRemoteHistoryProtocolPrefix;
    script += "%s\\n\" \"$shell\"; ";
    script += "if [ -r \"$hist\" ]; then ";
    script += "tail -n ";
    script += std::to_string(kRemoteHistoryMaxFetchLines);
    script += " -- \"$hist\" 2>/dev/null | tail -c ";
    script += std::to_string(kRemoteHistoryMaxBytes);
    script += " 2>/dev/null; ";
    script += "fi";
    return "/bin/sh -c '" + script + "'";
}

}  // namespace sutty::session