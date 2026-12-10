#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>

#include "Features/aim/BehaviorBoneResolver.hpp"
#include "Features/aim/tactical/PureTriggerController.hpp"
#include "Features/aim/tactical/TacticalPolicyEngine.hpp"
#include "Features/humanizer/HumanizerRuntime.hpp"
#include "Game/RayRuntime.hpp"
#include "Game/Target.hpp"
#include "Utils/Config.hpp"
#include "output/MicroTickOutputPacer.hpp"
#include "output/OutputRuntime.hpp"
#include "output/PhysicalMask.hpp"
#include "output/Quantization.hpp"

namespace OW::AimBridge {

inline constexpr float kPiF = 3.14159265358979323846f;

// Shortest angular delta wrapped into [-pi, pi] to guarantee zero 360-degree seam jumps.
inline float WrapAngleRad(float deltaRad) noexcept {
    if (!std::isfinite(deltaRad))
        return 0.0f;
    // O(1) modular reduction via std::remainder prevents infinite loops on huge finite floats.
    return std::remainder(deltaRad, 2.0f * kPiF);
}

// Computes target Euler angle (pitch, yaw) wrapped smoothly relative to localAngle.
inline Vector3 ComputeWrappedTargetEuler(const Vector3& cameraPos,
                                         const Vector3& targetWorldPos,
                                         const Vector3& localAngle) noexcept {
    const float dx = targetWorldPos.X - cameraPos.X;
    const float dy = targetWorldPos.Y - cameraPos.Y;
    const float dz = targetWorldPos.Z - cameraPos.Z;
    const float horiz = std::hypot(dx, dz);
    if (!std::isfinite(horiz) || (horiz <= 1e-5f && std::fabs(dy) <= 1e-5f)) {
        return localAngle;
    }
    const float pitch = -std::atan2(dy, horiz);
    const float yaw = std::atan2(dx, dz);
    const float wrappedYawDelta = WrapAngleRad(yaw - localAngle.Y);
    return Vector3(pitch, localAngle.Y + wrappedYawDelta, 0.0f);
}

// Evaluates crosshair contact against the TRUE enemy hitbox (including only real sample-age
// motion displacement `trueAimPoint - candidate.aimPoint`), decoupled from tactical guidance
// steering offsets (TargetMicroOffset, PreHoldLanding, TwoStageAimPlan).
// When overrideAcceptanceMask is true and allowedMask != 0, applies Stage 3 BehaviorBoneResolver's
// fire-hit-acceptance mask (e.g., PrecisionCore limb exclusion / leak-shot / execute HP).
inline bool EvaluateTrueCandidateHitWindow(const OW::TargetCandidate& candidate,
                                           const Vector3& viewAngle,
                                           const Vector3& cameraPos,
                                           const Vector3& trueAimPoint,
                                           OW::SkeletonBoneMask allowedMask,
                                           bool overrideAcceptanceMask = false,
                                           int resolvedBoneIdOverride = -1) noexcept {
    if (!candidate.valid)
        return false;
    const Vector3 trueTargetAngle = ComputeWrappedTargetEuler(
        cameraPos, trueAimPoint, viewAngle);
    const Vector3 trueSampleDisplacement = trueAimPoint - candidate.aimPoint;
    if (overrideAcceptanceMask && (allowedMask != 0u || resolvedBoneIdOverride >= 0)) {
        OW::TargetCandidate effective = candidate;
        if (allowedMask != 0u)
            effective.acceptanceMask = allowedMask;
        if (resolvedBoneIdOverride >= 0) {
            if (effective.boneId != resolvedBoneIdOverride) {
                effective.requireExplicitCritical =
                    (resolvedBoneIdOverride == OW::BONE_HEAD) && candidate.requireExplicitCritical;
            }
            effective.boneId = resolvedBoneIdOverride;
        }
        return OW::InCandidateHitWindow(
            effective, viewAngle, trueTargetAngle, cameraPos,
            trueAimPoint, allowedMask, trueSampleDisplacement);
    }
    return OW::InCandidateHitWindow(
        candidate, viewAngle, trueTargetAngle, cameraPos,
        trueAimPoint, allowedMask, trueSampleDisplacement);
}

struct TacticalRuntimeStorage {
    OW::Tactical::TacticalPolicyEngine engine{};
    OW::Tactical::TriggerDelayFsm triggerDelayFsm{};
    OW::Tactical::TriggerConfirmedShotTracker triggerConfirmedShot{};
    OW::Tactical::HeadIntentDeferState triggerHeadIntentDefer{};
    OW::Remake::BehaviorBoneResolver boneResolver{};
    OW::TargetPipeline::TargetAcquireRampController acquireRamp{};
    OW::TrackingChargeGateState trackingChargeGate{};
    bool pendingChargeRamp = false;
    uint64_t macroCommandSeq = 0;
    uint64_t lastTelemetryPublishMs = 0;
    uint32_t shoulderPeekSuppressedCount = 0;
    uint32_t airborneHoldCount = 0;
    uint32_t airborneApexFlickCount = 0;
    uint64_t lastCountedAirborneKey = 0;
    OW::Tactical::AirborneTacticalMode lastCountedAirborneMode = OW::Tactical::AirborneTacticalMode::None;
    uint64_t lastCountedShoulderPeekKey = 0;
    bool shoulderPeekSuppressedActive = false;
    bool humanizerArmedByBehavior = false;
    bool softFadeIssued = false;
    bool reactionConfigSynced = false;
    bool lastSyncedReactionActive = false;
    OW::Tactical::RandomizedReactionConfig lastSyncedReactionCfg{};
    uint64_t lastTailStepUs = 0;
    bool tailSawKeyUp = false;
    bool tailUsesHumanizer = false;
    uint32_t firedTargetMissingFrames = 0;
    bool lastTrackingWasPreAim = false;
    bool lastTrackingWasInDeadzone = false;
    bool lastTrackingWasInsideHitboxStop = false;
    bool lastTrackingMoved = false;
    OW::Remake::TailMotionConfig activeTailConfig{};

    // Single-sample PeekEmerge reaction recorder (prevents countdown-frame flooding).
    uint64_t lastRecordedReactionKey = 0;
    uint64_t lastRecordedReactionGen = 0;
    bool reactionEventRecorded = false;

    // Target lock-acquisition timestamp for accurate Lock->Head (ms) telemetry.
    uint64_t lockedTargetKey = 0;
    uint64_t lockedTargetGen = 0;
    uint64_t lockAcquiredAtMs = 0;
    bool lockHeadshotRecorded = false;
};

inline TacticalRuntimeStorage& RuntimeTactical() noexcept {
    static TacticalRuntimeStorage storage{};
    return storage;
}

inline OW::Tactical::TacticalPolicyConfig ReadActiveTacticalConfig() noexcept {
    const auto cfg = OW::Config::ReadTacticalPolicyConfig();
    const auto& activePreset = OW::Config::View_activeResolvedBehaviorPreset();
    OW::Tactical::TacticalPolicyConfig out{};
    out.masterEnabled = cfg.tacticalEnabled;
    out.initiation.enabled = activePreset.UsesStaticTakeover();
    out.initiation.minSpeedDegPerSec = cfg.staticMinSpeedDegPerSec;
    out.initiation.alignmentThreshold = cfg.staticAlignmentThreshold;
    out.initiation.takeoverFovDeg = cfg.staticTakeoverFovDeg;
    out.initiation.microAdjustHandsOff = cfg.staticMicroAdjustHandsOff;
    out.initiation.microAdjustThresholdDeg = cfg.staticMicroAdjustThresholdDeg;

    out.peekHold.enabled = cfg.tacticalEmbreePeekHold;
    out.peekHold.shoulderPeekMaxExposure = cfg.tacticalShoulderPeekMaxExposure;
    out.peekHold.shoulderPeekMaxMs = cfg.tacticalShoulderPeekMaxMs;
    out.peekHold.dynamicParkMarginMinM = cfg.tacticalDynamicParkMarginM;
    out.peekHold.dynamicParkMarginMaxM = (std::max)(out.peekHold.dynamicParkMarginMaxM, cfg.tacticalDynamicParkMarginM);
    out.peekHold.baseParkMarginM = cfg.tacticalDynamicParkMarginM;

    out.airborne.enabled = cfg.tacticalAirborneMixedPolicy;
    out.airborne.hitscanSingleHoldLandingProb = cfg.tacticalAirborneHoldProb;

    out.postKillInertia.enabled = cfg.tacticalPostKillInertia;
    out.postKillInertia.lagMinMs = cfg.tacticalPostKillLagMinMs;
    out.postKillInertia.lagMaxMs = cfg.tacticalPostKillLagMaxMs;
    out.postKillInertia.decayTauMs = cfg.tacticalPostKillDecayTauMs;

    out.reaction.enabled = cfg.tacticalRandomizedReaction;
    out.reaction.standardMeanMs = cfg.tacticalReactionStdMeanMs;
    out.reaction.standardSigmaMs = cfg.tacticalReactionStdSigmaMs;
    out.reaction.highMobilityMeanMs = cfg.tacticalReactionHiMobMeanMs;
    out.reaction.highMobilitySigmaMs = cfg.tacticalReactionHiMobSigmaMs;
    out.reaction.preparedHoldMeanMs = cfg.tacticalReactionPreparedMeanMs;

    out.microOffset.enabled = cfg.tacticalTargetMicroOffset;
    out.telemetryGuardEnabled = cfg.tacticalTelemetryGuard;
    return OW::Tactical::ApplyBehaviorPresetTacticalOverrides(out, activePreset);
}

inline void SyncTacticalRuntimeConfig(const OW::Tactical::TacticalPolicyConfig& tCfg,
                                      uint64_t nowMs,
                                      uint64_t localHeroId = 0) noexcept {
    auto& rt = RuntimeTactical();
    const bool reactionActive = tCfg.masterEnabled && tCfg.reaction.enabled;
    const auto& rc = tCfg.reaction;
    const auto& prev = rt.lastSyncedReactionCfg;
    const bool reactionChanged = !rt.reactionConfigSynced ||
        reactionActive != rt.lastSyncedReactionActive ||
        rc.standardMeanMs != prev.standardMeanMs ||
        rc.standardSigmaMs != prev.standardSigmaMs ||
        rc.highMobilityMeanMs != prev.highMobilityMeanMs ||
        rc.highMobilitySigmaMs != prev.highMobilitySigmaMs ||
        rc.preparedHoldMeanMs != prev.preparedHoldMeanMs ||
        rc.preparedHoldSigmaMs != prev.preparedHoldSigmaMs;
    if (reactionChanged) {
        rt.lastSyncedReactionActive = reactionActive;
        rt.lastSyncedReactionCfg = rc;
        rt.reactionConfigSynced = true;
        OW::PreAim::ReactionDelayConfig rCfg{};
        if (reactionActive) {
            rCfg = OW::Tactical::RandomizedReactionGate::ToPreAimConfig(tCfg.reaction);
        }
        std::lock_guard<std::mutex> lock(OW::TargetingDetail::RuntimePreAimMutex());
        OW::TargetingDetail::RuntimeReactionDelayGateStorage().SetConfig(rCfg);
    }

    if (rt.lastTelemetryPublishMs == 0 ||
        (nowMs >= rt.lastTelemetryPublishMs && (nowMs - rt.lastTelemetryPublishMs) >= 250ULL)) {
        rt.lastTelemetryPublishMs = nowMs;
        OW::Tactical::SessionTuningSnapshot tune{};
        tune.heroId = localHeroId;
        tune.smooth = OW::Config::View_Tracking_smooth();
        tune.fovDeg = OW::Config::View_Fov();
        tune.hitboxScale = OW::Config::View_hitbox();
        tune.reactionMeanMs = tCfg.reaction.standardMeanMs;
        rt.engine.TelemetryGuard().SetEnabled(tCfg.masterEnabled && tCfg.telemetryGuardEnabled);
        rt.engine.TelemetryGuard().ObserveTuning(tune);
        const auto st = rt.engine.TelemetryGuard().Status();
        OW::Tactical::PublishTacticalTelemetryStatus(st);
        OW::Config::TacticalTelemetryReadout uiReadout{};
        uiReadout.sampleCount = st.shotSamples + st.reactionSamples + st.lockSamples;
        uiReadout.rollingReactionMeanMs = st.rollingReactionMeanMs;
        uiReadout.rollingLockToHeadMs = st.rollingLockToHeadMs;
        uiReadout.rollingLockToHeadRatio = st.rollingHeadshotRatio;
        uiReadout.rollingHeadshotRatio = st.rollingHeadshotRatio;
        uiReadout.maxBaselineDriftPercent = st.maxObservedTuningJumpFraction * 100.0f;
        uiReadout.abruptJumpFlagged = st.abruptTuningJumpFlagged;
        uiReadout.shoulderPeekSuppressedCount = rt.shoulderPeekSuppressedCount;
        uiReadout.airborneHoldCount = rt.airborneHoldCount;
        uiReadout.airborneApexFlickCount = rt.airborneApexFlickCount;
        OW::Config::PublishTacticalTelemetryReadout(uiReadout);
    }
}

// Records each PeekEmerge reaction window ONCE on initial detection rather than
// flooding the rolling ring buffer on every 300Hz countdown tick.
inline void ObserveCandidateTelemetryEvents(const OW::TargetCandidate& candidate,
                                            uint64_t nowMs) noexcept {
    auto& rt = RuntimeTactical();
    if (!candidate.valid) {
        rt.reactionEventRecorded = false;
        return;
    }

    // Track lock acquisition timestamp per (entityKey, actorGeneration) for Lock->Head ms.
    if (candidate.tier == OW::VisibilityTier::Engageable && candidate.entityKey != 0) {
        if (rt.lockedTargetKey != candidate.entityKey ||
            rt.lockedTargetGen != candidate.actorGeneration) {
            rt.lockedTargetKey = candidate.entityKey;
            rt.lockedTargetGen = candidate.actorGeneration;
            rt.lockAcquiredAtMs = nowMs;
            rt.lockHeadshotRecorded = false;
        }
    }

    if (candidate.transition == OW::TransitionKind::PeekEmerge &&
        candidate.reactionRemainingMs > 0.0f) {
        const bool sameEvent = rt.reactionEventRecorded &&
            rt.lastRecordedReactionKey == candidate.entityKey &&
            rt.lastRecordedReactionGen == candidate.actorGeneration;
        if (!sameEvent) {
            rt.reactionEventRecorded = true;
            rt.lastRecordedReactionKey = candidate.entityKey;
            rt.lastRecordedReactionGen = candidate.actorGeneration;
            rt.engine.TelemetryGuard().RecordReactionMs(candidate.reactionRemainingMs);
        }
    } else if (candidate.reactionRemainingMs <= 0.0f) {
        rt.reactionEventRecorded = false;
    }
}

inline void RecordTacticalShotTelemetry(const OW::TargetCandidate& candidate,
                                        uint64_t nowMs) noexcept {
    auto& rt = RuntimeTactical();
    const bool isHead = (candidate.boneId == OW::BONE_HEAD);
    rt.engine.TelemetryGuard().RecordShot(isHead);
    if (isHead && !rt.lockHeadshotRecorded &&
        candidate.entityKey != 0 &&
        rt.lockedTargetKey == candidate.entityKey &&
        rt.lockedTargetGen == candidate.actorGeneration &&
        nowMs >= rt.lockAcquiredAtMs) {
        const float lockMs = static_cast<float>(nowMs - rt.lockAcquiredAtMs);
        if (lockMs <= 3000.0f) {
            rt.engine.TelemetryGuard().RecordLockToHeadMs(lockMs);
        }
        rt.lockHeadshotRecorded = true;
    }
}

inline void RecordTacticalTelemetryDecision(const OW::TargetCandidate& candidate,
                                            const OW::Tactical::TacticalTickDecision& tDec) noexcept {
    auto& rt = RuntimeTactical();
    if (tDec.peekHold.classification == OW::Tactical::PeekBehaviorClass::ShoulderPeekHold) {
        if (!rt.shoulderPeekSuppressedActive || rt.lastCountedShoulderPeekKey != candidate.entityKey) {
            rt.shoulderPeekSuppressedActive = true;
            rt.lastCountedShoulderPeekKey = candidate.entityKey;
            ++rt.shoulderPeekSuppressedCount;
        }
    } else {
        rt.shoulderPeekSuppressedActive = false;
        rt.lastCountedShoulderPeekKey = 0;
    }
    if (tDec.airborne.active &&
        (tDec.airborne.mode == OW::Tactical::AirborneTacticalMode::PreHoldLanding ||
         tDec.airborne.mode == OW::Tactical::AirborneTacticalMode::ApexFlick)) {
        if (rt.lastCountedAirborneKey != candidate.entityKey ||
            rt.lastCountedAirborneMode != tDec.airborne.mode) {
            rt.lastCountedAirborneKey = candidate.entityKey;
            rt.lastCountedAirborneMode = tDec.airborne.mode;
            if (tDec.airborne.mode == OW::Tactical::AirborneTacticalMode::PreHoldLanding) {
                ++rt.airborneHoldCount;
            } else {
                ++rt.airborneApexFlickCount;
            }
        }
    } else if (!tDec.airborne.active) {
        rt.lastCountedAirborneKey = 0;
        rt.lastCountedAirborneMode = OW::Tactical::AirborneTacticalMode::None;
    }
}

inline void OnMicroTickEmittedPacket(int dx,
                                     int dy,
                                     uint64_t timestampUs,
                                     float yawCountsPerRad,
                                     float pitchCountsPerRad) noexcept {
    (void)RuntimeTactical().engine.KinematicTail().PushDispatchedMicroTick(
        dx, dy, timestampUs, yawCountsPerRad, pitchCountsPerRad);
}

inline OW::Humanizer::HumanizerMacroCommand BuildTailVelocityMacroCommand(
    uint64_t commandSeq,
    uint64_t receiptTimeUs,
    const Vector3& angularVelRadPerSec,
    float yawCountsPerRadian,
    float pitchCountsPerRadian,
    float pitchScale,
    float holdTimeoutMs = 20.0f) noexcept {
    OW::Humanizer::HumanizerMacroCommand tailCmd{};
    tailCmd.commandSeq = commandSeq;
    tailCmd.receiptTimeUs = receiptTimeUs;
    tailCmd.channelMode = OW::Humanizer::HumanizerChannelMode::DirectVelocity1kHz;
    tailCmd.hasTarget = false;
    tailCmd.insideHitboxStop = false;
    tailCmd.targetDeltaCountsX = 0.0f;
    tailCmd.targetDeltaCountsY = 0.0f;
    tailCmd.microFollowCountsX = 0.0f;
    tailCmd.microFollowCountsY = 0.0f;
    tailCmd.tailVelocityActive = true;
    const float safePitchScale = std::clamp(std::isfinite(pitchScale) ? pitchScale : 1.0f, 0.1f, 3.0f);
    // Exact 1ms velocity slice (counts/ms) integrated losslessly by AbCurvesFullBackend's
    // persistent 1kHz GRU renderer (never uses ABC_TARGET_UNAVAILABLE or 300Hz truncation).
    const float vxPerMs = std::isfinite(angularVelRadPerSec.Y)
        ? ((-angularVelRadPerSec.Y * yawCountsPerRadian) * 0.001f) : 0.0f;
    const float vyPerMs = std::isfinite(angularVelRadPerSec.X)
        ? ((angularVelRadPerSec.X * pitchCountsPerRadian * safePitchScale) * 0.001f) : 0.0f;
    tailCmd.tailVelCountsPerMsX = std::isfinite(vxPerMs) ? vxPerMs : 0.0f;
    tailCmd.tailVelCountsPerMsY = std::isfinite(vyPerMs) ? vyPerMs : 0.0f;
    tailCmd.tailHoldTimeoutMs = std::clamp(std::isfinite(holdTimeoutMs) ? holdTimeoutMs : 20.0f, 4.0f, 100.0f);
    tailCmd.yawCountsPerRadian = yawCountsPerRadian;
    tailCmd.pitchCountsPerRadian = pitchCountsPerRadian;
    tailCmd.intentGain = 1.0f;
    tailCmd.reversalEaseScale = 1.0f;
    tailCmd.transition = OW::Humanizer::HumanizerTransition::None;
    return tailCmd;
}

inline bool DispatchHumanizerTailVelocity(const Vector3& angularVelRadPerSec,
                                          uint64_t connectionEpoch = 0) noexcept {
    auto& rt = RuntimeTactical();
    if (!OW::Config::IsHumanizerMotionActive())
        return false;
    auto& humRt = OW::Humanizer::ActiveHumanizerRuntime();
    float yawCpr = 0.0f;
    float pitchCpr = 0.0f;
    OW::ResolveEffectiveOutputCountsPerRadian(
        OW::Config::ReadOutputConversionSnapshot(),
        OW::SnapshotLocalEntity().HeroID,
        OW::SnapshotViewMatrix(),
        yawCpr,
        pitchCpr);
    // angularVelRadPerSec is already true dispatched camera angular velocity (pitchScale
    // already reflected in observed countY/pitchCpr); pass pitchScale = 1.0f to avoid squaring it.
    const auto tailCmd = BuildTailVelocityMacroCommand(
        ++rt.macroCommandSeq,
        OW::TargetingDetail::MonotonicNowUs(),
        angularVelRadPerSec,
        yawCpr,
        pitchCpr,
        1.0f);
    auto& pacer = OW::RuntimeMicroTickPacer();
    if (connectionEpoch != 0) {
        const auto runtimeSnap = V2::Output::ActiveRuntimeSnapshot();
        pacer.SetExpectedSession(runtimeSnap.generation, connectionEpoch);
    }
    pacer.SetConversionCountsPerRadian(yawCpr, pitchCpr);
    humRt.UpdateMacroCommand(tailCmd);
    pacer.SetArmed(true);
    rt.humanizerArmedByBehavior = true;
    rt.softFadeIssued = false;
    return true;
}

inline void DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition transition) noexcept {
    auto& rt = RuntimeTactical();
    if (transition == OW::Humanizer::HumanizerTransition::HardReset) {
        rt.engine.InitiationGate().Reset();
        rt.softFadeIssued = false;
        if (rt.humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed()) {
            OW::RuntimeMicroTickPacer().SetArmed(false);
            OW::Humanizer::ActiveHumanizerRuntime().OnTransition(
                OW::Humanizer::HumanizerTransition::HardReset);
            rt.humanizerArmedByBehavior = false;
        }
    } else if (transition == OW::Humanizer::HumanizerTransition::SoftFade) {
        if ((rt.humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed()) &&
            !rt.softFadeIssued) {
            rt.softFadeIssued = true;
            OW::Humanizer::HumanizerMacroCommand fadeCmd{};
            fadeCmd.commandSeq = ++rt.macroCommandSeq;
            fadeCmd.receiptTimeUs = OW::TargetingDetail::MonotonicNowUs();
            fadeCmd.hasTarget = false;
            fadeCmd.insideHitboxStop = false;
            fadeCmd.tailVelocityActive = false;
            fadeCmd.targetDeltaCountsX = 0.0f;
            fadeCmd.targetDeltaCountsY = 0.0f;
            fadeCmd.microFollowCountsX = 0.0f;
            fadeCmd.microFollowCountsY = 0.0f;
            float fadeYawCpr = 0.0f;
            float fadePitchCpr = 0.0f;
            OW::ResolveEffectiveOutputCountsPerRadian(
                OW::Config::ReadOutputConversionSnapshot(),
                OW::SnapshotLocalEntity().HeroID,
                OW::SnapshotViewMatrix(),
                fadeYawCpr,
                fadePitchCpr);
            fadeCmd.yawCountsPerRadian = fadeYawCpr;
            fadeCmd.pitchCountsPerRadian = fadePitchCpr;
            fadeCmd.intentGain = 0.0f;
            fadeCmd.reversalEaseScale = 1.0f;
            fadeCmd.transition = OW::Humanizer::HumanizerTransition::SoftFade;
            // Enters the 20-30ms zero-input GRU decay window; once output settles to zero,
            // MicroTickOutputPacer auto-disarms SetArmed(false) without permanent spin leak.
            OW::Humanizer::ActiveHumanizerRuntime().UpdateMacroCommand(fadeCmd);
        }
    }
}

inline void PollSoftFadeAutoDisarm() noexcept {
    auto& rt = RuntimeTactical();
    if (!rt.softFadeIssued)
        return;
    auto& pacer = OW::RuntimeMicroTickPacer();
    const bool settled = OW::Humanizer::ActiveHumanizerRuntime().IsSoftFadeSettled();
    if (settled || !pacer.IsArmed()) {
        if (pacer.IsArmed())
            pacer.SetArmed(false);
        rt.humanizerArmedByBehavior = false;
        rt.softFadeIssued = false;
    }
}

inline void AbortActiveTailAndDisarm() noexcept {
    auto& rt = RuntimeTactical();
    rt.engine.KinematicTail().Abort();
    rt.lastTailStepUs = 0;
    rt.tailSawKeyUp = false;
    rt.tailUsesHumanizer = false;
    rt.firedTargetMissingFrames = 0;
    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
}

inline OW::Tactical::PureTriggerConfig ReadActivePureTriggerConfig() noexcept {
    OW::Tactical::PureTriggerConfig cfg{};
    cfg.delayMinMs = OW::Config::View_triggerbotDelayMinMs();
    cfg.delayMaxMs = OW::Config::View_triggerbotDelayMaxMs();
    cfg.clickHoldMaxMs = OW::Config::View_triggerbotClickHoldMaxMs();
    cfg.releaseOnShotConfirmed = OW::Config::View_triggerbotReleaseOnShotConfirmed();
    cfg.headIntentDeferEnabled = OW::Config::View_triggerbotHeadIntentDeferEnabled();
    cfg.headIntentMaxWaitMs = OW::Config::View_triggerbotHeadIntentMaxWaitMs();
    cfg.maxSweepSpeedGateEnabled = OW::Config::View_triggerbotMaxSweepSpeedGateEnabled();
    cfg.maxSweepSpeedDegPerSec = OW::Config::View_triggerbotMaxSweepSpeedDegPerSec();
    return OW::Tactical::SanitizePureTriggerConfig(cfg);
}

inline void ResetActivePureTriggerState() noexcept {
    auto& rt = RuntimeTactical();
    rt.triggerDelayFsm.Reset();
    rt.triggerConfirmedShot.Reset();
    rt.triggerHeadIntentDefer.Reset();
}

inline OW::Remake::BoneResolverOutput ResolveBehaviorBoneTick(
    OW::Remake::BehaviorKind kind,
    const OW::TargetCandidate& candidate,
    const Vector3& compensatedAimPoint,
    float dtSec,
    OW::SkeletonBoneMask userAllowedMask) noexcept {
    auto& rt = RuntimeTactical();
    const auto& preset = OW::Config::View_activeResolvedBehaviorPreset();
    const auto fovSnap = OW::TargetingDetail::SnapshotFovRuntimeContext();
    const auto intentSnap = OW::TargetingDetail::SnapshotIntentState();

    OW::Remake::BoneResolverInput in{};
    in.solution = OW::TargetSolution::FromCandidate(candidate);
    in.bonePolicy = preset.bonePolicy;
    in.cameraPos = fovSnap.valid ? fovSnap.camera : OW::TargetingDetail::CameraPosition();
    in.viewForward = fovSnap.valid ? fovSnap.forward : Vector3{0.0f, 0.0f, 1.0f};
    in.viewMatrix = OW::SnapshotViewMatrix();
    in.hasViewMatrix = true;
    in.screenSize = OW::ScreenSizeSnapshot();
    in.crosshair = OW::TargetingDetail::CrosshairCenter();
    const bool hasRawAnchor =
        std::isfinite(candidate.rawAimPoint.X) &&
        std::isfinite(candidate.rawAimPoint.Y) &&
        std::isfinite(candidate.rawAimPoint.Z) &&
        (candidate.rawAimPoint.X != 0.0f ||
         candidate.rawAimPoint.Y != 0.0f ||
         candidate.rawAimPoint.Z != 0.0f);
    in.leadOffset = hasRawAnchor ? (compensatedAimPoint - candidate.rawAimPoint) : Vector3{};
    in.dtSec = dtSec;
    in.humanActiveDrag = intentSnap.activeDrag && intentSnap.residualValid;
    in.humanResidualNormDeg = intentSnap.residualValid ? intentSnap.residualNormDeg : 0.0f;
    in.isSplashOrExplosiveWeapon = candidate.weaponSpec != nullptr &&
        candidate.weaponSpec->aimClass == OW::AimClass::ProjectileExplosive;
    in.isBeamOrNonHeadshotWeapon = (candidate.weaponSpec != nullptr &&
        candidate.weaponSpec->aimClass == OW::AimClass::Beam) ||
        candidate.aimPriority == OW::AimPriority::BodyCenter;
    in.userAllowedBoneMask = userAllowedMask;
    in.flick2ndTriggerGate = preset.flick2ndTriggerGate;
    in.flick2ndBoxPadding = preset.flick2ndBoxPadding;
    in.flick2ndInnerRadius = preset.flick2ndInnerRadius;
    in.flick2ndInnerSmoothScale = preset.flick2ndInnerSmoothScale;
    in.flick2ndInnerPlanner = preset.flick2ndInnerPlanner;
    return rt.boneResolver.Resolve(kind, in);
}

inline OW::Tactical::TacticalTickDecision EvaluateBehaviorTacticalTick(
    const OW::TargetCandidate& candidate,
    const Vector3& cameraPos,
    const Vector3& baseAimPoint,
    uint64_t nowMs,
    uint64_t nowUs,
    bool localWeaponSupportsCharge,
    float targetErrYawDeg,
    float targetErrPitchDeg,
    const OW::Tactical::TacticalPolicyConfig& tCfg,
    OW::Humanizer::HumanizerMacroCommand* outHumCmd = nullptr,
    bool skipMicroOffset = false) noexcept {
    auto& rt = RuntimeTactical();
    const auto embreeSnap = candidate.visibilityCapabilities.staticWorldQuery
        ? OW::RayRuntime::SnapshotEmbreeScene()
        : OW::EmbreeWorld::CompiledScenePtr{};

    OW::Tactical::TacticalTickInput tIn{};
    tIn.candidate = &candidate;
    tIn.cameraPos = cameraPos;
    tIn.baseAimPoint = baseAimPoint;
    tIn.nowMs = nowMs;
    tIn.nowUs = nowUs;
    tIn.localWeaponSupportsCharge = localWeaponSupportsCharge;
    tIn.embreeScene = (embreeSnap && embreeSnap->Valid()) ? embreeSnap.get() : nullptr;
    tIn.targetErrYawDeg = targetErrYawDeg;
    tIn.targetErrPitchDeg = targetErrPitchDeg;
    float effYawCpr = 0.0f;
    float effPitchCpr = 0.0f;
    OW::ResolveEffectiveOutputCountsPerRadian(
        OW::Config::ReadOutputConversionSnapshot(),
        OW::SnapshotLocalEntity().HeroID,
        OW::SnapshotViewMatrix(),
        effYawCpr,
        effPitchCpr);
    tIn.yawCountsPerRad = effYawCpr;
    tIn.pitchCountsPerRad = effPitchCpr;
    tIn.staticTakeoverMode = OW::Config::View_activeResolvedBehaviorPreset().UsesStaticTakeover();
    tIn.skipMicroOffset = skipMicroOffset;

    OW::Tactical::TacticalTickDecision tDec{};
    if (tIn.staticTakeoverMode) {
        std::lock_guard<std::mutex> lock(OW::TargetingDetail::RuntimeIntentEngineMutex());
        tIn.intentEngine = &OW::TargetingDetail::RuntimeIntentEngineStorage();
        tDec = rt.engine.Evaluate(tIn, tCfg, outHumCmd);
    } else {
        tDec = rt.engine.Evaluate(tIn, tCfg, outHumCmd);
    }

    RecordTacticalTelemetryDecision(candidate, tDec);
    return tDec;
}

// Drives 1kHz ABCurves Humanizer + MicroTickOutputPacer when either:
//   - Axis 2 is ABCurves Neural Planner (`NeuralPlanner` channel), OR
//   - Axis 2 is a Rule Planner AND Axis 3 is ABCurves 1kHz GRU Renderer (`DirectVelocity1kHz` channel).
// Returns true if 1kHz Humanizer owns mouse motion this tick (caller skips 300Hz SendMouseMove).
// Returns false if Direct 300Hz Q16 is selected or abcurves.dll fell back (caller dispatches via SendMouseMove).
template <typename AimDataT>
inline bool TryDispatchHumanizerMotion(
    uint64_t connectionEpoch,
    uint64_t targetKey,
    const AimDataT& aim,
    const OW::TargetCandidate& candidate,
    bool insideHitboxStop,
    const Vector3& inHitboxTargetAngle,
    bool hasMicroFollow,
    float intentGain,
    float reversalEaseScale,
    const OW::Humanizer::HumanizerMacroCommand* preFilledTakeoverCmd = nullptr,
    const Vector3* directRuleOutputDeltaRad = nullptr,
    float directTickDurationMs = 3.333f,
    bool staticTakeoverEngaged = true) noexcept {
    auto& rt = RuntimeTactical();
    if (OW::RuntimeMouseMoveOwnership().IsPacerSoftMuted()) {
        if (rt.humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed()) {
            DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
        }
        return true;
    }

    const auto& activePreset = OW::Config::View_activeResolvedBehaviorPreset();
    const bool useNeuralPlanner = activePreset.UsesAbCurvesNeuralPlanner();
    const bool use1kHzRendererOnly = !useNeuralPlanner && activePreset.UsesAbCurves1kHzRenderer();
    if ((!useNeuralPlanner && !use1kHzRendererOnly) || !OW::Config::IsHumanizerSelected()) {
        if (rt.humanizerArmedByBehavior) {
            DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
        }
        return false;
    }

    auto& humRt = OW::Humanizer::ActiveHumanizerRuntime();
    if (!humRt.SyncFromConfig(false) || !OW::Config::IsHumanizerMotionActive()) {
        if (rt.humanizerArmedByBehavior) {
            DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
        }
        return false;
    }

    const bool backendReady = useNeuralPlanner
        ? humRt.Backend().IsReadyForNeuralPlanner()
        : (humRt.Backend().IsReadyForRendererOnly() && directRuleOutputDeltaRad != nullptr);
    if (!backendReady) {
        if (rt.humanizerArmedByBehavior) {
            DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
        }
        return false;
    }

    const auto runtimeSnap = V2::Output::ActiveRuntimeSnapshot();
    float yawCpr = 0.0f;
    float pitchCpr = 0.0f;
    OW::ResolveEffectiveOutputCountsPerRadian(
        OW::Config::ReadOutputConversionSnapshot(),
        OW::SnapshotLocalEntity().HeroID,
        OW::SnapshotViewMatrix(),
        yawCpr,
        pitchCpr);
    const float pitchScale = std::clamp(OW::Config::View_aimbotPitchScale(), 0.1f, 3.0f);

    auto& pacer = OW::RuntimeMicroTickPacer();
    pacer.SetExpectedSession(runtimeSnap.generation, connectionEpoch);
    pacer.SetConversionCountsPerRadian(yawCpr, pitchCpr);

    OW::Humanizer::HumanizerMacroCommand cmd{};
    if (preFilledTakeoverCmd != nullptr) {
        cmd = *preFilledTakeoverCmd;
    }
    cmd.commandSeq = ++rt.macroCommandSeq;
    // Salt targetKey with actorGeneration so same-slot respawns cleanly reset
    // StaticTakeover engagement and initiation prefix in the 1kHz backend.
    cmd.targetKey = (candidate.actorGeneration != 0)
        ? (targetKey ^ (candidate.actorGeneration * 0x9E3779B97F4A7C15ULL))
        : targetKey;
    cmd.captureTimeUs = candidate.entitySnapshot.sample_time_us;
    cmd.receiptTimeUs = OW::TargetingDetail::MonotonicNowUs();
    cmd.hasTarget = aim.valid;
    cmd.insideHitboxStop = insideHitboxStop;  // SoftFade inside hitbox: NEVER calls HardReset!
    cmd.yawCountsPerRadian = yawCpr;
    cmd.pitchCountsPerRadian = pitchCpr;
    cmd.intentGain = std::isfinite(intentGain) ? std::clamp(intentGain, 0.0f, 1.0f) : 0.0f;
    cmd.reversalEaseScale = std::isfinite(reversalEaseScale) ? std::clamp(reversalEaseScale, 0.0f, 1.0f) : 1.0f;
    cmd.staticTakeoverGateOwnedByProducer = activePreset.UsesStaticTakeover();
    cmd.staticTakeoverEngaged = !activePreset.UsesStaticTakeover() || staticTakeoverEngaged;

    if (use1kHzRendererOnly) {
        cmd.channelMode = OW::Humanizer::HumanizerChannelMode::DirectVelocity1kHz;
        cmd.directVelocityActive = true;
        cmd.tailVelocityActive = false;
        cmd.targetDeltaCountsX = 0.0f;
        cmd.targetDeltaCountsY = 0.0f;
        cmd.microFollowCountsX = 0.0f;
        cmd.microFollowCountsY = 0.0f;
        cmd.directDeltaCountsX = 0.0f;
        cmd.directDeltaCountsY = 0.0f;
        cmd.directTickDurationMs = std::clamp(
            std::isfinite(directTickDurationMs) ? directTickDurationMs : 3.333f,
            0.5f, 50.0f);
        const Vector3& ruleDelta = *directRuleOutputDeltaRad;
        const float dPitch = std::isfinite(ruleDelta.X) ? ruleDelta.X : 0.0f;
        const float dYaw = std::isfinite(ruleDelta.Y) ? WrapAngleRad(ruleDelta.Y) : 0.0f;
        if (insideHitboxStop) {
            if (hasMicroFollow) {
                // AbCurvesFullBackend handles `insideHitboxStop` ahead of `useDirectVelocity`
                // and consumes `microFollowCountsX/Y` while zeroing `directRemainingX_/Y_`.
                cmd.microFollowCountsX = -dYaw * yawCpr;
                cmd.microFollowCountsY =  dPitch * pitchCpr * pitchScale;
            }
        } else {
            cmd.directDeltaCountsX = -dYaw * yawCpr;
            cmd.directDeltaCountsY =  dPitch * pitchCpr * pitchScale;
        }
    } else {
        cmd.channelMode = OW::Humanizer::HumanizerChannelMode::NeuralPlanner;
        cmd.directVelocityActive = false;
        cmd.tailVelocityActive = false;
        const float errPitch = aim.target_angle.X - aim.local_angle.X;
        const float errYaw = WrapAngleRad(aim.target_angle.Y - aim.local_angle.Y);
        cmd.targetDeltaCountsX = -errYaw * yawCpr;
        cmd.targetDeltaCountsY =  errPitch * pitchCpr * pitchScale;

        if (insideHitboxStop && hasMicroFollow) {
            const float followPitch = inHitboxTargetAngle.X - aim.local_angle.X;
            const float followYaw = WrapAngleRad(inHitboxTargetAngle.Y - aim.local_angle.Y);
            cmd.microFollowCountsX = -followYaw * yawCpr;
            cmd.microFollowCountsY =  followPitch * pitchCpr * pitchScale;
        } else {
            cmd.microFollowCountsX = 0.0f;
            cmd.microFollowCountsY = 0.0f;
        }
        cmd.taskMode = activePreset.UsesStaticTakeover()
            ? OW::Humanizer::HumanizerTaskMode::StaticTakeover
            : OW::Humanizer::HumanizerTaskMode::Continuous;
        const auto activeTacCfg = ReadActiveTacticalConfig();
        cmd.staticTakeover = {
            activeTacCfg.initiation.minSpeedDegPerSec,
            activeTacCfg.initiation.alignmentThreshold,
            activeTacCfg.initiation.takeoverFovDeg,
            activeTacCfg.initiation.microAdjustHandsOff,
            activeTacCfg.initiation.microAdjustThresholdDeg
        };
        if (cmd.taskMode == OW::Humanizer::HumanizerTaskMode::StaticTakeover &&
            cmd.initiationSampleCount == 0) {
            std::array<OW::IntentEngine::HumanResidualSample, OW::Humanizer::Abi::kRawHistorySampleCount> hist{};
            size_t n = 0;
            {
                std::lock_guard<std::mutex> lock(OW::TargetingDetail::RuntimeIntentEngineMutex());
                n = OW::TargetingDetail::RuntimeIntentEngineStorage().CopyRecentHumanResiduals(
                    hist.data(), hist.size(), 150000ULL, 0ULL, yawCpr, pitchCpr);
            }
            cmd.initiationSampleCount = static_cast<std::uint16_t>(n);
            for (size_t i = 0; i < n; ++i) {
                cmd.initiationSamples[i] = {
                    hist[i].residualCountX, hist[i].residualCountY,
                    static_cast<std::uint32_t>(std::clamp<uint64_t>(hist[i].dtUs, 1ULL, 100000ULL)),
                    hist[i].timestampUs
                };
            }
        }
    }

    humRt.UpdateMacroCommand(cmd);
    pacer.SetArmed(true);
    rt.humanizerArmedByBehavior = true;
    rt.softFadeIssued = false;
    return true;
}

} // namespace OW::AimBridge
