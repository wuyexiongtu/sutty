#include "text_run.h"

#include <d2d1.h>

#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr D2D1_COLOR_F kWhite{1.0f, 1.0f, 1.0f, 1.0f};
constexpr D2D1_COLOR_F kRed{1.0f, 0.2f, 0.2f, 1.0f};
constexpr D2D1_COLOR_F kBlue{0.2f, 0.4f, 1.0f, 1.0f};

sutty::render::TextCell Cell(
    std::wstring cluster,
    bool underline = false,
    bool strikethrough = false,
    D2D1_COLOR_F color = kWhite,
    unsigned width_cells = 1) {
    sutty::render::TextCell cell;
    cell.cluster = std::move(cluster);
    cell.width_cells = width_cells;
    cell.color = color;
    cell.underline = underline;
    cell.strikethrough = strikethrough;
    return cell;
}

sutty::render::GridLayout Grid(const sutty::render::FontMetrics& metrics) {
    sutty::render::GridLayout grid;
    grid.canvas = RECT{0, 0, 400, 240};
    grid.cell_width = metrics.cell_width;
    grid.cell_height = metrics.cell_height;
    grid.columns = 20;
    grid.rows = 8;
    grid.origin_x = 10;
    grid.origin_y = 20;
    grid.valid = true;
    return grid;
}

struct BuildResult {
    bool build = false;
    unsigned runs = 0;
    unsigned decorations = 0;
    sutty::render::TextRunBuildResult result;
};

BuildResult BuildRow(
    sutty::render::TextChain& chain,
    const sutty::render::FontMetrics& metrics,
    const sutty::render::GridLayout& grid,
    std::vector<sutty::render::TextCell> cells) {
    sutty::render::TextSnapshot snapshot;
    sutty::render::TextRow row;
    row.cells = std::move(cells);
    snapshot.rows.push_back(std::move(row));

    BuildResult out;
    out.build = sutty::render::BuildTextRuns(snapshot, chain, metrics, grid, &out.result);
    out.runs = static_cast<unsigned>(out.result.runs.size());
    out.decorations = static_cast<unsigned>(out.result.decorations.size());
    return out;
}

bool SameColor(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
    return std::fabs(a.r - b.r) <= 0.001f && std::fabs(a.g - b.g) <= 0.001f &&
           std::fabs(a.b - b.b) <= 0.001f && std::fabs(a.a - b.a) <= 0.001f;
}

bool Near(float actual, float expected) {
    return std::fabs(actual - expected) <= 0.01f;
}

bool CheckDecoration(
    const char* label,
    const sutty::render::TextDecoration& decoration,
    sutty::render::TextDecorationKind kind,
    const sutty::render::FontMetrics& metrics,
    const sutty::render::GridLayout& grid,
    unsigned row,
    float left,
    float width,
    D2D1_COLOR_F color) {
    const float row_top =
        static_cast<float>(grid.origin_y) +
        static_cast<float>(row) * static_cast<float>(grid.cell_height);
    const int offset = kind == sutty::render::TextDecorationKind::kUnderline
                           ? metrics.underline_offset
                           : metrics.strikethrough_offset;
    const unsigned thickness =
        kind == sutty::render::TextDecorationKind::kUnderline
            ? metrics.underline_thickness
            : metrics.strikethrough_thickness;
    const float expected_top =
        row_top + static_cast<float>(metrics.baseline) + static_cast<float>(offset);
    bool ok = true;
    if (decoration.kind != kind) {
        std::printf("FAIL %s kind\n", label);
        ok = false;
    }
    if (!Near(decoration.rect.left, left) || !Near(decoration.rect.right, left + width)) {
        std::printf(
            "FAIL %s x actual=%.2f..%.2f expected=%.2f..%.2f\n",
            label,
            decoration.rect.left,
            decoration.rect.right,
            left,
            left + width);
        ok = false;
    }
    if (!Near(decoration.rect.top, expected_top) ||
        !Near(decoration.rect.bottom, expected_top + static_cast<float>(thickness))) {
        std::printf(
            "FAIL %s y actual=%.2f..%.2f expected=%.2f..%.2f\n",
            label,
            decoration.rect.top,
            decoration.rect.bottom,
            expected_top,
            expected_top + static_cast<float>(thickness));
        ok = false;
    }
    if (!SameColor(decoration.color, color)) {
        std::printf("FAIL %s color\n", label);
        ok = false;
    }
    if (decoration.rect.top < row_top ||
        decoration.rect.bottom > row_top + static_cast<float>(grid.cell_height)) {
        std::printf("FAIL %s outside_row\n", label);
        ok = false;
    }
    return ok;
}

bool CheckUnderlineMerge(
    sutty::render::TextChain& chain,
    const sutty::render::FontMetrics& metrics,
    const sutty::render::GridLayout& grid) {
    const BuildResult build = BuildRow(
        chain,
        metrics,
        grid,
        {Cell(L"A", true), Cell(L"B", true), Cell(L"C")});
    bool ok = build.build && build.runs == 2 && build.decorations == 1;
    if (build.decorations == 1) {
        ok &= CheckDecoration(
            "underline_merge",
            build.result.decorations[0],
            sutty::render::TextDecorationKind::kUnderline,
            metrics,
            grid,
            0,
            static_cast<float>(grid.origin_x),
            static_cast<float>(grid.cell_width) * 2.0f,
            kWhite);
    }
    return ok;
}

bool CheckStrikeAndBoth(
    sutty::render::TextChain& chain,
    const sutty::render::FontMetrics& metrics,
    const sutty::render::GridLayout& grid) {
    const BuildResult build = BuildRow(
        chain,
        metrics,
        grid,
        {Cell(L"A", false, true), Cell(L"B", true, true)});
    bool ok = build.build && build.runs == 2 && build.decorations == 3;
    if (build.decorations >= 1) {
        ok &= CheckDecoration(
            "strike_a",
            build.result.decorations[0],
            sutty::render::TextDecorationKind::kStrikethrough,
            metrics,
            grid,
            0,
            static_cast<float>(grid.origin_x),
            static_cast<float>(grid.cell_width),
            kWhite);
    }
    if (build.decorations >= 2) {
        ok &= CheckDecoration(
            "both_underline",
            build.result.decorations[1],
            sutty::render::TextDecorationKind::kUnderline,
            metrics,
            grid,
            0,
            static_cast<float>(grid.origin_x) + static_cast<float>(grid.cell_width),
            static_cast<float>(grid.cell_width),
            kWhite);
    }
    if (build.decorations >= 3) {
        ok &= CheckDecoration(
            "both_strike",
            build.result.decorations[2],
            sutty::render::TextDecorationKind::kStrikethrough,
            metrics,
            grid,
            0,
            static_cast<float>(grid.origin_x) + static_cast<float>(grid.cell_width),
            static_cast<float>(grid.cell_width),
            kWhite);
    }
    return ok;
}

bool CheckWideCell(
    sutty::render::TextChain& chain,
    const sutty::render::FontMetrics& metrics,
    const sutty::render::GridLayout& grid) {
    const BuildResult build = BuildRow(
        chain,
        metrics,
        grid,
        {Cell(L"中", true, false, kWhite, 2), Cell(L"", false, false, kWhite, 0)});
    bool ok = build.build && build.runs == 1 && build.decorations == 1;
    if (build.decorations == 1) {
        ok &= CheckDecoration(
            "wide_underline",
            build.result.decorations[0],
            sutty::render::TextDecorationKind::kUnderline,
            metrics,
            grid,
            0,
            static_cast<float>(grid.origin_x),
            static_cast<float>(grid.cell_width) * 2.0f,
            kWhite);
    }
    return ok;
}

bool CheckColorSplit(
    sutty::render::TextChain& chain,
    const sutty::render::FontMetrics& metrics,
    const sutty::render::GridLayout& grid) {
    const BuildResult build = BuildRow(
        chain,
        metrics,
        grid,
        {Cell(L"A", true, false, kRed), Cell(L"B", true, false, kBlue)});
    bool ok = build.build && build.runs == 2 && build.decorations == 2;
    if (build.decorations >= 1) {
        ok &= CheckDecoration(
            "color_red",
            build.result.decorations[0],
            sutty::render::TextDecorationKind::kUnderline,
            metrics,
            grid,
            0,
            static_cast<float>(grid.origin_x),
            static_cast<float>(grid.cell_width),
            kRed);
    }
    if (build.decorations >= 2) {
        ok &= CheckDecoration(
            "color_blue",
            build.result.decorations[1],
            sutty::render::TextDecorationKind::kUnderline,
            metrics,
            grid,
            0,
            static_cast<float>(grid.origin_x) + static_cast<float>(grid.cell_width),
            static_cast<float>(grid.cell_width),
            kBlue);
    }
    return ok;
}

bool CheckNoStyle(
    sutty::render::TextChain& chain,
    const sutty::render::FontMetrics& metrics,
    const sutty::render::GridLayout& grid) {
    const BuildResult build = BuildRow(chain, metrics, grid, {Cell(L"A"), Cell(L"B")});
    return build.build && build.runs == 1 && build.decorations == 0;
}

}  // namespace

int main() {
    sutty::render::TextChain chain;
    const bool init = chain.Initialize();
    sutty::render::FontMetrics metrics;
    const bool metrics_ok = init && chain.ComputeMetrics(12.0f, 96, &metrics);
    const sutty::render::GridLayout grid = Grid(metrics);

    const bool metrics_valid =
        metrics_ok && metrics.valid && metrics.underline_thickness >= 1 &&
        metrics.strikethrough_thickness >= 1;
    const bool underline_ok = metrics_valid && CheckUnderlineMerge(chain, metrics, grid);
    const bool strike_ok = metrics_valid && CheckStrikeAndBoth(chain, metrics, grid);
    const bool wide_ok = metrics_valid && CheckWideCell(chain, metrics, grid);
    const bool color_ok = metrics_valid && CheckColorSplit(chain, metrics, grid);
    const bool no_style_ok = metrics_valid && CheckNoStyle(chain, metrics, grid);
    const bool ok = metrics_valid && underline_ok && strike_ok && wide_ok &&
                    color_ok && no_style_ok;

    std::printf(
        "text_run_decoration init=%d metrics=%d underline=%d strike=%d wide=%d "
        "color=%d none=%d exit=%d\n",
        init ? 1 : 0,
        metrics_valid ? 1 : 0,
        underline_ok ? 1 : 0,
        strike_ok ? 1 : 0,
        wide_ok ? 1 : 0,
        color_ok ? 1 : 0,
        no_style_ok ? 1 : 0,
        ok ? 0 : 1);
    return ok ? 0 : 1;
}
