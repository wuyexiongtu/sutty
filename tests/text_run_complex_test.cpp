#include "text_run.h"

#include <d2d1.h>

#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr D2D1_COLOR_F kWhite{1.0f, 1.0f, 1.0f, 1.0f};

sutty::render::TextCell Cell(std::wstring cluster, unsigned width_cells = 1) {
    sutty::render::TextCell cell;
    cell.cluster = std::move(cluster);
    cell.width_cells = width_cells;
    cell.color = kWhite;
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

struct CaseResult {
    bool build = false;
    unsigned runs = 0;
    unsigned glyphs = 0;
    unsigned missing = 0;
    unsigned tofu = 0;
    bool shaped = false;
    float advance = 0.0f;
    bool face_ready = false;
    D2D1_RECT_F tofu_rect{};
};

CaseResult RunCluster(
    sutty::render::TextChain& chain,
    const std::wstring& cluster,
    unsigned width_cells = 1,
    std::initializer_list<sutty::render::TextCell> extra = {}) {
    sutty::render::TextSnapshot snapshot;
    std::vector<sutty::render::TextCell> cells;
    cells.push_back(Cell(cluster, width_cells));
    if (width_cells == 2) {
        cells.push_back(Cell(L"", 0));
    }
    for (const sutty::render::TextCell& cell : extra) {
        cells.push_back(cell);
    }
    sutty::render::TextRow row;
    row.cells = std::move(cells);
    snapshot.rows.push_back(std::move(row));

    sutty::render::TextRunBuildResult result;
    CaseResult out;
    out.build = sutty::render::BuildTextRuns(snapshot, chain, Metrics(), Grid(), &result);
    out.runs = static_cast<unsigned>(result.runs.size());
    out.missing = result.missing_glyphs;
    out.tofu = static_cast<unsigned>(result.tofu_boxes.size());
    if (!result.tofu_boxes.empty()) {
        out.tofu_rect = result.tofu_boxes[0].rect;
    }
    if (!result.runs.empty()) {
        out.glyphs = static_cast<unsigned>(result.runs[0].glyph_indices.size());
        out.shaped = result.runs[0].shaped;
        out.advance = result.runs[0].advance_width;
        out.face_ready = result.runs[0].face.Get() != nullptr;
    }
    return out;
}

std::wstring SurrogatePair(UINT32 codepoint) {
    std::wstring text;
    text.push_back(static_cast<wchar_t>(0xD800 + ((codepoint - 0x10000) >> 10)));
    text.push_back(static_cast<wchar_t>(0xDC00 + ((codepoint - 0x10000) & 0x3FF)));
    return text;
}

void PrintCase(const char* label, const CaseResult& result) {
    std::printf(
        "%s build=%d runs=%u glyphs=%u missing=%u tofu=%u shaped=%d advance=%.2f face=%d\n",
        label,
        result.build ? 1 : 0,
        result.runs,
        result.glyphs,
        result.missing,
        result.tofu,
        result.shaped ? 1 : 0,
        result.advance,
        result.face_ready ? 1 : 0);
}

}  // namespace

int main() {
    sutty::render::TextChain chain;
    const bool init = chain.Initialize();

    const CaseResult combining = init
                                     ? RunCluster(chain, L"e\u0301")
                                     : CaseResult{};
    const CaseResult overlay = init ? RunCluster(chain, L"A\u0338") : CaseResult{};
    const CaseResult vs15 = init ? RunCluster(chain, L"A\uFE0E") : CaseResult{};
    const CaseResult vs16 = init ? RunCluster(chain, L"A\uFE0F") : CaseResult{};
    const CaseResult wide_vs16 =
        init ? RunCluster(chain, L"A\uFE0F", 2) : CaseResult{};
    const CaseResult surrogate = init
                                     ? RunCluster(chain, SurrogatePair(0x1D11E))
                                     : CaseResult{};
    const CaseResult missing = init
                                   ? RunCluster(chain, SurrogatePair(0x10FFFF))
                                   : CaseResult{};
    const CaseResult wide_missing =
        init ? RunCluster(chain, SurrogatePair(0x10FFFF), 2) : CaseResult{};
    const CaseResult merged = init
                                  ? RunCluster(chain, L"e\u0301", 1, {Cell(L"A")})
                                  : CaseResult{};

    sutty::render::ShapedCluster guard;
    const bool guard_ok =
        init && !chain.ShapeCluster(L"", 16.0f, &guard) &&
        !chain.ShapeCluster(L"e", 0.0f, &guard) &&
        !chain.ShapeCluster(std::wstring(4097, L'A'), 16.0f, &guard);

    PrintCase("combining", combining);
    PrintCase("overlay", overlay);
    PrintCase("vs15", vs15);
    PrintCase("vs16", vs16);
    PrintCase("wide_vs16", wide_vs16);
    PrintCase("surrogate", surrogate);
    PrintCase("missing", missing);
    PrintCase("wide_missing", wide_missing);
    PrintCase("merged", merged);
    std::printf("text_run_complex guard=%d\n", guard_ok ? 1 : 0);

    const bool combining_ok =
        combining.build && combining.runs == 1 && combining.missing == 0 &&
        combining.glyphs == 1 && combining.tofu == 0 && combining.shaped &&
        std::fabs(combining.advance - 9.0f) <= 0.01f;
    const bool overlay_ok =
        overlay.build && overlay.runs == 1 && overlay.missing == 0 &&
        overlay.glyphs == 2 && overlay.tofu == 0 && overlay.shaped &&
        std::fabs(overlay.advance - 9.0f) <= 0.01f;
    const bool vs_ok =
        vs15.build && vs15.runs == 1 && vs15.missing == 0 &&
        vs15.glyphs == 1 && vs15.tofu == 0 && vs15.shaped &&
        std::fabs(vs15.advance - 9.0f) <= 0.01f &&
        vs16.build && vs16.runs == 1 && vs16.missing == 0 &&
        vs16.glyphs == 1 && vs16.tofu == 0 && vs16.shaped &&
        std::fabs(vs16.advance - 9.0f) <= 0.01f;
    const bool surrogate_ok =
        surrogate.build &&
        ((surrogate.runs == 1 && surrogate.missing == 0 &&
          surrogate.tofu == 0 && surrogate.glyphs >= 1 && surrogate.shaped &&
          std::fabs(surrogate.advance - 9.0f) <= 0.01f) ||
         (surrogate.runs == 0 && surrogate.missing == 1 &&
          surrogate.tofu == 1 && !surrogate.shaped));
    const bool wide_vs16_ok =
        wide_vs16.build && wide_vs16.runs == 1 && wide_vs16.missing == 0 &&
        wide_vs16.glyphs == 1 && wide_vs16.tofu == 0 && wide_vs16.shaped &&
        std::fabs(wide_vs16.advance - 18.0f) <= 0.01f;
    const bool tofu_ok =
        missing.build && missing.runs == 0 && missing.missing == 1 &&
        missing.tofu == 1 && !missing.shaped && !missing.face_ready &&
        missing.tofu_rect.right > missing.tofu_rect.left &&
        missing.tofu_rect.bottom > missing.tofu_rect.top;
    const float wide_tofu_width =
        wide_missing.tofu_rect.right - wide_missing.tofu_rect.left;
    const bool wide_tofu_ok =
        wide_missing.build && wide_missing.runs == 0 && wide_missing.missing == 1 &&
        wide_missing.tofu == 1 && wide_tofu_width >= 15.5f &&
        wide_tofu_width <= 16.5f;
    const bool merged_ok =
        merged.build && merged.runs == 1 && merged.missing == 0 &&
        merged.glyphs == 2 && merged.shaped &&
        std::fabs(merged.advance - 18.0f) <= 0.01f;

    const bool ok = init && guard_ok && combining_ok && overlay_ok && vs_ok &&
                    surrogate_ok && wide_vs16_ok && tofu_ok && wide_tofu_ok &&
                    merged_ok;

    std::printf("text_run_complex init=%d exit=%d\n", init ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
