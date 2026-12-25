#include "text_chain.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

using sutty::render::GlyphMatch;
using sutty::render::ShapedCluster;
using sutty::render::TextChain;

bool Check(bool actual, const char* label) {
    if (actual) {
        return true;
    }
    std::printf("FAIL %s\n", label);
    return false;
}

bool CheckFailedAndReset(
    bool result,
    const GlyphMatch& match,
    const char* label) {
    bool ok = Check(!result, label);
    ok &= Check(!match.found(), "glyph.output_not_found");
    ok &= Check(match.face.Get() == nullptr, "glyph.face_clear");
    ok &= Check(match.glyph_index == 0, "glyph.index_clear");
    ok &= Check(match.family.empty(), "glyph.family_clear");
    return ok;
}

bool CheckShapedFailedAndReset(bool result, const ShapedCluster& shaped, const char* label) {
    bool ok = Check(!result, label);
    ok &= Check(!shaped.shaped, "shape.not_shaped");
    ok &= Check(shaped.face.Get() == nullptr, "shape.face_clear");
    ok &= Check(shaped.glyph_indices.empty(), "shape.indices_clear");
    ok &= Check(shaped.glyph_advances.empty(), "shape.advances_clear");
    ok &= Check(shaped.glyph_offsets.empty(), "shape.offsets_clear");
    return ok;
}

bool CaseInit() {
    bool ok = true;
    const TextChain::AllocationFaultPoint points[] = {
        TextChain::AllocationFaultPoint::kInitializeDefaultFamilies,
        TextChain::AllocationFaultPoint::kInitializeStatus,
        TextChain::AllocationFaultPoint::kBuildFamilyFaces,
        TextChain::AllocationFaultPoint::kResolveMetricFamily,
    };
    const char* labels[] = {
        "init.default_families",
        "init.status",
        "init.family_faces",
        "init.metric_family",
    };

    for (std::size_t i = 0; i < 4; ++i) {
        TextChain chain;
        chain.FailNextAllocationForTesting(points[i]);
        const bool initialized = chain.Initialize();
        ok &= Check(!initialized, labels[i]);
        ok &= Check(!chain.ready(), "init.not_ready");
        ok &= Check(chain.status().error == E_OUTOFMEMORY, "init.error_oom");
        ok &= Check(chain.Initialize(), "init.reinit");
        ok &= Check(chain.ready(), "init.reinit_ready");
    }
    return ok;
}

bool CaseInitLength() {
    TextChain chain;
    chain.FailNextAllocationForTesting(
        TextChain::AllocationFaultPoint::kInitializeStatus,
        TextChain::AllocationFaultKind::kLengthError);
    bool ok = Check(!chain.Initialize(), "init_length.returns_false");
    ok &= Check(!chain.ready(), "init_length.not_ready");
    ok &= Check(chain.status().error == E_OUTOFMEMORY, "init_length.error_oom");
    ok &= Check(chain.Initialize(), "init_length.reinit");
    ok &= Check(chain.ready(), "init_length.reinit_ready");
    return ok;
}

bool CaseResolve() {
    TextChain chain;
    bool ok = Check(chain.Initialize(), "resolve.init");
    ok &= Check(chain.ready(), "resolve.ready");

    GlyphMatch match;
    match.glyph_index = 0xFFFF;
    match.family = L"sentinel";
    const auto before = chain.glyph_cache_stats();
    const std::size_t lru_before = chain.glyph_lru_size_for_testing();
    chain.FailNextAllocationForTesting(
        TextChain::AllocationFaultPoint::kResolveGlyphCache);
    ok &= CheckFailedAndReset(
        chain.ResolveGlyph(L'A', &match),
        match,
        "resolve.cache_store");
    const auto after = chain.glyph_cache_stats();
    ok &= Check(after.size == before.size, "resolve.cache_size_unchanged");
    ok &= Check(
        chain.glyph_lru_size_for_testing() == lru_before,
        "resolve.lru_size_unchanged");
    ok &= Check(
        chain.glyph_lru_size_for_testing() == after.size,
        "resolve.cache_consistent");
    ok &= Check(chain.ready(), "resolve.still_ready");
    ok &= Check(chain.ResolveGlyph(L'A', &match), "resolve.recover");
    ok &= Check(match.found(), "resolve.recover_found");
    ok &= Check(
        chain.glyph_lru_size_for_testing() == chain.glyph_cache_stats().size,
        "resolve.recover_consistent");

    ok &= Check(chain.ResolveGlyph(L'B', &match), "resolve.cached_prime");
    ok &= Check(
        chain.glyph_lru_size_for_testing() == chain.glyph_cache_stats().size,
        "resolve.cached_prime_consistent");
    chain.FailNextAllocationForTesting(
        TextChain::AllocationFaultPoint::kResolveGlyphCachedFamily);
    ok &= CheckFailedAndReset(
        chain.ResolveGlyph(L'B', &match),
        match,
        "resolve.cached_family");
    ok &= Check(chain.ready(), "resolve.cached_still_ready");
    ok &= Check(chain.ResolveGlyph(L'B', &match), "resolve.cached_recover");
    ok &= Check(match.found(), "resolve.cached_recover_found");
    return ok;
}

bool CaseShape() {
    TextChain chain;
    bool ok = Check(chain.Initialize(), "shape.init");
    ok &= Check(chain.ready(), "shape.ready");

    ShapedCluster shaped;
    shaped.shaped = true;
    shaped.glyph_indices.push_back(1);

    chain.FailNextAllocationForTesting(
        TextChain::AllocationFaultPoint::kResolveClusterCodepoints);
    ok &= CheckShapedFailedAndReset(
        chain.ShapeCluster(L"M", 16.0f, &shaped),
        shaped,
        "shape.cluster_codepoints");
    ok &= Check(chain.ready(), "shape.still_ready");
    ok &= Check(chain.ShapeCluster(L"M", 16.0f, &shaped), "shape.recover");
    ok &= Check(shaped.shaped, "shape.recover_shaped");
    ok &= Check(!shaped.glyph_indices.empty(), "shape.recover_indices");

    chain.FailNextAllocationForTesting(
        TextChain::AllocationFaultPoint::kShapeClusterBuffers);
    ok &= CheckShapedFailedAndReset(
        chain.ShapeCluster(L"M", 16.0f, &shaped),
        shaped,
        "shape.buffers");
    ok &= Check(chain.ShapeCluster(L"M", 16.0f, &shaped), "shape.buffers_recover");
    ok &= Check(shaped.shaped, "shape.buffers_recover_shaped");
    ok &= Check(!shaped.glyph_indices.empty(), "shape.buffers_recover_indices");
    return ok;
}

bool CaseCapacity() {
    TextChain chain;
    bool ok = Check(chain.Initialize(), "capacity.init");
    ok &= Check(chain.ready(), "capacity.ready");

    // SUT-32: one glyph of capacity cannot hold "ABC". DWrite returns
    // ERROR_INSUFFICIENT_BUFFER; the chain must grow (1 -> 2 -> 4) and retry,
    // not report tofu.
    chain.SetShapeClusterGlyphCapacityForTesting(1);
    ShapedCluster shaped;
    ok &= Check(chain.ShapeCluster(L"ABC", 16.0f, &shaped), "capacity.insufficient_retry");
    ok &= Check(shaped.shaped, "capacity.insufficient_retry_shaped");
    ok &= Check(shaped.glyph_indices.size() == 3, "capacity.insufficient_retry_glyphs");

    // The seam is one-shot: the next call must use the normal estimate again.
    ok &= Check(chain.ShapeCluster(L"ABC", 16.0f, &shaped), "capacity.next_call");
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3 || std::strcmp(argv[1], "--case") != 0) {
        std::printf("usage: text_chain_fault_test --case init|init_length|resolve|shape|capacity\n");
        return 2;
    }

    const std::string name = argv[2];
    bool ok = false;
    if (name == "init") {
        ok = CaseInit();
    } else if (name == "init_length") {
        ok = CaseInitLength();
    } else if (name == "resolve") {
        ok = CaseResolve();
    } else if (name == "shape") {
        ok = CaseShape();
    } else if (name == "capacity") {
        ok = CaseCapacity();
    } else {
        std::printf("unknown case: %s\n", name.c_str());
        return 2;
    }

    std::printf("text_chain_fault %s exit=%d\n", name.c_str(), ok ? 0 : 1);
    return ok ? 0 : 1;
}
