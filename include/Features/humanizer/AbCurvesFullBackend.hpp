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
    std::uint64_t softFadeCount = 0u;
    std::uint64_t hardResetCount = 0u;
    bool staticTakeoverEngaged = false;
    bool lastTickInsideHitboxStop = false;
};

// Full 1kHz ABCurves humanizer backend:
//   - Lock-free wait-free triple-buffered macro command handoff (300Hz L2 -> 1kHz pacer)
//   - Dynamic `abcurves.dll` loading via `AbCurvesLoader` (zero hard link dependency)
//   - Continuous Planner + Static (A->B->C) Initiation-Takeover + 1kHz GRU Delta-Sigma Renderer
//   - Graceful automatic fallback to traditional smoothers when `abcurves.dll` is absent
//   - Built-in deterministic mock/reference 1kHz stub mode for offline unit testing
class AbCurvesFullBackend final : public IHumanizerBackend {
public:
    AbCurvesFullBackend();
    ~AbCurvesFullBackend() override;

    AbCurvesFullBackend(const AbCurvesFullBackend&) = delete;
    AbCurvesFullBackend& operator=(const AbCurvesFullBackend&) = delete;

    // Loads `abcurves.dll` (unless mock mode is explicitly enabled), loads the
    // configured 0.256s texture profile, and creates embedded planner/segment/renderer.
    // Returns true if ready to execute (real DLL or explicit mock mode);
    // returns false when falling back to traditional smoothers.
    bool Initialize(const HumanizerSettings& settings);
    void Shutdown();

    // Enables or disables deterministic mock/reference 1kHz mode for unit tests
    // when `abcurves.dll` is not present. Production default is `false`.
    void SetMockModeForTesting(bool enabled) noexcept;
    bool IsMockModeActive() const noexcept { return mockMode_.load(std::memory_order_acquire); }

    bool IsDllLoaded() const noexcept { return loader_.IsLoaded(); }
    bool IsFallbackToTraditional() const noexcept { return fallbackToTraditional_.load(std::memory_order_acquire); }
    bool IsReadyForExecution() const noexcept { return !IsFallbackToTraditional(); }

    bool ReloadTextureProfile(const std::string& profileName, const std::string& profilesDir);
    bool SetTextureProfile(const MouseTextureProfile& profile);
    MouseTextureProfile ActiveTextureProfile() const;

    // IHumanizerBackend contract
    void UpdateMacroCommand(const HumanizerMacroCommand& cmd) noexcept override;
    bool StepMicroTick(int& outDx, int& outDy, bool& outEmit) noexcept override;
    void OnTransition(HumanizerTransition transition) noexcept override;
    HumanizerBackendStatus GetStatus() const override;

    // Diagnostics snapshot for tests & telemetry.
    MockHumanizerDiagnostics GetMockDiagnostics() const noexcept;

    // Pure helper evaluating the Static (A->B->C) Initiation-Takeover Gate.
    static bool EvaluateStaticTakeoverGate(const HumanizerMacroCommand& cmd) noexcept;

    // Pure helper resampling variable-dt 300Hz camera-residual history onto a true 1kHz (1ms) grid
    // in ABCurves common angular coordinates (+X right, +Y up) before calling abc_prepare_history.
    static std::size_t ResampleInitiationHistoryTo1kHz(
        const HumanizerMacroCommand& cmd,
        std::array<Abi::abc_vec2, Abi::kRawHistorySampleCount>& outRawCommon) noexcept;

private:
    bool CreateNativeObjectsLocked(std::uint32_t commitmentMs, std::uint64_t seed);
    void DestroyNativeObjectsLocked() noexcept;
    bool ApplyTextureProfileToRendererLocked(const MouseTextureProfile& profile);
    void BuildDefaultNeutralProfile(MouseTextureProfile& outProfile) const noexcept;

    // Lock-free wait-free triple-buffer consumer helper (called only on 1kHz thread).
    const HumanizerMacroCommand& AcquireLatestMacroCommand() noexcept;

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

    // Native 1kHz segment queue (touched exclusively on 1kHz thread).
    std::array<Abi::abc_sample, Abi::kMaxSegmentSamples> segmentSamples_{};
    std::uint64_t segmentSampleCount_ = 0u;
    std::uint64_t segmentSampleCursor_ = 0u;
    std::int64_t sessionClockUs_ = 0;
    std::int64_t lastSubmittedReceiptUs_ = -1;
    double plannerResidualX_ = 0.0;
    double plannerResidualY_ = 0.0;
    double microFollowRemX_ = 0.0;
    double microFollowRemY_ = 0.0;
    bool staticPrefixAppliedForTarget_ = false;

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
