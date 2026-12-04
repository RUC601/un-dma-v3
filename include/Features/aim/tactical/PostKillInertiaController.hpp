#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "Features/aim/tactical/TacticalPrng.hpp"
#include "Utils/Types.hpp"

namespace OW::Tactical {

struct PostKillInertiaConfig {
    bool enabled = true;
    float lagMinMs = 90.0f;      // Perception lag lower bound (ms)
    float lagMaxMs = 160.0f;     // Perception lag upper bound (ms)
    float decayTauMs = 55.0f;    // Exponential decay time constant (45-70ms)
    float minAngularRateRadPerSec = 0.015f;
    float maxAngularRateRadPerSec = 8.0f;
};

struct PostKillInertiaStep {
    bool active = false;
    bool yieldedToReverseIntent = false;
    Vector3 angularDeltaRad{};   // Incremental Euler delta (X=pitch, Y=yaw) for this tick
    float remainingMs = 0.0f;
    float decayFactor = 0.0f;
};

// Replaces robotic instant-freeze on target death/dropout with natural human perception lag
// (90-160ms) and smooth exponential angular velocity decay (tau = 45-70ms). Yields immediately
// on player reverse intent pull (zero fighting).
class PostKillInertiaController {
public:
    explicit PostKillInertiaController(uint64_t seed = 0x51A9F0E3C7B28461ULL) noexcept
        : prng_(seed) {}

    void Seed(uint64_t seed) noexcept { prng_.Seed(seed); }

    void Reset() noexcept {
        active_ = false;
        hasObservedVel_ = false;
        trackedAngularVelRadPerSec_ = {};
        dropoutVelRadPerSec_ = {};
        dropoutStartMs_ = 0;
        lastStepMs_ = 0;
        sampledLagMs_ = 0.0f;
        sampledTauMs_ = 55.0f;
    }

    // Call each tracking tick while a target is active to maintain an EMA of angular velocity.
    void ObserveActiveTrackingStep(const Vector3& appliedAngleDeltaRad, float dtSec) noexcept {
        active_ = false;
        if (!std::isfinite(dtSec) || dtSec <= 1e-4f || dtSec > 0.25f ||
            !std::isfinite(appliedAngleDeltaRad.X) || !std::isfinite(appliedAngleDeltaRad.Y)) {
            return;
        }
        const Vector3 instVel(appliedAngleDeltaRad.X / dtSec, appliedAngleDeltaRad.Y / dtSec, 0.0f);
        if (!hasObservedVel_) {
            trackedAngularVelRadPerSec_ = instVel;
            hasObservedVel_ = true;
        } else {
            constexpr float kAlpha = 0.35f;
            trackedAngularVelRadPerSec_.X =
                trackedAngularVelRadPerSec_.X * (1.0f - kAlpha) + instVel.X * kAlpha;
            trackedAngularVelRadPerSec_.Y =
                trackedAngularVelRadPerSec_.Y * (1.0f - kAlpha) + instVel.Y * kAlpha;
            trackedAngularVelRadPerSec_.Z = 0.0f;
        }
    }

    // Arms the post-kill inertia glide when the tracked target drops out / dies.
    bool BeginDropout(uint64_t nowMs, const PostKillInertiaConfig& cfg = {}) noexcept {
        if (!cfg.enabled || !hasObservedVel_) {
            active_ = false;
            return false;
        }
        const float rate = std::hypot(trackedAngularVelRadPerSec_.X, trackedAngularVelRadPerSec_.Y);
        if (!std::isfinite(rate) || rate < cfg.minAngularRateRadPerSec) {
            active_ = false;
            return false;
        }
        const float clampedScale = rate > cfg.maxAngularRateRadPerSec
            ? (cfg.maxAngularRateRadPerSec / rate) : 1.0f;
        dropoutVelRadPerSec_ = Vector3(
            trackedAngularVelRadPerSec_.X * clampedScale,
            trackedAngularVelRadPerSec_.Y * clampedScale,
            0.0f);
        const float lo = (std::min)(cfg.lagMinMs, cfg.lagMaxMs);
        const float hi = (std::max)(cfg.lagMinMs, cfg.lagMaxMs);
        sampledLagMs_ = prng_.NextUniform(lo, hi);
        const float tauBase = std::clamp(cfg.decayTauMs, 10.0f, 250.0f);
        const float tauJitter = (std::min)(8.0f, tauBase * 0.14f);
        sampledTauMs_ = std::clamp(prng_.NextUniform(tauBase - tauJitter, tauBase + tauJitter), 10.0f, 250.0f);
        dropoutStartMs_ = nowMs;
        lastStepMs_ = nowMs;
        active_ = true;
        return true;
    }

    // Advances inertia glide for one tick; yields immediately when reverseIntentBroken == true.
    PostKillInertiaStep Step(uint64_t nowMs,
                             float dtSec,
                             bool reverseIntentBroken) noexcept {
        PostKillInertiaStep out{};
        if (!active_) {
            return out;
        }
        if (reverseIntentBroken) {
            active_ = false;
            out.yieldedToReverseIntent = true;
            return out;
        }
        if (nowMs < dropoutStartMs_) {
            active_ = false;
            return out;
        }

        const float elapsedMs = static_cast<float>(nowMs - dropoutStartMs_);
        if (elapsedMs >= sampledLagMs_) {
            active_ = false;
            return out;
        }

        const float safeDt = (std::isfinite(dtSec) && dtSec > 0.0f)
            ? std::clamp(dtSec, 0.0005f, 0.050f)
            : (nowMs > lastStepMs_
                ? std::clamp(static_cast<float>(nowMs - lastStepMs_) / 1000.0f, 0.0005f, 0.050f)
                : 0.0033f);
        lastStepMs_ = nowMs;

        const float decay = std::exp(-elapsedMs / sampledTauMs_);
        out.active = true;
        out.decayFactor = decay;
        out.remainingMs = (std::max)(0.0f, sampledLagMs_ - elapsedMs);
        out.angularDeltaRad = Vector3(
            dropoutVelRadPerSec_.X * decay * safeDt,
            dropoutVelRadPerSec_.Y * decay * safeDt,
            0.0f);
        return out;
    }

    bool Active() const noexcept { return active_; }
    float SampledLagMs() const noexcept { return sampledLagMs_; }
    float SampledTauMs() const noexcept { return sampledTauMs_; }

private:
    FastPrng prng_{};
    bool active_ = false;
    bool hasObservedVel_ = false;
    Vector3 trackedAngularVelRadPerSec_{};
    Vector3 dropoutVelRadPerSec_{};
    uint64_t dropoutStartMs_ = 0;
    uint64_t lastStepMs_ = 0;
    float sampledLagMs_ = 0.0f;
    float sampledTauMs_ = 55.0f;
};

}  // namespace OW::Tactical
