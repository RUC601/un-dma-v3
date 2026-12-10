#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>

#include "Game/TriggerBoneSelection.hpp"
#include "Utils/Types.hpp"
#include "output/OutputDevice.hpp"
#include "output/OutputTypes.hpp"

namespace OW::Ghost {

inline constexpr const char* kGhostAxisMaskOwnerKey = "ghost.sensitivity_scale";
inline constexpr float kGhostMinDtSec = 0.000125f; // 0.125 ms RawAccel floor (anti-USB-coalesce spike)
inline constexpr float kGhostMaxDtSec = 0.050f;    // 50 ms ceiling
inline constexpr float kGhostToggleUnlockHysteresisMs = 180.0f;
inline constexpr float kGhostProximityStaleTimeoutMs = 120.0f;
inline constexpr uint64_t kGhostCarryIdleTimeoutUs = 65'000ULL; // 65 ms per-axis idle expiry (never wipe on 1 ms zero tick)

// Capability-driven routing (strictly zero device-model hardcoding).
enum class GhostHardwareTier : uint8_t {
    Unsupported       = 0, // No axisMask + physicalMotionStream and no hardwareAxisScale -> fail-safe disabled
    HardwareAxisScale = 1, // Native MCU directional axis scale (caps.hardwareAxisScale)
    Passthrough1kHz   = 2, // 1kHz axisMask + physicalMotionStream closed-loop (Ferrum / KMBox Net)
};

inline GhostHardwareTier ResolveGhostHardwareTier(
    const V2::Output::OutputDeviceCapabilities& caps) noexcept {
    if (caps.hardwareAxisScale)
        return GhostHardwareTier::HardwareAxisScale;
    if (caps.axisMask && caps.physicalMotionStream)
        return GhostHardwareTier::Passthrough1kHz;
    return GhostHardwareTier::Unsupported;
}

inline const char* ToString(GhostHardwareTier tier) noexcept {
    switch (tier) {
    case GhostHardwareTier::HardwareAxisScale: return "Tier 1 (Hardware Axis Scale)";
    case GhostHardwareTier::Passthrough1kHz:   return "1kHz Passthrough Ready";
    case GhostHardwareTier::Unsupported:
    default:                                   return "Unsupported on current device";
    }
}

enum class GhostReleaseReason : uint8_t {
    None = 0,
    Disarmed,
    HysteresisTimeout,
    PreemptedByAimOrSkill,
    MenuSuppressed,
    Disconnected,
    DeviceOrGenerationChanged,
    SceneChanged,
    UnsupportedHardware,
    AcquireFailed,
    StreamUnhealthy,
    ManualReset,
};

struct GhostConfig {
    bool enabled = false;
    int mode = 0;                        // 0=Hold, 1=Toggle, 2=Always
    float minYawGain = 0.55f;            // [0.20, 1.00]
    float minPitchGain = 0.70f;          // [0.20, 1.00]
    float innerRadiusScale = 1.0f;       // [0.50, 1.50] * hitbox radius
    float outerRadiusScale = 2.2f;       // [1.20, 4.00] * hitbox radius (> inner + 0.2)
    float gainSmoothEnterMs = 12.0f;     // [2, 60] ms
    float gainSmoothExitMs = 25.0f;      // [5, 100] ms
    float escapeSpeedStartDeg = 260.0f;  // 0=Off, else [80, 900] deg/s
    float escapeSpeedFullDeg = 460.0f;   // [escapeStart+40, 1200] deg/s
    float lowSpeedReleaseGain = 0.85f;   // 0=Off; [0.50, 1.00] micro-adjust release inside hitbox
    float lowSpeedCutoffDeg = 22.0f;     // [5, 80] deg/s speed band below which micro-adjust relaxes
    float exitDirectionGain = 0.0f;      // 0=isotropic; [0.50, 1.00] release floor when pulling away
    float toggleUnlockHysteresisMs = kGhostToggleUnlockHysteresisMs;
};

inline GhostConfig SanitizeGhostConfig(GhostConfig cfg) noexcept {
    const auto clampF = [](float v, float def, float lo, float hi) noexcept {
        return std::clamp(std::isfinite(v) ? v : def, lo, hi);
    };
    cfg.mode = std::clamp(cfg.mode, 0, 2);
    cfg.minYawGain = clampF(cfg.minYawGain, 0.55f, 0.20f, 1.00f);
    cfg.minPitchGain = clampF(cfg.minPitchGain, 0.70f, 0.20f, 1.00f);
    cfg.innerRadiusScale = clampF(cfg.innerRadiusScale, 1.0f, 0.50f, 1.50f);
    cfg.outerRadiusScale = clampF(
        cfg.outerRadiusScale, 2.2f, (std::max)(1.20f, cfg.innerRadiusScale + 0.20f), 4.00f);
    cfg.gainSmoothEnterMs = clampF(cfg.gainSmoothEnterMs, 12.0f, 2.0f, 60.0f);
    cfg.gainSmoothExitMs = clampF(cfg.gainSmoothExitMs, 25.0f, 5.0f, 100.0f);
    if (!std::isfinite(cfg.escapeSpeedStartDeg) || cfg.escapeSpeedStartDeg <= 0.0f) {
        cfg.escapeSpeedStartDeg = 0.0f;
        cfg.escapeSpeedFullDeg = clampF(cfg.escapeSpeedFullDeg, 460.0f, 120.0f, 1200.0f);
    } else {
        cfg.escapeSpeedStartDeg = std::clamp(cfg.escapeSpeedStartDeg, 80.0f, 900.0f);
        cfg.escapeSpeedFullDeg = clampF(
            cfg.escapeSpeedFullDeg,
            (std::max)(460.0f, cfg.escapeSpeedStartDeg + 40.0f),
            cfg.escapeSpeedStartDeg + 40.0f,
            1200.0f);
    }
    if (!std::isfinite(cfg.lowSpeedReleaseGain) || cfg.lowSpeedReleaseGain <= 0.0f) {
        cfg.lowSpeedReleaseGain = 0.0f;
    } else {
        cfg.lowSpeedReleaseGain = std::clamp(cfg.lowSpeedReleaseGain, 0.50f, 1.00f);
    }
    cfg.lowSpeedCutoffDeg = clampF(cfg.lowSpeedCutoffDeg, 22.0f, 5.0f, 80.0f);
    if (!std::isfinite(cfg.exitDirectionGain) || cfg.exitDirectionGain <= 0.0f) {
        cfg.exitDirectionGain = 0.0f;
    } else {
        cfg.exitDirectionGain = std::clamp(cfg.exitDirectionGain, 0.50f, 1.00f);
    }
    cfg.toggleUnlockHysteresisMs = clampF(
        cfg.toggleUnlockHysteresisMs, kGhostToggleUnlockHysteresisMs, 50.0f, 500.0f);
    return cfg;
}

// Published by 300Hz perception loop, consumed by 1kHz Ghost worker.
struct GhostProximitySnapshot {
    bool armed = false;                // Hotkey active (Hold down, Toggle on, or Always)
    bool inOuterEnvelope = false;      // Crosshair ray is inside outer envelope of a valid target
    float smoothstepBlend = 1.0f;      // 0.0 inside innerRadius -> 1.0 outside outerRadius
    float targetDirX = 0.0f;           // Unit screen/mouse-space direction toward target center (+X right)
    float targetDirY = 0.0f;           // Unit screen/mouse-space direction toward target center (+Y down)
    bool hasTargetDir = false;
    float yawCountsPerRad = 1000.0f;   // Includes scoped zoom compensation
    float pitchCountsPerRad = 1000.0f; // Includes scoped zoom compensation
    uint64_t publishedAtUs = 0;
};

struct GhostHooks {
    std::function<bool(std::uint32_t mask, std::uint64_t generation)> acquireAxisMask;
    std::function<bool(std::uint64_t generation)> releaseAxisMask;
    std::function<bool(bool enabled, std::uint64_t generation)> setPhysicalMotionStream;
    std::function<bool(int& outDx, int& outDy, std::uint64_t generation)> drainPhysicalMotion;
    // MUST route to OutputRuntime::MoveScaledPhysicalPassthroughForGeneration — NEVER IntentEngine::RecordProgramSent.
    std::function<int(int dx, int dy, std::uint64_t generation)> moveScaledPassthrough;
    // Tier 1 MCU native directional axis scale (durationMs == 0 cancels).
    std::function<int(float withGain, float againstGain,
                      float dirX, float dirY, int durationMs,
                      std::uint64_t generation)> setHardwareAxisScale;
};

struct GhostStepResult {
    bool locked = false;
    bool releasedThisStep = false;
    int rawDx = 0;
    int rawDy = 0;
    int emittedDx = 0;
    int emittedDy = 0;
    float currentYawGain = 1.0f;
    float currentPitchGain = 1.0f;
    float estimatedSpeedDegPerSec = 0.0f;
    GhostHardwareTier tier = GhostHardwareTier::Unsupported;
    GhostReleaseReason releaseReason = GhostReleaseReason::None;
};

struct GhostStats {
    uint64_t lockAcquisitions = 0;
    uint64_t lockReleases = 0;
    uint64_t signFlipCount = 0; // Invariant: MUST remain strictly 0.
    int64_t totalRawDx = 0;
    int64_t totalRawDy = 0;
    int64_t totalEmittedDx = 0;
    int64_t totalEmittedDy = 0;
    GhostReleaseReason lastReleaseReason = GhostReleaseReason::None;
};

// Pure geometry helper: shortest 3D distance from ray P(t) = rayOrigin + t * rayDir (t >= 0)
// to segment Q(s) = segA + s * (segB - segA) (0 <= s <= 1).
// Returns infinity if inputs are non-finite or target is strictly behind the camera.
inline float RayToSegmentDistance3D(const OW::Vector3& rayOrigin,
                                    const OW::Vector3& rayDirUnit,
                                    const OW::Vector3& segA,
                                    const OW::Vector3& segB,
                                    float* outRayT = nullptr) noexcept {
    if (outRayT)
        *outRayT = 0.0f;
    const auto finite3 = [](const OW::Vector3& v) noexcept {
        return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
    };
    if (!finite3(rayOrigin) || !finite3(rayDirUnit) || !finite3(segA) || !finite3(segB))
        return std::numeric_limits<float>::infinity();

    const OW::Vector3 u = rayDirUnit;
    const OW::Vector3 v = segB - segA;
    const OW::Vector3 w = rayOrigin - segA;

    const float a = u.X * u.X + u.Y * u.Y + u.Z * u.Z; // ~1.0
    const float b = u.X * v.X + u.Y * v.Y + u.Z * v.Z;
    const float c = v.X * v.X + v.Y * v.Y + v.Z * v.Z;
    const float d = u.X * w.X + u.Y * w.Y + u.Z * w.Z;
    const float e = v.X * w.X + v.Y * w.Y + v.Z * w.Z;

    if (!std::isfinite(a) || a <= 1e-8f)
        return std::numeric_limits<float>::infinity();

    float t = 0.0f;
    float s = 0.0f;
    if (c <= 1e-8f) {
        // Degenerate segment (sphere center at segA).
        s = 0.0f;
        t = -d / a;
    } else {
        const float denom = a * c - b * b;
        if (denom > 1e-8f) {
            t = (b * e - c * d) / denom;
            s = (a * e - b * d) / denom;
            if (s < 0.0f) {
                s = 0.0f;
                t = -d / a;
            } else if (s > 1.0f) {
                s = 1.0f;
                t = (b - d) / a;
            }
        } else {
            // Parallel ray and segment: test endpoints.
            const float t0 = -d / a;
            const float t1 = (b - d) / a;
            if (t0 >= t1) {
                s = 0.0f;
                t = t0;
            } else {
                s = 1.0f;
                t = t1;
            }
        }
    }

    if (t <= 0.0f) {
        // Closest point is behind the camera -> ignore.
        return std::numeric_limits<float>::infinity();
    }
    if (outRayT)
        *outRayT = t;

    const OW::Vector3 pRay = rayOrigin + u * t;
    const OW::Vector3 pSeg = segA + v * s;
    return pRay.DistTo(pSeg);
}

inline float Smoothstep01(float x) noexcept {
    const float t = std::clamp(std::isfinite(x) ? x : 0.0f, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Evaluates smoothstep blend s in [0, 1] from 3D ray-to-capsule distance:
//   d <= innerR  -> 0.0 (full compression = minGain)
//   d >= outerR  -> 1.0 (no compression = 1.0x)
//   between      -> C1 smoothstep( (d - innerR) / (outerR - innerR) )
inline float EvaluateCapsuleSmoothstepBlend(float rayDistMeters,
                                            float capsuleRadiusMeters,
                                            float innerRadiusScale,
                                            float outerRadiusScale,
                                            bool* outInOuter = nullptr) noexcept {
    if (outInOuter)
        *outInOuter = false;
    if (!std::isfinite(rayDistMeters) || !std::isfinite(capsuleRadiusMeters) || capsuleRadiusMeters <= 1e-5f)
        return 1.0f;
    const float innerR = capsuleRadiusMeters * std::clamp(innerRadiusScale, 0.50f, 1.50f);
    const float outerR = capsuleRadiusMeters * (std::max)(innerRadiusScale + 0.20f, outerRadiusScale);
    if (rayDistMeters >= outerR)
        return 1.0f;
    if (outInOuter)
        *outInOuter = true;
    if (rayDistMeters <= innerR)
        return 0.0f;
    const float span = (std::max)(1e-5f, outerR - innerR);
    return Smoothstep01((rayDistMeters - innerR) / span);
}

// Pure capability-routed 1kHz passive sensitivity-compression controller.
class GhostController {
public:
    GhostController() = default;

    explicit GhostController(GhostHooks hooks) noexcept
        : hooks_(std::move(hooks)) {}

    void SetHooks(GhostHooks hooks) noexcept {
        hooks_ = std::move(hooks);
    }

    // Steps Ghost at 1kHz (or on-demand in unit tests).
    // Strictly enforces:
    //   1. Zero active cursor movement (raw == 0 => out == 0).
    //   2. Sign-Flip Rate == 0 (passive direction envelope on each axis).
    //   3. Zero IntentEngine::RecordProgramSent pollution (uses moveScaledPassthrough only).
    //   4. 1-frame immediate hardware unlock on Aim/Skill/Sequence/Menu/Disconnect/Gen/Scene change.
    GhostStepResult Step1kHz(
        uint64_t nowUs,
        uint64_t activeGeneration,
        const V2::Output::OutputDeviceCapabilities& caps,
        const GhostConfig& rawCfg,
        const GhostProximitySnapshot& rawProx,
        bool outputGateOpen,
        bool menuSuppressed,
        bool connected,
        bool preemptedByAimOrSkill,
        bool sceneChanged = false) noexcept {
        GhostStepResult res{};
        const GhostConfig cfg = SanitizeGhostConfig(rawCfg);
        const GhostHardwareTier tier = ResolveGhostHardwareTier(caps);
        res.tier = tier;
        res.currentYawGain = currentYawGain_;
        res.currentPitchGain = currentPitchGain_;
        res.estimatedSpeedDegPerSec = speedSlowEmaDeg_;

        // 1. Mandatory immediate safety aborts (1-frame unlock).
        if (!connected) {
            return AbortAndReturn(GhostReleaseReason::Disconnected, tier);
        }
        if (menuSuppressed) {
            return AbortAndReturn(GhostReleaseReason::MenuSuppressed, tier);
        }
        if (sceneChanged) {
            return AbortAndReturn(GhostReleaseReason::SceneChanged, tier);
        }
        if (preemptedByAimOrSkill) {
            return AbortAndReturn(GhostReleaseReason::PreemptedByAimOrSkill, tier);
        }
        if (!outputGateOpen || activeGeneration == 0) {
            return AbortAndReturn(GhostReleaseReason::DeviceOrGenerationChanged, tier);
        }
        if (locked_ && (activeGeneration != generation_ || tier != activeTier_)) {
            return AbortAndReturn(GhostReleaseReason::DeviceOrGenerationChanged, tier);
        }
        if (tier == GhostHardwareTier::Unsupported) {
            return AbortAndReturn(GhostReleaseReason::UnsupportedHardware, tier);
        }
        if (!cfg.enabled || !rawProx.armed) {
            return FlushAndReleaseIfLocked(GhostReleaseReason::Disarmed, tier, activeGeneration);
        }

        // Staleness guard: if 300Hz perception stopped publishing (>120ms old), treat as outside outer envelope.
        GhostProximitySnapshot prox = rawProx;
        const bool proxStale = (prox.publishedAtUs == 0) ||
            (nowUs > prox.publishedAtUs &&
             static_cast<float>(nowUs - prox.publishedAtUs) * 0.001f > kGhostProximityStaleTimeoutMs);
        if (proxStale) {
            prox.inOuterEnvelope = false;
            prox.smoothstepBlend = 1.0f;
            prox.hasTargetDir = false;
        }

        // 2. Lock-axis lifecycle policy:
        //    - Hold (mode == 0): lock immediately while armed; flush & release on disarm.
        //    - Toggle/Always (mode == 1 or 2): unlocked outside outer bubble; lock on entry;
        //      keep toggleUnlockHysteresisMs (default 180ms) after exit before unlocking.
        const bool isHoldMode = (cfg.mode == 0);
        if (prox.inOuterEnvelope) {
            lastInOuterUs_ = nowUs;
        }
        bool wantLocked = false;
        if (isHoldMode) {
            wantLocked = true;
        } else {
            if (prox.inOuterEnvelope) {
                wantLocked = true;
            } else if (locked_ && lastInOuterUs_ != 0 && nowUs >= lastInOuterUs_) {
                const float sinceExitMs = static_cast<float>(nowUs - lastInOuterUs_) * 0.001f;
                wantLocked = (sinceExitMs < cfg.toggleUnlockHysteresisMs);
            }
        }

        if (!wantLocked) {
            if (locked_) {
                return FlushAndReleaseIfLocked(GhostReleaseReason::HysteresisTimeout, tier, activeGeneration);
            }
            // Unlocked native passthrough: keep scalar gain at 1.0 and carry cleared.
            currentYawGain_ = 1.0f;
            currentPitchGain_ = 1.0f;
            carryX_ = 0.0;
            carryY_ = 0.0;
            lastNonZeroXUs_ = 0;
            lastNonZeroYUs_ = 0;
            lastAwayFactor_ = 0.0f;
            lastStepUs_ = nowUs;
            res.currentYawGain = 1.0f;
            res.currentPitchGain = 1.0f;
            return res;
        }

        // Acquire hardware lock if not already locked.
        if (!locked_) {
            if (!AcquireHardware(tier, activeGeneration)) {
                res.releaseReason = GhostReleaseReason::AcquireFailed;
                return res;
            }
            lastStepUs_ = nowUs;
            currentYawGain_ = 1.0f;
            currentPitchGain_ = 1.0f;
            carryX_ = 0.0;
            carryY_ = 0.0;
            lastNonZeroXUs_ = 0;
            lastNonZeroYUs_ = 0;
            lastAwayFactor_ = 0.0f;
            speedFastEmaDeg_ = 0.0f;
            speedSlowEmaDeg_ = 0.0f;
            if (prox.inOuterEnvelope)
                lastInOuterUs_ = nowUs;
        }

        // RawAccel dt clamp [0.125ms, 50ms] to eliminate USB coalescing speed spikes.
        const float rawDtSec = (lastStepUs_ != 0 && nowUs > lastStepUs_)
            ? static_cast<float>(nowUs - lastStepUs_) * 1e-6f
            : 0.001f;
        const float dtSec = std::clamp(rawDtSec, kGhostMinDtSec, kGhostMaxDtSec);
        const float dtMs = dtSec * 1000.0f;
        lastStepUs_ = nowUs;

        // 3. Target proximity gain (from smoothstep blend [0..1]).
        const float blend = std::clamp(std::isfinite(prox.smoothstepBlend) ? prox.smoothstepBlend : 1.0f, 0.0f, 1.0f);
        float targetYawGain = cfg.minYawGain + (1.0f - cfg.minYawGain) * blend;
        float targetPitchGain = cfg.minPitchGain + (1.0f - cfg.minPitchGain) * blend;

        // 4. Tier 1 Hardware Axis Scale path (MCU-native).
        if (activeTier_ == GhostHardwareTier::HardwareAxisScale) {
            const float avgGain = 0.5f * (targetYawGain + targetPitchGain);
            const float exitGain = (cfg.exitDirectionGain > 0.0f)
                ? (std::max)(avgGain, cfg.exitDirectionGain)
                : avgGain;
            const float halfLifeMs = (avgGain < currentYawGain_) ? cfg.gainSmoothEnterMs : cfg.gainSmoothExitMs;
            const float alpha = 1.0f - std::exp2(-dtMs / (std::max)(0.5f, halfLifeMs));
            currentYawGain_ = std::clamp(currentYawGain_ + alpha * (targetYawGain - currentYawGain_), cfg.minYawGain, 1.0f);
            currentPitchGain_ = std::clamp(currentPitchGain_ + alpha * (targetPitchGain - currentPitchGain_), cfg.minPitchGain, 1.0f);
            if (hooks_.setHardwareAxisScale) {
                (void)hooks_.setHardwareAxisScale(
                    currentYawGain_, exitGain, prox.targetDirX, prox.targetDirY, 20, generation_);
            }
            res.locked = true;
            res.currentYawGain = currentYawGain_;
            res.currentPitchGain = currentPitchGain_;
            return res;
        }

        // 5. Tier 2 1kHz Viscous Passthrough path (Ferrum / KMBox Net).
        int rawDx = 0;
        int rawDy = 0;
        const bool streamHealthy = hooks_.drainPhysicalMotion &&
            hooks_.drainPhysicalMotion(rawDx, rawDy, generation_);
        res.rawDx = rawDx;
        res.rawDy = rawDy;
        stats_.totalRawDx += rawDx;
        stats_.totalRawDy += rawDy;

        if (!streamHealthy) {
            if ((rawDx != 0 || rawDy != 0) && hooks_.moveScaledPassthrough) {
                const int passDx = std::clamp(rawDx, -32767, 32767);
                const int passDy = std::clamp(rawDy, -32767, 32767);
                if (hooks_.moveScaledPassthrough(passDx, passDy, generation_) == success) {
                    res.emittedDx = passDx;
                    res.emittedDy = passDy;
                    stats_.totalEmittedDx += passDx;
                    stats_.totalEmittedDy += passDy;
                }
            }
            ReleaseHardwareAndClear(GhostReleaseReason::StreamUnhealthy);
            res.locked = false;
            res.releasedThisStep = true;
            res.currentYawGain = 1.0f;
            res.currentPitchGain = 1.0f;
            res.releaseReason = GhostReleaseReason::StreamUnhealthy;
            return res;
        }

        // Dual-coefficient EMA physical hand angular speed estimation (deg/s).
        const float safeYawCpr = (std::isfinite(prox.yawCountsPerRad) && prox.yawCountsPerRad > 1.0f)
            ? prox.yawCountsPerRad : 1000.0f;
        const float safePitchCpr = (std::isfinite(prox.pitchCountsPerRad) && prox.pitchCountsPerRad > 1.0f)
            ? prox.pitchCountsPerRad : safeYawCpr;
        constexpr float kRadToDeg = 57.29577951308232f;
        const float instYawDeg = (static_cast<float>(rawDx) / safeYawCpr) * kRadToDeg;
        const float instPitchDeg = (static_cast<float>(rawDy) / safePitchCpr) * kRadToDeg;
        const float instSpeedDegPerSec = std::hypot(instYawDeg, instPitchDeg) / dtSec;

        const float alphaFast = 1.0f - std::exp2(-dtMs / 4.0f);
        const float alphaSlow = 1.0f - std::exp2(-dtMs / 14.0f);
        speedFastEmaDeg_ += alphaFast * (instSpeedDegPerSec - speedFastEmaDeg_);
        speedSlowEmaDeg_ += alphaSlow * (instSpeedDegPerSec - speedSlowEmaDeg_);
        // Use min(fast, slow) on spikes? No: use max(slow, 0.5*fast) so sustained flicks escape cleanly
        // while single-packet USB jitter is damped by slow EMA.
        const float estSpeedDeg = (std::min)(speedFastEmaDeg_, speedSlowEmaDeg_ * 1.35f + 20.0f);
        res.estimatedSpeedDegPerSec = estSpeedDeg;

        // Bandpass damping (1/2) — Low-speed micro-adjust release:
        // Inside the hitbox at very slow hand speeds (< lowSpeedCutoffDeg), smoothly relax
        // compression toward lowSpeedReleaseGain so fine pixel adjustments feel crisp instead of muddy.
        if (cfg.lowSpeedReleaseGain > 0.0f && estSpeedDeg < cfg.lowSpeedCutoffDeg) {
            const float lowFullDeg = cfg.lowSpeedCutoffDeg * 0.35f;
            const float lowSpan = (std::max)(1.0f, cfg.lowSpeedCutoffDeg - lowFullDeg);
            const float lowBlend = 1.0f - Smoothstep01((estSpeedDeg - lowFullDeg) / lowSpan);
            const float microFloorYaw = (std::max)(targetYawGain, cfg.lowSpeedReleaseGain);
            const float microFloorPitch = (std::max)(targetPitchGain, cfg.lowSpeedReleaseGain);
            targetYawGain += (microFloorYaw - targetYawGain) * lowBlend;
            targetPitchGain += (microFloorPitch - targetPitchGain) * lowBlend;
        }

        // Bandpass damping (2/2) — High-speed flick escape:
        // Smoothly blend target gain back to 1.0 above escapeSpeedStartDeg.
        if (cfg.escapeSpeedStartDeg > 0.0f && estSpeedDeg > cfg.escapeSpeedStartDeg) {
            const float escapeSpan = (std::max)(40.0f, cfg.escapeSpeedFullDeg - cfg.escapeSpeedStartDeg);
            const float escapeBlend = Smoothstep01((estSpeedDeg - cfg.escapeSpeedStartDeg) / escapeSpan);
            targetYawGain += (1.0f - targetYawGain) * escapeBlend;
            targetPitchGain += (1.0f - targetPitchGain) * escapeBlend;
        }

        // Optional exit-direction release BEFORE scalar gain smoothing so capsule-boundary
        // switches (e.g. head <-> chest) never produce a 1-tick gain step jump.
        if (cfg.exitDirectionGain > 0.0f && prox.hasTargetDir) {
            if (rawDx != 0 || rawDy != 0) {
                const float fdx = static_cast<float>(rawDx);
                const float fdy = static_cast<float>(rawDy);
                const float norm = std::hypot(fdx, fdy);
                if (norm > 1e-5f) {
                    const float dotUnit = (fdx * prox.targetDirX + fdy * prox.targetDirY) / norm;
                    lastAwayFactor_ = (dotUnit < 0.0f) ? std::clamp(-dotUnit, 0.0f, 1.0f) : 0.0f;
                }
            } else if (lastAwayFactor_ > 0.0f) {
                lastAwayFactor_ *= std::exp2(-dtMs / 20.0f);
                if (lastAwayFactor_ < 1e-3f)
                    lastAwayFactor_ = 0.0f;
            }
            if (lastAwayFactor_ > 0.0f) {
                const float exitFloorYaw = (std::max)(targetYawGain, cfg.exitDirectionGain);
                const float exitFloorPitch = (std::max)(targetPitchGain, cfg.exitDirectionGain);
                targetYawGain += (exitFloorYaw - targetYawGain) * lastAwayFactor_;
                targetPitchGain += (exitFloorPitch - targetPitchGain) * lastAwayFactor_;
            }
        } else {
            lastAwayFactor_ = 0.0f;
        }

        // Smooth ONLY scalar gains (asymmetric enter vs exit half-life), NEVER raw displacement!
        const float exitHalfLife = (lastAwayFactor_ > 0.05f)
            ? (std::min)(cfg.gainSmoothExitMs, 10.0f)
            : cfg.gainSmoothExitMs;
        const float yawHalfLife = (targetYawGain < currentYawGain_) ? cfg.gainSmoothEnterMs : exitHalfLife;
        const float pitchHalfLife = (targetPitchGain < currentPitchGain_) ? cfg.gainSmoothEnterMs : exitHalfLife;
        const float yawAlpha = 1.0f - std::exp2(-dtMs / (std::max)(0.5f, yawHalfLife));
        const float pitchAlpha = 1.0f - std::exp2(-dtMs / (std::max)(0.5f, pitchHalfLife));
        currentYawGain_ = std::clamp(currentYawGain_ + yawAlpha * (targetYawGain - currentYawGain_), cfg.minYawGain, 1.0f);
        currentPitchGain_ = std::clamp(currentPitchGain_ + pitchAlpha * (targetPitchGain - currentPitchGain_), cfg.minPitchGain, 1.0f);

        // RawAccel carry semantics:
        // NEVER wipe sub-pixel carry on a single 1 ms rawDx==0 tick (slow drags send +1 every 2-5 ms).
        // Clear each axis independently ONLY on direction reversal or sustained idle (>= 65 ms).
        if (rawDx == 0) {
            if (lastNonZeroXUs_ != 0 &&
                (nowUs < lastNonZeroXUs_ || (nowUs - lastNonZeroXUs_) >= kGhostCarryIdleTimeoutUs)) {
                carryX_ = 0.0;
                lastNonZeroXUs_ = 0;
            }
        } else {
            if ((rawDx > 0 && carryX_ < 0.0) || (rawDx < 0 && carryX_ > 0.0))
                carryX_ = 0.0;
            lastNonZeroXUs_ = nowUs;
        }
        if (rawDy == 0) {
            if (lastNonZeroYUs_ != 0 &&
                (nowUs < lastNonZeroYUs_ || (nowUs - lastNonZeroYUs_) >= kGhostCarryIdleTimeoutUs)) {
                carryY_ = 0.0;
                lastNonZeroYUs_ = 0;
            }
        } else {
            if ((rawDy > 0 && carryY_ < 0.0) || (rawDy < 0 && carryY_ > 0.0))
                carryY_ = 0.0;
            lastNonZeroYUs_ = nowUs;
        }

        // Zero physical movement -> strictly zero output (carry is preserved across brief gaps
        // without ever emitting motion when raw == 0).
        if (rawDx == 0 && rawDy == 0) {
            res.locked = true;
            res.currentYawGain = currentYawGain_;
            res.currentPitchGain = currentPitchGain_;
            return res;
        }

        const float effYawGain = currentYawGain_;
        const float effPitchGain = currentPitchGain_;

        constexpr double kMaxDeviceCounts = 32767.0;
        int outDx = 0;
        int outDy = 0;

        if (rawDx != 0) {
            const double scaledX = static_cast<double>(rawDx) * static_cast<double>(effYawGain);
            const double accX = std::clamp(scaledX + carryX_, -kMaxDeviceCounts, kMaxDeviceCounts);
            outDx = static_cast<int>(std::trunc(accX));
            // Enforce passive zero-sign-flip envelope on the integer output so fractional carry is conserved.
            if (rawDx > 0) outDx = std::clamp(outDx, 0, rawDx);
            else           outDx = std::clamp(outDx, rawDx, 0);
            const double nextCarryX = accX - static_cast<double>(outDx);
            carryX_ = (std::isfinite(nextCarryX) && std::fabs(nextCarryX) < 1.0) ? nextCarryX : 0.0;
        }

        if (rawDy != 0) {
            const double scaledY = static_cast<double>(rawDy) * static_cast<double>(effPitchGain);
            const double accY = std::clamp(scaledY + carryY_, -kMaxDeviceCounts, kMaxDeviceCounts);
            outDy = static_cast<int>(std::trunc(accY));
            if (rawDy > 0) outDy = std::clamp(outDy, 0, rawDy);
            else           outDy = std::clamp(outDy, rawDy, 0);
            const double nextCarryY = accY - static_cast<double>(outDy);
            carryY_ = (std::isfinite(nextCarryY) && std::fabs(nextCarryY) < 1.0) ? nextCarryY : 0.0;
        }

        if (outDx != 0 || outDy != 0) {
            const bool axisFlipped =
                (rawDx == 0 && outDx != 0) ||
                (rawDy == 0 && outDy != 0) ||
                (rawDx != 0 && outDx != 0 && ((rawDx > 0) != (outDx > 0))) ||
                (rawDy != 0 && outDy != 0 && ((rawDy > 0) != (outDy > 0))) ||
                (static_cast<int64_t>(outDx) * rawDx + static_cast<int64_t>(outDy) * rawDy) < 0;
            if (axisFlipped) {
                ++stats_.signFlipCount;
            } else if (hooks_.moveScaledPassthrough &&
                       hooks_.moveScaledPassthrough(outDx, outDy, generation_) == success) {
                res.emittedDx = outDx;
                res.emittedDy = outDy;
                stats_.totalEmittedDx += outDx;
                stats_.totalEmittedDy += outDy;
            }
        }

        res.locked = true;
        res.currentYawGain = effYawGain;
        res.currentPitchGain = effPitchGain;
        return res;
    }

    void Abort(GhostReleaseReason reason) noexcept {
        if (!locked_ && !axisMaskHeld_ && !motionStreamHeld_ && !hardwareScaleHeld_) {
            currentYawGain_ = 1.0f;
            currentPitchGain_ = 1.0f;
            carryX_ = 0.0;
            carryY_ = 0.0;
            lastNonZeroXUs_ = 0;
            lastNonZeroYUs_ = 0;
            lastAwayFactor_ = 0.0f;
            return;
        }
        // Best-effort flush any pending physical counts 100% passthrough before unlocking.
        if (activeTier_ == GhostHardwareTier::Passthrough1kHz &&
            generation_ != 0 &&
            hooks_.drainPhysicalMotion &&
            hooks_.moveScaledPassthrough &&
            reason != GhostReleaseReason::Disconnected &&
            reason != GhostReleaseReason::DeviceOrGenerationChanged) {
            int dx = 0;
            int dy = 0;
            if (hooks_.drainPhysicalMotion(dx, dy, generation_) && (dx != 0 || dy != 0)) {
                const int passDx = std::clamp(dx, -32767, 32767);
                const int passDy = std::clamp(dy, -32767, 32767);
                if (hooks_.moveScaledPassthrough(passDx, passDy, generation_) == success) {
                    stats_.totalRawDx += dx;
                    stats_.totalRawDy += dy;
                    stats_.totalEmittedDx += passDx;
                    stats_.totalEmittedDy += passDy;
                }
            }
        }
        ReleaseHardwareAndClear(reason);
    }

    void Reset() noexcept {
        Abort(GhostReleaseReason::ManualReset);
        lastInOuterUs_ = 0;
        lastStepUs_ = 0;
        speedFastEmaDeg_ = 0.0f;
        speedSlowEmaDeg_ = 0.0f;
    }

    void ResetStats() noexcept {
        stats_ = {};
    }

    bool Locked() const noexcept { return locked_; }
    bool AxisMaskHeld() const noexcept { return axisMaskHeld_; }
    bool MotionStreamHeld() const noexcept { return motionStreamHeld_; }
    bool HardwareScaleHeld() const noexcept { return hardwareScaleHeld_; }
    float CurrentYawGain() const noexcept { return currentYawGain_; }
    float CurrentPitchGain() const noexcept { return currentPitchGain_; }
    const GhostStats& Stats() const noexcept { return stats_; }

private:
    GhostStepResult AbortAndReturn(GhostReleaseReason reason, GhostHardwareTier tier) noexcept {
        GhostStepResult res{};
        res.tier = tier;
        const bool wasLocked = locked_ || axisMaskHeld_ || motionStreamHeld_ || hardwareScaleHeld_;
        Abort(reason);
        res.locked = false;
        res.releasedThisStep = wasLocked;
        res.currentYawGain = 1.0f;
        res.currentPitchGain = 1.0f;
        res.releaseReason = wasLocked ? reason : GhostReleaseReason::None;
        return res;
    }

    GhostStepResult FlushAndReleaseIfLocked(GhostReleaseReason reason,
                                            GhostHardwareTier tier,
                                            uint64_t activeGeneration) noexcept {
        GhostStepResult res{};
        res.tier = tier;
        if (!locked_ && !axisMaskHeld_ && !motionStreamHeld_ && !hardwareScaleHeld_) {
            currentYawGain_ = 1.0f;
            currentPitchGain_ = 1.0f;
            carryX_ = 0.0;
            carryY_ = 0.0;
            lastNonZeroXUs_ = 0;
            lastNonZeroYUs_ = 0;
            lastAwayFactor_ = 0.0f;
            return res;
        }
        if (activeTier_ == GhostHardwareTier::Passthrough1kHz &&
            generation_ != 0 && generation_ == activeGeneration &&
            hooks_.drainPhysicalMotion && hooks_.moveScaledPassthrough) {
            int dx = 0;
            int dy = 0;
            if (hooks_.drainPhysicalMotion(dx, dy, generation_) && (dx != 0 || dy != 0)) {
                res.rawDx = dx;
                res.rawDy = dy;
                stats_.totalRawDx += dx;
                stats_.totalRawDy += dy;
                const int passDx = std::clamp(dx, -32767, 32767);
                const int passDy = std::clamp(dy, -32767, 32767);
                if (hooks_.moveScaledPassthrough(passDx, passDy, generation_) == success) {
                    res.emittedDx = passDx;
                    res.emittedDy = passDy;
                    stats_.totalEmittedDx += passDx;
                    stats_.totalEmittedDy += passDy;
                }
            }
        }
        ReleaseHardwareAndClear(reason);
        res.locked = false;
        res.releasedThisStep = true;
        res.currentYawGain = 1.0f;
        res.currentPitchGain = 1.0f;
        res.releaseReason = reason;
        return res;
    }

    bool AcquireHardware(GhostHardwareTier tier, uint64_t generation) noexcept {
        if (generation == 0)
            return false;

        if (tier == GhostHardwareTier::HardwareAxisScale) {
            if (!hooks_.setHardwareAxisScale)
                return false;
            const int status = hooks_.setHardwareAxisScale(1.0f, 1.0f, 0.0f, 0.0f, 20, generation);
            if (status != success) {
                stats_.lastReleaseReason = GhostReleaseReason::AcquireFailed;
                return false;
            }
            activeTier_ = tier;
            generation_ = generation;
            hardwareScaleHeld_ = true;
            locked_ = true;
            ++stats_.lockAcquisitions;
            return true;
        }

        if (tier == GhostHardwareTier::Passthrough1kHz) {
            if (!hooks_.acquireAxisMask || !hooks_.releaseAxisMask ||
                !hooks_.setPhysicalMotionStream || !hooks_.drainPhysicalMotion ||
                !hooks_.moveScaledPassthrough) {
                return false;
            }
            // Start physical motion stream BEFORE acquiring axis mask so zero initial hand motion is lost.
            if (!hooks_.setPhysicalMotionStream(true, generation)) {
                stats_.lastReleaseReason = GhostReleaseReason::AcquireFailed;
                return false;
            }
            motionStreamHeld_ = true;
            if (!hooks_.acquireAxisMask(V2::Output::kMouseMaskAxesXY, generation)) {
                (void)hooks_.setPhysicalMotionStream(false, generation);
                motionStreamHeld_ = false;
                stats_.lastReleaseReason = GhostReleaseReason::AcquireFailed;
                return false;
            }
            axisMaskHeld_ = true;
            activeTier_ = tier;
            generation_ = generation;
            locked_ = true;
            ++stats_.lockAcquisitions;
            return true;
        }

        return false;
    }

    void ReleaseHardwareAndClear(GhostReleaseReason reason) noexcept {
        const uint64_t gen = generation_;
        if (axisMaskHeld_) {
            axisMaskHeld_ = false;
            if (hooks_.releaseAxisMask && gen != 0) {
                (void)hooks_.releaseAxisMask(gen);
            }
        }
        if (motionStreamHeld_) {
            motionStreamHeld_ = false;
            if (hooks_.setPhysicalMotionStream && gen != 0) {
                (void)hooks_.setPhysicalMotionStream(false, gen);
            }
        }
        if (hardwareScaleHeld_) {
            hardwareScaleHeld_ = false;
            if (hooks_.setHardwareAxisScale && gen != 0) {
                (void)hooks_.setHardwareAxisScale(1.0f, 1.0f, 0.0f, 0.0f, 0, gen);
            }
        }
        if (locked_) {
            ++stats_.lockReleases;
        }
        locked_ = false;
        activeTier_ = GhostHardwareTier::Unsupported;
        generation_ = 0;
        currentYawGain_ = 1.0f;
        currentPitchGain_ = 1.0f;
        carryX_ = 0.0;
        carryY_ = 0.0;
        lastNonZeroXUs_ = 0;
        lastNonZeroYUs_ = 0;
        lastAwayFactor_ = 0.0f;
        lastStepUs_ = 0;
        stats_.lastReleaseReason = reason;
    }

    GhostHooks hooks_{};
    GhostHardwareTier activeTier_ = GhostHardwareTier::Unsupported;
    bool locked_ = false;
    bool axisMaskHeld_ = false;
    bool motionStreamHeld_ = false;
    bool hardwareScaleHeld_ = false;
    uint64_t generation_ = 0;
    uint64_t lastStepUs_ = 0;
    uint64_t lastInOuterUs_ = 0;
    uint64_t lastNonZeroXUs_ = 0;
    uint64_t lastNonZeroYUs_ = 0;
    float currentYawGain_ = 1.0f;
    float currentPitchGain_ = 1.0f;
    float lastAwayFactor_ = 0.0f;
    double carryX_ = 0.0;
    double carryY_ = 0.0;
    float speedFastEmaDeg_ = 0.0f;
    float speedSlowEmaDeg_ = 0.0f;
    GhostStats stats_{};
};

} // namespace OW::Ghost
