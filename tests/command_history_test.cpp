#include "command_history.h"
#include "remote_history.h"
#include "shared_history.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

using sutty::app::CommandHistory;
using sutty::app::DecodeHistoryUtf8;
using sutty::app::FailNextCommandHistoryRecordNormalizeForTesting;
using sutty::app::FailNextCommandHistoryReplaceLineForTesting;
using sutty::app::FailNextSharedHistoryRecordForTesting;
using sutty::app::HistoryCommandMatches;
using sutty::app::kMaxTrackedCommandLine;
using sutty::app::NormalizeHistorySpaces;
using sutty::app::ParseBashHistory;
using sutty::app::ParseFishHistory;
using sutty::app::ParseRemoteHistory;
using sutty::app::ParseZshHistory;
using sutty::app::RemoteHistoryParseResult;
using sutty::app::SharedHistoryStore;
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

    // AUD-83: after the remote cursor/line changed out of band the tracker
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

        // AUD-98: snapshot revision changes only when history changes.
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

    // FULL-03: a failed normalized-cache rebuild must not leave entries_ and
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

    // AUD-101: after the input was already sent, a failed local line update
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

    // RC-06-1: cursor-aware command line model.
    bool cursor = true;
    {
        CommandHistory model;
        model.AppendText(L"abc");
        cursor &= CheckSize("cursor.end", model.cursor_codepoint_index(), 3);
        cursor &= CheckBool("cursor.left", model.MoveCursorLeft(), true);
        cursor &= CheckSize("cursor.left.pos", model.cursor_codepoint_index(),
                            2);
        model.AppendText(L"X");
        cursor &= CheckWide("cursor.insert", model.current_line(), L"abXc");
        cursor &= CheckSize("cursor.insert.pos",
                            model.cursor_codepoint_index(), 3);
        model.Backspace();
        cursor &= CheckWide("cursor.backspace", model.current_line(), L"abc");
        cursor &= CheckSize("cursor.backspace.pos",
                            model.cursor_codepoint_index(), 2);
        cursor &= CheckBool("cursor.delete", model.DeleteForward(), true);
        cursor &= CheckWide("cursor.delete.line", model.current_line(), L"ab");
        cursor &= CheckSize("cursor.delete.pos",
                            model.cursor_codepoint_index(), 2);
        cursor &= CheckBool("cursor.delete.at_end",
                            model.DeleteForward(), false);
        model.MoveCursorHome();
        cursor &= CheckSize("cursor.home", model.cursor_codepoint_index(), 0);
        cursor &= CheckBool("cursor.left.at_home", model.MoveCursorLeft(),
                            false);
        model.AppendText(L"Z");
        cursor &= CheckWide("cursor.home.insert", model.current_line(), L"Zab");
        model.MoveCursorEnd();
        cursor &= CheckSize("cursor.end_again",
                            model.cursor_codepoint_index(), 3);
        cursor &= CheckBool("cursor.right.at_end", model.MoveCursorRight(),
                            false);

        // Ctrl+A/E/B/F/D mirror shell line editing; Ctrl+U/W/K/Tab invalidate.
        model.ResetCurrentLine();
        model.AppendText(L"hello");
        model.AppendText(L"\x01");
        cursor &= CheckSize("cursor.ctrl_a", model.cursor_codepoint_index(), 0);
        model.AppendText(L"\x06");
        cursor &= CheckSize("cursor.ctrl_f", model.cursor_codepoint_index(), 1);
        model.AppendText(L"\x04");
        cursor &= CheckWide("cursor.ctrl_d.line", model.current_line(),
                            L"hllo");
        cursor &= CheckSize("cursor.ctrl_d.pos",
                            model.cursor_codepoint_index(), 1);
        model.AppendText(L"\x02");
        cursor &= CheckSize("cursor.ctrl_b", model.cursor_codepoint_index(), 0);
        model.AppendText(L"\x05");
        cursor &= CheckSize("cursor.ctrl_e", model.cursor_codepoint_index(), 4);
        model.AppendText(L"\x04");
        cursor &= CheckBool("cursor.ctrl_d.end.unknown",
                            model.line_unknown(), true);
        cursor &= CheckSize("cursor.unknown.pos",
                            model.cursor_codepoint_index(), 0);

        model.ResetCurrentLine();
        model.AppendText(L"abcd\x01\x06\x06\x04");
        cursor &= CheckWide("cursor.ctrl_mid_delete", model.current_line(),
                            L"abd");
        cursor &= CheckSize("cursor.ctrl_mid_delete.pos",
                            model.cursor_codepoint_index(), 2);

        model.ResetCurrentLine();
        model.AppendText(L"abc\x15");
        cursor &= CheckBool("cursor.ctrl_u.unknown", model.line_unknown(),
                            true);
        model.ResetCurrentLine();
        model.AppendText(L"abc\x17");
        cursor &= CheckBool("cursor.ctrl_w.unknown", model.line_unknown(),
                            true);
        model.ResetCurrentLine();
        model.AppendText(L"abc\x0b");
        cursor &= CheckBool("cursor.ctrl_k.unknown", model.line_unknown(),
                            true);
        model.ResetCurrentLine();
        model.AppendText(L"abc\t");
        cursor &= CheckBool("cursor.tab.unknown", model.line_unknown(), true);

        // Unicode scalar values count as one cursor step, including pairs.
        model.ResetCurrentLine();
        model.AppendText(EmojiWide() + L"x");
        cursor &= CheckSize("cursor.emoji.count",
                            model.EraseCountForCurrentLine(), 2);
        cursor &= CheckSize("cursor.emoji.end",
                            model.cursor_codepoint_index(), 2);
        cursor &= CheckBool("cursor.emoji.left", model.MoveCursorLeft(), true);
        cursor &= CheckSize("cursor.emoji.left.pos",
                            model.cursor_codepoint_index(), 1);
        model.Backspace();
        cursor &= CheckWide("cursor.emoji.backspace", model.current_line(),
                            L"x");
        cursor &= CheckSize("cursor.emoji.backspace.pos",
                            model.cursor_codepoint_index(), 0);
        model.DeleteForward();
        cursor &= CheckBool("cursor.emoji.delete.empty",
                            model.current_line().empty(), true);
        cursor &= CheckSize("cursor.emoji.delete.pos",
                            model.cursor_codepoint_index(), 0);

        model.ResetCurrentLine();
        model.AppendText(L"a" + EmojiWide() + L"b");
        model.MoveCursorLeft();
        model.MoveCursorLeft();
        model.AppendText(EmojiWide());
        cursor &= CheckWide("cursor.emoji.mid_insert", model.current_line(),
                            L"a" + EmojiWide() + EmojiWide() + L"b");
        cursor &= CheckSize("cursor.emoji.mid_insert.pos",
                            model.cursor_codepoint_index(), 2);
        cursor &= CheckSize("cursor.emoji.mid_insert.erase",
                            model.EraseCountForCurrentLine(), 4);
        model.Backspace();
        cursor &= CheckWide("cursor.emoji.mid_backspace", model.current_line(),
                            L"a" + EmojiWide() + L"b");
        cursor &= CheckSize("cursor.emoji.mid_backspace.pos",
                            model.cursor_codepoint_index(), 1);

        model.ReplaceCurrentLine(L"git");
        cursor &= CheckSize("cursor.replace.end",
                            model.cursor_codepoint_index(), 3);

        model.ResetCurrentLine();
        {
            const std::wstring emoji = EmojiWide();
            model.AppendText(std::wstring_view(emoji).substr(0, 1));
            model.AppendText(std::wstring(1, emoji[1]) + L"z");
            cursor &= CheckWide("cursor.split_pair.line",
                                model.current_line(), emoji + L"z");
            cursor &= CheckSize("cursor.split_pair.erase",
                                model.EraseCountForCurrentLine(), 2);
            cursor &= CheckSize("cursor.split_pair.pos",
                                model.cursor_codepoint_index(), 2);
            model.MoveCursorLeft();
            cursor &= CheckSize("cursor.split_pair.left",
                                model.cursor_codepoint_index(), 1);
        }

        model.InvalidateCurrentLine();
        cursor &= CheckSize("cursor.invalidate.pos",
                            model.cursor_codepoint_index(), 0);
        cursor &= CheckBool("cursor.invalidate.left",
                            model.MoveCursorLeft(), false);
    }

    // RC-06-2: codepoint-range replacement for the current path token.
    bool replace_range = true;
    {
        CommandHistory model;
        model.AppendText(L"cd docs/sub");
        replace_range &= CheckBool("range.can",
                                   model.CanReplaceCodepointRange(3, 8, L"a b/"),
                                   true);
        replace_range &= CheckBool("range.ok",
                                   model.ReplaceCodepointRange(3, 8, L"a b/"),
                                   true);
        replace_range &= CheckWide("range.line", model.current_line(),
                                   L"cd a b/sub");
        replace_range &= CheckSize("range.cursor",
                                   model.cursor_codepoint_index(), 7);

        // Code-point indexes, not UTF-16 offsets, inside a surrogate pair.
        model.ResetCurrentLine();
        model.AppendText(L"cd a" + EmojiWide() + L"/f");
        replace_range &= CheckBool(
            "range.emoji.ok",
            model.ReplaceCodepointRange(4, 5, L"\u4E2D\u6587"), true);
        replace_range &= CheckWide("range.emoji.line", model.current_line(),
                                   L"cd a\u4E2D\u6587/f");
        replace_range &= CheckSize("range.emoji.cursor",
                                   model.cursor_codepoint_index(), 6);

        // Empty range inserts at the cursor index and positions after text.
        model.ResetCurrentLine();
        model.AppendText(L"cd docs/sub");
        replace_range &= CheckBool("range.insert.ok",
                                   model.ReplaceCodepointRange(3, 3, L"x"),
                                   true);
        replace_range &= CheckWide("range.insert.line", model.current_line(),
                                   L"cd xdocs/sub");
        replace_range &= CheckSize("range.insert.cursor",
                                   model.cursor_codepoint_index(), 4);

        // Empty replacement deletes the range.
        model.ResetCurrentLine();
        model.AppendText(L"cd docs/sub");
        replace_range &= CheckBool("range.delete.ok",
                                   model.ReplaceCodepointRange(3, 11, L""),
                                   true);
        replace_range &= CheckWide("range.delete.line", model.current_line(),
                                   L"cd ");
        replace_range &= CheckSize("range.delete.cursor",
                                   model.cursor_codepoint_index(), 3);

        // Invalid ranges and line_unknown reject without modifying the model.
        model.ResetCurrentLine();
        model.AppendText(L"cd docs");
        const std::wstring before = model.current_line();
        replace_range &= CheckBool("range.bad.order",
                                   model.CanReplaceCodepointRange(4, 3, L"x"),
                                   false);
        replace_range &= CheckBool("range.bad.order.run",
                                   model.ReplaceCodepointRange(4, 3, L"x"),
                                   false);
        replace_range &= CheckBool("range.bad.end",
                                   model.CanReplaceCodepointRange(3, 8, L"x"),
                                   false);
        replace_range &= CheckBool("range.bad.end.run",
                                   model.ReplaceCodepointRange(3, 8, L"x"),
                                   false);
        replace_range &= CheckWide("range.bad.line_kept",
                                   model.current_line(), before);
        replace_range &= CheckSize("range.bad.cursor_kept",
                                   model.cursor_codepoint_index(), 7);

        model.InvalidateCurrentLine();
        replace_range &= CheckBool(
            "range.unknown.can",
            model.CanReplaceCodepointRange(0, 0, L"x"), false);
        replace_range &= CheckBool(
            "range.unknown.run",
            model.ReplaceCodepointRange(0, 0, L"x"), false);

        // Result exceeding kMaxTrackedCommandLine fails atomically.
        model.ResetCurrentLine();
        model.AppendText(L"cd docs");
        const std::wstring too_long(kMaxTrackedCommandLine, L'x');
        replace_range &= CheckBool(
            "range.long.can",
            model.CanReplaceCodepointRange(3, 7, too_long), false);
        replace_range &= CheckBool(
            "range.long.run",
            model.ReplaceCodepointRange(3, 7, too_long), false);
        replace_range &= CheckWide("range.long.line_kept", model.current_line(),
                                   L"cd docs");
        replace_range &= CheckSize("range.long.cursor_kept",
                                   model.cursor_codepoint_index(), 7);
    }

    // RC-06-3: process-local shared history keyed by user/host/port.
    bool shared = true;
    {
        shared &= CheckWide(
            "shared.key",
            SharedHistoryStore::MakeKey(L"alice", L"Host.EXAMPLE", 22),
            L"alice\nhost.example\n22");

        SharedHistoryStore store;
        for (int i = 0; i < 2001; ++i) {
            store.Record(L"alice", L"Host.Example", 22,
                         L"cmd " + std::to_wstring(i));
        }
        const SharedHistoryStore::Snapshot* snapshot =
            store.Find(L"alice", L"host.example", 22);
        shared &= CheckSize("shared.cap", store.EntryCountByKey(
                                               SharedHistoryStore::MakeKey(
                                                   L"alice",
                                                   L"host.example", 22)),
                            2000);
        shared &= CheckBool("shared.cap.present", snapshot != nullptr, true);
        if (snapshot != nullptr) {
            shared &= CheckWide("shared.cap.newest", snapshot->entries.front(),
                                L"cmd 2000");
            shared &= CheckWide("shared.cap.oldest", snapshot->entries.back(),
                                L"cmd 1");
            const std::uint64_t before_rev = snapshot->revision;
            shared &= CheckBool(
                "shared.duplicate.ok",
                store.Record(L"alice", L"host.example", 22, L"  cmd 100  "),
                true);
            shared &= CheckWide("shared.duplicate.newest",
                                snapshot->entries.front(), L"cmd 100");
            shared &= CheckSize("shared.duplicate.count",
                                snapshot->entries.size(), 2000);
            shared &= CheckWide("shared.duplicate.second",
                                snapshot->entries[1], L"cmd 2000");
            shared &= CheckBool(
                "shared.duplicate.rev",
                snapshot->revision > before_rev, true);

            shared &= CheckBool(
                "shared.empty.reject",
                store.Record(L"alice", L"host.example", 22, L"   "),
                false);
            shared &= CheckBool(
                "shared.long.reject",
                store.Record(L"alice", L"host.example", 22,
                             std::wstring(kMaxTrackedCommandLine + 1, L'x')),
                false);
            shared &= CheckSize("shared.reject.count",
                                snapshot->entries.size(), 2000);

            const std::uint64_t failed_rev = snapshot->revision;
            FailNextSharedHistoryRecordForTesting();
            shared &= CheckBool(
                "shared.oom.reject",
                store.Record(L"alice", L"host.example", 22, L"oom command"),
                false);
            shared &= CheckSize("shared.oom.count", snapshot->entries.size(),
                                2000);
            shared &= CheckWide("shared.oom.kept", snapshot->entries.front(),
                                L"cmd 100");
            shared &= CheckBool("shared.oom.rev",
                                snapshot->revision == failed_rev, true);

            shared &= CheckBool(
                "shared.retry.ok",
                store.Record(L"alice", L"host.example", 22, L"after oom"),
                true);
            shared &= CheckWide("shared.retry.newest",
                                snapshot->entries.front(), L"after oom");
            shared &= CheckSize("shared.retry.count",
                                snapshot->entries.size(), 2000);
        }
    }

    {
        SharedHistoryStore store;
        CommandHistory a;
        CommandHistory b;
        CommandHistory c;
        CommandHistory d;
        shared &= CheckBool(
            "shared.bind.a",
            a.SetSharedHistory(&store, L"alice", L"Host.Example", 22), true);
        shared &= CheckBool(
            "shared.bind.b",
            b.SetSharedHistory(&store, L"alice", L"host.example", 22), true);
        shared &= CheckBool(
            "shared.bind.c",
            c.SetSharedHistory(&store, L"bob", L"host.example", 22), true);
        shared &= CheckBool(
            "shared.bind.d",
            d.SetSharedHistory(&store, L"alice", L"host.example", 2222), true);

        a.Record(L"cmd a1");
        b.Record(L"cmd b1");
        shared &= CheckEntries("shared.b.sees.a", b.RecentEntries(),
                               {L"cmd b1", L"cmd a1"});
        a.SetRemoteEntries({L"remote r1", L"cmd b1"});
        shared &= CheckEntries("shared.merge.order", a.RecentEntries(),
                               {L"cmd a1", L"cmd b1", L"remote r1"});
        shared &= CheckEntries("shared.query", a.Query(L"cmd"),
                               {L"cmd a1", L"cmd b1"});
        shared &= CheckEntries("shared.query.no_remote_dup",
                               a.Query(L"remote"), {L"remote r1"});

        c.Record(L"cmd c1");
        d.Record(L"cmd d1");
        shared &= CheckEntries("shared.iso.c", c.RecentEntries(), {L"cmd c1"});
        shared &= CheckEntries("shared.iso.d", d.RecentEntries(), {L"cmd d1"});
        shared &= CheckEntries("shared.iso.a.c1", a.Query(L"c1"), {});
        shared &= CheckEntries("shared.iso.a.d1", a.Query(L"d1"), {});

        const std::size_t before_unknown =
            store.EntryCount(L"alice", L"host.example", 22);
        a.InvalidateCurrentLine();
        a.AppendText(L"ghost command\r");
        shared &= CheckSize("shared.unknown.no_write",
                            store.EntryCount(L"alice", L"host.example", 22),
                            before_unknown);
        shared &= CheckEntries("shared.unknown.local", a.Query(L"ghost"), {});

        const std::uint64_t revision_before = a.revision();
        b.Record(L"shared new");
        shared &= CheckBool("shared.rev.cross", a.revision() != revision_before,
                            true);

        {
            CommandHistory transient;
            transient.SetSharedHistory(&store, L"alice", L"host.example", 22);
            transient.Record(L"before close");
        }
        CommandHistory reopened;
        reopened.SetSharedHistory(&store, L"alice", L"host.example", 22);
        shared &= CheckEntries("shared.survive.model",
                               reopened.Query(L"before close"),
                               {L"before close"});

        SharedHistoryStore many_store;
        CommandHistory many;
        many.SetSharedHistory(&many_store, L"u", L"h", 22);
        for (int i = 0; i < 70; ++i) {
            many_store.Record(L"u", L"h", 22,
                              L"match " + std::to_wstring(i));
        }
        const std::vector<std::wstring> many_matches =
            many.Query(L"match");
        shared &= CheckSize("shared.query.cap", many_matches.size(), 64);
        shared &= CheckWide("shared.query.cap.newest", many_matches.front(),
                            L"match 69");
        shared &= CheckWide("shared.query.cap.oldest", many_matches.back(),
                            L"match 6");

        shared &= CheckBool(
            "shared.empty_host.bind",
            many.SetSharedHistory(&many_store, L"u", L"h", 0), true);
        shared &= CheckBool("shared.zero_disabled",
                            many.shared_history_enabled(), false);
        shared &= CheckBool(
            "shared.empty_host.bind2",
            many.SetSharedHistory(&many_store, L"u", L"", 22), true);
        shared &= CheckBool("shared.empty_host_disabled",
                            many.shared_history_enabled(), false);
    }

    // CR25-02: full path-extraction source includes shared entries without the
    // 64-match cap, de-duplicates by command text and orders local -> shared
    // -> remote (each newest-first).
    {
        SharedHistoryStore merge_store;
        CommandHistory ma;
        ma.SetSharedHistory(&merge_store, L"u", L"h", 22);
        ma.Record(L"cd /local/one");
        ma.Record(L"cd /shared/dup");
        merge_store.Record(L"u", L"h", 22, L"cd /shared/dup");
        for (int i = 0; i < 70; ++i) {
            merge_store.Record(L"u", L"h", 22,
                               L"cd /shared/item" + std::to_wstring(i));
        }
        ma.SetRemoteEntries({L"cd /remote/one", L"cd /shared/item69"});
        const std::vector<std::wstring> merged =
            ma.MergedEntriesForPathExtraction();
        shared &= CheckSize("merge.total_uncapped", merged.size(), 73);
        if (merged.size() == 73) {
            shared &= CheckWide("merge.local_newest0", merged[0],
                                L"cd /shared/dup");
            shared &= CheckWide("merge.local_newest1", merged[1],
                                L"cd /local/one");
            shared &= CheckWide("merge.shared_newest", merged[2],
                                L"cd /shared/item69");
            shared &= CheckWide("merge.shared_oldest_not_dropped", merged[71],
                                L"cd /shared/item0");
            shared &= CheckWide("merge.remote_last", merged[72],
                                L"cd /remote/one");
        }
        CommandHistory unbound;
        unbound.Record(L"cd local");
        unbound.SetRemoteEntries({L"cd rem"});
        shared &= CheckEntries("merge.unbound", 
                               unbound.MergedEntriesForPathExtraction(),
                               {L"cd local", L"cd rem"});
    }

    const bool pass =
        matching && bash && zsh && fish && utf8 && limits && history &&
        unknown && atomic_record && replace_failure && cursor &&
        replace_range && shared;
    std::printf(
        "command_history matching=%d bash=%d zsh=%d fish=%d utf8=%d "
        "limits=%d merge=%d atomic=%d replace=%d cursor=%d shared=%d "
        "exit=%d\n",
        matching ? 1 : 0, bash ? 1 : 0, zsh ? 1 : 0, fish ? 1 : 0,
        utf8 ? 1 : 0, limits ? 1 : 0, history ? 1 : 0,
        atomic_record ? 1 : 0, replace_failure ? 1 : 0, cursor ? 1 : 0,
        shared ? 1 : 0, pass ? 0 : 1);
    return pass ? 0 : 1;
}