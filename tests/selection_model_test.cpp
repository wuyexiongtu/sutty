#include "terminal_view_model.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

using sutty::app::SelectionModel;
using sutty::app::ViewSpan;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf(
        "FAIL %s actual=%d expected=%d\n",
        label,
        actual ? 1 : 0,
        expected ? 1 : 0);
    return false;
}

bool CheckInt(const char* label, int actual, int expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual, expected);
    return false;
}

bool CheckPoint(
    const char* label,
    const sutty::terminal::TextPoint& point,
    std::uint64_t line_id,
    unsigned column) {
    bool ok = true;
    ok &= CheckInt(
        (std::string(label) + ".line_id").c_str(),
        static_cast<int>(point.line_id),
        static_cast<int>(line_id));
    ok &= CheckInt(
        (std::string(label) + ".column").c_str(),
        static_cast<int>(point.column),
        static_cast<int>(column));
    return ok;
}

bool CheckSize(const char* label, const std::vector<ViewSpan>& spans, int expected) {
    return CheckInt(
        (std::string(label) + ".count").c_str(),
        static_cast<int>(spans.size()),
        expected);
}

bool CheckSpan(
    const char* label,
    const std::vector<ViewSpan>& spans,
    int index,
    unsigned row,
    unsigned first_column,
    unsigned column_count) {
    if (index < 0 || static_cast<std::size_t>(index) >= spans.size()) {
        std::printf("FAIL %s.missing index=%d\n", label, index);
        return false;
    }
    const ViewSpan& span = spans[static_cast<std::size_t>(index)];
    bool ok = true;
    ok &= CheckInt(
        (std::string(label) + ".row").c_str(),
        static_cast<int>(span.row),
        static_cast<int>(row));
    ok &= CheckInt(
        (std::string(label) + ".first_column").c_str(),
        static_cast<int>(span.first_column),
        static_cast<int>(first_column));
    ok &= CheckInt(
        (std::string(label) + ".column_count").c_str(),
        static_cast<int>(span.column_count),
        static_cast<int>(column_count));
    return ok;
}

}  // namespace

int main() {
    bool forward = true;
    {
        SelectionModel selection;
        selection.Begin({10, 2});
        selection.ExtendTo({10, 5});
        const sutty::terminal::TextRange range = selection.range();
        const std::vector<ViewSpan> spans =
            selection.SpansFor({9, 10, 11}, 8);
        forward &= CheckBool("forward.has", selection.HasSelection(), true);
        forward &= CheckBool("forward.anchor", selection.HasAnchor(), true);
        forward &= CheckPoint("forward.start", range.start, 10, 2);
        forward &= CheckPoint("forward.end", range.end, 10, 6);
        forward &= CheckSize("forward.spans", spans, 1);
        forward &= CheckSpan("forward.span0", spans, 0, 1, 2, 4);
    }

    bool reverse_same_line = true;
    {
        SelectionModel selection;
        selection.Begin({20, 5});
        selection.ExtendTo({20, 2});
        const sutty::terminal::TextRange range = selection.range();
        const std::vector<ViewSpan> spans = selection.SpansFor({20}, 8);
        reverse_same_line &=
            CheckPoint("reverse_same_line.start", range.start, 20, 2);
        reverse_same_line &=
            CheckPoint("reverse_same_line.end", range.end, 20, 6);
        reverse_same_line &= CheckSize("reverse_same_line.spans", spans, 1);
        reverse_same_line &=
            CheckSpan("reverse_same_line.span0", spans, 0, 0, 2, 4);
    }

    bool reverse_multiline = true;
    {
        SelectionModel selection;
        selection.Begin({12, 2});
        selection.ExtendTo({10, 6});
        const sutty::terminal::TextRange range = selection.range();
        const std::vector<ViewSpan> spans =
            selection.SpansFor({10, 11, 12}, 8);
        reverse_multiline &=
            CheckPoint("reverse_multiline.start", range.start, 10, 6);
        reverse_multiline &=
            CheckPoint("reverse_multiline.end", range.end, 12, 3);
        reverse_multiline &=
            CheckSize("reverse_multiline.spans", spans, 3);
        reverse_multiline &=
            CheckSpan("reverse_multiline.span0", spans, 0, 0, 6, 2);
        reverse_multiline &=
            CheckSpan("reverse_multiline.span1", spans, 1, 1, 0, 8);
        reverse_multiline &=
            CheckSpan("reverse_multiline.span2", spans, 2, 2, 0, 3);
    }

    bool multiline = true;
    {
        SelectionModel selection;
        selection.Begin({10, 6});
        selection.ExtendTo({12, 2});
        const sutty::terminal::TextRange range = selection.range();
        const std::vector<ViewSpan> spans =
            selection.SpansFor({9, 10, 11, 12, 13}, 8);
        multiline &= CheckPoint("multiline.start", range.start, 10, 6);
        multiline &= CheckPoint("multiline.end", range.end, 12, 3);
        multiline &= CheckSize("multiline.spans", spans, 3);
        multiline &= CheckSpan("multiline.span0", spans, 0, 1, 6, 2);
        multiline &= CheckSpan("multiline.span1", spans, 1, 2, 0, 8);
        multiline &= CheckSpan("multiline.span2", spans, 2, 3, 0, 3);
    }

    bool single = true;
    {
        SelectionModel selection;
        selection.Begin({10, 4});
        const sutty::terminal::TextRange range = selection.range();
        const std::vector<ViewSpan> spans = selection.SpansFor({10}, 8);
        single &= CheckBool("single.has", selection.HasSelection(), true);
        single &= CheckPoint("single.start", range.start, 10, 4);
        single &= CheckPoint("single.end", range.end, 10, 5);
        single &= CheckSize("single.spans", spans, 1);
        single &= CheckSpan("single.span0", spans, 0, 0, 4, 1);
    }

    bool no_anchor = true;
    {
        SelectionModel selection;
        selection.ExtendTo({11, 3});
        const sutty::terminal::TextRange range = selection.range();
        const std::vector<ViewSpan> spans = selection.SpansFor({11}, 8);
        no_anchor &= CheckBool("no_anchor.has", selection.HasAnchor(), true);
        no_anchor &= CheckPoint("no_anchor.start", range.start, 11, 3);
        no_anchor &= CheckPoint("no_anchor.end", range.end, 11, 4);
        no_anchor &= CheckSize("no_anchor.spans", spans, 1);
        no_anchor &= CheckSpan("no_anchor.span0", spans, 0, 0, 3, 1);
    }

    bool visible = true;
    {
        SelectionModel selection;
        selection.Begin({10, 0});
        selection.ExtendTo({12, 0});
        const std::vector<ViewSpan> spans =
            selection.SpansFor({11, 12, 13}, 8);
        visible &= CheckSize("visible.spans", spans, 2);
        visible &= CheckSpan("visible.span0", spans, 0, 0, 0, 8);
        visible &= CheckSpan("visible.span1", spans, 1, 1, 0, 1);
    }

    bool alt = true;
    {
        SelectionModel selection;
        selection.Begin({10, 0});
        selection.ExtendTo({10, 0});
        const std::vector<ViewSpan> spans = selection.SpansFor({0, 10}, 8);
        alt &= CheckSize("alt.spans", spans, 1);
        alt &= CheckSpan("alt.span0", spans, 0, 1, 0, 1);
    }

    bool clamp = true;
    {
        SelectionModel selection;
        selection.Begin({10, 7});
        selection.ExtendTo({10, 20});
        const std::vector<ViewSpan> spans = selection.SpansFor({10}, 8);
        clamp &= CheckSize("clamp.end_spans", spans, 1);
        clamp &= CheckSpan("clamp.end_span0", spans, 0, 0, 7, 1);

        selection.Begin({10, 20});
        selection.ExtendTo({10, 20});
        const std::vector<ViewSpan> outside =
            selection.SpansFor({10}, 8);
        clamp &= CheckSize("clamp.outside_spans", outside, 0);
    }

    bool clear = true;
    {
        SelectionModel selection;
        selection.Begin({10, 2});
        selection.Clear();
        clear &= CheckBool("clear.anchor", selection.HasAnchor(), false);
        clear &= CheckBool("clear.has", selection.HasSelection(), false);
        clear &= CheckPoint("clear.start", selection.range().start, 0, 0);
        clear &= CheckPoint("clear.end", selection.range().end, 0, 0);
        clear &= CheckSize("clear.spans", selection.SpansFor({10}, 8), 0);

        selection.Begin({0, 0});
        clear &= CheckBool("clear.alt_begin", selection.HasAnchor(), false);
        clear &= CheckBool("clear.alt_has", selection.HasSelection(), false);
        selection.Begin({10, 2});
        selection.ExtendTo({0, 0});
        clear &= CheckBool("clear.alt_focus", selection.HasAnchor(), false);
        clear &= CheckBool("clear.alt_focus_has", selection.HasSelection(), false);
    }

    bool zero_columns = true;
    {
        SelectionModel selection;
        selection.Begin({10, 0});
        selection.ExtendTo({10, 0});
        zero_columns &= CheckBool(
            "zero_columns.has", selection.HasSelection(), true);
        zero_columns &= CheckSize(
            "zero_columns.spans", selection.SpansFor({10}, 0), 0);
    }

    bool block = true;
    {
        SelectionModel selection;
        selection.Begin({12, 2}, true);
        selection.ExtendTo({10, 6});
        const sutty::terminal::TextRange range = selection.range();
        const std::vector<ViewSpan> spans =
            selection.SpansFor({9, 10, 11, 12, 13}, 8);
        block &= CheckBool("block.flag", selection.IsRectangular(), true);
        block &= CheckBool("block.range_flag", range.rectangular, true);
        block &= CheckPoint("block.start", range.start, 10, 2);
        block &= CheckPoint("block.end", range.end, 12, 7);
        block &= CheckSize("block.spans", spans, 3);
        block &= CheckSpan("block.span0", spans, 0, 1, 2, 5);
        block &= CheckSpan("block.span1", spans, 1, 2, 2, 5);
        block &= CheckSpan("block.span2", spans, 2, 3, 2, 5);

        selection.Clear();
        block &= CheckBool("block.clear_flag",
                           selection.IsRectangular(), false);

        selection.Begin({10, 6}, true);
        selection.ExtendTo({11, 20});
        const std::vector<ViewSpan> clipped =
            selection.SpansFor({10, 11}, 8);
        block &= CheckSize("block.clip_spans", clipped, 2);
        block &= CheckSpan("block.clip_span0", clipped, 0, 0, 6, 2);
        block &= CheckSpan("block.clip_span1", clipped, 1, 1, 6, 2);

        selection.Begin({10, 2});
        selection.ExtendTo({11, 5});
        block &= CheckBool("block.reset_flag",
                           selection.IsRectangular(), false);
        block &= CheckBool("block.reset_range_flag",
                           selection.range().rectangular, false);
        block &= CheckSpan("block.reset_span0",
                           selection.SpansFor({10, 11}, 8), 0, 0, 2, 6);
        block &= CheckSpan("block.reset_span1",
                           selection.SpansFor({10, 11}, 8), 1, 1, 0, 6);
    }

    const bool pass = forward && reverse_same_line && reverse_multiline &&
                      multiline && single && no_anchor && visible && alt &&
                      clamp && clear && zero_columns && block;
    std::printf(
        "selection_model forward=%d reverse_same_line=%d "
        "reverse_multiline=%d multiline=%d single=%d no_anchor=%d "
        "visible=%d alt=%d clamp=%d clear=%d zero_columns=%d block=%d "
        "exit=%d\n",
        forward ? 1 : 0,
        reverse_same_line ? 1 : 0,
        reverse_multiline ? 1 : 0,
        multiline ? 1 : 0,
        single ? 1 : 0,
        no_anchor ? 1 : 0,
        visible ? 1 : 0,
        alt ? 1 : 0,
        clamp ? 1 : 0,
        clear ? 1 : 0,
        zero_columns ? 1 : 0,
        block ? 1 : 0,
        pass ? 0 : 1);
    return pass ? 0 : 1;
}
