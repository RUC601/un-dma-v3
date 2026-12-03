#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "Features/humanizer/IHumanizerBackend.hpp"
#include "Game/IntentEngine.hpp"

namespace OW::Tactical {

struct InitiationTakeoverConfig {
    bool enabled = true;
    float minSpeedDegPerSec = 18.0f;
    float alignmentThreshold = 0.65f;
    float takeoverFovDeg = 12.0f;
    bool microAdjustHandsOff = true;
    float microAdjustThresholdDeg = 1.25f;
    uint64_t historyWindowUs = 150000ULL;
    size_t minSamples = 2;
};

struct InitiationTakeoverDecision {
    bool evaluated = false;
    bool engaged = false;
    bool handsOffMicroAdjust = false;
    float alignmentCos = 0.0f;
    float playerSpeedDegPerSec = 0.0f;
    float playerNetNormDeg = 0.0f;
    uint16_t sampleCount = 0;
};

// Evaluates player A->B physical initiation from IntentEngine's recent human residual
// history (50-150ms). Stays hands-off during fine micro-adjustment or counter-strafing,
// and supplies aligned A->B samples to ABCurves Static Planner for smooth B->C completion.
class InitiationTakeoverGate {
public:
    InitiationTakeoverDecision Evaluate(
        const IntentEngine& intentEngine,
        float targetErrYawDeg,
        float targetErrPitchDeg,
        float targetAngularErrDeg,
        uint64_t nowUs,
        float yawCountsPerRad,
        float pitchCountsPerRad,
        const InitiationTakeoverConfig& cfg,
        Humanizer::HumanizerMacroCommand* outCmd = nullptr) noexcept {
        InitiationTakeoverDecision out{};
        if (!cfg.enabled) {
            return out;
        }
        out.evaluated = true;

        if (!std::isfinite(targetErrYawDeg) || !std::isfinite(targetErrPitchDeg) ||
            !std::isfinite(targetAngularErrDeg) || targetAngularErrDeg > cfg.takeoverFovDeg) {
            return out;
        }

        const IntentEngine::HumanInitiationSummary summary =
            intentEngine.SummarizeRecentHumanResiduals(
                cfg.historyWindowUs, nowUs, yawCountsPerRad, pitchCountsPerRad);
        out.playerSpeedDegPerSec = summary.meanSpeedDegPerSec;
        out.playerNetNormDeg = summary.netNormDeg;

        if (summary.sampleCount < cfg.minSamples || summary.netNormDeg <= 1e-4f) {
            if (cfg.microAdjustHandsOff) {
                out.handsOffMicroAdjust = true;
            }
            return out;
        }

        // Stay strictly hands-off during fine player micro-adjustment or slow counter-strafing.
        if (cfg.microAdjustHandsOff &&
            summary.netNormDeg <= cfg.microAdjustThresholdDeg &&
            summary.meanSpeedDegPerSec < cfg.minSpeedDegPerSec) {
            out.handsOffMicroAdjust = true;
            return out;
        }

        // Reject oscillatory counter-strafe jitter (high path length with tiny net displacement).
        if (summary.pathLengthDeg > 1e-3f &&
            (summary.netNormDeg / summary.pathLengthDeg) < 0.45f) {
            out.handsOffMicroAdjust = true;
            return out;
        }

        const float errNorm = std::hypot(targetErrYawDeg, targetErrPitchDeg);
        if (errNorm <= 1e-4f) {
            return out;
        }
        const float dot = summary.totalYawDeg * targetErrYawDeg +
            summary.totalPitchDeg * targetErrPitchDeg;
        const float cosAlign = dot / (summary.netNormDeg * errNorm);
        out.alignmentCos = std::isfinite(cosAlign) ? std::clamp(cosAlign, -1.0f, 1.0f) : 0.0f;

        if (out.alignmentCos < cfg.alignmentThreshold ||
            summary.meanSpeedDegPerSec < cfg.minSpeedDegPerSec) {
            return out;
        }

        out.engaged = true;
        if (outCmd != nullptr) {
            std::array<IntentEngine::HumanResidualSample, Humanizer::Abi::kRawHistorySampleCount> hist{};
            const size_t n = intentEngine.CopyRecentHumanResiduals(
                hist.data(), hist.size(), cfg.historyWindowUs, nowUs,
                yawCountsPerRad, pitchCountsPerRad);
            out.sampleCount = static_cast<uint16_t>(n);
            outCmd->initiationSampleCount = out.sampleCount;
            for (size_t i = 0; i < n; ++i) {
                outCmd->initiationSamples[i] = Humanizer::HumanizerPlayerSample{
                    hist[i].residualCountX,
                    hist[i].residualCountY,
                    static_cast<uint32_t>(std::clamp<uint64_t>(hist[i].dtUs, 1ULL, 100000ULL)),
                    hist[i].timestampUs
                };
            }
        } else {
            out.sampleCount = static_cast<uint16_t>(
                (std::min<size_t>)(summary.sampleCount, Humanizer::Abi::kRawHistorySampleCount));
        }

        return out;
    }
};

}  // namespace OW::Tactical
