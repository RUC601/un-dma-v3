#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>

#include "Features/humanizer/AbCurvesAbi.hpp"

namespace OW::Humanizer {

// Mutually exclusive motion engine selection:
//   0 = Traditional Smoothers (Methods 0-9)
//   1 = ABCurves 1kHz Continuous Planner + GRU Delta-Sigma Global Renderer
//   2 = ABCurves 1kHz Static (A->B->C) Initiation-Takeover + GRU Renderer
enum class HumanizerMotionMode : int {
    Off = 0,
    AbCurvesContinuous = 1,
    AbCurvesStatic = 2
};

enum class HumanizerTaskMode : std::uint8_t {
    Continuous = 0,
    StaticTakeover = 1
};

// Transition policy between tracking / hitbox-stop / idle / disconnect states.
// CRITICAL: Inside-hitbox stop MUST use SoftFade (never HardReset), feeding
// zero (or micro-follow) target error so the GRU hidden state decays smoothly
// to (0,0) without packet-texture discontinuity.
enum class HumanizerTransition : std::uint8_t {
    None = 0,
    SoftFade = 1,
    HardReset = 2
};

// Initiation-takeover gate parameters when `AbCurvesStatic` (A->B->C) is active.
struct StaticTakeoverConfig {
    float minSpeedDegPerSec = 18.0f;       // Minimum player hand speed before takeover engages
    float alignmentThreshold = 0.65f;      // Cosine alignment between player A->B vector and target C [0, 1]
    float takeoverFovDeg = 12.0f;          // Maximum remaining angle to target for A->B->C continuation
    bool microAdjustHandsOff = true;       // Keep hands off tiny player micro-adjustments
    float microAdjustThresholdDeg = 0.85f; // Angle below which microAdjustHandsOff suppresses takeover

    bool operator==(const StaticTakeoverConfig&) const = default;
};

struct MouseTextureStats {
    double measuredHz = 0.0;
    double durationMs = 0.0;
    std::uint32_t totalRawPackets = 0;
    std::uint32_t activeWindowSamples = 0;
    double zeroPacketRatio = 0.0;
    double meanStepSize = 0.0;
    double p95StepSize = 0.0;
    double signFlipRate = 0.0;
    bool valid = false;
};

struct MouseTextureSample {
    std::int16_t dx = 0; // Win32 Raw Input convention: +X right, +Y down
    std::int16_t dy = 0;
};

struct MouseTextureProfile {
    std::string name = "default";
    std::string sourcePath;
    std::string coordConvention = "win32_raw_y_down";
    std::uint64_t capturedAtEpochMs = 0;
    std::array<MouseTextureSample, Abi::kRendererProfileSampleCount> samples{};
    MouseTextureStats stats{};
    bool loaded = false;
};

struct HumanizerSettings {
    int motionMode = static_cast<int>(HumanizerMotionMode::Off);
    std::uint32_t commitmentMs = Abi::kCommitment16Ms; // 8, 16, or 32 ms
    bool useGlobalRenderer = true;
    std::string textureProfileName = "default";
    std::string dllPathOverride;     // Optional explicit path; empty = next to UNDMA_V3.exe
    std::string profilesDirectory = "profiles";
    std::uint64_t rngSeed = 7u;
    StaticTakeoverConfig staticTakeover{};
};

inline int ClampHumanizerMotionMode(int mode) noexcept
{
    return (std::clamp)(mode, 0, 2);
}

inline std::uint32_t NormalizeCommitmentMs(std::uint32_t ms) noexcept
{
    if (ms <= 12u)
        return Abi::kCommitment8Ms;
    if (ms <= 24u)
        return Abi::kCommitment16Ms;
    return Abi::kCommitment32Ms;
}

inline StaticTakeoverConfig NormalizeStaticTakeoverConfig(StaticTakeoverConfig cfg) noexcept
{
    cfg.minSpeedDegPerSec = std::isfinite(cfg.minSpeedDegPerSec)
        ? (std::clamp)(cfg.minSpeedDegPerSec, 0.0f, 360.0f)
        : 18.0f;
    cfg.alignmentThreshold = std::isfinite(cfg.alignmentThreshold)
        ? (std::clamp)(cfg.alignmentThreshold, 0.0f, 1.0f)
        : 0.65f;
    cfg.takeoverFovDeg = std::isfinite(cfg.takeoverFovDeg)
        ? (std::clamp)(cfg.takeoverFovDeg, 0.5f, 90.0f)
        : 12.0f;
    cfg.microAdjustThresholdDeg = std::isfinite(cfg.microAdjustThresholdDeg)
        ? (std::clamp)(cfg.microAdjustThresholdDeg, 0.0f, 5.0f)
        : 0.85f;
    return cfg;
}

inline const char* HumanizerMotionModeName(int mode) noexcept
{
    switch (ClampHumanizerMotionMode(mode)) {
    case static_cast<int>(HumanizerMotionMode::AbCurvesContinuous):
        return "ABCurves 1kHz Continuous";
    case static_cast<int>(HumanizerMotionMode::AbCurvesStatic):
        return "ABCurves 1kHz Static";
    case static_cast<int>(HumanizerMotionMode::Off):
    default:
        return "Traditional Smoothers (0-9)";
    }
}

} // namespace OW::Humanizer
