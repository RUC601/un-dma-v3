#pragma once

#include <atomic>
#include <array>
#include <cstdint>
#include <mutex>

#include "Game/EmbreeWorldScene.hpp"
#include "Game/Extrapolation.hpp"
#include "Game/SimulationClock.hpp"

namespace OW::ExtrapolationRuntime {

struct VisualDebugSample {
    bool valid = false;
    uint64_t actorKey = 0;
    uint64_t timestampUs = 0;
    Vector3 rawPoint{};
    Vector3 extrapolatedPoint{};
    float appliedHorizonMs = 0.0f;
    float confidence = 0.0f;
    Extrapolation::Regime regime = Extrapolation::Regime::Off;
    bool clippedByWorld = false;
};

struct TelemetryReadout {
    bool active = false;
    int mode = static_cast<int>(Extrapolation::Mode::AdaptiveKinematic);
    Extrapolation::Regime lastRegime = Extrapolation::Regime::Off;
    float lastSampleAgeMs = 0.0f;
    float lastPipelineLeadMs = 0.0f;
    float lastAppliedHorizonMs = 0.0f;
    float lastDisplacementCm = 0.0f;
    float lastConfidence = 0.0f;
    bool lastUsedSimClock = false;
    bool lastClippedByWorld = false;
    bool lastReversalDetected = false;

    uint64_t evalCount = 0;
    uint64_t reversalDampCount = 0;
    uint64_t strafeDampCount = 0;
    uint64_t teleportResetCount = 0;
    uint64_t worldClipCount = 0;
    uint64_t airborneBallisticCount = 0;
    uint64_t wallPushSuppressedCount = 0;
    uint64_t validationSamples = 0;
    float rawMaeCm = 0.0f;
    float extrapMaeCm = 0.0f;
};

inline Extrapolation::WorldClipHit EmbreeWorldClipTrampoline(
    const Vector3& start,
    const Vector3& end,
    const void* ctx) noexcept {
    Extrapolation::WorldClipHit out{};
    const auto* scene = static_cast<const EmbreeWorld::CompiledScene*>(ctx);
    if (!scene || !scene->Valid())
        return out;
    const auto hit = scene->TraceSegment(start, end);
    if (hit.valid && hit.hit) {
        out.hit = true;
        out.fraction = hit.fraction;
        out.hitPosition = hit.hitPosition;
        out.hitNormal = hit.hitNormal;
    }
    return out;
}

class RuntimeHub {
public:
    static constexpr size_t kVisualDebugCapacity = 16;

    std::mutex& EngineMutex() noexcept { return engineMutex_; }
    Extrapolation::KinematicEngine& Engine() noexcept { return engine_; }

    void ResetAll() noexcept {
        {
            std::lock_guard<std::mutex> lock(engineMutex_);
            engine_.Reset();
        }
        {
            std::lock_guard<std::mutex> lock(visualMutex_);
            for (auto& s : visualSamples_)
                s = VisualDebugSample{};
        }
        PublishTelemetry(TelemetryReadout{});
    }

    void ResetValidationStatsAndTelemetry() noexcept {
        {
            std::lock_guard<std::mutex> lock(engineMutex_);
            engine_.ResetValidationStats();
        }
        std::lock_guard<std::mutex> wlock(telemetryWriteMutex_);
        TelemetryReadout cleared = telemetry_;
        cleared.evalCount = 0;
        cleared.reversalDampCount = 0;
        cleared.strafeDampCount = 0;
        cleared.teleportResetCount = 0;
        cleared.worldClipCount = 0;
        cleared.airborneBallisticCount = 0;
        cleared.wallPushSuppressedCount = 0;
        cleared.validationSamples = 0;
        cleared.rawMaeCm = 0.0f;
        cleared.extrapMaeCm = 0.0f;
        PublishTelemetryLocked(cleared);
    }

    void PublishTelemetry(const TelemetryReadout& readout) noexcept {
        std::lock_guard<std::mutex> wlock(telemetryWriteMutex_);
        PublishTelemetryLocked(readout);
    }

    TelemetryReadout ReadTelemetry() const noexcept {
        for (int attempt = 0; attempt < 8; ++attempt) {
            const uint64_t s1 = telemetrySeq_.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0u)
                continue;
            const TelemetryReadout copy = telemetry_;
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint64_t s2 = telemetrySeq_.load(std::memory_order_relaxed);
            if (s1 == s2)
                return copy;
        }
        return TelemetryReadout{};
    }

    void RecordVisualDebugSample(const VisualDebugSample& sample) noexcept {
        if (!sample.valid || sample.actorKey == 0)
            return;
        std::lock_guard<std::mutex> lock(visualMutex_);
        size_t victim = 0;
        uint64_t oldest = UINT64_MAX;
        for (size_t i = 0; i < kVisualDebugCapacity; ++i) {
            if (visualSamples_[i].valid && visualSamples_[i].actorKey == sample.actorKey) {
                visualSamples_[i] = sample;
                return;
            }
            if (!visualSamples_[i].valid) {
                victim = i;
                oldest = 0;
                break;
            }
            if (visualSamples_[i].timestampUs < oldest) {
                oldest = visualSamples_[i].timestampUs;
                victim = i;
            }
        }
        visualSamples_[victim] = sample;
    }

    size_t CopyVisualDebugSamples(std::array<VisualDebugSample, kVisualDebugCapacity>& out,
                                  uint64_t nowUs,
                                  uint64_t maxAgeUs = 200'000ull) const noexcept {
        std::lock_guard<std::mutex> lock(visualMutex_);
        size_t count = 0;
        for (const auto& s : visualSamples_) {
            if (!s.valid)
                continue;
            if (nowUs != 0 && s.timestampUs != 0 && nowUs > s.timestampUs &&
                (nowUs - s.timestampUs) > maxAgeUs) {
                continue;
            }
            out[count++] = s;
        }
        return count;
    }

private:
    void PublishTelemetryLocked(const TelemetryReadout& readout) noexcept {
        const uint64_t seq = telemetrySeq_.load(std::memory_order_relaxed);
        telemetrySeq_.store(seq + 1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        telemetry_ = readout;
        telemetrySeq_.store(seq + 2u, std::memory_order_release);
    }

    std::mutex engineMutex_;
    Extrapolation::KinematicEngine engine_{};

    std::mutex telemetryWriteMutex_;
    std::atomic<uint64_t> telemetrySeq_{ 0u };
    TelemetryReadout telemetry_{};

    mutable std::mutex visualMutex_;
    std::array<VisualDebugSample, kVisualDebugCapacity> visualSamples_{};
};

inline RuntimeHub& Global() noexcept {
    static RuntimeHub instance;
    return instance;
}

inline void PublishFromResult(const Extrapolation::Result& res,
                              const Extrapolation::Config& cfg,
                              const Extrapolation::OnlineValidationStats& stats) noexcept {
    TelemetryReadout t{};
    t.active = res.active;
    t.mode = static_cast<int>(cfg.mode);
    t.lastRegime = res.regime;
    t.lastSampleAgeMs = res.sampleAgeMs;
    t.lastPipelineLeadMs = res.pipelineLeadMs;
    t.lastAppliedHorizonMs = res.appliedHorizonMs;
    t.lastDisplacementCm = res.displacement.Size() * 100.0f;
    t.lastConfidence = res.confidence;
    t.lastUsedSimClock = res.usedSimClock;
    t.lastClippedByWorld = res.clippedByWorld;
    t.lastReversalDetected = res.reversalDetected;

    t.evalCount = stats.evalCount;
    t.reversalDampCount = stats.reversalDampCount;
    t.strafeDampCount = stats.strafeDampCount;
    t.teleportResetCount = stats.teleportResetCount;
    t.worldClipCount = stats.worldClipCount;
    t.airborneBallisticCount = stats.airborneBallisticCount;
    t.wallPushSuppressedCount = stats.wallPushSuppressedCount;
    t.validationSamples = stats.validationSamples;
    t.rawMaeCm = stats.rawMaeMeters * 100.0f;
    t.extrapMaeCm = stats.extrapMaeMeters * 100.0f;
    Global().PublishTelemetry(t);
}

} // namespace OW::ExtrapolationRuntime
