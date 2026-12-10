#include "Features/humanizer/HumanizerRuntime.hpp"
#include "Utils/Config.hpp"

namespace OW::Humanizer {

namespace {

inline int ClampConfigHumanizerMotionMode(int configMode) noexcept
{
    return (std::clamp)(configMode,
                        OW::Config::kHumanizerMotionOff,
                        OW::Config::kHumanizerMotionRendererOnly);
}

inline HumanizerExecutionMode MapConfigMotionModeToExecutionMode(int configMode) noexcept
{
    switch (ClampConfigHumanizerMotionMode(configMode)) {
    case OW::Config::kHumanizerMotionRendererOnly:
        return HumanizerExecutionMode::RendererOnly;
    case OW::Config::kHumanizerMotionAbCurvesContinuous:
        return HumanizerExecutionMode::NeuralContinuous;
    case OW::Config::kHumanizerMotionAbCurvesStatic:
        return HumanizerExecutionMode::NeuralStaticTakeover;
    case OW::Config::kHumanizerMotionOff:
    default:
        return HumanizerExecutionMode::Off;
    }
}

inline int MapExecutionModeToLegacySettingsMode(HumanizerExecutionMode execMode) noexcept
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

inline bool ExecutionModeRequiresNeuralPlanner(HumanizerExecutionMode execMode) noexcept
{
    return execMode == HumanizerExecutionMode::NeuralContinuous ||
           execMode == HumanizerExecutionMode::NeuralStaticTakeover;
}

} // namespace

bool HumanizerRuntime::SyncFromConfig(bool forceReloadDll)
{
    std::lock_guard<std::mutex> lock(syncMutex_);

    // Pick up any freshly completed 3s Raw Input calibration first so both
    // hot-reload and re-initialization paths see the newly calibrated profile name.
    MouseTextureProfile freshlyCalibrated{};
    if (calibrator_.ConsumeCompletedProfile(freshlyCalibrated)) {
        OW::Config::humanizerTextureProfile = freshlyCalibrated.name;
        backend_.SetTextureProfile(freshlyCalibrated);
        initializedProfileName_ = freshlyCalibrated.name;
    }

    const int targetConfigMode = OW::Config::IsHumanizerSelected()
        ? ClampConfigHumanizerMotionMode(OW::Config::humanizerMotionMode)
        : OW::Config::kHumanizerMotionOff;
    const HumanizerExecutionMode targetExecutionMode =
        MapConfigMotionModeToExecutionMode(targetConfigMode);
    const bool needsPlanner = ExecutionModeRequiresNeuralPlanner(targetExecutionMode);
    const StaticTakeoverConfig targetStaticTakeover = NormalizeStaticTakeoverConfig(StaticTakeoverConfig{
        OW::Config::humanizerStaticMinSpeedDegPerSec,
        OW::Config::humanizerStaticAlignmentThreshold,
        OW::Config::humanizerStaticTakeoverFovDeg,
        OW::Config::humanizerStaticMicroAdjustHandsOff,
        OW::Config::humanizerStaticMicroAdjustThresholdDeg
    });

    // Do not eagerly load abcurves.dll + neural models on the render/UI thread
    // while Direct 300Hz Q16 (mode Off) is selected unless explicitly forced.
    if (!forceReloadDll &&
        targetExecutionMode == HumanizerExecutionMode::Off &&
        !backend_.IsMockModeActive() &&
        !backend_.IsDllLoaded()) {
        if (attemptedInit_ &&
            (initializedMotionMode_ != targetConfigMode ||
             initializedExecutionMode_ != targetExecutionMode ||
             !(initializedStaticTakeover_ == targetStaticTakeover))) {
            backend_.UpdateExecutionMode(targetExecutionMode, targetStaticTakeover);
            initializedMotionMode_ = targetConfigMode;
            initializedExecutionMode_ = targetExecutionMode;
            initializedStaticTakeover_ = targetStaticTakeover;
        }
        OW::Config::SetHumanizerRuntimeState(false, true);
        return false;
    }

    const std::uint32_t targetCommitment = NormalizeCommitmentMs(OW::Config::humanizerCommitmentMs);
    const bool targetUseGlobalRenderer =
        (targetExecutionMode == HumanizerExecutionMode::RendererOnly)
            ? true
            : OW::Config::humanizerUseGlobalRenderer;
    const std::uint64_t targetRngSeed = OW::Config::humanizerRngSeed;
    const std::string targetProfilesDir = OW::Config::humanizerProfilesDir;
    const std::string targetDllPath = OW::Config::humanizerDllPathOverride;
    const std::string targetProfile = OW::Config::humanizerTextureProfile;

    // Renderer-only <-> Neural switching preserves the warm GRU renderer by lazily
    // initializing/recreating the planner via EnsurePlannerInitialized instead of full teardown.
    const bool needsFullInit = forceReloadDll ||
                               !attemptedInit_ ||
                               initializedUseGlobalRenderer_ != targetUseGlobalRenderer ||
                               initializedRngSeed_ != targetRngSeed ||
                               initializedProfilesDir_ != targetProfilesDir ||
                               initializedDllPath_ != targetDllPath;

    if (needsFullInit) {
        HumanizerSettings settings{};
        settings.motionMode = MapExecutionModeToLegacySettingsMode(targetExecutionMode);
        settings.commitmentMs = targetCommitment;
        settings.useGlobalRenderer = targetUseGlobalRenderer;
        settings.textureProfileName = targetProfile;
        settings.profilesDirectory = targetProfilesDir;
        settings.dllPathOverride = targetDllPath;
        settings.rngSeed = targetRngSeed;
        settings.staticTakeover = targetStaticTakeover;

        backend_.Initialize(settings, /*createPlanner=*/needsPlanner);
        backend_.UpdateExecutionMode(targetExecutionMode, targetStaticTakeover);
        attemptedInit_ = true;
        initializedMotionMode_ = targetConfigMode;
        initializedExecutionMode_ = targetExecutionMode;
        initializedCommitmentMs_ = targetCommitment;
        initializedUseGlobalRenderer_ = targetUseGlobalRenderer;
        initializedRngSeed_ = targetRngSeed;
        initializedProfilesDir_ = targetProfilesDir;
        initializedDllPath_ = targetDllPath;
        initializedProfileName_ = targetProfile;
        initializedStaticTakeover_ = targetStaticTakeover;
    } else {
        if (needsPlanner &&
            (!backend_.IsPlannerReady() || initializedCommitmentMs_ != targetCommitment)) {
            if (backend_.EnsurePlannerInitialized(targetCommitment, targetRngSeed)) {
                initializedCommitmentMs_ = targetCommitment;
            }
        }
        if (initializedMotionMode_ != targetConfigMode ||
            initializedExecutionMode_ != targetExecutionMode ||
            !(initializedStaticTakeover_ == targetStaticTakeover)) {
            backend_.UpdateExecutionMode(targetExecutionMode, targetStaticTakeover);
            initializedMotionMode_ = targetConfigMode;
            initializedExecutionMode_ = targetExecutionMode;
            initializedStaticTakeover_ = targetStaticTakeover;
        }
        if (initializedProfileName_ != targetProfile) {
            backend_.ReloadTextureProfile(targetProfile, targetProfilesDir);
            initializedProfileName_ = targetProfile;
        }
    }

    bool readyForMode = false;
    switch (targetExecutionMode) {
    case HumanizerExecutionMode::RendererOnly:
        readyForMode = backend_.IsReadyForRendererOnly();
        break;
    case HumanizerExecutionMode::NeuralContinuous:
    case HumanizerExecutionMode::NeuralStaticTakeover:
        readyForMode = backend_.IsReadyForNeuralPlanner();
        break;
    case HumanizerExecutionMode::Off:
    default:
        readyForMode = false;
        break;
    }

    const bool fallback = !readyForMode;
    OW::Config::SetHumanizerRuntimeState(backend_.IsDllLoaded(), fallback);
    return readyForMode;
}

bool HumanizerRuntime::Step1kHz(int& outDx, int& outDy, bool& outEmit) noexcept
{
    if (!OW::Config::IsHumanizerMotionActive()) {
        outDx = 0;
        outDy = 0;
        outEmit = false;
        return false;
    }
    return backend_.StepMicroTick(outDx, outDy, outEmit);
}

void HumanizerRuntime::UpdateMacroCommand(const HumanizerMacroCommand& cmd) noexcept
{
    backend_.UpdateMacroCommand(cmd);
}

void HumanizerRuntime::OnTransition(HumanizerTransition transition) noexcept
{
    backend_.OnTransition(transition);
}

bool HumanizerRuntime::StartTextureCalibration(const std::string& profileName)
{
    return calibrator_.StartCapture(
        profileName,
        OW::Config::humanizerProfilesDir,
        RawInputTextureCalibrator::kDefaultDurationMs);
}

void HumanizerRuntime::CancelTextureCalibration()
{
    calibrator_.CancelCapture();
}

CalibratorSnapshot HumanizerRuntime::TextureCalibrationSnapshot()
{
    std::lock_guard<std::mutex> lock(syncMutex_);
    MouseTextureProfile completed{};
    if (calibrator_.ConsumeCompletedProfile(completed)) {
        OW::Config::humanizerTextureProfile = completed.name;
        backend_.SetTextureProfile(completed);
        initializedProfileName_ = completed.name;
    }
    return calibrator_.Snapshot();
}

std::vector<std::string> HumanizerRuntime::EnumerateTextureProfiles() const
{
    return RawInputTextureCalibrator::EnumerateProfiles(OW::Config::humanizerProfilesDir);
}

HumanizerRuntime& ActiveHumanizerRuntime()
{
    static HumanizerRuntime instance{};
    return instance;
}

bool StepActiveHumanizer1kHz(int& outDx, int& outDy, bool& outEmit) noexcept
{
    return ActiveHumanizerRuntime().Step1kHz(outDx, outDy, outEmit);
}

bool ShouldAutoDisarmActiveHumanizer() noexcept
{
    return ActiveHumanizerRuntime().IsSoftFadeSettled();
}

} // namespace OW::Humanizer
