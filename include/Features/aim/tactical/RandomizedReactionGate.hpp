#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "Features/aim/tactical/TacticalPrng.hpp"
#include "Game/PreAimState.hpp"
#include "Utils/Types.hpp"

namespace OW::Tactical {

struct RandomizedReactionConfig {
    bool enabled = true;
    float standardMeanMs = 155.0f;
    float standardSigmaMs = 28.0f;
    float standardMinMs = 105.0f;
    float standardMaxMs = 240.0f;

    float highMobilityMeanMs = 210.0f;
    float highMobilitySigmaMs = 35.0f;
    float highMobilityMinMs = 150.0f;
    float highMobilityMaxMs = 310.0f;

    float preparedHoldMeanMs = 50.0f;
    float preparedHoldSigmaMs = 9.0f;
    float preparedHoldMinMs = 35.0f;
    float preparedHoldMaxMs = 70.0f;
};

// Continuous log-normal human reaction time sampler with prepared-hold left shift
// (~35-70ms) when an occluded enemy emerges from PreAimPhase::Parked along the
// expected corner peek direction.
class RandomizedReactionGate {
public:
    explicit RandomizedReactionGate(uint64_t seed = 0x73D2A19E4B8C6F11ULL) noexcept
        : prng_(seed) {}

    void Seed(uint64_t seed) noexcept { prng_.Seed(seed); }

    float SampleStandardMs(const RandomizedReactionConfig& cfg = {}) noexcept {
        return prng_.NextClampedLogNormal(
            cfg.standardMeanMs, cfg.standardSigmaMs,
            cfg.standardMinMs, cfg.standardMaxMs);
    }

    float SampleHighMobilityMs(const RandomizedReactionConfig& cfg = {}) noexcept {
        return prng_.NextClampedLogNormal(
            cfg.highMobilityMeanMs, cfg.highMobilitySigmaMs,
            cfg.highMobilityMinMs, cfg.highMobilityMaxMs);
    }

    float SamplePreparedHoldMs(const RandomizedReactionConfig& cfg = {}) noexcept {
        return prng_.NextTruncatedGaussian(
            cfg.preparedHoldMeanMs, cfg.preparedHoldSigmaMs,
            cfg.preparedHoldMinMs, cfg.preparedHoldMaxMs);
    }

    // Determines whether an emergence from PreAimPhase::Parked matches the expected
    // peek direction so the reaction distribution left-shifts into the prepared-hold window.
    static bool IsAlignedWithPeekDirection(const Vector3& targetVelocity,
                                           const Vector3& expectedPeekDir) noexcept {
        const float dirHoriz = std::hypot(expectedPeekDir.X, expectedPeekDir.Z);
        if (!std::isfinite(dirHoriz) || dirHoriz <= 0.1f) {
            return true;  // Corner parked without directional ambiguity -> prepared
        }
        const float velHoriz = std::hypot(targetVelocity.X, targetVelocity.Z);
        if (!std::isfinite(velHoriz) || velHoriz < 0.35f) {
            return true;  // Slow step-out at expected edge -> prepared
        }
        const float cosAlign =
            (targetVelocity.X * expectedPeekDir.X + targetVelocity.Z * expectedPeekDir.Z) /
            (velHoriz * dirHoriz);
        return std::isfinite(cosAlign) && cosAlign >= 0.30f;
    }

    float SampleWindowMs(uint64_t heroId,
                         float verticalVelocityMps,
                         bool emergedFromParkedPreAim,
                         const Vector3& targetVelocity,
                         const Vector3& expectedPeekDir,
                         const RandomizedReactionConfig& cfg = {}) noexcept {
        if (emergedFromParkedPreAim &&
            IsAlignedWithPeekDirection(targetVelocity, expectedPeekDir)) {
            return SamplePreparedHoldMs(cfg);
        }
        if (PreAim::IsHighMobilityPeek(heroId, verticalVelocityMps)) {
            return SampleHighMobilityMs(cfg);
        }
        return SampleStandardMs(cfg);
    }

    // Builds a PreAim::ReactionDelayConfig synchronized with tactical settings.
    static PreAim::ReactionDelayConfig ToPreAimConfig(const RandomizedReactionConfig& cfg) noexcept {
        PreAim::ReactionDelayConfig out{};
        out.enabled = true;
        out.randomizeWindow = cfg.enabled;
        out.standardWindowMs = cfg.standardMeanMs;
        out.standardSigmaMs = cfg.standardSigmaMs;
        out.standardMinMs = cfg.standardMinMs;
        out.standardMaxMs = cfg.standardMaxMs;
        out.highMobilityWindowMs = cfg.highMobilityMeanMs;
        out.highMobilitySigmaMs = cfg.highMobilitySigmaMs;
        out.highMobilityMinMs = cfg.highMobilityMinMs;
        out.highMobilityMaxMs = cfg.highMobilityMaxMs;
        out.preparedHoldMeanMs = cfg.preparedHoldMeanMs;
        out.preparedHoldSigmaMs = cfg.preparedHoldSigmaMs;
        out.preparedHoldMinMs = cfg.preparedHoldMinMs;
        out.preparedHoldMaxMs = cfg.preparedHoldMaxMs;
        return out;
    }

private:
    FastPrng prng_{};
};

}  // namespace OW::Tactical
