#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>

#include "Utils/Config.hpp"

namespace OW::Config::HumanizerTacticalIni {

constexpr const char* kHumanizerSection = "Humanizer";
constexpr const char* kTacticalSection = "Tactical";
constexpr const char* kExtrapolationSection = "Extrapolation";

template <typename ReadIntFn, typename ReadBoolFn, typename ReadFloatFn, typename ReadStringFn>
inline void LoadUnlocked(ReadIntFn&& readInt,
                         ReadBoolFn&& readBool,
                         ReadFloatFn&& readFloat,
                         ReadStringFn&& readString)
{
    // [Humanizer]
    const int mode = readInt(kHumanizerSection, "motionMode", OW::Config::humanizerMotionMode);
    OW::Config::SetHumanizerMotionMode(mode);

    const int commitMs = readInt(kHumanizerSection, "commitmentMs",
        static_cast<int>(OW::Config::humanizerCommitmentMs));
    OW::Config::humanizerCommitmentMs = (commitMs == 8 || commitMs == 16 || commitMs == 32)
        ? static_cast<std::uint32_t>(commitMs)
        : 16u;

    OW::Config::humanizerUseGlobalRenderer = readBool(
        kHumanizerSection, "useGlobalRenderer", OW::Config::humanizerUseGlobalRenderer);
    OW::Config::humanizerTextureProfile = readString(
        kHumanizerSection, "textureProfile", OW::Config::humanizerTextureProfile.c_str());
    if (OW::Config::humanizerTextureProfile.empty()) {
        OW::Config::humanizerTextureProfile = "default";
    }
    OW::Config::humanizerProfilesDir = readString(
        kHumanizerSection, "profilesDir", OW::Config::humanizerProfilesDir.c_str());
    if (OW::Config::humanizerProfilesDir.empty()) {
        OW::Config::humanizerProfilesDir = "profiles";
    }
    OW::Config::humanizerDllPathOverride = readString(
        kHumanizerSection, "dllPathOverride", OW::Config::humanizerDllPathOverride.c_str());

    const std::string seedText = readString(
        kHumanizerSection, "rngSeed", std::to_string(OW::Config::humanizerRngSeed).c_str());
    if (!seedText.empty()) {
        char* endPtr = nullptr;
        const unsigned long long parsed = std::strtoull(seedText.c_str(), &endPtr, 10);
        if (endPtr && *endPtr == '\0' && parsed != 0ULL) {
            OW::Config::humanizerRngSeed = static_cast<std::uint64_t>(parsed);
        }
    }

    // [Tactical] + Static Takeover knobs (normalized via ApplyTacticalPolicyConfig)
    OW::Config::TacticalPolicyConfig tac = OW::Config::ReadTacticalPolicyConfig();
    tac.staticMinSpeedDegPerSec = readFloat(kHumanizerSection, "staticMinSpeedDegPerSec", tac.staticMinSpeedDegPerSec);
    tac.staticAlignmentThreshold = readFloat(kHumanizerSection, "staticAlignmentThreshold", tac.staticAlignmentThreshold);
    tac.staticTakeoverFovDeg = readFloat(kHumanizerSection, "staticTakeoverFovDeg", tac.staticTakeoverFovDeg);
    tac.staticMicroAdjustHandsOff = readBool(kHumanizerSection, "staticMicroAdjustHandsOff", tac.staticMicroAdjustHandsOff);
    tac.staticMicroAdjustThresholdDeg = readFloat(kHumanizerSection, "staticMicroAdjustThresholdDeg", tac.staticMicroAdjustThresholdDeg);

    tac.tacticalEnabled = readBool(kTacticalSection, "enabled", tac.tacticalEnabled);
    tac.tacticalInitiationTakeover = readBool(kTacticalSection, "initiationTakeover", tac.tacticalInitiationTakeover);
    tac.tacticalEmbreePeekHold = readBool(kTacticalSection, "embreePeekHold", tac.tacticalEmbreePeekHold);
    tac.tacticalShoulderPeekMaxExposure = readFloat(kTacticalSection, "shoulderPeekMaxExposure", tac.tacticalShoulderPeekMaxExposure);
    tac.tacticalShoulderPeekMaxMs = readFloat(kTacticalSection, "shoulderPeekMaxMs", tac.tacticalShoulderPeekMaxMs);
    tac.tacticalDynamicParkMarginM = readFloat(kTacticalSection, "dynamicParkMarginM", tac.tacticalDynamicParkMarginM);
    tac.tacticalAirborneMixedPolicy = readBool(kTacticalSection, "airborneMixedPolicy", tac.tacticalAirborneMixedPolicy);
    tac.tacticalAirborneHoldProb = readFloat(kTacticalSection, "airborneHoldProb", tac.tacticalAirborneHoldProb);
    tac.tacticalPostKillInertia = readBool(kTacticalSection, "postKillInertia", tac.tacticalPostKillInertia);
    tac.tacticalPostKillLagMinMs = readFloat(kTacticalSection, "postKillLagMinMs", tac.tacticalPostKillLagMinMs);
    tac.tacticalPostKillLagMaxMs = readFloat(kTacticalSection, "postKillLagMaxMs", tac.tacticalPostKillLagMaxMs);
    tac.tacticalPostKillDecayTauMs = readFloat(kTacticalSection, "postKillDecayTauMs", tac.tacticalPostKillDecayTauMs);
    tac.tacticalRandomizedReaction = readBool(kTacticalSection, "randomizedReaction", tac.tacticalRandomizedReaction);
    tac.tacticalReactionStdMeanMs = readFloat(kTacticalSection, "reactionStdMeanMs", tac.tacticalReactionStdMeanMs);
    tac.tacticalReactionStdSigmaMs = readFloat(kTacticalSection, "reactionStdSigmaMs", tac.tacticalReactionStdSigmaMs);
    tac.tacticalReactionHiMobMeanMs = readFloat(kTacticalSection, "reactionHiMobMeanMs", tac.tacticalReactionHiMobMeanMs);
    tac.tacticalReactionHiMobSigmaMs = readFloat(kTacticalSection, "reactionHiMobSigmaMs", tac.tacticalReactionHiMobSigmaMs);
    tac.tacticalReactionPreparedMeanMs = readFloat(kTacticalSection, "reactionPreparedMeanMs", tac.tacticalReactionPreparedMeanMs);
    tac.tacticalTargetMicroOffset = readBool(kTacticalSection, "targetMicroOffset", tac.tacticalTargetMicroOffset);
    tac.tacticalTelemetryGuard = readBool(kTacticalSection, "telemetryGuard", tac.tacticalTelemetryGuard);
    OW::Config::ApplyTacticalPolicyConfig(tac);

    // [Extrapolation]
    OW::Config::ExtrapolationSettings ext = OW::Config::ReadExtrapolationSettings();
    ext.enabled = readBool(kExtrapolationSection, "enabled", ext.enabled);
    ext.mode = readInt(kExtrapolationSection, "mode", ext.mode);
    ext.pipelineLatencyMs = readFloat(kExtrapolationSection, "pipelineLatencyMs", ext.pipelineLatencyMs);
    ext.maxHorizonMs = readFloat(kExtrapolationSection, "maxHorizonMs", ext.maxHorizonMs);
    ext.maxDisplacementM = readFloat(kExtrapolationSection, "maxDisplacementM", ext.maxDisplacementM);
    ext.accelWeight = readFloat(kExtrapolationSection, "accelWeight", ext.accelWeight);
    ext.reversalDampMs = readFloat(kExtrapolationSection, "reversalDampMs", ext.reversalDampMs);
    ext.stationaryDeadbandMps = readFloat(kExtrapolationSection, "stationaryDeadbandMps", ext.stationaryDeadbandMps);
    ext.ballisticGravity = readBool(kExtrapolationSection, "ballisticGravity", ext.ballisticGravity);
    ext.embreeWorldClip = readBool(kExtrapolationSection, "embreeWorldClip", ext.embreeWorldClip);
    ext.simClockSync = readBool(kExtrapolationSection, "simClockSync", ext.simClockSync);
    ext.applyToTriggerbot = readBool(kExtrapolationSection, "applyToTriggerbot", ext.applyToTriggerbot);
    ext.visualDebugOverlay = readBool(kExtrapolationSection, "visualDebugOverlay", ext.visualDebugOverlay);
    OW::Config::ApplyExtrapolationSettings(ext);
}

template <typename WriteIntFn, typename WriteBoolFn, typename WriteFloatFn, typename WriteStringFn>
inline void SaveUnlocked(WriteIntFn&& writeInt,
                         WriteBoolFn&& writeBool,
                         WriteFloatFn&& writeFloat,
                         WriteStringFn&& writeString)
{
    // [Humanizer]
    writeInt(kHumanizerSection, "motionMode",
        std::clamp(OW::Config::humanizerMotionMode,
                   OW::Config::kHumanizerMotionOff,
                   OW::Config::kHumanizerMotionAbCurvesStatic));
    writeInt(kHumanizerSection, "commitmentMs",
        static_cast<int>(OW::Config::humanizerCommitmentMs));
    writeBool(kHumanizerSection, "useGlobalRenderer", OW::Config::humanizerUseGlobalRenderer);
    writeString(kHumanizerSection, "textureProfile", OW::Config::humanizerTextureProfile.c_str());
    writeString(kHumanizerSection, "profilesDir", OW::Config::humanizerProfilesDir.c_str());
    writeString(kHumanizerSection, "dllPathOverride", OW::Config::humanizerDllPathOverride.c_str());
    const std::string seedStr = std::to_string(OW::Config::humanizerRngSeed);
    writeString(kHumanizerSection, "rngSeed", seedStr.c_str());

    const OW::Config::TacticalPolicyConfig tac = OW::Config::ReadTacticalPolicyConfig();
    writeFloat(kHumanizerSection, "staticMinSpeedDegPerSec", tac.staticMinSpeedDegPerSec);
    writeFloat(kHumanizerSection, "staticAlignmentThreshold", tac.staticAlignmentThreshold);
    writeFloat(kHumanizerSection, "staticTakeoverFovDeg", tac.staticTakeoverFovDeg);
    writeBool(kHumanizerSection, "staticMicroAdjustHandsOff", tac.staticMicroAdjustHandsOff);
    writeFloat(kHumanizerSection, "staticMicroAdjustThresholdDeg", tac.staticMicroAdjustThresholdDeg);

    // [Tactical]
    writeBool(kTacticalSection, "enabled", tac.tacticalEnabled);
    writeBool(kTacticalSection, "initiationTakeover", tac.tacticalInitiationTakeover);
    writeBool(kTacticalSection, "embreePeekHold", tac.tacticalEmbreePeekHold);
    writeFloat(kTacticalSection, "shoulderPeekMaxExposure", tac.tacticalShoulderPeekMaxExposure);
    writeFloat(kTacticalSection, "shoulderPeekMaxMs", tac.tacticalShoulderPeekMaxMs);
    writeFloat(kTacticalSection, "dynamicParkMarginM", tac.tacticalDynamicParkMarginM);
    writeBool(kTacticalSection, "airborneMixedPolicy", tac.tacticalAirborneMixedPolicy);
    writeFloat(kTacticalSection, "airborneHoldProb", tac.tacticalAirborneHoldProb);
    writeBool(kTacticalSection, "postKillInertia", tac.tacticalPostKillInertia);
    writeFloat(kTacticalSection, "postKillLagMinMs", tac.tacticalPostKillLagMinMs);
    writeFloat(kTacticalSection, "postKillLagMaxMs", tac.tacticalPostKillLagMaxMs);
    writeFloat(kTacticalSection, "postKillDecayTauMs", tac.tacticalPostKillDecayTauMs);
    writeBool(kTacticalSection, "randomizedReaction", tac.tacticalRandomizedReaction);
    writeFloat(kTacticalSection, "reactionStdMeanMs", tac.tacticalReactionStdMeanMs);
    writeFloat(kTacticalSection, "reactionStdSigmaMs", tac.tacticalReactionStdSigmaMs);
    writeFloat(kTacticalSection, "reactionHiMobMeanMs", tac.tacticalReactionHiMobMeanMs);
    writeFloat(kTacticalSection, "reactionHiMobSigmaMs", tac.tacticalReactionHiMobSigmaMs);
    writeFloat(kTacticalSection, "reactionPreparedMeanMs", tac.tacticalReactionPreparedMeanMs);
    writeBool(kTacticalSection, "targetMicroOffset", tac.tacticalTargetMicroOffset);
    writeBool(kTacticalSection, "telemetryGuard", tac.tacticalTelemetryGuard);

    // [Extrapolation]
    const OW::Config::ExtrapolationSettings ext = OW::Config::ReadExtrapolationSettings();
    writeBool(kExtrapolationSection, "enabled", ext.enabled);
    writeInt(kExtrapolationSection, "mode", ext.mode);
    writeFloat(kExtrapolationSection, "pipelineLatencyMs", ext.pipelineLatencyMs);
    writeFloat(kExtrapolationSection, "maxHorizonMs", ext.maxHorizonMs);
    writeFloat(kExtrapolationSection, "maxDisplacementM", ext.maxDisplacementM);
    writeFloat(kExtrapolationSection, "accelWeight", ext.accelWeight);
    writeFloat(kExtrapolationSection, "reversalDampMs", ext.reversalDampMs);
    writeFloat(kExtrapolationSection, "stationaryDeadbandMps", ext.stationaryDeadbandMps);
    writeBool(kExtrapolationSection, "ballisticGravity", ext.ballisticGravity);
    writeBool(kExtrapolationSection, "embreeWorldClip", ext.embreeWorldClip);
    writeBool(kExtrapolationSection, "simClockSync", ext.simClockSync);
    writeBool(kExtrapolationSection, "applyToTriggerbot", ext.applyToTriggerbot);
    writeBool(kExtrapolationSection, "visualDebugOverlay", ext.visualDebugOverlay);
}

} // namespace OW::Config::HumanizerTacticalIni
