#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "Features/humanizer/AbCurvesAbi.hpp"
#include "Features/humanizer/HumanizerConfig.hpp"

namespace OW::Humanizer {

// Single player initiation sample (A->B residual history fed from IntentEngine).
// Uses V3 device-count frame (+X right, +Y down) so conversion uses V3's
// existing linear OutputYawCountsPerRadian / OutputPitchCountsPerRadian.
struct HumanizerPlayerSample {
    float dxCounts = 0.0f;
    float dyCounts = 0.0f;
    std::uint32_t dtUs = 1000u;
    std::uint64_t timestampUs = 0u;
};

// Fixed-size, zero-allocation macro command pushed from the 300Hz L2 control
// thread into the lock-free double/triple buffer consumed at 1kHz by
// `MicroTickOutputPacer` -> `IHumanizerBackend::StepMicroTick`.
struct HumanizerMacroCommand {
    std::uint64_t commandSeq = 0u;
    std::uint64_t targetKey = 0u;
    std::uint64_t captureTimeUs = 0u;
    std::uint64_t receiptTimeUs = 0u;

    // Remaining target delta in V3 floating-point device counts (+X right, +Y down).
    float targetDeltaCountsX = 0.0f;
    float targetDeltaCountsY = 0.0f;

    // Linear V3 counts/radian conversion (unchanged from existing Un conversion).
    float yawCountsPerRadian = 1000.0f;
    float pitchCountsPerRadian = 1000.0f;

    // Inside-hitbox stop & micro-follow:
    // When `insideHitboxStop` is true, the backend MUST NOT hard-reset the GRU
    // hidden state; instead it feeds `(microFollowCountsX, microFollowCountsY)`
    // (typically (0,0) or tiny target velocity follow) so the GRU decays smoothly.
    bool hasTarget = false;
    bool insideHitboxStop = false;
    float microFollowCountsX = 0.0f;
    float microFollowCountsY = 0.0f;

    // Cooperative intent / reversal attenuation from L2.
    float intentGain = 1.0f;        // [0, 1]
    float reversalEaseScale = 1.0f; // [0, 1]

    HumanizerTaskMode taskMode = HumanizerTaskMode::Continuous;
    HumanizerTransition transition = HumanizerTransition::None;
    StaticTakeoverConfig staticTakeover{};

    // Player A->B initiation residual history (50-150ms, up to 164 samples).
    std::uint16_t initiationSampleCount = 0u;
    std::array<HumanizerPlayerSample, Abi::kRawHistorySampleCount> initiationSamples{};
};

struct HumanizerBackendStatus {
    bool dllLoaded = false;
    bool mockModeActive = false;
    bool fallbackToTraditional = true;
    bool plannerReady = false;
    bool rendererReady = false;
    bool textureProfileLoaded = false;
    bool staticTakeoverEngaged = false;

    std::uint32_t abiMajor = 0u;
    std::uint32_t abiMinor = 0u;
    std::uint32_t commitmentMs = Abi::kCommitment16Ms;

    std::uint64_t macroUpdatesReceived = 0u;
    std::uint64_t microTicksExecuted = 0u;
    std::uint64_t packetsEmitted = 0u;
    std::uint64_t segmentsGenerated = 0u;
    std::uint64_t softFadeCount = 0u;
    std::uint64_t hardResetCount = 0u;

    std::string dllPath;
    std::string textureProfileName;
    std::string statusMessage;
};

class IHumanizerBackend {
public:
    virtual ~IHumanizerBackend() = default;

    // Called at ~300Hz from the L2 decision thread. MUST be lock-free and
    // non-blocking with respect to the 1kHz micro-tick consumer.
    virtual void UpdateMacroCommand(const HumanizerMacroCommand& cmd) noexcept = 0;

    // Called at 1000Hz (1ms cadence) by `MicroTickOutputPacer`.
    // Outputs signed integer hardware counts (+X right, +Y down) and whether
    // a packet should be emitted on this tick.
    virtual bool StepMicroTick(int& outDx, int& outDy, bool& outEmit) noexcept = 0;

    // Explicit state transition:
    //   - `SoftFade`: preserve GRU hidden state & decay smoothly toward (0,0).
    //   - `HardReset`: clear planner + renderer session state cleanly.
    virtual void OnTransition(HumanizerTransition transition) noexcept = 0;

    virtual HumanizerBackendStatus GetStatus() const = 0;
};

} // namespace OW::Humanizer
