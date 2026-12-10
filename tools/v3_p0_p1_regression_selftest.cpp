#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#define _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#endif

#include <WinSock2.h>
#include <Windows.h>

#include "Game/AimPlan.hpp"
#include "Game/EmbreeWorldScene.hpp"
#include "Game/EntityMaintenance/ColdWorkerBridge.hpp"
#include "Game/HeroSettings.hpp"
#include "Game/HeroSkills.hpp"
#include "Game/HybridRayConfluence.hpp"
#include "Game/Overwatch.hpp"
#include "Game/RayRuntime.hpp"
#include "Game/Target.hpp"
#include "Game/TargetHitWindow.hpp"
#include "Game/TargetPipeline.hpp"
#include "Utils/Config.hpp"
#include "config/UiPreferences.hpp"

#include <DirectXMath.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// Minimal offline stubs (zero DMA hardware or output backend required).
Memory::~Memory() {}
bool Memory::Read(uint64_t, void*, size_t) const { return false; }

namespace V2::Output {
int NormalizeLegacyDeviceId(int id) { return id < 0 ? 0 : id; }
}  // namespace V2::Output

namespace {
std::atomic<uint64_t> g_testSceneEpoch{100};
int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const std::string& label) {
    ++g_checks;
    if (!ok) {
        std::cerr << "[FAIL] " << label << "\n";
        ++g_failures;
    }
}

std::string ReadTextFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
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

    AppendQuad(verts, indices, v000, v100, v110, v010);
    AppendQuad(verts, indices, v101, v001, v011, v111);
    AppendQuad(verts, indices, v001, v000, v010, v011);
    AppendQuad(verts, indices, v100, v101, v111, v110);
    AppendQuad(verts, indices, v010, v110, v111, v011);
    AppendQuad(verts, indices, v001, v101, v100, v000);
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

class AlwaysClearMockBackend final : public OW::EngineTrace::IBackend {
public:
    const char* Name() const override { return "mock-p0p1"; }
    bool BindScene(uint64_t) override { return true; }
    void ReleaseScene() override {}
    OW::EngineTrace::Status Trace(const OW::EngineTrace::Request&,
                                  OW::EngineTrace::Result& result) override {
        result = {};
        result.status = OW::EngineTrace::Status::Ok;
        result.fraction = 1.0f;
        result.latencyUs = 20;
        return OW::EngineTrace::Status::Ok;
    }
};

OW::c_entity MakeLocalEntity(uint64_t heroId,
                             const OW::Vector3& pos,
                             DWORD now,
                             uint64_t sceneGen,
                             uint64_t connEpoch,
                             uint64_t localSlot = 0) {
    OW::c_entity e{};
    e.address = 0x100000 + localSlot * 0x100;
    e.LinkParent = e.address;
    e.LinkBase = e.address;
    e.VelocityBase = e.address + 0x40;
    e.roster_key = 100 + localSlot;
    e.match_id = static_cast<uint32_t>(100 + localSlot);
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
    e.HeroID = heroId;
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
                             uint64_t heroId,
                             const OW::Vector3& rootPos,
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
    e.Team = true;
    e.team_known = true;
    e.HeroID = heroId;
    e.PlayerHealth = 200.0f;
    e.PlayerHealthMax = 200.0f;
    e.pos = rootPos;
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
    addCapsule(OW::BONE_NECK,
               OW::Vector3(e.neck_pos.X, e.neck_pos.Y - 0.04f, e.neck_pos.Z),
               OW::Vector3(e.neck_pos.X, e.neck_pos.Y + 0.04f, e.neck_pos.Z),
               0.14f, OW::ModelShapes::CriticalState::Ordinary);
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
                                                       const OW::EntityRegistry::Snapshot& regSnap) {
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
    frame->sampledAt = std::chrono::steady_clock::now();
    OW::PublishFrame(frame);
    return frame;
}

void ResetTargetState() {
    OW::TargetingDetail::ResetTargetLockRuntime();
    OW::TargetingDetail::ResetPhase2RuntimeState();
    OW::TargetingDetail::StoreLastTargetSolution(OW::TargetSolution{});
}

OW::Vector3 DirToEuler(const OW::Vector3& d) {
    const float len = d.Size();
    return OW::HitWindowEulerFromDirection(d / len);
}

OW::SkeletonBoneMask LadderMask(const OW::TargetPipeline::GuidanceBoneLadder& ladder) {
    if (ladder.nearestMode) return ladder.nearestMask;
    OW::SkeletonBoneMask mask = 0;
    for (size_t i = 0; i < ladder.count; ++i) mask |= ladder.groups[i];
    return mask;
}

}  // namespace

namespace OW::RayRuntime {
void StartProbe() {}
void StopProbe() {}
void DetachProbeForDisconnect() { UnloadEmbreeMap(); }
bool ProbeRunning() noexcept { return false; }
uint64_t SceneEpoch() noexcept { return g_testSceneEpoch.load(std::memory_order_acquire); }
int ProbeEngineCount() noexcept { return 6; }
}  // namespace OW::RayRuntime

int main() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path tempDir = fs::temp_directory_path(ec) /
        ("undma_v3_p0_p1_regression_" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(tempDir, ec);
    fs::create_directories(tempDir, ec);

    struct Cleanup {
        fs::path dir;
        ~Cleanup() {
            OW::RayRuntime::Stop();
            OW::RayRuntime::Detach();
            OW::RayRuntime::UnloadEmbreeMap();
            OW::SetRuntimeWorkersRunning(false);
            OW::ProcessConnection::SetStatus(false, false, 0, 0, "disconnected");
            std::error_code cleanupEc;
            fs::remove_all(dir, cleanupEc);
        }
    } cleanup{tempDir};

    // Bootstrap in-memory runtime snapshot environment (zero DMA hardware).
    OW::SetDetectedScreenSize(1920, 1080);
    OW::ProcessConnection::SetStatus(true, false, 12345, 0x7FF600000000ULL, "p0p1-selftest");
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

    AlwaysClearMockBackend mockBackend;
    OW::EngineTrace::Service traceService;
    traceService.SetBackend(&mockBackend);
    OW::RayRuntime::Start();
    OW::RayRuntime::Attach(&traceService);
    OW::RayRuntime::SetScene(100);

    UI::Preferences::ResetForTesting();
    UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::HybridEmbree));

    const fs::path repoRoot = fs::path(__FILE__).parent_path().parent_path();
    uint64_t frameSeq = 1;

    // =========================================================================
    // [1/8] P0 #1: InCandidateHitWindow SelectedOnly fallback when projectileRadius < 0
    // =========================================================================
    std::cout << "[1/8] P0 #1: InCandidateHitWindow SelectedOnly shotgun/beam/melee fallback...\n";
    {
        OW::EnsureHitWindowEmbreeHookRegistered();
        std::vector<OW::Vector3> openVerts;
        std::vector<uint32_t> openIdx;
        AppendBox(openVerts, openIdx, OW::Vector3(50.0f, 0.0f, 50.0f), OW::Vector3(51.0f, 2.0f, 51.0f));
        Check(OW::RayRuntime::EmbreeScene().LoadFromTriangles(openVerts, openIdx, 0x5001, "open-p0-1"),
              "P0#1: load open Embree scene");

        const DWORD now = GetTickCount();
        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const OW::c_entity enemy = MakeEnemyEntity(
            2001, OW::eHero::HERO_SOLDIER76, OW::Vector3(0.0f, 0.0f, 10.0f), true, now, sceneGen, connEpoch, 0.22f);

        OW::TargetCandidate cand{};
        cand.valid = true;
        cand.tier = OW::VisibilityTier::Engageable;
        cand.hitAcceptance = OW::HitAcceptance::SelectedOnly;
        cand.barrierPolicy = OW::BarrierPolicy::IgnoreBarrier;
        cand.reactionRemainingMs = 0.0f;
        cand.boneId = OW::BONE_HEAD;
        cand.aimPoint = enemy.head_pos;
        cand.predictedAimPoint = enemy.head_pos;
        cand.effectiveHitWindow = 0.22f;
        cand.entitySnapshot = enemy;
        cand.ray.world = OW::RayDecisionStatus::Clear;
        cand.ray.ageMs = 0;
        cand.ray.fraction = 1.0f;
        cand.nativeHitWindow.projectileRadius = -1.0f;  // Shotgun / Beam / Melee sentinel
        cand.nativeHitWindow.hitboxScalePercent = 100.0f;

        const OW::Vector3 targetEuler = DirToEuler(enemy.head_pos - eye);
        const OW::Vector3 offEuler = DirToEuler(OW::Vector3(2.0f, 1.65f, 10.0f) - eye);

        Check(OW::InCandidateHitWindow(cand, targetEuler, targetEuler, eye, enemy.head_pos),
              "P0#1a: SelectedOnly + usable native hitbox + projectileRadius<0 falls back to angle window and allows hit");
        Check(!OW::InCandidateHitWindow(cand, offEuler, targetEuler, eye, enemy.head_pos),
              "P0#1b: SelectedOnly + projectileRadius<0 rejects viewAngle outside angle window");

        // Load a solid wall at Z = 5 between eye and enemy; static ray block must still reject.
        std::vector<OW::Vector3> wallVerts;
        std::vector<uint32_t> wallIdx;
        AppendBox(wallVerts, wallIdx, OW::Vector3(-10.0f, 0.0f, 4.9f), OW::Vector3(10.0f, 5.0f, 5.1f));
        Check(OW::RayRuntime::EmbreeScene().LoadFromTriangles(wallVerts, wallIdx, 0x5002, "wall-p0-1"),
              "P0#1c: load blocking wall Embree scene");
        Check(!OW::InCandidateHitWindow(cand, targetEuler, targetEuler, eye, enemy.head_pos),
              "P0#1c: SelectedOnly + projectileRadius<0 still blocks when static Embree wall occludes");

        // Control: hitscan (projectileRadius == 0.0f) on open scene uses native hitbox capsule score.
        Check(OW::RayRuntime::EmbreeScene().LoadFromTriangles(openVerts, openIdx, 0x5003, "open-p0-1-ctrl"),
              "P0#1d: reload open Embree scene");
        cand.nativeHitWindow.projectileRadius = 0.0f;
        Check(OW::InCandidateHitWindow(cand, targetEuler, targetEuler, eye, enemy.head_pos),
              "P0#1d: hitscan (projectileRadius==0) allows on-capsule aim");
        Check(!OW::InCandidateHitWindow(cand, offEuler, targetEuler, eye, enemy.head_pos),
              "P0#1d: hitscan (projectileRadius==0) rejects off-capsule aim");
    }

    // =========================================================================
    // [2/8] P0 #2: ScopedTrackingConfig non-head bone priority & slotTargetRules isolation
    // =========================================================================
    std::cout << "[2/8] P0 #2: Skill tracking AimPriority vs HeadOnly & stale global distances...\n";
    {
        // Confirm pre-fix failure mode: HeadOnly + Chest mask builds an empty ladder.
        const auto brokenLadder = OW::TargetPipeline::BuildGuidanceBoneLadder(
            OW::AimPriority::HeadOnly,
            OW::HeroSkillDetail::TrackingBoneMaskForSelection(OW::Config::kAimBoneChest),
            10.0f, 0.0f, false);
        Check(brokenLadder.Empty(), "P0#2: baseline proves HeadOnly + Chest mask produces empty ladder");

        // Switch to Lite visibility so AcquireTargetSolution is purely deterministic without broker timing.
        UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::Lite));

        OW::Config::ScopedLocalConfigOverride outerCfg;
        OW::Config::aimPriority = static_cast<int>(OW::AimPriority::HeadOnly);
        OW::Config::aimHitAcceptance = static_cast<int>(OW::HitAcceptance::SelectedOnly);
        OW::Config::View_aimbotTeam() = 1;       // Stale ally-only global team
        OW::Config::View_aimbotMinDist() = 35.0f; // Stale range excluding 10m target
        OW::Config::View_aimbotMaxDist() = 45.0f;
        OW::Config::View_aimbotMaxHead() = 5.0f;
        OW::Config::View_aimbotPredictionMode() = 2;
        OW::Config::View_aimbotIgnoreInvisible() = true;

        OW::Config::SlotTargetRules sentinelRules{};
        sentinelRules.active = true;
        sentinelRules.aimPriority = static_cast<int>(OW::AimPriority::HeadOnly);
        sentinelRules.maxTargetSpeedMps = 1.5f;
        OW::Config::slotTargetRules = sentinelRules;

        const DWORD now = GetTickCount();
        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const OW::Vector3 lookAt(0.0f, 1.25f, 10.0f);
        const auto local = MakeLocalEntity(OW::eHero::HERO_ANA, OW::Vector3(0.0f, 0.0f, 0.0f), now, sceneGen, connEpoch);
        const auto enemy = MakeEnemyEntity(2002, OW::eHero::HERO_SOLDIER76, OW::Vector3(0.0f, 0.0f, 10.0f), true, now, sceneGen, connEpoch);
        PublishTestFrame(frameSeq++, eye, lookAt, local, {enemy}, connEpoch, sceneGen, regSnap);

        auto runSkillBoneCheck = [&](int aimBone, OW::AimPriority expectedPrio, int expectedBoneId, const char* tag) {
            ResetTargetState();
            const auto savedRules = OW::Config::slotTargetRules;
            {
                OW::Config::ScopedLocalConfigOverride skillScope;
                OW::Config::HeroPreset overlay = OW::Config::MakeHeroPresetFromCurrent();
                overlay.fov = 35.0f;
                overlay.fovMode = OW::Config::kFovModeFixed;
                overlay.dynamicFovPresetId = -1;
                overlay.targetTeam = 0;
                overlay.minDistance = 0.0f;
                overlay.maxDistance = 0.0f;
                overlay.maxHeadDistance = 0.0f;
                overlay.bone = aimBone;
                overlay.aimBoneMask = OW::HeroSkillDetail::TrackingBoneMaskForSelection(aimBone);
                overlay.aimPriority = static_cast<int>(expectedPrio);
                overlay.hitAcceptance = static_cast<int>(aimBone == OW::Config::kAimBoneClosest
                    ? OW::HitAcceptance::AnyValidHitbox
                    : OW::HitAcceptance::SelectedOnly);
                overlay.barrierPolicy = static_cast<int>(OW::BarrierPolicy::IgnoreBarrier);
                OW::Config::ApplyLocalHeroAimPreset(overlay);
                OW::Config::targetAimPlanEnabled = false;

                OW::Config::SlotTargetRules trackingRules{};
                trackingRules.active = true;
                trackingRules.allyBoneMask = overlay.aimBoneMask;
                trackingRules.aimPriority = overlay.aimPriority;
                trackingRules.hitAcceptance = overlay.hitAcceptance;
                trackingRules.barrierPolicy = overlay.barrierPolicy;
                OW::Config::slotTargetRules = trackingRules;

                OW::ScopedConsumptionFrame scope;
                OW::TargetPipeline::AcquisitionContext ctx{};
                ctx.useIntentEngine = false;
                const auto sol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
                Check(sol.valid && sol.tier == OW::VisibilityTier::Engageable,
                      std::string("P0#2 ") + tag + ": AcquireTargetSolution valid despite stale global HeadOnly/range/team");
                if (expectedBoneId >= 0) {
                    Check(sol.guidanceBoneId == expectedBoneId,
                          std::string("P0#2 ") + tag + ": guidanceBoneId matched expected bone (" +
                          std::to_string(sol.guidanceBoneId) + " vs " + std::to_string(expectedBoneId) + ")");
                }
                OW::Config::slotTargetRules = savedRules;
            }
            Check(OW::Config::slotTargetRules.active == sentinelRules.active &&
                  OW::Config::slotTargetRules.aimPriority == sentinelRules.aimPriority &&
                  std::fabs(OW::Config::slotTargetRules.maxTargetSpeedMps - sentinelRules.maxTargetSpeedMps) < 1e-4f,
                  std::string("P0#2 ") + tag + ": slotTargetRules restored cleanly after scope exit");
            Check(std::fabs(OW::Config::View_aimbotMinDist() - 35.0f) < 1e-4f &&
                  std::fabs(OW::Config::View_aimbotMaxDist() - 45.0f) < 1e-4f &&
                  OW::Config::View_aimbotTeam() == 1,
                  std::string("P0#2 ") + tag + ": outer local config views restored cleanly after scope exit");
        };

        runSkillBoneCheck(OW::Config::kAimBoneChest, OW::AimPriority::BodyCenter, OW::BONE_CHEST, "Chest");
        runSkillBoneCheck(OW::Config::kAimBoneNeck, OW::AimPriority::NeckSpread, OW::BONE_NECK, "Neck");
        runSkillBoneCheck(OW::Config::kAimBoneClosest, OW::AimPriority::NearestHitbox, OW::BONE_CHEST, "Closest");
        runSkillBoneCheck(OW::Config::kAimBoneHead, OW::AimPriority::HeadOnly, OW::BONE_HEAD, "Head");

        // Verify HeroSkills.cpp ScopedTrackingConfig wires TrackingAimPriorityForSelection + slotTargetRules save/restore.
        const std::string heroSkillsSrc = ReadTextFile(repoRoot / "src/Game/HeroSkills.cpp");
        Check(heroSkillsSrc.find("TrackingAimPriorityForSelection(params.bone)") != std::string::npos &&
              heroSkillsSrc.find("Config::slotTargetRules = trackingRules;") != std::string::npos &&
              heroSkillsSrc.find("Config::slotTargetRules = previousTargetRules;") != std::string::npos &&
              heroSkillsSrc.find("overlay.minDistance=0.0f;") != std::string::npos &&
              heroSkillsSrc.find("overlay.maxDistance=0.0f;") != std::string::npos,
              "P0#2: HeroSkills.cpp ScopedTrackingConfig sets AimPriority, clears stale distances, and restores slotTargetRules");
    }

    // =========================================================================
    // [3/8] P0 #3: RunConfiguredTriggerbots / ScopedHeroTriggerPresetOverride ordering
    // =========================================================================
    std::cout << "[3/8] P0 #3: Per-hero Triggerbot override ordering vs outer View_triggerbot()...\n";
    {
        OW::Config::HeroPreset enabledTrig{};
        enabledTrig.trigger.enabled = true;
        enabledTrig.trigger.boneMask = OW::kTriggerBoneHead;
        enabledTrig.trigger.ignoreInvisible = true;
        enabledTrig.hitbox = 100.0f;
        enabledTrig.targetTeam = 0;

        OW::Config::HeroPreset disabledTrig = enabledTrig;
        disabledTrig.trigger.enabled = false;

        OW::Config::SetHeroTriggerPreset(OW::eHero::HERO_WIDOWMAKER, 0, enabledTrig);
        OW::Config::SetHeroTriggerPreset(OW::eHero::HERO_ASHE, 0, disabledTrig);

        // Case 3a: Outer View_triggerbot() is FALSE, hero trigger preset is ENABLED -> fires inside scope.
        {
            OW::Config::ScopedLocalConfigOverride outer;
            OW::Config::View_triggerbot() = false;
            {
                OW::Config::ScopedLocalConfigOverride trigScope;
                OW::Config::HeroSlotPreset slot{};
                Check(OW::Config::TryGetHeroTriggerSlot(OW::eHero::HERO_WIDOWMAKER, 0, slot),
                      "P0#3a: Widowmaker trigger slot stored");
                OW::Config::ApplyLocalHeroTriggerPreset(slot.preset);
                Check(OW::Config::View_triggerbot() == true,
                      "P0#3a: ApplyLocalHeroTriggerPreset enables View_triggerbot() even when outer View_triggerbot()==false");
            }
            Check(OW::Config::View_triggerbot() == false,
                  "P0#3a: outer View_triggerbot()==false restored on scope exit");
        }

        // Case 3b: Outer View_triggerbot() is TRUE, hero trigger preset is DISABLED -> suppressed inside scope.
        {
            OW::Config::ScopedLocalConfigOverride outer;
            OW::Config::View_triggerbot() = true;
            {
                OW::Config::ScopedLocalConfigOverride trigScope;
                OW::Config::HeroSlotPreset slot{};
                Check(OW::Config::TryGetHeroTriggerSlot(OW::eHero::HERO_ASHE, 0, slot),
                      "P0#3b: Ashe trigger slot stored");
                OW::Config::ApplyLocalHeroTriggerPreset(slot.preset);
                Check(OW::Config::View_triggerbot() == false,
                      "P0#3b: ApplyLocalHeroTriggerPreset disables View_triggerbot() even when outer View_triggerbot()==true");
            }
            Check(OW::Config::View_triggerbot() == true,
                  "P0#3b: outer View_triggerbot()==true restored on scope exit");
        }

        // Verify BehaviorController.cpp RunConfiguredTriggerbots enters ScopedHeroTriggerPresetOverride BEFORE checking View_triggerbot().
        const std::string behaviorSrc = ReadTextFile(repoRoot / "src/Features/aim/BehaviorController.cpp");
        const size_t fnPos = behaviorSrc.find("void RunConfiguredTriggerbots()");
        Check(fnPos != std::string::npos, "P0#3: located RunConfiguredTriggerbots in BehaviorController.cpp");
        if (fnPos != std::string::npos) {
            const std::string body = behaviorSrc.substr(fnPos, 350);
            const size_t overridePos = body.find("ScopedHeroTriggerPresetOverride");
            const size_t checkPos = body.find("View_triggerbot()");
            const size_t runPos = body.find("RunTriggerbot()");
            Check(overridePos != std::string::npos && checkPos != std::string::npos && runPos != std::string::npos &&
                  overridePos < checkPos && checkPos < runPos,
                  "P0#3: RunConfiguredTriggerbots enters ScopedHeroTriggerPresetOverride BEFORE checking View_triggerbot()");
        }
    }

    // =========================================================================
    // [4/8] P0 #4 & P1 #5: AimPlan per-hero exception overrideLimits.fov & overrideAimPoint.boneMask
    // =========================================================================
    std::cout << "[4/8] P0 #4 & P1 #5: AimPlan exception overrideLimits.fov and overrideAimPoint.boneMask...\n";
    {
        // Unit check DeriveAimPriorityForBoneMaskOverride mapping.
        Check(OW::DeriveAimPriorityForBoneMaskOverride(OW::kSkeletonBoneHead) == OW::AimPriority::HeadOnly,
              "P1#5: DeriveAimPriority(Head) == HeadOnly");
        Check(OW::DeriveAimPriorityForBoneMaskOverride(OW::kSkeletonBoneNeck) == OW::AimPriority::NeckSpread,
              "P1#5: DeriveAimPriority(Neck) == NeckSpread");
        Check(OW::DeriveAimPriorityForBoneMaskOverride(OW::kSkeletonBoneNeck | OW::kSkeletonBoneChest) == OW::AimPriority::NeckSpread,
              "P1#5: DeriveAimPriority(Neck|Chest) == NeckSpread");
        Check(OW::DeriveAimPriorityForBoneMaskOverride(OW::kSkeletonBoneChest) == OW::AimPriority::BodyCenter,
              "P1#5: DeriveAimPriority(Chest) == BodyCenter");
        Check(OW::DeriveAimPriorityForBoneMaskOverride(OW::kSkeletonBoneChest | OW::kSkeletonBonePelvis) == OW::AimPriority::BodyCenter,
              "P1#5: DeriveAimPriority(Chest|Pelvis) == BodyCenter");
        Check(OW::DeriveAimPriorityForBoneMaskOverride(OW::kSkeletonBoneHead | OW::kSkeletonBoneChest) == OW::AimPriority::NearestHitbox,
              "P1#5: DeriveAimPriority(Head|Chest) == NearestHitbox");

        UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::Lite));

        // Register a tight Dynamic FOV preset (5 deg at all distances) before taking local config override.
        OW::Config::DynamicFovPreset tightDyn{};
        tightDyn.id = 77;
        tightDyn.name = "tight-5deg";
        tightDyn.smooth = false;
        tightDyn.worldDiameterM = 0.0f;
        tightDyn.pointCount = 2;
        tightDyn.points[0] = { 0.0f, 5.0f };
        tightDyn.points[1] = { 100.0f, 5.0f };
        {
            OW::Config::ScopedConfigEdit edit;
            OW::Config::View_dynamicFovPresets() = { tightDyn };
        }

        OW::Config::ScopedLocalConfigOverride cfg;

        // Slot: HeadOnly, Dynamic FOV = 5 deg, base FOV = 5 deg.
        // Exception group for Tracer: overrideLimits.fov = 30 deg, overrideAimPoint.boneMask = Chest.
        OW::Config::View_Fov() = 5.0f;
        OW::Config::View_aimbotFovMode() = OW::Config::kFovModeDynamicPreset;
        OW::Config::View_aimbotDynamicFovPresetId() = 77;
        OW::Config::View_aimbotMinDist() = 0.0f;
        OW::Config::View_aimbotMaxDist() = 100.0f;
        OW::Config::View_aimbotMaxHead() = 0.0f;
        OW::Config::View_aimbotTeam() = 0;
        OW::Config::View_aimbotIgnoreInvisible() = true;
        OW::Config::View_aimbotBoneMask() = OW::kSkeletonBoneHead;
        OW::Config::View_aimbotPredictionMode() = 2;
        OW::Config::View_hitbox() = 100.0f;
        OW::Config::aimPriority = static_cast<int>(OW::AimPriority::HeadOnly);
        OW::Config::aimHitAcceptance = static_cast<int>(OW::HitAcceptance::SelectedOnly);
        OW::Config::aimBarrierPolicy = static_cast<int>(OW::BarrierPolicy::IgnoreBarrier);

        OW::Config::SlotTargetRules slotRules{};
        slotRules.active = true;
        slotRules.aimPriority = static_cast<int>(OW::AimPriority::HeadOnly);
        slotRules.hitAcceptance = static_cast<int>(OW::HitAcceptance::SelectedOnly);
        slotRules.barrierPolicy = static_cast<int>(OW::BarrierPolicy::IgnoreBarrier);
        OW::Config::slotTargetRules = slotRules;

        OW::AimPlan::Plan plan{};
        OW::AimPlan::Group tracerGroup{};
        tracerGroup.id = 1;
        tracerGroup.name = "TracerWideChest";
        tracerGroup.heroes = { OW::eHero::HERO_TRACER };
        tracerGroup.overrideLimits = true;
        tracerGroup.limits.minDistance = 0.0f;
        tracerGroup.limits.maxDistance = 100.0f;
        tracerGroup.limits.fov = 30.0f;
        tracerGroup.overrideAimPoint = true;
        tracerGroup.point.boneMask = OW::kSkeletonBoneChest;
        tracerGroup.point.predictionMode = 2;
        plan.groups.push_back(tracerGroup);

        OW::Config::View_aimPlan() = plan;
        OW::Config::targetAimPlanEnabled = true;

        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const OW::Vector3 lookAt(0.0f, 1.65f, 10.0f);
        const DWORD now = GetTickCount();
        const auto local = MakeLocalEntity(OW::eHero::HERO_SOLDIER76, OW::Vector3(0.0f, 0.0f, 0.0f), now, sceneGen, connEpoch, 1);

        // 4a. Tracer at X=2.2, Z=10 (~12.4 deg off-axis: outside 5 deg slot FOV, inside 30 deg exception FOV).
        //     Must be acquired with Chest bone and effectiveFovDeg == 30.0 (not stale 5.0!).
        {
            ResetTargetState();
            const auto tracer = MakeEnemyEntity(2004, OW::eHero::HERO_TRACER, OW::Vector3(2.2f, 0.0f, 10.0f), true, now, sceneGen, connEpoch);
            PublishTestFrame(frameSeq++, eye, lookAt, local, {tracer}, connEpoch, sceneGen, regSnap);
            OW::ScopedConsumptionFrame scope;
            OW::TargetPipeline::AcquisitionContext ctx{};
            ctx.useIntentEngine = false;
            const auto sol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
            Check(sol.valid && sol.tier == OW::VisibilityTier::Engageable,
                  "P0#4 & P1#5a: Tracer exception at ~12.4 deg acquired despite 5 deg slot Dynamic FOV & HeadOnly slot");
            Check(sol.guidanceBoneId == OW::BONE_CHEST,
                  "P1#5a: Tracer exception aimed at Chest bone instead of empty ladder / Head (" +
                  std::to_string(sol.guidanceBoneId) + ")");
            Check(std::fabs(sol.effectiveFovDeg - 30.0f) < 0.1f && !sol.dynamicFov,
                  "P0#4a: Tracer exception effectiveFovDeg == 30.0 and dynamicFov == false (got " +
                  std::to_string(sol.effectiveFovDeg) + ")");
        }

        // 4b. Non-exception Soldier 76 at same ~12.4 deg off-axis must be rejected by 5 deg Dynamic FOV,
        //     and on-axis Soldier 76 must still aim at Head with Dynamic FOV active (no bleed from Tracer).
        {
            ResetTargetState();
            const auto soldierFarAngle = MakeEnemyEntity(2005, OW::eHero::HERO_SOLDIER76, OW::Vector3(2.2f, 0.0f, 10.0f), true, now, sceneGen, connEpoch);
            PublishTestFrame(frameSeq++, eye, lookAt, local, {soldierFarAngle}, connEpoch, sceneGen, regSnap);
            OW::ScopedConsumptionFrame scope;
            OW::TargetPipeline::AcquisitionContext ctx{};
            ctx.useIntentEngine = false;
            const auto sol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
            Check(!sol.valid, "P0#4b: non-exception hero at ~12.4 deg rejected by 5 deg slot FOV");
        }
        {
            ResetTargetState();
            const auto soldierCenter = MakeEnemyEntity(2006, OW::eHero::HERO_SOLDIER76, OW::Vector3(0.0f, 0.0f, 10.0f), true, now, sceneGen, connEpoch);
            PublishTestFrame(frameSeq++, eye, lookAt, local, {soldierCenter}, connEpoch, sceneGen, regSnap);
            OW::ScopedConsumptionFrame scope;
            OW::TargetPipeline::AcquisitionContext ctx{};
            ctx.useIntentEngine = false;
            const auto sol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
            Check(sol.valid && sol.guidanceBoneId == OW::BONE_HEAD && sol.dynamicFov &&
                  std::fabs(sol.effectiveFovDeg - 5.0f) < 0.1f,
                  "P0#4b & P1#5b: non-exception hero retains HeadOnly & Dynamic FOV (5 deg) with zero leak");
        }

        // 4c. BodyCenter slot with Head exception for Widowmaker -> must aim at Head!
        {
            ResetTargetState();
            OW::Config::View_Fov() = 30.0f;
            OW::Config::View_aimbotFovMode() = OW::Config::kFovModeFixed;
            OW::Config::View_aimbotBoneMask() = OW::kSkeletonBoneChest;
            OW::Config::aimPriority = static_cast<int>(OW::AimPriority::BodyCenter);
            OW::Config::slotTargetRules.aimPriority = static_cast<int>(OW::AimPriority::BodyCenter);

            OW::AimPlan::Plan bodyPlan{};
            OW::AimPlan::Group widowGroup{};
            widowGroup.id = 2;
            widowGroup.name = "WidowHead";
            widowGroup.heroes = { OW::eHero::HERO_WIDOWMAKER };
            widowGroup.overrideAimPoint = true;
            widowGroup.point.boneMask = OW::kSkeletonBoneHead;
            widowGroup.point.predictionMode = 2;
            bodyPlan.groups.push_back(widowGroup);
            OW::Config::View_aimPlan() = bodyPlan;
            OW::Config::targetAimPlanEnabled = true;

            const auto widow = MakeEnemyEntity(2007, OW::eHero::HERO_WIDOWMAKER, OW::Vector3(0.0f, 0.0f, 10.0f), true, now, sceneGen, connEpoch);
            PublishTestFrame(frameSeq++, eye, lookAt, local, {widow}, connEpoch, sceneGen, regSnap);
            OW::ScopedConsumptionFrame scope;
            OW::TargetPipeline::AcquisitionContext ctx{};
            ctx.useIntentEngine = false;
            const auto sol = OW::AcquireTargetSolution(scope.Get(), false, true, 0, &ctx);
            Check(sol.valid && sol.guidanceBoneId == OW::BONE_HEAD,
                  "P1#5c: BodyCenter slot + Widowmaker Head exception aims at Head (" +
                  std::to_string(sol.guidanceBoneId) + ")");
            Check(OW::Config::slotTargetRules.aimPriority == static_cast<int>(OW::AimPriority::BodyCenter),
                  "P1#5c: AimCandidateConfig destructor restored slotTargetRules.aimPriority to BodyCenter");
        }

        OW::Config::targetAimPlanEnabled = false;
        OW::Config::slotTargetRules.active = false;
    }

    // =========================================================================
    // [5/8] P1 #6: Triggerbot isolation from outer Aim slot Flick2nd & min/max distance
    // =========================================================================
    std::cout << "[5/8] P1 #6: Triggerbot isolation (AimBehavior / Flick2nd / MinDist / MaxDist)...\n";
    {
        UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::Lite));
        OW::Config::ScopedLocalConfigOverride outerAim;

        // Pollute outer Aim slot with Flick2nd + trigger gate + 40..50m range.
        OW::Config::View_aimBehavior() = OW::Config::kAimBehaviorFlick2nd;
        OW::Config::View_aimbotFlick2ndTriggerGate() = true;
        OW::Config::View_aimbotMinDist() = 40.0f;
        OW::Config::View_aimbotMaxDist() = 50.0f;
        OW::Config::View_aimbotPredictionMode() = 1;

        const DWORD now = GetTickCount();
        const OW::Vector3 eye(0.0f, 1.65f, 0.0f);
        const OW::Vector3 lookAt(0.0f, 1.65f, 10.0f);
        const auto local = MakeLocalEntity(OW::eHero::HERO_CASSIDY, OW::Vector3(0.0f, 0.0f, 0.0f), now, sceneGen, connEpoch, 2);
        const auto enemy = MakeEnemyEntity(2008, OW::eHero::HERO_SOLDIER76, OW::Vector3(0.0f, 0.0f, 10.0f), true, now, sceneGen, connEpoch, 0.25f);
        PublishTestFrame(frameSeq++, eye, lookAt, local, {enemy}, connEpoch, sceneGen, regSnap);

        {
            OW::Config::ScopedLocalConfigOverride trigScope;
            OW::Config::HeroPreset trigPreset{};
            trigPreset.trigger.enabled = true;
            trigPreset.trigger.boneMask = OW::kTriggerBoneHead;
            trigPreset.trigger.ignoreInvisible = true;
            trigPreset.hitbox = 100.0f;
            trigPreset.targetTeam = 0;
            OW::Config::ApplyLocalHeroTriggerPreset(trigPreset);

            Check(OW::Config::View_aimBehavior() == OW::Config::kAimBehaviorTracking,
                  "P1#6: ApplyLocalHeroTriggerPreset resets View_aimBehavior() to Tracking");
            Check(!OW::Config::View_aimbotFlick2ndTriggerGate(),
                  "P1#6: ApplyLocalHeroTriggerPreset clears View_aimbotFlick2ndTriggerGate()");
            Check(OW::Config::View_aimbotMinDist() == 0.0f && OW::Config::View_aimbotMaxDist() == 0.0f,
                  "P1#6: ApplyLocalHeroTriggerPreset resets View_aimbotMinDist/MaxDist to 0.0f (unbounded)");
            Check(OW::Config::View_aimbotPredictionMode() == 0,
                  "P1#6: ApplyLocalHeroTriggerPreset resets View_aimbotPredictionMode() to 0");

            OW::ScopedConsumptionFrame scope;
            const auto trig = OW::AcquireTriggerTarget(scope.Get(), OW::kTriggerBoneHead, false, true, false);
            Check(trig.valid && trig.tier == OW::VisibilityTier::Engageable,
                  "P1#6: AcquireTriggerTarget acquires 10m target despite outer Aim slot 40..50m range");
        }

        // Verify outer Aim slot state was restored cleanly.
        Check(OW::Config::View_aimBehavior() == OW::Config::kAimBehaviorFlick2nd &&
              OW::Config::View_aimbotFlick2ndTriggerGate() &&
              std::fabs(OW::Config::View_aimbotMinDist() - 40.0f) < 1e-4f &&
              std::fabs(OW::Config::View_aimbotMaxDist() - 50.0f) < 1e-4f,
              "P1#6: outer Aim slot Flick2nd & distance range restored on trigger scope exit");
    }

    // =========================================================================
    // [6/8] P1 #7: ResolveAllowedBoneMaskForCandidate / multi-slot AimPriority alignment
    // =========================================================================
    std::cout << "[6/8] P1 #7: Phase 1 AimPriority bone ladder & multi-slot alignment...\n";
    {
        // HeadOnly beyond maxHeadDistance -> empty ladder (no silent fallback to Chest).
        const auto headBeyond = OW::TargetPipeline::BuildGuidanceBoneLadder(
            OW::AimPriority::HeadOnly, OW::kSkeletonBoneHead | OW::kSkeletonBoneChest, 30.0f, 15.0f, false);
        Check(headBeyond.Empty(), "P1#7a: HeadOnly beyond maxHeadDistance returns empty ladder");

        // HeadThenBody beyond maxHeadDistance -> strips Head, keeps Neck/Chest/Pelvis core.
        const auto htbBeyond = OW::TargetPipeline::BuildGuidanceBoneLadder(
            OW::AimPriority::HeadThenBody, OW::kSkeletonBoneHead | OW::kSkeletonBoneChest, 30.0f, 15.0f, false);
        Check(!htbBeyond.Empty() && (LadderMask(htbBeyond) & OW::kSkeletonBoneHead) == 0 &&
              (LadderMask(htbBeyond) & OW::kSkeletonBoneChest) != 0,
              "P1#7b: HeadThenBody beyond maxHeadDistance falls back to torso without Head");

        // HeadThenBody limb execute only appends limbs when allowLimbExecute == true.
        const OW::SkeletonBoneMask fullMask = OW::kSkeletonBoneHead | OW::kSkeletonBoneChest | OW::kSkeletonBoneHands;
        const auto htbNoExec = OW::TargetPipeline::BuildGuidanceBoneLadder(
            OW::AimPriority::HeadThenBody, fullMask, 10.0f, 0.0f, false);
        const auto htbExec = OW::TargetPipeline::BuildGuidanceBoneLadder(
            OW::AimPriority::HeadThenBody, fullMask, 10.0f, 0.0f, true);
        Check((LadderMask(htbNoExec) & OW::kSkeletonBoneHands) == 0 &&
              (LadderMask(htbExec) & OW::kSkeletonBoneHands) != 0,
              "P1#7c: HeadThenBody gates limb bones on low-HP execute flag");

        // BodyCenter always keeps Chest & Pelvis even with Head-only legacy mask.
        const auto bodyLadder = OW::TargetPipeline::BuildGuidanceBoneLadder(
            OW::AimPriority::BodyCenter, OW::kSkeletonBoneHead, 30.0f, 10.0f, false);
        Check((LadderMask(bodyLadder) & OW::kSkeletonBoneChest) != 0 &&
              (LadderMask(bodyLadder) & OW::kSkeletonBonePelvis) != 0 &&
              (LadderMask(bodyLadder) & OW::kSkeletonBoneHead) == 0,
              "P1#7d: BodyCenter always targets Chest|Pelvis regardless of Head-only mask or maxHeadDistance");

        // Verify BehaviorController.cpp ResolveAllowedBoneMaskForCandidate uses BuildGuidanceBoneLadder instead of legacy boneSelectionMode == 0.
        const std::string behaviorSrc = ReadTextFile(repoRoot / "src/Features/aim/BehaviorController.cpp");
        const size_t fnPos = behaviorSrc.find("ResolveAllowedBoneMaskForCandidate(");
        Check(fnPos != std::string::npos, "P1#7e: located ResolveAllowedBoneMaskForCandidate");
        if (fnPos != std::string::npos) {
            const std::string body = behaviorSrc.substr(fnPos, 1400);
            Check(body.find("BuildGuidanceBoneLadder") != std::string::npos &&
                  body.find("boneSelectionMode == 0") == std::string::npos,
                  "P1#7e: ResolveAllowedBoneMaskForCandidate uses Phase 1 BuildGuidanceBoneLadder without legacy boneSelectionMode==0");
        }
    }

    // =========================================================================
    // [7/8] P1 #9: Profile reset clears [Humanizer], [Tactical], and [Extrapolation]
    // =========================================================================
    std::cout << "[7/8] P1 #9: Profile switch reset for [Humanizer], [Tactical], [Extrapolation]...\n";
    {
        const std::string profA = (tempDir / "p1_9_profile_a.ini").string();
        const std::string profB = (tempDir / "p1_9_profile_b_legacy.ini").string();

        const OW::Config::TacticalPolicyConfig defaultTac{};
        const OW::Config::ExtrapolationSettings defaultExt{};

        OW::Config::TacticalPolicyConfig customTac = defaultTac;
        customTac.tacticalEnabled = true;
        customTac.tacticalInitiationTakeover = true;
        customTac.tacticalEmbreePeekHold = false;
        customTac.tacticalAirborneHoldProb = 0.85f;
        customTac.tacticalPostKillInertia = false;
        customTac.tacticalReactionStdMeanMs = 195.0f;
        customTac.staticMinSpeedDegPerSec = 42.0f;
        customTac.staticMicroAdjustHandsOff = false;

        OW::Config::ExtrapolationSettings customExt = defaultExt;
        customExt.enabled = false;
        customExt.mode = OW::Config::kExtrapolationModeSampleAgeOnly;
        customExt.pipelineLatencyMs = 22.0f;
        customExt.maxHorizonMs = 70.0f;
        customExt.maxDisplacementM = 1.25f;
        customExt.accelWeight = 0.85f;
        customExt.ballisticGravity = false;
        customExt.embreeWorldClip = false;
        customExt.visualDebugOverlay = true;

        {
            std::lock_guard<std::mutex> lock(OW::Config::mutex);
            OW::Config::SetHumanizerMotionMode(OW::Config::kHumanizerMotionAbCurvesStatic);
            OW::Config::humanizerCommitmentMs = 32u;
            OW::Config::humanizerUseGlobalRenderer = false;
            OW::Config::humanizerTextureProfile = "custom_profile_a";
            OW::Config::humanizerProfilesDir = "custom_profiles_dir";
            OW::Config::humanizerDllPathOverride = "C:/custom/abcurves.dll";
            OW::Config::humanizerRngSeed = 99991ULL;
            OW::Config::ApplyTacticalPolicyConfig(customTac);
            OW::Config::ApplyExtrapolationSettings(customExt);
        }
        Check(OW::Config::SaveAllConfig(profA), "P1#9: SaveAllConfig(profA) succeeds");

        // Create a minimal legacy profile B without [Humanizer], [Tactical], or [Extrapolation].
        {
            std::ofstream out(profB, std::ios::binary | std::ios::trunc);
            out << "[Aimbot]\n";
            out << "fov=12.5\n";
        }

        Check(OW::Config::LoadConfig(profB) == OW::Config::ConfigLoadResult::Loaded,
              "P1#9: LoadConfig(profB legacy) succeeds");
        {
            OW::Config::ScopedConfigRead readScope;
            Check(OW::Config::humanizerMotionMode == OW::Config::kHumanizerMotionOff &&
                  OW::Config::humanizerCommitmentMs == 16u &&
                  OW::Config::humanizerUseGlobalRenderer == true &&
                  OW::Config::humanizerTextureProfile == "default" &&
                  OW::Config::humanizerProfilesDir == "profiles" &&
                  OW::Config::humanizerDllPathOverride.empty() &&
                  OW::Config::humanizerRngSeed == 7u,
                  "P1#9: [Humanizer] fields reset cleanly to defaults on legacy profile load");
            Check(OW::Config::ReadTacticalPolicyConfig() == defaultTac,
                  "P1#9: [Tactical] fields reset cleanly to defaults on legacy profile load");
            Check(OW::Config::ReadExtrapolationSettings() == defaultExt,
                  "P1#9: [Extrapolation] fields reset cleanly to defaults on legacy profile load");
        }

        // Reload Profile A to verify Schema v2 global INI settings round-trip accurately
        // (per-preset motion mode & tactical thresholds live strictly in BehaviorPreset JSON).
        Check(OW::Config::LoadConfig(profA) == OW::Config::ConfigLoadResult::Loaded,
              "P1#9: reload profA succeeds");
        {
            OW::Config::ScopedConfigRead readScope;
            Check(OW::Config::humanizerTextureProfile == "custom_profile_a" &&
                  OW::Config::humanizerProfilesDir == "custom_profiles_dir" &&
                  OW::Config::humanizerDllPathOverride == "C:/custom/abcurves.dll" &&
                  OW::Config::humanizerRngSeed == 99991ULL,
                  "P1#9: profA [Humanizer] global engine/profile settings round-trip cleanly");
            const auto reloadedTac = OW::Config::ReadTacticalPolicyConfig();
            Check(reloadedTac.tacticalEnabled == customTac.tacticalEnabled &&
                  reloadedTac.tacticalTelemetryGuard == customTac.tacticalTelemetryGuard,
                  "P1#9: profA [Tactical] global master switches round-trip cleanly");
            Check(OW::Config::ReadExtrapolationSettings() == customExt,
                  "P1#9: profA [Extrapolation] custom values round-trip cleanly");
        }
        (void)OW::Config::FlushAndShutdownAsyncPersistence(profA, 95000);
    }

    // =========================================================================
    // [8/8] P1 #10: BattleTag cold-handoff merge & Name+BattleTag nameType trigger
    // =========================================================================
    std::cout << "[8/8] P1 #10: BattleTag cold-handoff merge & Name+BattleTag nameType...\n";
    {
        auto evalBattleTagEnabled = []() -> bool {
            if (OW::Config::drawbattletag) return true;
            if (!OW::Config::name) return false;
            const auto settings = V2::HeroSettings::Snapshot();
            return settings && (settings->display.nameType == 1 || settings->display.nameType == 2);
        };

        auto disp = V2::HeroSettings::Snapshot()->display;
        const auto savedDisp = disp;
        const bool savedDrawBt = OW::Config::drawbattletag;
        const bool savedName = OW::Config::name;

        OW::Config::drawbattletag = false;
        OW::Config::name = false;
        disp.nameType = 0;
        V2::HeroSettings::SetDisplay(disp);
        Check(!evalBattleTagEnabled(), "P1#10a: drawbattletag=false, name=false, nameType=0 -> disabled");

        OW::Config::name = true;
        disp.nameType = 0;  // Hero only
        V2::HeroSettings::SetDisplay(disp);
        Check(!evalBattleTagEnabled(), "P1#10b: drawbattletag=false, name=true, nameType=0 (Hero) -> disabled");

        disp.nameType = 1;  // BattleTag
        V2::HeroSettings::SetDisplay(disp);
        Check(evalBattleTagEnabled(), "P1#10c: drawbattletag=false, name=true, nameType=1 (BattleTag) -> enabled");

        disp.nameType = 2;  // Hero + BattleTag
        V2::HeroSettings::SetDisplay(disp);
        Check(evalBattleTagEnabled(), "P1#10d: drawbattletag=false, name=true, nameType=2 (Hero+BattleTag) -> enabled");

        OW::Config::drawbattletag = true;
        OW::Config::name = false;
        disp.nameType = 0;
        V2::HeroSettings::SetDisplay(disp);
        Check(evalBattleTagEnabled(), "P1#10e: drawbattletag=true -> enabled regardless of name/nameType");

        V2::HeroSettings::SetDisplay(savedDisp);
        OW::Config::drawbattletag = savedDrawBt;
        OW::Config::name = savedName;

        // Verify EntityReader.cpp wires BattleTagRuntimeEnabled(), mergeColdHandoffMetadata -> entry.entity.battletag,
        // and publishHotActors() hot BattleTag sync.
        const std::string entityReaderSrc = ReadTextFile(repoRoot / "src/Game/entities/EntityReader.cpp");
        Check(entityReaderSrc.find("bool BattleTagRuntimeEnabled()") != std::string::npos &&
              entityReaderSrc.find("settings->display.nameType == 1 || settings->display.nameType == 2") != std::string::npos &&
              entityReaderSrc.find("if (BattleTagRuntimeEnabled())") != std::string::npos,
              "P1#10f: EntityReader.cpp defines and uses BattleTagRuntimeEnabled() for drawbattletag & Name+nameType 1/2");
        Check(entityReaderSrc.find("entry.entity.participant_key = delta->participantKey;") != std::string::npos &&
              entityReaderSrc.find("if (!isLocalEntry && wantBattleTag)") != std::string::npos &&
              entityReaderSrc.find("entry.entity.battletag = entry.participantLabel;") != std::string::npos &&
              entityReaderSrc.find("if (next.battletag != entry.participantLabel)") != std::string::npos,
              "P1#10g: EntityReader.cpp merges cold participantLabel into entry.entity.battletag and syncs hot publish");
    }

    // =========================================================================
    // [9/9] Wave 1C: Zarya propel-jump RefreshAnyInputSequenceActive cleanup (no permanent Aim/Trigger lock)
    // =========================================================================
    std::cout << "[9/9] Wave 1C: Zarya propel-jump RefreshAnyInputSequenceActive cleanup...\n";
    {
        const std::string heroSkillsSrc = ReadTextFile(repoRoot / "src/Game/HeroSkills.cpp");
        const size_t refreshPos = heroSkillsSrc.rfind("void RefreshAnyInputSequenceActive()");
        const size_t cancelVpPos = heroSkillsSrc.find("void CancelViewpoint(");
        const size_t completedPos = heroSkillsSrc.find("runtime.phase = ViewpointPhase::Completed;");
        Check(refreshPos != std::string::npos && cancelVpPos != std::string::npos && completedPos != std::string::npos,
              "ZaryaPropelJump: located RefreshAnyInputSequenceActive, CancelViewpoint, and Completed transition");
        if (refreshPos != std::string::npos) {
            const std::string refreshBody = heroSkillsSrc.substr(refreshPos, 1800);
            Check(refreshBody.find("for (const auto& item : g_viewpoints)") != std::string::npos &&
                  refreshBody.find("ViewpointPhase::PitchDown") != std::string::npos &&
                  refreshBody.find("ViewpointPhase::PitchUp") != std::string::npos &&
                  refreshBody.find("runtime.secondaryDown || runtime.jumpDown") != std::string::npos &&
                  refreshBody.find("g_anyInputSequenceActive.store(active, std::memory_order_release);") != std::string::npos,
                  "ZaryaPropelJump: RefreshAnyInputSequenceActive scans g_viewpoints and clears g_anyInputSequenceActive");
        }
        if (cancelVpPos != std::string::npos) {
            const std::string cancelBody = heroSkillsSrc.substr(cancelVpPos, 450);
            Check(cancelBody.find("runtime.phase = ViewpointPhase::Cancelled;") != std::string::npos &&
                  cancelBody.find("RefreshAnyInputSequenceActive();") != std::string::npos,
                  "ZaryaPropelJump: CancelViewpoint calls RefreshAnyInputSequenceActive()");
        }
        if (completedPos != std::string::npos) {
            const std::string completedWindow = heroSkillsSrc.substr(completedPos, 200);
            Check(completedWindow.find("RefreshAnyInputSequenceActive();") != std::string::npos,
                  "ZaryaPropelJump: RunViewpointController calls RefreshAnyInputSequenceActive() on Completed");
        }
        // Verify HeroSkillDetail::SequenceClaimsExecution yields cleanly when active=false and held=false.
        Check(!OW::HeroSkillDetail::SequenceClaimsExecution(false, false, OW::ExecutionSource::GlobalAim) &&
              !OW::HeroSkillDetail::SequenceClaimsExecution(false, false, OW::ExecutionSource::Trigger) &&
              OW::HeroSkillDetail::SequenceClaimsExecution(true, false, OW::ExecutionSource::GlobalAim) &&
              OW::HeroSkillDetail::SequenceClaimsExecution(true, false, OW::ExecutionSource::Trigger),
              "ZaryaPropelJump: SequenceClaimsExecution blocks only while active and unblocks once cleared");
    }

    // =========================================================================
    // [10/10] Wave 2: Tracer blink-turn, Ana grenade, Hanzo lunge removal, Reaper reload-cancel, RMB guards
    // =========================================================================
    std::cout << "[10/10] Wave 2: Tracer blink-turn, skill registry, JSON round-trip, RMB guards & Reaper reload-cancel...\n";
    {
        auto findSkill = [](uint64_t heroId, const char* skillId) -> const OW::HeroSkillDefinition* {
            for (const auto& def : OW::AllHeroSkillDefinitions()) {
                if (def.heroId == heroId && def.skillId && std::string(def.skillId) == skillId)
                    return &def;
            }
            return nullptr;
        };

        // 10a. Tracer blink-turn registration & default values
        const auto* blinkDef = findSkill(static_cast<uint64_t>(OW::eHero::HERO_TRACER), "blink-turn");
        Check(blinkDef != nullptr &&
              blinkDef->automation == OW::SkillAutomation::TracerBlinkTurn &&
              !blinkDef->defaultSettings.enabled &&
              blinkDef->defaultSettings.key == static_cast<int>(OW::HeroSkillHotkey::RightMouse) &&
              blinkDef->defaultSettings.blinkTurnMode == OW::Config::kBlinkTurnTargetReacquire &&
              blinkDef->defaultSettings.blinkTurnDelayMs == 90 &&
              blinkDef->defaultSettings.blinkTurnWindowMs == 240 &&
              blinkDef->defaultSettings.blinkTurnInstantSnap,
              "Wave2.TracerBlinkTurnRegisteredWithSafeDefaults");

        // 10b. Ana biotic-grenade wired as real TrajectoryAction; Hanzo lunge removed; Reaper reload-cancel registered
        const auto* anaGrenade = findSkill(static_cast<uint64_t>(OW::eHero::HERO_ANA), "biotic-grenade");
        Check(anaGrenade != nullptr &&
              (anaGrenade->controls & OW::HeroSkillControls::TrajectoryAction) != 0 &&
              (anaGrenade->controls & OW::HeroSkillControls::TrackingOverlay) != 0 &&
              std::fabs(anaGrenade->defaultSettings.distance - 35.0f) < 1e-3f &&
              std::fabs(anaGrenade->defaultSettings.cooldown - 12.0f) < 1e-3f &&
              anaGrenade->defaultSettings.projectileGravity &&
              std::fabs(anaGrenade->defaultSettings.projectileSpeed - 30.0f) < 1e-3f,
              "Wave2.AnaBioticGrenadeRegisteredAsTrajectoryAction");

        const auto* hanzoLunge = findSkill(static_cast<uint64_t>(OW::eHero::HERO_HANZO), "lunge");
        Check(hanzoLunge == nullptr, "Wave2.HanzoInertLungeRemoved");

        const auto* reaperCancel = findSkill(static_cast<uint64_t>(OW::eHero::HERO_REAPER), "reload-cancel");
        Check(reaperCancel != nullptr &&
              !reaperCancel->defaultSettings.enabled &&
              reaperCancel->inputAction == OW::HeroSkillInputAction::QuickMelee &&
              (reaperCancel->controls & OW::HeroSkillControls::Enabled) != 0,
              "Wave2.ReaperReloadCancelRegistered");

        // 10c. Tracer blinkTurn* clamping bounds & config.heroes.json persistence round-trip
        {
            const uint64_t tracerId = static_cast<uint64_t>(OW::eHero::HERO_TRACER);
            const auto blinkDefaults = blinkDef ? blinkDef->defaultSettings : OW::Config::HeroSkillSettings{};
            OW::Config::HeroSkillSettings dirty = blinkDefaults;
            dirty.enabled = true;
            dirty.blinkTurnMode = 99;        // invalid -> resets safely to kBlinkTurnTargetReacquire (0)
            dirty.blinkTurnDelayMs = 999;    // clamps to 250
            dirty.blinkTurnWindowMs = 15;    // clamps to 60
            dirty.blinkTurnInstantSnap = false;
            OW::Config::SetHeroSkillSettings(tracerId, "blink-turn", dirty);
            const auto clamped = OW::Config::GetHeroSkillSettings(tracerId, "blink-turn", dirty);
            Check(clamped.blinkTurnMode == OW::Config::kBlinkTurnTargetReacquire &&
                  clamped.blinkTurnDelayMs == 250 &&
                  clamped.blinkTurnWindowMs == 60 &&
                  !clamped.blinkTurnInstantSnap,
                  "Wave2.TracerBlinkTurnValidationBoundsClamped");

            std::error_code ec;
            const auto tempDir = std::filesystem::temp_directory_path(ec) /
                ("undma_v3_wave2_blink_roundtrip_" + std::to_string(GetCurrentProcessId()));
            std::filesystem::remove_all(tempDir, ec);
            std::filesystem::create_directories(tempDir, ec);
            const std::string iniPath = (tempDir / "config.ini").string();

            OW::Config::HeroSkillSettings custom = clamped;
            custom.blinkTurnMode = OW::Config::kBlinkTurnFixed180;
            custom.blinkTurnDelayMs = 135;
            custom.blinkTurnWindowMs = 310;
            custom.blinkTurnInstantSnap = false;
            OW::Config::SetHeroSkillSettings(tracerId, "blink-turn", custom);
            Check(OW::Config::SaveAllConfig(iniPath), "Wave2.SaveAllConfigWithBlinkTurn");

            // Clobber in-memory settings back to defaults before reloading from disk.
            OW::Config::SetHeroSkillSettings(tracerId, "blink-turn", blinkDefaults);
            Check(OW::Config::LoadConfig(iniPath) == OW::Config::ConfigLoadResult::Loaded,
                  "Wave2.LoadConfigWithBlinkTurn");
            const auto reloaded = OW::Config::GetHeroSkillSettings(tracerId, "blink-turn", blinkDefaults);
            Check(reloaded.enabled &&
                  reloaded.blinkTurnMode == OW::Config::kBlinkTurnFixed180 &&
                  reloaded.blinkTurnDelayMs == 135 &&
                  reloaded.blinkTurnWindowMs == 310 &&
                  !reloaded.blinkTurnInstantSnap,
                  "Wave2.TracerBlinkTurnJsonRoundTripExact");

            OW::Config::SetHeroSkillSettings(tracerId, "blink-turn", blinkDefaults);
            (void)OW::Config::FlushAndShutdownAsyncPersistence(iniPath, 96000);
            std::filesystem::remove_all(tempDir, ec);
        }

        // 10d. Tracer blink-turn RMB safety (NEVER masks 0x02), RMB conflict guards, and ReaperReloadCancel wiring
        const std::string autoInl = ReadTextFile(repoRoot / "src/Game/HeroSkillAutomation.inl");
        const size_t blinkFnPos = autoInl.find("void EvaluateTracerBlinkTurn(");
        Check(blinkFnPos != std::string::npos, "Wave2.LocatedEvaluateTracerBlinkTurn");
        if (blinkFnPos != std::string::npos) {
            const std::string blinkBody = autoInl.substr(blinkFnPos);
            Check(blinkBody.find("AcquirePhysicalMouseMaskLease") == std::string::npos &&
                  blinkBody.find("SampleActivationKeyPhysicalPreferred(settings.key)") != std::string::npos &&
                  blinkBody.find("g_blinkTurnOwnsAim.store(true") != std::string::npos &&
                  blinkBody.find("SyncSkillGlobalAimPreemptLease(true)") != std::string::npos,
                  "Wave2.TracerBlinkTurnNeverMasksRmbAndUsesPassiveSampling");
        }

        const std::string heroSkillsSrc = ReadTextFile(repoRoot / "src/Game/HeroSkills.cpp");
        Check(heroSkillsSrc.find("PhysicalMouseButtonMaskForVk(") != std::string::npos &&
              heroSkillsSrc.find("SampleActivationKeyPhysicalPreferred(") != std::string::npos &&
              heroSkillsSrc.find("doomfist.punch blocked reason=activation_key_conflicts_with_secondary_charge") != std::string::npos &&
              heroSkillsSrc.find("ViewpointPhase::Cancelled") != std::string::npos,
              "Wave2.RmbConflictGuardsAndPhysicalSamplingPresent");

        const std::string behaviorSrc = ReadTextFile(repoRoot / "src/Features/aim/BehaviorController.cpp");
        Check(behaviorSrc.find("StepReaperReloadCancelForTick") != std::string::npos &&
              behaviorSrc.find("\"reload-cancel\"") != std::string::npos &&
              behaviorSrc.find("PauseAimForSequencePreempt") != std::string::npos &&
              behaviorSrc.find("IsPacerSoftMuted()") != std::string::npos,
              "Wave2.ReaperReloadCancelAndHeroSkillLmbHandoffWired");
    }

    if (g_failures == 0) {
        std::cout << "PASS V3P0P1RegressionSelfTest (" << g_checks << "/" << g_checks << " checks passed)\n";
        return EXIT_SUCCESS;
    }
    std::cerr << "FAIL V3P0P1RegressionSelfTest (" << g_failures << " failures out of " << g_checks << " checks)\n";
    return EXIT_FAILURE;
}
