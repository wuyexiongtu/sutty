#include "command_history.h"
#include "remote_history.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

using sutty::app::CommandHistory;
using sutty::app::DecodeHistoryUtf8;
using sutty::app::FailNextCommandHistoryRecordNormalizeForTesting;
using sutty::app::FailNextCommandHistoryReplaceLineForTesting;
using sutty::app::HistoryCommandMatches;
using sutty::app::kMaxTrackedCommandLine;
using sutty::app::NormalizeHistorySpaces;
using sutty::app::ParseBashHistory;
using sutty::app::ParseFishHistory;
using sutty::app::ParseRemoteHistory;
using sutty::app::ParseZshHistory;
using sutty::app::RemoteHistoryParseResult;
using sutty::session::RemoteHistoryShell;

std::wstring EmojiWide() {
    std::wstring value;
    value.push_back(static_cast<wchar_t>(0xD83D));
    value.push_back(static_cast<wchar_t>(0xDE00));
    return value;
}

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

bool CheckSize(const char* label, std::size_t actual, std::size_t expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%zu expected=%zu\n", label, actual, expected);
    return false;
}

bool CheckWide(const char* label, const std::wstring& actual,
               const std::wstring& expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual_size=%zu expected_size=%zu\n", label,
                actual.size(), expected.size());
    return false;
}

bool CheckEntries(const char* label, const std::vector<std::wstring>& actual,
                  const std::vector<std::wstring>& expected) {
    bool ok = CheckSize((std::string(label) + ".size").c_str(), actual.size(),
                        expected.size());
    const std::size_t count =
        actual.size() < expected.size() ? actual.size() : expected.size();
    for (std::size_t i = 0; i < count; ++i) {
        if (actual[i] != expected[i]) {
            std::printf("FAIL %s.entry[%zu] size=%zu expected_size=%zu\n",
                        label, i, actual[i].size(), expected[i].size());
            ok = false;
        }
    }
    return ok;
}

}  // namespace

int main() {
    bool matching = true;
    {
        matching &= CheckWide("normalize.spaces",
                              NormalizeHistorySpaces(L"  git   sta \t "),
                              L"git sta");
        matching &= CheckWide("normalize.blank",
                              NormalizeHistorySpaces(L" \t\r\n "), L"");
        matching &= CheckBool("match.anywhere",
                              HistoryCommandMatches(L"sta", L"git status"),
                              true);
        matching &= CheckBool("match.case_sensitive",
                              HistoryCommandMatches(L"Status", L"git status"),
                              false);
        matching &= CheckBool("match.no_space_removal",
                              HistoryCommandMatches(L"gitstatus",
                                                    L"git status"),
                              false);
        matching &= CheckBool("match.multi_space_query",
                              HistoryCommandMatches(L"git    sta",
                                                    L"git status"),
                              true);
        matching &= CheckBool("match.multi_space_history",
                              HistoryCommandMatches(L"git status",
                                                    L"git    status"),
                              true);
        matching &= CheckBool("match.trim_query",
                              HistoryCommandMatches(L"  status  ",
                                                    L"git status"),
                              true);
        matching &= CheckBool("match.blank_query",
                              HistoryCommandMatches(L"   ", L"git status"),
                              false);
    }

    bool bash = true;
    {
        const std::string raw =
            "#1700000000\n"
            "git status\n"
            "#1699999999\n"
            "echo   hello\r\n"
            "# keep comment\n"
            "printf '#1'\n"
            "\n";
        const RemoteHistoryParseResult parsed = ParseBashHistory(raw);
        bash &= CheckBool("bash.truncated", parsed.truncated, false);
        bash &= CheckEntries(
            "bash.entries", parsed.entries,
            {L"printf '#1'", L"# keep comment", L"echo   hello",
             L"git status"});
    }

    bool zsh = true;
    {
        const std::string raw =
            ": 1700000000:0;git status\n"
            ": 1700000001:3;echo a\\\n"
            "echo b\n"
            "plain command\n";
        const RemoteHistoryParseResult parsed = ParseZshHistory(raw);
        zsh &= CheckBool("zsh.truncated", parsed.truncated, false);
        zsh &= CheckEntries("zsh.entries", parsed.entries,
                            {L"plain command", L"echo a\necho b",
                             L"git status"});
        const RemoteHistoryParseResult plain =
            ParseZshHistory("first\nsecond\n");
        zsh &= CheckEntries("zsh.plain", plain.entries,
                            {L"second", L"first"});
    }

    bool fish = true;
    {
        const std::string raw =
            "- cmd: git status\n"
            "  when: 1700000000\n"
            "  paths:\n"
            "    - /home/user\n"
            "- cmd: echo hi\\nnext\n"
            "  when: 1700000001\n"
            "- cmd: cd /tmp\n";
        const RemoteHistoryParseResult parsed = ParseFishHistory(raw);
        fish &= CheckBool("fish.truncated", parsed.truncated, false);
        fish &= CheckEntries("fish.entries", parsed.entries,
                             {L"cd /tmp", L"echo hi\nnext", L"git status"});
    }

    bool utf8 = true;
    {
        utf8 &= CheckWide("utf8.valid", DecodeHistoryUtf8("\xE4\xB8\xAD\xE6\x96\x87"),
                          L"\u4E2D\u6587");
        utf8 &= CheckWide("utf8.emoji", DecodeHistoryUtf8("\xF0\x9F\x98\x80"),
                          EmojiWide());
        utf8 &= CheckWide("utf8.invalid", DecodeHistoryUtf8("a\xFF" "b"),
                          L"a\uFFFDb");
        utf8 &= CheckWide("utf8.truncated", DecodeHistoryUtf8("\xE4\xB8"),
                          L"\uFFFD");
        utf8 &= CheckWide("utf8.overlong", DecodeHistoryUtf8("\xC0\xAF"),
                          L"\uFFFD\uFFFD");
        utf8 &= CheckWide("utf8.bom", DecodeHistoryUtf8("\xEF\xBB\xBFgit"),
                          L"\uFEFFgit");
    }

    bool limits = true;
    {
        std::string raw;
        for (int i = 0; i < 2005; ++i) {
            raw += "cmd" + std::to_string(i) + "\n";
        }
        const RemoteHistoryParseResult capped = ParseBashHistory(raw);
        limits &= CheckBool("limit.truncated", capped.truncated, true);
        limits &= CheckSize("limit.count", capped.entries.size(), 2000);
        limits &= CheckWide("limit.newest", capped.entries.front(), L"cmd2004");
        limits &= CheckWide("limit.oldest", capped.entries.back(), L"cmd5");
        const RemoteHistoryParseResult unsupported =
            ParseRemoteHistory(RemoteHistoryShell::kUnsupported, "git status\n");
        limits &= CheckBool("unsupported.empty", unsupported.entries.empty(),
                            true);
        limits &= CheckBool("unsupported.not_truncated",
                            unsupported.truncated, false);
    }

    bool history = true;
    {
        CommandHistory model;
        model.AppendText(L"git push\r");
        model.AppendText(L"git status\r");
        model.AppendText(L"echo a\r\necho b\r");
        history &= CheckEntries("session.entries", model.entries(),
                                {L"git push", L"git status", L"echo a",
                                 L"echo b"});
        history &= CheckBool("session.current_empty",
                             model.current_line().empty(), true);

        model.AppendText(L"git");
        history &= CheckWide("tracker.line", model.current_line(), L"git");
        model.Backspace();
        history &= CheckWide("tracker.backspace", model.current_line(), L"gi");
        model.AppendText(L"t");
        history &= CheckWide("tracker.retype", model.current_line(), L"git");
        model.ResetCurrentLine();

        model.AppendText(EmojiWide());
        history &= CheckSize("tracker.emoji_erase",
                             model.EraseCountForCurrentLine(), 1);
        model.Backspace();
        history &= CheckBool("tracker.emoji_backspace",
                             model.current_line().empty(), true);

        model.SetRemoteEntries(
            {L"git remote -v", L"git   status", L"git status", L"git push",
             L"git status"});
        history &= CheckSize("remote.count", model.remote_entry_count(), 4);
        history &= CheckEntries(
            "merge.status", model.Query(L"git   s"),
            {L"git status", L"git   status"});
        history &= CheckEntries("merge.dedupe", model.Query(L"push"),
                                {L"git push"});
        history &= CheckEntries("merge.remote", model.Query(L"  remote  "),
                                {L"git remote -v"});
        history &= CheckEntries("merge.blank", model.Query(L"   "), {});
        history &= CheckEntries(
            "recent.merge", model.RecentEntries(),
            {L"echo b", L"echo a", L"git status", L"git push",
             L"git remote -v", L"git   status"});

        std::vector<std::wstring> many;
        for (int i = 0; i < 70; ++i) {
            many.push_back(L"many match " + std::to_wstring(i));
        }
        model.SetRemoteEntries(many);
        history &= CheckEntries("query.cap", model.Query(L"match"),
                                [&]() {
                                    std::vector<std::wstring> expected;
                                    expected.reserve(64);
                                    for (int i = 0; i < 64; ++i) {
                                        expected.push_back(
                                            L"many match " +
                                            std::to_wstring(i));
                                    }
                                    return expected;
                                }());
        const std::vector<std::wstring> recent_capped =
            model.RecentEntries();
        history &= CheckSize("recent.cap", recent_capped.size(), 64);
        history &= CheckWide("recent.cap.session_first",
                             recent_capped.front(), L"echo b");
        model.ClearRemoteEntries();
        history &= CheckSize("remote.clear", model.remote_entry_count(), 0);
    }

    // after the remote cursor/line changed out of band the tracker
    // must stop assuming the cursor sits at the end of the tracked text.
    bool unknown = true;
    {
        CommandHistory model;
        model.AppendText(L"git status");
        model.InvalidateCurrentLine();
        unknown &= CheckBool("unknown.flag", model.line_unknown(), true);
        unknown &= CheckBool("unknown.empty", model.current_line().empty(),
                             true);
        unknown &= CheckSize("unknown.erase",
                             model.EraseCountForCurrentLine(), 0);
        model.AppendText(L"x");
        unknown &= CheckBool("unknown.still", model.line_unknown(), true);
        unknown &= CheckBool("unknown.no_prefix", model.current_line().empty(),
                             true);
        model.AppendText(L"\r");
        unknown &= CheckBool("unknown.not_recorded",
                             model.Query(L"x").empty(), true);
        unknown &= CheckBool("unknown.cleared_by_submit",
                             model.line_unknown(), false);

        model.InvalidateCurrentLine();
        model.AppendText(L"\x03");
        unknown &= CheckBool("unknown.ctrl_c_resets", model.line_unknown(),
                             false);
        model.AppendText(L"echo ok");
        model.Submit();
        unknown &= CheckBool("unknown.record_after_reset",
                             model.Query(L"echo ok").size() == 1, true);

        model.InvalidateCurrentLine();
        model.ReplaceCurrentLine(L"ls");
        unknown &= CheckBool("unknown.fill_restores", model.line_unknown(),
                             false);
        unknown &= CheckSize("unknown.fill_erase",
                             model.EraseCountForCurrentLine(), 2);

        // snapshot revision changes only when history changes.
        CommandHistory rev_model;
        const std::uint64_t base_revision = rev_model.revision();
        rev_model.AppendText(L"echo one\r");
        unknown &= CheckBool("revision.local_record",
                             rev_model.revision() == base_revision + 1, true);
        const std::uint64_t after_local = rev_model.revision();
        rev_model.SetRemoteEntries({L"echo two"});
        unknown &= CheckBool("revision.remote_set",
                             rev_model.revision() == after_local + 1, true);
        const std::uint64_t after_remote = rev_model.revision();
        rev_model.ClearRemoteEntries();
        unknown &= CheckBool("revision.remote_clear",
                             rev_model.revision() == after_remote + 1, true);
        const std::uint64_t after_clear = rev_model.revision();
        unknown &= CheckBool(
            "revision.query_has_cache",
            rev_model.Query(L"echo").size() == 1 &&
                rev_model.revision() == after_clear,
            true);
    }

    // a failed normalized-cache rebuild must not leave entries_ and
    // entries_normalized_ out of sync or advance the snapshot revision.
    bool atomic_record = true;
    {
        CommandHistory model;
        model.Record(L"gamma");
        model.Record(L"beta");
        model.Record(L"alpha");
        const std::vector<std::wstring> before = model.entries();
        const std::uint64_t before_revision = model.revision();
        FailNextCommandHistoryRecordNormalizeForTesting();
        model.Record(L"beta");
        atomic_record &= CheckEntries("atomic.unchanged", model.entries(),
                                      before);
        atomic_record &= CheckBool(
            "atomic.revision", model.revision() == before_revision, true);
        atomic_record &= CheckEntries("atomic.query.alpha",
                                      model.Query(L"alpha"), {L"alpha"});
        atomic_record &= CheckEntries("atomic.query.gamma",
                                      model.Query(L"gamma"), {L"gamma"});

        // Once allocation recovers, the same reorder commits atomically and
        // advances the revision exactly once.
        model.Record(L"beta");
        atomic_record &= CheckBool(
            "atomic.retry_revision",
            model.revision() == before_revision + 1, true);
        atomic_record &= CheckEntries(
            "atomic.retry_entries", model.entries(),
            {L"gamma", L"alpha", L"beta"});
        atomic_record &= CheckEntries("atomic.retry.query",
                                      model.Query(L"beta"), {L"beta"});
        const std::vector<std::wstring> retained = model.RecentEntries();
        atomic_record &= CheckBool(
            "atomic.retry.latest",
            !retained.empty() && retained.front() == L"beta", true);
    }

    // after the input was already sent, a failed local line update
    // must mark the tracked line unknown so a later recall cannot append with
    // a zero DEL count.
    bool replace_failure = true;
    {
        CommandHistory model;
        model.AppendText(L"old");
        FailNextCommandHistoryReplaceLineForTesting();
        model.ReplaceCurrentLine(L"git status");
        replace_failure &= CheckBool("replace.oom.unknown",
                                     model.line_unknown(), true);
        replace_failure &= CheckBool("replace.oom.empty",
                                     model.current_line().empty(), true);
        replace_failure &= CheckSize("replace.oom.erase",
                                     model.EraseCountForCurrentLine(), 0);

        model.ResetCurrentLine();
        model.ReplaceCurrentLine(
            std::wstring(kMaxTrackedCommandLine + 1, L'x'));
        replace_failure &= CheckBool("replace.long.unknown",
                                     model.line_unknown(), true);
        replace_failure &= CheckBool("replace.long.empty",
                                     model.current_line().empty(), true);
        replace_failure &= CheckSize("replace.long.erase",
                                     model.EraseCountForCurrentLine(), 0);

        model.ResetCurrentLine();
        model.ReplaceCurrentLine(L"ls");
        replace_failure &= CheckBool("replace.ok.known",
                                     model.line_unknown(), false);
        replace_failure &= CheckSize("replace.ok.erase",
                                     model.EraseCountForCurrentLine(), 2);
    }

    const bool pass =
        matching && bash && zsh && fish && utf8 && limits && history &&
        unknown && atomic_record && replace_failure;
    std::printf(
        "command_history matching=%d bash=%d zsh=%d fish=%d utf8=%d "
        "limits=%d merge=%d atomic=%d replace=%d exit=%d\n",
        matching ? 1 : 0, bash ? 1 : 0, zsh ? 1 : 0, fish ? 1 : 0,
        utf8 ? 1 : 0, limits ? 1 : 0, history ? 1 : 0,
        atomic_record ? 1 : 0, replace_failure ? 1 : 0, pass ? 0 : 1);
    return pass ? 0 : 1;
}