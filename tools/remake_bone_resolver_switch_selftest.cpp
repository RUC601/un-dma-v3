#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

#include "Features/aim/BehaviorBoneResolver.hpp"
#include "Features/aim/tactical/TacticalPolicyEngine.hpp"
#include "Game/AimArchitecture.hpp"
#include "Game/BehaviorPreset.hpp"
#include "Game/BoneSlots.hpp"
#include "Game/HeroGeometrySpec.hpp"
#include "Game/TargetHitWindow.hpp"
#include "Game/TargetPipeline.hpp"
#include "Game/WeaponCharge.hpp"
#include "Game/WeaponSpec.hpp"

Memory::~Memory() = default;

namespace UI::Preferences {
int ActiveVisibilityMode() noexcept { return 3; } // Mode 3 HybridEmbree first-class
int ActiveRayBackend() noexcept { return 1; }     // Hybrid
} // namespace UI::Preferences

namespace {

int g_failures = 0;

void Check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

OW::Vector3 Normalize(const OW::Vector3& v) {
    const float len = v.Size();
    return len > 1e-6f ? (v / len) : OW::Vector3{0.0f, 0.0f, 1.0f};
}

// Builds a realistic standing/striding humanoid c_entity with skeleton bones AND native hitbox shapes.
OW::c_entity MakeHumanoidTarget(const OW::Vector3& rootPos,
                                float strideSpreadX = 0.14f,
                                float strideZ = 0.0f,
                                float hp = 200.0f,
                                uint64_t heroId = OW::eHero::HERO_SOLDIER76) {
    OW::c_entity ent{};
    ent.address = 0x100000ULL;
    ent.roster_key = 0xCAFE0001ULL;
    ent.actor_generation = 1;
    ent.VelocityBase = 0x200000ULL;
    ent.skeleton_revision = 42;
    ent.HeroID = heroId;
    ent.Team = true; // Enemy
    ent.Alive = true;
    ent.Vis = true;
    ent.PlayerHealth = hp;
    ent.PlayerHealthMax = 200.0f;
    ent.pos = rootPos;

    // 16 canonical render slots:
    // 0=Head, 1=Neck, 2=Chest, 3=Pelvis, 4=LShoulder, 5=RShoulder, 6=LElbow, 7=RElbow,
    // 8=LKnee, 9=RKnee, 10=LShank, 11=RShank, 12=LHand, 13=RHand, 14=LFoot, 15=RFoot
    auto setSlot = [&](std::size_t slot, const OW::Vector3& offset) {
        ent.skeleton_bones[slot] = rootPos + offset;
        ent.skeleton_bone_valid[slot] = true;
    };

    setSlot(0,  { 0.00f, 1.65f, 0.00f }); // Head
    setSlot(1,  { 0.00f, 1.48f, 0.00f }); // Neck
    setSlot(2,  { 0.00f, 1.26f, 0.00f }); // Chest
    setSlot(3,  { 0.00f, 0.96f, 0.00f }); // Pelvis
    setSlot(4,  {-0.26f, 1.40f, 0.00f }); // L Shoulder
    setSlot(5,  { 0.26f, 1.40f, 0.00f }); // R Shoulder
    setSlot(6,  {-0.42f, 1.18f, 0.00f }); // L Elbow
    setSlot(7,  { 0.42f, 1.18f, 0.00f }); // R Elbow
    setSlot(8,  {-strideSpreadX, 0.52f,  strideZ }); // L Knee
    setSlot(9,  { strideSpreadX, 0.52f, -strideZ }); // R Knee
    setSlot(10, {-strideSpreadX, 0.28f,  strideZ * 1.2f }); // L Shank
    setSlot(11, { strideSpreadX, 0.28f, -strideZ * 1.2f }); // R Shank
    setSlot(12, {-0.56f, 1.00f, 0.00f }); // L Hand
    setSlot(13, { 0.56f, 1.00f, 0.00f }); // R Hand
    setSlot(14, {-strideSpreadX, 0.06f,  strideZ * 1.4f }); // L Foot
    setSlot(15, { strideSpreadX, 0.06f, -strideZ * 1.4f }); // R Foot

    ent.head_pos = ent.skeleton_bones[0];
    ent.neck_pos = ent.skeleton_bones[1];
    ent.chest_pos = ent.skeleton_bones[2];

    // Populate fresh NativeHitboxes::Sample matching skeleton pose so NativeHitWindowScore works.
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
    addShape(OW::BONE_L_KNEE, {-strideSpreadX * 0.8f, 0.92f, 0.0f}, {-strideSpreadX, 0.52f, strideZ}, 0.12f);
    addShape(OW::BONE_R_KNEE, { strideSpreadX * 0.8f, 0.92f, 0.0f}, { strideSpreadX, 0.52f, -strideZ}, 0.12f);
    addShape(OW::BONE_L_SHANK, {-strideSpreadX, 0.52f, strideZ}, {-strideSpreadX, 0.06f, strideZ * 1.4f}, 0.10f);
    addShape(OW::BONE_R_SHANK, { strideSpreadX, 0.52f, -strideZ}, { strideSpreadX, 0.06f, -strideZ * 1.4f}, 0.10f);
    return ent;
}

OW::TargetSolution MakeMode3Solution(const OW::c_entity& ent,
                                     uint32_t worldClearMask,
                                     uint32_t barrierClearMask,
                                     OW::AimPriority prio = OW::AimPriority::HeadThenBody,
                                     OW::HitAcceptance accept = OW::HitAcceptance::AnyValidHitbox,
                                     int guidanceBoneId = OW::BONE_HEAD) {
    OW::TargetSolution sol{};
    sol.valid = true;
    sol.tier = OW::VisibilityTier::Engageable;
    sol.transition = OW::TransitionKind::Hold;
    sol.entityIndex = 0;
    sol.entityKey = ent.roster_key;
    sol.actorGeneration = ent.actor_generation;
    sol.entitySnapshot = ent;
    sol.aimPriority = prio;
    sol.hitAcceptance = accept;
    sol.guidanceBoneId = guidanceBoneId;
    sol.rawGuidancePoint = ent.head_pos;
    sol.predictedGuidancePoint = ent.head_pos;
    sol.guidanceAimPoint = ent.head_pos;
    sol.acceptanceMask = OW::kSkeletonBoneAllMask;
    sol.worldClearSlotMask = worldClearMask;
    sol.barrierClearSlotMask = barrierClearMask;
    const uint32_t eff = sol.effectiveClearSlotMask();
    sol.coreOccluded = (eff != 0u) && ((eff & OW::kCoreRenderSlotMask) == 0u);
    sol.effectiveHitWindow = 0.16f;
    sol.nativeHitWindow.projectileRadius = 0.07f;
    sol.nativeHitWindow.hitboxScalePercent = 100.0f;
    sol.visibilityPolicy = OW::VisibilityPolicy::HybridEmbreeWorldAndBarrier;
    sol.visibilityCapabilities = OW::ResolveModeVisibilityCapabilities(sol.visibilityPolicy);
    sol.barrierPolicy = OW::BarrierPolicy::WaitBarrierDrop;
    sol.ray.actor = OW::RayDecisionStatus::Hit;
    sol.ray.world = OW::RayDecisionStatus::Clear;
    sol.ray.barrier = OW::RayDecisionStatus::Clear;
    sol.ray.barrierCheckRequired = true;
    sol.ray.ageMs = 2;
    sol.ray.barrierAgeMs = 2;
    return sol;
}

// ============================================================================
// 1. ContinuousAnchorResolver (Zarya Beam Tracking + Legs + Anti-Drift + Transition)
// ============================================================================
void TestContinuousAnchorZaryaTracking() {
    std::cout << "[TEST 1] ContinuousAnchorResolver (Zarya beam, passive legs, stride, anti-drift, 60-100ms transition)\n";
    using namespace OW;
    using namespace OW::Remake;

    const auto presets = MakeBuiltInBehaviorPresets();
    const BehaviorPreset& zaryaPreset = presets[kBuiltInPresetBeamTrack];
    Check(zaryaPreset.bonePolicy.continuousAnchorEnabled, "Zarya preset has continuousAnchorEnabled");
    Check(zaryaPreset.bonePolicy.yRecenterTauMs >= 10000.0f, "Zarya preset has near-zero Y recenter stiffness");

    const Vector3 camPos{0.0f, 1.50f, 0.0f};
    const Vector3 targetRoot{0.0f, 0.0f, 10.0f};
    c_entity ent = MakeHumanoidTarget(targetRoot, 0.14f, 0.0f, 200.0f);
    TargetSolution sol = MakeMode3Solution(
        ent, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask, AimPriority::BodyCenter);

    // 1a. Active start lock from outside near feet MUST NOT lock onto feet for non-explosive weapon.
    {
        BehaviorBoneResolver resolver{};
        BoneResolverInput in{};
        in.solution = sol;
        in.bonePolicy = zaryaPreset.bonePolicy;
        in.cameraPos = camPos;
        // Aimed 0.4m below left foot (outside body, near feet)
        in.viewForward = Normalize(Vector3{-0.14f, -0.35f, 10.0f} - camPos);
        in.isBeamOrNonHeadshotWeapon = true;
        in.isSplashOrExplosiveWeapon = false;
        in.dtSec = 0.004f;
        const auto out = resolver.Resolve(BehaviorKind::Tracking, in);
        Check(out.valid && out.continuousAnchorUsed, "1a: ContinuousAnchor resolved");
        Check(!out.passiveLowerBodyCaught, "1a: Non-explosive weapon MUST NOT active-start lock onto feet/legs");
        Check(out.rawAnchorPoint.Y >= 0.90f && out.rawAnchorPoint.Y <= 1.55f,
              "1a: Initial active lock lands on core trunk (Pelvis..Neck)");
    }

    // 1b. Splash/explosive weapon CAN actively start on lower body / feet.
    {
        BehaviorBoneResolver resolver{};
        BoneResolverInput in{};
        in.solution = sol;
        in.bonePolicy = zaryaPreset.bonePolicy;
        in.cameraPos = camPos;
        in.viewForward = Normalize(Vector3{-0.14f, -0.35f, 10.0f} - camPos);
        in.isSplashOrExplosiveWeapon = true;
        in.dtSec = 0.004f;
        const auto out = resolver.Resolve(BehaviorKind::Tracking, in);
        Check(out.valid && out.passiveLowerBodyCaught, "1b: Explosive weapon permits lower-body/foot start lock");
    }

    // 1c. Human slides crosshair down onto left thigh -> passive catch + handDwellFreeze + no yank back on beam!
    BehaviorBoneResolver zaryaResolver{};
    {
        BoneResolverInput in{};
        in.solution = sol;
        in.bonePolicy = zaryaPreset.bonePolicy;
        in.cameraPos = camPos;
        in.viewForward = Normalize(ent.chest_pos - camPos);
        in.isBeamOrNonHeadshotWeapon = true;
        in.dtSec = 0.005f;
        const auto initOut = zaryaResolver.Resolve(BehaviorKind::Tracking, in);
        Check(initOut.valid && !initOut.passiveLowerBodyCaught, "1c: Initial lock on chest");

        // Now player actively drags crosshair onto left thigh (Pelvis->LKnee midpoint)
        const Vector3 leftThighMid = (ent.skeleton_bones[3] + ent.skeleton_bones[8]) * 0.5f;
        in.humanActiveDrag = true;
        in.humanResidualNormDeg = 0.40f;
        in.viewForward = Normalize(Vector3{-0.13f, leftThighMid.Y, 10.0f} - camPos);
        const auto legOut = zaryaResolver.Resolve(BehaviorKind::Tracking, in);
        Check(legOut.passiveLowerBodyCaught, "1c: Passive lower-body catch engages on left thigh");
        Check(legOut.activeCapsule == AnchorCapsuleId::LeftUpperLeg, "1c: Caught strictly on LeftUpperLeg capsule");
        Check(legOut.dwellFreezeRemainingMs > 300.0f, "1c: handDwellFreezeMs activated after manual slide");

        // Advance 600ms with no human drag -> beam Y stiffness (~0) keeps anchor on left thigh!
        in.humanActiveDrag = false;
        in.humanResidualNormDeg = 0.0f;
        BoneResolverOutput afterHold{};
        for (int i = 0; i < 120; ++i) {
            afterHold = zaryaResolver.Resolve(BehaviorKind::Tracking, in);
        }
        Check(afterHold.activeCapsule == AnchorCapsuleId::LeftUpperLeg,
              "1c: Beam weapon with high yRecenterTauMs stays on passive leg without yanking to chest");

        // 1d. Enemy leaps/strides wide apart (left knee at x=-0.38, right knee at x=+0.38):
        //     anchor MUST follow left thigh and NEVER fall into empty crotch gap (x ~ 0)!
        c_entity striding = MakeHumanoidTarget(targetRoot + Vector3{0.0f, 0.35f, 0.0f}, 0.38f, 0.25f, 200.0f);
        in.solution = MakeMode3Solution(
            striding, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask, AimPriority::BodyCenter);
        const auto strideOut = zaryaResolver.Resolve(BehaviorKind::Tracking, in);
        Check(strideOut.activeCapsule == AnchorCapsuleId::LeftUpperLeg,
              "1d: Anchor remains attached to LeftUpperLeg during jump/stride");
        Check(strideOut.rawAnchorPoint.X < -0.18f,
              "1d: Resolved point stays strictly inside left leg capsule (no crotch gap fall-through)");
    }

    // 1e. Inward safe envelope (~75% radius) check: dragging to 98% of capsule edge clamps inward.
    {
        BehaviorBoneResolver envResolver{};
        BoneResolverInput in{};
        in.solution = sol;
        in.bonePolicy = zaryaPreset.bonePolicy;
        in.bonePolicy.safeEnvelopeRadiusScale = 0.75f;
        in.cameraPos = camPos;
        in.viewForward = Normalize(ent.chest_pos - camPos);
        in.isBeamOrNonHeadshotWeapon = true;
        in.dtSec = 0.005f;
        (void)envResolver.Resolve(BehaviorKind::Tracking, in);

        // Drag crosshair to +0.195m off chest center (chest radius is 0.20m -> 97.5% edge)
        in.humanActiveDrag = true;
        in.viewForward = Normalize((ent.chest_pos + Vector3{0.195f, 0.0f, 0.0f}) - camPos);
        const auto edgeOut = envResolver.Resolve(BehaviorKind::Tracking, in);
        const float radialDist = std::fabs(edgeOut.rawAnchorPoint.X - ent.chest_pos.X);
        Check(radialDist <= 0.20f * 0.75f + 0.015f,
              "1e: Inward safe envelope clamps anchor strictly inside ~75% capsule radius");
    }

    // 1f. Anti-drift invariant: pure tracking with 4-deg lag MUST NOT drift anchor backward.
    {
        BehaviorBoneResolver driftResolver{};
        BoneResolverInput in{};
        in.bonePolicy = zaryaPreset.bonePolicy;
        in.cameraPos = camPos;
        in.isBeamOrNonHeadshotWeapon = true;
        in.dtSec = 0.005f;

        // Initial lock dead center on chest
        in.solution = MakeMode3Solution(
            MakeHumanoidTarget(Vector3{0.0f, 0.0f, 10.0f}),
            kAllActiveRenderSlotMask, kAllActiveRenderSlotMask, AimPriority::BodyCenter);
        in.viewForward = Normalize(in.solution.entitySnapshot.chest_pos - camPos);
        const auto startOut = driftResolver.Resolve(BehaviorKind::Tracking, in);
        const float initialLocalOffsetX = startOut.rawAnchorPoint.X - in.solution.entitySnapshot.chest_pos.X;

        // Target strafes +X at 6 m/s for 60 frames (300ms); crosshair lags 0.7m (~4 deg) behind,
        // while humanActiveDrag == false!
        in.humanActiveDrag = false;
        for (int step = 1; step <= 60; ++step) {
            const float x = 6.0f * (step * in.dtSec);
            c_entity moving = MakeHumanoidTarget(Vector3{x, 0.0f, 10.0f});
            in.solution = MakeMode3Solution(
                moving, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask, AimPriority::BodyCenter);
            // Crosshair lags 0.7m behind moving chest
            in.viewForward = Normalize((moving.chest_pos - Vector3{0.70f, 0.0f, 0.0f}) - camPos);
            const auto stepOut = driftResolver.Resolve(BehaviorKind::Tracking, in);
            const float localOffX = stepOut.rawAnchorPoint.X - moving.chest_pos.X;
            Check(std::fabs(localOffX - initialLocalOffsetX) < 0.02f,
                  "1f: Pure tracking lag causes ZERO anchor drift");
        }
    }

    // 1g. Cross-capsule local-space transition (60-100ms) on occlusion / BoneFallback:
    {
        BehaviorBoneResolver transResolver{};
        BoneResolverInput in{};
        in.bonePolicy = zaryaPreset.bonePolicy;
        in.bonePolicy.boneTransitionMs = 80.0f;
        in.cameraPos = camPos;
        in.isBeamOrNonHeadshotWeapon = false;
        in.dtSec = 0.010f; // 10ms steps

        // Start locked on Head (HeadOnly/HeadThenBody)
        c_entity e0 = MakeHumanoidTarget(Vector3{0.0f, 0.0f, 10.0f});
        in.solution = MakeMode3Solution(
            e0, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask, AimPriority::HeadThenBody);
        in.viewForward = Normalize(e0.head_pos - camPos);
        const auto headOut = transResolver.Resolve(BehaviorKind::Tracking, in);
        Check(headOut.activeCapsule == AnchorCapsuleId::Head, "1g: Started on Head");

        // Suddenly Head, Neck, Chest become occluded; ONLY Pelvis (slot 3) is clear while target moves +X!
        const uint32_t pelvisOnlyMask = (1u << 3);
        float prevY = headOut.rawAnchorPoint.Y;
        float maxSingleStepY = 0.0f;
        bool sawTransitioning = false;
        BoneResolverOutput finalOut{};
        for (int step = 1; step <= 10; ++step) { // 100ms total > 80ms transition
            c_entity moved = MakeHumanoidTarget(Vector3{0.05f * step, 0.0f, 10.0f});
            in.solution = MakeMode3Solution(
                moved, pelvisOnlyMask, pelvisOnlyMask, AimPriority::HeadThenBody);
            in.solution.transition = (step == 1) ? TransitionKind::BoneFallback : TransitionKind::Hold;
            finalOut = transResolver.Resolve(BehaviorKind::Tracking, in);
            if (step < 8 && finalOut.crossCapsuleTransitioning)
                sawTransitioning = true;
            const float dy = std::fabs(finalOut.rawAnchorPoint.Y - prevY);
            if (dy > maxSingleStepY) maxSingleStepY = dy;
            prevY = finalOut.rawAnchorPoint.Y;
        }
        Check(sawTransitioning, "1g: Cross-capsule local transition active during 80ms window");
        Check(!finalOut.crossCapsuleTransitioning, "1g: Transition completed cleanly after 80-100ms");
        Check(maxSingleStepY < 0.20f, "1g: Smooth C1 transition with no instantaneous step jump");
        Check(std::fabs(finalOut.rawAnchorPoint.X - (0.05f * 10)) < 0.05f,
              "1g: Local-space transition tracked live target movement during blend");
        Check(finalOut.rawAnchorPoint.Y < 1.15f,
              "1g: Converged into visible Pelvis region certified by effectiveClearSlotMask()");
    }
}

// ============================================================================
// 2. PrecisionCoreResolver (Flick / MagneticTrigger: Arm Exclusion + Leak-Shot + Execute)
// ============================================================================
void TestPrecisionCoreArmExclusionAndAllowances() {
    std::cout << "[TEST 2] PrecisionCoreResolver (Flick/Magnetic arm exclusion, coreOccluded leak-shot, execute HP)\n";
    using namespace OW;
    using namespace OW::Remake;

    const auto presets = MakeBuiltInBehaviorPresets();
    const BehaviorPreset& flickPreset = presets[kBuiltInPresetSniperFlick];
    Check(flickPreset.bonePolicy.excludeLimbsByDefault, "Sniper-Flick excludes limbs by default");
    Check(flickPreset.bonePolicy.allowLimbsOnLeakShot, "Sniper-Flick allows leak-shot limbs");
    Check(flickPreset.bonePolicy.allowLimbsOnExecuteHp, "Sniper-Flick allows execute HP limbs");

    const Vector3 camPos{0.0f, 1.50f, 0.0f};
    c_entity ent = MakeHumanoidTarget(Vector3{0.0f, 0.0f, 10.0f}, 0.14f, 0.0f, 200.0f);

    // 2a. Normal visible enemy (HP=200, core clear): sweeping across Left Hand MUST NOT fire!
    {
        TargetSolution sol = MakeMode3Solution(
            ent, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask,
            AimPriority::HeadThenBody, HitAcceptance::AnyValidHitbox, BONE_HEAD);
        sol.targetExecuteEligible = false;

        BehaviorBoneResolver resolver{};
        BoneResolverInput in{};
        in.solution = sol;
        in.bonePolicy = flickPreset.bonePolicy;
        in.cameraPos = camPos;
        in.userAllowedBoneMask = kSkeletonBoneAllMask;

        const auto out = resolver.Resolve(BehaviorKind::Flick, in);
        Check(out.valid, "2a: PrecisionCore resolved");
        Check(out.resolvedBoneId == BONE_HEAD, "2a: Guidance pulls directly to highest-value visible core (Head)");
        Check(out.limbsExcludedFromFire, "2a: Limbs excluded from fire acceptance by default");
        Check((out.fireAcceptanceMask & TargetPipeline::kLimbBoneMask) == 0u,
              "2a: fireAcceptanceMask has zero limb bits");

        // Evaluate actual InCandidateHitWindow when crosshair sweeps across enemy Left Hand vs Head
        TargetCandidate cand = sol.ToCandidate();
        cand.acceptanceMask = out.fireAcceptanceMask;
        const Vector3 toHand = Normalize(ent.skeleton_bones[12] - camPos);
        const Vector3 handEuler = HitWindowEulerFromDirection(toHand);
        const Vector3 toHead = Normalize(ent.head_pos - camPos);
        const Vector3 headEuler = HitWindowEulerFromDirection(toHead);

        const bool armHit = InCandidateHitWindow(cand, handEuler, headEuler, camPos, cand.aimPoint, out.fireAcceptanceMask);
        const bool headHit = InCandidateHitWindow(cand, headEuler, headEuler, camPos, cand.aimPoint, out.fireAcceptanceMask);
        Check(!armHit, "2a: Sweeping across enemy hand/arm MUST NOT trigger premature fire!");
        Check(headHit, "2a: Crosshair on Head triggers fire cleanly");
    }

    // 2b. Leak-shot: core occluded (slots 0..3 occluded), ONLY Left Shoulder (slot 4) & Left Hand (slot 12) clear!
    {
        const uint32_t exposedArmMask = (1u << 4) | (1u << 12);
        TargetSolution sol = MakeMode3Solution(
            ent, exposedArmMask, exposedArmMask,
            AimPriority::HeadThenBody, HitAcceptance::AnyValidHitbox, BONE_L_SHOULDER);
        sol.rawGuidancePoint = ent.skeleton_bones[4];
        sol.predictedGuidancePoint = ent.skeleton_bones[4];
        sol.guidanceAimPoint = ent.skeleton_bones[4];
        Check(sol.coreOccluded, "2b: coreOccluded is true when slots 0..3 are occluded");

        BehaviorBoneResolver resolver{};
        BoneResolverInput in{};
        in.solution = sol;
        in.bonePolicy = flickPreset.bonePolicy;
        in.cameraPos = camPos;
        in.userAllowedBoneMask = kSkeletonBoneAllMask;

        const auto out = resolver.Resolve(BehaviorKind::MagneticTrigger, in);
        Check(out.valid && out.limbsAllowedByLeakShot, "2b: Leak-shot permits exposed limbs");
        Check(out.resolvedBoneId == BONE_L_SHOULDER, "2b: Guidance resolves to exposed Left Shoulder (not occluded core)");
        Check((out.fireAcceptanceMask & kSkeletonBoneShoulders) != 0u, "2b: Shoulder bit permitted in fire mask");
        Check((out.fireAcceptanceMask & kSkeletonBoneFeet) == 0u, "2b: Occluded feet NOT added to fire mask");

        TargetCandidate cand = sol.ToCandidate();
        cand.acceptanceMask = out.fireAcceptanceMask;
        const Vector3 toLShoulder = Normalize(ent.skeleton_bones[4] - camPos);
        const Vector3 lShoulderEuler = HitWindowEulerFromDirection(toLShoulder);
        const Vector3 toRHand = Normalize(ent.skeleton_bones[13] - camPos);
        const Vector3 rHandEuler = HitWindowEulerFromDirection(toRHand);

        Check(InCandidateHitWindow(cand, lShoulderEuler, lShoulderEuler, camPos, cand.aimPoint, out.fireAcceptanceMask),
              "2b: Exposed Left Shoulder accepted for leak-shot fire");
        Check(!InCandidateHitWindow(cand, rHandEuler, lShoulderEuler, camPos, cand.aimPoint, out.fireAcceptanceMask),
              "2b: Occluded Right Hand remains rejected");
    }

    // 2c. Execute HP: Cassidy primary body damage (70) >= enemy HP (50) -> limbs permitted for execute finish!
    {
        const float cassidyBodyDmg = TargetPipeline::EstimateWeaponSingleShotBodyDamage(eHero::HERO_CASSIDY, 0);
        Check(cassidyBodyDmg >= 70.0f, "2c: Cassidy single-shot body damage >= 70");
        c_entity lowHpEnt = MakeHumanoidTarget(Vector3{0.0f, 0.0f, 10.0f}, 0.14f, 0.0f, 50.0f);
        TargetSolution sol = MakeMode3Solution(
            lowHpEnt, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask,
            AimPriority::HeadThenBody, HitAcceptance::AnyValidHitbox, BONE_HEAD);
        sol.targetExecuteEligible = TargetPipeline::IsTargetExecuteEligible(true, lowHpEnt.PlayerHealth, cassidyBodyDmg);
        Check(sol.targetExecuteEligible, "2c: 50 HP enemy is execute-eligible for Cassidy");

        BehaviorBoneResolver resolver{};
        BoneResolverInput in{};
        in.solution = sol;
        in.bonePolicy = flickPreset.bonePolicy;
        in.cameraPos = camPos;
        in.userAllowedBoneMask = kSkeletonBoneAllMask;

        const auto out = resolver.Resolve(BehaviorKind::Flick, in);
        Check(out.resolvedBoneId == BONE_HEAD, "2c: Guidance still pulls to core (Head) even in execute HP");
        Check(out.limbsAllowedByExecute, "2c: Limbs allowed in fire acceptance for execute HP");
        Check((out.fireAcceptanceMask & kSkeletonBoneHands) != 0u, "2c: Hand group enabled for execute finish");

        TargetCandidate cand = sol.ToCandidate();
        cand.acceptanceMask = out.fireAcceptanceMask;
        const Vector3 toLHand = Normalize(lowHpEnt.skeleton_bones[12] - camPos);
        const Vector3 handEuler = HitWindowEulerFromDirection(toLHand);
        const Vector3 toHead = Normalize(lowHpEnt.head_pos - camPos);
        const Vector3 headEuler = HitWindowEulerFromDirection(toHead);
        Check(InCandidateHitWindow(cand, handEuler, headEuler, camPos, cand.aimPoint, out.fireAcceptanceMask),
              "2c: Sweeping exposed hand executes low-HP enemy");
    }

    // 2d. NearestHitbox Stage 2 picked a limb (BONE_L_HAND) while core is clear:
    //     PrecisionCoreResolver resolves BONE_HEAD and excludes limbs; overriding effective.boneId
    //     prevents InAllowedAimHitWindow from re-injecting BONE_L_HAND!
    {
        TargetSolution sol = MakeMode3Solution(
            ent, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask,
            AimPriority::NearestHitbox, HitAcceptance::AnyValidHitbox, BONE_L_HAND);
        sol.rawGuidancePoint = ent.skeleton_bones[12];
        sol.predictedGuidancePoint = ent.skeleton_bones[12];
        sol.guidanceAimPoint = ent.skeleton_bones[12];
        sol.targetExecuteEligible = false;

        BehaviorBoneResolver resolver{};
        BoneResolverInput in{};
        in.solution = sol;
        in.bonePolicy = flickPreset.bonePolicy;
        in.cameraPos = camPos;
        in.userAllowedBoneMask = kSkeletonBoneAllMask;

        const auto out = resolver.Resolve(BehaviorKind::Flick, in);
        Check(out.valid && out.resolvedBoneId == BONE_HEAD && out.limbsExcludedFromFire,
              "2d: PrecisionCore overrides Stage 2 NearestHitbox limb to visible Head");

        TargetCandidate cand = sol.ToCandidate();
        cand.acceptanceMask = out.fireAcceptanceMask;
        cand.boneId = out.resolvedBoneId; // Matches EvaluateTrueCandidateHitWindow(resolvedBoneIdOverride)
        const Vector3 toHand = Normalize(ent.skeleton_bones[12] - camPos);
        const Vector3 handEuler = HitWindowEulerFromDirection(toHand);
        const Vector3 toHead = Normalize(ent.head_pos - camPos);
        const Vector3 headEuler = HitWindowEulerFromDirection(toHead);
        Check(!InCandidateHitWindow(cand, handEuler, headEuler, camPos, cand.aimPoint, out.fireAcceptanceMask),
              "2d: Sweeping Stage 2 limb bone (L_HAND) MUST NOT fire once Stage 3 excludes limbs");
        Check(InCandidateHitWindow(cand, headEuler, headEuler, camPos, cand.aimPoint, out.fireAcceptanceMask),
              "2d: Head remains accepted for fire");
    }
}

// ============================================================================
// 3. TwoStageBoneResolver (Flick2nd: No Premature Stop + Smooth Head Refinement)
// ============================================================================
void TestTwoStageFlick2ndResolver() {
    std::cout << "[TEST 3] TwoStageBoneResolver (Flick2nd outer torso stage -> head refinement)\n";
    using namespace OW;
    using namespace OW::Remake;

    const auto presets = MakeBuiltInBehaviorPresets();
    const BehaviorPreset& f2Preset = presets[kBuiltInPresetFlick2ndHead];
    const Vector3 camPos{0.0f, 1.50f, 0.0f};
    c_entity ent = MakeHumanoidTarget(Vector3{0.0f, 0.0f, 10.0f});
    TargetSolution sol = MakeMode3Solution(
        ent, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask,
        AimPriority::HeadThenBody, HitAcceptance::AnyValidHitbox, BONE_HEAD);

    BehaviorBoneResolver resolver{};
    BoneResolverInput in{};
    in.solution = sol;
    in.bonePolicy = f2Preset.bonePolicy;
    in.cameraPos = camPos;
    in.hasViewMatrix = false; // Use headless 3D angular box check
    in.flick2ndTriggerGate = true;
    in.flick2ndInnerSmoothScale = f2Preset.flick2ndInnerSmoothScale;
    in.flick2ndInnerPlanner = f2Preset.flick2ndInnerPlanner;
    in.dtSec = 0.010f;

    // 3a. Crosshair 5 deg away from torso -> outer stage, torsoReached == false, NO premature stopAssistInsideHitbox!
    in.viewForward = Normalize(Vector3{0.90f, 1.26f, 10.0f} - camPos);
    const auto outerOut = resolver.Resolve(BehaviorKind::Flick2nd, in);
    Check(outerOut.twoStageActive, "3a: TwoStage active");
    Check(!outerOut.twoStageTorsoReached, "3a: torsoReached is false outside torso");
    Check(!outerOut.twoStageTriggerOpen, "3a: Trigger gated closed before torsoReached");
    Check(!outerOut.allowStopAssistInsideHitbox, "3a: Premature stopAssistInsideHitbox FORBIDDEN before torsoReached");
    Check(outerOut.resolvedBoneId != BONE_HEAD, "3a: Outer stage pulls to visible torso core");

    // 3b. Crosshair enters torso -> torsoReached latched, inner stage blends smoothly to visible Head!
    in.viewForward = Normalize(ent.chest_pos - camPos);
    const auto inner1 = resolver.Resolve(BehaviorKind::Flick2nd, in);
    Check(inner1.twoStageTorsoReached, "3b: torsoReached latched upon entering torso");
    Check(inner1.twoStageInnerStage, "3b: Transitioned to inner head stage");
    Check(inner1.twoStageTriggerOpen, "3b: Trigger gate opened after torsoReached");
    Check(inner1.allowStopAssistInsideHitbox, "3b: stopAssistInsideHitbox allowed after torsoReached");
    Check(inner1.limbsExcludedFromFire, "3b: Flick2nd excludes limbs from fire acceptance by default");

    BoneResolverOutput innerFinal = inner1;
    for (int i = 0; i < 12; ++i) {
        innerFinal = resolver.Resolve(BehaviorKind::Flick2nd, in);
    }
    Check(innerFinal.rawAnchorPoint.DistTo(ent.head_pos) < 0.02f,
          "3b: Inner refinement converges smoothly onto visible Head");
}

// ============================================================================
// 4. Controller-Grade Target Switching (Crossover Rejection, Post-Kill Switch, Ramp-in)
// ============================================================================
void TestControllerSwitchingFeel() {
    std::cout << "[TEST 4] Controller-grade switching (crossover rejection, post-kill human-led switch, ramp-in)\n";
    using namespace OW;
    using namespace OW::Remake;
    using namespace OW::TargetPipeline;

    SwitchingFeelConfig cfg{};
    cfg.crossoverRejectionEnabled = true;
    cfg.crossoverMinDwellMs = 90.0f;
    cfg.postKillSwitchWindowMs = 180.0f;
    cfg.rampInManualMs = 65.0f;
    cfg.rampInAutoMs = 175.0f;

    // 4a. Crossover Rejection
    {
        CrossoverRejectionTracker tracker{};
        const uint64_t passerbyKey = 0xBBBB;
        // High-speed passerby at 35 deg/s with low intent alignment (0.1) -> rejected at t=0, 40, 85ms
        Check(tracker.ObserveAndShouldReject(passerbyKey, 1, 1000, false, true, 35.0f, 0.10f, cfg),
              "4a: High-speed passerby rejected at 0ms dwell");
        Check(tracker.ObserveAndShouldReject(passerbyKey, 1, 1040, false, true, 35.0f, 0.10f, cfg),
              "4a: High-speed passerby rejected at 40ms dwell");
        Check(tracker.ObserveAndShouldReject(passerbyKey, 1, 1085, false, true, 35.0f, 0.10f, cfg),
              "4a: High-speed passerby rejected at 85ms dwell (< 90ms)");
        // If human explicitly pulls toward passerby (alignment = 0.65 >= 0.4), NOT rejected!
        Check(!tracker.ObserveAndShouldReject(passerbyKey, 1, 1086, false, true, 35.0f, 0.65f, cfg),
              "4a: Human pull (alignment >= 0.4) overrides crossover rejection immediately");
        // Once dwell reaches >= 90ms, no longer rejected as transient passerby
        Check(!tracker.ObserveAndShouldReject(passerbyKey, 1, 1095, false, true, 35.0f, 0.10f, cfg),
              "4a: Candidate accepted once dwell >= crossoverMinDwellMs");
        // Committed target itself is never rejected
        Check(!tracker.ObserveAndShouldReject(0xAAAA, 1, 1000, true, true, 40.0f, 0.0f, cfg),
              "4a: Committed locked target never rejected");
        // Brief occlusion grace preserves committed lock during crossover
        Check(tracker.WithinBriefOcclusionGrace(1080, 1000, cfg),
              "4a: Committed target protected within brief occlusion grace (80ms)");
        Check(!tracker.WithinBriefOcclusionGrace(1250, 1000, cfg),
              "4a: Brief occlusion grace expires cleanly after window");
    }

    // 4b. Post-Kill Human-Led Switch Window
    {
        PostKillSwitchWindow win{};
        win.NotifyTargetKilled(0xAAAA, 2000, cfg.postKillSwitchWindowMs);
        Check(win.IsActive(2010), "4b: Post-kill window active right after kill");
        // Without human movement, automatic switch is HELD (zero 0ms auto-snap!)
        const auto vHold = win.EvaluateCandidate(2050, 0.0f, 0.0f, 0.0f);
        Check(vHold == PostKillSwitchWindow::Verdict::HoldWindow,
              "4b: Post-kill window suppresses 0ms automatic magnet-snap with no human pull");
        // Small noise or opposing pull stays held
        const auto vWrongDir = win.EvaluateCandidate(2070, 1.5f, -0.6f, 1.0f);
        Check(vWrongDir == PostKillSwitchWindow::Verdict::HoldWindow,
              "4b: Pull away from candidate does not unlock toward unrelated target");
        // Human pulls 1.5 deg toward candidate with alignment 0.85 -> IMMEDIATE unlock!
        const auto vHuman = win.EvaluateCandidate(2090, 1.5f, 0.85f, 0.90f);
        Check(vHuman == PostKillSwitchWindow::Verdict::AllowHumanLedSwitch,
              "4b: Human pull (1.5 deg, align > 0.5) unlocks post-kill switch immediately");
        Check(!win.IsActive(2095), "4b: Window closed once human-led switch unlocked");

        // Also test natural expiry after postKillSwitchWindowMs
        win.NotifyTargetKilled(0xCCCC, 3000, cfg.postKillSwitchWindowMs);
        Check(win.EvaluateCandidate(3179, 0.0f, 0.0f, 0.0f) == PostKillSwitchWindow::Verdict::HoldWindow,
              "4b: Still held at 179ms");
        Check(win.EvaluateCandidate(3185, 0.0f, 0.0f, 0.0f) == PostKillSwitchWindow::Verdict::AllowNormal,
              "4b: Normal acquisition resumes cleanly after 180ms window");
    }

    // 4c. Stage 3 targetAcquireGain Ramp-in (Manual fast 65ms vs Auto slow 175ms)
    {
        TargetAcquireRampController manualRamp{};
        const float g0 = manualRamp.Step(0x1111, 1, TransitionKind::TargetSwitch, true, 0.0f, cfg);
        Check(g0 == 0.0f && manualRamp.IsRamping(), "4c: Manual switch starts strictly at gain 0.0");
        const float gMidManual = manualRamp.Step(0x1111, 1, TransitionKind::Hold, false, 0.0325f, cfg);
        Check(gMidManual > 0.45f && gMidManual < 0.55f, "4c: Manual ramp hits ~0.5 at 32.5ms");
        const float gEndManual = manualRamp.Step(0x1111, 1, TransitionKind::Hold, false, 0.035f, cfg);
        Check(gEndManual == 1.0f && !manualRamp.IsRamping(), "4c: Manual ramp completes at 65ms");

        TargetAcquireRampController autoRamp{};
        const float a0 = autoRamp.Step(0x2222, 1, TransitionKind::TargetSwitch, false, 0.0f, cfg);
        Check(a0 == 0.0f && autoRamp.IsRamping(), "4c: Auto switch starts strictly at gain 0.0");
        const float aAt65ms = autoRamp.Step(0x2222, 1, TransitionKind::Hold, false, 0.065f, cfg);
        Check(aAt65ms > 0.20f && aAt65ms < 0.40f && aAt65ms < gEndManual,
              "4c: Auto ramp (175ms) is significantly gentler than manual ramp (65ms) at t=65ms");
        float aEnd = aAt65ms;
        for (int s = 0; s < 12; ++s) { // +120ms in realistic 10ms steps (total 185ms > 175ms)
            aEnd = autoRamp.Step(0x2222, 1, TransitionKind::Hold, false, 0.010f, cfg);
        }
        Check(aEnd == 1.0f && !autoRamp.IsRamping(), "4c: Auto ramp reaches 1.0 by 175ms");
    }
}

// ============================================================================
// 5. Tracking Activation Charge Gate + Dynamic Charge Projectile Speed
// ============================================================================
void TestTrackingChargeGateAndDynamicProjectileSpeed() {
    std::cout << "[TEST 5] Tracking charge gate (threshold, fallback, ramp-in) & dynamic projectile speed\n";
    using namespace OW;
    using namespace OW::Remake;
    using namespace OW::TargetPipeline;

    // Verify all 6 charge heroes supported
    Check(HeroSupportsTrackingChargeGate(eHero::HERO_HANJO, 0), "5a: Hanzo supported");
    Check(HeroSupportsTrackingChargeGate(eHero::HERO_DOOMFIST, 1), "5a: Doomfist supported");
    Check(HeroSupportsTrackingChargeGate(eHero::HERO_ORISA, 1), "5a: Orisa Javelin supported");
    Check(HeroSupportsTrackingChargeGate(eHero::HERO_WIDOWMAKER, 2), "5a: Widowmaker ADS supported");
    Check(HeroSupportsTrackingChargeGate(eHero::HERO_ILLARI, 0), "5a: Illari supported");
    Check(HeroSupportsTrackingChargeGate(eHero::HERO_SOJOURN, 1), "5a: Sojourn Railgun supported");

    // 5b. Live charge telemetry gating + rising-edge ramp-in
    {
        TrackingChargeGateState gate{};
        auto d1 = EvaluateTrackingChargeGate(gate, eHero::HERO_HANJO, 0, 20.0f, 50.0f, 500.0f, 1000);
        Check(d1.gateConfigured && !d1.allowed && !d1.justUnlocked, "5b: 20% < 50% -> 0 output");
        auto d2 = EvaluateTrackingChargeGate(gate, eHero::HERO_HANJO, 0, 49.0f, 50.0f, 500.0f, 1200);
        Check(!d2.allowed, "5b: 49% < 50% -> still 0 output");
        auto d3 = EvaluateTrackingChargeGate(gate, eHero::HERO_HANJO, 0, 52.0f, 50.0f, 500.0f, 1300);
        Check(d3.allowed && d3.justUnlocked, "5b: 52% >= 50% -> unlocks with justUnlocked rising edge");
        auto d4 = EvaluateTrackingChargeGate(gate, eHero::HERO_HANJO, 0, 80.0f, 50.0f, 500.0f, 1400);
        Check(d4.allowed && !d4.justUnlocked, "5b: Steady above threshold keeps allowed=true, justUnlocked=false");

        // Rising edge feeds smooth ramp-in
        TargetAcquireRampController ramp{};
        SwitchingFeelConfig sw{};
        if (d3.justUnlocked) {
            ramp.TriggerRamp(0xCAFE, 1, true, sw);
        }
        Check(ramp.CurrentGain() == 0.0f && ramp.IsRamping(), "5b: Threshold crossing triggers smooth ramp-in");
    }

    // 5c. Degraded telemetry (-1.0f) uses trackingChargeFallbackMs cleanly
    {
        TrackingChargeGateState gate{};
        auto d0 = EvaluateTrackingChargeGate(gate, eHero::HERO_ORISA, 1, -1.0f, 40.0f, 450.0f, 5000);
        Check(!d0.allowed && d0.degradedTelemetry && !d0.usedFallback, "5c: Degraded at 0ms stays gated");
        auto d1 = EvaluateTrackingChargeGate(gate, eHero::HERO_ORISA, 1, -1.0f, 40.0f, 450.0f, 5400);
        Check(!d1.allowed && d1.degradedTelemetry, "5c: Degraded at 400ms (< 450ms) stays gated");
        auto d2 = EvaluateTrackingChargeGate(gate, eHero::HERO_ORISA, 1, -1.0f, 40.0f, 450.0f, 5460);
        Check(d2.allowed && d2.justUnlocked && d2.usedFallback,
              "5c: Degraded unlocks via trackingChargeFallbackMs at 460ms");
    }

    // 5d. Dynamic projectile speed prediction using live charge (Hanzo & Orisa)
    {
        const WeaponSpec* hanzoBow = ResolveWeaponSpec(eHero::HERO_HANJO, 0);
        const WeaponSpec* orisaJavelin = ResolveWeaponSpec(eHero::HERO_ORISA, 1);
        Check(hanzoBow != nullptr && orisaJavelin != nullptr, "5d: Hanzo & Orisa specs resolved");
        if (hanzoBow) {
            const float v0 = ResolveDynamicChargeProjectileSpeed(hanzoBow->projectile, 0.0f);
            const float v50 = ResolveDynamicChargeProjectileSpeed(hanzoBow->projectile, 50.0f);
            const float v100 = ResolveDynamicChargeProjectileSpeed(hanzoBow->projectile, 100.0f);
            const float vUnk = ResolveDynamicChargeProjectileSpeed(hanzoBow->projectile, -1.0f);
            Check(std::fabs(v0 - 25.0f) < 0.01f, "5d: Hanzo 0% speed = 25 m/s");
            Check(std::fabs(v50 - 67.5f) < 0.01f, "5d: Hanzo 50% speed = 67.5 m/s");
            Check(std::fabs(v100 - 110.0f) < 0.01f, "5d: Hanzo 100% speed = 110 m/s");
            Check(std::fabs(vUnk - 110.0f) < 0.01f, "5d: Hanzo unknown charge falls back to max 110 m/s");
        }
        if (orisaJavelin) {
            const float j0 = ResolveDynamicChargeProjectileSpeed(orisaJavelin->projectile, 0.0f);
            const float j50 = ResolveDynamicChargeProjectileSpeed(orisaJavelin->projectile, 50.0f);
            const float j100 = ResolveDynamicChargeProjectileSpeed(orisaJavelin->projectile, 100.0f);
            Check(std::fabs(j0 - 70.0f) < 0.01f, "5d: Orisa Javelin 0% speed = 70 m/s");
            Check(std::fabs(j50 - 105.0f) < 0.01f, "5d: Orisa Javelin 50% speed = 105 m/s");
            Check(std::fabs(j100 - 140.0f) < 0.01f, "5d: Orisa Javelin 100% speed = 140 m/s");
        }
    }
}

// ============================================================================
// 6. Preset Tactical Overrides & TargetSolution Round-Trip Facts
// ============================================================================
void TestPresetTacticalOverridesAndRoundTrip() {
    std::cout << "[TEST 6] Preset tactical overrides & TargetSolution Phase 2 fact round-trip\n";
    using namespace OW;
    using namespace OW::Remake;

    Tactical::TacticalPolicyConfig base{};
    base.masterEnabled = true;
    base.telemetryGuardEnabled = false; // Must be preserved from global base

    BehaviorPreset custom{};
    custom.tactical.embreePeekHold = false;
    custom.tactical.shoulderPeekMaxExposure = 0.42f;
    custom.tactical.shoulderPeekMaxMs = 135.0f;
    custom.tactical.dynamicParkMarginM = 0.45f;
    custom.tactical.airborneMixedPolicy = false;
    custom.tactical.airborneHoldProb = 0.65f;
    custom.tactical.randomizedReaction = true;
    custom.tactical.reactionStdMeanMs = 162.0f;
    custom.tactical.reactionHiMobMeanMs = 215.0f;
    custom.tactical.targetMicroOffset = false;
    custom.tailMotion.postKillEnabled = false;
    custom.tailMotion.postKillLagMinMs = 110.0f;
    custom.abCurvesStaticTakeoverFovDeg = 9.5f;

    const auto merged = Tactical::ApplyBehaviorPresetTacticalOverrides(base, custom);
    Check(merged.masterEnabled == true, "6a: Preserves global masterEnabled");
    Check(merged.telemetryGuardEnabled == false, "6a: Preserves global telemetryGuardEnabled");
    Check(merged.peekHold.enabled == false, "6a: Applies preset embreePeekHold");
    Check(std::fabs(merged.peekHold.shoulderPeekMaxExposure - 0.42f) < 1e-4f, "6a: Applies shoulderPeekMaxExposure");
    Check(std::fabs(merged.peekHold.baseParkMarginM - 0.45f) < 1e-4f, "6a: Applies dynamicParkMarginM");
    Check(merged.airborne.enabled == false, "6a: Applies airborneMixedPolicy");
    Check(std::fabs(merged.airborne.hitscanSingleHoldLandingProb - 0.65f) < 1e-4f, "6a: Applies airborneHoldProb");
    Check(std::fabs(merged.reaction.standardMeanMs - 162.0f) < 1e-4f, "6a: Applies reactionStdMeanMs");
    Check(merged.microOffset.enabled == false, "6a: Applies targetMicroOffset");
    Check(merged.postKillInertia.enabled == false, "6a: Applies tailMotion.postKillEnabled");
    Check(std::fabs(merged.initiation.takeoverFovDeg - 9.5f) < 1e-4f, "6a: Applies abCurvesStaticTakeoverFovDeg");

    // Round-trip TargetSolution <-> TargetCandidate Phase 2 facts
    TargetSolution sol{};
    sol.valid = true;
    sol.worldClearSlotMask = 0x0FFFu;
    sol.barrierClearSlotMask = 0x00F0u;
    sol.coreOccluded = true;
    sol.targetExecuteEligible = true;
    sol.humanLedSwitch = true;
    Check(sol.effectiveClearSlotMask() == 0x00F0u, "6b: effectiveClearSlotMask() == world & barrier");

    const TargetCandidate cand = sol.ToCandidate();
    Check(cand.effectiveClearSlotMask() == 0x00F0u, "6b: Candidate preserves effectiveClearSlotMask()");
    Check(cand.coreOccluded && cand.targetExecuteEligible && cand.humanLedSwitch,
          "6b: Candidate preserves Phase 2 facts");
    const TargetSolution roundTripped = TargetSolution::FromCandidate(cand);
    Check(roundTripped.effectiveClearSlotMask() == 0x00F0u &&
          roundTripped.coreOccluded && roundTripped.targetExecuteEligible && roundTripped.humanLedSwitch,
          "6b: FromCandidate preserves Phase 2 facts");
}

// ============================================================================
// 7. Edge Cases: Barrier Mask, NaN/Zero Robustness, Flick2nd Occluded Head, Split-Axis Recenter
// ============================================================================
void TestEdgeCasesAndBarrierConstraints() {
    std::cout << "[TEST 7] Edge cases (barrier-occluded Head, NaN/zero inputs, Flick2nd occluded Head, Hitscan Y-recenter)\n";
    using namespace OW;
    using namespace OW::Remake;

    const Vector3 camPos{0.0f, 1.50f, 0.0f};
    c_entity ent = MakeHumanoidTarget(Vector3{0.0f, 0.0f, 10.0f});

    // 7a. Barrier blocks Head (worldClear = all, barrierClear = all & ~Head):
    //     PrecisionCore & ContinuousAnchor MUST NEVER aim at barrier-blocked Head!
    {
        const uint32_t noHeadBarrierMask = kAllActiveRenderSlotMask & ~(1u << 0);
        TargetSolution sol = MakeMode3Solution(
            ent, kAllActiveRenderSlotMask, noHeadBarrierMask,
            AimPriority::HeadThenBody, HitAcceptance::AnyValidHitbox, BONE_NECK);
        Check((sol.effectiveClearSlotMask() & (1u << 0)) == 0u,
              "7a: effectiveClearSlotMask excludes barrier-blocked Head");

        BehaviorBoneResolver resolver{};
        BoneResolverInput in{};
        in.solution = sol;
        in.bonePolicy = MakeBuiltInBehaviorPresets()[kBuiltInPresetSniperFlick].bonePolicy;
        in.cameraPos = camPos;
        const auto flickOut = resolver.Resolve(BehaviorKind::Flick, in);
        Check(flickOut.valid && flickOut.resolvedBoneId == BONE_NECK,
              "7a: PrecisionCore falls back to visible Neck when Head is barrier-blocked");

        in.bonePolicy = MakeBuiltInBehaviorPresets()[kBuiltInPresetHitscanTrack].bonePolicy;
        in.viewForward = Normalize(ent.head_pos - camPos);
        const auto trackOut = resolver.Resolve(BehaviorKind::Tracking, in);
        Check(trackOut.valid && trackOut.activeCapsule != AnchorCapsuleId::Head &&
              trackOut.rawAnchorPoint.Y < ent.head_pos.Y - 0.05f,
              "7a: ContinuousAnchor never locks onto barrier-blocked Head");
    }

    // 7b. NaN / zero viewForward / dtSec == 0 / invalid solution robustness
    {
        BehaviorBoneResolver resolver{};
        BoneResolverInput badIn{};
        badIn.solution.valid = false;
        const auto invOut = resolver.Resolve(BehaviorKind::Tracking, badIn);
        Check(!invOut.valid, "7b: Invalid solution produces invalid output safely");

        badIn.solution = MakeMode3Solution(ent, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask);
        badIn.bonePolicy = MakeBuiltInBehaviorPresets()[kBuiltInPresetHitscanTrack].bonePolicy;
        badIn.cameraPos = camPos;
        badIn.viewForward = Vector3{0.0f, 0.0f, 0.0f};
        badIn.dtSec = 0.0f;
        badIn.leadOffset = Vector3{std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f};
        const auto safeOut = resolver.Resolve(BehaviorKind::Tracking, badIn);
        Check(safeOut.valid && std::isfinite(safeOut.guidanceAimPoint.X) &&
              std::isfinite(safeOut.guidanceAimPoint.Y) && std::isfinite(safeOut.guidanceAimPoint.Z),
              "7b: Zero viewForward, dt=0, and NaN leadOffset produce finite valid guidance point");
    }

    // 7c. TwoStageBoneResolver when Head is occluded -> inner stage refines to visible Neck, not occluded Head
    {
        const uint32_t noHeadMask = kAllActiveRenderSlotMask & ~(1u << 0);
        TargetSolution sol = MakeMode3Solution(
            ent, noHeadMask, noHeadMask, AimPriority::HeadThenBody, HitAcceptance::AnyValidHitbox, BONE_NECK);
        BehaviorBoneResolver resolver{};
        BoneResolverInput in{};
        in.solution = sol;
        in.bonePolicy = MakeBuiltInBehaviorPresets()[kBuiltInPresetFlick2ndHead].bonePolicy;
        in.cameraPos = camPos;
        in.hasViewMatrix = false;
        in.viewForward = Normalize(ent.chest_pos - camPos);
        in.dtSec = 0.020f;
        BoneResolverOutput out{};
        for (int i = 0; i < 8; ++i)
            out = resolver.Resolve(BehaviorKind::Flick2nd, in);
        Check(out.twoStageTorsoReached && out.resolvedBoneId == BONE_NECK,
              "7c: Flick2nd inner stage refines to visible Neck when Head is occluded");
    }

    // 7d. Hitscan split-axis recenter: player dips to Chest -> stays frozen during handDwellFreezeMs,
    //     then gently climbs back up toward Head after freeze expires.
    {
        const auto hitscanPresets = MakeBuiltInBehaviorPresets();
        const BehaviorPreset& hitscanPreset = hitscanPresets[kBuiltInPresetHitscanTrack];
        TargetSolution sol = MakeMode3Solution(
            ent, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask, AimPriority::HeadThenBody);
        BehaviorBoneResolver resolver{};
        BoneResolverInput in{};
        in.solution = sol;
        in.bonePolicy = hitscanPreset.bonePolicy;
        in.bonePolicy.handDwellFreezeMs = 100.0f;
        in.bonePolicy.yRecenterTauMs = 200.0f;
        in.cameraPos = camPos;
        in.dtSec = 0.010f;

        // Start on Chest via human drag
        in.viewForward = Normalize(ent.chest_pos - camPos);
        (void)resolver.Resolve(BehaviorKind::Tracking, in);
        in.humanActiveDrag = true;
        in.viewForward = Normalize((ent.chest_pos + Vector3{0.0f, 0.02f, 0.0f}) - camPos);
        const auto draggedOut = resolver.Resolve(BehaviorKind::Tracking, in);
        const float yAfterDrag = draggedOut.rawAnchorPoint.Y;
        Check(draggedOut.dwellFreezeRemainingMs >= 95.0f, "7d: Dwell freeze active after drag");

        // During 80ms freeze (< 100ms), Y must not drift upward
        in.humanActiveDrag = false;
        BoneResolverOutput duringFreeze{};
        for (int i = 0; i < 8; ++i)
            duringFreeze = resolver.Resolve(BehaviorKind::Tracking, in);
        Check(std::fabs(duringFreeze.rawAnchorPoint.Y - yAfterDrag) < 0.01f,
              "7d: Anchor stays frozen during handDwellFreezeMs");

        // After freeze expires (+800ms), Hitscan gently recenters upward toward Neck/Head
        BoneResolverOutput afterRecenter{};
        for (int i = 0; i < 80; ++i)
            afterRecenter = resolver.Resolve(BehaviorKind::Tracking, in);
        Check(afterRecenter.rawAnchorPoint.Y > yAfterDrag + 0.15f,
              "7d: Hitscan Tracking smoothly recenters upward toward preferred Head after freeze expires");
    }

    // 7e. TwoStageBoneResolver with real perspective Matrix (hasViewMatrix == true),
    //     including 1-slot headglitch regression (must NOT deadlock twoStageTriggerOpen!).
    {
        // Construct clean OW-convention perspective matrix: camera at (0, 1.50, 0) looking along +Z
        // screenX = fx*(x - camX), screenY = fy*(y - camY), screenW = (z - camZ)
        // At z=10, fx=1.0, fy=1.7778: ndcX = x/10, ndcY = 1.7778*(y-1.50)/10
        auto makeLookZMatrix = [](const Vector3& eye) -> Matrix {
            Matrix m{};
            const float fx = 1.0f;
            const float fy = 16.0f / 9.0f;
            m.m11 = fx;   m.m12 = 0.0f; m.m13 = 0.0f; m.m14 = 0.0f;
            m.m21 = 0.0f; m.m22 = fy;   m.m23 = 0.0f; m.m24 = 0.0f;
            m.m31 = 0.0f; m.m32 = 0.0f; m.m33 = 1.0f; m.m34 = 1.0f;
            m.m41 = -fx * eye.X;
            m.m42 = -fy * eye.Y;
            m.m43 = -eye.Z;
            m.m44 = -eye.Z;
            return m;
        };

        const auto f2Presets = MakeBuiltInBehaviorPresets();
        const BehaviorPreset& f2Preset = f2Presets[kBuiltInPresetFlick2ndHead];
        const Matrix vp = makeLookZMatrix(camPos);
        const Vector2 screenSize{1920.0f, 1080.0f};
        Vector2 headSc{};
        Vector2 chestSc{};
        Check(vp.WorldToScreen(ent.head_pos, &headSc, screenSize, false), "7e: Head projects on screen");
        Check(vp.WorldToScreen(ent.chest_pos, &chestSc, screenSize, false), "7e: Chest projects on screen");

        // Full visibility: far outside box -> outer torso stage, trigger closed, stopAssist forbidden
        {
            BehaviorBoneResolver resolver{};
            BoneResolverInput in{};
            in.solution = MakeMode3Solution(ent, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask,
                                            AimPriority::HeadThenBody, HitAcceptance::AnyValidHitbox, BONE_HEAD);
            in.bonePolicy = f2Preset.bonePolicy;
            in.cameraPos = camPos;
            in.hasViewMatrix = true;
            in.viewMatrix = vp;
            in.screenSize = screenSize;
            in.crosshair = Vector2{chestSc.X + 200.0f, chestSc.Y}; // 200px outside box
            in.flick2ndTriggerGate = true;
            in.flick2ndBoxPadding = 8.0f;
            in.flick2ndInnerRadius = 34.0f;
            in.dtSec = 0.010f;

            const auto outFar = resolver.Resolve(BehaviorKind::Flick2nd, in);
            Check(outFar.twoStageActive && !outFar.twoStageTorsoReached && !outFar.twoStageInnerStage,
                  "7e: Perspective outer stage holds torsoReached=false outside screen box");
            Check(!outFar.twoStageTriggerOpen && !outFar.allowStopAssistInsideHitbox,
                  "7e: Perspective outer stage forbids premature stop & trigger");

            // Move crosshair into chest screen box -> torsoReached latches, refines to Head
            in.crosshair = chestSc;
            const auto outIn = resolver.Resolve(BehaviorKind::Flick2nd, in);
            Check(outIn.twoStageTorsoReached && outIn.twoStageInnerStage &&
                  outIn.twoStageTriggerOpen && outIn.allowStopAssistInsideHitbox,
                  "7e: Entering perspective torso box latches torsoReached & opens trigger/inner stage");
        }

        // Headglitch: ONLY slot 0 (Head) visible (boxPoints == 1) with hasViewMatrix == true!
        {
            const uint32_t headOnlyMask = (1u << 0);
            BehaviorBoneResolver resolver{};
            BoneResolverInput in{};
            in.solution = MakeMode3Solution(ent, headOnlyMask, headOnlyMask,
                                            AimPriority::HeadThenBody, HitAcceptance::AnyValidHitbox, BONE_HEAD);
            in.bonePolicy = f2Preset.bonePolicy;
            in.cameraPos = camPos;
            in.hasViewMatrix = true;
            in.viewMatrix = vp;
            in.screenSize = screenSize;
            in.crosshair = headSc; // Crosshair dead-center on visible headglitch Head
            in.flick2ndTriggerGate = true;
            in.flick2ndBoxPadding = 8.0f;
            in.flick2ndInnerRadius = 34.0f;
            in.dtSec = 0.010f;

            const auto hgOut = resolver.Resolve(BehaviorKind::Flick2nd, in);
            Check(hgOut.valid && hgOut.resolvedBoneId == BONE_HEAD,
                  "7e: Headglitch resolves to visible Head");
            Check(hgOut.twoStageTorsoReached && hgOut.twoStageInnerStage &&
                  hgOut.twoStageTriggerOpen && hgOut.allowStopAssistInsideHitbox,
                  "7e: 1-slot headglitch MUST NOT deadlock twoStageTriggerOpen or allowStopAssistInsideHitbox");
        }
    }

    // 7f. ContinuousAnchor occluded pelvis + clear knee clamps near visible knee,
    //     and BodyCenter Head -> SpineUpper downward soft recentering works after dwell freeze.
    {
        // Occluded pelvis/core, only Left Knee (slot 8) visible: anchor must stay near Knee (Y <= 0.72),
        // NOT bleed up to occluded Pelvis/hip (Y ~ 0.96)!
        const uint32_t lKneeOnlyMask = (1u << 8);
        TargetSolution kneeSol = MakeMode3Solution(
            ent, lKneeOnlyMask, lKneeOnlyMask, AimPriority::BodyCenter, HitAcceptance::AnyValidHitbox, BONE_L_KNEE);
        kneeSol.rawGuidancePoint = ent.skeleton_bones[8];
        kneeSol.predictedGuidancePoint = ent.skeleton_bones[8];
        kneeSol.guidanceAimPoint = ent.skeleton_bones[8];
        BehaviorBoneResolver kneeResolver{};
        BoneResolverInput kIn{};
        kIn.solution = kneeSol;
        const auto presets = MakeBuiltInBehaviorPresets();
        kIn.bonePolicy = presets[kBuiltInPresetBeamTrack].bonePolicy;
        kIn.cameraPos = camPos;
        // Ray aims up toward occluded hip height
        kIn.viewForward = Normalize(Vector3{-0.14f, 0.94f, 10.0f} - camPos);
        kIn.dtSec = 0.010f;
        const auto kOut = kneeResolver.Resolve(BehaviorKind::Tracking, kIn);
        Check(kOut.valid && kOut.rawAnchorPoint.Y <= 0.76f,
              "7f: Occluded hip/pelvis clamps LeftUpperLeg anchor near visible Knee");

        // BodyCenter with finite yRecenterTauMs: player drags up onto Head -> gently recenters down to SpineUpper!
        BehaviorBoneResolver downResolver{};
        BoneResolverInput dIn{};
        dIn.solution = MakeMode3Solution(
            ent, kAllActiveRenderSlotMask, kAllActiveRenderSlotMask, AimPriority::BodyCenter);
        dIn.bonePolicy = presets[kBuiltInPresetHitscanTrack].bonePolicy;
        dIn.bonePolicy.handDwellFreezeMs = 50.0f;
        dIn.bonePolicy.yRecenterTauMs = 150.0f;
        dIn.cameraPos = camPos;
        dIn.isBeamOrNonHeadshotWeapon = false;
        dIn.dtSec = 0.010f;
        dIn.viewForward = Normalize(ent.head_pos - camPos);
        const auto startHead = downResolver.Resolve(BehaviorKind::Tracking, dIn);
        Check(startHead.activeCapsule == AnchorCapsuleId::Head, "7f: Started on Head when crosshair is on Head");
        dIn.humanActiveDrag = false;
        BoneResolverOutput afterDown{};
        for (int i = 0; i < 60; ++i)
            afterDown = downResolver.Resolve(BehaviorKind::Tracking, dIn);
        Check(afterDown.activeCapsule == AnchorCapsuleId::SpineUpper &&
              afterDown.rawAnchorPoint.Y < ent.head_pos.Y - 0.15f,
              "7f: BodyCenter with finite yRecenterTauMs gently recenters downward from Head to SpineUpper");
    }
}

} // namespace

int main() {
    TestContinuousAnchorZaryaTracking();
    TestPrecisionCoreArmExclusionAndAllowances();
    TestTwoStageFlick2ndResolver();
    TestControllerSwitchingFeel();
    TestTrackingChargeGateAndDynamicProjectileSpeed();
    TestPresetTacticalOverridesAndRoundTrip();
    TestEdgeCasesAndBarrierConstraints();

    if (g_failures == 0) {
        std::cout << "[PASS] RemakeBoneResolverSwitchSelfTest: all Phase 2 invariants verified!\n";
        return 0;
    }
    std::cerr << "[FAIL] RemakeBoneResolverSwitchSelfTest: " << g_failures << " failure(s)\n";
    return 1;
}
