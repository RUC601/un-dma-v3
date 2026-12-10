#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "Features/humanizer/AbCurvesLoader.hpp"
#include "Features/humanizer/HumanizerConfig.hpp"
#include "Features/humanizer/IHumanizerBackend.hpp"

namespace OW::Humanizer {

struct MockHumanizerDiagnostics {
    double hiddenVelX = 0.0;
    double hiddenVelY = 0.0;
    double residualAccX = 0.0;
    double residualAccY = 0.0;
    double directRemainingX = 0.0;
    double directRemainingY = 0.0;
    std::uint64_t softFadeCount = 0u;
    std::uint64_t hardResetCount = 0u;
    bool staticTakeoverEngaged = false;
    bool lastTickInsideHitboxStop = false;
};

// Full 1kHz ABCurves humanizer backend:
//   - Lock-free wait-free triple-buffered macro command handoff (300Hz L2 -> 1kHz pacer)
//   - Dynamic `abcurves.dll` loading via `AbCurvesLoader` (zero hard link dependency)
//   - Decoupled capabilities:
//       * `ABC_CAP_RENDERER`: standalone 1kHz GRU Delta-Sigma Renderer (`DirectVelocity1kHz` /
//         `RendererOnly` mode for rule planners + Phase 3 lossless tail velocity channel)
//       * `ABC_CAP_PLANNER`: Continuous & Static (A->B->C) Neural Planner
//   - Graceful automatic fallback to traditional smoothers when `abcurves.dll` is absent
//   - Built-in deterministic mock/reference 1kHz stub mode for offline unit testing
class AbCurvesFullBackend final : public IHumanizerBackend {
public:
    AbCurvesFullBackend();
    ~AbCurvesFullBackend() override;

    AbCurvesFullBackend(const AbCurvesFullBackend&) = delete;
    AbCurvesFullBackend& operator=(const AbCurvesFullBackend&) = delete;

    // Loads `abcurves.dll` (unless mock mode is explicitly enabled), loads the
    // configured 0.256s texture profile, and creates embedded native handles.
    // When `createPlanner` is false, initializes strictly in Renderer-Only mode
    // (creating only the 1kHz GRU renderer without loading neural planner models).
    // Returns true if ready to execute (at least one of planner/renderer ready, or mock mode);
    // returns false when falling back to traditional smoothers.
    bool Initialize(const HumanizerSettings& settings, bool createPlanner = true);
    // Lazily initializes embedded planner/segment handles without tearing down a warm
    // 1kHz GRU renderer (used when hot-switching from RendererOnly to NeuralPlanner).
    bool EnsurePlannerInitialized(std::uint32_t commitmentMs, std::uint64_t seed);
    void Shutdown();

    // Enables or disables deterministic mock/reference 1kHz mode for unit tests
    // when `abcurves.dll` is not present. Production default is `false`.
    void SetMockModeForTesting(bool enabled) noexcept;
    bool IsMockModeActive() const noexcept { return mockMode_.load(std::memory_order_acquire); }

    bool IsDllLoaded() const noexcept { return loader_.IsLoaded(); }
    bool IsFallbackToTraditional() const noexcept { return fallbackToTraditional_.load(std::memory_order_acquire); }
    bool IsPlannerReady() const noexcept { return plannerReady_.load(std::memory_order_acquire); }
    bool IsRendererReady() const noexcept { return rendererReady_.load(std::memory_order_acquire); }
    bool IsReadyForExecution() const noexcept { return !IsFallbackToTraditional(); }
    bool IsReadyForNeuralPlanner() const noexcept { return !IsFallbackToTraditional() && IsPlannerReady(); }
    bool IsReadyForRendererOnly() const noexcept { return !IsFallbackToTraditional() && IsRendererReady(); }

    bool ReloadTextureProfile(const std::string& profileName, const std::string& profilesDir);
    bool SetTextureProfile(const MouseTextureProfile& profile);
    MouseTextureProfile ActiveTextureProfile() const;

    // Hot-updates execution mode (Off / RendererOnly / NeuralContinuous / NeuralStaticTakeover)
    // and Static (A->B->C) takeover parameters without tearing down abcurves.dll or persistent GRU state.
    void UpdateExecutionMode(HumanizerExecutionMode execMode, const StaticTakeoverConfig& staticTakeover);
    HumanizerExecutionMode ActiveExecutionMode() const noexcept {
        return activeExecutionMode_.load(std::memory_order_acquire);
    }

    // Legacy compatibility overload mapping HumanizerMotionMode (0=Off, 1=Continuous, 2=Static)
    // onto HumanizerExecutionMode without tearing down persistent GRU state.
    void UpdateMotionSettings(int motionMode, const StaticTakeoverConfig& staticTakeover);
    HumanizerSettings ActiveSettings() const;

    // IHumanizerBackend contract
    void UpdateMacroCommand(const HumanizerMacroCommand& cmd) noexcept override;
    bool StepMicroTick(int& outDx, int& outDy, bool& outEmit) noexcept override;
    void OnTransition(HumanizerTransition transition) noexcept override;
    bool IsSoftFadeSettled() const noexcept override {
        return softFadeSettled_.load(std::memory_order_acquire);
    }
    HumanizerBackendStatus GetStatus() const override;

    // Diagnostics snapshot for tests & telemetry.
    MockHumanizerDiagnostics GetMockDiagnostics() const noexcept;

    // Pure helpers evaluating the Static (A->B->C) Initiation-Takeover Gate.
    static bool EvaluateStaticTakeoverGate(const HumanizerMacroCommand& cmd) noexcept;
    static bool EvaluateStaticTakeoverGate(const HumanizerMacroCommand& cmd,
                                           const StaticTakeoverConfig& takeoverCfg) noexcept;

    // Pure helper resampling variable-dt 300Hz camera-residual history onto a true 1kHz (1ms) grid
    // in ABCurves common angular coordinates (+X right, +Y up) before calling abc_prepare_history.
    static std::size_t ResampleInitiationHistoryTo1kHz(
        const HumanizerMacroCommand& cmd,
        std::array<Abi::abc_vec2, Abi::kRawHistorySampleCount>& outRawCommon) noexcept;

private:
    bool CreatePlannerObjectsLocked(std::uint32_t commitmentMs, std::uint64_t seed);
    void DestroyPlannerObjectsLocked() noexcept;
    bool CreateNativeObjectsLocked(std::uint32_t commitmentMs, std::uint64_t seed, bool createPlanner);
    void DestroyNativeObjectsLocked() noexcept;
    bool ApplyTextureProfileToRendererLocked(const MouseTextureProfile& profile);
    void BuildDefaultNeutralProfile(MouseTextureProfile& outProfile) const noexcept;
    std::string FormatReadyStatusMessageLocked() const;

    // Lock-free wait-free triple-buffer consumer helper (called only on 1kHz thread).
    const HumanizerMacroCommand& AcquireLatestMacroCommand() noexcept;
    void PublishLiveMotionConfigLocked(HumanizerExecutionMode execMode, const StaticTakeoverConfig& staticTakeover) noexcept;
    void PollLiveMotionConfig() noexcept;

    // Real `abcurves.dll` 1kHz step and deterministic mock 1kHz step.
    bool StepNativeAbCurves(const HumanizerMacroCommand& cmd, int& outDx, int& outDy, bool& outEmit) noexcept;
    bool StepMockReference(const HumanizerMacroCommand& cmd, int& outDx, int& outDy, bool& outEmit) noexcept;
    bool PrepareAndReinitializeStaticPrefix(const HumanizerMacroCommand& cmd) noexcept;
    void ApplyPendingTransition(HumanizerTransition transition) noexcept;
    void ResetNativeSession() noexcept;

    // Wait-free SPSC triple buffer for 300Hz producer -> 1kHz consumer.
    // Bit 31 of `publishedIndex_` marks a newly published buffer.
    static constexpr std::uint32_t kDirtyBit = 0x80000000u;
    alignas(64) std::array<HumanizerMacroCommand, 3> macroBuffers_{};
    std::array<std::uint64_t, 3> macroBufferEpochs_{};
    alignas(64) std::atomic<std::uint32_t> publishedIndex_{ 1u };
    std::uint32_t writerIndex_ = 0u;
    std::uint32_t readerIndex_ = 2u;
    bool hasConsumedMacro_ = false;
    std::uint64_t lastConsumedSeq_ = 0u;
    std::uint64_t lastObservedTargetKey_ = 0u;

    // Lock-free pending transition mailbox (producer/control -> 1kHz thread).
    std::atomic<std::uint8_t> pendingTransition_{ 0u };

    // Configuration & DLL loader state (guarded by lifecycleMutex_ on init/shutdown/profile reload).
    mutable std::mutex lifecycleMutex_;
    HumanizerSettings settings_{};
    AbCurvesLoader loader_{};
    MouseTextureProfile activeProfile_{};

    Abi::abc_model_handle modelHandle_ = 0u;
    Abi::abc_planner_handle plannerHandle_ = 0u;
    Abi::abc_segment_handle segmentHandle_ = 0u;
    Abi::abc_renderer_handle rendererHandle_ = 0u;

    std::atomic<bool> mockMode_{ false };
    std::atomic<bool> fallbackToTraditional_{ true };
    std::atomic<bool> plannerReady_{ false };
    std::atomic<bool> rendererReady_{ false };
    std::atomic<bool> staticTakeoverEngaged_{ false };
    std::atomic<bool> textureProfileLoaded_{ false };
    std::atomic<std::uint32_t> activeCommitmentMs_{ Abi::kCommitment16Ms };
    std::atomic<HumanizerExecutionMode> activeExecutionMode_{ HumanizerExecutionMode::Off };

    // Native 1kHz segment queue & direct-velocity budget (touched exclusively on 1kHz thread).
    std::array<Abi::abc_sample, Abi::kMaxSegmentSamples> segmentSamples_{};
    std::uint64_t segmentSampleCount_ = 0u;
    std::uint64_t segmentSampleCursor_ = 0u;
    std::int64_t sessionClockUs_ = 0;
    std::int64_t lastSubmittedReceiptUs_ = -1;
    double plannerResidualX_ = 0.0;
    double plannerResidualY_ = 0.0;
    double microFollowRemX_ = 0.0;
    double microFollowRemY_ = 0.0;
    double directRemainingX_ = 0.0;
    double directRemainingY_ = 0.0;
    double directRateX_ = 0.0;
    double directRateY_ = 0.0;
    std::uint32_t directVelocityTicksSinceUpdate_ = 0u;
    std::uint32_t tailVelocityTicksSinceUpdate_ = 0u;
    bool softFadeActive_ = false;
    std::uint32_t softFadeElapsedTicks_ = 0u;
    std::uint32_t softFadeZeroTicks_ = 0u;
    std::atomic<bool> softFadeSettled_{ false };
    // Lock-free seqlock snapshot for hot-updated executionMode + staticTakeover (300Hz/UI -> 1kHz).
    struct LiveMotionConfigSnapshot {
        std::atomic<std::uint64_t> seq{ 0u };   // even = stable, odd = writer updating
        std::atomic<std::uint64_t> epoch{ 0u };
        std::atomic<int> executionMode{ static_cast<int>(HumanizerExecutionMode::Off) };
        std::atomic<int> motionMode{ static_cast<int>(HumanizerMotionMode::Off) };
        std::atomic<float> minSpeedDegPerSec{ 18.0f };
        std::atomic<float> alignmentThreshold{ 0.65f };
        std::atomic<float> takeoverFovDeg{ 12.0f };
        std::atomic<bool> microAdjustHandsOff{ true };
        std::atomic<float> microAdjustThresholdDeg{ 0.85f };
    };
    LiveMotionConfigSnapshot liveMotionConfig_{};

    // 1kHz consumer-local copy of live motion config (touched exclusively on 1kHz thread).
    std::uint64_t lastAppliedMotionSeq_ = 0u;
    std::uint64_t consumerMotionEpoch_ = 0u;
    HumanizerExecutionMode consumerExecutionMode_ = HumanizerExecutionMode::Off;
    int consumerMotionMode_ = static_cast<int>(HumanizerMotionMode::Off);
    StaticTakeoverConfig consumerStaticTakeover_{};
    bool forceNativeObservationResubmit_ = false;

    std::atomic<bool> staticPrefixAppliedForTarget_{ false };

    // Deterministic mock/reference 1kHz GRU + Delta-Sigma state (1kHz thread).
    double mockVelX_ = 0.0;
    double mockVelY_ = 0.0;
    double mockAccX_ = 0.0;
    double mockAccY_ = 0.0;
    double mockRemainingX_ = 0.0;
    double mockRemainingY_ = 0.0;
    bool mockLastInsideHitboxStop_ = false;
    std::uint64_t mockTickCounter_ = 0u;

    // Atomic counters for status/telemetry.
    std::atomic<std::uint64_t> macroUpdatesReceived_{ 0u };
    std::atomic<std::uint64_t> microTicksExecuted_{ 0u };
    std::atomic<std::uint64_t> packetsEmitted_{ 0u };
    std::atomic<std::uint64_t> segmentsGenerated_{ 0u };
    std::atomic<std::uint64_t> softFadeCount_{ 0u };
    std::atomic<std::uint64_t> hardResetCount_{ 0u };

    std::string statusMessage_ = "Not initialized";
};

} // namespace OW::Humanizer
