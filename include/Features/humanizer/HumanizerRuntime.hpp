#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "Features/humanizer/AbCurvesFullBackend.hpp"
#include "Features/humanizer/HumanizerConfig.hpp"
#include "Features/humanizer/RawInputTextureCalibrator.hpp"

namespace OW::Humanizer {

// Process-wide facade coordinating `AbCurvesFullBackend`, `RawInputTextureCalibrator`,
// and `OW::Config` runtime fallback / bypass guards.
class HumanizerRuntime {
public:
    HumanizerRuntime() = default;
    ~HumanizerRuntime() = default;

    // Synchronizes backend initialization/settings and `OW::Config` fallback &
    // anti-fighting bypass flags from current `OW::Config` humanizer settings.
    bool SyncFromConfig(bool forceReloadDll = false);

    // Direct 1kHz callback suitable for plugging into `MicroTickOutputPacer`.
    bool Step1kHz(int& outDx, int& outDy, bool& outEmit) noexcept;

    void UpdateMacroCommand(const HumanizerMacroCommand& cmd) noexcept;
    void OnTransition(HumanizerTransition transition) noexcept;
    bool IsSoftFadeSettled() const noexcept { return backend_.IsSoftFadeSettled(); }

    // 3-second local Raw Input mouse texture calibration controls (for UI).
    bool StartTextureCalibration(const std::string& profileName);
    void CancelTextureCalibration();
    CalibratorSnapshot TextureCalibrationSnapshot();
    std::vector<std::string> EnumerateTextureProfiles() const;

    AbCurvesFullBackend& Backend() noexcept { return backend_; }
    const AbCurvesFullBackend& Backend() const noexcept { return backend_; }
    RawInputTextureCalibrator& Calibrator() noexcept { return calibrator_; }
    const RawInputTextureCalibrator& Calibrator() const noexcept { return calibrator_; }

    HumanizerBackendStatus Status() const { return backend_.GetStatus(); }

private:
    mutable std::mutex syncMutex_;
    AbCurvesFullBackend backend_{};
    RawInputTextureCalibrator calibrator_{};
    int initializedMotionMode_ = static_cast<int>(HumanizerMotionMode::Off);
    HumanizerExecutionMode initializedExecutionMode_ = HumanizerExecutionMode::Off;
    std::uint32_t initializedCommitmentMs_ = 0u;
    bool initializedUseGlobalRenderer_ = true;
    std::uint64_t initializedRngSeed_ = 0u;
    std::string initializedProfilesDir_;
    std::string initializedDllPath_;
    std::string initializedProfileName_;
    StaticTakeoverConfig initializedStaticTakeover_{};
    bool attemptedInit_ = false;
};

HumanizerRuntime& ActiveHumanizerRuntime();

// Free-function callback matching `MicroTickOutputPacer`'s 1kHz step contract.
bool StepActiveHumanizer1kHz(int& outDx, int& outDy, bool& outEmit) noexcept;

// Free-function predicate for `MicroTickOutputPacer` auto-disarm once SoftFade GRU decay settles.
bool ShouldAutoDisarmActiveHumanizer() noexcept;

} // namespace OW::Humanizer
