#include "text_chain.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <new>
#include <stdexcept>
#include <utility>

namespace sutty::render {
namespace {

constexpr UINT32 kMetricCodepoint = L'M';
constexpr wchar_t kClusterLocale[] = L"en-us";
// SUT-32: DWrite's 3/2 estimate is not guaranteed. Cap retries so a malformed
// font cannot turn one terminal cell into an unbounded allocation.
constexpr UINT32 kMaxShapedGlyphsPerCluster = 32768;

#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
struct TextChainAllocationFaultState {
    TextChain::AllocationFaultPoint point =
        TextChain::AllocationFaultPoint::kInitializeStatus;
    TextChain::AllocationFaultKind kind =
        TextChain::AllocationFaultKind::kBadAlloc;
    bool armed = false;
};

TextChainAllocationFaultState g_text_chain_allocation_fault;

void ThrowIfTextChainAllocationFault(TextChain::AllocationFaultPoint point) {
    TextChainAllocationFaultState& fault = g_text_chain_allocation_fault;
    if (!fault.armed || fault.point != point) {
        return;
    }
    fault.armed = false;
    if (fault.kind == TextChain::AllocationFaultKind::kLengthError) {
        throw std::length_error("injected TextChain allocation failure");
    }
    throw std::bad_alloc();
}
#endif

bool DecodeCodepoint(
    const std::wstring& text,
    std::size_t offset,
    UINT32* codepoint,
    std::size_t* length) noexcept {
    if (codepoint == nullptr || length == nullptr || offset >= text.size()) {
        return false;
    }

    const wchar_t first = text[offset];
    if (first >= 0xD800 && first <= 0xDBFF && offset + 1 < text.size()) {
        const wchar_t second = text[offset + 1];
        if (second >= 0xDC00 && second <= 0xDFFF) {
            *codepoint = 0x10000 +
                         ((static_cast<UINT32>(first) - 0xD800) << 10) +
                         (static_cast<UINT32>(second) - 0xDC00);
            *length = 2;
            return true;
        }
    }

    *codepoint = static_cast<UINT32>(first);
    *length = 1;
    return true;
}

// AUD-37: default-ignorable codepoints (variation selectors, ZWJ, bidi
// controls, ...) are consumed by GSUB or dropped by shaping; they need no
// standalone cmap glyph in the face.
bool IsDefaultIgnorable(UINT32 codepoint) noexcept {
    return codepoint == 0x00AD || codepoint == 0x034F || codepoint == 0x061C ||
           (codepoint >= 0x115F && codepoint <= 0x1160) ||
           (codepoint >= 0x17B4 && codepoint <= 0x17B5) ||
           (codepoint >= 0x180B && codepoint <= 0x180F) ||
           (codepoint >= 0x200B && codepoint <= 0x200F) ||
           (codepoint >= 0x202A && codepoint <= 0x202E) ||
           (codepoint >= 0x2060 && codepoint <= 0x206F) ||
           codepoint == 0x3164 ||
           (codepoint >= 0xFE00 && codepoint <= 0xFE0F) ||
           codepoint == 0xFEFF || codepoint == 0xFFA0 ||
           (codepoint >= 0xFFF0 && codepoint <= 0xFFF8) ||
           (codepoint >= 0xE0000 && codepoint <= 0xE0FFF);
}

struct StyleFaceCandidate {
    std::uint8_t variant = 0;
    bool synthetic_bold = false;
    bool italic_fallback = false;
};

// P1-04c-4 candidate priority: exact bold/italic faces first, then a normal
// face with the missing attribute synthesized. Italic fallback stays upright.
std::size_t BuildStyleCandidates(
    GlyphStyle style,
    StyleFaceCandidate candidates[4]) noexcept {
    std::size_t count = 0;
    if (!style.bold && !style.italic) {
        candidates[count++] = StyleFaceCandidate{0, false, false};
        return count;
    }
    if (style.bold && !style.italic) {
        candidates[count++] = StyleFaceCandidate{1, false, false};
        candidates[count++] = StyleFaceCandidate{0, true, false};
        return count;
    }
    if (!style.bold && style.italic) {
        candidates[count++] = StyleFaceCandidate{2, false, false};
        candidates[count++] = StyleFaceCandidate{0, false, true};
        return count;
    }

    candidates[count++] = StyleFaceCandidate{3, false, false};
    candidates[count++] = StyleFaceCandidate{1, false, true};
    candidates[count++] = StyleFaceCandidate{2, true, false};
    candidates[count++] = StyleFaceCandidate{0, true, true};
    return count;
}

std::uint64_t GlyphCacheKey(UINT32 codepoint, GlyphStyle style) noexcept {
    const std::uint64_t style_mask =
        (style.bold ? 1u : 0u) | (style.italic ? 2u : 0u);
    return (style_mask << 32) | static_cast<std::uint64_t>(codepoint);
}

// Minimal source/sink pair for IDWriteTextAnalyzer::AnalyzeScript. The
// analyzer only needs the cluster text and a single LTR script span; number
// substitution and typographic features stay disabled for terminal text.
class ClusterAnalysisSource final : public IDWriteTextAnalysisSource {
public:
    ClusterAnalysisSource(const wchar_t* text, UINT32 length) noexcept
        : text_(text), length_(length) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (object == nullptr) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteTextAnalysisSource)) {
            *object = static_cast<IDWriteTextAnalysisSource*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return InterlockedIncrement(&ref_count_);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        // The analysis source/sink are stack-scoped for one ShapeCluster call.
        // DWrite does not own them; keep the object alive until the call ends.
        return InterlockedDecrement(&ref_count_);
    }

    HRESULT STDMETHODCALLTYPE GetTextAtPosition(
        UINT32 text_position,
        const WCHAR** text_string,
        UINT32* text_length) override {
        if (text_string == nullptr || text_length == nullptr) {
            return E_POINTER;
        }
        if (text_position >= length_) {
            *text_string = nullptr;
            *text_length = 0;
            return S_OK;
        }
        *text_string = text_ + text_position;
        *text_length = length_ - text_position;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetTextBeforePosition(
        UINT32 text_position,
        const WCHAR** text_string,
        UINT32* text_length) override {
        if (text_string == nullptr || text_length == nullptr) {
            return E_POINTER;
        }
        if (text_position == 0 || text_position > length_) {
            *text_string = nullptr;
            *text_length = 0;
            return S_OK;
        }
        *text_string = text_;
        *text_length = text_position;
        return S_OK;
    }

    DWRITE_READING_DIRECTION STDMETHODCALLTYPE GetParagraphReadingDirection() override {
        // AUD-67: BiDi reordering is not implemented; RTL text is shaped in
        // LTR order (documented in README 边界).
        return DWRITE_READING_DIRECTION_LEFT_TO_RIGHT;
    }

    HRESULT STDMETHODCALLTYPE GetLocaleName(
        UINT32 text_position,
        UINT32* text_length,
        const WCHAR** locale_name) override {
        if (text_length == nullptr || locale_name == nullptr) {
            return E_POINTER;
        }
        if (text_position >= length_) {
            *text_length = 0;
            *locale_name = nullptr;
            return S_OK;
        }
        *text_length = length_ - text_position;
        *locale_name = kClusterLocale;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetNumberSubstitution(
        UINT32 text_position,
        UINT32* text_length,
        IDWriteNumberSubstitution** number_substitution) override {
        if (text_length == nullptr || number_substitution == nullptr) {
            return E_POINTER;
        }
        if (text_position >= length_) {
            *text_length = 0;
        } else {
            *text_length = length_ - text_position;
        }
        *number_substitution = nullptr;
        return S_OK;
    }

    // Stack-scoped for one ShapeCluster call. DWrite does not take ownership;
    // Release() only maintains the COM refcount and never deletes the object.
    ~ClusterAnalysisSource() = default;

private:
    ULONG ref_count_ = 1;
    const wchar_t* text_ = nullptr;
    UINT32 length_ = 0;
};

class ClusterAnalysisSink final : public IDWriteTextAnalysisSink {
public:
    struct ScriptSegment {
        UINT32 position = 0;
        UINT32 length = 0;
        DWRITE_SCRIPT_ANALYSIS analysis{};
    };

    explicit ClusterAnalysisSink(UINT32 max_segments) {
        segments_.reserve(max_segments);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (object == nullptr) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteTextAnalysisSink)) {
            *object = static_cast<IDWriteTextAnalysisSink*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return InterlockedIncrement(&ref_count_);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        // The analysis source/sink are stack-scoped for one ShapeCluster call.
        // DWrite does not own them; keep the object alive until the call ends.
        return InterlockedDecrement(&ref_count_);
    }

    HRESULT STDMETHODCALLTYPE SetScriptAnalysis(
        UINT32 text_position,
        UINT32 text_length,
        const DWRITE_SCRIPT_ANALYSIS* script_analysis) override {
        if (script_analysis == nullptr || text_length == 0) {
            return S_OK;
        }
        if (!has_script_) {
            script_analysis_ = *script_analysis;
            has_script_ = true;
        }
        // AUD-66: keep every script run so mixed-script clusters can be shaped
        // per segment instead of forcing the whole cluster through the first
        // script. The sink is called from COM; never let an allocation escape.
        try {
            segments_.push_back(
                ScriptSegment{text_position, text_length, *script_analysis});
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetLineBreakpoints(
        UINT32 text_position,
        UINT32 text_length,
        const DWRITE_LINE_BREAKPOINT* line_breakpoints) override {
        (void)text_position;
        (void)text_length;
        (void)line_breakpoints;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetBidiLevel(
        UINT32 text_position,
        UINT32 text_length,
        UINT8 explicit_level,
        UINT8 resolved_level) override {
        (void)text_position;
        (void)text_length;
        (void)explicit_level;
        (void)resolved_level;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetNumberSubstitution(
        UINT32 text_position,
        UINT32 text_length,
        IDWriteNumberSubstitution* number_substitution) override {
        (void)text_position;
        (void)text_length;
        (void)number_substitution;
        return S_OK;
    }

    bool has_script() const noexcept { return has_script_; }
    const DWRITE_SCRIPT_ANALYSIS& script_analysis() const noexcept {
        return script_analysis_;
    }
    const std::vector<ScriptSegment>& segments() const noexcept {
        return segments_;
    }

    // Stack-scoped for one ShapeCluster call. DWrite does not take ownership;
    // Release() only maintains the COM refcount and never deletes the object.
    ~ClusterAnalysisSink() = default;

private:
    ULONG ref_count_ = 1;
    bool has_script_ = false;
    DWRITE_SCRIPT_ANALYSIS script_analysis_{};
    std::vector<ScriptSegment> segments_;
};

}  // namespace

TextChain::TextChain() noexcept = default;

TextChain::~TextChain() {
    Shutdown();
}

std::vector<std::wstring> TextChain::DefaultFamilies() {
    return {
        L"Consolas",
        L"Courier New",
        L"Microsoft YaHei",
        L"SimSun",
        L"Malgun Gothic",
        L"MS Gothic",
        L"Segoe UI Symbol",
    };
}

bool TextChain::Initialize() noexcept {
    try {
#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
        ThrowIfTextChainAllocationFault(
            AllocationFaultPoint::kInitializeDefaultFamilies);
#endif
        return Initialize(DefaultFamilies());
    } catch (const std::bad_alloc&) {
        Shutdown();
        status_.error = E_OUTOFMEMORY;
        return false;
    } catch (const std::length_error&) {
        Shutdown();
        status_.error = E_OUTOFMEMORY;
        return false;
    }
}

bool TextChain::Initialize(const std::vector<std::wstring>& families) noexcept {
    try {
#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
        ThrowIfTextChainAllocationFault(AllocationFaultPoint::kInitializeStatus);
#endif
        // Copy before Shutdown: callers may pass status().families, which Shutdown
        // resets. Keeping the input alive also makes the test seam safe.
        const std::vector<std::wstring> requested_families = families;
        Shutdown();

        status_.families.reserve(requested_families.size());
        for (const std::wstring& family : requested_families) {
            status_.families.push_back(FontFamilyStatus{family, false});
        }
        if (requested_families.empty()) {
            status_.error = E_INVALIDARG;
            return false;
        }

        Microsoft::WRL::ComPtr<IDWriteFactory> factory;
        HRESULT hr = DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(factory.GetAddressOf()));
        if (FAILED(hr) || factory.Get() == nullptr) {
            status_.error = FAILED(hr) ? hr : E_FAIL;
            return false;
        }

        Microsoft::WRL::ComPtr<IDWriteFontCollection> collection;
        hr = factory->GetSystemFontCollection(collection.GetAddressOf(), FALSE);
        if (FAILED(hr) || collection.Get() == nullptr) {
            status_.error = FAILED(hr) ? hr : E_FAIL;
            return false;
        }

        Microsoft::WRL::ComPtr<IDWriteTextAnalyzer> analyzer;
        hr = factory->CreateTextAnalyzer(analyzer.GetAddressOf());
        if (FAILED(hr) || analyzer.Get() == nullptr) {
            status_.error = FAILED(hr) ? hr : E_FAIL;
            return false;
        }

        factory_ = std::move(factory);
        analyzer_ = std::move(analyzer);
        collection_ = std::move(collection);

        for (FontFamilyStatus& entry : status_.families) {
            Microsoft::WRL::ComPtr<IDWriteFontFamily> family;
            entry.installed = FindFamily(entry.family, &family);
        }

        if (!BuildFamilyFaces() || !ResolveMetricFace()) {
            status_.error = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
            return false;
        }

        status_.ready = true;
        status_.error = S_OK;
        return true;
    } catch (const std::bad_alloc&) {
        Shutdown();
        status_.error = E_OUTOFMEMORY;
        return false;
    } catch (const std::length_error&) {
        Shutdown();
        status_.error = E_OUTOFMEMORY;
        return false;
    }
}

void TextChain::Shutdown() noexcept {
    ClearGlyphCache();
    glyph_cache_capacity_ = kGlyphCacheCapacity;
    family_faces_.clear();
    metric_face_.Reset();
    collection_.Reset();
    analyzer_.Reset();
    factory_.Reset();
    status_ = FontChainStatus{};
}

bool TextChain::ready() const noexcept {
    return status_.ready;
}

const FontChainStatus& TextChain::status() const noexcept {
    return status_;
}

bool TextChain::FindFamily(
    const std::wstring& family,
    Microsoft::WRL::ComPtr<IDWriteFontFamily>* out) const noexcept {
    if (out == nullptr || collection_.Get() == nullptr || family.empty()) {
        return false;
    }

    UINT32 index = 0;
    BOOL exists = FALSE;
    const HRESULT hr = collection_->FindFamilyName(family.c_str(), &index, &exists);
    if (FAILED(hr) || exists == FALSE) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDWriteFontFamily> found;
    if (FAILED(collection_->GetFontFamily(index, found.GetAddressOf())) ||
        found.Get() == nullptr) {
        return false;
    }

    *out = std::move(found);
    return true;
}

bool TextChain::CreateFaceForFamily(
    const std::wstring& family,
    Microsoft::WRL::ComPtr<IDWriteFontFace>* out) const noexcept {
    if (out == nullptr) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDWriteFontFamily> font_family;
    if (!FindFamily(family, &font_family)) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDWriteFont> font;
    const HRESULT hr = font_family->GetFirstMatchingFont(
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        font.GetAddressOf());
    if (FAILED(hr) || font.Get() == nullptr) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDWriteFontFace> face;
    if (FAILED(font->CreateFontFace(face.GetAddressOf())) || face.Get() == nullptr) {
        return false;
    }

    *out = std::move(face);
    return true;
}

bool TextChain::CreateExactFaceForStyle(
    const std::wstring& family,
    DWRITE_FONT_WEIGHT weight,
    DWRITE_FONT_STYLE style,
    Microsoft::WRL::ComPtr<IDWriteFontFace>* out) const noexcept {
    if (out == nullptr) {
        return false;
    }
    out->Reset();

    Microsoft::WRL::ComPtr<IDWriteFontFamily> font_family;
    if (!FindFamily(family, &font_family)) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDWriteFont> font;
    const HRESULT hr = font_family->GetFirstMatchingFont(
        weight,
        DWRITE_FONT_STRETCH_NORMAL,
        style,
        font.GetAddressOf());
    if (FAILED(hr) || font.Get() == nullptr) {
        return false;
    }
    // GetFirstMatchingFont returns the nearest face, not necessarily an exact
    // one. A regular-only family may come back with a simulated bold/italic
    // face; that would bypass our explicit +1 DIP / upright fallback policy.
    if (font->GetWeight() != weight || font->GetStretch() != DWRITE_FONT_STRETCH_NORMAL ||
        font->GetStyle() != style ||
        font->GetSimulations() != DWRITE_FONT_SIMULATIONS_NONE) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDWriteFontFace> face;
    if (FAILED(font->CreateFontFace(face.GetAddressOf())) || face.Get() == nullptr) {
        return false;
    }
    *out = std::move(face);
    return true;
}

bool TextChain::IsMonospaceFace(IDWriteFontFace* face) noexcept {
    if (face == nullptr) {
        return false;
    }

    const UINT32 samples[] = {L'i', L'm', L'W', L'0', L'M'};
    UINT32 expected_advance = 0;
    for (size_t i = 0; i < std::size(samples); ++i) {
        UINT16 glyph = 0;
        if (FAILED(face->GetGlyphIndices(&samples[i], 1, &glyph)) || glyph == 0) {
            return false;
        }

        DWRITE_GLYPH_METRICS metrics{};
        if (FAILED(face->GetDesignGlyphMetrics(&glyph, 1, &metrics, FALSE))) {
            return false;
        }

        if (i == 0) {
            expected_advance = metrics.advanceWidth;
        } else if (metrics.advanceWidth != expected_advance) {
            return false;
        }
    }

    return true;
}

bool TextChain::BuildFamilyFaces() {
#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
    ThrowIfTextChainAllocationFault(AllocationFaultPoint::kBuildFamilyFaces);
#endif
    family_faces_.clear();
    family_faces_.reserve(status_.families.size());
    for (const FontFamilyStatus& entry : status_.families) {
        if (!entry.installed) {
            continue;
        }
        Microsoft::WRL::ComPtr<IDWriteFontFace> normal;
        if (!CreateFaceForFamily(entry.family, &normal)) {
            continue;
        }

        FaceEntry face_entry;
        face_entry.family = entry.family;
        face_entry.normal = std::move(normal);
        CreateExactFaceForStyle(
            entry.family,
            DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            &face_entry.bold);
        CreateExactFaceForStyle(
            entry.family,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_ITALIC,
            &face_entry.italic);
        CreateExactFaceForStyle(
            entry.family,
            DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_ITALIC,
            &face_entry.bold_italic);
        family_faces_.push_back(std::move(face_entry));
    }
    return !family_faces_.empty();
}

bool TextChain::ResolveMetricFace() {
#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
    ThrowIfTextChainAllocationFault(AllocationFaultPoint::kResolveMetricFamily);
#endif
    metric_face_.Reset();
    status_.metric_font_ready = false;
    status_.metric_family.clear();

    // Only the metric candidates (the first two entries: Consolas and Courier
    // New) may define the cell. A proportional CJK fallback must never become
    // the grid metric source.
    const size_t candidate_count = std::min<size_t>(2, status_.families.size());
    for (size_t i = 0; i < candidate_count; ++i) {
        const FontFamilyStatus& entry = status_.families[i];
        if (!entry.installed) {
            continue;
        }

        for (const FaceEntry& family_face : family_faces_) {
            if (family_face.family != entry.family ||
                !IsMonospaceFace(family_face.normal.Get())) {
                continue;
            }

            metric_face_ = family_face.normal;
            status_.metric_font_ready = true;
            status_.metric_family = entry.family;
            return true;
        }
    }

    return false;
}

FontMetrics TextChain::ComputeMetricsFromDesign(
    const DWRITE_FONT_METRICS& font_metrics,
    const DWRITE_GLYPH_METRICS& glyph_metrics,
    float em_px) noexcept {
    FontMetrics result;
    if (font_metrics.designUnitsPerEm == 0 || em_px <= 0.0f) {
        return result;
    }

    const double em = static_cast<double>(font_metrics.designUnitsPerEm);
    const double scale = static_cast<double>(em_px) / em;
    const double width =
        static_cast<double>(glyph_metrics.advanceWidth) * em_px / em;
    const double height =
        (static_cast<double>(font_metrics.ascent) +
         static_cast<double>(font_metrics.descent) +
         static_cast<double>(font_metrics.lineGap)) *
        em_px / em;
    const double baseline = static_cast<double>(font_metrics.ascent) * em_px / em;

    result.cell_width = static_cast<unsigned>(
        std::max<long>(1, std::lround(width)));
    result.cell_height = static_cast<unsigned>(
        std::max<long>(1, std::lround(height)));
    const long baseline_px = std::lround(baseline);
    result.baseline = static_cast<int>(
        std::clamp<long>(baseline_px, 0, static_cast<long>(result.cell_height) - 1));
    // DWRITE_FONT_METRICS uses y-up design units: underlinePosition is usually
    // negative (below baseline), strikethroughPosition usually positive (above).
    // Convert both to screen-space offsets from the baseline.
    result.underline_offset = static_cast<int>(
        std::lround(-static_cast<double>(font_metrics.underlinePosition) * scale));
    result.underline_thickness = static_cast<unsigned>(std::max<long>(
        1, std::lround(static_cast<double>(font_metrics.underlineThickness) * scale)));
    result.strikethrough_offset = static_cast<int>(
        std::lround(-static_cast<double>(font_metrics.strikethroughPosition) * scale));
    result.strikethrough_thickness = static_cast<unsigned>(std::max<long>(
        1,
        std::lround(
            static_cast<double>(font_metrics.strikethroughThickness) * scale)));
    result.em_px = em_px;
    result.valid = true;
    return result;
}

bool TextChain::ComputeMetrics(
    float point_size,
    unsigned dpi_y,
    FontMetrics* out) const noexcept {
    if (out == nullptr || !status_.ready || metric_face_.Get() == nullptr ||
        point_size <= 0.0f || dpi_y == 0) {
        return false;
    }

    DWRITE_FONT_METRICS font_metrics{};
    metric_face_->GetMetrics(&font_metrics);

    UINT16 glyph = 0;
    if (FAILED(metric_face_->GetGlyphIndices(&kMetricCodepoint, 1, &glyph)) ||
        glyph == 0) {
        return false;
    }

    DWRITE_GLYPH_METRICS glyph_metrics{};
    if (FAILED(metric_face_->GetDesignGlyphMetrics(&glyph, 1, &glyph_metrics, FALSE))) {
        return false;
    }

    const float em_px = point_size * static_cast<float>(dpi_y) / 72.0f;
    *out = ComputeMetricsFromDesign(font_metrics, glyph_metrics, em_px);
    return out->valid;
}

bool TextChain::IsMonospaceFamily(const std::wstring& family) const noexcept {
    for (const FaceEntry& entry : family_faces_) {
        if (entry.family == family) {
            return IsMonospaceFace(entry.normal.Get());
        }
    }

    Microsoft::WRL::ComPtr<IDWriteFontFace> face;
    if (!CreateFaceForFamily(family, &face)) {
        return false;
    }
    return IsMonospaceFace(face.Get());
}

bool TextChain::ResolveClusterFace(
    const std::wstring& cluster,
    GlyphStyle style,
    Microsoft::WRL::ComPtr<IDWriteFontFace>* out,
    bool* synthetic_bold,
    bool* italic_fallback) {
    if (out == nullptr || synthetic_bold == nullptr || italic_fallback == nullptr ||
        cluster.empty() || !status_.ready) {
        return false;
    }
#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
    ThrowIfTextChainAllocationFault(AllocationFaultPoint::kResolveClusterCodepoints);
#endif
    out->Reset();
    *synthetic_bold = false;
    *italic_fallback = false;

    std::vector<UINT32> codepoints;
    for (std::size_t offset = 0; offset < cluster.size();) {
        UINT32 codepoint = 0;
        std::size_t length = 0;
        if (!DecodeCodepoint(cluster, offset, &codepoint, &length)) {
            return false;
        }
        codepoints.push_back(codepoint);
        offset += length;
    }
    if (codepoints.empty()) {
        return false;
    }

    // A single codepoint (including an astral surrogate pair) uses the same
    // per-codepoint cache as the b2 path.
    if (codepoints.size() == 1) {
        GlyphMatch match;
        if (!ResolveGlyph(codepoints[0], style, &match)) {
            return false;
        }
        *out = match.face;
        *synthetic_bold = match.synthetic_bold;
        *italic_fallback = match.italic_fallback;
        return true;
    }

    // A cluster must stay on one face. Default ignorables (variation
    // selectors, ZWJ, bidi controls, ...) do not need a glyph; every other
    // codepoint (including combining marks) must be present before that face
    // can shape the cluster.
    StyleFaceCandidate candidates[4];
    const std::size_t candidate_count = BuildStyleCandidates(style, candidates);
    for (const FaceEntry& family_face : family_faces_) {
        for (std::size_t candidate_index = 0; candidate_index < candidate_count;
             ++candidate_index) {
            const StyleFaceCandidate& candidate = candidates[candidate_index];
            IDWriteFontFace* face = family_face.FaceForVariant(candidate.variant);
            if (face == nullptr) {
                continue;
            }

            bool supported = true;
            for (UINT32 codepoint : codepoints) {
                if (IsDefaultIgnorable(codepoint)) {
                    continue;
                }
                UINT16 glyph = 0;
                if (FAILED(face->GetGlyphIndices(&codepoint, 1, &glyph)) ||
                    glyph == 0) {
                    supported = false;
                    break;
                }
            }
            if (supported) {
                *out = face;
                *synthetic_bold = candidate.synthetic_bold;
                *italic_fallback = candidate.italic_fallback;
                return true;
            }
        }
    }

    return false;
}

bool TextChain::ShapeCluster(
    const std::wstring& cluster,
    float font_em_size,
    GlyphStyle style,
    ShapedCluster* out) noexcept {
    if (out == nullptr || cluster.empty() || font_em_size <= 0.0f ||
        !status_.ready || analyzer_.Get() == nullptr) {
        return false;
    }
    *out = ShapedCluster{};

    const std::size_t cluster_length = cluster.size();
    // A terminal cell cluster is tiny. The bound keeps the shaping buffers and
    // the 3/2 buffer estimate away from UINT32 overflow on malformed input.
    if (cluster_length == 0 || cluster_length > 4096) {
        return false;
    }

    try {
        Microsoft::WRL::ComPtr<IDWriteFontFace> face;
        bool synthetic_bold = false;
        bool italic_fallback = false;
        if (!ResolveClusterFace(
                cluster,
                style,
                &face,
                &synthetic_bold,
                &italic_fallback) ||
            face.Get() == nullptr) {
            return false;
        }

        const UINT32 text_length = static_cast<UINT32>(cluster_length);
        ClusterAnalysisSource analysis_source(cluster.c_str(), text_length);
        ClusterAnalysisSink analysis_sink(text_length);
        const HRESULT analyze_hr =
            analyzer_->AnalyzeScript(&analysis_source, 0, text_length, &analysis_sink);

        DWRITE_SCRIPT_ANALYSIS default_script{};
        default_script.shapes = DWRITE_SCRIPT_SHAPES_DEFAULT;
        if (SUCCEEDED(analyze_hr) && analysis_sink.has_script()) {
            default_script = analysis_sink.script_analysis();
        }

        // AUD-66: shape each script run with its own script analysis. Fall
        // back to the whole cluster with the first (or default) script if the
        // analyzer did not return a contiguous partition.
        struct ShapeSegment {
            UINT32 position;
            UINT32 length;
            DWRITE_SCRIPT_ANALYSIS analysis;
        };
        std::vector<ShapeSegment> segments;
        bool segments_valid =
            SUCCEEDED(analyze_hr) && !analysis_sink.segments().empty();
        if (segments_valid) {
            UINT32 next_position = 0;
            for (const ClusterAnalysisSink::ScriptSegment& source_segment :
                 analysis_sink.segments()) {
                if (source_segment.position != next_position ||
                    source_segment.length == 0 ||
                    source_segment.length > text_length - next_position) {
                    segments_valid = false;
                    break;
                }
                segments.push_back(ShapeSegment{
                    source_segment.position,
                    source_segment.length,
                    source_segment.analysis});
                next_position += source_segment.length;
            }
            segments_valid = segments_valid && next_position == text_length;
        }
        if (!segments_valid) {
            segments.clear();
            segments.push_back(ShapeSegment{0, text_length, default_script});
        }

#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
        ThrowIfTextChainAllocationFault(AllocationFaultPoint::kShapeClusterBuffers);
#endif
        std::vector<UINT16> result_indices;
        std::vector<float> result_advances;
        std::vector<DWRITE_GLYPH_OFFSET> result_offsets;
        UINT32 total_glyphs = 0;

        for (const ShapeSegment& segment : segments) {
            if (segment.length == 0 ||
                total_glyphs >= kMaxShapedGlyphsPerCluster) {
                return false;
            }
            const UINT32 remaining_capacity =
                kMaxShapedGlyphsPerCluster - total_glyphs;
            UINT32 glyph_capacity = std::min<UINT32>(
                (segment.length * 3) / 2 + 16, remaining_capacity);
#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
            if (shape_glyph_capacity_for_testing_ != 0) {
                glyph_capacity = std::min<UINT32>(
                    shape_glyph_capacity_for_testing_, remaining_capacity);
                shape_glyph_capacity_for_testing_ = 0;
            }
#endif
            if (glyph_capacity == 0) {
                return false;
            }
            std::vector<UINT16> cluster_map(segment.length);
            std::vector<DWRITE_SHAPING_TEXT_PROPERTIES> text_properties(
                segment.length);
            std::vector<UINT16> glyph_indices(glyph_capacity);
            std::vector<DWRITE_SHAPING_GLYPH_PROPERTIES> glyph_properties(
                glyph_capacity);
            const wchar_t* segment_text = cluster.c_str() + segment.position;
            UINT32 glyph_count = 0;

            // SUT-32: the 3/2 estimate is only a recommendation. DWrite reports
            // ERROR_INSUFFICIENT_BUFFER (actualGlyphCount is not valid on
            // failure), so grow and retry instead of treating a small buffer as
            // a missing glyph.
            HRESULT hr = E_FAIL;
            for (;;) {
                glyph_count = 0;
                hr = analyzer_->GetGlyphs(
                    segment_text,
                    segment.length,
                    face.Get(),
                    FALSE,
                    FALSE,
                    &segment.analysis,
                    kClusterLocale,
                    nullptr,
                    nullptr,
                    nullptr,
                    0,
                    glyph_capacity,
                    cluster_map.data(),
                    text_properties.data(),
                    glyph_indices.data(),
                    glyph_properties.data(),
                    &glyph_count);
                if (hr != HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) ||
                    glyph_capacity >= remaining_capacity) {
                    break;
                }
                const UINT32 next_capacity =
                    std::min<UINT32>(remaining_capacity, glyph_capacity * 2);
                if (next_capacity <= glyph_capacity) {
                    break;
                }
                glyph_capacity = next_capacity;
                cluster_map.assign(segment.length, 0);
                text_properties.assign(
                    segment.length, DWRITE_SHAPING_TEXT_PROPERTIES{});
                glyph_indices.assign(glyph_capacity, 0);
                glyph_properties.assign(
                    glyph_capacity, DWRITE_SHAPING_GLYPH_PROPERTIES{});
            }
            if (FAILED(hr) || glyph_count > glyph_capacity) {
                return false;
            }
            if (glyph_count == 0) {
                continue;
            }
            total_glyphs += glyph_count;

            std::vector<float> glyph_advances(glyph_count);
            std::vector<DWRITE_GLYPH_OFFSET> glyph_offsets(glyph_count);
            hr = analyzer_->GetGlyphPlacements(
                segment_text,
                cluster_map.data(),
                text_properties.data(),
                segment.length,
                glyph_indices.data(),
                glyph_properties.data(),
                glyph_count,
                face.Get(),
                font_em_size,
                FALSE,
                FALSE,
                &segment.analysis,
                kClusterLocale,
                nullptr,
                nullptr,
                0,
                glyph_advances.data(),
                glyph_offsets.data());
            if (FAILED(hr)) {
                return false;
            }

            for (UINT32 i = 0; i < glyph_count; ++i) {
                // Default ignorables may shape to glyph 0 even though the base
                // glyph is valid. Drop zero glyphs; the face-support check
                // above already rejected a missing base or combining mark.
                if (glyph_indices[i] == 0) {
                    continue;
                }
                result_indices.push_back(glyph_indices[i]);
                result_advances.push_back(glyph_advances[i]);
                result_offsets.push_back(glyph_offsets[i]);
            }
        }

        out->face = face;
        out->synthetic_bold = synthetic_bold;
        out->italic_fallback = italic_fallback;
        out->glyph_indices = std::move(result_indices);
        out->glyph_advances = std::move(result_advances);
        out->glyph_offsets = std::move(result_offsets);
        out->shaped = !out->glyph_indices.empty();
        return out->shaped;
    } catch (const std::bad_alloc&) {
        *out = ShapedCluster{};
        return false;
    } catch (const std::length_error&) {
        *out = ShapedCluster{};
        return false;
    }
}

bool TextChain::ResolveGlyph(
    UINT32 codepoint,
    GlyphStyle style,
    GlyphMatch* out) noexcept {
    if (out == nullptr) {
        return false;
    }
    *out = GlyphMatch{};

    if (!status_.ready) {
        return false;
    }

    try {
        const std::uint64_t cache_key = GlyphCacheKey(codepoint, style);
        const auto cached = glyph_cache_.find(cache_key);
        if (cached != glyph_cache_.end()) {
            ++cache_stats_.hits;
            glyph_lru_.splice(glyph_lru_.begin(), glyph_lru_, cached->second.lru);
            if (!cached->second.found ||
                cached->second.face_index >= family_faces_.size()) {
                return false;
            }

            const FaceEntry& family_face = family_faces_[cached->second.face_index];
            IDWriteFontFace* face =
                family_face.FaceForVariant(cached->second.face_variant);
            if (face == nullptr) {
                return false;
            }
#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
            ThrowIfTextChainAllocationFault(
                AllocationFaultPoint::kResolveGlyphCachedFamily);
#endif
            out->face = face;
            out->glyph_index = cached->second.glyph_index;
            out->family = family_face.family;
            out->synthetic_bold = cached->second.synthetic_bold;
            out->italic_fallback = cached->second.italic_fallback;
            return true;
        }

        ++cache_stats_.misses;
        StyleFaceCandidate candidates[4];
        const std::size_t candidate_count = BuildStyleCandidates(style, candidates);
        for (std::size_t i = 0; i < family_faces_.size(); ++i) {
            const FaceEntry& family_face = family_faces_[i];
            for (std::size_t candidate_index = 0; candidate_index < candidate_count;
                 ++candidate_index) {
                const StyleFaceCandidate& candidate = candidates[candidate_index];
                IDWriteFontFace* face = family_face.FaceForVariant(candidate.variant);
                if (face == nullptr) {
                    continue;
                }

                UINT16 glyph = 0;
                if (FAILED(face->GetGlyphIndices(&codepoint, 1, &glyph)) ||
                    glyph == 0) {
                    continue;
                }

                StoreGlyphInCache(
                    cache_key,
                    i,
                    candidate.variant,
                    glyph,
                    true,
                    candidate.synthetic_bold,
                    candidate.italic_fallback);
                out->face = face;
                out->glyph_index = glyph;
                out->family = family_face.family;
                out->synthetic_bold = candidate.synthetic_bold;
                out->italic_fallback = candidate.italic_fallback;
                return true;
            }
        }

        StoreGlyphInCache(cache_key, 0, 0, 0, false, false, false);
        return false;
    } catch (const std::bad_alloc&) {
        *out = GlyphMatch{};
        return false;
    } catch (const std::length_error&) {
        *out = GlyphMatch{};
        return false;
    }
}

void TextChain::StoreGlyphInCache(
    std::uint64_t key,
    std::size_t face_index,
    std::uint8_t face_variant,
    UINT16 glyph_index,
    bool found,
    bool synthetic_bold,
    bool italic_fallback) {
    glyph_lru_.push_front(key);
    const GlyphLru::iterator lru = glyph_lru_.begin();
    try {
#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
        ThrowIfTextChainAllocationFault(AllocationFaultPoint::kResolveGlyphCache);
#endif
        const auto inserted = glyph_cache_.emplace(
            key,
            GlyphCacheEntry{
                face_index,
                face_variant,
                glyph_index,
                found,
                synthetic_bold,
                italic_fallback,
                lru});
        if (!inserted.second) {
            glyph_lru_.erase(lru);
            return;
        }
    } catch (...) {
        // Keep the LRU and map in sync if the map allocation fails.
        glyph_lru_.erase(lru);
        throw;
    }
    EvictGlyphCacheIfNeeded();
}

void TextChain::EvictGlyphCacheIfNeeded() noexcept {
    while (glyph_cache_.size() > glyph_cache_capacity_ && !glyph_lru_.empty()) {
        const std::uint64_t victim = glyph_lru_.back();
        glyph_lru_.pop_back();
        glyph_cache_.erase(victim);
        ++cache_stats_.evictions;
    }
}

void TextChain::ClearGlyphCache() noexcept {
    glyph_cache_.clear();
    glyph_lru_.clear();
    cache_stats_ = GlyphCacheStats{};
    cache_stats_.capacity = glyph_cache_capacity_;
}

GlyphCacheStats TextChain::glyph_cache_stats() const noexcept {
    GlyphCacheStats stats = cache_stats_;
    stats.size = glyph_cache_.size();
    stats.capacity = glyph_cache_capacity_;
    return stats;
}

#ifdef SUTTY_TEXT_CHAIN_TEST_HOOKS
void TextChain::SetGlyphCacheCapacityForTesting(std::size_t capacity) noexcept {
    glyph_cache_capacity_ = capacity == 0 ? 1 : capacity;
    EvictGlyphCacheIfNeeded();
    cache_stats_.capacity = glyph_cache_capacity_;
}

void TextChain::SetShapeClusterGlyphCapacityForTesting(UINT32 capacity) noexcept {
    shape_glyph_capacity_for_testing_ = capacity;
}

void TextChain::FailNextAllocationForTesting(
    AllocationFaultPoint point,
    AllocationFaultKind kind) noexcept {
    g_text_chain_allocation_fault.point = point;
    g_text_chain_allocation_fault.kind = kind;
    g_text_chain_allocation_fault.armed = true;
}
#endif

}  // namespace sutty::render
