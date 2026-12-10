#pragma once

#include <cstdint>
#include <mutex>

#include "Features/aim/tactical/AirborneTacticalPolicy.hpp"
#include "Features/aim/tactical/EmbreePeekHoldEngine.hpp"
#include "Features/aim/tactical/InitiationTakeoverGate.hpp"
#include "Features/aim/tactical/KinematicTailController.hpp"
#include "Features/aim/tactical/RandomizedReactionGate.hpp"
#include "Features/aim/tactical/SessionTelemetryGuard.hpp"
#include "Features/aim/tactical/TargetPointMicroOffset.hpp"
#include "Game/AimArchitecture.hpp"
#include "Game/BehaviorPreset.hpp"
#include "Game/EmbreeWorldScene.hpp"
#include "Utils/Types.hpp"

namespace OW::Tactical {

// Plain configuration struct populated from OW::Config inside BehaviorController.cpp
// (decoupled from Config.hpp so tactical headers remain pure and independently testable).
struct TacticalPolicyConfig {
    bool masterEnabled = true;
    InitiationTakeoverConfig initiation{};
    EmbreePeekHoldConfig peekHold{};
    AirbornePolicyConfig airborne{};
    PostKillInertiaConfig postKillInertia{};
    OW::Remake::TailMotionConfig tailMotion{};
    RandomizedReactionConfig reaction{};
    TargetMicroOffsetConfig microOffset{};
    bool telemetryGuardEnabled = true;
};

// Overlays preset-owned tactical, tail-inertia, and ABCurves-static overrides cleanly
// onto base global TacticalPolicyConfig while preserving global master & telemetry switches.
inline TacticalPolicyConfig ApplyBehaviorPresetTacticalOverrides(
    const TacticalPolicyConfig& baseCfg,
    const OW::Remake::BehaviorPreset& preset) noexcept {
    TacticalPolicyConfig out = baseCfg;
    const auto& tac = preset.tactical;

    out.peekHold.enabled = tac.embreePeekHold;
    out.peekHold.shoulderPeekMaxExposure = tac.shoulderPeekMaxExposure;
    out.peekHold.shoulderPeekMaxMs = tac.shoulderPeekMaxMs;
    out.peekHold.dynamicParkMarginMinM = tac.dynamicParkMarginM;
    out.peekHold.dynamicParkMarginMaxM = (std::max)(out.peekHold.dynamicParkMarginMaxM, tac.dynamicParkMarginM);
    out.peekHold.baseParkMarginM = tac.dynamicParkMarginM;

    out.airborne.enabled = tac.airborneMixedPolicy;
    out.airborne.hitscanSingleHoldLandingProb = tac.airborneHoldProb;

    out.reaction.enabled = tac.randomizedReaction;
    out.reaction.standardMeanMs = tac.reactionStdMeanMs;
    out.reaction.standardSigmaMs = tac.reactionStdSigmaMs;
    out.reaction.highMobilityMeanMs = tac.reactionHiMobMeanMs;
    out.reaction.highMobilitySigmaMs = tac.reactionHiMobSigmaMs;
    out.reaction.preparedHoldMeanMs = tac.reactionPreparedMeanMs;

    out.microOffset.enabled = tac.targetMicroOffset;

    out.postKillInertia.enabled = preset.tailMotion.postKillEnabled;
    out.postKillInertia.lagMinMs = preset.tailMotion.postKillLagMinMs;
    out.postKillInertia.lagMaxMs = preset.tailMotion.postKillLagMaxMs;
    out.postKillInertia.decayTauMs = preset.tailMotion.postKillDecayTauMs;
    out.tailMotion = preset.tailMotion;

    out.initiation.minSpeedDegPerSec = preset.abCurvesStaticMinSpeedDegPerSec;
    out.initiation.alignmentThreshold = preset.abCurvesStaticAlignThreshold;
    out.initiation.takeoverFovDeg = preset.abCurvesStaticTakeoverFovDeg;
    out.initiation.microAdjustHandsOff = preset.abCurvesStaticMicroHandsOff;
    out.initiation.microAdjustThresholdDeg = preset.abCurvesStaticMicroThresholdDeg;
    return out;
}

struct TacticalTickInput {
    const TargetCandidate* candidate = nullptr;
    Vector3 cameraPos{};
    Vector3 baseAimPoint{};
    uint64_t nowMs = 0;
    uint64_t nowUs = 0;
    bool localWeaponSupportsCharge = false;
    const EmbreeWorld::CompiledScene* embreeScene = nullptr;
    const IntentEngine* intentEngine = nullptr;
    float targetErrYawDeg = 0.0f;
    float targetErrPitchDeg = 0.0f;
    float yawCountsPerRad = 1000.0f;
    float pitchCountsPerRad = 1000.0f;
    bool staticTakeoverMode = false;
    // Set true when Stage 3 ContinuousAnchorResolver already owns spatial positioning.
    bool skipMicroOffset = false;
};

struct TacticalTickDecision {
    Vector3 effectiveAimPoint{};
    bool suppressPull = false;
    bool suppressFire = false;
    bool deferFlickUntilReady = false;
    bool preChargeHint = false;
    float gainScale = 1.0f;

    EmbreePeekHoldDecision peekHold{};
    AirborneTacticalDecision airborne{};
    InitiationTakeoverDecision initiation{};
};

// Unified 300Hz facade coordinating all 6 tactical controllers with zero hot-path heap allocations.
class TacticalPolicyEngine {
public:
    explicit TacticalPolicyEngine(uint64_t seed = 0xC0FFEE1234567890ULL) noexcept
        : airborne_(seed ^ 0x1111ULL),
          kinematicTail_(seed ^ 0x2222ULL),
          reaction_(seed ^ 0x3333ULL),
          microOffset_(seed ^ 0x4444ULL) {}

    void Reset() noexcept {
        initiation_.Reset();
        peekHold_.Reset();
        airborne_.Reset();
        kinematicTail_.Reset();
        microOffset_.Reset();
    }

    void ResetAll() noexcept {
        Reset();
        telemetryGuard_.Reset();
    }

    TacticalTickDecision Evaluate(const TacticalTickInput& in,
                                  const TacticalPolicyConfig& cfg,
                                  Humanizer::HumanizerMacroCommand* outHumanizerCmd = nullptr) noexcept {
        TacticalTickDecision out{};
        out.effectiveAimPoint = in.baseAimPoint;

        telemetryGuard_.SetEnabled(cfg.masterEnabled && cfg.telemetryGuardEnabled);

        if (!cfg.masterEnabled || in.candidate == nullptr || !in.candidate->valid) {
            return out;
        }

        const TargetCandidate& cand = *in.candidate;

        // 1. Embree Peek Hold / Shoulder Peek vs Full Swing
        out.peekHold = peekHold_.Evaluate(
            cand, in.nowMs, in.localWeaponSupportsCharge, 0.85f, cfg.peekHold,
            in.embreeScene, &in.cameraPos);
        if (out.peekHold.active) {
            out.suppressPull = out.suppressPull || out.peekHold.suppressPull;
            out.suppressFire = out.suppressFire || out.peekHold.suppressFire;
            out.preChargeHint = out.peekHold.preChargeHint;
            out.gainScale *= out.peekHold.dynamicFollowGainScale;
            if (out.peekHold.overrideParkPoint) {
                out.effectiveAimPoint = out.peekHold.adjustedParkPoint;
            }
        }

        // 2. Empirical Airborne Mixed Tactical Policy (only when Engageable & not suppressed by peek hold)
        if (cand.tier == VisibilityTier::Engageable && !out.suppressPull) {
            out.airborne = airborne_.Evaluate(
                cand, in.nowMs, in.embreeScene, cfg.airborne, nullptr, &in.cameraPos);
            if (out.airborne.active) {
                if (out.airborne.overrideAimPoint) {
                    out.effectiveAimPoint = out.airborne.tacticalAimPoint;
                }
                if (out.airborne.deferFlickUntilReady) {
                    out.deferFlickUntilReady = true;
                }
            }
        }

        // 3. Low-frequency Gaussian micro-offset fixed per target lock (skipped during PreAim /
        //    landing pre-hold / multipoint edge targeting / ContinuousAnchor ownership).
        if (!in.skipMicroOffset &&
            cand.tier == VisibilityTier::Engageable &&
            !out.suppressPull &&
            !out.airborne.overrideAimPoint) {
            out.effectiveAimPoint = microOffset_.Apply(
                cand.entityKey,
                cand.actorGeneration,
                cand.boneId,
                in.cameraPos,
                out.effectiveAimPoint,
                cand.effectiveHitWindow,
                cand.usedMultipointEdge,
                cfg.microOffset);
        }

        // 4. Static Initiation-Takeover Gate (when ABCurves Static mode is active)
        if (in.staticTakeoverMode && in.intentEngine != nullptr &&
            cand.tier == VisibilityTier::Engageable && !out.suppressPull) {
            out.initiation = initiation_.Evaluate(
                *in.intentEngine,
                in.targetErrYawDeg,
                in.targetErrPitchDeg,
                cand.fovScore,
                in.nowUs,
                in.yawCountsPerRad,
                in.pitchCountsPerRad,
                cfg.initiation,
                outHumanizerCmd,
                cand.entityKey,
                cand.actorGeneration);
            if (out.initiation.evaluated && !out.initiation.engaged) {
                out.suppressPull = true;
            }
        }

        return out;
    }

    InitiationTakeoverGate& Initiation() noexcept { return initiation_; }
    EmbreePeekHoldEngine& PeekHold() noexcept { return peekHold_; }
    AirborneTacticalPolicy& Airborne() noexcept { return airborne_; }
    InitiationTakeoverGate& InitiationGate() noexcept { return initiation_; }
    KinematicTailController& KinematicTail() noexcept { return kinematicTail_; }
    const KinematicTailController& KinematicTail() const noexcept { return kinematicTail_; }
    KinematicTailController& PostKillInertia() noexcept { return kinematicTail_; }
    RandomizedReactionGate& Reaction() noexcept { return reaction_; }
    TargetPointMicroOffset& MicroOffset() noexcept { return microOffset_; }
    SessionTelemetryGuard& TelemetryGuard() noexcept { return telemetryGuard_; }

    const SessionTelemetryGuard& TelemetryGuard() const noexcept { return telemetryGuard_; }

private:
    InitiationTakeoverGate initiation_{};
    EmbreePeekHoldEngine peekHold_{};
    AirborneTacticalPolicy airborne_{};
    KinematicTailController kinematicTail_{};
    RandomizedReactionGate reaction_{};
    TargetPointMicroOffset microOffset_{};
    SessionTelemetryGuard telemetryGuard_{};
};

// Thread-safe session telemetry status snapshot for UI / SettingsPages readout.
inline std::mutex& RuntimeTacticalTelemetryMutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

inline SessionTelemetryGuardStatus& RuntimeTacticalTelemetrySnapshotStorage() noexcept {
    static SessionTelemetryGuardStatus status{};
    return status;
}

inline void PublishTacticalTelemetryStatus(const SessionTelemetryGuardStatus& status) noexcept {
    std::lock_guard<std::mutex> lock(RuntimeTacticalTelemetryMutex());
    RuntimeTacticalTelemetrySnapshotStorage() = status;
}

inline SessionTelemetryGuardStatus SnapshotTacticalTelemetryStatus() noexcept {
    std::lock_guard<std::mutex> lock(RuntimeTacticalTelemetryMutex());
    return RuntimeTacticalTelemetrySnapshotStorage();
}

}  // namespace OW::Tactical
