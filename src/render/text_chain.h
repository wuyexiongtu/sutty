#pragma once

#include <windows.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <list>
#include <string>
#include <unordered_map>
#include <vector>

namespace sutty::render {

// P1-04d-1 owns the menu font-size entry and runtime rebuild; P3-05 owns
// shortcuts, wheel, high contrast and persistence.
inline constexpr float kDefaultFontSizePoints = 12.0f;
inline constexpr float kMinFontSizePoints = 8.0f;
inline constexpr float kMaxFontSizePoints = 32.0f;
inline constexpr float kFontSizeStepPoints = 1.0f;
inline constexpr std::size_t kGlyphCacheCapacity = 8192;

struct GlyphCacheStats {
    std::size_t size = 0;
    std::size_t capacity = 0;
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t evictions = 0;
};

struct FontMetrics {
    unsigned cell_width = 0;   // physical pixels (D2D target is fixed at 96 DPI)
    unsigned cell_height = 0;  // physical pixels
    int baseline = 0;          // pixels from the cell top
    // P1-04c-1: decoration offsets are screen-space pixels from the baseline.
    // Underline is positive (below); strikethrough is negative (above).
    int underline_offset = 0;
    unsigned underline_thickness = 1;
    int strikethrough_offset = 0;
    unsigned strikethrough_thickness = 1;
    float em_px = 0.0f;
    bool valid = false;
};

struct FontFamilyStatus {
    std::wstring family;
    bool installed = false;
};

struct FontChainStatus {
    bool ready = false;
    bool metric_font_ready = false;
    std::wstring metric_family;
    std::vector<FontFamilyStatus> families;
    HRESULT error = S_OK;
};

struct GlyphStyle {
    bool bold = false;
    bool italic = false;
};

struct GlyphMatch {
    Microsoft::WRL::ComPtr<IDWriteFontFace> face;
    UINT16 glyph_index = 0;
    std::wstring family;
    // P1-04c-4: exact Bold/Italic face was unavailable; the normal face is
    // reused. Italic fallback deliberately stays upright (no shear).
    bool synthetic_bold = false;
    bool italic_fallback = false;

    bool found() const noexcept {
        return face.Get() != nullptr && glyph_index != 0;
    }
};

// P1-04b-4 cluster shaping output. The advances/offsets are in DIPs at the
// requested em size; TextRunBuilder rescales the horizontal advance to the
// terminal cell grid before handing them to DrawGlyphRun.
struct ShapedCluster {
    Microsoft::WRL::ComPtr<IDWriteFontFace> face;
    std::vector<UINT16> glyph_indices;
    std::vector<float> glyph_advances;
    std::vector<DWRITE_GLYPH_OFFSET> glyph_offsets;
    bool shaped = false;
    bool synthetic_bold = false;
    bool italic_fallback = false;
};

// DirectWrite 1.0 font chain and cell metrics. P1-04a owns the factory,
// system font collection, family resolution and metric formula; P1-04b owns
// the per-family face cache and the bounded codepoint -> glyph cache. The first
// installed monospace family in the supplied chain (Consolas -> Courier New by
// default) is the metric source; a proportional CJK fallback is never used as
// the metric source.
class TextChain {
public:
    TextChain() noexcept;
    ~TextChain();

    TextChain(const TextChain&) = delete;
    TextChain& operator=(const TextChain&) = delete;

    bool Initialize() noexcept;
    // Test seam for missing-font cases and the future user-font override.
    bool Initialize(const std::vector<std::wstring>& families) noexcept;
    void Shutdown() noexcept;

    bool ready() const noexcept;
    const FontChainStatus& status() const noexcept;

    // point_size is in points; dpi_y is the system DPI. The D2D target is
    // created at 96 DPI, so em_px is also the D2D font size in target units.
    bool ComputeMetrics(float point_size, unsigned dpi_y, FontMetrics* out) const noexcept;

    // Mutates the bounded glyph cache. A missing codepoint is cached as a
    // negative entry so repeated tofu cells do not rescan every family.
    bool ResolveGlyph(UINT32 codepoint, GlyphStyle style, GlyphMatch* out) noexcept;
    bool ResolveGlyph(UINT32 codepoint, GlyphMatch* out) noexcept {
        return ResolveGlyph(codepoint, GlyphStyle{}, out);
    }
    // P1-04b-4: shape one terminal cell cluster (base + combining marks /
    // variation selectors / surrogate pair) with the first chain face that
    // supports the whole cluster. P1-04c-4 prefers the exact face for the
    // requested Bold/Italic style and falls back to the normal face.
    bool ShapeCluster(
        const std::wstring& cluster,
        float font_em_size,
        GlyphStyle style,
        ShapedCluster* out) noexcept;
    bool ShapeCluster(
        const std::wstring& cluster,
        float font_em_size,
        ShapedCluster* out) noexcept {
        return ShapeCluster(cluster, font_em_size, GlyphStyle{}, out);
    }
    bool IsMonospaceFamily(const std::wstring& family) const noexcept;

    GlyphCacheStats glyph_cache_stats() const noexcept;
    // DPI/font-size/chain changes call this; target loss does not, because
    // glyph indices and faces are device-independent.
    void ClearGlyphCache() noexcept;

#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
    // Small-capacity seam for LRU/eviction tests; production stays at 8192.
    void SetGlyphCacheCapacityForTesting(std::size_t capacity) noexcept;
    // SUT-27: observable LRU size so the cache-failure test can prove the
    // insertion path did not leave an orphan node behind.
    std::size_t glyph_lru_size_for_testing() const noexcept {
        return glyph_lru_.size();
    }
    // SUT-32: lower the per-cluster shaping capacity once so tests can force
    // DWrite's real ERROR_INSUFFICIENT_BUFFER path. Zero restores the estimate.
    void SetShapeClusterGlyphCapacityForTesting(UINT32 capacity) noexcept;
    // SUT-27: throw once at the named allocation site so tests can prove the
    // public noexcept boundary returns false instead of terminating.
    enum class AllocationFaultPoint {
        kInitializeDefaultFamilies,
        kInitializeStatus,
        kBuildFamilyFaces,
        kResolveMetricFamily,
        kResolveGlyphCache,
        kResolveGlyphCachedFamily,
        kResolveClusterCodepoints,
        kShapeClusterBuffers,
    };
    enum class AllocationFaultKind {
        kBadAlloc,
        kLengthError,
    };
    void FailNextAllocationForTesting(
        AllocationFaultPoint point,
        AllocationFaultKind kind = AllocationFaultKind::kBadAlloc) noexcept;
#endif

    // Pure formula helper, exposed for deterministic unit tests. design units
    // are normalized by designUnitsPerEm before rounding to physical pixels.
    static FontMetrics ComputeMetricsFromDesign(
        const DWRITE_FONT_METRICS& font_metrics,
        const DWRITE_GLYPH_METRICS& glyph_metrics,
        float em_px) noexcept;

    static std::vector<std::wstring> DefaultFamilies();

private:
    struct FaceEntry {
        std::wstring family;
        Microsoft::WRL::ComPtr<IDWriteFontFace> normal;
        Microsoft::WRL::ComPtr<IDWriteFontFace> bold;
        Microsoft::WRL::ComPtr<IDWriteFontFace> italic;
        Microsoft::WRL::ComPtr<IDWriteFontFace> bold_italic;

        IDWriteFontFace* FaceForVariant(std::uint8_t variant) const noexcept {
            switch (variant) {
                case 0:
                    return normal.Get();
                case 1:
                    return bold.Get();
                case 2:
                    return italic.Get();
                case 3:
                    return bold_italic.Get();
                default:
                    return nullptr;
            }
        }
    };

    using GlyphLru = std::list<std::uint64_t>;
    struct GlyphCacheEntry {
        std::size_t face_index = 0;
        std::uint8_t face_variant = 0;
        UINT16 glyph_index = 0;
        bool found = false;
        bool synthetic_bold = false;
        bool italic_fallback = false;
        GlyphLru::iterator lru;
    };

    bool FindFamily(
        const std::wstring& family,
        Microsoft::WRL::ComPtr<IDWriteFontFamily>* out) const noexcept;
    bool CreateFaceForFamily(
        const std::wstring& family,
        Microsoft::WRL::ComPtr<IDWriteFontFace>* out) const noexcept;
    bool CreateExactFaceForStyle(
        const std::wstring& family,
        DWRITE_FONT_WEIGHT weight,
        DWRITE_FONT_STYLE style,
        Microsoft::WRL::ComPtr<IDWriteFontFace>* out) const noexcept;
    bool ResolveMetricFace();
    bool BuildFamilyFaces();
    bool ResolveClusterFace(
        const std::wstring& cluster,
        GlyphStyle style,
        Microsoft::WRL::ComPtr<IDWriteFontFace>* out,
        bool* synthetic_bold,
        bool* italic_fallback);
    void StoreGlyphInCache(
        std::uint64_t key,
        std::size_t face_index,
        std::uint8_t face_variant,
        UINT16 glyph_index,
        bool found,
        bool synthetic_bold,
        bool italic_fallback);
    void EvictGlyphCacheIfNeeded() noexcept;
    static bool IsMonospaceFace(IDWriteFontFace* face) noexcept;

    Microsoft::WRL::ComPtr<IDWriteFactory> factory_;
    Microsoft::WRL::ComPtr<IDWriteTextAnalyzer> analyzer_;
    Microsoft::WRL::ComPtr<IDWriteFontCollection> collection_;
    Microsoft::WRL::ComPtr<IDWriteFontFace> metric_face_;
    std::vector<FaceEntry> family_faces_;
    std::unordered_map<std::uint64_t, GlyphCacheEntry> glyph_cache_;
    GlyphLru glyph_lru_;
    GlyphCacheStats cache_stats_;
    std::size_t glyph_cache_capacity_ = kGlyphCacheCapacity;
    // Kept outside the test-hook guard: test translation units and sutty_render
    // must agree on TextChain's layout even when only one side defines the hook.
    UINT32 shape_glyph_capacity_for_testing_ = 0;
    FontChainStatus status_;
};

}  // namespace sutty::render
