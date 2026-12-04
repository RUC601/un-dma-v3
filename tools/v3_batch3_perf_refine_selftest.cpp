#include <Windows.h>
#include "Features/visuals/HitboxContour.hpp"
#include "Game/EmbreeWorldScene.hpp"
#include "Game/Entity.hpp"
#include "Game/Target.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

// Stub Memory destructor & ReadFreshExact to guarantee zero production DMA reads in offline self-test.
static unsigned g_productionReads = 0;
Memory::~Memory() = default;
bool Memory::ReadFreshExact(uintptr_t, void*, size_t) const { ++g_productionReads; return false; }

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const char* name) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "[V3Batch3PerfRefineSelfTest] FAIL: %s\n", name);
    }
}

bool Near(float a, float b, float eps = 1e-4f) {
    return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= eps;
}

bool NearVec(const OW::Vector3& a, const OW::Vector3& b, float eps = 1e-4f) {
    return Near(a.X, b.X, eps) && Near(a.Y, b.Y, eps) && Near(a.Z, b.Z, eps);
}

// ============================================================================
// 1. Zero-Copy Shared Payload for 300 Hz Camera-Only Frame Publication
// ============================================================================
OW::c_entity MakeHeavyEntity(uint64_t addr, uint64_t heroId, const char* tag) {
    OW::c_entity e{};
    e.address = addr;
    e.LinkParent = addr + 0x100;
    e.VelocityBase = addr + 0x200;
    e.BoneBase = addr + 0x300;
    e.LinkBase = addr + 0x400;
    e.HeroID = heroId;
    e.Alive = true;
    e.PlayerHealth = 200.0f;
    e.PlayerHealthMax = 200.0f;
    e.pos = { 10.0f, 5.0f, 20.0f };
    e.battletag = tag;
    for (int i = 0; i < 12; ++i) {
        OW::ModelShapes::Shape s{};
        s.a = { 0.0f, 0.1f * i, 0.0f };
        s.b = { 0.0f, 0.1f * i + 0.2f, 0.0f };
        s.radius = 0.25f;
        e.native_hitboxes.shapes.push_back(s);
        OW::ModelShapes::Pose p{};
        p.q[3] = 1.0f;
        p.scale[0] = p.scale[1] = p.scale[2] = 1.0f;
        e.native_hitboxes.poses.push_back(p);
        e.native_hitboxes.shapeMapped.push_back(i);
    }
    return e;
}

void TestZeroCopyConsumptionFramePayload() {
    // Compile-time immutability & anti-aliasing invariants on ConsumptionFrame.
    static_assert(std::is_const_v<std::remove_reference_t<decltype(std::declval<const OW::ConsumptionFrame&>().local)>>,
        "ConsumptionFrame::local must be const-qualified");
    static_assert(std::is_const_v<std::remove_reference_t<decltype(std::declval<const OW::ConsumptionFrame&>().entities)>>,
        "ConsumptionFrame::entities must be const-qualified");
    static_assert(std::is_const_v<std::remove_reference_t<decltype(std::declval<const OW::ConsumptionFrame&>().dynamic)>>,
        "ConsumptionFrame::dynamic must be const-qualified");
    static_assert(!std::is_copy_assignable_v<OW::ConsumptionFrame>,
        "ConsumptionFrame copy assignment must be deleted to prevent in-place shared-payload corruption");
    static_assert(!std::is_move_assignable_v<OW::ConsumptionFrame>,
        "ConsumptionFrame move assignment must be deleted");
    static_assert(std::is_same_v<
        decltype(OW::ConsumptionFrame::WithUpdatedCamera(
            std::declval<const OW::ConsumptionFrame&>(),
            std::declval<const OW::Matrix&>(),
            std::declval<const OW::Matrix&>(),
            std::declval<const OW::ViewMatrixSampleState&>(),
            0ull)),
        std::shared_ptr<const OW::ConsumptionFrame>>,
        "WithUpdatedCamera must return std::shared_ptr<const ConsumptionFrame>");

    OW::SetRuntimeWorkersRunning(true);
    const uint64_t scene = OW::EntitySceneGeneration();

    auto baseFrame = std::make_shared<OW::ConsumptionFrame>();
    Check(baseFrame->HasMutablePayload(), "Freshly constructed ConsumptionFrame owns a mutable payload");
    baseFrame->sequence = 100;
    auto& basePayload = baseFrame->MutablePayload();
    basePayload.local = MakeHeavyEntity(0x10000, OW::eHero::HERO_ANA, "LocalAna#1234");
    for (int i = 0; i < 12; ++i) {
        basePayload.entities.push_back(MakeHeavyEntity(
            0x20000 + uint64_t(i) * 0x1000,
            OW::eHero::HERO_MCCREE,
            "Enemy#9999"));
    }
    OW::hpanddy dyn{};
    dyn.entityid = 0x555;
    basePayload.dynamic.push_back(dyn);
    const auto originalSampledAt = std::chrono::steady_clock::now() - std::chrono::milliseconds(4);
    baseFrame->sampledAt = originalSampledAt;

    const auto* origPayloadPtr = baseFrame->SharedPayloadPtr();
    const auto* origEntitiesData = baseFrame->entities.data();
    const auto* origDynamicData = baseFrame->dynamic.data();
    const auto* origLocalPtr = &baseFrame->local;
    const auto* origShapesData = baseFrame->entities[0].native_hitboxes.shapes.data();

    OW::PublishFrame(baseFrame);

    // Explicit copy constructor MUST deep-copy payload so mutating a copy never aliases published state.
    {
        OW::ConsumptionFrame deepCopy(*baseFrame);
        Check(deepCopy.SharedPayloadPtr() != origPayloadPtr,
            "ConsumptionFrame copy constructor allocates an independent payload");
        Check(deepCopy.entities.data() != origEntitiesData && deepCopy.entities.size() == 12,
            "ConsumptionFrame copy constructor deep-copies entities vector");
        Check(deepCopy.HasMutablePayload(),
            "Deep-copied ConsumptionFrame owns an exclusive mutable payload");
        deepCopy.MutablePayload().entities.clear();
        Check(baseFrame->entities.size() == 12,
            "Mutating deep copy does not affect published base frame");
    }

    // Configure fresh live camera matrices.
    OW::Matrix freshView{};
    freshView.m11 = 3.25f;
    freshView.m44 = 1.0f;
    OW::Matrix freshCam{};
    freshCam.m41 = 99.5f;
    {
        std::lock_guard<std::mutex> lock(OW::g_viewMatrixMutex);
        OW::viewMatrix = freshView;
        OW::viewMatrix_xor = freshCam;
        OW::viewMatrixSampleState.valid = true;
        OW::viewMatrixSampleState.connectionEpoch = 0;
        OW::viewMatrixSampleState.publishSequence = 4242;
    }

    // Fail-closed on invalid camera or stale scene.
    Check(!OW::TargetingDetail::TryPublishCameraOnlyFrame(0, scene + 7),
        "TryPublishCameraOnlyFrame rejects stale scene generation");

    Check(OW::TargetingDetail::TryPublishCameraOnlyFrame(0, scene),
        "TryPublishCameraOnlyFrame succeeds for live scene");

    const auto updated = OW::SnapshotFrame();
    Check(updated->sequence == 101, "Camera-only frame increments sequence");
    Check(updated->sampledAt == originalSampledAt, "Camera-only frame preserves entity sampledAt");
    Check(updated->view.m11 == 3.25f && updated->camera.m41 == 99.5f &&
          updated->cameraSample.publishSequence == 4242,
          "Camera-only frame carries fresh view/camera/cameraSample");
    Check(!updated->HasMutablePayload(),
        "Shared camera-only ConsumptionFrame reports read-only payload");
    Check(!baseFrame->HasMutablePayload(),
        "Base ConsumptionFrame refuses payload mutation once shared with camera-only frame");
    bool threwOnSharedMutation = false;
    try {
        (void)baseFrame->MutablePayload();
    } catch (const std::logic_error&) {
        threwOnSharedMutation = true;
    }
    Check(threwOnSharedMutation,
        "Attempting MutablePayload() on a shared base frame fails closed via std::logic_error");
    {
        OW::ConsumptionFrame copyOfShared(*updated);
        Check(copyOfShared.HasMutablePayload() &&
              copyOfShared.SharedPayloadPtr() != origPayloadPtr &&
              copyOfShared.entities.size() == 12,
            "Copy-constructing from a shared camera-only frame detaches into an independent mutable payload");
    }

    // Pointer-identity proof: ZERO copies of entities, dynamic, local, or native_hitboxes!
    Check(updated->SharedPayloadPtr() == origPayloadPtr,
        "Camera-only frame shares exact ConsumptionFramePayload pointer (zero-copy)");
    Check(updated->entities.data() == origEntitiesData,
        "Camera-only frame shares exact entities.data() buffer without cloning");
    Check(updated->dynamic.data() == origDynamicData,
        "Camera-only frame shares exact dynamic.data() buffer without cloning");
    Check(&updated->local == origLocalPtr,
        "Camera-only frame shares exact local entity address without cloning");
    Check(updated->entities[0].native_hitboxes.shapes.data() == origShapesData,
        "Camera-only frame shares nested native_hitboxes buffer with zero heap allocations");

    // Multi-threaded reader/writer stress test across camera-only + full-frame interleaving.
    std::atomic<bool> stopReaders{ false };
    std::atomic<bool> readerError{ false };
    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&]() {
            uint64_t lastSeq = 0;
            while (!stopReaders.load(std::memory_order_acquire)) {
                OW::ScopedConsumptionFrame scope;
                const auto& f = scope.Get();
                if (f.sequence < lastSeq) {
                    readerError.store(true, std::memory_order_release);
                    break;
                }
                lastSeq = f.sequence;
                if (f.entities.size() != 12 || f.entities[0].native_hitboxes.shapes.size() != 12) {
                    readerError.store(true, std::memory_order_release);
                    break;
                }
            }
        });
    }

    for (int i = 0; i < 400; ++i) {
        {
            std::lock_guard<std::mutex> lock(OW::g_viewMatrixMutex);
            OW::viewMatrixSampleState.publishSequence = 5000 + uint64_t(i);
            OW::viewMatrix.m11 = 1.0f + 0.01f * float(i);
        }
        if ((i % 4) == 0) {
            auto full = std::make_shared<OW::ConsumptionFrame>(*baseFrame);
            full->sequence = OW::SnapshotFrame()->sequence + 1;
            full->view.m11 = 1.0f + 0.01f * float(i);
            OW::PublishFrame(std::move(full));
        } else {
            (void)OW::TargetingDetail::TryPublishCameraOnlyFrame(0, scene);
        }
    }

    stopReaders.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();
    Check(!readerError.load(std::memory_order_acquire),
        "4 concurrent readers observe monotonic sequences and intact shared payloads across 400 interleaved publishes");

    OW::SetRuntimeWorkersRunning(false);
}

// ============================================================================
// 2. Zero-Copy SkeletonIdentityWithOverrides Exact Parity
// ============================================================================
void TestSkeletonIdentityWithOverrides() {
    OW::c_entity e = MakeHeavyEntity(0x444000, OW::eHero::HERO_TRACER, "Tracer#1");
    e.actor_generation = 17;
    e.body_absence_revision = 3;
    e.match_id = 0x77;
    e.connection_epoch = 1;
    e.scene_generation = 2;

    struct Case {
        uint64_t epoch;
        uint64_t scene;
        uint64_t vel;
        uint64_t bone;
        uint64_t link;
        bool alive;
        float hp;
    };
    const Case cases[] = {
        { 9, 10, 0xA100, 0xB200, 0xC300, true,  175.0f },
        { 9, 10, 0xA100, 0xB200, 0xC300, false, 175.0f },
        { 9, 10, 0xA100, 0xB200, 0xC300, true,  0.0f },
        { 9, 10, 0xA100, 0xB200, 0xC300, true,  -12.5f },
        { 9, 10, 0xA100, 0xB200, 0xC300, true,  std::numeric_limits<float>::quiet_NaN() },
        { 9, 10, 0xA100, 0xB200, 0xC300, true,  std::numeric_limits<float>::infinity() },
        { 0, 0,  0,      0,      0,      true,  1.0f },
    };

    bool allMatch = true;
    for (const auto& c : cases) {
        OW::c_entity ref = e;
        ref.connection_epoch = c.epoch;
        ref.scene_generation = c.scene;
        ref.VelocityBase = c.vel;
        ref.BoneBase = c.bone;
        ref.LinkBase = c.link;
        ref.Alive = c.alive;
        ref.PlayerHealth = c.hp;
        const auto expected = ref.SkeletonIdentity();
        const auto fast = e.SkeletonIdentityWithOverrides(
            c.epoch, c.scene, c.vel, c.bone, c.link, c.alive, c.hp);
        if (!(expected == fast))
            allMatch = false;
    }
    Check(allMatch, "SkeletonIdentityWithOverrides matches full c_entity clone + SkeletonIdentity across all edge cases");
}

// ============================================================================
// 3. Embree 4 SIMD 8-Wide CompiledScene::TraceBatch Parity & Edge Cases
// ============================================================================
void TestEmbreeTraceBatchSimd8() {
    using OW::Vector3;
    using OW::EmbreeWorld::EmbreeWorldScene;
    using OW::EmbreeWorld::StaticRayHit;

    // Synthetic scene: front wall at z=5 (x in [-4,4], y in [0,4]),
    // back wall at z=12 (x in [-10,10], y in [-2,8]), angled ramp on +X side.
    const std::vector<Vector3> verts = {
        // Wall 1 (z = 5, front-facing -Z)
        { -4.0f,  0.0f,  5.0f },
        {  4.0f,  0.0f,  5.0f },
        {  4.0f,  4.0f,  5.0f },
        { -4.0f,  4.0f,  5.0f },
        // Wall 2 (z = 12, opposite winding to test normal flip)
        { -10.0f, -2.0f, 12.0f },
        { -10.0f,  8.0f, 12.0f },
        {  10.0f,  8.0f, 12.0f },
        {  10.0f, -2.0f, 12.0f },
        // Angled ramp
        {  5.0f,  0.0f,  2.0f },
        {  9.0f,  0.0f,  2.0f },
        {  9.0f,  3.0f,  6.0f },
        {  5.0f,  3.0f,  6.0f },
    };
    const std::vector<uint32_t> indices = {
        0, 1, 2,  0, 2, 3,
        4, 5, 6,  4, 6, 7,
        8, 9, 10, 8, 10, 11,
    };

    EmbreeWorldScene world;
    std::string err;
    Check(world.LoadFromTriangles(verts, indices, 0x1234, "Batch3Synthetic", &err),
        "Embree synthetic scene compiles cleanly");
    const auto snap = world.Snapshot();
    Check(snap && snap->Valid(), "Embree CompiledScene snapshot is valid");

    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();

    // Rich mixed corpus exercising every branch inside 8-wide SIMD packets:
    // front wall interior hit, front wall shared-diagonal edge hit, back wall hit
    // (opposite winding), ramp hit, clear miss, reverse-direction hit on wall 1,
    // degenerate zero-length ray, NaN ray, Inf ray, overflowed finite coordinates.
    struct CorpusRay {
        Vector3 start;
        Vector3 end;
        bool interiorPrimCheck; // false only when ray intentionally lands on a shared quad diagonal
    };
    const std::vector<CorpusRay> corpusRows = {
        { {  1.0f, 1.0f,  0.0f }, {  1.0f, 1.0f, 10.0f }, true  }, // Hit wall 1 interior tri 0 (t=0.5)
        { { -1.0f, 3.0f,  0.0f }, { -1.0f, 3.0f, 15.0f }, true  }, // Hit wall 1 interior tri 1 before wall 2
        { {  7.0f, 2.0f,  0.0f }, {  7.0f, 2.0f, 15.0f }, true  }, // Hit ramp
        { { -7.0f, 2.0f,  0.0f }, { -7.0f, 2.0f, 15.0f }, true  }, // Miss wall 1, hit wall 2
        { { 20.0f, 2.0f,  0.0f }, { 20.0f, 2.0f, 15.0f }, true  }, // Clear miss
        { {  1.0f, 1.0f,  1.0f }, {  1.0f, 1.0f,  1.0f }, true  }, // Degenerate zero-length
        { { nanVal, 1.0f, 0.0f }, {  0.0f, 1.0f, 10.0f }, true  }, // NaN start -> valid=false
        { { -1e20f, 0.0f, 0.0f }, {  1e20f, 0.0f, 0.0f }, true  }, // Overflow lenSq=+Inf -> valid=false
        { {  1.0f, 1.0f,  8.0f }, {  1.0f, 1.0f,  2.0f }, true  }, // Hit wall 1 from behind (normal flip!)
        { {  0.0f, 2.0f,  0.0f }, {  0.0f, infVal, 5.0f }, true }, // Inf end -> valid=false
        { {  2.0f, 3.5f,  0.0f }, {  2.0f, 3.5f,  4.0f }, true  }, // Short segment stopping before wall 1 (miss)
        { {  0.0f, 2.0f,  0.0f }, {  0.0f, 2.0f, 10.0f }, false }, // Exact shared diagonal of wall 1 (watertight check)
        { {  6.0f, 1.5f,  0.0f }, {  6.0f, 1.5f, 10.0f }, true  }, // Hit ramp
        { { -8.0f, 6.0f,  0.0f }, { -8.0f, 6.0f, 20.0f }, true  }, // Hit wall 2 upper
        { {  0.0f, 9.0f,  0.0f }, {  0.0f, 9.0f, 20.0f }, true  }, // Miss above everything
        { {  0.5f, 1.5f,  0.0f }, {  0.5f, 1.5f,  5.5f }, true  }, // Hit wall 1 interior
        { {  8.0f, 0.5f, 10.0f }, {  8.0f, 0.5f,  0.0f }, true  }, // Hit ramp from behind
    };
    std::vector<std::pair<Vector3, Vector3>> corpus;
    corpus.reserve(corpusRows.size());
    for (const auto& r : corpusRows)
        corpus.push_back({ r.start, r.end });

    const size_t testCounts[] = { 0, 1, 2, 3, 7, 8, 9, 15, 16, 17 };
    bool allExact = true;
    for (bool coherent : { true, false }) {
        for (size_t n : testCounts) {
            std::vector<StaticRayHit> batchOut(n);
            snap->TraceBatch(std::span(corpus.data(), n), batchOut, 1e-4f, coherent);
            for (size_t i = 0; i < n; ++i) {
                const StaticRayHit ref = snap->TraceSegment(corpus[i].first, corpus[i].second, 1e-4f);
                const StaticRayHit& got = batchOut[i];
                const bool primOk = !corpusRows[i].interiorPrimCheck || (got.primId == ref.primId);
                const bool match =
                    got.valid == ref.valid &&
                    got.hit == ref.hit &&
                    Near(got.fraction, ref.fraction, 1e-5f) &&
                    primOk &&
                    got.hasHitNormal == ref.hasHitNormal &&
                    (!ref.hit || (NearVec(got.hitPosition, ref.hitPosition, 1e-4f) &&
                                  (!ref.hasHitNormal || NearVec(got.hitNormal, ref.hitNormal, 1e-4f))));
                if (!match) {
                    allExact = false;
                    std::fprintf(stderr,
                        "  TraceBatch mismatch (coherent=%d n=%zu idx=%zu): valid=%d/%d hit=%d/%d frac=%.6f/%.6f prim=%u/%u\n",
                        int(coherent), n, i, int(got.valid), int(ref.valid), int(got.hit), int(ref.hit),
                        got.fraction, ref.fraction, got.primId, ref.primId);
                }
            }
        }
    }
    Check(allExact, "Embree TraceBatch rtcIntersect8 matches TraceSegment across all batch sizes (0..17), coherent/incoherent, and edge lanes");

    // Verify invalid/unloaded CompiledScene returns valid=false for all outputs.
    {
        OW::EmbreeWorld::CompiledScene emptyScene;
        std::vector<StaticRayHit> out(5);
        out[0].valid = true;
        out[0].hit = true;
        emptyScene.TraceBatch(std::span(corpus.data(), 5), out);
        bool allInvalid = true;
        for (const auto& h : out) {
            if (h.valid || h.hit) allInvalid = false;
        }
        Check(allInvalid, "Unloaded CompiledScene::TraceBatch zeroes all outputs to valid=false");
    }

    // Verify truncated outHits span is respected safely.
    {
        std::vector<StaticRayHit> smallOut(3);
        snap->TraceBatch(corpus, smallOut);
        Check(smallOut[0].valid && smallOut[0].hit && Near(smallOut[0].fraction, 0.5f, 1e-4f),
            "TraceBatch safely clamps to min(segments.size(), outHits.size())");
    }

    // Informational throughput check over 4096 coherent rays.
    {
        std::vector<std::pair<Vector3, Vector3>> benchRays;
        benchRays.reserve(4096);
        for (int i = 0; i < 4096; ++i) {
            const float x = -3.5f + 7.0f * float(i % 64) / 63.0f;
            const float y = 0.2f + 3.6f * float(i / 64) / 63.0f;
            benchRays.push_back({ { 0.0f, 2.0f, 0.0f }, { x, y, 10.0f } });
        }
        std::vector<StaticRayHit> hitsScalar(4096);
        std::vector<StaticRayHit> hitsSimd(4096);
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t i = 0; i < benchRays.size(); ++i)
            hitsScalar[i] = snap->TraceSegment(benchRays[i].first, benchRays[i].second);
        const auto t1 = std::chrono::steady_clock::now();
        snap->TraceBatch(benchRays, hitsSimd, 1e-4f, true);
        const auto t2 = std::chrono::steady_clock::now();
        const double scalarUs = std::chrono::duration<double, std::micro>(t1 - t0).count();
        const double simdUs = std::chrono::duration<double, std::micro>(t2 - t1).count();
        std::printf("[V3Batch3PerfRefineSelfTest] Embree 4096-ray bench: scalar=%.1fus simd8=%.1fus (%.2fx)\n",
            scalarUs, simdUs, simdUs > 0.0 ? scalarUs / simdUs : 0.0);
        bool benchMatch = true;
        for (size_t i = 0; i < 4096; ++i) {
            if (hitsScalar[i].hit != hitsSimd[i].hit || !Near(hitsScalar[i].fraction, hitsSimd[i].fraction, 1e-5f)) {
                benchMatch = false;
                break;
            }
        }
        Check(benchMatch, "4096-ray SIMD8 TraceBatch matches scalar TraceSegment on every ray");
    }
}

// ============================================================================
// 4. HitboxContour Fast SDF Grid Parity & Horizontal Span Coalescing
// ============================================================================
void TestHitboxContourGridAndSpans() {
    using OverlayRenderDetail::HitboxContourDetail::ContourFillSpan;
    using OverlayRenderDetail::HitboxContourDetail::ContourScreenCircle;
    using OverlayRenderDetail::HitboxContourDetail::CollectContourFillSpans;
    using OverlayRenderDetail::HitboxContourDetail::FillContourSdfGrid;

    // Build a realistic 45-circle humanoid hitbox silhouette on screen.
    std::vector<ContourScreenCircle> circles;
    // Head + torso + arms + legs
    circles.push_back({ { 500.0f, 300.0f }, 16.0f });
    for (int i = 0; i < 12; ++i)
        circles.push_back({ { 500.0f, 320.0f + float(i) * 10.0f }, 24.0f });
    for (int i = 0; i < 8; ++i) {
        circles.push_back({ { 476.0f - float(i) * 5.0f, 335.0f + float(i) * 9.0f }, 12.0f });
        circles.push_back({ { 524.0f + float(i) * 5.0f, 335.0f + float(i) * 9.0f }, 12.0f });
    }
    for (int i = 0; i < 8; ++i) {
        circles.push_back({ { 488.0f - float(i) * 2.0f, 440.0f + float(i) * 14.0f }, 13.0f });
        circles.push_back({ { 512.0f + float(i) * 2.0f, 440.0f + float(i) * 14.0f }, 13.0f });
    }

    float minX = FLT_MAX, minY = FLT_MAX, maxX = -FLT_MAX, maxY = -FLT_MAX;
    for (const auto& c : circles) {
        minX = (std::min)(minX, c.center.X - c.radius);
        minY = (std::min)(minY, c.center.Y - c.radius);
        maxX = (std::max)(maxX, c.center.X + c.radius);
        maxY = (std::max)(maxY, c.center.Y + c.radius);
    }
    const float width = maxX - minX, height = maxY - minY;
    const float step = (std::max)(2.0f, (std::max)(height / 96.0f, width / 64.0f));
    const int cols = (std::clamp)(int(std::ceil(width / step)) + 1, 2, 160);
    const int rows = (std::clamp)(int(std::ceil(height / step)) + 1, 2, 320);
    const size_t stride = size_t(cols + 1);

    // Brute-force std::hypot reference implementation (original algorithm).
    std::vector<float> refGrid(stride * size_t(rows + 1), -FLT_MAX);
    for (const auto& circle : circles) {
        const int x0 = (std::max)(0, int((circle.center.X - circle.radius - minX) / step) - 1);
        const int x1 = (std::min)(cols, int((circle.center.X + circle.radius - minX) / step) + 1);
        const int y0 = (std::max)(0, int((circle.center.Y - circle.radius - minY) / step) - 1);
        const int y1 = (std::min)(rows, int((circle.center.Y + circle.radius - minY) / step) + 1);
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const float px = minX + x * step, py = minY + y * step;
                auto& val = refGrid[size_t(y) * stride + size_t(x)];
                val = (std::max)(val, circle.radius - std::hypot(px - circle.center.X, py - circle.center.Y));
            }
    }

    std::vector<float> fastGrid;
    FillContourSdfGrid(circles, minX, minY, step, cols, rows, fastGrid);
    const float* firstAllocPtr = fastGrid.data();
    FillContourSdfGrid(circles, minX, minY, step, cols, rows, fastGrid);
    Check(fastGrid.data() == firstAllocPtr,
        "FillContourSdfGrid reuses caller buffer with zero reallocation on subsequent frames");

    auto interp = [](float a, float b) {
        const float d = b - a;
        return std::fabs(d) < 1e-5f ? 0.5f : (std::clamp)(-a / d, 0.0f, 1.0f);
    };

    bool codesMatch = true;
    bool crossingsMatch = true;
    size_t rawFilledCells = 0;
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < cols; ++x) {
            const float ra = refGrid[size_t(y) * stride + size_t(x)];
            const float rb = refGrid[size_t(y) * stride + size_t(x + 1)];
            const float rc = refGrid[size_t(y + 1) * stride + size_t(x + 1)];
            const float rd = refGrid[size_t(y + 1) * stride + size_t(x)];
            const int rCode = (ra > 0 ? 1 : 0) | (rb > 0 ? 2 : 0) | (rc > 0 ? 4 : 0) | (rd > 0 ? 8 : 0);

            const float fa = fastGrid[size_t(y) * stride + size_t(x)];
            const float fb = fastGrid[size_t(y) * stride + size_t(x + 1)];
            const float fc = fastGrid[size_t(y + 1) * stride + size_t(x + 1)];
            const float fd = fastGrid[size_t(y + 1) * stride + size_t(x)];
            const int fCode = (fa > 0 ? 1 : 0) | (fb > 0 ? 2 : 0) | (fc > 0 ? 4 : 0) | (fd > 0 ? 8 : 0);

            if (rCode != fCode)
                codesMatch = false;
            if (rCode != 0)
                ++rawFilledCells;
            if (rCode != 0 && rCode != 15) {
                // Verify all crossing edges match to <1e-5f.
                if (((ra > 0) != (rb > 0)) && !Near(interp(ra, rb), interp(fa, fb), 1e-5f)) crossingsMatch = false;
                if (((rb > 0) != (rc > 0)) && !Near(interp(rb, rc), interp(fb, fc), 1e-5f)) crossingsMatch = false;
                if (((rd > 0) != (rc > 0)) && !Near(interp(rd, rc), interp(fd, fc), 1e-5f)) crossingsMatch = false;
                if (((ra > 0) != (rd > 0)) && !Near(interp(ra, rd), interp(fa, fd), 1e-5f)) crossingsMatch = false;
            }
        }
    }
    Check(codesMatch, "FillContourSdfGrid produces 100% identical marching-squares cell codes vs std::hypot reference");
    Check(crossingsMatch, "FillContourSdfGrid produces identical zero-crossing edge interpolations (<1e-5f) vs std::hypot reference");

    // Test CollectContourFillSpans exact cell-coverage parity & draw-call reduction.
    std::vector<ContourFillSpan> spans;
    CollectContourFillSpans(fastGrid, cols, rows, spans);
    std::vector<uint8_t> covered(size_t(rows) * size_t(cols), 0);
    bool spanOverlapOrOob = false;
    for (const auto& s : spans) {
        if (s.y < 0 || s.y >= rows || s.x0 < 0 || s.x1 > cols || s.x0 >= s.x1) {
            spanOverlapOrOob = true;
            break;
        }
        for (int x = s.x0; x < s.x1; ++x) {
            auto& slot = covered[size_t(s.y) * size_t(cols) + size_t(x)];
            if (slot != 0) spanOverlapOrOob = true;
            slot = 1;
        }
    }
    bool coverageExact = !spanOverlapOrOob;
    for (int y = 0; y < rows && coverageExact; ++y) {
        for (int x = 0; x < cols; ++x) {
            const float a = fastGrid[size_t(y) * stride + size_t(x)];
            const float b = fastGrid[size_t(y) * stride + size_t(x + 1)];
            const float c = fastGrid[size_t(y + 1) * stride + size_t(x + 1)];
            const float d = fastGrid[size_t(y + 1) * stride + size_t(x)];
            const bool shouldFill = (a > 0 || b > 0 || c > 0 || d > 0);
            if (shouldFill != (covered[size_t(y) * size_t(cols) + size_t(x)] != 0)) {
                coverageExact = false;
                break;
            }
        }
    }
    Check(coverageExact, "CollectContourFillSpans covers exact same filled cells with zero overlap/OOB");
    Check(rawFilledCells > 0 && spans.size() * 4 < rawFilledCells,
        "CollectContourFillSpans reduces DrawFilledRect count by >4x on humanoid silhouette");
    std::printf("[V3Batch3PerfRefineSelfTest] HitboxContour fill spans: %zu spans vs %zu raw cells (%.1fx reduction)\n",
        spans.size(), rawFilledCells, spans.empty() ? 0.0 : double(rawFilledCells) / double(spans.size()));

        // Edge cases: invalid dimensions, non-finite minX/minY, NaN/huge radius circles,
        // float32 ULP-collapse boundary radius (2^24), and checkerboard cells.
        {
            std::vector<float> edgeGrid;
            FillContourSdfGrid(circles, minX, minY, 0.0f, cols, rows, edgeGrid);
            Check(edgeGrid.empty(), "FillContourSdfGrid clears output on non-positive step");
            FillContourSdfGrid(circles, minX, minY, step, 0, rows, edgeGrid);
            Check(edgeGrid.empty(), "FillContourSdfGrid clears output on cols==0");
            FillContourSdfGrid(circles, std::numeric_limits<float>::quiet_NaN(), minY, step, 4, 4, edgeGrid);
            Check(edgeGrid.empty(), "FillContourSdfGrid clears output safely on NaN minX (no INT_MIN OOB write)");
            FillContourSdfGrid(circles, minX, std::numeric_limits<float>::infinity(), step, 4, 4, edgeGrid);
            Check(edgeGrid.empty(), "FillContourSdfGrid clears output safely on +Inf minY");

            std::vector<ContourScreenCircle> badCircles = {
                { { std::numeric_limits<float>::quiet_NaN(), 0.0f }, 10.0f },
                { { 0.0f, 0.0f }, -5.0f },
                { { 5.0f, 5.0f }, 1e20f }, // triggers std::hypot overflow-safe fallback
            };
            FillContourSdfGrid(badCircles, 0.0f, 0.0f, 2.0f, 4, 4, edgeGrid);
            Check(edgeGrid.size() == 25 && edgeGrid[0] > 0.0f,
                "FillContourSdfGrid ignores NaN/negative radii and falls back safely on 1e20f radius");

            // Large radius 2^24 where float32 ULP == 2.0f so (r + 1.05 * 0.5f) rounds back to r.
            // Without the ULP-margin check, fastMetric would stay true and prune boundary vertices
            // at dist >= r (x=7, x=8), leaving -FLT_MAX instead of accurate std::hypot SDF values.
            const std::vector<ContourScreenCircle> ulpCircle = {
                { { 16777216.0f, 0.0f }, 16777216.0f },
            };
            FillContourSdfGrid(ulpCircle, -4.0f, -2.0f, 0.5f, 16, 8, edgeGrid);
            // Bounding box starts at x0 = floor((0 - (-4)) / 0.5) - 1 = 7.
            // At y=4 (py=0.0f): x=10 is px=+1.0f (SDF == +1.0f),
            // x=8 is px=0.0f (dist == r -> SDF == 0.0f), x=7 is px=-0.5f (rounds to -2^24 -> SDF == 0.0f).
            const size_t ulpStride = 17;
            const float valInside = edgeGrid[4 * ulpStride + 10];
            const float valBoundary = edgeGrid[4 * ulpStride + 8];
            const float valAdjacent = edgeGrid[4 * ulpStride + 7];
            Check(Near(valInside, 1.0f, 1e-3f) && Near(valBoundary, 0.0f, 1e-3f) && Near(valAdjacent, 0.0f, 1e-3f),
                "FillContourSdfGrid falls back to std::hypot when radius ULP collapses r + 1.05*step margin");

            // Checkerboard alternating positive vertices (row 0: + - + - +) -> verify exact spans.
            std::vector<float> checker(3 * 5, -1.0f); // cols=4, rows=2, stride=5
            checker[0] = 1.0f; // cell (0,0) filled
            checker[4] = 1.0f; // cell (3,0) filled (cells 1,2 empty!)
            std::vector<ContourFillSpan> cSpans;
            CollectContourFillSpans(checker, 4, 2, cSpans);
            Check(cSpans.size() == 2 &&
                  cSpans[0].y == 0 && cSpans[0].x0 == 0 && cSpans[0].x1 == 1 &&
                  cSpans[1].y == 0 && cSpans[1].x0 == 3 && cSpans[1].x1 == 4,
                  "CollectContourFillSpans handles disjoint single-cell runs cleanly");
        }
}

} // namespace

int main() {
    TestZeroCopyConsumptionFramePayload();
    TestSkeletonIdentityWithOverrides();
    TestEmbreeTraceBatchSimd8();
    TestHitboxContourGridAndSpans();
    Check(g_productionReads == 0, "Offline Batch 3 self-test performed zero production DMA reads");
    std::printf("V3Batch3PerfRefineSelfTest: %d/%d checks passed (%d failures).\n",
        g_checks - g_failures, g_checks, g_failures);
    return g_failures ? 1 : 0;
}
