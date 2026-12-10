#include "ui/Search.hpp"
#include <Windows.h>
#include <shellapi.h>

#include "Features/UI.hpp"
#include "ui/WorkspaceShell.hpp"
#include "ui/SlotSelector.hpp"
#include "ui/Text.hpp"
#include "ui/AppleMotion.hpp"
#include "ui/Theme.hpp"
#include "ui/ColorPicker.hpp"
#include "ui/vision/ContourPanel.hpp"
#include "vision/ContourService.hpp"
#include "runtime/LauncherBridge.hpp"
#include "config/UiPreferences.hpp"
#include "ui/EditorSupport.hpp"
using UI::Text::UiText;
using UI::Text::kUiLanguageOptions;
#include "output/DeviceRegistry.hpp"
#include "game/profiles/ProfileState.hpp"
#include "Features/UiLabels.hpp"
#include "Features/UiValueFormat.hpp"
using namespace UI::ValueFormat;
#include "output/OutputRuntime.hpp"
#include "output/AutomaticDeviceSelection.hpp"
#include "Utils/Config.hpp"
#include "Game/HeroSkills.hpp"
#include "Game/HeroSettings.hpp"
#include "Game/Offsets.hpp"
#include "Game/Overwatch.hpp"
#include "Game/Target.hpp"
#include "Game/Structs.hpp"
#include "Game/WeaponSpec.hpp"
#include "Renderer/Overlay.hpp"
#include "Renderer/Renderer.hpp"
#include "Utils/Diagnostics.hpp"
#include "Utils/InputLabels.hpp"
#include "Utils/ProcessConnection.hpp"
#include "resource.h"
#include <imgui.h>
#include <imgui_internal.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cctype>
#include <cfloat>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

void ApplySelectedTypePreset();
void DrawRuntimeReadinessDetails();
void DrawHeroKeyPage();

// =====================================================================
// LOCAL UI STATE
// =====================================================================
namespace UI::EditorCommands {





    struct FirePatternRecorderEvent {
        long long timeMs = 0;
        int previousMask = 0;
        int mask = 0;
    };

    constexpr int kFirePatternRecorderMaxMs = 8000;
    std::atomic<bool> g_firePatternRecorderRunning{ false };
    std::jthread g_firePatternRecorderThread;
    std::mutex g_firePatternRecorderMutex;
    std::string g_firePatternRecorderStatus = "Idle";
    bool g_firePatternRecorderInterrupted = false;

    enum class RecorderSampleResult {
        Ready,
        ConnectionChanged,
        SampleUnavailable
    };

    int MouseButtonMask(bool left, bool right)
    {
        return (left ? 0x01 : 0) | (right ? 0x02 : 0);
    }

    RecorderSampleResult ReadRecorderMouseButtons(uint64_t connectionEpoch, int& mask)
    {
        const auto sameConnection = [=] {
            return connectionEpoch != 0 && OW::ProcessConnection::IsConnected() &&
                OW::ProcessConnection::ConnectionEpoch() == connectionEpoch;
        };
        if (!sameConnection())
            return RecorderSampleResult::ConnectionChanged;

        // Both buttons must belong to the same complete, fresh DMA bitmap.
        std::lock_guard<std::mutex> lock(KeyState::keyStateMutex);
        if (!KeyState::HasFreshSample(GetTickCount64()))
            return RecorderSampleResult::SampleUnavailable;
        const auto left = KeyState::SampleVkInBitmap(KeyState::keyStateBitmap, VK_LBUTTON);
        const auto right = KeyState::SampleVkInBitmap(KeyState::keyStateBitmap, VK_RBUTTON);
        if (!left.valid || !left.available || !right.valid || !right.available)
            return RecorderSampleResult::SampleUnavailable;
        if (!sameConnection())
            return RecorderSampleResult::ConnectionChanged;
        mask = MouseButtonMask(left.down, right.down);
        return RecorderSampleResult::Ready;
    }

    const char* RecorderDmaSourceName()
    {
        return "dma_keystate";
    }

    std::string MaskChangeText(int previousMask, int mask)
    {
        const int changed = previousMask ^ mask;
        std::string text;
        auto append = [&](const char* item) {
            if (!text.empty())
                text += "+";
            text += item;
        };

        if (changed & 0x01)
            append((mask & 0x01) ? "L_down" : "L_up");
        if (changed & 0x02)
            append((mask & 0x02) ? "R_down" : "R_up");
        if (text.empty())
            text = "none";
        return text;
    }

    void SetFirePatternRecorderStatus(const std::string& status, bool interrupted = false)
    {
        std::lock_guard<std::mutex> lock(g_firePatternRecorderMutex);
        g_firePatternRecorderStatus = status;
        g_firePatternRecorderInterrupted = interrupted;
    }

std::string GetFirePatternRecorderStatus(bool& interrupted) {
        std::lock_guard<std::mutex> lock(g_firePatternRecorderMutex);
        interrupted = g_firePatternRecorderInterrupted;
        return g_firePatternRecorderStatus;
    }

    void LogFirePatternRecorderSummary(const std::vector<FirePatternRecorderEvent>& events,
                                       long long totalMs,
                                       const char* sourceName)
    {
        Diagnostics::Aim("fire_pattern.record stop source=%s events=%zu totalMs=%lld",
            sourceName,
            events.size(),
            totalMs);

        if (events.empty()) {
            Diagnostics::Aim("fire_pattern.record result=no_mouse_edges");
            SetFirePatternRecorderStatus("No events captured");
            return;
        }

        const long long firstEventMs = events.front().timeMs;
        std::string candidate = "fire_pattern.steps_candidate ";
        for (size_t index = 0; index < events.size(); ++index) {
            const FirePatternRecorderEvent& event = events[index];
            const long long nextMs = index + 1 < events.size()
                ? events[index + 1].timeMs
                : totalMs;
            const long long durationMs = (std::max)(0ll, nextMs - event.timeMs);
            const long long cumulativeMs = (std::max)(0ll, nextMs - firstEventMs);
            const std::string action = MaskChangeText(event.previousMask, event.mask);

            Diagnostics::Aim("fire_pattern.raw event=%zu action=%s mask=0x%02X nextDeltaMs=%lld cumulativeMs=%lld",
                index + 1,
                action.c_str(),
                event.mask,
                durationMs,
                cumulativeMs);

            Diagnostics::Aim("fire_pattern.step step=%zu mask=0x%02X durationMs=%lld boundary=%s",
                index + 1,
                event.mask,
                durationMs,
                index + 1 < events.size() ? "next_event" : "stop");

            char stepText[48] = {};
            std::snprintf(stepText, sizeof(stepText), "{0x%02X,%lld}%s",
                event.mask,
                durationMs,
                index + 1 < events.size() ? "," : "");
            candidate += stepText;
        }

        Diagnostics::Aim("%s", candidate.c_str());

        char status[96] = {};
        std::snprintf(status, sizeof(status), "Captured %zu events", events.size());
        SetFirePatternRecorderStatus(status);
    }

    void FirePatternRecorderLoop(std::stop_token stopToken, uint64_t connectionEpoch)
    {
        timeBeginPeriod(1);

        std::vector<FirePatternRecorderEvent> events;
        events.reserve(64);

        const char* sourceName = RecorderDmaSourceName();
        const auto started = std::chrono::steady_clock::now();
        int previousMask = 0;
        RecorderSampleResult sampleResult = ReadRecorderMouseButtons(connectionEpoch, previousMask);

        if (sampleResult == RecorderSampleResult::Ready) {
            Diagnostics::Aim("fire_pattern.record start source=%s epoch=%llu initialMask=0x%02X maxMs=%d",
                sourceName,
                static_cast<unsigned long long>(connectionEpoch),
                previousMask,
                kFirePatternRecorderMaxMs);
        }

        long long elapsedMs = 0;
        while (sampleResult == RecorderSampleResult::Ready && !stopToken.stop_requested()) {
            const auto now = std::chrono::steady_clock::now();
            elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - started).count();
            if (elapsedMs >= kFirePatternRecorderMaxMs)
                break;

            int mask = 0;
            sampleResult = ReadRecorderMouseButtons(connectionEpoch, mask);
            if (sampleResult != RecorderSampleResult::Ready)
                break;
            if (mask != previousMask) {
                events.push_back({ elapsedMs, previousMask, mask });
                Diagnostics::Aim("fire_pattern.edge tMs=%lld action=%s previousMask=0x%02X mask=0x%02X",
                    elapsedMs,
                    MaskChangeText(previousMask, mask).c_str(),
                    previousMask,
                    mask);
                previousMask = mask;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        const auto finished = std::chrono::steady_clock::now();
        elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(finished - started).count();
        // A stop request may race device recovery; check the final boundary too.
        if (sampleResult == RecorderSampleResult::Ready) {
            int finalMask = 0;
            sampleResult = ReadRecorderMouseButtons(connectionEpoch, finalMask);
        }
        if (sampleResult == RecorderSampleResult::Ready) {
            LogFirePatternRecorderSummary(events, elapsedMs, sourceName);
        } else {
            const bool connectionChanged = sampleResult == RecorderSampleResult::ConnectionChanged;
            Diagnostics::Aim("fire_pattern.record interrupted source=%s reason=%s epoch=%llu currentEpoch=%llu events=%zu totalMs=%lld steps_candidate_discarded=1",
                sourceName,
                connectionChanged ? "connection_changed" : "dma_sample_unavailable",
                static_cast<unsigned long long>(connectionEpoch),
                static_cast<unsigned long long>(OW::ProcessConnection::ConnectionEpoch()),
                events.size(),
                elapsedMs);
            SetFirePatternRecorderStatus(connectionChanged
                ? "Interrupted: connection changed. Partial recording discarded; reconnect and start again."
                : "Interrupted: DMA key sample unavailable. Partial recording discarded; check DMA and start again.", true);
        }
        timeEndPeriod(1);
        g_firePatternRecorderRunning.store(false, std::memory_order_release);
    }

bool IsFirePatternRecorderRunning() {
        return g_firePatternRecorderRunning.load(std::memory_order_acquire);
    }

void StartFirePatternRecorder() {
        if (IsFirePatternRecorderRunning())
            return;

        if (g_firePatternRecorderThread.joinable())
            g_firePatternRecorderThread.join();

        const uint64_t connectionEpoch = OW::ProcessConnection::ConnectionEpoch();
        SetFirePatternRecorderStatus("Recording...");
        g_firePatternRecorderRunning.store(true, std::memory_order_release);
        g_firePatternRecorderThread = std::jthread([connectionEpoch](std::stop_token stopToken) {
            FirePatternRecorderLoop(stopToken, connectionEpoch);
        });
    }

void StopFirePatternRecorder() {
        if (!g_firePatternRecorderThread.joinable())
            return;

        g_firePatternRecorderThread.request_stop();
        g_firePatternRecorderThread.join();
    }

    std::string CurrentDirectoryPath()
    {
        char buffer[MAX_PATH]{};
        DWORD length = GetCurrentDirectoryA(MAX_PATH, buffer);
        if (length == 0)
            return ".";

        if (length < MAX_PATH)
            return std::string(buffer, length);

        std::vector<char> dynamicBuffer(static_cast<size_t>(length) + 1);
        length = GetCurrentDirectoryA(static_cast<DWORD>(dynamicBuffer.size()), dynamicBuffer.data());
        if (length == 0 || static_cast<size_t>(length) >= dynamicBuffer.size())
            return ".";

        return std::string(dynamicBuffer.data(), length);
    }

    std::string JoinPath(const std::string& directory, const char* child)
    {
        if (directory.empty())
            return child;

        const char tail = directory.back();
        if (tail == '\\' || tail == '/')
            return directory + child;

        return directory + "\\" + child;
    }

    bool RegularFileExists(const std::string& path)
    {
        const DWORD attributes = GetFileAttributesA(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES &&
            (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
    }

OutputConnectionTestResult TestOutputConnection() {
        const V2::Output::OutputRuntimeAppliedState applied =
            V2::Output::RuntimeController().Applied();
        const int lastError = V2::Output::RuntimeController().LastError();

        if (!V2::Output::RuntimeController().IsOutputGateOpen() ||
            applied.descriptor.backend == V2::Output::OutputRuntimeBackend::None) {
            if (lastError != success) {
                char message[96]{};
                std::snprintf(message, sizeof(message), "Inactive: error %d", lastError);
                return { false, message };
            }
            return { false, "Runtime inactive" };
        }

        const char* backend = V2::Output::OutputDeviceName(applied.descriptor);

        const OutputConnectionState connectionState =
            V2::Output::ActiveRuntimeConnectionState();
        if (connectionState != OutputConnectionState::Connected) {
            char message[96]{};
            std::snprintf(message, sizeof(message), "Active %s: %s",
                backend,
                ToString(connectionState));
            return { false, message };
        }

        char message[96]{};
        std::snprintf(message, sizeof(message), "Connected: %s (gen %llu)",
            backend,
            static_cast<unsigned long long>(applied.generation));
        return { true, message };
    }

OutputConnectionTestResult ApplyOutputRuntimeFromCurrentConfig(
        std::chrono::milliseconds timeout) {
        const int status = V2::Output::ApplyOutputConfiguration(timeout);
        const V2::Output::OutputRuntimeAppliedState applied =
            V2::Output::RuntimeController().Applied();
        bool outputEnabledSnap = false;
        bool outputAutoDetectSnap = false;
        int outputDeviceTypeSnap = 0;
        {
            std::lock_guard<std::mutex> configLock(OW::Config::mutex);
            outputEnabledSnap = OW::Config::outputEnabled;
            outputAutoDetectSnap = OW::Config::outputAutoDetect;
            outputDeviceTypeSnap = OW::Config::outputDeviceType;
        }

        Diagnostics::Info(
            "Output UI runtime reconcile completed. status=%d enabled=%d desiredType=%d activeBackend=%d generation=%llu",
            status,
            outputEnabledSnap ? 1 : 0,
            outputDeviceTypeSnap,
            static_cast<int>(applied.descriptor.backend),
            static_cast<unsigned long long>(applied.generation));
        Diagnostics::Aim(
            "output.ui_reconcile status=%d enabled=%d desiredType=%d activeBackend=%d generation=%llu",
            status,
            outputEnabledSnap ? 1 : 0,
            outputDeviceTypeSnap,
            static_cast<int>(applied.descriptor.backend),
            static_cast<unsigned long long>(applied.generation));

        if (status != success) {
            char message[96]{};
            std::snprintf(message, sizeof(message), "Apply failed: %d", status);
            return { false, message };
        }
        if (!outputEnabledSnap)
            return { true, "Disabled" };
        if (outputAutoDetectSnap &&
            (outputDeviceTypeSnap == 0 || outputDeviceTypeSnap == 3 ||
             outputDeviceTypeSnap == 4 || outputDeviceTypeSnap == 5))
            return { true, "Detecting connected devices..." };
        if (!V2::Output::RuntimeController().IsOutputGateOpen() ||
            applied.descriptor.backend == V2::Output::OutputRuntimeBackend::None) {
            return { false, "Runtime inactive" };
        }
        return TestOutputConnection();
    }

namespace {
class OutputRuntimeAsyncWorker {
public:
    ~OutputRuntimeAsyncWorker() {
        Shutdown();
    }

    uint64_t RequestApply(std::chrono::milliseconds timeout, std::string profileLogName) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (stopRequested_)
            return 0;
        const uint64_t seq = ++latestApplySeq_;
        pendingTimeout_ = timeout;
        pendingProfileLogName_ = std::move(profileLogName);
        EnsureStartedLocked();
        lock.unlock();
        cv_.notify_one();
        return seq;
    }

    void RequestAutoPoll() {
        std::unique_lock<std::mutex> lock(mutex_);
        if (stopRequested_)
            return;
        pendingAutoPoll_ = true;
        EnsureStartedLocked();
        lock.unlock();
        cv_.notify_one();
    }

    AsyncOutputRuntimeApplyStatus SnapshotStatus() const {
        std::lock_guard<std::mutex> lock(mutex_);
        AsyncOutputRuntimeApplyStatus out{};
        out.latestRequestSeq = latestApplySeq_;
        out.completedSeq = completedSeq_;
        out.pending = (latestApplySeq_ != completedSeq_);
        out.ok = lastOk_;
        out.message = lastMessage_;
        return out;
    }

    void Shutdown() {
        std::thread workerToJoin;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopRequested_ = true;
            pendingAutoPoll_ = false;
            workerToJoin = std::move(worker_);
            started_ = false;
        }
        cv_.notify_all();
        if (workerToJoin.joinable()) {
            workerToJoin.join();
        }
    }

private:
    void EnsureStartedLocked() {
        if (started_)
            return;
        started_ = true;
        worker_ = std::thread([this]() { Run(); });
    }

    void Run() {
        for (;;) {
            uint64_t seq = 0;
            std::chrono::milliseconds timeout(500);
            std::string profileLogName;
            bool runApply = false;
            bool runPoll = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() {
                    return stopRequested_ ||
                        latestApplySeq_ != processedApplySeq_ ||
                        pendingAutoPoll_;
                });
                if (stopRequested_)
                    break;
                if (latestApplySeq_ != processedApplySeq_) {
                    seq = latestApplySeq_;
                    processedApplySeq_ = seq;
                    timeout = pendingTimeout_;
                    profileLogName = std::move(pendingProfileLogName_);
                    pendingProfileLogName_.clear();
                    runApply = true;
                } else if (pendingAutoPoll_) {
                    pendingAutoPoll_ = false;
                    runPoll = true;
                }
            }

            if (runApply) {
                const OutputConnectionTestResult result =
                    ApplyOutputRuntimeFromCurrentConfig(timeout);
                if (!profileLogName.empty() && !result.ok) {
                    Diagnostics::Warn(
                        "KMBox profile reconcile failed. profile=%s result=%s",
                        profileLogName.c_str(),
                        result.message.c_str());
                }
                std::lock_guard<std::mutex> lock(mutex_);
                // Discard stale status write-backs if a newer request already superseded this one.
                if (seq == latestApplySeq_) {
                    completedSeq_ = seq;
                    lastOk_ = result.ok;
                    lastMessage_ = result.message;
                }
            } else if (runPoll) {
                V2::Output::PollAutomaticDeviceSelection();
            }
        }
    }

    mutable std::mutex mutex_{};
    std::condition_variable cv_{};
    std::thread worker_{};
    bool started_ = false;
    bool stopRequested_ = false;
    uint64_t latestApplySeq_ = 0;
    uint64_t processedApplySeq_ = 0;
    uint64_t completedSeq_ = 0;
    std::chrono::milliseconds pendingTimeout_{500};
    std::string pendingProfileLogName_{};
    bool pendingAutoPoll_ = false;
    bool lastOk_ = false;
    std::string lastMessage_{};
};

OutputRuntimeAsyncWorker& SharedOutputRuntimeAsyncWorker() {
    static OutputRuntimeAsyncWorker worker;
    return worker;
}
} // namespace

uint64_t RequestAsyncOutputRuntimeApply(
        std::chrono::milliseconds timeout,
        std::string profileLogName) {
        return SharedOutputRuntimeAsyncWorker().RequestApply(timeout, std::move(profileLogName));
    }

AsyncOutputRuntimeApplyStatus SnapshotAsyncOutputRuntimeApplyStatus() {
        return SharedOutputRuntimeAsyncWorker().SnapshotStatus();
    }

void RequestAsyncAutomaticDevicePoll() {
        SharedOutputRuntimeAsyncWorker().RequestAutoPoll();
    }

void ShutdownAsyncOutputRuntimeWorkerImpl() {
        SharedOutputRuntimeAsyncWorker().Shutdown();
    }

void CopyConfigProfileName(char (&destination)[kConfigProfileNameBufferSize], const std::string& name) {
        std::snprintf(destination, kConfigProfileNameBufferSize, "%s", name.c_str());
    }

std::string NormalizeProfileFileName(const char* rawName) {
        std::string name = rawName ? rawName : "";

        const auto isSpace = [](unsigned char ch) { return std::isspace(ch) != 0; };
        name.erase(name.begin(), std::find_if(name.begin(), name.end(),
            [&](unsigned char ch) { return !isSpace(ch); }));
        name.erase(std::find_if(name.rbegin(), name.rend(),
            [&](unsigned char ch) { return !isSpace(ch); }).base(), name.end());

        const size_t slash = name.find_last_of("\\/");
        if (slash != std::string::npos)
            name = name.substr(slash + 1);

        for (char& ch : name) {
            const unsigned char value = static_cast<unsigned char>(ch);
            if (value < 32 || ch == '<' || ch == '>' || ch == ':' || ch == '"' ||
                ch == '/' || ch == '\\' || ch == '|' || ch == '?' || ch == '*') {
                ch = '_';
            }
        }

        if (name.empty())
            name = "config";

        std::string lowered = name;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
            [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (lowered.size() < 4 || lowered.substr(lowered.size() - 4) != ".ini")
            name += ".ini";

        return name;
    }

    OW::Config::ConfigLoadResult ReloadConfigProfile()
    {
        std::string savedName;
        std::string path;
        {
            std::lock_guard<std::mutex> configLock(OW::Config::mutex);
            savedName = OW::Config::configFileName;
            path = OW::Config::ConfigPath();
        }
        const auto loadResult = OW::Config::LoadConfig(path);
        if (loadResult == OW::Config::ConfigLoadResult::Failed) return loadResult;
        {
            std::lock_guard<std::mutex> configLock(OW::Config::mutex);
            if (!UI::Preferences::ActiveAllowMemoryWrite()) {
                OW::Config::gameOutlines = false;
                OW::OutlineBrightness::Disable();
            }
            OW::Config::configFileName = savedName;
        }
        OW::RefreshScreenSizeFromConfig();
        (void)RequestAsyncOutputRuntimeApply(std::chrono::milliseconds(500), savedName);
        return loadResult;
    }

    struct ConfigProfileCacheState {
        ULONGLONG lastScanTickMs = 0;
        std::string searchPath;
        std::string activeProfileName;
        std::vector<std::string> profiles;
    };

    ConfigProfileCacheState& ConfigProfileCache() {
        static ConfigProfileCacheState cache;
        return cache;
    }

    void InvalidateConfigProfileCache() noexcept {
        ConfigProfileCache().lastScanTickMs = 0;
    }

bool SelectConfigProfile(const char* name, char (&profileName)[kConfigProfileNameBufferSize],
                             bool saveCurrent) {
        if (saveCurrent && !OW::Config::SaveAllConfig(OW::Config::ConfigPath()))
            return false;
        std::string previousName;
        {
            std::lock_guard<std::mutex> configLock(OW::Config::mutex);
            previousName = OW::Config::configFileName;
            OW::Config::configFileName = name ? name : "config.ini";
        }
        const auto loadResult = ReloadConfigProfile();
        if (loadResult == OW::Config::ConfigLoadResult::Failed) {
            {
                std::lock_guard<std::mutex> configLock(OW::Config::mutex);
                OW::Config::configFileName = previousName;
            }
            CopyConfigProfileName(profileName, previousName);
            return false;
        }
        std::string activeName;
        {
            std::lock_guard<std::mutex> configLock(OW::Config::mutex);
            activeName = OW::Config::configFileName;
            OW::Config::lastConfigProfile = activeName;
        }
        CopyConfigProfileName(profileName, activeName);
        InvalidateConfigProfileCache();
        ApplySelectedTypePreset();
        return loadResult == OW::Config::ConfigLoadResult::Loaded;
    }

std::vector<std::string> EnumerateConfigProfiles() {
        const std::string searchPath = JoinPath(OW::Config::ConfigDirectoryPath(), "*.ini");
        const ULONGLONG nowTickMs = GetTickCount64();
        auto& cache = ConfigProfileCache();
        if (cache.lastScanTickMs != 0 &&
            (nowTickMs - cache.lastScanTickMs) < 1000ULL &&
            cache.searchPath == searchPath &&
            cache.activeProfileName == OW::Config::configFileName) {
            return cache.profiles;
        }

        std::vector<std::string> profiles;
        WIN32_FIND_DATAA findData{};
        HANDLE findHandle = FindFirstFileA(searchPath.c_str(), &findData);
        if (findHandle != INVALID_HANDLE_VALUE) {
            do {
                if ((findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
                    _stricmp(findData.cFileName, "app-state.ini") != 0)
                    profiles.emplace_back(findData.cFileName);
            } while (FindNextFileA(findHandle, &findData));
            FindClose(findHandle);
        }

        if (std::find(profiles.begin(), profiles.end(), "config.ini") == profiles.end())
            profiles.emplace_back("config.ini");
        if (!OW::Config::configFileName.empty() &&
            std::find(profiles.begin(), profiles.end(), OW::Config::configFileName) == profiles.end())
            profiles.emplace_back(OW::Config::configFileName);

        std::sort(profiles.begin(), profiles.end());
        profiles.erase(std::unique(profiles.begin(), profiles.end()), profiles.end());

        cache.lastScanTickMs = nowTickMs != 0 ? nowTickMs : 1ULL;
        cache.searchPath = searchPath;
        cache.activeProfileName = OW::Config::configFileName;
        cache.profiles = profiles;
        return profiles;
    }

bool CreateConfigProfileFromCurrent(const std::string& profileName) {
        const std::string targetPath = JoinPath(OW::Config::ConfigDirectoryPath(), profileName.c_str());
        const bool created = OW::Config::CreateConfigProfileFromCurrent(targetPath);
        if (created)
            InvalidateConfigProfileCache();
        return created;
    }

int FindConfigProfileIndex(const std::vector<std::string>& profiles, const std::string& name) {
        for (int i = 0; i < static_cast<int>(profiles.size()); ++i) {
            if (profiles[static_cast<size_t>(i)] == name)
                return i;
        }
        return 0;
    }

bool PersistLastConfigProfile() {
        return OW::Config::PersistActiveConfigProfile(OW::Config::configFileName);
    }

} // namespace UI::EditorCommands
using namespace UI::EditorCommands;

// =====================================================================
// SELECT OPTION STRINGS (matching React selectOptions)
// =====================================================================
const char* T(UiText id) { return UI::Text::Get(id,OW::Config::uiLanguage==OW::Config::kUiLanguageChineseSimplified); }
const char* L(const char* value) { return UI::Text::Label(value,OW::Config::uiLanguage==OW::Config::kUiLanguageChineseSimplified); }
static const char* HeroScopeName(const HeroOption& hero) {
    return hero.heroId == 0 ? L("Current settings") : L(hero.label);
}

static void DrawProbeState(const char* label, bool available, bool down) {
    const ImVec4 color = !available
        ? ImVec4(0.55f, 0.58f, 0.62f, 1.0f)
        : (down ? ImVec4(0.25f, 1.0f, 0.45f, 1.0f) : ImVec4(0.86f, 0.88f, 0.92f, 1.0f));
    ImGui::TextColored(color, "%s: %s", label,
        !available ? T(UiText::StatusNa) : (down ? T(UiText::StatusDown) : T(UiText::StatusUp)));
}

static void DrawKeyStateSample(const char* label, const KeyState::KeyStateVkSample& sample) {
    const bool available = sample.valid && sample.available;
    const ImVec4 color = !available
        ? ImVec4(0.55f, 0.58f, 0.62f, 1.0f)
        : (sample.down ? ImVec4(0.25f, 1.0f, 0.45f, 1.0f) : ImVec4(0.86f, 0.88f, 0.92f, 1.0f));
    ImGui::TextColored(color, "%s: %s  vk=0x%02X byte[%zu]=0x%02X mask=0x%02X",
        label,
        !available ? T(UiText::StatusNa) : (sample.down ? T(UiText::StatusDown) : T(UiText::StatusUp)),
        sample.valid ? sample.vk : 0,
        sample.byteIndex,
        static_cast<unsigned>(sample.rawByte),
        static_cast<unsigned>(sample.downMask));
}

static void DrawDmaMouseButtonSamples() {
    struct MouseSample {
        const char* label;
        int vk;
    };
    constexpr MouseSample kMouseSamples[] = {
        { "Left Mouse", VK_LBUTTON },
        { "Right Mouse", VK_RBUTTON },
        { "Middle Mouse", VK_MBUTTON },
        { "Mouse 4 / X1", VK_XBUTTON1 },
        { "Mouse 5 / X2", VK_XBUTTON2 },
    };

    ImGui::TextUnformatted(L("DMA mouse VK samples"));
    ImGui::Indent();
    for (const MouseSample& entry : kMouseSamples)
        DrawKeyStateSample(entry.label, KeyState::SampleVk(entry.vk));
    ImGui::Unindent();
}

void DrawAimHotkeyProbe() {
    const int keySetting = OW::Config::View_aim_key();
    const int vk = OW::get_bind_id(keySetting);
    const char* keyLabel = OW::Labels::AimActivationKeyName(keySetting);

    ImGui::Text("%s: %s  vk=0x%02X", T(UiText::HotkeyProbe), keyLabel, vk > 0 ? vk : 0);
    if (vk <= 0) {
        DrawProbeState("DMA KeyState", false, false);
        DrawDmaMouseButtonSamples();
        return;
    }

    DrawKeyStateSample("DMA KeyState", KeyState::SampleVk(vk));
    DrawDmaMouseButtonSamples();
}

static int ClampHeroPresetSlotIndex(int slotIndex) {
    return ImClamp(slotIndex, 0, OW::Config::kMaxHeroPresetSlots - 1);
}



static int& ActiveHeroPresetSlotRef(ActionSlotKind kind) {
    return kind == ActionSlotKind::Aim
        ? UI::state.aimHeroSegActive
        : UI::state.triggerHeroSegActive;
}

int ActiveHeroPresetSlotIndex(ActionSlotKind kind) {
    int& activeSlot = ActiveHeroPresetSlotRef(kind);
    activeSlot = ClampHeroPresetSlotIndex(activeSlot);
    return activeSlot;
}

bool IsHeroActionSlotEnabled(ActionSlotKind kind, uint64_t heroId, int slotIndex) {
    return kind == ActionSlotKind::Aim
        ? OW::Config::IsHeroAimSlotEnabled(heroId, slotIndex)
        : OW::Config::IsHeroTriggerSlotEnabled(heroId, slotIndex);
}

static void SetHeroActionSlotEnabled(ActionSlotKind kind, uint64_t heroId, int slotIndex, bool enabled) {
    if (kind == ActionSlotKind::Aim)
        OW::Config::SetHeroAimSlotEnabled(heroId, slotIndex, enabled);
    else
        OW::Config::SetHeroTriggerSlotEnabled(heroId, slotIndex, enabled);
}

static int GetHeroActionSlotCount(ActionSlotKind kind, uint64_t heroId) {
    return kind == ActionSlotKind::Aim
        ? OW::Config::GetHeroAimSlotCount(heroId)
        : OW::Config::GetHeroTriggerSlotCount(heroId);
}

OW::Config::HeroPreset MakeCurrentHeroActionPreset(ActionSlotKind kind) {
    return kind == ActionSlotKind::Aim
        ? OW::Config::MakeHeroAimPresetFromCurrent()
        : OW::Config::MakeHeroTriggerPresetFromCurrent();
}

static bool HasHeroActionPreset(ActionSlotKind kind, uint64_t heroId) {
    return kind == ActionSlotKind::Aim
        ? OW::Config::HasHeroAimPreset(heroId)
        : OW::Config::HasHeroTriggerPreset(heroId);
}

OW::Config::HeroPreset GetHeroActionPresetOrDefault(ActionSlotKind kind,
                                                           uint64_t heroId,
                                                           int slotIndex) {
    return kind == ActionSlotKind::Aim
        ? OW::Config::GetHeroAimPresetOrDefault(heroId, slotIndex)
        : OW::Config::GetHeroTriggerPresetOrDefault(heroId, slotIndex);
}

void SetHeroActionPreset(ActionSlotKind kind,
                                uint64_t heroId,
                                int slotIndex,
                                const OW::Config::HeroPreset& preset) {
    if (kind == ActionSlotKind::Aim)
        OW::Config::SetHeroAimPreset(heroId, slotIndex, preset);
    else
        OW::Config::SetHeroTriggerPreset(heroId, slotIndex, preset);
}

static int AddHeroActionSlot(ActionSlotKind kind,
                             uint64_t heroId,
                             const OW::Config::HeroPreset& seedPreset) {
    return kind == ActionSlotKind::Aim
        ? OW::Config::AddHeroAimSlot(heroId, seedPreset)
        : OW::Config::AddHeroTriggerSlot(heroId, seedPreset);
}

static bool DeleteHeroActionSlot(ActionSlotKind kind, uint64_t heroId, int slotIndex) {
    return kind == ActionSlotKind::Aim
        ? OW::Config::DeleteHeroAimSlot(heroId, slotIndex)
        : OW::Config::DeleteHeroTriggerSlot(heroId, slotIndex);
}

void ApplyHeroActionPresetToGlobals(ActionSlotKind kind, const OW::Config::HeroPreset& preset) {
    if (kind == ActionSlotKind::Aim)
        OW::Config::ApplyHeroAimPresetToGlobals(preset);
    else
        OW::Config::ApplyHeroTriggerPresetToGlobals(preset);
}

void PushHeroActionSlotControlId(ActionSlotKind kind, uint64_t heroId, int slotIndex) {
    char id[64] = {};
    std::snprintf(id, sizeof(id), "%s:%llX:%d",
                  kind == ActionSlotKind::Aim ? "AimSlot" : "TriggerSlot",
                  static_cast<unsigned long long>(heroId),
                  ClampHeroPresetSlotIndex(slotIndex));
    ImGui::PushID(id);
}

static bool IsConcreteHeroSelection(const HeroOption& hero) {
    return hero.heroId != 0;
}

static void ShowAimSlotSummaryTooltip(bool hasSpecificHero) {
    ImGui::SetItemTooltip("%s",
        hasSpecificHero
            ? T(UiText::TooltipHeroSpecific)
            : T(UiText::TooltipHeroFallback));
}

static void ShowSaveConfigTooltip(bool savesSelectedHero) {
    ImGui::SetItemTooltip("%s",
        savesSelectedHero
            ? T(UiText::TooltipSaveHero)
            : T(UiText::TooltipSaveFallback));
}

// =====================================================================
// GROUP BOX STATE (lazy border drawing)
// =====================================================================
static bool     g_gbOpen      = false;
static char     g_gbTitle[64] = "";
static ImVec2   g_gbStartPos(0, 0);
static float    g_gbWidth     = 0.0f;
static float    g_gbMinHeight = 0.0f;
static float    g_gbBottomGap = 7.0f;
static ImDrawListSplitter g_gbDrawSplitter;
static uint64_t s_lastSyncedDetectedHeroId = 0;
static std::string s_configSaveStatus;
static double s_configSaveStatusUntil = 0.0;
static double s_configSaveStatusStarted = 0.0;
static bool s_configSaveFailed = false;
static bool s_hasUnsavedChanges = false;

static float ScaledFontPx(ImFont* font, float fallbackBasePx) noexcept {
    const auto& style = ImGui::GetStyle();
    const float globalScale = (std::max)(0.5f, style.FontScaleMain * style.FontScaleDpi);
    const float base = (font && font->LegacySize > 0.0f) ? font->LegacySize : fallbackBasePx;
    return base * globalScale;
}

static bool IsSavingStatusText(const char* text) noexcept {
    if (!text) return false;
    return std::strstr(text, "保存中") != nullptr ||
           std::strstr(text, "正在保存") != nullptr ||
           std::strstr(text, "Saving") != nullptr;
}

static void SetPersistenceStatusWithError(bool saved, const char* successText, const std::string& errorText) {
    s_configSaveFailed = !saved;
    s_configSaveStatus = saved ? std::string(successText) : errorText;
    s_configSaveStatusStarted = ImGui::GetTime();
    s_configSaveStatusUntil = saved ? s_configSaveStatusStarted + 4.0 : 0.0;
    if (saved && !IsSavingStatusText(successText))
        s_hasUnsavedChanges = false;
}

void SetPersistenceStatus(bool saved, const char* successText) {
    SetPersistenceStatusWithError(saved, successText, OW::Config::LastPersistenceError());
}

void UI::AutoSave(bool flush) {
    static uint64_t lastPollMs = 0;
    const uint64_t nowMs = GetTickCount64();
    if (flush) {
        const auto result = OW::Config::FlushAndShutdownAsyncPersistence(OW::Config::ConfigPath(), nowMs);
        if (result != OW::Config::AutoSaveResult::Idle && ImGui::GetCurrentContext()) {
            const bool chinese = OW::Config::uiLanguage == OW::Config::kUiLanguageChineseSimplified;
            SetPersistenceStatus(result == OW::Config::AutoSaveResult::Saved,
                chinese ? "已自动保存" : "Changes saved automatically");
        }
        return;
    }

    OW::Config::AsyncPersistenceCompletion completion;
    if (OW::Config::ConsumeAsyncPersistenceCompletion(completion) &&
        completion.result != OW::Config::AutoSaveResult::Idle &&
        ImGui::GetCurrentContext()) {
        const bool chinese = OW::Config::uiLanguage == OW::Config::kUiLanguageChineseSimplified;
        const char* successLabel = completion.isManual
            ? T(UiText::SavedAllChanges)
            : (chinese ? "已自动保存" : "Changes saved automatically");
        SetPersistenceStatusWithError(
            completion.result == OW::Config::AutoSaveResult::Saved,
            successLabel,
            completion.error);
    }

    if (nowMs - lastPollMs < 100) return;
    lastPollMs = nowMs;
    RequestAsyncAutomaticDevicePoll();
    OW::Config::RequestAsyncAutoSavePoll(OW::Config::ConfigPath(), nowMs);
}

using namespace UI::Theme;
static ImGuiID s_preNewFrameInitHook = 0;
static ID3D11ShaderResourceView* s_logoTexture = nullptr;
static constexpr int kLogoTextureSize = 128;
static float s_measuredBodyHeightByPage[kMeasuredPageCount] = {};
static UI::MenuClientSize s_desiredMenuClientSize{ kShellWidth, 680.0f };

// Forward declarations

static void InitStyleBeforeNewFrame(ImGuiContext*, ImGuiContextHook*) {
    if (!UI::state.initialized)
        UI::InitStyle();
}

static void EnsurePreNewFrameInitHook() {
    if (s_preNewFrameInitHook != 0)
        return;

    ImGuiContext* context = ImGui::GetCurrentContext();
    if (!context)
        return;

    ImGuiContextHook hook;
    hook.Type = ImGuiContextHookType_NewFramePre;
    hook.Callback = InitStyleBeforeNewFrame;
    s_preNewFrameInitHook = ImGui::AddContextHook(context, &hook);
}

float MaxFloat(float a, float b) {
    return (a > b) ? a : b;
}

static float MinFloat(float a, float b) {
    return (a < b) ? a : b;
}

static ImU32 MixColor(ImU32 from, ImU32 to, float t) {
    t = ImClamp(t, 0.0f, 1.0f);
    ImVec4 a = ImGui::ColorConvertU32ToFloat4(from);
    ImVec4 b = ImGui::ColorConvertU32ToFloat4(to);
    return ImGui::ColorConvertFloat4ToU32(ImVec4(
        a.x + (b.x - a.x) * t,
        a.y + (b.y - a.y) * t,
        a.z + (b.z - a.z) * t,
        a.w + (b.w - a.w) * t
    ));
}

int ClampHeroSelectionIndex(int index) {
    return ImClamp(index, 0, IM_ARRAYSIZE(kHeroOptions) - 1);
}

const HeroOption& CurrentHeroOption() {
    UI::state.selectedTypeIndex = ClampHeroSelectionIndex(UI::state.selectedTypeIndex);
    return kHeroOptions[UI::state.selectedTypeIndex];
}

static int FindHeroOptionIndexById(uint64_t heroId) {
    if (heroId == 0)
        return 0;

    for (int i = 1; i < IM_ARRAYSIZE(kHeroOptions); ++i) {
        if (kHeroOptions[i].heroId == heroId)
            return i;
    }
    return -1;
}

static const HeroOption* FindHeroOptionById(uint64_t heroId) {
    const int index = FindHeroOptionIndexById(heroId);
    return index >= 0 ? &kHeroOptions[index] : nullptr;
}

static ID3D11ShaderResourceView* HeroAvatarForName(const char* label) {
    if (!label || label[0] == '\0')
        return nullptr;

    IconManager* icons = Render::GetIconManager();
    if (!icons)
        return nullptr;

    const std::string slug = OW::HeroDisplayNameToSlug(label);
    if (slug.empty() || slug == "all")
        return nullptr;

    return icons->LoadHeroAvatar(slug);
}

static ID3D11ShaderResourceView* HeroAvatarForOption(const HeroOption& hero) {
    if (hero.heroId == 0)
        return nullptr;
    return HeroAvatarForName(hero.label);
}

ID3D11ShaderResourceView* HeroSkillIconForDefinition(const OW::HeroSkillDefinition& definition) {
    IconManager* icons = Render::GetIconManager();
    if (!icons || !definition.heroSlug || !definition.iconSlug)
        return nullptr;

    const std::string key = std::string(definition.heroSlug) + "/" + definition.iconSlug;
    if (ID3D11ShaderResourceView* icon = icons->GetIcon(key))
        return icon;

    icons->LoadAbilityIcons(definition.heroSlug, { definition.iconSlug });
    return icons->GetIcon(key);
}

static std::string HeroDisplayNameForId(uint64_t heroId) {
    if (heroId == 0)
        return "Not detected";

    if (const HeroOption* option = FindHeroOptionById(heroId))
        return option->label;

    const OW::c_entity localSnapshot = OW::SnapshotLocalEntity();
    std::string name = OW::GetHeroEngNames(heroId, localSnapshot.LinkBase);
    if (name.empty() || name == "Unknown") {
        char unknown[64] = {};
        std::snprintf(unknown, sizeof(unknown), "Unknown (0x%llX)",
                      static_cast<unsigned long long>(heroId));
        return unknown;
    }
    return name;
}

static std::string SaveSelectedConfig() {
    const HeroOption& selectedHero = CurrentHeroOption();
    const std::string path = OW::Config::ConfigPath();
    const OW::c_entity localSnapshot = OW::SnapshotLocalEntity();
    OW::Config::NormalizeHeroPresets();

    if (IsConcreteHeroSelection(selectedHero)) {
        const std::string heroPath = OW::Config::HeroConfigPath(path);
        if (!OW::Config::SaveConfig(path)) {
            s_configSaveFailed = true;
            return OW::Config::LastPersistenceError();
        }
        if (!OW::Config::SaveConfigForHero(path, selectedHero.heroId, localSnapshot.LinkBase)) {
            s_configSaveFailed = true;
            return std::string(OW::Config::uiLanguage == OW::Config::kUiLanguageChineseSimplified
                ? "系统设置已保存，当前英雄保存失败：" : "System saved; current hero save failed: ") +
                OW::Config::LastPersistenceError();
        }
        s_configSaveFailed = false;
        std::string logStatus = "Saved ";
        logStatus += selectedHero.label;
        logStatus += " config";
        Diagnostics::Info("%s to %s.", logStatus.c_str(), heroPath.c_str());
        std::string status = T(UiText::SavedPrefix);
        status += selectedHero.label;
        status += T(UiText::ConfigSuffix);
        return status;
    }

    if (!OW::Config::SaveAllConfig(path)) {
        s_configSaveFailed = true;
        return OW::Config::LastPersistenceError();
    }
    s_configSaveFailed = false;
    const uint64_t savedHeroId = OW::Config::lastheroid > 0
        ? static_cast<uint64_t>(OW::Config::lastheroid)
        : localSnapshot.HeroID;
    const std::string savedName = savedHeroId != 0
        ? HeroDisplayNameForId(savedHeroId)
        : std::string("global");
    std::string logStatus = "Saved ";
    logStatus += savedName;
    logStatus += " config";
    Diagnostics::Info("%s to %s.", logStatus.c_str(), path.c_str());
    std::string status = T(UiText::SavedPrefix);
    status += savedHeroId != 0 ? savedName : T(UiText::GlobalConfig);
    status += T(UiText::ConfigSuffix);
    return status;
}

static uint64_t DetectedLocalHeroId() {
    const Diagnostics::StatusSnapshot snapshot = Diagnostics::Snapshot();
    return snapshot.localEntity.selectedHeroId;
}

void ApplySelectedTypePreset() {
    const HeroOption& hero = CurrentHeroOption();
    if (hero.heroId == 0)
        return;

    const int aimSlotIndex = ActiveHeroPresetSlotIndex(ActionSlotKind::Aim);
    if (IsHeroActionSlotEnabled(ActionSlotKind::Aim, hero.heroId, aimSlotIndex)) {
        const OW::Config::HeroPreset preset =
            GetHeroActionPresetOrDefault(ActionSlotKind::Aim, hero.heroId, aimSlotIndex);
        ApplyHeroActionPresetToGlobals(ActionSlotKind::Aim, preset);
    }

    const int triggerSlotIndex = ActiveHeroPresetSlotIndex(ActionSlotKind::Trigger);
    if (IsHeroActionSlotEnabled(ActionSlotKind::Trigger, hero.heroId, triggerSlotIndex)) {
        const OW::Config::HeroPreset preset =
            GetHeroActionPresetOrDefault(ActionSlotKind::Trigger, hero.heroId, triggerSlotIndex);
        ApplyHeroActionPresetToGlobals(ActionSlotKind::Trigger, preset);
    }
}

static bool SelectTypeIndex(int index) {
    index = ClampHeroSelectionIndex(index);
    if (UI::state.selectedTypeIndex == index)
        return false;

    UI::state.selectedTypeIndex = index;
    ApplySelectedTypePreset();
    return true;
}

static void SyncSelectedTypeWithDetectedHero() {
    if (!UI::state.followDetectedHero) return;
    const uint64_t detectedHeroId = DetectedLocalHeroId();
    if (detectedHeroId == 0) {
        s_lastSyncedDetectedHeroId = 0;
        return;
    }

    if (detectedHeroId == s_lastSyncedDetectedHeroId)
        return;

    s_lastSyncedDetectedHeroId = detectedHeroId;
    const int detectedIndex = FindHeroOptionIndexById(detectedHeroId);
    if (detectedIndex > 0)
        SelectTypeIndex(detectedIndex);
}

static bool SaveSelectedTypePreset() {
    const HeroOption& hero = CurrentHeroOption();
    if (hero.heroId == 0)
        return false;

    const int slotIndex = ActiveHeroPresetSlotIndex(ActionSlotKind::Aim);
    const OW::Config::HeroPreset preset = MakeCurrentHeroActionPreset(ActionSlotKind::Aim);
    SetHeroActionPreset(ActionSlotKind::Aim, hero.heroId, slotIndex, preset);
    return OW::Config::SaveHeroConfigForHero(OW::Config::ConfigPath(), hero.heroId);
}

static bool LoadSelectedTypePreset() {
    const HeroOption& hero = CurrentHeroOption();
    if (hero.heroId == 0)
        return false;

    ActiveHeroPresetSlotIndex(ActionSlotKind::Aim);
    ActiveHeroPresetSlotIndex(ActionSlotKind::Trigger);
    OW::Config::LoadHeroConfig(OW::Config::ConfigPath());
    ApplySelectedTypePreset();
    return true;
}

static std::string SkeletonBoneMaskPreview(OW::SkeletonBoneMask rawMask);

static const char* PresetAimBehaviorName(int behavior) {
    behavior = ImClamp(behavior, 0, IM_ARRAYSIZE(kAimBehavior) - 1);
    return kAimBehavior[behavior];
}

static void DrawPresetSummary(const HeroOption& hero,
                              const OW::Config::HeroPreset& preset,
                              bool hasStoredPreset,
                              ActionSlotKind kind) {
    char summary[320] = {};
    const char* scope = hero.heroId == 0
        ? "Global defaults"
        : (hasStoredPreset ? "Stored preset" : "Using global defaults");
    if (kind == ActionSlotKind::Aim) {
        const auto resolved = OW::Config::ResolveBehaviorPreset(preset.behaviorRef);
        const std::string skeleton = SkeletonBoneMaskPreview(preset.aimBoneMask);
        std::snprintf(summary, sizeof(summary),
                      "%s - %s | %s (%s + %s) | Speed %.1f%% | FOV %.0f deg | %s | Hitbox %.0f%%",
                      hero.label, scope, resolved.name.c_str(),
                      OW::Remake::TrajectoryPlannerName(resolved.planner),
                      OW::Remake::OutputRendererName(resolved.renderer),
                      resolved.speedScale, preset.fov,
                      skeleton.c_str(), preset.hitbox);
    } else {
        std::snprintf(summary, sizeof(summary),
                      "%s - %s | Trigger %s | %s | %s | Hitbox %.0f%% | %s",
                      hero.label, scope,
                      preset.trigger.enabled ? "On" : "Off",
                      OW::AttackActionNameForHero(hero.heroId, preset.trigger.action),
                      OW::Labels::TriggerbotModeName(preset.trigger.mode),
                      preset.hitbox,
                      OW::Labels::AimModeName(preset.aimMode));
    }
    ImGui::TextUnformatted(summary);
}

// Shared avatar browser for the editing hero and target-hero sets.
static bool HeroBrowserTile(const HeroOption& hero, const ImVec2& size,
                            bool selected, const char* assignedTo = nullptr, const bool* alertEnabled = nullptr) {
    ImGui::BeginDisabled(assignedTo != nullptr);
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(HeroScopeName(hero), size, ImGuiButtonFlags_EnableNav);
    const ImGuiID tileId = ImGui::GetItemID();
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();

    auto& springs = UI::Apple::Springs();
    const float tileScale = springs.StepReducedMotionAware(
        tileId ^ 0xB701u,
        active ? 0.96f : (hovered ? 1.035f : 1.0f),
        UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);

    ImVec2 rMin = pos;
    ImVec2 rMax(pos.x + size.x, pos.y + size.y);
    const ImVec2 center((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f);
    UI::Apple::ScaleRectFromAnchor(rMin, rMax, center, tileScale);

    auto* draw = ImGui::GetWindowDrawList();
    const float round = UI::Theme::kRadiusNavPill * scale;
    const ImU32 fillTarget = selected
        ? UI::Apple::LerpColorU32(kColNavSelected, kColAccent, UI::Apple::Context().isLightTheme ? 0.12f : 0.18f)
        : (hovered ? kColControlHover : kColControl);
    const ImU32 fillCol = springs.StepColorU32(tileId ^ 0xB702u, fillTarget, 0.13f);
    const ImU32 borderCol = springs.StepColorU32(
        tileId ^ 0xB703u,
        selected ? kColAccent : (hovered ? kColHairlineStrong : kColHairline), 0.13f);

    UI::Apple::DrawGlassSurface(
        draw, rMin, rMax, round, fillCol,
        selected || hovered ? kColSpecularSubtle : 0,
        borderCol, hovered ? 0.55f : 0.0f);
    if (selected) {
        draw->AddRect(rMin, rMax, kColAccent, round, 0, 1.6f);
    }

    const float curW = rMax.x - rMin.x;
    const float iconSize = 42.0f * tileScale;
    const ImVec2 iconMin(rMin.x + (curW - iconSize) * 0.5f, rMin.y + 7.0f * tileScale);
    const ImVec2 iconMax(iconMin.x + iconSize, iconMin.y + iconSize);
    if (auto* avatar = HeroAvatarForOption(hero)) {
        draw->AddImageRounded(reinterpret_cast<ImTextureID>(avatar), iconMin, iconMax,
            ImVec2(0, 0), ImVec2(1, 1),
            alertEnabled && !*alertEnabled ? IM_COL32(184, 184, 184, 110) : IM_COL32_WHITE,
            UI::Theme::kRadiusControl * scale);
    } else {
        draw->AddRectFilled(iconMin, iconMax, kColPanelSoft, UI::Theme::kRadiusControl * scale);
        const char* glyph = hero.heroId ? "?" : L("All");
        const ImVec2 gsz = ImGui::CalcTextSize(glyph);
        draw->AddText(ImVec2(iconMin.x + (iconSize - gsz.x) * 0.5f, iconMin.y + (iconSize - gsz.y) * 0.5f),
                      kColTextVibrant, glyph);
    }

    const auto textSize = ImGui::CalcTextSize(HeroScopeName(hero), nullptr, false, curW - 8.0f);
    draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
        ImVec2(rMin.x + (std::max)(4.0f, (curW - textSize.x) * 0.5f), rMin.y + 54.0f * tileScale),
        selected ? kColTextVibrant : kColText, HeroScopeName(hero), nullptr, curW - 8.0f);

    if (selected) {
        const ImVec2 badge(rMax.x - 11.0f * scale, rMin.y + 11.0f * scale);
        draw->AddCircleFilled(badge, 7.5f * scale, kColAccent, 20);
        ImGui::RenderCheckMark(draw, ImVec2(badge.x - 4.2f * scale, badge.y - 4.2f * scale), kColTextOnAccent, 8.5f * scale);
    }
    ImGui::RenderNavCursor(ImRect(pos, ImVec2(pos.x + size.x, pos.y + size.y)), tileId);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused()) {
        if (assignedTo) ImGui::SetTooltip("%s\n%s: %s", HeroScopeName(hero), L("Assigned to"), assignedTo);
        else if (alertEnabled) ImGui::SetTooltip("%s\n%s", HeroScopeName(hero), L(*alertEnabled ? "On" : "Off"));
        else ImGui::SetTooltip("%s", HeroScopeName(hero));
    }
    ImGui::EndDisabled();
    return pressed;
}

static bool HeroBrowserGrid(const char* search, bool includeCurrent, float footerHeight,
                            const std::function<bool(const HeroOption&)>& selected,
                            const std::function<const char*(const HeroOption&)>& assigned,
                            const std::function<void(int)>& activate,
                            const std::function<bool(uint64_t)>& alertEnabled = {}) {
    bool changed = false;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8, 8));
    const float itemW = (std::max)(82.0f, ImGui::GetFontSize() * 5.5f);
    float nameHeight = ImGui::GetTextLineHeight();
    for (const auto& hero : kHeroOptions)
        nameHeight = (std::max)(nameHeight, ImGui::CalcTextSize(HeroScopeName(hero), nullptr, false, itemW - 8).y);
    const float itemH = 63 + nameHeight;
    if (ImGui::BeginChild("##heroBrowserGrid", ImVec2(0, -footerHeight), true)) {
        const int columns = (std::max)(1, int((ImGui::GetContentRegionAvail().x + 8) / (itemW + 8)));
        bool any = false;
        for (const char* category : {"Global", "Tank", "Damage", "Support"}) {
            bool heading = false;
            int column = 0;
            for (int i = 0; i < IM_ARRAYSIZE(kHeroOptions); ++i) {
                const auto& hero = kHeroOptions[i];
                if ((!includeCurrent && !hero.heroId) || std::strcmp(hero.category, category)) continue;
                if (*search && !ImStristr(hero.label, nullptr, search, nullptr) &&
                    !ImStristr(UI::Text::Label(hero.label, true), nullptr, search, nullptr) &&
                    !ImStristr(HeroScopeName(hero), nullptr, search, nullptr)) continue;
                if (!heading) { ImGui::TextDisabled("%s", L(category)); heading = true; }
                if (column) ImGui::SameLine();
                ImGui::PushID(i);
                const bool enabled = alertEnabled && alertEnabled(hero.heroId);
                if (HeroBrowserTile(hero, ImVec2(itemW, itemH), selected(hero), assigned(hero), alertEnabled ? &enabled : nullptr)) {
                    activate(i);
                    changed = true;
                }
                ImGui::PopID();
                column = (column + 1) % columns;
                any = true;
            }
            if (heading) ImGui::Spacing();
        }
        if (!any) ImGui::TextWrapped("%s", L("No matching heroes. Clear the search to see all heroes."));
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    return changed;
}

static void HeroBrowserSize() {
    const auto size = ImGui::GetMainViewport()->Size;
    const float scale = (std::max)(1.0f, ImGui::GetFontSize() / 16.0f);
    ImGui::SetNextWindowSize(ImVec2((std::min)(590.0f * scale, size.x - 24),
                                   (std::min)(520.0f * scale, size.y - 24)), ImGuiCond_Always);
}

static void HeroBrowserSearch(char (&search)[128]) {
    if (ImGui::IsWindowAppearing()) { search[0] = 0; ImGui::SetKeyboardFocusHere(); }
    ImGui::TextUnformatted(L("Search heroes"));
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##heroSearch", search, sizeof(search));
}

static bool BeginHeroBrowserGlassPopup(const char* popupId) {
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    auto& springs = UI::Apple::Springs();
    const ImGuiID animId = ImHashStr(popupId) ^ 0x4B90u;
    if (!ImGui::IsPopupOpen(popupId, ImGuiPopupFlags_None)) {
        springs.Snap(animId ^ 0x1u, 0.95f);
        springs.Snap(animId ^ 0x2u, 0.0f);
    }
    HeroBrowserSize();
    const float popRound = UI::Theme::kRadiusPopup * scale;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale, 13.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, popRound);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
    const bool open = ImGui::BeginPopup(popupId);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    if (!open) return false;

    const float matS = springs.StepReducedMotionAware(
        animId ^ 0x1u, 1.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Scale);
    const float alpha = springs.StepReducedMotionAware(
        animId ^ 0x2u, 1.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Opacity);

    const ImVec2 pPos = ImGui::GetWindowPos();
    const ImVec2 pSz = ImGui::GetWindowSize();
    ImVec2 gMin = pPos;
    ImVec2 gMax(pPos.x + pSz.x, pPos.y + pSz.y);
    UI::Apple::ScaleRectFromAnchor(gMin, gMax, ImVec2(pPos.x + pSz.x * 0.5f, pPos.y + pSz.y * 0.5f), matS);
    auto* dl = ImGui::GetWindowDrawList();
    dl->PushClipRectFullScreen();
    UI::Apple::DrawGlassSurface(
        dl, gMin, gMax, popRound,
        UI::Apple::WithAlpha(kColPopoverBg, alpha),
        UI::Apple::WithAlpha(kColSpecularTop, alpha),
        UI::Apple::WithAlpha(kColHairlineStrong, alpha),
        2.8f * alpha);
    dl->PopClipRect();
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    return true;
}

static void EndHeroBrowserGlassPopup() {
    ImGui::PopStyleVar();
    ImGui::EndPopup();
}

bool UIAlertHeroSelect(const char* id, uint64_t& heroId, const std::function<bool(uint64_t)>& enabled) {
    const bool zh = OW::Config::uiLanguage == OW::Config::kUiLanguageChineseSimplified;
    const auto* hero = FindHeroOptionById(heroId);
    auto* avatar = hero ? HeroAvatarForOption(*hero) : nullptr;
    SettingRow(zh ? "目标英雄" : "Target hero");
    if (avatar) {
        const float size = ControlHeight();
        ImGui::Image(reinterpret_cast<ImTextureID>(avatar), ImVec2(size, size));
        ImGui::SameLine(0, 8);
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(hero ? HeroScopeName(*hero) : (zh ? "全部英雄" : "All heroes"));
    ImGui::SameLine(0, 10);
    const auto label = std::string(zh ? "显示所有英雄###" : "Show all heroes###") + id;
    if (ImGui::Button(label.c_str(), ImVec2(0, ControlHeight())))
        ImGui::OpenPopup("##alertHeroBrowser");
    SettingTooltip(zh ? "亮色：已开启预警规则　淡色：未开启" : "Bright: alerts enabled   Dim: alerts off");
    if (!BeginHeroBrowserGlassPopup("##alertHeroBrowser")) return false;
    static char search[128]{};
    HeroBrowserSearch(search);
    const bool changed = HeroBrowserGrid(search, false, ControlHeight() + 8,
        [&](const HeroOption& item) { return item.heroId == heroId; },
        [](const HeroOption&) -> const char* { return nullptr; },
        [&](int index) { heroId = kHeroOptions[index].heroId; s_hasUnsavedChanges = true; ImGui::CloseCurrentPopup(); },
        enabled);
    if (ImGui::Button(L("Done"))) ImGui::CloseCurrentPopup();
    EndHeroBrowserGlassPopup();
    return changed;
}

static bool TypePickerPanel(int selectedIndex, bool includeCurrent,
                            const std::function<void(int)>& selectHero) {
    if (!BeginHeroBrowserGlassPopup("TypePickerPopup")) return false;
    static char search[128]{};
    ImGui::TextUnformatted(L("Browse all heroes"));
    HeroBrowserSearch(search);
    const bool changed = HeroBrowserGrid(search, includeCurrent, ControlHeight() + 8,
        [&](const HeroOption& hero) { return kHeroOptions[selectedIndex].heroId == hero.heroId; },
        [](const HeroOption&) -> const char* { return nullptr; },
        [&](int i) { selectHero(i); ImGui::CloseCurrentPopup(); });
    if (ImGui::Button(L("Done"))) ImGui::CloseCurrentPopup();
    EndHeroBrowserGlassPopup();
    return changed;
}

bool UIHeroMultiSelect(const char* id, std::vector<uint64_t>& heroes,
                       const OW::AimPlan::Plan* plan, uint64_t ownGroup) {
    std::string summary;
    for (const auto& hero : kHeroOptions) if (OW::AimPlan::Contains(heroes, hero.heroId)) {
        if (!summary.empty()) summary += ", ";
        summary += L(hero.label);
    }
    char count[96]{};
    std::snprintf(count, sizeof(count), L("Selected heroes: %d"), int(heroes.size()));
    const std::string preview = heroes.empty() ? L("Choose target heroes") : std::string(count) + "  " + summary;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 size(ImGui::GetContentRegionAvail().x, ControlHeight());
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const bool open = ImGui::InvisibleButton(id, size);
    const ImGuiID itemId = ImGui::GetItemID();
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();

    auto& springs = UI::Apple::Springs();
    const float btnScale = springs.StepReducedMotionAware(
        itemId ^ 0x4E01u, active ? 0.985f : 1.0f,
        UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);
    const ImU32 btnBg = springs.StepColorU32(
        itemId ^ 0x4E02u,
        active ? kColControlHot : (hovered ? kColControlHover : kColControl), 0.13f);
    const ImU32 btnBorder = springs.StepColorU32(
        itemId ^ 0x4E03u, hovered ? kColHairlineStrong : kColHairline, 0.13f);

    ImVec2 rMin = pos;
    ImVec2 rMax(pos.x + size.x, pos.y + size.y);
    UI::Apple::ScaleRectFromAnchor(rMin, rMax, ImVec2((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f), btnScale);
    auto* dl = ImGui::GetWindowDrawList();
    UI::Apple::DrawGlassSurface(dl, rMin, rMax, UI::Theme::kRadiusControl * scale, btnBg, kColSpecularSubtle, btnBorder, 0.0f);
    ImGui::RenderTextEllipsis(dl, ImVec2(rMin.x + 10.0f * scale, rMin.y + (size.y - ImGui::GetTextLineHeight()) * 0.5f),
        ImVec2(rMax.x - 26.0f * scale, rMax.y), rMax.x - 26.0f * scale, preview.c_str(), nullptr, nullptr);
    ImGui::RenderArrow(dl, ImVec2(rMax.x - 20.0f * scale, rMin.y + (size.y - 12.0f * scale) * 0.5f),
                       hovered ? kColTextVibrant : kColTextMuted, ImGuiDir_Down, 0.78f);
    if (ImGui::IsItemHovered() || ImGui::IsItemFocused()) ImGui::SetTooltip("%s\n%s", L("Browse all heroes"), summary.c_str());
    ImGuiContext& g = *ImGui::GetCurrentContext();
    IMGUI_TEST_ENGINE_ITEM_INFO(itemId,id,g.LastItemData.StatusFlags);
    ImGui::PushID(id);
    if (open) ImGui::OpenPopup("##targetHeroBrowser");
    bool changed = false;
    if (BeginHeroBrowserGlassPopup("##targetHeroBrowser")) {
        static char search[128]{};
        ImGui::TextUnformatted(L("Browse all heroes"));
        HeroBrowserSearch(search);
        if (plan) SettingTooltip(L("Unavailable heroes already belong to another exception."));
        changed = HeroBrowserGrid(search, false, ControlHeight() + 8,
            [&](const HeroOption& hero) { return OW::AimPlan::Contains(heroes, hero.heroId); },
            [&](const HeroOption& hero) -> const char* {
                if (plan) for (const auto& group : plan->groups)
                    if (group.id != ownGroup && OW::AimPlan::Contains(group.heroes, hero.heroId)) return group.name.c_str();
                return nullptr;
            },
            [&](int i) {
                const auto hero = kHeroOptions[i].heroId;
                if (OW::AimPlan::Contains(heroes, hero)) std::erase(heroes, hero);
                else heroes.push_back(hero);
                s_hasUnsavedChanges = true;
            });
        if (ImGui::Button(L("Done"))) ImGui::CloseCurrentPopup();
        ImGui::SameLine();
        ImGui::BeginDisabled(heroes.empty());
        if (ImGui::Button(L("Clear selection"))) { heroes.clear(); changed = true; s_hasUnsavedChanges = true; }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::Text(L("Selected heroes: %d"), int(heroes.size()));
        EndHeroBrowserGlassPopup();
    }
    ImGui::PopID();
    return changed;
}

static bool CreateTextureFromIconResource(ID3D11Device* device, int resourceId, int size,
                                          ID3D11ShaderResourceView** outTexture) {
    if (!device || !outTexture || size <= 0)
        return false;

    *outTexture = nullptr;

    HICON icon = static_cast<HICON>(
        LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(resourceId),
                   IMAGE_ICON, size, size, LR_DEFAULTCOLOR)
    );
    if (!icon)
        return false;

    BITMAPINFO bitmapInfo = {};
    bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth = size;
    bitmapInfo.bmiHeader.biHeight = -size;
    bitmapInfo.bmiHeader.biPlanes = 1;
    bitmapInfo.bmiHeader.biBitCount = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;

    HDC screenDc = GetDC(nullptr);
    HDC memoryDc = screenDc ? CreateCompatibleDC(screenDc) : nullptr;
    void* bgraBits = nullptr;
    HBITMAP bitmap = screenDc
        ? CreateDIBSection(screenDc, &bitmapInfo, DIB_RGB_COLORS, &bgraBits, nullptr, 0)
        : nullptr;
    if (screenDc)
        ReleaseDC(nullptr, screenDc);

    if (!memoryDc || !bitmap || !bgraBits) {
        if (bitmap)
            DeleteObject(bitmap);
        if (memoryDc)
            DeleteDC(memoryDc);
        DestroyIcon(icon);
        return false;
    }

    const size_t pixelBytes = static_cast<size_t>(size) * static_cast<size_t>(size) * 4;
    std::memset(bgraBits, 0, pixelBytes);

    HGDIOBJ oldBitmap = SelectObject(memoryDc, bitmap);
    const BOOL drewIcon = DrawIconEx(memoryDc, 0, 0, icon, size, size, 0, nullptr, DI_NORMAL);
    if (oldBitmap)
        SelectObject(memoryDc, oldBitmap);

    if (!drewIcon) {
        DeleteObject(bitmap);
        DeleteDC(memoryDc);
        DestroyIcon(icon);
        return false;
    }

    std::vector<std::uint8_t> rgba(pixelBytes);
    const auto* bgra = static_cast<const std::uint8_t*>(bgraBits);
    bool hasAlpha = false;
    for (int i = 0; i < size * size; ++i) {
        rgba[i * 4 + 0] = bgra[i * 4 + 2];
        rgba[i * 4 + 1] = bgra[i * 4 + 1];
        rgba[i * 4 + 2] = bgra[i * 4 + 0];
        rgba[i * 4 + 3] = bgra[i * 4 + 3];
        hasAlpha = hasAlpha || rgba[i * 4 + 3] != 0;
    }

    if (!hasAlpha) {
        for (int i = 0; i < size * size; ++i) {
            if (rgba[i * 4 + 0] || rgba[i * 4 + 1] || rgba[i * 4 + 2])
                rgba[i * 4 + 3] = 0xFF;
        }
    }

    DeleteObject(bitmap);
    DeleteDC(memoryDc);
    DestroyIcon(icon);

    D3D11_TEXTURE2D_DESC textureDesc = {};
    textureDesc.Width = static_cast<UINT>(size);
    textureDesc.Height = static_cast<UINT>(size);
    textureDesc.MipLevels = 1;
    textureDesc.ArraySize = 1;
    textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    textureDesc.SampleDesc.Count = 1;
    textureDesc.SampleDesc.Quality = 0;
    textureDesc.Usage = D3D11_USAGE_DEFAULT;
    textureDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData = {};
    initData.pSysMem = rgba.data();
    initData.SysMemPitch = static_cast<UINT>(size * 4);

    ID3D11Texture2D* texture = nullptr;
    HRESULT hr = device->CreateTexture2D(&textureDesc, &initData, &texture);
    if (FAILED(hr) || !texture)
        return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = textureDesc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;

    ID3D11ShaderResourceView* srv = nullptr;
    hr = device->CreateShaderResourceView(texture, &srvDesc, &srv);
    texture->Release();

    if (FAILED(hr) || !srv)
        return false;

    *outTexture = srv;
    return true;
}

// =====================================================================
// FORMAT SLIDER VALUE  (mirrors React formatSliderText)
// =====================================================================
static float StepFromDecimalPlaces(int decimals) {
    decimals = ImClamp(decimals, 0, 4);

    float step = 1.0f;
    for (int i = 0; i < decimals; ++i)
        step *= 0.1f;
    return step;
}

static float SliderKeyboardSlowStep(float, float, const Spec& format, bool integralValue) {
    return integralValue ? 1.0f : StepFromDecimalPlaces(format.decimals);
}

static float RoundToSliderStep(float value, float step) {
    if (step <= 0.0f)
        return value;
    return std::round(value / step) * step;
}

// =====================================================================
// UIGroupBox  --  Tier-2 NeverLose + Apple Card (kRadiusCard = 14px),
//                 crisp compact padding, 1px specular catch & hairline.
// =====================================================================
bool UIGroupBox(const char* title, float minHeightPx, float bottomGapPx) {
    if (g_gbOpen)
        CloseGroupBox();
    UI::Search::Anchor(title);
    title = L(title);

    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    g_gbOpen = true;
    g_gbMinHeight = minHeightPx;
    g_gbBottomGap = (std::max)(bottomGapPx, 8.0f * scale);
    std::strncpy(g_gbTitle, title, sizeof(g_gbTitle) - 1);
    g_gbTitle[sizeof(g_gbTitle) - 1] = '\0';

    ImFont* secFont = UI::Theme::ResolveFont(UI::Theme::gFontSection);
    const float secSize = ScaledFontPx(secFont, 15.5f);

    ImVec2 pos = ImGui::GetCursorScreenPos();
    auto* dl = ImGui::GetWindowDrawList();
    g_gbDrawSplitter.Split(dl, 2);
    g_gbDrawSplitter.SetCurrentChannel(dl, 1);

    // Compact, structured breathing room for card header + inset hairline
    ImGui::Dummy(ImVec2(0.0f, secSize + 15.0f * scale));

    g_gbStartPos = pos;
    g_gbWidth    = ImGui::GetContentRegionAvail().x;

    ImGui::Indent(kGroupContentIndent);
    ImGui::BeginGroup();
    return true;
}

// =====================================================================
// CloseGroupBox  --  Draws the Tier-2 NeverLose + Apple card frame.
// =====================================================================
struct GroupBoxFrame {
    ImVec2 min;
    ImVec2 max;
    std::string title;
};

static void DrawGroupBoxFrame(ImDrawList* draw, const GroupBoxFrame& frame) {
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float rounding = UI::Theme::kRadiusCard * scale;

    UI::Apple::DrawGlassSurface(
        draw, frame.min, frame.max, rounding,
        kColCardBg, kColSpecularTop, kColHairline, 0.55f);

    ImFont* secFont = UI::Theme::ResolveFont(UI::Theme::gFontSection);
    const float secSize = ScaledFontPx(secFont, 15.5f);
    const ImVec2 textMin(frame.min.x + kGroupContentIndent, frame.min.y + 8.0f * scale);
    const float maxTextX = (std::max)(textMin.x, frame.max.x - kControlRightPadding - 4.0f * scale);

    draw->PushClipRect(ImVec2(textMin.x, frame.min.y), ImVec2(maxTextX, textMin.y + secSize + 3.0f), true);
    UI::Apple::DrawTrackedText(
        draw, secFont, secSize, textMin, kColTextVibrant,
        frame.title.c_str(), UI::Apple::kTrackingSection * scale);
    draw->PopClipRect();

    // Subtle 1px inset hairline separating the card title from rows
    const float divY = frame.min.y + secSize + 13.5f * scale;
    if (divY < frame.max.y - 6.0f) {
        draw->AddLine(
            ImVec2(frame.min.x + kGroupContentIndent, divY),
            ImVec2(frame.max.x - kGroupContentIndent, divY),
            kColRowDivider, 1.0f);
    }
}

static GroupBoxFrame FinishGroupBox(bool drawFrame) {
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float bottomPad = 10.0f * scale;
    if (g_gbMinHeight > 0.0f) {
        const float desiredContentEndY = g_gbStartPos.y + g_gbMinHeight - bottomPad;
        const float currentY = ImGui::GetCursorScreenPos().y;
        if (currentY < desiredContentEndY)
            ImGui::Dummy(ImVec2(0.0f, desiredContentEndY - currentY));
    }

    ImGui::EndGroup();
    ImGui::Unindent(kGroupContentIndent);

    const GroupBoxFrame frame{
        g_gbStartPos,
        ImVec2(MaxFloat(g_gbStartPos.x + 1.0f, g_gbStartPos.x + g_gbWidth - kGroupBorderClipInset),
               MaxFloat(ImGui::GetItemRectMax().y + bottomPad, g_gbStartPos.y + g_gbMinHeight)),
        g_gbTitle
    };
    if (drawFrame) {
        g_gbDrawSplitter.SetCurrentChannel(ImGui::GetWindowDrawList(), 0);
        DrawGroupBoxFrame(ImGui::GetWindowDrawList(), frame);
    }

    const float cursorY = ImGui::GetCursorScreenPos().y;
    if (cursorY < frame.max.y + g_gbBottomGap)
        ImGui::Dummy(ImVec2(0.0f, frame.max.y + g_gbBottomGap - cursorY));

    g_gbDrawSplitter.Merge(ImGui::GetWindowDrawList());
    g_gbOpen = false;
    g_gbMinHeight = 0.0f;
    return frame;
}

void CloseGroupBox() {
    if (g_gbOpen)
        FinishGroupBox(true);
}

// =====================================================================
// UICheckbox  --  Compact NeverLose 30x18 (kRadiusToggle = 9px, 14px thumb)
//                 with Apple critically damped spring travel & press squish.
// =====================================================================
static float g_settingRowCursorY = -1000.0f;

bool UICheckbox(const char* label, bool* value) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;

    ImGuiContext& g    = *GImGui;
    const ImGuiID id   = window->GetID(label);
    const float scale  = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float trackW = 30.0f * scale;
    const float trackH = 18.0f * scale;
    const float height = ControlHeight();
    const float spacing = g.Style.ItemInnerSpacing.x + 3.0f * scale;
    const bool inSettingRow = std::abs(window->DC.CursorPos.y - g_settingRowCursorY) < 2.0f;
    if (inSettingRow)
        g_settingRowCursorY = -1000.0f;

    const char* displayLabel = label[0] == '#' ? label : L(label);
    const char* labelEnd = ImGui::FindRenderedTextEnd(displayLabel);
    const bool hasVisibleLabel = !inSettingRow && (labelEnd > displayLabel);
    const ImVec2 labelSize = hasVisibleLabel
        ? ImGui::CalcTextSize(displayLabel, labelEnd, false)
        : ImVec2(0.0f, 0.0f);
    ImVec2 pos = window->DC.CursorPos;

    ImRect bb(pos, ImVec2(pos.x + trackW + (hasVisibleLabel ? spacing + labelSize.x : 0.0f), pos.y + height));

    ImGui::ItemSize(bb, g.Style.FramePadding.y);
    if (!ImGui::ItemAdd(bb, id)) return false;

    bool hovered = false, held = false;
    bool pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held);
    if (pressed) {
        *value = !*value;
        s_hasUnsavedChanges = true;
    }
    ImGui::RenderNavCursor(bb, id);
    IMGUI_TEST_ENGINE_ITEM_INFO(id, label, g.LastItemData.StatusFlags);

    const ImVec2 boxMin(bb.Min.x, bb.Min.y + (height - trackH) * 0.5f);
    const ImVec2 boxMax(boxMin.x + trackW, boxMin.y + trackH);
    const auto hyst = UI::Apple::UpdateHysteresisPress(id ^ 0x51D9u, bb.Min, bb.Max, hovered || held, 10.0f);
    const bool visualPress = (held && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) || hyst.pressedVisual;

    auto& springs = UI::Apple::Springs();
    const float checkedT = springs.StepReducedMotionAware(
        id ^ 0x51D3u, *value ? 1.0f : 0.0f,
        UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Spatial);
    const float squishT = springs.StepReducedMotionAware(
        id ^ 0x51D4u, visualPress ? 1.0f : 0.0f,
        UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);

    const bool isLight = UI::Apple::Context().isLightTheme;
    const ImU32 offTrack = isLight
        ? UI::Apple::LerpColorU32(kColControl, kColHairlineStrong, hovered ? 0.42f : 0.30f)
        : (hovered ? kColControlHot : kColControlHover);
    const ImU32 onTrack = hovered ? kColAccentHot : kColAccent;
    const ImU32 trackCol = springs.StepColorU32(id ^ 0x51D5u, *value ? onTrack : offTrack, 0.13f);
    const ImU32 trackBorder = springs.StepColorU32(
        id ^ 0x51D6u,
        *value ? UI::Apple::WithAlpha(kColAccentHot, 0.42f)
               : (hovered ? kColHairlineStrong : kColHairline),
        0.13f);

    const float radius = UI::Theme::kRadiusToggle * scale;
    window->DrawList->AddRectFilled(boxMin, boxMax, trackCol, radius);
    window->DrawList->AddRect(boxMin, boxMax, trackBorder, radius, 0, UI::Apple::Context().BorderThickness(1.0f));

    // Compact 14px circular thumb with subtle pointer-down horizontal squish
    const float inset = 2.0f * scale;
    const float thumbH = trackH - inset * 2.0f;
    const float stretch = 3.2f * scale * squishT;
    const float thumbW = thumbH + stretch;
    const float travel = (std::max)(0.0f, (trackW - inset * 2.0f) - thumbW);
    const float thumbX = boxMin.x + inset + travel * checkedT;
    const ImVec2 thMin(thumbX, boxMin.y + inset);
    const ImVec2 thMax(thumbX + thumbW, boxMax.y - inset);
    const float thRadius = thumbH * 0.5f;

    window->DrawList->AddRectFilled(
        ImVec2(thMin.x, thMin.y + 1.1f * scale),
        ImVec2(thMax.x, thMax.y + 1.4f * scale),
        IM_COL32(0, 0, 0, isLight ? 40 : 80), thRadius);
    const ImU32 thumbCol = springs.StepColorU32(
        id ^ 0x51D8u,
        (*value || hovered) ? IM_COL32(255, 255, 255, 254)
                            : (isLight ? IM_COL32(255, 255, 255, 250) : IM_COL32(204, 210, 222, 248)),
        0.13f);
    window->DrawList->AddRectFilled(thMin, thMax, thumbCol, thRadius);
    window->DrawList->AddRect(thMin, thMax, IM_COL32(0, 0, 0, isLight ? 24 : 34), thRadius, 0, 0.75f);

    if (hasVisibleLabel) {
        ImVec2 labelPos(bb.Min.x + trackW + spacing, bb.Min.y + (height - labelSize.y) * 0.5f);
        ImU32 labelCol = springs.StepColorU32(
            id ^ 0x51D7u,
            (hovered || visualPress || *value) ? kColTextVibrant : kColTextMuted, 0.13f);
        window->DrawList->AddText(labelPos, labelCol, displayLabel, labelEnd);
    }

    return pressed;
}

// =====================================================================
// UISlider  --  Sleek NeverLose 3.5px track (kRadiusSlider = 2px) +
//               11px crisp white thumb (spring hover/drag + rubber-band)
//               + compact right-aligned kRadiusControl (5px) mono readout.
// =====================================================================
void PushControlWidth(float rightPaddingPx) {
    const float width = MaxFloat(1.0f, ImGui::GetContentRegionAvail().x - rightPaddingPx);
    ImGui::PushItemWidth(width);
}

bool UISlider(const char* label, float* value, float v_min, float v_max,
                     const Spec& format, bool integralValue) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;

    const ImGuiID id   = window->GetID(label);
    const float scale  = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float height = ControlHeight();

    ImVec2 pos  = window->DC.CursorPos;
    const float availableWidth = ImGui::GetContentRegionAvail().x;
    float width = ImGui::CalcItemWidth();
    if (width <= 0.0f || width > availableWidth)
        width = availableWidth;
    width = MaxFloat(1.0f, width);
    ImRect bb(pos, ImVec2(pos.x + width, pos.y + height));

    ImGui::ItemSize(bb);
    if (!ImGui::ItemAdd(bb, id, nullptr, ImGuiItemFlags_Inputable)) return false;

    char tmp[64];
    const char* displayText = L(Format(tmp, sizeof(tmp), *value, format));
    ImFont* monoFont = UI::Theme::ResolveFont(UI::Theme::gFontMono);
    const float monoPx = ScaledFontPx(monoFont, 12.8f);
    const ImVec2 valTextSize = monoFont
        ? monoFont->CalcTextSizeA(monoPx, FLT_MAX, 0.0f, displayText)
        : ImGui::CalcTextSize(displayText);

    const bool showSeparatePill = width >= 116.0f * scale;
    const float pillMinW = 48.0f * scale;
    const float pillMaxW = (std::max)(pillMinW, width * 0.42f);
    const float pillW = showSeparatePill ? std::clamp(valTextSize.x + 14.0f * scale, pillMinW, pillMaxW) : 0.0f;
    const float pillGap = showSeparatePill ? 9.0f * scale : 0.0f;
    const float thumbMargin = 6.5f * scale;
    const float trackAreaMaxX = showSeparatePill ? (bb.Max.x - pillW - pillGap) : bb.Max.x;
    const float trackMinX = bb.Min.x + thumbMargin;
    const float trackMaxX = (std::max)(trackMinX + 4.0f, trackAreaMaxX - thumbMargin);
    const float trackW = trackMaxX - trackMinX;

    float range  = (v_max - v_min);
    float v_norm = (range > 0.0f) ? (*value - v_min) / range : 0.0f;
    v_norm = ImClamp(v_norm, 0.0f, 1.0f);

    ImGuiContext& g = *GImGui;
    bool hovered = false, held = false;
    bool pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held,
                                         ImGuiButtonFlags_MouseButtonLeft |
                                         ImGuiButtonFlags_PressedOnClick);
    bool valueChanged = false;

    auto assignValue = [&](float next) {
        next = ImClamp(next, v_min, v_max);
        if (integralValue)
            next = static_cast<float>(ImClamp(static_cast<int>(std::lround(next)),
                                              static_cast<int>(std::lround(v_min)),
                                              static_cast<int>(std::lround(v_max))));
        if (std::fabs(*value - next) <= 0.000001f)
            return;

        *value = next;
        valueChanged = true;
        s_hasUnsavedChanges = true;
    };

    auto setFromNorm = [&](float normalized) {
        normalized = ImClamp(normalized, 0.0f, 1.0f);
        assignValue(v_min + normalized * range);
    };

    const bool mousePressed = pressed && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    const bool mouseDragging = held && g.ActiveId == id && ImGui::IsMouseDown(ImGuiMouseButton_Left);

    if (mousePressed) {
        ImGui::SetActiveID(id, window);
        ImGui::SetFocusID(id, window);
        ImGui::FocusWindow(window);
    }

    float rubberOvershootTarget = 0.0f;
    if (mousePressed || mouseDragging) {
        const ImVec2 mousePos = ImGui::GetMousePos();
        const float rawPx = mousePos.x - trackMinX;
        const float rawNorm = rawPx / trackW;
        setFromNorm(rawNorm);
        if (!UI::Apple::Context().reducedMotion) {
            if (rawPx < 0.0f) {
                rubberOvershootTarget = UI::Apple::Rubberband(rawPx, 24.0f * scale, 0.55f);
            } else if (rawPx > trackW) {
                rubberOvershootTarget = UI::Apple::Rubberband(rawPx - trackW, 24.0f * scale, 0.55f);
            }
            rubberOvershootTarget = std::clamp(rubberOvershootTarget, -5.5f * scale, 5.5f * scale);
        }
    }

    const bool keyboardTarget = (ImGui::IsItemFocused() || hovered || g.ActiveId == id) &&
                                ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (keyboardTarget && !ImGui::GetIO().WantTextInput) {
        ImGui::SetKeyOwner(ImGuiKey_LeftArrow, id);
        ImGui::SetKeyOwner(ImGuiKey_RightArrow, id);
        ImGui::SetKeyOwner(ImGuiKey_UpArrow, id);
        ImGui::SetKeyOwner(ImGuiKey_DownArrow, id);
        ImGui::SetKeyOwner(ImGuiKey_Home, id);
        ImGui::SetKeyOwner(ImGuiKey_End, id);

        const float slowStep = SliderKeyboardSlowStep(v_min, v_max, format, integralValue);
        const float fastStep = slowStep * 10.0f;
        auto nudgeValue = [&](float delta) {
            const float next = ImClamp(*value + delta, v_min, v_max);
            assignValue(RoundToSliderStep(next, slowStep));
        };

        const ImGuiInputFlags repeat = ImGuiInputFlags_Repeat;
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, repeat, id)) {
            nudgeValue(slowStep);
        } else if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, repeat, id)) {
            nudgeValue(-slowStep);
        } else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, repeat, id)) {
            nudgeValue(fastStep);
        } else if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, repeat, id)) {
            nudgeValue(-fastStep);
        } else if (ImGui::IsKeyPressed(ImGuiKey_Home, repeat, id)) {
            assignValue(v_min);
        } else if (ImGui::IsKeyPressed(ImGuiKey_End, repeat, id)) {
            assignValue(v_max);
        }
    }

    v_norm = (range > 0.0f) ? (*value - v_min) / range : 0.0f;
    v_norm = ImClamp(v_norm, 0.0f, 1.0f);
    if (valueChanged) {
        displayText = L(Format(tmp, sizeof(tmp), *value, format));
    }

    auto& springs = UI::Apple::Springs();
    const bool interactive = hovered || held || ImGui::IsItemFocused();
    const float thumbScale = springs.StepReducedMotionAware(
        id ^ 0x6F48u, held ? 1.18f : (interactive ? 1.09f : 1.0f),
        UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Scale);
    const float rubberShift = (mousePressed || mouseDragging)
        ? (springs.Snap(id ^ 0x6F49u, rubberOvershootTarget), rubberOvershootTarget)
        : springs.StepReducedMotionAware(id ^ 0x6F49u, 0.0f, UI::Apple::kSpringMomentum, -1.0f, UI::Apple::MotionChannel::Spatial);

    const bool isLight = UI::Apple::Context().isLightTheme;
    const float trackH = 3.5f * scale;
    const float midY = bb.Min.y + height * 0.5f;
    const float stretchL = rubberShift < 0.0f ? rubberShift : 0.0f;
    const float stretchR = rubberShift > 0.0f ? rubberShift : 0.0f;
    const ImVec2 tMin(trackMinX + stretchL, midY - trackH * 0.5f);
    const ImVec2 tMax(trackMaxX + stretchR, midY + trackH * 0.5f);
    const float trackR = UI::Theme::kRadiusSlider * scale;

    const ImU32 trackBase = isLight
        ? UI::Apple::LerpColorU32(kColControl, kColHairlineStrong, interactive ? 0.40f : 0.30f)
        : (interactive ? kColControlHover : kColControl);
    const ImU32 trackCol = springs.StepColorU32(id ^ 0x6F4Au, trackBase, 0.12f);

    window->DrawList->AddRectFilled(tMin, tMax, trackCol, trackR);

    const float thumbX = trackMinX + v_norm * trackW + rubberShift * 0.72f;
    const ImU32 fillCol = springs.StepColorU32(id ^ 0x6F4Bu, held ? kColAccentHot : kColAccent, 0.12f);
    if (thumbX > tMin.x + 1.0f) {
        const ImVec2 fMax((std::min)(tMax.x, thumbX), tMax.y);
        window->DrawList->AddRectFilled(tMin, fMax, fillCol, trackR);
    }

    // Crisp 11px (r=5.5) white circular thumb with subtle shadow
    const float thumbR = 5.5f * scale * thumbScale;
    const ImVec2 thumbCenter(std::clamp(thumbX, tMin.x, tMax.x), midY);
    if (held) {
        window->DrawList->AddCircleFilled(thumbCenter, thumbR + 3.0f * scale, kColAccentGlow, 28);
    }
    window->DrawList->AddCircleFilled(ImVec2(thumbCenter.x, thumbCenter.y + 1.2f * scale),
                                      thumbR + 0.4f, IM_COL32(0, 0, 0, isLight ? 44 : 92), 28);
    window->DrawList->AddCircleFilled(thumbCenter, thumbR, IM_COL32(255, 255, 255, 255), 28);
    window->DrawList->AddCircle(thumbCenter, thumbR,
                                held ? kColAccent : (isLight ? kColHairlineStrong : IM_COL32(0, 0, 0, 44)),
                                28, held ? 1.4f : 0.9f);

    // Compact NeverLose kRadiusControl (5px) mono value box
    if (showSeparatePill) {
        const float pillH = (std::min)(height, 22.0f * scale);
        const ImVec2 pMin(bb.Max.x - pillW, midY - pillH * 0.5f);
        const ImVec2 pMax(bb.Max.x, midY + pillH * 0.5f);
        const ImU32 pillBg = springs.StepColorU32(
            id ^ 0x6F4Cu,
            held ? kColControlHover : (hovered ? kColCardBgHover : kColControl),
            0.12f);
        const ImU32 pillBorder = springs.StepColorU32(
            id ^ 0x6F4Du,
            held ? UI::Apple::WithAlpha(kColAccent, 0.72f) : (hovered ? kColHairlineStrong : kColHairline),
            0.12f);
        UI::Apple::DrawGlassSurface(window->DrawList, pMin, pMax, UI::Theme::kRadiusControl * scale,
                                    pillBg, kColSpecularSubtle, pillBorder, 0.0f);

        const ImVec2 curValSize = monoFont
            ? monoFont->CalcTextSizeA(monoPx, FLT_MAX, 0.0f, displayText)
            : ImGui::CalcTextSize(displayText);
        const ImVec2 valPos(
            pMax.x - (std::min)(pillW - 8.0f * scale, curValSize.x) - 6.0f * scale,
            midY - curValSize.y * 0.5f);
        window->DrawList->PushClipRect(ImVec2(pMin.x + 3.0f, pMin.y), ImVec2(pMax.x - 3.0f, pMax.y), true);
        window->DrawList->AddText(monoFont ? monoFont : ImGui::GetFont(), monoPx, valPos,
                                  interactive ? kColTextVibrant : kColText, displayText);
        window->DrawList->PopClipRect();
    } else {
        const ImVec2 curValSize = monoFont
            ? monoFont->CalcTextSizeA(monoPx, FLT_MAX, 0.0f, displayText)
            : ImGui::CalcTextSize(displayText);
        const ImVec2 textPos(bb.Max.x - curValSize.x - 6.0f, midY - curValSize.y * 0.5f);
        window->DrawList->AddText(monoFont ? monoFont : ImGui::GetFont(), monoPx, textPos, kColText, displayText);
    }

    if (valueChanged)
        ImGui::MarkItemEdited(id);

    ImGui::RenderNavCursor(bb, id);
    IMGUI_TEST_ENGINE_ITEM_INFO(id, label, g.LastItemData.StatusFlags);
    return valueChanged;
}

bool UISlider(const char* label, int* value, float v_min, float v_max,
                     const Spec& format) {
    const int minValue = static_cast<int>(std::lround(v_min));
    const int maxValue = static_cast<int>(std::lround(v_max));
    const int clampedValue = ImClamp(*value, minValue, maxValue);
    float sliderValue = static_cast<float>(clampedValue);

    const bool sliderChanged = UISlider(label, &sliderValue, v_min, v_max, format, true);
    const int roundedValue = ImClamp(static_cast<int>(std::lround(sliderValue)), minValue, maxValue);
    if (roundedValue != *value) {
        *value = roundedValue;
        return true;
    }
    return sliderChanged;
}

// =====================================================================
// UISelect  --  Apple rounded combo with glass popup & specular edge.
// =====================================================================
static bool BeginControlCombo(const char* label, const char* preview) {
    const auto& style = ImGui::GetStyle();
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float paddingY = (ControlHeight() - ImGui::GetTextLineHeight()) * 0.5f;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(style.FramePadding.x, paddingY));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, UI::Theme::kRadiusControl * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, UI::Apple::Context().BorderThickness(1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, UI::Theme::kRadiusPopup * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, UI::Apple::Context().BorderThickness(1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * scale, 8.0f * scale));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kColPopoverBg);
    ImGui::PushStyleColor(ImGuiCol_Border, kColHairlineStrong);
    [[maybe_unused]] const ImGuiID id = ImGui::GetID(label);
    ImGuiContext& g = *ImGui::GetCurrentContext();
    const bool open = ImGui::BeginCombo(label, preview, ImGuiComboFlags_HeightLargest);
    IMGUI_TEST_ENGINE_ITEM_INFO(id, label, g.LastItemData.StatusFlags);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(6);
    if (open) {
        auto* popDraw = ImGui::GetWindowDrawList();
        const ImVec2 pPos = ImGui::GetWindowPos();
        const ImVec2 pSz = ImGui::GetWindowSize();
        const float inset = 11.0f * scale;
        if (pSz.x > inset * 2.0f) {
            popDraw->AddLine(ImVec2(pPos.x + inset, pPos.y + 0.5f),
                             ImVec2(pPos.x + pSz.x - inset, pPos.y + 0.5f),
                             kColSpecularTop, 1.0f);
        }
    }
    return open;
}

bool UISelect(const char* label, int* current, const char* const items[], int itemCount, bool translateItems) {
    if (*current < 0 || *current >= itemCount)
        *current = 0;

    const char* preview = translateItems ? L(items[*current]) : items[*current];
    bool changed = false;
    if (BeginControlCombo(label, preview)) {
        const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
        for (int i = 0; i < itemCount; i++) {
            const bool isSelected = (*current == i);
            std::string optionLabel = translateItems ? L(items[i]) : items[i];
            optionLabel += "###option";
            ImGui::PushID(i);
            if (ImGui::Selectable(optionLabel.c_str(), isSelected, 0, ImVec2(0.0f, 24.0f * scale))) {
                *current = i;
                changed = true;
                s_hasUnsavedChanges = true;
            }
            if (isSelected)
                ImGui::SetItemDefaultFocus();
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }

    return changed;
}

namespace {

ImGuiID g_keyBindingCaptureId = 0;
bool g_keyBindingCaptureArmed = false;

std::string VirtualKeyLabel(int vk) {
    if (vk == 0)
        return L("None");
    if (vk == VK_LBUTTON) return L("Left Mouse");
    if (vk == VK_RBUTTON) return L("Right Mouse");
    if (vk == VK_MBUTTON) return L("Middle Mouse");
    if (vk == VK_XBUTTON1) return L("Mouse 4");
    if (vk == VK_XBUTTON2) return L("Mouse 5");

    wchar_t name[64]{};
    const UINT scan = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
    if (scan && GetKeyNameTextW(static_cast<LONG>(scan) << 16, name, 64)) {
        char utf8[128]{};
        if (WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8,
                                static_cast<int>(sizeof(utf8)), nullptr, nullptr))
            return utf8;
    }

    char fallback[32]{};
    std::snprintf(fallback, sizeof(fallback), "VK 0x%02X", vk);
    return fallback;
}

std::string KeyBindingLabel(int value, UI::KeyBindingStorage storage) {
    if (storage == UI::KeyBindingStorage::AimActivationIndex) {
        if (!OW::Labels::IsCustomAimActivationKey(value))
            return L(OW::Labels::AimActivationKeyName(value));
        return VirtualKeyLabel(OW::Labels::AimActivationKeyVk(value));
    }
    return VirtualKeyLabel(value);
}

bool MouseButtonDown() {
    return (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_XBUTTON1) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_XBUTTON2) & 0x8000) != 0;
}

} // namespace

bool UI::UIKeyBinding(const char* id,
                      int* value,
                      KeyBindingStorage storage,
                      bool allowSideButtons) {
    if (!value)
        return false;

    const bool disabled = (ImGui::GetCurrentContext()->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;
    const ImGuiID bindingId = ImGui::GetID(id);
    const bool capturing = g_keyBindingCaptureId == bindingId;
    const std::string bindingLabel = capturing
        ? std::string(L("Press a key... Esc cancels"))
        : KeyBindingLabel(*value, storage);
    bool changed = false;

    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float width = MaxFloat(1.0f, (std::min)(ImGui::CalcItemWidth(), ImGui::GetContentRegionAvail().x));
    const float height = ControlHeight();
    const std::string buttonLabel = bindingLabel + "###" + id;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(buttonLabel.c_str(), ImVec2(width, height));
    const ImGuiID itemId = ImGui::GetItemID();
    const bool hovered = !disabled && ImGui::IsItemHovered();
    const bool active = !disabled && ImGui::IsItemActive();

    auto& springs = UI::Apple::Springs();
    const float pressScale = springs.StepReducedMotionAware(
        itemId ^ 0x4B01u, active ? 0.97f : 1.0f,
        UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);

    const ImU32 targetBg = disabled
        ? UI::Apple::WithAlpha(kColControl, 0.50f)
        : (capturing ? kColAccentSoft : (active ? kColControlHot : (hovered ? kColControlHover : kColControl)));
    const ImU32 targetBorder = capturing
        ? kColAccent
        : (hovered ? kColHairlineStrong : kColHairline);
    const ImU32 bgCol = springs.StepColorU32(itemId ^ 0x4B02u, targetBg, 0.13f);
    const ImU32 borderCol = springs.StepColorU32(itemId ^ 0x4B03u, targetBorder, 0.13f);

    ImVec2 rMin = pos;
    ImVec2 rMax(pos.x + width, pos.y + height);
    UI::Apple::ScaleRectFromAnchor(rMin, rMax, ImVec2((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f), pressScale);
    auto* dl = ImGui::GetWindowDrawList();
    const float keyRound = UI::Theme::kRadiusControl * scale;
    if (capturing) {
        dl->AddRect(ImVec2(rMin.x - 1.5f, rMin.y - 1.5f), ImVec2(rMax.x + 1.5f, rMax.y + 1.5f),
                    kColAccentGlow, keyRound + 1.5f, 0, 2.0f);
    }
    UI::Apple::DrawGlassSurface(dl, rMin, rMax, keyRound, bgCol,
                                disabled ? 0 : kColSpecularSubtle, borderCol, 0.0f);

    ImFont* keyFont = capturing ? UI::Theme::ResolveFont(UI::Theme::gFontBodyBold)
                                : UI::Theme::ResolveFont(UI::Theme::gFontMono);
    const float keyFs = ScaledFontPx(keyFont, capturing ? 14.5f : 13.5f);
    const ImVec2 txtSz = (keyFont ? keyFont : ImGui::GetFont())->CalcTextSizeA(keyFs, FLT_MAX, 0.0f, bindingLabel.c_str());
    const float padX = 10.0f * scale;
    const float curW = rMax.x - rMin.x;
    const float txtX = (txtSz.x + padX * 2.0f <= curW) ? (rMin.x + (curW - txtSz.x) * 0.5f) : (rMin.x + padX);
    const ImU32 txtCol = disabled ? kColTextDim : (capturing ? kColAccent : (hovered ? kColTextVibrant : kColText));
    dl->PushClipRect(ImVec2(rMin.x + 4.0f, rMin.y), ImVec2(rMax.x - 4.0f, rMax.y), true);
    dl->AddText(keyFont ? keyFont : ImGui::GetFont(), keyFs,
                ImVec2(txtX, rMin.y + (rMax.y - rMin.y - txtSz.y) * 0.5f), txtCol, bindingLabel.c_str());
    dl->PopClipRect();

    if (clicked) {
        g_keyBindingCaptureId = bindingId;
        g_keyBindingCaptureArmed = false;
    }
    if (txtSz.x + padX * 2.0f > width)
        ImGui::SetItemTooltip("%s", bindingLabel.c_str());

    if (!disabled && g_keyBindingCaptureId == bindingId) {
        if (!g_keyBindingCaptureArmed) {
            if (!MouseButtonDown())
                g_keyBindingCaptureArmed = true;
        } else if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
            UIKeyBindingCancelCapture();
        } else {
            for (int vk = 1; vk < 256; ++vk) {
                if (!allowSideButtons && (vk == VK_XBUTTON1 || vk == VK_XBUTTON2))
                    continue;
                if (!V2::HeroSettings::SupportedKey(vk) ||
                    !(GetAsyncKeyState(vk) & 0x8000))
                    continue;

                const int captured = storage == KeyBindingStorage::AimActivationIndex
                    ? OW::Labels::AimActivationKeyIndexFromVk(vk) : vk;
                if (*value != captured) {
                    *value = captured;
                    changed = true;
                    s_hasUnsavedChanges = true;
                }
                UIKeyBindingCancelCapture();
                break;
            }
        }
    }
    return changed;
}

void UI::UIKeyBindingCancelCapture() {
    g_keyBindingCaptureId = 0;
    g_keyBindingCaptureArmed = false;
}

static std::string SkeletonBoneMaskPreview(OW::SkeletonBoneMask rawMask) {
    const OW::SkeletonBoneMask mask = OW::NormalizeSkeletonBoneMask(rawMask);
    if (OW::IsAllSkeletonBonesSelected(mask))
        return L("All");

    std::string preview;
    int selectedCount = 0;
    for (const OW::SkeletonBoneGroupDefinition& group : OW::kSkeletonBoneGroups) {
        if (!OW::SkeletonBoneMaskIncludesGroup(mask, group.mask))
            continue;
        if (!preview.empty())
            preview += " + ";
        preview += L(group.label);
        ++selectedCount;
    }
    if (selectedCount == 1 && OW::Config::uiLanguage != OW::Config::kUiLanguageChineseSimplified)
        preview += " only";
    return preview.empty() ? L("Head only") : preview;
}

bool UISkeletonBoneMultiSelect(const char* label, OW::SkeletonBoneMask* rawMask) {
    if (!rawMask)
        return false;

    *rawMask = OW::NormalizeSkeletonBoneMask(*rawMask);
    const std::string preview = SkeletonBoneMaskPreview(*rawMask);
    bool changed = false;
    if (BeginControlCombo(label, preview.c_str())) {
        const bool allSelected = OW::IsAllSkeletonBonesSelected(*rawMask);
        if (ImGui::Selectable(L("All"), allSelected, ImGuiSelectableFlags_NoAutoClosePopups) &&
            !allSelected) {
            *rawMask = OW::kSkeletonBoneAllMask;
            changed = true;
        }
        if (allSelected)
            ImGui::SetItemDefaultFocus();

        ImGui::Separator();
        for (const OW::SkeletonBoneGroupDefinition& group : OW::kSkeletonBoneGroups) {
            const bool selected = OW::SkeletonBoneMaskIncludesGroup(*rawMask, group.mask);
            if (ImGui::Selectable(L(group.label), selected, ImGuiSelectableFlags_NoAutoClosePopups)) {
                const OW::SkeletonBoneMask next = OW::ToggleSkeletonBoneGroup(*rawMask, group.mask);
                if (next != *rawMask) {
                    *rawMask = next;
                    changed = true;
                }
            }
        }
        ImGui::EndCombo();
    }

    return changed;
}

int NextDynamicFovPresetId() {
    int nextId = 1;
    for (const OW::Config::DynamicFovPreset& preset : OW::Config::Read_dynamicFovPresets())
        nextId = (std::max)(nextId, preset.id + 1);
    return nextId;
}

std::string NormalizeUiPresetName(const char* text, const char* fallback, int index) {
    std::string value = text ? text : "";
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
        value.erase(value.begin());
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
        value.pop_back();
    if (value.empty()) {
        value = fallback ? fallback : "Preset";
        if (index >= 0) {
            value += " ";
            value += std::to_string(index + 1);
        }
    }
    if (value.size() > 63)
        value.resize(63);
    return value;
}

void CopyPresetNameToBuffer(const std::string& name, char (&buffer)[64]) {
    std::snprintf(buffer, sizeof(buffer), "%s", name.c_str());
}

static const char* DynamicFovPresetPreview(int presetId, const char* noneText) {
    const OW::Config::DynamicFovPreset* preset = OW::Config::FindDynamicFovPreset(presetId);
    return preset ? preset->name.c_str() : noneText;
}

bool UISelectDynamicFovPreset(const char* label, int* presetId, bool allowNone, const char* noneText) {
    if (!OW::Config::FindDynamicFovPreset(*presetId))
        *presetId = -1;

    bool changed = false;
    const char* resolvedNoneText = (noneText && *noneText) ? noneText : "Fixed FOV";
    const char* preview = DynamicFovPresetPreview(*presetId, allowNone ? L(resolvedNoneText) : L("Select Preset"));
    if (BeginControlCombo(label, preview)) {
        if (allowNone) {
            const bool noneSelected = *presetId < 0;
            if (ImGui::Selectable(L(resolvedNoneText), noneSelected)) {
                *presetId = -1;
                changed = true;
            }
            if (noneSelected)
                ImGui::SetItemDefaultFocus();
        }

        for (const OW::Config::DynamicFovPreset& preset : OW::Config::Read_dynamicFovPresets()) {
            const OW::Config::DynamicFovPreset normalized =
                OW::Config::ValidateDynamicFovPresetValue(preset);
            char labelText[160] = {};
            if (normalized.worldDiameterM > 0.0f) {
                std::snprintf(labelText,
                              sizeof(labelText),
                              "%s / %.2f m",
                              normalized.name.c_str(),
                              normalized.worldDiameterM);
            } else {
                const float nearFov = OW::Config::EvaluateDynamicFovPreset(normalized, 0.0f, OW::Config::kDefaultFovDeg);
                const float farFov = OW::Config::EvaluateDynamicFovPreset(
                    normalized,
                    normalized.points[static_cast<size_t>(normalized.pointCount - 1)].distanceM,
                    OW::Config::kDefaultFovDeg);
                std::snprintf(labelText,
                              sizeof(labelText),
                              "%s / %.0f->%.0f deg",
                              normalized.name.c_str(),
                              nearFov,
                              farFov);
            }
            const bool selected = *presetId == preset.id;
            if (ImGui::Selectable(labelText, selected)) {
                *presetId = preset.id;
                changed = true;
            }
            if (selected)
                ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

void UIDisabledSelect(const char* label, const char* previewText) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return;
    if (!previewText)
        previewText = T(UiText::NotOpened);

    const ImGuiID id = window->GetID(label);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    const float availableWidth = ImGui::GetContentRegionAvail().x;
    float width = ImGui::CalcItemWidth();
    if (width <= 0.0f || width > availableWidth)
        width = availableWidth;
    width = MaxFloat(1.0f, width);
    const float height = ControlHeight();
    ImRect bb(pos, ImVec2(pos.x + width, pos.y + height));

    ImGui::ItemSize(bb);
    if (!ImGui::ItemAdd(bb, id))
        return;

    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const ImU32 frameCol = UI::Apple::WithAlpha(kColControl, 0.52f);
    UI::Apple::DrawGlassSurface(window->DrawList, bb.Min, bb.Max, UI::Theme::kRadiusControl * scale,
                                frameCol, 0, UI::Apple::WithAlpha(kColHairline, 0.72f), 0.0f);

    const ImVec2 textSize = ImGui::CalcTextSize(previewText);
    const ImVec2 textPos(bb.Min.x + 10.0f * scale, bb.Min.y + (height - textSize.y) * 0.5f);
    ImGui::PushClipRect(bb.Min, bb.Max, true);
    window->DrawList->AddText(textPos, kColTextDim, previewText);
    ImGui::PopClipRect();

    ImGuiContext& g = *ImGui::GetCurrentContext();
    IMGUI_TEST_ENGINE_ITEM_INFO(id, label, g.LastItemData.StatusFlags);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", previewText);
}

static std::vector<int> AttackActionsForHero(uint64_t heroId) {
    std::vector<int> actions;

    auto addAction = [&](int action) {
        if (action < 0 || action >= OW::Labels::AttackActionCount())
            return;
        if (std::find(actions.begin(), actions.end(), action) == actions.end())
            actions.push_back(action);
    };

    if (heroId != 0) {
        for (const OW::WeaponSpec* spec = OW::WeaponSpecsBegin(); spec != OW::WeaponSpecsEnd(); ++spec) {
            if (spec->heroId == heroId)
                addAction(spec->action);
        }
    }

    if (actions.empty()) {
        const int actionCount = OW::Labels::AttackActionCount();
        for (int action = 0; action < actionCount; ++action)
            actions.push_back(action);
    }

    return actions;
}

bool UIAttackActionSelect(const char* label, int* action, uint64_t heroId, int scopeFilter) {
    std::vector<int> actionValues = AttackActionsForHero(heroId);
    if (scopeFilter >= 0) {
        std::erase_if(actionValues, [&](int value) {
            return static_cast<int>(OW::Config::DefaultAimScopeRequirementForHeroAction(heroId, value)) != scopeFilter;
        });
    }
    if (actionValues.empty()) {
        UIDisabledSelect(label, L("None"));
        return false;
    }

    bool changed = false;
    int currentIndex = 0;
    const auto current = std::find(actionValues.begin(), actionValues.end(), *action);
    if (current != actionValues.end()) {
        currentIndex = static_cast<int>(current - actionValues.begin());
    } else {
        *action = actionValues.front();
        changed = true;
    }

    if (scopeFilter >= 0 && actionValues.size() == 1) {
        UIDisabledSelect(label, L(OW::AttackActionNameForHero(heroId, *action)));
        return changed;
    }

    std::vector<const char*> actionLabels;
    actionLabels.reserve(actionValues.size());
    for (int value : actionValues)
        actionLabels.push_back(OW::AttackActionNameForHero(heroId, value));

    if (UISelect(label, &currentIndex, actionLabels.data(), static_cast<int>(actionLabels.size()))) {
        *action = actionValues[static_cast<size_t>(currentIndex)];
        changed = true;
    }

    return changed;
}

bool UIPredictionAlgorithmSelect(const char* label, int* algorithm) {
    const char* const labels[] = { L("Legacy Linear"), L("Ballistic Intercept") };
    int selection = OW::ClampPredictionAlgorithm(*algorithm);
    SettingRow(L("Prediction algorithm"));
    PushControlWidth();
    UISelect(label, &selection, labels, IM_ARRAYSIZE(labels));
    const bool changed = *algorithm != selection;
    *algorithm = selection;
    ImGui::SetItemTooltip("%s", L("Both algorithms use the same weapon and projectile data."));
    ImGui::PopItemWidth();
    return changed;
}

// =====================================================================
// UISegmented  --  Apple segmented pill control with spring-sliding active pill.
// =====================================================================
static int UISegmented(const char* items[], int itemCount, int active) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (itemCount <= 0) return active;

    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float width  = ImGui::GetContentRegionAvail().x;
    const float height = (itemCount <= 5) ? (25.0f * scale) : (21.0f * scale);
    const float pad = 2.0f * scale;
    const float round = UI::Theme::kRadiusNavPill * scale;
    const float segRound = UI::Theme::kRadiusControl * scale;

    const ImVec2 pos = window->DC.CursorPos;
    const ImVec2 end(pos.x + width, pos.y + height);
    auto* draw = window->DrawList;
    auto& springs = UI::Apple::Springs();

    ImDrawListSplitter splitter;
    splitter.Split(draw, 2);
    splitter.SetCurrentChannel(draw, 0);
    draw->AddRectFilled(pos, end, kColControl, round);
    draw->AddRect(pos, end, kColHairline, round, 0, UI::Apple::Context().BorderThickness(1.0f));

    const float innerW = (std::max)(1.0f, width - pad * 2.0f);
    const float segW = innerW / static_cast<float>(itemCount);
    int result = active;

    splitter.SetCurrentChannel(draw, 1);
    for (int i = 0; i < itemCount; i++) {
        const ImVec2 segMin(pos.x + pad + i * segW, pos.y + pad);
        const ImVec2 segMax(segMin.x + segW, end.y - pad);

        ImGui::SetCursorScreenPos(segMin);
        ImGui::PushID(i);
        ImGui::InvisibleButton("##seg", ImVec2(segW, segMax.y - segMin.y));
        const ImGuiID segId = ImGui::GetItemID();
        const bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked())
            result = i;
        ImGui::PopID();

        const ImU32 hoverBg = springs.StepColorU32(
            segId ^ 0x7791u,
            (hovered && i != active) ? UI::Apple::WithAlpha(kColControlHover, 0.72f) : 0, 0.12f);
        if (i != active && (hoverBg & IM_COL32_A_MASK) > 2) {
            splitter.SetCurrentChannel(draw, 0);
            draw->AddRectFilled(segMin, segMax, hoverBg, segRound);
            splitter.SetCurrentChannel(draw, 1);
        }

        const char* txt = items[i];
        ImFont* f = (i == active) ? UI::Theme::ResolveFont(UI::Theme::gFontBodyBold)
                                  : UI::Theme::ResolveFont(UI::Theme::gFontBody);
        const float fs = ScaledFontPx(f, 14.5f);
        const ImVec2 tsz = (f ? f : ImGui::GetFont())->CalcTextSizeA(fs, FLT_MAX, 0.0f, txt);
        const ImVec2 txtPos(segMin.x + (segW - tsz.x) * 0.5f,
                            segMin.y + (segMax.y - segMin.y - tsz.y) * 0.5f);
        const ImU32 txtCol = springs.StepColorU32(
            segId ^ 0x7792u,
            (i == active) ? kColTextOnAccent : (hovered ? kColTextVibrant : kColTextMuted), 0.13f);
        draw->AddText(f ? f : ImGui::GetFont(), fs, txtPos, txtCol, txt);
    }

    const int clampedActive = ImClamp(active, 0, itemCount - 1);
    const ImGuiID pillXId = window->GetID("##AppleSegPillX") ^ static_cast<ImGuiID>(itemCount * 2654435761u);
    const float animLocalX = springs.StepReducedMotionAware(
        pillXId, pad + clampedActive * segW,
        UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Spatial);
    splitter.SetCurrentChannel(draw, 0);
    UI::Apple::DrawGlassSurface(
        draw,
        ImVec2(pos.x + animLocalX, pos.y + pad),
        ImVec2(pos.x + animLocalX + segW, end.y - pad),
        segRound,
        kColAccent, IM_COL32(255, 255, 255, 72), IM_COL32(255, 255, 255, 42), 0.45f);
    splitter.Merge(draw);

    ImGui::SetCursorScreenPos(pos);
    ImGui::Dummy(ImVec2(width, height + 6.0f * scale));
    return result;
}

static std::string ActionSlotTabLabel(int slotIndex) {
    return std::to_string(ClampHeroPresetSlotIndex(slotIndex) + 1);
}

static std::string ActionSlotReadoutLabel(int slotIndex) {
    return std::string("Slot ") + ActionSlotTabLabel(slotIndex);
}

bool UIActionSlotSelector(ActionSlotKind kind, uint64_t heroId) {
    if (!heroId) return false;
    int& active=ActiveHeroPresetSlotRef(kind);
    const int count=ImClamp(GetHeroActionSlotCount(kind,heroId),1,OW::Config::kMaxHeroPresetSlots);
    active=ImClamp(active,0,count-1);
    std::vector<UI::Slots::Item> items;
    items.reserve(count);
    for(int i=0;i<count;++i) {
        OW::Config::HeroSlotPreset slot;
        if(kind==ActionSlotKind::Aim)OW::Config::TryGetHeroAimSlot(heroId,i,slot);
        else OW::Config::TryGetHeroTriggerSlot(heroId,i,slot);
        items.push_back({slot.stableId,slot.name,slot.enabled});
    }
    const auto command=UI::Slots::Render(items,active,OW::Config::kMaxHeroPresetSlots,
        OW::Config::uiLanguage==OW::Config::kUiLanguageChineseSimplified);
    switch(command.action) {
    case UI::Slots::Action::Select:active=command.index;return true;
    case UI::Slots::Action::Add: {
        const int added=AddHeroActionSlot(kind,heroId,GetHeroActionPresetOrDefault(kind,heroId,active));
        if(added<0)return false;
        active=added;return true;
    }
    case UI::Slots::Action::Remove:
        if(!DeleteHeroActionSlot(kind,heroId,active))return false;
        active=ImClamp(active,0,GetHeroActionSlotCount(kind,heroId)-1);return true;
    default:return false;
    }
}

// =====================================================================
// Paired cards share a bottom edge based on the content drawn this frame.
void UIGroupPair(const char* leftTitle, const std::function<void()>& left,
                 const char* rightTitle, const std::function<void()>& right) {
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f, 6.0f));
    if (ImGui::GetContentRegionAvail().x < 620.0f * ImGui::GetFontSize() / 15.0f) {
        UIGroupBox(leftTitle);
        left();
        CloseGroupBox();
        if (rightTitle) {
            UIGroupBox(rightTitle);
            right();
            CloseGroupBox();
        }
    } else {
        auto* draw = ImGui::GetWindowDrawList();
        ImDrawListSplitter rowLayers;
        rowLayers.Split(draw, 2);
        rowLayers.SetCurrentChannel(draw, 1);
        ImGui::Columns(2, nullptr, false);
        UIGroupBox(leftTitle);
        left();
        auto leftFrame = FinishGroupBox(false);
        GroupBoxFrame rightFrame{};
        if (rightTitle) {
            ImGui::NextColumn();
            UIGroupBox(rightTitle);
            right();
            rightFrame = FinishGroupBox(false);
            leftFrame.max.y = rightFrame.max.y = MaxFloat(leftFrame.max.y, rightFrame.max.y);
        }
        ImGui::Columns(1);

        rowLayers.SetCurrentChannel(draw, 0);
        DrawGroupBoxFrame(draw, leftFrame);
        if (rightTitle)
            DrawGroupBoxFrame(draw, rightFrame);
        rowLayers.Merge(draw);
    }
    ImGui::PopStyleVar();
}

// =====================================================================
// SettingRow  --  Renders a fixed-width label column + the next widget.
// =====================================================================
void SettingRow(const char* label, float labelWidthPx, float minControlWidthPx) {
    UI::Search::Anchor(label);
    label = L(label);
    const float available = ImGui::GetContentRegionAvail().x;
    labelWidthPx *= (std::max)(1.0f, ImGui::GetFontSize()/15.0f);
    if (minControlWidthPx <= 0.0f)
        minControlWidthPx = ImGui::GetFontSize() * 7.0f + kControlRightPadding;
    if (available < labelWidthPx + minControlWidthPx) {
        ImGui::TextWrapped("%s", label);
        return;
    }
    const ImVec2 cursor = ImGui::GetCursorPos();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 size = ImGui::CalcTextSize(label);
    const ImVec2 labelMin(pos.x, pos.y + (ControlHeight() - size.y) * 0.5f);
    const ImVec2 labelMax(pos.x + labelWidthPx - 8.0f, labelMin.y + size.y);
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), labelMin, labelMax, labelMax.x, label, nullptr, &size);
    if (size.x > labelMax.x - labelMin.x && ImGui::IsMouseHoveringRect(labelMin, labelMax))
        ImGui::SetTooltip("%s", label);
    ImGui::SetCursorPos(ImVec2(cursor.x + labelWidthPx, cursor.y));
    g_settingRowCursorY = ImGui::GetCursorScreenPos().y;
}

bool UIActionSlotEnabledCheckbox(ActionSlotKind kind,
                                        const HeroOption& hero,
                                        const char* checkboxId) {
    SettingRow("Slot Enabled");
    if (hero.heroId == 0) {
        PushControlWidth();
        UIDisabledSelect("##slotAlways", L("Always"));
        ImGui::PopItemWidth();
        return false;
    }

    const int slotIndex = ActiveHeroPresetSlotIndex(kind);
    bool slotEnabled = IsHeroActionSlotEnabled(kind, hero.heroId, slotIndex);
    if (!UICheckbox(checkboxId, &slotEnabled))
        return false;

    SetHeroActionSlotEnabled(kind, hero.heroId, slotIndex, slotEnabled);
    return true;
}

bool UIColorEdit(const char* label, ImVec4* value, float labelWidthPx) {
    SettingRow(label, labelWidthPx);
    const bool changed = UI::ColorPicker(label, *value);
    if (changed)
        s_hasUnsavedChanges = true;
    return changed;
}

// =====================================================================
// DrawDivider  --  Refined hairline separator (light & dark adaptive)
// =====================================================================
static void DrawDivider() {
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float width = ImGui::GetContentRegionAvail().x;
    ImGui::GetWindowDrawList()->AddLine(
        pos, ImVec2(pos.x + width, pos.y), kColRowDivider, 1.0f);
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
}

static void DrawTopTabIcon(ImDrawList* drawList, int tabIndex, const ImVec2& min, ImU32 color) {
    ImVec2 c(min.x + 9.0f, min.y + 9.0f);

    if (tabIndex == 0) {
        drawList->AddCircle(c, 6.0f, color, 24, 1.5f);
        drawList->AddCircle(c, 2.0f, color, 16, 1.5f);
        drawList->AddLine(ImVec2(c.x - 8.0f, c.y), ImVec2(c.x - 4.5f, c.y), color, 1.5f);
        drawList->AddLine(ImVec2(c.x + 4.5f, c.y), ImVec2(c.x + 8.0f, c.y), color, 1.5f);
        drawList->AddLine(ImVec2(c.x, c.y - 8.0f), ImVec2(c.x, c.y - 4.5f), color, 1.5f);
        drawList->AddLine(ImVec2(c.x, c.y + 4.5f), ImVec2(c.x, c.y + 8.0f), color, 1.5f);
    } else if (tabIndex == 1) {
        drawList->AddEllipse(c, ImVec2(8.0f, 4.8f), color, 0.0f, 24, 1.5f);
        drawList->AddCircle(c, 2.4f, color, 16, 1.5f);
    } else if (tabIndex == 2) {
        drawList->AddCircle(c, 7.0f, color, 24, 1.5f);
        drawList->AddCircleFilled(ImVec2(c.x - 2.5f, c.y - 2.2f), 1.1f, color, 8);
        drawList->AddCircleFilled(ImVec2(c.x + 2.0f, c.y - 2.5f), 1.1f, color, 8);
        drawList->AddCircleFilled(ImVec2(c.x - 0.5f, c.y + 2.4f), 1.1f, color, 8);
        drawList->AddCircle(ImVec2(c.x + 4.2f, c.y + 3.4f), 2.1f, color, 10, 1.5f);
    } else {
        drawList->AddCircle(c, 3.3f, color, 16, 1.5f);
        for (int i = 0; i < 8; ++i) {
            float a = (3.14159265f * 2.0f * i) / 8.0f;
            ImVec2 inner(c.x + std::cos(a) * 5.1f, c.y + std::sin(a) * 5.1f);
            ImVec2 outer(c.x + std::cos(a) * 8.0f, c.y + std::sin(a) * 8.0f);
            drawList->AddLine(inner, outer, color, 1.5f);
        }
    }
}

static int CurrentPageKey() {
    switch (UI::state.activeTab) {
        case UI::TAB_ALERT: return kMeasuredPageCount - 1;
        case UI::TAB_AIMING:
            return ImClamp(UI::state.aimingSubTab, 0, kAimingSubTabCount - 1);
        case UI::TAB_VISUALS:
            return kVisualsPageKey;
        case UI::TAB_THEME:
            return ImClamp(UI::state.themeSubTab, 0, kThemeSubTabCount - 1) == 1 ? kThemePageKeyBase + 1 : kVisualsPageKey;
        case UI::TAB_MISC:
            return kMiscPageKeyBase + ImClamp(UI::state.miscSubTab, 0, kMiscSubTabCount - 1);
        default:
            return 0;
    }
}

static float CurrentSubBarHeight() {
    if (UI::state.activeTab == UI::TAB_AIMING)
        return 32.0f;
    if (UI::state.activeTab == UI::TAB_VISUALS)
        return 42.0f;
    if (UI::state.activeTab == UI::TAB_THEME)
        return 32.0f;
    if (UI::state.activeTab == UI::TAB_MISC)
        return 32.0f;
    return 0.0f;
}

static float CurrentBodyTopPad() {
    if (UI::state.activeTab == UI::TAB_AIMING)
        return 8.0f;
    if (UI::state.activeTab == UI::TAB_VISUALS)
        return 10.0f;
    if (UI::state.activeTab == UI::TAB_MISC)
        return 8.0f;
    return 10.0f;
}

static float CurrentShellFrameHeight() {
    return kShellBorder * 2.0f + kHeaderHeight + CurrentSubBarHeight() + CurrentBodyTopPad();
}

static float FallbackShellHeight() {
    if (UI::state.activeTab == UI::TAB_AIMING)
        return 548.0f;
    if (UI::state.activeTab == UI::TAB_VISUALS)
        return 476.0f;
    if (UI::state.activeTab == UI::TAB_THEME)
        return 548.0f;
    if (UI::state.activeTab == UI::TAB_MISC)
        return 548.0f;
    return 140.0f;
}

static float CurrentShellHeight() {
    return 680.0f;
}

static void UpdateDesiredMenuClientSize(float measuredBodyHeight) {
    s_measuredBodyHeightByPage[CurrentPageKey()] = MaxFloat(0.0f, measuredBodyHeight);
    s_desiredMenuClientSize.width = kShellWidth;
    s_desiredMenuClientSize.height = CurrentShellHeight();
}

void UI::InitializeResources(ID3D11Device* device) {
    if (s_logoTexture || !device)
        return;

    CreateTextureFromIconResource(device, IDI_UNLEASHED, kLogoTextureSize, &s_logoTexture);
}

void UI::ShutdownAsyncOutputRuntimeWorker() {
    UI::EditorCommands::ShutdownAsyncOutputRuntimeWorkerImpl();
}

void UI::ShutdownResources() {
    ShutdownAsyncOutputRuntimeWorker();
    StopFirePatternRecorder();
    AutoSave(true);
    Preferences::Save();
    if (s_logoTexture) {
        s_logoTexture->Release();
        s_logoTexture = nullptr;
    }
}

UI::MenuClientSize UI::DesiredMenuClientSize() {
    return {0, 0};
}

// =====================================================================
// UI::InitStyle  --  Refined dark overlay styling.
// =====================================================================
void UI::InitStyle() { state.initialized = UI::Theme::Initialize(); }

// =====================================================================
// UI::AimbotPage
// =====================================================================
void DrawRuntimeReadinessDetailsBody() {
        const Diagnostics::StatusSnapshot runtimeStatus = Diagnostics::Snapshot();
        const bool connected = OW::ProcessConnection::IsConnected();
        const KeyState::KeyStateVkSample keySample = KeyState::SampleVk(VK_LBUTTON);
        const bool keysReady = keySample.valid && keySample.available;
        const bool cameraFresh = OW::HasFreshViewMatrices();
        const V2::Output::OutputRuntimeAppliedState device = V2::Output::RuntimeController().Applied();
        const bool deviceReady = OW::Config::outputEnabled &&
            V2::Output::RuntimeController().IsOutputGateOpen() &&
            device.descriptor.backend != V2::Output::OutputRuntimeBackend::None;
        const bool mockDevice = deviceReady &&
            device.descriptor.backend == V2::Output::OutputRuntimeBackend::Mock;
        const bool chinese = OW::Config::uiLanguage == OW::Config::kUiLanguageChineseSimplified;
        char readiness[512]{};
        std::snprintf(readiness, sizeof(readiness), chinese
            ? "DMA %s   游戏 %s   按键 %s   相机 %s   外设 %s"
            : "DMA %s   Game %s   Keys %s   Camera %s   Device %s",
            runtimeStatus.dmaReady ? (chinese ? "就绪" : "ready") : (chinese ? "未就绪" : "unavailable"),
            connected ? (chinese ? "已连接" : "connected") : (chinese ? "未连接" : "disconnected"),
            keysReady ? (chinese ? "可用" : "ready") : (chinese ? "不可用" : "unavailable"),
            cameraFresh ? (chinese ? "新鲜" : "fresh") : (chinese ? "过期" : "stale"),
            mockDevice ? (chinese ? "模拟" : "mock") : deviceReady ? (chinese ? "就绪" : "ready") :
                OW::Config::outputEnabled ? (chinese ? "未就绪" : "unavailable") : (chinese ? "未启用" : "disabled"));
        const char* nextStep = nullptr;
        if (!runtimeStatus.dmaReady)
            nextStep = chinese ? "下一步：检查 DMA 连接及设备设置，稍候自动重试或在设置→通用点击重建设备连接。" : "Next: check DMA and device settings, wait for automatic retry or use Settings > General > Rebuild DMA connection.";
        else if (!connected)
            nextStep = chinese ? "下一步：打开游戏，或在设置→通用点击重连。" : "Next: start the game, or use Settings > General > Reconnect.";
        else if (!keysReady)
            nextStep = chinese ? "下一步：在设置→诊断查看主机按键采样错误。" : "Next: check host key sampling under Settings > Diagnostics.";
        else if (!cameraFresh)
            nextStep = chinese ? "下一步：进入游戏场景；若仍未更新，在设置→通用重连。" : "Next: enter a game scene; reconnect if the camera remains stale.";
        else if (!deviceReady)
            nextStep = chinese ? "下一步：在设置→KMBox 设置外设并检查连接。" : "Next: configure and check the device under Settings > KMBox.";
        else if (mockDevice)
            nextStep = chinese ? "当前外设为模拟设备，未使用真实外设。" : "The active device is a mock; no physical device is in use.";
        else if (OW::Config::OutputSuppressedByMenu())
            nextStep = chinese ? "外设就绪；菜单打开时已暂停输出。" : "Device ready; output is paused while this menu is open.";
        else
            nextStep = chinese ? "采样及外设就绪；完整状态可在设置→诊断查看。" : "Samples and device ready. See Settings > Diagnostics for details.";
    ImGui::TextWrapped("%s", readiness);
    SettingTooltip(nextStep);
}

void DrawRuntimeReadinessDetails() {
    UIGroupPair("Connection status", []() {
        DrawRuntimeReadinessDetailsBody();
    });
}

static void DrawHeroStrip(int selectedIndex, bool includeCurrent,
                          const std::function<void(int)>& selectHero) {
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float cardW = 50.0f * scale;
    const float cardH = 56.0f * scale;
    const float cardGap = 7.0f * scale;
    const float stripH = cardH + 18.0f * scale;
    const float browseSize = (std::max)(ControlHeight() + 6.0f * scale, 34.0f * scale);
    const float stripWidth = (std::max)(1.0f, ImGui::GetContentRegionAvail().x - browseSize - 8.0f * scale);
    auto& springs = UI::Apple::Springs();

    // Per-strip momentum & rubber-band scroll physics (§4, §6, §9)
    struct HeroStripPhysics {
        float targetScrollX = 0.0f;
        float velocityX = 0.0f;
        float rubberX = 0.0f;
        bool initialized = false;
    };
    static std::unordered_map<ImGuiID, HeroStripPhysics> s_stripPhysics;

    const ImGuiID stripKey = ImGui::GetID("##AppleHeroStripPhys");
    auto& phys = s_stripPhysics[stripKey];

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.0f * scale, 6.0f * scale));
    ImGui::BeginChild("HeroStrip", ImVec2(stripWidth, stripH), ImGuiChildFlags_AlwaysUseWindowPadding,
        ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    {
        auto* stripState = ImGui::GetStateStorage();
        const ImGuiID lastSelectionId = ImGui::GetID("##lastHero");
        const int lastSelection = stripState->GetInt(lastSelectionId, -1);
        const ImGuiID wheelOwner = ImGui::GetID("##heroWheel");

        const int firstHero = includeCurrent ? 0 : 1;
        const int heroCount = (std::max)(0, IM_ARRAYSIZE(kHeroOptions) - firstHero);
        const ImVec2 stripWinSize = ImGui::GetWindowSize();
        const float estContentW = heroCount > 0
            ? (static_cast<float>(heroCount) * cardW + static_cast<float>(heroCount - 1) * cardGap + 8.0f * scale)
            : 0.0f;
        const float estScrollMaxX = (std::max)(0.0f, estContentW - stripWinSize.x);
        const float scrollMaxX = (std::max)((std::max)(0.0f, ImGui::GetScrollMaxX()), estScrollMaxX);
        const float currentScrollX = ImGui::GetScrollX();
        if (!phys.initialized) {
            phys.targetScrollX = currentScrollX;
            phys.initialized = true;
        }
        // Sync if user dragged the scrollbar directly (snap spring too so it never fights the thumb drag)
        if (std::fabs(currentScrollX - std::clamp(phys.targetScrollX, 0.0f, scrollMaxX)) > 2.0f &&
            std::fabs(phys.velocityX) < 1.0f && ImGui::IsMouseDown(0)) {
            phys.targetScrollX = currentScrollX;
            springs.Snap(stripKey ^ 0x4503u, currentScrollX);
        }

        const float dt = UI::Apple::ResolveFrameDt(-1.0f);
        bool wheeled = false;
        if (ImGui::IsWindowHovered()) {
            // Reserve both wheel axes for this strip so the settings page stays still.
            ImGui::SetKeyOwner(ImGuiKey_MouseWheelY, wheelOwner);
            ImGui::SetKeyOwner(ImGuiKey_MouseWheelX, wheelOwner);
            const auto& io = ImGui::GetIO();
            if (!io.KeyCtrl && (io.MouseWheel != 0.0f || io.MouseWheelH != 0.0f)) {
                const float impulse = -(io.MouseWheel + io.MouseWheelH) * 145.0f * scale;
                phys.targetScrollX += impulse;
                phys.velocityX = impulse * 4.5f;
                wheeled = true;
            }
        }

        // Rubber-band overshoot past [0, scrollMaxX] & spring bounce back (§9)
        if (phys.targetScrollX < 0.0f) {
            phys.rubberX = UI::Apple::Rubberband(-phys.targetScrollX, 42.0f * scale, 0.55f);
            springs.Snap(stripKey ^ 0x4502u, phys.rubberX);
            if (!wheeled) {
                phys.targetScrollX = springs.StepReducedMotionAware(
                    stripKey ^ 0x4501u, 0.0f, UI::Apple::kSpringMomentum, dt, UI::Apple::MotionChannel::Spatial);
            } else {
                springs.Snap(stripKey ^ 0x4501u, phys.targetScrollX);
            }
        } else if (phys.targetScrollX > scrollMaxX) {
            phys.rubberX = -UI::Apple::Rubberband(phys.targetScrollX - scrollMaxX, 42.0f * scale, 0.55f);
            springs.Snap(stripKey ^ 0x4502u, phys.rubberX);
            if (!wheeled) {
                phys.targetScrollX = springs.StepReducedMotionAware(
                    stripKey ^ 0x4501u, scrollMaxX, UI::Apple::kSpringMomentum, dt, UI::Apple::MotionChannel::Spatial);
            } else {
                springs.Snap(stripKey ^ 0x4501u, phys.targetScrollX);
            }
        } else {
            phys.rubberX = springs.StepReducedMotionAware(
                stripKey ^ 0x4502u, 0.0f, UI::Apple::kSpringSnappy, dt, UI::Apple::MotionChannel::Spatial);
            springs.Snap(stripKey ^ 0x4501u, phys.targetScrollX);
        }

        if (UI::Apple::Context().reducedMotion) {
            phys.targetScrollX = std::clamp(phys.targetScrollX, 0.0f, scrollMaxX);
            phys.rubberX = 0.0f;
            ImGui::SetScrollX(phys.targetScrollX);
        } else {
            const float clampedTarget = std::clamp(phys.targetScrollX, 0.0f, scrollMaxX);
            const float nextScroll = springs.Step(stripKey ^ 0x4503u, clampedTarget, UI::Apple::kSpringSnappy, dt);
            ImGui::SetScrollX(nextScroll);
        }
        phys.velocityX *= std::exp(-8.0f * dt);

        auto* draw = ImGui::GetWindowDrawList();
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        const float curScroll = ImGui::GetScrollX();

        // 2-channel splitter so the spring-animated active selection frame + glow smoothly glides behind/around cards
        ImDrawListSplitter stripSplit;
        stripSplit.Split(draw, 2);
        stripSplit.SetCurrentChannel(draw, 1);

        bool foundSelected = false;
        float selectedLocalX = 0.0f;
        float selectedPosY = winPos.y + 6.0f * scale;

        for (int i = firstHero; i < IM_ARRAYSIZE(kHeroOptions); ++i) {
            if (i != firstHero) ImGui::SameLine(0.0f, cardGap);
            const auto& hero = kHeroOptions[i];
            ImGui::PushID(i);
            const bool selected = (selectedIndex == i);
            const ImVec2 basePos = ImGui::GetCursorScreenPos();
            if (ImGui::InvisibleButton("##hero", ImVec2(cardW, cardH)))
                selectHero(i);
            const ImGuiID tileId = ImGui::GetItemID();
            const bool hovered = ImGui::IsItemHovered();
            const bool active = ImGui::IsItemActive();

            if (selected) {
                foundSelected = true;
                selectedLocalX = (basePos.x - winPos.x) + curScroll;
                selectedPosY = basePos.y;
                if (lastSelection != i) {
                    const float desiredCenter = selectedLocalX - (winSize.x - cardW) * 0.5f;
                    phys.targetScrollX = std::clamp(desiredCenter, 0.0f, scrollMaxX);
                    if (lastSelection < 0 || UI::Apple::Context().reducedMotion) {
                        springs.Snap(stripKey ^ 0x4503u, phys.targetScrollX);
                        ImGui::SetScrollX(phys.targetScrollX);
                    }
                }
            }

            const float cardScale = springs.StepReducedMotionAware(
                tileId ^ 0x4E10u,
                active ? 0.96f : (hovered ? 1.035f : 1.0f),
                UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);

            ImVec2 rMin(basePos.x + phys.rubberX, basePos.y);
            ImVec2 rMax(rMin.x + cardW, rMin.y + cardH);
            const ImVec2 center((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f);
            UI::Apple::ScaleRectFromAnchor(rMin, rMax, center, cardScale);

            const float round = UI::Theme::kRadiusNavPill * scale;
            const ImU32 bgCol = springs.StepColorU32(
                tileId ^ 0x4E11u,
                selected ? kColNavSelected : (hovered ? kColCardBgHover : kColCardBg),
                0.12f);
            const ImU32 borderCol = springs.StepColorU32(
                tileId ^ 0x4E12u,
                selected ? UI::Apple::WithAlpha(kColAccent, 0.72f)
                         : (hovered ? kColHairlineStrong : kColHairline),
                0.12f);

            UI::Apple::DrawGlassSurface(
                draw, rMin, rMax, round, bgCol,
                (hovered || selected) ? kColSpecularSubtle : 0,
                borderCol, hovered ? 0.55f : 0.0f);

            const float inset = 3.5f * scale * cardScale;
            const float avSize = (rMax.x - rMin.x) - inset * 2.0f;
            const ImVec2 avMin(rMin.x + inset, rMin.y + inset);
            const ImVec2 avMax(avMin.x + avSize, avMin.y + avSize);
            if (auto* avatar = HeroAvatarForOption(hero)) {
                draw->AddImageRounded(reinterpret_cast<ImTextureID>(avatar), avMin, avMax,
                                      ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, UI::Theme::kRadiusControl * scale);
            } else {
                draw->AddRectFilled(avMin, avMax, kColControl, UI::Theme::kRadiusControl * scale);
                const char* txt = hero.heroId ? "?" : L("All");
                ImFont* f = UI::Theme::ResolveFont(UI::Theme::gFontBodyBold);
                const float fs = ScaledFontPx(f, 14.0f);
                const ImVec2 tsz = (f ? f : ImGui::GetFont())->CalcTextSizeA(fs, FLT_MAX, 0.0f, txt);
                draw->AddText(f ? f : ImGui::GetFont(), fs,
                              ImVec2(avMin.x + (avSize - tsz.x) * 0.5f, avMin.y + (avSize - tsz.y) * 0.5f),
                              selected ? kColTextVibrant : kColText, txt);
            }

            if (selected) {
                const float dotW = 12.0f * scale;
                const float dotH = 2.4f * scale;
                draw->AddRectFilled(
                    ImVec2(center.x - dotW * 0.5f, rMax.y - dotH - 2.0f * scale),
                    ImVec2(center.x + dotW * 0.5f, rMax.y - 2.0f * scale),
                    kColAccent, dotH * 0.5f);
            }

            ImGui::SetItemTooltip("%s\n%s", HeroScopeName(hero), L("Scroll the mouse wheel to browse heroes."));
            ImGui::PopID();
        }

        // Restrained spring-gliding active selection ring on channel 0
        if (foundSelected) {
            const float animLocalX = springs.StepReducedMotionAware(
                stripKey ^ 0x4E20u, selectedLocalX,
                UI::Apple::kSpringSnappy, dt, UI::Apple::MotionChannel::Spatial);
            const float frameX = winPos.x + animLocalX - curScroll + phys.rubberX;
            const ImVec2 fMin(frameX - 1.5f * scale, selectedPosY - 1.5f * scale);
            const ImVec2 fMax(frameX + cardW + 1.5f * scale, selectedPosY + cardH + 1.5f * scale);
            stripSplit.SetCurrentChannel(draw, 0);
            draw->AddRect(fMin, fMax, kColAccent, (UI::Theme::kRadiusNavPill + 1.5f) * scale, 0, 1.6f);
        }

        stripSplit.Merge(draw);

        // Smooth left & right horizontal scroll-edge fade masks into Tier-1 canvas (§12)
        if (scrollMaxX > 1.0f) {
            const float fadeW = 28.0f * scale;
            const ImU32 solid = UI::Apple::SetAlpha(kColCanvasBg, 245);
            const ImU32 clear = UI::Apple::SetAlpha(kColCanvasBg, 0);
            const float leftFactor = std::clamp(curScroll / 16.0f, 0.0f, 1.0f);
            if (leftFactor > 0.01f) {
                const ImU32 lCol = UI::Apple::WithAlpha(solid, leftFactor);
                draw->AddRectFilledMultiColor(
                    winPos, ImVec2(winPos.x + fadeW, winPos.y + winSize.y - 8.0f * scale),
                    lCol, clear, clear, lCol);
            }
            const float rightFactor = std::clamp((scrollMaxX - curScroll) / 16.0f, 0.0f, 1.0f);
            if (rightFactor > 0.01f) {
                const ImU32 rCol = UI::Apple::WithAlpha(solid, rightFactor);
                draw->AddRectFilledMultiColor(
                    ImVec2(winPos.x + winSize.x - fadeW, winPos.y),
                    ImVec2(winPos.x + winSize.x, winPos.y + winSize.y - 8.0f * scale),
                    clear, rCol, rCol, clear);
            }
        }

        if (winSize.x > 1.0f)
            stripState->SetInt(lastSelectionId, selectedIndex);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();

    ImGui::SameLine(0.0f, 10.0f * scale);
    const ImVec2 browsePos = ImGui::GetCursorScreenPos();
    const ImVec2 alignedPos(browsePos.x, browsePos.y + (cardH - browseSize) * 0.5f + 6.0f * scale);
    ImGui::SetCursorScreenPos(alignedPos);
    if (ImGui::InvisibleButton("##browseHeroes", ImVec2(browseSize, browseSize)))
        ImGui::OpenPopup("TypePickerPopup");
    const ImGuiID browseId = ImGui::GetItemID();
    const bool bHovered = ImGui::IsItemHovered();
    const bool bActive = ImGui::IsItemActive();

    const float bScale = springs.StepReducedMotionAware(
        browseId ^ 0x4B10u, bActive ? 0.94f : (bHovered ? 1.04f : 1.0f),
        UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);
    const ImU32 bFill = springs.StepColorU32(
        browseId ^ 0x4B11u, bActive ? kColControlHot : (bHovered ? kColCardBgHover : kColCardBg), 0.13f);
    const ImU32 bBorder = springs.StepColorU32(
        browseId ^ 0x4B12u, bHovered ? kColHairlineStrong : kColHairline, 0.13f);
    const ImU32 bGlyph = springs.StepColorU32(
        browseId ^ 0x4B13u, bHovered ? kColAccent : kColTextMuted, 0.13f);

    ImVec2 bMin = alignedPos;
    ImVec2 bMax(alignedPos.x + browseSize, alignedPos.y + browseSize);
    UI::Apple::ScaleRectFromAnchor(bMin, bMax, ImVec2((bMin.x + bMax.x) * 0.5f, (bMin.y + bMax.y) * 0.5f), bScale);
    auto* draw = ImGui::GetWindowDrawList();
    UI::Apple::DrawGlassSurface(draw, bMin, bMax, UI::Theme::kRadiusNavPill * scale, bFill, kColSpecularSubtle, bBorder, bHovered ? 0.45f : 0.0f);

    const float gSpan = 15.0f * scale * bScale;
    const float gCell = 6.0f * scale * bScale;
    const float gStep = gSpan - gCell;
    const float gx0 = (bMin.x + bMax.x - gSpan) * 0.5f;
    const float gy0 = (bMin.y + bMax.y - gSpan) * 0.5f;
    for (int y = 0; y < 2; ++y) {
        for (int x = 0; x < 2; ++x) {
            const ImVec2 p(gx0 + x * gStep, gy0 + y * gStep);
            draw->AddRect(p, ImVec2(p.x + gCell, p.y + gCell), bGlyph, 1.8f * scale, 0, 1.35f * scale);
        }
    }
    ImGuiContext& g = *ImGui::GetCurrentContext();
    IMGUI_TEST_ENGINE_ITEM_INFO(browseId, "Browse all heroes", g.LastItemData.StatusFlags);
    ImGui::SetItemTooltip("%s", L("Browse all heroes"));
    TypePickerPanel(selectedIndex, includeCurrent, selectHero);
}

const HeroOption& DrawPredictionHeroPicker() {
    static int selectedIndex = 0;
    if (selectedIndex == 0)
        selectedIndex = (std::max)(1, ClampHeroSelectionIndex(UI::state.selectedTypeIndex));
    ImGui::PushID("PredictionHeroPicker");
    DrawHeroStrip(selectedIndex, false, [](int index) { selectedIndex = index; });
    ImGui::PopID();
    return kHeroOptions[selectedIndex];
}

struct HeroContextToolbarLayout {
    std::string heroName;
    std::string followLabel;
    ID3D11ShaderResourceView* avatar = nullptr;
    float pillWidth = 0;
    bool detected = false;
};

static HeroContextToolbarLayout MeasureHeroContextToolbar(float height) {
    HeroContextToolbarLayout layout;
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const uint64_t heroId = DetectedLocalHeroId();
    const std::string detectedName = HeroDisplayNameForId(heroId);
    layout.heroName = L(detectedName.c_str());
    const HeroOption* hero = FindHeroOptionById(heroId);
    layout.avatar = hero ? HeroAvatarForOption(*hero) : nullptr;
    layout.detected = heroId != 0;
    const bool zh = OW::Config::uiLanguage == OW::Config::kUiLanguageChineseSimplified;
    layout.followLabel = zh ? "跟随" : "Follow";

    const float padL = 7.0f * scale;
    const float padR = 9.0f * scale;
    const float avatarBox = height - 9.0f * scale;
    const float switchW = 30.0f * scale;
    ImFont* nameFont = UI::Theme::ResolveFont(UI::Theme::gFontBodyBold);
    const float namePx = ScaledFontPx(nameFont, 14.5f);
    const float nameW = nameFont
        ? nameFont->CalcTextSizeA(namePx, FLT_MAX, 0.0f, layout.heroName.c_str()).x
        : ImGui::CalcTextSize(layout.heroName.c_str()).x;
    const float followW = ImGui::CalcTextSize(layout.followLabel.c_str()).x;
    layout.pillWidth = padL + avatarBox + 8.0f * scale + nameW + 10.0f * scale + 1.0f +
                       10.0f * scale + followW + 8.0f * scale + switchW + padR;
    return layout;
}

static void DrawHeroContextToolbar(float height, bool /*stacked*/) {
    const auto layout = MeasureHeroContextToolbar(height);
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const bool following = UI::state.followDetectedHero;
    const bool zh = OW::Config::uiLanguage == OW::Config::kUiLanguageChineseSimplified;

    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 size(layout.pillWidth, height);
    const bool pressed = ImGui::InvisibleButton("###FollowCurrentHero", size);
    const ImGuiID pillId = ImGui::GetItemID();
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    if (pressed) {
        UI::state.followDetectedHero = !following;
        if (UI::state.followDetectedHero) {
            s_lastSyncedDetectedHeroId = 0;
            SyncSelectedTypeWithDetectedHero();
        }
    }
    const bool followingNow = UI::state.followDetectedHero;
    ImGui::SetItemTooltip("%s: %s\n%s",
        L("Current"), layout.heroName.c_str(),
        zh ? "点击切换是否自动跟随当前对局英雄" : "Click to toggle auto-following the active in-game hero");

    auto& springs = UI::Apple::Springs();
    const float pressScale = springs.StepReducedMotionAware(
        pillId ^ 0x4C01u, active ? 0.975f : 1.0f,
        UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);

    const bool isLight = UI::Apple::Context().isLightTheme;
    const ImU32 targetBg = followingNow
        ? UI::Apple::LerpColorU32(kColCardBg, kColNavSelected, hovered ? 0.85f : 0.45f)
        : (hovered ? kColControlHover : kColCardBg);
    const ImU32 targetBorder = followingNow
        ? UI::Apple::LerpColorU32(kColHairline, kColAccent, hovered ? 0.58f : 0.38f)
        : (hovered ? kColHairlineStrong : kColHairline);
    const ImU32 bgCol = springs.StepColorU32(pillId ^ 0x4C02u, targetBg, 0.13f);
    const ImU32 borderCol = springs.StepColorU32(pillId ^ 0x4C03u, targetBorder, 0.13f);

    ImVec2 rMin = pos;
    ImVec2 rMax(pos.x + size.x, pos.y + size.y);
    UI::Apple::ScaleRectFromAnchor(rMin, rMax, ImVec2((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f), pressScale);

    auto* draw = ImGui::GetWindowDrawList();
    const float rounding = UI::Theme::kRadiusNavPill * scale;
    UI::Apple::DrawGlassSurface(draw, rMin, rMax, rounding, bgCol, kColSpecularSubtle, borderCol, hovered ? 0.35f : 0.0f);

    const float curH = rMax.y - rMin.y;
    const float midY = (rMin.y + rMax.y) * 0.5f;
    float x = rMin.x + 7.0f * scale;
    const float avatarBox = (std::max)(16.0f, curH - 9.0f * scale);
    const ImVec2 avMin(x, midY - avatarBox * 0.5f);
    const ImVec2 avMax(avMin.x + avatarBox, avMin.y + avatarBox);
    if (layout.avatar) {
        draw->AddImageRounded(reinterpret_cast<ImTextureID>(layout.avatar), avMin, avMax,
            ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, UI::Theme::kRadiusControl * scale);
        draw->AddRect(avMin, avMax, kColHairlineStrong, UI::Theme::kRadiusControl * scale, 0, 1.0f);
    } else {
        draw->AddRectFilled(avMin, avMax, kColControl, UI::Theme::kRadiusControl * scale);
        draw->AddRect(avMin, avMax, kColHairline, UI::Theme::kRadiusControl * scale);
        const char* badge = layout.detected ? "•" : "?";
        const ImVec2 bsz = ImGui::CalcTextSize(badge);
        draw->AddText(ImVec2(avMin.x + (avatarBox - bsz.x) * 0.5f, avMin.y + (avatarBox - bsz.y) * 0.5f),
                      kColTextDim, badge);
    }
    x += avatarBox + 8.0f * scale;

    ImFont* nameFont = UI::Theme::ResolveFont(UI::Theme::gFontBodyBold);
    const float namePx = ScaledFontPx(nameFont, 14.5f);
    const ImVec2 nameSize = nameFont
        ? nameFont->CalcTextSizeA(namePx, FLT_MAX, 0.0f, layout.heroName.c_str())
        : ImGui::CalcTextSize(layout.heroName.c_str());
    draw->AddText(nameFont ? nameFont : ImGui::GetFont(), namePx,
                  ImVec2(x, midY - nameSize.y * 0.5f),
                  layout.detected ? kColTextVibrant : kColTextDim, layout.heroName.c_str());
    x += nameSize.x + 10.0f * scale;

    draw->AddLine(ImVec2(x, rMin.y + 7.0f * scale), ImVec2(x, rMax.y - 7.0f * scale), kColRowDivider, 1.0f);
    x += 11.0f * scale;

    const ImVec2 flSize = ImGui::CalcTextSize(layout.followLabel.c_str());
    draw->AddText(ImVec2(x, midY - flSize.y * 0.5f),
                  followingNow ? kColText : kColTextDim, layout.followLabel.c_str());
    x += flSize.x + 8.0f * scale;

    // Compact NeverLose 30x18 (kRadiusToggle = 9px) Apple spring toggle
    const float switchW = 30.0f * scale;
    const float switchH = 18.0f * scale;
    const ImVec2 swMin(x, midY - switchH * 0.5f);
    const ImVec2 swMax(swMin.x + switchW, swMin.y + switchH);

    const float swT = springs.StepReducedMotionAware(
        pillId ^ 0x4C04u, followingNow ? 1.0f : 0.0f,
        UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Spatial);
    const float swSquish = springs.StepReducedMotionAware(
        pillId ^ 0x4C05u, active ? 1.0f : 0.0f,
        UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);
    const ImU32 offTrack = isLight
        ? UI::Apple::LerpColorU32(kColControl, kColHairlineStrong, 0.35f)
        : kColControlHover;
    const ImU32 trackCol = springs.StepColorU32(pillId ^ 0x4C06u, followingNow ? kColAccent : offTrack, 0.13f);
    const float swR = UI::Theme::kRadiusToggle * scale;
    draw->AddRectFilled(swMin, swMax, trackCol, swR);
    draw->AddRect(swMin, swMax, followingNow ? UI::Apple::WithAlpha(kColAccentHot, 0.42f) : kColHairline, swR);

    const float swInset = 2.0f * scale;
    const float thumbH = switchH - swInset * 2.0f;
    const float thumbW = thumbH + 3.0f * scale * swSquish;
    const float travel = (std::max)(0.0f, (switchW - swInset * 2.0f) - thumbW);
    const float thumbX = swMin.x + swInset + travel * swT;
    draw->AddRectFilled(
        ImVec2(thumbX, swMin.y + swInset + 1.0f * scale),
        ImVec2(thumbX + thumbW, swMax.y - swInset + 1.2f * scale),
        IM_COL32(0, 0, 0, isLight ? 40 : 78), thumbH * 0.5f);
    draw->AddRectFilled(
        ImVec2(thumbX, swMin.y + swInset),
        ImVec2(thumbX + thumbW, swMax.y - swInset),
        IM_COL32_WHITE, thumbH * 0.5f);
}

struct VisibilityStatusSummary {
    const char* shortLabel = "";
    std::string detail;
    ImU32 dotColor = IM_COL32(108, 214, 150, 255);
    bool captureActive = false;
};

static VisibilityStatusSummary BuildVisibilityStatusSummary(bool zh) {
    VisibilityStatusSummary out{};
    const int mode = UI::Preferences::ActiveVisibilityMode();
    if (mode == static_cast<int>(UI::Preferences::VisibilityMode::Lite)) {
        out.shortLabel = zh ? "实体" : "Lite";
        out.detail = zh ? "仅实体 Vis · 零额外开销" : "Entity Vis only · zero overhead";
        out.dotColor = kColSuccess;
        return out;
    }
    if (mode == static_cast<int>(UI::Preferences::VisibilityMode::Vision)) {
        out.shortLabel = zh ? "轮廓" : "Vision";
        V2::Vision::Settings capSettings;
        const auto capFrame = V2::Vision::GetService().Snapshot(capSettings);
        const auto capStatus = V2::Vision::GetService().Status();
        out.captureActive = capStatus.state == V2::Vision::ServiceState::Running ||
                            capStatus.state == V2::Vision::ServiceState::Starting;
        if (!capSettings.enabled || capStatus.state == V2::Vision::ServiceState::Stopped) {
            out.detail = zh ? "采集已停止 · 未收到画面" : "Capture stopped · no frames";
            out.dotColor = kColWarning;
        } else if (capStatus.state == V2::Vision::ServiceState::Faulted) {
            out.detail = zh ? "采集失败 · 请检查设备" : "Capture faulted · check device";
            out.dotColor = kColDanger;
        } else if (capStatus.state == V2::Vision::ServiceState::Starting || !capFrame) {
            out.detail = zh ? "采集连接中 · 等待画面" : "Capture starting · waiting";
            out.dotColor = kColWarning;
        } else {
            char buf[96]{};
            std::snprintf(buf, sizeof(buf), zh ? "采集中 %.0f fps · Aim & Trigger" : "Capture %.0f fps · Aim & Trigger", capStatus.fps);
            out.detail = buf;
            out.dotColor = kColSuccess;
        }
        return out;
    }
    if (mode == static_cast<int>(UI::Preferences::VisibilityMode::HybridEmbree)) {
        out.shortLabel = zh ? "混合射线" : "Hybrid";
        const bool embreeLoaded = OW::RayRuntime::HasLoadedEmbreeMap();
        const bool serviceBound = OW::RayRuntime::HasAttachedService();
        const uint64_t sceneEpoch = OW::RayRuntime::SceneEpoch();
        if (embreeLoaded && serviceBound && sceneEpoch != 0) {
            out.detail = zh ? "Embree 静态 + UniCore 动态就绪" : "Embree static + UniCore dynamic ready";
            out.dotColor = kColSuccess;
        } else if (embreeLoaded) {
            out.detail = zh ? "Embree 静态就绪 · 动态待绑定" : "Embree static ready · dynamic pending";
            out.dotColor = kColSuccess;
        } else if (serviceBound && sceneEpoch != 0) {
            out.detail = zh ? "等待地图 .tri · UniCore 回退中" : "Waiting map .tri · UniCore fallback";
            out.dotColor = kColWarning;
        } else {
            out.detail = zh ? "等待进局加载 Embree / UniCore" : "Waiting for Embree map / UniCore";
            out.dotColor = kColWarning;
        }
        return out;
    }
    out.shortLabel = zh ? "射线" : "Ray";
    const bool serviceBound = OW::RayRuntime::HasAttachedService();
    const uint64_t sceneEpoch = OW::RayRuntime::SceneEpoch();
    if (!serviceBound) {
        out.detail = zh ? "UniCore 服务未附着" : "UniCore service not attached";
        out.dotColor = kColDanger;
    } else if (sceneEpoch == 0) {
        out.detail = zh ? "等待进局建立射线场景" : "Waiting for match ray scene";
        out.dotColor = kColWarning;
    } else {
        out.detail = zh ? "6 引擎就绪 · 场景已绑定" : "6-engine ready · scene bound";
        out.dotColor = kColSuccess;
    }
    return out;
}

static void DrawNeverloseAccountPopup(
    const UI::Workspace::Model& model,
    const std::function<void(int)>& navigateToPage,
    ImVec2 popupPos,
    ImVec2 popupSize,
    float scale,
    bool zh)
{
    auto* draw = ImGui::GetWindowDrawList();
    auto& springs = UI::Apple::Springs();
    const float availW = ImGui::GetContentRegionAvail().x;
    const float rowH = (std::max)(31.0f * scale, ImGui::GetFontSize() + 14.0f * scale);
    const auto& username = V2::Launcher::username;
    const char* name = username.empty() ? "—" : username.c_str();
    const ImU32 connColor = model.connected ? kColSuccess : kColDanger;

    ImFont* boldFont = UI::Theme::ResolveFont(UI::Theme::gFontBodyBold);
    ImFont* capFont = UI::Theme::ResolveFont(UI::Theme::gFontCaption);
    const float boldPx = ScaledFontPx(boldFont, 14.5f);
    const float capPx = ScaledFontPx(capFont, 12.0f);

    // ---- Identity Header: crisp avatar ring + bold username + Copy pill + semantic status ----
    {
        const ImVec2 hp = ImGui::GetCursorScreenPos();
        const float av = 40.0f * scale;
        const ImVec2 avCenter(hp.x + 2.0f * scale + av * 0.5f, hp.y + av * 0.5f + 2.0f * scale);
        draw->AddCircleFilled(avCenter, av * 0.5f, kColControl, 28);
        draw->AddCircle(avCenter, av * 0.5f, kColHairlineStrong, 28, 1.0f);
        draw->AddCircleFilled(ImVec2(avCenter.x, avCenter.y - 4.6f * scale), 5.1f * scale, kColTextDim, 20);
        draw->PathLineTo(ImVec2(avCenter.x - 9.2f * scale, avCenter.y + 8.7f * scale));
        draw->PathBezierCubicCurveTo(ImVec2(avCenter.x - 8.4f * scale, avCenter.y + 0.5f * scale),
            ImVec2(avCenter.x + 8.4f * scale, avCenter.y + 0.5f * scale),
            ImVec2(avCenter.x + 9.2f * scale, avCenter.y + 8.7f * scale));
        draw->PathBezierCubicCurveTo(ImVec2(avCenter.x + 4.6f * scale, avCenter.y + 11.4f * scale),
            ImVec2(avCenter.x - 4.6f * scale, avCenter.y + 11.4f * scale),
            ImVec2(avCenter.x - 9.2f * scale, avCenter.y + 8.7f * scale));
        draw->PathFillConvex(kColTextDim);

        const float textX = hp.x + av + 12.0f * scale;
        const char* copyTxt = zh ? "复制" : "Copy";
        const ImVec2 copyTxtSz = (capFont ? capFont : ImGui::GetFont())->CalcTextSizeA(capPx, FLT_MAX, 0.0f, copyTxt);
        const float copyW = copyTxtSz.x + 14.0f * scale;
        const float copyH = capPx + 8.0f * scale;
        const float nameMaxX = hp.x + availW - copyW - 6.0f * scale;

        if (nameMaxX > textX) {
            draw->PushClipRect(ImVec2(textX, hp.y), ImVec2(nameMaxX, hp.y + 52.0f * scale), true);
            draw->AddText(boldFont ? boldFont : ImGui::GetFont(), boldPx, ImVec2(textX, hp.y), kColTextVibrant, name);
            draw->PopClipRect();
        }

        // Tactile pill Copy button
        const ImVec2 copyPos(hp.x + availW - copyW, hp.y - 1.0f * scale);
        ImGui::SetCursorScreenPos(copyPos);
        ImGui::BeginDisabled(username.empty());
        if (ImGui::InvisibleButton("##copyUserId", ImVec2(copyW, copyH))) {
            ImGui::SetClipboardText(username.c_str());
            SetPersistenceStatus(true, zh ? "已复制用户 ID" : "Copied user ID");
        }
        const ImGuiID copyId = ImGui::GetItemID();
        const bool cHov = !username.empty() && ImGui::IsItemHovered();
        const bool cAct = !username.empty() && ImGui::IsItemActive();
        ImGui::EndDisabled();

        const float cScale = springs.StepReducedMotionAware(
            copyId ^ 0xC001u, cAct ? 0.94f : 1.0f,
            UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);
        const ImU32 cBg = springs.StepColorU32(
            copyId ^ 0xC002u,
            cAct ? kColControlHot : (cHov ? kColControlHover : UI::Apple::WithAlpha(kColControl, 0.72f)), 0.12f);
        ImVec2 cMin = copyPos;
        ImVec2 cMax(copyPos.x + copyW, copyPos.y + copyH);
        UI::Apple::ScaleRectFromAnchor(cMin, cMax, ImVec2((cMin.x + cMax.x) * 0.5f, (cMin.y + cMax.y) * 0.5f), cScale);
        UI::Apple::DrawGlassSurface(draw, cMin, cMax, UI::Theme::kRadiusControl * scale, cBg, kColSpecularSubtle,
                                    cHov ? kColHairlineStrong : kColHairline, 0.0f);
        draw->AddText(capFont ? capFont : ImGui::GetFont(), capPx,
                      ImVec2(cMin.x + (cMax.x - cMin.x - copyTxtSz.x) * 0.5f,
                             cMin.y + (cMax.y - cMin.y - copyTxtSz.y) * 0.5f),
                      username.empty() ? kColTextDim : (cHov ? kColTextVibrant : kColTextMuted), copyTxt);

        const float subY1 = hp.y + boldPx + 2.0f * scale;
        draw->AddText(capFont ? capFont : ImGui::GetFont(), capPx, ImVec2(textX, subY1), kColTextDim, "Till: Lifetime");

        std::string connLine;
        if (model.connected && !model.region.empty()) {
            connLine = model.region;
            if (!model.buildVersion.empty())
                connLine += " · " + model.buildVersion;
            if (model.pid > 0)
                connLine += " · PID " + std::to_string(model.pid);
        } else if (model.connected) {
            connLine = zh ? "已连接" : "Connected";
            if (model.pid > 0)
                connLine += " · PID " + std::to_string(model.pid);
        } else {
            connLine = zh ? "未连接" : "Disconnected";
        }
        const float subY2 = subY1 + capPx + 2.5f * scale;
        draw->AddCircleFilled(ImVec2(textX + 3.2f * scale, subY2 + capPx * 0.52f), 3.0f * scale, connColor, 16);
        draw->PushClipRect(ImVec2(textX + 9.0f * scale, subY2 - 2.0f), ImVec2(hp.x + availW, subY2 + capPx + 4.0f), true);
        draw->AddText(capFont ? capFont : ImGui::GetFont(), capPx, ImVec2(textX + 9.5f * scale, subY2), connColor, connLine.c_str());
        draw->PopClipRect();

        ImGui::SetCursorScreenPos(ImVec2(hp.x, (std::max)(hp.y + av + 7.0f * scale, subY2 + capPx + 7.0f * scale)));
        if (model.connected) {
            ImGui::SetCursorScreenPos(ImVec2(hp.x, hp.y));
            ImGui::Dummy(ImVec2(availW - copyW - 4.0f * scale, (std::max)(av + 5.0f * scale, subY2 + capPx - hp.y + 5.0f * scale)));
            ImGui::SetItemTooltip("%s", connLine.c_str());
        } else {
            ImGui::Dummy(ImVec2(0, 0));
        }
    }

    ImGui::Spacing();
    draw->AddLine(ImVec2(ImGui::GetCursorScreenPos().x, ImGui::GetCursorScreenPos().y),
                  ImVec2(ImGui::GetCursorScreenPos().x + availW, ImGui::GetCursorScreenPos().y), kColRowDivider, 1.0f);
    ImGui::Dummy(ImVec2(0.0f, 5.0f * scale));

    auto placeSubPopup = [&](float rowScreenY, float subWidth, float estHeight) {
        const auto* vp = ImGui::GetMainViewport();
        const float margin = 8.0f * scale;
        const float vpLeft = vp->WorkPos.x + margin;
        const float vpRight = vp->WorkPos.x + vp->WorkSize.x - margin;
        const float vpTop = vp->WorkPos.y + margin;
        const float vpBottom = vp->WorkPos.y + vp->WorkSize.y - margin;
        const float maxAvailH = (std::max)(80.0f * scale, vpBottom - vpTop);
        float sx = popupPos.x + popupSize.x + margin;
        if (sx + subWidth > vpRight)
            sx = (std::max)(vpLeft, popupPos.x - subWidth - margin);
        const bool alignBottom = (rowScreenY + estHeight + 16.0f * scale > vpBottom);
        const ImVec2 pos = alignBottom
            ? ImVec2(sx, vpBottom)
            : ImVec2(sx, (std::max)(vpTop, rowScreenY));
        const ImVec2 pivot = alignBottom ? ImVec2(0.0f, 1.0f) : ImVec2(0.0f, 0.0f);
        ImGui::SetNextWindowPos(pos, ImGuiCond_Always, pivot);
        ImGui::SetNextWindowSizeConstraints(ImVec2(subWidth, 0.0f), ImVec2(subWidth, maxAvailH));
        ImGui::SetNextWindowSize(ImVec2(subWidth, 0.0f), ImGuiCond_Always);
    };

    auto drawMenuRow = [&](const char* id, const char* label, const char* valueText,
                           bool hasDot, ImU32 dotCol, bool hasChevron, bool activeSub,
                           bool danger, const std::function<void(ImDrawList*, ImVec2, ImU32)>& drawGlyph,
                           float* outRowY = nullptr,
                           const std::function<void(ImDrawList*, float rightEdge, float centerY)>& drawExtraRight = {}) -> bool {
        const ImVec2 rp = ImGui::GetCursorScreenPos();
        if (outRowY) *outRowY = rp.y;
        const bool clicked = ImGui::InvisibleButton(id, ImVec2(availW, rowH));
        const ImGuiID rowId = ImGui::GetItemID();
        const bool hovered = ImGui::IsItemHovered();
        const bool active = ImGui::IsItemActive();

        const float pressScale = springs.StepReducedMotionAware(
            rowId ^ 0xA001u, active ? 0.985f : 1.0f,
            UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);
        const ImU32 targetBg = (hovered || activeSub)
            ? (danger ? kColDangerSoft : kColControlHover)
            : 0;
        const ImU32 bgCol = springs.StepColorU32(rowId ^ 0xA002u, targetBg, 0.12f);

        ImVec2 rMin = rp;
        ImVec2 rMax(rp.x + availW, rp.y + rowH);
        UI::Apple::ScaleRectFromAnchor(rMin, rMax, ImVec2((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f), pressScale);

        if ((bgCol & IM_COL32_A_MASK) > 2) {
            draw->AddRectFilled(rMin, rMax, bgCol, UI::Theme::kRadiusPopupRow * scale);
        }

        const ImU32 fgCol = springs.StepColorU32(
            rowId ^ 0xA003u,
            danger ? (hovered ? kColDanger : UI::Apple::LerpColorU32(kColDanger, kColTextMuted, 0.35f))
                   : ((hovered || activeSub) ? kColTextVibrant : kColText),
            0.12f);
        const ImU32 iconCol = springs.StepColorU32(
            rowId ^ 0xA004u,
            danger ? kColDanger
                   : ((hovered || activeSub) ? kColAccent : kColTextDim),
            0.12f);

        const float cy = (rMin.y + rMax.y) * 0.5f;
        if (drawGlyph) drawGlyph(draw, ImVec2(rMin.x + 13.0f * scale, cy), iconCol);
        const float textX = rMin.x + 30.0f * scale;
        float rightCursor = rMax.x - 9.0f * scale;
        if (hasChevron) {
            const float cx = rightCursor - 3.0f * scale;
            const ImU32 chCol = (hovered || activeSub) ? kColTextVibrant : kColTextDim;
            draw->AddLine(ImVec2(cx - 2.2f * scale, cy - 3.5f * scale), ImVec2(cx + 1.2f * scale, cy), chCol, 1.35f * scale);
            draw->AddLine(ImVec2(cx + 1.2f * scale, cy), ImVec2(cx - 2.2f * scale, cy + 3.5f * scale), chCol, 1.35f * scale);
            rightCursor = cx - 8.0f * scale;
        }
        if (drawExtraRight) {
            drawExtraRight(draw, rightCursor, cy);
            rightCursor -= 18.0f * scale;
        }
        if (valueText && *valueText) {
            const float maxValW = (std::max)(40.0f * scale, availW * 0.42f);
            const ImVec2 vsz = (capFont ? capFont : ImGui::GetFont())->CalcTextSizeA(capPx, FLT_MAX, 0.0f, valueText);
            const float vw = (std::min)(vsz.x, maxValW);
            const float vx = rightCursor - vw;
            draw->PushClipRect(ImVec2(vx, rMin.y), ImVec2(rightCursor, rMax.y), true);
            draw->AddText(capFont ? capFont : ImGui::GetFont(), capPx, ImVec2(vx, cy - capPx * 0.5f), kColTextDim, valueText);
            draw->PopClipRect();
            rightCursor = vx - 5.0f * scale;
            if (hasDot) {
                draw->AddCircleFilled(ImVec2(rightCursor - 2.5f * scale, cy), 3.0f * scale, dotCol, 16);
                rightCursor -= 9.0f * scale;
            }
        }
        draw->PushClipRect(ImVec2(textX, rMin.y), ImVec2((std::max)(textX, rightCursor - 4.0f * scale), rMax.y), true);
        draw->AddText(ImVec2(textX, cy - ImGui::GetFontSize() * 0.5f), fgCol, label);
        draw->PopClipRect();
        return clicked;
    };

    auto beginGlassSubPopup = [&](const char* popName, ImGuiID animKey, float& outAlpha) -> bool {
        const bool isOpen = ImGui::IsPopupOpen(popName, ImGuiPopupFlags_None);
        if (!isOpen) {
            springs.Snap(animKey ^ 0x1u, 0.95f);
            springs.Snap(animKey ^ 0x2u, 0.0f);
        }
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * scale, 10.0f * scale));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, UI::Theme::kRadiusPopup * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
        const bool opened = ImGui::BeginPopup(popName, ImGuiWindowFlags_NoMove);
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(3);
        if (!opened)
            return false;
        const float matS = springs.StepReducedMotionAware(
            animKey ^ 0x1u, 1.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Scale);
        outAlpha = springs.StepReducedMotionAware(
            animKey ^ 0x2u, 1.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Opacity);
        const ImVec2 pPos = ImGui::GetWindowPos();
        const ImVec2 pSz = ImGui::GetWindowSize();
        ImVec2 gMin = pPos;
        ImVec2 gMax(pPos.x + pSz.x, pPos.y + pSz.y);
        UI::Apple::ScaleRectFromAnchor(gMin, gMax, ImVec2(pPos.x, pPos.y + pSz.y * 0.5f), matS);
        auto* subDraw = ImGui::GetWindowDrawList();
        subDraw->PushClipRectFullScreen();
        UI::Apple::DrawGlassSurface(
            subDraw, gMin, gMax, UI::Theme::kRadiusPopup * scale,
            UI::Apple::WithAlpha(kColPopoverBg, outAlpha),
            UI::Apple::WithAlpha(kColSpecularTop, outAlpha),
            UI::Apple::WithAlpha(kColHairlineStrong, outAlpha),
            2.4f * outAlpha);
        subDraw->PopClipRect();
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, outAlpha);
        return true;
    };

    // 1. Visibility mode (Lite / Vision / Ray / Hybrid)
    {
        const auto vis = BuildVisibilityStatusSummary(zh);
        float rowY = 0.0f;
        const bool subOpen = ImGui::IsPopupOpen("##SubVisMode", ImGuiPopupFlags_None);
        if (drawMenuRow("##rowVisMode", zh ? "可见性模式" : "Visibility", vis.shortLabel,
                        true, vis.dotColor, true, subOpen, false,
                        [scale](ImDrawList* d, ImVec2 c, ImU32 col) {
                            d->AddCircle(c, 5.2f * scale, col, 20, 1.35f);
                            d->AddCircleFilled(c, 2.0f * scale, col, 12);
                        }, &rowY)) {
            ImGui::OpenPopup("##SubVisMode");
        }
        const float subW = 176.0f * scale;
        const bool isVision = UI::Preferences::ActiveVisibilityMode() == static_cast<int>(UI::Preferences::VisibilityMode::Vision);
        placeSubPopup(rowY, subW, (isVision ? 242.0f : 182.0f) * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.5f, 0.5f));
        float subAlpha = 1.0f;
        if (beginGlassSubPopup("##SubVisMode", ImHashStr("##AppleSubVis"), subAlpha)) {
            const int curMode = UI::Preferences::ActiveVisibilityMode();
            const char* labels[] = {
                zh ? "实体" : "Lite",
                zh ? "轮廓" : "Vision",
                zh ? "射线" : "Ray",
                zh ? "混合射线" : "Hybrid"
            };
            for (int m = 0; m < 4; ++m) {
                ImGui::PushID(m);
                const bool sel = (curMode == m);
                if (sel) {
                    ImGui::PushStyleColor(ImGuiCol_Header, kColAccent);
                    ImGui::PushStyleColor(ImGuiCol_Text, kColTextOnAccent);
                }
                if (ImGui::Selectable(labels[m], sel, ImGuiSelectableFlags_DontClosePopups, ImVec2(0, 28.0f * scale))) {
                    UI::Preferences::SetActiveVisibilityMode(m);
                    SetPersistenceStatus(UI::Preferences::Save(), T(UiText::SavedAllChanges));
                }
                if (sel) ImGui::PopStyleColor(2);
                ImGui::PopID();
            }
            ImGui::Spacing();
            const auto latest = BuildVisibilityStatusSummary(zh);
            const float pillH = 26.0f * scale;
            const float pillW = ImGui::GetContentRegionAvail().x;
            const ImVec2 pillMin = ImGui::GetCursorScreenPos();
            const ImVec2 pillMax(pillMin.x + pillW, pillMin.y + pillH);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            UI::Apple::DrawGlassSurface(dl, pillMin, pillMax, UI::Theme::kRadiusControl * scale,
                                        UI::Apple::WithAlpha(kColControl, 0.65f * subAlpha),
                                        0, UI::Apple::WithAlpha(kColHairline, subAlpha), 0.0f);
            const float dotR = 3.0f * scale;
            const float gap = 6.0f * scale;
            const ImVec2 txtSize = (capFont ? capFont : ImGui::GetFont())->CalcTextSizeA(capPx, pillW - 20.0f * scale, 0.0f, latest.detail.c_str());
            const float totalW = (std::min)(pillW - 12.0f * scale, dotR * 2.0f + gap + txtSize.x);
            const float startX = pillMin.x + (pillW - totalW) * 0.5f;
            const float midY = (pillMin.y + pillMax.y) * 0.5f;
            dl->AddCircleFilled(ImVec2(startX + dotR, midY), dotR, UI::Apple::WithAlpha(latest.dotColor, subAlpha), 16);
            dl->PushClipRect(ImVec2(pillMin.x + 6.0f * scale, pillMin.y), ImVec2(pillMax.x - 6.0f * scale, pillMax.y), true);
            dl->AddText(capFont ? capFont : ImGui::GetFont(), capPx,
                        ImVec2(startX + dotR * 2.0f + gap, midY - capPx * 0.5f),
                        UI::Apple::WithAlpha(kColTextMuted, subAlpha), latest.detail.c_str());
            dl->PopClipRect();
            ImGui::Dummy(ImVec2(pillW, pillH));
            if (ImGui::IsItemHovered() && txtSize.x > pillW - 22.0f * scale)
                ImGui::SetTooltip("%s", latest.detail.c_str());
            if (UI::Preferences::ActiveVisibilityMode() == static_cast<int>(UI::Preferences::VisibilityMode::Vision)) {
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                if (!latest.captureActive) {
                    if (ImGui::Selectable(zh ? "启动采集卡" : "Start capture", false, ImGuiSelectableFlags_DontClosePopups, ImVec2(0, 26.0f * scale))) {
                        auto cfg = V2::Vision::GetService().GetSettings();
                        cfg.enabled = true;
                        V2::Vision::GetService().Configure(cfg);
                        if (!V2::Vision::GetService().Start())
                            SetPersistenceStatus(false, "");
                        else
                            SetPersistenceStatus(true, zh ? "采集卡已启动" : "Capture started");
                    }
                    if (ImGui::Selectable(zh ? "采集设置..." : "Capture settings...", false, 0, ImVec2(0, 26.0f * scale))) {
                        if (navigateToPage) navigateToPage(14);
                        ImGui::CloseCurrentPopup();
                    }
                } else if (ImGui::Selectable(zh ? "停止采集卡" : "Stop capture", false, ImGuiSelectableFlags_DontClosePopups, ImVec2(0, 26.0f * scale))) {
                    V2::Vision::GetService().Stop();
                    auto cfg = V2::Vision::GetService().GetSettings();
                    cfg.enabled = false;
                    V2::Vision::GetService().Configure(cfg);
                    UI::Vision::ReleasePreviewResources();
                    SetPersistenceStatus(true, zh ? "已停止采集卡" : "Capture stopped");
                }
            }
            ImGui::PopStyleVar();
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar();
    }

    // 2. Active Config Profile
    {
        float rowY = 0.0f;
        const bool subOpen = ImGui::IsPopupOpen("##SubProfile", ImGuiPopupFlags_None);
        if (drawMenuRow("##rowProfile", zh ? "配置文件" : "Profile", OW::Config::configFileName.c_str(),
                        false, 0, true, subOpen, false,
                        [scale](ImDrawList* d, ImVec2 c, ImU32 col) {
                            for (int i = -1; i <= 1; ++i)
                                d->AddLine(ImVec2(c.x - 5.0f * scale, c.y + i * 3.5f * scale),
                                           ImVec2(c.x + 5.0f * scale, c.y + i * 3.5f * scale), col, 1.35f);
                        }, &rowY)) {
            ImGui::OpenPopup("##SubProfile");
        }
        const std::vector<std::string> profiles = EnumerateConfigProfiles();
        float maxNameW = 110.0f * scale;
        for (const std::string& p : profiles)
            maxNameW = (std::max)(maxNameW, ImGui::CalcTextSize(p.c_str()).x + 38.0f * scale);
        const float subW = (std::clamp)(maxNameW, 140.0f * scale, 228.0f * scale);
        const float estH = (std::clamp)(static_cast<float>(profiles.size()) * 31.0f * scale + 20.0f * scale,
                                        48.0f * scale, 244.0f * scale);
        placeSubPopup(rowY, subW, estH);
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.5f, 0.5f));
        float subAlpha = 1.0f;
        if (beginGlassSubPopup("##SubProfile", ImHashStr("##AppleSubProf"), subAlpha)) {
            static char profileBuf[kConfigProfileNameBufferSize] = "";
            for (const std::string& p : profiles) {
                const bool sel = (p == OW::Config::configFileName);
                if (sel) {
                    ImGui::PushStyleColor(ImGuiCol_Header, kColAccent);
                    ImGui::PushStyleColor(ImGuiCol_Text, kColTextOnAccent);
                }
                if (ImGui::Selectable(p.c_str(), sel, 0, ImVec2(0, 28.0f * scale))) {
                    if (SelectConfigProfile(p.c_str(), profileBuf))
                        SetPersistenceStatus(PersistLastConfigProfile(), T(UiText::SavedAllChanges));
                    else
                        SetPersistenceStatus(false, "");
                }
                if (sel) ImGui::PopStyleColor(2);
            }
            ImGui::PopStyleVar();
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar();
    }

    // 3. Overlay Mode (Dual-PC / Single-PC)
    {
        float rowY = 0.0f;
        const bool subOpen = ImGui::IsPopupOpen("##SubOverlayMode", ImGuiPopupFlags_None);
        const char* modeShort = OW::Config::overlayTransparentBackground
            ? (zh ? "单机" : "Single")
            : (zh ? "双机" : "Dual");
        if (drawMenuRow("##rowOverlayMode", zh ? "运行模式" : "Mode", modeShort,
                        false, 0, true, subOpen, false,
                        [scale](ImDrawList* d, ImVec2 c, ImU32 col) {
                            d->AddRect(ImVec2(c.x - 5.5f * scale, c.y - 4.2f * scale),
                                       ImVec2(c.x + 5.5f * scale, c.y + 4.2f * scale), col, 1.8f, 0, 1.35f);
                        }, &rowY)) {
            ImGui::OpenPopup("##SubOverlayMode");
        }
        const float subW = 112.0f * scale;
        placeSubPopup(rowY, subW, 84.0f * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.5f, 0.5f));
        float subAlpha = 1.0f;
        if (beginGlassSubPopup("##SubOverlayMode", ImHashStr("##AppleSubMode"), subAlpha)) {
            const char* modes[] = {
                zh ? "双机模式" : "Dual-PC",
                zh ? "单机模式" : "Single-PC"
            };
            const int cur = OW::Config::overlayTransparentBackground ? 1 : 0;
            for (int m = 0; m < 2; ++m) {
                const bool sel = (cur == m);
                if (sel) {
                    ImGui::PushStyleColor(ImGuiCol_Header, kColAccent);
                    ImGui::PushStyleColor(ImGuiCol_Text, kColTextOnAccent);
                }
                if (ImGui::Selectable(modes[m], sel, 0, ImVec2(0, 27.0f * scale))) {
                    const bool transparentBg = (m == 1);
                    if (!g_Overlay.SetCanvasTransparentBackground(transparentBg))
                        OW::Config::overlayTransparentBackground = g_Overlay.IsCanvasTransparentBackground();
                    else
                        OW::Config::overlayTransparentBackground = transparentBg;
                }
                if (sel) ImGui::PopStyleColor(2);
            }
            ImGui::PopStyleVar();
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar();
    }

    ImGui::Spacing();
    draw->AddLine(ImVec2(ImGui::GetCursorScreenPos().x, ImGui::GetCursorScreenPos().y),
                  ImVec2(ImGui::GetCursorScreenPos().x + availW, ImGui::GetCursorScreenPos().y), kColRowDivider, 1.0f);
    ImGui::Dummy(ImVec2(0.0f, 5.0f * scale));

    // Bottom quiet action rows
    const bool recoveryBusy = OW::ProcessConnection::IsRecoveryBusy();
    ImGui::BeginDisabled(recoveryBusy);
    if (drawMenuRow("##actRefresh", zh ? "刷新缓存" : "Refresh caches", nullptr, false, 0, false, false, false,
                    [scale](ImDrawList* d, ImVec2 c, ImU32 col) {
                        d->PathArcTo(c, 4.8f * scale, 0.4f, 5.4f, 16);
                        d->PathStroke(col, 0, 1.35f);
                    })) {
        StopFirePatternRecorder();
        OW::ProcessConnection::RequestCacheRefresh();
        ImGui::CloseCurrentPopup();
    }
    if (drawMenuRow("##actReconnect", zh ? "重连进程" : "Reconnect", nullptr, false, 0, false, false, false,
                    [scale](ImDrawList* d, ImVec2 c, ImU32 col) {
                        const ImVec2 pts[] = {
                            {c.x + 1.0f * scale, c.y - 5.5f * scale},
                            {c.x - 3.5f * scale, c.y + 0.5f * scale},
                            {c.x + 0.2f * scale, c.y + 0.5f * scale},
                            {c.x - 1.2f * scale, c.y + 5.5f * scale},
                            {c.x + 3.5f * scale, c.y - 0.8f * scale},
                            {c.x - 0.2f * scale, c.y - 0.8f * scale},
                        };
                        d->AddPolyline(pts, 6, col, ImDrawFlags_Closed, 1.25f);
                    })) {
        OW::ProcessConnection::RequestReconnect();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();

    if (drawMenuRow("##actMinimize", zh ? "最小化画布" : "Minimize overlay", nullptr, false, 0, false, false, false,
                    [scale](ImDrawList* d, ImVec2 c, ImU32 col) {
                        d->AddLine(ImVec2(c.x - 4.8f * scale, c.y + 2.0f * scale),
                                   ImVec2(c.x + 4.8f * scale, c.y + 2.0f * scale), col, 1.5f);
                    })) {
        g_Overlay.MinimizeToTaskbar();
        ImGui::CloseCurrentPopup();
    }
    if (drawMenuRow("##actExit", zh ? "退出 UNLEASHED" : "Exit UNLEASHED", nullptr, false, 0, false, false, true,
                    [scale](ImDrawList* d, ImVec2 c, ImU32 col) {
                        d->PathArcTo(c, 4.8f * scale, -IM_PI * 0.25f, IM_PI * 1.25f, 16);
                        d->PathStroke(col, 0, 1.35f);
                        d->AddLine(ImVec2(c.x, c.y - 5.8f * scale), ImVec2(c.x, c.y - 0.8f * scale), col, 1.45f);
                    })) {
        g_Overlay.RequestExit();
        ImGui::CloseCurrentPopup();
    }
}

static void DrawEditingContext() {
    if (UI::state.activeTab == UI::TAB_PREDICTION)
        return;
    const bool heroPage = UI::state.activeTab == UI::TAB_AIMING || UI::state.activeTab == UI::TAB_ALERT || UI::state.activeTab == UI::TAB_KEYS ||
        (UI::state.activeTab == UI::TAB_THEME && UI::state.themeSubTab == 1);
    if (!heroPage) {
        return;
    }
    CurrentHeroOption();
    DrawHeroStrip(UI::state.selectedTypeIndex, true, [](int index) {
        UI::state.followDetectedHero = false;
        SelectTypeIndex(index);
    });
    const HeroOption& hero = CurrentHeroOption();
    const bool ringPage = UI::state.activeTab == UI::TAB_THEME;
    const bool slotPage = UI::state.activeTab == UI::TAB_AIMING && UI::state.aimingSubTab < 2;
    const bool ghostPage = UI::state.activeTab == UI::TAB_AIMING && UI::state.aimingSubTab == 2;
    const char* source = L("Hero-specific settings");
    const char* description = L("Current settings edits the live configuration. Select a hero to edit its own schemes.");
    if (ringPage) {
        source = L("Shared settings");
        description = L("Shared ring styles; hero selects the preview schemes.");
    } else if (hero.heroId == 0) {
        source = L("Current runtime settings");
    } else if (ghostPage) {
        const bool present = OW::Config::HasHeroGhostPreset(hero.heroId);
        source = present ? L("Hero-specific scheme") : L("Current runtime settings");
        if (!present)
            description = L("Uses current settings until an independent scheme is saved.");
    } else if (slotPage) {
        OW::Config::HeroSlotPreset slot{};
        const bool present = UI::state.aimingSubTab == 0
            ? OW::Config::TryGetHeroAimSlot(hero.heroId, UI::state.aimHeroSegActive, slot)
            : OW::Config::TryGetHeroTriggerSlot(hero.heroId, UI::state.triggerHeroSegActive, slot);
        source = present ? L("Hero-specific scheme") : L("Current runtime settings");
        if (!present)
            description = L("Uses current settings until an independent scheme is saved.");
    }
    ImGui::TextDisabled("%s", source);
    SettingTooltip(description);
    ImGui::Spacing();
}

// =====================================================================
// UI::Render  --  Main entry point, called each frame.
//                 Draws the top bar, sub-tabs, and page body.
// =====================================================================
void UI::Render() {
    bool requestAsyncSaveAll = false;
    {
    OW::Config::ScopedConfigEdit configEdit;
    EnsurePreNewFrameInitHook();
    if (!state.initialized) InitStyle();
    Theme::Apply();
    OW::Config::uiLanguage = Preferences::values.language;
    if(!ImGui::IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopupId|ImGuiPopupFlags_AnyPopupLevel))SyncSelectedTypeWithDetectedHero();
    if (!OW::Config::Menu) return;
    int page = 0;
    if(state.activeTab==TAB_AIMING) page=ImClamp(state.aimingSubTab,0,4);
    else if(state.activeTab==TAB_ALERT) page=5;
    else if(state.activeTab==TAB_KEYS) page=17;
    else if(state.activeTab==TAB_VISUALS) page=6;
    else if(state.activeTab==TAB_PREDICTION) page=18;
    else if(state.activeTab==TAB_THEME) page=7+ImClamp(state.themeSubTab,0,1);
    else { const int mapping[]={15,16,11,12,13,14}; page=mapping[ImClamp(state.miscSubTab,0,kMiscSubTabCount-1)]; }
    // Keep historical page keys while routing retired duplicate pages to their owner.
    if(page==7)page=6;
    else if(page==9||page==10)page=15;
    const bool chinese=OW::Config::uiLanguage==OW::Config::kUiLanguageChineseSimplified;
    const Workspace::Page pages[] = {
        {chinese?"瞄准":"Aim", chinese?"英雄方案":"Hero schemes"},
        {chinese?"扳机":"Trigger", chinese?"英雄方案":"Hero schemes"},
        {chinese?"幽灵":"Ghost", chinese?"英雄方案":"Hero schemes"},
        {chinese?"技能":"Skills", chinese?"英雄方案":"Hero schemes"},
        {chinese?"序列":"Sequences", chinese?"英雄方案":"Hero schemes"},
        {chinese?"预警":"Alert", chinese?"英雄方案":"Hero schemes"},
        {chinese?"画面":"Visuals", chinese?"显示":"Display"},
        {chinese?"主题":"Theme", chinese?"显示":"Display", false},
        {chinese?"范围圈":"FOV rings", chinese?"显示":"Display"},
        {chinese?"行为模式":"Behavior modes", chinese?"共享参数":"Shared settings", false},
        {chinese?"运动方法":"Methods", chinese?"共享参数":"Shared settings", false},
        {chinese?"动态范围":"Dynamic FOV", chinese?"共享参数":"Shared settings"},
        {chinese?"输入与设备":"Input and devices", chinese?"系统":"System"},
        {chinese?"屏幕与字体":"Overlay and fonts", chinese?"系统":"System"},
        {chinese?"采集与轮廓":"Capture and contours", chinese?"系统":"System"},
        {chinese?"配置与界面":"Configuration", chinese?"系统":"System"},
        {chinese?"诊断":"Diagnostics", chinese?"系统":"System"},
        {chinese?"按键映射":"Action keys", chinese?"系统":"System"},
        {chinese?"预测数据":"Prediction Data", chinese?"共享运行数据":"Shared runtime data"}
    };
    if (!s_configSaveFailed && ImGui::GetTime() >= s_configSaveStatusUntil) s_configSaveStatus.clear();
    Workspace::Model model{pages,page,T(UiText::SaveAllChanges),s_configSaveStatus.c_str(),s_configSaveFailed};
    model.statusAge = float(ImGui::GetTime() - s_configSaveStatusStarted);
    model.connected = OW::ProcessConnection::IsConnected();
    const auto layout = V2::Profiles::Snapshot();
    const auto* matched = V2::Profiles::MatchedProfile(layout.detection);
    if (model.connected && matched) {
        model.region = matched->region;
        model.buildVersion = matched->build;
    }
    if (model.connected)
        model.pid = OW::ProcessConnection::ConnectedPid();
    const auto visSummary = BuildVisibilityStatusSummary(chinese);
    model.visibilityShort = visSummary.shortLabel;
    model.visibilityDotColor = visSummary.dotColor;
    model.hasUnsavedChanges = s_hasUnsavedChanges;
    model.brandIcon = reinterpret_cast<ImTextureID>(s_logoTexture);
    const float uiScaleFactor = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float toolbarH = (std::max)(30.0f * uiScaleFactor, ImGui::GetFrameHeight() + 1.0f * uiScaleFactor);
    const auto toolbar = MeasureHeroContextToolbar(toolbarH);
    model.headerWidth = toolbar.pillWidth;
    model.headerColumnWidth = toolbar.pillWidth;
    auto routePage = [&](int targetPage) {
        page = targetPage == 7 ? 6 : (targetPage == 9 || targetPage == 10) ? 15 : targetPage;
        model.selected = page;
        if (page<5) { state.activeTab=TAB_AIMING; state.aimingSubTab=page; }
        else if (page==5) state.activeTab=TAB_ALERT;
        else if (page==6) state.activeTab=TAB_VISUALS;
        else if (page==17) state.activeTab=TAB_KEYS;
        else if (page==18) state.activeTab=TAB_PREDICTION;
        else if (page<9) { state.activeTab=TAB_THEME; state.themeSubTab=page-7; }
        else { state.activeTab=TAB_MISC; const int mapping[]={2,3,4,5,0,1}; state.miscSubTab=mapping[ImClamp(page-11,0,kMiscSubTabCount-1)]; }
    };
    Workspace::Render(model, [&] {
        requestAsyncSaveAll = true;
        SetPersistenceStatusWithError(true, chinese ? "正在保存..." : "Saving...", {});
    }, [&](int selected) {
        routePage(selected);
        DrawEditingContext();
        switch(page) {
        case 0: AimbotPage(); break; case 1: TriggerPage(); break; case 2: GhostPage(); break;
        case 3: SkillsPage(); break; case 4: SequencesPage(); break;
        case 5: AlertPage(); break;
        case 6: case 7: VisualsPage(); break;
        case 8: DrawThemeFovRingsPage(); break;
        case 9: case 10: DrawMiscGeneralPage(); break;
        case 11: DrawMiscDynamicFovPage(); break;
        case 12: DrawMiscOutputPage(); break; case 13: DrawMiscScreenPage(); break;
        case 14: DrawMiscCapturePage(); break; case 15: DrawMiscGeneralPage(); break; case 16: DrawMiscDiagnosticsPage(); break;
        case 17: DrawHeroKeyPage(); break; case 18: DrawPredictionDataPage(); break;
        }
        CloseGroupBox();
    }, DrawHeroContextToolbar, [&](ImVec2 popupPos, ImVec2 popupSize, float scale, bool zh) {
        DrawNeverloseAccountPopup(model, routePage, popupPos, popupSize, scale, zh);
    });
    page=model.selected;
    }
    if (requestAsyncSaveAll) {
        OW::Config::RequestAsyncSaveAllConfig(OW::Config::ConfigPath());
    }
}
