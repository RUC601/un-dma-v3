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
    // Automatically widens [minMs, maxMs] whenever the user moves a mean outside the
    // default envelope so customized slider values never collapse into a constant clamp.
    static PreAim::ReactionDelayConfig ToPreAimConfig(const RandomizedReactionConfig& cfg) noexcept {
        PreAim::ReactionDelayConfig out{};
        out.enabled = true;
        out.randomizeWindow = cfg.enabled;

        auto resolvedBounds = [](float mean, float sigma, float defMin, float defMax, float floorMin) noexcept {
            constexpr float kMaxReasonableMs = 10000.0f;
            const float safeDefMin = std::isfinite(defMin)
                ? std::clamp(defMin, floorMin, kMaxReasonableMs - 1.0f) : floorMin;
            const float safeDefMax = std::isfinite(defMax)
                ? std::clamp(defMax, safeDefMin + 1.0f, kMaxReasonableMs) : (safeDefMin + 1.0f);
            const float safeMean = std::isfinite(mean)
                ? std::clamp(mean, floorMin, kMaxReasonableMs) : (0.5f * (safeDefMin + safeDefMax));
            const float safeSigma = std::isfinite(sigma)
                ? std::clamp(sigma, 0.0f, kMaxReasonableMs * 0.25f) : 0.0f;
            const float lo = (safeMean < safeDefMin + safeSigma * 0.5f)
                ? (std::max)(floorMin, safeMean - safeSigma * 2.0f)
                : safeDefMin;
            const float hi = (safeMean > safeDefMax - safeSigma * 0.5f)
                ? (std::min)(kMaxReasonableMs, (std::max)(lo + 1.0f, safeMean + safeSigma * 3.0f))
                : (std::max)(lo + 1.0f, safeDefMax);
            return std::pair<float, float>{ lo, hi };
        };

        const auto [stdMin, stdMax] = resolvedBounds(
            cfg.standardMeanMs, cfg.standardSigmaMs, cfg.standardMinMs, cfg.standardMaxMs, 20.0f);
        const auto [hiMin, hiMax] = resolvedBounds(
            cfg.highMobilityMeanMs, cfg.highMobilitySigmaMs, cfg.highMobilityMinMs, cfg.highMobilityMaxMs, 30.0f);
        const auto [prepMin, prepMax] = resolvedBounds(
            cfg.preparedHoldMeanMs, cfg.preparedHoldSigmaMs, cfg.preparedHoldMinMs, cfg.preparedHoldMaxMs, 10.0f);

        auto sanitizeBounded = [](float v, float fallback) noexcept {
            return std::isfinite(v) ? std::clamp(v, 0.0f, 10000.0f) : fallback;
        };
        out.standardWindowMs = sanitizeBounded(cfg.standardMeanMs, 0.5f * (stdMin + stdMax));
        out.standardSigmaMs = sanitizeBounded(cfg.standardSigmaMs, 0.0f);
        out.standardMinMs = stdMin;
        out.standardMaxMs = stdMax;
        out.highMobilityWindowMs = sanitizeBounded(cfg.highMobilityMeanMs, 0.5f * (hiMin + hiMax));
        out.highMobilitySigmaMs = sanitizeBounded(cfg.highMobilitySigmaMs, 0.0f);
        out.highMobilityMinMs = hiMin;
        out.highMobilityMaxMs = hiMax;
        out.preparedHoldMeanMs = sanitizeBounded(cfg.preparedHoldMeanMs, 0.5f * (prepMin + prepMax));
        out.preparedHoldSigmaMs = sanitizeBounded(cfg.preparedHoldSigmaMs, 0.0f);
        out.preparedHoldMinMs = prepMin;
        out.preparedHoldMaxMs = prepMax;
        return out;
    }

private:
    FastPrng prng_{};
};

}  // namespace OW::Tactical
