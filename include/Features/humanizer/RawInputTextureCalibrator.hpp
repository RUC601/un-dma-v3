#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Features/humanizer/HumanizerConfig.hpp"

namespace OW::Humanizer {

// Genuine local Win32 WM_INPUT packet (NEVER sourced from Ferrum coalesced Axes).
struct RawMousePacket {
    std::int32_t dx = 0; // +X right
    std::int32_t dy = 0; // +Y down (native Win32 Raw Input)
    std::uint64_t timestampUs = 0;
};

enum class CalibratorState : std::uint8_t {
    Idle = 0,
    Capturing = 1,
    Completed = 2,
    Failed = 3,
    Cancelled = 4
};

struct CalibratorSnapshot {
    CalibratorState state = CalibratorState::Idle;
    float progress = 0.0f; // [0, 1]
    std::uint32_t elapsedMs = 0u;
    std::uint32_t durationMs = 3000u;
    std::uint32_t capturedPackets = 0u;
    double liveMeasuredHz = 0.0;
    std::string profileName;
    std::string savedPath;
    std::string statusMessage;
    MouseTextureStats stats{};
};

// 3-second local Win32 Raw Input mouse texture calibrator.
// Uses a dedicated hidden HWND_MESSAGE window with RIDEV_INPUTSINK to capture
// genuine 1kHz local hardware mouse packets (dx, dy, timestampUs) and NEVER
// reads Ferrum or remote coalesced device axes.
class RawInputTextureCalibrator {
public:
    static constexpr std::uint32_t kDefaultDurationMs = 3000u;

    RawInputTextureCalibrator() = default;
    ~RawInputTextureCalibrator();

    RawInputTextureCalibrator(const RawInputTextureCalibrator&) = delete;
    RawInputTextureCalibrator& operator=(const RawInputTextureCalibrator&) = delete;

    // Starts a background 3-second local WM_INPUT capture and atomically saves
    // the extracted 0.256s (256-sample) texture profile to
    // `<profilesDir>/mouse_texture_<name>.json`.
    bool StartCapture(const std::string& profileName,
                      const std::string& profilesDir = "profiles",
                      std::uint32_t durationMs = kDefaultDurationMs);

    void CancelCapture();
    bool IsCapturing() const noexcept;
    CalibratorSnapshot Snapshot() const;

    // Consumes the latest completed profile once (returns true if newly completed).
    bool ConsumeCompletedProfile(MouseTextureProfile& outProfile);

    // Deterministic offline extraction from captured raw packets:
    // Resamples to 1kHz (1ms bins), selects the cleanest active 256ms (0.256s)
    // movement window, and computes sanity metrics (measuredHz, zeroPacketRatio,
    // meanStepSize, p95StepSize, signFlipRate).
    static bool ExtractTextureProfile(const std::vector<RawMousePacket>& packets,
                                      const std::string& profileName,
                                      MouseTextureProfile& outProfile,
                                      std::string* outError = nullptr);

    // Atomic JSON persistence (`profiles/mouse_texture_<name>.json`).
    static std::string SanitizeProfileName(const std::string& rawName);
    static std::string BuildProfileFilePath(const std::string& profileName,
                                            const std::string& profilesDir = "profiles");
    static bool SaveProfileAtomic(const MouseTextureProfile& profile,
                                  const std::string& profilesDir,
                                  std::string* outSavedPath = nullptr,
                                  std::string* outError = nullptr);
    static bool LoadProfile(const std::string& profileNameOrPath,
                            const std::string& profilesDir,
                            MouseTextureProfile& outProfile,
                            std::string* outError = nullptr);
    static std::vector<std::string> EnumerateProfiles(const std::string& profilesDir = "profiles");

private:
    void CaptureThreadMain(std::string profileName,
                           std::string profilesDir,
                           std::uint32_t durationMs);

    mutable std::mutex mutex_;
    std::thread worker_;
    std::atomic<bool> capturing_{ false };
    std::atomic<bool> cancelRequested_{ false };
    CalibratorSnapshot snapshot_{};
    MouseTextureProfile completedProfile_{};
    bool hasUnconsumedCompletedProfile_ = false;
};

} // namespace OW::Humanizer
