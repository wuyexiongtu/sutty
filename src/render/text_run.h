#pragma once

#include "grid_layout.h"
#include "text_chain.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <string>
#include <vector>

namespace sutty::render {

// Render-facing snapshot. It is deliberately smaller than P1-06a ScreenModel:
// b3 fills a static sample, P1-06a adapts the real visible rows into this shape.
// A wide cell occupies its lead column and leaves the next column as a tail
// (width_cells == 0), mirroring the future terminal grid.
struct TextCell {
    std::wstring cluster;
    unsigned width_cells = 1;
    D2D1_COLOR_F color{1.0f, 1.0f, 1.0f, 1.0f};
    // P3-04b-1: cell background. background_set=false means the default
    // background and emits no fill; adjacent equal backgrounds merge into
    // one rectangle inside TextRunBuilder::Build.
    D2D1_COLOR_F background{0.0f, 0.0f, 0.0f, 0.0f};
    bool background_set = false;
    bool bold = false;
    bool italic = false;
    bool underline = false;
    bool strikethrough = false;
};

struct TextRow {
    std::vector<TextCell> cells;
};

struct TextSnapshot {
    std::vector<TextRow> rows;
};

// Owned glyph arrays ready for D2DRenderer::DrawGlyphRun. The face stays alive
// for the frame; b3 draws these runs inside one BeginFrame/EndFrame pair.
struct TextRun {
    Microsoft::WRL::ComPtr<IDWriteFontFace> face;
    float font_em_size = 0.0f;
    std::vector<UINT16> glyph_indices;
    std::vector<FLOAT> glyph_advances;
    std::vector<DWRITE_GLYPH_OFFSET> glyph_offsets;
    D2D1_POINT_2F baseline_origin{};
    D2D1_COLOR_F color{1.0f, 1.0f, 1.0f, 1.0f};
    bool bold = false;
    bool italic = false;
    bool underline = false;
    bool strikethrough = false;
    // P1-04c-4: the requested style was not available as an exact face. The
    // normal face is used; bold is redrawn 1 DIP to the right, italic stays
    // upright. AppWindow must not synthesize bold on an exact bold face.
    bool synthetic_bold = false;
    bool italic_fallback = false;
    bool shaped = false;
    float advance_width = 0.0f;
};

struct TextTofuBox {
    D2D1_RECT_F rect{};
    D2D1_COLOR_F color{1.0f, 1.0f, 1.0f, 1.0f};
};

// P3-04b-1: one merged cell-background rectangle. AppWindow paints these
// after the canvas fill and before glyph runs, decorations and tofu boxes.
struct TextBackground {
    D2D1_RECT_F rect{};
    D2D1_COLOR_F color{1.0f, 1.0f, 1.0f, 1.0f};
};

enum class TextDecorationKind {
    kUnderline,
    kStrikethrough,
};

struct TextDecoration {
    TextDecorationKind kind = TextDecorationKind::kUnderline;
    D2D1_RECT_F rect{};
    D2D1_COLOR_F color{1.0f, 1.0f, 1.0f, 1.0f};
};

struct TextRunBuildResult {
    std::vector<TextRun> runs;
    // P3-04b-1: row-merged cell backgrounds, painted under everything else.
    std::vector<TextBackground> backgrounds;
    // P1-04c-1: filled rectangles for underline/strikethrough. AppWindow paints
    // them after the glyph runs and before the cursor.
    std::vector<TextDecoration> decorations;
    // P1-04b-4: one 1-DIP hollow box per missing cell. AppWindow paints these
    // through D2DRenderer::DrawRect after the glyph runs.
    std::vector<TextTofuBox> tofu_boxes;
    unsigned missing_glyphs = 0;
    // P3-06b-2 audit: cell mix in the built snapshot. Blank cells are spaces
    // that still consume a glyph slot in the current run builder.
    unsigned blank_cells = 0;
    unsigned non_blank_cells = 0;
};

// P1-04b-2 simple path handles one BMP codepoint per cell. P1-04b-4 sends
// multi-code-unit clusters (combining marks, VS15/VS16, surrogate pairs)
// through TextChain::ShapeCluster and then merges shaped glyphs with the same
// face/color/style/adjacency rules.
class TextRunBuilder {
public:
    bool Build(
        const TextSnapshot& snapshot,
        TextChain& chain,
        const FontMetrics& metrics,
        const GridLayout& grid,
        TextRunBuildResult* out) const;

#ifdef SUTTY_D2D_TEST_HOOKS
    // SUT-28: throw at the start of the next Build. Repeated calls queue
    // one-shot failures so a window-level test can fail both the body and the
    // cursor build in one frame.
    static void FailNextBuildForTesting(bool length_error = false) noexcept;
    // SUT-28: throw when the 1-based build number is reached. This lets the
    // cursor rebuild fail after the body build has already succeeded.
    static void FailBuildNumberForTesting(unsigned build_number,
                                          bool length_error = false) noexcept;
    // P2-4: make the next `count` builds fail so a persistent-OOM retry test
    // can observe the backoff instead of a one-shot transient.
    static void FailBuildsForTesting(unsigned count,
                                     bool length_error = false) noexcept;
    static void ResetBuildTrackingForTesting() noexcept;
    static unsigned BuildCallCountForTesting() noexcept;
#endif
};

// Convenience entry point for callers that do not need to name the builder.
bool BuildTextRuns(
    const TextSnapshot& snapshot,
    TextChain& chain,
    const FontMetrics& metrics,
    const GridLayout& grid,
    TextRunBuildResult* out);

}  // namespace sutty::render
