#pragma once

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "Game/BehaviorPreset.hpp"
#include "config/AimPlanJson.hpp"
#include "config/FileTransaction.hpp"

#pragma push_macro("min")
#pragma push_macro("max")
#undef min
#undef max
#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#pragma pop_macro("max")
#pragma pop_macro("min")

namespace OW::Config::BehaviorPresetJson {

using Value = rapidjson::Value;
using Allocator = rapidjson::Document::AllocatorType;
using namespace OW::AimPlan::Json;

inline Value RefToJson(const OW::Remake::BehaviorPresetRef& rawRef, Allocator& a) {
    OW::Remake::BehaviorPresetRef ref = rawRef;
    OW::Remake::NormalizeBehaviorPresetRef(ref);
    Value v(rapidjson::kObjectType);
    Put(v, "presetId", ref.presetId, a);
    return v;
}

inline OW::Remake::BehaviorPresetRef RefFromJson(const Value& v,
                                                 OW::Remake::BehaviorPresetRef fallback = {}) {
    OW::Remake::BehaviorPresetRef ref = fallback;
    if (v.IsObject()) {
        Read(v, "presetId", ref.presetId);
    }
    OW::Remake::NormalizeBehaviorPresetRef(ref);
    return ref;
}

inline Value PresetToJson(const OW::Remake::BehaviorPreset& raw, Allocator& a) {
    OW::Remake::BehaviorPreset p = raw;
    OW::Remake::NormalizeBehaviorPreset(p);

    Value v(rapidjson::kObjectType);
    Put(v, "id", p.id, a);
    Text(v, "name", p.name, a);
    Put(v, "builtIn", p.builtIn, a);
    Put(v, "behavior", static_cast<int>(p.behavior), a);
    Put(v, "firePolicy", p.firePolicy, a);
    Put(v, "releaseToFire", p.releaseToFire, a);
    Put(v, "autoCharge", p.autoCharge, a);
    Put(v, "releaseExecution", p.releaseExecution, a);
    Put(v, "minCharge", p.minCharge, a);
    Put(v, "maxCharge", p.maxCharge, a);
    Put(v, "chargeFallbackMs", p.chargeFallbackMs, a);
    Put(v, "releaseAimTimeoutMs", p.releaseAimTimeoutMs, a);
    Put(v, "speedScale", p.speedScale, a);
    Put(v, "pitchScale", p.pitchScale, a);
    Put(v, "maxAimTimeMs", p.maxAimTimeMs, a);
    Put(v, "stopAssistInsideHitbox", p.stopAssistInsideHitbox, a);
    Put(v, "trackingDeadzone", p.trackingDeadzone, a);

    {
        Value sl(rapidjson::kObjectType);
        Put(sl, "enabled", p.startLimiter.enabled, a);
        Put(sl, "initialCapDegPerSec", p.startLimiter.initialCapDegPerSec, a);
        Put(sl, "capRiseDegPerSec2", p.startLimiter.capRiseDegPerSec2, a);
        Put(sl, "restartOnTargetChange", p.startLimiter.restartOnTargetChange, a);
        v.AddMember("startLimiter", sl, a);
    }

    Put(v, "flickShotClampMs", p.flickShotClampMs, a);
    Put(v, "flickPostFireDelayMs", p.flickPostFireDelayMs, a);
    Put(v, "flick2ndTriggerGate", p.flick2ndTriggerGate, a);
    Put(v, "flick2ndBoxPadding", p.flick2ndBoxPadding, a);
    Put(v, "flick2ndInnerRadius", p.flick2ndInnerRadius, a);
    Put(v, "flick2ndInnerSmoothScale", p.flick2ndInnerSmoothScale, a);
    Put(v, "flick2ndInnerPlanner", static_cast<int>(p.flick2ndInnerPlanner), a);
    Put(v, "magneticShotIntervalMs", p.magneticShotIntervalMs, a);
    Put(v, "magneticPostFirePauseMs", p.magneticPostFirePauseMs, a);
    Put(v, "magneticRecoveryMs", p.magneticRecoveryMs, a);
    Put(v, "magneticPostFireYawScale", p.magneticPostFireYawScale, a);
    Put(v, "magneticPostFirePitchScale", p.magneticPostFirePitchScale, a);
    Put(v, "magneticPreFireBoostWindowMs", p.magneticPreFireBoostWindowMs, a);
    Put(v, "magneticPreFireBoostScale", p.magneticPreFireBoostScale, a);

    Put(v, "engagementGate", static_cast<int>(p.engagementGate), a);
    Put(v, "planner", static_cast<int>(p.planner), a);
    Put(v, "renderer", static_cast<int>(p.renderer), a);
    Put(v, "countModel", static_cast<int>(p.countModel), a);
    Put(v, "useQ16Convergence", p.useQ16Convergence, a);
    Put(v, "angleThenPixelsWindowDeg", p.angleThenPixelsWindowDeg, a);
    v.AddMember("motionParams", MotionJson(p.motionParams, a), a);

    Put(v, "abCurvesCommitMs", p.abCurvesCommitMs, a);
    Put(v, "abCurvesStaticMinSpeedDegPerSec", p.abCurvesStaticMinSpeedDegPerSec, a);
    Put(v, "abCurvesStaticAlignThreshold", p.abCurvesStaticAlignThreshold, a);
    Put(v, "abCurvesStaticTakeoverFovDeg", p.abCurvesStaticTakeoverFovDeg, a);
    Put(v, "abCurvesStaticMicroHandsOff", p.abCurvesStaticMicroHandsOff, a);
    Put(v, "abCurvesStaticMicroThresholdDeg", p.abCurvesStaticMicroThresholdDeg, a);

    {
        Value bp(rapidjson::kObjectType);
        Put(bp, "continuousAnchorEnabled", p.bonePolicy.continuousAnchorEnabled, a);
        Put(bp, "lowerBodyPassiveCatch", p.bonePolicy.lowerBodyPassiveCatch, a);
        Put(bp, "safeEnvelopeRadiusScale", p.bonePolicy.safeEnvelopeRadiusScale, a);
        Put(bp, "xRecenterTauMs", p.bonePolicy.xRecenterTauMs, a);
        Put(bp, "yRecenterTauMs", p.bonePolicy.yRecenterTauMs, a);
        Put(bp, "handDwellFreezeMs", p.bonePolicy.handDwellFreezeMs, a);
        Put(bp, "boneTransitionMs", p.bonePolicy.boneTransitionMs, a);
        Put(bp, "excludeLimbsByDefault", p.bonePolicy.excludeLimbsByDefault, a);
        Put(bp, "allowLimbsOnLeakShot", p.bonePolicy.allowLimbsOnLeakShot, a);
        Put(bp, "allowLimbsOnExecuteHp", p.bonePolicy.allowLimbsOnExecuteHp, a);
        v.AddMember("bonePolicy", bp, a);
    }

    {
        Value sw(rapidjson::kObjectType);
        Put(sw, "rampInManualMs", p.switchingFeel.rampInManualMs, a);
        Put(sw, "rampInAutoMs", p.switchingFeel.rampInAutoMs, a);
        Put(sw, "crossoverRejectionEnabled", p.switchingFeel.crossoverRejectionEnabled, a);
        Put(sw, "crossoverMinDwellMs", p.switchingFeel.crossoverMinDwellMs, a);
        Put(sw, "postKillSwitchWindowMs", p.switchingFeel.postKillSwitchWindowMs, a);
        v.AddMember("switchingFeel", sw, a);
    }

    {
        Value tm(rapidjson::kObjectType);
        Put(tm, "postKillEnabled", p.tailMotion.postKillEnabled, a);
        Put(tm, "postKillLagMinMs", p.tailMotion.postKillLagMinMs, a);
        Put(tm, "postKillLagMaxMs", p.tailMotion.postKillLagMaxMs, a);
        Put(tm, "postKillDecayTauMs", p.tailMotion.postKillDecayTauMs, a);
        Put(tm, "postReleaseEnabled", p.tailMotion.postReleaseEnabled, a);
        Put(tm, "postReleaseAlpha", p.tailMotion.postReleaseAlpha, a);
        Put(tm, "postReleaseDurationMs", p.tailMotion.postReleaseDurationMs, a);
        Put(tm, "postReleaseMaxDeg", p.tailMotion.postReleaseMaxDeg, a);
        Put(tm, "postFireEnabled", p.tailMotion.postFireEnabled, a);
        Put(tm, "postFireSubmitFenceMs", p.tailMotion.postFireSubmitFenceMs, a);
        Put(tm, "postFireAlpha", p.tailMotion.postFireAlpha, a);
        Put(tm, "postFireDurationMs", p.tailMotion.postFireDurationMs, a);
        Put(tm, "postFirePitchRecoilScale", p.tailMotion.postFirePitchRecoilScale, a);
        Put(tm, "postFireMaxDeg", p.tailMotion.postFireMaxDeg, a);
        v.AddMember("tailMotion", tm, a);
    }

    {
        Value tac(rapidjson::kObjectType);
        Put(tac, "embreePeekHold", p.tactical.embreePeekHold, a);
        Put(tac, "shoulderPeekMaxExposure", p.tactical.shoulderPeekMaxExposure, a);
        Put(tac, "shoulderPeekMaxMs", p.tactical.shoulderPeekMaxMs, a);
        Put(tac, "dynamicParkMarginM", p.tactical.dynamicParkMarginM, a);
        Put(tac, "airborneMixedPolicy", p.tactical.airborneMixedPolicy, a);
        Put(tac, "airborneHoldProb", p.tactical.airborneHoldProb, a);
        Put(tac, "randomizedReaction", p.tactical.randomizedReaction, a);
        Put(tac, "reactionStdMeanMs", p.tactical.reactionStdMeanMs, a);
        Put(tac, "reactionStdSigmaMs", p.tactical.reactionStdSigmaMs, a);
        Put(tac, "reactionHiMobMeanMs", p.tactical.reactionHiMobMeanMs, a);
        Put(tac, "reactionHiMobSigmaMs", p.tactical.reactionHiMobSigmaMs, a);
        Put(tac, "reactionPreparedMeanMs", p.tactical.reactionPreparedMeanMs, a);
        Put(tac, "targetMicroOffset", p.tactical.targetMicroOffset, a);
        v.AddMember("tactical", tac, a);
    }

    return v;
}

inline OW::Remake::BehaviorPreset PresetFromJson(const Value& v) {
    OW::Remake::BehaviorPreset p{};
    if (!v.IsObject()) {
        OW::Remake::NormalizeBehaviorPreset(p);
        return p;
    }

    Read(v, "id", p.id);
    if (v.HasMember("name") && v["name"].IsString())
        p.name.assign(v["name"].GetString(), v["name"].GetStringLength());
    Read(v, "builtIn", p.builtIn);

    int behaviorInt = static_cast<int>(p.behavior);
    Read(v, "behavior", behaviorInt);
    p.behavior = OW::Remake::ClampBehaviorKind(behaviorInt);

    Read(v, "firePolicy", p.firePolicy);
    Read(v, "releaseToFire", p.releaseToFire);
    Read(v, "autoCharge", p.autoCharge);
    Read(v, "releaseExecution", p.releaseExecution);
    Read(v, "minCharge", p.minCharge);
    Read(v, "maxCharge", p.maxCharge);
    Read(v, "chargeFallbackMs", p.chargeFallbackMs);
    Read(v, "releaseAimTimeoutMs", p.releaseAimTimeoutMs);
    Read(v, "speedScale", p.speedScale);
    Read(v, "pitchScale", p.pitchScale);
    Read(v, "maxAimTimeMs", p.maxAimTimeMs);
    Read(v, "stopAssistInsideHitbox", p.stopAssistInsideHitbox);
    Read(v, "trackingDeadzone", p.trackingDeadzone);

    if (v.HasMember("startLimiter") && v["startLimiter"].IsObject()) {
        const auto& sl = v["startLimiter"];
        Read(sl, "enabled", p.startLimiter.enabled);
        Read(sl, "initialCapDegPerSec", p.startLimiter.initialCapDegPerSec);
        Read(sl, "capRiseDegPerSec2", p.startLimiter.capRiseDegPerSec2);
        Read(sl, "restartOnTargetChange", p.startLimiter.restartOnTargetChange);
    }

    Read(v, "flickShotClampMs", p.flickShotClampMs);
    Read(v, "flickPostFireDelayMs", p.flickPostFireDelayMs);
    Read(v, "flick2ndTriggerGate", p.flick2ndTriggerGate);
    Read(v, "flick2ndBoxPadding", p.flick2ndBoxPadding);
    Read(v, "flick2ndInnerRadius", p.flick2ndInnerRadius);
    Read(v, "flick2ndInnerSmoothScale", p.flick2ndInnerSmoothScale);
    int innerPlannerInt = static_cast<int>(p.flick2ndInnerPlanner);
    Read(v, "flick2ndInnerPlanner", innerPlannerInt);
    p.flick2ndInnerPlanner = OW::Remake::ClampTrajectoryPlannerKind(innerPlannerInt);

    Read(v, "magneticShotIntervalMs", p.magneticShotIntervalMs);
    Read(v, "magneticPostFirePauseMs", p.magneticPostFirePauseMs);
    Read(v, "magneticRecoveryMs", p.magneticRecoveryMs);
    Read(v, "magneticPostFireYawScale", p.magneticPostFireYawScale);
    Read(v, "magneticPostFirePitchScale", p.magneticPostFirePitchScale);
    Read(v, "magneticPreFireBoostWindowMs", p.magneticPreFireBoostWindowMs);
    Read(v, "magneticPreFireBoostScale", p.magneticPreFireBoostScale);

    int gateInt = static_cast<int>(p.engagementGate);
    Read(v, "engagementGate", gateInt);
    p.engagementGate = OW::Remake::ClampEngagementGateKind(gateInt);

    int plannerInt = static_cast<int>(p.planner);
    Read(v, "planner", plannerInt);
    p.planner = OW::Remake::ClampTrajectoryPlannerKind(plannerInt);

    int rendererInt = static_cast<int>(p.renderer);
    Read(v, "renderer", rendererInt);
    p.renderer = OW::Remake::ClampOutputRendererKind(rendererInt);

    int countModelInt = static_cast<int>(p.countModel);
    Read(v, "countModel", countModelInt);
    p.countModel = OW::Remake::ClampCountConversionKind(countModelInt);

    Read(v, "useQ16Convergence", p.useQ16Convergence);
    Read(v, "angleThenPixelsWindowDeg", p.angleThenPixelsWindowDeg);
    if (v.HasMember("motionParams") && v["motionParams"].IsObject())
        p.motionParams = ReadMotion(v["motionParams"], p.motionParams);

    Read(v, "abCurvesCommitMs", p.abCurvesCommitMs);
    Read(v, "abCurvesStaticMinSpeedDegPerSec", p.abCurvesStaticMinSpeedDegPerSec);
    Read(v, "abCurvesStaticAlignThreshold", p.abCurvesStaticAlignThreshold);
    Read(v, "abCurvesStaticTakeoverFovDeg", p.abCurvesStaticTakeoverFovDeg);
    Read(v, "abCurvesStaticMicroHandsOff", p.abCurvesStaticMicroHandsOff);
    Read(v, "abCurvesStaticMicroThresholdDeg", p.abCurvesStaticMicroThresholdDeg);

    if (v.HasMember("bonePolicy") && v["bonePolicy"].IsObject()) {
        const auto& bp = v["bonePolicy"];
        Read(bp, "continuousAnchorEnabled", p.bonePolicy.continuousAnchorEnabled);
        Read(bp, "lowerBodyPassiveCatch", p.bonePolicy.lowerBodyPassiveCatch);
        Read(bp, "safeEnvelopeRadiusScale", p.bonePolicy.safeEnvelopeRadiusScale);
        Read(bp, "xRecenterTauMs", p.bonePolicy.xRecenterTauMs);
        Read(bp, "yRecenterTauMs", p.bonePolicy.yRecenterTauMs);
        Read(bp, "handDwellFreezeMs", p.bonePolicy.handDwellFreezeMs);
        Read(bp, "boneTransitionMs", p.bonePolicy.boneTransitionMs);
        Read(bp, "excludeLimbsByDefault", p.bonePolicy.excludeLimbsByDefault);
        Read(bp, "allowLimbsOnLeakShot", p.bonePolicy.allowLimbsOnLeakShot);
        Read(bp, "allowLimbsOnExecuteHp", p.bonePolicy.allowLimbsOnExecuteHp);
    }

    if (v.HasMember("switchingFeel") && v["switchingFeel"].IsObject()) {
        const auto& sw = v["switchingFeel"];
        Read(sw, "rampInManualMs", p.switchingFeel.rampInManualMs);
        Read(sw, "rampInAutoMs", p.switchingFeel.rampInAutoMs);
        Read(sw, "crossoverRejectionEnabled", p.switchingFeel.crossoverRejectionEnabled);
        Read(sw, "crossoverMinDwellMs", p.switchingFeel.crossoverMinDwellMs);
        Read(sw, "postKillSwitchWindowMs", p.switchingFeel.postKillSwitchWindowMs);
    }

    if (v.HasMember("tailMotion") && v["tailMotion"].IsObject()) {
        const auto& tm = v["tailMotion"];
        Read(tm, "postKillEnabled", p.tailMotion.postKillEnabled);
        Read(tm, "postKillLagMinMs", p.tailMotion.postKillLagMinMs);
        Read(tm, "postKillLagMaxMs", p.tailMotion.postKillLagMaxMs);
        Read(tm, "postKillDecayTauMs", p.tailMotion.postKillDecayTauMs);
        Read(tm, "postReleaseEnabled", p.tailMotion.postReleaseEnabled);
        Read(tm, "postReleaseAlpha", p.tailMotion.postReleaseAlpha);
        Read(tm, "postReleaseDurationMs", p.tailMotion.postReleaseDurationMs);
        Read(tm, "postReleaseMaxDeg", p.tailMotion.postReleaseMaxDeg);
        Read(tm, "postFireEnabled", p.tailMotion.postFireEnabled);
        Read(tm, "postFireSubmitFenceMs", p.tailMotion.postFireSubmitFenceMs);
        Read(tm, "postFireAlpha", p.tailMotion.postFireAlpha);
        Read(tm, "postFireDurationMs", p.tailMotion.postFireDurationMs);
        Read(tm, "postFirePitchRecoilScale", p.tailMotion.postFirePitchRecoilScale);
        Read(tm, "postFireMaxDeg", p.tailMotion.postFireMaxDeg);
    }

    if (v.HasMember("tactical") && v["tactical"].IsObject()) {
        const auto& tac = v["tactical"];
        Read(tac, "embreePeekHold", p.tactical.embreePeekHold);
        Read(tac, "shoulderPeekMaxExposure", p.tactical.shoulderPeekMaxExposure);
        Read(tac, "shoulderPeekMaxMs", p.tactical.shoulderPeekMaxMs);
        Read(tac, "dynamicParkMarginM", p.tactical.dynamicParkMarginM);
        Read(tac, "airborneMixedPolicy", p.tactical.airborneMixedPolicy);
        Read(tac, "airborneHoldProb", p.tactical.airborneHoldProb);
        Read(tac, "randomizedReaction", p.tactical.randomizedReaction);
        Read(tac, "reactionStdMeanMs", p.tactical.reactionStdMeanMs);
        Read(tac, "reactionStdSigmaMs", p.tactical.reactionStdSigmaMs);
        Read(tac, "reactionHiMobMeanMs", p.tactical.reactionHiMobMeanMs);
        Read(tac, "reactionHiMobSigmaMs", p.tactical.reactionHiMobSigmaMs);
        Read(tac, "reactionPreparedMeanMs", p.tactical.reactionPreparedMeanMs);
        Read(tac, "targetMicroOffset", p.tactical.targetMicroOffset);
    }

    OW::Remake::NormalizeBehaviorPreset(p);
    return p;
}

inline constexpr int kLegacySchemaVersionV1 = 1;

inline std::string V1BackupPathFor(const std::string& path) {
    const std::filesystem::path fsPath(path);
    if (fsPath.extension() == ".json") {
        return (fsPath.parent_path() / (fsPath.stem().string() + ".v1.bak.json")).string();
    }
    return path + ".v1.bak.json";
}

inline int MapV1RuleMethodToV2(int v1Method) noexcept {
    switch (v1Method) {
    case 2:  return OW::Remake::RulePlannerIndex(OW::Remake::TrajectoryPlannerKind::ResponseCurve);
    case 3:  return OW::Remake::RulePlannerIndex(OW::Remake::TrajectoryPlannerKind::Bezier);
    case 0:
    case 1:
    default: return OW::Remake::RulePlannerIndex(OW::Remake::TrajectoryPlannerKind::HybridPid);
    }
}

inline OW::Remake::BehaviorPreset MigratePresetFromV1Json(const Value& v) {
    OW::Remake::BehaviorPreset p = PresetFromJson(v);
    if (!v.IsObject()) {
        return p;
    }

    int v1Kernel = 0;
    Read(v, "kernel", v1Kernel);
    bool v1AbcUseRenderer = true;
    Read(v, "abCurvesUseRenderer", v1AbcUseRenderer);

    switch (v1Kernel) {
    case 2: // v1 ResponseCurve
        p.engagementGate = OW::Remake::EngagementGateKind::Immediate;
        p.planner = OW::Remake::TrajectoryPlannerKind::ResponseCurve;
        p.renderer = OW::Remake::OutputRendererKind::Direct300HzQ16;
        break;
    case 3: // v1 Bezier
        p.engagementGate = OW::Remake::EngagementGateKind::Immediate;
        p.planner = OW::Remake::TrajectoryPlannerKind::Bezier;
        p.renderer = OW::Remake::OutputRendererKind::Direct300HzQ16;
        break;
    case 4: // v1 AbCurvesContinuous
        p.engagementGate = OW::Remake::EngagementGateKind::Immediate;
        p.planner = OW::Remake::TrajectoryPlannerKind::AbCurvesNeural;
        p.renderer = v1AbcUseRenderer
            ? OW::Remake::OutputRendererKind::AbCurves1kHzGru
            : OW::Remake::OutputRendererKind::Direct300HzQ16;
        break;
    case 5: // v1 AbCurvesStatic
        p.engagementGate = OW::Remake::EngagementGateKind::InitiationTakeover;
        p.planner = OW::Remake::TrajectoryPlannerKind::AbCurvesNeural;
        p.renderer = v1AbcUseRenderer
            ? OW::Remake::OutputRendererKind::AbCurves1kHzGru
            : OW::Remake::OutputRendererKind::Direct300HzQ16;
        break;
    case 0: // v1 HybridPid
    case 1: // v1 Shuwu (retired -> HybridPid)
    default:
        p.engagementGate = OW::Remake::EngagementGateKind::Immediate;
        p.planner = OW::Remake::TrajectoryPlannerKind::HybridPid;
        p.renderer = OW::Remake::OutputRendererKind::Direct300HzQ16;
        break;
    }

    if (v.HasMember("flick2ndInnerKernel")) {
        int v1InnerKernel = 2;
        Read(v, "flick2ndInnerKernel", v1InnerKernel);
        p.flick2ndInnerPlanner = OW::Remake::RulePlannerFromIndex(MapV1RuleMethodToV2(v1InnerKernel));
    }

    float v1BaseSpeed = 100.0f;
    Read(v, "baseSpeed", v1BaseSpeed);
    v1BaseSpeed = OW::AimPlan::Finite(v1BaseSpeed, 100.0f, 5.0f, 300.0f);

    float v1AngularSpeedScale = 100.0f;
    if (v.HasMember("motionParams") && v["motionParams"].IsObject()) {
        const auto& mp = v["motionParams"];
        int v1Method = 0;
        if (mp.HasMember("method")) {
            Read(mp, "method", v1Method);
            p.motionParams.method = MapV1RuleMethodToV2(v1Method);
        }
        Read(mp, "angularSpeedScale", v1AngularSpeedScale);
        v1AngularSpeedScale = OW::AimPlan::Finite(v1AngularSpeedScale, 100.0f, 5.0f, 300.0f);

        if (p.planner == OW::Remake::TrajectoryPlannerKind::Bezier) {
            float v1BezierSpeed = p.motionParams.bezierSpeed;
            Read(mp, "bezierSpeed", v1BezierSpeed);
            if (std::isfinite(v1BezierSpeed) && v1BezierSpeed > 0.0f && v1BezierSpeed < 100.0f) {
                p.motionParams.bezierSpeed = std::clamp(v1BezierSpeed * 4.0f, 60.0f, 1200.0f);
            }
        }
    }

    // Fold v1's separate baseSpeed and motionParams.angularSpeedScale multipliers into
    // v2's single authoritative BehaviorPreset::speedScale (5..300%).
    p.speedScale = p.speedScale * (v1BaseSpeed / 100.0f) * (v1AngularSpeedScale / 100.0f);
    OW::Remake::NormalizeBehaviorPreset(p);
    return p;
}

inline void EnsureBuiltInPresets(std::vector<OW::Remake::BehaviorPreset>& presets) {
    std::vector<OW::Remake::BehaviorPreset> normalized;
    normalized.reserve(std::min<size_t>(presets.size() + OW::Remake::kBuiltInPresetCount,
                                        OW::Remake::kMaxBehaviorPresets));

    // Pass 1: preserve any valid unique built-in presets first (IDs 0..kBuiltInPresetCount-1)
    // so custom entries can never crowd out built-ins at kMaxBehaviorPresets capacity.
    for (auto p : presets) {
        if (p.id < 0 || p.id >= OW::Remake::kBuiltInPresetCount)
            continue;
        if (std::any_of(normalized.begin(), normalized.end(),
                        [&](const auto& existing) { return existing.id == p.id; }))
            continue;
        p.builtIn = true;
        OW::Remake::NormalizeBehaviorPreset(p);
        normalized.push_back(std::move(p));
    }

    // Pass 2: seed any missing built-in presets unconditionally.
    const auto builtIns = OW::Remake::MakeBuiltInBehaviorPresets();
    for (const auto& def : builtIns) {
        const bool exists = std::any_of(normalized.begin(), normalized.end(),
                                        [&](const auto& existing) { return existing.id == def.id; });
        if (!exists && normalized.size() < static_cast<size_t>(OW::Remake::kMaxBehaviorPresets)) {
            normalized.push_back(def);
        }
    }

    // Pass 3: append unique custom presets up to kMaxBehaviorPresets; force builtIn=false for custom IDs.
    for (auto p : presets) {
        if (p.id < OW::Remake::kBuiltInPresetCount)
            continue;
        if (normalized.size() >= static_cast<size_t>(OW::Remake::kMaxBehaviorPresets))
            break;
        if (std::any_of(normalized.begin(), normalized.end(),
                        [&](const auto& existing) { return existing.id == p.id; }))
            continue;
        p.builtIn = false;
        OW::Remake::NormalizeBehaviorPreset(p);
        normalized.push_back(std::move(p));
    }

    std::stable_sort(normalized.begin(), normalized.end(),
                     [](const OW::Remake::BehaviorPreset& a, const OW::Remake::BehaviorPreset& b) {
                         return a.id < b.id;
                     });
    presets = std::move(normalized);
}

inline std::string EncodeLibrary(const std::vector<OW::Remake::BehaviorPreset>& presets,
                                 bool pretty = true) {
    rapidjson::Document doc(rapidjson::kObjectType);
    auto& a = doc.GetAllocator();
    Put(doc, "schemaVersion", OW::Remake::kRemakeSchemaVersion, a);
    Value arr(rapidjson::kArrayType);
    for (const auto& p : presets) {
        arr.PushBack(PresetToJson(p, a), a);
    }
    doc.AddMember("presets", arr, a);

    rapidjson::StringBuffer buf;
    if (pretty) {
        rapidjson::PrettyWriter<rapidjson::StringBuffer> w(buf);
        w.SetIndent(' ', 2);
        doc.Accept(w);
    } else {
        rapidjson::Writer<rapidjson::StringBuffer> w(buf);
        doc.Accept(w);
    }
    return std::string(buf.GetString(), buf.GetSize());
}

inline bool DecodeLibrary(const std::string& jsonText,
                          std::vector<OW::Remake::BehaviorPreset>& outPresets,
                          int* outSchemaVersion = nullptr,
                          bool ensureBuiltIns = true,
                          bool* outMigratedFromV1 = nullptr) {
    if (outMigratedFromV1)
        *outMigratedFromV1 = false;

    rapidjson::Document doc;
    doc.Parse(jsonText.c_str(), jsonText.size());
    if (doc.HasParseError() || !doc.IsObject())
        return false;

    int schemaVersion = 0;
    Read(doc, "schemaVersion", schemaVersion);
    if (outSchemaVersion)
        *outSchemaVersion = schemaVersion;
    const bool isV2 = (schemaVersion == OW::Remake::kRemakeSchemaVersion);
    const bool isV1 = (schemaVersion == kLegacySchemaVersionV1);
    if (!isV2 && !isV1)
        return false;

    if (!doc.HasMember("presets") || !doc["presets"].IsArray())
        return false;

    // Deduplicate while scanning (bounded to prevent pathological inputs) so duplicate IDs
    // or excess custom presets never crowd out built-in presets before EnsureBuiltInPresets.
    constexpr size_t kMaxRawScanEntries = static_cast<size_t>(OW::Remake::kMaxBehaviorPresets) * 8u;
    std::vector<OW::Remake::BehaviorPreset> loaded;
    size_t scanned = 0;
    for (const auto& item : doc["presets"].GetArray()) {
        if (++scanned > kMaxRawScanEntries)
            break;
        if (!item.IsObject())
            continue;
        OW::Remake::BehaviorPreset p{};
        if (isV1) {
            int rawId = -1;
            Read(item, "id", rawId);
            if (rawId < 0)
                continue;
            if (rawId < OW::Remake::kBuiltInPresetCount) {
                // Upgrade built-in presets (0..7) to v2 3-axis factory definitions so
                // retired v1 Shuwu / unscaled Bezier defaults are cleanly replaced.
                if (!OW::Remake::MakeBuiltInBehaviorPresetById(rawId, p))
                    continue;
            } else {
                p = MigratePresetFromV1Json(item);
            }
        } else {
            p = PresetFromJson(item);
        }
        if (p.id < 0)
            continue;
        if (std::any_of(loaded.begin(), loaded.end(),
                        [&](const auto& existing) { return existing.id == p.id; }))
            continue;
        p.builtIn = (p.id < OW::Remake::kBuiltInPresetCount);
        loaded.push_back(std::move(p));
    }

    if (ensureBuiltIns) {
        EnsureBuiltInPresets(loaded);
    } else {
        if (loaded.size() > static_cast<size_t>(OW::Remake::kMaxBehaviorPresets))
            loaded.resize(static_cast<size_t>(OW::Remake::kMaxBehaviorPresets));
        std::stable_sort(loaded.begin(), loaded.end(),
                         [](const OW::Remake::BehaviorPreset& a, const OW::Remake::BehaviorPreset& b) {
                             return a.id < b.id;
                         });
    }
    if (outMigratedFromV1)
        *outMigratedFromV1 = isV1;
    outPresets = std::move(loaded);
    return true;
}

enum class LoadLibraryStatus {
    Loaded = 0,
    Missing = 1,
    Invalid = 2,
    MigratedFromV1 = 3,
};

inline bool SaveLibraryAtomic(const std::string& path,
                              const std::vector<OW::Remake::BehaviorPreset>& presets,
                              std::string* outError = nullptr) {
    const std::string json = EncodeLibrary(presets, true);
    const std::filesystem::path fsPath(path);
    if (fsPath.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(fsPath.parent_path(), ec);
    }
    V2::ConfigStorage::BeginPersistenceOperation();
    const bool ok = V2::ConfigStorage::WriteAtomicBytes(path, json.data(), json.size());
    if (!ok) {
        if (outError)
            *outError = V2::ConfigStorage::PersistenceError();
        return false;
    }
    return true;
}

inline LoadLibraryStatus LoadLibraryFromFileDetailed(const std::string& path,
                                                     std::vector<OW::Remake::BehaviorPreset>& outPresets,
                                                     bool ensureBuiltIns = true,
                                                     std::string* outBackupPath = nullptr,
                                                     std::string* outError = nullptr) {
    if (outBackupPath)
        outBackupPath->clear();
    if (outError)
        outError->clear();

    std::error_code ec;
    const std::filesystem::path fsPath(path);
    if (!std::filesystem::exists(fsPath, ec)) {
        if (ec) {
            if (outError)
                *outError = "Failed to query behavior presets path";
            return LoadLibraryStatus::Invalid;
        }
        if (ensureBuiltIns) {
            outPresets = OW::Remake::MakeBuiltInBehaviorPresets();
        }
        return LoadLibraryStatus::Missing;
    }
    if (!std::filesystem::is_regular_file(fsPath, ec) || ec) {
        if (outError)
            *outError = "Behavior presets path is not a regular file";
        return LoadLibraryStatus::Invalid;
    }
    std::string rawJson;
    {
        std::ifstream in(path, std::ios::in | std::ios::binary);
        if (!in.is_open()) {
            if (outError)
                *outError = "Failed to open behavior presets file";
            return LoadLibraryStatus::Invalid;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        if (in.bad()) {
            if (outError)
                *outError = "Failed to read behavior presets file";
            return LoadLibraryStatus::Invalid;
        }
        rawJson = ss.str();
    }
    std::vector<OW::Remake::BehaviorPreset> decoded;
    int parsedVersion = 0;
    bool migratedFromV1 = false;
    if (!DecodeLibrary(rawJson, decoded, &parsedVersion, ensureBuiltIns, &migratedFromV1)) {
        if (outError) {
            if (parsedVersion != 0 && parsedVersion != OW::Remake::kRemakeSchemaVersion) {
                *outError = "Unsupported behavior_presets.json schemaVersion " +
                            std::to_string(parsedVersion) + " (expected " +
                            std::to_string(OW::Remake::kRemakeSchemaVersion) + ")";
            } else {
                *outError = "Malformed behavior_presets.json";
            }
        }
        return LoadLibraryStatus::Invalid;
    }

    if (migratedFromV1) {
        const std::string backupPath = V1BackupPathFor(path);
        std::error_code bakEc;
        const bool backupExists = std::filesystem::exists(std::filesystem::path(backupPath), bakEc);
        if (bakEc) {
            if (outError)
                *outError = "Failed to inspect v1 backup path: " + backupPath;
            return LoadLibraryStatus::Invalid;
        }
        if (!backupExists) {
            V2::ConfigStorage::BeginPersistenceOperation();
            if (!V2::ConfigStorage::WriteAtomicBytes(backupPath, rawJson.data(), rawJson.size())) {
                if (outError) {
                    *outError = "Failed to write v1 backup " + backupPath + ": " +
                                V2::ConfigStorage::PersistenceError();
                }
                return LoadLibraryStatus::Invalid;
            }
        }
        std::string saveErr;
        if (!SaveLibraryAtomic(path, decoded, &saveErr)) {
            if (outError) {
                *outError = "Failed to save migrated v2 behavior presets: " + saveErr;
            }
            return LoadLibraryStatus::Invalid;
        }
        if (outBackupPath)
            *outBackupPath = backupPath;
        outPresets = std::move(decoded);
        return LoadLibraryStatus::MigratedFromV1;
    }

    outPresets = std::move(decoded);
    return LoadLibraryStatus::Loaded;
}

inline bool LoadLibraryFromFile(const std::string& path,
                                std::vector<OW::Remake::BehaviorPreset>& outPresets,
                                bool ensureBuiltIns = true) {
    const LoadLibraryStatus status = LoadLibraryFromFileDetailed(path, outPresets, ensureBuiltIns);
    if (status == LoadLibraryStatus::Loaded || status == LoadLibraryStatus::MigratedFromV1)
        return true;
    if (ensureBuiltIns && status == LoadLibraryStatus::Invalid) {
        outPresets = OW::Remake::MakeBuiltInBehaviorPresets();
    }
    return false;
}

} // namespace OW::Config::BehaviorPresetJson
