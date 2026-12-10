#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>
#include "Game/BehaviorPreset.hpp"
#include "Game/RuntimeState.hpp"
#include "Game/CalibrationPolicy.hpp"
#include "output/OutputRuntime.hpp"
#include "Utils/Config.hpp"
#include "Utils/ProcessConnection.hpp"

// Each Behavior session owns its own quantization / Q16 residual state; math conversion does not touch hardware.
namespace OW {
    enum class MouseMoveConversionModel : std::uint8_t {
        AngleRadians = 0,
        PurePixels = 1,
        EdSinePitch = 2,
        AngleThenPixels = 3
    };

    inline constexpr MouseMoveConversionModel MouseMoveConversionModelFromCountKind(
        Remake::CountConversionKind kind) noexcept {
        switch (kind) {
        case Remake::CountConversionKind::EdSinePitch:     return MouseMoveConversionModel::EdSinePitch;
        case Remake::CountConversionKind::PurePixels:      return MouseMoveConversionModel::PurePixels;
        case Remake::CountConversionKind::AngleThenPixels: return MouseMoveConversionModel::AngleThenPixels;
        case Remake::CountConversionKind::UnAngle:
        default:                                           return MouseMoveConversionModel::AngleRadians;
        }
    }

    // Computes cot(verticalFov / 2) from a DirectX row-vector View*Proj matrix.
    // Because View upper-3x3 is orthonormal, |col2| / |col4| == |proj.m22 / proj.m34| == cot(vfov / 2),
    // invariant to camera orientation and uniform matrix scaling.
    // Returns 0.0f if the matrix is identity/invalid/degenerate.
    inline float ExtractMatrixCotHalfVerticalFov(const Matrix& viewProj) noexcept {
        const double colY = std::sqrt(
            static_cast<double>(viewProj.m12) * static_cast<double>(viewProj.m12) +
            static_cast<double>(viewProj.m22) * static_cast<double>(viewProj.m22) +
            static_cast<double>(viewProj.m32) * static_cast<double>(viewProj.m32));
        const double colW = std::sqrt(
            static_cast<double>(viewProj.m14) * static_cast<double>(viewProj.m14) +
            static_cast<double>(viewProj.m24) * static_cast<double>(viewProj.m24) +
            static_cast<double>(viewProj.m34) * static_cast<double>(viewProj.m34));
        if (!std::isfinite(colY) || !std::isfinite(colW) || colW <= 1e-4 || colY <= 1e-4) {
            return 0.0f;
        }
        const double ratio = colY / colW;
        return std::isfinite(ratio) ? static_cast<float>(ratio) : 0.0f;
    }

    // Resolves the counts-per-radian multiplier when a scoped-zoom hero
    // (Widowmaker, Ana, Ashe, Freja) is actively zoomed in.
    // Hipfire 103 deg HFOV (16:9) has cot(vfov/2) ~= 1.414; 80 deg minimum HFOV ~= 2.119.
    // Scoped ADS has cot(vfov/2) ~= 2.74 (Ashe/Freja) to ~3.74 (Widowmaker/Ana).
    // Returns 1.0f whenever autoScopedZoomCompensation is disabled, the hero is not scoped,
    // or the live camera is unzoomed / unavailable.
    inline float ResolveScopedZoomCountsMultiplier(
        const Config::OutputConversionSnapshot& conversion,
        std::uint64_t localHeroId,
        const Matrix& viewProj) noexcept {
        if (!conversion.autoScopedZoomCompensation) {
            return 1.0f;
        }
        if (!Config::HeroUsesScopedWeaponActionSplit(localHeroId)) {
            return 1.0f;
        }
        const float cotHalfVFov = ExtractMatrixCotHalfVerticalFov(viewProj);
        constexpr float kScopedCotHalfVFovThreshold = 2.25f;
        if (cotHalfVFov < kScopedCotHalfVFovThreshold) {
            return 1.0f;
        }
        if (!std::isfinite(conversion.scopedCountsMultiplier) ||
            conversion.scopedCountsMultiplier <= 0.0f) {
            return 1.0f;
        }
        return std::clamp(conversion.scopedCountsMultiplier, 1.0f, 10.0f);
    }

    inline void ResolveEffectiveOutputCountsPerRadian(
        const Config::OutputConversionSnapshot& conversion,
        std::uint64_t localHeroId,
        const Matrix& viewProj,
        float& outYawCountsPerRad,
        float& outPitchCountsPerRad,
        float* outScopedMultiplier = nullptr) noexcept {
        const float baseYaw =
            (std::isfinite(conversion.yawCountsPerRadian) && conversion.yawCountsPerRadian > 0.0f)
                ? conversion.yawCountsPerRadian
                : conversion.baseYaw;
        const float basePitch =
            (std::isfinite(conversion.pitchCountsPerRadian) && conversion.pitchCountsPerRadian > 0.0f)
                ? conversion.pitchCountsPerRadian
                : baseYaw;
        const float scopedMult = ResolveScopedZoomCountsMultiplier(conversion, localHeroId, viewProj);
        if (outScopedMultiplier) {
            *outScopedMultiplier = scopedMult;
        }
        outYawCountsPerRad = baseYaw * scopedMult;
        outPitchCountsPerRad = basePitch * scopedMult;
    }

    // UN radian conversion:
    // deltaPitchRad > 0 moves downward (+Y); deltaYawRad > 0 turns left so horizontal count is negated.
    inline bool ConvertUnAngleToCounts(
        float deltaPitchRad,
        float deltaYawRad,
        float yawCountsPerRad,
        float pitchCountsPerRad,
        float pitchScale,
        Vector2& counts) noexcept {
        if (!std::isfinite(deltaPitchRad) || !std::isfinite(deltaYawRad) ||
            !std::isfinite(yawCountsPerRad) || !std::isfinite(pitchCountsPerRad) ||
            !std::isfinite(pitchScale) ||
            yawCountsPerRad <= 0.0f || pitchCountsPerRad <= 0.0f) {
            counts = {};
            return false;
        }
        const float clampedPitchScale = std::clamp(pitchScale, 0.1f, 3.0f);
        counts = {
            -deltaYawRad * yawCountsPerRad,
            deltaPitchRad * pitchCountsPerRad * clampedPitchScale
        };
        if (!std::isfinite(counts.X) || !std::isfinite(counts.Y)) {
            counts = {};
            return false;
        }
        return true;
    }

    // ED conversion (absorbed from v3/algorithm-lab):
    // Horizontal matches UN radians; vertical uses sin(endPitch) - sin(startPitch)
    // clamped inside [-pi/2, +pi/2], multiplied by pitchCountsPerDirection and pitchScale.
    inline bool ConvertEdSinePitchToCounts(
        float currentPitchRad,
        float deltaPitchRad,
        float deltaYawRad,
        float yawCountsPerRad,
        float pitchCountsPerDirection,
        float pitchScale,
        Vector2& counts) noexcept {
        if (!std::isfinite(currentPitchRad) || !std::isfinite(deltaPitchRad) ||
            !std::isfinite(deltaYawRad) || !std::isfinite(yawCountsPerRad) ||
            !std::isfinite(pitchCountsPerDirection) || !std::isfinite(pitchScale) ||
            yawCountsPerRad <= 0.0f || pitchCountsPerDirection <= 0.0f) {
            counts = {};
            return false;
        }
        constexpr double kHalfPi = 1.57079632679489661923;
        const double startPitch = std::clamp(static_cast<double>(currentPitchRad), -kHalfPi, kHalfPi);
        const double endPitch = std::clamp(startPitch + static_cast<double>(deltaPitchRad), -kHalfPi, kHalfPi);
        const double sinDelta = std::sin(endPitch) - std::sin(startPitch);
        const double clampedPitchScale = static_cast<double>(std::clamp(pitchScale, 0.1f, 3.0f));
        counts = {
            static_cast<float>(-static_cast<double>(deltaYawRad) * static_cast<double>(yawCountsPerRad)),
            static_cast<float>(sinDelta * static_cast<double>(pitchCountsPerDirection) * clampedPitchScale)
        };
        if (!std::isfinite(counts.X) || !std::isfinite(counts.Y)) {
            counts = {};
            return false;
        }
        return true;
    }

    // Screen error uses target-minus-crosshair coordinates. Positive X is to
    // the right and positive Y is downward. The returned values already use
    // the device correction sign used by SendMouseMove.
    inline bool ConvertPurePixelErrorToCounts(
        const Vector2& screenErrorPixels,
        const Vector2& countsPerPixel,
        float effectiveSensitivity,
        Vector2& counts) noexcept {
        if (!std::isfinite(screenErrorPixels.X) ||
            !std::isfinite(screenErrorPixels.Y) ||
            !std::isfinite(countsPerPixel.X) ||
            !std::isfinite(countsPerPixel.Y) ||
            !std::isfinite(effectiveSensitivity) ||
            countsPerPixel.X <= 0.0f || countsPerPixel.Y <= 0.0f ||
            effectiveSensitivity <= 0.0f) {
            counts = {};
            return false;
        }
        const float scale = 5.0f / effectiveSensitivity;
        counts = {
            -screenErrorPixels.X * countsPerPixel.X * scale,
            -screenErrorPixels.Y * countsPerPixel.Y * scale
        };
        if (!std::isfinite(counts.X) || !std::isfinite(counts.Y)) {
            counts = {};
            return false;
        }
        return true;
    }

    // Two-stage AngleThenPixels conversion:
    // Uses UN angle conversion for large pulls (> transitionWindowDeg) and switches
    // to PurePixels inside the fine near window (falling back cleanly to UN angle if pixel inputs are invalid).
    inline bool ConvertAngleThenPixelsToCounts(
        float errorAngleDeg,
        float transitionWindowDeg,
        float deltaPitchRad,
        float deltaYawRad,
        float yawCountsPerRad,
        float pitchCountsPerRad,
        float pitchScale,
        const Vector2& screenErrorPixels,
        const Vector2& pureCountsPerPixel,
        float effectiveSensitivity,
        Vector2& counts,
        bool* outUsedPixels = nullptr) noexcept {
        if (outUsedPixels)
            *outUsedPixels = false;
        const float windowDeg = std::isfinite(transitionWindowDeg)
            ? std::clamp(transitionWindowDeg, 0.25f, 30.0f)
            : 2.5f;
        const bool insideFineWindow = std::isfinite(errorAngleDeg) && errorAngleDeg <= windowDeg;
        if (insideFineWindow) {
            Vector2 pixelCounts{};
            if (ConvertPurePixelErrorToCounts(
                    screenErrorPixels, pureCountsPerPixel, effectiveSensitivity, pixelCounts)) {
                const float clampedPitchScale = std::clamp(
                    std::isfinite(pitchScale) ? pitchScale : 1.0f, 0.1f, 3.0f);
                counts = { pixelCounts.X, pixelCounts.Y * clampedPitchScale };
                if (std::isfinite(counts.X) && std::isfinite(counts.Y)) {
                    if (outUsedPixels)
                        *outUsedPixels = true;
                    return true;
                }
            }
        }
        return ConvertUnAngleToCounts(
            deltaPitchRad, deltaYawRad, yawCountsPerRad, pitchCountsPerRad, pitchScale, counts);
    }

    // Fixed-point Q16 lossless residual convergence quantizer with instant opposite-sign
    // residual reset and near-window monotonic convergence anti-oscillation guard.
    struct Q16ConvergenceState {
        std::int64_t residualQ16X = 0; // Strictly in (-65536, 65536)
        std::int64_t residualQ16Y = 0; // Strictly in (-65536, 65536)
        std::int8_t lastSignX = 0;
        std::int8_t lastSignY = 0;
        std::uint64_t sessionGeneration = 0;
        std::uint64_t connectionEpoch = 0;
        std::uint64_t targetKey = 0;
        int lastForcedAxis = -1;
        bool initialized = false;
    };

    struct MouseMoveQuantizationState {
        float residualX = 0.0f;
        float residualY = 0.0f;
        Q16ConvergenceState q16{};
        std::uint64_t sessionGeneration = 0;
        std::uint64_t connectionEpoch = 0;
        std::uint64_t targetKey = 0;
        int lastForcedAxis = -1;
        bool initialized = false;
    };

    struct MouseMoveQuantizationOptions {
        MouseMoveQuantizationState* state = nullptr;
        Vector3 fallbackDirectionDelta{};
        MouseMoveConversionModel conversionModel = MouseMoveConversionModel::AngleRadians;
        Vector2 screenErrorPixels{};
        Vector2 pureCountsPerPixel{};
        float currentPitchRad = 0.0f;
        float errorAngleDeg = std::numeric_limits<float>::quiet_NaN();
        float angleThenPixelsWindowDeg = 2.5f;
        // Optional full remaining target error in device counts for near-window monotonic guard.
        float remainingErrorCountsX = std::numeric_limits<float>::quiet_NaN();
        float remainingErrorCountsY = std::numeric_limits<float>::quiet_NaN();
        float nearWindowCounts = 4.0f;
        float pitchScaleOverride = -1.0f; // When > 0, overrides View_aimbotPitchScale() (e.g. 1.0 for post-pitchScale tail deltas).
        bool useQ16Convergence = true;
        bool forceNonZero = false;
    };

    // Integer relative device counts; residuals are fractional counts.
    struct MouseMoveQuantizationResult {
        int countX = 0;
        int countY = 0;
        int status = 0;
        bool forcedMinimumStep = false;
        bool nearWindowClamped = false;
        bool dispatched = false;
    };

    class Q16ConvergenceQuantizer {
    public:
        static constexpr std::int64_t kQ16Scale = 65536LL; // 2^16
        static constexpr double kMaxDeviceCountsPerTick = 32767.0;
        static constexpr float kDirectionEpsilon = 1e-7f;

        static inline void Reset(Q16ConvergenceState& state) noexcept {
            state = Q16ConvergenceState{};
        }

        static inline bool Prepare(
            Q16ConvergenceState& state,
            std::uint64_t sessionGeneration,
            std::uint64_t connectionEpoch,
            std::uint64_t targetKey) noexcept {
            const bool changed =
                !state.initialized ||
                state.sessionGeneration != sessionGeneration ||
                state.connectionEpoch != connectionEpoch ||
                state.targetKey != targetKey;
            if (!changed)
                return false;
            Reset(state);
            state.sessionGeneration = sessionGeneration;
            state.connectionEpoch = connectionEpoch;
            state.targetKey = targetKey;
            state.initialized = true;
            return true;
        }

        static inline MouseMoveQuantizationResult Quantize(
            float scaledX,
            float scaledY,
            float fallbackScaledX,
            float fallbackScaledY,
            Q16ConvergenceState& state,
            bool forceNonZero = false,
            float remainingErrorCountsX = std::numeric_limits<float>::quiet_NaN(),
            float remainingErrorCountsY = std::numeric_limits<float>::quiet_NaN(),
            float nearWindowCounts = 4.0f) noexcept {
            MouseMoveQuantizationResult result{};
            if (!std::isfinite(scaledX)) scaledX = 0.0f;
            if (!std::isfinite(scaledY)) scaledY = 0.0f;
            if (!std::isfinite(fallbackScaledX)) fallbackScaledX = 0.0f;
            if (!std::isfinite(fallbackScaledY)) fallbackScaledY = 0.0f;
            if (state.residualQ16X <= -kQ16Scale || state.residualQ16X >= kQ16Scale)
                state.residualQ16X = 0;
            if (state.residualQ16Y <= -kQ16Scale || state.residualQ16Y >= kQ16Scale)
                state.residualQ16Y = 0;

            const float safeNearWindow = std::isfinite(nearWindowCounts) && nearWindowCounts > 0.0f
                ? std::clamp(nearWindowCounts, 0.0f, static_cast<float>(kMaxDeviceCountsPerTick))
                : 4.0f;

            auto quantizeAxis = [&](float scaled,
                                    float fallbackScaled,
                                    float remainingErr,
                                    std::int64_t& residualQ16,
                                    std::int8_t& lastSign) -> int {
                const float dir = std::fabs(scaled) > kDirectionEpsilon ? scaled : fallbackScaled;
                const std::int8_t curSign = (dir > kDirectionEpsilon) ? 1 : (dir < -kDirectionEpsilon ? -1 : 0);

                // Instant opposite-sign residual clearing on direction reversal or zero input.
                if (curSign == 0) {
                    if (forceNonZero)
                        residualQ16 = 0;
                } else if ((residualQ16 > 0 && curSign < 0) ||
                           (residualQ16 < 0 && curSign > 0) ||
                           (lastSign != 0 && curSign != lastSign)) {
                    residualQ16 = 0;
                }
                if (curSign != 0)
                    lastSign = curSign;

                const double clamped = std::clamp(
                    static_cast<double>(scaled), -kMaxDeviceCountsPerTick, kMaxDeviceCountsPerTick);
                const std::int64_t stepQ16 = static_cast<std::int64_t>(std::llround(clamped * static_cast<double>(kQ16Scale)));
                std::int64_t totalQ16 = residualQ16 + stepQ16;
                const std::int64_t maxTotalQ16 = static_cast<std::int64_t>(kMaxDeviceCountsPerTick) * kQ16Scale;
                totalQ16 = std::clamp(totalQ16, -maxTotalQ16, maxTotalQ16);

                int count = static_cast<int>(totalQ16 / kQ16Scale); // Truncation toward zero
                residualQ16 = totalQ16 - static_cast<std::int64_t>(count) * kQ16Scale;

                // Near-window monotonic convergence anti-oscillation guard:
                // When remaining target error is known and within the near window, never overshoot across 0.
                if (std::isfinite(remainingErr)) {
                    const float absRem = std::fabs(remainingErr);
                    if (absRem <= safeNearWindow) {
                        const int remSign = (remainingErr > kDirectionEpsilon) ? 1 : (remainingErr < -kDirectionEpsilon ? -1 : 0);
                        if (remSign == 0 || (count != 0 && ((count > 0) != (remSign > 0)))) {
                            count = 0;
                            residualQ16 = 0;
                            result.nearWindowClamped = true;
                        } else if (count != 0) {
                            // Never emit a step larger than floor(absRem) (except allow 1 count if absRem >= 0.5).
                            const int maxMonotonic = absRem < 0.5f
                                ? 0
                                : (std::max)(1, static_cast<int>(std::floor(absRem + 1e-4f)));
                            if (std::abs(count) > maxMonotonic) {
                                count = remSign * maxMonotonic;
                                residualQ16 = 0;
                                result.nearWindowClamped = true;
                            }
                        }
                    }
                }
                return count;
            };

            result.countX = quantizeAxis(
                scaledX, fallbackScaledX, remainingErrorCountsX, state.residualQ16X, state.lastSignX);
            result.countY = quantizeAxis(
                scaledY, fallbackScaledY, remainingErrorCountsY, state.residualQ16Y, state.lastSignY);

            if (!forceNonZero || result.countX != 0 || result.countY != 0)
                return result;

            auto axisBlockedByNearWindow = [&](float candidate, float remainingErr) noexcept -> bool {
                if (!std::isfinite(remainingErr))
                    return false;
                const float absRem = std::fabs(remainingErr);
                if (absRem > safeNearWindow)
                    return false;
                if (absRem < 0.5f)
                    return true;
                const int remSign = (remainingErr > kDirectionEpsilon) ? 1 : (remainingErr < -kDirectionEpsilon ? -1 : 0);
                const int candSign = (candidate > kDirectionEpsilon) ? 1 : (candidate < -kDirectionEpsilon ? -1 : 0);
                return remSign == 0 || candSign == 0 || candSign != remSign;
            };

            const float candidateX = std::fabs(scaledX) > kDirectionEpsilon ? scaledX : fallbackScaledX;
            const float candidateY = std::fabs(scaledY) > kDirectionEpsilon ? scaledY : fallbackScaledY;
            const bool blockedX = axisBlockedByNearWindow(candidateX, remainingErrorCountsX);
            const bool blockedY = axisBlockedByNearWindow(candidateY, remainingErrorCountsY);
            const float absX = blockedX ? 0.0f : std::fabs(candidateX);
            const float absY = blockedY ? 0.0f : std::fabs(candidateY);
            if (absX <= kDirectionEpsilon && absY <= kDirectionEpsilon) {
                if (blockedX || blockedY)
                    result.nearWindowClamped = true;
                return result;
            }

            bool forceX = absX > absY;
            if (std::fabs(absX - absY) <= kDirectionEpsilon)
                forceX = state.lastForcedAxis != 0;
            if (forceX && absX <= kDirectionEpsilon)
                forceX = false;
            else if (!forceX && absY <= kDirectionEpsilon)
                forceX = true;

            if (forceX) {
                result.countX = candidateX > 0.0f ? 1 : -1;
                state.residualQ16X = 0;
                state.lastForcedAxis = 0;
            } else {
                result.countY = candidateY > 0.0f ? 1 : -1;
                state.residualQ16Y = 0;
                state.lastForcedAxis = 1;
            }
            result.forcedMinimumStep = true;
            return result;
        }
    };

    inline void PopulateQuantizationOptionsFromPreset(
        MouseMoveQuantizationOptions& options,
        const Remake::BehaviorPreset& resolved,
        float currentPitchRad,
        const Vector3* fullRemainingDeltaRad = nullptr,
        float yawCountsPerRad = 0.0f,
        float pitchCountsPerRad = 0.0f,
        float pitchScale = 1.0f) noexcept {
        options.conversionModel = MouseMoveConversionModelFromCountKind(resolved.countModel);
        options.useQ16Convergence = resolved.useQ16Convergence;
        options.currentPitchRad = std::isfinite(currentPitchRad) ? currentPitchRad : 0.0f;
        options.angleThenPixelsWindowDeg = std::isfinite(resolved.angleThenPixelsWindowDeg)
            ? std::clamp(resolved.angleThenPixelsWindowDeg, 0.25f, 30.0f)
            : 2.5f;
        if (fullRemainingDeltaRad != nullptr) {
            const float deltaLen = fullRemainingDeltaRad->Size();
            if (std::isfinite(deltaLen)) {
                constexpr float kRadToDeg = 57.29577951308232f;
                options.errorAngleDeg = deltaLen * kRadToDeg;
            }
            if (std::isfinite(yawCountsPerRad) && yawCountsPerRad > 0.0f &&
                std::isfinite(pitchCountsPerRad) && pitchCountsPerRad > 0.0f) {
                Vector2 remCounts{};
                bool converted = false;
                if (options.conversionModel == MouseMoveConversionModel::EdSinePitch) {
                    converted = ConvertEdSinePitchToCounts(
                        options.currentPitchRad,
                        fullRemainingDeltaRad->X,
                        fullRemainingDeltaRad->Y,
                        yawCountsPerRad,
                        pitchCountsPerRad,
                        pitchScale,
                        remCounts);
                } else {
                    converted = ConvertUnAngleToCounts(
                        fullRemainingDeltaRad->X,
                        fullRemainingDeltaRad->Y,
                        yawCountsPerRad,
                        pitchCountsPerRad,
                        pitchScale,
                        remCounts);
                }
                if (converted) {
                    options.remainingErrorCountsX = remCounts.X;
                    options.remainingErrorCountsY = remCounts.Y;
                }
            }
        }
    }

    inline void ResetMouseMoveQuantizationState(MouseMoveQuantizationState& state) {
        state = MouseMoveQuantizationState{};
    }

    inline bool HasMouseMoveQuantizationState(const MouseMoveQuantizationState& state) {
        return state.initialized ||
            state.residualX != 0.0f ||
            state.residualY != 0.0f ||
            state.q16.initialized ||
            state.q16.residualQ16X != 0 ||
            state.q16.residualQ16Y != 0;
    }

    inline bool PrepareMouseMoveQuantizationState(
        MouseMoveQuantizationState& state,
        std::uint64_t sessionGeneration,
        std::uint64_t connectionEpoch,
        std::uint64_t targetKey) {
        const bool changed =
            !state.initialized ||
            state.sessionGeneration != sessionGeneration ||
            state.connectionEpoch != connectionEpoch ||
            state.targetKey != targetKey;
        if (!changed)
            return false;

        ResetMouseMoveQuantizationState(state);
        state.sessionGeneration = sessionGeneration;
        state.connectionEpoch = connectionEpoch;
        state.targetKey = targetKey;
        state.initialized = true;
        Q16ConvergenceQuantizer::Prepare(state.q16, sessionGeneration, connectionEpoch, targetKey);
        return true;
    }

    inline MouseMoveQuantizationResult QuantizeMouseMoveCounts(
        float scaledX,
        float scaledY,
        float fallbackScaledX,
        float fallbackScaledY,
        MouseMoveQuantizationState& state,
        bool forceNonZero,
        bool useQ16Convergence = false,
        float remainingErrorCountsX = std::numeric_limits<float>::quiet_NaN(),
        float remainingErrorCountsY = std::numeric_limits<float>::quiet_NaN(),
        float nearWindowCounts = 4.0f) {
        if (useQ16Convergence) {
            const auto result = Q16ConvergenceQuantizer::Quantize(
                scaledX,
                scaledY,
                fallbackScaledX,
                fallbackScaledY,
                state.q16,
                forceNonZero,
                remainingErrorCountsX,
                remainingErrorCountsY,
                nearWindowCounts);
            // Mirror Q16 residuals into float residual fields for diagnostic readers.
            state.residualX = static_cast<float>(state.q16.residualQ16X) /
                              static_cast<float>(Q16ConvergenceQuantizer::kQ16Scale);
            state.residualY = static_cast<float>(state.q16.residualQ16Y) /
                              static_cast<float>(Q16ConvergenceQuantizer::kQ16Scale);
            state.lastForcedAxis = state.q16.lastForcedAxis;
            return result;
        }

        MouseMoveQuantizationResult result{};
        constexpr float kDirectionEpsilon = 0.0000001f;

        if (!std::isfinite(scaledX))
            scaledX = 0.0f;
        if (!std::isfinite(scaledY))
            scaledY = 0.0f;
        if (!std::isfinite(fallbackScaledX))
            fallbackScaledX = 0.0f;
        if (!std::isfinite(fallbackScaledY))
            fallbackScaledY = 0.0f;
        if (!std::isfinite(state.residualX))
            state.residualX = 0.0f;
        if (!std::isfinite(state.residualY))
            state.residualY = 0.0f;

        const float directionX = std::fabs(scaledX) > kDirectionEpsilon
            ? scaledX
            : fallbackScaledX;
        const float directionY = std::fabs(scaledY) > kDirectionEpsilon
            ? scaledY
            : fallbackScaledY;

        if (forceNonZero) {
            if (state.residualX * directionX < 0.0f ||
                std::fabs(directionX) <= kDirectionEpsilon) {
                state.residualX = 0.0f;
            }
            if (state.residualY * directionY < 0.0f ||
                std::fabs(directionY) <= kDirectionEpsilon) {
                state.residualY = 0.0f;
            }
        }

        constexpr double kMaxDeviceCountsPerTick = 32767.0;
        const double totalX = std::clamp(
            static_cast<double>(state.residualX) + static_cast<double>(scaledX),
            -kMaxDeviceCountsPerTick, kMaxDeviceCountsPerTick);
        const double totalY = std::clamp(
            static_cast<double>(state.residualY) + static_cast<double>(scaledY),
            -kMaxDeviceCountsPerTick, kMaxDeviceCountsPerTick);
        result.countX = static_cast<int>(std::trunc(totalX));
        result.countY = static_cast<int>(std::trunc(totalY));
        state.residualX = static_cast<float>(totalX - static_cast<double>(result.countX));
        state.residualY = static_cast<float>(totalY - static_cast<double>(result.countY));
        if (!std::isfinite(state.residualX) || std::fabs(state.residualX) >= 1.0f)
            state.residualX = 0.0f;
        if (!std::isfinite(state.residualY) || std::fabs(state.residualY) >= 1.0f)
            state.residualY = 0.0f;

        if (!forceNonZero || result.countX != 0 || result.countY != 0)
            return result;

        const float candidateX = directionX;
        const float candidateY = directionY;

        const float absX = std::fabs(candidateX);
        const float absY = std::fabs(candidateY);
        if (absX <= kDirectionEpsilon && absY <= kDirectionEpsilon)
            return result;

        bool forceX = absX > absY;
        if (std::fabs(absX - absY) <= kDirectionEpsilon)
            forceX = state.lastForcedAxis != 0;
        if (forceX && absX <= kDirectionEpsilon)
            forceX = false;
        else if (!forceX && absY <= kDirectionEpsilon)
            forceX = true;

        if (forceX) {
            result.countX = candidateX > 0.0f ? 1 : -1;
            state.residualX = 0.0f;
            state.lastForcedAxis = 0;
        } else {
            result.countY = candidateY > 0.0f ? 1 : -1;
            state.residualY = 0.0f;
            state.lastForcedAxis = 1;
        }
        result.forcedMinimumStep = true;
        return result;
    }

} // namespace OW
