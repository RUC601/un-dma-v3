#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "Features/aim/tactical/TacticalPrng.hpp"
#include "Utils/Types.hpp"

namespace OW::Tactical {

struct TargetMicroOffsetConfig {
    bool enabled = true;
    float sigmaFractionOfHitWindow = 0.14f;  // Gaussian sigma as fraction of effectiveHitWindow
    float maxFractionOfHitWindow = 0.30f;    // Strictly inside capsule safetyWeight core
    float hardCapMeters = 0.035f;            // Never exceed 3.5cm from bone center
};

// Low-frequency Gaussian micro-offset strictly inside the capsule safetyWeight zone.
// Sampled ONCE per (entityKey, actorGeneration, boneId) lock so aiming stays rock-steady
// within a lock and never exhibits frame-to-frame artificial jitter.
class TargetPointMicroOffset {
public:
    explicit TargetPointMicroOffset(uint64_t seed = 0x2F4E6D8C0A1B3C5DULL) noexcept
        : prng_(seed) {}

    void Seed(uint64_t seed) noexcept { prng_.Seed(seed); }

    void Reset() noexcept {
        hasLock_ = false;
        entityKey_ = 0;
        actorGeneration_ = 0;
        boneId_ = -1;
        localRightMeters_ = 0.0f;
        localUpMeters_ = 0.0f;
    }

    Vector3 Apply(uint64_t entityKey,
                  uint64_t actorGeneration,
                  int boneId,
                  const Vector3& cameraPos,
                  const Vector3& baseAimPoint,
                  float effectiveHitWindowMeters,
                  bool usedMultipointEdge,
                  const TargetMicroOffsetConfig& cfg = {}) noexcept {
        if (!cfg.enabled || entityKey == 0 || usedMultipointEdge ||
            !std::isfinite(effectiveHitWindowMeters) || effectiveHitWindowMeters <= 0.02f) {
            return baseAimPoint;
        }

        if (!hasLock_ ||
            entityKey_ != entityKey ||
            actorGeneration_ != actorGeneration ||
            boneId_ != boneId) {
            hasLock_ = true;
            entityKey_ = entityKey;
            actorGeneration_ = actorGeneration;
            boneId_ = boneId;

            const float safeHardCap = std::isfinite(cfg.hardCapMeters)
                ? (std::max)(0.0f, cfg.hardCapMeters) : 0.035f;
            const float safeMaxFrac = std::isfinite(cfg.maxFractionOfHitWindow)
                ? std::clamp(cfg.maxFractionOfHitWindow, 0.05f, 0.45f) : 0.30f;
            const float safeSigmaFrac = std::isfinite(cfg.sigmaFractionOfHitWindow)
                ? std::clamp(cfg.sigmaFractionOfHitWindow, 0.02f, 0.30f) : 0.14f;
            const float maxR = (std::min)(
                safeHardCap,
                effectiveHitWindowMeters * safeMaxFrac);
            const float sigma = effectiveHitWindowMeters * safeSigmaFrac;

            float dx = prng_.NextTruncatedGaussian(0.0f, sigma, -maxR, maxR);
            float dy = prng_.NextTruncatedGaussian(0.0f, sigma * 0.85f, -maxR, maxR);
            const float r = std::hypot(dx, dy);
            if (r > maxR && r > 1e-6f) {
                dx *= (maxR / r);
                dy *= (maxR / r);
            }
            localRightMeters_ = dx;
            localUpMeters_ = dy;
        }

        // Project fixed (localRight, localUp) onto the camera-facing silhouette plane.
        const float vx = baseAimPoint.X - cameraPos.X;
        const float vz = baseAimPoint.Z - cameraPos.Z;
        const float horiz = std::hypot(vx, vz);
        if (!std::isfinite(horiz) || horiz <= 1e-4f) {
            return baseAimPoint;
        }
        const Vector3 rightDir(vz / horiz, 0.0f, -vx / horiz);
        const Vector3 upDir(0.0f, 1.0f, 0.0f);
        return baseAimPoint + rightDir * localRightMeters_ + upDir * localUpMeters_;
    }

    float LockedRightMeters() const noexcept { return localRightMeters_; }
    float LockedUpMeters() const noexcept { return localUpMeters_; }

private:
    FastPrng prng_{};
    bool hasLock_ = false;
    uint64_t entityKey_ = 0;
    uint64_t actorGeneration_ = 0;
    int boneId_ = -1;
    float localRightMeters_ = 0.0f;
    float localUpMeters_ = 0.0f;
};

}  // namespace OW::Tactical
