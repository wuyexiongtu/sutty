#include "text_chain.h"

#include <dwrite.h>

#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

namespace {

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

bool CheckInt(const char* label, int actual, int expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual, expected);
    return false;
}

bool CheckFloat(const char* label, float actual, float expected, float tolerance) {
    const float delta = actual > expected ? actual - expected : expected - actual;
    if (delta <= tolerance) {
        return true;
    }
    std::printf("FAIL %s actual=%.4f expected=%.4f\n", label, actual, expected);
    return false;
}

bool CheckWString(const char* label, const std::wstring& actual, const wchar_t* expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%ls expected=%ls\n", label, actual.c_str(), expected);
    return false;
}

bool CheckFormula() {
    DWRITE_FONT_METRICS font_metrics{};
    font_metrics.designUnitsPerEm = 2048;
    font_metrics.ascent = 1556;
    font_metrics.descent = 492;
    font_metrics.lineGap = 0;
    font_metrics.underlinePosition = -400;
    font_metrics.underlineThickness = 100;
    font_metrics.strikethroughPosition = 600;
    font_metrics.strikethroughThickness = 120;

    DWRITE_GLYPH_METRICS glyph_metrics{};
    glyph_metrics.advanceWidth = 1126;

    bool ok = true;
    const sutty::render::FontMetrics at_96 =
        sutty::render::TextChain::ComputeMetricsFromDesign(
            font_metrics, glyph_metrics, 16.0f);
    ok &= CheckBool("formula.96.valid", at_96.valid, true);
    ok &= CheckUnsigned("formula.96.width", at_96.cell_width, 9);
    ok &= CheckUnsigned("formula.96.height", at_96.cell_height, 16);
    ok &= CheckInt("formula.96.baseline", at_96.baseline, 12);
    ok &= CheckInt("formula.96.underline", at_96.underline_offset, 3);
    ok &= CheckUnsigned("formula.96.underline_thickness", at_96.underline_thickness, 1);
    ok &= CheckInt("formula.96.strikethrough", at_96.strikethrough_offset, -5);
    ok &= CheckUnsigned(
        "formula.96.strikethrough_thickness", at_96.strikethrough_thickness, 1);
    ok &= CheckFloat("formula.96.em", at_96.em_px, 16.0f, 0.001f);

    const sutty::render::FontMetrics at_168 =
        sutty::render::TextChain::ComputeMetricsFromDesign(
            font_metrics, glyph_metrics, 28.0f);
    ok &= CheckBool("formula.168.valid", at_168.valid, true);
    ok &= CheckUnsigned("formula.168.width", at_168.cell_width, 15);
    ok &= CheckUnsigned("formula.168.height", at_168.cell_height, 28);
    ok &= CheckInt("formula.168.baseline", at_168.baseline, 21);
    ok &= CheckInt("formula.168.underline", at_168.underline_offset, 5);
    ok &= CheckUnsigned("formula.168.underline_thickness", at_168.underline_thickness, 1);
    ok &= CheckInt("formula.168.strikethrough", at_168.strikethrough_offset, -8);
    ok &= CheckUnsigned(
        "formula.168.strikethrough_thickness", at_168.strikethrough_thickness, 2);

    font_metrics.designUnitsPerEm = 0;
    const sutty::render::FontMetrics invalid =
        sutty::render::TextChain::ComputeMetricsFromDesign(
            font_metrics, glyph_metrics, 16.0f);
    ok &= CheckBool("formula.invalid.valid", invalid.valid, false);
    return ok;
}

bool CheckRealChain() {
    sutty::render::TextChain chain;
    const bool initialized = chain.Initialize();
    const sutty::render::FontChainStatus& status = chain.status();

    bool ok = true;
    ok &= CheckBool("init", initialized, true);
    ok &= CheckBool("status.ready", status.ready, true);
    ok &= CheckBool("status.metric_ready", status.metric_font_ready, true);
    ok &= CheckWString("status.metric_family", status.metric_family, L"Consolas");
    ok &= CheckUnsigned(
        "status.family_count",
        static_cast<unsigned>(status.families.size()),
        7);
    ok &= CheckBool("status.primary.installed", status.families[0].installed, true);

    sutty::render::FontMetrics at_96;
    const bool metrics_96 = chain.ComputeMetrics(12.0f, 96, &at_96);
    ok &= CheckBool("metrics.96.ok", metrics_96, true);
    ok &= CheckBool("metrics.96.valid", at_96.valid, true);
    ok &= CheckBool("metrics.96.width_positive", at_96.cell_width > 0, true);
    ok &= CheckBool("metrics.96.height_ge_width", at_96.cell_height >= at_96.cell_width, true);
    ok &= CheckBool("metrics.96.baseline_in_cell", at_96.baseline >= 0 && at_96.baseline < static_cast<int>(at_96.cell_height), true);
    ok &= CheckFloat("metrics.96.em", at_96.em_px, 16.0f, 0.01f);

    sutty::render::FontMetrics at_168;
    const bool metrics_168 = chain.ComputeMetrics(12.0f, 168, &at_168);
    ok &= CheckBool("metrics.168.ok", metrics_168, true);
    ok &= CheckBool("metrics.168.valid", at_168.valid, true);
    ok &= CheckBool("metrics.168.width_grows", at_168.cell_width > at_96.cell_width, true);
    ok &= CheckBool("metrics.168.height_grows", at_168.cell_height > at_96.cell_height, true);
    ok &= CheckFloat("metrics.168.em", at_168.em_px, 28.0f, 0.01f);

    std::printf(
        "text_chain metrics 96=%ux%u/%d em=%.2f 168=%ux%u/%d em=%.2f\n",
        at_96.cell_width,
        at_96.cell_height,
        at_96.baseline,
        at_96.em_px,
        at_168.cell_width,
        at_168.cell_height,
        at_168.baseline,
        at_168.em_px);

    ok &= CheckBool("mono.consolas", chain.IsMonospaceFamily(L"Consolas"), true);
    ok &= CheckBool("mono.missing", chain.IsMonospaceFamily(L"__sutty_missing_font__"), false);
    if (status.families[2].installed) {
        ok &= CheckBool(
            "mono.yahei_proportional",
            chain.IsMonospaceFamily(L"Microsoft YaHei"),
            false);
    }

    sutty::render::GlyphMatch ascii;
    const bool ascii_ok = chain.ResolveGlyph(L'A', &ascii);
    ok &= CheckBool("glyph.ascii", ascii_ok, true);
    ok &= CheckBool("glyph.ascii.found", ascii.found(), true);
    ok &= CheckWString("glyph.ascii.family", ascii.family, L"Consolas");

    bool cjk_font_installed = false;
    for (size_t i = 2; i < 4 && i < status.families.size(); ++i) {
        cjk_font_installed = cjk_font_installed || status.families[i].installed;
    }
    if (cjk_font_installed) {
        sutty::render::GlyphMatch cjk;
        const bool cjk_ok = chain.ResolveGlyph(0x4E2D, &cjk);
        ok &= CheckBool("glyph.cjk", cjk_ok, true);
        ok &= CheckBool("glyph.cjk.found", cjk.found(), true);
    }

    sutty::render::GlyphMatch missing_glyph;
    ok &= CheckBool("glyph.missing", chain.ResolveGlyph(0x10FFFF, &missing_glyph), false);

    return ok;
}

bool CheckMissingMetricCases() {
    bool ok = true;

    sutty::render::TextChain fallback;
    const bool fallback_init = fallback.Initialize(
        {L"__sutty_missing_primary__", L"Courier New"});
    ok &= CheckBool("fallback.init", fallback_init, true);
    ok &= CheckWString(
        "fallback.metric_family", fallback.status().metric_family, L"Courier New");
    sutty::render::FontMetrics metrics;
    ok &= CheckBool(
        "fallback.metrics", fallback.ComputeMetrics(12.0f, 96, &metrics), true);

    sutty::render::TextChain missing;
    const bool missing_init = missing.Initialize(
        {L"__sutty_missing_primary__", L"__sutty_missing_secondary__"});
    ok &= CheckBool("missing.init", missing_init, false);
    ok &= CheckBool("missing.ready", missing.status().ready, false);
    ok &= CheckBool("missing.error", missing.status().error != S_OK, true);

    // A proportional first candidate must not become the metric source; the
    // next monospace candidate (Courier New) supplies the cell.
    sutty::render::TextChain proportional;
    ok &= CheckBool(
        "proportional.init",
        proportional.Initialize({L"Microsoft YaHei", L"Courier New"}),
        true);
    ok &= CheckWString(
        "proportional.metric_family",
        proportional.status().metric_family,
        L"Courier New");

    // Reinitializing with the resolved family names must rebuild the chain
    // without relying on the previous status object.
    sutty::render::TextChain self;
    ok &= CheckBool("self.init", self.Initialize(), true);
    std::vector<std::wstring> self_families;
    for (const sutty::render::FontFamilyStatus& family : self.status().families) {
        self_families.push_back(family.family);
    }
    ok &= CheckBool("self.reinit", self.Initialize(self_families), true);

    sutty::render::TextChain empty;
    ok &= CheckBool("empty.init", empty.Initialize({}), false);

    return ok;
}

bool CheckStyles() {
    bool ok = true;

    sutty::render::TextChain chain;
    ok &= CheckBool("style.init", chain.Initialize(), true);
    sutty::render::GlyphMatch normal;
    sutty::render::GlyphMatch bold;
    sutty::render::GlyphMatch italic;
    sutty::render::GlyphMatch bold_italic;
    ok &= CheckBool(
        "style.normal.found",
        chain.ResolveGlyph(L'M', sutty::render::GlyphStyle{}, &normal),
        true);
    ok &= CheckBool(
        "style.bold.found",
        chain.ResolveGlyph(L'M', sutty::render::GlyphStyle{true, false}, &bold),
        true);
    ok &= CheckBool(
        "style.italic.found",
        chain.ResolveGlyph(L'M', sutty::render::GlyphStyle{false, true}, &italic),
        true);
    ok &= CheckBool(
        "style.bold_italic.found",
        chain.ResolveGlyph(
            L'M',
            sutty::render::GlyphStyle{true, true},
            &bold_italic),
        true);
    ok &= CheckBool("style.bold.exact", bold.synthetic_bold, false);
    ok &= CheckBool("style.italic.exact", italic.italic_fallback, false);
    ok &= CheckBool(
        "style.bold_italic.exact",
        bold_italic.synthetic_bold || bold_italic.italic_fallback,
        false);
    ok &= CheckBool(
        "style.bold.face_differs", bold.face.Get() != normal.face.Get(), true);
    ok &= CheckBool(
        "style.italic.face_differs",
        italic.face.Get() != normal.face.Get(),
        true);
    ok &= CheckBool(
        "style.bold_italic.face_differs",
        bold_italic.face.Get() != normal.face.Get(),
        true);

    // Courier New has the Latin glyph; Segoe UI Symbol is regular-only, so
    // the symbol style requests exercise both fallback paths.
    sutty::render::TextChain fallback;
    const bool fallback_init =
        fallback.Initialize({L"Courier New", L"Segoe UI Symbol"});
    ok &= CheckBool("style.fallback.init", fallback_init, true);
    const sutty::render::FontChainStatus& status = fallback.status();
    ok &= CheckBool(
        "style.fallback.symbol_installed",
        status.families.size() > 1 && status.families[1].installed,
        true);

    sutty::render::GlyphMatch symbol_normal;
    sutty::render::GlyphMatch symbol_bold;
    sutty::render::GlyphMatch symbol_italic;
    sutty::render::GlyphMatch symbol_bold_italic;
    ok &= CheckBool(
        "style.fallback.symbol_normal",
        fallback.ResolveGlyph(
            0x2600,
            sutty::render::GlyphStyle{},
            &symbol_normal),
        true);
    ok &= CheckBool(
        "style.fallback.symbol_bold",
        fallback.ResolveGlyph(
            0x2600,
            sutty::render::GlyphStyle{true, false},
            &symbol_bold),
        true);
    ok &= CheckBool(
        "style.fallback.symbol_italic",
        fallback.ResolveGlyph(
            0x2600,
            sutty::render::GlyphStyle{false, true},
            &symbol_italic),
        true);
    ok &= CheckBool(
        "style.fallback.symbol_bold_italic",
        fallback.ResolveGlyph(
            0x2600,
            sutty::render::GlyphStyle{true, true},
            &symbol_bold_italic),
        true);
    ok &= CheckWString(
        "style.fallback.family", symbol_bold.family, L"Segoe UI Symbol");
    ok &= CheckBool(
        "style.fallback.bold.synthetic",
        symbol_bold.synthetic_bold,
        true);
    ok &= CheckBool(
        "style.fallback.bold.face",
        symbol_bold.face.Get() == symbol_normal.face.Get(),
        true);
    ok &= CheckBool(
        "style.fallback.italic.upright",
        symbol_italic.italic_fallback,
        true);
    ok &= CheckBool(
        "style.fallback.italic.face",
        symbol_italic.face.Get() == symbol_normal.face.Get(),
        true);
    ok &= CheckBool(
        "style.fallback.both.synthetic",
        symbol_bold_italic.synthetic_bold &&
            symbol_bold_italic.italic_fallback,
        true);

    // The shaped-cluster path must preserve the same style fallback markers.
    sutty::render::ShapedCluster shaped;
    ok &= CheckBool(
        "style.fallback.shaped_bold",
        fallback.ShapeCluster(
            L"☀\uFE0E",
            16.0f,
            sutty::render::GlyphStyle{true, false},
            &shaped),
        true);
    ok &= CheckBool("style.fallback.shaped.synthetic", shaped.synthetic_bold, true);
    ok &= CheckBool(
        "style.fallback.shaped.italic",
        shaped.italic_fallback,
        false);

    // A styled lookup must not reuse the normal glyph cache entry: exact bold
    // has a different face, and fallback bold carries a synthetic marker.
    sutty::render::GlyphMatch courier_bold;
    ok &= CheckBool(
        "style.fallback.latin_bold",
        fallback.ResolveGlyph(
            L'M',
            sutty::render::GlyphStyle{true, false},
            &courier_bold),
        true);
    ok &= CheckBool(
        "style.fallback.latin_exact",
        courier_bold.synthetic_bold,
        false);

    return ok;
}

bool CheckGlyphCache() {
    sutty::render::TextChain chain;
    bool ok = CheckBool("cache.init", chain.Initialize(), true);

    sutty::render::GlyphCacheStats stats = chain.glyph_cache_stats();
    ok &= CheckUnsigned(
        "cache.initial.size", static_cast<unsigned>(stats.size), 0);
    ok &= CheckUnsigned(
        "cache.initial.capacity",
        static_cast<unsigned>(stats.capacity),
        static_cast<unsigned>(sutty::render::kGlyphCacheCapacity));

    sutty::render::GlyphMatch glyph;
    ok &= CheckBool("cache.hit.first", chain.ResolveGlyph(L'A', &glyph), true);
    stats = chain.glyph_cache_stats();
    ok &= CheckUnsigned("cache.miss.count", static_cast<unsigned>(stats.misses), 1);
    ok &= CheckUnsigned("cache.size.one", static_cast<unsigned>(stats.size), 1);

    sutty::render::GlyphMatch other_ascii;
    ok &= CheckBool("cache.face.first", chain.ResolveGlyph(L'B', &other_ascii), true);
    ok &= CheckBool(
        "cache.face.identity", glyph.face.Get() == other_ascii.face.Get(), true);

    ok &= CheckBool("cache.hit.second", chain.ResolveGlyph(L'A', &glyph), true);
    stats = chain.glyph_cache_stats();
    ok &= CheckBool("cache.hit.count", stats.hits == 1, true);
    ok &= CheckUnsigned("cache.size.stable", static_cast<unsigned>(stats.size), 2);

    // Missing glyphs are negative cache entries; the second lookup must hit the
    // cache instead of rescanning every family.
    ok &= CheckBool(
        "cache.missing.first", chain.ResolveGlyph(0x10FFFF, &glyph), false);
    ok &= CheckBool(
        "cache.missing.second", chain.ResolveGlyph(0x10FFFF, &glyph), false);
    stats = chain.glyph_cache_stats();
    ok &= CheckBool("cache.missing.hit", stats.hits == 2, true);
    ok &= CheckUnsigned("cache.missing.size", static_cast<unsigned>(stats.size), 3);
    ok &= CheckUnsigned(
        "cache.missing.miss", static_cast<unsigned>(stats.misses), 3);

#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
    // Shrink the capacity to exercise LRU eviction without 8192 lookups.
    chain.SetGlyphCacheCapacityForTesting(2);
    stats = chain.glyph_cache_stats();
    ok &= CheckUnsigned("cache.test_capacity", static_cast<unsigned>(stats.capacity), 2);

    ok &= CheckBool("cache.evict.b", chain.ResolveGlyph(L'B', &glyph), true);
    ok &= CheckBool("cache.evict.c", chain.ResolveGlyph(L'C', &glyph), true);
    stats = chain.glyph_cache_stats();
    ok &= CheckUnsigned("cache.evict.size", static_cast<unsigned>(stats.size), 2);
    ok &= CheckBool("cache.evict.count", stats.evictions >= 2, true);

    const std::uint64_t misses_before = stats.misses;
    ok &= CheckBool("cache.a.after_evict", chain.ResolveGlyph(L'A', &glyph), true);
    stats = chain.glyph_cache_stats();
    ok &= CheckBool("cache.a.miss_again", stats.misses > misses_before, true);
#endif

    chain.ClearGlyphCache();
    stats = chain.glyph_cache_stats();
    ok &= CheckUnsigned("cache.clear.size", static_cast<unsigned>(stats.size), 0);
    ok &= CheckBool("cache.clear.stats", stats.hits == 0 && stats.misses == 0 &&
                                              stats.evictions == 0,
                    true);
    return ok;
}

bool CheckDefaultIgnorableClusters() {
    sutty::render::TextChain chain;
    bool ok = CheckBool("ignorable.init", chain.Initialize(), true);

    // AUD-37: ZWJ and other default ignorables have no standalone glyph in
    // Consolas; DWrite still shapes the base character, so the cluster must
    // not degrade to tofu.
    sutty::render::ShapedCluster zwj;
    ok &= CheckBool(
        "ignorable.zwj",
        chain.ShapeCluster(L"A\u200D", 16.0f, &zwj),
        true);
    ok &= CheckBool("ignorable.zwj.shaped", zwj.shaped, true);
    ok &= CheckBool("ignorable.zwj.glyphs", !zwj.glyph_indices.empty(), true);
    ok &= CheckBool("ignorable.zwj.face", zwj.face.Get() != nullptr, true);

    sutty::render::ShapedCluster multi;
    ok &= CheckBool(
        "ignorable.multi",
        chain.ShapeCluster(L"e\u200D\uFEFF", 16.0f, &multi),
        true);
    ok &= CheckBool("ignorable.multi.shaped", multi.shaped, true);

    // A genuinely missing non-ignorable codepoint must still reject the
    // cluster instead of silently rendering only the base character.
    std::wstring missing = L"A";
    missing.push_back(static_cast<wchar_t>(0xDBFF));
    missing.push_back(static_cast<wchar_t>(0xDFFF));
    sutty::render::ShapedCluster rejected;
    ok &= CheckBool(
        "ignorable.missing_rejected",
        chain.ShapeCluster(missing, 16.0f, &rejected),
        false);
    ok &= CheckBool("ignorable.missing_not_shaped", rejected.shaped, false);

    return ok;
}

bool CheckMixedScriptClusters() {
    sutty::render::TextChain chain;
    bool ok = CheckBool(
        "mixed.init",
        chain.Initialize({L"Courier New", L"Tahoma"}),
        true);
    if (!ok) {
        return false;
    }
    const sutty::render::FontChainStatus& status = chain.status();
    if (status.families.size() < 2 || !status.families[1].installed) {
        std::printf("SKIP mixed: Tahoma not installed\n");
        return true;
    }

    // AUD-66: Arabic two-beh shaping differs between contextual and isolated
    // forms. A mixed Latin + Arabic cluster must shape the Arabic run with its
    // own script so its glyphs match shaping that run alone.
    const std::wstring arabic = L"\u0628\u0628";
    sutty::render::ShapedCluster arabic_shaped;
    if (!chain.ShapeCluster(arabic, 16.0f, &arabic_shaped)) {
        std::printf("SKIP mixed: Arabic shaping unavailable\n");
        return true;
    }
    ok &= CheckBool("mixed.arabic.shaped", arabic_shaped.shaped, true);

    std::wstring mixed_text = L"A";
    mixed_text += arabic;
    sutty::render::ShapedCluster mixed;
    ok &= CheckBool(
        "mixed.cluster",
        chain.ShapeCluster(mixed_text, 16.0f, &mixed),
        true);
    ok &= CheckBool("mixed.shaped", mixed.shaped, true);
    if (!mixed.shaped || !arabic_shaped.shaped) {
        return false;
    }

    const std::size_t expected_glyphs =
        1 + arabic_shaped.glyph_indices.size();
    ok &= CheckUnsigned(
        "mixed.glyph_count",
        static_cast<unsigned>(mixed.glyph_indices.size()),
        static_cast<unsigned>(expected_glyphs));
    if (mixed.glyph_indices.size() == expected_glyphs) {
        const std::size_t offset =
            mixed.glyph_indices.size() - arabic_shaped.glyph_indices.size();
        bool suffix_ok = true;
        for (std::size_t i = 0; i < arabic_shaped.glyph_indices.size(); ++i) {
            suffix_ok &= mixed.glyph_indices[offset + i] ==
                         arabic_shaped.glyph_indices[i];
            const float delta = mixed.glyph_advances[offset + i] -
                                arabic_shaped.glyph_advances[i];
            suffix_ok &= delta >= -0.01f && delta <= 0.01f;
        }
        ok &= CheckBool("mixed.arabic_suffix", suffix_ok, true);
    }
    return ok;
}

}  // namespace

int main() {
    const bool formula_ok = CheckFormula();
    const bool real_ok = CheckRealChain();
    const bool missing_ok = CheckMissingMetricCases();
    const bool styles_ok = CheckStyles();
    const bool cache_ok = CheckGlyphCache();
    const bool ignorable_ok = CheckDefaultIgnorableClusters();
    const bool mixed_ok = CheckMixedScriptClusters();
    const bool ok = formula_ok && real_ok && missing_ok && styles_ok && cache_ok &&
                    ignorable_ok && mixed_ok;

    std::printf(
        "text_chain formula=%d real=%d missing=%d styles=%d cache=%d ignorable=%d mixed=%d exit=%d\n",
        formula_ok ? 1 : 0,
        real_ok ? 1 : 0,
        missing_ok ? 1 : 0,
        styles_ok ? 1 : 0,
        cache_ok ? 1 : 0,
        ignorable_ok ? 1 : 0,
        mixed_ok ? 1 : 0,
        ok ? 0 : 1);
    return ok ? 0 : 1;
}
