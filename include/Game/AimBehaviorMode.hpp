#pragma once
#include "Game/AimPlan.hpp"
#include "Game/AimStartLimiter.hpp"

namespace OW::Config {

// Runtime behavior tuning projection populated from the resolved OW::Remake::BehaviorPreset.
// Legacy SlotBehaviorConfig / AimModeRuntime half-copy caches, MoveSplit, FlickTrajectoryWait,
// and baseSpeed have been removed in Remake schema v2.
struct AimBehaviorTuning {
    float smooth = 100.0f;
    bool autoshot = false;
    bool keepFiring = false;
    int firePolicy = 0;
    float pitchScale = 1.0f;
    float maxAimTime = 100.0f;
    float minCharge = 5.0f;
    float maxCharge = 100.0f;
    float trackingDeadzone = 0.0f;
    float flickShotClampMs = 0.0f;
    float flickPostFireDelayMs = 0.0f;
    float magneticShotIntervalMs = 0.0f;
    float magneticPostFirePauseMs = 35.0f;
    float magneticRecoveryMs = 90.0f;
    float magneticPostFireYawScale = 0.35f;
    float magneticPostFirePitchScale = 0.0f;
    float magneticPreFireBoostWindowMs = 45.0f;
    float magneticPreFireBoostScale = 1.35f;
    bool flick2ndTriggerGate = true;
    float flick2ndBoxPadding = 8.0f;
    float flick2ndInnerRadius = 34.0f;
    float flick2ndInnerSmoothScale = 0.55f;
    int flick2ndInnerMethod = 1; // Default ResponseCurve (0=HybridPid,1=ResponseCurve,2=Bezier)
    AimStartLimiterProfile startLimiter{};
    bool stopAssistInsideHitbox = true;
    bool releaseToFire = false;
    bool autoCharge = false;
    float chargeFallbackMs = 720.0f;
    int releaseExecution = 1; // 0=aim while held, 1=aim once after auxiliary-key release
    float releaseAimTimeoutMs = 1000.0f;
    bool operator==(const AimBehaviorTuning&) const = default;
};

inline void NormalizeBehaviorTuning(AimBehaviorTuning& t) {
    using AimPlan::Finite;
    t.smooth = Finite(t.smooth, 100.0f, 0.0f, 300.0f);
    t.firePolicy = (std::clamp)(t.firePolicy, 0, 6);
    t.pitchScale = Finite(t.pitchScale, 1.0f, 0.1f, 3.0f);
    t.maxAimTime = Finite(t.maxAimTime, 100.0f, 0.0f, 100.0f);
    t.minCharge = Finite(t.minCharge, 5.0f, 0.0f, 150.0f);
    t.maxCharge = Finite(t.maxCharge, 100.0f, t.minCharge, 150.0f);
    t.chargeFallbackMs = Finite(t.chargeFallbackMs, 720.0f, 0.0f, 10000.0f);
    t.releaseExecution = (std::clamp)(t.releaseExecution, 0, 1);
    t.releaseAimTimeoutMs = Finite(t.releaseAimTimeoutMs, 1000.0f, 50.0f, 5000.0f);
    t.trackingDeadzone = Finite(t.trackingDeadzone, 0.0f, 0.0f, 250.0f);
    t.flickShotClampMs = Finite(t.flickShotClampMs, 0.0f, 0.0f, 1000.0f);
    t.flickPostFireDelayMs = Finite(t.flickPostFireDelayMs, 0.0f, 0.0f, 500.0f);
    t.magneticShotIntervalMs = Finite(t.magneticShotIntervalMs, 0.0f, 0.0f, 5000.0f);
    t.magneticPostFirePauseMs = Finite(t.magneticPostFirePauseMs, 35.0f, 0.0f, 500.0f);
    t.magneticRecoveryMs = Finite(t.magneticRecoveryMs, 90.0f, 0.0f, 1000.0f);
    t.magneticPostFireYawScale = Finite(t.magneticPostFireYawScale, 0.35f, 0.0f, 1.0f);
    t.magneticPostFirePitchScale = Finite(t.magneticPostFirePitchScale, 0.0f, 0.0f, 1.0f);
    t.magneticPreFireBoostWindowMs = Finite(t.magneticPreFireBoostWindowMs, 45.0f, 0.0f, 250.0f);
    t.magneticPreFireBoostScale = Finite(t.magneticPreFireBoostScale, 1.35f, 1.0f, 3.0f);
    t.flick2ndBoxPadding = Finite(t.flick2ndBoxPadding, 8.0f, 0.0f, 80.0f);
    t.flick2ndInnerRadius = Finite(t.flick2ndInnerRadius, 34.0f, 0.0f, 250.0f);
    t.flick2ndInnerSmoothScale = Finite(t.flick2ndInnerSmoothScale, 0.55f, 0.1f, 1.0f);
    t.flick2ndInnerMethod = (std::clamp)(t.flick2ndInnerMethod, -1, AimPlan::kMotionMethodCount - 1);
    t.startLimiter = ValidateAimStartLimiterProfile(t.startLimiter);
}

} // namespace OW::Config
