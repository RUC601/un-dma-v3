#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "Features/humanizer/AbCurvesAbi.hpp"
#include "Features/humanizer/HumanizerConfig.hpp"

namespace OW::Humanizer {

// High-level 1kHz backend execution mode (decoupled Planner vs 1kHz GRU Renderer):
//   - Off: 1kHz backend disabled (caller uses 300Hz Direct Q16).
//   - RendererOnly: 1kHz GRU texture renderer downstream of 300Hz rule planners
//                   (HybridPID / ResponseCurve / Bezier + Magnetic / Flick2nd);
//                   never requires ABC_CAP_PLANNER or segment handles.
//   - NeuralContinuous: ABCurves neural planner (Continuous) + optional 1kHz GRU renderer.
//   - NeuralStaticTakeover: ABCurves neural planner (Static A->B->C) + optional 1kHz GRU renderer.
enum class HumanizerExecutionMode : int {
    Off = 0,
    RendererOnly = 1,
    NeuralContinuous = 2,
    NeuralStaticTakeover = 3
};

inline HumanizerExecutionMode ClampHumanizerExecutionMode(int mode) noexcept
{
    return static_cast<HumanizerExecutionMode>((std::clamp)(mode, 0, 3));
}

inline HumanizerExecutionMode ExecutionModeFromLegacyMotionMode(int legacyMotionMode) noexcept
{
    switch (ClampHumanizerMotionMode(legacyMotionMode)) {
    case static_cast<int>(HumanizerMotionMode::AbCurvesContinuous):
        return HumanizerExecutionMode::NeuralContinuous;
    case static_cast<int>(HumanizerMotionMode::AbCurvesStatic):
        return HumanizerExecutionMode::NeuralStaticTakeover;
    case static_cast<int>(HumanizerMotionMode::Off):
    default:
        return HumanizerExecutionMode::Off;
    }
}

inline int LegacyMotionModeFromExecutionMode(HumanizerExecutionMode execMode) noexcept
{
    switch (execMode) {
    case HumanizerExecutionMode::NeuralContinuous:
        return static_cast<int>(HumanizerMotionMode::AbCurvesContinuous);
    case HumanizerExecutionMode::NeuralStaticTakeover:
        return static_cast<int>(HumanizerMotionMode::AbCurvesStatic);
    case HumanizerExecutionMode::RendererOnly:
    case HumanizerExecutionMode::Off:
    default:
        return static_cast<int>(HumanizerMotionMode::Off);
    }
}

// Per-command execution channel:
//   - NeuralPlanner: ABCurves neural planner (abc_segment_*) -> optional 1kHz GRU renderer.
//   - DirectVelocity1kHz: Renderer-only 1kHz GRU texture path fed by bounded per-tick
//                         displacement budget (directDeltaCountsX/Y over directTickDurationMs).
enum class HumanizerChannelMode : std::uint8_t {
    NeuralPlanner = 0,
    DirectVelocity1kHz = 1
};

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

    // Lossless 1kHz continuous tail velocity channel (V3 counts/ms: +X right, +Y down).
    // Integrates exact 1ms velocity slices directly into the persistent GRU renderer
    // (or Delta-Sigma fallback) without 300Hz overwrite truncation or ABC_TARGET_UNAVAILABLE.
    bool tailVelocityActive = false;
    float tailVelCountsPerMsX = 0.0f;
    float tailVelCountsPerMsY = 0.0f;
    float tailHoldTimeoutMs = 20.0f;

    // Decoupled Renderer-Only / DirectVelocity1kHz channel for 300Hz rule planners
    // (HybridPID / ResponseCurve / Bezier + Magnetic phase + Flick2nd inner stage):
    // Streams bounded 1ms slices of `(directDeltaCountsX, directDeltaCountsY)` paced over
    // `directTickDurationMs` directly into `abc_renderer_step` (never invokes abc_segment_*).
    // Once the commanded delta budget is exhausted, output decays to (0, 0) smoothly so a
    // stalled 300Hz producer can never cause runaway overshoot.
    HumanizerChannelMode channelMode = HumanizerChannelMode::NeuralPlanner;
    bool directVelocityActive = false;
    float directDeltaCountsX = 0.0f;
    float directDeltaCountsY = 0.0f;
    float directTickDurationMs = 3.333f;

    // Cooperative intent / reversal attenuation from L2.
    float intentGain = 1.0f;        // [0, 1]
    float reversalEaseScale = 1.0f; // [0, 1]

    HumanizerTaskMode taskMode = HumanizerTaskMode::Continuous;
    HumanizerTransition transition = HumanizerTransition::None;
    StaticTakeoverConfig staticTakeover{};

    // Single-source 300Hz Static (A->B->C) takeover ownership:
    //   - When `staticTakeoverGateOwnedByProducer` is true, 300Hz `InitiationTakeoverGate`
    //     is the sole gate authority: the 1kHz backend trusts `staticTakeoverEngaged`
    //     directly (no duplicate speed/alignment re-evaluation) while still executing
    //     `abc_prepare_history` + `abc_planner_reinitialize` on the 0->1 engagement edge
    //     in NeuralPlanner mode.
    //   - When false, falls back to `staticTakeoverEngaged || EvaluateStaticTakeoverGate(...)`
    //     for legacy / standalone 1kHz unit-test callers.
    bool staticTakeoverGateOwnedByProducer = false;
    bool staticTakeoverEngaged = false;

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
    bool softFadeSettled = false;

    std::uint32_t abiMajor = 0u;
    std::uint32_t abiMinor = 0u;
    int motionMode = static_cast<int>(HumanizerMotionMode::Off);
    HumanizerExecutionMode executionMode = HumanizerExecutionMode::Off;
    std::uint32_t commitmentMs = Abi::kCommitment16Ms;
    StaticTakeoverConfig staticTakeover{};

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

    // Returns true once an explicit SoftFade zero-input GRU decay window (20-30ms)
    // has settled to zero output and the 1kHz pacer can safely auto-disarm.
    virtual bool IsSoftFadeSettled() const noexcept { return false; }

    virtual HumanizerBackendStatus GetStatus() const = 0;
};

} // namespace OW::Humanizer
