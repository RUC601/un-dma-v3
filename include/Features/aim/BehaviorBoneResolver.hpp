#pragma once

#include <array>
#include <cstdint>

#include "Game/AimArchitecture.hpp"
#include "Game/BehaviorPreset.hpp"
#include "Game/TargetPipeline.hpp"
#include "Game/TargetSolutionTypes.hpp"
#include "Utils/Types.hpp"

namespace OW::Remake {

enum class AnchorCapsuleId : uint8_t {
    Head = 0,
    SpineUpper,     // Chest (t=0) <-> Neck (t=1)
    SpineLower,     // Pelvis (t=0) <-> Chest (t=1)
    LeftUpperLeg,   // Left hip (t=0) <-> L_Knee (t=1)
    LeftLowerLeg,   // L_Knee (t=0) <-> L_Foot/L_Shank (t=1)
    RightUpperLeg,  // Right hip (t=0) <-> R_Knee (t=1)
    RightLowerLeg,  // R_Knee (t=0) <-> R_Foot/R_Shank (t=1)
    FallbackLimb,   // Exposed limb fallback when coreOccluded
};

struct TargetLocalFrame {
    Vector3 origin{};
    Vector3 right{1.0f, 0.0f, 0.0f};
    Vector3 up{0.0f, 1.0f, 0.0f};
    Vector3 forward{0.0f, 0.0f, 1.0f};
    bool valid = false;

    Vector3 WorldToLocal(const Vector3& world) const noexcept;
    Vector3 LocalToWorld(const Vector3& local) const noexcept;
};

struct BoneResolverInput {
    TargetSolution solution{};
    BonePolicyConfig bonePolicy{};

    // Camera & crosshair ray for continuous anchor projection and 2-stage projection
    Vector3 cameraPos{};
    Vector3 viewForward{0.0f, 0.0f, 1.0f};
    bool hasViewMatrix = false;
    Matrix viewMatrix{};
    Vector2 screenSize{1920.0f, 1080.0f};
    Vector2 crosshair{960.0f, 540.0f};

    // Lead/extrapolation world displacement to apply on top of the resolved body-space anchor
    // (computed as predictedGuidancePoint - rawGuidancePoint or sample-age compensated delta).
    Vector3 leadOffset{};
    float dtSec = 1.0f / 300.0f;

    // Human intent facts from IntentEngine::Snapshot()
    bool humanActiveDrag = false;
    float humanResidualNormDeg = 0.0f;

    // Weapon / slot semantics
    bool isSplashOrExplosiveWeapon = false;
    bool isBeamOrNonHeadshotWeapon = false;
    SkeletonBoneMask userAllowedBoneMask = kSkeletonBoneAllMask;

    // Flick2nd preset parameters (used only by TwoStageBoneResolver)
    bool flick2ndTriggerGate = true;
    float flick2ndBoxPadding = 8.0f;
    float flick2ndInnerRadius = 34.0f;
    float flick2ndInnerSmoothScale = 0.55f;
    TrajectoryPlannerKind flick2ndInnerPlanner = TrajectoryPlannerKind::ResponseCurve;
};

struct BoneResolverOutput {
    bool valid = false;

    // Decoupled guidance target (where L3 pulls) vs fire acceptance (where Trigger/Flick/Magnetic may fire).
    Vector3 rawAnchorPoint{};
    Vector3 guidanceAimPoint{};
    int resolvedBoneId = -1;
    int resolvedRenderSlot = -1;
    AnchorCapsuleId activeCapsule = AnchorCapsuleId::SpineUpper;

    SkeletonBoneMask fireAcceptanceMask = 0;
    uint32_t effectiveClearSlotMask = 0;
    bool limbsExcludedFromFire = false;
    bool limbsAllowedByLeakShot = false;
    bool limbsAllowedByExecute = false;

    // Tracking continuous anchor telemetry
    bool continuousAnchorUsed = false;
    bool passiveLowerBodyCaught = false;
    bool crossCapsuleTransitioning = false;
    float crossCapsuleBlendAlpha = 1.0f;
    float dwellFreezeRemainingMs = 0.0f;

    // Flick2nd two-stage state
    bool twoStageActive = false;
    bool twoStageTorsoReached = false;
    bool twoStageInnerStage = false;
    bool twoStageTriggerOpen = true;
    bool allowStopAssistInsideHitbox = true;
    int innerMethodOverride = -1;
    float innerSmoothScale = 1.0f;
};

// Computes the effective clear slot mask respecting Mode 3 per-part facts
// and Lite/Vision lightweight safe fallback.
uint32_t ResolveEffectiveClearSlotMask(const TargetSolution& solution) noexcept;

// Computes the decoupled fire-hit-acceptance SkeletonBoneMask for PrecisionCore / TwoStage:
// strictly excludes limbs by default to prevent premature arm shots, permitting limbs ONLY
// when (solution.coreOccluded && policy.allowLimbsOnLeakShot) or
// (solution.targetExecuteEligible && policy.allowLimbsOnExecuteHp).
SkeletonBoneMask ResolvePrecisionFireAcceptanceMask(const TargetSolution& solution,
                                                    const BonePolicyConfig& policy,
                                                    SkeletonBoneMask userAllowedMask,
                                                    int resolvedGuidanceBoneId,
                                                    bool* outLimbsExcluded = nullptr,
                                                    bool* outAllowedByLeak = nullptr,
                                                    bool* outAllowedByExecute = nullptr) noexcept;

// Tracking behavior continuous-anchor resolver:
// - Pelvis <-> Chest <-> Neck continuous spine polyline + native left/right leg capsules
//   as passive lower-body catch band (no active start lock on feet except splash/explosive,
//   no crotch gap on stride/jump).
// - Inward safe envelope (~75% radius).
// - IntentEngine-gated anchor sliding (anti-drift: never back-writes tracking lag).
// - Hand-dwell freeze + split-axis X/Y soft recentering.
// - 60-100ms local-space cross-capsule transition on occlusion / BoneFallback.
class ContinuousAnchorResolver {
public:
    void Reset() noexcept;
    BoneResolverOutput Resolve(const BoneResolverInput& in) noexcept;

    bool Initialized() const noexcept { return initialized_; }
    AnchorCapsuleId ActiveCapsule() const noexcept { return activeCapsule_; }
    float ActiveSegmentT() const noexcept { return segmentT_; }
    Vector3 LocalRadialOffset() const noexcept { return localRadialOffset_; }
    float DwellFreezeRemainingMs() const noexcept { return dwellFreezeRemainingMs_; }
    bool IsTransitioning() const noexcept { return transitioning_; }

private:
    bool initialized_ = false;
    uint64_t entityKey_ = 0;
    uint64_t actorGeneration_ = 0;
    AnchorCapsuleId activeCapsule_ = AnchorCapsuleId::SpineUpper;
    int activeFallbackSlot_ = -1;
    float segmentT_ = 0.5f;
    Vector3 localRadialOffset_{};
    float dwellFreezeRemainingMs_ = 0.0f;
    Vector3 lastResolvedRawWorld_{};
    bool hasLastResolvedRawWorld_ = false;

    // Cross-capsule local-space transition state (60-100ms critical smoothstep in TargetLocalFrame)
    bool transitioning_ = false;
    Vector3 transitionFromLocal_{};
    float transitionElapsedMs_ = 0.0f;
    float transitionDurationMs_ = 80.0f;
};

// Flick / MagneticTrigger precision core resolver:
// Pulls directly to highest-value visible core (Head/Neck/Chest/Pelvis), never dwelling on limbs,
// and decouples fire hit acceptance (excluding limbs unless leak-shot or execute HP).
class PrecisionCoreResolver {
public:
    void Reset() noexcept {}
    BoneResolverOutput Resolve(const BoneResolverInput& in) const noexcept;
};

// Flick2nd two-stage resolver:
// Outer torso stage (no premature stopAssistInsideHitbox before torsoReached) transitioning
// smoothly in target-local space to visible Head inner refinement.
class TwoStageBoneResolver {
public:
    void Reset() noexcept;
    BoneResolverOutput Resolve(const BoneResolverInput& in) noexcept;

    bool TorsoReached() const noexcept { return torsoReached_; }

private:
    uint64_t entityKey_ = 0;
    uint64_t actorGeneration_ = 0;
    bool torsoReached_ = false;
    bool innerStageStarted_ = false;
    Vector3 outerFromLocal_{};
    float innerBlendElapsedMs_ = 0.0f;
    Vector3 lastOuterRawWorld_{};
    bool hasLastOuterRawWorld_ = false;
};

// Unified Stage 3 bone resolver facade dispatching strictly by BehaviorKind.
class BehaviorBoneResolver {
public:
    void Reset() noexcept;
    BoneResolverOutput Resolve(BehaviorKind kind, const BoneResolverInput& in) noexcept;

    ContinuousAnchorResolver& ContinuousAnchor() noexcept { return continuous_; }
    PrecisionCoreResolver& PrecisionCore() noexcept { return precision_; }
    TwoStageBoneResolver& TwoStage() noexcept { return twoStage_; }

private:
    ContinuousAnchorResolver continuous_{};
    PrecisionCoreResolver precision_{};
    TwoStageBoneResolver twoStage_{};
};

} // namespace OW::Remake
