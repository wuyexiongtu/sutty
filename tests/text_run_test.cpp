#include "text_run.h"

#include <d2d1.h>

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

constexpr D2D1_COLOR_F kWhite{1.0f, 1.0f, 1.0f, 1.0f};
constexpr D2D1_COLOR_F kRed{1.0f, 0.0f, 0.0f, 1.0f};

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

bool CheckUnsigned(const char* label, unsigned actual, unsigned expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%u expected=%u\n", label, actual, expected);
    return false;
}

bool CheckFloat(const char* label, float actual, float expected) {
    if (std::fabs(actual - expected) <= 0.01f) {
        return true;
    }
    std::printf("FAIL %s actual=%.3f expected=%.3f\n", label, actual, expected);
    return false;
}

sutty::render::TextCell Cell(
    std::wstring cluster,
    unsigned width_cells = 1,
    D2D1_COLOR_F color = kWhite,
    bool bold = false,
    bool italic = false,
    bool underline = false,
    bool strikethrough = false) {
    sutty::render::TextCell cell;
    cell.cluster = std::move(cluster);
    cell.width_cells = width_cells;
    cell.color = color;
    cell.bold = bold;
    cell.italic = italic;
    cell.underline = underline;
    cell.strikethrough = strikethrough;
    return cell;
}

sutty::render::TextRow Row(std::initializer_list<sutty::render::TextCell> cells) {
    sutty::render::TextRow row;
    row.cells.assign(cells.begin(), cells.end());
    return row;
}

sutty::render::FontMetrics Metrics() {
    sutty::render::FontMetrics metrics;
    metrics.cell_width = 9;
    metrics.cell_height = 19;
    metrics.baseline = 15;
    metrics.em_px = 16.0f;
    metrics.valid = true;
    return metrics;
}

sutty::render::GridLayout Grid() {
    sutty::render::GridLayout grid;
    grid.canvas = RECT{0, 0, 300, 200};
    grid.cell_width = 9;
    grid.cell_height = 19;
    grid.columns = 20;
    grid.rows = 5;
    grid.origin_x = 10;
    grid.origin_y = 20;
    grid.valid = true;
    return grid;
}

bool CheckMergedAscii(sutty::render::TextChain& chain) {
    sutty::render::TextSnapshot snapshot;
    snapshot.rows.push_back(Row({Cell(L"A"), Cell(L"B")}));

    sutty::render::TextRunBuildResult result;
    sutty::render::TextRunBuilder builder;
    bool ok = CheckBool(
        "ascii.build",
        builder.Build(snapshot, chain, Metrics(), Grid(), &result),
        true);
    ok &= CheckUnsigned("ascii.runs", static_cast<unsigned>(result.runs.size()), 1);
    ok &= CheckUnsigned("ascii.missing", result.missing_glyphs, 0);
    if (!result.runs.empty()) {
        const sutty::render::TextRun& run = result.runs[0];
        ok &= CheckUnsigned(
            "ascii.glyphs", static_cast<unsigned>(run.glyph_indices.size()), 2);
        ok &= CheckFloat("ascii.origin.x", run.baseline_origin.x, 10.0f);
        ok &= CheckFloat("ascii.origin.y", run.baseline_origin.y, 35.0f);
        ok &= CheckFloat("ascii.advance0", run.glyph_advances[0], 9.0f);
        ok &= CheckFloat("ascii.advance1", run.glyph_advances[1], 9.0f);
        ok &= CheckFloat("ascii.width", run.advance_width, 18.0f);
    }
    return ok;
}

bool CheckStyleAndColorBoundaries(sutty::render::TextChain& chain) {
    sutty::render::TextSnapshot snapshot;
    snapshot.rows.push_back(
        Row({Cell(L"A"), Cell(L"B", 1, kRed), Cell(L"C", 1, kRed, true)}));

    sutty::render::TextRunBuildResult result;
    bool ok = CheckBool(
        "split.build",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), &result),
        true);
    ok &= CheckUnsigned("split.runs", static_cast<unsigned>(result.runs.size()), 3);
    if (result.runs.size() == 3) {
        ok &= CheckBool("split.color", result.runs[1].color.r == 1.0f &&
                                            result.runs[1].color.g == 0.0f,
                        true);
        ok &= CheckBool("split.bold", result.runs[2].bold, true);
        ok &= CheckFloat("split.origin1", result.runs[1].baseline_origin.x, 19.0f);
        ok &= CheckFloat("split.origin2", result.runs[2].baseline_origin.x, 28.0f);
    }
    return ok;
}

bool CheckCjkWidthAndRunSplit(sutty::render::TextChain& chain) {
    sutty::render::GlyphMatch probe;
    if (!chain.ResolveGlyph(0x4E2D, &probe)) {
        std::printf("SKIP cjk: chain has no CJK glyph\n");
        return true;
    }

    sutty::render::TextSnapshot snapshot;
    snapshot.rows.push_back(Row({
        Cell(L"中", 2),
        Cell(L"", 0),
        Cell(L"文", 2),
        Cell(L"", 0),
        Cell(L"A"),
    }));

    sutty::render::TextRunBuildResult result;
    bool ok = CheckBool(
        "cjk.build",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), &result),
        true);
    ok &= CheckUnsigned("cjk.missing", result.missing_glyphs, 0);
    // 中 + 文 share the CJK face and are adjacent, so they merge into one run;
    // the following ASCII cell starts a second run.
    ok &= CheckUnsigned("cjk.runs", static_cast<unsigned>(result.runs.size()), 2);
    if (result.runs.size() >= 2) {
        ok &= CheckUnsigned(
            "cjk.glyphs", static_cast<unsigned>(result.runs[0].glyph_indices.size()), 2);
        ok &= CheckFloat("cjk.advance0", result.runs[0].glyph_advances[0], 18.0f);
        ok &= CheckFloat("cjk.advance1", result.runs[0].glyph_advances[1], 18.0f);
        ok &= CheckFloat("cjk.origin1", result.runs[1].baseline_origin.x, 46.0f);
    }
    return ok;
}

bool CheckGapAndMissing(sutty::render::TextChain& chain) {
    sutty::render::TextSnapshot snapshot;
    snapshot.rows.push_back(Row({Cell(L"A"), Cell(L""), Cell(L"B")}));

    sutty::render::TextRunBuildResult result;
    bool ok = CheckBool(
        "gap.build",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), &result),
        true);
    ok &= CheckUnsigned("gap.runs", static_cast<unsigned>(result.runs.size()), 2);
    if (result.runs.size() == 2) {
        ok &= CheckFloat("gap.origin0", result.runs[0].baseline_origin.x, 10.0f);
        ok &= CheckFloat("gap.origin1", result.runs[1].baseline_origin.x, 28.0f);
    }

    std::wstring missing_cluster;
    missing_cluster.push_back(static_cast<wchar_t>(0xDBFF));
    missing_cluster.push_back(static_cast<wchar_t>(0xDFFF));
    snapshot.rows.clear();
    snapshot.rows.push_back(Row({Cell(missing_cluster)}));

    result = {};
    ok &= CheckBool(
        "missing.build",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), &result),
        true);
    ok &= CheckUnsigned("missing.count", result.missing_glyphs, 1);
    ok &= CheckUnsigned(
        "missing.runs", static_cast<unsigned>(result.runs.size()), 0);
    return ok;
}

bool CheckSyntheticStyleRuns(sutty::render::TextChain& chain) {
    sutty::render::TextSnapshot snapshot;
    snapshot.rows.push_back(Row({
        Cell(L"☀"),
        Cell(L""),
        Cell(L"☀", 1, kWhite, true),
        Cell(L""),
        Cell(L"☀", 1, kWhite, false, true),
        Cell(L""),
        Cell(L"☀", 1, kWhite, true, true),
    }));

    sutty::render::TextRunBuildResult result;
    bool ok = CheckBool(
        "style.build",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), &result),
        true);
    ok &= CheckUnsigned(
        "style.runs", static_cast<unsigned>(result.runs.size()), 4);
    ok &= CheckUnsigned("style.missing", result.missing_glyphs, 0);
    if (result.runs.size() == 4) {
        ok &= CheckBool(
            "style.normal.synthetic",
            result.runs[0].synthetic_bold || result.runs[0].italic_fallback,
            false);
        ok &= CheckBool(
            "style.bold.synthetic", result.runs[1].synthetic_bold, true);
        ok &= CheckBool(
            "style.italic.fallback", result.runs[2].italic_fallback, true);
        ok &= CheckBool(
            "style.both.synthetic",
            result.runs[3].synthetic_bold && result.runs[3].italic_fallback,
            true);
        ok &= CheckBool(
            "style.bold.face",
            result.runs[1].face.Get() == result.runs[0].face.Get(),
            true);
        ok &= CheckBool(
            "style.italic.face",
            result.runs[2].face.Get() == result.runs[0].face.Get(),
            true);
    }
    return ok;
}

bool CheckBackgroundMerge(sutty::render::TextChain& chain) {
    // P3-04b-1: same-colour adjacent backgrounds merge; a default
    // background breaks the run; a wide lead covers its tail.
    constexpr D2D1_COLOR_F kBlue{0.0f, 0.0f, 1.0f, 1.0f};

    sutty::render::TextCell red = Cell(L"B");
    red.background = kRed;
    red.background_set = true;
    sutty::render::TextCell blue = Cell(L"C");
    blue.background = kBlue;
    blue.background_set = true;

    sutty::render::TextSnapshot snapshot;
    sutty::render::TextRow row;
    row.cells.push_back(Cell(L"A"));  // default background: no fill
    row.cells.push_back(red);
    row.cells.push_back(red);  // same colour, adjacent: merged
    row.cells.push_back(blue);
    snapshot.rows.push_back(row);

    sutty::render::TextRunBuildResult result;
    bool ok = CheckBool(
        "bg.build",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), &result),
        true);
    ok &= CheckUnsigned("bg.count", static_cast<unsigned>(result.backgrounds.size()), 2);
    if (result.backgrounds.size() == 2) {
        // Grid() has origin_x=10, cell_width=9, origin_y=20, cell_height=19.
        // The red run starts at column 1 and spans two cells.
        ok &= CheckFloat("bg.red.left", result.backgrounds[0].rect.left, 19.0f);
        ok &= CheckFloat("bg.red.right", result.backgrounds[0].rect.right, 37.0f);
        ok &= CheckFloat("bg.red.top", result.backgrounds[0].rect.top, 20.0f);
        ok &= CheckFloat("bg.red.bottom", result.backgrounds[0].rect.bottom, 39.0f);
        ok &= CheckBool("bg.red.color", result.backgrounds[0].color.r == 1.0f &&
                                             result.backgrounds[0].color.g == 0.0f,
                        true);
        ok &= CheckFloat("bg.blue.left", result.backgrounds[1].rect.left, 37.0f);
        ok &= CheckFloat("bg.blue.right", result.backgrounds[1].rect.right, 46.0f);
        ok &= CheckBool("bg.blue.color", result.backgrounds[1].color.b == 1.0f,
                        true);
    }

    // A gap in background_set splits what would otherwise be one run.
    snapshot.rows.clear();
    sutty::render::TextRow split_row;
    split_row.cells.push_back(red);
    split_row.cells.push_back(Cell(L"-"));  // default background breaks it
    split_row.cells.push_back(red);
    snapshot.rows.push_back(split_row);

    result = {};
    ok &= CheckBool(
        "bg.split.build",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), &result),
        true);
    ok &= CheckUnsigned(
        "bg.split.count", static_cast<unsigned>(result.backgrounds.size()), 2);
    if (result.backgrounds.size() == 2) {
        ok &= CheckFloat("bg.split.right0", result.backgrounds[0].rect.right, 19.0f);
        ok &= CheckFloat("bg.split.left1", result.backgrounds[1].rect.left, 28.0f);
    }

    // A wide lead cell paints two columns in one rectangle; the tail adds
    // nothing and does not break the following run.
    snapshot.rows.clear();
    sutty::render::TextRow wide_row;
    sutty::render::TextCell wide = Cell(L"中", 2);
    wide.background = kRed;
    wide.background_set = true;
    wide_row.cells.push_back(wide);
    wide_row.cells.push_back(Cell(L"", 0));  // wide tail
    wide_row.cells.push_back(red);
    snapshot.rows.push_back(wide_row);

    result = {};
    ok &= CheckBool(
        "bg.wide.build",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), &result),
        true);
    ok &= CheckUnsigned(
        "bg.wide.count", static_cast<unsigned>(result.backgrounds.size()), 1);
    if (result.backgrounds.size() == 1) {
        ok &= CheckFloat("bg.wide.left", result.backgrounds[0].rect.left, 10.0f);
        ok &= CheckFloat("bg.wide.right", result.backgrounds[0].rect.right, 37.0f);
    }

    // No background_set anywhere: zero fill rectangles.
    snapshot.rows.clear();
    snapshot.rows.push_back(Row({Cell(L"A"), Cell(L"B"), Cell(L"C")}));
    result = {};
    ok &= CheckBool(
        "bg.none.build",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), &result),
        true);
    ok &= CheckUnsigned(
        "bg.none.count", static_cast<unsigned>(result.backgrounds.size()), 0);
    return ok;
}

bool CheckInvalidContract(sutty::render::TextChain& chain) {
    sutty::render::TextSnapshot snapshot;
    snapshot.rows.push_back(Row({Cell(L"A")}));

    sutty::render::TextRunBuildResult result;
    sutty::render::FontMetrics metrics = Metrics();
    metrics.valid = false;
    bool ok = CheckBool(
        "invalid.metrics",
        sutty::render::BuildTextRuns(snapshot, chain, metrics, Grid(), &result),
        false);

    sutty::render::GridLayout grid = Grid();
    grid.cell_width = 8;
    ok &= CheckBool(
        "invalid.grid",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), grid, &result),
        false);
    ok &= CheckBool(
        "invalid.out",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), nullptr),
        false);
    return ok;
}

bool CheckMalformedWidthAndContinue(sutty::render::TextChain& chain) {
    // AUD-70: a cell wider than two columns must not fail the whole frame; it
    // becomes a one-column tofu placeholder and later cells still build.
    sutty::render::TextSnapshot snapshot;
    snapshot.rows.push_back(Row({Cell(L"A"), Cell(L"B", 3), Cell(L"C")}));

    sutty::render::TextRunBuildResult result;
    bool ok = CheckBool(
        "malformed.build",
        sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), &result),
        true);
    ok &= CheckUnsigned("malformed.missing", result.missing_glyphs, 1);
    ok &= CheckUnsigned(
        "malformed.tofu", static_cast<unsigned>(result.tofu_boxes.size()), 1);
    ok &= CheckUnsigned(
        "malformed.runs", static_cast<unsigned>(result.runs.size()), 2);
    if (result.runs.size() == 2) {
        ok &= CheckUnsigned(
            "malformed.glyphs0",
            static_cast<unsigned>(result.runs[0].glyph_indices.size()),
            1);
        ok &= CheckUnsigned(
            "malformed.glyphs1",
            static_cast<unsigned>(result.runs[1].glyph_indices.size()),
            1);
        ok &= CheckFloat("malformed.origin0", result.runs[0].baseline_origin.x, 10.0f);
        ok &= CheckFloat("malformed.origin1", result.runs[1].baseline_origin.x, 28.0f);
    }
    if (!result.tofu_boxes.empty()) {
        const D2D1_RECT_F& rect = result.tofu_boxes[0].rect;
        ok &= CheckBool(
            "malformed.tofu.valid",
            rect.right > rect.left && rect.bottom > rect.top,
            true);
        ok &= CheckFloat("malformed.tofu.left", rect.left, 20.0f);
        ok &= CheckFloat("malformed.tofu.right", rect.right, 27.0f);
    }
    return ok;
}

}  // namespace

int main() {
    sutty::render::TextChain chain;
    const bool init_ok = chain.Initialize();

    const bool merged_ok = init_ok && CheckMergedAscii(chain);
    const bool background_ok = init_ok && CheckBackgroundMerge(chain);
    const bool split_ok = init_ok && CheckStyleAndColorBoundaries(chain);
    const bool cjk_ok = init_ok && CheckCjkWidthAndRunSplit(chain);
    const bool gap_ok = init_ok && CheckGapAndMissing(chain);
    sutty::render::TextChain style_chain;
    const bool style_init =
        style_chain.Initialize({L"Courier New", L"Segoe UI Symbol"});
    const bool style_ok = style_init && CheckSyntheticStyleRuns(style_chain);
    const bool contract_ok = init_ok && CheckInvalidContract(chain);
    const bool malformed_ok = init_ok && CheckMalformedWidthAndContinue(chain);
    const bool ok = init_ok && merged_ok && background_ok && split_ok &&
                    cjk_ok && gap_ok && style_ok && contract_ok && malformed_ok;

    std::printf(
        "text_run init=%d merge=%d background=%d split=%d cjk=%d gap=%d style=%d contract=%d malformed=%d exit=%d\n",
        init_ok ? 1 : 0,
        merged_ok ? 1 : 0,
        background_ok ? 1 : 0,
        split_ok ? 1 : 0,
        cjk_ok ? 1 : 0,
        gap_ok ? 1 : 0,
        style_ok ? 1 : 0,
        contract_ok ? 1 : 0,
        malformed_ok ? 1 : 0,
        ok ? 0 : 1);
    return ok ? 0 : 1;
}
