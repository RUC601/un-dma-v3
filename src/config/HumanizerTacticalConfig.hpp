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
    // [Humanizer] — persist global engine/DLL/profile settings only.
    // Per-preset motion gate, planner, renderer, commit window, and static A->B->C
    // thresholds live strictly inside BehaviorPreset and are synced at runtime.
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

    // [Tactical] — persist global session master switches only; per-preset tactical
    // policy parameters live strictly inside BehaviorPreset::tactical.
    OW::Config::TacticalPolicyConfig tac = OW::Config::ReadTacticalPolicyConfig();
    tac.tacticalEnabled = readBool(kTacticalSection, "enabled", tac.tacticalEnabled);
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
    // [Humanizer] — global engine/DLL/profile settings only
    writeString(kHumanizerSection, "textureProfile", OW::Config::humanizerTextureProfile.c_str());
    writeString(kHumanizerSection, "profilesDir", OW::Config::humanizerProfilesDir.c_str());
    writeString(kHumanizerSection, "dllPathOverride", OW::Config::humanizerDllPathOverride.c_str());
    const std::string seedStr = std::to_string(OW::Config::humanizerRngSeed);
    writeString(kHumanizerSection, "rngSeed", seedStr.c_str());

    // [Tactical] — global session master switches only
    const OW::Config::TacticalPolicyConfig tac = OW::Config::ReadTacticalPolicyConfig();
    writeBool(kTacticalSection, "enabled", tac.tacticalEnabled);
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
