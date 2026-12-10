#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <WinSock2.h>
#include <Windows.h>

#include "Game/EmbreeWorldScene.hpp"
#include "Game/HybridRayConfluence.hpp"
#include "Game/Overwatch.hpp"
#include "Game/RayRuntime.hpp"
#include "Game/Target.hpp"
#include "config/UiPreferences.hpp"

#include <DirectXMath.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

Memory::~Memory() = default;

namespace {
std::string g_testConfigDir;
std::atomic<uint64_t> g_testSceneEpoch{0};
}

namespace OW::Config {
std::string ConfigDirectoryPath() { return g_testConfigDir; }
}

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
    std::cerr << "FAIL V3TargetMode3EndToEndSelfTest: " << msg << '\n';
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

// Configurable mock Unicorn backend recording every Trace request received.
class RecordingMockBackend final : public OW::EngineTrace::IBackend {
public:
    enum class Policy {
        AlwaysClear,
        AlwaysOccluded,
        DynamicWallXLeqZero,  // Blocks rays whose endpoint X <= 0.0 (simulates door/Mei wall/payload)
        DynamicPayloadLowCover,  // Blocks rays whose endpoint Y < 1.05 (simulates payload covering pelvis while head is exposed)
    };

    std::atomic<Policy> worldPolicy{Policy::AlwaysClear};
    std::atomic<bool> barrierBlocked{false};
    std::atomic<uint32_t> traceCount{0};
    std::atomic<uint32_t> barrierTraceCount{0};

    std::mutex reqMutex;
    std::vector<OW::EngineTrace::Request> recordedRequests;

    void ResetStats() {
        traceCount.store(0, std::memory_order_release);
        barrierTraceCount.store(0, std::memory_order_release);
        std::lock_guard<std::mutex> lock(reqMutex);
        recordedRequests.clear();
    }

    const char* Name() const override { return "mock-mode3-e2e"; }
    bool BindScene(uint64_t) override { return true; }
    void ReleaseScene() override {}

    OW::EngineTrace::Status Trace(const OW::EngineTrace::Request& request,
                                  OW::EngineTrace::Result& result) override {
        result = {};
        result.status = OW::EngineTrace::Status::Ok;
        result.latencyUs = 50;
        {
            std::lock_guard<std::mutex> lock(reqMutex);
            recordedRequests.push_back(request);
        }
        const uint64_t barrierMask = OW::RayRuntime::BarrierRayMask();
        if (barrierMask != 0 && request.mask == barrierMask) {
            barrierTraceCount.fetch_add(1, std::memory_order_relaxed);
            result.fraction = barrierBlocked.load(std::memory_order_acquire) ? 0.50f : 1.0f;
            return OW::EngineTrace::Status::Ok;
        }
        traceCount.fetch_add(1, std::memory_order_relaxed);
        switch (worldPolicy.load(std::memory_order_acquire)) {
        case Policy::AlwaysClear:
            result.fraction = 1.0f;
            break;
        case Policy::AlwaysOccluded:
            result.fraction = 0.50f;
            break;
        case Policy::DynamicWallXLeqZero:
            // Simulate a vertical dynamic wall covering X <= 0.0 at Z = 5.0 (halfway).
            result.fraction = (request.end.x <= 0.0f) ? 0.50f : 1.0f;
            break;
        case Policy::DynamicPayloadLowCover:
            // Simulate a dynamic payload blocking pelvis (Y < 1.05) while head/chest stay clear.
            result.fraction = (request.end.y < 1.05f) ? 0.50f : 1.0f;
            break;
        }
        return OW::EngineTrace::Status::Ok;
    }
};

OW::c_entity MakeLocalEntity(const OW::Vector3& pos, DWORD now, uint64_t sceneGen, uint64_t connEpoch) {
    OW::c_entity e{};
    e.address = 0x100000;
    e.LinkParent = 0x100000;
    e.LinkBase = 0x100000;
    e.VelocityBase = 0x100040;
    e.roster_key = 100;
    e.match_id = 100;
    e.actor_generation = 1;
    e.body_authority_revision = 1;
    e.connection_epoch = connEpoch;
    e.scene_generation = sceneGen;
    e.roster_state = OW::EntityRosterState::Fresh;
    e.body_valid = true;
    e.Alive = true;
    e.death_known = true;
    e.is_dead = false;
    e.Vis = true;
    e.Team = false;
    e.team_known = true;
    e.HeroID = OW::eHero::HERO_SOLDIER76;
    e.PlayerHealth = 250.0f;
    e.PlayerHealthMax = 250.0f;
    e.pos = pos;
    e.head_pos = OW::Vector3(pos.X, pos.Y + 1.65f, pos.Z);
    e.chest_pos = OW::Vector3(pos.X, pos.Y + 1.25f, pos.Z);
    e.anchor_sample_tick_ms = now;
    e.position_sample_tick_ms = now;
    e.death_sample_tick_ms = now;
    e.health_sample_tick_ms = now;
    e.skeleton_sample_tick_ms = now;
    e.last_seen_tick_ms = now;
    e.last_discovered_tick_ms = now;
    return e;
}

OW::c_entity MakeEnemyEntity(uint64_t key,
                             const OW::Vector3& rootPos,
                             const OW::Vector3& velocity,
                             bool entityVis,
                             DWORD now,
                             uint64_t sceneGen,
                             uint64_t connEpoch,
                             float headRadius = 0.22f) {
    OW::c_entity e{};
    e.address = 0x200000 + key * 0x100;
    e.LinkParent = e.address;
    e.LinkBase = e.address;
    e.VelocityBase = e.address + 0x40;
    e.roster_key = key;
    e.match_id = static_cast<uint32_t>(key);
    e.actor_generation = 1;
    e.body_authority_revision = 1;
    e.connection_epoch = connEpoch;
    e.scene_generation = sceneGen;
    e.roster_state = OW::EntityRosterState::Fresh;
    e.body_valid = true;
    e.Alive = true;
    e.death_known = true;
    e.is_dead = false;
    e.Vis = entityVis;
    e.Team = true;  // Enemy
    e.team_known = true;
    e.HeroID = OW::eHero::HERO_SOLDIER76;
    e.PlayerHealth = 250.0f;
    e.PlayerHealthMax = 250.0f;
    e.pos = rootPos;
    e.velocity = velocity;
    e.head_pos = OW::Vector3(rootPos.X, rootPos.Y + 1.65f, rootPos.Z);
    e.neck_pos = OW::Vector3(rootPos.X, rootPos.Y + 1.48f, rootPos.Z);
    e.chest_pos = OW::Vector3(rootPos.X, rootPos.Y + 1.25f, rootPos.Z);
    const OW::Vector3 pelvisPos(rootPos.X, rootPos.Y + 0.90f, rootPos.Z);
    e.anchor_sample_tick_ms = now;
    e.position_sample_tick_ms = now;
    e.death_sample_tick_ms = now;
    e.health_sample_tick_ms = now;
    e.skeleton_sample_tick_ms = now;
    e.last_seen_tick_ms = now;
    e.last_discovered_tick_ms = now;
    e.skeleton_revision = 1;

    // Populate skeleton slots for Head(17), Neck(16), Chest(3), Pelvis(1).
    e.skeleton_bones.fill(rootPos);
    e.skeleton_bone_valid.fill(false);
    auto setBoneSlot = [&](int boneId, const OW::Vector3& p) {
        for (size_t slot = 0; slot < OW::Plexies20260609::kSkeletonSlotCount; ++slot) {
            if (OW::Plexies20260609::HitboxBoneIdForRenderSlot(slot) == boneId) {
                e.skeleton_bones[slot] = p;
                e.skeleton_bone_valid[slot] = true;
                break;
            }
        }
    };
    setBoneSlot(OW::BONE_HEAD, e.head_pos);
    setBoneSlot(OW::BONE_NECK, e.neck_pos);
    setBoneSlot(OW::BONE_CHEST, e.chest_pos);
    setBoneSlot(OW::BONE_PELVIS, pelvisPos);

    // Populate native hitboxes (identity world + identity poses, local coords == world coords).
    auto& nh = e.native_hitboxes;
    nh.modelBase = e.VelocityBase;
    nh.skeletonRevision = e.skeleton_revision;
    nh.tick = now;
    OW::ModelWorld::QstRecord qst{};
    qst.q[3] = 1.0f;
    qst.scale[0] = 1.0f;
    qst.scale[1] = 1.0f;
    qst.scale[2] = 1.0f;
    nh.world.Set(e.VelocityBase, qst);
    nh.world.sampleAnchor = rootPos;

    auto addCapsule = [&](int boneId, const OW::Vector3& a, const OW::Vector3& b, float r,
                          OW::ModelShapes::CriticalState crit) {
        OW::ModelShapes::Shape sh{};
        sh.boneId = boneId;
        sh.a = a;
        sh.b = b;
        sh.radius = r;
        sh.critical = crit;
        OW::ModelShapes::Pose pose{};
        pose.q[3] = 1.0f;
        pose.scale[0] = 1.0f;
        pose.scale[1] = 1.0f;
        pose.scale[2] = 1.0f;
        nh.shapes.push_back(sh);
        nh.poses.push_back(pose);
    };

    addCapsule(OW::BONE_HEAD,
               OW::Vector3(e.head_pos.X, e.head_pos.Y - 0.04f, e.head_pos.Z),
               OW::Vector3(e.head_pos.X, e.head_pos.Y + 0.04f, e.head_pos.Z),
               headRadius, OW::ModelShapes::CriticalState::Critical);
    addCapsule(OW::BONE_CHEST,
               OW::Vector3(e.chest_pos.X, e.chest_pos.Y - 0.12f, e.chest_pos.Z),
               OW::Vector3(e.chest_pos.X, e.chest_pos.Y + 0.12f, e.chest_pos.Z),
               0.24f, OW::ModelShapes::CriticalState::Ordinary);
    addCapsule(OW::BONE_PELVIS,
               OW::Vector3(pelvisPos.X, pelvisPos.Y - 0.10f, pelvisPos.Z),
               OW::Vector3(pelvisPos.X, pelvisPos.Y + 0.10f, pelvisPos.Z),
               0.20f, OW::ModelShapes::CriticalState::Ordinary);

    return e;
}

void AdmitTestBody(OW::c_entity& e, uint64_t sceneGen, const OW::EntityRegistry::Snapshot& regSnap, DWORD now) {
    const OW::EntityRosterPolicy::Discovery disc{e.address, e.LinkParent, e.HeroID, e.match_id, now};
    OW::RecordEntityBodyDiscovery(disc);
    const auto obs = OW::CaptureEntityBodyObservation(e.address);
    const uint64_t rev = OW::AdmitEntityBodyObservation(
        disc, e.actor_generation, sceneGen, regSnap, obs, true, true, now);
    e.body_authority_revision = rev;
    e.body_absence_revision = obs.absence;
    (void)OW::TryActivateEntityBody(disc, e.actor_generation, sceneGen, now, obs.absence, rev, regSnap.epoch);
}

std::shared_ptr<OW::ConsumptionFrame> PublishTestFrame(uint64_t seq,
                                                       const OW::Vector3& eye,
                                                       const OW::Vector3& lookAt,
                                                       OW::c_entity local,
                                                       std::vector<OW::c_entity> enemies,
                                                       uint64_t connEpoch,
                                                       uint64_t sceneGen,
                                                       const OW::EntityRegistry::Snapshot& regSnap,
                                                       std::vector<OW::hpanddy> dynamicObjects = {}) {
    const DWORD now = GetTickCount();
    AdmitTestBody(local, sceneGen, regSnap, now);
    for (auto& en : enemies) {
        AdmitTestBody(en, sceneGen, regSnap, now);
    }
    auto frame = std::make_shared<OW::ConsumptionFrame>();
    frame->sequence = seq;
    BuildCameraMatrices(eye, lookAt, frame->view, frame->camera);
    frame->cameraSample.valid = true;
    frame->cameraSample.connectionEpoch = connEpoch;
    frame->cameraSample.publishSequence = seq;
    frame->cameraSample.lastSuccessfulSampleMs = GetTickCount64();
    frame->MutablePayload().local = local;
    frame->MutablePayload().entities = std::move(enemies);
    frame->MutablePayload().dynamic = std::move(dynamicObjects);
    frame->sampledAt = std::chrono::steady_clock::now();
    OW::PublishFrame(frame);
    return frame;
}

void ResetTargetState() {
    OW::TargetingDetail::ResetTargetLockRuntime();
    OW::TargetingDetail::ResetPhase2RuntimeState();
    OW::TargetingDetail::StoreLastTargetSolution(OW::TargetSolution{});
}

void WaitForBrokerDrain(int ms = 40) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void SetupDefaultAimConfig() {
    OW::Config::View_Fov() = 35.0f;
    OW::Config::View_Fov2() = 35.0f;
    OW::Config::View_aimbotMaxDist() = 100.0f;
    OW::Config::View_aimbotIgnoreInvisible() = true;
    OW::Config::View_triggerbotIgnoreInvisible() = true;
    OW::Config::View_aimbotTeam() = 0;  // Enemies only
    OW::Config::View_Bone() = 0;        // Head
    OW::Config::View_hitbox() = 100.0f;
    OW::Config::View_aimbotPredictionMode() = 2;  // ForceOff for deterministic static/edge/corner tests
    OW::Config::targetAimPlanEnabled = false;
    OW::Config::slotTargetRules.active = false;
    OW::Config::aimBarrierPolicy = static_cast<int>(OW::BarrierPolicy::IgnoreBarrier);
    OW::Config::aimHitAcceptance = static_cast<int>(OW::HitAcceptance::SelectedOnly);
    OW::Config::aimPriority = static_cast<int>(OW::AimPriority::HeadOnly);
}

}  // namespace

int main() {
    std::error_code ec;
    const auto tempDir = std::filesystem::temp_directory_path(ec) /
        ("un_dma_v3_target_mode3_e2e_" + std::to_string(GetCurrentProcessId()));
    if (ec) return Fail("resolve temp directory");
    std::filesystem::create_directories(tempDir, ec);
    if (ec) return Fail("create temp directory");
    g_testConfigDir = tempDir.string();

    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() {
            OW::RayRuntime::Stop();
            OW::RayRuntime::Detach();
            OW::RayRuntime::UnloadEmbreeMap();
            OW::SetRuntimeWorkersRunning(false);
            OW::ProcessConnection::SetStatus(false, false, 0, 0, "disconnected");
            std::error_code cleanupEc;
            std::filesystem::remove_all(dir, cleanupEc);
        }
    } cleanup{tempDir};

    // Bootstrap runtime snapshot environment (purely in-memory, zero DMA hardware).
    OW::SetDetectedScreenSize(1920, 1080);
    OW::ProcessConnection::SetStatus(true, false, 12345, 0x7FF600000000ULL, "mode3-e2e");
    const uint64_t connEpoch = OW::ProcessConnection::ConnectionEpoch();
    OW::SetRuntimeWorkersRunning(true);
    const uint64_t sceneGen = OW::entitySceneGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;

    OW::EntityRegistry::Snapshot regSnap{};
    regSnap.epoch = connEpoch;
    regSnap.module = 0x7FF600000000ULL;
    regSnap.root = 0x20000000ULL;
    regSnap.generation = 1;
    regSnap.sampledMs = GetTickCount64();
    regSnap.state = 1;
    regSnap.capacity = 4096;
    {
        std::lock_guard<std::mutex> lock(OW::entityRegistryMonitor.mutex);
        OW::entityRegistryMonitor.state.available = true;
        OW::entityRegistryMonitor.state.snapshot = regSnap;
    }

    // Start RayRuntime broker with our recording mock backend (simulating UniCore dynamic rays).
    RecordingMockBackend mockBackend;
    OW::EngineTrace::Service traceService;
    traceService.SetBackend(&mockBackend);
    OW::RayRuntime::Start();
    OW::RayRuntime::Attach(&traceService);
    g_testSceneEpoch.store(100, std::memory_order_release);
    OW::RayRuntime::SetScene(100);

    UI::Preferences::ResetForTesting();
    UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::HybridEmbree));

    OW::Config::ScopedLocalConfigOverride localCfg;
    SetupDefaultAimConfig();
    uint64_t frameSeq = 1;

    // ========================================================================
    // Test 1: AcquireTargetSolution Mode 3 Static Wall Short-Circuit & Zero Unicorn Waste
    // ========================================================================
    std::cout << "[1/6] Testing AcquireTargetSolution Mode 3 static wall short-circuit & zero Unicorn waste...\n";
    {
        std::vector<OW::Vector3> verts;
        std::vector<uint32_t> indices;
        AppendBox(verts, indices, OW::Vector3(-12.0f, 0.0f, 4.9f), OW::Vector3(12.0f, 5.0f, 5.1f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(verts, indices, 0x3001, "solid-wall"))
            return Fail("Test 1: load solid wall");

        mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
        mockBackend.ResetStats();
        ResetTargetState();

        const DWORD now = GetTickCount();
        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const OW::Vector3 lookAt(0.0f, 1.65f, 10.0f);
        const auto local = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), now, sceneGen, connEpoch);
        // Even with entity.Vis == true, static Embree wall MUST block and waste 0 Unicorn traces!
        const auto enemy = MakeEnemyEntity(1001, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, true, now, sceneGen, connEpoch);
        PublishTestFrame(frameSeq++, eye, lookAt, local, {enemy}, connEpoch, sceneGen, regSnap);

        OW::ScopedConsumptionFrame scope;
        OW::TargetPipeline::AcquisitionContext ctx{};
        ctx.useIntentEngine = false;
        const auto sol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        WaitForBrokerDrain(30);

        if (sol.valid && sol.tier == OW::VisibilityTier::Engageable)
            return Fail("Test 1: enemy behind solid static wall became Engageable!");
        if (mockBackend.traceCount.load() != 0u)
            return Fail("Test 1: static-occluded target wasted Unicorn traces: " + std::to_string(mockBackend.traceCount.load()));
    }

    // ========================================================================
    // Test 2: AcquireTargetSolution Mode 3 Hitbox Multipoint Edge + predictedGuidancePoint consistency
    // ========================================================================
    std::cout << "[2/6] Testing AcquireTargetSolution Mode 3 hitbox multipoint edge detection...\n";
    {
        // Wall covers X <= 0.03 at Z = 5 -> head center (0, 1.65, 10) is blocked, right edge (X > 0.06) is exposed!
        std::vector<OW::Vector3> verts;
        std::vector<uint32_t> indices;
        AppendBox(verts, indices, OW::Vector3(-12.0f, 0.0f, 4.9f), OW::Vector3(0.03f, 5.0f, 5.1f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(verts, indices, 0x3002, "corner-multipoint"))
            return Fail("Test 2: load corner wall");

        mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
        mockBackend.ResetStats();
        ResetTargetState();

        const DWORD now = GetTickCount();
        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const OW::Vector3 lookAt(0.0f, 1.65f, 10.0f);
        const auto local = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), now, sceneGen, connEpoch);
        const auto enemy = MakeEnemyEntity(1002, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, true, now, sceneGen, connEpoch, 0.22f);
        PublishTestFrame(frameSeq++, eye, lookAt, local, {enemy}, connEpoch, sceneGen, regSnap);

        OW::ScopedConsumptionFrame scope;
        OW::TargetPipeline::AcquisitionContext ctx{};
        ctx.useIntentEngine = false;
        const auto sol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        WaitForBrokerDrain(30);

        if (!sol.valid || sol.tier != OW::VisibilityTier::Engageable)
            return Fail("Test 2: exposed head edge was not admitted as Engageable!");
        if (!sol.usedMultipointEdge)
            return Fail("Test 2: expected sol.usedMultipointEdge == true!");
        if (sol.guidanceAimPoint.X <= 0.06f)
            return Fail("Test 2: guidanceAimPoint did not shift to exposed right edge! X=" + std::to_string(sol.guidanceAimPoint.X));
        if (std::fabs(sol.predictedGuidancePoint.X) > 1e-3f)
            return Fail("Test 2: predictedGuidancePoint drifted from bone center! X=" + std::to_string(sol.predictedGuidancePoint.X));

        // Verify Unicorn received dynamic verification aimed at the exposed right edge (> 0.06), not occluded center!
        if (mockBackend.traceCount.load() == 0u)
            return Fail("Test 2: expected Unicorn dynamic check for static-clear multipoint edge!");
        bool sawEdgeRay = false;
        {
            std::lock_guard<std::mutex> lock(mockBackend.reqMutex);
            for (const auto& r : mockBackend.recordedRequests) {
                if (r.end.x > 0.06f) sawEdgeRay = true;
            }
        }
        if (!sawEdgeRay)
            return Fail("Test 2: Unicorn dynamic query did not target the exposed edge point!");

        // Test 2b: Stage 3 InSolutionHitWindow MUST block auto-fire while crosshair sweeps across
        // the wall-occluded left half of the head (X = -0.05 <= +0.03), and allow auto-fire once
        // crosshair reaches the exposed right edge (X = +0.11 > +0.03)!
        auto dirToEuler = [](const OW::Vector3& d) {
            const float len = d.Size();
            const OW::Vector3 u = d / len;
            return OW::HitWindowEulerFromDirection(u);
        };
        const OW::Vector3 targetEuler = dirToEuler(sol.guidanceAimPoint - eye);
        const OW::Vector3 occludedHalfEuler = dirToEuler(OW::Vector3(-0.05f, 1.65f, 10.0f) - eye);
        const OW::Vector3 exposedEdgeEuler = dirToEuler(sol.guidanceAimPoint - eye);
        if (OW::InSolutionHitWindow(sol, occludedHalfEuler, targetEuler, eye, sol.guidanceAimPoint))
            return Fail("Test 2b: InSolutionHitWindow allowed auto-fire into static wall on occluded left half of head!");
        if (!OW::InSolutionHitWindow(sol, exposedEdgeEuler, targetEuler, eye, sol.guidanceAimPoint))
            return Fail("Test 2b: InSolutionHitWindow rejected auto-fire on exposed right edge!");
    }

    // ========================================================================
    // Test 3: AcquireTargetSolution Mode 3 PreAim — Embree Corner Bisection AND DynamicWorld Fallback
    // ========================================================================
    std::cout << "[3/6] Testing AcquireTargetSolution Mode 3 PreAim (Embree static corner + DynamicWorld EdgeFan fallback)...\n";
    {
        // 3a. Static wall L-corner at X = 0, Z = 5; target behind wall at (-1.2, 0, 10) moving +X at 5.5 m/s.
        std::vector<OW::Vector3> verts;
        std::vector<uint32_t> indices;
        AppendBox(verts, indices, OW::Vector3(-12.0f, 0.0f, 4.95f), OW::Vector3(0.0f, 5.0f, 5.05f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(verts, indices, 0x3003, "preaim-static-corner"))
            return Fail("Test 3a: load L-corner");

        mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
        mockBackend.ResetStats();
        ResetTargetState();

        // Full OW walk speed 5.5 m/s: default 250ms pre-fire settle extrapolates lead.finalAimPoint
        // past the corner (X = +0.175m) while the enemy is STILL 1.20m behind the solid static wall!
        // Mode 3 behind-cover lead guard MUST enter PreAim immediately on Tick 1 and NEVER falsely
        // promote to Engageable on Tick 2 (expected peekDist ~= 1.20m, TTV ~= 1.20 / 5.5 = 0.218s).
        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const OW::Vector3 lookAt(-0.5f, 1.65f, 10.0f);
        OW::TargetPipeline::AcquisitionContext ctx{};
        ctx.useIntentEngine = false;
        OW::TargetSolution sol{};
        for (int tick = 0; tick < 3; ++tick) {
            const DWORD tNow = GetTickCount();
            const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
            const auto enemy = MakeEnemyEntity(1003, OW::Vector3(-1.2f, 0.0f, 10.0f), OW::Vector3(5.5f, 0.0f, 0.0f), false, tNow, sceneGen, connEpoch);
            PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap);

            OW::ScopedConsumptionFrame scope;
            sol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
            WaitForBrokerDrain(25);
            if (!sol.valid || sol.tier != OW::VisibilityTier::PreAim || !sol.preAimParkPointValid)
                return Fail("Test 3a (tick " + std::to_string(tick) + "): full-speed 5.5m/s runner behind static wall did not stay in PreAim!");
        }
        if (sol.hitKind != OW::TraceHitKind::World)
            return Fail("Test 3a: expected TraceHitKind::World for static wall PreAim!");
        if (!std::isfinite(sol.peekDistanceMeters) || std::fabs(sol.peekDistanceMeters - 1.20f) > 0.05f)
            return Fail("Test 3a: unexpected peekDistanceMeters=" + std::to_string(sol.peekDistanceMeters));
        if (!std::isfinite(sol.timeToVisibleSec) || std::fabs(sol.timeToVisibleSec - (1.20f / 5.5f)) > 0.03f)
            return Fail("Test 3a: unexpected timeToVisibleSec=" + std::to_string(sol.timeToVisibleSec));
        if (sol.guidanceAimPoint.X <= 0.0f)
            return Fail("Test 3a: parkPoint landed behind cover! X=" + std::to_string(sol.guidanceAimPoint.X));
        if (mockBackend.traceCount.load() != 0u)
            return Fail("Test 3a: static corner PreAim unexpectedly borrowed Unicorn traces! count=" + std::to_string(mockBackend.traceCount.load()));

        // 3b. DynamicWorld occluder (Mei wall / payload / door at X <= 0.0, absent from Embree static .tri!):
        //     Embree sees open room; Unicorn returns Occluded for X <= 0 and Clear for X > 0.
        //     AcquireTargetSolution MUST classify TraceHitKind::DynamicWorld and fall back to Unicorn EdgeFan!
        std::vector<OW::Vector3> openVerts;
        std::vector<uint32_t> openIdx;
        AppendBox(openVerts, openIdx, OW::Vector3(50.0f, 0.0f, 50.0f), OW::Vector3(51.0f, 2.0f, 51.0f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(openVerts, openIdx, 0x3004, "open-dynamic-wall"))
            return Fail("Test 3b: load open scene");

        mockBackend.worldPolicy.store(RecordingMockBackend::Policy::DynamicWallXLeqZero);
        mockBackend.ResetStats();
        ResetTargetState();
        g_testSceneEpoch.store(101, std::memory_order_release);
        OW::RayRuntime::SetScene(101);

        OW::TargetSolution dynSol{};
        bool sawDynamicPreAim = false;
        bool sawDynamicParkPoint = false;
        for (int tick = 0; tick < 8; ++tick) {
            const DWORD tNow = GetTickCount();
            const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
            const auto dynEnemy = MakeEnemyEntity(1004, OW::Vector3(-1.2f, 0.0f, 10.0f), OW::Vector3(3.0f, 0.0f, 0.0f), false, tNow, sceneGen, connEpoch);
            PublishTestFrame(frameSeq++, eye, lookAt, loc, {dynEnemy}, connEpoch, sceneGen, regSnap);
            OW::ScopedConsumptionFrame dynScope;
            dynSol = OW::AcquireTargetSolution(dynScope.Get(), false, true, 0, &ctx);
            if (dynSol.valid && dynSol.tier == OW::VisibilityTier::PreAim &&
                dynSol.hitKind == OW::TraceHitKind::DynamicWorld) {
                sawDynamicPreAim = true;
                if (dynSol.preAimParkPointValid && dynSol.guidanceAimPoint.X > 0.0f) {
                    sawDynamicParkPoint = true;
                    break;
                }
            }
            WaitForBrokerDrain(25);
        }
        if (!sawDynamicPreAim)
            return Fail("Test 3b: DynamicWorld occluder did not enter PreAim with TraceHitKind::DynamicWorld!");
        if (!sawDynamicParkPoint)
            return Fail("Test 3b: DynamicWorld PreAim did not fall back to Unicorn EdgeFan to find valid park point!");
    }

    // ========================================================================
    // Test 4: AcquireTargetSolution Mode 3 Off-Guidance AnyValidHitbox & Warmup Static-Skip
    // ========================================================================
    std::cout << "[4/6] Testing AcquireTargetSolution Mode 3 off-guidance AnyValidHitbox & warmup static-skip...\n";
    {
        // Low wall at Z = 5, Y in [0, 1.32] -> blocks Pelvis (Y=0.90) from eye (Y=1.65 -> midpoint Y=1.275 <= 1.32),
        // while Head (Y=1.65 -> midpoint 1.65) and Chest (Y=1.25 -> midpoint 1.45 > 1.32) are static-clear!
        std::vector<OW::Vector3> verts;
        std::vector<uint32_t> indices;
        AppendBox(verts, indices, OW::Vector3(-10.0f, 0.0f, 4.95f), OW::Vector3(10.0f, 1.32f, 5.05f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(verts, indices, 0x3005, "low-cover-offguidance"))
            return Fail("Test 4: load low cover");

        mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
        mockBackend.ResetStats();
        ResetTargetState();
        g_testSceneEpoch.store(102, std::memory_order_release);
        OW::RayRuntime::SetScene(102);

        const auto prevBoneMask = OW::Config::View_aimbotBoneMask();
        OW::Config::View_aimbotBoneMask() = OW::kSkeletonBoneHead | OW::kSkeletonBoneChest | OW::kSkeletonBonePelvis;
        OW::Config::aimHitAcceptance = static_cast<int>(OW::HitAcceptance::AnyValidHitbox);
        OW::Config::aimPriority = static_cast<int>(OW::AimPriority::HeadThenBody);

        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const OW::Vector3 lookAt(0.0f, 1.65f, 10.0f);
        OW::TargetPipeline::AcquisitionContext ctx{};
        ctx.useIntentEngine = false;

        const uint32_t chestBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_CHEST);
        const uint32_t pelvisBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_PELVIS);

        OW::TargetSolution sol{};
        for (int tick = 0; tick < 6; ++tick) {
            const DWORD tNow = GetTickCount();
            const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
            // entityVis=false forces off-guidance slots to rely on Unicorn warmup (skipped for static-blocked Pelvis).
            const auto enemy = MakeEnemyEntity(1005, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, false, tNow, sceneGen, connEpoch);
            PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap);
            OW::ScopedConsumptionFrame scope;
            sol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
            WaitForBrokerDrain(25);
        }

        if (!sol.valid || sol.tier != OW::VisibilityTier::Engageable)
            return Fail("Test 4: head-exposed target did not become Engageable!");
        if ((sol.worldClearSlotMask & chestBit) == 0u)
            return Fail("Test 4: static-clear off-guidance Chest was not warmed/marked clear!");
        if ((sol.worldClearSlotMask & pelvisBit) != 0u)
            return Fail("Test 4: static-blocked off-guidance Pelvis was falsely marked clear!");

        // Verify NO Unicorn trace was ever submitted to Pelvis (Y ~= 0.90)!
        {
            std::lock_guard<std::mutex> lock(mockBackend.reqMutex);
            for (const auto& r : mockBackend.recordedRequests) {
                if (r.end.y < 1.05f) {
                    return Fail("Test 4: Unicorn warmup wasted a ray on static-blocked Pelvis! end.y=" + std::to_string(r.end.y));
                }
            }
        }

        // Test 4b: Dynamic payload covering Pelvis (absent from static Embree) while Head is visible
        // (entity.Vis == true!). Off-guidance AnyValidHitbox MUST NOT blindly trust per-entity
        // entity.Vis to mark Pelvis clear; it must warm Pelvis in Unicorn and keep pelvisBit == 0!
        std::vector<OW::Vector3> openV;
        std::vector<uint32_t> openI;
        AppendBox(openV, openI, OW::Vector3(50.0f, 0.0f, 50.0f), OW::Vector3(51.0f, 2.0f, 51.0f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(openV, openI, 0x3015, "open-payload-offguidance"))
            return Fail("Test 4b: load open scene");

        mockBackend.worldPolicy.store(RecordingMockBackend::Policy::DynamicPayloadLowCover);
        mockBackend.ResetStats();
        ResetTargetState();
        g_testSceneEpoch.store(108, std::memory_order_release);
        OW::RayRuntime::SetScene(108);

        OW::TargetSolution sol4b{};
        for (int tick = 0; tick < 8; ++tick) {
            const DWORD tNow = GetTickCount();
            const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
            const auto enemy = MakeEnemyEntity(1015, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, true, tNow, sceneGen, connEpoch);
            PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap);
            OW::ScopedConsumptionFrame scope;
            sol4b = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
            if (sol4b.valid && (sol4b.worldClearSlotMask & pelvisBit) != 0u)
                return Fail("Test 4b (tick " + std::to_string(tick) + "): off-guidance Pelvis behind dynamic payload was falsely marked clear via entity.Vis!");
            WaitForBrokerDrain(25);
        }
        if (!sol4b.valid || sol4b.tier != OW::VisibilityTier::Engageable)
            return Fail("Test 4b: head-exposed target above dynamic payload did not become Engageable!");
        if ((sol4b.worldClearSlotMask & chestBit) == 0u)
            return Fail("Test 4b: clear Chest above dynamic payload was not warmed/marked clear!");
        if ((sol4b.worldClearSlotMask & pelvisBit) != 0u)
            return Fail("Test 4b: dynamic-payload-occluded Pelvis was marked clear!");

        OW::Config::View_aimbotBoneMask() = prevBoneMask;
        OW::Config::aimHitAcceptance = static_cast<int>(OW::HitAcceptance::SelectedOnly);
        OW::Config::aimPriority = static_cast<int>(OW::AimPriority::HeadOnly);
    }

    // ========================================================================
    // Test 5: AcquireTriggerTarget Mode 3 Edge Intersect + Wall Reject + DynamicWorld Reject
    // ========================================================================
    std::cout << "[5/6] Testing AcquireTriggerTarget Mode 3 edge intersect, wall reject & DynamicWorld reject...\n";
    {
        // Corner wall covers X <= 0.03 at Z = 5; head capsule at (0.0, 1.65, 10.0), radius = 0.22m.
        std::vector<OW::Vector3> verts;
        std::vector<uint32_t> indices;
        AppendBox(verts, indices, OW::Vector3(-12.0f, 0.0f, 4.9f), OW::Vector3(0.03f, 5.0f, 5.1f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(verts, indices, 0x3006, "trigger-edge"))
            return Fail("Test 5: load trigger corner wall");

        mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
        mockBackend.ResetStats();
        ResetTargetState();
        g_testSceneEpoch.store(103, std::memory_order_release);
        OW::RayRuntime::SetScene(103);

        const DWORD now = GetTickCount();
        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const auto local = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), now, sceneGen, connEpoch);
        const auto enemy = MakeEnemyEntity(1006, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, true, now, sceneGen, connEpoch, 0.22f);

        // 5a. Crosshair aimed at exposed right edge (0.12, 1.65, 10.0) while bone center is occluded -> MUST trigger!
        PublishTestFrame(frameSeq++, eye, OW::Vector3(0.12f, 1.65f, 10.0f), local, {enemy}, connEpoch, sceneGen, regSnap);
        {
            OW::ScopedConsumptionFrame scope;
            const auto trig = OW::AcquireTriggerTarget(scope.Get(), OW::kTriggerBoneHead, false, true, false);
            if (!trig.valid || trig.tier != OW::VisibilityTier::Engageable || !trig.usedMultipointEdge)
                return Fail("Test 5a: Triggerbot Mode 3 failed to fire on exposed peeking edge!");
        }

        // 5b. Crosshair aimed at occluded left side (-0.10, 1.65, 10.0) -> MUST NOT trigger!
        PublishTestFrame(frameSeq++, eye, OW::Vector3(-0.10f, 1.65f, 10.0f), local, {enemy}, connEpoch, sceneGen, regSnap);
        {
            OW::ScopedConsumptionFrame scope;
            const auto trigBlocked = OW::AcquireTriggerTarget(scope.Get(), OW::kTriggerBoneHead, false, true, false);
            if (trigBlocked.valid)
                return Fail("Test 5b: Triggerbot Mode 3 fired through static wall!");
        }

        // 5c. Crosshair aimed back at exposed right edge, but dynamic door closed (Unicorn AlwaysOccluded) -> MUST NOT trigger!
        mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysOccluded);
        g_testSceneEpoch.store(104, std::memory_order_release);
        OW::RayRuntime::SetScene(104);
        OW::TargetCandidate trigDyn{};
        for (int tick = 0; tick < 5; ++tick) {
            const DWORD tNow = GetTickCount();
            const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
            const auto eNow = MakeEnemyEntity(1006, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, false, tNow, sceneGen, connEpoch, 0.22f);
            PublishTestFrame(frameSeq++, eye, OW::Vector3(0.12f, 1.65f, 10.0f), loc, {eNow}, connEpoch, sceneGen, regSnap);
            OW::ScopedConsumptionFrame scope;
            trigDyn = OW::AcquireTriggerTarget(scope.Get(), OW::kTriggerBoneHead, false, true, false);
            WaitForBrokerDrain(25);
        }
        if (trigDyn.valid)
            return Fail("Test 5c: Triggerbot Mode 3 fired through closed dynamic door!");

        // 5d. Wall-bang regression: wall covers X <= -0.05 at Z = 5 -> head CENTER (0.0, 1.65, 10.0)
        //     is StaticClear, while crosshair is aimed at wall-occluded left side (-0.12, 1.65, 10.0)
        //     (still inside head radius 0.22m!). Triggerbot MUST reject with 0 Unicorn waste!
        std::vector<OW::Vector3> leftVerts;
        std::vector<uint32_t> leftIdx;
        AppendBox(leftVerts, leftIdx, OW::Vector3(-12.0f, 0.0f, 4.9f), OW::Vector3(-0.05f, 5.0f, 5.1f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(leftVerts, leftIdx, 0x3016, "trigger-center-clear-edge-wall"))
            return Fail("Test 5d: load wall");
        mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
        mockBackend.ResetStats();
        ResetTargetState();
        g_testSceneEpoch.store(109, std::memory_order_release);
        OW::RayRuntime::SetScene(109);

        const DWORD t5d = GetTickCount();
        const auto loc5d = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), t5d, sceneGen, connEpoch);
        const auto en5d = MakeEnemyEntity(1016, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, true, t5d, sceneGen, connEpoch, 0.22f);
        PublishTestFrame(frameSeq++, eye, OW::Vector3(-0.12f, 1.65f, 10.0f), loc5d, {en5d}, connEpoch, sceneGen, regSnap);
        {
            OW::ScopedConsumptionFrame scope;
            const auto trigWallBang = OW::AcquireTriggerTarget(scope.Get(), OW::kTriggerBoneHead, false, true, false);
            WaitForBrokerDrain(25);
            if (trigWallBang.valid)
                return Fail("Test 5d: Triggerbot Mode 3 fired into static wall on occluded left edge when bone center was clear!");
            if (mockBackend.traceCount.load() != 0u)
                return Fail("Test 5d: Triggerbot wall-occluded crosshair ray wasted Unicorn traces!");
        }

        // 5e. Shotgun hero (Reaper -> MakeNativeHitWindowInput returns projectileRadius = -1.0f)
        //     with usable native_hitboxes aiming directly at exposed enemy MUST still trigger
        //     via angular hit-window fallback instead of being dropped fail-closed!
        const DWORD t5e = GetTickCount();
        auto locReaper = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), t5e, sceneGen, connEpoch);
        locReaper.HeroID = OW::eHero::HERO_REAPER;
        const auto en5e = MakeEnemyEntity(1017, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, true, t5e, sceneGen, connEpoch, 0.22f);
        PublishTestFrame(frameSeq++, eye, OW::Vector3(0.0f, 1.65f, 10.0f), locReaper, {en5e}, connEpoch, sceneGen, regSnap);
        {
            OW::ScopedConsumptionFrame scope;
            const auto trigReaper = OW::AcquireTriggerTarget(scope.Get(), OW::kTriggerBoneHead, false, true, false);
            if (!trigReaper.valid || trigReaper.tier != OW::VisibilityTier::Engageable)
                return Fail("Test 5e: Shotgun hero (Reaper) Triggerbot failed closed on usable native_hitboxes!");
        }
    }

    // ========================================================================
    // Test 6: 4-Mode Non-Interference — Mode 2 (Ray) Ignores Loaded Embree Scene
    // ========================================================================
    std::cout << "[6/6] Testing 4-mode non-interference (Mode 2 Ray ignores Embree even if loaded)...\n";
    {
        // Solid Embree wall blocks target, but switch to Mode 2 (Ray / UniCore-only) where mock Unicorn says Clear!
        std::vector<OW::Vector3> verts;
        std::vector<uint32_t> indices;
        AppendBox(verts, indices, OW::Vector3(-12.0f, 0.0f, 4.9f), OW::Vector3(12.0f, 5.0f, 5.1f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(verts, indices, 0x3007, "mode2-isolation-wall"))
            return Fail("Test 6: load wall");

        UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::Ray));
        mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
        mockBackend.ResetStats();
        ResetTargetState();
        g_testSceneEpoch.store(105, std::memory_order_release);
        OW::RayRuntime::SetScene(105);

        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const OW::Vector3 lookAt(0.0f, 1.65f, 10.0f);
        OW::TargetPipeline::AcquisitionContext ctx{};
        ctx.useIntentEngine = false;
        OW::TargetSolution sol{};
        for (int tick = 0; tick < 20; ++tick) {
            const DWORD tNow = GetTickCount();
            const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
            // entityVis=false ensures Mode 2 cannot admit via vacuum grace and MUST wait for
            // mock Unicorn Clear, proving Embree's solid wall is completely ignored in Mode 2.
            const auto enemy = MakeEnemyEntity(1007, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, false, tNow, sceneGen, connEpoch);
            PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap);
            OW::ScopedConsumptionFrame scope;
            sol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
            if (sol.valid && sol.tier == OW::VisibilityTier::Engageable &&
                sol.ray.WorldClear() && mockBackend.traceCount.load() > 0u) {
                break;
            }
            WaitForBrokerDrain(15);
        }
        if (!sol.valid || sol.tier != OW::VisibilityTier::Engageable ||
            !sol.ray.WorldClear() || mockBackend.traceCount.load() == 0u) {
            return Fail("Test 6: Mode 2 (Ray) was interfered with by loaded Embree scene!");
        }
    }

    // ========================================================================
    // Test 7: Batch 4 Integrated Mode 3 E2E — AnyValidHitbox + OccludedBatch +
    //         PreparedEnemyBarriers (oriented Rein shield) + InSolutionHitWindow
    //         fast path + 4-segment parabolic TraceBatch over low cover
    // ========================================================================
    std::cout << "[7/7] Testing Mode 3 AnyValidHitbox + PreparedEnemyBarriers + OccludedBatch + Parabolic TraceBatch...\n";
    {
        UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::HybridEmbree));
        SetupDefaultAimConfig();
        OW::Config::aimHitAcceptance = static_cast<int>(OW::HitAcceptance::AnyValidHitbox);
        OW::Config::aimBarrierPolicy = static_cast<int>(OW::BarrierPolicy::WaitBarrierDrop);
        OW::Config::View_aimbotBoneMask() =
            OW::kSkeletonBoneHead | OW::kSkeletonBoneNeck |
            OW::kSkeletonBoneChest | OW::kSkeletonBonePelvis;

        // Low static wall at Z = 5, Y in [0, 1.50] blocks Chest (ray Y@Z=5 is 1.45) &
        // Pelvis (ray Y@Z=5 is 1.275) while keeping Head (1.65) & Neck (1.565) clear.
        std::vector<OW::Vector3> verts;
        std::vector<uint32_t> indices;
        AppendBox(verts, indices, OW::Vector3(-12.0f, 0.0f, 4.9f), OW::Vector3(12.0f, 1.50f, 5.1f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(verts, indices, 0x3020, "batch4-e2e-low-wall"))
            return Fail("Test 7a: load low wall");

        mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
        mockBackend.ResetStats();
        ResetTargetState();
        // Detach Unicorn so Mode 3 runs pure Embree static + analytic PreparedEnemyBarriers
        // (matching offline / Embree-only Mode 3 where off-guidance OccludedBatch sets slot bits directly).
        g_testSceneEpoch.store(0, std::memory_order_release);
        OW::RayRuntime::SetScene(0);

        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const OW::Vector3 lookAt(0.0f, 1.65f, 10.0f);
        const DWORD tNow = GetTickCount();

        OW::c_entity loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
        loc.team_known = true;
        loc.team_key = 0x1111;

        // Enemy A: Reinhardt right in crosshair at (0, 0, 10) behind his own front-facing shield at (0, 1.5, 8.2)
        OW::c_entity rein = MakeEnemyEntity(1020, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, true, tNow, sceneGen, connEpoch);
        rein.HeroID = OW::eHero::HERO_REINHARDT;
        rein.team_known = true;
        rein.team_key = 0x2222;

        // Enemy B: Unshielded Soldier76 offset to the right at (4.5, 0, 10)
        OW::c_entity flanker = MakeEnemyEntity(1021, OW::Vector3(4.5f, 0.0f, 10.0f), OW::Vector3{}, true, tNow, sceneGen, connEpoch);
        flanker.HeroID = OW::eHero::HERO_SOLDIER76;
        flanker.team_known = true;
        flanker.team_key = 0x2222;

        OW::hpanddy reinShield{};
        reinShield.entityid = 0x040000000000011AULL; // Reinhardt Barrier
        reinShield.POS = {0.0f, 1.5f, 8.2f};
        reinShield.team_known = true;
        reinShield.team_key = 0x2222;
        reinShield.health_known = true;
        reinShield.health = 1400.0f;
        reinShield.health_max = 1600.0f;
        reinShield.position_tick_ms = tNow;
        reinShield.scene_generation = sceneGen;

        PublishTestFrame(frameSeq++, eye, lookAt, loc, {rein, flanker}, connEpoch, sceneGen, regSnap, {reinShield});

        OW::TargetPipeline::AcquisitionContext ctx{};
        ctx.useIntentEngine = false;
        OW::TargetSolution sol{};
        {
            OW::ScopedConsumptionFrame scope;
            sol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        }

        if (!sol.valid || sol.tier != OW::VisibilityTier::Engageable)
            return Fail("Test 7a: Expected unshielded flanker to be selected as Engageable!");
        if (sol.entityKey != OW::TargetingDetail::StableTargetKey(flanker))
            return Fail("Test 7a: PreparedEnemyBarriers failed to block shielded Reinhardt in favor of unshielded flanker!");

        const uint32_t headBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_HEAD);
        const uint32_t chestBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_CHEST);
        const uint32_t pelvisBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_PELVIS);
        if ((sol.worldClearSlotMask & headBit) == 0u || (sol.barrierClearSlotMask & headBit) == 0u)
            return Fail("Test 7a: Flanker head must be WorldClear + BarrierClear!");
        if ((sol.worldClearSlotMask & chestBit) != 0u || (sol.worldClearSlotMask & pelvisBit) != 0u)
            return Fail("Test 7a: OccludedBatch failed to keep wall-occluded Chest/Pelvis off-guidance bits clear!");

        // Exercise InSolutionHitWindow -> InAllowedAimHitWindow -> AnyAllowedNativeHitWindowFastPath
        const OW::Vector3 toHead = (flanker.head_pos - eye);
        const OW::Vector3 headEuler = OW::HitWindowEulerFromDirection(toHead / toHead.Size());
        const OW::Vector3 toChest = (flanker.chest_pos - eye);
        const OW::Vector3 chestEuler = OW::HitWindowEulerFromDirection(toChest / toChest.Size());
        const OW::Vector3 aimDir = (sol.guidanceAimPoint - eye);
        const OW::Vector3 targetEuler = OW::HitWindowEulerFromDirection(aimDir / aimDir.Size());
        if (!OW::InSolutionHitWindow(sol, headEuler, targetEuler, eye, sol.guidanceAimPoint))
            return Fail("Test 7a: InSolutionHitWindow rejected aim on exposed Head!");
        if (OW::InSolutionHitWindow(sol, chestEuler, targetEuler, eye, sol.guidanceAimPoint))
            return Fail("Test 7a: InSolutionHitWindow fired at wall-occluded off-guidance Chest!");

        // 7b. Parabolic over-wall weapon (Junkrat: 30 m/s, g=9.81 -> apex y~2.20m at Z=10)
        //     clears a 1.95m static wall that blocks straight-line LoS (y=1.65) via TraceBatch.
        OW::Config::View_aimbotPredictionMode() = 1; // ForceOn so Junkrat builds parabolic chord plan
        OW::Config::View_Fov() = 45.0f;
        std::vector<OW::Vector3> wallVerts;
        std::vector<uint32_t> wallIdx;
        AppendBox(wallVerts, wallIdx, OW::Vector3(-12.0f, 0.0f, 9.9f), OW::Vector3(12.0f, 1.95f, 10.1f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(wallVerts, wallIdx, 0x3021, "batch4-e2e-parabolic-wall"))
            return Fail("Test 7b: load parabolic wall");
        ResetTargetState();

        const DWORD t7b = GetTickCount();
        OW::c_entity locJunk = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), t7b, sceneGen, connEpoch);
        locJunk.address = 0x100500;
        locJunk.LinkParent = locJunk.address;
        locJunk.LinkBase = locJunk.address;
        locJunk.VelocityBase = locJunk.address + 0x40;
        locJunk.actor_generation = 2;
        locJunk.HeroID = OW::eHero::HERO_JUNKRAT;
        OW::c_entity enBehindWall = MakeEnemyEntity(1022, OW::Vector3(0.0f, 0.0f, 20.0f), OW::Vector3{}, false, t7b, sceneGen, connEpoch);
        PublishTestFrame(frameSeq++, eye, OW::Vector3(0.0f, 3.0f, 20.0f), locJunk, {enBehindWall}, connEpoch, sceneGen, regSnap);

        OW::TargetSolution junkSol{};
        {
            OW::ScopedConsumptionFrame scope;
            junkSol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        }
        if (!junkSol.valid || junkSol.tier != OW::VisibilityTier::Engageable ||
            junkSol.trajectorySegments <= 1 || !junkSol.ray.WorldClear()) {
            std::cerr << "  [diag 7b] valid=" << junkSol.valid
                      << " tier=" << static_cast<int>(junkSol.tier)
                      << " segs=" << static_cast<int>(junkSol.trajectorySegments)
                      << " world=" << static_cast<int>(junkSol.ray.world)
                      << " hitKind=" << static_cast<int>(junkSol.hitKind)
                      << " bone=" << junkSol.guidanceBoneId << "\n";
            return Fail("Test 7b: Parabolic Junkrat over-wall shot failed Mode 3 TraceBatch engagement!");
        }

        // Restore default config state
        SetupDefaultAimConfig();
    }

    // ========================================================================
    // Test 8: AimRankingFovScale Dynamic FOV regression (worldDiameterM > 0,
    //         stale curve points, minDistance, null-safety, and override limits).
    // ========================================================================
    {
        auto nearlyEqual = [](float a, float b, float eps = 0.05f) {
            return std::fabs(a - b) <= eps;
        };
        OW::Config::View_autoscalefov() = false;
        OW::Config::View_Fov() = 12.0f;
        OW::Config::View_aimbotMinDist() = 0.0f;
        OW::Config::View_dynamicFovPresets().clear();
        OW::Config::View_aimbotFovMode() = OW::Config::kFovModeFixed;
        OW::Config::View_aimbotDynamicFovPresetId() = -1;
        OW::Config::targetAimPlanEnabled = false;
        OW::Config::View_aimPlan().groups.clear();
        if (!nearlyEqual(OW::AimRankingFovScale(), 12.0f))
            return Fail("Test 8a: Fixed FOV AimRankingFovScale mismatch, got " + std::to_string(OW::AimRankingFovScale()));

        // World-diameter preset with stale small points (5 deg) must use worldDiameterM -> 90 deg at minDist=0.
        OW::Config::DynamicFovPreset worldPreset{};
        worldPreset.id = 5;
        worldPreset.name = "ssz five body widths";
        worldPreset.worldDiameterM = 3.75f;
        worldPreset.pointCount = 5;
        for (int i = 0; i < 5; ++i)
            worldPreset.points[static_cast<size_t>(i)] = { static_cast<float>(i * 10), 5.0f };
        OW::Config::View_dynamicFovPresets() = { worldPreset };
        OW::Config::View_Fov() = 5.0f;
        OW::Config::View_aimbotFovMode() = OW::Config::kFovModeDynamicPreset;
        OW::Config::View_aimbotDynamicFovPresetId() = 5;
        OW::Config::View_aimbotMinDist() = 0.0f;
        {
            const float scale = OW::AimRankingFovScale();
            if (!nearlyEqual(scale, 90.0f))
                return Fail("Test 8b: worldDiameterM>0 with stale 5deg points should evaluate 90deg at minDist=0, got " + std::to_string(scale));
        }

        // World-diameter preset with stale huge points (180 deg) and minDist=5m must evaluate atan2(1.875, 5) = 20.556 deg.
        OW::Config::View_dynamicFovPresets()[0].points[0].fovDeg = 180.0f;
        OW::Config::View_Fov() = 60.0f;
        OW::Config::View_aimbotMinDist() = 5.0f;
        {
            const float expected = RAD2DEG(std::atan2(3.75f * 0.5f, 5.0f));
            const float scale = OW::AimRankingFovScale();
            if (!nearlyEqual(scale, expected))
                return Fail("Test 8c: worldDiameterM>0 at minDist=5m expected " + std::to_string(expected) + ", got " + std::to_string(scale));
        }

        // Curve preset (worldDiameterM=0) must use max of validated curve points, not stale View_Fov().
        OW::Config::DynamicFovPreset curvePreset{};
        curvePreset.id = 1;
        curvePreset.name = "ssz dynamic fov";
        curvePreset.worldDiameterM = 0.0f;
        curvePreset.pointCount = 5;
        curvePreset.points[0] = { 0.0f, 35.0f };
        curvePreset.points[1] = { 5.0f, 25.0f };
        curvePreset.points[2] = { 10.0f, 15.0f };
        curvePreset.points[3] = { 20.0f, 8.0f };
        curvePreset.points[4] = { 30.0f, 5.0f };
        OW::Config::View_dynamicFovPresets() = { curvePreset };
        OW::Config::View_Fov() = 120.0f;
        OW::Config::View_aimbotFovMode() = OW::Config::kFovModeDynamicPreset;
        OW::Config::View_aimbotDynamicFovPresetId() = 1;
        {
            const float scale = OW::AimRankingFovScale();
            if (!nearlyEqual(scale, 35.0f))
                return Fail("Test 8d: curve preset should use curve max 35deg, got " + std::to_string(scale));
        }

        // AimPlan overrideLimits exceeding dynamic curve max must raise AimRankingFovScale().
        {
            OW::AimPlan::Group grp{};
            grp.overrideLimits = true;
            grp.limits.fov = 55.0f;
            OW::Config::targetAimPlanEnabled = true;
            OW::Config::View_aimPlan().groups = { grp };
            const float scale = OW::AimRankingFovScale();
            if (!nearlyEqual(scale, 55.0f))
                return Fail("Test 8e: targetAimPlan overrideLimits 55deg should raise scale, got " + std::to_string(scale));
            OW::Config::targetAimPlanEnabled = false;
            OW::Config::View_aimPlan().groups.clear();
        }

        // Dangling/missing dynamic preset must not crash and must fall back to View_Fov().
        OW::Config::View_dynamicFovPresets().clear();
        OW::Config::View_Fov() = 14.0f;
        OW::Config::View_aimbotFovMode() = OW::Config::kFovModeDynamicPreset;
        OW::Config::View_aimbotDynamicFovPresetId() = 999;
        {
            const float scale = OW::AimRankingFovScale();
            if (!nearlyEqual(scale, 14.0f))
                return Fail("Test 8f: dangling dynamic preset should fall back to 14deg, got " + std::to_string(scale));
        }

        // Calling AimRankingFovScale() from a fresh thread without an outer ScopedConfigRead
        // must acquire its own read scope and evaluate published worldDiameterM presets safely.
        {
            {
                OW::Config::ScopedConfigEdit pubEdit;
                OW::Config::View_autoscalefov() = false;
                OW::Config::View_Fov() = 6.0f;
                OW::Config::View_aimbotMinDist() = 5.0f;
                OW::Config::View_dynamicFovPresets() = { worldPreset };
                OW::Config::View_aimbotFovMode() = OW::Config::kFovModeDynamicPreset;
                OW::Config::View_aimbotDynamicFovPresetId() = 5;
            }
            float workerScale = -1.0f;
            std::thread worker([&]() {
                workerScale = OW::AimRankingFovScale();
            });
            worker.join();
            const float expected = RAD2DEG(std::atan2(3.75f * 0.5f, 5.0f));
            if (!nearlyEqual(workerScale, expected))
                return Fail("Test 8g: unscoped worker thread AimRankingFovScale expected " +
                            std::to_string(expected) + ", got " + std::to_string(workerScale));
            {
                OW::Config::ScopedConfigEdit cleanupEdit;
                OW::Config::View_dynamicFovPresets().clear();
                OW::Config::View_aimbotFovMode() = OW::Config::kFovModeFixed;
                OW::Config::View_aimbotDynamicFovPresetId() = -1;
                OW::Config::View_aimbotMinDist() = 0.0f;
            }
        }

        OW::Config::View_aimbotFovMode() = OW::Config::kFovModeFixed;
        OW::Config::View_aimbotDynamicFovPresetId() = -1;
        OW::Config::View_aimbotMinDist() = 0.0f;
        SetupDefaultAimConfig();
    }

    // ========================================================================
    // Test 9: Phase 2 Stage 1 E2E through real AcquireTargetSolution:
    //   9a) High-speed crossover passerby rejection + brief occlusion grace
    //       preserving activeLock even when trackingContinuityGraceMs == 0.
    //   9b) Post-kill human-led switch window: pre-kill tracking drag MUST NOT
    //       bypass postKillSwitchWindowMs at 0ms; real post-kill pull unlocks
    //       immediately with humanLedSwitch == true.
    // ========================================================================
    std::cout << "[9/9] Testing Phase 2 Stage 1 E2E (Crossover Rejection + Post-Kill Human-Led Switch)...\n";
    {
        SetupDefaultAimConfig();
        UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::HybridEmbree));
        OW::Config::View_Fov() = 25.0f;
        g_testSceneEpoch.store(0, std::memory_order_release);
        OW::RayRuntime::SetScene(0);

        // Open scene (floor only) for 9a initial lock + passerby
        std::vector<OW::Vector3> openVerts;
        std::vector<uint32_t> openIdx;
        AppendBox(openVerts, openIdx, OW::Vector3(-20.0f, -1.0f, -5.0f), OW::Vector3(20.0f, -0.5f, 30.0f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(openVerts, openIdx, 0x3090, "phase2-e2e-open"))
            return Fail("Test 9a: load open scene");
        ResetTargetState();
        OW::TargetingDetail::ResetPhase2RuntimeState();
        OW::TargetingDetail::ResetIntentEngine();

        const OW::Vector3 eye(0.0f, 1.50f, 0.0f);
        const OW::Vector3 lookCenter(0.0f, 1.50f, 10.0f);
        const DWORD t9 = GetTickCount();
        OW::c_entity loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), t9, sceneGen, connEpoch);
        OW::c_entity enemyA = MakeEnemyEntity(1091, OW::Vector3(0.45f, 0.0f, 10.0f), OW::Vector3{}, true, t9, sceneGen, connEpoch);
        const uint64_t keyA = OW::TargetingDetail::StableTargetKey(enemyA);

        OW::TargetPipeline::AcquisitionContext ctx{};
        ctx.useIntentEngine = true;
        ctx.useSwitchingFeel = true;
        ctx.switchingFeel.crossoverRejectionEnabled = true;
        ctx.switchingFeel.crossoverMinDwellMs = 90.0f;
        ctx.switchingFeel.postKillSwitchWindowMs = 180.0f;

        auto observePublishedCamera = [&](bool hasCommitted, uint64_t nowUs) {
            OW::ScopedConsumptionFrame scope;
            OW::TargetingDetail::ObserveIntentCamera(
                OW::TargetingDetail::SnapshotFovRuntimeContext(),
                connEpoch, hasCommitted, nowUs, scope.Get().sequence);
        };

        // Tick 1: Establish committed lock on Enemy A
        PublishTestFrame(frameSeq++, eye, lookCenter, loc, {enemyA}, connEpoch, sceneGen, regSnap);
        observePublishedCamera(false, 1000000ULL);
        OW::TargetSolution sol1{};
        {
            OW::ScopedConsumptionFrame scope;
            sol1 = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        }
        if (!sol1.valid || sol1.entityKey != keyA)
            return Fail("Test 9a: Failed to acquire initial lock on Enemy A");

        // Tick 2: Fast lateral passerby Enemy B dashes dead-center across crosshair (~57 deg/s)
        OW::c_entity passerbyB = MakeEnemyEntity(1092, OW::Vector3(0.0f, 0.0f, 8.0f),
                                                 OW::Vector3(8.0f, 0.0f, 0.0f), true, GetTickCount(), sceneGen, connEpoch);
        PublishTestFrame(frameSeq++, eye, lookCenter, loc, {enemyA, passerbyB}, connEpoch, sceneGen, regSnap);
        observePublishedCamera(true, 1010000ULL);
        OW::TargetSolution sol2{};
        {
            OW::ScopedConsumptionFrame scope;
            sol2 = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        }
        if (!sol2.valid || sol2.entityKey != keyA)
            return Fail("Test 9a: Fast lateral passerby stole lock from committed Enemy A!");

        // Tick 3: Enemy A is momentarily occluded behind a pillar while passerby crosses,
        //         with trackingContinuityGraceMs == 0. Passerby must stay rejected AND activeLock
        //         must survive via crossover brief occlusion grace!
        std::vector<OW::Vector3> pillarVerts = openVerts;
        std::vector<uint32_t> pillarIdx = openIdx;
        AppendBox(pillarVerts, pillarIdx, OW::Vector3(0.20f, 0.0f, 8.8f), OW::Vector3(0.75f, 2.5f, 9.2f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(pillarVerts, pillarIdx, 0x3091, "phase2-e2e-pillar"))
            return Fail("Test 9a: load pillar scene");

        PublishTestFrame(frameSeq++, eye, lookCenter, loc, {enemyA, passerbyB}, connEpoch, sceneGen, regSnap);
        observePublishedCamera(true, 1020000ULL);
        OW::TargetSolution sol3{};
        {
            OW::ScopedConsumptionFrame scope;
            sol3 = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        }
        const auto lockAfterBriefOcc = OW::TargetingDetail::SnapshotTargetLockRuntime();
        if (sol3.valid && sol3.entityKey != keyA)
            return Fail("Test 9a: Passerby stole lock while committed target was briefly occluded!");
        if (!lockAfterBriefOcc.active || lockAfterBriefOcc.entityKey != keyA)
            return Fail("Test 9a: activeLock was prematurely cleared during brief crossover occlusion grace (trackingContinuityGraceMs==0)!");

        // 9b. Post-Kill Human-Led Switch Window + Pre-Kill Residual Non-Bypass
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(openVerts, openIdx, 0x3092, "phase2-e2e-postkill"))
            return Fail("Test 9b: reload open scene");
        ResetTargetState();
        OW::TargetingDetail::ResetPhase2RuntimeState();
        OW::TargetingDetail::ResetIntentEngine();

        const DWORD t9b = GetTickCount();
        OW::c_entity victim = MakeEnemyEntity(1093, OW::Vector3(-0.35f, 0.0f, 10.0f), OW::Vector3{}, true, t9b, sceneGen, connEpoch);
        OW::c_entity nextTarget = MakeEnemyEntity(1094, OW::Vector3(2.20f, 0.0f, 10.0f), OW::Vector3{}, true, t9b, sceneGen, connEpoch);
        const uint64_t keyVictim = OW::TargetingDetail::StableTargetKey(victim);
        const uint64_t keyNext = OW::TargetingDetail::StableTargetKey(nextTarget);

        // Lock onto victim first, then track victim moving rightwards (+2.0 deg pre-kill human motion!)
        PublishTestFrame(frameSeq++, eye, OW::Vector3(-0.35f, 1.50f, 10.0f), loc, {victim, nextTarget}, connEpoch, sceneGen, regSnap);
        observePublishedCamera(false, 2000000ULL);
        OW::TargetSolution solLockVictim{};
        {
            OW::ScopedConsumptionFrame scope;
            solLockVictim = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        }
        if (!solLockVictim.valid || solLockVictim.entityKey != keyVictim)
            return Fail("Test 9b: Failed to lock onto victim before kill");

        // Pre-kill tracking motion: victim strafes to x=0 and player tracks +2.0 deg rightwards BEFORE kill
        victim = MakeEnemyEntity(1093, OW::Vector3(-0.17f, 0.0f, 10.0f), OW::Vector3{}, true, GetTickCount(), sceneGen, connEpoch);
        PublishTestFrame(frameSeq++, eye, OW::Vector3(-0.17f, 1.50f, 10.0f), loc, {victim, nextTarget}, connEpoch, sceneGen, regSnap);
        observePublishedCamera(true, 2010000ULL);
        {
            OW::ScopedConsumptionFrame scope;
            solLockVictim = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        }
        victim = MakeEnemyEntity(1093, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, true, GetTickCount(), sceneGen, connEpoch);
        PublishTestFrame(frameSeq++, eye, lookCenter, loc, {victim, nextTarget}, connEpoch, sceneGen, regSnap);
        observePublishedCamera(true, 2020000ULL);
        {
            OW::ScopedConsumptionFrame scope;
            solLockVictim = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        }
        if (!solLockVictim.valid || solLockVictim.entityKey != keyVictim)
            return Fail("Test 9b: Lost victim lock during pre-kill tracking");

        // Victim dies at t = 2025ms; NO new post-kill human motion yet!
        OW::c_entity deadVictim = victim;
        deadVictim.Alive = false;
        deadVictim.is_dead = true;
        deadVictim.roster_state = OW::EntityRosterState::Dead;
        deadVictim.PlayerHealth = 0.0f;
        PublishTestFrame(frameSeq++, eye, lookCenter, loc, {deadVictim, nextTarget}, connEpoch, sceneGen, regSnap);
        observePublishedCamera(true, 2025000ULL);
        OW::TargetSolution solAtKill{};
        {
            OW::ScopedConsumptionFrame scope;
            solAtKill = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        }
        if (solAtKill.valid)
            return Fail("Test 9b: Pre-kill residual or 0ms auto-snap bypassed postKillSwitchWindowMs immediately on kill!");

        // Still inside window (+15ms after kill), player holds steady (0 pull) -> MUST remain held!
        PublishTestFrame(frameSeq++, eye, lookCenter, loc, {deadVictim, nextTarget}, connEpoch, sceneGen, regSnap);
        observePublishedCamera(false, 2040000ULL);
        OW::TargetSolution solStillHeld{};
        {
            OW::ScopedConsumptionFrame scope;
            solStillHeld = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        }
        if (solStillHeld.valid)
            return Fail("Test 9b: Post-kill window failed to hold auto-snap with zero post-kill human pull!");

        // Now player actively pulls camera +1.8 deg rightwards toward nextTarget (+X) inside the window!
        PublishTestFrame(frameSeq++, eye, OW::Vector3(0.16f, 1.50f, 10.0f), loc, {deadVictim, nextTarget}, connEpoch, sceneGen, regSnap);
        observePublishedCamera(false, 2050000ULL);
        PublishTestFrame(frameSeq++, eye, OW::Vector3(0.32f, 1.50f, 10.0f), loc, {deadVictim, nextTarget}, connEpoch, sceneGen, regSnap);
        observePublishedCamera(false, 2060000ULL);
        OW::TargetSolution solHumanUnlock{};
        {
            OW::ScopedConsumptionFrame scope;
            solHumanUnlock = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
        }
        if (!solHumanUnlock.valid || solHumanUnlock.entityKey != keyNext || !solHumanUnlock.humanLedSwitch)
            return Fail("Test 9b: Active post-kill human pull toward nextTarget failed to immediately unlock with humanLedSwitch==true!");

        OW::TargetingDetail::ResetPhase2RuntimeState();
        OW::TargetingDetail::ResetIntentEngine();
        SetupDefaultAimConfig();
    }

    // ========================================================================
    // Test 10: Mode 3 Live SelectedOnly + Tracking (ContinuousAnchorEnabled)
    //          Slot 1 Unicorn Warmup for Off-Guidance Trunk & Passive Leg Slots
    //          while Preserving Embree Static-Occlusion Skip
    // ========================================================================
    std::cout << "[10/10] Testing Mode 3 live SelectedOnly + Tracking ContinuousAnchor Slot 1 warmup...\n";
    {
        SetupDefaultAimConfig();
        UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::HybridEmbree));
        OW::Config::aimHitAcceptance = static_cast<int>(OW::HitAcceptance::SelectedOnly);
        OW::Config::aimPriority = static_cast<int>(OW::AimPriority::HeadOnly);
        OW::Config::View_aimbotBoneMask() = OW::kSkeletonBoneHead;

        // Low static wall at Z = 5, Y in [0.0, 0.98]:
        // From eye=(0, 1.65, 0) to target at Z=10, ray midpoint at Z=5 has Y = 0.5*(1.65 + boneY):
        //   Head (1.65) -> 1.650 (clear)
        //   Neck (1.48) -> 1.565 (clear)
        //   Chest(1.25) -> 1.450 (clear)
        //   Pelvis(0.90)-> 1.275 (clear)
        //   Knees(0.52) -> 1.085 (clear)
        //   Feet (0.10) -> 0.875 <= 0.98 (STATIC BLOCKED!)
        //   LHand(1.10) -> 1.375 (clear upper limb - MUST NOT be warmed under SelectedOnly!)
        std::vector<OW::Vector3> verts;
        std::vector<uint32_t> indices;
        AppendBox(verts, indices, OW::Vector3(-10.0f, 0.0f, 4.95f), OW::Vector3(10.0f, 0.98f, 5.05f));
        if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(verts, indices, 0x3095, "mode3-selectedonly-anchor-warmup"))
            return Fail("Test 10: load low static wall");

        auto makeFullBodyEnemy = [&](uint64_t key, DWORD nowMs) {
            OW::c_entity e = MakeEnemyEntity(key, OW::Vector3(0.0f, 0.0f, 10.0f), OW::Vector3{}, true, nowMs, sceneGen, connEpoch);
            e.rotation_valid = true;
            e.skeleton_form = OW::SkeletonSemantics::Form::Standard;
            e.model_world = e.native_hitboxes.world;
            e.model_world_identity = e.SkeletonIdentity();
            e.core_anchor_source = {
                OW::SkeletonSemantics::CoreAnchorSource::ObservedBone,
                OW::SkeletonSemantics::CoreAnchorSource::ObservedBone,
                OW::SkeletonSemantics::CoreAnchorSource::ObservedBone
            };
            for (size_t slot = 0; slot < OW::Plexies20260609::kSkeletonSlotCount; ++slot) {
                e.skeleton_requested_ids[slot] = OW::Plexies20260609::HitboxBoneIdForRenderSlot(slot);
            }
            auto setSlot = [&](int boneId, const OW::Vector3& pt) {
                for (size_t slot = 0; slot < OW::Plexies20260609::kSkeletonSlotCount; ++slot) {
                    if (OW::Plexies20260609::HitboxBoneIdForRenderSlot(slot) == boneId) {
                        e.skeleton_bones[slot] = pt;
                        e.skeleton_bone_valid[slot] = true;
                        break;
                    }
                }
            };
            setSlot(OW::BONE_L_KNEE, OW::Vector3(-0.18f, 0.52f, 10.0f));
            setSlot(OW::BONE_R_KNEE, OW::Vector3(0.18f, 0.52f, 10.0f));
            setSlot(OW::BONE_L_ANKLE, OW::Vector3(-0.18f, 0.10f, 10.0f));
            setSlot(OW::BONE_R_ANKLE, OW::Vector3(0.18f, 0.10f, 10.0f));
            setSlot(OW::BONE_L_HAND, OW::Vector3(-0.45f, 1.10f, 10.0f));
            return e;
        };

        const uint32_t headBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_HEAD);
        const uint32_t neckBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_NECK);
        const uint32_t chestBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_CHEST);
        const uint32_t pelvisBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_PELVIS);
        const uint32_t lKneeBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_L_KNEE);
        const uint32_t rKneeBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_R_KNEE);
        const uint32_t lFootBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_L_ANKLE);
        const uint32_t rFootBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_R_ANKLE);
        const uint32_t lHandBit = OW::TargetPipeline::RenderSlotBitForBoneId(OW::BONE_L_HAND);
        const uint32_t expectedTrunkMask = headBit | neckBit | chestBit | pelvisBit;
        const uint32_t expectedLegMask = lKneeBit | rKneeBit;

        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const OW::Vector3 lookAt(0.0f, 1.65f, 10.0f);
        OW::TargetPipeline::AcquisitionContext ctx{};
        ctx.useIntentEngine = false;

        auto waitForTraceIncrease = [&](uint32_t beforeCount) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(30);
            while (std::chrono::steady_clock::now() < deadline) {
                if (mockBackend.traceCount.load(std::memory_order_acquire) > beforeCount) {
                    const auto settleUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
                    while (std::chrono::steady_clock::now() < settleUntil) {
                        std::this_thread::yield();
                    }
                    return;
                }
                std::this_thread::yield();
            }
        };

        const auto prevPreset = OW::Config::View_activeResolvedBehaviorPreset();

        // 10a: SelectedOnly + Tracking + continuousAnchorEnabled=true + lowerBodyPassiveCatch=true
        {
            auto preset = OW::Remake::MakeBuiltInBehaviorPresets().front();
            preset.behavior = OW::Remake::BehaviorKind::Tracking;
            preset.bonePolicy.continuousAnchorEnabled = true;
            preset.bonePolicy.lowerBodyPassiveCatch = true;
            OW::Config::View_activeResolvedBehaviorPreset() = preset;

            mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
            mockBackend.ResetStats();
            ResetTargetState();
            g_testSceneEpoch.store(110, std::memory_order_release);
            OW::RayRuntime::SetScene(110);

            OW::TargetSolution sol10a{};
            uint32_t seenClearMask = 0u;
            for (int tick = 0; tick < 12; ++tick) {
                const DWORD tNow = GetTickCount();
                const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
                const auto enemy = makeFullBodyEnemy(1101, tNow);
                PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap);
                const uint32_t beforeTraces = mockBackend.traceCount.load(std::memory_order_acquire);
                {
                    OW::ScopedConsumptionFrame scope;
                    sol10a = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
                }
                if (sol10a.valid)
                    seenClearMask |= sol10a.worldClearSlotMask;
                if ((sol10a.worldClearSlotMask & (expectedTrunkMask | expectedLegMask)) ==
                    (expectedTrunkMask | expectedLegMask)) {
                    break;
                }
                waitForTraceIncrease(beforeTraces);
            }

            if (!sol10a.valid || sol10a.tier != OW::VisibilityTier::Engageable ||
                sol10a.hitAcceptance != OW::HitAcceptance::SelectedOnly) {
                return Fail("Test 10a: expected Engageable SelectedOnly solution!");
            }
            if ((sol10a.worldClearSlotMask & expectedTrunkMask) != expectedTrunkMask) {
                return Fail("Test 10a: SelectedOnly + Tracking ContinuousAnchor failed to warm off-guidance trunk slots! mask=" +
                            std::to_string(sol10a.worldClearSlotMask));
            }
            if ((sol10a.worldClearSlotMask & expectedLegMask) != expectedLegMask) {
                return Fail("Test 10a: SelectedOnly + Tracking ContinuousAnchor + lowerBodyPassiveCatch failed to warm passive leg slots! mask=" +
                            std::to_string(sol10a.worldClearSlotMask));
            }
            if ((seenClearMask & (lFootBit | rFootBit | lHandBit)) != 0u) {
                return Fail("Test 10a: static-occluded feet or upper-limb hand was falsely marked clear! mask=" +
                            std::to_string(seenClearMask));
            }
            {
                std::lock_guard<std::mutex> lock(mockBackend.reqMutex);
                bool sawTrunkWarmup = false;
                bool sawLegWarmup = false;
                for (const auto& r : mockBackend.recordedRequests) {
                    if (r.end.y < 0.25f) {
                        return Fail("Test 10a: Slot 1 warmup wasted Unicorn ray on static-occluded foot! end.y=" +
                                    std::to_string(r.end.y));
                    }
                    if (r.end.x < -0.35f) {
                        return Fail("Test 10a: Slot 1 warmup unexpectedly warmed upper-limb hand under SelectedOnly! end.x=" +
                                    std::to_string(r.end.x));
                    }
                    if (r.end.y > 0.80f && r.end.y < 1.55f)
                        sawTrunkWarmup = true;
                    if (r.end.y > 0.40f && r.end.y < 0.65f)
                        sawLegWarmup = true;
                }
                if (!sawTrunkWarmup || !sawLegWarmup) {
                    return Fail("Test 10a: expected recorded Unicorn Slot 1 warmup requests for both trunk and leg bones!");
                }
            }
        }

        // 10b: SelectedOnly + Tracking + continuousAnchorEnabled=true + lowerBodyPassiveCatch=false
        //      MUST warm trunk slots while skipping passive lower-body leg slots!
        {
            auto preset = OW::Remake::MakeBuiltInBehaviorPresets().front();
            preset.behavior = OW::Remake::BehaviorKind::Tracking;
            preset.bonePolicy.continuousAnchorEnabled = true;
            preset.bonePolicy.lowerBodyPassiveCatch = false;
            OW::Config::View_activeResolvedBehaviorPreset() = preset;

            mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
            mockBackend.ResetStats();
            ResetTargetState();
            g_testSceneEpoch.store(111, std::memory_order_release);
            OW::RayRuntime::SetScene(111);

            OW::TargetSolution sol10b{};
            for (int tick = 0; tick < 8; ++tick) {
                const DWORD tNow = GetTickCount();
                const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
                const auto enemy = makeFullBodyEnemy(1102, tNow);
                PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap);
                const uint32_t beforeTraces = mockBackend.traceCount.load(std::memory_order_acquire);
                {
                    OW::ScopedConsumptionFrame scope;
                    sol10b = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
                }
                if ((sol10b.worldClearSlotMask & expectedTrunkMask) == expectedTrunkMask && tick >= 5)
                    break;
                waitForTraceIncrease(beforeTraces);
            }

            if (!sol10b.valid || (sol10b.worldClearSlotMask & expectedTrunkMask) != expectedTrunkMask) {
                return Fail("Test 10b: trunk slots were not warmed with lowerBodyPassiveCatch=false! mask=" +
                            std::to_string(sol10b.worldClearSlotMask));
            }
            if ((sol10b.worldClearSlotMask & expectedLegMask) != 0u) {
                return Fail("Test 10b: passive leg slots were falsely marked clear when lowerBodyPassiveCatch=false!");
            }
            {
                std::lock_guard<std::mutex> lock(mockBackend.reqMutex);
                for (const auto& r : mockBackend.recordedRequests) {
                    if (r.end.y < 0.70f) {
                        return Fail("Test 10b: Unicorn warmed passive leg slot when lowerBodyPassiveCatch=false! end.y=" +
                                    std::to_string(r.end.y));
                    }
                }
            }
        }

        // 10c: SelectedOnly + Tracking + continuousAnchorEnabled=false -> ZERO off-guidance warmup rays!
        {
            auto preset = OW::Remake::MakeBuiltInBehaviorPresets().front();
            preset.behavior = OW::Remake::BehaviorKind::Tracking;
            preset.bonePolicy.continuousAnchorEnabled = false;
            preset.bonePolicy.lowerBodyPassiveCatch = true;
            OW::Config::View_activeResolvedBehaviorPreset() = preset;

            mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
            mockBackend.ResetStats();
            ResetTargetState();
            g_testSceneEpoch.store(112, std::memory_order_release);
            OW::RayRuntime::SetScene(112);

            OW::TargetSolution sol10c{};
            for (int tick = 0; tick < 5; ++tick) {
                const DWORD tNow = GetTickCount();
                const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
                const auto enemy = makeFullBodyEnemy(1103, tNow);
                PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap);
                const uint32_t beforeTraces = mockBackend.traceCount.load(std::memory_order_acquire);
                {
                    OW::ScopedConsumptionFrame scope;
                    sol10c = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
                }
                waitForTraceIncrease(beforeTraces);
            }

            if (!sol10c.valid || (sol10c.worldClearSlotMask & headBit) == 0u)
                return Fail("Test 10c: guidance head slot should remain clear");
            if ((sol10c.worldClearSlotMask & (neckBit | chestBit | pelvisBit | expectedLegMask)) != 0u) {
                return Fail("Test 10c: off-guidance slots were warmed even though continuousAnchorEnabled=false!");
            }
            {
                std::lock_guard<std::mutex> lock(mockBackend.reqMutex);
                for (const auto& r : mockBackend.recordedRequests) {
                    if (r.end.y < 1.55f) {
                        return Fail("Test 10c: Unicorn emitted off-guidance warmup ray when continuousAnchorEnabled=false! end.y=" +
                                    std::to_string(r.end.y));
                    }
                }
            }
        }

        // 10d: SelectedOnly + Tracking + continuousAnchorEnabled=true + AimPriority::HeadThenBody
        //      with static overhead cover blocking Head (including multipoint bottom edge) & Neck
        //      so Chest (step > 0) wins Engageable.
        //      Slot 1 MUST still warm off-guidance Pelvis/Knees (even though winning fallback
        //      Chest populates a fresh refresh entry in top1FallbackOrWarmup) and MUST skip static-occluded Head.
        {
            std::vector<OW::Vector3> overVerts;
            std::vector<uint32_t> overIdx;
            // Overhead beam at Z = 5, Y in [1.49, 3.00]:
            //   Head (1.65, r=0.22 -> bottom 1.43) -> Y@Z=5 >= 1.54 >= 1.49 (STATIC BLOCKED!)
            //   Neck (1.48) -> Y@Z=5 = 1.565 >= 1.49 (STATIC BLOCKED!)
            //   Chest(1.25) -> Y@Z=5 = 1.450 < 1.49 (CLEAR -> wins step > 0!)
            //   Pelvis(0.90) -> Y@Z=5 = 1.275 < 1.49 (CLEAR!)
            //   Knees(0.52) -> Y@Z=5 = 1.085 < 1.49 (CLEAR!)
            AppendBox(overVerts, overIdx, OW::Vector3(-10.0f, 1.49f, 4.95f), OW::Vector3(10.0f, 3.00f, 5.05f));
            if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(overVerts, overIdx, 0x3096, "mode3-selectedonly-overhead-head-block"))
                return Fail("Test 10d: load overhead wall");

            OW::Config::aimHitAcceptance = static_cast<int>(OW::HitAcceptance::SelectedOnly);
            OW::Config::aimPriority = static_cast<int>(OW::AimPriority::HeadThenBody);
            OW::Config::View_aimbotBoneMask() =
                OW::kSkeletonBoneHead | OW::kSkeletonBoneNeck |
                OW::kSkeletonBoneChest | OW::kSkeletonBonePelvis;

            auto preset = OW::Remake::MakeBuiltInBehaviorPresets().front();
            preset.behavior = OW::Remake::BehaviorKind::Tracking;
            preset.bonePolicy.continuousAnchorEnabled = true;
            preset.bonePolicy.lowerBodyPassiveCatch = true;
            OW::Config::View_activeResolvedBehaviorPreset() = preset;

            mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
            mockBackend.ResetStats();
            ResetTargetState();
            g_testSceneEpoch.store(113, std::memory_order_release);
            OW::RayRuntime::SetScene(113);

            const uint32_t expectedFallbackMask = chestBit | pelvisBit | lKneeBit | rKneeBit;
            OW::TargetSolution sol10d{};
            for (int tick = 0; tick < 16; ++tick) {
                const DWORD tNow = GetTickCount();
                const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
                const auto enemy = makeFullBodyEnemy(1104, tNow);
                PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap);
                const uint32_t beforeTraces = mockBackend.traceCount.load(std::memory_order_acquire);
                {
                    OW::ScopedConsumptionFrame scope;
                    sol10d = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
                }
                if (sol10d.valid && (sol10d.worldClearSlotMask & expectedFallbackMask) == expectedFallbackMask) {
                    break;
                }
                waitForTraceIncrease(beforeTraces);
            }

            if (!sol10d.valid || sol10d.tier != OW::VisibilityTier::Engageable ||
                sol10d.guidanceBoneId != OW::BONE_CHEST) {
                return Fail("Test 10d: expected Engageable fallback Chest guidance bone when Head/Neck are static-occluded! bone=" +
                            std::to_string(sol10d.guidanceBoneId));
            }
            if ((sol10d.worldClearSlotMask & headBit) != 0u) {
                return Fail("Test 10d: static-occluded Head was falsely marked clear!");
            }
            if ((sol10d.worldClearSlotMask & expectedFallbackMask) != expectedFallbackMask) {
                return Fail("Test 10d: fallback-winning step>0 starved Slot 1 warmup for off-guidance Pelvis/Knees! mask=" +
                            std::to_string(sol10d.worldClearSlotMask));
            }
            {
                std::lock_guard<std::mutex> lock(mockBackend.reqMutex);
                for (const auto& r : mockBackend.recordedRequests) {
                    if (r.end.y > 1.55f) {
                        return Fail("Test 10d: wasted Unicorn ray on static-occluded Head! end.y=" +
                                    std::to_string(r.end.y));
                    }
                }
            }
        }

        // 10e: Proactive refresh of warmed off-guidance trunk slots prevents periodic 1->0->1
        //      cache-TTL blink across > 100ms continuous tracking engagement.
        {
            if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(verts, indices, 0x3097, "mode3-selectedonly-proactive-refresh"))
                return Fail("Test 10e: reload low wall");

            OW::Config::aimHitAcceptance = static_cast<int>(OW::HitAcceptance::SelectedOnly);
            OW::Config::aimPriority = static_cast<int>(OW::AimPriority::HeadOnly);
            OW::Config::View_aimbotBoneMask() = OW::kSkeletonBoneHead;

            auto preset = OW::Remake::MakeBuiltInBehaviorPresets().front();
            preset.behavior = OW::Remake::BehaviorKind::Tracking;
            preset.bonePolicy.continuousAnchorEnabled = true;
            preset.bonePolicy.lowerBodyPassiveCatch = false;
            OW::Config::View_activeResolvedBehaviorPreset() = preset;

            mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
            mockBackend.ResetStats();
            ResetTargetState();
            g_testSceneEpoch.store(114, std::memory_order_release);
            OW::RayRuntime::SetScene(114);

            // Warm all trunk slots first
            OW::TargetSolution sol10e{};
            for (int tick = 0; tick < 12; ++tick) {
                const DWORD tNow = GetTickCount();
                const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
                const auto enemy = makeFullBodyEnemy(1105, tNow);
                PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap);
                const uint32_t beforeTraces = mockBackend.traceCount.load(std::memory_order_acquire);
                {
                    OW::ScopedConsumptionFrame scope;
                    sol10e = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
                }
                if (sol10e.valid && (sol10e.worldClearSlotMask & expectedTrunkMask) == expectedTrunkMask)
                    break;
                waitForTraceIncrease(beforeTraces);
            }
            if (!sol10e.valid || (sol10e.worldClearSlotMask & expectedTrunkMask) != expectedTrunkMask)
                return Fail("Test 10e: initial trunk warmup failed!");

            // Continuously track past the 100ms stationary cache TTL (~145ms total).
            // Proactive refresh MUST keep every trunk slot clear with ZERO 1->0->1 dropouts!
            const auto steadyStart = std::chrono::steady_clock::now();
            int dropoutTicks = 0;
            uint32_t worstMask = expectedTrunkMask;
            while (std::chrono::steady_clock::now() - steadyStart < std::chrono::milliseconds(145)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                const DWORD tNow = GetTickCount();
                const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
                const auto enemy = makeFullBodyEnemy(1105, tNow);
                PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap);
                const uint32_t beforeTraces = mockBackend.traceCount.load(std::memory_order_acquire);
                {
                    OW::ScopedConsumptionFrame scope;
                    sol10e = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
                }
                if (!sol10e.valid || (sol10e.worldClearSlotMask & expectedTrunkMask) != expectedTrunkMask) {
                    ++dropoutTicks;
                    worstMask = sol10e.worldClearSlotMask;
                }
                waitForTraceIncrease(beforeTraces);
            }
            if (dropoutTicks > 0) {
                return Fail("Test 10e: warmed off-guidance trunk slots blinked 1->0->1 across >100ms TTL! dropouts=" +
                            std::to_string(dropoutTicks) + " worstMask=" + std::to_string(worstMask));
            }
        }

        // 10f: Mode 3 HybridEmbreeWorldAndBarrier (WaitBarrierDrop + barrierRayMask != 0) under
        //      SelectedOnly + Tracking + continuousAnchorEnabled: warms world + engine barrier for
        //      clear trunk bones (Head/Neck/Chest) while skipping Unicorn engine-barrier warmup for
        //      analytically barrier-blocked Pelvis/Knees.
        {
            if (!OW::RayRuntime::EmbreeScene().LoadFromTriangles(verts, indices, 0x3098, "mode3-selectedonly-barrier-warmup"))
                return Fail("Test 10f: reload low wall");

            constexpr uint64_t kTestBarrierMask = 0x000000000000BEEFULL;
            OW::RayRuntime::SetBarrierRayMaskOverrideForTest(kTestBarrierMask);
            OW::Config::aimHitAcceptance = static_cast<int>(OW::HitAcceptance::SelectedOnly);
            OW::Config::aimBarrierPolicy = static_cast<int>(OW::BarrierPolicy::WaitBarrierDrop);
            OW::Config::aimPriority = static_cast<int>(OW::AimPriority::HeadOnly);
            OW::Config::View_aimbotBoneMask() = OW::kSkeletonBoneHead;

            auto preset = OW::Remake::MakeBuiltInBehaviorPresets().front();
            preset.behavior = OW::Remake::BehaviorKind::Tracking;
            preset.bonePolicy.continuousAnchorEnabled = true;
            preset.bonePolicy.lowerBodyPassiveCatch = true;
            OW::Config::View_activeResolvedBehaviorPreset() = preset;

            mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
            mockBackend.barrierBlocked.store(false, std::memory_order_release);
            mockBackend.ResetStats();
            ResetTargetState();
            g_testSceneEpoch.store(115, std::memory_order_release);
            OW::RayRuntime::SetScene(115);

            const uint32_t upperTrunkMask = headBit | neckBit | chestBit;
            OW::TargetSolution sol10f{};
            for (int tick = 0; tick < 20; ++tick) {
                const DWORD tNow = GetTickCount();
                auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
                loc.team_known = true;
                loc.team_key = 0x1111;
                auto enemy = makeFullBodyEnemy(1106, tNow);
                enemy.HeroID = OW::eHero::HERO_BRIGITTE;
                enemy.model_world_identity = enemy.SkeletonIdentity();
                enemy.team_known = true;
                enemy.team_key = 0x2222;

                // Brigitte barrier centered at (0, -0.05, 8.0), half-height 1.2m -> top edge Y = 1.15m:
                //   Head(1.65)->1.65, Neck(1.48)->1.514, Chest(1.25)->1.330 > 1.15 (CLEAR!)
                //   Pelvis(0.90)->1.050, Knees(0.52)->0.746 < 1.15 (ANALYTICALLY BARRIER-BLOCKED!)
                OW::hpanddy brigShield{};
                brigShield.entityid = 0x0400000000002284ULL;
                brigShield.POS = {0.0f, -0.05f, 8.0f};
                brigShield.team_known = true;
                brigShield.team_key = 0x2222;
                brigShield.health_known = true;
                brigShield.health = 250.0f;
                brigShield.health_max = 250.0f;
                brigShield.position_tick_ms = tNow;
                brigShield.scene_generation = sceneGen;

                PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap, {brigShield});
                const uint32_t beforeTotal =
                    mockBackend.traceCount.load(std::memory_order_acquire) +
                    mockBackend.barrierTraceCount.load(std::memory_order_acquire);
                {
                    OW::ScopedConsumptionFrame scope;
                    sol10f = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
                }
                if (sol10f.valid &&
                    (sol10f.worldClearSlotMask & (expectedTrunkMask | expectedLegMask)) == (expectedTrunkMask | expectedLegMask) &&
                    (sol10f.barrierClearSlotMask & upperTrunkMask) == upperTrunkMask &&
                    tick >= 12) {
                    break;
                }
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(30);
                while (std::chrono::steady_clock::now() < deadline) {
                    const uint32_t curTotal =
                        mockBackend.traceCount.load(std::memory_order_acquire) +
                        mockBackend.barrierTraceCount.load(std::memory_order_acquire);
                    if (curTotal > beforeTotal) {
                        const auto settleUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
                        while (std::chrono::steady_clock::now() < settleUntil) {
                            std::this_thread::yield();
                        }
                        break;
                    }
                    std::this_thread::yield();
                }
            }

            OW::RayRuntime::SetBarrierRayMaskOverrideForTest(0);
            OW::Config::aimBarrierPolicy = static_cast<int>(OW::BarrierPolicy::IgnoreBarrier);

            if (!sol10f.valid || sol10f.tier != OW::VisibilityTier::Engageable)
                return Fail("Test 10f: expected Engageable solution under HybridEmbreeWorldAndBarrier!");
            if ((sol10f.barrierClearSlotMask & upperTrunkMask) != upperTrunkMask) {
                std::ostringstream oss;
                oss << "Test 10f: failed to warm off-guidance barrierClearSlotMask for unshielded Neck/Chest! "
                    << "worldMask=" << sol10f.worldClearSlotMask
                    << " barMask=" << sol10f.barrierClearSlotMask
                    << " reqs=[";
                {
                    std::lock_guard<std::mutex> lock(mockBackend.reqMutex);
                    for (const auto& r : mockBackend.recordedRequests) {
                        oss << (r.mask == kTestBarrierMask ? "B:" : "W:") << r.end.y << ",";
                    }
                }
                oss << "]";
                return Fail(oss.str());
            }
            if ((sol10f.barrierClearSlotMask & (pelvisBit | lKneeBit | rKneeBit)) != 0u) {
                return Fail("Test 10f: analytically shielded Pelvis/Knees were falsely marked barrier-clear!");
            }
            {
                std::lock_guard<std::mutex> lock(mockBackend.reqMutex);
                bool sawOffGuidanceBarrierWarmup = false;
                for (const auto& r : mockBackend.recordedRequests) {
                    if (r.mask != kTestBarrierMask)
                        continue;
                    if (r.end.y < 1.05f) {
                        return Fail("Test 10f: Slot 1 wasted Unicorn barrier ray on analytically shielded Pelvis/Knee! end.y=" +
                                    std::to_string(r.end.y));
                    }
                    if (r.end.y > 1.15f && r.end.y < 1.55f)
                        sawOffGuidanceBarrierWarmup = true;
                }
                if (!sawOffGuidanceBarrierWarmup) {
                    return Fail("Test 10f: expected Unicorn barrier warmup rays for off-guidance Neck/Chest!");
                }
            }
        }

        // 10g: Mode 2 (Ray, embreeStaticReady == false) under SelectedOnly + Tracking +
        //      continuousAnchorEnabled warms & reads back off-guidance trunk slots into worldClearSlotMask.
        {
            UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::Ray));
            OW::Config::aimHitAcceptance = static_cast<int>(OW::HitAcceptance::SelectedOnly);
            OW::Config::aimPriority = static_cast<int>(OW::AimPriority::HeadOnly);
            OW::Config::View_aimbotBoneMask() = OW::kSkeletonBoneHead;

            auto preset = OW::Remake::MakeBuiltInBehaviorPresets().front();
            preset.behavior = OW::Remake::BehaviorKind::Tracking;
            preset.bonePolicy.continuousAnchorEnabled = true;
            preset.bonePolicy.lowerBodyPassiveCatch = false;
            OW::Config::View_activeResolvedBehaviorPreset() = preset;

            mockBackend.worldPolicy.store(RecordingMockBackend::Policy::AlwaysClear);
            mockBackend.ResetStats();
            ResetTargetState();
            g_testSceneEpoch.store(116, std::memory_order_release);
            OW::RayRuntime::SetScene(116);

            OW::TargetSolution sol10g{};
            for (int tick = 0; tick < 12; ++tick) {
                const DWORD tNow = GetTickCount();
                const auto loc = MakeLocalEntity(OW::Vector3(0.0f, 0.0f, 0.0f), tNow, sceneGen, connEpoch);
                const auto enemy = makeFullBodyEnemy(1107, tNow);
                PublishTestFrame(frameSeq++, eye, lookAt, loc, {enemy}, connEpoch, sceneGen, regSnap);
                const uint32_t beforeTraces = mockBackend.traceCount.load(std::memory_order_acquire);
                {
                    OW::ScopedConsumptionFrame scope;
                    sol10g = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
                }
                if (sol10g.valid && (sol10g.worldClearSlotMask & expectedTrunkMask) == expectedTrunkMask)
                    break;
                waitForTraceIncrease(beforeTraces);
            }

            UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::HybridEmbree));
            if (!sol10g.valid || (sol10g.worldClearSlotMask & expectedTrunkMask) != expectedTrunkMask) {
                return Fail("Test 10g: Mode 2 (Ray) SelectedOnly + Tracking ContinuousAnchor failed to warm/readback trunk slots! mask=" +
                            std::to_string(sol10g.worldClearSlotMask));
            }
        }

        OW::Config::View_activeResolvedBehaviorPreset() = prevPreset;
        OW::TargetingDetail::ResetPhase2RuntimeState();
        OW::TargetingDetail::ResetIntentEngine();
        SetupDefaultAimConfig();
    }

    std::cout << "PASS V3TargetMode3EndToEndSelfTest: all 10 end-to-end Target.hpp Mode 3, Phase 2 & Dynamic FOV tests passed!\n";
    return EXIT_SUCCESS;
}
