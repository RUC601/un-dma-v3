#include "Features/humanizer/HumanizerRuntime.hpp"
#include "Utils/Config.hpp"

namespace OW::Humanizer {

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

    // Do not eagerly load abcurves.dll + neural models on the render/UI thread
    // while Traditional smoothing (mode 0) is selected unless explicitly forced.
    if (!forceReloadDll &&
        !OW::Config::IsHumanizerSelected() &&
        !backend_.IsMockModeActive() &&
        !backend_.IsDllLoaded()) {
        OW::Config::SetHumanizerRuntimeState(false, true);
        return false;
    }

    const std::uint32_t targetCommitment = NormalizeCommitmentMs(OW::Config::humanizerCommitmentMs);
    const bool targetUseGlobalRenderer = OW::Config::humanizerUseGlobalRenderer;
    const std::uint64_t targetRngSeed = OW::Config::humanizerRngSeed;
    const std::string targetProfilesDir = OW::Config::humanizerProfilesDir;
    const std::string targetDllPath = OW::Config::humanizerDllPathOverride;
    const std::string targetProfile = OW::Config::humanizerTextureProfile;

    const bool needsInit = forceReloadDll ||
                           !attemptedInit_ ||
                           initializedCommitmentMs_ != targetCommitment ||
                           initializedUseGlobalRenderer_ != targetUseGlobalRenderer ||
                           initializedRngSeed_ != targetRngSeed ||
                           initializedProfilesDir_ != targetProfilesDir ||
                           initializedDllPath_ != targetDllPath;

    if (needsInit) {
        HumanizerSettings settings{};
        settings.motionMode = OW::Config::humanizerMotionMode;
        settings.commitmentMs = targetCommitment;
        settings.useGlobalRenderer = targetUseGlobalRenderer;
        settings.textureProfileName = targetProfile;
        settings.profilesDirectory = targetProfilesDir;
        settings.dllPathOverride = targetDllPath;
        settings.rngSeed = targetRngSeed;
        settings.staticTakeover.minSpeedDegPerSec = OW::Config::humanizerStaticMinSpeedDegPerSec;
        settings.staticTakeover.alignmentThreshold = OW::Config::humanizerStaticAlignmentThreshold;
        settings.staticTakeover.takeoverFovDeg = OW::Config::humanizerStaticTakeoverFovDeg;
        settings.staticTakeover.microAdjustHandsOff = OW::Config::humanizerStaticMicroAdjustHandsOff;
        settings.staticTakeover.microAdjustThresholdDeg = OW::Config::humanizerStaticMicroAdjustThresholdDeg;

        backend_.Initialize(settings);
        attemptedInit_ = true;
        initializedCommitmentMs_ = targetCommitment;
        initializedUseGlobalRenderer_ = targetUseGlobalRenderer;
        initializedRngSeed_ = targetRngSeed;
        initializedProfilesDir_ = targetProfilesDir;
        initializedDllPath_ = targetDllPath;
        initializedProfileName_ = targetProfile;
    } else if (initializedProfileName_ != targetProfile) {
        backend_.ReloadTextureProfile(targetProfile, targetProfilesDir);
        initializedProfileName_ = targetProfile;
    }

    OW::Config::SetHumanizerRuntimeState(backend_.IsDllLoaded(), backend_.IsFallbackToTraditional());
    return backend_.IsReadyForExecution();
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

} // namespace OW::Humanizer
