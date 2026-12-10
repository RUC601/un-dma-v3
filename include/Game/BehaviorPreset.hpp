#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "Game/AimBehaviorPolicy.hpp"
#include "Game/AimPlan.hpp"
#include "Game/AimStartLimiter.hpp"

namespace OW::Remake {

inline constexpr int kRemakeSchemaVersion = 2;
inline constexpr int kMaxBehaviorPresets = 96;

enum class BehaviorKind : uint8_t {
    Tracking = 0,
    Flick = 1,
    Flick2nd = 2,
    MagneticTrigger = 3,
};

// 3-Axis Orthogonal Motion Model (Schema v2):
// Axis 1: EngagementGateKind    (Immediate vs Static A->B->C InitiationTakeover)
// Axis 2: TrajectoryPlannerKind (HybridPid / ResponseCurve / Bezier / AbCurvesNeural)
// Axis 3: OutputRendererKind    (Direct300HzQ16 vs AbCurves1kHzGru)
enum class EngagementGateKind : uint8_t {
    Immediate = 0,          // Engage immediately when aim/skill key is active
    InitiationTakeover = 1, // Static A->B->C human-initiation gate (usable with any planner)
};

enum class TrajectoryPlannerKind : uint8_t {
    HybridPid = 0,          // Rule planner: HybridPID velocity/acceleration envelope
    ResponseCurve = 1,      // Rule planner: cubic response curve (or Koi linear/proportional mode)
    Bezier = 2,             // Rule planner: angular Bezier trajectory (bezierSpeed in deg/s)
    AbCurvesNeural = 3,     // Neural planner: ABCurves trajectory synthesis (requires abcurves.dll)
};

enum class OutputRendererKind : uint8_t {
    Direct300HzQ16 = 0,     // Direct 300Hz output with Q16 lossless residual convergence
    AbCurves1kHzGru = 1,    // ABCurves 1kHz GRU neuromuscular texture renderer (orthogonal to planner)
};

enum class CountConversionKind : uint8_t {
    UnAngle = 0,         // UN radian counts/rad conversion
    EdSinePitch = 1,     // ED horizontal radians + vertical sin(end) - sin(start)
    PurePixels = 2,      // Pixel-proportional conversion (falls back to UnAngle when invalid)
    AngleThenPixels = 3, // Coarse angular pull, switches to PurePixels inside fine window
};

inline constexpr int kBehaviorKindCount = 4;
inline constexpr int kEngagementGateKindCount = 2;
inline constexpr int kRulePlannerCount = AimPlan::kMotionMethodCount; // 3
inline constexpr int kTrajectoryPlannerKindCount = 4;
inline constexpr int kOutputRendererKindCount = 2;
inline constexpr int kCountConversionKindCount = 4;

inline BehaviorKind ClampBehaviorKind(int raw) noexcept {
    return static_cast<BehaviorKind>(std::clamp(raw, 0, kBehaviorKindCount - 1));
}

inline EngagementGateKind ClampEngagementGateKind(int raw) noexcept {
    return static_cast<EngagementGateKind>(std::clamp(raw, 0, kEngagementGateKindCount - 1));
}

inline TrajectoryPlannerKind ClampTrajectoryPlannerKind(int raw) noexcept {
    return static_cast<TrajectoryPlannerKind>(std::clamp(raw, 0, kTrajectoryPlannerKindCount - 1));
}

inline OutputRendererKind ClampOutputRendererKind(int raw) noexcept {
    return static_cast<OutputRendererKind>(std::clamp(raw, 0, kOutputRendererKindCount - 1));
}

inline CountConversionKind ClampCountConversionKind(int raw) noexcept {
    return static_cast<CountConversionKind>(std::clamp(raw, 0, kCountConversionKindCount - 1));
}

inline constexpr bool IsAbCurvesNeuralPlanner(TrajectoryPlannerKind kind) noexcept {
    return kind == TrajectoryPlannerKind::AbCurvesNeural;
}

inline constexpr bool IsRulePlanner(TrajectoryPlannerKind kind) noexcept {
    return !IsAbCurvesNeuralPlanner(kind);
}

inline constexpr int RulePlannerIndex(TrajectoryPlannerKind kind) noexcept {
    switch (kind) {
    case TrajectoryPlannerKind::HybridPid:     return 0;
    case TrajectoryPlannerKind::ResponseCurve: return 1;
    case TrajectoryPlannerKind::Bezier:        return 2;
    case TrajectoryPlannerKind::AbCurvesNeural:
    default:                                   return -1;
    }
}

inline TrajectoryPlannerKind RulePlannerFromIndex(int index) noexcept {
    return static_cast<TrajectoryPlannerKind>(std::clamp(index, 0, kRulePlannerCount - 1));
}

// Bridge mapping to legacy 5-value runtime behavior index (3=Reacquire folds into Tracking).
inline constexpr int LegacyBehaviorIndexFromKind(BehaviorKind kind) noexcept {
    switch (kind) {
    case BehaviorKind::Tracking:        return 0;
    case BehaviorKind::Flick:           return 1;
    case BehaviorKind::Flick2nd:        return 2;
    case BehaviorKind::MagneticTrigger: return 4;
    default:                            return 0;
    }
}

inline constexpr BehaviorKind BehaviorKindFromLegacyIndex(int legacyBehavior) noexcept {
    switch (legacyBehavior) {
    case 1:  return BehaviorKind::Flick;
    case 2:  return BehaviorKind::Flick2nd;
    case 4:  return BehaviorKind::MagneticTrigger;
    case 0:
    case 3:
    default: return BehaviorKind::Tracking;
    }
}

inline const char* BehaviorKindName(BehaviorKind kind) noexcept {
    switch (kind) {
    case BehaviorKind::Tracking:        return "Tracking";
    case BehaviorKind::Flick:           return "Flick";
    case BehaviorKind::Flick2nd:        return "Flick2nd";
    case BehaviorKind::MagneticTrigger: return "MagneticTrigger";
    default:                            return "Tracking";
    }
}

inline const char* EngagementGateName(EngagementGateKind kind) noexcept {
    switch (kind) {
    case EngagementGateKind::Immediate:          return "Immediate";
    case EngagementGateKind::InitiationTakeover: return "Static Takeover (A->B->C)";
    default:                                     return "Immediate";
    }
}

inline const char* TrajectoryPlannerName(TrajectoryPlannerKind kind) noexcept {
    switch (kind) {
    case TrajectoryPlannerKind::HybridPid:      return "Hybrid PID";
    case TrajectoryPlannerKind::ResponseCurve:  return "Error Response Curve";
    case TrajectoryPlannerKind::Bezier:         return "Bezier";
    case TrajectoryPlannerKind::AbCurvesNeural: return "ABCurves Neural";
    default:                                    return "Hybrid PID";
    }
}

inline const char* OutputRendererName(OutputRendererKind kind) noexcept {
    switch (kind) {
    case OutputRendererKind::Direct300HzQ16:  return "Direct 300Hz + Q16";
    case OutputRendererKind::AbCurves1kHzGru: return "ABCurves 1kHz GRU";
    default:                                  return "Direct 300Hz + Q16";
    }
}

inline const char* CountConversionKindName(CountConversionKind kind) noexcept {
    switch (kind) {
    case CountConversionKind::UnAngle:         return "UN Angle";
    case CountConversionKind::EdSinePitch:     return "ED Sine Pitch";
    case CountConversionKind::PurePixels:      return "Pure Pixels";
    case CountConversionKind::AngleThenPixels: return "Angle Then Pixels";
    default:                                   return "UN Angle";
    }
}

struct BonePolicyConfig {
    // Tracking continuous anchor parameters (core trunk + passive lower-body catch band)
    bool continuousAnchorEnabled = true;
    bool lowerBodyPassiveCatch = true;
    float safeEnvelopeRadiusScale = 0.75f;  // 0.70-0.80 inward safe envelope
    float xRecenterTauMs = 450.0f;
    float yRecenterTauMs = 900.0f;          // Beam weapons can set a very large value (~0 recenter)
    float handDwellFreezeMs = 320.0f;       // Freeze recentering after manual hand slide
    float boneTransitionMs = 80.0f;         // Cross-capsule local interpolation (60-100ms)
    // Flick / Magnetic precision core parameters
    bool excludeLimbsByDefault = true;      // Exclude limbs to prevent premature arm shots
    bool allowLimbsOnLeakShot = true;       // Allow exposed limbs when coreOccluded
    bool allowLimbsOnExecuteHp = true;      // Allow limbs when target is within execute HP
    bool operator==(const BonePolicyConfig&) const = default;
};

struct SwitchingFeelConfig {
    float rampInManualMs = 65.0f;           // Fast ramp-in for human-led flick switches
    float rampInAutoMs = 175.0f;            // Gentle ramp-in for automatic switches
    bool crossoverRejectionEnabled = true;  // High-speed passerby rejection
    float crossoverMinDwellMs = 90.0f;
    float postKillSwitchWindowMs = 180.0f;  // Post-kill human-led selection window
    bool operator==(const SwitchingFeelConfig&) const = default;
};

struct TailMotionConfig {
    bool postKillEnabled = true;
    float postKillLagMinMs = 90.0f;
    float postKillLagMaxMs = 150.0f;
    float postKillDecayTauMs = 55.0f;
    bool postReleaseEnabled = true;         // Tracking release C1 Hermite glide
    float postReleaseAlpha = 0.50f;
    float postReleaseDurationMs = 42.0f;
    float postReleaseMaxDeg = 0.55f;
    bool postFireEnabled = true;            // Flick / Magnetic post-fire follow-through
    float postFireSubmitFenceMs = 5.0f;     // Post-fire submit fence (4-8ms)
    float postFireAlpha = 0.32f;
    float postFireDurationMs = 32.0f;
    float postFirePitchRecoilScale = 0.35f;
    float postFireMaxDeg = 0.45f;
    bool operator==(const TailMotionConfig&) const = default;
};

struct TacticalPresetConfig {
    bool embreePeekHold = true;
    float shoulderPeekMaxExposure = 0.35f;
    float shoulderPeekMaxMs = 110.0f;
    float dynamicParkMarginM = 0.30f;
    bool airborneMixedPolicy = true;
    float airborneHoldProb = 0.80f;
    bool randomizedReaction = true;
    float reactionStdMeanMs = 145.0f;
    float reactionStdSigmaMs = 28.0f;
    float reactionHiMobMeanMs = 195.0f;
    float reactionHiMobSigmaMs = 35.0f;
    float reactionPreparedMeanMs = 65.0f;
    bool targetMicroOffset = true;
    bool operator==(const TacticalPresetConfig&) const = default;
};

struct BehaviorPreset {
    int id = -1;
    std::string name = "Behavior Preset";
    bool builtIn = false;
    BehaviorKind behavior = BehaviorKind::Tracking;
    int firePolicy = 0;                     // Orthogonal to BehaviorKind (0..6)
    bool releaseToFire = false;             // Applies to Flick / Flick2nd / MagneticTrigger
    bool autoCharge = false;
    int releaseExecution = 1;               // 0=while held, 1=after release
    float minCharge = 5.0f;
    float maxCharge = 100.0f;
    float chargeFallbackMs = 720.0f;
    float releaseAimTimeoutMs = 1000.0f;
    float speedScale = 100.0f;              // Single authoritative speed scale (5-300%)
    float pitchScale = 1.0f;
    float maxAimTimeMs = 0.0f;              // 0 = unlimited
    bool stopAssistInsideHitbox = true;
    float trackingDeadzone = 0.0f;
    AimStartLimiterProfile startLimiter{};

    // Flick / Flick2nd / MagneticTrigger cadence parameters
    float flickShotClampMs = 0.0f;
    float flickPostFireDelayMs = 0.0f;
    bool flick2ndTriggerGate = true;
    float flick2ndBoxPadding = 8.0f;
    float flick2ndInnerRadius = 34.0f;
    float flick2ndInnerSmoothScale = 0.55f;
    TrajectoryPlannerKind flick2ndInnerPlanner = TrajectoryPlannerKind::ResponseCurve;
    float magneticShotIntervalMs = 0.0f;
    float magneticPostFirePauseMs = 35.0f;
    float magneticRecoveryMs = 90.0f;
    float magneticPostFireYawScale = 0.35f;
    float magneticPostFirePitchScale = 0.0f;
    float magneticPreFireBoostWindowMs = 45.0f;
    float magneticPreFireBoostScale = 1.35f;

    // 3-Axis Orthogonal Motion Architecture
    EngagementGateKind engagementGate = EngagementGateKind::Immediate;
    TrajectoryPlannerKind planner = TrajectoryPlannerKind::HybridPid;
    OutputRendererKind renderer = OutputRendererKind::AbCurves1kHzGru;
    CountConversionKind countModel = CountConversionKind::UnAngle;
    bool useQ16Convergence = true;          // Lossless Q16 fixed-point residual convergence
    float angleThenPixelsWindowDeg = 2.5f;  // Transition window for AngleThenPixels

    // Streamlined rule-planner parameters (HybridPID / ResponseCurve / Bezier).
    // When planner is AbCurvesNeural, motionParams acts strictly as the fallback rule planner if abcurves.dll is unavailable.
    AimPlan::Motion motionParams{};
    uint32_t abCurvesCommitMs = 16;
    float abCurvesStaticMinSpeedDegPerSec = 18.0f;
    float abCurvesStaticAlignThreshold = 0.65f;
    float abCurvesStaticTakeoverFovDeg = 12.0f;
    bool abCurvesStaticMicroHandsOff = true;
    float abCurvesStaticMicroThresholdDeg = 0.85f;

    BonePolicyConfig bonePolicy{};
    SwitchingFeelConfig switchingFeel{};
    TailMotionConfig tailMotion{};
    TacticalPresetConfig tactical{};

    bool UsesRulePlanner() const noexcept { return IsRulePlanner(planner); }
    bool UsesAbCurvesNeuralPlanner() const noexcept { return IsAbCurvesNeuralPlanner(planner); }
    bool UsesAbCurves1kHzRenderer() const noexcept { return renderer == OutputRendererKind::AbCurves1kHzGru; }
    bool UsesStaticTakeover() const noexcept { return engagementGate == EngagementGateKind::InitiationTakeover; }
    int EffectiveRulePlannerIndex() const noexcept {
        return UsesRulePlanner()
            ? RulePlannerIndex(planner)
            : std::clamp(motionParams.method, 0, kRulePlannerCount - 1);
    }

    bool operator==(const BehaviorPreset&) const = default;
};

// Lightweight outer strong reference (shared across Aim Slot / Skill / Sequence).
// All speed, firePolicy, and motion parameters belong strictly inside BehaviorPreset.
struct BehaviorPresetRef {
    int presetId = 0;
    bool operator==(const BehaviorPresetRef&) const = default;
};

inline void NormalizeBehaviorPresetRef(BehaviorPresetRef& ref) noexcept {
    if (ref.presetId < 0)
        ref.presetId = 0;
}

inline void NormalizeBehaviorPreset(BehaviorPreset& p) {
    using AimPlan::Finite;
    if (p.name.empty())
        p.name = "Behavior Preset";
    if (p.name.size() > 63)
        p.name.resize(63);

    p.behavior = ClampBehaviorKind(static_cast<int>(p.behavior));
    p.firePolicy = std::clamp(p.firePolicy, 0, 6);
    if (p.behavior == BehaviorKind::Tracking) {
        p.releaseToFire = false;
        p.autoCharge = false;
    }
    p.releaseExecution = std::clamp(p.releaseExecution, 0, 1);
    p.minCharge = Finite(p.minCharge, 5.0f, 0.0f, 150.0f);
    p.maxCharge = Finite(p.maxCharge, 100.0f, p.minCharge, 150.0f);
    p.chargeFallbackMs = Finite(p.chargeFallbackMs, 720.0f, 0.0f, 10000.0f);
    p.releaseAimTimeoutMs = Finite(p.releaseAimTimeoutMs, 1000.0f, 50.0f, 5000.0f);
    p.speedScale = Finite(p.speedScale, 100.0f, 5.0f, 300.0f);
    p.pitchScale = Finite(p.pitchScale, 1.0f, 0.1f, 3.0f);
    p.maxAimTimeMs = Finite(p.maxAimTimeMs, 0.0f, 0.0f, 10000.0f);
    p.trackingDeadzone = Finite(p.trackingDeadzone, 0.0f, 0.0f, 250.0f);
    p.startLimiter = ValidateAimStartLimiterProfile(p.startLimiter);

    p.flickShotClampMs = Finite(p.flickShotClampMs, 0.0f, 0.0f, 1000.0f);
    p.flickPostFireDelayMs = Finite(p.flickPostFireDelayMs, 0.0f, 0.0f, 500.0f);
    p.flick2ndBoxPadding = Finite(p.flick2ndBoxPadding, 8.0f, 0.0f, 80.0f);
    p.flick2ndInnerRadius = Finite(p.flick2ndInnerRadius, 34.0f, 0.0f, 250.0f);
    p.flick2ndInnerSmoothScale = Finite(p.flick2ndInnerSmoothScale, 0.55f, 0.1f, 1.0f);
    p.flick2ndInnerPlanner = ClampTrajectoryPlannerKind(static_cast<int>(p.flick2ndInnerPlanner));
    if (IsAbCurvesNeuralPlanner(p.flick2ndInnerPlanner))
        p.flick2ndInnerPlanner = TrajectoryPlannerKind::ResponseCurve;

    p.magneticShotIntervalMs = Finite(p.magneticShotIntervalMs, 0.0f, 0.0f, 5000.0f);
    p.magneticPostFirePauseMs = Finite(p.magneticPostFirePauseMs, 35.0f, 0.0f, 500.0f);
    p.magneticRecoveryMs = Finite(p.magneticRecoveryMs, 90.0f, 0.0f, 1000.0f);
    p.magneticPostFireYawScale = Finite(p.magneticPostFireYawScale, 0.35f, 0.0f, 1.0f);
    p.magneticPostFirePitchScale = Finite(p.magneticPostFirePitchScale, 0.0f, 0.0f, 1.0f);
    p.magneticPreFireBoostWindowMs = Finite(p.magneticPreFireBoostWindowMs, 45.0f, 0.0f, 250.0f);
    p.magneticPreFireBoostScale = Finite(p.magneticPreFireBoostScale, 1.35f, 1.0f, 3.0f);

    p.engagementGate = ClampEngagementGateKind(static_cast<int>(p.engagementGate));
    p.planner = ClampTrajectoryPlannerKind(static_cast<int>(p.planner));
    p.renderer = ClampOutputRendererKind(static_cast<int>(p.renderer));
    p.countModel = ClampCountConversionKind(static_cast<int>(p.countModel));
    p.angleThenPixelsWindowDeg = Finite(p.angleThenPixelsWindowDeg, 2.5f, 0.25f, 30.0f);

    AimPlan::NormalizeMotion(p.motionParams);
    // Single authoritative speed scale inside BehaviorPreset is p.speedScale;
    // lock motionParams.angularSpeedScale to neutral 100% here (AimPlan::Group hero exceptions still use angularSpeedScale).
    p.motionParams.angularSpeedScale = 100.0f;
    // If a rule planner is selected, motionParams.method is locked to that exact rule planner.
    if (IsRulePlanner(p.planner)) {
        p.motionParams.method = RulePlannerIndex(p.planner);
    }

    p.abCurvesCommitMs = (p.abCurvesCommitMs == 8u || p.abCurvesCommitMs == 16u || p.abCurvesCommitMs == 32u)
        ? p.abCurvesCommitMs
        : 16u;
    p.abCurvesStaticMinSpeedDegPerSec = Finite(p.abCurvesStaticMinSpeedDegPerSec, 18.0f, 0.0f, 360.0f);
    p.abCurvesStaticAlignThreshold = Finite(p.abCurvesStaticAlignThreshold, 0.65f, 0.0f, 1.0f);
    p.abCurvesStaticTakeoverFovDeg = Finite(p.abCurvesStaticTakeoverFovDeg, 12.0f, 0.5f, 90.0f);
    p.abCurvesStaticMicroThresholdDeg = Finite(p.abCurvesStaticMicroThresholdDeg, 0.85f, 0.0f, 5.0f);

    auto& bp = p.bonePolicy;
    bp.safeEnvelopeRadiusScale = Finite(bp.safeEnvelopeRadiusScale, 0.75f, 0.50f, 1.0f);
    bp.xRecenterTauMs = Finite(bp.xRecenterTauMs, 450.0f, 50.0f, 30000.0f);
    bp.yRecenterTauMs = Finite(bp.yRecenterTauMs, 900.0f, 50.0f, 60000.0f);
    bp.handDwellFreezeMs = Finite(bp.handDwellFreezeMs, 320.0f, 0.0f, 3000.0f);
    bp.boneTransitionMs = Finite(bp.boneTransitionMs, 80.0f, 0.0f, 500.0f);

    auto& sw = p.switchingFeel;
    sw.rampInManualMs = Finite(sw.rampInManualMs, 65.0f, 0.0f, 500.0f);
    sw.rampInAutoMs = Finite(sw.rampInAutoMs, 175.0f, 0.0f, 1000.0f);
    sw.crossoverMinDwellMs = Finite(sw.crossoverMinDwellMs, 90.0f, 0.0f, 500.0f);
    sw.postKillSwitchWindowMs = Finite(sw.postKillSwitchWindowMs, 180.0f, 0.0f, 1000.0f);

    auto& tm = p.tailMotion;
    tm.postKillLagMinMs = Finite(tm.postKillLagMinMs, 90.0f, 20.0f, 300.0f);
    tm.postKillLagMaxMs = Finite(tm.postKillLagMaxMs, 150.0f, tm.postKillLagMinMs, 400.0f);
    tm.postKillDecayTauMs = Finite(tm.postKillDecayTauMs, 55.0f, 10.0f, 250.0f);
    tm.postReleaseAlpha = Finite(tm.postReleaseAlpha, 0.50f, 0.0f, 1.0f);
    tm.postReleaseDurationMs = Finite(tm.postReleaseDurationMs, 42.0f, 0.0f, 250.0f);
    tm.postReleaseMaxDeg = Finite(tm.postReleaseMaxDeg, 0.55f, 0.0f, 5.0f);
    tm.postFireSubmitFenceMs = Finite(tm.postFireSubmitFenceMs, 5.0f, 0.0f, 20.0f);
    tm.postFireAlpha = Finite(tm.postFireAlpha, 0.32f, 0.0f, 1.0f);
    tm.postFireDurationMs = Finite(tm.postFireDurationMs, 32.0f, 0.0f, 200.0f);
    tm.postFirePitchRecoilScale = Finite(tm.postFirePitchRecoilScale, 0.35f, 0.0f, 1.0f);
    tm.postFireMaxDeg = Finite(tm.postFireMaxDeg, 0.45f, 0.0f, 5.0f);

    auto& tac = p.tactical;
    tac.shoulderPeekMaxExposure = Finite(tac.shoulderPeekMaxExposure, 0.35f, 0.05f, 0.90f);
    tac.shoulderPeekMaxMs = Finite(tac.shoulderPeekMaxMs, 110.0f, 10.0f, 300.0f);
    tac.dynamicParkMarginM = Finite(tac.dynamicParkMarginM, 0.30f, 0.0f, 1.50f);
    tac.airborneHoldProb = Finite(tac.airborneHoldProb, 0.80f, 0.0f, 1.0f);
    tac.reactionStdMeanMs = Finite(tac.reactionStdMeanMs, 145.0f, 40.0f, 400.0f);
    tac.reactionStdSigmaMs = Finite(tac.reactionStdSigmaMs, 28.0f, 0.0f, 150.0f);
    tac.reactionHiMobMeanMs = Finite(tac.reactionHiMobMeanMs, 195.0f, 60.0f, 500.0f);
    tac.reactionHiMobSigmaMs = Finite(tac.reactionHiMobSigmaMs, 35.0f, 0.0f, 180.0f);
    tac.reactionPreparedMeanMs = Finite(tac.reactionPreparedMeanMs, 65.0f, 10.0f, 200.0f);
}

inline BehaviorPreset ResolveEffectiveBehaviorPreset(const BehaviorPreset& base,
                                                     BehaviorPresetRef ref = {}) {
    NormalizeBehaviorPresetRef(ref);
    BehaviorPreset effective = base;
    NormalizeBehaviorPreset(effective);
    return effective;
}

inline constexpr int kBuiltInPresetHitscanTrack = 0;
inline constexpr int kBuiltInPresetBeamTrack = 1;
inline constexpr int kBuiltInPresetSniperFlick = 2;
inline constexpr int kBuiltInPresetFlick2ndHead = 3;
inline constexpr int kBuiltInPresetMagneticBurst = 4;
inline constexpr int kBuiltInPresetAssistStaticAbc = 5;
inline constexpr int kBuiltInPresetSkillProjectile = 6;
inline constexpr int kBuiltInPresetSequenceCombo = 7;
inline constexpr int kBuiltInPresetCount = 8;

inline int DefaultBehaviorPresetIdForBehavior(BehaviorKind kind) noexcept {
    switch (kind) {
    case BehaviorKind::Tracking:        return kBuiltInPresetHitscanTrack;
    case BehaviorKind::Flick:           return kBuiltInPresetSniperFlick;
    case BehaviorKind::Flick2nd:        return kBuiltInPresetFlick2ndHead;
    case BehaviorKind::MagneticTrigger: return kBuiltInPresetMagneticBurst;
    default:                            return kBuiltInPresetHitscanTrack;
    }
}

// Defined in src/config/DefaultBehaviorPresets.cpp (single source of truth for the 8 built-in presets).
std::vector<BehaviorPreset> MakeBuiltInBehaviorPresets();
bool MakeBuiltInBehaviorPresetById(int presetId, BehaviorPreset& outPreset);
const char* BuiltInBehaviorPresetSummary(int presetId, bool zh) noexcept;

} // namespace OW::Remake
