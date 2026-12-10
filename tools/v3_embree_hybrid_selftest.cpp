#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "Game/BarrierGeometry.hpp"
#include "Game/EmbreeWorldScene.hpp"
#include "Game/HybridRayConfluence.hpp"
#include "Game/PreAimState.hpp"
#include "Game/RayDecision.hpp"
#include "Game/RayRuntime.hpp"
#include "Game/TargetSolutionTypes.hpp"
#include "Game/TrajectoryRayPlanner.hpp"
#include "Game/V3Raycast.hpp"
#include "config/RayBackendMigration.hpp"
#include "config/UiPreferences.hpp"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {
std::string g_testConfigDir;
}

namespace OW::Config {
std::string ConfigDirectoryPath() {
    return g_testConfigDir;
}
}

Memory::~Memory() {}

namespace {

int Fail(const std::string& msg) {
    std::cerr << "FAIL: " << msg << '\n';
    return EXIT_FAILURE;
}

void AppendQuad(std::vector<OW::Vector3>& verts,
                std::vector<uint32_t>& indices,
                const OW::Vector3& p0,
                const OW::Vector3& p1,
                const OW::Vector3& p2,
                const OW::Vector3& p3) {
    const uint32_t base = static_cast<uint32_t>(verts.size());
    verts.push_back(p0);
    verts.push_back(p1);
    verts.push_back(p2);
    verts.push_back(p3);
    indices.push_back(base + 0);
    indices.push_back(base + 1);
    indices.push_back(base + 2);
    indices.push_back(base + 0);
    indices.push_back(base + 2);
    indices.push_back(base + 3);
}

void AppendAxisAlignedBox(std::vector<OW::Vector3>& verts,
                          std::vector<uint32_t>& indices,
                          const OW::Vector3& bmin,
                          const OW::Vector3& bmax) {
    const OW::Vector3 v000(bmin.X, bmin.Y, bmin.Z);
    const OW::Vector3 v100(bmax.X, bmin.Y, bmin.Z);
    const OW::Vector3 v110(bmax.X, bmax.Y, bmin.Z);
    const OW::Vector3 v010(bmin.X, bmax.Y, bmin.Z);
    const OW::Vector3 v001(bmin.X, bmin.Y, bmax.Z);
    const OW::Vector3 v101(bmax.X, bmin.Y, bmax.Z);
    const OW::Vector3 v111(bmax.X, bmax.Y, bmax.Z);
    const OW::Vector3 v011(bmin.X, bmax.Y, bmax.Z);

    AppendQuad(verts, indices, v000, v100, v110, v010);  // -Z
    AppendQuad(verts, indices, v101, v001, v011, v111);  // +Z
    AppendQuad(verts, indices, v001, v000, v010, v011);  // -X
    AppendQuad(verts, indices, v100, v101, v111, v110);  // +X
    AppendQuad(verts, indices, v010, v110, v111, v011);  // +Y
    AppendQuad(verts, indices, v001, v101, v100, v000);  // -Y
}

// ----------------------------------------------------------------------------
// 1. 4-Mode Visibility Mutual Exclusion & v1/v2/v3/v4 Preference Migration
// ----------------------------------------------------------------------------
bool TestFourModeVisibilityContract() {
    using namespace OW;
    using namespace UI::Preferences;

    constexpr uint64_t kMask = 0x0690000000000055ull;
    if (ResolveVisibilityPolicyFromMode(0, BarrierPolicy::WaitBarrierDrop, kMask) != VisibilityPolicy::Lite)
        return false;
    if (ResolveVisibilityPolicyFromMode(1, BarrierPolicy::WaitBarrierDrop, kMask) != VisibilityPolicy::Vision)
        return false;
    if (ResolveVisibilityPolicyFromMode(2, BarrierPolicy::IgnoreBarrier, kMask) != VisibilityPolicy::RayWorld)
        return false;
    if (ResolveVisibilityPolicyFromMode(2, BarrierPolicy::WaitBarrierDrop, kMask) != VisibilityPolicy::RayWorldAndBarrier)
        return false;
    if (ResolveVisibilityPolicyFromMode(3, BarrierPolicy::IgnoreBarrier, kMask) != VisibilityPolicy::HybridEmbreeWorld)
        return false;
    if (ResolveVisibilityPolicyFromMode(3, BarrierPolicy::WaitBarrierDrop, 0) != VisibilityPolicy::HybridEmbreeWorld)
        return false;
    if (ResolveVisibilityPolicyFromMode(3, BarrierPolicy::WaitBarrierDrop, kMask) != VisibilityPolicy::HybridEmbreeWorldAndBarrier)
        return false;

    if (!IsEngineBarrierPolicy(VisibilityPolicy::RayWorldAndBarrier) ||
        !IsEngineBarrierPolicy(VisibilityPolicy::HybridEmbreeWorldAndBarrier) ||
        IsEngineBarrierPolicy(VisibilityPolicy::HybridEmbreeWorld) ||
        IsEngineBarrierPolicy(VisibilityPolicy::Lite)) {
        return false;
    }

    // Schema v3 must keep rejecting mode=3; schema v4 accepts 0..3 and rejects 4.
    int outMode = -1;
    if (MigrateVisibilityMode(3, true, 3, false, 0, outMode))
        return false;
    if (!MigrateVisibilityMode(4, true, 3, false, 0, outMode) || outMode != 3)
        return false;
    if (MigrateVisibilityMode(4, true, 4, false, 0, outMode))
        return false;

    // Runtime ActiveVisibilityMode / ActiveRayBackend / ActiveUsesEmbree projections.
    ResetForTesting();
    SetActiveVisibilityMode(static_cast<int>(VisibilityMode::Lite));
    if (ActiveVisibilityMode() != 0 || ActiveRayBackend() != 0 || ActiveUsesEmbree()) return false;

    SetActiveVisibilityMode(static_cast<int>(VisibilityMode::Vision));
    if (ActiveVisibilityMode() != 1 || ActiveRayBackend() != 0 || ActiveUsesEmbree()) return false;

    SetActiveVisibilityMode(static_cast<int>(VisibilityMode::Ray));
    if (ActiveVisibilityMode() != 2 || ActiveRayBackend() != 1 || ActiveUsesEmbree()) return false;

    SetActiveVisibilityMode(static_cast<int>(VisibilityMode::HybridEmbree));
    if (ActiveVisibilityMode() != 3 || ActiveRayBackend() != 1 || !ActiveUsesEmbree()) return false;

    // Round-trip save/load for Mode 3 (HybridEmbree) on schema v4.
    if (!Load(0)) return false;
    SetActiveVisibilityMode(static_cast<int>(VisibilityMode::HybridEmbree));
    if (!Save()) return false;
    ResetForTesting();
    if (!Load(0)) return false;
    if (ActiveVisibilityMode() != 3 || ActiveRayBackend() != 1 || !ActiveUsesEmbree()) return false;

    return true;
}

// ----------------------------------------------------------------------------
// 2. Static Embree x Dynamic Collider Confluence Truth Table
// ----------------------------------------------------------------------------
bool TestHybridConfluenceTruthTable() {
    using namespace OW;
    using namespace OW::HybridRay;

    auto makeStaticHit = [](bool hit, float frac) {
        EmbreeWorld::StaticRayHit h{};
        h.valid = true;
        h.hit = hit;
        h.fraction = hit ? frac : 1.0f;
        h.hitPosition = Vector3(1.0f, 2.0f, 3.0f);
        h.hitNormal = Vector3(0.0f, 0.0f, -1.0f);
        h.hasHitNormal = hit;
        h.latencyUs = 2;
        return h;
    };

    // Case 1: Static wall occluded -> hard short-circuit, zero Unicorn queries, even if entityVis==true.
    {
        HybridConfluenceInput in{};
        in.embreeMapLoaded = true;
        in.embreeStaticHit = makeStaticHit(true, 0.42f);
        in.unicornAttached = true;
        in.unicornSceneBound = true;
        in.hasUnicornVerdict = true;
        in.unicornDecision.world = RayDecisionStatus::Clear;
        in.entityVis = true;
        const auto r = ResolveHybridConfluence(in);
        if (!r.staticWorldBlocked || r.shouldQueryUnicornDynamic || r.allowsSelection || r.allowsAutoFire ||
            r.hitKind != TraceHitKind::World || r.decision.world != RayDecisionStatus::Occluded ||
            std::fabs(r.decision.fraction - 0.42f) > 1e-4f) {
            return false;
        }
    }

    // Case 2: Static Clear + Unicorn Fresh Occluded -> DynamicWorld (door / payload / Mei wall) blocks!
    {
        HybridConfluenceInput in{};
        in.embreeMapLoaded = true;
        in.embreeStaticHit = makeStaticHit(false, 1.0f);
        in.unicornAttached = true;
        in.unicornSceneBound = true;
        in.hasUnicornVerdict = true;
        in.unicornDecision.world = RayDecisionStatus::Occluded;
        in.unicornDecision.fraction = 0.65f;
        in.unicornDecision.ageMs = 5;
        in.entityVis = true;
        const auto r = ResolveHybridConfluence(in);
        if (r.staticWorldBlocked || !r.dynamicWorldBlocked || !r.shouldQueryUnicornDynamic ||
            r.allowsSelection || r.allowsAutoFire || r.hitKind != TraceHitKind::DynamicWorld ||
            r.decision.world != RayDecisionStatus::Occluded) {
            return false;
        }
    }

    // Case 3: Static Clear + Analytic Barrier (WaitBarrierDrop) -> immediate Barrier block, zero Unicorn.
    {
        HybridConfluenceInput in{};
        in.embreeMapLoaded = true;
        in.embreeStaticHit = makeStaticHit(false, 1.0f);
        in.unicornAttached = true;
        in.unicornSceneBound = true;
        in.barrierCheckRequired = true;
        in.analyticBarrierBlocked = true;
        in.entityVis = true;
        const auto r = ResolveHybridConfluence(in);
        if (!r.barrierBlocked || r.shouldQueryUnicornDynamic || r.allowsSelection || r.allowsAutoFire ||
            r.hitKind != TraceHitKind::Barrier || r.decision.barrier != RayDecisionStatus::Occluded) {
            return false;
        }
    }

    // Case 4: Static Clear + Unicorn Vacuum + entityVis==false (suspected door/payload/Mei wall)
    //         -> strictly hold selection & fire until Unicorn confirms!
    {
        HybridConfluenceInput in{};
        in.embreeMapLoaded = true;
        in.embreeStaticHit = makeStaticHit(false, 1.0f);
        in.unicornAttached = true;
        in.unicornSceneBound = true;
        in.hasUnicornVerdict = false;
        in.entityVis = false;
        const auto r = ResolveHybridConfluence(in);
        if (!r.shouldQueryUnicornDynamic || r.allowsSelection || r.allowsAutoFire ||
            r.decision.world != RayDecisionStatus::Unknown) {
            return false;
        }
    }

    // Case 5: Static Clear + Unicorn Vacuum + entityVis==true -> instant tracking/selection;
    //         requireStrictDynamicAutoFire controls whether fire waits for Unicorn.
    {
        HybridConfluenceInput in{};
        in.embreeMapLoaded = true;
        in.embreeStaticHit = makeStaticHit(false, 1.0f);
        in.unicornAttached = true;
        in.unicornSceneBound = true;
        in.hasUnicornVerdict = false;
        in.entityVis = true;
        in.requireStrictDynamicAutoFire = false;
        const auto rFast = ResolveHybridConfluence(in);
        if (!rFast.shouldQueryUnicornDynamic || !rFast.allowsSelection || !rFast.allowsAutoFire ||
            rFast.decision.world != RayDecisionStatus::Clear) {
            return false;
        }
        in.requireStrictDynamicAutoFire = true;
        const auto rStrict = ResolveHybridConfluence(in);
        if (!rStrict.allowsSelection || rStrict.allowsAutoFire) {
            return false;
        }

        // Case 5b: Static Clear + Unicorn Vacuum + entityVis==true + Engine Barrier Vacuum ->
        // must classify hitKind == TraceHitKind::Unknown (consistent with Case 6) and block auto-fire.
        in.requireStrictDynamicAutoFire = false;
        in.barrierCheckRequired = true;
        in.hasEngineBarrierVerdict = true;
        in.engineBarrierDecision.world = RayDecisionStatus::Stale;
        const auto rBarVac = ResolveHybridConfluence(in);
        if (!rBarVac.allowsSelection || rBarVac.allowsAutoFire ||
            rBarVac.hitKind != TraceHitKind::Unknown) {
            return false;
        }
    }

    // Case 6: Static Clear + Unicorn Fresh Clear + Engine Barrier Vacuum -> selection allowed, fire blocked!
    {
        HybridConfluenceInput in{};
        in.embreeMapLoaded = true;
        in.embreeStaticHit = makeStaticHit(false, 1.0f);
        in.unicornAttached = true;
        in.unicornSceneBound = true;
        in.hasUnicornVerdict = true;
        in.unicornDecision.world = RayDecisionStatus::Clear;
        in.unicornDecision.ageMs = 8;
        in.barrierCheckRequired = true;
        in.analyticBarrierBlocked = false;
        in.hasEngineBarrierVerdict = true;
        in.engineBarrierDecision.world = RayDecisionStatus::Stale;
        in.entityVis = true;
        const auto r = ResolveHybridConfluence(in);
        if (!r.allowsSelection || r.allowsAutoFire || r.hitKind != TraceHitKind::Unknown) {
            return false;
        }
    }

    // Case 7: Map .tri missing -> transparent fallback to Unicorn.
    {
        HybridConfluenceInput in{};
        in.embreeMapLoaded = false;
        in.unicornAttached = true;
        in.unicornSceneBound = true;
        in.hasUnicornVerdict = true;
        in.unicornDecision.world = RayDecisionStatus::Clear;
        in.unicornDecision.ageMs = 12;
        const auto r = ResolveHybridConfluence(in);
        if (r.usedEmbree || !r.usedUnicornFallback || !r.shouldQueryUnicornDynamic ||
            !r.allowsSelection || !r.allowsAutoFire) {
            return false;
        }
    }

    // Case 8: Unicorn detached + Embree loaded -> graceful static+barrier mode if allowed.
    {
        HybridConfluenceInput in{};
        in.embreeMapLoaded = true;
        in.embreeStaticHit = makeStaticHit(false, 1.0f);
        in.unicornAttached = false;
        in.unicornSceneBound = false;
        in.allowEmbreeOnlyWhenUnicornDetached = true;
        const auto rAllowed = ResolveHybridConfluence(in);
        if (!rAllowed.allowsSelection || !rAllowed.allowsAutoFire || rAllowed.shouldQueryUnicornDynamic) {
            return false;
        }
        in.allowEmbreeOnlyWhenUnicornDetached = false;
        const auto rStrict = ResolveHybridConfluence(in);
        if (rStrict.allowsSelection || rStrict.allowsAutoFire ||
            rStrict.decision.world != RayDecisionStatus::Unavailable) {
            return false;
        }
    }

    return true;
}

// ----------------------------------------------------------------------------
// 3. OWTR v1 Validation + 5 Live Practice Range Control Rays Exact Parity
// ----------------------------------------------------------------------------
bool TestOwtrLoaderAndLivePracticeRangeParity(const std::string& batchMapsDir) {
    using namespace OW;

    // 3a. Error handling on invalid OWTR files.
    EmbreeWorld::EmbreeWorldScene badScene;
    std::string err;
    const std::string badPath = g_testConfigDir + "/corrupt.tri";
    {
        std::ofstream f(badPath, std::ios::binary | std::ios::trunc);
        f.write("BAD!0123456789ab", 16);
    }
    if (badScene.LoadOwtrFile(badPath, 0x9999, {}, &err) || err.empty()) {
        std::cerr << "  expected corrupt OWTR magic rejection\n";
        return false;
    }

    // NaN vertex rejection on raw triangle loader.
    std::vector<Vector3> nanVerts{{std::numeric_limits<float>::quiet_NaN(), 0, 0}, {1, 0, 0}, {0, 1, 0}};
    std::vector<uint32_t> triIdx{0, 1, 2};
    if (badScene.LoadFromTriangles(nanVerts, triIdx, 1, "nan-test", &err)) {
        std::cerr << "  expected NaN vertex rejection\n";
        return false;
    }

    // 3b. Real Practice Range OWTR v1 `.tri` load + 5 live control rays.
    const std::string prPath = batchMapsDir + "/0688_practice_range.tri";
    if (!std::filesystem::exists(prPath)) {
        std::cerr << "  Practice Range .tri missing at: " << prPath << '\n';
        return false;
    }

    EmbreeWorld::EmbreeWorldScene prScene;
    if (!prScene.LoadMapByIndex(0x0688, batchMapsDir, &err)) {
        std::cerr << "  LoadMapByIndex(0x0688) failed: " << err << '\n';
        return false;
    }
    const auto meta = prScene.Metadata();
    if (meta.vertexCount != 192633u || meta.triangleCount != 324880u || meta.mapIndex != 0x0688u) {
        std::cerr << "  Unexpected Practice Range mesh counts: V=" << meta.vertexCount
                  << " T=" << meta.triangleCount << '\n';
        return false;
    }

    const auto snap = prScene.Snapshot();
    struct ControlRay {
        const char* name;
        Vector3 start;
        Vector3 end;
        float liveFraction;
    };
    const ControlRay controlRays[] = {
        {"world-155284-blocked-6784", {42.60547f, 4.0000305f, 7.7929688f}, {59.47168f, -0.5070807f, 14.854492f}, 0.304232895f},
        {"cn-final-control",          {47.9277f, 2.50002f, 22.695299f},    {34.126801f, 3.4679f, 22.9128f},      0.254344f},
        {"cn-vis-ctl-center",         {47.9277f, 2.50002f, 22.695299f},    {34.242199f, 2.8f, 22.9727f},         0.256293f},
        {"lab-range-control",         {53.1973f, 2.55101f, 20.561501f},    {34.130001f, 3.48049f, 22.912399f},   0.467529f},
        {"snap-ctl",                  {64.494087f, 8.745674f, 2.789315f},  {34.1269f, 3.8234f, 22.9133f},        0.393216f},
    };

    for (const auto& cr : controlRays) {
        const auto hit = snap->TraceSegment(cr.start, cr.end);
        const bool occ = snap->IsSegmentOccluded(cr.start, cr.end);
        const float delta = std::fabs(hit.fraction - cr.liveFraction);
        std::cout << "  [PR-PARITY] " << cr.name
                  << " live=" << std::fixed << std::setprecision(7) << cr.liveFraction
                  << " embree=" << hit.fraction
                  << " delta=" << std::scientific << std::setprecision(2) << delta
                  << " normal=(" << std::fixed << std::setprecision(2)
                  << hit.hitNormal.X << "," << hit.hitNormal.Y << "," << hit.hitNormal.Z << ")"
                  << " lat=" << hit.latencyUs << "us\n";
        if (!hit.valid || !hit.hit || !occ || !hit.hasHitNormal || delta > 1e-5f) {
            std::cerr << "  Parity check failed for " << cr.name << '\n';
            return false;
        }
    }

    // 3c. Dynamic entity exclusion regression: spawn doors, yellow one-way spawn barriers,
    //     and payloads MUST NOT be baked into static .tri geometry.
    struct ClearRay {
        const char* name;
        Vector3 start;
        Vector3 end;
    };
    const ClearRay prSpawnRays[] = {
        {"pr-spawn-front-exit",      {52.1f, 2.5f, 32.0f}, {52.1f, 2.5f, 20.0f}},
        {"pr-spawn-right-exit",      {55.0f, 2.5f, 38.2f}, {63.5f, 2.5f, 38.2f}},
        {"pr-spawn-upper-left-exit", {47.0f, 8.2f, 35.0f}, {41.0f, 8.2f, 25.0f}},
    };
    for (const auto& r : prSpawnRays) {
        const auto hit = snap->TraceSegment(r.start, r.end);
        if (!hit.valid || hit.hit || snap->IsSegmentOccluded(r.start, r.end)) {
            std::cerr << "  Dynamic spawn door leaked into Practice Range static mesh on " << r.name
                      << " (frac=" << hit.fraction << ")\n";
            return false;
        }
    }

    // King's Row (0x00D4): attacker spawn exits + initial payload position must be static-clear.
    if (std::filesystem::exists(batchMapsDir + "/00D4_kings_row.tri")) {
        EmbreeWorld::EmbreeWorldScene krScene;
        if (!krScene.LoadMapByIndex(0x00D4, batchMapsDir, &err)) {
            std::cerr << "  LoadMapByIndex(0x00D4) failed: " << err << '\n';
            return false;
        }
        const auto krSnap = krScene.Snapshot();
        const ClearRay krRays[] = {
            {"kr-atk-spawn-main",       {-3.5f, 2.5f, 24.0f},   {-3.5f, 2.5f, 12.0f}},
            {"kr-atk-spawn-upper",      {-3.7f, 15.0f, 24.0f},  {-3.7f, 15.0f, 12.0f}},
            {"kr-atk-spawn-right",      {11.0f, 7.0f, 25.0f},   {11.0f, 7.0f, 15.0f}},
            {"kr-payload-start",        {-17.6f, 1.5f, -49.0f}, {-17.6f, 1.5f, -42.0f}},
            {"kr-spawn-chandelier-prop", {-4.0f, 10.0f, 31.4f}, {1.5f, 10.0f, 31.4f}},
        };
        for (const auto& r : krRays) {
            const auto hit = krSnap->TraceSegment(r.start, r.end);
            if (!hit.valid || hit.hit || krSnap->IsSegmentOccluded(r.start, r.end)) {
                std::cerr << "  Dynamic door/barrier/payload leaked into King's Row static mesh on " << r.name
                          << " (frac=" << hit.fraction << ")\n";
                return false;
            }
        }
    }

    // Ilios (0x066D): dropship spawn doors + yellow one-way barriers must be static-clear.
    if (std::filesystem::exists(batchMapsDir + "/066D_ilios.tri")) {
        EmbreeWorld::EmbreeWorldScene iliosScene;
        if (!iliosScene.LoadMapByIndex(0x066D, batchMapsDir, &err)) {
            std::cerr << "  LoadMapByIndex(0x066D) failed: " << err << '\n';
            return false;
        }
        const auto iliosSnap = iliosScene.Snapshot();
        const ClearRay iliosRays[] = {
            {"ilios-spawn-1",      {268.3f, -15.5f, -92.0f}, {268.3f, -15.5f, -104.0f}},
            {"ilios-spawn-2",      {-154.7f, 4.5f, -89.0f},  {-154.7f, 4.5f, -101.0f}},
            {"ilios-foliage-425A", {-172.0f, -1.2f, -57.7f}, {-169.8f, -1.2f, -57.7f}},
        };
        for (const auto& r : iliosRays) {
            const auto hit = iliosSnap->TraceSegment(r.start, r.end);
            if (!hit.valid || hit.hit || iliosSnap->IsSegmentOccluded(r.start, r.end)) {
                std::cerr << "  Dynamic spawn door/barrier/foliage leaked into Ilios static mesh on " << r.name
                          << " (frac=" << hit.fraction << ")\n";
                return false;
            }
        }
    }

    // Busan (0x07E2): ContactSet physics panel 0x296A (5.34m sheet) must be static-clear.
    if (std::filesystem::exists(batchMapsDir + "/07E2_busan.tri")) {
        EmbreeWorld::EmbreeWorldScene busanScene;
        if (!busanScene.LoadMapByIndex(0x07E2, batchMapsDir, &err)) {
            std::cerr << "  LoadMapByIndex(0x07E2) failed: " << err << '\n';
            return false;
        }
        const auto busanSnap = busanScene.Snapshot();
        const ClearRay busanRays[] = {
            {"busan-contactset-panel-296A", {201.8f, 9.1f, 210.2f}, {201.8f, 9.1f, 211.6f}},
        };
        for (const auto& r : busanRays) {
            const auto hit = busanSnap->TraceSegment(r.start, r.end);
            if (!hit.valid || hit.hit || busanSnap->IsSegmentOccluded(r.start, r.end)) {
                std::cerr << "  Dynamic ContactSet prop leaked into Busan static mesh on " << r.name
                          << " (frac=" << hit.fraction << ")\n";
                return false;
            }
        }
    }
    return true;
}

// ----------------------------------------------------------------------------
// 4. Hitbox Center + Edge-Point (Multipoint) Detection
// ----------------------------------------------------------------------------
bool TestHitboxMultipointEdgeDetection() {
    using namespace OW;
    using namespace OW::HybridRay;

    // Scene: Shooter at (0, 1.5, 0). Wall covers X <= 0.03 at Z = 5 (height Y in [0, 4]).
    // Target head sphere capsule at (0.0, 1.5, 10.0), radius = 0.22m:
    //   - Center (0.0, 1.5, 10.0) hits the wall at X = 0.0 <= 0.03 (BLOCKED).
    //   - Right edge at X ~= +0.137m passes X = +0.068m at Z = 5 (CLEAR!).
    std::vector<Vector3> verts;
    std::vector<uint32_t> indices;
    AppendAxisAlignedBox(verts, indices, Vector3(-10.0f, 0.0f, 4.9f), Vector3(0.03f, 4.0f, 5.1f));

    EmbreeWorld::EmbreeWorldScene scene;
    if (!scene.LoadFromTriangles(verts, indices, 0x1001, "multipoint-wall"))
        return false;
    const auto snap = scene.Snapshot();

    const Vector3 eye(0.0f, 1.5f, 0.0f);
    V3Raycast::WorldShape head{};
    head.a = Vector3(0.0f, 1.46f, 10.0f);
    head.b = Vector3(0.0f, 1.54f, 10.0f);
    head.radius = 0.22f;
    head.mappedBone = 17;
    head.critical = ModelShapes::CriticalState::Critical;

    // Verify all generated points lie strictly inside the capsule.
    const auto mpSet = GenerateCapsuleMultipoints(head, eye, true, 0.85f, true);
    if (mpSet.count < 7) return false;
    for (size_t i = 0; i < mpSet.count; ++i) {
        if (!IsPointInsideWorldShape(mpSet.points[i].position, head, 0.98f)) {
            std::cerr << "  Generated multipoint escaped capsule interior!\n";
            return false;
        }
    }

    // Center is occluded, right edge is exposed!
    const std::array<V3Raycast::WorldShape, 1> shapes{head};
    const auto res = ProbeBoneMultipoints(*snap, eye, shapes, Vector3(0.0f, 1.5f, 10.0f), true, {}, 0.85f, true);
    if (!res.anyVisible || res.centerVisible || !res.usedEdgePoint ||
        res.bestAimPoint.X <= 0.06f || res.staticBlockedPoints == 0 || res.visiblePoints == 0) {
        std::cerr << "  Multipoint edge detection failed: anyVis=" << res.anyVisible
                  << " centerVis=" << res.centerVisible
                  << " usedEdge=" << res.usedEdgePoint
                  << " bestX=" << res.bestAimPoint.X << '\n';
        return false;
    }

    // Now place a dynamic enemy barrier blocking the exposed right edge too!
    const auto barrierFn = [](const Vector3&, const Vector3& pt) {
        return pt.X > 0.0f;  // Enemy shield covers X > 0
    };
    const auto blockedByBarrier = ProbeBoneMultipoints(
        *snap, eye, shapes, Vector3(0.0f, 1.5f, 10.0f), true, barrierFn, 0.85f, true);
    if (blockedByBarrier.anyVisible || blockedByBarrier.barrierBlockedPoints == 0) {
        std::cerr << "  Expected dynamic barrier callback to reject exposed edge points!\n";
        return false;
    }

    // Fast-path: unobstructed head at X = +2.0 -> returns Center in 1 ray!
    V3Raycast::WorldShape openHead = head;
    openHead.a.X = 2.0f;
    openHead.b.X = 2.0f;
    const std::array<V3Raycast::WorldShape, 1> openShapes{openHead};
    const auto openRes = ProbeBoneMultipoints(*snap, eye, openShapes, Vector3(2.0f, 1.5f, 10.0f), true, {}, 0.85f, false);
    if (!openRes.anyVisible || !openRes.centerVisible || openRes.usedEdgePoint || openRes.testedPoints != 1) {
        std::cerr << "  Expected 1-ray center fast-path for unobstructed head!\n";
        return false;
    }

    // Head-glitch test: low cover wall up to Y = 1.56m at Z = 5, head centered at Y = 1.50m, radius = 0.22m.
    // Center ray passes Y = 1.50 (blocked), Top edge at Y >= 1.60 passes Y >= 1.58 at Z = 5 (CLEAR!).
    std::vector<Vector3> hgVerts;
    std::vector<uint32_t> hgIdx;
    AppendAxisAlignedBox(hgVerts, hgIdx, Vector3(-10.0f, 0.0f, 4.9f), Vector3(10.0f, 1.56f, 5.1f));
    EmbreeWorld::EmbreeWorldScene hgScene;
    if (!hgScene.LoadFromTriangles(hgVerts, hgIdx, 0x1002, "headglitch"))
        return false;
    const auto hgRes = ProbeBoneMultipoints(*hgScene.Snapshot(), eye, shapes, Vector3(0.0f, 1.5f, 10.0f), true, {}, 0.90f, false);
    if (!hgRes.anyVisible || hgRes.centerVisible || !hgRes.usedEdgePoint || hgRes.bestAimPoint.Y <= 1.60f) {
        std::cerr << "  Head-glitch Top edge detection failed! bestY=" << hgRes.bestAimPoint.Y << '\n';
        return false;
    }

    // Elongated vertical torso capsule peeking over low cover (Y = 1.44m at Z = 5 -> shadow Y = 1.38m at Z = 10).
    // Torso axis spans Y in [0.80, 1.40], radius = 0.25m: center (1.10m) is blocked, upper-segment
    // Top edge must detect the exposed upper chest while staying strictly inside the capsule.
    std::vector<Vector3> torsoVerts;
    std::vector<uint32_t> torsoIdx;
    AppendAxisAlignedBox(torsoVerts, torsoIdx, Vector3(-10.0f, 0.0f, 4.9f), Vector3(10.0f, 1.44f, 5.1f));
    EmbreeWorld::EmbreeWorldScene torsoScene;
    if (!torsoScene.LoadFromTriangles(torsoVerts, torsoIdx, 0x1003, "torso-cover"))
        return false;
    V3Raycast::WorldShape torso{};
    torso.a = Vector3(0.0f, 0.80f, 10.0f);
    torso.b = Vector3(0.0f, 1.40f, 10.0f);
    torso.radius = 0.25f;
    torso.mappedBone = 3;
    const std::array<V3Raycast::WorldShape, 1> torsoShapes{torso};
    const auto torsoRes = ProbeBoneMultipoints(*torsoScene.Snapshot(), eye, torsoShapes, Vector3(0.0f, 1.10f, 10.0f), false, {}, 0.78f, false);
    if (!torsoRes.anyVisible || torsoRes.centerVisible || !torsoRes.usedEdgePoint ||
        !IsPointInsideWorldShape(torsoRes.bestAimPoint, torso, 0.98f)) {
        std::cerr << "  Elongated torso upper-cover multipoint failed! anyVis=" << torsoRes.anyVisible
                  << " bestY=" << torsoRes.bestAimPoint.Y << '\n';
        return false;
    }

    // Scaled hitbox compatibility (e.g. 50% hitbox scale): multipoints generated from scaled
    // capsule MUST pass V3Raycast::TraceNative at hitboxScalePercent = 50%!
    {
        V3Raycast::WorldShape scaledHead = head;
        scaledHead.radius = head.radius * 0.50f;
        const std::array<V3Raycast::WorldShape, 1> scaledShapes{scaledHead};
        const auto scaledRes = ProbeBoneMultipoints(*snap, eye, scaledShapes, Vector3(0.0f, 1.5f, 10.0f), true, {}, 0.78f, false);
        if (!scaledRes.anyVisible || !scaledRes.usedEdgePoint) {
            std::cerr << "  50% scaled head multipoint failed to find exposed right edge!\n";
            return false;
        }
        const Vector3 rayDir = scaledRes.bestAimPoint - eye;
        V3Raycast::Query q{eye, rayDir, rayDir.Size() + 0.5f, 0.0f, 50.0f};
        const auto traceHit = V3Raycast::TraceNative(q, shapes);
        if (traceHit.status != V3Raycast::Status::Hit) {
            std::cerr << "  50% scaled multipoint edge failed V3Raycast::TraceNative (status="
                      << V3Raycast::StatusName(traceHit.status) << ")!\n";
            return false;
        }
    }

    return true;
}

// ----------------------------------------------------------------------------
// 5. Bilateral Corner / Peek-Distance Bisection Solver
// ----------------------------------------------------------------------------
bool TestBilateralCornerPeekDistanceSolver() {
    using namespace OW;
    using namespace OW::HybridRay;

    // 5a. Clean corner at X = 0.0, Z = 5.0 (wall spans X in [-10, 0], Y in [0, 4]).
    //     Shooter at (0, 1.5, 0), target behind wall at (-1.2, 1.5, 10.0).
    //     Because eye=(0,1.5,0) and wall edge is at x=0, any point (x, 1.5, 10) becomes visible
    //     at EXACTLY x > 0.0 -> distanceToVisible = 1.200m!
    {
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        AppendAxisAlignedBox(verts, indices, Vector3(-10.0f, 0.0f, 4.95f), Vector3(0.0f, 4.0f, 5.05f));
        EmbreeWorld::EmbreeWorldScene scene;
        if (!scene.LoadFromTriangles(verts, indices, 0x2001, "l-corner")) return false;
        const auto snap = scene.Snapshot();

        const Vector3 eye(0.0f, 1.5f, 0.0f);
        const Vector3 target(-1.2f, 1.5f, 10.0f);
        const Vector3 vel(5.5f, 0.0f, 0.0f);  // Peeking out at 5.5 m/s toward +X
        const Vector3 camFwd(0.0f, 0.0f, 1.0f);

        PeekCornerConfig cfg{};
        cfg.maxLateralSearchMeters = 5.0f;
        cfg.probeVerticalCrest = false;
        const auto est = EstimatePeekCornerDistance(*snap, eye, target, vel, camFwd, cfg);
        const float expectedDist = 1.20f;
        const float expectedTtv = expectedDist / 5.5f;
        std::cout << "  [CORNER-L] dist=" << std::fixed << std::setprecision(4) << est.distanceToVisibleMeters
                  << "m (expected ~1.20m) ttv=" << est.timeToVisibleSec << "s side=" << PeekSideName(est.bestSide)
                  << " rays=" << est.raysCast << " lat=" << est.elapsedUs << "us\n";
        // Notice perpendicular to eye->target is tilted slightly (~6.8 deg) vs pure +X,
        // so velocity heading (+X) gives exact 1.20m while perp gives ~1.19m.
        if (!est.cornerFound || est.targetAlreadyVisible ||
            std::fabs(est.distanceToVisibleMeters - expectedDist) > 0.03f ||
            std::fabs(est.timeToVisibleSec - expectedTtv) > 0.02f ||
            !est.hasBlockingWallNormal) {
            return false;
        }
    }

    // 5b. Dead-end / Reachability Test:
    //     Front wall spans X in [-2.5, 0.0], Z = 5.0.
    //     Side barrier wall at X = -0.5, Z in [5.0, 12.0] blocks target from walking to +X!
    //     Target at (-1.2, 1.5, 10.0) can ONLY walk LEFT (-X) to X = -2.5 -> distance ~= 1.3m!
    //     Without reachability checking, the solver would falsely pick X = 0.0 (+1.2m) through the side wall!
    {
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        AppendAxisAlignedBox(verts, indices, Vector3(-2.5f, 0.0f, 4.95f), Vector3(0.0f, 4.0f, 5.05f));
        AppendAxisAlignedBox(verts, indices, Vector3(-0.55f, 0.0f, 5.0f), Vector3(-0.45f, 4.0f, 12.0f));
        EmbreeWorld::EmbreeWorldScene scene;
        if (!scene.LoadFromTriangles(verts, indices, 0x2002, "deadend-reachability")) return false;
        const auto snap = scene.Snapshot();

        const Vector3 eye(-1.2f, 1.5f, 0.0f);   // Directly in front of target -> perp is exact +/-X
        const Vector3 target(-1.2f, 1.5f, 10.0f);
        PeekCornerConfig cfg{};
        cfg.maxLateralSearchMeters = 5.0f;
        cfg.probeVerticalCrest = false;
        cfg.checkTargetReachability = true;
        const auto est = EstimatePeekCornerDistance(*snap, eye, target, Vector3{}, Vector3(0, 0, 1), cfg);
        std::cout << "  [CORNER-REACH] found=" << est.cornerFound
                  << " side=" << PeekSideName(est.bestSide)
                  << " dist=" << est.distanceToVisibleMeters
                  << " rightBlockedReach=" << est.right.blockedByReachability
                  << " leftDist=" << est.left.distanceToVisibleMeters
                  << " cornerX=" << est.exactCornerPoint.X << '\n';
        // With eye at (-1.2, 1.5, 0) and wall left edge at (-2.5, *, 5.0), the shadow boundary at Z=10
        // projects to x = -1.2 + 2*(-2.5 - (-1.2)) = -3.8 -> distance = 2.60m!
        // Right side (+X) hits the side wall at x = -0.55 (0.65m away) before emerging!
        if (!est.cornerFound || !est.right.blockedByReachability || est.right.found ||
            est.exactCornerPoint.X > -3.70f || std::fabs(est.distanceToVisibleMeters - 2.60f) > 0.04f) {
            return false;
        }
    }

    // 5c. Vertical Crest (High-ground / low-wall jump peek):
    //     Wide low wall spans X in [-20, 20], Y in [0, 2.0], Z = 5.0.
    //     Eye at (0, 1.5, 0), target at (0, 1.5, 10.0).
    //     Horizontal corners are 20m away (> maxLateralSearchMeters), while vertical crest
    //     at Z = 10 projects to Y = 1.5 + 2*(2.0 - 1.5) = 2.5 -> vertical distance = 1.00m!
    {
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        AppendAxisAlignedBox(verts, indices, Vector3(-20.0f, 0.0f, 4.95f), Vector3(20.0f, 2.0f, 5.05f));
        EmbreeWorld::EmbreeWorldScene scene;
        if (!scene.LoadFromTriangles(verts, indices, 0x2003, "vertical-crest")) return false;
        const auto snap = scene.Snapshot();

        PeekCornerConfig cfg{};
        cfg.maxLateralSearchMeters = 5.0f;
        cfg.probeVerticalCrest = true;
        cfg.maxVerticalSearchMeters = 2.5f;
        const auto est = EstimatePeekCornerDistance(
            *snap, Vector3(0.0f, 1.5f, 0.0f), Vector3(0.0f, 1.5f, 10.0f),
            Vector3{}, Vector3(0.0f, 0.0f, 1.0f), cfg);
        std::cout << "  [CORNER-CREST] side=" << PeekSideName(est.bestSide)
                  << " dist=" << est.distanceToVisibleMeters << "m (expected ~1.00m)\n";
        if (!est.cornerFound || est.bestSide != PeekSide::VerticalCrest ||
            std::fabs(est.distanceToVisibleMeters - 1.00f) > 0.03f) {
            return false;
        }
    }

    // 5d. Already visible target -> 1 ray, dist=0.
    {
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        AppendAxisAlignedBox(verts, indices, Vector3(50.0f, 0.0f, 50.0f), Vector3(51.0f, 2.0f, 51.0f));
        EmbreeWorld::EmbreeWorldScene scene;
        if (!scene.LoadFromTriangles(verts, indices, 0x2004, "open-space")) return false;
        const auto est = EstimatePeekCornerDistance(
            *scene.Snapshot(), Vector3(0, 1.5f, 0), Vector3(0, 1.5f, 10.0f),
            Vector3{}, Vector3(0, 0, 1));
        if (!est.targetAlreadyVisible || est.distanceToVisibleMeters != 0.0f || est.raysCast != 1) {
            return false;
        }
    }

    // 5e. Narrow doorway protection: left wall X <= 0, right wall X >= 0.40 at Z = 5 (0.40m gap).
    //     With large bodyMarginMeters = 0.70m, parkPoint MUST stay line-of-sight visible inside
    //     the doorway opening (never placed behind the opposite right doorframe!).
    {
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        AppendAxisAlignedBox(verts, indices, Vector3(-10.0f, 0.0f, 4.95f), Vector3(0.0f, 4.0f, 5.05f));
        AppendAxisAlignedBox(verts, indices, Vector3(0.40f, 0.0f, 4.95f), Vector3(10.0f, 4.0f, 5.05f));
        EmbreeWorld::EmbreeWorldScene scene;
        if (!scene.LoadFromTriangles(verts, indices, 0x2005, "narrow-doorway")) return false;
        const auto snap = scene.Snapshot();
        const Vector3 eye(0.0f, 1.5f, 0.0f);
        const Vector3 target(-1.0f, 1.5f, 10.0f);
        PeekCornerConfig cfg{};
        cfg.maxLateralSearchMeters = 5.0f;
        cfg.bodyMarginMeters = 0.70f;
        cfg.probeVerticalCrest = false;
        const auto est = EstimatePeekCornerDistance(*snap, eye, target, Vector3{}, Vector3(0, 0, 1), cfg);
        if (!est.cornerFound || snap->IsSegmentOccluded(eye, est.exactCornerPoint) ||
            snap->IsSegmentOccluded(eye, est.parkPoint)) {
            std::cerr << "  Narrow doorway parkPoint landed behind opposite wall! parkX="
                      << est.parkPoint.X << '\n';
            return false;
        }
    }

    return true;
}

// ----------------------------------------------------------------------------
// 6. Runtime Map Transitions, PreAim Corner Lock, Batch Tail SIMD & Dynamic Door Cycle
// ----------------------------------------------------------------------------
bool TestRuntimeTransitionAndIntegrationRegressions(const std::string& batchMapsDir) {
    using namespace OW;
    using namespace OW::HybridRay;

    // 6a. Map transition stale-unload guard: loaded Practice Range (0x0688) -> missing map (0x9999)
    //     MUST unload 0x0688 immediately so Mode 3 falls back cleanly to UniCore instead of tracing
    //     against Practice Range walls on an unextracted map!
    {
        RayRuntime::UnloadEmbreeMap();
        std::string err;
        if (!RayRuntime::EnsureEmbreeMapLoaded(0x0688, batchMapsDir, &err) ||
            !RayRuntime::HasLoadedEmbreeMap() ||
            RayRuntime::LoadedEmbreeMapIndex() != 0x0688u) {
            std::cerr << "  EnsureEmbreeMapLoaded(0x0688) failed: " << err << '\n';
            return false;
        }
        if (RayRuntime::EnsureEmbreeMapLoaded(0x9999, batchMapsDir, &err)) {
            std::cerr << "  EnsureEmbreeMapLoaded(0x9999) unexpectedly succeeded!\n";
            return false;
        }
        if (RayRuntime::HasLoadedEmbreeMap() || RayRuntime::SnapshotEmbreeScene() != nullptr) {
            std::cerr << "  Stale 0x0688 map remained loaded after transition to missing map 0x9999!\n";
            return false;
        }
        // Re-load 0x0688 then transition to mapId == 0 (main menu) -> must also unload.
        if (!RayRuntime::EnsureEmbreeMapLoaded(0x0688, batchMapsDir, &err) ||
            !RayRuntime::HasLoadedEmbreeMap()) {
            return false;
        }
        if (RayRuntime::EnsureEmbreeMapLoaded(0, batchMapsDir, &err) ||
            RayRuntime::HasLoadedEmbreeMap()) {
            std::cerr << "  Stale map remained loaded after transition to mapId == 0!\n";
            return false;
        }
    }

    // 6b. PreAimTracker::ApplyDirectCornerEstimate must lock parkPoint_ ONCE on entry during
    //     Positioning (anti-wallhack contract) while still updating live peekDistance/TTV telemetry.
    {
        PreAim::PreAimTracker tracker;
        const Vector3 eye(0.0f, 1.5f, 0.0f);
        const Vector3 target1(-1.2f, 1.5f, 10.0f);
        const Vector3 fwd(0.0f, 0.0f, 1.0f);
        const Vector3 vel(5.5f, 0.0f, 0.0f);
        if (!tracker.Update(1001, 1, 1000, 3.0f, 10.0f, 8.0f, 6.0f, eye, target1, fwd, vel, false, true) ||
            tracker.Phase() != PreAimPhase::Positioning) {
            std::cerr << "  PreAimTracker failed to enter Positioning!\n";
            return false;
        }
        const Vector3 park1(0.30f, 1.5f, 10.0f);
        const Vector3 park2(0.85f, 2.2f, 10.0f);
        tracker.ApplyDirectCornerEstimate(true, park1, Vector3(1, 0, 0), 1.20f, 0.22f);
        if (!tracker.HasParkPoint() || std::fabs(tracker.ParkPoint().X - park1.X) > 1e-4f ||
            std::fabs(tracker.PeekDistanceMeters() - 1.20f) > 1e-4f) {
            return false;
        }
        // Next frame: target moves behind wall -> parkPoint MUST stay locked to park1,
        // while live peekDistanceMeters / timeToVisibleSec update to 0.70m / 0.13s!
        tracker.ApplyDirectCornerEstimate(true, park2, Vector3(1, 0, 0), 0.70f, 0.13f);
        if (std::fabs(tracker.ParkPoint().X - park1.X) > 1e-4f ||
            std::fabs(tracker.ParkPoint().Y - park1.Y) > 1e-4f ||
            std::fabs(tracker.PeekDistanceMeters() - 0.70f) > 1e-4f ||
            std::fabs(tracker.TimeToVisibleSec() - 0.13f) > 1e-4f) {
            std::cerr << "  PreAimTracker::ApplyDirectCornerEstimate drifted parkPoint_ behind cover!\n";
            return false;
        }
    }

    // 6c. OccludedBatch masked SIMD parity on non-multiple-of-8 batch counts (1,2,3,5,7,8,9,13).
    {
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        AppendAxisAlignedBox(verts, indices, Vector3(-5.0f, 0.0f, 4.9f), Vector3(0.0f, 4.0f, 5.1f));
        EmbreeWorld::EmbreeWorldScene scene;
        if (!scene.LoadFromTriangles(verts, indices, 0x2006, "batch-tail-test")) return false;
        const auto snap = scene.Snapshot();
        const Vector3 eye(0.0f, 1.5f, 0.0f);
        const size_t testCounts[] = {1, 2, 3, 5, 7, 8, 9, 13};
        for (size_t n : testCounts) {
            std::vector<std::pair<Vector3, Vector3>> segs;
            segs.reserve(n);
            for (size_t i = 0; i < n; ++i) {
                const float x = (i % 2 == 0) ? -1.5f : 1.5f;
                segs.emplace_back(eye, Vector3(x, 1.5f, 10.0f));
            }
            std::vector<uint8_t> out(n, 0xFFu);
            snap->OccludedBatch(segs, out, 1e-4f, true);
            for (size_t i = 0; i < n; ++i) {
                const uint8_t expected = snap->IsSegmentOccluded(segs[i].first, segs[i].second) ? 1u : 0u;
                if (out[i] != expected) {
                    std::cerr << "  OccludedBatch parity mismatch for n=" << n << " lane=" << i << '\n';
                    return false;
                }
            }
        }
    }

    // 6d. End-to-end DynamicWorld spawn-door flip & HybridEmbreeWorldAndBarrier layer check via
    //     mock EngineTrace::IBackend + RayQueryBroker.
    {
        class MockDynamicBackend final : public EngineTrace::IBackend {
        public:
            std::atomic<bool> doorClosed{true};
            std::atomic<bool> barrierUp{true};
            const char* Name() const override { return "mock-dynamic"; }
            bool BindScene(uint64_t) override { return true; }
            void ReleaseScene() override {}
            EngineTrace::Status Trace(const EngineTrace::Request& req,
                                      EngineTrace::Result& res) override {
                res = {};
                res.status = EngineTrace::Status::Ok;
                const bool isBarrierMask = (req.mask == 0x0690000000000055ull);
                const bool blocked = isBarrierMask ? barrierUp.load() : doorClosed.load();
                res.fraction = blocked ? 0.50f : 1.0f;
                return EngineTrace::Status::Ok;
            }
        };

        MockDynamicBackend backend;
        EngineTrace::Service service;
        service.SetBackend(&backend);
        EngineTrace::RayQueryBroker broker;
        broker.Attach(&service);
        broker.SetScene(42);
        broker.Start();

        // Open static Embree room (door is NOT in static .tri geometry -> Embree sees StaticClear).
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        AppendAxisAlignedBox(verts, indices, Vector3(50.0f, 0.0f, 50.0f), Vector3(51.0f, 2.0f, 51.0f));
        EmbreeWorld::EmbreeWorldScene staticScene;
        if (!staticScene.LoadFromTriangles(verts, indices, 0x2007, "dynamic-door-room")) {
            broker.Stop();
            return false;
        }
        const auto snap = staticScene.Snapshot();
        const Vector3 eye(0.0f, 1.5f, 0.0f);
        const Vector3 target(0.0f, 1.5f, 10.0f);
        const auto staticHit = snap->TraceSegment(eye, target);
        if (!staticHit.valid || staticHit.hit) {
            broker.Stop();
            return false;
        }

        // Phase 1: Door closed, entity.Vis == false -> submit to broker, wait for verdict -> DynamicWorld!
        EngineTrace::Request req{};
        req.start = {eye.X, eye.Y, eye.Z};
        req.end = {target.X, target.Y, target.Z};
        req.mask = EngineTrace::kDefaultWorldMask;
        req.sceneEpoch = 42;
        EngineTrace::RayQueryBroker::Query q{};
        q.request = req;
        q.frame = 1;
        q.connectionEpoch = 1;
        q.sceneEpoch = 42;
        q.entityKey = 777;
        q.actorGeneration = 1;
        q.bodyAuthorityRevision = 1;
        q.boneId = 17;
        q.sampleTick = 1;
        q.segmentKind = RaySegmentKind::Direct;
        q.segmentIndex = 0;
        broker.Submit(q);

        std::optional<RayDecision> doorVerdict;
        for (int tries = 0; tries < 60 && !doorVerdict.has_value(); ++tries) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            doorVerdict = broker.Latest(req, 2, 1, 42, 777, 1, 17, 200,
                EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                RaySegmentKind::Direct, 0, 1);
        }
        if (!doorVerdict.has_value()) {
            broker.Stop();
            std::cerr << "  Mock broker failed to deliver closed-door verdict\n";
            return false;
        }

        HybridConfluenceInput confIn{};
        confIn.embreeMapLoaded = true;
        confIn.embreeStaticHit = staticHit;
        confIn.unicornAttached = true;
        confIn.unicornSceneBound = true;
        confIn.hasUnicornVerdict = true;
        confIn.unicornDecision = *doorVerdict;
        confIn.entityVis = false;
        const auto closedRes = ResolveHybridConfluence(confIn);
        if (!closedRes.dynamicWorldBlocked || closedRes.allowsSelection || closedRes.allowsAutoFire ||
            !closedRes.shouldQueryUnicornDynamic || closedRes.hitKind != TraceHitKind::DynamicWorld) {
            broker.Stop();
            std::cerr << "  Closed dynamic door did not resolve to TraceHitKind::DynamicWorld!\n";
            return false;
        }

        // Phase 2: Door opens! Refresh query -> confluence immediately unblocks!
        backend.doorClosed.store(false);
        q.frame = 3;
        q.sampleTick = 2;
        broker.Submit(q);
        std::optional<RayDecision> openVerdict;
        for (int tries = 0; tries < 60; ++tries) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            auto v = broker.Latest(req, 4, 1, 42, 777, 1, 17, 200,
                EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                RaySegmentKind::Direct, 0, 1);
            if (v.has_value() && v->world == RayDecisionStatus::Clear) {
                openVerdict = v;
                break;
            }
        }
        if (!openVerdict.has_value()) {
            broker.Stop();
            std::cerr << "  Mock broker failed to deliver opened-door Clear verdict\n";
            return false;
        }
        confIn.unicornDecision = *openVerdict;
        const auto openRes = ResolveHybridConfluence(confIn);
        if (!openRes.allowsSelection || !openRes.allowsAutoFire || openRes.hitKind != TraceHitKind::None) {
            broker.Stop();
            std::cerr << "  Opened dynamic door failed to unblock!\n";
            return false;
        }

        // Phase 3: EvaluateBarrierLayerDecision with VisibilityPolicy::HybridEmbreeWorldAndBarrier.
        const auto bar1 = TrajectoryRay::EvaluateBarrierLayerDecision(
            broker, VisibilityPolicy::HybridEmbreeWorldAndBarrier,
            BarrierPolicy::WaitBarrierDrop, 0x0690000000000055ull, true,
            eye, target, 5, 1, 42, 777, 1, 17, 3, 200, /*submitImmediately=*/true, 1);
        if (!bar1.barrierActive) {
            broker.Stop();
            std::cerr << "  HybridEmbreeWorldAndBarrier did not activate barrier layer!\n";
            return false;
        }
        TrajectoryRay::BarrierEvaluationResult bar2{};
        for (int tries = 0; tries < 60; ++tries) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            bar2 = TrajectoryRay::EvaluateBarrierLayerDecision(
                broker, VisibilityPolicy::HybridEmbreeWorldAndBarrier,
                BarrierPolicy::WaitBarrierDrop, 0x0690000000000055ull, true,
                eye, target, 6, 1, 42, 777, 1, 17, 3, 200, /*submitImmediately=*/false, 1);
            if (bar2.barrierBlocked) break;
        }
        broker.Stop();
        if (!bar2.barrierBlocked || bar2.hitKind != TraceHitKind::Barrier) {
            std::cerr << "  HybridEmbreeWorldAndBarrier failed to detect active barrier!\n";
            return false;
        }
    }

    return true;
}

// ----------------------------------------------------------------------------
// 7. Local Simulation Business Stress Benchmark (Real OW2 Maps)
// ----------------------------------------------------------------------------
struct SimEnemy {
    OW::Vector3 rootPos{};
    OW::Vector3 velocity{};
    std::array<OW::V3Raycast::WorldShape, 8> boneCapsules{};
    bool entityVis = true;
    bool dynamicDoorBlocking = false;
};

bool RunMapStressSimulation(const std::string& label,
                            const std::string& triPath,
                            uint32_t mapIndex,
                            const OW::Vector3& arenaCenter,
                            float arenaRadiusMeters) {
    using namespace OW;
    using namespace OW::HybridRay;

    if (!std::filesystem::exists(triPath)) {
        std::cout << "  [BENCH-SKIP] missing " << triPath << '\n';
        return true;
    }

    EmbreeWorld::EmbreeWorldScene scene;
    std::string err;
    const auto tLoad0 = std::chrono::steady_clock::now();
    if (!scene.LoadOwtrFile(triPath, mapIndex, label, &err)) {
        std::cerr << "  [BENCH-FAIL] load " << label << ": " << err << '\n';
        return false;
    }
    const auto tLoad1 = std::chrono::steady_clock::now();
    const double loadMs = std::chrono::duration<double, std::milli>(tLoad1 - tLoad0).count();
    const auto meta = scene.Metadata();
    const auto snap = scene.Snapshot();

    std::mt19937 rng(20261201u ^ mapIndex);
    std::uniform_real_distribution<float> distAngle(0.0f, 6.2831853f);
    std::uniform_real_distribution<float> distRad(6.0f, arenaRadiusMeters);
    std::uniform_real_distribution<float> distY(-1.5f, 4.5f);

    // A. Raw single-ray & 8-wide SIMD packet throughput (40,000 coherent-cone rays + 40,000 random rays).
    constexpr size_t kThroughputRays = 40000;
    std::vector<std::pair<Vector3, Vector3>> rawRays;
    rawRays.reserve(kThroughputRays);
    for (size_t i = 0; i < kThroughputRays; ++i) {
        const float a1 = distAngle(rng);
        const float a2 = distAngle(rng);
        const float r1 = distRad(rng) * 0.4f;
        const float r2 = distRad(rng);
        Vector3 s(arenaCenter.X + std::cos(a1) * r1, arenaCenter.Y + distY(rng), arenaCenter.Z + std::sin(a1) * r1);
        Vector3 e(arenaCenter.X + std::cos(a2) * r2, arenaCenter.Y + distY(rng), arenaCenter.Z + std::sin(a2) * r2);
        rawRays.emplace_back(s, e);
    }

    // Coherent multipoint/fan rays (batches of 8 sharing origin & tight 0.25m target spread).
    std::vector<std::pair<Vector3, Vector3>> coherentRays;
    coherentRays.reserve(kThroughputRays);
    std::uniform_real_distribution<float> jitter(-0.25f, 0.25f);
    for (size_t g = 0; g < kThroughputRays / 8; ++g) {
        const auto& [baseS, baseE] = rawRays[g * 8];
        for (size_t lane = 0; lane < 8; ++lane) {
            coherentRays.emplace_back(
                baseS,
                Vector3(baseE.X + jitter(rng), baseE.Y + jitter(rng), baseE.Z + jitter(rng)));
        }
    }

    size_t singleHits = 0;
    const auto tSingle0 = std::chrono::steady_clock::now();
    for (const auto& [s, e] : rawRays) {
        if (snap->IsSegmentOccluded(s, e)) ++singleHits;
    }
    const auto tSingle1 = std::chrono::steady_clock::now();
    const double singleTotalUs = std::chrono::duration<double, std::micro>(tSingle1 - tSingle0).count();
    const double singleUsPerRay = singleTotalUs / static_cast<double>(kThroughputRays);
    const double singleMRaysPerSec = static_cast<double>(kThroughputRays) / singleTotalUs;

    std::vector<uint8_t> batchOut(kThroughputRays, 0u);
    const auto tBatch0 = std::chrono::steady_clock::now();
    snap->OccludedBatch(rawRays, batchOut, 1e-4f, /*coherent=*/false);
    const auto tBatch1 = std::chrono::steady_clock::now();
    const double batchTotalUs = std::chrono::duration<double, std::micro>(tBatch1 - tBatch0).count();
    const double batchUsPerRay = batchTotalUs / static_cast<double>(kThroughputRays);
    const double batchMRaysPerSec = static_cast<double>(kThroughputRays) / batchTotalUs;

    std::vector<uint8_t> cohOut(kThroughputRays, 0u);
    const auto tCoh0 = std::chrono::steady_clock::now();
    snap->OccludedBatch(coherentRays, cohOut, 1e-4f, /*coherent=*/true);
    const auto tCoh1 = std::chrono::steady_clock::now();
    const double cohTotalUs = std::chrono::duration<double, std::micro>(tCoh1 - tCoh0).count();
    const double cohUsPerRay = cohTotalUs / static_cast<double>(kThroughputRays);
    const double cohMRaysPerSec = static_cast<double>(kThroughputRays) / cohTotalUs;

    size_t batchHits = 0;
    for (uint8_t v : batchOut) batchHits += (v != 0);
    if (batchHits != singleHits) {
        std::cerr << "  [BENCH-FAIL] rtcOccluded1 vs rtcOccluded8 hit count mismatch: "
                  << singleHits << " vs " << batchHits << '\n';
        return false;
    }
    if (singleHits == 0) {
        std::cerr << "  [BENCH-FAIL] Arena center produced 0 hits (empty sky?) on " << label << '\n';
        return false;
    }

    // B. Realistic 10-enemy Overwatch match simulation (500 frames):
    //    - 10 enemies with 8 core bone capsules each
    //    - Center LOS check + 11-point multipoint edge sweep for blocked high-priority bones
    //    - Airborne GroundClip + 3-chord parabolic check
    //    - Bilateral corner + bisection peek-distance estimation for Top-2 occluded enemies
    //    - Confluence arbitration counting how many Unicorn queries are eliminated by Embree!
    constexpr size_t kSimEnemies = 10;
    constexpr size_t kSimFrames = 500;
    std::vector<SimEnemy> simEnemies(kSimEnemies);
    for (size_t e = 0; e < kSimEnemies; ++e) {
        const float ang = (static_cast<float>(e) / static_cast<float>(kSimEnemies)) * 6.2831853f;
        const float rad = 10.0f + static_cast<float>(e % 4) * 7.5f;
        simEnemies[e].rootPos = Vector3(
            arenaCenter.X + std::cos(ang) * rad,
            arenaCenter.Y,
            arenaCenter.Z + std::sin(ang) * rad);
        simEnemies[e].velocity = Vector3(-std::sin(ang) * 5.5f, (e % 3 == 0) ? -2.5f : 0.0f, std::cos(ang) * 5.5f);
        simEnemies[e].entityVis = (e % 3 != 0);
        simEnemies[e].dynamicDoorBlocking = (e == 2);
    }

    std::vector<double> frameTimesUs;
    frameTimesUs.reserve(kSimFrames);
    uint64_t totalSimRays = 0;
    uint64_t totalCandidateChecks = 0;
    uint64_t unicornShortCircuitedByEmbree = 0;
    uint64_t multipointEdgeSaves = 0;
    uint64_t cornersFound = 0;

    for (size_t f = 0; f < kSimFrames; ++f) {
        const float dt = 1.0f / 240.0f;
        const Vector3 eye(
            arenaCenter.X + std::sin(static_cast<float>(f) * 0.02f) * 3.0f,
            arenaCenter.Y + 1.6f,
            arenaCenter.Z + std::cos(static_cast<float>(f) * 0.02f) * 3.0f);
        const Vector3 camFwd(std::cos(static_cast<float>(f) * 0.02f), 0.0f, std::sin(static_cast<float>(f) * 0.02f));

        // Update enemy poses & 8 bone capsules.
        for (size_t e = 0; e < kSimEnemies; ++e) {
            simEnemies[e].rootPos.X += simEnemies[e].velocity.X * dt;
            simEnemies[e].rootPos.Z += simEnemies[e].velocity.Z * dt;
            if ((simEnemies[e].rootPos - arenaCenter).Size() > arenaRadiusMeters) {
                simEnemies[e].velocity = simEnemies[e].velocity * -1.0f;
            }
            const Vector3& r = simEnemies[e].rootPos;
            const float boneHeights[8] = {1.65f, 1.48f, 1.25f, 0.95f, 1.30f, 1.30f, 0.55f, 0.55f};
            const float boneLat[8]     = {0.0f,  0.0f,  0.0f,  0.0f, -0.26f, 0.26f, -0.14f, 0.14f};
            const float boneRad[8]     = {0.16f, 0.14f, 0.24f, 0.22f, 0.12f, 0.12f, 0.12f, 0.12f};
            for (size_t b = 0; b < 8; ++b) {
                auto& s = simEnemies[e].boneCapsules[b];
                s.a = Vector3(r.X + boneLat[b], r.Y + boneHeights[b] - 0.08f, r.Z);
                s.b = Vector3(r.X + boneLat[b], r.Y + boneHeights[b] + 0.08f, r.Z);
                s.radius = boneRad[b];
                s.mappedBone = static_cast<int>(b);
                s.critical = (b == 0) ? ModelShapes::CriticalState::Critical : ModelShapes::CriticalState::Ordinary;
            }
        }

        const auto tf0 = std::chrono::steady_clock::now();
        size_t occludedPeekCount = 0;
        for (size_t e = 0; e < kSimEnemies; ++e) {
            const auto& enemy = simEnemies[e];
            bool enemyAnyBoneVisible = false;

            // Check 4 core bones (Head/Neck/Chest/Pelvis) + multipoint edge probe on blocked head/chest.
            for (size_t b = 0; b < 4; ++b) {
                ++totalCandidateChecks;
                const Vector3 center = (enemy.boneCapsules[b].a + enemy.boneCapsules[b].b) * 0.5f;
                const auto staticHit = snap->TraceSegment(eye, center);
                ++totalSimRays;

                HybridConfluenceInput confIn{};
                confIn.embreeMapLoaded = true;
                confIn.embreeStaticHit = staticHit;
                confIn.unicornAttached = true;
                confIn.unicornSceneBound = true;
                confIn.entityVis = enemy.entityVis;
                if (!staticHit.hit && enemy.dynamicDoorBlocking) {
                    confIn.hasUnicornVerdict = true;
                    confIn.unicornDecision.world = RayDecisionStatus::Occluded;
                    confIn.unicornDecision.ageMs = 4;
                } else if (!staticHit.hit) {
                    confIn.hasUnicornVerdict = true;
                    confIn.unicornDecision.world = RayDecisionStatus::Clear;
                    confIn.unicornDecision.ageMs = 4;
                }
                const auto conf = ResolveHybridConfluence(confIn);
                if (!conf.shouldQueryUnicornDynamic) {
                    ++unicornShortCircuitedByEmbree;
                }
                if (conf.allowsSelection) {
                    enemyAnyBoneVisible = true;
                    break;
                }
                if (conf.staticWorldBlocked && b < 2) {
                    const std::array<V3Raycast::WorldShape, 1> capSpan{enemy.boneCapsules[b]};
                    const auto mp = ProbeBoneMultipoints(*snap, eye, capSpan, center, b == 0, {}, 0.78f, false);
                    totalSimRays += mp.testedPoints;
                    if (mp.anyVisible && mp.usedEdgePoint) {
                        ++multipointEdgeSaves;
                        enemyAnyBoneVisible = true;
                        break;
                    }
                }
            }

            // Airborne ground-clip check (synchronous in Embree).
            if (std::fabs(enemy.velocity.Y) > 0.1f) {
                Vector3 gcStart(enemy.rootPos.X, enemy.rootPos.Y + 0.10f, enemy.rootPos.Z);
                Vector3 gcEnd(enemy.rootPos.X, enemy.rootPos.Y - 1.5f, enemy.rootPos.Z);
                (void)snap->TraceSegment(gcStart, gcEnd);
                ++totalSimRays;
            }

            // Bilateral corner & peek-distance bisection for Top-2 occluded PreAim enemies.
            if (!enemyAnyBoneVisible && occludedPeekCount < 2) {
                ++occludedPeekCount;
                const Vector3 headPos = (enemy.boneCapsules[0].a + enemy.boneCapsules[0].b) * 0.5f;
                const auto peekEst = EstimatePeekCornerDistance(*snap, eye, headPos, enemy.velocity, camFwd);
                totalSimRays += peekEst.raysCast;
                if (peekEst.cornerFound) ++cornersFound;
            }
        }
        const auto tf1 = std::chrono::steady_clock::now();
        frameTimesUs.push_back(std::chrono::duration<double, std::micro>(tf1 - tf0).count());
    }

    // C. 4-thread concurrent stress test on shared CompiledScenePtr (100k rays total).
    constexpr int kThreads = 4;
    constexpr size_t kPerThreadRays = 25000;
    std::atomic<uint64_t> mtHits{0};
    const auto tMt0 = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t] {
            uint64_t localHits = 0;
            for (size_t i = 0; i < kPerThreadRays; ++i) {
                const auto& [s, e] = rawRays[(static_cast<size_t>(t) * kPerThreadRays + i) % rawRays.size()];
                if (snap->IsSegmentOccluded(s, e)) ++localHits;
            }
            mtHits.fetch_add(localHits, std::memory_order_relaxed);
        });
    }
    for (auto& w : workers) w.join();
    const auto tMt1 = std::chrono::steady_clock::now();
    const double mtTotalUs = std::chrono::duration<double, std::micro>(tMt1 - tMt0).count();
    const double mtMRaysPerSec = static_cast<double>(kThreads * kPerThreadRays) / mtTotalUs;

    std::sort(frameTimesUs.begin(), frameTimesUs.end());
    double avgFrameUs = 0.0;
    for (double v : frameTimesUs) avgFrameUs += v;
    avgFrameUs /= static_cast<double>(frameTimesUs.size());
    const double p50FrameUs = frameTimesUs[frameTimesUs.size() / 2];
    const double p95FrameUs = frameTimesUs[(frameTimesUs.size() * 95) / 100];
    const double p99FrameUs = frameTimesUs[(frameTimesUs.size() * 99) / 100];
    const double avgRaysPerFrame = static_cast<double>(totalSimRays) / static_cast<double>(kSimFrames);
    const double unicornSavedPct = totalCandidateChecks > 0
        ? (100.0 * static_cast<double>(unicornShortCircuitedByEmbree) / static_cast<double>(totalCandidateChecks))
        : 0.0;

    // D. Worst-case massive ray budget stress: 1,600 coherent multipoint rays/frame x 200 frames
    //    (equivalent to 10 enemies x 16 bones x 10 multipoints every single frame!).
    constexpr size_t kMassiveRaysPerFrame = 1600;
    constexpr size_t kMassiveFrames = 200;
    std::vector<uint8_t> massiveOut(kMassiveRaysPerFrame, 0u);
    const auto tMass0 = std::chrono::steady_clock::now();
    for (size_t f = 0; f < kMassiveFrames; ++f) {
        const size_t offset = (f * kMassiveRaysPerFrame) % (coherentRays.size() - kMassiveRaysPerFrame);
        snap->OccludedBatch(
            std::span<const std::pair<Vector3, Vector3>>(coherentRays.data() + offset, kMassiveRaysPerFrame),
            massiveOut, 1e-4f, true);
    }
    const auto tMass1 = std::chrono::steady_clock::now();
    const double massiveAvgFrameUs =
        std::chrono::duration<double, std::micro>(tMass1 - tMass0).count() / static_cast<double>(kMassiveFrames);

    std::cout << "  [BENCH-MAP] " << label << " (0x" << std::hex << std::setw(4) << std::setfill('0') << mapIndex
              << std::dec << std::setfill(' ') << "): "
              << meta.triangleCount << " tris, load+BVH=" << std::fixed << std::setprecision(1) << loadMs << " ms\n"
              << "    Raw Throughput:  1-ray=" << std::setprecision(2) << singleUsPerRay << " us (" << singleMRaysPerSec << " Mray/s) | "
              << "incoh-8=" << batchUsPerRay << " us (" << batchMRaysPerSec << " Mray/s) | "
              << "coh-8=" << cohUsPerRay << " us (" << cohMRaysPerSec << " Mray/s) | "
              << "4-thread=" << mtMRaysPerSec << " Mray/s (hits=" << mtHits.load() << ")\n"
              << "    10-Enemy Sim:    avgRays/frame=" << std::setprecision(1) << avgRaysPerFrame
              << " | frame avg=" << std::setprecision(3) << (avgFrameUs / 1000.0) << " ms ("
              << std::setprecision(1) << avgFrameUs << " us), p50=" << p50FrameUs
              << " us, p95=" << p95FrameUs << " us, p99=" << p99FrameUs << " us"
              << " (max ~" << std::setprecision(0) << (1'000'000.0 / (std::max)(1.0, avgFrameUs)) << " Hz)\n"
              << "    Massive Budget:  1,600 coherent rays/frame = " << std::setprecision(3)
              << (massiveAvgFrameUs / 1000.0) << " ms (" << std::setprecision(1) << massiveAvgFrameUs
              << " us -> ~" << std::setprecision(0) << (1'000'000.0 / (std::max)(1.0, massiveAvgFrameUs)) << " Hz)\n"
              << "    Confluence:      Unicorn static-short-circuit=" << std::setprecision(1) << unicornSavedPct
              << "% | multipointEdgeSaves=" << multipointEdgeSaves
              << " | cornersFound=" << cornersFound << '\n';

    // Real-time sanity gate: average 10-enemy full multipoint+corner simulation frame MUST stay < 2.0 ms (< 50% of 240Hz).
    if (avgFrameUs > 2000.0) {
        std::cerr << "  [BENCH-FAIL] Frame budget exceeded 2.0ms on " << label << "!\n";
        return false;
    }
    return true;
}

// ----------------------------------------------------------------------------
// 6b. Lazy RTCDevice Init, SyncEmbreeMapState Mode-Switch Unload & Non-Blocking Unload Race
// ----------------------------------------------------------------------------
bool TestEmbreeLifecycleSyncAndNonBlockingUnload(const std::string& batchMapsDir) {
    using namespace OW;

    // 1. Lazy RTCDevice creation: a fresh EmbreeWorldScene must NOT instantiate RTCDevice
    //    or spawn TBB pools before any Mode 3 load occurs (saves ~150MB for Mode 0/1/2 users).
    {
        EmbreeWorld::EmbreeWorldScene unusedScene;
        if (unusedScene.HasDevice() || unusedScene.IsLoaded()) {
            std::cerr << "  [LIFECYCLE] Fresh EmbreeWorldScene eagerly initialized RTCDevice!\n";
            return false;
        }
    }

    // 2. Overflowed finite coordinates (lenSq == +inf) in TraceSegment must return valid == false.
    {
        EmbreeWorld::EmbreeWorldScene s;
        std::vector<Vector3> verts;
        std::vector<uint32_t> idx;
        AppendAxisAlignedBox(verts, idx, Vector3(-1.0f, -1.0f, 4.0f), Vector3(1.0f, 1.0f, 5.0f));
        if (!s.LoadFromTriangles(verts, idx, 0x7777, "overflow-test")) return false;
        const auto snap = s.Snapshot();
        const auto hit = snap->TraceSegment(Vector3(-1e20f, 0.0f, 0.0f), Vector3(1e20f, 0.0f, 0.0f));
        if (hit.valid) {
            std::cerr << "  [LIFECYCLE] Overflowed lenSq segment falsely reported valid == true!\n";
            return false;
        }
    }

    // 3. SyncEmbreeMapState: load -> mode switch off -> reload -> disconnect -> no active map.
    RayRuntime::UnloadEmbreeMap();
    const uint64_t prId = 0x0800000000000688ull;
    const uint64_t krId = 0x08000000000000D4ull;
    std::string err;

    if (RayRuntime::SyncEmbreeMapState(true, false, prId, batchMapsDir, &err) != RayRuntime::EmbreeSyncAction::NoOp ||
        RayRuntime::HasLoadedEmbreeMap()) {
        std::cerr << "  [LIFECYCLE] Mode off unexpectedly loaded map!\n";
        return false;
    }
    if (RayRuntime::SyncEmbreeMapState(true, true, prId, batchMapsDir, &err) != RayRuntime::EmbreeSyncAction::Loaded ||
        !RayRuntime::HasLoadedEmbreeMap() || RayRuntime::LoadedEmbreeMapIndex() != 0x0688u) {
        std::cerr << "  [LIFECYCLE] SyncEmbreeMapState failed to load 0x0688: " << err << "\n";
        return false;
    }
    if (RayRuntime::SyncEmbreeMapState(true, false, prId, batchMapsDir, &err) != RayRuntime::EmbreeSyncAction::UnloadedModeOff ||
        RayRuntime::HasLoadedEmbreeMap()) {
        std::cerr << "  [LIFECYCLE] Switching off Mode 3 did not unload Embree BVH!\n";
        return false;
    }
    if (RayRuntime::SyncEmbreeMapState(true, true, prId, batchMapsDir, &err) != RayRuntime::EmbreeSyncAction::Loaded) {
        return false;
    }
    if (RayRuntime::SyncEmbreeMapState(false, true, prId, batchMapsDir, &err) != RayRuntime::EmbreeSyncAction::UnloadedDisconnected ||
        RayRuntime::HasLoadedEmbreeMap()) {
        std::cerr << "  [LIFECYCLE] Disconnect did not unload Embree BVH!\n";
        return false;
    }
    if (RayRuntime::SyncEmbreeMapState(true, true, prId, batchMapsDir, &err) != RayRuntime::EmbreeSyncAction::Loaded) {
        return false;
    }
    if (RayRuntime::SyncEmbreeMapState(true, true, 0, batchMapsDir, &err) != RayRuntime::EmbreeSyncAction::UnloadedNoActiveMap ||
        RayRuntime::HasLoadedEmbreeMap()) {
        std::cerr << "  [LIFECYCLE] Zero map ID did not unload Embree BVH!\n";
        return false;
    }

    // 4. Failed custom mapGeometryRoot must NOT poison lastFailedMapIndex for default-root loads,
    //    and default startup-directory lookup must resolve <exeDir>/../../assets/maps even when
    //    UN_DMA_MAP_GEOMETRY_DIR is unset and CWD is unrelated (e.g. temp directory).
    {
        char* prevEnv = nullptr;
        size_t prevEnvLen = 0;
        const bool hadEnv = (_dupenv_s(&prevEnv, &prevEnvLen, "UN_DMA_MAP_GEOMETRY_DIR") == 0 && prevEnv != nullptr);
        std::string savedEnv = hadEnv ? std::string(prevEnv) : std::string();
        if (prevEnv) std::free(prevEnv);

        std::error_code cwdEc;
        const auto savedCwd = std::filesystem::current_path(cwdEc);
        struct EnvCwdGuard {
            bool restoreEnv = false;
            std::string envValue;
            std::filesystem::path prevCwd;
            bool restoreCwd = false;
            ~EnvCwdGuard() {
                if (restoreEnv) {
                    _putenv_s("UN_DMA_MAP_GEOMETRY_DIR", envValue.c_str());
                } else {
                    _putenv_s("UN_DMA_MAP_GEOMETRY_DIR", "");
                }
                if (restoreCwd && !prevCwd.empty()) {
                    std::error_code ec;
                    std::filesystem::current_path(prevCwd, ec);
                }
            }
        } guard{hadEnv, savedEnv, savedCwd, !cwdEc};

        _putenv_s("UN_DMA_MAP_GEOMETRY_DIR", "");
        const auto tempCwd = std::filesystem::temp_directory_path(cwdEc);
        if (!cwdEc) {
            std::filesystem::current_path(tempCwd, cwdEc);
        }

        const std::string resolvedPr = EmbreeWorld::EmbreeWorldScene::ResolveTriPathForMapIndex(0x0688u);
        if (resolvedPr.empty() || !std::filesystem::exists(resolvedPr, cwdEc)) {
            std::cerr << "  [LIFECYCLE] Startup-directory ResolveTriPathForMapIndex(0x0688) failed from temp CWD!\n";
            return false;
        }
        const std::filesystem::path resolvedPath(resolvedPr);
        if (resolvedPath.filename().string() != "0688_practice_range.tri" ||
            resolvedPath.parent_path().filename().string() != "maps" ||
            resolvedPath.parent_path().parent_path().filename().string() != "assets") {
            std::cerr << "  [LIFECYCLE] Unexpected startup-directory resolution path: " << resolvedPr << "\n";
            return false;
        }

        if (RayRuntime::EnsureEmbreeMapLoaded(prId, "Z:/definitely/nonexistent/embree/root", &err)) {
            std::cerr << "  [LIFECYCLE] Invalid custom root unexpectedly succeeded!\n";
            return false;
        }
        if (!RayRuntime::EnsureEmbreeMapLoaded(prId, {}, &err) || RayRuntime::LoadedEmbreeMapIndex() != 0x0688u) {
            std::cerr << "  [LIFECYCLE] Failed custom root poisoned default-root or startup-dir load: " << err << "\n";
            return false;
        }
        RayRuntime::UnloadEmbreeMap();
    }

    // 5. Concurrent non-blocking UnloadEmbreeMap() during real ~40ms King's Row BVH build:
    //    UnloadEmbreeMap() must return in < 15 ms (zero stall on disk I/O / BVH compile) AND
    //    the in-flight loader must discard its newly built BVH so HasLoadedEmbreeMap() stays false!
    std::atomic<bool> loaderStarted{false};
    std::atomic<bool> loaderResult{true};
    std::thread loader([&]() {
        loaderStarted.store(true, std::memory_order_release);
        std::string loadErr;
        const bool ok = RayRuntime::EnsureEmbreeMapLoaded(krId, batchMapsDir, &loadErr);
        loaderResult.store(ok, std::memory_order_release);
    });
    while (!loaderStarted.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    // Give loader ~5ms to enter file read / BVH build on 868k-tri King's Row.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const auto u0 = std::chrono::steady_clock::now();
    RayRuntime::UnloadEmbreeMap();
    const auto u1 = std::chrono::steady_clock::now();
    const double unloadMs = std::chrono::duration<double, std::milli>(u1 - u0).count();
    loader.join();

    if (unloadMs > 15.0) {
        std::cerr << "  [LIFECYCLE] UnloadEmbreeMap stalled on in-flight BVH build! unloadMs=" << unloadMs << "\n";
        return false;
    }
    if (RayRuntime::HasLoadedEmbreeMap() || loaderResult.load(std::memory_order_acquire)) {
        std::cerr << "  [LIFECYCLE] In-flight load published stale map after UnloadEmbreeMap()!\n";
        return false;
    }
    std::cout << "  [LIFECYCLE] Lazy RTCDevice + SyncEmbreeMapState + concurrent non-blocking unload PASS (unloadMs="
              << std::fixed << std::setprecision(3) << unloadMs << " ms)\n";
    return true;
}

}  // namespace

int main() {
    std::error_code ec;
    const auto tempDir = std::filesystem::temp_directory_path(ec) /
        ("un_dma_v3_embree_hybrid_selftest_" + std::to_string(GetCurrentProcessId()));
    if (ec) return Fail("resolve temp directory");
    std::filesystem::create_directories(tempDir, ec);
    if (ec) return Fail("create temp directory");
    g_testConfigDir = tempDir.string();

    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() {
            std::error_code cleanupEc;
            std::filesystem::remove_all(dir, cleanupEc);
        }
    } cleanup{tempDir};

    // Check global RayRuntime::EmbreeScene() lazy device init BEFORE any load occurs!
    if (OW::RayRuntime::EmbreeScene().HasDevice()) {
        return Fail("Global RayRuntime::EmbreeScene eagerly created RTCDevice at static init!");
    }

    std::cout << "[1/8] Testing 4-mode visibility contract & v1-v4 preference migration...\n";
    if (!TestFourModeVisibilityContract()) return Fail("4-mode visibility contract");

    std::cout << "[2/8] Testing Static Embree x Dynamic Collider confluence truth table...\n";
    if (!TestHybridConfluenceTruthTable()) return Fail("hybrid confluence truth table");

    const std::string resolvedPrTri =
        OW::EmbreeWorld::EmbreeWorldScene::ResolveTriPathForMapIndex(0x0688u);
    if (resolvedPrTri.empty()) {
        return Fail("resolve assets/maps directory for 0x0688");
    }
    const std::string batchMapsDir =
        std::filesystem::path(resolvedPrTri).parent_path().string();

    std::cout << "[3/8] Testing OWTR v1 validation & 5 live Practice Range control rays parity...\n";
    if (!TestOwtrLoaderAndLivePracticeRangeParity(batchMapsDir))
        return Fail("OWTR loader & Practice Range live parity");

    std::cout << "[4/8] Testing hitbox center + edge-point (multipoint) detection...\n";
    if (!TestHitboxMultipointEdgeDetection())
        return Fail("hitbox multipoint edge detection");

    std::cout << "[5/8] Testing bilateral corner / peek-distance bisection solver...\n";
    if (!TestBilateralCornerPeekDistanceSolver())
        return Fail("bilateral corner peek-distance solver");

    std::cout << "[6/8] Testing runtime map transition unload, PreAim corner lock, SIMD tails & dynamic door cycle...\n";
    if (!TestRuntimeTransitionAndIntegrationRegressions(batchMapsDir))
        return Fail("runtime transition & integration regressions");

    std::cout << "[7/8] Testing lazy RTCDevice init, SyncEmbreeMapState mode-switch unload & non-blocking unload race...\n";
    if (!TestEmbreeLifecycleSyncAndNonBlockingUnload(batchMapsDir))
        return Fail("Embree lifecycle sync & non-blocking unload");

    std::cout << "[8/8] Running real-map local simulation stress benchmarks (Practice Range, King's Row, Busan)...\n";
    if (!RunMapStressSimulation("Practice Range", batchMapsDir + "/0688_practice_range.tri",
                                0x0688, OW::Vector3(45.0f, 3.0f, 15.0f), 28.0f))
        return Fail("Practice Range stress simulation");
    if (!RunMapStressSimulation("King's Row", batchMapsDir + "/00D4_kings_row.tri",
                                0x00D4, OW::Vector3(-25.0f, 3.0f, -20.0f), 32.0f))
        return Fail("King's Row stress simulation");
    if (!RunMapStressSimulation("Busan", batchMapsDir + "/07E2_busan.tri",
                                0x07E2, OW::Vector3(217.5f, 17.1f, 219.2f), 32.0f))
        return Fail("Busan stress simulation");

    std::cout << "PASS V3EmbreeHybridSelfTest: 4-mode contract + confluence + OWTR live parity + multipoint edges + corner peek-distance + real-map stress benchmarks\n";
    return EXIT_SUCCESS;
}
