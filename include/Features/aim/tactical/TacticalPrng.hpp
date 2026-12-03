#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace OW::Tactical {

// Deterministic, zero-allocation fast PRNG (SplitMix64) for tactical randomization and
// repeatable offline unit testing.
class FastPrng {
public:
    explicit constexpr FastPrng(uint64_t seed = 0x9E3779B97F4A7C15ULL) noexcept
        : state_(seed != 0 ? seed : 0x9E3779B97F4A7C15ULL) {}

    void Seed(uint64_t seed) noexcept {
        state_ = seed != 0 ? seed : 0x9E3779B97F4A7C15ULL;
        hasSpareGaussian_ = false;
        spareGaussian_ = 0.0f;
    }

    uint64_t NextU64() noexcept {
        uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }

    // Uniform float in (0, 1).
    float NextUnitFloat() noexcept {
        constexpr double kInv53 = 1.0 / 9007199254740992.0;  // 2^53
        const uint64_t bits = NextU64() >> 11;
        const double u = (static_cast<double>(bits) + 0.5) * kInv53;
        return static_cast<float>(std::clamp(u, 1e-6, 1.0 - 1e-6));
    }

    float NextUniform(float minVal, float maxVal) noexcept {
        if (maxVal <= minVal) return minVal;
        return minVal + (maxVal - minVal) * NextUnitFloat();
    }

    // Standard normal N(0, 1) via Box-Muller transform.
    float NextGaussian() noexcept {
        if (hasSpareGaussian_) {
            hasSpareGaussian_ = false;
            return spareGaussian_;
        }
        const float u1 = NextUnitFloat();
        const float u2 = NextUnitFloat();
        constexpr float kTwoPi = 6.28318530717958647692f;
        const float r = std::sqrt(-2.0f * std::log(u1));
        const float theta = kTwoPi * u2;
        spareGaussian_ = r * std::sin(theta);
        hasSpareGaussian_ = true;
        return r * std::cos(theta);
    }

    // Truncated Gaussian clamped to [minVal, maxVal].
    float NextTruncatedGaussian(float mean, float sigma, float minVal, float maxVal) noexcept {
        if (maxVal <= minVal) return minVal;
        if (!std::isfinite(sigma) || sigma <= 0.0f) {
            return std::clamp(mean, minVal, maxVal);
        }
        for (int attempt = 0; attempt < 8; ++attempt) {
            const float sample = mean + sigma * NextGaussian();
            if (sample >= minVal && sample <= maxVal) {
                return sample;
            }
        }
        return std::clamp(mean + sigma * NextGaussian(), minVal, maxVal);
    }

    // Log-normal sample parameterized by target arithmetic mean and std dev, clamped to [minVal, maxVal].
    float NextClampedLogNormal(float targetMean, float targetSigma, float minVal, float maxVal) noexcept {
        if (maxVal <= minVal) return minVal;
        if (!std::isfinite(targetMean) || targetMean <= 1e-4f ||
            !std::isfinite(targetSigma) || targetSigma <= 1e-4f) {
            return std::clamp(targetMean, minVal, maxVal);
        }
        const double m = static_cast<double>(targetMean);
        const double s = static_cast<double>(targetSigma);
        const double varianceRatio = (s * s) / (m * m);
        const double sigmaSq = std::log(1.0 + varianceRatio);
        const double sigmaLn = std::sqrt(sigmaSq);
        const double muLn = std::log(m) - 0.5 * sigmaSq;
        for (int attempt = 0; attempt < 8; ++attempt) {
            const double val = std::exp(muLn + sigmaLn * static_cast<double>(NextGaussian()));
            if (std::isfinite(val) && val >= minVal && val <= maxVal) {
                return static_cast<float>(val);
            }
        }
        const double fallback = std::exp(muLn + sigmaLn * static_cast<double>(NextGaussian()));
        return std::clamp(static_cast<float>(fallback), minVal, maxVal);
    }

private:
    uint64_t state_ = 0x9E3779B97F4A7C15ULL;
    bool hasSpareGaussian_ = false;
    float spareGaussian_ = 0.0f;
};

}  // namespace OW::Tactical
