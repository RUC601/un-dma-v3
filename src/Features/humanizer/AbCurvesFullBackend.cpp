#include "Features/humanizer/AbCurvesFullBackend.hpp"
#include "Features/humanizer/RawInputTextureCalibrator.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace OW::Humanizer {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kRadToDeg = 180.0 / kPi;

inline double SafeCountsPerRadian(float v) noexcept
{
    return (std::isfinite(v) && v > 1.0f) ? static_cast<double>(v) : 1000.0;
}

inline double SafeFiniteCount(float v) noexcept
{
    return std::isfinite(v) ? static_cast<double>(v) : 0.0;
}

inline double SafeUnitGain(float v) noexcept
{
    return std::isfinite(v) ? static_cast<double>((std::clamp)(v, 0.0f, 1.0f)) : 0.0;
}

inline int ClampEmitCount(double v) noexcept
{
    if (!std::isfinite(v))
        return 0;
    const double rounded = std::round(v);
    return static_cast<int>((std::clamp)(rounded, -127.0, 127.0));
}

inline double SafeDirectHorizonMs(float v) noexcept
{
    return (std::isfinite(v) && v > 0.0f)
        ? (std::clamp)(static_cast<double>(v), 1.0, 50.0)
        : 3.333;
}

// Consumes one bounded 1ms slice from the commanded 300Hz displacement budget.
// Guarantees exact conservation when paced continuously and zero runaway overshoot
// if the 300Hz producer stalls (once remaining hits 0, returns 0 cleanly).
inline double ConsumeDirectBudgetStep(double& remaining, double rate, double maxPerMs) noexcept
{
    if (!std::isfinite(remaining) || !std::isfinite(rate) || std::fabs(remaining) <= 1e-6) {
        remaining = 0.0;
        return 0.0;
    }
    double step = rate;
    if ((remaining > 0.0 && step < 0.0) || (remaining < 0.0 && step > 0.0)) {
        step = remaining;
    }
    if (std::fabs(step) > std::fabs(remaining)) {
        step = remaining;
    }
    step = (std::clamp)(step, -maxPerMs, maxPerMs);
    remaining -= step;
    if (std::fabs(remaining) <= 1e-6) {
        remaining = 0.0;
    }
    return step;
}

} // namespace

AbCurvesFullBackend::AbCurvesFullBackend()
{
    BuildDefaultNeutralProfile(activeProfile_);
}

AbCurvesFullBackend::~AbCurvesFullBackend()
{
    Shutdown();
}

void AbCurvesFullBackend::BuildDefaultNeutralProfile(MouseTextureProfile& outProfile) const noexcept
{
    outProfile = MouseTextureProfile{};
    outProfile.name = "synthetic_default";
    outProfile.coordConvention = "win32_raw_y_down";
    outProfile.loaded = false;
    // Mild synthetic 1kHz micro-cadence profile so the ABCurves Renderer can
    // still initialize cleanly before the user runs the 3s Raw Input calibration.
    for (std::size_t i = 0; i < outProfile.samples.size(); ++i) {
        const std::int16_t dx = (i % 3u == 0u) ? 1 : ((i % 7u == 0u) ? 2 : 0);
        const std::int16_t dy = (i % 5u == 0u) ? 1 : 0;
        outProfile.samples[i] = MouseTextureSample{ dx, dy };
    }
    outProfile.stats.measuredHz = 1000.0;
    outProfile.stats.activeWindowSamples = static_cast<std::uint32_t>(Abi::kRendererProfileSampleCount);
    outProfile.stats.valid = false;
}

void AbCurvesFullBackend::SetMockModeForTesting(bool enabled) noexcept
{
    mockMode_.store(enabled, std::memory_order_release);
    if (enabled) {
        fallbackToTraditional_.store(false, std::memory_order_release);
        plannerReady_.store(true, std::memory_order_release);
        rendererReady_.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        statusMessage_ = "Deterministic 1kHz mock/reference mode active (testing)";
    } else if (!loader_.IsLoaded()) {
        fallbackToTraditional_.store(true, std::memory_order_release);
        plannerReady_.store(false, std::memory_order_release);
        rendererReady_.store(false, std::memory_order_release);
    }
}

std::string AbCurvesFullBackend::FormatReadyStatusMessageLocked() const
{
    const bool hasPlanner = plannerReady_.load(std::memory_order_acquire);
    const bool hasRenderer = rendererReady_.load(std::memory_order_acquire);
    char msg[256] = {};
    if (hasPlanner && hasRenderer) {
        std::snprintf(msg, sizeof(msg),
            "abcurves.dll ABI v%u.%u ready (%u ms planner + 1kHz GRU renderer)",
            loader_.VersionInfo().abi_major,
            loader_.VersionInfo().abi_minor,
            settings_.commitmentMs);
    } else if (hasRenderer) {
        std::snprintf(msg, sizeof(msg),
            "abcurves.dll ABI v%u.%u ready (1kHz GRU renderer-only)",
            loader_.VersionInfo().abi_major,
            loader_.VersionInfo().abi_minor);
    } else if (hasPlanner) {
        std::snprintf(msg, sizeof(msg),
            "abcurves.dll ABI v%u.%u ready (%u ms planner-only)",
            loader_.VersionInfo().abi_major,
            loader_.VersionInfo().abi_minor,
            settings_.commitmentMs);
    } else {
        return "abcurves.dll loaded but neither planner nor renderer initialized";
    }
    return std::string(msg);
}

bool AbCurvesFullBackend::Initialize(const HumanizerSettings& settings, bool createPlanner)
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    DestroyNativeObjectsLocked();
    loader_.Unload();

    settings_ = settings;
    settings_.motionMode = ClampHumanizerMotionMode(settings.motionMode);
    settings_.commitmentMs = NormalizeCommitmentMs(settings.commitmentMs);
    settings_.staticTakeover = NormalizeStaticTakeoverConfig(settings.staticTakeover);
    activeCommitmentMs_.store(settings_.commitmentMs, std::memory_order_release);

    const HumanizerExecutionMode initialExecMode =
        (!createPlanner && settings_.motionMode == static_cast<int>(HumanizerMotionMode::Off))
            ? HumanizerExecutionMode::RendererOnly
            : ExecutionModeFromLegacyMotionMode(settings_.motionMode);
    activeExecutionMode_.store(initialExecMode, std::memory_order_release);
    PublishLiveMotionConfigLocked(initialExecMode, settings_.staticTakeover);
    staticTakeoverEngaged_.store(false, std::memory_order_release);
    staticPrefixAppliedForTarget_.store(false, std::memory_order_release);

    // Load personal 0.256s texture profile from profiles/mouse_texture_<name>.json if available.
    MouseTextureProfile loadedProfile{};
    std::string profileErr;
    if (RawInputTextureCalibrator::LoadProfile(settings_.textureProfileName,
                                               settings_.profilesDirectory,
                                               loadedProfile,
                                               &profileErr)) {
        activeProfile_ = std::move(loadedProfile);
        textureProfileLoaded_.store(true, std::memory_order_release);
    } else {
        BuildDefaultNeutralProfile(activeProfile_);
        textureProfileLoaded_.store(false, std::memory_order_release);
    }

    if (mockMode_.load(std::memory_order_acquire)) {
        fallbackToTraditional_.store(false, std::memory_order_release);
        plannerReady_.store(createPlanner, std::memory_order_release);
        rendererReady_.store(settings_.useGlobalRenderer || !createPlanner, std::memory_order_release);
        statusMessage_ = createPlanner
            ? "Deterministic 1kHz mock/reference mode active (testing)"
            : "Deterministic 1kHz mock/reference renderer-only mode active (testing)";
        return true;
    }

    if (!loader_.Load(settings_.dllPathOverride)) {
        fallbackToTraditional_.store(true, std::memory_order_release);
        plannerReady_.store(false, std::memory_order_release);
        rendererReady_.store(false, std::memory_order_release);
        statusMessage_ = loader_.LastError();
        return false;
    }

    if (!CreateNativeObjectsLocked(settings_.commitmentMs, settings_.rngSeed, createPlanner)) {
        DestroyNativeObjectsLocked();
        fallbackToTraditional_.store(true, std::memory_order_release);
        plannerReady_.store(false, std::memory_order_release);
        rendererReady_.store(false, std::memory_order_release);
        return false;
    }

    fallbackToTraditional_.store(false, std::memory_order_release);
    statusMessage_ = FormatReadyStatusMessageLocked();
    return true;
}

bool AbCurvesFullBackend::EnsurePlannerInitialized(std::uint32_t commitmentMs, std::uint64_t seed)
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    const std::uint32_t normalizedCommit = NormalizeCommitmentMs(commitmentMs);
    if (mockMode_.load(std::memory_order_acquire)) {
        settings_.commitmentMs = normalizedCommit;
        settings_.rngSeed = seed;
        activeCommitmentMs_.store(normalizedCommit, std::memory_order_release);
        plannerReady_.store(true, std::memory_order_release);
        return true;
    }
    if (!loader_.IsLoaded() || !loader_.HasPlannerApi())
        return false;
    if (plannerReady_.load(std::memory_order_acquire) &&
        segmentHandle_ != 0u &&
        settings_.commitmentMs == normalizedCommit &&
        settings_.rngSeed == seed) {
        return true;
    }
    DestroyPlannerObjectsLocked();
    settings_.commitmentMs = normalizedCommit;
    settings_.rngSeed = seed;
    activeCommitmentMs_.store(normalizedCommit, std::memory_order_release);
    if (!CreatePlannerObjectsLocked(normalizedCommit, seed)) {
        DestroyPlannerObjectsLocked();
        plannerReady_.store(false, std::memory_order_release);
        return false;
    }
    fallbackToTraditional_.store(false, std::memory_order_release);
    statusMessage_ = FormatReadyStatusMessageLocked();
    return true;
}

void AbCurvesFullBackend::Shutdown()
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    DestroyNativeObjectsLocked();
    loader_.Unload();
    plannerReady_.store(false, std::memory_order_release);
    rendererReady_.store(false, std::memory_order_release);
    if (!mockMode_.load(std::memory_order_acquire))
        fallbackToTraditional_.store(true, std::memory_order_release);
    statusMessage_ = "Shutdown";
}

bool AbCurvesFullBackend::CreatePlannerObjectsLocked(std::uint32_t commitmentMs, std::uint64_t seed)
{
    const auto& api = loader_.Api();
    if (!loader_.IsLoaded() || !loader_.HasPlannerApi())
        return false;

    const auto errStr = [&]() -> std::string {
        const char* s = api.last_error ? api.last_error() : nullptr;
        return s ? std::string(s) : std::string("unknown ABCurves error");
    };

    if (api.model_load_embedded(commitmentMs, &modelHandle_) != Abi::ABC_OK || modelHandle_ == 0u) {
        statusMessage_ = "abc_model_load_embedded failed: " + errStr();
        return false;
    }

    Abi::abc_planner_options plannerOpts{};
    if (api.planner_options_init(&plannerOpts, sizeof(plannerOpts)) != Abi::ABC_OK) {
        statusMessage_ = "abc_planner_options_init failed: " + errStr();
        return false;
    }
    plannerOpts.seed = seed;
    plannerOpts.initial_position = Abi::abc_vec2{ 0.0, 0.0 };

    if (api.planner_create(modelHandle_, &plannerOpts, &plannerHandle_) != Abi::ABC_OK || plannerHandle_ == 0u) {
        statusMessage_ = "abc_planner_create failed: " + errStr();
        return false;
    }

    Abi::abc_segment_options segOpts{};
    if (api.segment_options_init(&segOpts, sizeof(segOpts)) != Abi::ABC_OK) {
        statusMessage_ = "abc_segment_options_init failed: " + errStr();
        return false;
    }
    segOpts.ordering = Abi::ABC_ORDER_LATEST;
    segOpts.max_age_us = 250000;
    segOpts.inactivity_timeout_us = -1;
    segOpts.observation_capacity = 64u;

    if (api.segment_create(plannerHandle_, &segOpts, &segmentHandle_) != Abi::ABC_OK || segmentHandle_ == 0u) {
        statusMessage_ = "abc_segment_create failed: " + errStr();
        return false;
    }

    segmentSampleCount_ = 0u;
    segmentSampleCursor_ = 0u;
    sessionClockUs_ = 0;
    lastSubmittedReceiptUs_ = -1;
    staticPrefixAppliedForTarget_.store(false, std::memory_order_release);
    plannerReady_.store(true, std::memory_order_release);
    return true;
}

void AbCurvesFullBackend::DestroyPlannerObjectsLocked() noexcept
{
    const auto& api = loader_.Api();
    if (segmentHandle_ && api.segment_destroy) {
        api.segment_destroy(segmentHandle_);
        segmentHandle_ = 0u;
    }
    if (plannerHandle_ && api.planner_destroy) {
        api.planner_destroy(plannerHandle_);
        plannerHandle_ = 0u;
    }
    if (modelHandle_ && api.model_release) {
        api.model_release(modelHandle_);
        modelHandle_ = 0u;
    }
    plannerReady_.store(false, std::memory_order_release);
}

bool AbCurvesFullBackend::CreateNativeObjectsLocked(std::uint32_t commitmentMs,
                                                    std::uint64_t seed,
                                                    bool createPlanner)
{
    const auto& api = loader_.Api();
    if (!loader_.IsLoaded())
        return false;

    bool anyPlannerReady = false;
    if (createPlanner && loader_.HasPlannerApi()) {
        if (CreatePlannerObjectsLocked(commitmentMs, seed)) {
            anyPlannerReady = true;
        } else {
            DestroyPlannerObjectsLocked();
        }
    } else {
        plannerReady_.store(false, std::memory_order_release);
    }

    bool anyRendererReady = false;
    const bool wantRenderer = settings_.useGlobalRenderer || !createPlanner;
    if (wantRenderer && loader_.HasRendererApi()) {
        if (api.renderer_create_embedded(&rendererHandle_) == Abi::ABC_OK && rendererHandle_ != 0u) {
            if (ApplyTextureProfileToRendererLocked(activeProfile_)) {
                rendererReady_.store(true, std::memory_order_release);
                anyRendererReady = true;
            } else {
                api.renderer_destroy(rendererHandle_);
                rendererHandle_ = 0u;
                rendererReady_.store(false, std::memory_order_release);
            }
        } else {
            rendererHandle_ = 0u;
            rendererReady_.store(false, std::memory_order_release);
        }
    } else {
        rendererReady_.store(false, std::memory_order_release);
    }

    segmentSampleCount_ = 0u;
    segmentSampleCursor_ = 0u;
    sessionClockUs_ = 0;
    lastSubmittedReceiptUs_ = -1;
    plannerResidualX_ = 0.0;
    plannerResidualY_ = 0.0;
    microFollowRemX_ = 0.0;
    microFollowRemY_ = 0.0;
    directRemainingX_ = 0.0;
    directRemainingY_ = 0.0;
    directRateX_ = 0.0;
    directRateY_ = 0.0;
    directVelocityTicksSinceUpdate_ = 0u;
    tailVelocityTicksSinceUpdate_ = 0u;
    softFadeActive_ = false;
    softFadeElapsedTicks_ = 0u;
    softFadeZeroTicks_ = 0u;
    softFadeSettled_.store(false, std::memory_order_release);
    staticPrefixAppliedForTarget_.store(false, std::memory_order_release);

    if (!anyPlannerReady && !anyRendererReady) {
        if (statusMessage_.empty()) {
            statusMessage_ = "abcurves.dll failed to initialize planner and renderer";
        }
        return false;
    }
    return true;
}

void AbCurvesFullBackend::DestroyNativeObjectsLocked() noexcept
{
    const auto& api = loader_.Api();
    if (rendererHandle_ && api.renderer_destroy) {
        api.renderer_destroy(rendererHandle_);
        rendererHandle_ = 0u;
    }
    rendererReady_.store(false, std::memory_order_release);
    DestroyPlannerObjectsLocked();
}

bool AbCurvesFullBackend::ApplyTextureProfileToRendererLocked(const MouseTextureProfile& profile)
{
    if (!loader_.IsLoaded() || rendererHandle_ == 0u)
        return false;

    const auto& api = loader_.Api();
    std::array<Abi::abc_report, Abi::kRendererProfileSampleCount> abcProfile{};
    const bool flipY = (profile.coordConvention != "abc_y_up");
    for (std::size_t i = 0; i < Abi::kRendererProfileSampleCount; ++i) {
        const std::int32_t dx = profile.samples[i].dx;
        const std::int32_t dy = flipY ? -static_cast<std::int32_t>(profile.samples[i].dy)
                                      : static_cast<std::int32_t>(profile.samples[i].dy);
        abcProfile[i].dx = static_cast<std::int16_t>((std::clamp)(dx, -32767, 32767));
        abcProfile[i].dy = static_cast<std::int16_t>((std::clamp)(dy, -32767, 32767));
    }

    if (api.renderer_set_profile(rendererHandle_, abcProfile.data(), abcProfile.size()) != Abi::ABC_OK)
        return false;
    if (api.renderer_reset(rendererHandle_, settings_.rngSeed) != Abi::ABC_OK)
        return false;
    return true;
}

bool AbCurvesFullBackend::ReloadTextureProfile(const std::string& profileName, const std::string& profilesDir)
{
    MouseTextureProfile loaded{};
    std::string err;
    if (!RawInputTextureCalibrator::LoadProfile(profileName, profilesDir, loaded, &err))
        return false;
    return SetTextureProfile(loaded);
}

bool AbCurvesFullBackend::SetTextureProfile(const MouseTextureProfile& profile)
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    activeProfile_ = profile;
    textureProfileLoaded_.store(profile.loaded, std::memory_order_release);
    if (loader_.IsLoaded() && rendererHandle_ != 0u) {
        const bool ok = ApplyTextureProfileToRendererLocked(activeProfile_);
        rendererReady_.store(ok, std::memory_order_release);
        return ok;
    }
    return true;
}

MouseTextureProfile AbCurvesFullBackend::ActiveTextureProfile() const
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    return activeProfile_;
}

void AbCurvesFullBackend::PublishLiveMotionConfigLocked(
    HumanizerExecutionMode execMode,
    const StaticTakeoverConfig& staticTakeover) noexcept
{
    const int legacyMode = LegacyMotionModeFromExecutionMode(execMode);
    const std::uint64_t curSeq = liveMotionConfig_.seq.load(std::memory_order_relaxed);
    liveMotionConfig_.seq.store(curSeq + 1u, std::memory_order_relaxed);
    // Prevent payload stores from hoisting ahead of the odd seqlock open marker.
    std::atomic_thread_fence(std::memory_order_release);
    const std::uint64_t nextEpoch = liveMotionConfig_.epoch.load(std::memory_order_relaxed) + 1u;
    liveMotionConfig_.epoch.store(nextEpoch, std::memory_order_relaxed);
    liveMotionConfig_.executionMode.store(static_cast<int>(execMode), std::memory_order_relaxed);
    liveMotionConfig_.motionMode.store(legacyMode, std::memory_order_relaxed);
    liveMotionConfig_.minSpeedDegPerSec.store(staticTakeover.minSpeedDegPerSec, std::memory_order_relaxed);
    liveMotionConfig_.alignmentThreshold.store(staticTakeover.alignmentThreshold, std::memory_order_relaxed);
    liveMotionConfig_.takeoverFovDeg.store(staticTakeover.takeoverFovDeg, std::memory_order_relaxed);
    liveMotionConfig_.microAdjustHandsOff.store(staticTakeover.microAdjustHandsOff, std::memory_order_relaxed);
    liveMotionConfig_.microAdjustThresholdDeg.store(staticTakeover.microAdjustThresholdDeg, std::memory_order_relaxed);
    liveMotionConfig_.seq.store(curSeq + 2u, std::memory_order_release);
}

void AbCurvesFullBackend::PollLiveMotionConfig() noexcept
{
    // Wait-free consistent seqlock read (bounded retries; keeps last consistent snapshot if writer is mid-update).
    for (int attempt = 0; attempt < 4; ++attempt) {
        const std::uint64_t s1 = liveMotionConfig_.seq.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0u)
            continue;
        if (s1 == lastAppliedMotionSeq_)
            return;

        const std::uint64_t epoch = liveMotionConfig_.epoch.load(std::memory_order_relaxed);
        const HumanizerExecutionMode execMode = ClampHumanizerExecutionMode(
            liveMotionConfig_.executionMode.load(std::memory_order_relaxed));
        const int mode = liveMotionConfig_.motionMode.load(std::memory_order_relaxed);
        StaticTakeoverConfig cfg{};
        cfg.minSpeedDegPerSec = liveMotionConfig_.minSpeedDegPerSec.load(std::memory_order_relaxed);
        cfg.alignmentThreshold = liveMotionConfig_.alignmentThreshold.load(std::memory_order_relaxed);
        cfg.takeoverFovDeg = liveMotionConfig_.takeoverFovDeg.load(std::memory_order_relaxed);
        cfg.microAdjustHandsOff = liveMotionConfig_.microAdjustHandsOff.load(std::memory_order_relaxed);
        cfg.microAdjustThresholdDeg = liveMotionConfig_.microAdjustThresholdDeg.load(std::memory_order_relaxed);

        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint64_t s2 = liveMotionConfig_.seq.load(std::memory_order_relaxed);
        if (s1 == s2) {
            const bool modeChanged = (consumerExecutionMode_ != execMode) || (consumerMotionMode_ != mode);
            consumerMotionEpoch_ = epoch;
            consumerExecutionMode_ = execMode;
            consumerMotionMode_ = mode;
            consumerStaticTakeover_ = cfg;
            lastAppliedMotionSeq_ = s1;
            staticTakeoverEngaged_.store(false, std::memory_order_release);
            staticPrefixAppliedForTarget_.store(false, std::memory_order_release);
            if (modeChanged) {
                segmentSampleCount_ = 0u;
                segmentSampleCursor_ = 0u;
                directRemainingX_ = 0.0;
                directRemainingY_ = 0.0;
                directRateX_ = 0.0;
                directRateY_ = 0.0;
                forceNativeObservationResubmit_ = true;
            }
            return;
        }
    }
}

void AbCurvesFullBackend::UpdateExecutionMode(HumanizerExecutionMode execMode,
                                              const StaticTakeoverConfig& staticTakeover)
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    const HumanizerExecutionMode clampedExec = ClampHumanizerExecutionMode(static_cast<int>(execMode));
    const int legacyMode = LegacyMotionModeFromExecutionMode(clampedExec);
    const StaticTakeoverConfig normalizedTakeover = NormalizeStaticTakeoverConfig(staticTakeover);
    const bool modeChanged = (activeExecutionMode_.load(std::memory_order_acquire) != clampedExec) ||
                             (settings_.motionMode != legacyMode);
    const bool takeoverChanged = !(settings_.staticTakeover == normalizedTakeover);
    activeExecutionMode_.store(clampedExec, std::memory_order_release);
    settings_.motionMode = legacyMode;
    settings_.staticTakeover = normalizedTakeover;
    if (modeChanged || takeoverChanged || liveMotionConfig_.epoch.load(std::memory_order_relaxed) == 0u) {
        PublishLiveMotionConfigLocked(clampedExec, normalizedTakeover);
        staticTakeoverEngaged_.store(false, std::memory_order_release);
        staticPrefixAppliedForTarget_.store(false, std::memory_order_release);
    }
}

void AbCurvesFullBackend::UpdateMotionSettings(int motionMode, const StaticTakeoverConfig& staticTakeover)
{
    UpdateExecutionMode(ExecutionModeFromLegacyMotionMode(motionMode), staticTakeover);
}

HumanizerSettings AbCurvesFullBackend::ActiveSettings() const
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    return settings_;
}

void AbCurvesFullBackend::UpdateMacroCommand(const HumanizerMacroCommand& cmd) noexcept
{
    if (cmd.hasTarget || cmd.tailVelocityActive || cmd.directVelocityActive ||
        cmd.transition != HumanizerTransition::SoftFade) {
        softFadeSettled_.store(false, std::memory_order_release);
    }
    macroBuffers_[writerIndex_] = cmd;
    macroBufferEpochs_[writerIndex_] = liveMotionConfig_.epoch.load(std::memory_order_acquire);
    const std::uint32_t published = writerIndex_ | kDirtyBit;
    const std::uint32_t previous = publishedIndex_.exchange(published, std::memory_order_acq_rel);
    writerIndex_ = previous & ~kDirtyBit;
    macroUpdatesReceived_.fetch_add(1u, std::memory_order_relaxed);

    if (cmd.transition != HumanizerTransition::None)
        OnTransition(cmd.transition);
}

const HumanizerMacroCommand& AbCurvesFullBackend::AcquireLatestMacroCommand() noexcept
{
    const std::uint32_t cur = publishedIndex_.load(std::memory_order_acquire);
    if ((cur & kDirtyBit) != 0u) {
        const std::uint32_t prev = publishedIndex_.exchange(readerIndex_, std::memory_order_acq_rel);
        readerIndex_ = prev & ~kDirtyBit;
        hasConsumedMacro_ = true;
    }
    return macroBuffers_[readerIndex_];
}

void AbCurvesFullBackend::OnTransition(HumanizerTransition transition) noexcept
{
    if (transition == HumanizerTransition::None)
        return;

    // HardReset takes priority over a pending SoftFade; never downgrade HardReset to SoftFade.
    std::uint8_t current = pendingTransition_.load(std::memory_order_acquire);
    for (;;) {
        if (current == static_cast<std::uint8_t>(HumanizerTransition::HardReset))
            return;
        const std::uint8_t next = static_cast<std::uint8_t>(transition);
        if (pendingTransition_.compare_exchange_weak(
                current, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
    }
}

bool AbCurvesFullBackend::EvaluateStaticTakeoverGate(const HumanizerMacroCommand& cmd) noexcept
{
    return EvaluateStaticTakeoverGate(cmd, cmd.staticTakeover);
}

bool AbCurvesFullBackend::EvaluateStaticTakeoverGate(const HumanizerMacroCommand& cmd,
                                                     const StaticTakeoverConfig& takeoverCfg) noexcept
{
    if (!cmd.hasTarget)
        return false;

    const StaticTakeoverConfig cfg = NormalizeStaticTakeoverConfig(takeoverCfg);
    const double yawCpr = SafeCountsPerRadian(cmd.yawCountsPerRadian);
    const double pitchCpr = SafeCountsPerRadian(cmd.pitchCountsPerRadian);

    const double targetRadX = static_cast<double>(cmd.targetDeltaCountsX) / yawCpr;
    const double targetRadY = static_cast<double>(cmd.targetDeltaCountsY) / pitchCpr;
    const double targetDistDeg = std::hypot(targetRadX, targetRadY) * kRadToDeg;
    const double targetCountNorm = std::hypot(static_cast<double>(cmd.targetDeltaCountsX),
                                              static_cast<double>(cmd.targetDeltaCountsY));

    if (!std::isfinite(targetDistDeg) || targetCountNorm <= 1e-4)
        return false;
    if (targetDistDeg > static_cast<double>(cfg.takeoverFovDeg))
        return false;
    if (cfg.microAdjustHandsOff && targetDistDeg < static_cast<double>(cfg.microAdjustThresholdDeg))
        return false;

    const std::size_t sampleCount = (std::min)(
        static_cast<std::size_t>(cmd.initiationSampleCount),
        cmd.initiationSamples.size());
    if (sampleCount == 0u)
        return false;

    // Aggregate the recent 50-150ms human A->B initiation history.
    double sumDx = 0.0;
    double sumDy = 0.0;
    std::uint64_t sumDtUs = 0u;
    for (std::size_t i = 0; i < sampleCount; ++i) {
        const auto& s = cmd.initiationSamples[i];
        if (!std::isfinite(s.dxCounts) || !std::isfinite(s.dyCounts))
            continue;
        sumDx += static_cast<double>(s.dxCounts);
        sumDy += static_cast<double>(s.dyCounts);
        sumDtUs += (s.dtUs > 0u) ? static_cast<std::uint64_t>(s.dtUs) : 1000ull;
    }

    if (sumDtUs == 0u)
        return false;

    const double playerRadX = sumDx / yawCpr;
    const double playerRadY = sumDy / pitchCpr;
    const double playerDistDeg = std::hypot(playerRadX, playerRadY) * kRadToDeg;
    const double durationSec = static_cast<double>(sumDtUs) * 1e-6;
    const double speedDegPerSec = (durationSec > 1e-4) ? (playerDistDeg / durationSec) : 0.0;

    if (!std::isfinite(speedDegPerSec) || speedDegPerSec < static_cast<double>(cfg.minSpeedDegPerSec))
        return false;

    const double playerCountNorm = std::hypot(sumDx, sumDy);
    if (playerCountNorm <= 1e-4)
        return false;

    const double alignment = (sumDx * static_cast<double>(cmd.targetDeltaCountsX) +
                              sumDy * static_cast<double>(cmd.targetDeltaCountsY)) /
                             (playerCountNorm * targetCountNorm);
    if (!std::isfinite(alignment) || alignment < static_cast<double>(cfg.alignmentThreshold))
        return false;

    return true;
}

void AbCurvesFullBackend::ResetNativeSession() noexcept
{
    std::unique_lock<std::mutex> lock(lifecycleMutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        // Lifecycle operation (Initialize/Shutdown/SetTextureProfile) is in progress;
        // re-arm HardReset so the 1kHz thread completes the reset on the next free tick.
        OnTransition(HumanizerTransition::HardReset);
        return;
    }
    if (!loader_.IsLoaded())
        return;
    const auto& api = loader_.Api();
    if (segmentHandle_ && api.segment_reset_session)
        api.segment_reset_session(segmentHandle_);
    if (plannerHandle_) {
        if (api.planner_reset_session)
            api.planner_reset_session(plannerHandle_);
        else if (api.planner_reset)
            api.planner_reset(plannerHandle_, settings_.rngSeed);
    }
    if (rendererHandle_ && api.renderer_reset)
        api.renderer_reset(rendererHandle_, settings_.rngSeed);

    segmentSampleCount_ = 0u;
    segmentSampleCursor_ = 0u;
    sessionClockUs_ = 0;
    lastSubmittedReceiptUs_ = -1;
    plannerResidualX_ = 0.0;
    plannerResidualY_ = 0.0;
    microFollowRemX_ = 0.0;
    microFollowRemY_ = 0.0;
    directRemainingX_ = 0.0;
    directRemainingY_ = 0.0;
    directRateX_ = 0.0;
    directRateY_ = 0.0;
    directVelocityTicksSinceUpdate_ = 0u;
    tailVelocityTicksSinceUpdate_ = 0u;
    softFadeActive_ = false;
    softFadeElapsedTicks_ = 0u;
    softFadeZeroTicks_ = 0u;
    softFadeSettled_.store(false, std::memory_order_release);
    staticPrefixAppliedForTarget_.store(false, std::memory_order_release);
}

void AbCurvesFullBackend::ApplyPendingTransition(HumanizerTransition transition) noexcept
{
    if (transition == HumanizerTransition::SoftFade) {
        // CRITICAL: NEVER hard-reset the GRU hidden state on SoftFade / inside-hitbox stop.
        // Drop queued future planner steps and direct budgets so we feed zero error smoothly
        // through the live persistent GRU renderer for a 20-30ms decay window, then auto-disarm.
        softFadeCount_.fetch_add(1u, std::memory_order_relaxed);
        segmentSampleCount_ = 0u;
        segmentSampleCursor_ = 0u;
        mockRemainingX_ = 0.0;
        mockRemainingY_ = 0.0;
        directRemainingX_ = 0.0;
        directRemainingY_ = 0.0;
        directRateX_ = 0.0;
        directRateY_ = 0.0;
        directVelocityTicksSinceUpdate_ = 0u;
        tailVelocityTicksSinceUpdate_ = 0u;
        softFadeActive_ = true;
        softFadeElapsedTicks_ = 0u;
        softFadeZeroTicks_ = 0u;
        softFadeSettled_.store(false, std::memory_order_release);
        return;
    }

    if (transition == HumanizerTransition::HardReset) {
        hardResetCount_.fetch_add(1u, std::memory_order_relaxed);
        staticTakeoverEngaged_.store(false, std::memory_order_release);
        staticPrefixAppliedForTarget_.store(false, std::memory_order_release);
        mockVelX_ = 0.0;
        mockVelY_ = 0.0;
        mockAccX_ = 0.0;
        mockAccY_ = 0.0;
        mockRemainingX_ = 0.0;
        mockRemainingY_ = 0.0;
        directRemainingX_ = 0.0;
        directRemainingY_ = 0.0;
        directRateX_ = 0.0;
        directRateY_ = 0.0;
        directVelocityTicksSinceUpdate_ = 0u;
        mockLastInsideHitboxStop_ = false;
        tailVelocityTicksSinceUpdate_ = 0u;
        softFadeActive_ = false;
        softFadeElapsedTicks_ = 0u;
        softFadeZeroTicks_ = 0u;
        softFadeSettled_.store(false, std::memory_order_release);
        ResetNativeSession();
    }
}

std::size_t AbCurvesFullBackend::ResampleInitiationHistoryTo1kHz(
    const HumanizerMacroCommand& cmd,
    std::array<Abi::abc_vec2, Abi::kRawHistorySampleCount>& outRawCommon) noexcept
{
    outRawCommon.fill(Abi::abc_vec2{ 0.0, 0.0 });
    const double yawCpr = SafeCountsPerRadian(cmd.yawCountsPerRadian);
    const double pitchCpr = SafeCountsPerRadian(cmd.pitchCountsPerRadian);
    const std::size_t n = (std::min)(
        (std::min)(static_cast<std::size_t>(cmd.initiationSampleCount), Abi::kRawHistorySampleCount),
        cmd.initiationSamples.size());
    if (n == 0u)
        return 0u;

    // Distribute each variable-dt (typically ~3.3ms / 300Hz) camera-residual sample
    // uniformly across its exact 1ms (1kHz) duration buckets, right-aligned to the
    // most recent 64ms tail expected by abc_prepare_history.
    std::size_t writeFromEnd = 0u;
    for (std::size_t rev = 0; rev < n && writeFromEnd < Abi::kRawHistorySampleCount; ++rev) {
        const auto& s = cmd.initiationSamples[n - 1u - rev];
        if (!std::isfinite(s.dxCounts) || !std::isfinite(s.dyCounts))
            continue;
        const std::uint32_t dtUs = (s.dtUs > 0u) ? s.dtUs : 1000u;
        const std::size_t slots = static_cast<std::size_t>(
            (std::clamp)(static_cast<int>(std::llround(static_cast<double>(dtUs) / 1000.0)), 1, 32));
        const double invSlots = 1.0 / static_cast<double>(slots);
        const double radXPerMs = (static_cast<double>(s.dxCounts) / yawCpr) * invSlots;
        // Invert Y: V3 (+Y down) -> ABCurves (+Y up).
        const double radYPerMs = (-static_cast<double>(s.dyCounts) / pitchCpr) * invSlots;
        const Abi::abc_vec2 perMsCommon{
            radXPerMs / Abi::kCommonRadiansPerCount,
            radYPerMs / Abi::kCommonRadiansPerCount
        };
        for (std::size_t k = 0; k < slots && writeFromEnd < Abi::kRawHistorySampleCount; ++k) {
            const std::size_t idx = Abi::kRawHistorySampleCount - 1u - writeFromEnd;
            outRawCommon[idx] = perMsCommon;
            ++writeFromEnd;
        }
    }
    return writeFromEnd;
}

bool AbCurvesFullBackend::PrepareAndReinitializeStaticPrefix(const HumanizerMacroCommand& cmd) noexcept
{
    if (!loader_.IsLoaded() || plannerHandle_ == 0u || segmentHandle_ == 0u)
        return false;

    const auto& api = loader_.Api();
    if (!api.prepare_history || !api.planner_reinitialize)
        return false;

    std::array<Abi::abc_vec2, Abi::kRawHistorySampleCount> rawCommon{};
    if (ResampleInitiationHistoryTo1kHz(cmd, rawCommon) == 0u)
        return false;

    std::array<Abi::abc_vec2, Abi::kPreparedHistorySampleCount> prepared{};
    Abi::abc_vec2 filteredAnchor{ 0.0, 0.0 };
    if (api.prepare_history(rawCommon.data(), rawCommon.size(), Abi::abc_vec2{ 0.0, 0.0 },
                            prepared.data(), prepared.size(), &filteredAnchor) != Abi::ABC_OK) {
        return false;
    }

    Abi::abc_planner_options opts{};
    if (api.planner_options_init(&opts, sizeof(opts)) != Abi::ABC_OK)
        return false;
    opts.seed = settings_.rngSeed;
    opts.initial_position = filteredAnchor;
    opts.history = prepared.data();
    opts.history_count = prepared.size();

    if (api.planner_reinitialize(plannerHandle_, &opts) != Abi::ABC_OK)
        return false;
    if (api.segment_reset_session)
        api.segment_reset_session(segmentHandle_);

    segmentSampleCount_ = 0u;
    segmentSampleCursor_ = 0u;
    sessionClockUs_ = 0;
    lastSubmittedReceiptUs_ = -1;
    return true;
}

bool AbCurvesFullBackend::StepMicroTick(int& outDx, int& outDy, bool& outEmit) noexcept
{
    outDx = 0;
    outDy = 0;
    outEmit = false;

    PollLiveMotionConfig();

    const auto pending = static_cast<HumanizerTransition>(
        pendingTransition_.exchange(0u, std::memory_order_acq_rel));
    if (pending != HumanizerTransition::None)
        ApplyPendingTransition(pending);

    if (fallbackToTraditional_.load(std::memory_order_acquire))
        return false;

    if (consumerMotionEpoch_ > 0u &&
        consumerExecutionMode_ == HumanizerExecutionMode::Off) {
        return false;
    }

    const HumanizerMacroCommand& cmd = AcquireLatestMacroCommand();
    microTicksExecuted_.fetch_add(1u, std::memory_order_relaxed);

    if (!hasConsumedMacro_)
        return true;

    if (mockMode_.load(std::memory_order_acquire))
        return StepMockReference(cmd, outDx, outDy, outEmit);

    return StepNativeAbCurves(cmd, outDx, outDy, outEmit);
}

bool AbCurvesFullBackend::StepNativeAbCurves(const HumanizerMacroCommand& cmd,
                                             int& outDx,
                                             int& outDy,
                                             bool& outEmit) noexcept
{
    // Non-blocking lock against Initialize/Shutdown/SetTextureProfile to guarantee
    // zero UAF on native handles or abcurves.dll without ever stalling the 1kHz thread.
    std::unique_lock<std::mutex> lifecycleLock(lifecycleMutex_, std::try_to_lock);
    if (!lifecycleLock.owns_lock())
        return true;

    if (!loader_.IsLoaded())
        return false;

    const auto& api = loader_.Api();
    const bool hasRenderer = (rendererHandle_ != 0u && rendererReady_.load(std::memory_order_acquire));
    const bool hasPlanner = (segmentHandle_ != 0u && plannerReady_.load(std::memory_order_acquire));
    if (!hasRenderer && !hasPlanner)
        return false;

    const double yawCpr = SafeCountsPerRadian(cmd.yawCountsPerRadian);
    const double pitchCpr = SafeCountsPerRadian(cmd.pitchCountsPerRadian);
    const double gain = SafeUnitGain(cmd.intentGain) * SafeUnitGain(cmd.reversalEaseScale);

    // Lossless 1kHz continuous tail velocity channel (PostKill / TrackingRelease / PostFire):
    // Feeds exact 1ms velocity slices (counts/ms) directly into the persistent GRU renderer
    // (or Delta-Sigma fallback) without 300Hz overwrite truncation or ABC_TARGET_UNAVAILABLE.
    if (cmd.tailVelocityActive) {
        softFadeActive_ = false;
        softFadeElapsedTicks_ = 0u;
        softFadeZeroTicks_ = 0u;
        softFadeSettled_.store(false, std::memory_order_release);
        mockLastInsideHitboxStop_ = false;
        segmentSampleCount_ = 0u;
        segmentSampleCursor_ = 0u;
        microFollowRemX_ = 0.0;
        microFollowRemY_ = 0.0;
        directRemainingX_ = 0.0;
        directRemainingY_ = 0.0;
        directRateX_ = 0.0;
        directRateY_ = 0.0;

        if (cmd.commandSeq != lastConsumedSeq_) {
            lastConsumedSeq_ = cmd.commandSeq;
            tailVelocityTicksSinceUpdate_ = 0u;
        }
        ++tailVelocityTicksSinceUpdate_;
        const std::uint32_t maxHoldTicks = static_cast<std::uint32_t>(
            (std::clamp)(std::isfinite(cmd.tailHoldTimeoutMs) ? cmd.tailHoldTimeoutMs : 20.0f, 4.0f, 100.0f));
        const bool withinHold = (tailVelocityTicksSinceUpdate_ <= maxHoldTicks);
        const double stepX = withinHold
            ? (std::clamp)(SafeFiniteCount(cmd.tailVelCountsPerMsX) * gain, -24.0, 24.0)
            : 0.0;
        const double stepY = withinHold
            ? (std::clamp)(SafeFiniteCount(cmd.tailVelCountsPerMsY) * gain, -24.0, 24.0)
            : 0.0;

        if (hasRenderer) {
            Abi::abc_report rep{ 0, 0 };
            // Invert Y into ABCurves (X right, Y up), invert back to V3 (X right, Y down).
            if (api.renderer_step(rendererHandle_, Abi::abc_vec2{ stepX, -stepY }, &rep) == Abi::ABC_OK) {
                outDx = (std::clamp)(static_cast<int>(rep.dx), -32767, 32767);
                outDy = (std::clamp)(-static_cast<int>(rep.dy), -32767, 32767);
                outEmit = (outDx != 0 || outDy != 0);
                if (outEmit)
                    packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);
            }
        } else {
            plannerResidualX_ += stepX;
            plannerResidualY_ += stepY;
            outDx = ClampEmitCount(plannerResidualX_);
            outDy = ClampEmitCount(plannerResidualY_);
            plannerResidualX_ -= static_cast<double>(outDx);
            plannerResidualY_ -= static_cast<double>(outDy);
            outEmit = (outDx != 0 || outDy != 0);
            if (outEmit)
                packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);
        }
        return true;
    }

    // Inside-hitbox stop or explicit SoftFade decay:
    // NEVER reset the GRU renderer! Feed bounded 1ms micro-follow slices (when inside hitbox)
    // or zero input (during SoftFade 20-30ms decay window) until output settles to zero.
    if (cmd.insideHitboxStop || !cmd.hasTarget) {
        directRemainingX_ = 0.0;
        directRemainingY_ = 0.0;
        directRateX_ = 0.0;
        directRateY_ = 0.0;
        if (cmd.hasTarget) {
            // Active target inside-hitbox stop is NOT a pacer-disarming SoftFade.
            softFadeActive_ = false;
            softFadeElapsedTicks_ = 0u;
            softFadeZeroTicks_ = 0u;
            softFadeSettled_.store(false, std::memory_order_release);
        } else if (softFadeActive_ && softFadeSettled_.load(std::memory_order_acquire)) {
            outDx = 0;
            outDy = 0;
            outEmit = false;
            return true;
        }

        if (cmd.insideHitboxStop && !mockLastInsideHitboxStop_) {
            softFadeCount_.fetch_add(1u, std::memory_order_relaxed);
            segmentSampleCount_ = 0u;
            segmentSampleCursor_ = 0u;
        }
        mockLastInsideHitboxStop_ = cmd.insideHitboxStop;

        if (cmd.commandSeq != lastConsumedSeq_) {
            lastConsumedSeq_ = cmd.commandSeq;
            microFollowRemX_ = (cmd.insideHitboxStop && !softFadeActive_)
                ? SafeFiniteCount(cmd.microFollowCountsX) * gain : 0.0;
            microFollowRemY_ = (cmd.insideHitboxStop && !softFadeActive_)
                ? SafeFiniteCount(cmd.microFollowCountsY) * gain : 0.0;
        }
        if (!cmd.insideHitboxStop || softFadeActive_) {
            microFollowRemX_ = 0.0;
            microFollowRemY_ = 0.0;
        }

        // Convert remaining 300Hz-frame micro-follow error into a bounded 1ms step (~4ms horizon).
        constexpr double kMicroFollowStepAlpha = 0.25;
        const double stepX = (std::clamp)(microFollowRemX_ * kMicroFollowStepAlpha, -8.0, 8.0);
        const double stepY = (std::clamp)(microFollowRemY_ * kMicroFollowStepAlpha, -8.0, 8.0);
        const bool hasMicroFollow = (std::fabs(stepX) > 1e-6 || std::fabs(stepY) > 1e-6);

        if (hasRenderer) {
            Abi::abc_report rep{ 0, 0 };
            // Invert Y into ABCurves (X right, Y up), invert back to V3 (X right, Y down).
            const Abi::abc_vec2 intent{ stepX, -stepY };
            if (api.renderer_step(rendererHandle_, intent, &rep) == Abi::ABC_OK) {
                outDx = (std::clamp)(static_cast<int>(rep.dx), -32767, 32767);
                outDy = (std::clamp)(-static_cast<int>(rep.dy), -32767, 32767);
                if (hasMicroFollow) {
                    microFollowRemX_ -= stepX;
                    microFollowRemY_ -= stepY;
                }
                outEmit = (outDx != 0 || outDy != 0);
                if (outEmit)
                    packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);
            }
        } else if (std::hypot(stepX, stepY) > 1e-4) {
            // Planner-only Delta-Sigma fallback when global GRU renderer is disabled.
            plannerResidualX_ += stepX;
            plannerResidualY_ += stepY;
            outDx = ClampEmitCount(plannerResidualX_);
            outDy = ClampEmitCount(plannerResidualY_);
            plannerResidualX_ -= static_cast<double>(outDx);
            plannerResidualY_ -= static_cast<double>(outDy);
            microFollowRemX_ -= stepX;
            microFollowRemY_ -= stepY;
            outEmit = (outDx != 0 || outDy != 0);
            if (outEmit)
                packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);
        }

        // Advance explicit SoftFade 20-30ms zero-input GRU decay window and mark settled
        // once output reaches zero so MicroTickOutputPacer auto-disarms cleanly.
        if (softFadeActive_ && !cmd.hasTarget) {
            ++softFadeElapsedTicks_;
            if (!outEmit) {
                ++softFadeZeroTicks_;
            } else {
                softFadeZeroTicks_ = 0u;
            }
            constexpr std::uint32_t kSoftFadeMinWindowTicks = 20u;
            constexpr std::uint32_t kSoftFadeZeroSettleTicks = 5u;
            constexpr std::uint32_t kSoftFadeMaxWindowTicks = 30u;
            constexpr std::uint32_t kSoftFadeHardCapTicks = 35u;
            if ((softFadeElapsedTicks_ >= kSoftFadeMinWindowTicks &&
                 softFadeZeroTicks_ >= kSoftFadeZeroSettleTicks) ||
                (softFadeElapsedTicks_ >= kSoftFadeMaxWindowTicks && !outEmit) ||
                softFadeElapsedTicks_ >= kSoftFadeHardCapTicks) {
                // Only publish settled=true if no newer macro command was concurrently
                // published into the triple buffer while this SoftFade tick executed.
                if ((publishedIndex_.load(std::memory_order_acquire) & kDirtyBit) == 0u) {
                    plannerResidualX_ = 0.0;
                    plannerResidualY_ = 0.0;
                    softFadeSettled_.store(true, std::memory_order_release);
                }
            }
        }
        return true;
    }

    softFadeActive_ = false;
    softFadeElapsedTicks_ = 0u;
    softFadeZeroTicks_ = 0u;
    softFadeSettled_.store(false, std::memory_order_release);
    mockLastInsideHitboxStop_ = false;

    const bool producerEpochCurrent = (consumerMotionEpoch_ <= macroBufferEpochs_[readerIndex_]);

    // Decoupled DirectVelocity1kHz / RendererOnly channel:
    // Streams bounded 1ms slices of a 300Hz rule planner's displacement budget directly
    // into `abc_renderer_step` (never requires ABC_CAP_PLANNER or segmentHandle_).
    const bool useDirectVelocity =
        cmd.directVelocityActive ||
        cmd.channelMode == HumanizerChannelMode::DirectVelocity1kHz ||
        consumerExecutionMode_ == HumanizerExecutionMode::RendererOnly;
    if (useDirectVelocity) {
        segmentSampleCount_ = 0u;
        segmentSampleCursor_ = 0u;
        microFollowRemX_ = 0.0;
        microFollowRemY_ = 0.0;

        if (cmd.staticTakeoverGateOwnedByProducer) {
            const bool producerEngaged = cmd.staticTakeoverEngaged && producerEpochCurrent;
            if (!producerEngaged) {
                staticTakeoverEngaged_.store(false, std::memory_order_release);
                directRemainingX_ = 0.0;
                directRemainingY_ = 0.0;
                directRateX_ = 0.0;
                directRateY_ = 0.0;
                if (hasRenderer) {
                    Abi::abc_report rep{ 0, 0 };
                    api.renderer_step(rendererHandle_, Abi::abc_vec2{ 0.0, 0.0 }, &rep);
                }
                return true;
            }
            staticTakeoverEngaged_.store(true, std::memory_order_release);
        } else {
            staticTakeoverEngaged_.store(false, std::memory_order_release);
        }
        staticPrefixAppliedForTarget_.store(false, std::memory_order_release);
        lastObservedTargetKey_ = cmd.targetKey;

        if (cmd.commandSeq != lastConsumedSeq_) {
            lastConsumedSeq_ = cmd.commandSeq;
            directVelocityTicksSinceUpdate_ = 0u;
            const double horizonMs = SafeDirectHorizonMs(cmd.directTickDurationMs);
            directRemainingX_ = SafeFiniteCount(cmd.directDeltaCountsX) * gain;
            directRemainingY_ = SafeFiniteCount(cmd.directDeltaCountsY) * gain;
            directRateX_ = directRemainingX_ / horizonMs;
            directRateY_ = directRemainingY_ / horizonMs;
        }
        ++directVelocityTicksSinceUpdate_;

        constexpr double kMaxDirectStepPerMs = 64.0;
        const double stepX = ConsumeDirectBudgetStep(directRemainingX_, directRateX_, kMaxDirectStepPerMs);
        const double stepY = ConsumeDirectBudgetStep(directRemainingY_, directRateY_, kMaxDirectStepPerMs);

        if (hasRenderer) {
            Abi::abc_report rep{ 0, 0 };
            // Invert Y into ABCurves (X right, Y up), invert back to V3 (X right, Y down).
            if (api.renderer_step(rendererHandle_, Abi::abc_vec2{ stepX, -stepY }, &rep) == Abi::ABC_OK) {
                outDx = (std::clamp)(static_cast<int>(rep.dx), -32767, 32767);
                outDy = (std::clamp)(-static_cast<int>(rep.dy), -32767, 32767);
                outEmit = (outDx != 0 || outDy != 0);
                if (outEmit)
                    packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);
            }
        } else {
            plannerResidualX_ = (std::clamp)(plannerResidualX_ + stepX, -127.0, 127.0);
            plannerResidualY_ = (std::clamp)(plannerResidualY_ + stepY, -127.0, 127.0);
            outDx = ClampEmitCount(plannerResidualX_);
            outDy = ClampEmitCount(plannerResidualY_);
            plannerResidualX_ -= static_cast<double>(outDx);
            plannerResidualY_ -= static_cast<double>(outDy);
            outEmit = (outDx != 0 || outDy != 0);
            if (outEmit)
                packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);
        }
        return true;
    }

    if (!hasPlanner)
        return false;

    directRemainingX_ = 0.0;
    directRemainingY_ = 0.0;
    directRateX_ = 0.0;
    directRateY_ = 0.0;

    const HumanizerTaskMode effectiveTaskMode = (consumerMotionEpoch_ > 0u)
        ? (consumerExecutionMode_ == HumanizerExecutionMode::NeuralStaticTakeover
            ? HumanizerTaskMode::StaticTakeover
            : HumanizerTaskMode::Continuous)
        : cmd.taskMode;
    const StaticTakeoverConfig& effectiveTakeover =
        (!producerEpochCurrent)
            ? consumerStaticTakeover_
            : cmd.staticTakeover;

    // Static (A->B->C) initiation-takeover gate check.
    // Single-source 300Hz ownership: when `staticTakeoverGateOwnedByProducer` is true,
    // trust `cmd.staticTakeoverEngaged` directly without re-evaluating speed/alignment,
    // while still applying `abc_prepare_history` + `abc_planner_reinitialize` on the
    // 0->1 engagement edge per target.
    if (effectiveTaskMode == HumanizerTaskMode::StaticTakeover) {
        if (cmd.targetKey != lastObservedTargetKey_) {
            staticTakeoverEngaged_.store(false, std::memory_order_release);
            staticPrefixAppliedForTarget_.store(false, std::memory_order_release);
            lastObservedTargetKey_ = cmd.targetKey;
        }
        if (cmd.staticTakeoverGateOwnedByProducer) {
            const bool producerEngaged = cmd.staticTakeoverEngaged && producerEpochCurrent;
            if (!producerEngaged) {
                staticTakeoverEngaged_.store(false, std::memory_order_release);
                staticPrefixAppliedForTarget_.store(false, std::memory_order_release);
                // Keep persistent GRU alive with zero error (never hard-reset!).
                if (hasRenderer) {
                    Abi::abc_report rep{ 0, 0 };
                    api.renderer_step(rendererHandle_, Abi::abc_vec2{ 0.0, 0.0 }, &rep);
                }
                return true;
            }
            if (!staticTakeoverEngaged_.load(std::memory_order_acquire)) {
                staticTakeoverEngaged_.store(true, std::memory_order_release);
            }
            if (!staticPrefixAppliedForTarget_.load(std::memory_order_acquire)) {
                if (cmd.initiationSampleCount > 0u) {
                    PrepareAndReinitializeStaticPrefix(cmd);
                }
                staticPrefixAppliedForTarget_.store(true, std::memory_order_release);
            }
        } else if (!staticTakeoverEngaged_.load(std::memory_order_acquire)) {
            const bool engaged = (cmd.staticTakeoverEngaged && producerEpochCurrent) ||
                EvaluateStaticTakeoverGate(cmd, effectiveTakeover);
            if (!engaged) {
                // Hands-off until player initiates a qualifying A->B gesture.
                // Keep persistent GRU alive with zero error (never hard-reset!).
                if (hasRenderer) {
                    Abi::abc_report rep{ 0, 0 };
                    api.renderer_step(rendererHandle_, Abi::abc_vec2{ 0.0, 0.0 }, &rep);
                }
                return true;
            }
            staticTakeoverEngaged_.store(true, std::memory_order_release);
            if (!staticPrefixAppliedForTarget_.load(std::memory_order_acquire)) {
                if (cmd.initiationSampleCount > 0u) {
                    PrepareAndReinitializeStaticPrefix(cmd);
                }
                staticPrefixAppliedForTarget_.store(true, std::memory_order_release);
            }
        }
    } else {
        staticTakeoverEngaged_.store(false, std::memory_order_release);
        staticPrefixAppliedForTarget_.store(false, std::memory_order_release);
        lastObservedTargetKey_ = cmd.targetKey;
    }

    // Submit fresh macro observation to SegmentController whenever commandSeq advances
    // or a live motion-mode hot-switch flushed queued segments.
    if (cmd.commandSeq != lastConsumedSeq_ || forceNativeObservationResubmit_) {
        lastConsumedSeq_ = cmd.commandSeq;
        forceNativeObservationResubmit_ = false;
        const double targetRadX = SafeFiniteCount(cmd.targetDeltaCountsX) / yawCpr;
        const double targetRadY = -SafeFiniteCount(cmd.targetDeltaCountsY) / pitchCpr;
        const double commonX = targetRadX / Abi::kCommonRadiansPerCount;
        const double commonY = targetRadY / Abi::kCommonRadiansPerCount;

        const std::int64_t receiptUs = (std::max)(sessionClockUs_, lastSubmittedReceiptUs_ + 1);
        Abi::abc_target_observation obs{};
        obs.struct_size = sizeof(obs);
        obs.kind = Abi::ABC_TARGET_RELATIVE;
        obs.availability = Abi::ABC_TARGET_AVAILABLE;
        obs.reserved = 0u;
        obs.capture_time_us = receiptUs;
        obs.receipt_time_us = receiptUs;
        obs.value = Abi::abc_vec2{ commonX, commonY };

        if (api.segment_submit_observation(segmentHandle_, &obs) == Abi::ABC_OK)
            lastSubmittedReceiptUs_ = receiptUs;
    }

    // Pull next committed segment (8 / 16 / 32 samples) when current buffer is drained.
    if (segmentSampleCursor_ >= segmentSampleCount_) {
        Abi::abc_segment_metadata meta{};
        meta.struct_size = sizeof(meta);
        std::uint64_t written = 0u;
        const Abi::abc_status st = api.segment_next(
            segmentHandle_,
            segmentSamples_.data(),
            segmentSamples_.size(),
            &written,
            &meta);
        if (st != Abi::ABC_OK || written == 0u) {
            // Recover planner session if a numerical fault occurred; keep renderer alive.
            if (api.segment_reset_session)
                api.segment_reset_session(segmentHandle_);
            segmentSampleCount_ = 0u;
            segmentSampleCursor_ = 0u;
            return true;
        }
        segmentSampleCount_ = (std::min)(written, static_cast<std::uint64_t>(segmentSamples_.size()));
        segmentSampleCursor_ = 0u;
        segmentsGenerated_.fetch_add(1u, std::memory_order_relaxed);
    }

    const Abi::abc_sample& sample = segmentSamples_[segmentSampleCursor_++];
    sessionClockUs_ = (std::max)(sessionClockUs_ + 1000, sample.timestamp_us);

    // Convert ABCurves common angular displacement -> V3 linear native counts per axis.
    const double rawDispX = std::isfinite(sample.displacement.x) ? sample.displacement.x : 0.0;
    const double rawDispY = std::isfinite(sample.displacement.y) ? sample.displacement.y : 0.0;
    const double dispRadX = rawDispX * Abi::kCommonRadiansPerCount;
    const double dispRadY = rawDispY * Abi::kCommonRadiansPerCount; // +Y up
    const double nativeIntentX = dispRadX * yawCpr * gain;
    const double nativeIntentYUp = dispRadY * pitchCpr * gain;

    if (rendererHandle_ != 0u && rendererReady_.load(std::memory_order_acquire)) {
        Abi::abc_report rep{ 0, 0 };
        if (api.renderer_step(rendererHandle_, Abi::abc_vec2{ nativeIntentX, nativeIntentYUp }, &rep) == Abi::ABC_OK) {
            outDx = (std::clamp)(static_cast<int>(rep.dx), -32767, 32767);
            outDy = (std::clamp)(-static_cast<int>(rep.dy), -32767, 32767); // Convert ABCurves Y-up -> V3 Y-down
            outEmit = (outDx != 0 || outDy != 0);
            if (outEmit)
                packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);
            return true;
        }
    }

    // Planner-only Delta-Sigma fallback if renderer was disabled.
    const double clampedIntentX = std::isfinite(nativeIntentX)
        ? (std::clamp)(nativeIntentX, -127.0, 127.0) : 0.0;
    const double clampedIntentY = std::isfinite(nativeIntentYUp)
        ? (std::clamp)(-nativeIntentYUp, -127.0, 127.0) : 0.0;
    plannerResidualX_ = (std::clamp)(plannerResidualX_ + clampedIntentX, -127.0, 127.0);
    plannerResidualY_ = (std::clamp)(plannerResidualY_ + clampedIntentY, -127.0, 127.0);
    outDx = ClampEmitCount(plannerResidualX_);
    outDy = ClampEmitCount(plannerResidualY_);
    plannerResidualX_ -= static_cast<double>(outDx);
    plannerResidualY_ -= static_cast<double>(outDy);
    outEmit = (outDx != 0 || outDy != 0);
    if (outEmit)
        packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

bool AbCurvesFullBackend::StepMockReference(const HumanizerMacroCommand& cmd,
                                            int& outDx,
                                            int& outDy,
                                            bool& outEmit) noexcept
{
    ++mockTickCounter_;
    const double gain = SafeUnitGain(cmd.intentGain) * SafeUnitGain(cmd.reversalEaseScale);

    // Lossless 1kHz continuous tail velocity channel (matches native persistent GRU path).
    if (cmd.tailVelocityActive) {
        softFadeActive_ = false;
        softFadeElapsedTicks_ = 0u;
        softFadeZeroTicks_ = 0u;
        softFadeSettled_.store(false, std::memory_order_release);
        mockLastInsideHitboxStop_ = false;
        mockRemainingX_ = 0.0;
        mockRemainingY_ = 0.0;
        microFollowRemX_ = 0.0;
        microFollowRemY_ = 0.0;
        directRemainingX_ = 0.0;
        directRemainingY_ = 0.0;
        directRateX_ = 0.0;
        directRateY_ = 0.0;

        if (cmd.commandSeq != lastConsumedSeq_) {
            lastConsumedSeq_ = cmd.commandSeq;
            tailVelocityTicksSinceUpdate_ = 0u;
        }
        ++tailVelocityTicksSinceUpdate_;
        const std::uint32_t maxHoldTicks = static_cast<std::uint32_t>(
            (std::clamp)(std::isfinite(cmd.tailHoldTimeoutMs) ? cmd.tailHoldTimeoutMs : 20.0f, 4.0f, 100.0f));
        const bool withinHold = (tailVelocityTicksSinceUpdate_ <= maxHoldTicks);
        const double stepX = withinHold
            ? (std::clamp)(SafeFiniteCount(cmd.tailVelCountsPerMsX) * gain, -24.0, 24.0)
            : 0.0;
        const double stepY = withinHold
            ? (std::clamp)(SafeFiniteCount(cmd.tailVelCountsPerMsY) * gain, -24.0, 24.0)
            : 0.0;

        // Unity DC-gain first-order mock GRU filter preserves 100% of continuous tail integral.
        constexpr double kGruTailAlpha = 0.35;
        mockVelX_ = mockVelX_ * (1.0 - kGruTailAlpha) + stepX * kGruTailAlpha;
        mockVelY_ = mockVelY_ * (1.0 - kGruTailAlpha) + stepY * kGruTailAlpha;

        mockAccX_ += mockVelX_;
        mockAccY_ += mockVelY_;
        outDx = ClampEmitCount(mockAccX_);
        outDy = ClampEmitCount(mockAccY_);
        mockAccX_ -= static_cast<double>(outDx);
        mockAccY_ -= static_cast<double>(outDy);
        outEmit = (outDx != 0 || outDy != 0);
        if (outEmit)
            packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }

    // Clear SoftFade before consuming new commandSeq so an active target arriving with
    // insideHitboxStop == true never drops its microFollowCounts on the transition tick.
    if (cmd.hasTarget) {
        softFadeActive_ = false;
        softFadeElapsedTicks_ = 0u;
        softFadeZeroTicks_ = 0u;
        softFadeSettled_.store(false, std::memory_order_release);
    }

    const bool producerEpochCurrent = (consumerMotionEpoch_ <= macroBufferEpochs_[readerIndex_]);
    const bool useDirectVelocity =
        cmd.directVelocityActive ||
        cmd.channelMode == HumanizerChannelMode::DirectVelocity1kHz ||
        consumerExecutionMode_ == HumanizerExecutionMode::RendererOnly;

    if (cmd.commandSeq != lastConsumedSeq_) {
        lastConsumedSeq_ = cmd.commandSeq;
        if (cmd.hasTarget && !cmd.insideHitboxStop) {
            if (useDirectVelocity) {
                directVelocityTicksSinceUpdate_ = 0u;
                const double horizonMs = SafeDirectHorizonMs(cmd.directTickDurationMs);
                directRemainingX_ = SafeFiniteCount(cmd.directDeltaCountsX) * gain;
                directRemainingY_ = SafeFiniteCount(cmd.directDeltaCountsY) * gain;
                directRateX_ = directRemainingX_ / horizonMs;
                directRateY_ = directRemainingY_ / horizonMs;
                mockRemainingX_ = 0.0;
                mockRemainingY_ = 0.0;
            } else {
                mockRemainingX_ = SafeFiniteCount(cmd.targetDeltaCountsX);
                mockRemainingY_ = SafeFiniteCount(cmd.targetDeltaCountsY);
                directRemainingX_ = 0.0;
                directRemainingY_ = 0.0;
                directRateX_ = 0.0;
                directRateY_ = 0.0;
            }
            microFollowRemX_ = 0.0;
            microFollowRemY_ = 0.0;
        } else {
            mockRemainingX_ = 0.0;
            mockRemainingY_ = 0.0;
            directRemainingX_ = 0.0;
            directRemainingY_ = 0.0;
            directRateX_ = 0.0;
            directRateY_ = 0.0;
            microFollowRemX_ = (cmd.insideHitboxStop && !softFadeActive_)
                ? SafeFiniteCount(cmd.microFollowCountsX) * gain : 0.0;
            microFollowRemY_ = (cmd.insideHitboxStop && !softFadeActive_)
                ? SafeFiniteCount(cmd.microFollowCountsY) * gain : 0.0;
        }
    }

    // Inside-hitbox stop or explicit SoftFade decay:
    // NEVER hard-reset hidden velocity (`mockVelX_`, `mockVelY_`) or Delta-Sigma
    // residual! Decay smoothly toward zero (or bounded 1ms micro-follow step) like the real GRU.
    if (cmd.insideHitboxStop || !cmd.hasTarget) {
        if (!cmd.hasTarget && softFadeActive_ && softFadeSettled_.load(std::memory_order_acquire)) {
            outDx = 0;
            outDy = 0;
            outEmit = false;
            return true;
        }

        if (cmd.insideHitboxStop && !mockLastInsideHitboxStop_)
            softFadeCount_.fetch_add(1u, std::memory_order_relaxed);
        mockLastInsideHitboxStop_ = cmd.insideHitboxStop;

        const double followTargetX = (cmd.insideHitboxStop && !softFadeActive_)
            ? (std::clamp)(microFollowRemX_ * 0.25, -8.0, 8.0)
            : 0.0;
        const double followTargetY = (cmd.insideHitboxStop && !softFadeActive_)
            ? (std::clamp)(microFollowRemY_ * 0.25, -8.0, 8.0)
            : 0.0;

        constexpr double kGruDecay = 0.86;
        mockVelX_ = mockVelX_ * kGruDecay + followTargetX * (1.0 - kGruDecay);
        mockVelY_ = mockVelY_ * kGruDecay + followTargetY * (1.0 - kGruDecay);

        // Snap sub-threshold numerical dust to 0 once decayed.
        if (std::hypot(mockVelX_, mockVelY_) < 1e-3 && std::hypot(followTargetX, followTargetY) < 1e-4) {
            mockVelX_ = 0.0;
            mockVelY_ = 0.0;
        }

        mockAccX_ += mockVelX_;
        mockAccY_ += mockVelY_;
        outDx = ClampEmitCount(mockAccX_);
        outDy = ClampEmitCount(mockAccY_);
        mockAccX_ -= static_cast<double>(outDx);
        mockAccY_ -= static_cast<double>(outDy);
        if (cmd.insideHitboxStop && !softFadeActive_ &&
            (std::fabs(followTargetX) > 1e-6 || std::fabs(followTargetY) > 1e-6)) {
            // Consume only the micro-follow slice fed this tick; never let decaying GRU
            // momentum drive microFollowRem negative when zero-error SoftFade is active.
            microFollowRemX_ -= followTargetX;
            microFollowRemY_ -= followTargetY;
        }
        if (mockVelX_ == 0.0 && mockVelY_ == 0.0) {
            mockAccX_ *= 0.85;
            mockAccY_ *= 0.85;
        }
        outEmit = (outDx != 0 || outDy != 0);
        if (outEmit)
            packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);

        if (softFadeActive_ && !cmd.hasTarget) {
            ++softFadeElapsedTicks_;
            if (!outEmit) {
                ++softFadeZeroTicks_;
            } else {
                softFadeZeroTicks_ = 0u;
            }
            constexpr std::uint32_t kSoftFadeMinWindowTicks = 20u;
            constexpr std::uint32_t kSoftFadeZeroSettleTicks = 5u;
            constexpr std::uint32_t kSoftFadeMaxWindowTicks = 30u;
            constexpr std::uint32_t kSoftFadeHardCapTicks = 35u;
            if ((softFadeElapsedTicks_ >= kSoftFadeMinWindowTicks &&
                 softFadeZeroTicks_ >= kSoftFadeZeroSettleTicks) ||
                (softFadeElapsedTicks_ >= kSoftFadeMaxWindowTicks && !outEmit) ||
                softFadeElapsedTicks_ >= kSoftFadeHardCapTicks) {
                if ((publishedIndex_.load(std::memory_order_acquire) & kDirtyBit) == 0u) {
                    mockVelX_ = 0.0;
                    mockVelY_ = 0.0;
                    mockAccX_ = 0.0;
                    mockAccY_ = 0.0;
                    softFadeSettled_.store(true, std::memory_order_release);
                }
            }
        }
        return true;
    }

    softFadeActive_ = false;
    softFadeElapsedTicks_ = 0u;
    softFadeZeroTicks_ = 0u;
    softFadeSettled_.store(false, std::memory_order_release);
    mockLastInsideHitboxStop_ = false;

    // Decoupled DirectVelocity1kHz / RendererOnly mock channel:
    // Mirrors native `abc_renderer_step` with bounded budget + unity DC-gain mock GRU filter.
    if (useDirectVelocity) {
        if (cmd.staticTakeoverGateOwnedByProducer) {
            const bool producerEngaged = cmd.staticTakeoverEngaged && producerEpochCurrent;
            if (!producerEngaged) {
                staticTakeoverEngaged_.store(false, std::memory_order_release);
                directRemainingX_ = 0.0;
                directRemainingY_ = 0.0;
                directRateX_ = 0.0;
                directRateY_ = 0.0;
                mockVelX_ *= 0.86;
                mockVelY_ *= 0.86;
                outDx = 0;
                outDy = 0;
                outEmit = false;
                return true;
            }
            staticTakeoverEngaged_.store(true, std::memory_order_release);
        } else {
            staticTakeoverEngaged_.store(false, std::memory_order_release);
        }
        lastObservedTargetKey_ = cmd.targetKey;
        ++directVelocityTicksSinceUpdate_;

        constexpr double kMaxDirectStepPerMs = 64.0;
        const double stepX = ConsumeDirectBudgetStep(directRemainingX_, directRateX_, kMaxDirectStepPerMs);
        const double stepY = ConsumeDirectBudgetStep(directRemainingY_, directRateY_, kMaxDirectStepPerMs);

        constexpr double kGruDirectAlpha = 0.35;
        mockVelX_ = mockVelX_ * (1.0 - kGruDirectAlpha) + stepX * kGruDirectAlpha;
        mockVelY_ = mockVelY_ * (1.0 - kGruDirectAlpha) + stepY * kGruDirectAlpha;
        if (std::fabs(stepX) <= 1e-6 && std::fabs(stepY) <= 1e-6 &&
            std::hypot(mockVelX_, mockVelY_) < 1e-3) {
            mockVelX_ = 0.0;
            mockVelY_ = 0.0;
        }

        mockAccX_ += mockVelX_;
        mockAccY_ += mockVelY_;
        outDx = ClampEmitCount(mockAccX_);
        outDy = ClampEmitCount(mockAccY_);
        mockAccX_ -= static_cast<double>(outDx);
        mockAccY_ -= static_cast<double>(outDy);
        if (mockVelX_ == 0.0 && mockVelY_ == 0.0) {
            mockAccX_ *= 0.85;
            mockAccY_ *= 0.85;
        }
        outEmit = (outDx != 0 || outDy != 0);
        if (outEmit)
            packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }

    if (!plannerReady_.load(std::memory_order_acquire))
        return false;

    const HumanizerTaskMode effectiveTaskMode = (consumerMotionEpoch_ > 0u)
        ? (consumerExecutionMode_ == HumanizerExecutionMode::NeuralStaticTakeover
            ? HumanizerTaskMode::StaticTakeover
            : HumanizerTaskMode::Continuous)
        : cmd.taskMode;
    const StaticTakeoverConfig& effectiveTakeover =
        (!producerEpochCurrent)
            ? consumerStaticTakeover_
            : cmd.staticTakeover;

    auto seedMockTailVel = [&]() noexcept {
        if (cmd.initiationSampleCount > 0u) {
            const auto& tail = cmd.initiationSamples[
                (std::min)(static_cast<std::size_t>(cmd.initiationSampleCount) - 1u,
                           cmd.initiationSamples.size() - 1u)];
            const double dtMs = std::clamp(
                tail.dtUs > 0u ? (static_cast<double>(tail.dtUs) / 1000.0) : 1.0,
                1.0, 32.0);
            mockVelX_ = std::clamp(SafeFiniteCount(tail.dxCounts) / dtMs, -24.0, 24.0);
            mockVelY_ = std::clamp(SafeFiniteCount(tail.dyCounts) / dtMs, -24.0, 24.0);
        }
    };

    // Static (A->B->C) initiation-takeover gate evaluation.
    if (effectiveTaskMode == HumanizerTaskMode::StaticTakeover) {
        if (cmd.targetKey != lastObservedTargetKey_) {
            staticTakeoverEngaged_.store(false, std::memory_order_release);
            lastObservedTargetKey_ = cmd.targetKey;
        }
        if (cmd.staticTakeoverGateOwnedByProducer) {
            const bool producerEngaged = cmd.staticTakeoverEngaged && producerEpochCurrent;
            if (!producerEngaged) {
                staticTakeoverEngaged_.store(false, std::memory_order_release);
                mockVelX_ *= 0.86;
                mockVelY_ *= 0.86;
                outDx = 0;
                outDy = 0;
                outEmit = false;
                return true;
            }
            if (!staticTakeoverEngaged_.load(std::memory_order_acquire)) {
                staticTakeoverEngaged_.store(true, std::memory_order_release);
                seedMockTailVel();
            }
        } else if (!staticTakeoverEngaged_.load(std::memory_order_acquire)) {
            const bool engaged = (cmd.staticTakeoverEngaged && producerEpochCurrent) ||
                EvaluateStaticTakeoverGate(cmd, effectiveTakeover);
            if (!engaged) {
                // Hands-off: smoothly decay any residual GRU velocity without resetting.
                mockVelX_ *= 0.86;
                mockVelY_ *= 0.86;
                outDx = 0;
                outDy = 0;
                outEmit = false;
                return true;
            }
            staticTakeoverEngaged_.store(true, std::memory_order_release);
            // Seed initial continuation velocity (counts/ms) from the final player A->B sample,
            // normalized by its actual sampling interval and guarded against NaN/Inf.
            seedMockTailVel();
        }
    } else {
        staticTakeoverEngaged_.store(false, std::memory_order_release);
        lastObservedTargetKey_ = cmd.targetKey;
    }

    // Critically damped 1kHz planner + stateful GRU velocity blend + Delta-Sigma quantization.
    const double desiredStepX = (std::clamp)(mockRemainingX_ * 0.055 * gain, -24.0, 24.0);
    const double desiredStepY = (std::clamp)(mockRemainingY_ * 0.055 * gain, -24.0, 24.0);

    constexpr double kGruAlpha = 0.28;
    mockVelX_ = mockVelX_ * (1.0 - kGruAlpha) + desiredStepX * kGruAlpha;
    mockVelY_ = mockVelY_ * (1.0 - kGruAlpha) + desiredStepY * kGruAlpha;

    mockAccX_ += mockVelX_;
    mockAccY_ += mockVelY_;

    outDx = ClampEmitCount(mockAccX_);
    outDy = ClampEmitCount(mockAccY_);
    mockAccX_ -= static_cast<double>(outDx);
    mockAccY_ -= static_cast<double>(outDy);

    mockRemainingX_ -= static_cast<double>(outDx);
    mockRemainingY_ -= static_cast<double>(outDy);

    outEmit = (outDx != 0 || outDy != 0);
    if (outEmit)
        packetsEmitted_.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

HumanizerBackendStatus AbCurvesFullBackend::GetStatus() const
{
    HumanizerBackendStatus st{};
    st.dllLoaded = loader_.IsLoaded();
    st.mockModeActive = mockMode_.load(std::memory_order_acquire);
    st.fallbackToTraditional = fallbackToTraditional_.load(std::memory_order_acquire);
    st.plannerReady = plannerReady_.load(std::memory_order_acquire);
    st.rendererReady = rendererReady_.load(std::memory_order_acquire);
    st.textureProfileLoaded = textureProfileLoaded_.load(std::memory_order_acquire);
    st.staticTakeoverEngaged = staticTakeoverEngaged_.load(std::memory_order_acquire);
    st.softFadeSettled = softFadeSettled_.load(std::memory_order_acquire);
    st.commitmentMs = activeCommitmentMs_.load(std::memory_order_acquire);
    st.macroUpdatesReceived = macroUpdatesReceived_.load(std::memory_order_relaxed);
    st.microTicksExecuted = microTicksExecuted_.load(std::memory_order_relaxed);
    st.packetsEmitted = packetsEmitted_.load(std::memory_order_relaxed);
    st.segmentsGenerated = segmentsGenerated_.load(std::memory_order_relaxed);
    st.softFadeCount = softFadeCount_.load(std::memory_order_relaxed);
    st.hardResetCount = hardResetCount_.load(std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    st.motionMode = settings_.motionMode;
    st.executionMode = activeExecutionMode_.load(std::memory_order_acquire);
    st.staticTakeover = settings_.staticTakeover;
    if (loader_.IsLoaded()) {
        st.abiMajor = loader_.VersionInfo().abi_major;
        st.abiMinor = loader_.VersionInfo().abi_minor;
        st.dllPath = loader_.LoadedPath();
    } else {
        st.dllPath = AbCurvesLoader::DefaultDllPlacementPath();
    }
    st.textureProfileName = activeProfile_.name;
    st.statusMessage = statusMessage_;
    return st;
}

MockHumanizerDiagnostics AbCurvesFullBackend::GetMockDiagnostics() const noexcept
{
    MockHumanizerDiagnostics d{};
    d.hiddenVelX = mockVelX_;
    d.hiddenVelY = mockVelY_;
    d.residualAccX = mockAccX_;
    d.residualAccY = mockAccY_;
    d.directRemainingX = directRemainingX_;
    d.directRemainingY = directRemainingY_;
    d.softFadeCount = softFadeCount_.load(std::memory_order_relaxed);
    d.hardResetCount = hardResetCount_.load(std::memory_order_relaxed);
    d.staticTakeoverEngaged = staticTakeoverEngaged_.load(std::memory_order_acquire);
    d.lastTickInsideHitboxStop = mockLastInsideHitboxStop_;
    return d;
}

} // namespace OW::Humanizer
