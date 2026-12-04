#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <WinSock2.h>
#include <Windows.h>

#include "Game/AimArchitecture.hpp"
#include "Game/EmbreeWorldScene.hpp"
#include "Game/HybridRayConfluence.hpp"
#include "Game/LeadPrediction.hpp"
#include "Game/Overwatch.hpp"
#include "Game/PreAimState.hpp"
#include "Game/PredictionProfile.hpp"
#include "Game/RayRuntime.hpp"
#include "Game/Target.hpp"
#include "Game/TargetHitWindow.hpp"
#include "Game/TargetSolutionTypes.hpp"
#include "Game/TrajectoryRayPlanner.hpp"
#include "Game/visibility/VisibilityProviderFactory.hpp"
#include "config/UiPreferences.hpp"

#include <DirectXMath.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <new>
#include <string>
#include <thread>
#include <vector>

// Thread-local heap allocation counter to prove zero heap allocations in Embree hot-path probes.
namespace {
thread_local bool g_trackAllocs = false;
thread_local size_t g_trackedAllocCount = 0;

struct ScopedZeroAllocCheck {
    ScopedZeroAllocCheck() noexcept {
        g_trackedAllocCount = 0;
        g_trackAllocs = true;
    }
    ~ScopedZeroAllocCheck() noexcept {
        g_trackAllocs = false;
    }
    size_t Count() const noexcept { return g_trackedAllocCount; }
};
}  // namespace

void* operator new(std::size_t size) {
    if (g_trackAllocs) {
        ++g_trackedAllocCount;
    }
    void* p = std::malloc(size == 0 ? 1 : size);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

Memory::~Memory() = default;

namespace {
std::string g_testConfigDir;
std::atomic<uint64_t> g_testSceneEpoch{0};
}  // namespace

namespace OW::Config {
std::string ConfigDirectoryPath() { return g_testConfigDir; }
}  // namespace OW::Config

namespace OW::RayRuntime {
void StartProbe() {}
void StopProbe() {}
void DetachProbeForDisconnect() { UnloadEmbreeMap(); }
bool ProbeRunning() noexcept { return false; }
uint64_t SceneEpoch() noexcept { return g_testSceneEpoch.load(std::memory_order_acquire); }
int ProbeEngineCount() noexcept { return 6; }
}  // namespace OW::RayRuntime

namespace {

int Fail(const std::string& msg) {
    std::cerr << "FAIL V3Stage2RefactorSelfTest: " << msg << '\n';
    return EXIT_FAILURE;
}

bool Near(float a, float b, float eps = 1e-3f) noexcept {
    return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= eps;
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

void AppendBox(std::vector<OW::Vector3>& verts,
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

OW::Matrix ToOwMatrix(const DirectX::XMMATRIX& xm) {
    DirectX::XMFLOAT4X4 f{};
    DirectX::XMStoreFloat4x4(&f, xm);
    OW::Matrix m{};
    m.m11 = f._11; m.m12 = f._12; m.m13 = f._13; m.m14 = f._14;
    m.m21 = f._21; m.m22 = f._22; m.m23 = f._23; m.m24 = f._24;
    m.m31 = f._31; m.m32 = f._32; m.m33 = f._33; m.m34 = f._34;
    m.m41 = f._41; m.m42 = f._42; m.m43 = f._43; m.m44 = f._44;
    return m;
}

void BuildCameraMatrices(const OW::Vector3& eye,
                         const OW::Vector3& lookAt,
                         OW::Matrix& outViewProj,
                         OW::Matrix& outCamera) {
    const auto eyeV = DirectX::XMVectorSet(eye.X, eye.Y, eye.Z, 1.0f);
    const auto atV = DirectX::XMVectorSet(lookAt.X, lookAt.Y, lookAt.Z, 1.0f);
    const auto upV = DirectX::XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    const auto viewXm = DirectX::XMMatrixLookAtLH(eyeV, atV, upV);
    const auto projXm = DirectX::XMMatrixPerspectiveFovLH(
        DirectX::XMConvertToRadians(90.0f), 1920.0f / 1080.0f, 0.1f, 500.0f);
    outCamera = ToOwMatrix(viewXm);
    outViewProj = ToOwMatrix(DirectX::XMMatrixMultiply(viewXm, projXm));
}

// Helper to build a synthetic enemy entity with a head capsule and valid native hitboxes.
OW::c_entity MakeSyntheticEnemy(uint64_t addr,
                                const OW::Vector3& headPos,
                                float headRadius,
                                bool vis,
                                DWORD nowMs) {
    OW::c_entity e{};
    e.address = addr;
    e.LinkBase = addr;
    e.LinkParent = addr + 0x10;
    e.VelocityBase = addr + 0x400;
    e.Alive = true;
    e.death_known = true;
    e.is_dead = false;
    e.Team = true;
    e.team_known = true;
    e.Vis = vis;
    e.HeroID = OW::eHero::HERO_ASHE;
    e.PlayerHealth = 200.0f;
    e.PlayerHealthMax = 200.0f;
    e.roster_state = OW::EntityRosterState::Fresh;
    e.actor_generation = 1;
    e.connection_epoch = 1;
    e.scene_generation = OW::EntitySceneGeneration();
    e.body_authority_revision = 1;
    e.anchor_sample_tick_ms = nowMs;
    e.position_sample_tick_ms = nowMs;
    e.death_sample_tick_ms = nowMs;
    e.health_sample_tick_ms = nowMs;
    e.render_sample_tick_ms = nowMs;
    e.skeleton_sample_tick_ms = nowMs;
    e.last_seen_tick_ms = nowMs;
    e.last_discovered_tick_ms = nowMs;
    e.skeleton_revision = 1;
    e.sample_time_us = static_cast<uint64_t>(nowMs) * 1000ULL;

    e.pos = OW::Vector3(headPos.X, headPos.Y - 1.55f, headPos.Z);
    e.head_pos = headPos;
    e.neck_pos = OW::Vector3(headPos.X, headPos.Y - 0.18f, headPos.Z);
    e.chest_pos = OW::Vector3(headPos.X, headPos.Y - 0.45f, headPos.Z);
    const OW::Vector3 pelvisPos(headPos.X, headPos.Y - 0.85f, headPos.Z);

    e.skeleton_bones.fill(e.pos);
    e.skeleton_bone_valid.fill(false);
    for (size_t s = 0; s < OW::Plexies20260609::kSkeletonSlotCount; ++s) {
        const int boneId = OW::Plexies20260609::HitboxBoneIdForRenderSlot(s);
        if (boneId == OW::BONE_HEAD) {
            e.skeleton_bones[s] = e.head_pos;
            e.skeleton_bone_valid[s] = true;
        } else if (boneId == OW::BONE_NECK) {
            e.skeleton_bones[s] = e.neck_pos;
            e.skeleton_bone_valid[s] = true;
        } else if (boneId == OW::BONE_CHEST) {
            e.skeleton_bones[s] = e.chest_pos;
            e.skeleton_bone_valid[s] = true;
        } else if (boneId == OW::BONE_PELVIS) {
            e.skeleton_bones[s] = pelvisPos;
            e.skeleton_bone_valid[s] = true;
        }
    }

    // Native hitbox sample: identity world + identity pose, capsule centered at headPos.
    auto& nh = e.native_hitboxes;
    nh.modelBase = e.VelocityBase;
    nh.skeletonRevision = e.skeleton_revision;
    nh.tick = nowMs;
    OW::ModelWorld::QstRecord qst{};
    qst.q[3] = 1.0f;
    qst.scale[0] = 1.0f;
    qst.scale[1] = 1.0f;
    qst.scale[2] = 1.0f;
    nh.world.Set(e.VelocityBase, qst);
    nh.world.sampleAnchor = e.pos;

    OW::ModelShapes::Shape headShape{};
    headShape.boneId = OW::BONE_HEAD;
    headShape.critical = OW::ModelShapes::CriticalState::Critical;
    headShape.radius = headRadius;
    headShape.a = OW::Vector3(headPos.X, headPos.Y - 0.04f, headPos.Z);
    headShape.b = OW::Vector3(headPos.X, headPos.Y + 0.04f, headPos.Z);
    nh.shapes.push_back(headShape);

    OW::ModelShapes::Pose identityPose{};
    identityPose.q[3] = 1.0f;
    identityPose.scale[0] = 1.0f;
    identityPose.scale[1] = 1.0f;
    identityPose.scale[2] = 1.0f;
    nh.poses.push_back(identityPose);
    return e;
}

// ============================================================================
// 1. VisibilityCapabilities & 4 Providers Contract + BuildBoneWorldShapes
// ============================================================================
bool TestVisibilityCapabilitiesAndProviders() {
    using namespace OW;
    using namespace OW::Visibility;

    // Mode-level capability matrix
    const auto cLite = ResolveModeVisibilityCapabilities(VisibilityPolicy::Lite);
    if (cLite.perBoneOcclusion || cLite.leakShotMode || cLite.cornerGeometry ||
        cLite.dynamicColliderCheck || cLite.staticWorldQuery || cLite.multipointExposure ||
        cLite.contourFallback) {
        return false;
    }

    const auto cVision = ResolveModeVisibilityCapabilities(VisibilityPolicy::Vision);
    if (!cVision.contourFallback || cVision.perBoneOcclusion || cVision.leakShotMode ||
        cVision.cornerGeometry || cVision.dynamicColliderCheck || cVision.staticWorldQuery ||
        cVision.multipointExposure) {
        return false;
    }

    const auto cRay = ResolveModeVisibilityCapabilities(VisibilityPolicy::RayWorld);
    if (!cRay.perBoneOcclusion || !cRay.leakShotMode || !cRay.cornerGeometry ||
        !cRay.dynamicColliderCheck || cRay.staticWorldQuery || cRay.multipointExposure ||
        cRay.contourFallback) {
        return false;
    }

    const auto cHybrid = ResolveModeVisibilityCapabilities(VisibilityPolicy::HybridEmbreeWorldAndBarrier);
    if (!cHybrid.perBoneOcclusion || !cHybrid.leakShotMode || !cHybrid.cornerGeometry ||
        !cHybrid.dynamicColliderCheck || !cHybrid.staticWorldQuery || !cHybrid.multipointExposure ||
        cHybrid.contourFallback) {
        return false;
    }

    // Runtime capability degradation when Embree is loaded & Unicorn is detached (Mode 3)
    const auto cEmbreeOnly = ResolveRuntimeVisibilityCapabilities(
        VisibilityPolicy::HybridEmbreeWorld, /*embreeStaticReady=*/true, /*unicornServiceReady=*/false);
    if (!cEmbreeOnly.staticWorldQuery || !cEmbreeOnly.multipointExposure ||
        !cEmbreeOnly.perBoneOcclusion || !cEmbreeOnly.leakShotMode || !cEmbreeOnly.cornerGeometry ||
        cEmbreeOnly.dynamicColliderCheck) {
        return false;
    }

    // Runtime degradation when Embree is unloaded & Unicorn is bound (Mode 3 -> UniCore parity)
    const auto cUnicornOnly = ResolveRuntimeVisibilityCapabilities(
        VisibilityPolicy::HybridEmbreeWorld, /*embreeStaticReady=*/false, /*unicornServiceReady=*/true);
    if (cUnicornOnly.staticWorldQuery || cUnicornOnly.multipointExposure ||
        !cUnicornOnly.perBoneOcclusion || !cUnicornOnly.dynamicColliderCheck) {
        return false;
    }

    // Provider factory returns 4 orthogonal providers
    if (SelectVisibilityProvider(0).Kind() != ProviderKind::Lite ||
        SelectVisibilityProvider(1).Kind() != ProviderKind::Vision ||
        SelectVisibilityProvider(2).Kind() != ProviderKind::UniCoreRay ||
        SelectVisibilityProvider(3).Kind() != ProviderKind::HybridEmbree) {
        return false;
    }

    // TargetSolution <-> TargetCandidate round-trip preserves new fields
    TargetSolution sol{};
    sol.valid = true;
    sol.tier = VisibilityTier::Engageable;
    sol.visibilityPolicy = VisibilityPolicy::HybridEmbreeWorld;
    sol.visibilityCapabilities = cHybrid;
    sol.exposureRatioMeasured = true;
    sol.multipointExposureRatio = 0.75f;
    sol.peekSide = PeekSide::Right;
    sol.blockingWallNormal = Vector3(0.0f, 0.0f, -1.0f);
    sol.hasBlockingWallNormal = true;
    sol.motion.verticalAcceleration = -17.5f;
    sol.motion.isBallistic = true;
    sol.motion.doubleJumpConsumed = true;

    const TargetCandidate cand = sol.ToCandidate();
    const TargetSolution roundTrip = TargetSolution::FromCandidate(cand);
    if (roundTrip.visibilityCapabilities != cHybrid ||
        !roundTrip.exposureRatioMeasured ||
        !Near(roundTrip.multipointExposureRatio, 0.75f) ||
        roundTrip.peekSide != PeekSide::Right ||
        !roundTrip.hasBlockingWallNormal ||
        !Near(roundTrip.blockingWallNormal.Z, -1.0f) ||
        !roundTrip.motion.isBallistic ||
        !roundTrip.motion.doubleJumpConsumed ||
        !Near(roundTrip.motion.verticalAcceleration, -17.5f)) {
        return false;
    }

    // Shared BuildBoneWorldShapes + ScaleBoneWorldShapes zero-alloc verification
    const DWORD now = GetTickCount();
    const c_entity enemy = MakeSyntheticEnemy(0x1001, Vector3(1.0f, 1.6f, 10.0f), 0.20f, true, now);
    ScopedZeroAllocCheck noAlloc;
    const BoneWorldShapeBuffer shapes = BuildBoneWorldShapes(enemy, BONE_HEAD, Vector3(0.5f, 0.0f, 0.0f), 1.0f, true);
    const BoneWorldShapeBuffer scaled = ScaleBoneWorldShapes(shapes, 0.5f);
    if (noAlloc.Count() != 0) {
        return false;
    }
    if (shapes.count != 1 || !Near(shapes.shapes[0].radius, 0.20f) ||
        !Near(shapes.shapes[0].a.X, 1.5f) ||
        scaled.count != 1 || !Near(scaled.shapes[0].radius, 0.10f)) {
        return false;
    }

    return true;
}

// ============================================================================
// 2. P0 multipointExposureRatio Semantics (No Inversion!)
// ============================================================================
bool TestMultipointExposureRatioSemantics() {
    using namespace OW;
    using namespace OW::Visibility;

    // Build a static wall blocking X <= 0.0 at Z = 5.0 (Y in [-1, 5]).
    std::vector<Vector3> verts;
    std::vector<uint32_t> indices;
    AppendBox(verts, indices, Vector3(-10.0f, -1.0f, 4.9f), Vector3(0.0f, 5.0f, 5.1f));

    EmbreeWorld::EmbreeWorldScene world;
    if (!world.LoadFromTriangles(verts, indices, 0x0688, "ExposureTest")) {
        return false;
    }
    const auto scene = world.Snapshot();
    if (!scene || !scene->Valid()) return false;

    const DWORD now = GetTickCount();
    const Vector3 eye(0.0f, 1.6f, 0.0f);

    FrameContext ctx{};
    ctx.visibilityMode = 3;
    ctx.policy = VisibilityPolicy::HybridEmbreeWorld;
    ctx.barrierPolicy = BarrierPolicy::IgnoreBarrier;
    ctx.nowMs = now;
    ctx.now64Ms = GetTickCount64();
    ctx.embreeScene = scene;
    ctx.camera = eye;
    ctx.cameraForward = Vector3(0.0f, 0.0f, 1.0f);
    ctx.cameraValid = true;
    ctx.ignoreInvisible = true;

    const auto& hybridProvider = SelectVisibilityProvider(3);

    auto evalHead = [&](const Vector3& headPos, bool vis, bool isTop1) {
        c_entity enemy = MakeSyntheticEnemy(0x2001, headPos, 0.22f, vis, now);
        BoneVisibilityRequest req{};
        req.entity = &enemy;
        req.entityKey = enemy.address;
        req.boneId = BONE_HEAD;
        req.isHeadOrCritical = true;
        req.isTop1Candidate = isTop1;
        req.measureFullExposure = isTop1;
        req.hitboxScaleFactor = 1.0f;
        req.rootPosition = headPos;
        req.resolvedAimPoint = headPos;
        req.chordPlan.segmentCount = 1;
        req.chordPlan.impactPoint = headPos;
        req.chordPlan.segments[0] = {eye, headPos};
        req.baseActorDecision.actor = RayDecisionStatus::Hit;
        BoneVisibilityResult res{};
        hybridProvider.EvaluateBoneVisibility(ctx, req, res);
        return res;
    };

    // Case A: Fully exposed target far from wall (X = +3.0, Z = 10.0) -> exposure == 1.0f!
    const auto openRes = evalHead(Vector3(3.0f, 1.6f, 10.0f), true, true);
    if (!openRes.allowsSelection || !openRes.exposureRatioMeasured ||
        !Near(openRes.multipointExposureRatio, 1.0f, 1e-3f) ||
        openRes.usedMultipointEdge) {
        return false;
    }

    // Case B: Non-Top1 fully exposed target -> still 1.0f (never inverted 0.0f!)
    const auto openNonTop1 = evalHead(Vector3(3.0f, 1.6f, 10.0f), true, false);
    if (!openNonTop1.allowsSelection || !openNonTop1.exposureRatioMeasured ||
        !Near(openNonTop1.multipointExposureRatio, 1.0f, 1e-3f)) {
        return false;
    }

    // Case C: Bone center occluded slightly behind wall (X = -0.05, Z = 10.0, radius = 0.22)
    // Right edge pokes out to X = +0.12 -> edge visible, 0 < exposure < 1!
    const auto peekEdgeRes = evalHead(Vector3(-0.05f, 1.6f, 10.0f), false, true);
    if (!peekEdgeRes.allowsSelection || !peekEdgeRes.usedMultipointEdge ||
        !peekEdgeRes.exposureRatioMeasured ||
        !(peekEdgeRes.multipointExposureRatio > 0.0f && peekEdgeRes.multipointExposureRatio < 1.0f)) {
        return false;
    }

    // Case D: Bone center CLEAR right next to wall edge (X = +0.05, Z = 10.0, radius = 0.22)
    // Left half of capsule is still clipped by wall -> Top-1 full scan reports 0 < exposure < 1!
    const auto nearCoverRes = evalHead(Vector3(0.05f, 1.6f, 10.0f), true, true);
    if (!nearCoverRes.allowsSelection || nearCoverRes.usedMultipointEdge ||
        !nearCoverRes.exposureRatioMeasured ||
        !(nearCoverRes.multipointExposureRatio > 0.0f && nearCoverRes.multipointExposureRatio < 1.0f)) {
        return false;
    }

    // Crucial monotonicity invariant: fully open >= near-cover >= peeking edge > deep cover (0.0f)
    const auto deepCoverRes = evalHead(Vector3(-3.0f, 1.6f, 10.0f), false, true);
    if (deepCoverRes.allowsSelection || !deepCoverRes.exposureRatioMeasured ||
        !Near(deepCoverRes.multipointExposureRatio, 0.0f, 1e-3f)) {
        return false;
    }
    if (!(openRes.multipointExposureRatio > nearCoverRes.multipointExposureRatio &&
          nearCoverRes.multipointExposureRatio > peekEdgeRes.multipointExposureRatio &&
          peekEdgeRes.multipointExposureRatio > deepCoverRes.multipointExposureRatio)) {
        return false;
    }

    // Case E: Lite provider leaves exposureRatioMeasured == false
    const auto& liteProvider = SelectVisibilityProvider(0);
    c_entity liteEnemy = MakeSyntheticEnemy(0x2002, Vector3(3.0f, 1.6f, 10.0f), 0.22f, true, now);
    FrameContext liteCtx = ctx;
    liteCtx.visibilityMode = 0;
    liteCtx.policy = VisibilityPolicy::Lite;
    BoneVisibilityRequest liteReq{};
    liteReq.entity = &liteEnemy;
    liteReq.entityKey = liteEnemy.address;
    liteReq.boneId = BONE_HEAD;
    liteReq.rootPosition = liteEnemy.head_pos;
    liteReq.resolvedAimPoint = liteEnemy.head_pos;
    liteReq.chordPlan.segmentCount = 1;
    liteReq.chordPlan.impactPoint = liteEnemy.head_pos;
    liteReq.baseActorDecision.actor = RayDecisionStatus::Hit;
    BoneVisibilityResult liteRes{};
    liteProvider.EvaluateBoneVisibility(liteCtx, liteReq, liteRes);
    if (!liteRes.allowsSelection || liteRes.exposureRatioMeasured) {
        return false;
    }

    return true;
}

// ============================================================================
// 3. P0 InSelectedAimHitWindow Static Wall Block & Unified Auto-Fire Gate
// ============================================================================
std::atomic<bool> g_mockStaticBlocked{false};

bool MockStaticOccludedHook(const OW::Vector3&, const OW::Vector3&) noexcept {
    return g_mockStaticBlocked.load(std::memory_order_acquire);
}

bool TestInSelectedAimHitWindowStaticWallBlock() {
    using namespace OW;

    TargetCandidate cand{};
    cand.valid = true;
    cand.tier = VisibilityTier::Engageable;
    cand.reactionRemainingMs = 0.0f;
    cand.visibilityPolicy = VisibilityPolicy::HybridEmbreeWorld;
    cand.visibilityCapabilities = ResolveModeVisibilityCapabilities(VisibilityPolicy::HybridEmbreeWorld);
    cand.hitAcceptance = HitAcceptance::SelectedOnly;
    cand.boneId = BONE_HEAD;
    cand.rawAimPoint = Vector3(0.0f, 1.6f, 10.0f);
    cand.predictedAimPoint = Vector3(0.0f, 1.6f, 10.0f);
    cand.aimPoint = Vector3(0.0f, 1.6f, 10.0f);
    cand.effectiveHitWindow = 0.25f;
    cand.ray.actor = RayDecisionStatus::Hit;
    cand.ray.world = RayDecisionStatus::Clear;
    cand.ray.ageMs = 0;
    // Default entitySnapshot has empty native_hitboxes -> exercises bone fallback path first.

    const Vector3 camera(0.0f, 1.6f, 0.0f);
    const Vector3 viewAngle(0.0f, 0.0f, 0.0f);  // Looking straight along +Z

    RegisterHitWindowStaticOccludedHook(&MockStaticOccludedHook);

    // Clear static path -> allowed
    g_mockStaticBlocked.store(false, std::memory_order_release);
    if (!InSelectedAimHitWindow(cand, viewAngle, viewAngle, camera, cand.aimPoint)) {
        RegisterHitWindowStaticOccludedHook(nullptr);
        return false;
    }
    if (!InAllowedAimHitWindow(cand, viewAngle, viewAngle, camera, cand.aimPoint, 0)) {
        RegisterHitWindowStaticOccludedHook(nullptr);
        return false;
    }

    // Blocked by static Embree wall -> MUST reject in InSelectedAimHitWindow & L148/L215 fallbacks!
    g_mockStaticBlocked.store(true, std::memory_order_release);
    if (InSelectedAimHitWindow(cand, viewAngle, viewAngle, camera, cand.aimPoint)) {
        RegisterHitWindowStaticOccludedHook(nullptr);
        return false;
    }
    if (InAllowedAimHitWindow(cand, viewAngle, viewAngle, camera, cand.aimPoint, 0)) {
        RegisterHitWindowStaticOccludedHook(nullptr);
        return false;
    }

    // Also test native-hitbox path of InSelectedAimHitWindow with static wall blocked
    const DWORD now = GetTickCount();
    cand.entitySnapshot = MakeSyntheticEnemy(0x3001, Vector3(0.0f, 1.6f, 10.0f), 0.25f, true, now);
    cand.nativeHitWindow.projectileRadius = 0.0f;
    cand.nativeHitWindow.hitboxScalePercent = 100.0f;
    if (InSelectedAimHitWindow(cand, viewAngle, viewAngle, camera, cand.aimPoint)) {
        RegisterHitWindowStaticOccludedHook(nullptr);
        return false;
    }
    g_mockStaticBlocked.store(false, std::memory_order_release);
    if (!InSelectedAimHitWindow(cand, viewAngle, viewAngle, camera, cand.aimPoint)) {
        RegisterHitWindowStaticOccludedHook(nullptr);
        return false;
    }

    // Supported native weapon aiming off-target MUST stay fail-closed.
    const Vector3 offAngle(0.0f, 0.25f, 0.0f);
    if (InSelectedAimHitWindow(cand, offAngle, viewAngle, camera, cand.aimPoint)) {
        RegisterHitWindowStaticOccludedHook(nullptr);
        return false;
    }

    // Unsupported native weapon class (Shotgun/Beam/Melee -> projectileRadius = -1.0f)
    // MUST fall back cleanly to angular hit window instead of failing closed!
    TargetCandidate shotgunCand = cand;
    shotgunCand.nativeHitWindow.projectileRadius = -1.0f;
    if (!InSelectedAimHitWindow(shotgunCand, viewAngle, viewAngle, camera, shotgunCand.aimPoint)) {
        RegisterHitWindowStaticOccludedHook(nullptr);
        return false;
    }
    if (!InAllowedAimHitWindow(shotgunCand, viewAngle, viewAngle, camera, shotgunCand.aimPoint,
                               static_cast<SkeletonBoneMask>(1u << 0))) {
        RegisterHitWindowStaticOccludedHook(nullptr);
        return false;
    }
    // Static wall block MUST still apply on the angular fallback path for Shotgun/Beam/Melee.
    g_mockStaticBlocked.store(true, std::memory_order_release);
    if (InSelectedAimHitWindow(shotgunCand, viewAngle, viewAngle, camera, shotgunCand.aimPoint)) {
        RegisterHitWindowStaticOccludedHook(nullptr);
        return false;
    }
    g_mockStaticBlocked.store(false, std::memory_order_release);

    RegisterHitWindowStaticOccludedHook(nullptr);

    // Unified CandidateAutoFireGateAllowed (capability-driven overload)
    if (!CandidateAutoFireGateAllowed(cand)) return false;
    cand.reactionRemainingMs = 50.0f;
    if (CandidateAutoFireGateAllowed(cand)) return false;
    cand.reactionRemainingMs = 0.0f;
    cand.barrierPolicy = BarrierPolicy::WaitBarrierDrop;
    cand.hitKind = TraceHitKind::Barrier;
    if (CandidateAutoFireGateAllowed(cand)) return false;
    cand.hitKind = TraceHitKind::None;
    cand.ray.barrierCheckRequired = true;
    cand.ray.barrier = RayDecisionStatus::Clear;
    if (!CandidateAutoFireGateAllowed(cand)) return false;

    return true;
}

// ============================================================================
// 4. P1 Zero-Alloc Embree Peek Probing + 25ms Parked Throttle + Corner Metadata
// ============================================================================
bool TestZeroAllocPeekProbingAndParkedThrottle() {
    using namespace OW;
    using namespace OW::Visibility;

    // Wall blocking X <= 0.0 at Z = 5.0 (camera at Z = 0 looking +Z; wall normal toward camera is -Z).
    std::vector<Vector3> verts;
    std::vector<uint32_t> indices;
    AppendBox(verts, indices, Vector3(-8.0f, -1.0f, 4.9f), Vector3(0.0f, 5.0f, 5.1f));

    EmbreeWorld::EmbreeWorldScene world;
    if (!world.LoadFromTriangles(verts, indices, 0x0688, "PeekZeroAllocTest")) {
        return false;
    }
    const auto scene = world.Snapshot();
    if (!scene || !scene->Valid()) return false;

    const Vector3 eye(0.0f, 1.6f, 0.0f);
    const Vector3 hiddenTarget(-1.2f, 1.6f, 10.0f);
    const Vector3 targetVel(5.5f, 0.0f, 0.0f);  // Running right toward corner X = 0
    const Vector3 camFwd(0.0f, 0.0f, 1.0f);

    // A. Prove ZERO heap allocations inside EstimatePeekCornerDistance & ProbeBoneMultipoints!
    const DWORD now = GetTickCount();
    const c_entity enemy = MakeSyntheticEnemy(0x4001, Vector3(-0.05f, 1.6f, 10.0f), 0.22f, false, now);
    const BoneWorldShapeBuffer shapes = BuildBoneWorldShapes(enemy, BONE_HEAD, {}, 1.0f, true);

    HybridRay::PeekDistanceEstimate peekEst{};
    HybridRay::MultipointProbeResult mpRes{};
    {
        ScopedZeroAllocCheck zeroAlloc;
        peekEst = HybridRay::EstimatePeekCornerDistance(
            *scene, eye, hiddenTarget, targetVel, camFwd);
        mpRes = HybridRay::ProbeBoneMultipoints(
            *scene, eye, shapes.Span(), enemy.head_pos, true, {}, 0.78f, true);
        if (zeroAlloc.Count() != 0) {
            std::cerr << "  ZeroAllocCheck failed: allocCount=" << zeroAlloc.Count() << '\n';
            return false;
        }
    }
    if (!peekEst.cornerFound || !peekEst.hasBlockingWallNormal ||
        peekEst.bestSide == PeekSide::None ||
        !Near(peekEst.distanceToVisibleMeters, 1.2f, 0.05f) ||
        !Near(std::fabs(peekEst.blockingWallNormal.Z), 1.0f, 0.1f)) {
        return false;
    }
    if (!mpRes.anyVisible || mpRes.testedPoints == 0) {
        return false;
    }

    // B. Verify PreAim parked corner probe throttle (~25ms) & PeekSide / wallNormal propagation.
    PreAim::PreAimTracker tracker{};
    const uint64_t t0 = 10000;
    const bool entered = tracker.Update(
        0x4001, 1, t0, 5.0f, 10.0f, 15.0f, 12.0f,
        eye, hiddenTarget, camFwd, targetVel, false, true);
    if (!entered || tracker.Phase() != PreAimPhase::Positioning) {
        return false;
    }

    const auto& hybridProvider = SelectVisibilityProvider(3);
    FrameContext ctx{};
    ctx.visibilityMode = 3;
    ctx.policy = VisibilityPolicy::HybridEmbreeWorld;
    ctx.now64Ms = t0;
    ctx.embreeScene = scene;
    ctx.camera = eye;
    ctx.cameraForward = camFwd;
    ctx.cameraValid = true;

    PreAimCornerRequest cReq{};
    cReq.entityKey = 0x4001;
    cReq.actorGeneration = 1;
    cReq.targetPos = hiddenTarget;
    cReq.targetVelocity = targetVel;
    cReq.maxFanWidthMeters = 4.0f;
    cReq.seedHitKind = TraceHitKind::World;
    cReq.tracker = &tracker;

    const auto r1 = hybridProvider.ResolvePreAimCorner(ctx, cReq);
    if (!r1.handledSynchronously || r1.usedCachedThrottled || !r1.cornerFound ||
        !r1.hasBlockingWallNormal || r1.peekSide == PeekSide::None) {
        return false;
    }

    // Park crosshair at corner -> PreAimPhase::Parked
    tracker.ObserveParkCrosshairError(0.2f);
    if (tracker.Phase() != PreAimPhase::Parked) {
        return false;
    }

    // At t0 + 10ms (< 25ms): MUST throttle & reuse cached corner metadata!
    ctx.now64Ms = t0 + 10;
    const auto r2 = hybridProvider.ResolvePreAimCorner(ctx, cReq);
    if (!r2.handledSynchronously || !r2.usedCachedThrottled ||
        r2.peekSide != r1.peekSide || !r2.hasBlockingWallNormal ||
        !Near(r2.peekDistanceMeters, r1.peekDistanceMeters, 1e-4f)) {
        return false;
    }

    // At t0 + 30ms (>= 25ms): MUST refresh cleanly!
    ctx.now64Ms = t0 + 30;
    const auto r3 = hybridProvider.ResolvePreAimCorner(ctx, cReq);
    if (!r3.handledSynchronously || r3.usedCachedThrottled || !r3.cornerFound ||
        r3.peekSide != r1.peekSide || !r3.hasBlockingWallNormal) {
        return false;
    }

    return true;
}

// ============================================================================
// 5. P1 Empirical Actor Gravity (17.5 / 30.0) & ActorVerticalMotionTracker
// ============================================================================
bool TestEmpiricalActorGravityAndMotionState() {
    using namespace OW;
    using namespace OW::TrajectoryRay;

    // A. Constants: actor gravity is 17.5f / v_term = 30.0f; projectile gravity untouched at 9.8f!
    if (!Near(kDefaultActorGravityMps2, 17.5f, 1e-5f) ||
        !Near(kActorTerminalFallSpeedMps, 30.0f, 1e-5f)) {
        return false;
    }
    ProjectileRuntimeSpec projSpec{};
    if (!Near(projSpec.gravityAcceleration, 9.8f, 1e-5f)) {
        return false;
    }
    PredictionProfile predProfile{};
    if (!Near(predProfile.projectile.gravityAcceleration, 9.8f, 1e-5f)) {
        return false;
    }

    // B. Rising zero-drag vs falling quadratic drag acceleration
    if (!Near(ExpectedActorVerticalAcceleration(5.7f), -17.5f, 1e-4f)) return false;
    if (!Near(ExpectedActorVerticalAcceleration(17.75f), -17.5f, 1e-4f)) return false;
    // At vy = -15 m/s (0.5 * v_term), a = -17.5 * (1 - 0.25) = -13.125 m/s^2
    if (!Near(ExpectedActorVerticalAcceleration(-15.0f), -13.125f, 1e-4f)) return false;

    // C. Empirical 12m free-fall check (exact analytical closed-form for deltaH=12.0m, g0=17.5, v_term=30.0:
    //    t_land = 1.21711s, v_y = -18.31993 m/s; matches report §2.1 live 12.076m capture ~1.215s / -18.298 m/s)
    const float tLand12m = PredictActorLandingTimeSec(12.0f, 0.0f, 0.0f);
    if (!Near(tLand12m, 1.2171f, 0.005f)) return false;
    float vyAtLand = 0.0f;
    const float yAtLand = PredictActorVerticalPosition(12.0f, 0.0f, tLand12m, &vyAtLand);
    if (!Near(yAtLand, 0.0f, 1e-3f) || !Near(vyAtLand, -18.320f, 0.01f)) return false;

    // D. Flat single jump check (Ashe/Genji v0 = 5.71 m/s -> t_apex ~ 0.326s, t_land ~ 0.653s)
    float tApex = 0.0f, yApex = 0.0f;
    PredictActorApex(0.0f, 5.71f, tApex, yApex);
    if (!Near(tApex, 0.3263f, 0.005f) || !Near(yApex, 0.9315f, 0.01f)) return false;
    const float tJumpLand = PredictActorLandingTimeSec(0.0f, 5.71f, 0.0f);
    if (!Near(tJumpLand, 0.653f, 0.01f)) return false;
    const float yAfterJump = PredictActorVerticalPosition(0.0f, 5.71f, tJumpLand);
    if (!Near(yAfterJump, 0.0f, 1e-3f)) return false;

    // E. Mid-fall landing-time inverse consistency (y0 = 5.0, vy0 = -10.0 -> groundY = 0.0)
    const float tMidLand = PredictActorLandingTimeSec(5.0f, -10.0f, 0.0f);
    const float yMidLand = PredictActorVerticalPosition(5.0f, -10.0f, tMidLand);
    if (!Near(yMidLand, 0.0f, 1e-3f)) return false;

    // F. ActorVerticalMotionTracker: ballistic jump + AirborneApex + glide rejection + Genji double jump + SuddenStop
    ActorVerticalMotionTracker tracker;
    uint64_t tUs = 1000000ULL;

    // Ballistic rising -> apex (g = 17.5 m/s^2)
    float vy = 5.71f;
    ActorVerticalMotionObservation obs{};
    for (int step = 0; step < 30; ++step) {
        obs = tracker.Observe(0x5001, 1, tUs, Vector3(0.0f, vy, 0.0f));
        tUs += 10000ULL;  // 10ms steps
        vy -= 17.5f * 0.010f;
    }
    // After 300ms: vy == +0.46 m/s -> near apex with a_meas == -17.5 m/s^2!
    obs = tracker.Observe(0x5001, 1, tUs, Vector3(0.0f, vy, 0.0f));
    if (!obs.isBallistic || !obs.isAirborneApex) return false;

    // Genji mid-air double jump impulse (vy jumps from -0.5 -> +5.5 -> +8.95 m/s while airborne)
    tUs += 10000ULL;
    obs = tracker.Observe(0x5001, 1, tUs, Vector3(0.0f, -0.50f, 0.0f));
    if (obs.doubleJumpConsumed) return false;
    tUs += 10000ULL;
    obs = tracker.Observe(0x5001, 1, tUs, Vector3(0.0f, 8.95f, 0.0f));
    if (!obs.doubleJumpConsumed) return false;

    // Glider (Echo holding space at constant vy = -4.0 m/s): isBallistic MUST be false!
    uint64_t tEcho = 2000000ULL;
    ActorVerticalMotionObservation echoObs{};
    for (int i = 0; i < 6; ++i) {
        echoObs = tracker.Observe(0x5002, 1, tEcho, Vector3(3.0f, -4.0f, 0.0f));
        tEcho += 10000ULL;
    }
    if (echoObs.isBallistic) return false;

    // Ground horizontal SuddenStop (5.5 m/s -> 0.1 m/s)
    uint64_t tStop = 3000000ULL;
    tracker.Observe(0x5003, 1, tStop, Vector3(5.5f, 0.0f, 0.0f));
    tStop += 20000ULL;
    tracker.Observe(0x5003, 1, tStop, Vector3(5.5f, 0.0f, 0.0f));
    tStop += 20000ULL;
    const auto stopObs = tracker.Observe(0x5003, 1, tStop, Vector3(0.1f, 0.0f, 0.0f));
    if (!stopObs.isSuddenStop) return false;

    return true;
}

// ============================================================================
// 6. P0 HybridEmbreeProvider behind-cover lead guard vs parabolic over-wall (Decision #8)
// ============================================================================
bool TestParabolicOverWallLeadGuard() {
    using namespace OW;
    using namespace OW::Visibility;

    std::vector<Vector3> verts;
    std::vector<uint32_t> indices;
    // Low wall at z = 5.0m, x in [-4, 4], y in [0, 2.2m]:
    // blocks straight line at y=1.5m, cleared by a parabolic arc peaking at y=3.5m.
    verts.push_back(Vector3(-4.0f, 0.0f, 5.0f));
    verts.push_back(Vector3( 4.0f, 0.0f, 5.0f));
    verts.push_back(Vector3( 4.0f, 2.2f, 5.0f));
    verts.push_back(Vector3(-4.0f, 2.2f, 5.0f));
    indices = {0, 1, 2, 0, 2, 3};

    EmbreeWorld::EmbreeWorldScene world;
    if (!world.LoadFromTriangles(verts, indices, 0x0688, "parabolic_low_wall_test")) {
        return false;
    }
    const auto scene = world.Snapshot();
    if (!scene || !scene->Valid()) {
        return false;
    }

    HybridEmbreeProvider provider;
    FrameContext fctx{};
    fctx.policy = VisibilityPolicy::HybridEmbreeWorld;
    fctx.camera = Vector3(0.0f, 1.5f, 0.0f);
    fctx.cameraForward = Vector3(0.0f, 0.0f, 1.0f);
    fctx.cameraValid = true;
    fctx.embreeScene = scene;
    fctx.unicornAttached = false;
    fctx.unicornSceneBound = false;
    fctx.nowMs = 1000;
    fctx.now64Ms = 1000;

    c_entity ent{};
    ent.Vis = false;
    ent.actor_generation = 1;
    ent.connection_epoch = 1;

    // Case 1: 2-segment parabolic over-wall arc for moving target behind low wall -> MUST allow!
    BoneVisibilityRequest paraReq{};
    paraReq.entity = &ent;
    paraReq.entityKey = 0x9301;
    paraReq.boneId = 17;
    paraReq.rootPosition = Vector3(0.0f, 1.5f, 10.0f);
    paraReq.resolvedAimPoint = Vector3(0.8f, 1.5f, 10.0f);
    paraReq.chordPlan.segmentCount = 2;
    paraReq.chordPlan.segmentKind = RaySegmentKind::ParabolicChord;
    paraReq.chordPlan.impactPoint = paraReq.resolvedAimPoint;
    paraReq.chordPlan.segments[0] = {fctx.camera, Vector3(0.4f, 3.5f, 5.0f)};
    paraReq.chordPlan.segments[1] = {Vector3(0.4f, 3.5f, 5.0f), paraReq.resolvedAimPoint};

    BoneVisibilityResult paraRes{};
    if (!provider.EvaluateBoneVisibility(fctx, paraReq, paraRes)) {
        return false;
    }
    if (paraRes.staticWorldOccluded || !paraRes.allowsSelection || !paraRes.allowsAutoFire) {
        return false;
    }

    // Case 2: Straight-line (segmentCount == 1) extrapolated past corner x=4.5 while root x=0
    // remains occluded behind wall -> MUST stay blocked by behind-cover lead guard!
    BoneVisibilityRequest straightReq = paraReq;
    straightReq.resolvedAimPoint = Vector3(4.5f, 1.5f, 10.0f);
    straightReq.chordPlan.segmentCount = 1;
    straightReq.chordPlan.segmentKind = RaySegmentKind::Direct;
    straightReq.chordPlan.impactPoint = straightReq.resolvedAimPoint;
    straightReq.chordPlan.segments[0] = {fctx.camera, straightReq.resolvedAimPoint};

    BoneVisibilityResult straightRes{};
    if (provider.EvaluateBoneVisibility(fctx, straightReq, straightRes)) {
        return false;
    }
    if (!straightRes.staticWorldOccluded || straightRes.allowsSelection || straightRes.allowsAutoFire) {
        return false;
    }

    // Case 3: Default-initialized chordPlan (segmentCount == 0) MUST normalize to 1-segment
    // direct ray and stay blocked by behind-cover lead guard!
    BoneVisibilityRequest defaultPlanReq = paraReq;
    defaultPlanReq.resolvedAimPoint = Vector3(4.5f, 1.5f, 10.0f);
    defaultPlanReq.chordPlan = TrajectoryRay::ParabolicChordPlan{};
    BoneVisibilityResult defaultPlanRes{};
    if (provider.EvaluateBoneVisibility(fctx, defaultPlanReq, defaultPlanRes)) {
        return false;
    }
    if (!defaultPlanRes.staticWorldOccluded ||
        defaultPlanRes.resolvedChordPlan.segmentCount != 1 ||
        defaultPlanRes.allowsSelection || defaultPlanRes.allowsAutoFire) {
        return false;
    }

    return true;
}

// ============================================================================
// 7. OW::in_range ±π Yaw Seam, SyncEmbreeMapState Mode-Toggle Retry & RayQueryBroker Churn
// ============================================================================
bool TestYawSeamInRangeAndRayBrokerLifecycle() {
    using namespace OW;

    // 7A. OW::in_range across South (±π) yaw seam and degenerate distance guards
    {
        const Vector3 mySouthPos(0.0f, 3.135f, 0.0f);
        const Vector3 enemySouthNeg(0.0f, -3.135f, 0.0f); // True angular delta ~= 0.0132 rad (~0.76 deg)
        const Vector3 myOrigin(0.0f, 1.5f, 0.0f);
        const Vector3 enemy10m(0.0f, 1.5f, -10.0f);
        // radius/dist = 0.5 / 10.0 = 0.05 rad (~2.86 deg) -> MUST be in range across ±π seam!
        if (!OW::in_range(mySouthPos, enemySouthNeg, myOrigin, enemy10m, 0.5f)) {
            return false;
        }
        // 180 deg apart -> MUST NOT be in range
        if (OW::in_range(Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 3.14f, 0.0f), myOrigin, enemy10m, 0.5f)) {
            return false;
        }
        // Zero / negative / NaN distance or radius -> MUST return false (no divide-by-zero +inf pass)
        if (OW::in_range(mySouthPos, mySouthPos, myOrigin, myOrigin, 0.5f)) {
            return false;
        }
        if (OW::in_range(mySouthPos, mySouthPos, myOrigin, enemy10m, 0.0f)) {
            return false;
        }
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        if (OW::in_range(mySouthPos, mySouthPos, myOrigin, Vector3(qnan, 1.5f, -10.0f), 0.5f)) {
            return false;
        }
    }

    // 7B. RayRuntime::SyncEmbreeMapState clears lastFailedMapIndex on mode-off so re-enabling retries
    {
        RayRuntime::UnloadEmbreeMap();
        const auto retryDir = std::filesystem::path(g_testConfigDir) / "embree_retry_0999";
        std::error_code ec;
        std::filesystem::remove_all(retryDir, ec);
        std::filesystem::create_directories(retryDir, ec);

        std::string err;
        // 1) Initial load with missing .tri fails and records lastFailedMapIndex = 0x0999
        if (RayRuntime::SyncEmbreeMapState(true, true, 0x0999u, retryDir.string(), &err) !=
            RayRuntime::EmbreeSyncAction::LoadFailed) {
            return false;
        }
        // 2) User switches HybridEmbree off -> must reset lastFailedMapIndex even when !HasLoadedEmbreeMap()
        if (RayRuntime::SyncEmbreeMapState(true, false, 0x0999u, retryDir.string(), &err) !=
            RayRuntime::EmbreeSyncAction::NoOp) {
            return false;
        }
        // 3) Materialize valid minimal OWTR v1 .tri file (0999_retry.tri)
        {
            struct OwtrHdr {
                char magic[4];
                uint32_t version;
                uint32_t vertexCount;
                uint32_t triangleCount;
            } hdr{{'O', 'W', 'T', 'R'}, 1u, 3u, 1u};
            const float verts[9] = {
                -1.0f, 0.0f, 5.0f,
                 1.0f, 0.0f, 5.0f,
                 0.0f, 2.0f, 5.0f
            };
            const uint32_t tris[3] = {0u, 1u, 2u};
            std::ofstream out(retryDir / "0999_retry.tri", std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
            out.write(reinterpret_cast<const char*>(verts), sizeof(verts));
            out.write(reinterpret_cast<const char*>(tris), sizeof(tris));
        }
        // 4) User re-enables HybridEmbree -> MUST retry and load 0x0999!
        if (RayRuntime::SyncEmbreeMapState(true, true, 0x0999u, retryDir.string(), &err) !=
                RayRuntime::EmbreeSyncAction::Loaded ||
            !RayRuntime::HasLoadedEmbreeMap() ||
            RayRuntime::LoadedEmbreeMapIndex() != 0x0999u) {
            RayRuntime::UnloadEmbreeMap();
            return false;
        }
        RayRuntime::UnloadEmbreeMap();
        std::filesystem::remove_all(retryDir, ec);
    }

    // 7C. RayQueryBroker rapid Attach -> SubmitBatch -> Detach -> Attach concurrency stress
    {
        class SlowMockBackend final : public EngineTrace::IBackend {
        public:
            std::atomic<int> inBackend{0};
            std::atomic<bool> destroyedWhileActive{false};
            const char* Name() const override { return "SlowMockBackend"; }
            bool BindScene(uint64_t) override { return true; }
            void ReleaseScene() override {}
            EngineTrace::Status Trace(const EngineTrace::Request&, EngineTrace::Result& res) override {
                inBackend.fetch_add(1, std::memory_order_acq_rel);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                res.fraction = 1.0f;
                res.latencyUs = 1000;
                inBackend.fetch_sub(1, std::memory_order_acq_rel);
                return EngineTrace::Status::Ok;
            }
        };

        EngineTrace::RayQueryBroker broker;
        broker.Start();
        for (uint64_t cycle = 1; cycle <= 12; ++cycle) {
            SlowMockBackend backend;
            EngineTrace::Service svc(&backend);
            broker.Attach(&svc);
            broker.SetScene(cycle);

            EngineTrace::RayQueryBroker::Query batch[3]{};
            for (uint8_t i = 0; i < 3; ++i) {
                batch[i].request.sceneEpoch = cycle;
                batch[i].request.start = {0.0f, 1.5f, 0.0f};
                batch[i].request.end = {static_cast<float>(i), 1.5f, 10.0f};
                batch[i].request.mask = 0x69ULL;
                batch[i].frame = cycle;
                batch[i].connectionEpoch = cycle;
                batch[i].sceneEpoch = cycle;
                batch[i].entityKey = 0xABC0ULL + i;
                batch[i].actorGeneration = 1;
                batch[i].boneId = 17;
                batch[i].sampleTick = static_cast<uint32_t>(GetTickCount());
            }
            broker.SubmitBatch(batch);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            // Detach MUST synchronously drain any in-flight TraceBatch wave before svc/backend go out of scope!
            broker.Detach();
            if (backend.inBackend.load(std::memory_order_acquire) != 0 || broker.HasService()) {
                broker.Stop();
                return false;
            }
            // Cache MUST have been cleared on Detach (zero stale results across cycles)
            if (broker.Latest(batch[0].request, cycle, cycle, cycle, batch[0].entityKey, 1, 17).has_value()) {
                broker.Stop();
                return false;
            }
        }
        broker.Stop();
    }

    return true;
}

}  // namespace

int main() {
    g_testConfigDir = (std::filesystem::temp_directory_path() / "v3_stage2_refactor_selftest").string();
    std::error_code ec;
    std::filesystem::create_directories(g_testConfigDir, ec);

    std::cout << "[1/6] Testing VisibilityCapabilities, 4 Providers & BuildBoneWorldShapes...\n";
    if (!TestVisibilityCapabilitiesAndProviders()) {
        return Fail("TestVisibilityCapabilitiesAndProviders");
    }

    std::cout << "[2/6] Testing P0 multipointExposureRatio semantics (no inversion)...\n";
    if (!TestMultipointExposureRatioSemantics()) {
        return Fail("TestMultipointExposureRatioSemantics");
    }

    std::cout << "[3/6] Testing P0 InSelectedAimHitWindow static wall block & unified fire gate...\n";
    if (!TestInSelectedAimHitWindowStaticWallBlock()) {
        return Fail("TestInSelectedAimHitWindowStaticWallBlock");
    }

    std::cout << "[4/6] Testing P1 zero-alloc Embree peek probing, 25ms parked throttle & corner metadata...\n";
    if (!TestZeroAllocPeekProbingAndParkedThrottle()) {
        return Fail("TestZeroAllocPeekProbingAndParkedThrottle");
    }

    std::cout << "[5/6] Testing P1 empirical actor gravity (17.5/30.0) & ActorVerticalMotionTracker...\n";
    if (!TestEmpiricalActorGravityAndMotionState()) {
        return Fail("TestEmpiricalActorGravityAndMotionState");
    }

    std::cout << "[6/7] Testing P0 HybridEmbree parabolic over-wall vs straight-line lead guard (Decision #8)...\n";
    if (!TestParabolicOverWallLeadGuard()) {
        return Fail("TestParabolicOverWallLeadGuard");
    }

    std::cout << "[7/7] Testing OW::in_range +-pi yaw seam, SyncEmbreeMapState retry & RayQueryBroker churn...\n";
    if (!TestYawSeamInRangeAndRayBrokerLifecycle()) {
        return Fail("TestYawSeamInRangeAndRayBrokerLifecycle");
    }

    std::cout << "PASS V3Stage2RefactorSelfTest (7/7)\n";
    return EXIT_SUCCESS;
}
