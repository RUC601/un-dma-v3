#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>

#include "Features/aim/tactical/TacticalPolicyEngine.hpp"
#include "Features/humanizer/HumanizerRuntime.hpp"
#include "Game/RayRuntime.hpp"
#include "Game/Target.hpp"
#include "Utils/Config.hpp"
#include "output/MicroTickOutputPacer.hpp"
#include "output/OutputRuntime.hpp"

namespace OW::AimBridge {

inline constexpr float kPiF = 3.14159265358979323846f;

// Shortest angular delta wrapped into [-pi, pi] to guarantee zero 360-degree seam jumps.
inline float WrapAngleRad(float deltaRad) noexcept {
    if (!std::isfinite(deltaRad))
        return 0.0f;
    while (deltaRad >  kPiF) deltaRad -= 2.0f * kPiF;
    while (deltaRad < -kPiF) deltaRad += 2.0f * kPiF;
    return deltaRad;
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
inline bool EvaluateTrueCandidateHitWindow(const OW::TargetCandidate& candidate,
                                           const Vector3& viewAngle,
                                           const Vector3& cameraPos,
                                           const Vector3& trueAimPoint,
                                           OW::SkeletonBoneMask allowedMask) noexcept {
    if (!candidate.valid)
        return false;
    const Vector3 trueTargetAngle = ComputeWrappedTargetEuler(
        cameraPos, trueAimPoint, viewAngle);
    const Vector3 trueSampleDisplacement = trueAimPoint - candidate.aimPoint;
    return OW::InCandidateHitWindow(
        candidate, viewAngle, trueTargetAngle, cameraPos,
        trueAimPoint, allowedMask, trueSampleDisplacement);
}

struct TacticalRuntimeStorage {
    OW::Tactical::TacticalPolicyEngine engine{};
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
    OW::Config::TacticalPolicyConfig lastSyncedConfig{};
    uint64_t lastPostKillStepUs = 0;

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
    OW::Tactical::TacticalPolicyConfig out{};
    out.masterEnabled = cfg.tacticalEnabled;
    out.initiation.enabled = cfg.tacticalInitiationTakeover;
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
    return out;
}

inline void SyncTacticalRuntimeConfig(const OW::Tactical::TacticalPolicyConfig& tCfg,
                                      uint64_t nowMs,
                                      uint64_t localHeroId = 0) noexcept {
    auto& rt = RuntimeTactical();
    const auto rawCfg = OW::Config::ReadTacticalPolicyConfig();
    if (!rt.reactionConfigSynced || !(rawCfg == rt.lastSyncedConfig)) {
        rt.lastSyncedConfig = rawCfg;
        rt.reactionConfigSynced = true;
        OW::PreAim::ReactionDelayConfig rCfg{};
        if (tCfg.masterEnabled && tCfg.reaction.enabled) {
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

inline OW::Humanizer::HumanizerMacroCommand BuildPostKillGlideMacroCommand(
    uint64_t commandSeq,
    uint64_t receiptTimeUs,
    const Vector3& angularDeltaRad,
    float yawCountsPerRadian,
    float pitchCountsPerRadian,
    float pitchScale) noexcept {
    OW::Humanizer::HumanizerMacroCommand glideCmd{};
    glideCmd.commandSeq = commandSeq;
    glideCmd.receiptTimeUs = receiptTimeUs;
    glideCmd.hasTarget = false;
    glideCmd.insideHitboxStop = true;
    glideCmd.targetDeltaCountsX = 0.0f;
    glideCmd.targetDeltaCountsY = 0.0f;
    const float safePitchScale = std::clamp(std::isfinite(pitchScale) ? pitchScale : 1.0f, 0.1f, 3.0f);
    const float dx = std::isfinite(angularDeltaRad.Y) ? (-angularDeltaRad.Y * yawCountsPerRadian) : 0.0f;
    const float dy = std::isfinite(angularDeltaRad.X) ? ( angularDeltaRad.X * pitchCountsPerRadian * safePitchScale) : 0.0f;
    glideCmd.microFollowCountsX = std::isfinite(dx) ? dx : 0.0f;
    glideCmd.microFollowCountsY = std::isfinite(dy) ? dy : 0.0f;
    glideCmd.yawCountsPerRadian = yawCountsPerRadian;
    glideCmd.pitchCountsPerRadian = pitchCountsPerRadian;
    glideCmd.intentGain = 1.0f;
    glideCmd.reversalEaseScale = 1.0f;
    glideCmd.transition = OW::Humanizer::HumanizerTransition::None;
    return glideCmd;
}

inline bool DispatchHumanizerPostKillGlide(const Vector3& angularDeltaRad) noexcept {
    auto& rt = RuntimeTactical();
    if (!OW::Config::IsHumanizerMotionActive())
        return false;
    auto& humRt = OW::Humanizer::ActiveHumanizerRuntime();
    const float yawCpr = OW::Config::OutputYawCountsPerRadian();
    const float pitchCpr = OW::Config::OutputPitchCountsPerRadian();
    const float pitchScale = std::clamp(OW::Config::View_aimbotPitchScale(), 0.1f, 3.0f);
    const auto glideCmd = BuildPostKillGlideMacroCommand(
        ++rt.macroCommandSeq,
        OW::TargetingDetail::MonotonicNowUs(),
        angularDeltaRad,
        yawCpr,
        pitchCpr,
        pitchScale);
    humRt.UpdateMacroCommand(glideCmd);
    OW::RuntimeMicroTickPacer().SetConversionCountsPerRadian(yawCpr, pitchCpr);
    OW::RuntimeMicroTickPacer().SetArmed(true);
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
        if (rt.humanizerArmedByBehavior && !rt.softFadeIssued) {
            rt.softFadeIssued = true;
            OW::Humanizer::HumanizerMacroCommand fadeCmd{};
            fadeCmd.commandSeq = ++rt.macroCommandSeq;
            fadeCmd.receiptTimeUs = OW::TargetingDetail::MonotonicNowUs();
            fadeCmd.hasTarget = false;
            fadeCmd.insideHitboxStop = true;
            fadeCmd.targetDeltaCountsX = 0.0f;
            fadeCmd.targetDeltaCountsY = 0.0f;
            fadeCmd.microFollowCountsX = 0.0f;
            fadeCmd.microFollowCountsY = 0.0f;
            fadeCmd.yawCountsPerRadian = OW::Config::OutputYawCountsPerRadian();
            fadeCmd.pitchCountsPerRadian = OW::Config::OutputPitchCountsPerRadian();
            fadeCmd.intentGain = 0.0f;
            fadeCmd.reversalEaseScale = 1.0f;
            fadeCmd.transition = OW::Humanizer::HumanizerTransition::SoftFade;
            // UpdateMacroCommand already dispatches OnTransition(fadeCmd.transition).
            OW::Humanizer::ActiveHumanizerRuntime().UpdateMacroCommand(fadeCmd);
        }
    }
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
    OW::Humanizer::HumanizerMacroCommand* outHumCmd = nullptr) noexcept {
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
    tIn.yawCountsPerRad = OW::Config::OutputYawCountsPerRadian();
    tIn.pitchCountsPerRad = OW::Config::OutputPitchCountsPerRadian();
    tIn.staticTakeoverMode = OW::Config::IsHumanizerStaticSelected();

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

// Drives 1kHz ABCurves Humanizer + MicroTickOutputPacer when Humanizer is active and loaded.
// Returns true if Humanizer owns mouse motion this tick (caller skips traditional smoothing/SendMouseMove).
// Returns false if Humanizer is disabled or fell back to traditional smoothers (missing abcurves.dll).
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
    const OW::Humanizer::HumanizerMacroCommand* preFilledTakeoverCmd = nullptr) noexcept {
    auto& rt = RuntimeTactical();
    if (!OW::Config::IsHumanizerSelected()) {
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

    const auto runtimeSnap = V2::Output::ActiveRuntimeSnapshot();
    const float yawCpr = OW::Config::OutputYawCountsPerRadian();
    const float pitchCpr = OW::Config::OutputPitchCountsPerRadian();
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
    cmd.yawCountsPerRadian = yawCpr;
    cmd.pitchCountsPerRadian = pitchCpr;
    cmd.intentGain = std::clamp(intentGain, 0.0f, 1.0f);
    cmd.reversalEaseScale = std::clamp(reversalEaseScale, 0.0f, 1.0f);
    cmd.taskMode = OW::Config::IsHumanizerStaticSelected()
        ? OW::Humanizer::HumanizerTaskMode::StaticTakeover
        : OW::Humanizer::HumanizerTaskMode::Continuous;
    const auto tacCfg = OW::Config::ReadTacticalPolicyConfig();
    cmd.staticTakeover = {
        tacCfg.staticMinSpeedDegPerSec,
        tacCfg.staticAlignmentThreshold,
        tacCfg.staticTakeoverFovDeg,
        tacCfg.staticMicroAdjustHandsOff,
        tacCfg.staticMicroAdjustThresholdDeg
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
    humRt.UpdateMacroCommand(cmd);
    pacer.SetArmed(true);
    rt.humanizerArmedByBehavior = true;
    rt.softFadeIssued = false;
    return true;
}

} // namespace OW::AimBridge
