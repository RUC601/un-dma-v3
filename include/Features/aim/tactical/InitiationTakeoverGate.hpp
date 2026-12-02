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
// latches takeover per (entityKey, actorGeneration) once engaged so B->C completion is
// never aborted when human residual drops to zero after handoff, and supplies aligned
// A->B samples to ABCurves Static Planner for smooth B->C completion.
class InitiationTakeoverGate {
public:
    void Reset() noexcept {
        latched_ = false;
        latchedEntityKey_ = 0;
        latchedActorGen_ = 0;
        latchedAtUs_ = 0;
        latchedSampleCount_ = 0;
    }

    bool IsLatchedFor(uint64_t entityKey, uint64_t actorGen) const noexcept {
        return latched_ && entityKey != 0 &&
               latchedEntityKey_ == entityKey &&
               latchedActorGen_ == actorGen;
    }

    InitiationTakeoverDecision Evaluate(
        const IntentEngine& intentEngine,
        float targetErrYawDeg,
        float targetErrPitchDeg,
        float targetAngularErrDeg,
        uint64_t nowUs,
        float yawCountsPerRad,
        float pitchCountsPerRad,
        const InitiationTakeoverConfig& cfg,
        Humanizer::HumanizerMacroCommand* outCmd = nullptr,
        uint64_t entityKey = 0,
        uint64_t actorGeneration = 0) noexcept {
        InitiationTakeoverDecision out{};
        if (!cfg.enabled) {
            Reset();
            return out;
        }
        out.evaluated = true;

        // Release stale latch on target change or explicit player reverse-pull break.
        const auto intentSnap = intentEngine.Snapshot();
        if (latched_) {
            const bool targetChanged = (entityKey != 0 &&
                (entityKey != latchedEntityKey_ || actorGeneration != latchedActorGen_));
            const bool timedOut = (nowUs > latchedAtUs_ && (nowUs - latchedAtUs_) > 1200000ULL);
            if (targetChanged || intentSnap.reverseBreakTriggered || timedOut) {
                Reset();
            } else if (entityKey != 0) {
                // Already latched onto this target for B->C completion: keep engaged
                // even after the player stops moving their hand, and replay the cached
                // A->B initiation prefix so fast 300Hz updates never starve the 1kHz backend.
                out.engaged = true;
                out.sampleCount = latchedSampleCount_;
                if (outCmd != nullptr && latchedSampleCount_ > 0) {
                    outCmd->initiationSampleCount = latchedSampleCount_;
                    for (uint16_t i = 0; i < latchedSampleCount_; ++i) {
                        outCmd->initiationSamples[i] = latchedSamples_[i];
                    }
                }
                return out;
            }
        }

        if (!std::isfinite(targetErrYawDeg) || !std::isfinite(targetErrPitchDeg) ||
            !std::isfinite(targetAngularErrDeg) || targetAngularErrDeg > cfg.takeoverFovDeg) {
            return out;
        }

        // Stay hands-off when crosshair is already within the fine micro-adjustment envelope
        // before takeover engages (mirrors AbCurvesFullBackend::EvaluateStaticTakeoverGate).
        if (cfg.microAdjustHandsOff && targetAngularErrDeg < cfg.microAdjustThresholdDeg) {
            out.handsOffMicroAdjust = true;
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
        std::array<IntentEngine::HumanResidualSample, Humanizer::Abi::kRawHistorySampleCount> hist{};
        const size_t n = intentEngine.CopyRecentHumanResiduals(
            hist.data(), hist.size(), cfg.historyWindowUs, nowUs,
            yawCountsPerRad, pitchCountsPerRad);
        const uint16_t count = static_cast<uint16_t>(
            (std::min<size_t>)(n, Humanizer::Abi::kRawHistorySampleCount));
        out.sampleCount = count;

        if (entityKey != 0) {
            latched_ = true;
            latchedEntityKey_ = entityKey;
            latchedActorGen_ = actorGeneration;
            latchedAtUs_ = nowUs;
            latchedSampleCount_ = count;
            for (uint16_t i = 0; i < count; ++i) {
                latchedSamples_[i] = Humanizer::HumanizerPlayerSample{
                    hist[i].residualCountX,
                    hist[i].residualCountY,
                    static_cast<uint32_t>(std::clamp<uint64_t>(hist[i].dtUs, 1ULL, 100000ULL)),
                    hist[i].timestampUs
                };
            }
        }
        if (outCmd != nullptr) {
            outCmd->initiationSampleCount = count;
            for (uint16_t i = 0; i < count; ++i) {
                outCmd->initiationSamples[i] = Humanizer::HumanizerPlayerSample{
                    hist[i].residualCountX,
                    hist[i].residualCountY,
                    static_cast<uint32_t>(std::clamp<uint64_t>(hist[i].dtUs, 1ULL, 100000ULL)),
                    hist[i].timestampUs
                };
            }
        }

        return out;
    }

private:
    bool latched_ = false;
    uint64_t latchedEntityKey_ = 0;
    uint64_t latchedActorGen_ = 0;
    uint64_t latchedAtUs_ = 0;
    uint16_t latchedSampleCount_ = 0;
    std::array<Humanizer::HumanizerPlayerSample, Humanizer::Abi::kRawHistorySampleCount> latchedSamples_{};
};

}  // namespace OW::Tactical
