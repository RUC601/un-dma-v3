#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <WinSock2.h>
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "Features/aim/BehaviorBoneResolver.hpp"
#include "Features/aim/UnifiedAimExecutor.hpp"
#include "Features/aim/tactical/KinematicTailController.hpp"
#include "Features/aim/tactical/PureTriggerController.hpp"
#include "Features/ghost/GhostController.hpp"
#include "Features/humanizer/AbCurvesFullBackend.hpp"
#include "Game/BehaviorPreset.hpp"
#include "Game/HeroGeometrySpec.hpp"
#include "Game/IntentEngine.hpp"
#include "Game/TargetPipeline.hpp"
#include "output/Quantization.hpp"
#include "output/devices/ferrum/Protocol.hpp"
#include "output/devices/ferrum/Session.hpp"

Memory::~Memory() {}
bool Memory::Read(uint64_t, void*, size_t) const { return false; }

class Transport1kHzSelfTestAccess {
public:
    static void FeedFerrumAxes(V2::Output::FerrumSession& session, std::string_view line) {
        session.OnAxesLine(line);
    }
};

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[RemakeInvariantsPropertySelfTest] FAIL line " << line << ": " << expr << '\n';
        ++g_failures;
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

constexpr float kPi = 3.14159265358979323846f;
constexpr float kRadToDeg = 180.0f / kPi;

float RandomAdversarialFloat(std::mt19937_64& rng, float lo, float hi) {
    std::uniform_int_distribution<int> kind(0, 19);
    const int k = kind(rng);
    if (k == 0) return std::numeric_limits<float>::quiet_NaN();
    if (k == 1) return std::numeric_limits<float>::infinity();
    if (k == 2) return -std::numeric_limits<float>::infinity();
    if (k == 3) return 1e30f;
    if (k == 4) return -1e30f;
    if (k == 5) return 0.0f;
    if (k == 6) return -0.0f;
    std::uniform_real_distribution<float> dist(lo, hi);
    return dist(rng);
}

// ============================================================================
// Property 1 (I19): BehaviorPreset normalization idempotence, finite bounds,
// and hard mutual exclusion between Rule Kernels (0..3) and ABCurves (4..5).
// ============================================================================
void Prop_BehaviorPreset_NormalizationIdempotence_And_KernelMutualExclusion() {
    using namespace OW::Remake;

    const auto builtIns = MakeBuiltInBehaviorPresets();
    CHECK(builtIns.size() == static_cast<size_t>(kBuiltInPresetCount));
    for (const auto& preset : builtIns) {
        BehaviorPreset copy = preset;
        NormalizeBehaviorPreset(copy);
        CHECK(copy == preset);
        if (IsRulePlanner(copy.planner)) {
            CHECK(copy.motionParams.method == RulePlannerIndex(copy.planner));
        }
        CHECK(IsRulePlanner(copy.flick2ndInnerPlanner));
    }

    std::mt19937_64 rng(0x19B1A001ULL);
    std::uniform_int_distribution<int> rawInt(-10, 20);
    std::uniform_int_distribution<uint32_t> rawCommit(0, 64);
    for (int i = 0; i < 2000; ++i) {
        BehaviorPreset p{};
        p.name = (i % 5 == 0) ? "" : std::string(static_cast<size_t>(i % 100), 'A');
        p.behavior = static_cast<BehaviorKind>(rawInt(rng) & 0xFF);
        p.firePolicy = rawInt(rng);
        p.releaseToFire = (i & 1) != 0;
        p.autoCharge = (i & 2) != 0;
        p.releaseExecution = rawInt(rng);
        p.minCharge = RandomAdversarialFloat(rng, -50.0f, 300.0f);
        p.maxCharge = RandomAdversarialFloat(rng, -50.0f, 300.0f);
        p.chargeFallbackMs = RandomAdversarialFloat(rng, -100.0f, 20000.0f);
        p.releaseAimTimeoutMs = RandomAdversarialFloat(rng, -100.0f, 20000.0f);
        p.speedScale = RandomAdversarialFloat(rng, -50.0f, 400.0f);
        p.pitchScale = RandomAdversarialFloat(rng, -2.0f, 10.0f);
        p.maxAimTimeMs = RandomAdversarialFloat(rng, -100.0f, 20000.0f);
        p.trackingDeadzone = RandomAdversarialFloat(rng, -20.0f, 500.0f);
        p.flickShotClampMs = RandomAdversarialFloat(rng, -10.0f, 2000.0f);
        p.flickPostFireDelayMs = RandomAdversarialFloat(rng, -10.0f, 1000.0f);
        p.flick2ndBoxPadding = RandomAdversarialFloat(rng, -10.0f, 200.0f);
        p.flick2ndInnerRadius = RandomAdversarialFloat(rng, -10.0f, 500.0f);
        p.flick2ndInnerSmoothScale = RandomAdversarialFloat(rng, -1.0f, 5.0f);
        p.flick2ndInnerPlanner = static_cast<TrajectoryPlannerKind>(rawInt(rng) & 0xFF);
        p.engagementGate = static_cast<EngagementGateKind>(rawInt(rng) & 0xFF);
        p.planner = static_cast<TrajectoryPlannerKind>(rawInt(rng) & 0xFF);
        p.renderer = static_cast<OutputRendererKind>(rawInt(rng) & 0xFF);
        p.countModel = static_cast<CountConversionKind>(rawInt(rng) & 0xFF);
        p.angleThenPixelsWindowDeg = RandomAdversarialFloat(rng, -5.0f, 60.0f);
        p.motionParams.method = rawInt(rng);
        p.abCurvesCommitMs = rawCommit(rng);
        p.bonePolicy.safeEnvelopeRadiusScale = RandomAdversarialFloat(rng, -1.0f, 3.0f);
        p.bonePolicy.xRecenterTauMs = RandomAdversarialFloat(rng, -10.0f, 100000.0f);
        p.bonePolicy.yRecenterTauMs = RandomAdversarialFloat(rng, -10.0f, 100000.0f);
        p.bonePolicy.handDwellFreezeMs = RandomAdversarialFloat(rng, -10.0f, 10000.0f);
        p.bonePolicy.boneTransitionMs = RandomAdversarialFloat(rng, -10.0f, 5000.0f);
        p.switchingFeel.rampInManualMs = RandomAdversarialFloat(rng, -10.0f, 5000.0f);
        p.switchingFeel.rampInAutoMs = RandomAdversarialFloat(rng, -10.0f, 5000.0f);
        p.switchingFeel.crossoverMinDwellMs = RandomAdversarialFloat(rng, -10.0f, 5000.0f);
        p.switchingFeel.postKillSwitchWindowMs = RandomAdversarialFloat(rng, -10.0f, 5000.0f);
        p.tailMotion.postKillLagMinMs = RandomAdversarialFloat(rng, -10.0f, 1000.0f);
        p.tailMotion.postKillLagMaxMs = RandomAdversarialFloat(rng, -10.0f, 1000.0f);
        p.tailMotion.postKillDecayTauMs = RandomAdversarialFloat(rng, -10.0f, 1000.0f);
        p.tailMotion.postReleaseAlpha = RandomAdversarialFloat(rng, -1.0f, 5.0f);
        p.tailMotion.postReleaseDurationMs = RandomAdversarialFloat(rng, -10.0f, 1000.0f);
        p.tailMotion.postReleaseMaxDeg = RandomAdversarialFloat(rng, -1.0f, 20.0f);
        p.tailMotion.postFireSubmitFenceMs = RandomAdversarialFloat(rng, -5.0f, 100.0f);
        p.tailMotion.postFireAlpha = RandomAdversarialFloat(rng, -1.0f, 5.0f);
        p.tailMotion.postFireDurationMs = RandomAdversarialFloat(rng, -10.0f, 1000.0f);
        p.tailMotion.postFirePitchRecoilScale = RandomAdversarialFloat(rng, -1.0f, 5.0f);
        p.tailMotion.postFireMaxDeg = RandomAdversarialFloat(rng, -1.0f, 20.0f);

        NormalizeBehaviorPreset(p);

        BehaviorPreset p2 = p;
        NormalizeBehaviorPreset(p2);
        CHECK(p2 == p);

        CHECK(!p.name.empty() && p.name.size() <= 63);
        CHECK(p.firePolicy >= 0 && p.firePolicy <= 6);
        CHECK(p.minCharge <= p.maxCharge);
        CHECK(p.tailMotion.postKillLagMinMs <= p.tailMotion.postKillLagMaxMs);
        CHECK(p.abCurvesCommitMs == 8u || p.abCurvesCommitMs == 16u || p.abCurvesCommitMs == 32u);
        CHECK(IsRulePlanner(p.flick2ndInnerPlanner));
        if (IsRulePlanner(p.planner)) {
            CHECK(p.motionParams.method == RulePlannerIndex(p.planner));
        }
        if (p.behavior == BehaviorKind::Tracking) {
            CHECK(!p.releaseToFire && !p.autoCharge);
        }

        BehaviorPresetRef ref{};
        ref.presetId = rawInt(rng);
        const BehaviorPreset eff = ResolveEffectiveBehaviorPreset(p, ref);
        CHECK(std::isfinite(eff.speedScale) && eff.speedScale >= 5.0f && eff.speedScale <= 300.0f);
        CHECK(eff.firePolicy >= 0 && eff.firePolicy <= 6);
    }
}

// ============================================================================
// Property 2 (I20, I21, C39, C54): Q16ConvergenceQuantizer boundedness &
// conservation (incl. nearWindowCounts = 1e30f), EdSinePitch bounds/monotonicity,
// and PrepareMouseMoveQuantizationState context-change isolation.
// ============================================================================
void Prop_Q16_And_EdSinePitch_Boundedness_NearWindowHugeValues_And_Monotonicity() {
    using namespace OW;

    std::mt19937_64 rng(0x20C39002ULL);

    // 1. C39 adversarial nearWindowCounts & extreme desired inputs
    {
        Q16ConvergenceState st{};
        const float badNear[] = { 1e30f, std::numeric_limits<float>::max(),
            std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(),
            std::numeric_limits<float>::quiet_NaN(), -5.0f, 0.0f, 1.5f, 4.0f };
        for (int i = 0; i < 2500; ++i) {
            const float dx = RandomAdversarialFloat(rng, -50000.0f, 50000.0f);
            const float dy = RandomAdversarialFloat(rng, -50000.0f, 50000.0f);
            const float remX = RandomAdversarialFloat(rng, -1e10f, 1e10f);
            const float remY = RandomAdversarialFloat(rng, -1e10f, 1e10f);
            const float nw = badNear[static_cast<size_t>(i) % (sizeof(badNear) / sizeof(badNear[0]))];
            const auto res = Q16ConvergenceQuantizer::Quantize(
                dx, dy, dx, dy, st, (i & 1) != 0, remX, remY, nw);
            CHECK(res.countX >= -32767 && res.countX <= 32767);
            CHECK(res.countY >= -32767 && res.countY <= 32767);
            CHECK(st.residualQ16X > -Q16ConvergenceQuantizer::kQ16Scale &&
                  st.residualQ16X < Q16ConvergenceQuantizer::kQ16Scale);
            CHECK(st.residualQ16Y > -Q16ConvergenceQuantizer::kQ16Scale &&
                  st.residualQ16Y < Q16ConvergenceQuantizer::kQ16Scale);
        }
    }

    // 2. I20 Exact sub-pixel residual conservation on monotonic streams (same sign)
    {
        Q16ConvergenceState st{};
        std::uniform_real_distribution<float> stepDist(0.01f, 25.0f);
        double sumDesiredX = 0.0, sumDesiredY = 0.0;
        long long sumOutX = 0, sumOutY = 0;
        for (int i = 0; i < 2000; ++i) {
            const float dx = stepDist(rng);
            const float dy = -stepDist(rng);
            const auto res = Q16ConvergenceQuantizer::Quantize(dx, dy, dx, dy, st, false);
            CHECK(res.countX >= -32767 && res.countX <= 32767);
            CHECK(res.countY >= -32767 && res.countY <= 32767);
            sumDesiredX += static_cast<double>(dx);
            sumDesiredY += static_cast<double>(dy);
            sumOutX += res.countX;
            sumOutY += res.countY;
        }
        const double remX = static_cast<double>(st.residualQ16X) / static_cast<double>(Q16ConvergenceQuantizer::kQ16Scale);
        const double remY = static_cast<double>(st.residualQ16Y) / static_cast<double>(Q16ConvergenceQuantizer::kQ16Scale);
        const double errX = std::fabs((static_cast<double>(sumOutX) + remX) - sumDesiredX);
        const double errY = std::fabs((static_cast<double>(sumOutY) + remY) - sumDesiredY);
        CHECK(errX < 0.05);
        CHECK(errY < 0.05);
    }

    // 3. I21 EdSinePitch boundedness & monotonicity
    {
        std::uniform_real_distribution<float> pitchDist(-3.0f, 3.0f);
        std::uniform_real_distribution<float> deltaDist(-2.0f, 2.0f);
        std::uniform_real_distribution<float> sensDist(100.0f, 8000.0f);
        std::uniform_real_distribution<float> scaleDist(0.05f, 4.0f);
        for (int i = 0; i < 2000; ++i) {
            const float curP = pitchDist(rng);
            const float dP = deltaDist(rng);
            const float dY = deltaDist(rng);
            const float yawCpr = sensDist(rng);
            const float pitchCpd = sensDist(rng);
            const float pScale = scaleDist(rng);
            Vector2 c{};
            const bool ok = ConvertEdSinePitchToCounts(curP, dP, dY, yawCpr, pitchCpd, pScale, c);
            CHECK(ok);
            CHECK(std::isfinite(c.X) && std::isfinite(c.Y));
            const float clampedScale = std::clamp(pScale, 0.1f, 3.0f);
            const float maxVert = 2.0f * pitchCpd * clampedScale + 1e-2f;
            CHECK(std::fabs(c.Y) <= maxVert);
        }
        for (int i = 0; i < 500; ++i) {
            const float baseP = -0.8f + 1.6f * (static_cast<float>(i) / 500.0f);
            Vector2 c1{}, c2{};
            CHECK(ConvertEdSinePitchToCounts(baseP, 0.1f, 0.0f, 1000.0f, 1000.0f, 1.0f, c1));
            CHECK(ConvertEdSinePitchToCounts(baseP, 0.2f, 0.0f, 1000.0f, 1000.0f, 1.0f, c2));
            CHECK(c2.Y > c1.Y);
        }
        Vector2 badC{ 99.0f, 99.0f };
        CHECK(!ConvertEdSinePitchToCounts(std::numeric_limits<float>::quiet_NaN(), 0.1f, 0.1f, 1000.0f, 1000.0f, 1.0f, badC));
        CHECK(badC.X == 0.0f && badC.Y == 0.0f);
        CHECK(!ConvertEdSinePitchToCounts(0.0f, 0.1f, 0.1f, 0.0f, 1000.0f, 1.0f, badC));
        CHECK(!ConvertEdSinePitchToCounts(0.0f, 0.1f, 0.1f, 1000.0f, -10.0f, 1.0f, badC));
    }

    // 4. C54 PrepareMouseMoveQuantizationState resets Q16 residuals across target/generation/epoch/tail switch
    {
        MouseMoveQuantizationState st{};
        PrepareMouseMoveQuantizationState(st, 1, 1, 1001);
        (void)Q16ConvergenceQuantizer::Quantize(0.6f, -0.4f, 0.6f, -0.4f, st.q16, false);
        CHECK(st.q16.residualQ16X != 0 && st.q16.residualQ16Y != 0);

        PrepareMouseMoveQuantizationState(st, 1, 1, 0x7A11ULL);
        CHECK(st.q16.residualQ16X == 0 && st.q16.residualQ16Y == 0);

        (void)Q16ConvergenceQuantizer::Quantize(0.7f, 0.3f, 0.7f, 0.3f, st.q16, false);
        CHECK(st.q16.residualQ16X != 0);

        PrepareMouseMoveQuantizationState(st, 2, 1, 0x7A11ULL);
        CHECK(st.q16.residualQ16X == 0 && st.q16.residualQ16Y == 0);
    }
}

OW::c_entity MakeHumanoidEntity(const OW::Vector3& rootPos,
                                uint64_t rosterKey,
                                uint64_t actorGen,
                                float hp = 200.0f) {
    OW::c_entity ent{};
    ent.address = 0x100000ULL;
    ent.roster_key = rosterKey;
    ent.actor_generation = actorGen;
    ent.VelocityBase = 0x200000ULL;
    ent.skeleton_revision = 42;
    ent.HeroID = OW::eHero::HERO_SOLDIER76;
    ent.Team = true;
    ent.Alive = true;
    ent.Vis = true;
    ent.PlayerHealth = hp;
    ent.PlayerHealthMax = 200.0f;
    ent.pos = rootPos;

    auto setSlot = [&](std::size_t slot, const OW::Vector3& offset) {
        ent.skeleton_bones[slot] = rootPos + offset;
        ent.skeleton_bone_valid[slot] = true;
    };
    setSlot(0,  { 0.00f, 1.65f, 0.00f });
    setSlot(1,  { 0.00f, 1.48f, 0.00f });
    setSlot(2,  { 0.00f, 1.26f, 0.00f });
    setSlot(3,  { 0.00f, 0.96f, 0.00f });
    setSlot(4,  {-0.26f, 1.40f, 0.00f });
    setSlot(5,  { 0.26f, 1.40f, 0.00f });
    setSlot(6,  {-0.42f, 1.18f, 0.00f });
    setSlot(7,  { 0.42f, 1.18f, 0.00f });
    setSlot(8,  {-0.14f, 0.52f, 0.00f });
    setSlot(9,  { 0.14f, 0.52f, 0.00f });
    setSlot(10, {-0.14f, 0.28f, 0.00f });
    setSlot(11, { 0.14f, 0.28f, 0.00f });
    setSlot(12, {-0.56f, 1.00f, 0.00f });
    setSlot(13, { 0.56f, 1.00f, 0.00f });
    setSlot(14, {-0.14f, 0.06f, 0.00f });
    setSlot(15, { 0.14f, 0.06f, 0.00f });
    ent.head_pos = ent.skeleton_bones[0];
    ent.neck_pos = ent.skeleton_bones[1];
    ent.chest_pos = ent.skeleton_bones[2];

    OW::ModelWorld::QstRecord qst{};
    qst.q[3] = 1.0f;
    qst.scale[0] = qst.scale[1] = qst.scale[2] = 1.0f;
    qst.translation[0] = rootPos.X;
    qst.translation[1] = rootPos.Y;
    qst.translation[2] = rootPos.Z;
    ent.native_hitboxes.modelBase = ent.VelocityBase;
    ent.native_hitboxes.skeletonRevision = ent.skeleton_revision;
    ent.native_hitboxes.tick = GetTickCount();
    ent.native_hitboxes.world.Set(ent.VelocityBase, qst);
    ent.native_hitboxes.world.sampleAnchor = rootPos;

    OW::ModelShapes::Pose idPose{};
    idPose.q[3] = 1.0f;
    idPose.scale[0] = idPose.scale[1] = idPose.scale[2] = 1.0f;
    auto addShape = [&](int boneId, const OW::Vector3& a, const OW::Vector3& b, float r,
                        OW::ModelShapes::CriticalState crit = OW::ModelShapes::CriticalState::Ordinary) {
        OW::ModelShapes::Shape s{};
        s.boneId = boneId;
        s.a = a;
        s.b = b;
        s.radius = r;
        s.critical = crit;
        s.criticalRaw = (crit == OW::ModelShapes::CriticalState::Critical) ? 1u : 0u;
        ent.native_hitboxes.shapes.push_back(s);
        ent.native_hitboxes.poses.push_back(idPose);
    };
    addShape(OW::BONE_HEAD, {0.0f, 1.65f, 0.0f}, {0.0f, 1.65f, 0.0f}, 0.14f, OW::ModelShapes::CriticalState::Critical);
    addShape(OW::BONE_NECK, {0.0f, 1.48f, 0.0f}, {0.0f, 1.48f, 0.0f}, 0.12f);
    addShape(OW::BONE_CHEST, {0.0f, 1.15f, 0.0f}, {0.0f, 1.40f, 0.0f}, 0.20f);
    addShape(OW::BONE_PELVIS, {0.0f, 0.90f, 0.0f}, {0.0f, 1.05f, 0.0f}, 0.19f);
    addShape(OW::BONE_L_SHOULDER, {-0.26f, 1.40f, 0.0f}, {-0.38f, 1.24f, 0.0f}, 0.11f);
    addShape(OW::BONE_R_SHOULDER, { 0.26f, 1.40f, 0.0f}, { 0.38f, 1.24f, 0.0f}, 0.11f);
    addShape(OW::BONE_L_HAND, {-0.48f, 1.10f, 0.0f}, {-0.58f, 0.96f, 0.0f}, 0.09f);
    addShape(OW::BONE_R_HAND, { 0.48f, 1.10f, 0.0f}, { 0.58f, 0.96f, 0.0f}, 0.09f);
    addShape(OW::BONE_L_KNEE, {-0.12f, 0.92f, 0.0f}, {-0.14f, 0.52f, 0.0f}, 0.12f);
    addShape(OW::BONE_R_KNEE, { 0.12f, 0.92f, 0.0f}, { 0.14f, 0.52f, 0.0f}, 0.12f);
    return ent;
}

OW::TargetSolution MakeStandingTargetSolution(const OW::Vector3& origin,
                                              uint64_t entityKey,
                                              uint64_t actorGen,
                                              uint32_t clearSlotMask = 0xFFFFu,
                                              bool coreOccluded = false,
                                              bool executeEligible = false) {
    using namespace OW;
    const c_entity ent = MakeHumanoidEntity(origin, entityKey, actorGen, executeEligible ? 25.0f : 200.0f);
    TargetSolution sol{};
    sol.valid = true;
    sol.tier = VisibilityTier::Engageable;
    sol.transition = TransitionKind::Hold;
    sol.entityIndex = 0;
    sol.entityKey = ent.roster_key;
    sol.actorGeneration = ent.actor_generation;
    sol.entitySnapshot = ent;
    sol.aimPriority = AimPriority::HeadThenBody;
    sol.hitAcceptance = HitAcceptance::AnyValidHitbox;
    sol.guidanceBoneId = BONE_HEAD;
    sol.rawGuidancePoint = ent.head_pos;
    sol.predictedGuidancePoint = ent.head_pos;
    sol.guidanceAimPoint = ent.head_pos;
    sol.acceptanceMask = kSkeletonBoneAllMask;
    sol.worldClearSlotMask = clearSlotMask;
    sol.barrierClearSlotMask = clearSlotMask;
    sol.coreOccluded = coreOccluded;
    sol.targetExecuteEligible = executeEligible;
    sol.effectiveHitWindow = 0.16f;
    sol.nativeHitWindow.projectileRadius = 0.07f;
    sol.nativeHitWindow.hitboxScalePercent = 100.0f;
    sol.visibilityPolicy = VisibilityPolicy::HybridEmbreeWorldAndBarrier;
    sol.visibilityCapabilities = ResolveModeVisibilityCapabilities(sol.visibilityPolicy);
    sol.barrierPolicy = BarrierPolicy::WaitBarrierDrop;
    sol.ray.actor = RayDecisionStatus::Hit;
    sol.ray.world = RayDecisionStatus::Clear;
    sol.ray.barrier = RayDecisionStatus::Clear;
    sol.ray.barrierCheckRequired = true;
    sol.ray.ageMs = 2;
    sol.ray.barrierAgeMs = 2;
    return sol;
}

// ============================================================================
// Property 3 (I22, C43): BehaviorBoneResolver safe envelope, PrecisionCore
// limb exclusion, NaN/Inf resilience, and same-gen >2.5m teleport suppression.
// ============================================================================
void Prop_BehaviorBoneResolver_SafeEnvelope_LimbExclusion_NaN_And_TeleportSuppression() {
    using namespace OW;
    using namespace OW::Remake;

    std::mt19937_64 rng(0x22C43003ULL);

    // 1. C43: Adversarial NaN / +Inf config & ray fields across all 3 resolvers
    {
        BehaviorBoneResolver resolver{};
        const BehaviorKind kinds[] = {
            BehaviorKind::Tracking,
            BehaviorKind::Flick,
            BehaviorKind::Flick2nd,
            BehaviorKind::MagneticTrigger,
        };
        for (int i = 0; i < 400; ++i) {
            BoneResolverInput in{};
            in.solution = MakeStandingTargetSolution(Vector3(0.0f, 0.0f, 12.0f), 42ULL, 1ULL);
            in.cameraPos = (i % 7 == 0)
                ? Vector3(RandomAdversarialFloat(rng, -5.0f, 5.0f), 1.4f, 0.0f)
                : Vector3(0.0f, 1.4f, 0.0f);
            in.viewForward = (i % 5 == 0)
                ? Vector3(RandomAdversarialFloat(rng, -1.0f, 1.0f), 0.0f, 1.0f)
                : Vector3(0.0f, 0.0f, 1.0f);
            in.bonePolicy.boneTransitionMs = RandomAdversarialFloat(rng, -50.0f, 1000.0f);
            in.bonePolicy.handDwellFreezeMs = RandomAdversarialFloat(rng, -50.0f, 10000.0f);
            in.bonePolicy.xRecenterTauMs = RandomAdversarialFloat(rng, -50.0f, 50000.0f);
            in.bonePolicy.yRecenterTauMs = RandomAdversarialFloat(rng, -50.0f, 50000.0f);
            in.bonePolicy.safeEnvelopeRadiusScale = RandomAdversarialFloat(rng, -2.0f, 4.0f);
            in.flick2ndBoxPadding = RandomAdversarialFloat(rng, -10.0f, 100.0f);
            in.flick2ndInnerRadius = RandomAdversarialFloat(rng, -10.0f, 300.0f);
            in.flick2ndInnerSmoothScale = RandomAdversarialFloat(rng, -2.0f, 5.0f);
            in.dtSec = RandomAdversarialFloat(rng, -0.01f, 0.1f);
            in.humanActiveDrag = (i & 1) != 0;

            const BoneResolverOutput out = resolver.Resolve(kinds[i % 4], in);
            if (out.valid) {
                CHECK(std::isfinite(out.rawAnchorPoint.X) &&
                      std::isfinite(out.rawAnchorPoint.Y) &&
                      std::isfinite(out.rawAnchorPoint.Z));
                CHECK(std::isfinite(out.guidanceAimPoint.X) &&
                      std::isfinite(out.guidanceAimPoint.Y) &&
                      std::isfinite(out.guidanceAimPoint.Z));
            }
            CHECK(std::isfinite(out.innerSmoothScale) &&
                  out.innerSmoothScale >= 0.1f && out.innerSmoothScale <= 1.0f);
            CHECK(std::isfinite(out.dwellFreezeRemainingMs) &&
                  out.dwellFreezeRemainingMs >= 0.0f && out.dwellFreezeRemainingMs <= 3000.0f);
        }
    }

    // 2. C43: Same-generation teleport (> 2.5m) MUST NOT interpolate across empty space
    {
        ContinuousAnchorResolver cont{};
        BoneResolverInput in{};
        in.cameraPos = Vector3(0.0f, 1.4f, 0.0f);
        in.viewForward = Vector3(0.0f, 0.0f, 1.0f);
        in.dtSec = 1.0f / 300.0f;
        in.bonePolicy.boneTransitionMs = 80.0f;
        in.solution = MakeStandingTargetSolution(Vector3(0.0f, 0.0f, 12.0f), 777ULL, 5ULL);
        const BoneResolverOutput out1 = cont.Resolve(in);
        CHECK(out1.valid);

        // Teleport 18m laterally on same (entityKey, actorGeneration) AND expose only pelvis/knees
        const uint32_t lowerOnlyMask = (1u << 3) | (1u << 8) | (1u << 9);
        in.solution = MakeStandingTargetSolution(Vector3(18.0f, 0.0f, 12.0f), 777ULL, 5ULL, lowerOnlyMask);
        const BoneResolverOutput out2 = cont.Resolve(in);
        CHECK(out2.valid);
        CHECK(!out2.crossCapsuleTransitioning);
        const float distFromNewBody = (out2.rawAnchorPoint - Vector3(18.0f, 1.0f, 12.0f)).Size();
        CHECK(distFromNewBody < 1.5f);
    }

    // 3. I22: PrecisionCore fire-acceptance limb exclusion truth table
    {
        const SkeletonBoneMask limbBits = TargetPipeline::kLimbBoneMask;
        for (int mask = 0; mask < 16; ++mask) {
            const bool coreOccluded = (mask & 1) != 0;
            const bool execEligible = (mask & 2) != 0;
            const bool allowLeak = (mask & 4) != 0;
            const bool allowExec = (mask & 8) != 0;

            BonePolicyConfig bp{};
            bp.excludeLimbsByDefault = true;
            bp.allowLimbsOnLeakShot = allowLeak;
            bp.allowLimbsOnExecuteHp = allowExec;
            const uint32_t clearMask = coreOccluded ? (0xFFFFu & ~kCoreRenderSlotMask) : 0xFFFFu;
            const TargetSolution sol = MakeStandingTargetSolution(
                Vector3(0.0f, 0.0f, 12.0f), 88ULL, 1ULL, clearMask, coreOccluded, execEligible);
            bool limbsExcluded = false, allowedLeak = false, allowedExec = false;
            const SkeletonBoneMask accept = ResolvePrecisionFireAcceptanceMask(
                sol, bp, kSkeletonBoneAllMask, BONE_HEAD,
                &limbsExcluded, &allowedLeak, &allowedExec);

            const bool shouldAllowLimbs = (coreOccluded && allowLeak) || (execEligible && allowExec);
            if (!shouldAllowLimbs) {
                CHECK((accept & limbBits) == 0ull);
                CHECK(limbsExcluded);
            } else {
                CHECK((accept & limbBits) != 0ull);
                CHECK(!limbsExcluded);
            }
        }
    }

    // 4. C58: Non-finite fallback guidance points & huge finite coordinates MUST NEVER return valid=true with NaN
    {
        BehaviorBoneResolver resolver{};
        const BehaviorKind kinds[] = {
            BehaviorKind::Tracking,
            BehaviorKind::Flick,
            BehaviorKind::Flick2nd,
            BehaviorKind::MagneticTrigger,
        };
        for (BehaviorKind kind : kinds) {
            BoneResolverInput in{};
            in.solution.valid = true;
            in.solution.entityKey = 9001ULL;
            in.solution.actorGeneration = 1ULL;
            in.solution.rawGuidancePoint = Vector3(
                std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f);
            in.solution.guidanceAimPoint = Vector3(
                std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f);
            in.solution.worldClearSlotMask = 0u;
            in.solution.barrierClearSlotMask = 0u;
            in.cameraPos = Vector3(0.0f, 1.4f, 0.0f);
            in.viewForward = Vector3(0.0f, 0.0f, 1.0f);
            const BoneResolverOutput out = resolver.Resolve(kind, in);
            CHECK(!out.valid);
        }

        // Huge finite coordinates causing Dot3(v,v) = +Inf in ClosestRayToSegment
        ContinuousAnchorResolver cont{};
        BoneResolverInput hugeIn{};
        hugeIn.solution = MakeStandingTargetSolution(Vector3(1e20f, 0.0f, 1e20f), 9002ULL, 1ULL);
        hugeIn.cameraPos = Vector3(1e20f, -1e20f, 1e20f);
        hugeIn.viewForward = Vector3(0.0f, 1.0f, 0.0f);
        const BoneResolverOutput hugeOut = cont.Resolve(hugeIn);
        if (hugeOut.valid) {
            CHECK(std::isfinite(hugeOut.rawAnchorPoint.X) &&
                  std::isfinite(hugeOut.rawAnchorPoint.Y) &&
                  std::isfinite(hugeOut.rawAnchorPoint.Z));
            CHECK(std::isfinite(hugeOut.guidanceAimPoint.X) &&
                  std::isfinite(hugeOut.guidanceAimPoint.Y) &&
                  std::isfinite(hugeOut.guidanceAimPoint.Z));
        }
    }
}

// ============================================================================
// Property 4 (I23, C40, C41): KinematicTailController Hermite analytic cap,
// micro-tick non-finite rejection, zero minAngularRate NaN guard, and yield.
// ============================================================================
void Prop_KinematicTail_HermiteAnalyticCap_Fence_ZeroMinRate_And_MicroBucketFiniteness() {
    using namespace OW;
    using namespace OW::Tactical;
    using namespace OW::Remake;

    std::mt19937_64 rng(0x23C40004ULL);

    // 1. I23: Analytic Hermite displacement cap across 300 random velocities/alphas/durations/caps
    {
        std::uniform_real_distribution<float> velDist(0.2f, 20.0f);
        std::uniform_real_distribution<float> alphaDist(0.05f, 1.0f);
        std::uniform_real_distribution<float> durDist(8.0f, 200.0f);
        std::uniform_real_distribution<float> capDist(0.15f, 3.0f);
        for (int trial = 0; trial < 300; ++trial) {
            KinematicTailController ctrl(0x1000ULL + static_cast<uint64_t>(trial));
            TailMotionConfig cfg{};
            cfg.postReleaseEnabled = true;
            cfg.postReleaseAlpha = alphaDist(rng);
            cfg.postReleaseDurationMs = durDist(rng);
            cfg.postReleaseMaxDeg = capDist(rng);

            const float vx = (trial & 1 ? 1.0f : -1.0f) * velDist(rng);
            const float vy = (trial & 2 ? 1.0f : -1.0f) * velDist(rng);
            uint64_t tsUs = 100000ULL;
            for (int k = 0; k < 20; ++k) {
                tsUs += 3333ULL;
                ctrl.ObserveDispatchedAngularDelta(Vector3(vx * 0.003333f, vy * 0.003333f, 0.0f), tsUs);
            }
            if (!ctrl.BeginTrackingRelease(100, tsUs, cfg, TailExitEligibility{}))
                continue;

            double totalPitchRad = 0.0, totalYawRad = 0.0;
            IntentFrameSnapshot neutralIntent{};
            int steps = 0;
            uint64_t stepMs = 100ULL;
            while (ctrl.Active() && steps < 400) {
                stepMs += 3ULL;
                const KinematicTailStep s = ctrl.Step(stepMs, 1.0f / 300.0f, neutralIntent);
                CHECK(std::isfinite(s.angularDeltaRad.X) && std::isfinite(s.angularDeltaRad.Y));
                CHECK(std::isfinite(s.angularVelRadPerSec.X) && std::isfinite(s.angularVelRadPerSec.Y));
                totalPitchRad += static_cast<double>(s.angularDeltaRad.X);
                totalYawRad += static_cast<double>(s.angularDeltaRad.Y);
                ++steps;
            }
            CHECK(!ctrl.Active());
            const double totalDeg = std::hypot(totalPitchRad, totalYawRad) * static_cast<double>(kRadToDeg);
            CHECK(totalDeg <= static_cast<double>(cfg.postReleaseMaxDeg) + 0.03);
        }
    }

    // 2. C40: Tiny / zero / NaN countsPerRad on 1kHz micro-tick SPSC ring MUST NOT poison EMA
    {
        KinematicTailController ctrl(0xC40ULL);
        ctrl.PushDispatchedMicroTick(32767, -32767, 10000ULL, 1e-35f, 1e-35f);
        ctrl.PushDispatchedMicroTick(100, 100, 11000ULL, 0.0f, 0.0f);
        ctrl.PushDispatchedMicroTick(100, 100, 12000ULL, std::numeric_limits<float>::quiet_NaN(), 1000.0f);
        ctrl.DrainDispatchedMicroTicks();
        const Vector3 vBad = ctrl.CurrentTrackedVelocityRadPerSec();
        CHECK(std::isfinite(vBad.X) && std::isfinite(vBad.Y) && std::isfinite(vBad.Z));

        for (int i = 0; i < 30; ++i) {
            ctrl.PushDispatchedMicroTick(5, 0, 20000ULL + static_cast<uint64_t>(i) * 1000ULL, 1000.0f, 1000.0f);
        }
        ctrl.DrainDispatchedMicroTicks();
        const Vector3 vGood = ctrl.CurrentTrackedVelocityRadPerSec();
        CHECK(std::isfinite(vGood.X) && std::isfinite(vGood.Y));
        CHECK(std::fabs(vGood.Y) > 0.5f);
    }

    // 3. C41: BeginDropout with minAngularRateRadPerSec == 0 & zero observed velocity
    {
        KinematicTailController ctrl(0xC41ULL);
        PostKillInertiaConfig cfg{};
        cfg.enabled = true;
        cfg.minAngularRateRadPerSec = 0.0f;
        cfg.maxAngularRateRadPerSec = 8.0f;
        ctrl.ObserveDispatchedAngularDelta(Vector3(0.0f, 0.0f, 0.0f), 10000ULL);
        ctrl.ObserveDispatchedAngularDelta(Vector3(0.0f, 0.0f, 0.0f), 13333ULL);
        CHECK(!ctrl.BeginDropout(100ULL, cfg));
        CHECK(!ctrl.Active());

        for (int i = 0; i < 10; ++i) {
            ctrl.ObserveDispatchedAngularDelta(
                Vector3(0.0f, 2.0f * 0.003333f, 0.0f),
                20000ULL + static_cast<uint64_t>(i) * 3333ULL);
        }
        CHECK(ctrl.BeginDropout(200ULL, cfg));
        CHECK(ctrl.Active());
        IntentFrameSnapshot opposing{};
        opposing.residualValid = true;
        opposing.residualYawDeg = -0.5f;
        opposing.residualPitchDeg = 0.0f;
        opposing.residualNormDeg = 0.5f;
        const KinematicTailStep yStep = ctrl.Step(203ULL, 1.0f / 300.0f, opposing);
        CHECK(!yStep.active && yStep.yieldedToHumanResidual);
        CHECK(!ctrl.Active());
    }

    // 4. C52: ShouldYieldBehaviorToPostFireTail exact policy & lifecycle across fence, glide, kill-upgrade, repress, and human yield
    {
        // Exhaustive truth table over (tailActive, profile, upgradedFromPostFire, tailSawKeyUp)
        const TailProfile profiles[] = {
            TailProfile::None,
            TailProfile::PostKillDropout,
            TailProfile::TrackingRelease,
            TailProfile::PostFireFollowThrough,
        };
        for (int mask = 0; mask < 32; ++mask) {
            const bool active = (mask & 1) != 0;
            const TailProfile prof = profiles[(mask >> 1) & 3];
            const bool upgraded = (mask & 8) != 0;
            const bool sawKeyUp = (mask & 16) != 0;
            const bool expected = active && !sawKeyUp &&
                (prof == TailProfile::PostFireFollowThrough ||
                 (prof == TailProfile::PostKillDropout && upgraded));
            CHECK(KinematicTailController::ShouldYieldBehaviorToPostFireTail(
                active, prof, upgraded, sawKeyUp) == expected);
        }

        // End-to-end lifecycle: PostFireFollowThrough -> submit fence -> glide -> 25ms kill upgrade -> human yield
        KinematicTailController ctrl(0xC52ULL);
        uint64_t tsUs = 100000ULL;
        for (int i = 0; i < 15; ++i) {
            tsUs += 3333ULL;
            ctrl.ObserveDispatchedAngularDelta(Vector3(0.0f, 3.0f * 0.003333f, 0.0f), tsUs);
        }
        TailMotionConfig tailCfg{};
        tailCfg.postFireEnabled = true;
        tailCfg.postFireSubmitFenceMs = 6.0f;
        tailCfg.postFireDurationMs = 32.0f;
        tailCfg.postFireAlpha = 0.35f;
        tailCfg.postKillEnabled = true;
        CHECK(ctrl.BeginPostFireFollowThrough(200ULL, tsUs + 20000ULL, tailCfg, 777ULL, 1ULL));
        // During fence & same key hold -> MUST yield (even if FireCycleShotIssued was cleared by KeepFiring/OrdinaryFlick)
        CHECK(ctrl.ShouldYieldBehaviorToPostFireTail(/*tailSawKeyUp=*/false));
        // If player released and re-pressed key -> MUST NOT yield
        CHECK(!ctrl.ShouldYieldBehaviorToPostFireTail(/*tailSawKeyUp=*/true));

        IntentFrameSnapshot neutral{};
        const auto fenceStep = ctrl.Step(203ULL, 0.003f, neutral);
        CHECK(fenceStep.active && fenceStep.inSubmitFence);
        CHECK(ctrl.ShouldYieldBehaviorToPostFireTail(false));

        const auto glideStep = ctrl.Step(212ULL, 0.003f, neutral);
        CHECK(glideStep.active && !glideStep.inSubmitFence);
        CHECK(ctrl.ShouldYieldBehaviorToPostFireTail(false));

        // Target dies 22ms post-shot -> seamless upgrade to PostKillDropout still yields on same key hold
        CHECK(ctrl.TryUpgradePostFireToPostKill(222ULL, tailCfg));
        CHECK(ctrl.ActiveProfile() == TailProfile::PostKillDropout && ctrl.UpgradedFromPostFire());
        CHECK(ctrl.ShouldYieldBehaviorToPostFireTail(false));
        CHECK(!ctrl.ShouldYieldBehaviorToPostFireTail(true));

        // Player physically moves toward target 2 -> 1-frame human yield clears yield immediately
        IntentFrameSnapshot pullAway{};
        pullAway.residualValid = true;
        pullAway.residualYawDeg = -0.6f;
        pullAway.residualPitchDeg = 0.0f;
        pullAway.residualNormDeg = 0.6f;
        const auto yieldStep = ctrl.Step(225ULL, 0.003f, pullAway);
        CHECK(!yieldStep.active && yieldStep.yieldedToHumanResidual);
        CHECK(!ctrl.ShouldYieldBehaviorToPostFireTail(false));
    }
}

// ============================================================================
// Property 5 (I24, C38a-d): GhostController & PureTriggerController invariants:
// zero sign-flip rate, raw==0 => out==0, dead-stream clamped flush & unlock,
// dt clamping, non-finite speed fail-closed, and bounded carry hygiene.
// ============================================================================
void Prop_GhostAndPureTrigger_ZeroSignFlip_IdleCarry_DeadStream_And_Clamp() {
    using namespace OW::Ghost;
    using namespace OW::Tactical;

    // 1. C38a / C56c: ClampSafePhysicsDtSec & EvaluateMaxSweepSpeedGate handle extreme/non-finite speeds cleanly
    {
        OW::IntentEngine engine;
        OW::IntentFrameSnapshot badSnap{};
        badSnap.residualValid = true;
        badSnap.dtSec = 1e-7f; // sub-125us USB coalescing glitch
        badSnap.residualNormDeg = 1.0f;
        PureTriggerConfig cfg{};
        cfg.maxSweepSpeedGateEnabled = true;
        cfg.maxSweepSpeedDegPerSec = 450.0f;

        // 1.0 deg / 0.000125s = 8000 deg/s > 450 -> blocked, and strictly finite
        const auto dec = EvaluateMaxSweepSpeedGate(engine, 10000ULL, 1000.0f, 1000.0f, badSnap, cfg);
        CHECK(dec.blocked && std::isfinite(dec.sweepSpeedDegPerSec));

        // Non-finite residual must never produce NaN sweep speed
        badSnap.residualNormDeg = std::numeric_limits<float>::quiet_NaN();
        const auto nanDec = EvaluateMaxSweepSpeedGate(engine, 20000ULL, 1000.0f, 1000.0f, badSnap, cfg);
        CHECK(std::isfinite(nanDec.sweepSpeedDegPerSec));
    }

    // 2. C38b / C56a-b: Ghost dead stream & disarm flush clamp huge raw deltas to [-32767, 32767] and unlock immediately
    {
        V2::Output::OutputDeviceCapabilities caps{};
        caps.axisMask = true;
        caps.physicalMotionStream = true;

        int maskAcquired = 0, maskReleased = 0;
        int rawX = 0, rawY = 0;
        bool streamHealthy = true;
        std::vector<std::pair<int, int>> sent;
        GhostHooks hooks{};
        hooks.acquireAxisMask = [&](uint32_t, uint64_t) { ++maskAcquired; return true; };
        hooks.releaseAxisMask = [&](uint64_t) { ++maskReleased; return true; };
        hooks.setPhysicalMotionStream = [](bool, uint64_t) { return true; };
        hooks.drainPhysicalMotion = [&](int& dx, int& dy, uint64_t) {
            dx = rawX; dy = rawY;
            return streamHealthy;
        };
        hooks.moveScaledPassthrough = [&](int dx, int dy, uint64_t) {
            sent.emplace_back(dx, dy);
            return 0;
        };

        GhostController ctrl(hooks);
        GhostConfig cfg{};
        cfg.enabled = true;
        cfg.mode = 0; // Hold
        GhostProximitySnapshot prox{};
        prox.armed = true;
        prox.inOuterEnvelope = true;
        prox.smoothstepBlend = 0.0f;
        prox.publishedAtUs = 20000ULL;

        // Acquire lock
        CHECK(ctrl.Step1kHz(20000ULL, 1ULL, caps, cfg, prox, true, false, true, false).locked);
        CHECK(maskAcquired == 1);

        // Stream unhealthy with huge raw deltas -> clamped flush & immediate unlock
        rawX = 999999; rawY = -999999;
        streamHealthy = false;
        const auto deadStep = ctrl.Step1kHz(21000ULL, 1ULL, caps, cfg, prox, true, false, true, false);
        CHECK(!deadStep.locked && deadStep.releasedThisStep);
        CHECK(ctrl.Stats().lastReleaseReason == GhostReleaseReason::StreamUnhealthy);
        CHECK(maskReleased == 1);
        CHECK(sent.size() == 1 && sent[0].first == 32767 && sent[0].second == -32767);

        // Disarm flush with huge negative deltas -> clamped to [-32767, 32767]
        sent.clear();
        streamHealthy = true;
        rawX = 0; rawY = 0;
        prox.publishedAtUs = 30000ULL;
        CHECK(ctrl.Step1kHz(30000ULL, 1ULL, caps, cfg, prox, true, false, true, false).locked);
        rawX = -999999; rawY = 999999;
        prox.armed = false;
        const auto disarmStep = ctrl.Step1kHz(31000ULL, 1ULL, caps, cfg, prox, true, false, true, false);
        CHECK(!disarmStep.locked && disarmStep.releasedThisStep);
        CHECK(sent.size() == 1 && sent[0].first == -32767 && sent[0].second == 32767);
    }

    // 3. C38c, C38d, I24: 400 randomized 1kHz Ghost trajectories -> Sign-Flip Rate == 0, raw==0 => out==0, clamped output
    {
        std::mt19937_64 rng(0x24C38005ULL);
        std::uniform_int_distribution<int> stepDist(-25, 25);
        std::uniform_real_distribution<float> blendDist(0.0f, 1.0f);
        for (int trial = 0; trial < 400; ++trial) {
            V2::Output::OutputDeviceCapabilities caps{};
            caps.axisMask = true;
            caps.physicalMotionStream = true;

            int pendingDx = 0, pendingDy = 0;
            int emittedDx = 0, emittedDy = 0;
            bool released = false;
            GhostHooks hooks{};
            hooks.acquireAxisMask = [](uint32_t, uint64_t) { return true; };
            hooks.releaseAxisMask = [&](uint64_t) { released = true; return true; };
            hooks.setPhysicalMotionStream = [](bool, uint64_t) { return true; };
            hooks.drainPhysicalMotion = [&](int& dx, int& dy, uint64_t) {
                dx = pendingDx; dy = pendingDy;
                pendingDx = 0; pendingDy = 0;
                return true;
            };
            hooks.moveScaledPassthrough = [&](int dx, int dy, uint64_t) {
                emittedDx = dx; emittedDy = dy;
                return 0;
            };

            GhostController ctrl(hooks);
            GhostConfig cfg{};
            cfg.enabled = true;
            cfg.mode = 0;
            cfg.minYawGain = 0.45f;
            cfg.minPitchGain = 0.65f;
            cfg.exitDirectionGain = (trial % 2 == 0) ? 0.85f : 0.0f;

            uint64_t nowUs = 20000ULL;
            GhostProximitySnapshot prox{};
            prox.armed = true;
            prox.inOuterEnvelope = true;
            prox.hasTargetDir = true;
            prox.targetDirX = 1.0f;
            prox.targetDirY = 0.0f;

            for (int tick = 0; tick < 80; ++tick) {
                nowUs += 1000ULL;
                prox.publishedAtUs = nowUs;
                prox.smoothstepBlend = blendDist(rng);
                const int rawX = (tick % 9 == 0) ? 0 : (tick % 41 == 0 ? 500000 : stepDist(rng));
                const int rawY = (tick % 7 == 0) ? 0 : stepDist(rng);
                pendingDx = rawX;
                pendingDy = rawY;
                emittedDx = 0;
                emittedDy = 0;

                (void)ctrl.Step1kHz(nowUs, 1ULL, caps, cfg, prox, true, false, true, false);

                CHECK(emittedDx >= -32767 && emittedDx <= 32767);
                CHECK(emittedDy >= -32767 && emittedDy <= 32767);
                if (rawX > 0) CHECK(emittedDx >= 0);
                if (rawX < 0) CHECK(emittedDx <= 0);
                if (rawX == 0) CHECK(emittedDx == 0);
                if (rawY > 0) CHECK(emittedDy >= 0);
                if (rawY < 0) CHECK(emittedDy <= 0);
                if (rawY == 0) CHECK(emittedDy == 0);
            }
            ctrl.Abort(GhostReleaseReason::Disarmed);
            CHECK(!ctrl.Locked());
            CHECK(released);
            CHECK(ctrl.Stats().signFlipCount == 0u);
        }
    }
}

// ============================================================================
// Property 6 (I25, C42): UnifiedAimExecutor O(1) WrapAngleRad, strict
// horizontal-only lock across 4 kernels x 4 count models, and instance isolation.
// ============================================================================
void Prop_UnifiedAimExecutor_WrapAngleO1_HorizontalLock_And_InstanceIsolation() {
    using namespace OW;
    using namespace OW::Remake;

    // 1. C42: O(1) WrapAngleRad on extreme huge finite floats & non-finite values
    {
        const auto t0 = std::chrono::steady_clock::now();
        const float extremes[] = {
            1e20f, -1e20f, 1e30f, -1e30f,
            std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(),
            std::numeric_limits<float>::quiet_NaN(),
            std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()
        };
        for (float v : extremes) {
            const float w = UnifiedAimExecutor::WrapAngleRad(v);
            CHECK(std::isfinite(w));
            CHECK(w >= -kPi - 1e-4f && w <= kPi + 1e-4f);
        }
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(elapsedMs < 100);
    }

    // 2. I25: Horizontal-only lock across all 3 rule planners x 4 conversion models
    {
        std::mt19937_64 rng(0x25C42006ULL);
        std::uniform_real_distribution<float> angDist(-1.2f, 1.2f);
        for (int k = 0; k < kRulePlannerCount; ++k) {
            for (int c = 0; c < 4; ++c) {
                AimExecutorInstanceState st{};
                BehaviorPreset preset{};
                preset.planner = RulePlannerFromIndex(k);
                preset.countModel = static_cast<CountConversionKind>(c);
                preset.useQ16Convergence = true;
                NormalizeBehaviorPreset(preset);

                for (int step = 0; step < 30; ++step) {
                    UnifiedAimStepInput in{};
                    in.presetOverride = &preset;
                    in.localAngle = Vector3(angDist(rng), angDist(rng), 0.0f);
                    in.targetAngle = Vector3(angDist(rng), angDist(rng), 0.0f);
                    in.targetAngleValid = true;
                    in.horizontalOnly = true;
                    in.yawCountsPerRad = 2500.0f;
                    in.pitchCountsPerRad = 2500.0f;
                    in.deltaTimeOverrideSec = 1.0f / 240.0f;
                    in.sampleTimeUs = 100000ULL + static_cast<uint64_t>(step) * 4166ULL;
                    in.nowMs = 1000ULL + static_cast<uint64_t>(step) * 4ULL;
                    in.targetKey = 500ULL;

                    const UnifiedAimStepResult res = UnifiedAimExecutor::StepOffline(st, in);
                    CHECK(res.valid && res.horizontalLocked);
                    CHECK(res.moveDeltaRad.X == 0.0f);
                    CHECK(res.quantization.countY == 0);
                    CHECK(res.quantization.countX >= -32767 && res.quantization.countX <= 32767);
                }
            }
        }
    }

    // 3. I25: Strict instance state isolation (Aim vs Skill interleaving)
    {
        BehaviorPreset preset{};
        preset.planner = TrajectoryPlannerKind::Bezier;
        preset.countModel = CountConversionKind::UnAngle;
        NormalizeBehaviorPreset(preset);

        auto makeInput = [&](int i, float yawOffset) {
            UnifiedAimStepInput in{};
            in.presetOverride = &preset;
            in.localAngle = Vector3(0.05f, 0.10f + yawOffset, 0.0f);
            in.targetAngle = Vector3(0.25f, 0.45f + yawOffset, 0.0f);
            in.targetAngleValid = true;
            in.yawCountsPerRad = 2400.0f;
            in.pitchCountsPerRad = 2400.0f;
            in.deltaTimeOverrideSec = 1.0f / 240.0f;
            in.sampleTimeUs = 50000ULL + static_cast<uint64_t>(i) * 4166ULL;
            in.nowMs = 500ULL + static_cast<uint64_t>(i) * 4ULL;
            in.targetKey = 999ULL;
            return in;
        };

        AimExecutorInstanceState soloA{};
        std::vector<int> soloX, soloY;
        for (int i = 0; i < 40; ++i) {
            const auto r = UnifiedAimExecutor::StepOffline(soloA, makeInput(i, 0.0f));
            soloX.push_back(r.quantization.countX);
            soloY.push_back(r.quantization.countY);
        }

        AimExecutorInstanceState interA{}, interB{};
        for (int i = 0; i < 40; ++i) {
            auto badIn = makeInput(i, 2.5f);
            badIn.targetAngle = Vector3(-0.9f, -1.8f, 0.0f);
            UnifiedAimExecutor::StepOffline(interB, badIn);
            if (i % 7 == 0) interB.Reset();

            const auto r = UnifiedAimExecutor::StepOffline(interA, makeInput(i, 0.0f));
            CHECK(r.quantization.countX == soloX[static_cast<size_t>(i)]);
            CHECK(r.quantization.countY == soloY[static_cast<size_t>(i)]);
        }
    }

    // 4. C59: Tiny countsPerRad (1e-35f) overflow MUST NOT poison rule planner, inFlight, or callbacks with +/-Inf
    {
        AimExecutorInstanceState st{};
        BehaviorPreset preset{};
        preset.planner = TrajectoryPlannerKind::HybridPid;
        preset.countModel = CountConversionKind::UnAngle;
        NormalizeBehaviorPreset(preset);

        UnifiedAimStepInput in{};
        in.presetOverride = &preset;
        in.localAngle = Vector3(0.0f, 0.0f, 0.0f);
        in.targetAngle = Vector3(0.2f, 0.3f, 0.0f);
        in.targetAngleValid = true;
        in.yawCountsPerRad = 1e-35f;
        in.pitchCountsPerRad = 1e-35f;
        in.forceNonZero = true;
        in.deduplicateInFlightMove = true;
        in.deltaTimeOverrideSec = 1.0f / 240.0f;
        in.sampleTimeUs = 100000ULL;
        in.nowMs = 1000ULL;
        in.targetKey = 700ULL;

        // First tick seeds Shuwu, second tick emits forced 1-count step -> 1 / 1e-35f overflows float to +Inf
        for (int step = 0; step < 3; ++step) {
            in.sampleTimeUs += 4166ULL;
            in.nowMs += 4ULL;
            const auto res = UnifiedAimExecutor::StepOffline(st, in);
            CHECK(std::isfinite(res.acceptedAngularRad.X) && std::isfinite(res.acceptedAngularRad.Y));
            const auto outFlight = st.inFlight.Outstanding(in.localAngle, in.nowMs);
            CHECK(std::isfinite(outFlight.X) && std::isfinite(outFlight.Y));
        }

        // Subsequent valid step with normal sensitivity MUST recover cleanly (zero NaN/Inf poison)
        in.yawCountsPerRad = 2500.0f;
        in.pitchCountsPerRad = 2500.0f;
        in.sampleTimeUs += 4166ULL;
        in.nowMs += 4ULL;
        const auto rec = UnifiedAimExecutor::StepOffline(st, in);
        CHECK(rec.valid);
        CHECK(std::isfinite(rec.moveDeltaRad.X) && std::isfinite(rec.moveDeltaRad.Y));
        CHECK(std::isfinite(rec.acceptedAngularRad.X) && std::isfinite(rec.acceptedAngularRad.Y));
    }
}

// ============================================================================
// Property 7 (I26, C45, C46, C47): AbCurvesFullBackend seqlock concurrency,
// mock SoftFade -> insideHitboxStop state transition, and bounded settle.
// ============================================================================
void Prop_AbCurves_SeqlockConcurrency_MockSoftFadeToMicroFollow_And_BoundedSettle() {
    using namespace OW::Humanizer;

    // 1. C46: Mock SoftFade -> hasTarget && insideHitboxStop MUST clear softFadeActive_ cleanly
    {
        AbCurvesFullBackend backend{};
        backend.SetMockModeForTesting(true);
        HumanizerSettings cfg{};
        cfg.motionMode = static_cast<int>(HumanizerMotionMode::AbCurvesContinuous);
        CHECK(backend.Initialize(cfg));

        HumanizerMacroCommand cmd{};
        cmd.commandSeq = 1;
        cmd.targetKey = 101;
        cmd.hasTarget = true;
        cmd.targetDeltaCountsX = 40.0f;
        cmd.targetDeltaCountsY = -15.0f;
        cmd.insideHitboxStop = false;
        cmd.intentGain = 1.0f;
        cmd.reversalEaseScale = 1.0f;
        cmd.taskMode = HumanizerTaskMode::Continuous;
        backend.UpdateMacroCommand(cmd);
        for (int i = 0; i < 10; ++i) {
            int dx = 0, dy = 0;
            bool emit = false;
            CHECK(backend.StepMicroTick(dx, dy, emit));
            CHECK(dx >= -32767 && dx <= 32767);
            CHECK(dy >= -32767 && dy <= 32767);
        }

        // Trigger SoftFade (target lost)
        cmd.commandSeq = 2;
        cmd.hasTarget = false;
        cmd.transition = HumanizerTransition::SoftFade;
        backend.UpdateMacroCommand(cmd);
        int fdx = 0, fdy = 0;
        bool femit = false;
        (void)backend.StepMicroTick(fdx, fdy, femit);
        CHECK(fdx >= -32767 && fdx <= 32767);

        // Re-acquire target directly inside hitbox stop with active micro-follow (C46):
        // softFadeActive_ MUST clear so microFollowCountsX is actually tracked rather than dropped.
        cmd.commandSeq = 3;
        cmd.hasTarget = true;
        cmd.insideHitboxStop = true;
        cmd.targetDeltaCountsX = 0.0f;
        cmd.targetDeltaCountsY = 0.0f;
        cmd.microFollowCountsX = 16.0f;
        cmd.microFollowCountsY = 0.0f;
        cmd.transition = HumanizerTransition::None;
        backend.UpdateMacroCommand(cmd);
        int microFollowEmittedX = 0;
        for (int i = 0; i < 20; ++i) {
            int dx = 0, dy = 0;
            bool emit = false;
            (void)backend.StepMicroTick(dx, dy, emit);
            CHECK(dx >= -32767 && dx <= 32767);
            CHECK(dy >= -32767 && dy <= 32767);
            microFollowEmittedX += dx;
        }
        CHECK(microFollowEmittedX > 4);

        // Now zero micro-follow and verify smooth GRU settle to (0, 0) within 45ms.
        cmd.commandSeq = 4;
        cmd.microFollowCountsX = 0.0f;
        cmd.microFollowCountsY = 0.0f;
        backend.UpdateMacroCommand(cmd);
        for (int i = 0; i < 45; ++i) {
            int dx = 0, dy = 0;
            bool emit = false;
            (void)backend.StepMicroTick(dx, dy, emit);
            CHECK(dx >= -32767 && dx <= 32767);
            CHECK(dy >= -32767 && dy <= 32767);
        }
        int dxFinal = 99, dyFinal = 99;
        bool emitFinal = true;
        (void)backend.StepMicroTick(dxFinal, dyFinal, emitFinal);
        CHECK(dxFinal == 0 && dyFinal == 0);
        backend.Shutdown();
    }

    // 2. C45: Concurrent UpdateMotionSettings seqlock stress + I26 bounded output
    {
        AbCurvesFullBackend backend{};
        backend.SetMockModeForTesting(true);
        HumanizerSettings cfg{};
        cfg.motionMode = static_cast<int>(HumanizerMotionMode::AbCurvesContinuous);
        CHECK(backend.Initialize(cfg));

        HumanizerMacroCommand cmd{};
        cmd.commandSeq = 1;
        cmd.targetKey = 202;
        cmd.hasTarget = true;
        cmd.targetDeltaCountsX = 60.0f;
        cmd.targetDeltaCountsY = 30.0f;
        cmd.intentGain = 1.0f;
        cmd.reversalEaseScale = 1.0f;
        cmd.taskMode = HumanizerTaskMode::Continuous;
        backend.UpdateMacroCommand(cmd);

        std::atomic<bool> stop{ false };
        std::atomic<int> badOutputs{ 0 };

        std::thread writer([&]() {
            for (int i = 0; i < 20000; ++i) {
                const bool alt = (i & 1) != 0;
                StaticTakeoverConfig st{};
                st.minSpeedDegPerSec = alt ? 15.0f : 25.0f;
                st.alignmentThreshold = alt ? 0.60f : 0.80f;
                st.takeoverFovDeg = alt ? 10.0f : 14.0f;
                st.microAdjustHandsOff = true;
                st.microAdjustThresholdDeg = alt ? 0.70f : 1.00f;
                backend.UpdateMotionSettings(
                    alt ? static_cast<int>(HumanizerMotionMode::AbCurvesContinuous)
                        : static_cast<int>(HumanizerMotionMode::AbCurvesStatic),
                    st);
            }
            stop.store(true, std::memory_order_release);
        });

        while (!stop.load(std::memory_order_acquire)) {
            int dx = 0, dy = 0;
            bool emit = false;
            (void)backend.StepMicroTick(dx, dy, emit);
            if (dx < -32767 || dx > 32767 || dy < -32767 || dy > 32767) {
                badOutputs.fetch_add(1, std::memory_order_relaxed);
            }
        }
        writer.join();
        CHECK(badOutputs.load() == 0);
        backend.Shutdown();
    }
}

// ============================================================================
// Property 8 (C49, C50, C51): TargetPipeline SwitchingFeel robustness against
// +Inf dwell, backward clock jitter, and huge finite ramp duration.
// ============================================================================
void Prop_TargetPipeline_CrossoverInfDwell_PostKillBackwardClock_And_RampExtremeDuration() {
    using namespace OW::TargetPipeline;
    using namespace OW::Remake;

    // 1. C49: CrossoverRejectionTracker with +Inf / NaN / 1e30f dwellMs
    {
        CrossoverRejectionTracker tracker{};
        SwitchingFeelConfig cfg{};
        cfg.crossoverRejectionEnabled = true;
        cfg.crossoverMinDwellMs = 90.0f;
        CHECK(tracker.ObserveAndShouldReject(
            500ULL, 1ULL, 1000ULL, false, true, 60.0f, 0.1f, cfg));

        const float badDwells[] = {
            std::numeric_limits<float>::infinity(),
            -std::numeric_limits<float>::infinity(),
            std::numeric_limits<float>::quiet_NaN(),
            1e30f, -100.0f
        };
        for (float d : badDwells) {
            cfg.crossoverMinDwellMs = d;
            CHECK(!tracker.HasRecentRejection(1000ULL + 5001ULL, cfg));
            CHECK(!tracker.WithinBriefOcclusionGrace(1000ULL + 5001ULL, 1000ULL, cfg));
            CHECK(tracker.HasRecentRejection(1050ULL, cfg));
            CHECK(tracker.WithinBriefOcclusionGrace(1050ULL, 1000ULL, cfg));
        }

        // C60a: ObserveAndShouldReject with huge finite dwell (1e30f) MUST clamp <= 5000ms
        CrossoverRejectionTracker dwellTracker{};
        cfg.crossoverMinDwellMs = 1e30f;
        uint64_t tMs = 2000ULL;
        CHECK(dwellTracker.ObserveAndShouldReject(601ULL, 1ULL, tMs, false, true, 60.0f, 0.1f, cfg));
        for (int step = 0; step < 30; ++step) {
            tMs += 200ULL; // keep within kStaleEntryGapMs (250ms) until total dwell = 6000ms > 5000ms
            (void)dwellTracker.ObserveAndShouldReject(601ULL, 1ULL, tMs, false, true, 60.0f, 0.1f, cfg);
        }
        CHECK(!dwellTracker.ObserveAndShouldReject(601ULL, 1ULL, tMs + 100ULL, false, true, 60.0f, 0.1f, cfg));
    }

    // 2. C50 & C60b: PostKillSwitchWindow preserves active window on backward clock jitter AND clamps 1e30f <= 5000ms
    {
        PostKillSwitchWindow win{};
        win.NotifyTargetKilled(77ULL, 5000ULL, 180.0f);
        CHECK(win.IsActive(5000ULL));
        CHECK(win.IsActive(4995ULL));
        CHECK(win.EvaluateCandidate(4995ULL, 0.1f, 0.1f, 0.1f) == PostKillSwitchWindow::Verdict::HoldWindow);
        CHECK(win.IsActive(5100ULL));
        CHECK(!win.IsActive(5180ULL));
        CHECK(win.EvaluateCandidate(5180ULL, 0.1f, 0.1f, 0.1f) == PostKillSwitchWindow::Verdict::AllowNormal);

        // C60b: huge finite postKillSwitchWindowMs = 1e30f MUST clamp <= 5000ms
        win.NotifyTargetKilled(78ULL, 6000ULL, 1e30f);
        CHECK(win.IsActive(6000ULL + 4999ULL));
        CHECK(!win.IsActive(6000ULL + 5000ULL));
    }

    // 3. C51: TargetAcquireRampController clamps extreme finite duration <= 2000ms
    {
        TargetAcquireRampController ramp{};
        SwitchingFeelConfig cfg{};
        cfg.rampInAutoMs = 1e30f;
        ramp.TriggerRamp(10ULL, 1ULL, false, cfg);
        CHECK(ramp.DurationMs() <= 2000.0f);
        float prevGain = 0.0f;
        for (int i = 0; i < 60; ++i) {
            const float g = ramp.Step(10ULL, 1ULL, OW::TransitionKind::Hold, false, 0.05f, cfg);
            CHECK(std::isfinite(g) && g >= prevGain - 1e-6f && g <= 1.0f);
            prevGain = g;
        }
        CHECK(prevGain == 1.0f && !ramp.IsRamping());
    }
}

// ============================================================================
// Property 9 (C48): FerrumSession::OnAxesLine saturating extreme clamp.
// ============================================================================
void Prop_FerrumAxesParse_ExtremeClamp() {
    using namespace V2::Output;

    FerrumSession session{};
    session.OnPhysicalMotionStreamChanged(true);

    Transport1kHzSelfTestAccess::FeedFerrumAxes(session, "Axes(99999999,-99999999,0)");
    int dx = 0, dy = 0;
    CHECK(session.DrainPhysicalMotion(dx, dy));
    CHECK(dx == 32767 && dy == -32767);

    for (int i = 0; i < 1000; ++i) {
        Transport1kHzSelfTestAccess::FeedFerrumAxes(session, "Axes(32767,-32767,0)");
    }
    CHECK(session.DrainPhysicalMotion(dx, dy));
    CHECK(dx == 32767 && dy == -32767);

    Transport1kHzSelfTestAccess::FeedFerrumAxes(session, "Axes(abc,def,0)");
    CHECK(session.DrainPhysicalMotion(dx, dy));
    CHECK(dx == 0 && dy == 0);
}

} // namespace

int main() {
    Prop_BehaviorPreset_NormalizationIdempotence_And_KernelMutualExclusion();
    Prop_Q16_And_EdSinePitch_Boundedness_NearWindowHugeValues_And_Monotonicity();
    Prop_BehaviorBoneResolver_SafeEnvelope_LimbExclusion_NaN_And_TeleportSuppression();
    Prop_KinematicTail_HermiteAnalyticCap_Fence_ZeroMinRate_And_MicroBucketFiniteness();
    Prop_GhostAndPureTrigger_ZeroSignFlip_IdleCarry_DeadStream_And_Clamp();
    Prop_UnifiedAimExecutor_WrapAngleO1_HorizontalLock_And_InstanceIsolation();
    Prop_AbCurves_SeqlockConcurrency_MockSoftFadeToMicroFollow_And_BoundedSettle();
    Prop_TargetPipeline_CrossoverInfDwell_PostKillBackwardClock_And_RampExtremeDuration();
    Prop_FerrumAxesParse_ExtremeClamp();

    if (g_failures != 0) {
        std::cerr << "[RemakeInvariantsPropertySelfTest] FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }
    std::cout << "[RemakeInvariantsPropertySelfTest] ALL 9 PROPERTY SUITES PASSED (I19-I26, C38-C62).\n";
    return 0;
}
