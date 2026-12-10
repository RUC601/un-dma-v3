#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>

#include "Game/IntentEngine.hpp"
#include "Game/TriggerBoneSelection.hpp"
#include "Utils/Types.hpp"

namespace OW::Tactical {

inline constexpr float kPureTriggerDefaultClickHoldMaxMs = 36.0f; // OW2 2*16ms + 4ms fallback
inline constexpr float kPureTriggerMinClickHoldMaxMs = 16.0f;
inline constexpr float kPureTriggerMaxClickHoldMaxMs = 80.0f;
inline constexpr float kPureTriggerMaxDelayMs = 200.0f;
inline constexpr float kPureTriggerDefaultHeadIntentWaitMs = 40.0f;
inline constexpr float kPureTriggerMinHeadIntentWaitMs = 15.0f;
inline constexpr float kPureTriggerMaxHeadIntentWaitMs = 70.0f;
inline constexpr float kPureTriggerHeadIntentAlignCosThreshold = 0.65f;
inline constexpr float kPureTriggerDefaultMaxSweepSpeedDeg = 450.0f;
inline constexpr float kPureTriggerMinSweepSpeedDeg = 100.0f;
inline constexpr float kPureTriggerMaxSweepSpeedDeg = 1000.0f;
inline constexpr float kPureTriggerMaxReasonableBoneOffsetM = 3.5f;

// RawAccel-style dt clamp [0.125 ms, 50 ms] prevents USB packet-coalescing spikes
// from producing bogus angular-velocity glitches.
inline float ClampSafePhysicsDtSec(float dtSec) noexcept {
    if (!std::isfinite(dtSec) || dtSec <= 0.0f)
        return 0.001f;
    return std::clamp(dtSec, 0.000125f, 0.050f);
}

struct PureTriggerConfig {
    float delayMinMs = 0.0f;
    float delayMaxMs = 0.0f;
    float clickHoldMaxMs = kPureTriggerDefaultClickHoldMaxMs;
    bool releaseOnShotConfirmed = true;
    bool headIntentDeferEnabled = true;
    float headIntentMaxWaitMs = kPureTriggerDefaultHeadIntentWaitMs;
    bool maxSweepSpeedGateEnabled = true;
    float maxSweepSpeedDegPerSec = kPureTriggerDefaultMaxSweepSpeedDeg;
};

inline PureTriggerConfig SanitizePureTriggerConfig(PureTriggerConfig cfg) noexcept {
    const auto clampFinite = [](float v, float def, float lo, float hi) noexcept {
        return std::clamp(std::isfinite(v) ? v : def, lo, hi);
    };
    cfg.delayMinMs = clampFinite(cfg.delayMinMs, 0.0f, 0.0f, kPureTriggerMaxDelayMs);
    cfg.delayMaxMs = clampFinite(cfg.delayMaxMs, 0.0f, cfg.delayMinMs, kPureTriggerMaxDelayMs);
    cfg.clickHoldMaxMs = clampFinite(
        cfg.clickHoldMaxMs,
        kPureTriggerDefaultClickHoldMaxMs,
        kPureTriggerMinClickHoldMaxMs,
        kPureTriggerMaxClickHoldMaxMs);
    cfg.headIntentMaxWaitMs = clampFinite(
        cfg.headIntentMaxWaitMs,
        kPureTriggerDefaultHeadIntentWaitMs,
        kPureTriggerMinHeadIntentWaitMs,
        kPureTriggerMaxHeadIntentWaitMs);
    cfg.maxSweepSpeedDegPerSec = clampFinite(
        cfg.maxSweepSpeedDegPerSec,
        kPureTriggerDefaultMaxSweepSpeedDeg,
        kPureTriggerMinSweepSpeedDeg,
        kPureTriggerMaxSweepSpeedDeg);
    return cfg;
}

// -----------------------------------------------------------------------------
// 1. Confirmed-Shot Early Release + Fallback Click-Hold Tracker
// -----------------------------------------------------------------------------
struct TriggerConfirmedShotTracker {
    bool active = false;
    bool releaseOnShotConfirmed = true;
    int ammoBeforeShot = -1;
    uint64_t startedAtUs = 0;
    float fallbackHoldMs = kPureTriggerDefaultClickHoldMaxMs;

    void BeginShot(uint64_t nowUs,
                   int ammoBefore,
                   float holdMaxMs,
                   bool enableEarlyRelease) noexcept {
        active = true;
        releaseOnShotConfirmed = enableEarlyRelease;
        ammoBeforeShot = ammoBefore;
        startedAtUs = nowUs;
        fallbackHoldMs = std::clamp(
            std::isfinite(holdMaxMs) ? holdMaxMs : kPureTriggerDefaultClickHoldMaxMs,
            kPureTriggerMinClickHoldMaxMs,
            kPureTriggerMaxClickHoldMaxMs);
    }

    void Reset() noexcept {
        active = false;
        ammoBeforeShot = -1;
        startedAtUs = 0;
    }

    // Returns true when caller should immediately cancel/release the held fire button
    // (either because cached ammo dropped confirming the shot, or fallback timeout elapsed).
    // Returns false when still waiting or not active.
    bool PollShouldReleaseEarly(uint64_t nowUs,
                                bool schedulerHoldStillActive,
                                bool ammoKnown,
                                int currentAmmo,
                                bool* outConfirmedByAmmo = nullptr) noexcept {
        if (outConfirmedByAmmo)
            *outConfirmedByAmmo = false;
        if (!active)
            return false;
        if (!schedulerHoldStillActive) {
            Reset();
            return false;
        }
        if (releaseOnShotConfirmed &&
            ammoBeforeShot > 0 &&
            ammoKnown &&
            currentAmmo >= 0 &&
            currentAmmo < ammoBeforeShot) {
            if (outConfirmedByAmmo)
                *outConfirmedByAmmo = true;
            Reset();
            return true;
        }
        if (nowUs >= startedAtUs) {
            const float elapsedMs = static_cast<float>(nowUs - startedAtUs) * 0.001f;
            if (elapsedMs >= fallbackHoldMs) {
                Reset();
                return true;
            }
        }
        return false;
    }
};

// -----------------------------------------------------------------------------
// 2. Independent Trigger Delay FSM (0ms bypass; re-verify same target on expiry)
// -----------------------------------------------------------------------------
enum class TriggerDelayDecision : uint8_t {
    NoTarget = 0,
    WaitPending = 1,
    FireNow = 2,
};

struct TriggerDelayFsm {
    bool pending = false;
    uint64_t scheduledTargetKey = 0;
    uint64_t scheduledAtUs = 0;
    uint64_t fireAtUs = 0;
    float sampledDelayMs = 0.0f;

    void Reset() noexcept {
        pending = false;
        scheduledTargetKey = 0;
        scheduledAtUs = 0;
        fireAtUs = 0;
        sampledDelayMs = 0.0f;
    }

    static float SampleDelayMs(float minMs, float maxMs, uint64_t seed) noexcept {
        if (!std::isfinite(maxMs) || maxMs <= 0.0f)
            return 0.0f;
        const float lo = std::clamp(std::isfinite(minMs) ? minMs : 0.0f, 0.0f, kPureTriggerMaxDelayMs);
        const float hi = std::clamp(maxMs, lo, kPureTriggerMaxDelayMs);
        if (hi - lo <= 1e-4f)
            return hi;
        // SplitMix64 hash -> fast deterministic-safe uniform / mild-Gaussian blend without heap allocs.
        uint64_t z = seed + 0x9E3779B97F4A7C15ULL;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z = z ^ (z >> 31);
        const double u1 = static_cast<double>(z & 0xFFFFFFFFULL) / 4294967296.0;
        const double u2 = static_cast<double>((z >> 32) & 0xFFFFFFFFULL) / 4294967296.0;
        // Triangular / mild-central distribution in [lo, hi] (average of 2 uniforms).
        const float t = static_cast<float>(0.5 * (u1 + u2));
        return std::clamp(lo + (hi - lo) * t, lo, hi);
    }

    // Call ONLY after current-frame AcquireTriggerTarget() confirmed a valid target.
    // On target loss, key release, reload, or scene change, caller must call Reset().
    TriggerDelayDecision Evaluate(uint64_t nowUs,
                                  uint64_t targetKey,
                                  bool hasTarget,
                                  const PureTriggerConfig& rawCfg,
                                  float* outRemainingMs = nullptr) noexcept {
        if (outRemainingMs)
            *outRemainingMs = 0.0f;
        if (!hasTarget || targetKey == 0) {
            Reset();
            return TriggerDelayDecision::NoTarget;
        }
        const PureTriggerConfig cfg = SanitizePureTriggerConfig(rawCfg);
        if (cfg.delayMaxMs <= 0.0f) {
            Reset();
            return TriggerDelayDecision::FireNow;
        }
        if (!pending || scheduledTargetKey != targetKey || nowUs < scheduledAtUs) {
            pending = true;
            scheduledTargetKey = targetKey;
            scheduledAtUs = nowUs;
            sampledDelayMs = SampleDelayMs(
                cfg.delayMinMs, cfg.delayMaxMs, nowUs ^ (targetKey * 0x9E3779B97F4A7C15ULL));
            fireAtUs = nowUs + static_cast<uint64_t>(std::llround(sampledDelayMs * 1000.0f));
            if (sampledDelayMs <= 0.0f) {
                Reset();
                return TriggerDelayDecision::FireNow;
            }
            if (outRemainingMs)
                *outRemainingMs = sampledDelayMs;
            return TriggerDelayDecision::WaitPending;
        }
        if (nowUs >= fireAtUs) {
            // Caller already verified targetKey is still under the crosshair on this fresh frame!
            Reset();
            return TriggerDelayDecision::FireNow;
        }
        if (outRemainingMs)
            *outRemainingMs = static_cast<float>(fireAtUs - nowUs) * 0.001f;
        return TriggerDelayDecision::WaitPending;
    }
};

// -----------------------------------------------------------------------------
// 3. IntentEngine Head-Intent Defer (<1us, 0 DMA)
// -----------------------------------------------------------------------------
struct HeadIntentDeferState {
    uint64_t targetKey = 0;
    uint64_t waitStartUs = 0;

    void Reset() noexcept {
        targetKey = 0;
        waitStartUs = 0;
    }
};

struct HeadIntentDeferDecision {
    bool defer = false;
    float alignmentCos = 0.0f;
    float approachSpeedDegPerSec = 0.0f;
    float ttiHeadMs = 0.0f;
    float waitedMs = 0.0f;
};

// Evaluates whether a non-head hit should briefly defer (<= headIntentMaxWaitMs) because the
// user's physical hand is actively moving directly toward the same target's visible head.
// deltaYawToHeadDeg / deltaPitchToHeadDeg must use V3 Euler signs matching IntentFrameSnapshot.
inline HeadIntentDeferDecision EvaluateHeadIntentDefer(
    HeadIntentDeferState& state,
    uint64_t nowUs,
    uint64_t targetKey,
    OW::TriggerBoneMask boneMask,
    bool currentHitIsHead,
    bool sameTargetHeadVisible,
    bool nestedInTracking,
    float deltaYawToHeadDeg,
    float deltaPitchToHeadDeg,
    const OW::IntentFrameSnapshot& intentSnap,
    const PureTriggerConfig& rawCfg) noexcept {
    HeadIntentDeferDecision dec{};
    const PureTriggerConfig cfg = SanitizePureTriggerConfig(rawCfg);

    const OW::TriggerBoneMask normalizedMask = OW::NormalizeTriggerBoneMask(boneMask);
    const bool hasHeadAndBody =
        ((normalizedMask & OW::kTriggerBoneHead) != 0u) &&
        ((normalizedMask & ~OW::kTriggerBoneHead) != 0u);

    if (!cfg.headIntentDeferEnabled ||
        !hasHeadAndBody ||
        currentHitIsHead ||
        !sameTargetHeadVisible ||
        nestedInTracking ||
        targetKey == 0 ||
        !std::isfinite(deltaYawToHeadDeg) ||
        !std::isfinite(deltaPitchToHeadDeg)) {
        state.Reset();
        return dec;
    }

    const float thetaHeadDeg = std::hypot(deltaYawToHeadDeg, deltaPitchToHeadDeg);
    if (!std::isfinite(thetaHeadDeg) || thetaHeadDeg <= 1e-4f) {
        state.Reset();
        return dec;
    }

    bool aboveNoise = false;
    const float cosAlpha = intentSnap.ResidualAlignmentWith(
        deltaYawToHeadDeg, deltaPitchToHeadDeg, 0.04f, &aboveNoise);
    dec.alignmentCos = cosAlpha;

    if (!intentSnap.residualValid || !aboveNoise || cosAlpha < kPureTriggerHeadIntentAlignCosThreshold) {
        state.Reset();
        return dec;
    }

    const float safeDtSec = ClampSafePhysicsDtSec(intentSnap.dtSec);
    const float approachSpeed = (intentSnap.residualNormDeg / safeDtSec) * cosAlpha;
    dec.approachSpeedDegPerSec = std::isfinite(approachSpeed) ? (std::max)(0.0f, approachSpeed) : 0.0f;
    if (dec.approachSpeedDegPerSec <= 1e-3f) {
        state.Reset();
        return dec;
    }

    dec.ttiHeadMs = (thetaHeadDeg / dec.approachSpeedDegPerSec) * 1000.0f;
    if (!std::isfinite(dec.ttiHeadMs) || dec.ttiHeadMs > cfg.headIntentMaxWaitMs) {
        state.Reset();
        return dec;
    }

    if (state.targetKey != targetKey || state.waitStartUs == 0 || nowUs < state.waitStartUs) {
        state.targetKey = targetKey;
        state.waitStartUs = nowUs;
    }
    dec.waitedMs = static_cast<float>(nowUs - state.waitStartUs) * 0.001f;
    if (dec.waitedMs >= cfg.headIntentMaxWaitMs) {
        // Defer budget exhausted -> fire body immediately without hesitation!
        return dec;
    }

    dec.defer = true;
    return dec;
}

// -----------------------------------------------------------------------------
// 4. Max Sweep Speed Gate (High-speed 180-turn anti-misfire, dt-clamped)
// -----------------------------------------------------------------------------
struct MaxSweepSpeedDecision {
    bool blocked = false;
    float sweepSpeedDegPerSec = 0.0f;
};

inline MaxSweepSpeedDecision EvaluateMaxSweepSpeedGate(
    const OW::IntentEngine& intentEngine,
    uint64_t nowUs,
    float yawCountsPerRad,
    float pitchCountsPerRad,
    const OW::IntentFrameSnapshot& latestIntentSnap,
    const PureTriggerConfig& rawCfg) noexcept {
    MaxSweepSpeedDecision dec{};
    const PureTriggerConfig cfg = SanitizePureTriggerConfig(rawCfg);
    if (!cfg.maxSweepSpeedGateEnabled || cfg.maxSweepSpeedDegPerSec <= 0.0f) {
        return dec;
    }

    // Primary source: short 16ms rolling summary from IntentEngine (stable against 1-frame noise).
    const auto recent = intentEngine.SummarizeRecentHumanResiduals(
        16000ULL, nowUs, yawCountsPerRad, pitchCountsPerRad);
    float speedDeg = (recent.sampleCount > 0 && std::isfinite(recent.meanSpeedDegPerSec))
        ? std::fabs(recent.meanSpeedDegPerSec)
        : 0.0f;

    // Fallback when summary window has no entries yet: dt-clamped instantaneous residual speed.
    if (recent.sampleCount == 0 && latestIntentSnap.residualValid &&
        std::isfinite(latestIntentSnap.residualNormDeg)) {
        const float safeDtSec = ClampSafePhysicsDtSec(latestIntentSnap.dtSec);
        speedDeg = std::fabs(latestIntentSnap.residualNormDeg) / safeDtSec;
    }

    dec.sweepSpeedDegPerSec = std::isfinite(speedDeg) ? speedDeg : 0.0f;
    dec.blocked = dec.sweepSpeedDegPerSec > cfg.maxSweepSpeedDegPerSec;
    return dec;
}

// Pure-memory O(1) flying-bone sanity check (0 DMA).
inline bool IsTriggerBoneOffsetSanityValid(
    uint64_t bodyAuthorityRevision,
    const OW::Vector3& bonePoint,
    const OW::Vector3& entityAnchor,
    bool hasEntityAnchor,
    float maxOffsetMeters = kPureTriggerMaxReasonableBoneOffsetM) noexcept {
    if (bodyAuthorityRevision == 0)
        return false;
    if (!std::isfinite(bonePoint.X) || !std::isfinite(bonePoint.Y) || !std::isfinite(bonePoint.Z))
        return false;
    if (bonePoint.X == 0.0f && bonePoint.Y == 0.0f && bonePoint.Z == 0.0f)
        return false;
    if (hasEntityAnchor &&
        std::isfinite(entityAnchor.X) && std::isfinite(entityAnchor.Y) && std::isfinite(entityAnchor.Z) &&
        !(entityAnchor.X == 0.0f && entityAnchor.Y == 0.0f && entityAnchor.Z == 0.0f)) {
        const float dist = bonePoint.DistTo(entityAnchor);
        if (!std::isfinite(dist) || dist > maxOffsetMeters)
            return false;
    }
    return true;
}

} // namespace OW::Tactical
