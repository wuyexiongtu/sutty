#include "cd_path_prediction.h"

#include <cstdio>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

using sutty::app::BuildCdSuggestionItems;
using sutty::app::BuildPathSuggestionItems;
using sutty::app::CdPathEntry;
using sutty::app::CdPathParseResult;
using sutty::app::CdPathRoot;
using sutty::app::CdPredictionDirectoryKey;
using sutty::app::CdSuggestionItem;
using sutty::app::CdSuggestionKind;
using sutty::app::ExtractHistoryDirectoryNames;
using sutty::app::ExtractHistoryPathNames;
using sutty::app::FormatCdDirectoryFillCommand;
using sutty::app::FormatPathFillCommand;
using sutty::app::ParseCdDirectoryListing;
using sutty::app::ParseCdPathPredictionLine;
using sutty::app::ParsePathListing;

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

bool CheckStrings(const char* label, const std::vector<std::wstring>& actual,
                  const std::vector<std::wstring>& expected) {
    bool ok = CheckSize((std::string(label) + ".size").c_str(), actual.size(),
                        expected.size());
    const std::size_t count =
        actual.size() < expected.size() ? actual.size() : expected.size();
    for (std::size_t index = 0; index < count; ++index) {
        ok &= CheckWide((std::string(label) + ".entry").c_str(), actual[index],
                        expected[index]);
    }
    return ok;
}

bool CheckParse(const char* label, const CdPathParseResult& actual, bool active,
                CdPathRoot root, const std::wstring& query_directory,
                const std::wstring& directory_part,
                const std::wstring& prefix) {
    bool ok = true;
    ok &= CheckBool((std::string(label) + ".active").c_str(), actual.active,
                    active);
    if (actual.root != root) {
        std::printf("FAIL %s.root\n", label);
        ok = false;
    }
    ok &= CheckWide((std::string(label) + ".query").c_str(),
                    actual.query_directory, query_directory);
    ok &= CheckWide((std::string(label) + ".dirpart").c_str(),
                    actual.directory_part, directory_part);
    ok &= CheckWide((std::string(label) + ".prefix").c_str(), actual.prefix,
                    prefix);
    return ok;
}

bool CheckItem(const char* label, const CdSuggestionItem& actual,
               CdSuggestionKind kind, const std::wstring& display,
               const std::wstring& fill, bool in_history) {
    bool ok = true;
    if (actual.kind != kind) {
        std::printf("FAIL %s.kind\n", label);
        ok = false;
    }
    ok &= CheckWide((std::string(label) + ".display").c_str(), actual.display,
                    display);
    ok &= CheckWide((std::string(label) + ".fill").c_str(), actual.fill_command,
                    fill);
    ok &= CheckBool((std::string(label) + ".in_history").c_str(),
                    actual.in_history_directory, in_history);
    return ok;
}

std::wstring RepeatAscii(wchar_t ch, std::size_t count) {
    return std::wstring(count, ch);
}

}  // namespace

int main() {
    bool parse = true;
    {
        const std::wstring cwd = L"/home/jm/proj";
        parse &= CheckParse("parse.empty", ParseCdPathPredictionLine(L"cd ", cwd),
                            true, CdPathRoot::kCwd, L"/home/jm/proj", L"", L"");
        parse &= CheckParse("parse.blank",
                            ParseCdPathPredictionLine(L"  cd   ", cwd), true,
                            CdPathRoot::kCwd, L"/home/jm/proj", L"", L"");
        parse &= CheckParse("parse.tab",
                            ParseCdPathPredictionLine(L"cd\tdocs/su", cwd), true,
                            CdPathRoot::kCwd, L"/home/jm/proj/docs", L"docs/",
                            L"su");
        parse &= CheckParse("parse.relative",
                            ParseCdPathPredictionLine(L"cd docs", cwd), true,
                            CdPathRoot::kCwd, L"/home/jm/proj", L"", L"docs");
        parse &= CheckParse("parse.dot",
                            ParseCdPathPredictionLine(L"cd ./", cwd), true,
                            CdPathRoot::kCwd, L"/home/jm/proj", L"./", L"");
        parse &= CheckParse("parse.parent",
                            ParseCdPathPredictionLine(L"cd ../", cwd), true,
                            CdPathRoot::kCwd, L"/home/jm", L"../", L"");
        parse &= CheckParse("parse.parent_prefix",
                            ParseCdPathPredictionLine(L"cd ../pr", cwd), true,
                            CdPathRoot::kCwd, L"/home/jm", L"../", L"pr");
        parse &= CheckParse(
            "parse.absolute_norm",
            ParseCdPathPredictionLine(L"cd /home//jm/../jm/pr", cwd), true,
            CdPathRoot::kAbsolute, L"/home/jm", L"/home//jm/../jm/", L"pr");
        parse &= CheckParse("parse.root",
                            ParseCdPathPredictionLine(L"cd /", cwd), true,
                            CdPathRoot::kAbsolute, L"/", L"/", L"");
        parse &= CheckParse("parse.home_root",
                            ParseCdPathPredictionLine(L"cd ~/", cwd), true,
                            CdPathRoot::kHome, L"", L"~/", L"");
        parse &= CheckParse("parse.home_prefix",
                            ParseCdPathPredictionLine(L"cd ~/pro", cwd), true,
                            CdPathRoot::kHome, L"", L"~/", L"pro");
        parse &= CheckParse("parse.home_sub",
                            ParseCdPathPredictionLine(L"cd ~/a/b", cwd), true,
                            CdPathRoot::kHome, L"a", L"~/a/", L"b");
        parse &= CheckParse("parse.home_parent_prefix",
                            ParseCdPathPredictionLine(L"cd ~/../x", cwd), true,
                            CdPathRoot::kHome, L"..", L"~/../", L"x");
        parse &= CheckParse(
            "parse.home_norm",
            ParseCdPathPredictionLine(L"cd ~/a/../b/", cwd), true,
            CdPathRoot::kHome, L"b", L"~/a/../b/", L"");

        const wchar_t* inactive_lines[] = {
            L"",          L"   ",       L"cd",         L"cdrom x",
            L"CD docs",   L"echo cd x", L"cd -",       L"cd -P",
            L"cd docs ",  L"cd a b",    L"cd $HOME",   L"cd *",
            L"cd docs;ls", L"cd ~",     L"cd ~root/x", L"cd docs\n",
            L"cd 'unclosed", L"cd \"unclosed", L"cd docs\\",
            L"cd $(pwd)", L"cd docs|cat", L"cd docs>out",
        };
        for (std::size_t i = 0; i < sizeof(inactive_lines) /
                                           sizeof(inactive_lines[0]);
             ++i) {
            const std::string label =
                "parse.inactive[" + std::to_string(i) + "]";
            parse &= CheckParse(label.c_str(),
                                ParseCdPathPredictionLine(inactive_lines[i], cwd),
                                false, CdPathRoot::kNone, L"", L"", L"");
        }
        parse &= CheckParse("parse.inactive_cwd_empty",
                            ParseCdPathPredictionLine(L"cd /tmp", L""), false,
                            CdPathRoot::kNone, L"", L"", L"");
        parse &= CheckParse("parse.inactive_cwd_relative",
                            ParseCdPathPredictionLine(L"cd docs", L"home/jm"),
                            false, CdPathRoot::kNone, L"", L"", L"");
        parse &= CheckParse("parse.inactive_cwd_control",
                            ParseCdPathPredictionLine(L"cd docs", L"/home/\n"),
                            false, CdPathRoot::kNone, L"", L"", L"");

        parse &= CheckWide("key.cwd",
                           CdPredictionDirectoryKey(
                               ParseCdPathPredictionLine(L"cd docs/su", cwd)),
                           L"cwd:/home/jm/proj/docs");
        parse &= CheckWide("key.home",
                           CdPredictionDirectoryKey(
                               ParseCdPathPredictionLine(L"cd ~/a/b", cwd)),
                           L"home:a");
        parse &= CheckWide("key.abs",
                           CdPredictionDirectoryKey(
                               ParseCdPathPredictionLine(L"cd /tmp/", cwd)),
                           L"abs:/tmp");
        parse &= CheckWide("key.inactive",
                           CdPredictionDirectoryKey(ParseCdPathPredictionLine(
                               L"git", cwd)),
                           L"");

        // RC-06-2: token range / cursor-aware query and quoting/escaping.
        const CdPathParseResult token_parse =
            ParseCdPathPredictionLine(L"cd docs/sub", cwd);
        parse &= CheckBool("token.range.active", token_parse.active, true);
        parse &= CheckSize("token.range.begin", token_parse.token_begin, 3);
        parse &= CheckSize("token.range.end", token_parse.token_end, 11);
        parse &= CheckWide("token.range.query", token_parse.replacement_query,
                           L"docs/sub");
        const CdPathParseResult mid_parse =
            ParseCdPathPredictionLine(L"cd docs/sub", cwd, 5);
        parse &= CheckBool("token.mid.active", mid_parse.active, true);
        parse &= CheckSize("token.mid.begin", mid_parse.token_begin, 3);
        parse &= CheckSize("token.mid.end", mid_parse.token_end, 11);
        parse &= CheckWide("token.mid.query", mid_parse.replacement_query,
                           L"do");
        parse &= CheckWide("token.mid.prefix", mid_parse.prefix, L"do");
        parse &= CheckWide("token.mid.dirpart", mid_parse.directory_part, L"");
        parse &= CheckWide("token.mid.cmdprefix", mid_parse.command_prefix,
                           L"cd ");
        parse &= CheckBool(
            "token.outside.inactive",
            !ParseCdPathPredictionLine(L"cp a  b", cwd, 5).active, true);
        parse &= CheckBool(
            "token.cursor_start.inactive",
            !ParseCdPathPredictionLine(L"cd docs", cwd, 0).active, true);
        parse &= CheckBool(
            "token.cursor_before_space.inactive",
            !ParseCdPathPredictionLine(L"cd docs", cwd, 2).active, true);

        const CdPathParseResult quoted =
            ParseCdPathPredictionLine(L"cd 'docs'", cwd);
        parse &= CheckParse("quote.single", quoted, true,
                            CdPathRoot::kCwd, cwd, L"", L"docs");
        parse &= CheckWide("quote.single.query", quoted.replacement_query,
                           L"docs");
        parse &= CheckParse("quote.double",
                            ParseCdPathPredictionLine(L"cd \"docs\"", cwd),
                            true, CdPathRoot::kCwd, cwd, L"", L"docs");
        const CdPathParseResult escaped =
            ParseCdPathPredictionLine(L"cd docs\\x", cwd);
        parse &= CheckParse("escape.simple", escaped, true,
                            CdPathRoot::kCwd, cwd, L"", L"docsx");
        const CdPathParseResult quoted_dir =
            ParseCdPathPredictionLine(L"cd 'my dir'/f", cwd);
        parse &= CheckParse("quote.directory", quoted_dir, true,
                            CdPathRoot::kCwd, L"/home/jm/proj/my dir",
                            L"'my dir'/", L"f");
        parse &= CheckWide("quote.directory.replace",
                           quoted_dir.replacement_query, L"my dir/f");
        parse &= CheckWide("quote.directory.cmdprefix",
                           quoted_dir.command_prefix, L"cd ");
        const CdPathParseResult escaped_dir =
            ParseCdPathPredictionLine(L"cd my\\ dir/fi", cwd);
        parse &= CheckParse("escape.directory", escaped_dir, true,
                            CdPathRoot::kCwd, L"/home/jm/proj/my dir",
                            L"'my dir'/", L"fi");
        std::wstring quoted_fill;
        parse &= CheckBool(
            "quote.fill",
            FormatPathFillCommand(quoted_dir, L"file.txt", false,
                                  &quoted_fill),
            true);
        parse &= CheckWide("quote.fill.value", quoted_fill,
                           L"cd 'my dir'/file.txt");
        parse &= CheckBool(
            "quote.fill.dir",
            FormatPathFillCommand(quoted_dir, L"sub", true, &quoted_fill),
            true);
        parse &= CheckWide("quote.fill.dir.value", quoted_fill,
                           L"cd 'my dir'/sub/");
        // CR25-03: POSIX double-quote backslash rules. Only $, `, ", \\ and
        // newline are special inside double quotes; other \x keeps '\'.
        const std::wstring bs(1, L'\\');
        const std::wstring dq_bs_b = std::wstring(L"cd \"a") + bs + L"b\"";
        const std::size_t dq_close = dq_bs_b.rfind(L'"');
        parse &= CheckParse(
            "quote.dq_non_special",
            ParseCdPathPredictionLine(dq_bs_b, cwd, dq_close), true,
            CdPathRoot::kCwd, cwd, L"", L"a\\b");
        parse &= CheckWide(
            "quote.dq_non_special.end.repl",
            ParseCdPathPredictionLine(dq_bs_b, cwd).replacement_query,
            L"a\\b");
        const std::wstring dq_bs_path =
            std::wstring(L"cd \"dir") + bs + L"name/sub\"";
        const CdPathParseResult dq_bs_dir = ParseCdPathPredictionLine(
            dq_bs_path, cwd, dq_bs_path.rfind(L'"'));
        parse &= CheckParse("quote.dq_non_special.dir", dq_bs_dir, true,
                            CdPathRoot::kCwd, cwd + L"/dir\\name",
                            L"'dir\\name'/", L"sub");
        parse &= CheckWide("quote.dq_non_special.dir.replace",
                           dq_bs_dir.replacement_query, L"dir\\name/sub");
        std::wstring dq_bs_fill;
        parse &= CheckBool(
            "quote.dq_non_special.fill",
            FormatPathFillCommand(dq_bs_dir, L"file.txt", false,
                                  &dq_bs_fill),
            true);
        parse &= CheckWide("quote.dq_non_special.fill.value", dq_bs_fill,
                           L"cd 'dir\\name'/file.txt");
        parse &= CheckWide(
            "quote.dq_special.quote",
            ParseCdPathPredictionLine(L"cd \"a\\\"b\"", cwd).replacement_query,
            L"a\"b");
        const std::wstring dq_esc_bs =
            std::wstring(L"cd \"a") + bs + bs + L"b\"";
        parse &= CheckWide(
            "quote.dq_special.backslash",
            ParseCdPathPredictionLine(dq_esc_bs, cwd,
                                      dq_esc_bs.rfind(L'"'))
                .replacement_query,
            L"a\\b");
        parse &= CheckWide(
            "quote.dq_cursor_before_bs",
            ParseCdPathPredictionLine(dq_bs_b, cwd, 5).replacement_query,
            L"a");
        parse &= CheckBool(
            "quote.dq_cursor_after_bs.active",
            ParseCdPathPredictionLine(dq_bs_b, cwd, 6).active, true);
        parse &= CheckWide(
            "quote.single_backslash_unchanged",
            ParseCdPathPredictionLine(
                std::wstring(L"cd 'a") + bs + L"b'", cwd).replacement_query,
            L"a\\b");
        parse &= CheckWide(
            "escape.unquoted_backslash_unchanged",
            ParseCdPathPredictionLine(std::wstring(L"cd a") + bs + L"b", cwd)
                .replacement_query,
            L"ab");
        const std::wstring dq_dollar = std::wstring(L"cd \"a") + bs + L"$b\"";
        parse &= CheckBool(
            "quote.dollar_contract.still_inactive",
            ParseCdPathPredictionLine(dq_dollar, cwd, dq_dollar.rfind(L'"'))
                .active,
            false);

        // Surrogate pairs count as one code point for token ranges.
        const std::wstring emoji_line = L"cd " + std::wstring(1, 0xD83D) +
                                        std::wstring(1, 0xDE00) + L"/x";
        const CdPathParseResult emoji_parse =
            ParseCdPathPredictionLine(emoji_line, cwd);
        parse &= CheckBool("emoji.active", emoji_parse.active, true);
        parse &= CheckSize("emoji.begin", emoji_parse.token_begin, 3);
        parse &= CheckSize("emoji.end", emoji_parse.token_end, 6);
        parse &= CheckWide("emoji.prefix", emoji_parse.prefix, L"x");
    }

    bool listing = true;
    {
        const std::string long_ok(255, 'a');
        const std::string long_bad(256, 'b');
        const std::string raw =
            "docs/\nfile.txt\nMy Dir/\n\xE4\xB8\xAD\xE6\x96\x87/\r\n"
            "bad\xFF/\nline\t/\n../\n/\nfoo//\n" +
            long_ok + "/\n" + long_bad + "/\n";
        const std::vector<std::wstring> valid = ParseCdDirectoryListing(raw);
        listing &= CheckSize("listing.valid.count", valid.size(), 4);
        if (valid.size() == 4) {
            listing &= CheckWide("listing.valid[0]", valid[0], L"My Dir");
            listing &= CheckWide("listing.valid[1]", valid[1],
                                 std::wstring(255, L'a'));
            listing &= CheckWide("listing.valid[2]", valid[2], L"docs");
            listing &= CheckWide("listing.valid[3]", valid[3], L"\u4E2D\u6587");
        }
        listing &= CheckStrings("listing.case",
                                ParseCdDirectoryListing("docs/\nDocs/\ndocs/\n"),
                                {L"Docs", L"docs"});

        std::string many;
        for (int i = 204; i >= 0; --i) {
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "d%03d/\n", i);
            many += buffer;
        }
        const std::vector<std::wstring> capped = ParseCdDirectoryListing(many);
        listing &= CheckSize("listing.cap.count", capped.size(), 200);
        if (!capped.empty()) {
            listing &= CheckWide("listing.cap.front", capped.front(), L"d000");
            listing &= CheckWide("listing.cap.back", capped.back(), L"d199");
        }
    }

    bool history = true;
    {
        const std::vector<std::wstring> entries = {
            L"cd projects",
            L"cd docs/sub/",
            L"cd '/home/jm/my dir'",
            L"cd \"/var/log\"",
            L"cd ./a/../b/",
            L"cd ~/work",
            L"cd -",
            L"cd -P x",
            L"cd $HOME/x",
            L"cd $(pwd)",
            L"cd a; echo x",
            L"cd a b",
            L"echo cd foo",
            L"cd \"a b",
            L"cd",
            L"cd /",
            L"cd 'a;b'",
        };
        const std::unordered_set<std::wstring> names =
            ExtractHistoryDirectoryNames(entries);
        const wchar_t* expected[] = {
            L"projects", L"docs", L"sub", L"home", L"jm",
            L"my dir",   L"var",  L"log", L"a",    L"b",
            L"work",
        };
        for (std::size_t i = 0; i < sizeof(expected) / sizeof(expected[0]);
             ++i) {
            const std::string label =
                "history.has[" + std::to_string(i) + "]";
            history &= CheckBool(label.c_str(),
                                 names.find(expected[i]) != names.end(), true);
        }
        const wchar_t* excluded[] = {
            L"-", L"HOME", L"pwd", L"foo", L"x", L"~", L".", L"..", L"a;b",
        };
        for (std::size_t i = 0; i < sizeof(excluded) / sizeof(excluded[0]);
             ++i) {
            const std::string label =
                "history.absent[" + std::to_string(i) + "]";
            history &= CheckBool(label.c_str(),
                                 names.find(excluded[i]) == names.end(), true);
        }
    }

    bool format = true;
    {
        const std::wstring cwd = L"/home/jm/proj";
        const CdPathParseResult cwd_docs =
            ParseCdPathPredictionLine(L"cd docs/su", cwd);
        const CdPathParseResult cwd_root =
            ParseCdPathPredictionLine(L"cd ", cwd);
        const CdPathParseResult home =
            ParseCdPathPredictionLine(L"cd ~/do", cwd);
        const CdPathParseResult dot =
            ParseCdPathPredictionLine(L"cd ./do", cwd);
        const CdPathParseResult parent =
            ParseCdPathPredictionLine(L"cd ../do", cwd);
        const CdPathParseResult absolute =
            ParseCdPathPredictionLine(L"cd /tmp/do", cwd);
        const CdPathParseResult home_parent =
            ParseCdPathPredictionLine(L"cd ~/../x", cwd);
        const CdPathParseResult inactive =
            ParseCdPathPredictionLine(L"git status", cwd);

        auto expect_fill = [&](const char* label, const CdPathParseResult& p,
                               const wchar_t* name, const wchar_t* expected) {
            std::wstring fill;
            const bool ok = FormatCdDirectoryFillCommand(p, name, &fill);
            bool pass = CheckBool((std::string(label) + ".ok").c_str(), ok,
                                  true);
            pass &= CheckWide(label, fill, expected);
            format &= pass;
        };
        expect_fill("format.sub", cwd_docs, L"sub", L"cd docs/sub/");
        expect_fill("format.space", cwd_root, L"my dir", L"cd 'my dir'/");
        expect_fill("format.quote", cwd_root, L"a'b", L"cd 'a'\\''b'/");
        expect_fill("format.dollar", cwd_root, L"$HOME", L"cd '$HOME'/");
        expect_fill("format.dash", cwd_root, L"-x", L"cd ./-x/");
        expect_fill("format.unicode", cwd_root, L"\u4E2D\u6587",
                    L"cd \u4E2D\u6587/");
        expect_fill("format.tilde_name", cwd_root, L"~foo", L"cd '~foo'/");
        expect_fill("format.equals", cwd_root, L"a=b", L"cd 'a=b'/");
        expect_fill("format.dash_space", cwd_root, L"-a b", L"cd ./'-a b'/");
        expect_fill("format.home", home, L"docs", L"cd ~/docs/");
        expect_fill("format.dot", dot, L"docs", L"cd ./docs/");
        expect_fill("format.parent", parent, L"docs", L"cd ../docs/");
        expect_fill("format.absolute", absolute, L"docs", L"cd /tmp/docs/");
        expect_fill("format.home_parent", home_parent, L"yz",
                    L"cd ~/../yz/");

        std::wstring fill = L"sentinel";
        format &= CheckBool("format.inactive",
                            FormatCdDirectoryFillCommand(inactive, L"docs",
                                                         &fill),
                            false);
        format &= CheckWide("format.inactive.cleared", fill, L"");
        fill = L"sentinel";
        format &= CheckBool("format.slash",
                            FormatCdDirectoryFillCommand(cwd_root, L"a/b",
                                                         &fill),
                            false);
        format &= CheckWide("format.slash.cleared", fill, L"");
        format &= CheckBool("format.dotdot",
                            FormatCdDirectoryFillCommand(cwd_root, L"..",
                                                         &fill),
                            false);
        format &= CheckBool("format.control",
                            FormatCdDirectoryFillCommand(cwd_root, L"a\nb",
                                                         &fill),
                            false);
        format &= CheckBool("format.null_out",
                            FormatCdDirectoryFillCommand(cwd_root, L"docs",
                                                         nullptr),
                            false);
        const std::wstring long_bad(256, L'b');
        format &= CheckBool("format.long",
                            FormatCdDirectoryFillCommand(cwd_root, long_bad,
                                                         &fill),
                            false);
    }

    bool merged = true;
    {
        const std::wstring cwd = L"/home/jm/proj";
        const CdPathParseResult parse_root =
            ParseCdPathPredictionLine(L"cd ", cwd);
        const std::vector<std::wstring> dirs = {
            L"zeta", L"alpha", L"docs", L"docs", L"bad/name",
            L"bad\nname", L"\u4E2D\u6587", L"B", L"a",
        };
        const std::unordered_set<std::wstring> history_dirs = {
            L"zeta", L"docs", L"\u4E2D\u6587",
        };
        const std::vector<std::wstring> history_matches = {
            L"cd zeta", L"ls docs", L"echo hi", L"cd zeta",
            L"cd alpha", L"cd 'docs'", L"cd other", L"",
        };
        const std::vector<CdSuggestionItem> items = BuildCdSuggestionItems(
            parse_root, dirs, history_dirs, history_matches);
        merged &= CheckSize("merged.count", items.size(), 9);
        if (items.size() == 9) {
            merged &= CheckItem("merged[0]", items[0],
                                CdSuggestionKind::kDirectory, L"cd docs",
                                L"cd docs/", true);
            merged &= CheckItem("merged[1]", items[1],
                                CdSuggestionKind::kDirectory, L"cd zeta",
                                L"cd zeta/", true);
            merged &= CheckItem("merged[2]", items[2],
                                CdSuggestionKind::kDirectory, L"cd \u4E2D\u6587",
                                L"cd \u4E2D\u6587/", true);
            merged &= CheckItem("merged[3]", items[3],
                                CdSuggestionKind::kDirectory, L"cd B", L"cd B/",
                                false);
            merged &= CheckItem("merged[4]", items[4],
                                CdSuggestionKind::kDirectory, L"cd a", L"cd a/",
                                false);
            merged &= CheckItem("merged[5]", items[5],
                                CdSuggestionKind::kDirectory, L"cd alpha",
                                L"cd alpha/", false);
            merged &= CheckItem("merged[6]", items[6],
                                CdSuggestionKind::kHistoryCommand, L"ls docs",
                                L"ls docs", false);
            merged &= CheckItem("merged[7]", items[7],
                                CdSuggestionKind::kHistoryCommand, L"echo hi",
                                L"echo hi", false);
            merged &= CheckItem("merged[8]", items[8],
                                CdSuggestionKind::kHistoryCommand, L"cd other",
                                L"cd other", false);
        }

        const CdPathParseResult parse_case =
            ParseCdPathPredictionLine(L"cd Do", cwd);
        const std::vector<CdSuggestionItem> filtered = BuildCdSuggestionItems(
            parse_case, {L"Docs", L"docs", L"Door"}, {}, {});
        merged &= CheckSize("merged.prefix.count", filtered.size(), 2);
        if (filtered.size() == 2) {
            merged &= CheckWide("merged.prefix[0]", filtered[0].display,
                                L"cd Docs");
            merged &= CheckWide("merged.prefix[1]", filtered[1].display,
                                L"cd Door");
        }

        std::vector<std::wstring> many_dirs;
        for (int i = 69; i >= 0; --i) {
            many_dirs.push_back(L"d" + (i < 10 ? std::wstring(L"0") :
                                                       std::wstring()) +
                                std::to_wstring(i));
        }
        const std::vector<CdSuggestionItem> dir_capped =
            BuildCdSuggestionItems(parse_root, many_dirs, {}, {L"echo hi"});
        merged &= CheckSize("merged.cap_dirs.count", dir_capped.size(), 64);
        if (!dir_capped.empty()) {
            merged &= CheckWide("merged.cap_dirs.front",
                                dir_capped.front().display, L"cd d00");
            merged &= CheckWide("merged.cap_dirs.back",
                                dir_capped.back().display, L"cd d63");
            merged &= CheckBool("merged.cap_dirs.no_history",
                                dir_capped.back().kind ==
                                    CdSuggestionKind::kDirectory,
                                true);
        }

        std::vector<std::wstring> sixty_dirs;
        for (int i = 0; i < 60; ++i) {
            sixty_dirs.push_back(L"dir" + (i < 10 ? std::wstring(L"0") :
                                                       std::wstring()) +
                                 std::to_wstring(i));
        }
        std::vector<std::wstring> ten_history;
        for (int i = 0; i < 10; ++i) {
            ten_history.push_back(L"h" + std::to_wstring(i));
        }
        const std::vector<CdSuggestionItem> mixed_capped =
            BuildCdSuggestionItems(parse_root, sixty_dirs, {}, ten_history);
        merged &= CheckSize("merged.cap_mixed.count", mixed_capped.size(), 64);
        if (mixed_capped.size() == 64) {
            merged &= CheckItem("merged.cap_mixed[59]", mixed_capped[59],
                                CdSuggestionKind::kDirectory, L"cd dir59",
                                L"cd dir59/", false);
            merged &= CheckItem("merged.cap_mixed[60]", mixed_capped[60],
                                CdSuggestionKind::kHistoryCommand, L"h0", L"h0",
                                false);
            merged &= CheckItem("merged.cap_mixed[63]", mixed_capped[63],
                                CdSuggestionKind::kHistoryCommand, L"h3", L"h3",
                                false);
        }

        const CdPathParseResult inactive =
            ParseCdPathPredictionLine(L"git", cwd);
        const std::vector<CdSuggestionItem> only_history =
            BuildCdSuggestionItems(inactive, {L"docs"}, {}, {L"ls", L"ls",
                                                             L"pwd", L""});
        merged &= CheckSize("merged.inactive.count", only_history.size(), 2);
        if (only_history.size() == 2) {
            merged &= CheckItem("merged.inactive[0]", only_history[0],
                                CdSuggestionKind::kHistoryCommand, L"ls", L"ls",
                                false);
            merged &= CheckItem("merged.inactive[1]", only_history[1],
                                CdSuggestionKind::kHistoryCommand, L"pwd", L"pwd",
                                false);
        }
    }

    bool rc062 = true;
    {
        const std::wstring cwd = L"/home/jm/proj";
        // Hidden entries only show when the typed basename starts with '.'.
        const std::vector<CdPathEntry> entries = {
            {L".git", true}, {L".env", false}, {L"docs", true},
            {L"file.txt", false}, {L"a b", true},
        };
        const std::vector<CdSuggestionItem> plain =
            BuildPathSuggestionItems(ParseCdPathPredictionLine(L"cd ", cwd),
                                     entries, {}, {});
        rc062 &= CheckSize("rc062.hidden.cd.plain", plain.size(), 2);
        if (plain.size() == 2) {
            rc062 &= CheckWide("rc062.hidden.cd[0]", plain[0].display,
                               L"cd 'a b'");
            rc062 &= CheckWide("rc062.hidden.cd[1]", plain[1].display,
                               L"cd docs");
        }
        const std::vector<CdSuggestionItem> dotted =
            BuildPathSuggestionItems(ParseCdPathPredictionLine(L"cd .", cwd),
                                     entries, {}, {});
        rc062 &= CheckSize("rc062.hidden.dot.count", dotted.size(), 1);
        if (!dotted.empty()) {
            rc062 &= CheckWide("rc062.hidden.dot", dotted[0].display,
                               L"cd .git");
        }
        const std::vector<CdSuggestionItem> cat_plain =
            BuildPathSuggestionItems(ParseCdPathPredictionLine(L"cat ", cwd),
                                     entries, {}, {});
        rc062 &= CheckSize("rc062.hidden.cat.plain", cat_plain.size(), 3);
        const std::vector<CdSuggestionItem> cat_dot =
            BuildPathSuggestionItems(ParseCdPathPredictionLine(L"cat .", cwd),
                                     entries, {}, {});
        rc062 &= CheckSize("rc062.hidden.cat.dot", cat_dot.size(), 2);

        // Path items carry a token replacement; history items leave it empty.
        const CdPathParseResult root_parse =
            ParseCdPathPredictionLine(L"cd ", cwd);
        const std::vector<CdSuggestionItem> root_items =
            BuildPathSuggestionItems(root_parse, entries, {}, {L"echo hi"});
        rc062 &= CheckSize("rc062.repl.count", root_items.size(), 3);
        if (root_items.size() == 3) {
            rc062 &= CheckWide("rc062.repl.spaces", root_items[0].replacement,
                               L"'a b'/");
            rc062 &= CheckWide("rc062.repl.docs", root_items[1].replacement,
                               L"docs/");
            rc062 &= CheckWide("rc062.repl.history",
                               root_items[2].replacement, L"");
        }

        const CdPathParseResult quoted_dir =
            ParseCdPathPredictionLine(L"cat 'my dir'/f", cwd);
        const std::vector<CdSuggestionItem> quoted_items =
            BuildPathSuggestionItems(
                quoted_dir, {{L"file.txt", false}}, {}, {});
        rc062 &= CheckSize("rc062.quoted.count", quoted_items.size(), 1);
        if (!quoted_items.empty()) {
            rc062 &= CheckWide("rc062.quoted.replacement",
                               quoted_items[0].replacement,
                               L"'my dir'/file.txt");
            rc062 &= CheckWide("rc062.quoted.fill",
                               quoted_items[0].fill_command,
                               L"cat 'my dir'/file.txt");
        }

        const CdPathParseResult dash_parse =
            ParseCdPathPredictionLine(L"cd ", cwd);
        const std::vector<CdSuggestionItem> dash_items =
            BuildPathSuggestionItems(dash_parse, {{L"-dash", true}}, {}, {});
        rc062 &= CheckSize("rc062.dash.count", dash_items.size(), 1);
        if (!dash_items.empty()) {
            rc062 &= CheckWide("rc062.dash.replacement",
                               dash_items[0].replacement, L"./-dash/");
            rc062 &= CheckWide("rc062.dash.display", dash_items[0].display,
                               L"cd ./-dash");
        }

        const CdPathParseResult ls_my =
            ParseCdPathPredictionLine(L"ls my", cwd);
        const std::vector<CdSuggestionItem> ls_items =
            BuildPathSuggestionItems(ls_my, {{L"my file.txt", false}}, {}, {});
        rc062 &= CheckSize("rc062.ls.quote.count", ls_items.size(), 1);
        if (!ls_items.empty()) {
            rc062 &= CheckWide("rc062.ls.quote.replacement",
                               ls_items[0].replacement, L"'my file.txt'");
        }

        const CdPathParseResult mid_parse =
            ParseCdPathPredictionLine(L"cd docs/sub", cwd, 5);
        const std::vector<CdSuggestionItem> mid_items =
            BuildPathSuggestionItems(mid_parse, {{L"door", true}}, {}, {});
        rc062 &= CheckSize("rc062.mid.count", mid_items.size(), 1);
        if (!mid_items.empty()) {
            rc062 &= CheckWide("rc062.mid.replacement",
                               mid_items[0].replacement, L"door/");
        }
    }

    bool readonly = true;
    {
        const std::wstring cwd = L"/home/jm/proj";
        const wchar_t* dir_commands[] = {L"cd ", L"pushd "};
        for (const wchar_t* line : dir_commands) {
            const CdPathParseResult parsed =
                ParseCdPathPredictionLine(line, cwd);
            readonly &= CheckParse("ro.dir.parse", parsed, true,
                                   CdPathRoot::kCwd, cwd, L"", L"");
            readonly &= CheckBool("ro.dir.active_files",
                                  parsed.allow_files, false);
        }
        const wchar_t* file_commands[] = {
            L"ls ",  L"cat ", L"less ", L"more ", L"head ",
            L"tail ", L"vi ", L"vim ", L"nano ", L"stat ",
        };
        for (const wchar_t* line : file_commands) {
            const CdPathParseResult parsed =
                ParseCdPathPredictionLine(line, cwd);
            readonly &= CheckParse("ro.file.parse", parsed, true,
                                   CdPathRoot::kCwd, cwd, L"", L"");
            readonly &= CheckBool("ro.file.active_files",
                                  parsed.allow_files, true);
            readonly &= CheckBool("ro.file.command_nonempty",
                                  !parsed.command.empty(), true);
            readonly &= CheckBool("ro.file.command_prefix",
                                  line[0] == parsed.command[0], true);
        }
        const CdPathParseResult cat_sub =
            ParseCdPathPredictionLine(L"cat docs/re", cwd);
        readonly &= CheckParse("ro.cat.sub", cat_sub, true,
                               CdPathRoot::kCwd, L"/home/jm/proj/docs",
                               L"docs/", L"re");
        readonly &= CheckBool("ro.cat.sub.command",
                              cat_sub.command == L"cat", true);
        readonly &= CheckParse(
            "ro.vim.abs",
            ParseCdPathPredictionLine(L"vim /tmp/fi", cwd), true,
            CdPathRoot::kAbsolute, L"/tmp", L"/tmp/", L"fi");
        readonly &= CheckParse(
            "ro.head.home",
            ParseCdPathPredictionLine(L"head ~/a/b", cwd), true,
            CdPathRoot::kHome, L"a", L"~/a/", L"b");
        readonly &= CheckParse(
            "ro.ls.blank",
            ParseCdPathPredictionLine(L"  ls   ", cwd), true,
            CdPathRoot::kCwd, cwd, L"", L"");

        const wchar_t* inactive[] = {
            L"cat",       L"Cat x",    L"cat a b",
            L"cat a;ls", L"head -n 5 f",
            L"grep x f",  L"pushd -",  L"stat $HOME/x",
        };
        for (const wchar_t* line : inactive) {
            readonly &= CheckBool("ro.inactive",
                                  !ParseCdPathPredictionLine(line, cwd).active,
                                  true);
        }
        readonly &= CheckParse(
            "ro.cat.option_then_path",
            ParseCdPathPredictionLine(L"cat -n x", cwd), true,
            CdPathRoot::kCwd, cwd, L"", L"x");
        readonly &= CheckParse(
            "ro.cat.quoted",
            ParseCdPathPredictionLine(L"cat 'x'", cwd), true,
            CdPathRoot::kCwd, cwd, L"", L"x");
        const CdPathParseResult ls_option =
            ParseCdPathPredictionLine(L"ls -l docs", cwd);
        readonly &= CheckParse("ro.ls.option_then_path", ls_option, true,
                               CdPathRoot::kCwd, cwd, L"", L"docs");
        readonly &= CheckWide("ro.ls.option.prefix", ls_option.command_prefix,
                              L"ls -l ");

        const std::vector<CdPathEntry> entries = ParsePathListing(
            "docs/\nREADME.md\n\xE4\xB8\xAD\xE6\x96\x87 \xE6\x96\x87"
            "\xE4\xBB\xB6.txt\n-zeta\nbad/name\n.\n..\n");
        readonly &= CheckSize("ro.listing.count", entries.size(), 4);
        if (entries.size() == 4) {
            readonly &= CheckWide("ro.listing[0]", entries[0].name, L"-zeta");
            readonly &= CheckBool("ro.listing[0].file",
                                  entries[0].is_directory, false);
            readonly &= CheckWide("ro.listing[1]", entries[1].name,
                                  L"README.md");
            readonly &= CheckBool("ro.listing[1].file",
                                  entries[1].is_directory, false);
            readonly &= CheckWide("ro.listing[2]", entries[2].name, L"docs");
            readonly &= CheckBool("ro.listing[2].dir",
                                  entries[2].is_directory, true);
            readonly &= CheckWide("ro.listing[3]", entries[3].name,
                                  L"\u4E2D\u6587 \u6587\u4EF6.txt");
            readonly &= CheckBool("ro.listing[3].file",
                                  entries[3].is_directory, false);
        }
        readonly &= CheckStrings("ro.listing.dirs",
                                 ParseCdDirectoryListing("docs/\nREADME.md\n"),
                                 {L"docs"});

        const CdPathParseResult parse_cat =
            ParseCdPathPredictionLine(L"cat ", cwd);
        const std::vector<CdPathEntry> cat_entries = {
            {L"docs", true}, {L"README.md", false}, {L"zeta.txt", false},
        };
        const std::vector<CdSuggestionItem> cat_items =
            BuildPathSuggestionItems(
                parse_cat, cat_entries, {L"README.md"},
                {L"cat zeta.txt", L"cat -n foo", L"echo hi"});
        readonly &= CheckSize("ro.cat.items", cat_items.size(), 5);
        if (cat_items.size() == 5) {
            readonly &= CheckItem("ro.cat[0]", cat_items[0],
                                  CdSuggestionKind::kFile, L"cat README.md",
                                  L"cat README.md", true);
            readonly &= CheckItem("ro.cat[1]", cat_items[1],
                                  CdSuggestionKind::kDirectory, L"cat docs",
                                  L"cat docs/", false);
            readonly &= CheckItem("ro.cat[2]", cat_items[2],
                                  CdSuggestionKind::kFile, L"cat zeta.txt",
                                  L"cat zeta.txt", false);
            readonly &= CheckItem("ro.cat[3]", cat_items[3],
                                  CdSuggestionKind::kHistoryCommand,
                                  L"cat -n foo", L"cat -n foo", false);
            readonly &= CheckItem("ro.cat[4]", cat_items[4],
                                  CdSuggestionKind::kHistoryCommand,
                                  L"echo hi", L"echo hi", false);
        }

        const CdPathParseResult parse_pushd =
            ParseCdPathPredictionLine(L"pushd ", cwd);
        const std::vector<CdSuggestionItem> pushd_items =
            BuildPathSuggestionItems(parse_pushd, cat_entries, {}, {});
        readonly &= CheckSize("ro.pushd.items", pushd_items.size(), 1);
        if (!pushd_items.empty()) {
            readonly &= CheckItem("ro.pushd[0]", pushd_items[0],
                                  CdSuggestionKind::kDirectory,
                                  L"pushd docs", L"pushd docs/", false);
        }

        std::wstring fill;
        readonly &= CheckBool(
            "ro.fill.file_space",
            FormatPathFillCommand(parse_cat, L"my file.txt", false, &fill),
            true);
        readonly &= CheckWide("ro.fill.file_space.value", fill,
                              L"cat 'my file.txt'");
        readonly &= CheckBool(
            "ro.fill.dir_space",
            FormatPathFillCommand(parse_cat, L"my dir", true, &fill), true);
        readonly &= CheckWide("ro.fill.dir_space.value", fill,
                              L"cat 'my dir'/");
        readonly &= CheckBool(
            "ro.fill.dash",
            FormatPathFillCommand(parse_cat, L"-zeta", false, &fill), true);
        readonly &= CheckWide("ro.fill.dash.value", fill, L"cat ./-zeta");
        readonly &= CheckBool(
            "ro.fill.quote",
            FormatPathFillCommand(parse_cat, L"a'b.txt", false, &fill), true);
        readonly &= CheckWide("ro.fill.quote.value", fill,
                              L"cat 'a'\\''b.txt'");
        readonly &= CheckBool(
            "ro.fill.sub",
            FormatPathFillCommand(cat_sub, L"readme.md", false, &fill), true);
        readonly &= CheckWide("ro.fill.sub.value", fill,
                              L"cat docs/readme.md");

        const std::unordered_set<std::wstring> history_names =
            ExtractHistoryPathNames(
                {L"cat docs/readme.md", L"cat 'my file.txt'",
                 L"ls docs/readme.md", L"cat -n skip", L"cat a b"},
                L"cat");
        readonly &= CheckBool("ro.history.count", history_names.size() == 3,
                              true);
        readonly &= CheckBool("ro.history.docs",
                              history_names.count(L"docs") == 1, true);
        readonly &= CheckBool("ro.history.file",
                              history_names.count(L"readme.md") == 1, true);
        readonly &= CheckBool("ro.history.space",
                              history_names.count(L"my file.txt") == 1, true);
        readonly &= CheckBool("ro.history.skip",
                              history_names.count(L"skip") == 0, true);
    }

    bool filemgmt = true;
    {
        const std::wstring cwd = L"/home/jm/proj";
        const wchar_t* path_commands[] = {L"cp ",  L"mv ",   L"rm ",
                                          L"ln ",  L"touch "};
        for (const wchar_t* line : path_commands) {
            const CdPathParseResult parsed =
                ParseCdPathPredictionLine(line, cwd);
            filemgmt &= CheckParse("fm.cmd.parse", parsed, true,
                                   CdPathRoot::kCwd, cwd, L"", L"");
            filemgmt &= CheckBool("fm.cmd.files", parsed.allow_files, true);
            filemgmt &= CheckWide("fm.cmd.prefix", parsed.command_prefix,
                                  std::wstring(line));
        }
        const CdPathParseResult cp_multi =
            ParseCdPathPredictionLine(L"cp -r a b", cwd);
        filemgmt &= CheckParse("fm.cp.multi", cp_multi, true,
                               CdPathRoot::kCwd, cwd, L"", L"b");
        filemgmt &= CheckWide("fm.cp.multi.prefix", cp_multi.command_prefix,
                              L"cp -r a ");
        filemgmt &= CheckSize("fm.cp.multi.begin", cp_multi.token_begin, 8);
        filemgmt &= CheckSize("fm.cp.multi.end", cp_multi.token_end, 9);
        filemgmt &= CheckBool(
            "fm.cp.option.off",
            !ParseCdPathPredictionLine(L"cp a -b", cwd).active, true);
        filemgmt &= CheckParse(
            "fm.mv.quote", ParseCdPathPredictionLine(L"mv 'a' b", cwd), true,
            CdPathRoot::kCwd, cwd, L"", L"b");
        filemgmt &= CheckBool(
            "fm.rm.meta.off",
            !ParseCdPathPredictionLine(L"rm a;ls", cwd).active, true);
        filemgmt &= CheckBool(
            "fm.cp.one",
            ParseCdPathPredictionLine(L"cp README.md", cwd).active, true);
        filemgmt &= CheckParse(
            "fm.cp.trailing",
            ParseCdPathPredictionLine(L"cp README.md ", cwd), true,
            CdPathRoot::kCwd, cwd, L"", L"");
        const CdPathParseResult cp_trailing =
            ParseCdPathPredictionLine(L"cp README.md ", cwd);
        filemgmt &= CheckWide("fm.cp.trailing.prefix",
                              cp_trailing.command_prefix,
                              L"cp README.md ");
        const CdPathParseResult cp_second =
            ParseCdPathPredictionLine(L"cp src/main.c d", cwd);
        filemgmt &= CheckParse("fm.cp.second", cp_second, true,
                               CdPathRoot::kCwd, cwd, L"", L"d");
        filemgmt &= CheckWide("fm.cp.second.prefix",
                              cp_second.command_prefix,
                              L"cp src/main.c ");
        filemgmt &= CheckBool("fm.cp.second.command",
                              cp_second.command == L"cp", true);
        const CdPathParseResult cp_abs =
            ParseCdPathPredictionLine(L"cp src /tmp/d", cwd);
        filemgmt &= CheckParse("fm.cp.abs", cp_abs, true,
                               CdPathRoot::kAbsolute, L"/tmp", L"/tmp/",
                               L"d");
        const CdPathParseResult cp_trailing_arg =
            ParseCdPathPredictionLine(L"cp src/ ", cwd);
        filemgmt &= CheckParse("fm.cp.src.trailing", cp_trailing_arg, true,
                               CdPathRoot::kCwd, cwd, L"", L"");
        filemgmt &= CheckWide("fm.cp.src.trailing.prefix",
                              cp_trailing_arg.command_prefix, L"cp src/ ");

        filemgmt &= CheckBool(
            "fm.chmod.blank.off",
            !ParseCdPathPredictionLine(L"chmod ", cwd).active, true);
        filemgmt &= CheckBool(
            "fm.chmod.mode.off",
            !ParseCdPathPredictionLine(L"chmod 6", cwd).active, true);
        const CdPathParseResult chmod_option =
            ParseCdPathPredictionLine(L"chmod -R 644 a", cwd);
        filemgmt &= CheckParse("fm.chmod.option", chmod_option, true,
                               CdPathRoot::kCwd, cwd, L"", L"a");
        filemgmt &= CheckWide("fm.chmod.option.prefix",
                              chmod_option.command_prefix, L"chmod -R 644 ");
        filemgmt &= CheckSize("fm.chmod.option.begin",
                              chmod_option.token_begin, 13);
        filemgmt &= CheckSize("fm.chmod.option.end", chmod_option.token_end,
                              14);
        filemgmt &= CheckBool(
            "fm.chmod.second.opt.off",
            !ParseCdPathPredictionLine(L"chmod 644 -x", cwd).active, true);
        const CdPathParseResult chmod_blank =
            ParseCdPathPredictionLine(L"chmod 644 ", cwd);
        filemgmt &= CheckParse("fm.chmod.blank", chmod_blank, true,
                               CdPathRoot::kCwd, cwd, L"", L"");
        filemgmt &= CheckWide("fm.chmod.prefix",
                              chmod_blank.command_prefix, L"chmod 644 ");
        const CdPathParseResult chmod_sub =
            ParseCdPathPredictionLine(L"chmod +x docs/sh", cwd);
        filemgmt &= CheckParse("fm.chmod.sub", chmod_sub, true,
                               CdPathRoot::kCwd, L"/home/jm/proj/docs",
                               L"docs/", L"sh");
        filemgmt &= CheckWide("fm.chmod.sub.prefix",
                              chmod_sub.command_prefix, L"chmod +x ");
        const CdPathParseResult chown_sub =
            ParseCdPathPredictionLine(L"chown jm:jm docs/re", cwd);
        filemgmt &= CheckParse("fm.chown.sub", chown_sub, true,
                               CdPathRoot::kCwd, L"/home/jm/proj/docs",
                               L"docs/", L"re");
        const CdPathParseResult chgrp_sub =
            ParseCdPathPredictionLine(L"chgrp staff docs/re", cwd);
        filemgmt &= CheckParse("fm.chgrp.sub", chgrp_sub, true,
                               CdPathRoot::kCwd, L"/home/jm/proj/docs",
                               L"docs/", L"re");

        const std::vector<CdPathEntry> entries = {
            {L"docs", true},
            {L"README.md", false},
        };
        const CdPathParseResult cp_dest_blank =
            ParseCdPathPredictionLine(L"cp src/main.c ", cwd);
        const std::vector<CdSuggestionItem> cp_items =
            BuildPathSuggestionItems(
                cp_dest_blank, entries, {},
                {L"cp src/main.c docs/", L"cp src/main.c -f"});
        filemgmt &= CheckSize("fm.cp.items", cp_items.size(), 3);
        if (cp_items.size() == 3) {
            filemgmt &= CheckItem("fm.cp[0]", cp_items[0],
                                  CdSuggestionKind::kFile,
                                  L"cp src/main.c README.md",
                                  L"cp src/main.c README.md", false);
            filemgmt &= CheckItem("fm.cp[1]", cp_items[1],
                                  CdSuggestionKind::kDirectory,
                                  L"cp src/main.c docs",
                                  L"cp src/main.c docs/", false);
            filemgmt &= CheckItem("fm.cp[2]", cp_items[2],
                                  CdSuggestionKind::kHistoryCommand,
                                  L"cp src/main.c -f",
                                  L"cp src/main.c -f", false);
        }
        const std::vector<CdSuggestionItem> chmod_items =
            BuildPathSuggestionItems(chmod_blank, entries, {}, {});
        filemgmt &= CheckSize("fm.chmod.items", chmod_items.size(), 2);
        std::wstring fill;
        filemgmt &= CheckBool(
            "fm.fill.chmod",
            FormatPathFillCommand(chmod_sub, L"script.sh", false, &fill),
            true);
        filemgmt &= CheckWide("fm.fill.chmod.value", fill,
                              L"chmod +x docs/script.sh");
        filemgmt &= CheckBool(
            "fm.fill.cp",
            FormatPathFillCommand(cp_second, L"docs", true, &fill), true);
        filemgmt &= CheckWide("fm.fill.cp.value", fill,
                              L"cp src/main.c docs/");

        const std::unordered_set<std::wstring> history_names =
            ExtractHistoryPathNames(
                {L"cp docs/readme.md build/out.txt",
                 L"mv old.txt docs/", L"rm -f skip",
                 L"chmod 644 bin/run.sh", L"echo cp a b"},
                L"cp");
        filemgmt &= CheckBool("fm.history.count",
                              history_names.size() == 4, true);
        filemgmt &= CheckBool("fm.history.readme",
                              history_names.count(L"readme.md") == 1, true);
        filemgmt &= CheckBool("fm.history.out",
                              history_names.count(L"out.txt") == 1, true);
        filemgmt &= CheckBool("fm.history.skip",
                              history_names.count(L"skip") == 0, true);
        const std::unordered_set<std::wstring> chmod_names =
            ExtractHistoryPathNames(
                {L"chmod 644 bin/run.sh", L"chmod -R 755 bad"},
                L"chmod");
        filemgmt &= CheckBool("fm.history.chmod",
                              chmod_names.count(L"run.sh") == 1 &&
                                  chmod_names.count(L"bad") == 0,
                              true);
    }

    const bool pass =
        parse && listing && history && format && merged && readonly &&
        filemgmt;
    std::printf(
        "cd_path_prediction parse=%d listing=%d history=%d format=%d "
        "merged=%d readonly=%d filemgmt=%d exit=%d\n",
        parse ? 1 : 0, listing ? 1 : 0, history ? 1 : 0, format ? 1 : 0,
        merged ? 1 : 0, readonly ? 1 : 0, filemgmt ? 1 : 0,
        pass ? 0 : 1);
    return pass ? 0 : 1;
}