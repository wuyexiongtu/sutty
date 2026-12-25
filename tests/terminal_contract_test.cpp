#include "screen_model.h"
#include "scrollback.h"
#include "session.h"
#include "session_factory.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cwchar>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace {

using sutty::terminal::Cell;
using sutty::terminal::CellStyle;
using sutty::terminal::ColorType;
using sutty::terminal::CopyVisibleText;
using sutty::terminal::ScreenModel;
using sutty::terminal::Scrollback;
using sutty::terminal::ScrollbackStats;
using sutty::terminal::ScreenSnapshot;
using sutty::terminal::TerminalError;
using sutty::terminal::TerminalErrorCode;
using sutty::terminal::TextMatch;
using sutty::terminal::TextRange;
using sutty::terminal::TextSearchResult;

bool CheckBool(const char* label, bool actual, bool expected)
{
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

bool CheckInt(const char* label, int actual, int expected)
{
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual, expected);
    return false;
}

bool CheckWide(const char* label, const std::wstring& actual,
               const std::wstring& expected)
{
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%ls expected=%ls\n", label, actual.c_str(),
                expected.c_str());
    return false;
}

bool CheckString(const char* label, const std::string& actual,
                 const std::string& expected)
{
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual-size=%llu expected-size=%llu actual=\"%s\" "
                "expected=\"%s\"\n",
                label, static_cast<unsigned long long>(actual.size()),
                static_cast<unsigned long long>(expected.size()),
                actual.c_str(), expected.c_str());
    std::printf("  actual-hex=");
    for (unsigned char value : actual) {
        std::printf("%02x", static_cast<unsigned>(value));
    }
    std::printf("\n");
    return false;
}

TextRange MakeRange(std::uint64_t start_line, unsigned start_column,
                    std::uint64_t end_line, unsigned end_column)
{
    TextRange range;
    range.start.line_id = start_line;
    range.start.column = start_column;
    range.end.line_id = end_line;
    range.end.column = end_column;
    return range;
}

TextRange MakeBlockRange(std::uint64_t start_line, unsigned start_column,
                         std::uint64_t end_line, unsigned end_column)
{
    TextRange range = MakeRange(start_line, start_column, end_line, end_column);
    range.rectangular = true;
    return range;
}

bool ExpectCopy(const ScreenModel& model, const TextRange& range,
                const std::string& expected, const char* label)
{
    std::string text = "sentinel";
    TerminalError error;
    const bool copied = model.CopyText(range, &text, &error);
    bool ok = CheckBool((std::string(label) + ".ok").c_str(), copied, true);
    if (!copied) {
        std::printf("FAIL %s code=%ls detail=%ls\n", label,
                    sutty::terminal::TerminalErrorCodeName(error.code),
                    error.detail.c_str());
        return false;
    }
    ok &= CheckBool((std::string(label) + ".code").c_str(),
                    error.code == TerminalErrorCode::kNone, true);
    ok &= CheckString(label, text, expected);
    return ok;
}

bool ExpectVisibleCopy(const ScreenSnapshot& snapshot, const TextRange& range,
                       const std::string& expected, const char* label)
{
    std::string text = "sentinel";
    TerminalError error;
    const bool copied = CopyVisibleText(snapshot, range, &text, &error);
    bool ok = CheckBool((std::string(label) + ".ok").c_str(), copied, true);
    if (!copied) {
        std::printf("FAIL %s code=%ls detail=%ls\n", label,
                    sutty::terminal::TerminalErrorCodeName(error.code),
                    error.detail.c_str());
        return false;
    }
    ok &= CheckBool((std::string(label) + ".code").c_str(),
                    error.code == TerminalErrorCode::kNone, true);
    ok &= CheckString(label, text, expected);
    return ok;
}

bool ExpectVisibleCopyFailure(const ScreenSnapshot& snapshot,
                              const TextRange& range,
                              TerminalErrorCode expected, const char* label,
                              const wchar_t* expected_detail = nullptr)
{
    std::string text = "sentinel";
    TerminalError error;
    bool ok = CheckBool((std::string(label) + ".ok").c_str(),
                        CopyVisibleText(snapshot, range, &text, &error), false);
    ok &= CheckInt((std::string(label) + ".code").c_str(),
                   static_cast<int>(error.code), static_cast<int>(expected));
    ok &= CheckBool((std::string(label) + ".empty").c_str(), text.empty(), true);
    if (expected_detail != nullptr) {
        ok &= CheckWide((std::string(label) + ".detail").c_str(), error.detail,
                        expected_detail);
    }
    return ok;
}

bool ExpectCopyFailure(const ScreenModel& model, const TextRange& range,
                       TerminalErrorCode expected, const char* label)
{
    std::string text = "sentinel";
    TerminalError error;
    bool ok = CheckBool((std::string(label) + ".ok").c_str(),
                        model.CopyText(range, &text, &error), false);
    ok &= CheckInt((std::string(label) + ".code").c_str(),
                   static_cast<int>(error.code), static_cast<int>(expected));
    ok &= CheckBool((std::string(label) + ".empty").c_str(), text.empty(), true);
    return ok;
}

std::wstring CellText(const Cell& cell)
{
    if (cell.width_cells == 0) {
        return {};
    }
    return cell.cluster;
}

std::wstring RowText(const ScreenSnapshot& snapshot, unsigned row)
{
    std::wstring text;
    if (row >= snapshot.lines.size()) {
        return text;
    }
    for (const Cell& cell : snapshot.lines[row].cells) {
        text += CellText(cell);
    }
    while (!text.empty() && text.back() == L' ') {
        text.pop_back();
    }
    return text;
}

bool TakeSnapshot(const ScreenModel& model, ScreenSnapshot* snapshot,
                  const char* label)
{
    TerminalError error;
    if (!model.Snapshot(snapshot, &error)) {
        std::printf("FAIL %s snapshot code=%ls detail=%ls\n", label,
                    sutty::terminal::TerminalErrorCodeName(error.code),
                    error.detail.c_str());
        return false;
    }
    return true;
}

bool TakeSnapshotAt(const ScreenModel& model, int offset, ScreenSnapshot* snapshot,
                    const char* label)
{
    TerminalError error;
    if (!model.SnapshotAt(offset, snapshot, &error)) {
        std::printf("FAIL %s snapshot-at code=%ls detail=%ls\n", label,
                    sutty::terminal::TerminalErrorCodeName(error.code),
                    error.detail.c_str());
        return false;
    }
    return true;
}

bool FeedText(ScreenModel& model, std::string_view bytes, const char* label)
{
    TerminalError error;
    if (!model.Feed(bytes, &error)) {
        std::printf("FAIL %s feed code=%ls detail=%ls\n", label,
                    sutty::terminal::TerminalErrorCodeName(error.code),
                    error.detail.c_str());
        return false;
    }
    return true;
}

bool CheckLineId(const ScreenSnapshot& snapshot, unsigned row, int expected,
                 const char* label)
{
    if (row >= snapshot.lines.size()) {
        std::printf("FAIL %s row out of range\n", label);
        return false;
    }
    return CheckInt(label, static_cast<int>(snapshot.lines[row].line_id), expected);
}

bool CheckDim(const ScreenSnapshot& snapshot, unsigned rows, unsigned cols,
              const char* label)
{
    bool ok = true;
    ok &= CheckInt((std::string(label) + ".rows").c_str(),
                   static_cast<int>(snapshot.rows), static_cast<int>(rows));
    ok &= CheckInt((std::string(label) + ".cols").c_str(),
                   static_cast<int>(snapshot.cols), static_cast<int>(cols));
    ok &= CheckInt((std::string(label) + ".lines").c_str(),
                   static_cast<int>(snapshot.lines.size()), static_cast<int>(rows));
    return ok;
}

bool TestDimensionsAndInvalid()
{
    bool ok = true;
    ScreenModel model(6, 20);
    ok &= CheckInt("dimensions.rows", static_cast<int>(model.rows()), 6);
    ok &= CheckInt("dimensions.cols", static_cast<int>(model.cols()), 20);
    ok &= CheckBool("dimensions.alt", model.alt_screen(), false);

    ScreenModel invalid_model(0, 20);
    ScreenSnapshot invalid_snapshot;
    TerminalError invalid_error;
    ok &= CheckInt("invalid-model.rows", static_cast<int>(invalid_model.rows()), 0);
    ok &= CheckBool("invalid-model.snapshot",
                    invalid_model.Snapshot(&invalid_snapshot, &invalid_error), false);
    ok &= CheckBool("invalid-model.code",
                    invalid_error.code == TerminalErrorCode::kNotInitialized, true);
    std::string invalid_copy = "sentinel";
    ok &= CheckBool("invalid-model.copy",
                    invalid_model.CopyText(MakeRange(1, 0, 1, 1), &invalid_copy,
                                           &invalid_error),
                    false);
    ok &= CheckBool("invalid-model.copy-code",
                    invalid_error.code == TerminalErrorCode::kNotInitialized, true);
    ok &= CheckBool("invalid-model.copy-empty", invalid_copy.empty(), true);

    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "dimensions");
    ok &= CheckDim(snapshot, 6, 20, "dimensions");
    ok &= CheckInt("dimensions.cursor.row", static_cast<int>(snapshot.cursor.row), 0);
    ok &= CheckInt("dimensions.cursor.col", static_cast<int>(snapshot.cursor.column), 0);

    sutty::terminal::ScreenDamage damage;
    TerminalError error;
    ok &= CheckBool("damage.initial", model.TakeDamage(&damage, &error), true);
    ok &= CheckBool("damage.initial.nonempty", !damage.empty(), true);
    ok &= CheckBool("damage.cleared", model.TakeDamage(&damage, &error), true);
    ok &= CheckBool("damage.empty", damage.empty(), true);

    ok &= CheckBool("invalid.null-snapshot", model.Snapshot(nullptr, &error), false);
    ok &= CheckBool("invalid.null-code", error.code == TerminalErrorCode::kInvalidArgument,
                    true);
    ok &= CheckBool("invalid.negative-offset",
                    model.SnapshotAt(-1, &snapshot, &error), false);
    ok &= CheckBool("invalid.negative-code",
                    error.code == TerminalErrorCode::kInvalidArgument, true);
    ok &= CheckBool("invalid.positive-offset",
                    model.SnapshotAt(1, &snapshot, &error), true);
    ok &= CheckInt("invalid.positive-offset.value", snapshot.scroll_offset, 0);
    ok &= CheckDim(snapshot, 6, 20, "invalid.positive-offset");
    ok &= CheckBool("invalid.resize-zero", model.Resize(0, 20, &error), false);
    ok &= CheckBool("invalid.resize-code",
                    error.code == TerminalErrorCode::kInvalidArgument, true);
    ok &= CheckBool("invalid.scroll-lines",
                    model.SetScrollbackLimits(0, 1024, &error), false);
    ok &= CheckBool("invalid.scroll-code",
                    error.code == TerminalErrorCode::kInvalidArgument, true);
    ok &= CheckBool("invalid.scroll-bytes",
                    model.SetScrollbackLimits(1, 0, &error), false);

    ok &= CheckBool("empty.feed", model.Feed({}, &error), true);
    ok &= CheckBool("empty.snapshot", model.Snapshot(&snapshot, &error), true);
    ok &= CheckDim(snapshot, 6, 20, "empty");
    return ok;
}

bool TestDecscnm()
{
    bool ok = true;
    ScreenModel model(4, 20);
    ScreenSnapshot snapshot;
    TerminalError error;

    ok &= CheckBool("decscnm.feed-on",
                    model.Feed("\x1b[?5h", &error), true);
    ok &= CheckBool("decscnm.snapshot-on",
                    model.Snapshot(&snapshot, &error), true);
    ok &= CheckBool("decscnm.on.reverse", snapshot.reverse, true);

    ok &= CheckBool("decscnm.feed-text",
                    model.Feed("X", &error), true);
    ok &= CheckBool("decscnm.snapshot-text",
                    model.Snapshot(&snapshot, &error), true);
    ok &= CheckBool("decscnm.text.reverse", snapshot.reverse, true);
    ok &= CheckBool("decscnm.text.cell-not-reversed",
                    snapshot.lines[0].cells[0].style.reverse, false);
    ok &= CheckBool("decscnm.text.default-bg",
                    snapshot.lines[0].cells[0].style.background.type ==
                        ColorType::kDefaultBackground,
                    true);

    ok &= CheckBool("decscnm.feed-off",
                    model.Feed("\x1b[?5l", &error), true);
    ok &= CheckBool("decscnm.snapshot-off",
                    model.Snapshot(&snapshot, &error), true);
    ok &= CheckBool("decscnm.off.reverse", snapshot.reverse, false);
    return ok;
}

bool TestOsc7Directory()
{
    bool ok = true;
    ScreenModel model(4, 20);
    TerminalError error;

    ok &= CheckString("osc7.initial", model.current_directory_utf8(), "");

    // The standard form is OSC 7 ; file://host/path ST. SSH clients commonly
    // receive it split across reads, so feed the prefix and the payload apart.
    ok &= CheckBool(
        "osc7.feed-prefix",
        model.Feed("\x1b]7;file://build-host/home/jm", &error), true);
    ok &= CheckString("osc7.prefix-not-committed",
                     model.current_directory_utf8(), "");
    ok &= CheckBool("osc7.feed-tail",
                    model.Feed("%20work\x1b\\", &error), true);
    ok &= CheckString("osc7.decoded", model.current_directory_utf8(),
                      "/home/jm work");

    // BEL is the other legal OSC terminator.
    ok &= CheckBool(
        "osc7.feed-bel",
        model.Feed("\x1b]7;file://host/srv/%E4%B8%AD%E6%96%87\a", &error),
        true);
    ok &= CheckString("osc7.utf8", model.current_directory_utf8(), "/srv/\xE4\xB8\xAD\xE6\x96\x87");

    // A new shell starts in an unknown directory; stale cwd must not survive.
    ok &= CheckBool("osc7.reset", model.Reset(&error), true);
    ok &= CheckString("osc7.reset-clears", model.current_directory_utf8(), "");

    // An empty frame is legal but the parser must not fabricate a path.
    ok &= CheckBool("osc7.malformed",
                    model.Feed("\x1b]7;file://host\x1b\\", &error), true);
    ok &= CheckString("osc7.malformed-empty",
                      model.current_directory_utf8(), "");
    return ok;
}

bool TestCsiArgumentFloodIsBounded()
{
    bool ok = true;
    ScreenModel model(4, 20);
    ScreenSnapshot snapshot;
    TerminalError error;

    // SEC-01: 40 empty parameters used to run libvterm's csi.argi past
    // CSI_ARGS_MAX, overwrite parser.callbacks and crash on this very
    // dispatch. The feed must stay harmless and the parser must keep working.
    std::string flood("\x1b[");
    flood.append(40, ';');
    flood += 'm';
    ok &= CheckBool("csi-flood.feed", model.Feed(flood, nullptr), true);

    // The full legal argument count (16) is still parsed.
    ok &= CheckBool("csi-flood.legal16",
                    model.Feed("\x1b[0;1;2;3;4;5;6;7;8;9;10;11;12;13;14;15m",
                               nullptr),
                    true);

    ok &= CheckBool("csi-flood.text", model.Feed("\x1b[31mX", nullptr), true);
    ok &= TakeSnapshot(model, &snapshot, "csi-flood");
    ok &= CheckWide("csi-flood.row", RowText(snapshot, 0), L"X");
    ok &= CheckBool("csi-flood.color",
                    snapshot.lines[0].cells[0].style.foreground.type ==
                        ColorType::kIndexed,
                    true);
    ok &= CheckInt("csi-flood.color-index",
                   static_cast<int>(
                       snapshot.lines[0].cells[0].style.foreground.index),
                   1);
    return ok;
}

bool TestFeedAllocationFailureErrorCode()
{
    bool ok = true;
    ScreenModel model(4, 20);
    TerminalError error;

    ScreenModel::SetNextFeedAllocationFailureForTest(true);
    ok &= CheckBool("feed-oom.return", model.Feed("x", &error), false);
    ok &= CheckInt("feed-oom.code", static_cast<int>(error.code),
                   static_cast<int>(TerminalErrorCode::kAllocationFailure));
    ok &= CheckBool("feed-oom.detail",
                    error.detail == L"terminal allocation failed", true);

    error = TerminalError{};
    ok &= CheckBool("feed-oom.recover", model.Feed("y", &error), true);
    ok &= CheckBool("feed-oom.recover-code",
                    error.code == TerminalErrorCode::kNone, true);
    return ok;
}

bool TestPlainAndChunking()
{
    bool ok = true;
    ScreenModel model(6, 20);

    ok &= CheckBool("plain.feed", model.Feed("hello", nullptr), true);
    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "plain");
    ok &= CheckWide("plain.text", RowText(snapshot, 0), L"hello");
    ok &= CheckInt("plain.cursor", static_cast<int>(snapshot.cursor.column), 5);

    // Split both inside a CSI sequence and inside a UTF-8 code point.
    ok &= CheckBool("chunk.feed1", model.Feed("\x1b[31", nullptr), true);
    ok &= CheckBool("chunk.feed2", model.Feed("mred", nullptr), true);
    ok &= TakeSnapshot(model, &snapshot, "chunk");
    ok &= CheckWide("chunk.text", RowText(snapshot, 0), L"hellored");
    const Cell& red = snapshot.lines[0].cells[5];
    ok &= CheckBool("chunk.color-indexed",
                    red.style.foreground.type == ColorType::kIndexed, true);
    ok &= CheckBool("chunk.color-index",
                    red.style.foreground.index == 1, true);

    ok &= CheckBool("chunk.cursor", model.Feed("", nullptr), true);
    return ok;
}

bool TestTerminalResponses()
{
    bool ok = true;
    ScreenModel model(6, 20);
    TerminalError error;
    std::string response = "sentinel";

    ok &= CheckBool("response.da.return",
                    model.FeedWithResponse("\x1b[c", &response, &error), true);
    ok &= CheckString("response.da", response, "\x1b[?1;2c");

    response = "sentinel";
    ok &= CheckBool("response.dsr.return",
                    model.FeedWithResponse("\x1b[6n", &response, &error), true);
    ok &= CheckString("response.dsr", response, "\x1b[1;1R");

    response = "sentinel";
    ok &= CheckBool("response.plain.return",
                    model.FeedWithResponse("hello", &response, &error), true);
    ok &= CheckBool("response.plain.empty", response.empty(), true);

    ScreenModel chunked(4, 20);
    response = "sentinel";
    ok &= CheckBool("response.chunk1.return",
                    chunked.FeedWithResponse("\x1b", &response, &error), true);
    ok &= CheckBool("response.chunk1.empty", response.empty(), true);
    ok &= CheckBool("response.chunk2.return",
                    chunked.FeedWithResponse("[c", &response, &error), true);
    ok &= CheckString("response.chunk2", response, "\x1b[?1;2c");

    // Feed() must still drain the libvterm buffer, even though it does not
    // expose the bytes; otherwise a later query response would be stale.
    ScreenModel draining(4, 20);
    ok &= CheckBool("response.drain.feed",
                    draining.Feed("\x1b[c", nullptr), true);
    response = "sentinel";
    ok &= CheckBool("response.drain.next",
                    draining.FeedWithResponse("x", &response, &error), true);
    ok &= CheckBool("response.drain.empty", response.empty(), true);

    // Dense queries exceed libvterm's 4 KiB output buffer if Feed does not
    // drain between small input slices. Expect one response per query.
    ScreenModel dense(4, 20);
    std::string dense_queries;
    std::string dense_expected;
    for (int index = 0; index < 2000; ++index) {
        dense_queries += "\x1b[c";
        dense_expected += "\x1b[?1;2c";
    }
    ok &= CheckBool("response.dense.return",
                    dense.FeedWithResponse(dense_queries, &response, &error),
                    true);
    ok &= CheckString("response.dense", response, dense_expected);
    return ok;
}

bool TestSoftWrapContinuation()
{
    bool ok = true;
    ScreenModel model(4, 10);
    ScreenSnapshot snapshot;
    TerminalError error;
    // 15 narrow characters wrap at column 10: row 1 is a flow continuation.
    ok &= CheckBool("wrap.feed", model.Feed("aaaaaaaaaaaaaaa", &error), true);
    ok &= CheckBool("wrap.snapshot", model.Snapshot(&snapshot, &error), true);
    ok &= CheckBool("wrap.row0", snapshot.lines[0].continuation, false);
    ok &= CheckBool("wrap.row1", snapshot.lines[1].continuation, true);
    ok &= CheckBool("wrap.row2", snapshot.lines[2].continuation, false);

    // An explicit CRLF starts a new hard line; it must not be a continuation.
    ok &= CheckBool("wrap.hard.feed", model.Feed("\r\nPPP", &error), true);
    ok &= CheckBool("wrap.hard.snapshot", model.Snapshot(&snapshot, &error),
                    true);
    ok &= CheckBool("wrap.hard.row1", snapshot.lines[1].continuation, true);
    ok &= CheckBool("wrap.hard.row2", snapshot.lines[2].continuation, false);

    ok &= CheckBool("wrap.reset", model.Reset(&error), true);
    ok &= CheckBool("wrap.reset.snapshot", model.Snapshot(&snapshot, &error),
                    true);
    ok &= CheckBool("wrap.reset.row0", snapshot.lines[0].continuation, false);
    return ok;
}

bool TestBracketedPasteMode()
{
    bool ok = true;
    ScreenModel model(4, 20);
    ScreenSnapshot snapshot;
    TerminalError error;

    ok &= CheckBool("bracket.initial", model.Snapshot(&snapshot, &error), true);
    ok &= CheckBool("bracket.initial.off", snapshot.bracketed_paste, false);
    ok &= CheckBool("bracket.live.initial", model.bracketed_paste(), false);

    ok &= CheckBool("bracket.enable.feed", model.Feed("\x1b[?2004h", &error), true);
    ok &= CheckBool("bracket.enable.live", model.bracketed_paste(), true);
    ok &= CheckBool("bracket.enable.snapshot", model.Snapshot(&snapshot, &error),
                    true);
    ok &= CheckBool("bracket.enable.on", snapshot.bracketed_paste, true);
    ok &= CheckBool("bracket.enable.live_after_snapshot",
                    model.bracketed_paste(), true);

    ok &= CheckBool("bracket.disable.feed", model.Feed("\x1b[?2004l", &error), true);
    ok &= CheckBool("bracket.disable.live", model.bracketed_paste(), false);
    ok &= CheckBool("bracket.disable.snapshot", model.Snapshot(&snapshot, &error),
                    true);
    ok &= CheckBool("bracket.disable.off", snapshot.bracketed_paste, false);

    // The mode sequence may arrive split across feed chunks.
    ok &= CheckBool("bracket.split.feed1", model.Feed("\x1b[?20", &error), true);
    ok &= CheckBool("bracket.split.feed2", model.Feed("04h", &error), true);
    ok &= CheckBool("bracket.split.snapshot", model.Snapshot(&snapshot, &error),
                    true);
    ok &= CheckBool("bracket.split.on", snapshot.bracketed_paste, true);

    ok &= CheckBool("bracket.reset", model.Reset(&error), true);
    ok &= CheckBool("bracket.reset.live", model.bracketed_paste(), false);
    ok &= CheckBool("bracket.reset.snapshot", model.Snapshot(&snapshot, &error),
                    true);
    ok &= CheckBool("bracket.reset.off", snapshot.bracketed_paste, false);

    return ok;
}

bool TestAlternateScrollMode()
{
    bool ok = true;
    ScreenModel model(4, 20);
    ScreenSnapshot snapshot;
    TerminalError error;

    ok &= CheckBool("altscroll.initial.snapshot",
                    model.Snapshot(&snapshot, &error), true);
    ok &= CheckBool("altscroll.initial.off", snapshot.alternate_scroll, false);
    ok &= CheckBool("altscroll.initial.live", model.alternate_scroll(), false);

    ok &= CheckBool("altscroll.enable.feed",
                    model.Feed("\x1b[?1007h", &error), true);
    ok &= CheckBool("altscroll.enable.live", model.alternate_scroll(), true);
    ok &= CheckBool("altscroll.enable.snapshot",
                    model.Snapshot(&snapshot, &error), true);
    ok &= CheckBool("altscroll.enable.on", snapshot.alternate_scroll, true);

    ok &= CheckBool("altscroll.disable.feed",
                    model.Feed("\x1b[?1007l", &error), true);
    ok &= CheckBool("altscroll.disable.live", model.alternate_scroll(), false);

    // Entering the alternate screen then enabling 1007 works; leaving the
    // alternate screen resets the mode.
    ok &= CheckBool("altscroll.alt.feed",
                    model.Feed("\x1b[?1049h\x1b[?1007h", &error), true);
    ok &= CheckBool("altscroll.alt.snapshot",
                    model.Snapshot(&snapshot, &error), true);
    ok &= CheckBool("altscroll.alt.flag", snapshot.alt_screen, true);
    ok &= CheckBool("altscroll.alt.on", snapshot.alternate_scroll, true);
    ok &= CheckBool("altscroll.alt.exit",
                    model.Feed("\x1b[?1049l", &error), true);
    ok &= CheckBool("altscroll.alt.exit.live", model.alternate_scroll(), false);
    ok &= CheckBool("altscroll.alt.exit.snapshot",
                    model.Snapshot(&snapshot, &error), true);
    ok &= CheckBool("altscroll.alt.exit.flag", snapshot.alt_screen, false);
    ok &= CheckBool("altscroll.alt.exit.off", snapshot.alternate_scroll, false);

    // 1047 l also leaves the alternate screen and resets the mode.
    ok &= CheckBool("altscroll.1047.feed",
                    model.Feed("\x1b[?1047h\x1b[?1007h\x1b[?1047l", &error),
                    true);
    ok &= CheckBool("altscroll.1047.off", model.alternate_scroll(), false);

    // Split CSI across chunks, multiple parameters, and OSC false-positive.
    ok &= CheckBool("altscroll.split1", model.Feed("\x1b[?10", &error), true);
    ok &= CheckBool("altscroll.split2", model.Feed("07h", &error), true);
    ok &= CheckBool("altscroll.split.on", model.alternate_scroll(), true);
    ok &= CheckBool("altscroll.multi.feed",
                    model.Feed("\x1b[?1007l\x1b[?2004;1007h", &error), true);
    ok &= CheckBool("altscroll.multi.on", model.alternate_scroll(), true);
    ok &= CheckBool("altscroll.invalid.feed",
                    model.Feed("\x1b[?1007l\x1b[?10070h", &error), true);
    ok &= CheckBool("altscroll.invalid.off", model.alternate_scroll(), false);
    ok &= CheckBool(
        "altscroll.osc.feed",
        model.Feed("\x1b[?1007h\x1b]0;\x1b[?1007l\x07", &error), true);
    ok &= CheckBool("altscroll.osc.kept", model.alternate_scroll(), true);

    // RIS and Reset clear the mode.
    ok &= CheckBool("altscroll.ris.feed", model.Feed("\x1b" "c", &error), true);
    ok &= CheckBool("altscroll.ris.off", model.alternate_scroll(), false);
    ok &= CheckBool("altscroll.reset.feed", model.Feed("\x1b[?1007h", &error),
                    true);
    ok &= CheckBool("altscroll.reset.live", model.alternate_scroll(), true);
    ok &= CheckBool("altscroll.reset", model.Reset(&error), true);
    ok &= CheckBool("altscroll.reset.off", model.alternate_scroll(), false);
    ok &= CheckBool("altscroll.reset.snapshot",
                    model.Snapshot(&snapshot, &error), true);
    ok &= CheckBool("altscroll.reset.snapshot.off",
                    snapshot.alternate_scroll, false);

    return ok;
}

bool TestKeyEncoding()
{
    bool ok = true;
    ScreenModel model(6, 20);
    auto check = [&](const char* label, sutty::terminal::Key key, bool shift,
                     bool control, bool alt, const char* expected) {
        std::string sequence;
        sutty::terminal::TerminalError error;
        sutty::terminal::KeyEvent event{key, shift, control, alt};
        ok &= CheckBool(label, model.EncodeKey(event, &sequence, &error),
                        true);
        ok &= CheckString(label, sequence, expected);
    };

    check("key.up", sutty::terminal::Key::kUp, false, false, false, "\x1b[A");
    check("key.down", sutty::terminal::Key::kDown, false, false, false, "\x1b[B");
    check("key.left", sutty::terminal::Key::kLeft, false, false, false, "\x1b[D");
    check("key.right", sutty::terminal::Key::kRight, false, false, false, "\x1b[C");
    check("key.home", sutty::terminal::Key::kHome, false, false, false, "\x1b[H");
    check("key.end", sutty::terminal::Key::kEnd, false, false, false, "\x1b[F");
    check("key.insert", sutty::terminal::Key::kInsert, false, false, false,
          "\x1b[2~");
    check("key.delete", sutty::terminal::Key::kDelete, false, false, false,
          "\x1b[3~");
    check("key.page_up", sutty::terminal::Key::kPageUp, false, false, false,
          "\x1b[5~");
    check("key.page_down", sutty::terminal::Key::kPageDown, false, false, false,
          "\x1b[6~");

    check("key.ctrl_up", sutty::terminal::Key::kUp, false, true, false,
          "\x1b[1;5A");
    check("key.shift_up", sutty::terminal::Key::kUp, true, false, false,
          "\x1b[1;2A");
    check("key.alt_up", sutty::terminal::Key::kUp, false, false, true,
          "\x1b[1;3A");
    check("key.ctrl_shift_right", sutty::terminal::Key::kRight, true, true, false,
          "\x1b[1;6C");

    static const struct {
        const char* label;
        sutty::terminal::Key key;
        const char* sequence;
    } function_keys[] = {
        {"key.f1", sutty::terminal::Key::kF1, "\x1bOP"},
        {"key.f2", sutty::terminal::Key::kF2, "\x1bOQ"},
        {"key.f3", sutty::terminal::Key::kF3, "\x1bOR"},
        {"key.f4", sutty::terminal::Key::kF4, "\x1bOS"},
        {"key.f5", sutty::terminal::Key::kF5, "\x1b[15~"},
        {"key.f6", sutty::terminal::Key::kF6, "\x1b[17~"},
        {"key.f7", sutty::terminal::Key::kF7, "\x1b[18~"},
        {"key.f8", sutty::terminal::Key::kF8, "\x1b[19~"},
        {"key.f9", sutty::terminal::Key::kF9, "\x1b[20~"},
        {"key.f10", sutty::terminal::Key::kF10, "\x1b[21~"},
        {"key.f11", sutty::terminal::Key::kF11, "\x1b[23~"},
        {"key.f12", sutty::terminal::Key::kF12, "\x1b[24~"},
    };
    for (const auto& item : function_keys) {
        check(item.label, item.key, false, false, false, item.sequence);
    }
    check("key.ctrl_f5", sutty::terminal::Key::kF5, false, true, false,
          "\x1b[15;5~");

    // DECCKM changes cursor-key encoding without changing the screen model.
    ok &= CheckBool("key.decckm.set", model.Feed("\x1b[?1h", nullptr), true);
    check("key.decckm.up", sutty::terminal::Key::kUp, false, false, false, "\x1bOA");
    check("key.decckm.home", sutty::terminal::Key::kHome, false, false, false,
          "\x1bOH");
    ok &= CheckBool("key.decckm.reset", model.Feed("\x1b[?1l", nullptr), true);
    check("key.decckm.normal", sutty::terminal::Key::kUp, false, false, false,
          "\x1b[A");

    return ok;
}

bool TestMouseEncoding()
{
    bool ok = true;
    ScreenModel model(24, 80);
    auto check = [&](const char* label, sutty::terminal::MouseAction action,
                     sutty::terminal::MouseButton button, unsigned row,
                     unsigned column, const char* expected) {
        std::string sequence;
        sutty::terminal::TerminalError error;
        sutty::terminal::MouseEvent event;
        event.action = action;
        event.button = button;
        event.row = row;
        event.column = column;
        ok &= CheckBool(label, model.EncodeMouse(event, &sequence, &error),
                        true);
        ok &= CheckString(label, sequence, expected);
    };

    // No mode means the model accepts the event but emits nothing. Use a move
    // here: a button event would still mutate libvterm's button-down state even
    // though no report is produced, poisoning the following mode checks.
    check("mouse.no_mode.move", sutty::terminal::MouseAction::kMove,
          sutty::terminal::MouseButton::kNone, 4, 2, "");

    ok &= CheckBool("mouse.sgr.set", model.Feed("\x1b[?1006h", nullptr), true);
    ok &= CheckBool("mouse.click.set", model.Feed("\x1b[?1000h", nullptr), true);
    check("mouse.click.move", sutty::terminal::MouseAction::kMove,
          sutty::terminal::MouseButton::kNone, 4, 2, "");
    check("mouse.click.down", sutty::terminal::MouseAction::kButtonDown,
          sutty::terminal::MouseButton::kLeft, 4, 2, "\x1b[<0;3;5M");
    check("mouse.click.up", sutty::terminal::MouseAction::kButtonUp,
          sutty::terminal::MouseButton::kLeft, 4, 2, "\x1b[<0;3;5m");
    check("mouse.wheel.up", sutty::terminal::MouseAction::kButtonDown,
          sutty::terminal::MouseButton::kWheelUp, 4, 2, "\x1b[<64;3;5M");
    check("mouse.wheel.down", sutty::terminal::MouseAction::kButtonDown,
          sutty::terminal::MouseButton::kWheelDown, 4, 2, "\x1b[<65;3;5M");

    // 1002 reports drag motion only while a button is held.
    ok &= CheckBool("mouse.drag.set", model.Feed("\x1b[?1002h", nullptr), true);
    check("mouse.drag.no_button", sutty::terminal::MouseAction::kMove,
          sutty::terminal::MouseButton::kNone, 1, 1, "");
    check("mouse.drag.down", sutty::terminal::MouseAction::kButtonDown,
          sutty::terminal::MouseButton::kLeft, 1, 1, "\x1b[<0;2;2M");
    check("mouse.drag.move", sutty::terminal::MouseAction::kMove,
          sutty::terminal::MouseButton::kNone, 2, 2, "\x1b[<32;3;3M");
    check("mouse.drag.up", sutty::terminal::MouseAction::kButtonUp,
          sutty::terminal::MouseButton::kLeft, 2, 2, "\x1b[<0;3;3m");

    // 1003 reports every motion, including no-button hover.
    ok &= CheckBool("mouse.move.set", model.Feed("\x1b[?1003h", nullptr), true);
    check("mouse.move.hover", sutty::terminal::MouseAction::kMove,
          sutty::terminal::MouseButton::kNone, 5, 6, "\x1b[<35;7;6M");

    // 1015 switches to the RXVT protocol; disable 1003 first so the button
    // report is not preceded by a hover report for the same cell.
    ok &= CheckBool("mouse.rxvt.set",
                    model.Feed("\x1b[?1003l\x1b[?1015h\x1b[?1000h", nullptr),
                    true);
    check("mouse.rxvt.down", sutty::terminal::MouseAction::kButtonDown,
          sutty::terminal::MouseButton::kLeft, 0, 0, "\x1b[0;1;1M");

    // Coordinates outside the current screen are rejected, not clamped.
    sutty::terminal::MouseEvent outside;
    outside.action = sutty::terminal::MouseAction::kButtonDown;
    outside.button = sutty::terminal::MouseButton::kLeft;
    outside.row = 24;
    outside.column = 0;
    std::string sequence;
    sutty::terminal::TerminalError error;
    ok &= CheckBool("mouse.outside",
                    model.EncodeMouse(outside, &sequence, &error), false);

    ok &= CheckBool("mouse.mode.off", model.Feed("\x1b[?1000l", nullptr), true);
    check("mouse.mode.off.down", sutty::terminal::MouseAction::kButtonDown,
          sutty::terminal::MouseButton::kLeft, 0, 0, "");
    return ok;
}

bool TestUtf8Width()
{
    bool ok = true;
    ScreenModel model(4, 20);
    ok &= CheckBool("utf8.feed",
                    model.Feed("A\xE4\xB8\xAD" "B", nullptr), true);

    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "utf8");
    ok &= CheckDim(snapshot, 4, 20, "utf8");
    ok &= CheckWide("utf8.row", RowText(snapshot, 0), L"A\u4E2DB");
    ok &= CheckWide("utf8.lead", CellText(snapshot.lines[0].cells[1]),
                    L"\u4E2D");
    ok &= CheckInt("utf8.lead-width",
                   static_cast<int>(snapshot.lines[0].cells[1].width_cells), 2);
    ok &= CheckInt("utf8.tail-width",
                   static_cast<int>(snapshot.lines[0].cells[2].width_cells), 0);
    ok &= CheckWide("utf8.tail-text", CellText(snapshot.lines[0].cells[2]), L"");
    ok &= CheckBool("utf8.tail-cluster-empty",
                    snapshot.lines[0].cells[2].cluster.empty(), true);
    ok &= CheckInt("utf8.cursor", static_cast<int>(snapshot.cursor.column), 4);

    // Combining mark stays in the same cell and does not advance the cursor
    // by a second column.
    ScreenModel combining(4, 20);
    ok &= CheckBool("combining.feed", combining.Feed("e\xCC\x81", nullptr), true);
    ok &= TakeSnapshot(combining, &snapshot, "combining");
    ok &= CheckInt("combining.width",
                   static_cast<int>(snapshot.lines[0].cells[0].width_cells), 1);
    const std::wstring combined = CellText(snapshot.lines[0].cells[0]);
    ok &= CheckBool("combining.prefix",
                    !combined.empty() && combined.front() == L'e', true);
    ok &= CheckBool("combining.mark",
                    combined.size() >= 2 && combined[1] == static_cast<wchar_t>(0x0301),
                    true);
    ok &= CheckInt("combining.cursor",
                   static_cast<int>(snapshot.cursor.column), 1);

    ScreenModel emoji(4, 20);
    ok &= CheckBool("emoji.feed", emoji.Feed("\xF0\x9F\x98\x80", nullptr), true);
    ok &= TakeSnapshot(emoji, &snapshot, "emoji");
    ok &= CheckInt("emoji.width",
                   static_cast<int>(snapshot.lines[0].cells[0].width_cells), 2);
    ok &= CheckWide("emoji.lead", CellText(snapshot.lines[0].cells[0]),
                    std::wstring(1, static_cast<wchar_t>(0xD83D)) +
                        static_cast<wchar_t>(0xDE00));
    ok &= CheckInt("emoji.tail",
                   static_cast<int>(snapshot.lines[0].cells[1].width_cells), 0);
    return ok;
}

bool TestStyle()
{
    bool ok = true;
    ScreenModel model(4, 20);
    ok &= CheckBool("style.feed",
                    model.Feed("\x1b[1;4;3;9mX\x1b[0m", nullptr), true);

    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "style");
    ok &= CheckWide("style.text", RowText(snapshot, 0), L"X");
    const CellStyle& style = snapshot.lines[0].cells[0].style;
    ok &= CheckBool("style.bold", style.bold, true);
    ok &= CheckInt("style.underline", static_cast<int>(style.underline), 1);
    ok &= CheckBool("style.italic", style.italic, true);
    ok &= CheckBool("style.strike", style.strike, true);

    ScreenModel colors(4, 30);
    ok &= CheckBool(
        "color.feed",
        colors.Feed("\x1b[38;5;196mF\x1b[48;2;1;2;3mB", nullptr), true);
    ok &= TakeSnapshot(colors, &snapshot, "color");
    const Cell& f = snapshot.lines[0].cells[0];
    const Cell& b = snapshot.lines[0].cells[1];
    ok &= CheckBool("color.fg-indexed", f.style.foreground.type == ColorType::kIndexed,
                    true);
    ok &= CheckInt("color.fg-index", static_cast<int>(f.style.foreground.index), 196);
    ok &= CheckBool("color.bg-rgb", b.style.background.type == ColorType::kRgb, true);
    ok &= CheckInt("color.bg-red", static_cast<int>(b.style.background.red), 1);
    ok &= CheckInt("color.bg-green", static_cast<int>(b.style.background.green), 2);
    ok &= CheckInt("color.bg-blue", static_cast<int>(b.style.background.blue), 3);
    return ok;
}

bool TestAltCursorAndResize()
{
    bool ok = true;
    ScreenModel model(4, 20);
    ok &= CheckBool("alt.primary", model.Feed("P", nullptr), true);

    ScreenSnapshot snapshot;
    ok &= CheckBool("alt.enter", model.Feed("\x1b[?1049h\x1b[H", nullptr), true);
    ok &= TakeSnapshot(model, &snapshot, "alt.enter");
    ok &= CheckBool("alt.flag", snapshot.alt_screen, true);
    ok &= CheckBool("alt.flag-model", model.alt_screen(), true);

    ok &= CheckBool("alt.text", model.Feed("ALT", nullptr), true);
    ok &= TakeSnapshot(model, &snapshot, "alt.text");
    ok &= CheckWide("alt.row", RowText(snapshot, 0), L"ALT");
    ok &= CheckBool("alt.visible", snapshot.cursor.visible, true);

    ok &= CheckBool("alt.exit", model.Feed("\x1b[?1049l", nullptr), true);
    ok &= TakeSnapshot(model, &snapshot, "alt.exit");
    ok &= CheckBool("alt.exit-flag", snapshot.alt_screen, false);
    ok &= CheckWide("alt.restored", RowText(snapshot, 0), L"P");

    ok &= CheckBool("cursor.hide", model.Feed("\x1b[?25l", nullptr), true);
    ok &= TakeSnapshot(model, &snapshot, "cursor.hide");
    ok &= CheckBool("cursor.hidden", snapshot.cursor.visible, false);
    ok &= CheckBool("cursor.show", model.Feed("\x1b[?25h", nullptr), true);
    ok &= TakeSnapshot(model, &snapshot, "cursor.show");
    ok &= CheckBool("cursor.shown", snapshot.cursor.visible, true);

    ok &= CheckBool("resize.ok", model.Resize(3, 10, nullptr), true);
    ok &= CheckInt("resize.rows", static_cast<int>(model.rows()), 3);
    ok &= CheckInt("resize.cols", static_cast<int>(model.cols()), 10);
    ok &= TakeSnapshot(model, &snapshot, "resize");
    ok &= CheckDim(snapshot, 3, 10, "resize");

    ok &= CheckBool("resize.invalid", model.Resize(0, 10, nullptr), false);
    ok &= CheckInt("resize.unchanged.rows", static_cast<int>(model.rows()), 3);
    ok &= CheckInt("resize.unchanged.cols", static_cast<int>(model.cols()), 10);

    ok &= CheckBool("reset.ok", model.Reset(nullptr), true);
    ok &= TakeSnapshot(model, &snapshot, "reset");
    ok &= CheckWide("reset.blank", RowText(snapshot, 0), L"");
    ok &= CheckInt("reset.cursor", static_cast<int>(snapshot.cursor.column), 0);
    ok &= CheckBool("reset.feed", model.Feed("Z", nullptr), true);
    ok &= TakeSnapshot(model, &snapshot, "reset.feed");
    ok &= CheckWide("reset.text", RowText(snapshot, 0), L"Z");
    return ok;
}

bool TestCursorStyleProperties()
{
    bool ok = true;
    ScreenModel model(4, 20);
    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "cursor.style.default");
    ok &= CheckBool("cursor.style.default_blink", snapshot.cursor.blink, true);
    ok &= CheckInt("cursor.style.default_shape",
                   static_cast<int>(snapshot.cursor.shape), 1);

    // F-12: DECSCUSR must reach the snapshot instead of being dropped between
    // libvterm and the UI cursor contract. 4 q is the steady underline form.
    ok &= FeedText(model, "\x1b[4 q", "cursor.style.underline");
    ok &= TakeSnapshot(model, &snapshot, "cursor.style.underline");
    ok &= CheckInt("cursor.style.shape.underline",
                   static_cast<int>(snapshot.cursor.shape), 2);
    ok &= CheckBool("cursor.style.underline.steady", snapshot.cursor.blink, false);

    sutty::terminal::ScreenDamage damage;
    ok &= CheckBool("cursor.style.damage.take", model.TakeDamage(&damage, nullptr), true);
    ok &= CheckBool("cursor.style.damage.row",
                    damage.full ||
                        (!damage.rows.empty() && damage.rows[0] != 0),
                    true);

    ok &= FeedText(model, "\x1b[?12l", "cursor.style.blink_off");
    ok &= TakeSnapshot(model, &snapshot, "cursor.style.blink_off");
    ok &= CheckBool("cursor.style.blink.off", snapshot.cursor.blink, false);
    ok &= FeedText(model, "\x1b[?12h", "cursor.style.blink_on");
    ok &= TakeSnapshot(model, &snapshot, "cursor.style.blink_on");
    ok &= CheckBool("cursor.style.blink.on", snapshot.cursor.blink, true);

    ok &= FeedText(model, "\x1b[6 q", "cursor.style.bar");
    ok &= TakeSnapshot(model, &snapshot, "cursor.style.bar");
    ok &= CheckInt("cursor.style.shape.bar",
                   static_cast<int>(snapshot.cursor.shape), 3);
    ok &= FeedText(model, "\x1b[1 q", "cursor.style.block");
    ok &= TakeSnapshot(model, &snapshot, "cursor.style.block");
    ok &= CheckInt("cursor.style.shape.block",
                   static_cast<int>(snapshot.cursor.shape), 1);
    return ok;
}

bool TestDamage()
{
    bool ok = true;
    ScreenModel model(4, 20);
    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "damage.baseline");

    sutty::terminal::ScreenDamage damage;
    ok &= CheckBool("damage.consume-initial", model.TakeDamage(&damage, nullptr), true);
    ok &= CheckBool("damage.feed", model.Feed("x", nullptr), true);
    ok &= CheckBool("damage.consume", model.TakeDamage(&damage, nullptr), true);
    ok &= CheckBool("damage.nonempty", !damage.empty(), true);
    ok &= CheckBool("damage.row-range",
                    damage.full || (damage.rows.size() > 0 && damage.rows[0] == 1),
                    true);
    ok &= CheckBool("damage.consume-again", model.TakeDamage(&damage, nullptr), true);
    ok &= CheckBool("damage.cleared", damage.empty(), true);
    return ok;
}

bool TestScrollScreen()
{
    bool ok = true;
    ScreenModel model(3, 10);
    ok &= CheckBool("scroll.feed",
                    model.Feed("one\r\ntwo\r\nthree\r\nfour", nullptr), true);

    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "scroll");
    ok &= CheckDim(snapshot, 3, 10, "scroll");
    ok &= CheckWide("scroll.row0", RowText(snapshot, 0), L"two");
    ok &= CheckWide("scroll.row1", RowText(snapshot, 1), L"three");
    ok &= CheckWide("scroll.row2", RowText(snapshot, 2), L"four");
    ok &= CheckInt("scroll.cursor.row", static_cast<int>(snapshot.cursor.row), 2);
    return ok;
}

bool TestScrollbackHistory()
{
    bool ok = true;
    ScreenModel model(3, 12);
    ok &= FeedText(model, "L1\r\nL2\r\nL3\r\nL4\r\nL5", "history.feed");

    const auto stats = model.scrollback_stats();
    ok &= CheckInt("history.lines", static_cast<int>(stats.lines), 2);
    ok &= CheckInt("history.pushes", static_cast<int>(stats.total_pushes), 2);
    ok &= CheckBool("history.bytes", stats.bytes > 0, true);

    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "history.live");
    ok &= CheckWide("history.live.row0", RowText(snapshot, 0), L"L3");
    ok &= CheckWide("history.live.row1", RowText(snapshot, 1), L"L4");
    ok &= CheckWide("history.live.row2", RowText(snapshot, 2), L"L5");
    ok &= CheckLineId(snapshot, 0, 3, "history.live.id0");
    ok &= CheckLineId(snapshot, 1, 4, "history.live.id1");
    ok &= CheckLineId(snapshot, 2, 5, "history.live.id2");

    ok &= TakeSnapshotAt(model, 1, &snapshot, "history.offset1");
    ok &= CheckInt("history.offset1.offset", snapshot.scroll_offset, 1);
    ok &= CheckWide("history.offset1.row0", RowText(snapshot, 0), L"L2");
    ok &= CheckWide("history.offset1.row1", RowText(snapshot, 1), L"L3");
    ok &= CheckWide("history.offset1.row2", RowText(snapshot, 2), L"L4");
    ok &= CheckLineId(snapshot, 0, 2, "history.offset1.id0");
    ok &= CheckLineId(snapshot, 1, 3, "history.offset1.id1");
    ok &= CheckBool("history.offset1.cursor", snapshot.cursor.visible, false);

    ok &= TakeSnapshotAt(model, 2, &snapshot, "history.offset2");
    ok &= CheckInt("history.offset2.offset", snapshot.scroll_offset, 2);
    ok &= CheckWide("history.offset2.row0", RowText(snapshot, 0), L"L1");
    ok &= CheckWide("history.offset2.row1", RowText(snapshot, 1), L"L2");
    ok &= CheckWide("history.offset2.row2", RowText(snapshot, 2), L"L3");
    ok &= CheckLineId(snapshot, 0, 1, "history.offset2.id0");

    ok &= TakeSnapshotAt(model, 99, &snapshot, "history.clamp");
    ok &= CheckInt("history.clamp.offset", snapshot.scroll_offset, 2);
    ok &= CheckWide("history.clamp.row0", RowText(snapshot, 0), L"L1");

    // CSI 3 J clears only history; the primary line-id sequence must continue.
    ok &= FeedText(model, "\x1b[3J", "history.ed3");
    const auto after_ed3 = model.scrollback_stats();
    ok &= CheckInt("history.ed3.lines", static_cast<int>(after_ed3.lines), 0);
    ok &= CheckInt("history.ed3.bytes", static_cast<int>(after_ed3.bytes), 0);
    ok &= CheckInt("history.ed3.pushes", static_cast<int>(after_ed3.total_pushes), 2);
    ok &= TakeSnapshotAt(model, 99, &snapshot, "history.ed3.view");
    ok &= CheckInt("history.ed3.offset", snapshot.scroll_offset, 0);
    ok &= CheckWide("history.ed3.live0", RowText(snapshot, 0), L"L3");
    ok &= CheckLineId(snapshot, 0, 3, "history.ed3.id0");

    ok &= FeedText(model, "\r\n", "history.after-ed3.feed");
    const auto after_ed3_feed = model.scrollback_stats();
    ok &= CheckInt("history.after-ed3.lines", static_cast<int>(after_ed3_feed.lines), 1);
    ok &= TakeSnapshotAt(model, 1, &snapshot, "history.after-ed3.view");
    ok &= CheckWide("history.after-ed3.row0", RowText(snapshot, 0), L"L3");
    ok &= CheckLineId(snapshot, 0, 3, "history.after-ed3.id0");

    ok &= CheckBool("history.clear", model.ClearScrollback(nullptr), true);
    const auto cleared = model.scrollback_stats();
    ok &= CheckInt("history.clear.lines", static_cast<int>(cleared.lines), 0);
    ok &= CheckInt("history.clear.bytes", static_cast<int>(cleared.bytes), 0);
    ok &= CheckInt("history.clear.pushes", static_cast<int>(cleared.total_pushes), 3);
    ok &= TakeSnapshot(model, &snapshot, "history.clear.live");
    ok &= CheckLineId(snapshot, 0, 4, "history.clear.id0");

    // Explicit reset is the only operation that restarts the id sequence.
    ok &= CheckBool("history.reset", model.Reset(nullptr), true);
    ok &= TakeSnapshot(model, &snapshot, "history.reset.live");
    ok &= CheckLineId(snapshot, 0, 1, "history.reset.id0");
    ok &= FeedText(model, "\r\n", "history.reset.feed");
    ok &= TakeSnapshotAt(model, 1, &snapshot, "history.reset.view");
    ok &= CheckLineId(snapshot, 0, 1, "history.reset.history-id");
    return ok;
}

bool TestScrollbackOversizeLineKeepsHistory()
{
    bool ok = true;
    Scrollback history(4, 4096);

    std::vector<Cell> small(10);
    for (Cell& cell : small) {
        cell.cluster = L"A";
        cell.width_cells = 1;
    }
    ok &= CheckBool("oversize.small.push", history.Push(1, 10, small), true);
    const auto before = history.stats();
    ok &= CheckInt("oversize.small.lines", static_cast<int>(before.lines), 1);

    std::vector<Cell> huge(5000);
    for (Cell& cell : huge) {
        cell.cluster = L"X";
        cell.width_cells = 1;
    }
    // A row larger than the whole budget must be dropped, not clear history.
    ok &= CheckBool("oversize.large.push", history.Push(2, 5000, huge), false);
    const auto after = history.stats();
    ok &= CheckInt("oversize.lines", static_cast<int>(after.lines),
                   static_cast<int>(before.lines));
    ok &= CheckInt("oversize.bytes", static_cast<int>(after.bytes),
                   static_cast<int>(before.bytes));
    ok &= CheckInt("oversize.pushes", static_cast<int>(after.total_pushes),
                   static_cast<int>(before.total_pushes));
    ok &= CheckInt("oversize.evictions", static_cast<int>(after.evictions),
                   static_cast<int>(before.evictions));

    const sutty::terminal::HistoryLine* kept = history.line(0);
    ok &= CheckBool("oversize.kept", kept != nullptr, true);
    if (kept != nullptr) {
        ok &= CheckInt("oversize.kept.id", static_cast<int>(kept->line_id), 1);
        ok &= CheckBool("oversize.kept.text",
                        kept->text == std::string(10, 'A'), true);
    }

    std::vector<Cell> next(10);
    for (Cell& cell : next) {
        cell.cluster = L"B";
        cell.width_cells = 1;
    }
    ok &= CheckBool("oversize.next.push", history.Push(3, 10, next), true);
    ok &= CheckInt("oversize.next.lines", static_cast<int>(history.size()), 2);
    const sutty::terminal::HistoryLine* oldest = history.line(0);
    ok &= CheckBool("oversize.next.oldest", oldest != nullptr, true);
    if (oldest != nullptr) {
        ok &= CheckInt("oversize.next.oldest.id",
                       static_cast<int>(oldest->line_id), 1);
    }
    return ok;
}

bool TestHistoryDenseStyles()
{
    bool ok = true;
    constexpr unsigned cols = 1024;
    std::vector<Cell> cells(cols);
    for (unsigned col = 0; col < cols; ++col) {
        cells[col].cluster = L" ";
        cells[col].width_cells = 1;
        cells[col].style.foreground.type = ColorType::kIndexed;
        cells[col].style.foreground.index = static_cast<std::uint8_t>(col % 256u);
        cells[col].style.background.type = ColorType::kIndexed;
        cells[col].style.background.index = static_cast<std::uint8_t>(col / 256u);
    }

    Scrollback history(4, 32u * 1024u * 1024u);
    ok &= CheckBool("dense.push", history.Push(7, cols, cells), true);
    const auto* line = history.line(0);
    ok &= CheckInt("dense.cols", line != nullptr ? static_cast<int>(line->cols) : -1,
                   static_cast<int>(cols));
    ok &= CheckInt("dense.runs",
                   line != nullptr ? static_cast<int>(line->styles.size()) : -1,
                   static_cast<int>(cols));
    ok &= CheckBool("dense.text-empty", line != nullptr && line->text.empty(), true);

    std::vector<Cell> decoded;
    std::uint64_t line_id = 0;
    ok &= CheckBool("dense.decode", history.Decode(0, cols, &decoded, &line_id),
                    true);
    ok &= CheckInt("dense.id", static_cast<int>(line_id), 7);
    if (decoded.size() != cols) {
        std::printf("FAIL dense.decoded.size actual=%zu expected=%u\n",
                    decoded.size(), cols);
        return false;
    }

    for (unsigned col = 0; col < cols; ++col) {
        const CellStyle& style = decoded[col].style;
        const bool style_ok =
            style.foreground.type == ColorType::kIndexed &&
            style.foreground.index == static_cast<std::uint8_t>(col % 256u) &&
            style.background.type == ColorType::kIndexed &&
            style.background.index == static_cast<std::uint8_t>(col / 256u);
        if (!style_ok) {
            std::printf("FAIL dense.style col=%u\n", col);
            ok = false;
            break;
        }
    }
    return ok;
}

int RunStyleDecodeBenchmark()
{
    constexpr unsigned cols = 4096;
    std::vector<Cell> cells(cols);
    for (unsigned col = 0; col < cols; ++col) {
        cells[col].cluster = L" ";
        cells[col].width_cells = 1;
        cells[col].style.foreground.type = ColorType::kIndexed;
        cells[col].style.foreground.index = static_cast<std::uint8_t>(col % 256u);
        cells[col].style.background.type = ColorType::kIndexed;
        cells[col].style.background.index = static_cast<std::uint8_t>(col / 256u);
    }

    Scrollback history(4, 32u * 1024u * 1024u);
    if (!history.Push(1, cols, cells)) {
        std::printf("style_bench push=0 exit=1\n");
        return 1;
    }
    const auto* line = history.line(0);
    const std::size_t runs = line != nullptr ? line->styles.size() : 0;

    std::vector<Cell> decoded;
    std::uint64_t line_id = 0;
    for (int warmup = 0; warmup < 3; ++warmup) {
        if (!history.Decode(0, cols, &decoded, &line_id)) {
            std::printf("style_bench warmup=0 exit=1\n");
            return 1;
        }
    }

    constexpr int reps = 20;
    const auto begin = std::chrono::steady_clock::now();
    for (int rep = 0; rep < reps; ++rep) {
        if (!history.Decode(0, cols, &decoded, &line_id)) {
            std::printf("style_bench decode=0 exit=1\n");
            return 1;
        }
    }
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    const long long elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();

    long long checksum = 0;
    for (const Cell& cell : decoded) {
        checksum += cell.style.foreground.index;
        checksum += static_cast<long long>(cell.style.background.index) * 256;
    }

    std::printf(
        "style_bench cols=%u runs=%zu reps=%d decode_ms=%lld checksum=%lld "
        "exit=0\n",
        cols, runs, reps, elapsedMs, checksum);
    return 0;
}

int RunFindBenchmark(unsigned cols, int line_count, const char* label,
                     std::size_t max_lines = 5000,
                     std::size_t byte_budget = 8u * 1024u * 1024u)
{
    constexpr unsigned rows = 24;
    ScreenModel model(rows, cols);
    TerminalError error;
    if (!model.SetScrollbackLimits(max_lines, byte_budget, &error)) {
        std::printf("%s limits=0 code=%ls exit=1\n", label,
                    error.detail.c_str());
        return 1;
    }

    std::string input;
    input.reserve(static_cast<std::size_t>(line_count) * (cols + 2));
    for (int i = 0; i < line_count; ++i) {
        char prefix[16];
        std::snprintf(prefix, sizeof(prefix), "L%04d ", i);
        std::string line(prefix);
        line.resize(cols, 'a');
        if (i % 100 == 0) {
            line.replace(50, 6, "NEEDLE");
        }
        input.append(line);
        input.append("\r\n");
    }

    if (!model.Feed(input, &error)) {
        std::printf("%s feed=0 code=%ls exit=1\n", label, error.detail.c_str());
        return 1;
    }

    TextSearchResult result;
    for (int warmup = 0; warmup < 3; ++warmup) {
        if (!model.FindText(L"NEEDLE", 1000, &result, &error)) {
            std::printf("%s warmup=0 code=%ls exit=1\n", label,
                        error.detail.c_str());
            return 1;
        }
    }

    constexpr int reps = 20;
    std::vector<double> samples;
    samples.reserve(reps);
    for (int rep = 0; rep < reps; ++rep) {
        const auto begin = std::chrono::steady_clock::now();
        if (!model.FindText(L"NEEDLE", 1000, &result, &error)) {
            std::printf("%s run=0 code=%ls exit=1\n", label,
                        error.detail.c_str());
            return 1;
        }
        const auto elapsed = std::chrono::steady_clock::now() - begin;
        samples.push_back(
            std::chrono::duration<double, std::milli>(elapsed).count());
    }
    std::sort(samples.begin(), samples.end());
    const double p95 = samples[(samples.size() - 1) * 95 / 100];
    const double p50 = samples[(samples.size() - 1) / 2];
    const ScrollbackStats stats = model.scrollback_stats();

    std::printf("%s cols=%u lines=%d retained=%zu bytes=%zu matches=%zu "
                "p50_ms=%.3f p95_ms=%.3f exit=0\n",
                label, cols, line_count, stats.lines, stats.bytes,
                result.total_matches, p50, p95);
    return 0;
}

bool TestHistoryWideStyle()
{
    bool ok = true;
    ScreenModel model(2, 10);
    ok &= FeedText(model,
                   "\x1b[1mA\xE4\xB8\xAD"
                   "\x1b[38;5;196;48;2;1;2;3mB\x1b[0m\r\nX\r\nY",
                   "history-wide.feed");

    ScreenSnapshot snapshot;
    ok &= TakeSnapshotAt(model, 1, &snapshot, "history-wide.view");
    ok &= CheckInt("history-wide.offset", snapshot.scroll_offset, 1);
    ok &= CheckWide("history-wide.row0", RowText(snapshot, 0), L"A\u4E2DB");
    ok &= CheckLineId(snapshot, 0, 1, "history-wide.id0");
    ok &= CheckBool("history-wide.bold", snapshot.lines[0].cells[0].style.bold, true);
    ok &= CheckInt("history-wide.lead-width",
                   static_cast<int>(snapshot.lines[0].cells[1].width_cells), 2);
    ok &= CheckInt("history-wide.tail-width",
                   static_cast<int>(snapshot.lines[0].cells[2].width_cells), 0);
    ok &= CheckBool("history-wide.tail-cluster-empty",
                    snapshot.lines[0].cells[2].cluster.empty(), true);
    ok &= CheckWide("history-wide.b", CellText(snapshot.lines[0].cells[3]), L"B");
    const CellStyle& b_style = snapshot.lines[0].cells[3].style;
    ok &= CheckBool("history-wide.bold-b", b_style.bold, true);
    ok &= CheckBool("history-wide.fg-indexed",
                    b_style.foreground.type == ColorType::kIndexed, true);
    ok &= CheckInt("history-wide.fg-index",
                   static_cast<int>(b_style.foreground.index), 196);
    ok &= CheckBool("history-wide.bg-rgb",
                    b_style.background.type == ColorType::kRgb, true);
    ok &= CheckInt("history-wide.bg-red",
                   static_cast<int>(b_style.background.red), 1);
    ok &= CheckWide("history-wide.live", RowText(snapshot, 1), L"X");

    // A width-0 cell never carries cluster text through history encoding or
    // decoding, matching the live screen representation.
    std::vector<Cell> cells(4);
    for (Cell& cell : cells) {
        cell.cluster = L" ";
        cell.width_cells = 1;
    }
    cells[1].cluster = L"\u4E2D";
    cells[1].width_cells = 2;
    cells[2].cluster = L"X";
    cells[2].width_cells = 0;
    cells[3].cluster = L"B";
    Scrollback history(2, 4096);
    ok &= CheckBool("history-zero.push", history.Push(1, 4, cells), true);
    std::vector<Cell> decoded;
    std::uint64_t decoded_id = 0;
    ok &= CheckBool("history-zero.decode",
                    history.Decode(0, 4, &decoded, &decoded_id), true);
    if (decoded.size() == static_cast<std::size_t>(4)) {
        ok &= CheckInt("history-zero.width",
                       static_cast<int>(decoded[2].width_cells), 0);
        ok &= CheckBool("history-zero.cluster-empty",
                        decoded[2].cluster.empty(), true);
        ok &= CheckWide("history-zero.lead", decoded[1].cluster, L"\u4E2D");
        ok &= CheckWide("history-zero.b", decoded[3].cluster, L"B");
    } else {
        ok &= CheckBool("history-zero.size", false, true);
    }
    return ok;
}

bool TestAltHistoryIsolation()
{
    bool ok = true;
    ScreenModel model(3, 10);
    ok &= FeedText(model, "P1\r\nP2\r\nP3\r\nP4\r\nP5", "alt-history.primary");
    const auto before = model.scrollback_stats();
    ok &= CheckInt("alt-history.before.lines", static_cast<int>(before.lines), 2);

    ok &= FeedText(model, "\x1b[?1049h", "alt-history.enter");
    ok &= FeedText(model, "A1\r\nA2\r\nA3\r\nA4", "alt-history.alt");
    const auto during = model.scrollback_stats();
    ok &= CheckInt("alt-history.during.lines", static_cast<int>(during.lines), 2);
    ok &= CheckInt("alt-history.during.pushes",
                   static_cast<int>(during.total_pushes), 2);

    ScreenSnapshot snapshot;
    ok &= TakeSnapshotAt(model, 5, &snapshot, "alt-history.alt-view");
    ok &= CheckBool("alt-history.flag", snapshot.alt_screen, true);
    ok &= CheckInt("alt-history.offset", snapshot.scroll_offset, 0);
    ok &= CheckBool("alt-history.cursor", snapshot.cursor.visible, true);
    for (unsigned row = 0; row < snapshot.lines.size(); ++row) {
        ok &= CheckLineId(snapshot, row, 0, "alt-history.line-id");
    }

    ok &= FeedText(model, "\x1b[?1049l", "alt-history.exit");
    ok &= TakeSnapshot(model, &snapshot, "alt-history.restored");
    ok &= CheckWide("alt-history.restored.row0", RowText(snapshot, 0), L"P3");
    ok &= CheckLineId(snapshot, 0, 3, "alt-history.restored.id0");
    ok &= TakeSnapshotAt(model, 1, &snapshot, "alt-history.offset1");
    ok &= CheckWide("alt-history.offset1.row0", RowText(snapshot, 0), L"P2");
    return ok;
}

bool TestResizeHistory()
{
    bool ok = true;
    ScreenModel model(4, 10);
    for (int i = 1; i <= 10; ++i) {
        const std::string line = "L" + std::to_string(i) + "\r\n";
        ok &= FeedText(model, line, "resize-history.feed");
    }

    auto stats = model.scrollback_stats();
    ok &= CheckInt("resize-history.initial.lines", static_cast<int>(stats.lines), 7);
    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "resize-history.initial");
    ok &= CheckWide("resize-history.initial.row0", RowText(snapshot, 0), L"L8");
    ok &= CheckLineId(snapshot, 0, 8, "resize-history.initial.id0");

    ok &= CheckBool("resize-history.grow", model.Resize(6, 10, nullptr), true);
    stats = model.scrollback_stats();
    ok &= CheckInt("resize-history.grow.lines", static_cast<int>(stats.lines), 5);
    ok &= TakeSnapshot(model, &snapshot, "resize-history.grow");
    ok &= CheckWide("resize-history.grow.row0", RowText(snapshot, 0), L"L6");
    ok &= CheckWide("resize-history.grow.row4", RowText(snapshot, 4), L"L10");
    ok &= CheckLineId(snapshot, 0, 6, "resize-history.grow.id0");
    ok &= TakeSnapshotAt(model, 1, &snapshot, "resize-history.grow.offset1");
    ok &= CheckWide("resize-history.grow.offset1.row0", RowText(snapshot, 0), L"L5");

    ok &= CheckBool("resize-history.shrink", model.Resize(3, 10, nullptr), true);
    stats = model.scrollback_stats();
    ok &= CheckInt("resize-history.shrink.lines", static_cast<int>(stats.lines), 8);
    ok &= TakeSnapshot(model, &snapshot, "resize-history.shrink");
    ok &= CheckWide("resize-history.shrink.row0", RowText(snapshot, 0), L"L9");
    ok &= CheckLineId(snapshot, 0, 9, "resize-history.shrink.id0");

    ok &= CheckBool("resize-history.regrow", model.Resize(6, 10, nullptr), true);
    stats = model.scrollback_stats();
    ok &= CheckInt("resize-history.regrow.lines", static_cast<int>(stats.lines), 5);
    ok &= TakeSnapshot(model, &snapshot, "resize-history.regrow");
    ok &= CheckWide("resize-history.regrow.row0", RowText(snapshot, 0), L"L6");
    return ok;
}

bool TestAltResizeLineIds()
{
    bool ok = true;
    ScreenModel model(4, 10);
    for (int i = 1; i <= 10; ++i) {
        const std::string line =
            "L" + std::to_string(i) + (i < 10 ? "\r\n" : "");
        ok &= FeedText(model, line, "alt-resize.feed");
    }
    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "alt-resize.initial");
    ok &= CheckWide("alt-resize.initial.row0", RowText(snapshot, 0), L"L7");
    ok &= CheckLineId(snapshot, 0, 7, "alt-resize.initial.id0");

    ok &= FeedText(model, "\x1b[?1049hALT", "alt-resize.enter");
    ok &= CheckBool("alt-resize.flag", model.alt_screen(), true);

    // Shrinking during alt pushes L7/L8 off the primary top. Their ids must
    // be consumed even though the push content is alt-buffer text.
    ok &= CheckBool("alt-resize.shrink", model.Resize(2, 10, nullptr), true);
    auto stats = model.scrollback_stats();
    ok &= CheckInt("alt-resize.shrink.lines", static_cast<int>(stats.lines), 6);
    ok &= CheckInt("alt-resize.shrink.pushes",
                   static_cast<int>(stats.total_pushes), 6);
    ok &= CheckInt("alt-resize.shrink.first_live",
                   static_cast<int>(model.first_live_line_id()), 9);

    // Growing cannot backfill across the id gap; libvterm blank-fills and the
    // surviving rows keep their ids.
    ok &= CheckBool("alt-resize.grow", model.Resize(4, 10, nullptr), true);
    stats = model.scrollback_stats();
    ok &= CheckInt("alt-resize.grow.lines", static_cast<int>(stats.lines), 6);

    ok &= FeedText(model, "\x1b[?1049l", "alt-resize.exit");
    ok &= TakeSnapshot(model, &snapshot, "alt-resize.restored");
    ok &= CheckWide("alt-resize.restored.row0", RowText(snapshot, 0), L"L9");
    ok &= CheckWide("alt-resize.restored.row1", RowText(snapshot, 1), L"L10");
    ok &= CheckWide("alt-resize.restored.row2", RowText(snapshot, 2), L"");
    ok &= CheckLineId(snapshot, 0, 9, "alt-resize.restored.id0");
    ok &= CheckLineId(snapshot, 1, 10, "alt-resize.restored.id1");
    ok &= CheckLineId(snapshot, 2, 11, "alt-resize.restored.id2");
    ok &= CheckLineId(snapshot, 3, 12, "alt-resize.restored.id3");
    ok &= ExpectCopy(model, MakeRange(9, 0, 10, 10), "L9\nL10",
                     "alt-resize.copy-live");
    ok &= ExpectCopyFailure(model, MakeRange(6, 0, 9, 10),
                            TerminalErrorCode::kInvalidArgument,
                            "alt-resize.copy-gap");

    ok &= TakeSnapshotAt(model, 1, &snapshot, "alt-resize.offset1");
    ok &= CheckWide("alt-resize.offset1.row0", RowText(snapshot, 0), L"L6");
    ok &= CheckLineId(snapshot, 0, 6, "alt-resize.offset1.id0");
    ok &= CheckWide("alt-resize.offset1.row1", RowText(snapshot, 1), L"L9");
    ok &= CheckLineId(snapshot, 1, 9, "alt-resize.offset1.id1");

    int top_offset = -1;
    TerminalError error;
    ok &= CheckBool("alt-resize.reveal-live",
                    model.FindLineOffset(9, 0, &top_offset, &error), true);
    ok &= CheckInt("alt-resize.reveal-live.offset", top_offset, 0);
    ok &= CheckBool("alt-resize.reveal-gap",
                    model.FindLineOffset(8, 0, &top_offset, &error), false);

    // Without a gap the alt-screen grow backfills primary history normally.
    ScreenModel backfill(4, 10);
    for (int i = 1; i <= 10; ++i) {
        const std::string line =
            "L" + std::to_string(i) + (i < 10 ? "\r\n" : "");
        ok &= FeedText(backfill, line, "alt-backfill.feed");
    }
    ok &= FeedText(backfill, "\x1b[?1049h", "alt-backfill.enter");
    ok &= CheckBool("alt-backfill.grow", backfill.Resize(6, 10, nullptr), true);
    const auto backfill_stats = backfill.scrollback_stats();
    ok &= CheckInt("alt-backfill.grow.lines",
                   static_cast<int>(backfill_stats.lines), 4);
    ok &= FeedText(backfill, "\x1b[?1049l", "alt-backfill.exit");
    ok &= TakeSnapshot(backfill, &snapshot, "alt-backfill.restored");
    ok &= CheckWide("alt-backfill.row0", RowText(snapshot, 0), L"L5");
    ok &= CheckWide("alt-backfill.row1", RowText(snapshot, 1), L"L6");
    ok &= CheckWide("alt-backfill.row5", RowText(snapshot, 5), L"L10");
    ok &= CheckLineId(snapshot, 0, 5, "alt-backfill.id0");
    ok &= CheckLineId(snapshot, 5, 10, "alt-backfill.id5");
    ok &= ExpectCopy(backfill, MakeRange(5, 0, 10, 10),
                     "L5\nL6\nL7\nL8\nL9\nL10", "alt-backfill.copy");

    // A shrink that only absorbs blank bottom rows consumes no id.
    ScreenModel sparse(4, 10);
    ok &= FeedText(sparse, "P1\r\nP2", "alt-sparse.feed");
    ok &= FeedText(sparse, "\x1b[?1049h", "alt-sparse.enter");
    ok &= CheckBool("alt-sparse.shrink", sparse.Resize(2, 10, nullptr), true);
    ok &= CheckInt("alt-sparse.first_live",
                   static_cast<int>(sparse.first_live_line_id()), 1);
    ok &= FeedText(sparse, "\x1b[?1049l", "alt-sparse.exit");
    ok &= TakeSnapshot(sparse, &snapshot, "alt-sparse.restored");
    ok &= CheckWide("alt-sparse.row0", RowText(snapshot, 0), L"P1");
    ok &= CheckWide("alt-sparse.row1", RowText(snapshot, 1), L"P2");
    ok &= CheckLineId(snapshot, 0, 1, "alt-sparse.id0");
    ok &= CheckLineId(snapshot, 1, 2, "alt-sparse.id1");
    return ok;
}

bool TestCopyText()
{
    bool ok = true;
    ScreenModel model(6, 20);
    ok &= FeedText(model,
                   "hello world\r\nAB\xE4\xB8\xAD" "C\r\n  lead   ",
                   "copy.feed");

    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "copy");
    ok &= CheckLineId(snapshot, 0, 1, "copy.id0");
    ok &= CheckLineId(snapshot, 1, 2, "copy.id1");
    ok &= CheckLineId(snapshot, 2, 3, "copy.id2");

    ok &= ExpectCopy(model, MakeRange(1, 0, 1, 5), "hello", "copy.single");
    ok &= ExpectCopy(model, MakeRange(1, 6, 1, 11), "world", "copy.middle");
    ok &= ExpectCopy(model, MakeRange(1, 1, 2, 4),
                     "ello world\nAB\xE4\xB8\xAD", "copy.multiline");
    ok &= ExpectCopy(model, MakeRange(1, 0, 2, 5),
                     "hello world\nAB\xE4\xB8\xAD" "C",
                     "copy.multiline-all");
    ok &= ExpectCopy(model, MakeRange(2, 0, 2, 5),
                     "AB\xE4\xB8\xAD" "C", "copy.wide");
    ok &= ExpectCopy(model, MakeRange(2, 3, 2, 5), "C", "copy.wide-tail");
    ok &= ExpectCopy(model, MakeBlockRange(1, 2, 3, 5),
                     "llo\n\xE4\xB8\xAD" "C\nlea", "copy.block");
    ok &= ExpectCopyFailure(model, MakeBlockRange(1, 5, 2, 3),
                            TerminalErrorCode::kInvalidArgument,
                            "copy.block-empty");
    ok &= ExpectCopy(model, MakeRange(3, 0, 3, 6), "  lead", "copy.leading");
    ok &= ExpectCopy(model, MakeRange(3, 0, 3, 20), "  lead", "copy.trailing");
    ok &= ExpectCopy(model, MakeRange(4, 0, 4, 20), "", "copy.blank");
    ok &= ExpectCopy(model, MakeRange(3, 0, 4, 20), "  lead",
                     "copy.trailing-blank");
    ok &= ExpectCopy(model, MakeRange(1, 0, 2, 0), "hello world",
                     "copy.end-col-zero");

    sutty::terminal::ScreenDamage damage;
    TerminalError damage_error;
    ok &= CheckBool("copy.damage.clear",
                    model.TakeDamage(&damage, &damage_error), true);
    ok &= ExpectCopy(model, MakeRange(1, 0, 1, 5), "hello",
                     "copy.damage-copy");
    ok &= CheckBool("copy.damage.consume",
                    model.TakeDamage(&damage, &damage_error), true);
    ok &= CheckBool("copy.damage.empty", damage.empty(), true);

    TerminalError null_error;
    ok &= CheckBool("copy.null-output",
                    model.CopyText(MakeRange(1, 0, 1, 1), nullptr,
                                   &null_error),
                    false);
    ok &= CheckInt("copy.null-output.code",
                   static_cast<int>(null_error.code),
                   static_cast<int>(TerminalErrorCode::kInvalidArgument));

    ok &= ExpectCopyFailure(model, MakeRange(0, 0, 1, 1),
                            TerminalErrorCode::kInvalidArgument,
                            "copy.line0-start");
    ok &= ExpectCopyFailure(model, MakeRange(1, 0, 0, 1),
                            TerminalErrorCode::kInvalidArgument,
                            "copy.line0-end");
    ok &= ExpectCopyFailure(model, MakeRange(1, 20, 2, 0),
                            TerminalErrorCode::kInvalidArgument,
                            "copy.start-out");
    ok &= ExpectCopyFailure(model, MakeRange(1, 0, 2, 21),
                            TerminalErrorCode::kInvalidArgument,
                            "copy.end-out");
    ok &= ExpectCopyFailure(model, MakeRange(2, 0, 1, 5),
                            TerminalErrorCode::kInvalidArgument,
                            "copy.reversed-line");
    ok &= ExpectCopyFailure(model, MakeRange(1, 3, 1, 3),
                            TerminalErrorCode::kInvalidArgument,
                            "copy.empty-line");
    ok &= ExpectCopyFailure(model, MakeRange(1, 5, 1, 3),
                            TerminalErrorCode::kInvalidArgument,
                            "copy.reversed-column");
    ok &= ExpectCopyFailure(model, MakeRange(999, 0, 999, 1),
                            TerminalErrorCode::kInvalidArgument,
                            "copy.future-line");
    ok &= ExpectCopyFailure(model, MakeRange(1, 0, 100000, 1),
                            TerminalErrorCode::kInvalidArgument,
                            "copy.too-large");

    ok &= FeedText(model, "\x1b[?1049h", "copy.alt.enter");
    ok &= ExpectCopyFailure(model, MakeRange(1, 0, 1, 5),
                            TerminalErrorCode::kInvalidArgument,
                            "copy.alt");
    return ok;
}

bool TestCopyTextHistory()
{
    bool ok = true;
    ScreenModel model(2, 10);
    ok &= FeedText(model, "L1\r\nL2\r\nL3\r\nL4", "copy-history.feed");
    ok &= ExpectCopy(model, MakeRange(1, 0, 2, 2), "L1\nL2",
                     "copy-history.two");
    ok &= ExpectCopy(model, MakeRange(2, 0, 4, 2), "L2\nL3\nL4",
                     "copy-history.live-tail");
    ok &= ExpectCopy(model, MakeRange(1, 0, 4, 2),
                     "L1\nL2\nL3\nL4", "copy-history.all");
    ok &= ExpectCopy(model, MakeBlockRange(1, 1, 4, 2),
                     "1\n2\n3\n4", "copy-history.block");

    ScreenModel wide(2, 10);
    ok &= FeedText(wide, "A\xE4\xB8\xAD" "B   \r\nX\r\nY",
                   "copy-history.wide-feed");
    ok &= ExpectCopy(wide, MakeRange(1, 0, 1, 10), "A\xE4\xB8\xAD" "B",
                     "copy-history.wide");

    ScreenModel evicted(2, 10);
    ok &= FeedText(evicted, "L1\r\nL2\r\nL3\r\nL4\r\nL5",
                   "copy-history.evicted-feed");
    ok &= CheckBool("copy-history.evict-limits",
                    evicted.SetScrollbackLimits(1, 1024, nullptr), true);
    ok &= ExpectCopyFailure(evicted, MakeRange(1, 0, 1, 2),
                            TerminalErrorCode::kInvalidArgument,
                            "copy-history.evicted");
    ok &= ExpectCopy(evicted, MakeRange(3, 0, 3, 2), "L3",
                     "copy-history.retained");

    ok &= CheckBool("copy-history.clear",
                    model.ClearScrollback(nullptr), true);
    ok &= ExpectCopyFailure(model, MakeRange(1, 0, 1, 2),
                            TerminalErrorCode::kInvalidArgument,
                            "copy-history.cleared");
    ok &= ExpectCopy(model, MakeRange(3, 0, 3, 2), "L3",
                     "copy-history.live-after-clear");
    return ok;
}

bool TestCopyVisibleText()
{
    bool ok = true;
    ScreenModel model(6, 20);
    ok &= FeedText(model,
                   "hello world\r\nAB\xE4\xB8\xAD" "C\r\n  lead   ",
                   "visible-copy.feed");

    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "visible-copy");
    ok &= ExpectVisibleCopy(snapshot, MakeRange(1, 0, 1, 5), "hello",
                            "visible-copy.single");
    ok &= ExpectVisibleCopy(snapshot, MakeRange(1, 6, 1, 11), "world",
                            "visible-copy.middle");
    ok &= ExpectVisibleCopy(snapshot, MakeRange(1, 1, 2, 4),
                            "ello world\nAB\xE4\xB8\xAD",
                            "visible-copy.multiline");
    ok &= ExpectVisibleCopy(snapshot, MakeRange(2, 3, 2, 5), "C",
                            "visible-copy.wide-tail");
    ok &= ExpectVisibleCopy(snapshot, MakeBlockRange(1, 2, 3, 5),
                            "llo\n\xE4\xB8\xAD" "C\nlea",
                            "visible-copy.block");
    ok &= ExpectVisibleCopyFailure(
        snapshot, MakeBlockRange(1, 5, 2, 3),
        TerminalErrorCode::kInvalidArgument, "visible-copy.block-empty");
    ok &= ExpectVisibleCopy(snapshot, MakeRange(3, 0, 3, 20), "  lead",
                            "visible-copy.trailing");
    ok &= ExpectVisibleCopy(snapshot, MakeRange(4, 0, 4, 20), "",
                            "visible-copy.blank");
    ok &= ExpectVisibleCopy(snapshot, MakeRange(3, 0, 4, 20), "  lead",
                            "visible-copy.trailing-blank");
    ok &= ExpectVisibleCopy(snapshot, MakeRange(1, 0, 2, 0), "hello world",
                            "visible-copy.end-col-zero");

    std::string text = "sentinel";
    TerminalError error;
    ok &= CheckBool("visible-copy.null-output",
                    CopyVisibleText(snapshot, MakeRange(1, 0, 1, 1), nullptr,
                                   &error),
                    false);
    ok &= CheckInt("visible-copy.null-output.code",
                   static_cast<int>(error.code),
                   static_cast<int>(TerminalErrorCode::kInvalidArgument));

    ok &= ExpectVisibleCopyFailure(snapshot, MakeRange(0, 0, 1, 1),
                                   TerminalErrorCode::kInvalidArgument,
                                   "visible-copy.line0");
    ok &= ExpectVisibleCopyFailure(snapshot, MakeRange(1, 0, 1, 0),
                                   TerminalErrorCode::kInvalidArgument,
                                   "visible-copy.empty-line");

    {
        ScreenSnapshot alt_snapshot = snapshot;
        alt_snapshot.alt_screen = true;
        ok &= ExpectVisibleCopyFailure(
            alt_snapshot, MakeRange(1, 0, 1, 5),
            TerminalErrorCode::kInvalidArgument,
            "visible-copy.alt-rejected");
        std::string alt_text;
        TerminalError alt_error;
        const bool alt_copied =
            sutty::terminal::CopyVisibleTextOnAlternateScreen(
                alt_snapshot, MakeRange(3, 0, 4, 20), &alt_text,
                &alt_error);
        ok &= CheckBool("visible-copy.alt-explicit.ok", alt_copied, true);
        ok &= CheckString("visible-copy.alt-explicit.text", alt_text, "  lead");
    }

    ScreenModel history(6, 30);
    ok &= FeedText(history,
                   "L01\r\nL02\r\nL03\r\nL04\r\nL05\r\nL06\r\nL07\r\n"
                   "L08\r\nL09\r\nL10\r\nL11\r\nL12\r\nL13\r\nL14\r\n"
                   "L15\r\nL16\r\nL17\r\nL18\r\nL19\r\nL20",
                   "visible-copy.history-feed");
    ScreenSnapshot visible;
    ok &= TakeSnapshot(history, &visible, "visible-copy.history");
    ok &= ExpectVisibleCopyFailure(
        visible, MakeRange(1, 0, 1, 1), TerminalErrorCode::kInvalidArgument,
        "visible-copy.history-start",
        L"selection is outside the visible screen");
    ok &= ExpectVisibleCopyFailure(
        visible,
        MakeRange(visible.lines[0].line_id, 0,
                  visible.lines[0].line_id + 100, 1),
        TerminalErrorCode::kInvalidArgument,
        "visible-copy.history-end",
        L"selection is outside the visible screen");

    ok &= FeedText(model, "\x1b[?1049h", "visible-copy.alt.enter");
    ok &= TakeSnapshot(model, &snapshot, "visible-copy.alt");
    ok &= ExpectVisibleCopyFailure(snapshot, MakeRange(1, 0, 1, 5),
                                   TerminalErrorCode::kInvalidArgument,
                                   "visible-copy.alt");
    return ok;
}
constexpr unsigned kRealRows = 30;
constexpr unsigned kRealColumns = 100;
constexpr unsigned kRealResizeRows = 34;
constexpr unsigned kRealResizeColumns = 110;

std::wstring RealEnvironment(const wchar_t* name)
{
    wchar_t value[1024]{};
    const DWORD length = GetEnvironmentVariableW(
        name, value, static_cast<DWORD>(std::size(value)));
    if (length == 0 || length >= std::size(value)) {
        return {};
    }
    return std::wstring(value, length);
}

std::uint16_t RealEnvironmentPort()
{
    const std::wstring text = RealEnvironment(L"SUTTY_TEST_SSH_PORT");
    if (text.empty()) {
        return 22;
    }
    wchar_t* end = nullptr;
    const unsigned long value = std::wcstoul(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != L'\0' || value == 0 || value > 65535) {
        return 0;
    }
    return static_cast<std::uint16_t>(value);
}

bool FeedRealChunk(ScreenModel& model, const char* data, std::size_t size,
                   const char* label)
{
    TerminalError error;
    if (!model.Feed(std::string_view(data, size), &error)) {
        std::printf("FAIL %s feed code=%ls detail=%ls\n", label,
                    sutty::terminal::TerminalErrorCodeName(error.code),
                    error.detail.c_str());
        return false;
    }
    return true;
}

bool PumpRealStdout(sutty::ssh::SshSession& session, ScreenModel& model,
                    std::string* output, sutty::ssh::SshError* error)
{
    for (unsigned attempt = 0; attempt < 1024; ++attempt) {
        char buffer[4096];
        const std::size_t read =
            session.ReadStdout(buffer, sizeof(buffer), error);
        if (!error->ok()) {
            return false;
        }
        if (read == 0) {
            return true;
        }
        output->append(buffer, read);
        if (!FeedRealChunk(model, buffer, read, "real.stdout")) {
            return false;
        }
    }
    return false;
}

bool DrainRealStderr(sutty::ssh::SshSession& session,
                     sutty::ssh::SshError* error)
{
    for (unsigned attempt = 0; attempt < 256; ++attempt) {
        char buffer[4096];
        const std::size_t read =
            session.ReadStderr(buffer, sizeof(buffer), error);
        if (!error->ok()) {
            return false;
        }
        if (read == 0) {
            return true;
        }
    }
    return false;
}

bool ReadRealUntil(sutty::ssh::SshSession& session, ScreenModel& model,
                   std::string* output, const char* marker,
                   unsigned timeout_ms, sutty::ssh::SshError* error)
{
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        if (output->find(marker) != std::string::npos) {
            return true;
        }
        if (GetTickCount64() >= deadline) {
            return false;
        }
        const sutty::ssh::SshPollResult poll = session.Poll(100, error);
        if (!error->ok() || poll.closed) {
            return false;
        }
        if (poll.stdout_readable &&
            !PumpRealStdout(session, model, output, error)) {
            return false;
        }
        if (poll.stderr_readable && !DrainRealStderr(session, error)) {
            return false;
        }
    }
}

bool SnapshotContains(const ScreenSnapshot& snapshot, const std::wstring& text)
{
    for (unsigned row = 0; row < snapshot.rows; ++row) {
        if (RowText(snapshot, row).find(text) != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

bool CheckMatch(const char* label, const TextMatch& match,
                std::uint64_t line_id, unsigned start, unsigned end)
{
    bool ok = true;
    ok &= CheckBool((std::string(label) + ".line").c_str(),
                    match.line_id == line_id, true);
    ok &= CheckInt((std::string(label) + ".start").c_str(),
                   static_cast<int>(match.start_column), static_cast<int>(start));
    ok &= CheckInt((std::string(label) + ".end").c_str(),
                   static_cast<int>(match.end_column), static_cast<int>(end));
    return ok;
}

bool TestFindText()
{
    bool ok = true;
    TerminalError error;
    TextSearchResult result;

    ScreenModel model(6, 24);
    ok &= CheckBool("find.feed", model.Feed("SSHD abc sshd", &error), true);
    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "find");
    const std::uint64_t line_id = snapshot.lines[0].line_id;
    ok &= CheckBool("find.basic", model.FindText(L"sshd", 10, &result, &error), true);
    ok &= CheckInt("find.basic.total", static_cast<int>(result.total_matches), 2);
    ok &= CheckInt("find.basic.size", static_cast<int>(result.matches.size()), 2);
    ok &= CheckBool("find.basic.truncated", result.truncated, false);
    if (result.matches.size() == 2) {
        ok &= CheckMatch("find.basic.first", result.matches[0], line_id, 0, 4);
        ok &= CheckMatch("find.basic.second", result.matches[1], line_id, 9, 13);
    } else {
        ok = false;
    }

    ok &= CheckBool("find.upper", model.FindText(L"SSHD", 10, &result, &error), true);
    ok &= CheckInt("find.upper.total", static_cast<int>(result.total_matches), 2);
    ok &= CheckBool("find.case.upper",
                    model.FindText(L"SSHD", 10, 0, true, &result, &error), true);
    ok &= CheckInt("find.case.upper.total",
                   static_cast<int>(result.total_matches), 1);
    if (result.matches.size() == 1) {
        ok &= CheckMatch("find.case.upper.match", result.matches[0], line_id, 0, 4);
    } else {
        ok = false;
    }
    ok &= CheckBool("find.case.lower",
                    model.FindText(L"sshd", 10, 0, true, &result, &error), true);
    ok &= CheckInt("find.case.lower.total",
                   static_cast<int>(result.total_matches), 1);
    if (result.matches.size() == 1) {
        ok &= CheckMatch("find.case.lower.match", result.matches[0], line_id, 9, 13);
    } else {
        ok = false;
    }

    ScreenModel history(2, 20);
    ok &= CheckBool("find.history.feed",
                    history.Feed("old sshd\r\nmiddle sshd\r\nlast sshd", &error), true);
    ok &= CheckBool("find.history", history.FindText(L"sshd", 2, &result, &error), true);
    ok &= CheckInt("find.history.total", static_cast<int>(result.total_matches), 3);
    ok &= CheckInt("find.history.size", static_cast<int>(result.matches.size()), 2);
    ok &= CheckBool("find.history.truncated", result.truncated, true);
    if (result.matches.size() == 2) {
        ok &= CheckBool("find.history.order",
                        result.matches[0].line_id < result.matches[1].line_id, true);
    } else {
        ok = false;
    }

    // R-08: a page offset must continue past the first 1,000 hits without
    // changing total_matches or claiming a truncation that has no remainder.
    ok &= CheckBool("find.history.offset",
                    history.FindText(L"sshd", 2, 2, &result, &error), true);
    ok &= CheckInt("find.history.offset.total",
                   static_cast<int>(result.total_matches), 3);
    ok &= CheckInt("find.history.offset.size",
                   static_cast<int>(result.matches.size()), 1);
    ok &= CheckBool("find.history.offset.truncated", result.truncated, false);
    ok &= CheckBool("find.history.offset.past",
                    history.FindText(L"sshd", 2, 3, &result, &error), true);
    ok &= CheckInt("find.history.offset.past.size",
                   static_cast<int>(result.matches.size()), 0);
    ok &= CheckBool("find.history.offset.past.truncated", result.truncated,
                    false);

    ScreenModel wide(2, 10);
    ok &= CheckBool("find.wide.feed", wide.Feed("\xE4\xB8\xAD" "A", &error), true);
    ScreenSnapshot wide_snapshot;
    ok &= TakeSnapshot(wide, &wide_snapshot, "find.wide");
    ok &= CheckBool("find.wide.cjk", wide.FindText(L"\x4E2D", 10, &result, &error), true);
    ok &= CheckInt("find.wide.cjk.total", static_cast<int>(result.total_matches), 1);
    if (result.matches.size() == 1) {
        ok &= CheckMatch("find.wide.cjk.first", result.matches[0],
                         wide_snapshot.lines[0].line_id, 0, 2);
    } else {
        ok = false;
    }
    ok &= CheckBool("find.wide.ascii", wide.FindText(L"A", 10, &result, &error), true);
    if (result.matches.size() == 1) {
        ok &= CheckMatch("find.wide.ascii.first", result.matches[0],
                         wide_snapshot.lines[0].line_id, 2, 3);
    } else {
        ok = false;
    }

    ScreenModel combining(2, 10);
    ok &= CheckBool("find.combining.feed", combining.Feed("e\xCC\x81", &error), true);
    ok &= CheckBool("find.combining.partial",
                    combining.FindText(L"e", 10, &result, &error), true);
    ok &= CheckInt("find.combining.partial.total",
                   static_cast<int>(result.total_matches), 0);
    ok &= CheckBool("find.combining.full",
                    combining.FindText(L"e\u0301", 10, &result, &error), true);
    ok &= CheckInt("find.combining.full.total",
                   static_cast<int>(result.total_matches), 1);
    if (result.matches.size() == 1) {
        ok &= CheckInt("find.combining.span",
                       static_cast<int>(result.matches[0].end_column -
                                        result.matches[0].start_column), 1);
    } else {
        ok = false;
    }

    ScreenModel history_wide(2, 10);
    ok &= CheckBool("find.history.wide.feed",
                    history_wide.Feed("\xE4\xB8\xAD" "A\r\nB\r\nC", &error), true);
    ScreenSnapshot history_wide_snapshot;
    ok &= TakeSnapshotAt(history_wide, 1, &history_wide_snapshot,
                         "find.history.wide");
    ok &= CheckBool("find.history.wide.cjk",
                    history_wide.FindText(L"\x4E2D", 10, &result, &error), true);
    ok &= CheckInt("find.history.wide.cjk.total",
                   static_cast<int>(result.total_matches), 1);
    if (result.matches.size() == 1) {
        ok &= CheckMatch("find.history.wide.cjk.first", result.matches[0],
                         history_wide_snapshot.lines[0].line_id, 0, 2);
    } else {
        ok = false;
    }
    ok &= CheckBool("find.history.wide.ascii",
                    history_wide.FindText(L"A", 10, &result, &error), true);
    if (result.matches.size() == 1) {
        ok &= CheckMatch("find.history.wide.ascii.first", result.matches[0],
                         history_wide_snapshot.lines[0].line_id, 2, 3);
    } else {
        ok = false;
    }

    ScreenModel trim(2, 20);
    ok &= CheckBool("find.trim.feed", trim.Feed("abc   ", &error), true);
    ok &= CheckBool("find.trim.edge", trim.FindText(L"abc   ", 10, &result, &error), true);
    ok &= CheckInt("find.trim.edge.total", static_cast<int>(result.total_matches), 0);
    ok &= CheckBool("find.trim.text", trim.FindText(L"abc", 10, &result, &error), true);
    ok &= CheckInt("find.trim.text.total", static_cast<int>(result.total_matches), 1);

    ScreenModel inner(2, 20);
    ok &= CheckBool("find.inner.feed", inner.Feed("ab   cd", &error), true);
    ok &= CheckBool("find.inner.exact", inner.FindText(L"ab   cd", 10, &result, &error), true);
    ok &= CheckInt("find.inner.exact.total", static_cast<int>(result.total_matches), 1);
    ok &= CheckBool("find.inner.collapsed",
                    inner.FindText(L"ab cd", 10, &result, &error), true);
    ok &= CheckInt("find.inner.collapsed.total",
                   static_cast<int>(result.total_matches), 0);

    ScreenModel evicted(2, 10);
    ok &= CheckBool("find.evicted.limits", evicted.SetScrollbackLimits(2, 1024 * 1024, &error),
                    true);
    ok &= CheckBool("find.evicted.feed",
                    evicted.Feed("old0\r\nold1\r\nold2\r\nold3\r\nold4", &error), true);
    ok &= CheckBool("find.evicted.gone", evicted.FindText(L"old0", 10, &result, &error), true);
    ok &= CheckInt("find.evicted.gone.total", static_cast<int>(result.total_matches), 0);
    ok &= CheckBool("find.evicted.kept", evicted.FindText(L"old4", 10, &result, &error), true);
    ok &= CheckInt("find.evicted.kept.total", static_cast<int>(result.total_matches), 1);

    ScreenModel long_query(2, 300);
    ok &= CheckBool("find.query256.feed",
                    long_query.Feed(std::string(300, 'a'), &error), true);
    const std::wstring query256(256, L'a');
    const std::wstring query257(257, L'a');
    ok &= CheckBool("find.query256.ok",
                    long_query.FindText(query256, 1, &result, &error), true);
    ok &= CheckInt("find.query256.total", static_cast<int>(result.total_matches), 1);
    ok &= CheckBool("find.query257.reject",
                    long_query.FindText(query257, 1, &result, &error), false);
    ok &= CheckBool("find.query257.code",
                    error.code == TerminalErrorCode::kInvalidArgument, true);

    ScreenModel alt(2, 10);
    ok &= CheckBool("find.alt.feed", alt.Feed("\x1b[?1049h", &error), true);
    ok &= CheckBool("find.alt.reject", alt.FindText(L"x", 10, &result, &error), false);
    ok &= CheckBool("find.alt.code",
                    error.code == TerminalErrorCode::kInvalidArgument, true);

    ok &= CheckBool("find.invalid.empty", model.FindText(L"", 10, &result, &error), false);
    ok &= CheckBool("find.invalid.empty-code",
                    error.code == TerminalErrorCode::kInvalidArgument, true);
    ok &= CheckBool("find.invalid.null", model.FindText(L"x", 10, nullptr, &error), false);
    ok &= CheckBool("find.invalid.limit", model.FindText(L"x", 0, &result, &error), false);
    return ok;
}

bool TestFindLineOffsetMargin()
{
    bool ok = true;
    ScreenModel model(4, 12);
    std::string feed;
    for (int i = 1; i <= 30; ++i) {
        feed += "L" + std::to_string(i);
        if (i < 30) {
            feed += "\r\n";
        }
    }
    ok &= FeedText(model, feed, "reveal_margin.feed");
    const auto stats = model.scrollback_stats();
    ok &= CheckInt("reveal_margin.history_size",
                   static_cast<int>(stats.lines), 26);
    const std::uint64_t oldest = model.oldest_history_line_id();
    ok &= CheckInt("reveal_margin.oldest", static_cast<int>(oldest), 1);
    const std::uint64_t target = oldest + 9;

    TerminalError error;
    int top_offset = -1;
    ok &= CheckBool("reveal_margin.normal",
                    model.FindLineOffset(target, 2, &top_offset, &error), true);
    ok &= CheckInt("reveal_margin.normal.offset", top_offset,
                   static_cast<int>(stats.lines) - 9 + 2);
    ScreenSnapshot snapshot;
    ok &= TakeSnapshotAt(model, top_offset, &snapshot,
                         "reveal_margin.normal");
    ok &= CheckLineId(snapshot, 2, static_cast<int>(target),
                      "reveal_margin.normal.row");

    ok &= CheckBool("reveal_margin.clamp",
                    model.FindLineOffset(target, 1000, &top_offset, &error),
                    true);
    ok &= CheckInt("reveal_margin.clamp.offset", top_offset,
                   static_cast<int>(stats.lines) - 9 + 3);
    ok &= TakeSnapshotAt(model, top_offset, &snapshot, "reveal_margin.clamp");
    ok &= CheckLineId(snapshot, 3, static_cast<int>(target),
                      "reveal_margin.clamp.row");
    ok &= CheckBool("reveal_margin.clamp.range",
                    top_offset >= 0 &&
                        top_offset <= static_cast<int>(stats.lines),
                    true);
    return ok;
}

bool TestRealSshPump(bool* ran, bool* screen_ok, bool* resize_ok)
{
    *ran = false;
    *screen_ok = false;
    *resize_ok = false;

    const std::wstring host = RealEnvironment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = RealEnvironment(L"SUTTY_TEST_SSH_USER");
    const std::wstring key = RealEnvironment(L"SUTTY_TEST_SSH_KEY");
    const std::wstring passphrase =
        RealEnvironment(L"SUTTY_TEST_SSH_KEY_PASSPHRASE");
    if (host.empty() || user.empty() || key.empty()) {
        return true;
    }

    const std::uint16_t port = RealEnvironmentPort();
    if (port == 0) {
        std::printf("real.port_invalid=1\n");
        return false;
    }
    *ran = true;

    sutty::ssh::SshEndpointConfig endpoint;
    endpoint.host = host;
    endpoint.port = port;
    endpoint.user = user;
    endpoint.host_key_verifier = [](const sutty::ssh::HostKeyInfo&) {
        return sutty::ssh::SshHostKeyVerdict::kAccept;
    };
    endpoint.connect_timeout_ms = 10000;

    sutty::ssh::SshTerminalConfig terminal;
    terminal.columns = kRealColumns;
    terminal.rows = kRealRows;

    auto session = sutty::ssh::CreateSshSession();
    if (!session) {
        std::printf("real.session_create=0\n");
        return false;
    }

    sutty::ssh::SshAuthConfig auth;
    auth.method = sutty::ssh::SshAuthMethod::kPublicKey;
    auth.private_key_path = key;
    auth.passphrase = passphrase;
    struct AuthGuard {
        sutty::ssh::SshSession* session;
        sutty::ssh::SshAuthConfig* auth;
        ~AuthGuard() {
            if (session != nullptr) {
                session->Close();
            }
            auth->ClearSecrets();
        }
    } guard{session.get(), &auth};

    sutty::ssh::SshError error;
    if (!session->Connect(endpoint, terminal, &error)) {
        std::printf("real.connect_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        return false;
    }
    if (session->state() != sutty::ssh::SshSessionState::kConnected ||
        !error.ok()) {
        std::printf("real.connect_state=0\n");
        return false;
    }

    if (!session->Authenticate(auth, &error)) {
        std::printf("real.auth_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        return false;
    }
    if (session->state() != sutty::ssh::SshSessionState::kAuthenticated ||
        !error.ok()) {
        std::printf("real.auth_state=0\n");
        return false;
    }

    if (!session->OpenShell(&error)) {
        std::printf("real.open_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        return false;
    }
    if (session->state() != sutty::ssh::SshSessionState::kShell ||
        !error.ok()) {
        std::printf("real.open_state=0\n");
        return false;
    }

    ScreenModel model(kRealRows, kRealColumns);
    const char screen_command[] =
        "printf 'SUTTY_A4_%s_%s\\n' SCREEN OK\n";
    bool ok = true;
    ok &= CheckBool("real.screen_write",
                    session->Write(screen_command, sizeof(screen_command) - 1,
                                   &error),
                    true);
    ok &= CheckBool("real.screen_write.error", error.ok(), true);
    if (!ok) {
        return false;
    }

    std::string screen_output;
    ok &= CheckBool("real.screen_read",
                    ReadRealUntil(*session, model, &screen_output,
                                  "SUTTY_A4_SCREEN_OK", 10000, &error),
                    true);
    if (!ok) {
        std::printf("real.screen_read_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        return false;
    }

    ScreenSnapshot snapshot;
    ok &= TakeSnapshot(model, &snapshot, "real.screen");
    *screen_ok = ok && SnapshotContains(snapshot, L"SUTTY_A4_SCREEN_OK");
    ok &= CheckBool("real.screen_visible", *screen_ok, true);
    if (!ok) {
        return false;
    }

    const bool ssh_resize = session->Resize(kRealResizeColumns, kRealResizeRows,
                                            &error);
    ok &= CheckBool("real.resize_ssh", ssh_resize, true);
    TerminalError terminal_error;
    const bool model_resize =
        model.Resize(kRealResizeRows, kRealResizeColumns, &terminal_error);
    ok &= CheckBool("real.resize_model", model_resize, true);
    if (!ssh_resize) {
        std::printf("real.resize_ssh_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
    }
    if (!model_resize) {
        std::printf("real.resize_model_failure=%ls detail=%ls\n",
                    sutty::terminal::TerminalErrorCodeName(terminal_error.code),
                    terminal_error.detail.c_str());
    }
    if (!ok) {
        return false;
    }

    const char resize_command[] =
        "stty size; printf 'SUTTY_A4_%s_%s\\n' RESIZE OK\n";
    ok &= CheckBool("real.resize_write",
                    session->Write(resize_command, sizeof(resize_command) - 1,
                                   &error),
                    true);
    ok &= CheckBool("real.resize_write.error", error.ok(), true);
    if (!ok) {
        return false;
    }

    std::string resize_output;
    ok &= CheckBool("real.resize_read",
                    ReadRealUntil(*session, model, &resize_output,
                                  "SUTTY_A4_RESIZE_OK", 10000, &error),
                    true);
    if (!ok) {
        std::printf("real.resize_read_failure=%ls\n",
                    sutty::ssh::FormatSshError(error).c_str());
        return false;
    }

    ok &= TakeSnapshot(model, &snapshot, "real.resize");
    ok &= CheckDim(snapshot, kRealResizeRows, kRealResizeColumns,
                   "real.resize.dimensions");
    *resize_ok =
        ok && resize_output.find("34 110") != std::string::npos &&
        SnapshotContains(snapshot, L"SUTTY_A4_RESIZE_OK");
    ok &= CheckBool("real.resize_visible", *resize_ok, true);
    return ok;
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc > 1 && std::string_view(argv[1]) == "--style-bench") {
        return RunStyleDecodeBenchmark();
    }
    if (argc > 1 && std::string_view(argv[1]) == "--find-bench") {
        return RunFindBenchmark(200, 5024, "find_bench");
    }
    if (argc > 1 && std::string_view(argv[1]) == "--find-bench-big") {
        return RunFindBenchmark(400, 20024, "find_bench_8mb", 20000,
                                 8u * 1024u * 1024u);
    }

    bool ok = true;
    ok &= TestDimensionsAndInvalid();
    ok &= TestDecscnm();
    ok &= TestOsc7Directory();
    ok &= TestCsiArgumentFloodIsBounded();
    ok &= TestFeedAllocationFailureErrorCode();
    ok &= TestPlainAndChunking();
    ok &= TestTerminalResponses();
    ok &= TestSoftWrapContinuation();
    ok &= TestBracketedPasteMode();
    ok &= TestAlternateScrollMode();
    ok &= TestKeyEncoding();
    ok &= TestMouseEncoding();
    ok &= TestUtf8Width();
    ok &= TestStyle();
    ok &= TestAltCursorAndResize();
    ok &= TestCursorStyleProperties();
    ok &= TestDamage();
    ok &= TestScrollScreen();
    ok &= TestScrollbackHistory();
    ok &= TestScrollbackOversizeLineKeepsHistory();
    ok &= TestHistoryDenseStyles();
    ok &= TestHistoryWideStyle();
    ok &= TestAltHistoryIsolation();
    ok &= TestResizeHistory();
    ok &= TestAltResizeLineIds();
    ok &= TestCopyText();
    ok &= TestCopyTextHistory();
    ok &= TestCopyVisibleText();
    ok &= TestFindText();
    ok &= TestFindLineOffsetMargin();
    bool real_ran = false;
    bool real_screen = false;
    bool real_resize = false;
    ok &= TestRealSshPump(&real_ran, &real_screen, &real_resize);

    std::printf("real=%d real_screen=%d real_resize=%d\n", real_ran ? 1 : 0,
                real_screen ? 1 : 0, real_resize ? 1 : 0);

    if (ok) {
        std::printf("terminal_contract dimensions=1 feed-oom=1 plain=1 chunk=1 "
                    "response=1 keys=1 mouse=1 utf8=1 "
                    "style=1 alt=1 cursor=1 resize=1 damage=1 scroll=1 "
                    "decscnm=1 "
                    "history=1 oversize=1 dense-style=1 wide-history=1 alt-history=1 resize-history=1 alt-resize=1 "
                    "copy=1 copy-history=1 visible-copy=1 find=1 "
                    "invalid=1 real=%d real_screen=%d real_resize=%d exit=0\n",
                    real_ran ? 1 : 0, real_screen ? 1 : 0,
                    real_resize ? 1 : 0);
        return 0;
    }

    std::printf("terminal_contract exit=1\n");
    return 1;
}
