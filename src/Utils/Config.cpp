#include "output/DeviceRegistry.hpp"
#ifndef _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#define _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#endif

#include "Utils/Config.hpp"
#include "config/FileTransaction.hpp"
#include "config/ContourSettings.hpp"
#include "vision/ContourDetection.hpp"
#include "config/AimPlanJson.hpp"
#include "config/AimModeJson.hpp"
#include "config/AimTargetMigration.hpp"
#include "config/AlertJson.hpp"
#include "config/HumanizerTacticalConfig.hpp"
#include "config/SlotStorageInternal.hpp"
#include "output/settings/OutputProfilesJson.hpp"

#include "Game/HeroSkills.hpp"
#include "Game/HeroSettings.hpp"
#include "Game/Structs.hpp"
#include "Game/Target.hpp"
#include "Game/FlickRepeat.hpp"
#include "Game/WeaponSpec.hpp"
#include "Game/ProjectilePhysics.hpp"
#include "Utils/Diagnostics.hpp"
#include "Utils/InputLabels.hpp"

#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif

#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

// =====================================================================
// OW::Config -- robust INI persistence
//
// Compatibility notes:
// - Existing section/key names are preserved.
// - Existing float values are still written as fixed-point integers
//   multiplied by 10000 because older config.ini files used that format.
// - Missing or invalid values fall back to documented defaults and are
//   reported through Diagnostics/console logging.
// =====================================================================

namespace OW { namespace Config {
    namespace {
        OutputDeviceProfile CaptureOutputDeviceProjection()
        {
            std::lock_guard<std::mutex> calLock(outputCalibrationMutex);
            OutputDeviceProfile profile;
            profile.port = outputComPort;
            profile.instanceId = outputSerialInstanceId;
            profile.countsPerRadian = outputCountsPerRadian;
            profile.calibratedYaw = calibratedCountsPerRadian;
            profile.calibratedPitch = calibratedPitchCountsPerRadian;
            profile.referenceGameSensitivity = referenceGameSensitivity;
            profile.autoScaleByGameSensitivity = autoScaleByGameSensitivity;
            profile.inputDelayMs = outputInputDelayMs;
            return profile;
        }

        void ApplyOutputDeviceProjection(const OutputDeviceProfile& profile)
        {
            std::lock_guard<std::mutex> calLock(outputCalibrationMutex);
            std::snprintf(outputComPort, sizeof(outputComPort), "%s", profile.port.c_str());
            std::snprintf(outputSerialInstanceId, sizeof(outputSerialInstanceId), "%s", profile.instanceId.c_str());
            outputCountsPerRadian = profile.countsPerRadian;
            calibratedCountsPerRadian = profile.calibratedYaw;
            calibratedPitchCountsPerRadian = profile.calibratedPitch;
            referenceGameSensitivity = profile.referenceGameSensitivity;
            autoScaleByGameSensitivity = profile.autoScaleByGameSensitivity;
            outputInputDelayMs = profile.inputDelayMs;
        }
    }

    void SynchronizeOutputDeviceProfileUnlocked()
    {
        outputDeviceType = V2::Output::ProfileConfig::NormalizeDeviceId(outputDeviceType);
        ApplyOutputDeviceProjection(V2::Output::ProfileConfig::Synchronize(
            V2::Output::DeviceSettings::Profiles(), outputDeviceType, CaptureOutputDeviceProjection()));
    }

    void SelectOutputDeviceProfileUnlocked(int id)
    {
        SynchronizeOutputDeviceProfileUnlocked();
        outputDeviceType = V2::Output::ProfileConfig::NormalizeDeviceId(id);
        SynchronizeOutputDeviceProfileUnlocked();
    }

    void SelectOutputDeviceProfile(int id)
    {
        std::lock_guard<std::mutex> lock(mutex);
        SelectOutputDeviceProfileUnlocked(id);
    }

    OutputDeviceProfile GetOutputDeviceProfileUnlocked(int id)
    {
        SynchronizeOutputDeviceProfileUnlocked();
        return V2::Output::ProfileConfig::ForId(V2::Output::DeviceSettings::Profiles(), id);
    }

    OutputDeviceProfile GetOutputDeviceProfile(int id)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return GetOutputDeviceProfileUnlocked(id);
    }

    bool SetOutputDeviceProfileUnlocked(int id, const OutputDeviceProfile& profile)
    {
        namespace Profiles = V2::Output::ProfileConfig;
        if (!Profiles::IsDeviceId(id) || !Profiles::IsValidProfile(Profiles::FamilyForDeviceId(id), profile))
            return false;
        SynchronizeOutputDeviceProfileUnlocked();
        auto saved = profile;
        saved.hasSavedParameters = true;
        Profiles::ForId(V2::Output::DeviceSettings::Profiles(), id) = saved;
        if (Profiles::FamilyForDeviceId(id) == Profiles::FamilyForDeviceId(outputDeviceType)) {
            outputDeviceType = saved.preferredDeviceId;
            V2::Output::DeviceSettings::Profiles().projectedDeviceId = outputDeviceType;
            ApplyOutputDeviceProjection(saved);
        }
        return true;
    }

    bool SetOutputDeviceProfile(int id, const OutputDeviceProfile& profile)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return SetOutputDeviceProfileUnlocked(id, profile);
    }

    namespace Detail {}
    using namespace Detail;

    int config_version = 12;
    bool manualsave = false;

    namespace Detail {

        using namespace V2::ConfigStorage;
        bool IsProfileFileName(const std::string& name);

        bool PathIsRegularFile(const std::string& path)
        {
            const DWORD attributes = GetFileAttributesA(path.c_str());
            return attributes != INVALID_FILE_ATTRIBUTES &&
                (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
        }

        bool PathIsDirectory(const std::string& path)
        {
            const DWORD attributes = GetFileAttributesA(path.c_str());
            return attributes != INVALID_FILE_ATTRIBUTES &&
                (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        }

        std::string JoinPathRaw(const std::string& directory, const std::string& child)
        {
            if (directory.empty())
                return child;

            const char tail = directory.back();
            if (tail == '\\' || tail == '/')
                return directory + child;

            return directory + "\\" + child;
        }

        std::string ExecutableDirectoryPath()
        {
            std::vector<char> buffer(MAX_PATH);
            DWORD length = GetModuleFileNameA(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
            while (length == buffer.size()) {
                buffer.resize(buffer.size() * 2);
                length = GetModuleFileNameA(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
            }

            if (length == 0)
                return ".";

            std::string path(buffer.data(), length);
            const size_t slash = path.find_last_of("\\/");
            return slash == std::string::npos ? "." : path.substr(0, slash);
        }

        bool SamePathText(std::string lhs, std::string rhs)
        {
            std::replace(lhs.begin(), lhs.end(), '/', '\\');
            std::replace(rhs.begin(), rhs.end(), '/', '\\');
            std::transform(lhs.begin(), lhs.end(), lhs.begin(),
                [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            std::transform(rhs.begin(), rhs.end(), rhs.begin(),
                [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            return lhs == rhs;
        }

        void AddUniquePath(std::vector<std::string>& paths, const std::string& path)
        {
            for (const std::string& existing : paths) {
                if (SamePathText(existing, path))
                    return;
            }
            paths.emplace_back(path);
        }

    } // anonymous namespace

    std::string ConfigDirectoryPath()
    {
        const std::string directory = JoinPathRaw(ExecutableDirectoryPath(), "config");
        if (!PathIsDirectory(directory))
            CreateDirectoryA(directory.c_str(), nullptr);
        return directory;
    }

    std::string ConfigPath()
    {
        return JoinPathRaw(ConfigDirectoryPath(), configFileName);
    }

    std::string HeroConfigPath(const std::string& configPath)
    {
        const size_t slash = configPath.find_last_of("\\/");
        const size_t dot = configPath.find_last_of('.');
        const bool hasExtension = dot != std::string::npos &&
            (slash == std::string::npos || dot > slash);
        const std::string stem = hasExtension
            ? configPath.substr(0, dot)
            : configPath;
        return stem + ".heroes.json";
    }

    std::string HeroConfigPath()
    {
        return HeroConfigPath(ConfigPath());
    }

    int NormalizeAimBone(int aimBone)
    {
        switch (aimBone) {
        case kAimBoneChest:
        case kAimBoneHead:
        case kAimBoneNeck:
            return aimBone;
        default:
            return kAimBoneHead;
        }
    }

    const char* AimBoneName(int aimBone)
    {
        if (aimBone == kAimBoneClosest)
            return "Closest";

        switch (NormalizeAimBone(aimBone)) {
        case kAimBoneChest: return "Chest";
        case kAimBoneNeck:  return "Neck";
        case kAimBoneHead:
        default:           return "Head";
        }
    }

    namespace Detail {

        constexpr int kCurrentConfigVersion = 17;
        constexpr int kPresetBonesStoredAsAimBonesVersion = 3;
        constexpr int kFovAnglesStoredAsHalfAnglesVersion = 5;
        constexpr int kAimBehaviorSemanticsVersion = 6;
        constexpr int kVisualOverlayCleanupVersion = 8;
        constexpr int kDefaultAimPolicyVersion = 14;
        // Version 21 records the Action Profile / Fire Policy and shared
        // Prediction Profile normalization.  Loading an older sidecar marks
        // it for the normal save path so legacy booleans are projected back
        // from the new runtime sources.
        constexpr int kCurrentHeroConfigVersion = 21;
        constexpr int kHeroFovAnglesStoredAsHalfAnglesVersion = 2;
        constexpr int kHeroAimBehaviorSemanticsVersion = 3;
        constexpr int kRoadhogChainHookFullHealthDefaultVersion = 5;
        constexpr int kBadAnaAbilityKeyLayoutVersion = 7;
        constexpr int kAnaSleepDartFullHealthDefaultVersion = 8;
        constexpr int kDocumentedHeroSlotDefaultsVersion = 9;
        constexpr int kAimScopeRequirementVersion = 14;
        constexpr int kAsheKoiComboVersion = 20;
        constexpr int kHeroDefaultAimPolicyVersion = 16;
        constexpr const char* kMetaSection = "Meta";
        constexpr const char* kVersionKey = "config_version";
        constexpr const char* kAimbotSection = "Aimbot";
        constexpr const char* kAimMethodSection = "AimMethod";
        constexpr int kMaxAimCustomPresets = 64;
        constexpr int kMaxAimBehaviorPresets = kMaxAimCustomPresets + kAimBehaviorCount;
        constexpr int kDefaultOutputPort = V2::Output::KmBoxNetConfig::Settings{}.commandPort;
        constexpr int kDefaultOutputInputDelayMs = 0;
        constexpr float kDefaultHostMouseDpi = 1600.0f;

        using SectionValues = std::unordered_map<std::string, std::string>;

        void LogConfig(Diagnostics::LogLevel level, const char* fmt, ...);

        void LogOutputMonitorPortAdjustmentUnlocked(
            const char* reason,
            const int oldMonitorPort,
            const int newMonitorPort,
            Diagnostics::LogLevel level,
            const char* message)
        {
            LogConfig(level,
                "%s oldMonitorPort=%d newMonitorPort=%d commandPort=%d manualOverride=%s.",
                message ? message : "Adjusted outputMonitorPort.",
                oldMonitorPort,
                newMonitorPort,
                outputPort,
                outputMonitorPortManualOverride ? "true" : "false");
            Diagnostics::Aim("config.output_monitor_port_adjusted reason=%s manualOverride=%d commandPort=%d oldMonitorPort=%d newMonitorPort=%d recommendedMonitorPort=%d",
                reason ? reason : "unknown",
                outputMonitorPortManualOverride ? 1 : 0,
                outputPort,
                oldMonitorPort,
                newMonitorPort,
                RecommendedOutputMonitorPort(outputPort));
        }

        void SetOutputMonitorPortUnlocked(
            int newMonitorPort,
            const char* reason,
            Diagnostics::LogLevel level,
            const char* message)
        {
            if (outputMonitorPort == newMonitorPort)
                return;

            const int oldMonitorPort = outputMonitorPort;
            outputMonitorPort = newMonitorPort;
            LogOutputMonitorPortAdjustmentUnlocked(reason, oldMonitorPort, newMonitorPort, level, message);
        }

        void NormalizeOutputPortsUnlocked(const char* reason)
        {
            using V2::Output::KmBoxNetConfig::MonitorAdjustment;
            const auto adjustment = V2::Output::KmBoxNetConfig::MonitorPortAdjustment(
                V2::Output::DeviceSettings::Network());
            const int recommendedMonitorPort = RecommendedOutputMonitorPort(outputPort);
            switch (adjustment) {
            case MonitorAdjustment::Automatic:
                SetOutputMonitorPortUnlocked(recommendedMonitorPort, reason,
                    Diagnostics::LogLevel::Info,
                    "Auto-synced outputMonitorPort to the recommended KMBox monitor port.");
                break;
            case MonitorAdjustment::InvalidPort:
                SetOutputMonitorPortUnlocked(recommendedMonitorPort, reason,
                    Diagnostics::LogLevel::Warn,
                    "outputMonitorPort was invalid; using the recommended KMBox monitor port.");
                break;
            case MonitorAdjustment::CommandPortCollision:
                SetOutputMonitorPortUnlocked(recommendedMonitorPort, reason,
                    Diagnostics::LogLevel::Warn,
                    "outputMonitorPort matched outputPort; using the recommended separate KMBox monitor port.");
                break;
            case MonitorAdjustment::None:
                break;
            }
        }

        int MigrateLegacyAimBehavior(int value)
        {
            switch (value) {
            case 0: return kAimBehaviorTracking;
            case 1:
            case 2:
            case 3: return kAimBehaviorFlick;
            case 4: return kAimBehaviorReacquire;
            default: return kAimBehaviorTracking;
            }
        }

        int NormalizeAimBehaviorForLoad(int value, bool legacySemantics)
        {
            return ClampAimBehaviorIndex(legacySemantics
                ? MigrateLegacyAimBehavior(value)
                : value);
        }

        std::string NormalizeAimPresetName(std::string value, const char* fallback, int fallbackIndex)
        {
            size_t first = 0;
            while (first < value.size() && std::isspace(static_cast<unsigned char>(value[first])))
                ++first;
            size_t last = value.size();
            while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1])))
                --last;
            value = value.substr(first, last - first);
            if (value.empty()) {
                value = fallback ? fallback : "Preset";
                if (fallbackIndex >= 0) {
                    value += " ";
                    value += std::to_string(fallbackIndex + 1);
                }
            }
            if (value.size() > 63)
                value.resize(63);
            return value;
        }

        AimMethodPreset ValidateAimMethodPresetValue(AimMethodPreset preset, int fallbackIndex = -1)
        {
            AimPlan::NormalizeMotion(preset);
            preset.name = NormalizeAimPresetName(preset.name, "Method Preset", fallbackIndex);
            preset.method = ClampAimMethodIndex(preset.method);
            preset.angularSpeedScale = ClampAimMethodAngularSpeedScalePercent(preset.angularSpeedScale);
            preset.pidP = std::isfinite(preset.pidP) ? std::clamp(preset.pidP, 0.0f, 2.0f) : 0.5f;
            preset.pidI = std::isfinite(preset.pidI) ? std::clamp(preset.pidI, 0.0f, 0.5f) : 0.01f;
            preset.pidD = std::isfinite(preset.pidD) ? std::clamp(preset.pidD, 0.0f, 1.0f) : 0.1f;
            preset.pidMaxIntegral = std::isfinite(preset.pidMaxIntegral)
                ? std::clamp(preset.pidMaxIntegral, 1.0f, 50.0f)
                : 10.0f;
            preset.pidDeadzone = std::isfinite(preset.pidDeadzone)
                ? std::clamp(preset.pidDeadzone, 0.0f, 10.0f)
                : 1.0f;
            preset.bezierControlPoints = std::clamp(preset.bezierControlPoints, 2, 6);
            preset.bezierCurvature = std::isfinite(preset.bezierCurvature)
                ? std::clamp(preset.bezierCurvature, 0.0f, 1.0f)
                : 0.5f;
            preset.bezierSpeed = std::isfinite(preset.bezierSpeed)
                ? std::clamp(preset.bezierSpeed, 1.0f, 200.0f)
                : 50.0f;
            preset.piecewiseNearDegrees = std::isfinite(preset.piecewiseNearDegrees)
                ? std::clamp(preset.piecewiseNearDegrees, 0.0f, 30.0f)
                : 2.0f;
            preset.piecewiseMidDegrees = std::isfinite(preset.piecewiseMidDegrees)
                ? std::clamp(preset.piecewiseMidDegrees, preset.piecewiseNearDegrees, 45.0f)
                : 6.0f;
            preset.piecewiseFarDegrees = std::isfinite(preset.piecewiseFarDegrees)
                ? std::clamp(preset.piecewiseFarDegrees, preset.piecewiseMidDegrees, 60.0f)
                : 12.0f;
            preset.piecewiseNearScale = std::isfinite(preset.piecewiseNearScale)
                ? std::clamp(preset.piecewiseNearScale, 0.0f, 1.0f)
                : 0.20f;
            preset.piecewiseMidScale = std::isfinite(preset.piecewiseMidScale)
                ? std::clamp(preset.piecewiseMidScale, 0.0f, 1.0f)
                : 0.45f;
            preset.piecewiseFarScale = std::isfinite(preset.piecewiseFarScale)
                ? std::clamp(preset.piecewiseFarScale, 0.0f, 1.0f)
                : 0.75f;
            preset.accelLimitedAcceleration = std::isfinite(preset.accelLimitedAcceleration)
                ? std::clamp(preset.accelLimitedAcceleration, 0.0f, 20.0f)
                : 0.1f;
            preset.constantAngularSpeedDeg = ClampAimConstantAngularSpeedDeg(preset.constantAngularSpeedDeg);
            preset.hybridConstantSpeedDeg = std::clamp(
                std::isfinite(preset.hybridConstantSpeedDeg) ? preset.hybridConstantSpeedDeg : 45.0f,
                0.0f, kAimConstantAngularSpeedMaxDeg);
            preset.hybridMaxSpeedDeg = std::clamp(
                std::isfinite(preset.hybridMaxSpeedDeg) ? preset.hybridMaxSpeedDeg : 720.0f,
                1.0f, kAimConstantAngularSpeedMaxDeg);
            preset.hybridAccelerationDeg = std::clamp(
                std::isfinite(preset.hybridAccelerationDeg) ? preset.hybridAccelerationDeg : 1800.0f,
                1.0f, 100000.0f);
            preset.hybridDecelerationDeg = std::clamp(
                std::isfinite(preset.hybridDecelerationDeg) ? preset.hybridDecelerationDeg : 2600.0f,
                1.0f, 100000.0f);
            preset.hybridNearRadiusDeg = std::clamp(
                std::isfinite(preset.hybridNearRadiusDeg) ? preset.hybridNearRadiusDeg : 3.0f,
                0.05f, 30.0f);
            preset.hybridTargetMotionGain = std::clamp(
                std::isfinite(preset.hybridTargetMotionGain) ? preset.hybridTargetMotionGain : 0.35f,
                0.0f, 2.0f);
            preset.hybridSuddenMotionBoost = std::clamp(
                std::isfinite(preset.hybridSuddenMotionBoost) ? preset.hybridSuddenMotionBoost : 2.5f,
                1.0f, 8.0f);
            preset.hybridDeadzoneDeg = std::clamp(
                std::isfinite(preset.hybridDeadzoneDeg) ? preset.hybridDeadzoneDeg : 0.10f,
                0.0f, 2.0f);
            return preset;
        }

        AimBehaviorPreset ValidateAimBehaviorPresetValue(AimBehaviorPreset preset, int fallbackIndex = -1)
        {
            preset.name = NormalizeAimPresetName(preset.name, "Behavior Preset", fallbackIndex);
            if (preset.defaultBehavior < -1 || preset.defaultBehavior >= kAimBehaviorCount)
                preset.defaultBehavior = -1;
            if (preset.defaultBehavior >= 0) preset.behavior = preset.defaultBehavior;
            preset.behavior = ClampAimBehaviorIndex(preset.behavior);
            preset.methodPresetId = ClampAimMethodPresetId(preset.methodPresetId);
            if (const AimMethodPreset* methodPreset = FindAimMethodPreset(preset.methodPresetId))
                preset.method = ClampAimMethodIndex(methodPreset->method);
            else
                preset.method = ClampAimMethodIndex(preset.method);

            preset.baseSpeed = std::isfinite(preset.baseSpeed)
                ? std::clamp(preset.baseSpeed, 0.0f, 100.0f)
                : 100.0f;
            preset.startLimiter = ValidateAimStartLimiterProfile(preset.startLimiter);
            preset.moveSplitMaxPixels = ClampMoveSplitMaxPixels(preset.moveSplitMaxPixels);
            preset.moveSplitDelayUs = ClampMoveSplitDelayUs(preset.moveSplitDelayUs);
            NormalizeBehaviorTuning(preset);
            preset.motion.method=preset.method;AimPlan::NormalizeMotion(preset.motion);
            return preset;
        }

        DynamicFovPreset ValidateDynamicFovPresetForConfig(DynamicFovPreset preset, int fallbackIndex = -1)
        {
            preset.name = NormalizeAimPresetName(preset.name, "Dynamic FOV", fallbackIndex);
            return ValidateDynamicFovPresetValue(preset, fallbackIndex);
        }

        int NextCustomPresetId(const std::vector<AimMethodPreset>& presets)
        {
            int nextId = 1;
            for (const AimMethodPreset& preset : presets)
                nextId = (std::max)(nextId, preset.id + 1);
            return nextId;
        }

        int NextCustomPresetId(const std::vector<AimBehaviorPreset>& presets)
        {
            int nextId = 1;
            for (const AimBehaviorPreset& preset : presets)
                nextId = (std::max)(nextId, preset.id + 1);
            return nextId;
        }

        int NextCustomPresetId(const std::vector<DynamicFovPreset>& presets)
        {
            int nextId = 1;
            for (const DynamicFovPreset& preset : presets)
                nextId = (std::max)(nextId, preset.id + 1);
            return nextId;
        }

        struct HeroPresetDefinition {
            uint64_t heroId;
            const char* presetName;
            const char* legacyName;
            const char* legacyAlias;
        };

        constexpr HeroPresetDefinition kHeroPresetDefinitions[] = {
            { OW::eHero::HERO_TRACER,       "Tracer",       "Tracer",         nullptr },
            { OW::eHero::HERO_WIDOWMAKER,   "Widowmaker",   "Widowmaker",     nullptr },
            { OW::eHero::HERO_SOLDIER76,    "Soldier76",    "Soldier 76",     nullptr },
            { OW::eHero::HERO_GENJI,        "Genji",        "Genji",          nullptr },
            { OW::eHero::HERO_HANJO,        "Hanzo",        "Hanzo",          nullptr },
            { OW::eHero::HERO_MCCREE,       "Cassidy",      "McCree",         "Cassidy" },
            { OW::eHero::HERO_PHARAH,       "Pharah",       "Pharah",         nullptr },
            { OW::eHero::HERO_REAPER,       "Reaper",       "Reaper",         nullptr },
            { OW::eHero::HERO_SOMBRA,       "Sombra",       "Sombra",         nullptr },
            { OW::eHero::HERO_SYMMETRA,     "Symmetra",     "Symmetra",       nullptr },
            { OW::eHero::HERO_TORBJORN,     "Torbjorn",     "Torbjorn",       nullptr },
            { OW::eHero::HERO_BASTION,      "Bastion",      "Bastion",        nullptr },
            { OW::eHero::HERO_JUNKRAT,      "Junkrat",      "Junkrat",        nullptr },
            { OW::eHero::HERO_MEI,          "Mei",          "Mei",            nullptr },
            { OW::eHero::HERO_ASHE,         "Ashe",         "Ashe",           nullptr },
            { OW::eHero::HERO_SOJOURN,      "Sojourn",      "Sojourn",        nullptr },
            { OW::eHero::HERO_VENTURE,      "Venture",      "Venture",        nullptr },
            { OW::eHero::HERO_ECHO,         "Echo",         "Echo",           nullptr },
            { OW::eHero::HERO_EMRE,         "Emre",         nullptr,          nullptr },
            { OW::eHero::HERO_FREJA,        "Freja",        nullptr,          nullptr },
            { OW::eHero::HERO_SIERRA,       "Sierra",       nullptr,          nullptr },
            { OW::eHero::HERO_VENDETTA,     "Vendetta",     nullptr,          nullptr },
            { OW::eHero::HERO_ANRAN,        "Anran",        nullptr,          nullptr },
            { OW::eHero::HERO_SHION,        "Shion",        nullptr,          nullptr },
            { OW::eHero::HERO_DMON,         "DMon",         "D.Mon",          nullptr },
            { OW::eHero::HERO_REINHARDT,    "Reinhardt",    "Reinhardt",      nullptr },
            { OW::eHero::HERO_WINSTON,      "Winston",      "Winston",        nullptr },
            { OW::eHero::HERO_ZARYA,        "Zarya",        "Zarya",          nullptr },
            { OW::eHero::HERO_DVA,          "DVa",          "D.Va",           "Hana" },
            { OW::eHero::HERO_ROADHOG,      "Roadhog",      "Roadhog",        nullptr },
            { OW::eHero::HERO_ORISA,        "Orisa",        "Orisa",          nullptr },
            { OW::eHero::HERO_WRECKINGBALL, "WreckingBall", "Wrecking Ball",  nullptr },
            { OW::eHero::HERO_SIGMA,        "Sigma",        "Sigma",          nullptr },
            { OW::eHero::HERO_DOOMFIST,     "Doomfist",     "Doomfist",       nullptr },
            { OW::eHero::HERO_RAMATTRA,     "Ramattra",     "Ramattra",       nullptr },
            { OW::eHero::HERO_JUNKERQUEEN,  "JunkerQueen",  "Junker Queen",   nullptr },
            { OW::eHero::HERO_MAUGA,        "Mauga",        "Mauga",          nullptr },
            { OW::eHero::HERO_HAZARD,       "Hazard",       nullptr,          nullptr },
            { OW::eHero::HERO_MERCY,        "Mercy",        "Mercy",          nullptr },
            { OW::eHero::HERO_LUCIO,        "Lucio",        "Lucio",          nullptr },
            { OW::eHero::HERO_ZENYATTA,     "Zenyatta",     "Zenyatta",       nullptr },
            { OW::eHero::HERO_ANA,          "Ana",          "Ana",            nullptr },
            { OW::eHero::HERO_BRIGITTE,     "Brigitte",     "Brigitte",       nullptr },
            { OW::eHero::HERO_MOIRA,        "Moira",        "Moira",          nullptr },
            { OW::eHero::HERO_BAPTISTE,     "Baptiste",     "Baptiste",       nullptr },
            { OW::eHero::HERO_KIRIKO,       "Kiriko",       "Kiriko",         nullptr },
            { OW::eHero::HERO_LIFEWEAVER,   "Lifeweaver",   "LifeWeaver",     "Lifeweaver" },
            { OW::eHero::HERO_ILLARI,       "Illari",       "Illari",         nullptr },
            { OW::eHero::HERO_MIZUKI,       "Mizuki",       nullptr,          nullptr },
            { OW::eHero::HERO_JUNO,         "Juno",         nullptr,          nullptr },
            { OW::eHero::HERO_WUYANG,       "Wuyang",       nullptr,          nullptr },
            { OW::eHero::HERO_JETPACKCAT,  "JetpackCat",   "Jetpack Cat",    nullptr },
            { OW::eHero::HERO_DOCTRINE,     "Doctrine",     nullptr,          nullptr },
        };

        void ApplyAimMode(int mode);
        int CurrentAimMode();
        HeroPreset MakeHeroAimPresetFromCurrentUnlocked();
        HeroPreset MakeHeroTriggerPresetFromCurrentUnlocked();
        HeroPreset gSystemHeroFallback{};
        bool gSystemHeroFallbackReady = false;
        TriggerPreset ValidateTriggerPresetValue(TriggerPreset preset);
        HeroPreset ValidateHeroPresetValue(HeroPreset preset);

        HeroPreset ValidateHeroPresetValueForHero(uint64_t heroId, HeroPreset preset);
        bool gLastHeroConfigNeedsSave = false;
        bool gDefaultBehaviorModesChanged = false;
        void MigrateDefaultBehaviorModesUnlocked();
        int gLoadedHeroConfigVersion = kCurrentHeroConfigVersion;

        struct IniFile {
            std::unordered_map<std::string, SectionValues> sections;

            bool TryGet(const char* section, const char* key, std::string& value) const
            {
                const auto sec = sections.find(Normalize(section));
                if (sec == sections.end())
                    return false;

                const auto item = sec->second.find(Normalize(key));
                if (item == sec->second.end())
                    return false;

                value = item->second;
                return true;
            }

            static std::string Normalize(const std::string& input)
            {
                std::string out = Trim(input);
                std::transform(out.begin(), out.end(), out.begin(),
                    [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                return out;
            }

            static std::string Trim(const std::string& input)
            {
                size_t first = 0;
                while (first < input.size() && std::isspace(static_cast<unsigned char>(input[first])))
                    ++first;

                size_t last = input.size();
                while (last > first && std::isspace(static_cast<unsigned char>(input[last - 1])))
                    --last;

                return input.substr(first, last - first);
            }
        };

        const char* LevelName(Diagnostics::LogLevel level)
        {
            return Diagnostics::ToString(level);
        }

        void LogConfig(Diagnostics::LogLevel level, const char* fmt, ...)
        {
            char message[2048] = {};

            va_list args;
            va_start(args, fmt);
            std::vsnprintf(message, sizeof(message), fmt, args);
            va_end(args);

            if (Diagnostics::IsInitialized()) {
                Diagnostics::Log(level, "[CONFIG] %s", message);
            } else {
                std::printf("[CONFIG] [%s] %s\n", LevelName(level), message);
            }
        }

        std::string HeroSectionName(uint64_t heroId, uint64_t linkBase)
        {
            std::string name = OW::GetHeroEngNames(heroId, linkBase);
            if (name.empty())
                name = "Unknown";
            return name;
        }

        bool LoadIniFile(const std::string& path, IniFile& out)
        {
            std::ifstream file(path);
            if (!file.is_open())
                return false;

            std::string section;
            std::string line;
            int lineNumber = 0;
            while (std::getline(file, line)) {
                ++lineNumber;

                if (!line.empty() && static_cast<unsigned char>(line[0]) == 0xEF && line.size() >= 3 &&
                    static_cast<unsigned char>(line[1]) == 0xBB &&
                    static_cast<unsigned char>(line[2]) == 0xBF) {
                    line.erase(0, 3);
                }

                std::string trimmed = IniFile::Trim(line);
                if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
                    continue;

                if (trimmed.front() == '[' && trimmed.back() == ']') {
                    section = IniFile::Trim(trimmed.substr(1, trimmed.size() - 2));
                    continue;
                }

                const size_t equals = trimmed.find('=');
                if (equals == std::string::npos) {
                    LogConfig(Diagnostics::LogLevel::Warn,
                        "Ignoring malformed INI line %d in %s: %s",
                        lineNumber, path.c_str(), trimmed.c_str());
                    continue;
                }

                const std::string key = IniFile::Trim(trimmed.substr(0, equals));
                const std::string value = IniFile::Trim(trimmed.substr(equals + 1));
                if (section.empty() || key.empty()) {
                    LogConfig(Diagnostics::LogLevel::Warn,
                        "Ignoring INI line %d in %s because it has no section or key.",
                        lineNumber, path.c_str());
                    continue;
                }

                out.sections[IniFile::Normalize(section)][IniFile::Normalize(key)] = value;
            }

            return true;
        }

        bool ParseStrictInt(const std::string& raw, int& out)
        {
            const std::string value = IniFile::Trim(raw);
            if (value.empty())
                return false;

            errno = 0;
            char* end = nullptr;
            const long parsed = std::strtol(value.c_str(), &end, 10);
            if (errno == ERANGE || end == value.c_str())
                return false;

            while (end && *end != '\0') {
                if (!std::isspace(static_cast<unsigned char>(*end)))
                    return false;
                ++end;
            }

            if (parsed < (std::numeric_limits<int>::min)() || parsed > (std::numeric_limits<int>::max)())
                return false;

            out = static_cast<int>(parsed);
            return true;
        }

        bool ParseStrictUint64(const std::string& raw, uint64_t& out)
        {
            const std::string value = IniFile::Trim(raw);
            if (value.empty())
                return false;

            int base = 10;
            const char* start = value.c_str();
            if (value.size() > 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X')) {
                base = 16;
                start += 2;
                if (*start == '\0')
                    return false;
            }

            errno = 0;
            char* end = nullptr;
            const unsigned long long parsed = std::strtoull(start, &end, base);
            if (errno == ERANGE || end == start)
                return false;

            while (end && *end != '\0') {
                if (!std::isspace(static_cast<unsigned char>(*end)))
                    return false;
                ++end;
            }

            out = static_cast<uint64_t>(parsed);
            return true;
        }

        bool ParseStrictFloat(const std::string& raw, float& out)
        {
            const std::string value = IniFile::Trim(raw);
            if (value.empty())
                return false;

            errno = 0;
            char* end = nullptr;
            const float parsed = std::strtof(value.c_str(), &end);
            if (errno == ERANGE || end == value.c_str())
                return false;

            while (end && *end != '\0') {
                if (!std::isspace(static_cast<unsigned char>(*end)))
                    return false;
                ++end;
            }

            if (!std::isfinite(parsed))
                return false;

            out = parsed;
            return true;
        }

        bool ParseBoolValue(const std::string& raw, bool& out)
        {
            std::string value = IniFile::Normalize(raw);
            if (value == "1" || value == "true" || value == "yes" || value == "on") {
                out = true;
                return true;
            }
            if (value == "0" || value == "false" || value == "no" || value == "off") {
                out = false;
                return true;
            }
            return false;
        }

        void LogLoaded(const char* section, const char* key, const std::string& value)
        {
            LogConfig(Diagnostics::LogLevel::Debug,
                "Loaded [%s] %s=%s from config.ini.",
                section, key, value.c_str());
        }

        void LogDefault(const char* section, const char* key, const std::string& value)
        {
            LogConfig(Diagnostics::LogLevel::Debug,
                "Using default [%s] %s=%s.",
                section, key, value.c_str());
        }

        void LogInvalid(const char* section, const char* key, const std::string& raw, const std::string& fallback)
        {
            LogConfig(Diagnostics::LogLevel::Warn,
                "Invalid [%s] %s=%s; using default %s.",
                section, key, raw.c_str(), fallback.c_str());
        }

        std::string ToText(bool value)
        {
            return value ? "true" : "false";
        }

        std::string ToText(int value)
        {
            return std::to_string(value);
        }

        std::string ToText(uint64_t value)
        {
            char buffer[32] = {};
            std::snprintf(buffer, sizeof(buffer), "0x%llX", static_cast<unsigned long long>(value));
            return buffer;
        }

        std::string ToText(float value)
        {
            char buffer[64] = {};
            std::snprintf(buffer, sizeof(buffer), "%.4f", value);
            return buffer;
        }

        bool IsAimDiagnosticSetting(const char* name)
        {
            const std::string setting = name ? name : "";
            return setting == "Tracking_smooth" ||
                   setting == "Flick_smooth" ||
                   setting == "aimPidDeadzone" ||
                   setting == "aimBezierSpeed" ||
                   setting == "aimPiecewiseNearDegrees" ||
                   setting == "aimPiecewiseMidDegrees" ||
                   setting == "aimPiecewiseFarDegrees" ||
                   setting == "aimAccelLimitedAcceleration" ||
                   setting == "aimConstantAngularSpeedDeg" ||
                   setting == "aimHybridConstantSpeedDeg" ||
                   setting == "aimHybridMaxSpeedDeg" ||
                   setting == "aimHybridAccelerationDeg" ||
                   setting == "aimHybridDecelerationDeg" ||
                   setting == "aimHybridNearRadiusDeg" ||
                   setting == "aimHybridTargetMotionGain" ||
                   setting == "aimHybridSuddenMotionBoost" ||
                   setting == "aimHybridDeadzoneDeg" ||
                   setting == "linearAngularSpeedScale" ||
                   setting == "pidAngularSpeedScale" ||
                   setting == "bezierAngularSpeedScale" ||
                   setting == "piecewiseAngularSpeedScale" ||
                   setting == "accelLimitedAngularSpeedScale" ||
                   setting == "constantAngularSpeedScale" ||
                   setting == "hybridPidAngularSpeedScale" ||
                   setting == "shuwuAngularSpeedScale" ||
                   setting == "aim_key" ||
                   setting == "catBoxPort" ||
                   setting == "catBoxMonitorPort" ||
                   setting == "dhzBoxPort" ||
                   setting == "dhzBoxRandomShift" ||
                   setting == "dhzBoxMonitorPort" ||
                   setting == "kmboxDeviceType" ||
                   setting == "kmboxPort" ||
                   setting == "kmboxMonitorPort" ||
                   setting == "kmboxInputDelayMs" ||
                   setting == "kmboxCountsPerRadian" ||
                   setting == "kmboxAimSensitivity" ||
                   setting == "gameMouseSensitivity" ||
                   setting == "autoReadGameMouseSensitivity" ||
                   setting == "hostMouseDpi" ||
                   setting == "referenceGameSensitivity" ||
                   setting == "autoScaleByGameSensitivity" ||
                   setting == "sensReference";
        }

        std::string ToText(const char* value)
        {
            return value ? std::string(value) : std::string();
        }

        float DecodeFovDeg(float value, bool legacyApertureValue, const char* section, const char* key)
        {
            const float decoded = legacyApertureValue
                ? LegacyFovApertureToAngleDeg(value)
                : ClampFovDeg(value);
            if (legacyApertureValue && std::isfinite(value)) {
                LogConfig(Diagnostics::LogLevel::Info,
                    "Migrated legacy [%s] %s FOV aperture %.4f deg to angle %.4f deg.",
                    section,
                    key,
                    value,
                    decoded);
            }
            return decoded;
        }

        template <size_t N>
        void CopyString(char (&dest)[N], const std::string& value)
        {
            std::snprintf(dest, N, "%s", value.c_str());
            dest[N - 1] = '\0';
        }

        int ReadInt(const IniFile& ini, const char* section, const char* key, int def)
        {
            std::string raw;
            if (!ini.TryGet(section, key, raw)) {
                LogDefault(section, key, ToText(def));
                return def;
            }

            int value = def;
            if (!ParseStrictInt(raw, value)) {
                LogInvalid(section, key, raw, ToText(def));
                return def;
            }

            LogLoaded(section, key, ToText(value));
            return value;
        }

        bool ReadBool(const IniFile& ini, const char* section, const char* key, bool def)
        {
            std::string raw;
            if (!ini.TryGet(section, key, raw)) {
                LogDefault(section, key, ToText(def));
                return def;
            }

            bool value = def;
            if (!ParseBoolValue(raw, value)) {
                LogInvalid(section, key, raw, ToText(def));
                return def;
            }

            LogLoaded(section, key, ToText(value));
            return value;
        }

        std::string ReadString(const IniFile& ini, const char* section, const char* key, const char* def)
        {
            std::string raw;
            if (!ini.TryGet(section, key, raw)) {
                LogDefault(section, key, ToText(def));
                return def ? std::string(def) : std::string();
            }

            LogLoaded(section, key, raw);
            return raw;
        }

        float ReadFixedFloat(const IniFile& ini, const char* section, const char* key, float def)
        {
            std::string raw;
            if (!ini.TryGet(section, key, raw)) {
                LogDefault(section, key, ToText(def));
                return def;
            }

            if (raw.find('.') != std::string::npos) {
                float plainValue = def;
                if (!ParseStrictFloat(raw, plainValue)) {
                    LogInvalid(section, key, raw, ToText(def));
                    return def;
                }

                LogLoaded(section, key, ToText(plainValue));
                return plainValue;
            }

            int fixedValue = 0;
            if (!ParseStrictInt(raw, fixedValue)) {
                LogInvalid(section, key, raw, ToText(def));
                return def;
            }

            const float value = static_cast<float>(fixedValue) / 10000.0f;
            LogLoaded(section, key, ToText(value));
            return value;
        }

        float ReadFov2Compat(const IniFile& ini,
                             const char* section,
                             const char* key,
                             float def,
                             bool legacyApertureValue = false)
        {
            std::string raw;
            if (!ini.TryGet(section, key, raw)) {
                LogDefault(section, key, ToText(def));
                return def;
            }

            if (raw.find('.') != std::string::npos) {
                float plainValue = def;
                if (!ParseStrictFloat(raw, plainValue)) {
                    LogInvalid(section, key, raw, ToText(def));
                    return def;
                }
                const float decoded = legacyApertureValue
                    ? DecodeFovDeg(plainValue, true, section, key)
                    : plainValue;
                LogLoaded(section, key, ToText(decoded));
                return decoded;
            }

            int intValue = 0;
            if (!ParseStrictInt(raw, intValue)) {
                LogInvalid(section, key, raw, ToText(def));
                return def;
            }

            const float value = std::abs(intValue) > 10000
                ? static_cast<float>(intValue) / 10000.0f
                : static_cast<float>(intValue);
            const float decoded = legacyApertureValue
                ? DecodeFovDeg(value, true, section, key)
                : value;
            LogLoaded(section, key, ToText(decoded));
            return decoded;
        }

        // Reuse the persistence writers to compare or capture saved settings without disk I/O.
        struct IniWriteOp {
            std::string section;
            std::string key;
            std::string value;
            bool isDelete = false;
        };
        thread_local std::string* capturedConfig = nullptr;
        thread_local std::vector<IniWriteOp>* capturedIniOps = nullptr;

        bool WriteValue(const std::string& path, const char* section, const char* key, const char* value)
        {
            if (capturedConfig || capturedIniOps) {
                if (capturedConfig) {
                    for (const char* part : {section, key, value}) {
                        capturedConfig->append(part);
                        capturedConfig->push_back('\0');
                    }
                }
                if (capturedIniOps) {
                    capturedIniOps->push_back(IniWriteOp{
                        section ? section : "",
                        key ? key : "",
                        value ? value : "",
                        false
                    });
                }
                return true;
            }
            if (!WritePrivateProfileStringA(section, key, value, path.c_str())) {
                LogConfig(Diagnostics::LogLevel::Warn,
                    "Failed to write [%s] %s to %s (GetLastError=%lu).",
                    section, key, path.c_str(), static_cast<unsigned long>(GetLastError()));
                return PersistenceFailure(path, "Write INI value");
            }
            return true;
        }

        bool DeleteValue(const std::string& path, const char* section, const char* key)
        {
            if (capturedConfig || capturedIniOps) {
                if (capturedIniOps) {
                    capturedIniOps->push_back(IniWriteOp{
                        section ? section : "",
                        key ? key : "",
                        {},
                        true
                    });
                }
                return true;
            }
            if (!WritePrivateProfileStringA(section, key, nullptr, path.c_str())) {
                LogConfig(Diagnostics::LogLevel::Warn,
                    "Failed to delete [%s] %s from %s (GetLastError=%lu).",
                    section, key, path.c_str(), static_cast<unsigned long>(GetLastError()));
                return PersistenceFailure(path, "Delete INI value");
            }
            return true;
        }

        void WriteIntValue(const std::string& path, const char* section, const char* key, int value)
        {
            char buffer[64] = {};
            std::snprintf(buffer, sizeof(buffer), "%d", value);
            WriteValue(path, section, key, buffer);
        }

        void WriteBoolValue(const std::string& path, const char* section, const char* key, bool value)
        {
            WriteIntValue(path, section, key, value ? 1 : 0);
        }

        void WriteStringValue(const std::string& path, const char* section, const char* key, const char* value)
        {
            WriteValue(path, section, key, value ? value : "");
        }

        void WriteFixedFloatValue(const std::string& path, const char* section, const char* key, float value)
        {
            const int fixedValue = static_cast<int>(std::lround(value * 10000.0f));
            WriteIntValue(path, section, key, fixedValue);
        }

        void WritePlainFloatValue(const std::string& path, const char* section, const char* key, float value)
        {
            WriteValue(path, section, key, ToText(value).c_str());
        }

        void WriteColor(const std::string& path, const char* section, const char* prefix, const ImVec4& color)
        {
            const std::string x = std::string(prefix) + "x";
            const std::string y = std::string(prefix) + "y";
            const std::string z = std::string(prefix) + "z";
            const std::string w = std::string(prefix) + "w";
            WriteFixedFloatValue(path, section, x.c_str(), color.x);
            WriteFixedFloatValue(path, section, y.c_str(), color.y);
            WriteFixedFloatValue(path, section, z.c_str(), color.z);
            WriteFixedFloatValue(path, section, w.c_str(), color.w);
        }

        bool SectionExists(const IniFile& ini, const char* section)
        {
            return ini.sections.find(IniFile::Normalize(section)) != ini.sections.end();
        }

        bool KeyExists(const IniFile& ini, const char* section, const char* key)
        {
            std::string value;
            return ini.TryGet(section, key, value);
        }

        TargetVisibilityMode ReadTargetVisibilityMode(const IniFile& ini,
                                                      const char* section,
                                                      const char* key,
                                                      const char* legacyKey,
                                                      bool legacyDefault)
        {
            if (KeyExists(ini, section, key))
                return ClampTargetVisibilityMode(ReadInt(
                    ini, section, key,
                    static_cast<int>(TargetVisibilityFromLegacyIgnoreInvisible(legacyDefault))));
            return TargetVisibilityFromLegacyIgnoreInvisible(
                ReadBool(ini, section, legacyKey, legacyDefault));
        }

        float LegacyHitboxRadiusToScalePercent(float radius)
        {
            if (!std::isfinite(radius))
                return kDefaultHitboxScalePercent;
            if (radius > 5.0f)
                return ClampHitboxScalePercent(radius);
            if (radius <= 0.0f)
                return kMinHitboxScalePercent;
            return ClampHitboxScalePercent((radius / kLegacyDefaultHitboxRadius) * 100.0f);
        }

        float ReadHitboxScaleCompat(const IniFile& ini,
                                    const char* section,
                                    const char* scaleKey,
                                    const char* legacyRadiusKey,
                                    float def)
        {
            if (KeyExists(ini, section, scaleKey))
                return ClampHitboxScalePercent(ReadFixedFloat(ini, section, scaleKey, def));
            if (KeyExists(ini, section, legacyRadiusKey)) {
                const float legacyRadius = ReadFixedFloat(
                    ini,
                    section,
                    legacyRadiusKey,
                    kLegacyDefaultHitboxRadius);
                return LegacyHitboxRadiusToScalePercent(legacyRadius);
            }

            LogDefault(section, scaleKey, ToText(def));
            return ClampHitboxScalePercent(def);
        }

        HeroPresetStore& PresetStore(HeroPresetSlotKind kind)
        {
            return kind == HeroPresetSlotKind::Aim ? heroAimPresets : heroTriggerPresets;
        }

        const HeroPresetStore& PresetStoreConst(HeroPresetSlotKind kind)
        {
            return kind == HeroPresetSlotKind::Aim ? heroAimPresets : heroTriggerPresets;
        }

        int ClampHeroPresetSlotIndex(int slotIndex)
        {
            return std::clamp(slotIndex, 0, kHeroPresetSlotCount - 1);
        }

        std::string DefaultHeroSlotName(int slotIndex)
        {
            const int clampedSlotIndex = ClampHeroPresetSlotIndex(slotIndex);
            return std::string("Slot ") + std::to_string(clampedSlotIndex + 1);
        }

        bool IsNumberedDefaultHeroSlotName(const std::string& name)
        {
            static constexpr const char* kPrefix = "Slot ";
            if (name.rfind(kPrefix, 0) != 0)
                return false;

            const std::string number = name.substr(std::char_traits<char>::length(kPrefix));
            if (number.empty())
                return false;

            return std::all_of(number.begin(), number.end(),
                [](unsigned char ch) { return std::isdigit(ch) != 0; });
        }

        std::string NormalizeHeroSlotName(const std::string& name, int slotIndex)
        {
            const std::string trimmed = IniFile::Trim(name);
            if (trimmed.empty() || trimmed == "Preset" || IsNumberedDefaultHeroSlotName(trimmed))
                return DefaultHeroSlotName(slotIndex);
            static constexpr const char* kLegacyActionSlotNames[] = {
                "Primary Fire",
                "Secondary Fire",
                "Scoped",
                "Unscoped",
                "Ability 1",
                "Ability 2 / Ability 3",
                "Ultimate"
            };
            const int clampedSlotIndex = ClampHeroPresetSlotIndex(slotIndex);
            constexpr int legacyNameCount =
                static_cast<int>(sizeof(kLegacyActionSlotNames) / sizeof(kLegacyActionSlotNames[0]));
            for (int legacyIndex = 0; legacyIndex < legacyNameCount; ++legacyIndex) {
                if (trimmed == kLegacyActionSlotNames[legacyIndex])
                    return DefaultHeroSlotName(clampedSlotIndex);
            }
            return trimmed;
        }

        std::string HeroPresetSectionName(const char* presetName)
        {
            return std::string("Hero_") + (presetName ? presetName : "Unknown");
        }

        std::string HeroPresetSlotSectionName(const char* presetName, int slotIndex)
        {
            return HeroPresetSectionName(presetName) + "_" +
                std::to_string(ClampHeroPresetSlotIndex(slotIndex) + 1);
        }

        const char* HeroPresetKindSectionToken(HeroPresetSlotKind kind)
        {
            return kind == HeroPresetSlotKind::Aim ? "Aim" : "Trigger";
        }

        std::string HeroPresetSlotSectionName(const char* presetName, HeroPresetSlotKind kind, int slotIndex)
        {
            return HeroPresetSectionName(presetName) + "_" +
                HeroPresetKindSectionToken(kind) + "_" +
                std::to_string(ClampHeroPresetSlotIndex(slotIndex) + 1);
        }

        std::string HeroPresetSectionName(uint64_t heroId)
        {
            for (const HeroPresetDefinition& def : kHeroPresetDefinitions) {
                if (def.heroId == heroId)
                    return HeroPresetSectionName(def.presetName);
            }
            return std::string("Hero_") + std::to_string(heroId);
        }

        std::string HeroPresetSlotSectionName(uint64_t heroId, int slotIndex)
        {
            return HeroPresetSectionName(heroId) + "_" +
                std::to_string(ClampHeroPresetSlotIndex(slotIndex) + 1);
        }

        std::string HeroPresetSlotSectionName(uint64_t heroId, HeroPresetSlotKind kind, int slotIndex)
        {
            return HeroPresetSectionName(heroId) + "_" +
                HeroPresetKindSectionToken(kind) + "_" +
                std::to_string(ClampHeroPresetSlotIndex(slotIndex) + 1);
        }

        int LegacyPresetBoneToAimBone(int presetBone)
        {
            if (presetBone == 0) return kAimBoneHead;
            if (presetBone == 1) return kAimBoneNeck;
            return kAimBoneChest;
        }

        SkeletonBoneMask AimBoneMaskFromLegacy(int configuredBone, bool autoBone)
        {
            if (autoBone) {
                return kSkeletonBoneHead |
                    kSkeletonBoneNeck |
                    kSkeletonBoneChest;
            }

            switch (NormalizeAimBone(configuredBone)) {
            case kAimBoneChest: return kSkeletonBoneChest;
            case kAimBoneNeck: return kSkeletonBoneNeck;
            case kAimBoneHead:
            default: return kSkeletonBoneHead;
            }
        }

        int MaxActivationKeyIndex()
        {
            // Trigger, ally and skill editors still use the fixed legacy
            // catalogue.  Only Aim Slot activation keys may carry a captured
            // VK encoded above that catalogue.
            return OW::Labels::kAimActivationKeyNoneIndex;
        }

        int MaxAimActivationKeyIndex()
        {
            return OW::Labels::kAimActivationKeyCustomMax;
        }

        std::vector<int> HeroWeaponActions(uint64_t heroId)
        {
            std::vector<int> actions;
            if (heroId == 0)
                return actions;

            for (const WeaponSpec* spec = WeaponSpecsBegin(); spec != WeaponSpecsEnd(); ++spec) {
                if (spec->heroId != heroId ||
                    spec->action < 0 ||
                    spec->action >= OW::Labels::AttackActionCount())
                    continue;

                if (std::find(actions.begin(), actions.end(), spec->action) == actions.end())
                    actions.push_back(spec->action);
            }
            return actions;
        }

        bool IsHeroWeaponActionValid(uint64_t heroId, int action)
        {
            if (action < 0 || action >= OW::Labels::AttackActionCount())
                return false;
            if (heroId == 0)
                return true;

            const std::vector<int> actions = HeroWeaponActions(heroId);
            if (actions.empty())
                return true;

            return std::find(actions.begin(), actions.end(), action) != actions.end();
        }

        int DefaultHeroWeaponAction(uint64_t heroId)
        {
            const std::vector<int> actions = HeroWeaponActions(heroId);
            return actions.empty() ? 0 : actions.front();
        }

        int NormalizeHeroWeaponAction(uint64_t heroId, int action)
        {
            if (IsHeroWeaponActionValid(heroId, action))
                return std::clamp(action, 0, OW::Labels::AttackActionCount() - 1);
            return DefaultHeroWeaponAction(heroId);
        }

        int DefaultAimActivationKeyForAction(int action)
        {
            switch (action) {
            case 1: // Secondary Fire
            case 2: // Scoped
                return 0; // Right Mouse
            default:
                return 1; // Left Mouse
            }
        }

        int DefaultTriggerActivationKeyForAction(int action)
        {
            switch (action) {
            case 1: // Secondary Fire
            case 2: // Scoped
                return 3; // Mouse 5
            default:
                return 2; // Mouse 4
            }
        }

        std::string BasicHeroSlotName(uint64_t heroId, int action, int slotIndex)
        {
            if (action >= 0 && action < OW::Labels::AttackActionCount())
                return OW::AttackActionCompactNameForHero(heroId, action);
            return DefaultHeroSlotName(slotIndex);
        }

        enum : int {
            kActionPrimary = 0,
            kActionSecondary = 1,
            kActionScoped = 2,
        };

        enum : int {
            kKeyRightMouse = 0,
            kKeyLeftMouse = 1,
            kKeyMouse4 = 2,
            kKeyMouse5 = 3,
        };

        enum : int {
            kTargetEnemies = 0,
            kTargetAllies = 1,
        };

        constexpr int kFirePolicyAuto = -1;
        constexpr float kDocumentedUnsetFloat = -1.0f;
        constexpr float kTrackingDefaultDeadzonePx = 7.0f;

        struct DocumentedAimSlotSpec {
            const char* name = "Primary";
            int action = kActionPrimary;
            int aimBehavior = kAimBehaviorTracking;
            int key = kKeyLeftMouse;
            bool enabled = true;
            AimScopeRequirement scopeRequirement = AimScopeRequirement::All;
            int firePolicy = kFirePolicyAuto;
            bool requireActionHeld = false;
            int targetTeam = kTargetEnemies;
            float minDistance = kDocumentedUnsetFloat;
            float maxDistance = kDocumentedUnsetFloat;
            float maxAimTime = kDocumentedUnsetFloat;
            float smooth = kDocumentedUnsetFloat;
        };

        struct DocumentedTriggerSlotSpec {
            const char* name = "Primary Trigger";
            int action = kActionPrimary;
            int key = kKeyMouse4;
            bool enabled = true;
            int targetTeam = kTargetEnemies;
            bool chargeAware = false;
            float minCharge = 30.0f;
        };

        DocumentedAimSlotSpec AimSlot(const char* name,
                                      int action,
                                      int behavior,
                                      int key,
                                      bool enabled = true)
        {
            DocumentedAimSlotSpec spec{};
            spec.name = name;
            spec.action = action;
            spec.aimBehavior = behavior;
            spec.key = key;
            spec.enabled = enabled;
            return spec;
        }

        DocumentedAimSlotSpec DisabledAimSlot(const char* name = "No Aim")
        {
            DocumentedAimSlotSpec spec = AimSlot(name, kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse, false);
            spec.firePolicy = static_cast<int>(OW::FirePolicyType::ManualOnly);
            return spec;
        }

        DocumentedAimSlotSpec ScopedAimSlot(const char* name,
                                            int behavior,
                                            int key,
                                            bool enabled = true)
        {
            DocumentedAimSlotSpec spec = AimSlot(
                name,
                kActionScoped,
                behavior,
                key,
                enabled);
            spec.scopeRequirement = AimScopeRequirement::ScopedOnly;
            return spec;
        }

        DocumentedTriggerSlotSpec TriggerSlot(const char* name,
                                              int action,
                                              int key,
                                              bool enabled = true)
        {
            DocumentedTriggerSlotSpec spec{};
            spec.name = name;
            spec.action = action;
            spec.key = key;
            spec.enabled = enabled;
            return spec;
        }

        DocumentedTriggerSlotSpec DisabledTriggerSlot(const char* name = "No Trigger")
        {
            return TriggerSlot(name, kActionPrimary, kKeyMouse4, false);
        }

        std::vector<DocumentedAimSlotSpec> DocumentedAimSlotSpecs(uint64_t heroId)
        {
            switch (heroId) {
            case static_cast<uint64_t>(OW::eHero::HERO_REAPER):
                return { AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse) };
            case static_cast<uint64_t>(OW::eHero::HERO_TRACER): {
                auto primary = AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse);
                primary.maxDistance = 25.0f;
                return { primary };
            }
            case static_cast<uint64_t>(OW::eHero::HERO_MERCY):
            case static_cast<uint64_t>(OW::eHero::HERO_REINHARDT):
            case static_cast<uint64_t>(OW::eHero::HERO_MOIRA):
            case static_cast<uint64_t>(OW::eHero::HERO_WUYANG):
            case static_cast<uint64_t>(OW::eHero::HERO_JETPACKCAT):
                return { DisabledAimSlot() };
            case static_cast<uint64_t>(OW::eHero::HERO_HANJO):
                return { AimSlot("Primary Hanzo Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5) };
            case static_cast<uint64_t>(OW::eHero::HERO_TORBJORN):
                return {
                    AimSlot("Primary Flick", kActionPrimary, kAimBehaviorFlick, kKeyLeftMouse),
                    AimSlot("Secondary Tracking", kActionSecondary, kAimBehaviorTracking, kKeyRightMouse),
                    AimSlot("Turret Primary", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse, false),
                    AimSlot("Turret Secondary", kActionSecondary, kAimBehaviorTracking, kKeyRightMouse, false),
                };
            case static_cast<uint64_t>(OW::eHero::HERO_PHARAH):
                return { AimSlot("Primary Flick", kActionPrimary, kAimBehaviorFlick, kKeyLeftMouse) };
            case static_cast<uint64_t>(OW::eHero::HERO_WINSTON):
                return { AimSlot("Secondary Flick", kActionSecondary, kAimBehaviorFlick, kKeyRightMouse) };
            case static_cast<uint64_t>(OW::eHero::HERO_WIDOWMAKER): {
                auto scopedTrack = ScopedAimSlot("Scoped Tracking", kAimBehaviorTracking, kKeyRightMouse);
                scopedTrack.firePolicy = static_cast<int>(OW::FirePolicyType::ManualOnly);
                scopedTrack.maxAimTime = 30.0f;
                auto fastFlick = ScopedAimSlot("Scoped Fast Flick", kAimBehaviorFlick, kKeyMouse4);
                fastFlick.smooth = 100.0f;
                return {
                    AimSlot("Unscoped Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse),
                    scopedTrack,
                    ScopedAimSlot("Scoped Flick", kAimBehaviorFlick, kKeyMouse5),
                    fastFlick,
                };
            }
            case static_cast<uint64_t>(OW::eHero::HERO_BASTION):
                return { AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse) };
            case static_cast<uint64_t>(OW::eHero::HERO_SYMMETRA):
                return {
                    AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse),
                    AimSlot("Secondary Flick", kActionSecondary, kAimBehaviorFlick, kKeyRightMouse),
                };
            case static_cast<uint64_t>(OW::eHero::HERO_ZENYATTA):
                return {
                    AimSlot("Primary Flick", kActionPrimary, kAimBehaviorFlick, kKeyLeftMouse),
                    AimSlot("Secondary Flick", kActionSecondary, kAimBehaviorFlick, kKeyRightMouse),
                };
            case static_cast<uint64_t>(OW::eHero::HERO_GENJI):
                return { AimSlot("Secondary Tracking", kActionSecondary, kAimBehaviorTracking, kKeyRightMouse) };
            case static_cast<uint64_t>(OW::eHero::HERO_ROADHOG): {
                auto primary = AimSlot("Primary Close Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5);
                primary.maxDistance = 15.0f;
                auto secondary = AimSlot("Secondary Far Flick", kActionSecondary, kAimBehaviorFlick, kKeyMouse5);
                secondary.minDistance = 15.0f;
                return { primary, secondary };
            }
            case static_cast<uint64_t>(OW::eHero::HERO_MCCREE):
                return {
                    AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse),
                    AimSlot("Primary Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5),
                    AimSlot("Secondary Tracking", kActionSecondary, kAimBehaviorTracking, kKeyRightMouse),
                };
            case static_cast<uint64_t>(OW::eHero::HERO_JUNKRAT):
                return { AimSlot("Primary Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5) };
            case static_cast<uint64_t>(OW::eHero::HERO_DOOMFIST): {
                auto secondary = AimSlot("Secondary Flick", kActionSecondary, kAimBehaviorFlick, kKeyMouse5);
                secondary.firePolicy = static_cast<int>(OW::FirePolicyType::ManualOnly);
                secondary.requireActionHeld = false;
                return {
                    AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse),
                    secondary,
                };
            }
            case static_cast<uint64_t>(OW::eHero::HERO_ORISA): {
                auto secondary = AimSlot("Secondary Flick", kActionSecondary, kAimBehaviorFlick, kKeyMouse5);
                secondary.firePolicy = static_cast<int>(OW::FirePolicyType::ManualOnly);
                secondary.requireActionHeld = false;
                return {
                    AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse),
                    secondary,
                };
            }
            case static_cast<uint64_t>(OW::eHero::HERO_ZARYA):
            case static_cast<uint64_t>(OW::eHero::HERO_SOLDIER76):
            case static_cast<uint64_t>(OW::eHero::HERO_LUCIO):
            case static_cast<uint64_t>(OW::eHero::HERO_DVA):
            case static_cast<uint64_t>(OW::eHero::HERO_SOMBRA):
            case static_cast<uint64_t>(OW::eHero::HERO_WRECKINGBALL):
            case static_cast<uint64_t>(OW::eHero::HERO_BAPTISTE):
            case static_cast<uint64_t>(OW::eHero::HERO_RAMATTRA):
            case static_cast<uint64_t>(OW::eHero::HERO_LIFEWEAVER):
            case static_cast<uint64_t>(OW::eHero::HERO_HAZARD):
            case static_cast<uint64_t>(OW::eHero::HERO_JUNO):
                return { AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse) };
            case static_cast<uint64_t>(OW::eHero::HERO_SOJOURN):
                return {
                    AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse),
                    AimSlot("Secondary Flick", kActionSecondary, kAimBehaviorFlick, kKeyMouse5),
                };
            case static_cast<uint64_t>(OW::eHero::HERO_MEI):
                return { AimSlot("Secondary Flick", kActionSecondary, kAimBehaviorFlick, kKeyMouse5) };
            case static_cast<uint64_t>(OW::eHero::HERO_ANA): {
                auto scopedTrack = ScopedAimSlot("Scoped Tracking", kAimBehaviorTracking, kKeyRightMouse);
                scopedTrack.firePolicy = static_cast<int>(OW::FirePolicyType::ManualOnly);
                scopedTrack.maxAimTime = 30.0f;
                return {
                    AimSlot("Unscoped Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5),
                    ScopedAimSlot("Scoped Flick", kAimBehaviorFlick, kKeyMouse5),
                    scopedTrack,
                };
            }
            case static_cast<uint64_t>(OW::eHero::HERO_BRIGITTE):
                return { DisabledAimSlot() };
            case static_cast<uint64_t>(OW::eHero::HERO_ASHE):
                return {
                    AimSlot("Unscoped Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5),
                    ScopedAimSlot("Scoped Flick", kAimBehaviorFlick, kKeyMouse5),
                };
            case static_cast<uint64_t>(OW::eHero::HERO_ECHO):
                return {
                    AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse),
                    AimSlot("Primary Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5),
                };
            case static_cast<uint64_t>(OW::eHero::HERO_JUNKERQUEEN):
            case static_cast<uint64_t>(OW::eHero::HERO_ILLARI):
                return { DisabledAimSlot() };
            case static_cast<uint64_t>(OW::eHero::HERO_SIGMA):
                return { AimSlot("Primary Flick", kActionPrimary, kAimBehaviorFlick, kKeyLeftMouse) };
            case static_cast<uint64_t>(OW::eHero::HERO_MAUGA):
                return { AimSlot("Secondary Tracking", kActionSecondary, kAimBehaviorTracking, kKeyRightMouse) };
            case static_cast<uint64_t>(OW::eHero::HERO_FREJA):
                return {
                    AimSlot("Unscoped Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse),
                    ScopedAimSlot("Scoped Flick", kAimBehaviorFlick, kKeyMouse5),
                };
            case static_cast<uint64_t>(OW::eHero::HERO_EMRE):
                return { AimSlot("All Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5) };
            case static_cast<uint64_t>(OW::eHero::HERO_SIERRA):
                return { AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse) };
            case static_cast<uint64_t>(OW::eHero::HERO_VENTURE):
                return { AimSlot("Primary Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5) };
            default:
                return {};
            }
        }

        std::vector<DocumentedAimSlotSpec> LegacyAimScopeLayoutSpecsV13(uint64_t heroId)
        {
            switch (heroId) {
            case static_cast<uint64_t>(OW::eHero::HERO_ASHE):
                return { AimSlot("Unscoped Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5) };
            case static_cast<uint64_t>(OW::eHero::HERO_EMRE):
                return {
                    AimSlot("Unscoped Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5),
                    AimSlot("Scoped Flick", kActionScoped, kAimBehaviorFlick, kKeyMouse5),
                };
            default:
                return {};
            }
        }

        std::vector<DocumentedTriggerSlotSpec> DocumentedTriggerSlotSpecs(uint64_t heroId)
        {
            switch (heroId) {
            case static_cast<uint64_t>(OW::eHero::HERO_KIRIKO):
                return {};
            case static_cast<uint64_t>(OW::eHero::HERO_REAPER):
                return { TriggerSlot("Primary Trigger", kActionPrimary, kKeyMouse4) };
            case static_cast<uint64_t>(OW::eHero::HERO_HANJO): {
                auto trigger = TriggerSlot("Primary Trigger", kActionPrimary, kKeyMouse4);
                trigger.chargeAware = true;
                trigger.minCharge = 65.0f;
                return { trigger };
            }
            case static_cast<uint64_t>(OW::eHero::HERO_WIDOWMAKER):
                return { TriggerSlot("Scoped Trigger", kActionScoped, kKeyMouse5) };
            case static_cast<uint64_t>(OW::eHero::HERO_ANA): {
                auto trigger = TriggerSlot("Allies Trigger", kActionPrimary, kKeyMouse4);
                trigger.targetTeam = kTargetAllies;
                return { trigger };
            }
            case static_cast<uint64_t>(OW::eHero::HERO_JUNKERQUEEN):
                return { TriggerSlot("Primary Trigger", kActionPrimary, kKeyMouse4) };
            case static_cast<uint64_t>(OW::eHero::HERO_ILLARI):
                return { TriggerSlot("Primary Trigger", kActionPrimary, kKeyMouse4) };
            default: {
                const std::vector<DocumentedAimSlotSpec> aimSpecs = DocumentedAimSlotSpecs(heroId);
                return aimSpecs.empty() ? std::vector<DocumentedTriggerSlotSpec>{}
                    : std::vector<DocumentedTriggerSlotSpec>{ DisabledTriggerSlot() };
            }
            }
        }

        int DefaultDocumentedFirePolicy(uint64_t heroId, int action, int behavior)
        {
            (void)heroId;
            (void)action;
            return static_cast<int>(OW::DefaultFirePolicyForBehavior(
                OW::ClampAimBehavior(behavior)));
        }

        void DeriveLegacyFireFlagsFromPolicy(int firePolicy,
                                             bool& keepFiring,
                                             bool& autoshot)
        {
            const OW::FirePolicyType policy = OW::ClampFirePolicy(firePolicy);
            keepFiring = policy == OW::FirePolicyType::TrackingWithHold ||
                policy == OW::FirePolicyType::KeepFiring;
            autoshot = policy != OW::FirePolicyType::ManualOnly &&
                policy != OW::FirePolicyType::TrackingWithHold &&
                policy != OW::FirePolicyType::KeepFiring;
        }

        int ResolveFirePolicyWithLegacyFallback(int currentPolicy,
                                                int behavior,
                                                bool hasFirePolicy,
                                                bool hasKeepFiring,
                                                bool keepFiring,
                                                bool hasAutoshot,
                                                bool autoshot)
        {
            if (hasFirePolicy)
                return currentPolicy;
            if (hasKeepFiring && hasAutoshot && !keepFiring && !autoshot)
                return static_cast<int>(OW::FirePolicyType::ManualOnly);
            if (hasKeepFiring || hasAutoshot) {
                if (keepFiring)
                    return static_cast<int>(OW::FirePolicyType::KeepFiring);
                if (autoshot)
                    return static_cast<int>(OW::FirePolicyType::SingleShot);
                return static_cast<int>(OW::DefaultFirePolicyForBehavior(
                    OW::ClampAimBehavior(behavior)));
            }
            return currentPolicy == static_cast<int>(OW::FirePolicyType::ManualOnly)
                ? static_cast<int>(OW::DefaultFirePolicyForBehavior(
                    OW::ClampAimBehavior(behavior)))
                : currentPolicy;
        }

        HeroPreset MakeDocumentedAimPreset(uint64_t heroId,
                                           const HeroPreset& basePreset,
                                           const DocumentedAimSlotSpec& spec)
        {
            HeroPreset preset = basePreset;
            preset.trigger.action = NormalizeHeroWeaponAction(heroId, spec.action);
            preset.key = std::clamp(spec.key, 0, MaxAimActivationKeyIndex());
            preset.aimBehavior = ClampAimBehaviorIndex(spec.aimBehavior);
            preset.aimMode = IsTrackingBehavior(preset.aimBehavior) ? 0 : 1;
            const int defaultModeId = DefaultAimBehaviorPresetId(preset.aimBehavior);
            const AimBehaviorPreset* defaultMode = FindAimBehaviorPreset(defaultModeId);
            const size_t behaviorIdx = static_cast<size_t>(preset.aimBehavior);
            if (preset.aimBehavior != ClampAimBehaviorIndex(basePreset.aimBehavior)) {
                preset.aimBehaviorPresetId = defaultMode ? defaultMode->id : -1;
                preset.resolvedModeId = preset.aimBehaviorPresetId;
                preset.behaviorConfigs.clear();
                preset.modeConfigVersion = 0;
                preset.baseSpeed = defaultMode ? defaultMode->baseSpeed : aimBehaviorBaseSpeed[behaviorIdx];
                preset.startLimiter = defaultMode ? defaultMode->startLimiter : aimBehaviorStartLimiterProfiles[behaviorIdx];
                preset.moveSplitEnabled = defaultMode ? defaultMode->moveSplitEnabled : aimBehaviorMoveSplitEnabled[behaviorIdx];
                preset.moveSplitMaxPixels = defaultMode ? defaultMode->moveSplitMaxPixels : aimBehaviorMoveSplitMaxPixels[behaviorIdx];
                preset.moveSplitDelayUs = defaultMode ? defaultMode->moveSplitDelayUs : aimBehaviorMoveSplitDelayUs[behaviorIdx];
                if (defaultMode) {
                    preset.aimMethod = defaultMode->method;
                    preset.aimPlan.motion = defaultMode->motion;
                }
            }
            preset.firePolicy = spec.firePolicy >= 0
                ? spec.firePolicy
                : DefaultDocumentedFirePolicy(heroId, preset.trigger.action, preset.aimBehavior);
            DeriveLegacyFireFlagsFromPolicy(
                preset.firePolicy,
                preset.keepFiring,
                preset.autoshot);
            preset.requireActionHeld = spec.requireActionHeld;
            preset.targetTeam = spec.targetTeam;
            preset.trackingDeadzone = UsesTrackingDeadzone(preset.aimBehavior)
                ? kTrackingDefaultDeadzonePx
                : basePreset.trackingDeadzone;
            if (spec.minDistance >= 0.0f)
                preset.minDistance = spec.minDistance;
            if (spec.maxDistance >= 0.0f)
                preset.maxDistance = spec.maxDistance;
            if (spec.maxAimTime >= 0.0f)
                preset.maxAimTime = spec.maxAimTime;
            if (spec.smooth >= 0.0f)
                preset.smooth = spec.smooth;
            if (heroId == static_cast<uint64_t>(OW::eHero::HERO_SOJOURN))
                preset.maxCharge = 150.0f;
            return ValidateHeroPresetValueForHero(heroId, preset);
        }

        HeroPreset MakeDocumentedTriggerPreset(uint64_t heroId,
                                               const HeroPreset& basePreset,
                                               const DocumentedTriggerSlotSpec& spec)
        {
            HeroPreset preset = basePreset;
            preset.targetTeam = spec.targetTeam;
            preset.trigger.enabled = spec.enabled;
            preset.trigger.action = NormalizeHeroWeaponAction(heroId, spec.action);
            preset.trigger.key = std::clamp(spec.key, 0, MaxActivationKeyIndex());
            preset.trigger.mode = 0;
            preset.trigger.chargeAware = spec.chargeAware;
            preset.trigger.minCharge = spec.minCharge;
            if (heroId == static_cast<uint64_t>(OW::eHero::HERO_SOJOURN)) {
                preset.maxCharge = 150.0f;
                preset.trigger.maxCharge = 150.0f;
            }
            return ValidateHeroPresetValueForHero(heroId, preset);
        }

        TriggerPreset ValidateTriggerPresetValue(TriggerPreset preset)
        {
            if (!std::isfinite(preset.shotInterval)) preset.shotInterval = 0.0f;
            if (!std::isfinite(preset.minCharge)) preset.minCharge = 30.0f;
            if (!std::isfinite(preset.maxCharge)) preset.maxCharge = 100.0f;

            preset.action = std::clamp(preset.action, 0, 7);
            preset.mode = std::clamp(preset.mode, 0, 2);
            preset.key = std::clamp(preset.key, 0, MaxAimActivationKeyIndex());
            if (preset.mode == 2)
                preset.key = OW::Labels::kAimActivationKeyNoneIndex;
            preset.shotInterval = std::clamp(preset.shotInterval, 0.0f, 100.0f);
            preset.minCharge = std::clamp(preset.minCharge, 0.0f, 150.0f);
            preset.maxCharge = std::clamp(preset.maxCharge, preset.minCharge, 150.0f);
            preset.boneMask = NormalizeTriggerBoneMask(preset.boneMask);
            return preset;
        }

        HeroPreset ValidateHeroPresetValue(HeroPreset preset)
        {
            if (!std::isfinite(preset.fov)) preset.fov = kDefaultFovDeg;
            if (!std::isfinite(preset.smooth)) preset.smooth = 20.0f;
            if (!std::isfinite(preset.hitbox)) preset.hitbox = kDefaultHitboxScalePercent;
            if (!std::isfinite(preset.pidP)) preset.pidP = 0.5f;
            if (!std::isfinite(preset.pidI)) preset.pidI = 0.01f;
            if (!std::isfinite(preset.pidD)) preset.pidD = 0.1f;
            if (!std::isfinite(preset.pidMaxIntegral)) preset.pidMaxIntegral = 10.0f;
            if (!std::isfinite(preset.pidDeadzone)) preset.pidDeadzone = 1.0f;
            if (!std::isfinite(preset.bezierCurvature)) preset.bezierCurvature = 0.5f;
            if (!std::isfinite(preset.bezierSpeed)) preset.bezierSpeed = 50.0f;
            if (!std::isfinite(preset.maxHeadDistance)) preset.maxHeadDistance = 100.0f;
            if (!std::isfinite(preset.stickiness)) preset.stickiness = 100.0f;
            if (!std::isfinite(preset.pitchScale)) preset.pitchScale = 1.0f;
            if (!std::isfinite(preset.maxAimTime)) preset.maxAimTime = 100.0f;
            if (!std::isfinite(preset.minCharge)) preset.minCharge = 5.0f;
            if (!std::isfinite(preset.maxCharge)) preset.maxCharge = 100.0f;
            if (!std::isfinite(preset.lockTime)) preset.lockTime = 20.0f;
            if (!std::isfinite(preset.maxDistance)) preset.maxDistance = 100.0f;
            if (!std::isfinite(preset.minDistance)) preset.minDistance = 0.0f;
            if (!std::isfinite(preset.maxTargetSpeedMps)) preset.maxTargetSpeedMps = 0.0f;
            if (!std::isfinite(preset.trackingDeadzone)) preset.trackingDeadzone = 0.0f;
            if (!std::isfinite(preset.flickShotClampMs)) preset.flickShotClampMs = 0.0f;
            if (!std::isfinite(preset.flickPostFireDelayMs)) preset.flickPostFireDelayMs = 0.0f;
            if (!std::isfinite(preset.magneticShotIntervalMs)) preset.magneticShotIntervalMs = 0.0f;
            if (!std::isfinite(preset.magneticPostFirePauseMs)) preset.magneticPostFirePauseMs = 35.0f;
            if (!std::isfinite(preset.magneticRecoveryMs)) preset.magneticRecoveryMs = 90.0f;
            if (!std::isfinite(preset.magneticPostFireYawScale)) preset.magneticPostFireYawScale = 0.35f;
            if (!std::isfinite(preset.magneticPostFirePitchScale)) preset.magneticPostFirePitchScale = 0.0f;
            if (!std::isfinite(preset.magneticPreFireBoostWindowMs)) preset.magneticPreFireBoostWindowMs = 45.0f;
            if (!std::isfinite(preset.magneticPreFireBoostScale)) preset.magneticPreFireBoostScale = 1.35f;
            if (!std::isfinite(preset.fovEntryPredictionMs)) preset.fovEntryPredictionMs = 60.0f;
            if (!std::isfinite(preset.fovEntryMaxOutsideDeg)) preset.fovEntryMaxOutsideDeg = 1.5f;
            if (!std::isfinite(preset.flickTrajectoryWaitMs)) preset.flickTrajectoryWaitMs = 120.0f;
            if (!std::isfinite(preset.flickTrajectoryApexWindowMs)) preset.flickTrajectoryApexWindowMs = 60.0f;
            if (!std::isfinite(preset.flick2ndBoxPadding)) preset.flick2ndBoxPadding = 8.0f;
            if (!std::isfinite(preset.flick2ndInnerRadius)) preset.flick2ndInnerRadius = 34.0f;
            if (!std::isfinite(preset.flick2ndInnerSmoothScale)) preset.flick2ndInnerSmoothScale = 0.55f;

            preset.fov = ClampFovDeg(preset.fov);
            preset.fovMode = ClampFovMode(preset.fovMode);
            preset.dynamicFovPresetId = preset.fovMode == kFovModeDynamicPreset
                ? ClampDynamicFovPresetId(preset.dynamicFovPresetId)
                : -1;
            if (preset.fovMode == kFovModeDynamicPreset && preset.dynamicFovPresetId < 0)
                preset.fovMode = kFovModeFixed;
            preset.smooth = std::clamp(preset.smooth, 0.0f, 100.0f);
            preset.bone = NormalizeAimBone(preset.bone);
            preset.aimBoneMask = NormalizeSkeletonBoneMask(preset.aimBoneMask);
            preset.boneSelectionMode = std::clamp(preset.boneSelectionMode, 0, 2);
            preset.preferredBone = NormalizeAimBone(preset.preferredBone);
            preset.aimPriority = static_cast<int>(ClampAimPriority(preset.aimPriority));
            preset.hitAcceptance = static_cast<int>(ClampHitAcceptance(preset.hitAcceptance));
            preset.barrierPolicy = static_cast<int>(ClampBarrierPolicy(preset.barrierPolicy));
            preset.roleUtilityMode = static_cast<int>(ClampRoleUtilityMode(preset.roleUtilityMode));
            preset.hitbox = ClampHitboxScalePercent(preset.hitbox);
            preset.aimMode = std::clamp(preset.aimMode, 0, 1);
            if (preset.aimMode == 1 && preset.aimBehavior == 0)
                preset.aimBehavior = kAimBehaviorFlick;
            preset.aimBehavior = ClampAimBehaviorIndex(preset.aimBehavior);
            preset.aimBehaviorPresetId = ClampAimBehaviorPresetId(preset.aimBehaviorPresetId);
            preset.aimMode = IsTrackingBehavior(preset.aimBehavior) ? 0 : 1;
            preset.aimMethod = ClampAimMethodIndex(preset.aimMethod);
            preset.smoothType = std::clamp(preset.smoothType, 0, 2);
            preset.pidP = std::clamp(preset.pidP, 0.0f, 2.0f);
            preset.pidI = std::clamp(preset.pidI, 0.0f, 0.5f);
            preset.pidD = std::clamp(preset.pidD, 0.0f, 1.0f);
            preset.pidMaxIntegral = std::clamp(preset.pidMaxIntegral, 1.0f, 50.0f);
            preset.pidDeadzone = std::clamp(preset.pidDeadzone, 0.0f, 10.0f);
            preset.bezierControlPoints = std::clamp(preset.bezierControlPoints, 2, 6);
            preset.bezierCurvature = std::clamp(preset.bezierCurvature, 0.0f, 1.0f);
            preset.bezierSpeed = std::clamp(preset.bezierSpeed, 1.0f, 200.0f);
            preset.key = std::clamp(preset.key, 0, MaxAimActivationKeyIndex());
            // The old physical-action gate no longer participates in V2 slot
            // activation.  Keep the key readable for migration, then publish
            // one normalized value so runtime and saved config agree.
            preset.requireActionHeld = false;
            preset.predictionMode = 0;
            preset.predictionAlgorithm = OW::ClampPredictionAlgorithm(preset.predictionAlgorithm);
            preset.prediction = true;
            preset.fovEntryPredictionMs = ClampFovEntryPredictionMs(preset.fovEntryPredictionMs);
            preset.fovEntryMaxOutsideDeg = ClampFovEntryMaxOutsideDeg(preset.fovEntryMaxOutsideDeg);
            preset.firePolicy = std::clamp(preset.firePolicy, 0, 6);
            DeriveLegacyFireFlagsFromPolicy(
                preset.firePolicy,
                preset.keepFiring,
                preset.autoshot);
            preset.maxHeadDistance = std::clamp(preset.maxHeadDistance, 0.0f, 500.0f);
            preset.stickiness = std::clamp(preset.stickiness, 0.0f, 100.0f);
            preset.pitchScale = std::clamp(preset.pitchScale, 0.1f, 3.0f);
            preset.priority = std::clamp(preset.priority, 0, 3);
            AimPlan::Normalize(preset.aimPlan);
            auto known=[](uint64_t h) { return !GameData::IsKnownHeroId(h); };
            std::erase_if(preset.aimPlan.selection.heroes,known);
            for(auto& rule:preset.aimPlan.selection.onlyRules) std::erase_if(rule.heroes,known);
            for(auto& rule:preset.aimPlan.selection.preferRules) std::erase_if(rule.heroes,known);
            for(auto& group:preset.aimPlan.groups) std::erase_if(group.heroes,known);
            preset.allyKey = std::clamp(preset.allyKey,0,OW::Labels::AimActivationKeyCount()-1);
            preset.allyHealthMaxPercent = std::isfinite(preset.allyHealthMaxPercent) ? std::clamp(preset.allyHealthMaxPercent,0.f,100.f) : 100.f;
            preset.allyBoneMask = NormalizeSkeletonBoneMask(preset.allyBoneMask);
            preset.targetTeam = std::clamp(preset.targetTeam, 0, 2);
            preset.maxAimTime = std::clamp(preset.maxAimTime, 0.0f, 100.0f);
            preset.minCharge = std::clamp(preset.minCharge, 0.0f, 150.0f);
            preset.maxCharge = std::clamp(preset.maxCharge, preset.minCharge, 150.0f);
            preset.traceCondition = std::clamp(preset.traceCondition, 0, 2);
            preset.unlockCondition = std::clamp(preset.unlockCondition, 0, 2);
            preset.lockTime = std::clamp(preset.lockTime, 0.0f, 5000.0f);
            preset.maxDistance = std::clamp(preset.maxDistance, 0.0f, 500.0f);
            preset.minDistance = std::clamp(preset.minDistance, 0.0f, 500.0f);
            preset.maxTargetSpeedMps = std::clamp(preset.maxTargetSpeedMps, 0.0f, 250.0f);
            preset.trackingDeadzone = ClampTrackingDeadzonePixels(preset.trackingDeadzone);
            preset.flickShotClampMs = ClampFlickShotClampMs(preset.flickShotClampMs);
            preset.flickPostFireDelayMs = ClampFlickPostFireDelayMs(preset.flickPostFireDelayMs);
            preset.magneticShotIntervalMs = ClampMagneticShotIntervalMs(preset.magneticShotIntervalMs);
            preset.magneticPostFirePauseMs = ClampMagneticTimingMs(preset.magneticPostFirePauseMs, 35.0f);
            preset.magneticRecoveryMs = ClampMagneticTimingMs(preset.magneticRecoveryMs, 90.0f);
            preset.magneticPostFireYawScale = ClampMagneticAxisScale(preset.magneticPostFireYawScale, 0.35f);
            preset.magneticPostFirePitchScale = ClampMagneticAxisScale(preset.magneticPostFirePitchScale, 0.0f);
            preset.magneticPreFireBoostWindowMs = ClampMagneticTimingMs(preset.magneticPreFireBoostWindowMs, 45.0f);
            preset.magneticPreFireBoostScale = ClampMagneticBoostScale(preset.magneticPreFireBoostScale);
            preset.flickTrajectoryWaitMs = ClampTrajectoryWaitMs(preset.flickTrajectoryWaitMs);
            preset.flickTrajectoryApexWindowMs = ClampTrajectoryApexWindowMs(preset.flickTrajectoryApexWindowMs);
            preset.flick2ndBoxPadding = std::clamp(preset.flick2ndBoxPadding, 0.0f, 80.0f);
            preset.flick2ndInnerRadius = std::clamp(preset.flick2ndInnerRadius, 0.0f, 250.0f);
            preset.flick2ndInnerSmoothScale = std::clamp(preset.flick2ndInnerSmoothScale, 0.1f, 1.0f);
            preset.flick2ndInnerMethod = ClampAimMethodOverride(preset.flick2ndInnerMethod);
            preset.trigger = ValidateTriggerPresetValue(preset.trigger);
            ResolveHeroBehaviorMode(preset);
            return preset;
        }

        HeroPreset ValidateHeroPresetValueForHero(uint64_t heroId, HeroPreset preset)
        {
            const bool migrate=preset.releaseConfigVersion==0;
            preset = ValidateHeroPresetValue(preset);
            preset.releaseConfigVersion=1;
            if(migrate && heroId==eHero::HERO_HANJO && UsesFlickFireControls(preset.aimBehavior)) {
                preset.releaseToFire=true;preset.autoCharge=true;
                preset.releaseExecution=1;
                preset.minCharge=(std::max)(preset.minCharge,65.f);
                preset.chargeFallbackMs=(std::clamp)(200.f+preset.minCharge*8.f,250.f,1000.f);
                StoreHeroBehaviorMode(preset);
            }
            preset.trigger.action = NormalizeHeroWeaponAction(heroId, preset.trigger.action);
            if(migrate && heroId!=eHero::HERO_HANJO && UsesFlickFireControls(preset.aimBehavior)) {
                const auto* weapon=OW::ResolveWeaponSpec(heroId,preset.trigger.action);
                if(weapon && weapon->firePolicy.type==OW::FirePolicyType::ChargeRelease) {
                    preset.releaseToFire=true;preset.autoCharge=false;preset.chargeFallbackMs=0;
                    StoreHeroBehaviorMode(preset);
                }
            }
            if (OW::MouseButtonForAttackAction(preset.trigger.action) < 0)
            // The legacy field remains readable for compatibility, but it no
            // longer gates the Aim Slot activation cycle.
            preset.requireActionHeld = false;
            preset.key = std::clamp(preset.key, 0, MaxAimActivationKeyIndex());
            preset.trigger.key = std::clamp(preset.trigger.key, 0, MaxActivationKeyIndex());
            return preset;
        }

        HeroSkillSettings ValidateHeroSkillSettingsValue(HeroSkillSettings settings)
        {
            if (!std::isfinite(settings.healthThreshold)) settings.healthThreshold = 50.0f;
            if (!std::isfinite(settings.enemyHealthThreshold)) settings.enemyHealthThreshold = 50.0f;
            if (!std::isfinite(settings.allyHealthThreshold)) settings.allyHealthThreshold = 50.0f;
            if (!std::isfinite(settings.distance)) settings.distance = 30.0f;
            if (!std::isfinite(settings.cooldown)) settings.cooldown = 0.0f;
            if (!std::isfinite(settings.radius)) settings.radius = 0.0f;
            if (!std::isfinite(settings.meleeRadius)) settings.meleeRadius = 0.35f;
            if (!std::isfinite(settings.meleeHealthPercent)) settings.meleeHealthPercent = 50.0f;
            if (settings.meleeHealthMode < kMeleeAnyHealth || settings.meleeHealthMode > kMeleeHealthAbsolute)
                settings.meleeHealthMode = kMeleeHealthAbsolute;
            settings.meleeHealthPercent = std::clamp(settings.meleeHealthPercent, 0.0f, 100.0f);
            if (!std::isfinite(settings.tracking.smooth)) settings.tracking.smooth = 0.0f;
            if (!std::isfinite(settings.tracking.speedScale)) settings.tracking.speedScale = 100.0f;
            if (!std::isfinite(settings.tracking.fov)) settings.tracking.fov = 0.0f;
            if (!std::isfinite(settings.tracking.hitbox)) settings.tracking.hitbox = 0.0f;
            if (!std::isfinite(settings.sequencePostFirePauseMs)) settings.sequencePostFirePauseMs = 35.0f;
            if (!std::isfinite(settings.sequenceRecoveryMs)) settings.sequenceRecoveryMs = 90.0f;
            if (!std::isfinite(settings.sequencePostFireYawScale)) settings.sequencePostFireYawScale = 0.35f;
            if (!std::isfinite(settings.sequencePostFirePitchScale)) settings.sequencePostFirePitchScale = 0.0f;
            if (!std::isfinite(settings.sequencePreFireBoostWindowMs)) settings.sequencePreFireBoostWindowMs = 45.0f;
            if (!std::isfinite(settings.sequencePreFireBoostScale)) settings.sequencePreFireBoostScale = 1.35f;
            if (!std::isfinite(settings.pitchDownDurationJitter)) settings.pitchDownDurationJitter = 10.0f;
            if (!std::isfinite(settings.pitchDownTargetAngle)) settings.pitchDownTargetAngle = 90.0f;
            if (!std::isfinite(settings.pitchUpOffsetJitter)) settings.pitchUpOffsetJitter = 1.5f;
            if (!std::isfinite(settings.projectileSpeed)) settings.projectileSpeed = 0.0f;
            if (!std::isfinite(settings.projectileRadius)) settings.projectileRadius = 0.0f;
            if (!std::isfinite(settings.preFireDelayMs)) settings.preFireDelayMs = 0.0f;
            if (!std::isfinite(settings.maxAimTimeMs)) settings.maxAimTimeMs = 650.0f;
            if (!std::isfinite(settings.punchMaxHeightAbove)) settings.punchMaxHeightAbove = 2.0f;
            if (!std::isfinite(settings.punchMaxHeightBelow)) settings.punchMaxHeightBelow = 2.0f;
            if (!std::isfinite(settings.punchFullChargeMs)) settings.punchFullChargeMs = 1000.0f;
            if (!std::isfinite(settings.punchMaxHoldMs)) settings.punchMaxHoldMs = 2000.0f;
            if (!std::isfinite(settings.punchReleaseLeadMs)) settings.punchReleaseLeadMs = 80.0f;

            settings.key = std::clamp(settings.key, 0, MaxActivationKeyIndex());
            settings.skillKey = settings.skillKey < 0
                ? settings.key
                : std::clamp(settings.skillKey, 0, MaxActivationKeyIndex());
            settings.healthThreshold = std::clamp(settings.healthThreshold, 0.0f, 500.0f);
            settings.enemyHealthThreshold = std::clamp(settings.enemyHealthThreshold, 0.0f, 500.0f);
            settings.allyHealthThreshold = std::clamp(settings.allyHealthThreshold, 0.0f, 500.0f);
            settings.distance = std::clamp(settings.distance, 0.0f, 100.0f);
            settings.mode = std::clamp(settings.mode, 0, 2);
            settings.cooldown = std::clamp(settings.cooldown, 0.0f, 60.0f);
            // Prediction is a shared V2 runtime capability.  The legacy
            // boolean is retained only as a compatibility projection.
            settings.prediction = true;
            settings.predictionAlgorithm = OW::ClampPredictionAlgorithm(settings.predictionAlgorithm);
            settings.minTargets = std::clamp(settings.minTargets, 1, 8);
            settings.radius = std::clamp(settings.radius, 0.0f, 30.0f);
            if (settings.sequenceSteps.size() > static_cast<size_t>(kMaxHeroSkillSequenceSteps))
                settings.sequenceSteps.resize(static_cast<size_t>(kMaxHeroSkillSequenceSteps));
            for (HeroSkillSequenceStep& step : settings.sequenceSteps) {
                if (!std::isfinite(step.speedScale)) step.speedScale = 1.0f;
                step.buttonMask = std::clamp(step.buttonMask, 0, 7);
                step.durationMs = std::clamp(step.durationMs, 0, 1000);
                step.speedScale = std::clamp(step.speedScale, 0.5f, 2.0f);
                step.jitterMs = std::clamp(step.jitterMs, 0, 50);
            }
            settings.tracking.aimBehavior = ClampAimBehaviorIndex(settings.tracking.aimBehavior);
            settings.tracking.aimBehaviorPresetId = ClampAimBehaviorPresetId(settings.tracking.aimBehaviorPresetId);
            if (const AimBehaviorPreset* behaviorPreset = FindAimBehaviorPreset(settings.tracking.aimBehaviorPresetId))
                settings.tracking.aimBehavior = ClampAimBehaviorIndex(behaviorPreset->behavior);
            settings.tracking.method = ClampAimMethodIndex(settings.tracking.method);
            settings.tracking.smooth = std::clamp(settings.tracking.smooth, 0.0f, 100.0f);
            settings.tracking.speedScale = std::clamp(settings.tracking.speedScale, 0.0f, 100.0f);
            settings.tracking.yawScale = std::clamp(std::isfinite(settings.tracking.yawScale) ? settings.tracking.yawScale : 100.f,0.f,200.f);
            settings.tracking.pitchScale = std::clamp(std::isfinite(settings.tracking.pitchScale) ? settings.tracking.pitchScale : 100.f,0.f,200.f);
            settings.targetPriority = std::clamp(settings.targetPriority, 0, 2);
            settings.assistanceDelayMs = std::clamp(std::isfinite(settings.assistanceDelayMs) ? settings.assistanceDelayMs : 0.0f, 0.0f, 1000.0f);
            float* skillColor = &settings.skillFovColor.x;
            for (int c = 0; c < 4; ++c) skillColor[c] = std::clamp(std::isfinite(skillColor[c]) ? skillColor[c] : 1.0f, 0.0f, 1.0f);
            settings.tracking.fov = ClampFovDeg(settings.tracking.fov);
            settings.tracking.bone = settings.tracking.bone == kAimBoneClosest
                ? kAimBoneClosest
                : NormalizeAimBone(settings.tracking.bone);
            settings.tracking.hitbox = ClampHitboxScalePercent(settings.tracking.hitbox);
            settings.sequencePostFirePauseMs = std::clamp(settings.sequencePostFirePauseMs, 0.0f, 500.0f);
            settings.sequenceRecoveryMs = std::clamp(settings.sequenceRecoveryMs, 0.0f, 1000.0f);
            settings.sequencePostFireYawScale = std::clamp(settings.sequencePostFireYawScale, 0.0f, 1.0f);
            settings.sequencePostFirePitchScale = std::clamp(settings.sequencePostFirePitchScale, 0.0f, 1.0f);
            settings.sequencePreFireBoostWindowMs = std::clamp(settings.sequencePreFireBoostWindowMs, 0.0f, 500.0f);
            settings.sequencePreFireBoostScale = std::clamp(settings.sequencePreFireBoostScale, 1.0f, 3.0f);
            settings.pitchDownDurationMs = std::clamp(settings.pitchDownDurationMs, 20, 100);
            settings.pitchDownDurationJitter = std::clamp(settings.pitchDownDurationJitter, 0.0f, 50.0f);
            settings.pitchDownTargetAngle = std::clamp(settings.pitchDownTargetAngle, 0.0f, 180.0f);
            settings.pitchUpOffsetJitter = std::clamp(settings.pitchUpOffsetJitter, 0.0f, 20.0f);
            settings.fireDelayMs = std::clamp(settings.fireDelayMs, 0, 100);
            settings.jumpKeyCode = std::clamp(settings.jumpKeyCode, 0, 255);
            settings.ammoGuardReserve = std::clamp(settings.ammoGuardReserve, 0, 50);
            settings.zaryaAmmoSource = (settings.zaryaAmmoSource >= kZaryaAmmoLeftHoldEstimate &&
                                        settings.zaryaAmmoSource <= kZaryaAmmoDmaMemory)
                ? settings.zaryaAmmoSource : kZaryaAmmoLeftHoldEstimate;
            settings.zaryaAmmoThreshold = std::clamp(settings.zaryaAmmoThreshold, 1, 100);
            settings.zaryaAmmoJitter = std::clamp(settings.zaryaAmmoJitter, 0, 99);
            settings.projectileSpeed = std::clamp(settings.projectileSpeed, 0.0f, 300.0f);
            settings.projectileRadius = std::clamp(settings.projectileRadius, 0.0f, 2.0f);
            settings.preFireDelayMs = std::clamp(settings.preFireDelayMs, 0.0f, 1000.0f);
            settings.maxAimTimeMs = std::clamp(settings.maxAimTimeMs, 0.0f, 5000.0f);
            settings.targetRoleMask &= 7;
            settings.normalThreatMask &= (1 << OW::SkillConditions::kNormalThreats.size())-1;
            settings.projectileThreatMask &= 3;
            settings.moveForwardMs = std::clamp(settings.moveForwardMs,50,1000);
            settings.jumpLeadMs = std::clamp(settings.jumpLeadMs,0,500);
            settings.meleeRadius = std::clamp(settings.meleeRadius, 0.0f, 2.0f);
            settings.punchMaxHeightAbove = std::clamp(settings.punchMaxHeightAbove, 0.0f, 5.0f);
            settings.punchMaxHeightBelow = std::clamp(settings.punchMaxHeightBelow, 0.0f, 5.0f);
            settings.punchFullChargeMs = std::clamp(settings.punchFullChargeMs, 200.0f, 2000.0f);
            settings.punchMaxHoldMs = std::clamp(settings.punchMaxHoldMs, settings.punchFullChargeMs + 100.0f, 5000.0f);
            settings.punchReleaseLeadMs = std::clamp(settings.punchReleaseLeadMs, 20.0f, settings.punchMaxHoldMs - 50.0f);
            settings.punchStateSource = settings.punchStateSource == kPunchStateDirect ? kPunchStateDirect : kPunchStateInferred;
            return settings;
        }

        uint64_t NewSlotIdentity()
        {
            static std::atomic<uint64_t> next{[] {
                FILETIME now{}; GetSystemTimeAsFileTime(&now);
                return (uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime;
            }()};
            return next.fetch_add(1, std::memory_order_relaxed);
        }

        void ResetHeroPresetSlot(HeroSlotPreset& slot, int slotIndex)
        {
            slot = HeroSlotPreset{};
            slot.name = DefaultHeroSlotName(slotIndex);
            slot.present = false;
            slot.enabled = false;
            slot.preset = ValidateHeroPresetValue(slot.preset);
        }

        void InitializeHeroPresetSlots(std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
                                       int presentCount,
                                       bool enabled,
                                       bool autoBone = false)
        {
            presentCount = std::clamp(presentCount, 0, kHeroPresetSlotCount);
            for (int slotIndex = 0; slotIndex < kHeroPresetSlotCount; ++slotIndex) {
                HeroSlotPreset& slot = slots[static_cast<size_t>(slotIndex)];
                ResetHeroPresetSlot(slot, slotIndex);
                slot.preset.autoBone = autoBone;
                slot.preset.aimBoneMask = AimBoneMaskFromLegacy(slot.preset.bone, autoBone);
                slot.preset.aimPriority = static_cast<int>(DeriveAimPriorityFromLegacy(
                    slot.preset.aimBoneMask, slot.preset.boneSelectionMode, slot.preset.preferredBone));
                slot.preset.hitAcceptance = static_cast<int>(DeriveHitAcceptanceFromLegacy(
                    slot.preset.aimBoneMask, slot.preset.boneSelectionMode));
                if (slotIndex < presentCount) {
                    slot.present = true;
                    slot.enabled = enabled;
                }
            }
        }

        void InitializeWeaponGeneratedHeroPresetSlots(std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
                                                      uint64_t heroId,
                                                      HeroPresetSlotKind kind)
        {
            InitializeHeroPresetSlots(slots, 0, false);

            std::vector<int> actions = HeroWeaponActions(heroId);
            if (actions.empty())
                actions.push_back(0);

            const int presentCount = (std::min)(
                static_cast<int>(actions.size()),
                kHeroPresetSlotCount);
            const HeroPreset basePreset = kind == HeroPresetSlotKind::Aim
                ? MakeHeroAimPresetFromCurrentUnlocked()
                : MakeHeroTriggerPresetFromCurrentUnlocked();

            for (int slotIndex = 0; slotIndex < presentCount; ++slotIndex) {
                const int action = actions[static_cast<size_t>(slotIndex)];
                HeroSlotPreset& slot = slots[static_cast<size_t>(slotIndex)];
                ResetHeroPresetSlot(slot, slotIndex);
                slot.name = BasicHeroSlotName(heroId, action, slotIndex);
                slot.present = true;
                slot.enabled = true;
                slot.preset = basePreset;
                slot.preset.key = DefaultAimActivationKeyForAction(action);
                slot.preset.trigger.action = action;
                slot.preset.trigger.key = DefaultTriggerActivationKeyForAction(action);
                slot.preset = ValidateHeroPresetValueForHero(heroId, slot.preset);
                slot.scopeRequirement = kind == HeroPresetSlotKind::Aim
                    ? DefaultAimScopeRequirementForHeroAction(heroId, slot.preset.trigger.action)
                    : AimScopeRequirement::All;
            }
        }

        bool InitializeAimPresetSlotsFromSpecs(
            std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
            uint64_t heroId,
            const std::vector<DocumentedAimSlotSpec>& specs)
        {
            InitializeHeroPresetSlots(slots, 0, false);
            if (specs.empty())
                return false;

            const HeroPreset basePreset = MakeHeroAimPresetFromCurrentUnlocked();
            const int presentCount = (std::min)(
                static_cast<int>(specs.size()),
                kHeroPresetSlotCount);
            for (int slotIndex = 0; slotIndex < presentCount; ++slotIndex) {
                const DocumentedAimSlotSpec& spec = specs[static_cast<size_t>(slotIndex)];
                HeroSlotPreset& slot = slots[static_cast<size_t>(slotIndex)];
                ResetHeroPresetSlot(slot, slotIndex);
                slot.name = spec.name ? spec.name : BasicHeroSlotName(heroId, spec.action, slotIndex);
                slot.present = true;
                slot.enabled = spec.enabled;
                slot.scopeRequirement = spec.scopeRequirement;
                slot.preset = MakeDocumentedAimPreset(heroId, basePreset, spec);
            }
            return true;
        }

        bool InitializeDocumentedHeroPresetSlots(std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
                                                  uint64_t heroId,
                                                  HeroPresetSlotKind kind)
        {
            if (kind == HeroPresetSlotKind::Aim)
                return InitializeAimPresetSlotsFromSpecs(slots, heroId, DocumentedAimSlotSpecs(heroId));

            const HeroPreset basePreset = MakeHeroTriggerPresetFromCurrentUnlocked();
            InitializeHeroPresetSlots(slots, 0, false);
            const std::vector<DocumentedTriggerSlotSpec> specs = DocumentedTriggerSlotSpecs(heroId);
            if (specs.empty())
                return false;

            const int presentCount = (std::min)(
                static_cast<int>(specs.size()),
                kHeroPresetSlotCount);
            for (int slotIndex = 0; slotIndex < presentCount; ++slotIndex) {
                const DocumentedTriggerSlotSpec& spec = specs[static_cast<size_t>(slotIndex)];
                HeroSlotPreset& slot = slots[static_cast<size_t>(slotIndex)];
                ResetHeroPresetSlot(slot, slotIndex);
                slot.name = spec.name ? spec.name : BasicHeroSlotName(heroId, spec.action, slotIndex);
                slot.present = true;
                slot.enabled = spec.enabled;
                slot.preset = MakeDocumentedTriggerPreset(heroId, basePreset, spec);
            }
            return true;
        }

        void InitializeBasicHeroPresetSlots(std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
                                            uint64_t heroId,
                                            HeroPresetSlotKind kind)
        {
            if (!InitializeDocumentedHeroPresetSlots(slots, heroId, kind))
                InitializeWeaponGeneratedHeroPresetSlots(slots, heroId, kind);
            if (kind == HeroPresetSlotKind::Aim) {
                for (HeroSlotPreset& slot : slots) {
                    slot.preset.fov = kDefaultAimFovDeg;
                    slot.preset.fovMode = kFovModeFixed;
                    slot.preset.dynamicFovPresetId = -1;
                }
            }
        }

        int CountHeroPresetSlots(const std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots)
        {
            int count = 0;
            for (const HeroSlotPreset& slot : slots) {
                if (slot.present)
                    ++count;
            }
            return count;
        }

        bool SameFloatForDefaultMigration(float lhs, float rhs)
        {
            return std::fabs(lhs - rhs) <= 0.001f;
        }

        bool SameTriggerPresetForDefaultMigration(const TriggerPreset& lhs,
                                                  const TriggerPreset& rhs)
        {
            return lhs.enabled == rhs.enabled &&
                lhs.action == rhs.action &&
                lhs.mode == rhs.mode &&
                lhs.key == rhs.key &&
                SameFloatForDefaultMigration(lhs.shotInterval, rhs.shotInterval) &&
                lhs.chargeAware == rhs.chargeAware &&
                SameFloatForDefaultMigration(lhs.minCharge, rhs.minCharge) &&
                SameFloatForDefaultMigration(lhs.maxCharge, rhs.maxCharge) &&
                lhs.disableWhileReloading == rhs.disableWhileReloading &&
                lhs.ignoreInvisible == rhs.ignoreInvisible &&
                lhs.boneMask == rhs.boneMask &&
                lhs.drawHitbox == rhs.drawHitbox;
        }

        bool SameHeroPresetForDefaultMigration(const HeroPreset& lhs,
                                               const HeroPreset& rhs)
        {
            return lhs.behaviorConfigs==rhs.behaviorConfigs && static_cast<const AimBehaviorTuning&>(lhs)==static_cast<const AimBehaviorTuning&>(rhs) && lhs.aimPlan == rhs.aimPlan && SameFloatForDefaultMigration(lhs.fov, rhs.fov) &&
                lhs.fovMode == rhs.fovMode &&
                lhs.dynamicFovPresetId == rhs.dynamicFovPresetId &&
                SameFloatForDefaultMigration(lhs.smooth, rhs.smooth) &&
                lhs.bone == rhs.bone &&
                lhs.autoBone == rhs.autoBone &&
                lhs.aimBoneMask == rhs.aimBoneMask &&
                lhs.boneSelectionMode == rhs.boneSelectionMode &&
                lhs.preferredBone == rhs.preferredBone &&
                lhs.aimPriority == rhs.aimPriority &&
                lhs.hitAcceptance == rhs.hitAcceptance &&
                lhs.barrierPolicy == rhs.barrierPolicy &&
                lhs.roleUtilityMode == rhs.roleUtilityMode &&
                SameFloatForDefaultMigration(lhs.hitbox, rhs.hitbox) &&
                lhs.aimMode == rhs.aimMode &&
                lhs.aimBehavior == rhs.aimBehavior &&
                lhs.aimBehaviorPresetId == rhs.aimBehaviorPresetId &&
                lhs.aimMethod == rhs.aimMethod &&
                lhs.smoothType == rhs.smoothType &&
                SameFloatForDefaultMigration(lhs.pidP, rhs.pidP) &&
                SameFloatForDefaultMigration(lhs.pidI, rhs.pidI) &&
                SameFloatForDefaultMigration(lhs.pidD, rhs.pidD) &&
                SameFloatForDefaultMigration(lhs.pidMaxIntegral, rhs.pidMaxIntegral) &&
                SameFloatForDefaultMigration(lhs.pidDeadzone, rhs.pidDeadzone) &&
                lhs.bezierControlPoints == rhs.bezierControlPoints &&
                SameFloatForDefaultMigration(lhs.bezierCurvature, rhs.bezierCurvature) &&
                SameFloatForDefaultMigration(lhs.bezierSpeed, rhs.bezierSpeed) &&
                lhs.key == rhs.key &&
                lhs.autoshot == rhs.autoshot &&
                lhs.keepFiring == rhs.keepFiring &&
                lhs.requireActionHeld == rhs.requireActionHeld &&
                lhs.prediction == rhs.prediction &&
                lhs.predictionMode == rhs.predictionMode &&
                lhs.predictionAlgorithm == rhs.predictionAlgorithm &&
                lhs.predictFovEntry == rhs.predictFovEntry &&
                SameFloatForDefaultMigration(lhs.fovEntryPredictionMs, rhs.fovEntryPredictionMs) &&
                SameFloatForDefaultMigration(lhs.fovEntryMaxOutsideDeg, rhs.fovEntryMaxOutsideDeg) &&
                lhs.firePolicy == rhs.firePolicy &&
                SameFloatForDefaultMigration(lhs.maxHeadDistance, rhs.maxHeadDistance) &&
                SameFloatForDefaultMigration(lhs.stickiness, rhs.stickiness) &&
                SameFloatForDefaultMigration(lhs.pitchScale, rhs.pitchScale) &&
                lhs.priority == rhs.priority &&
                lhs.targetTeam == rhs.targetTeam &&
                SameFloatForDefaultMigration(lhs.maxAimTime, rhs.maxAimTime) &&
                SameFloatForDefaultMigration(lhs.minCharge, rhs.minCharge) &&
                SameFloatForDefaultMigration(lhs.maxCharge, rhs.maxCharge) &&
                lhs.ignoreInvisible == rhs.ignoreInvisible &&
                lhs.traceCondition == rhs.traceCondition &&
                lhs.contourEnabled == rhs.contourEnabled &&
                lhs.unlockCondition == rhs.unlockCondition &&
                SameFloatForDefaultMigration(lhs.lockTime, rhs.lockTime) &&
                SameFloatForDefaultMigration(lhs.maxDistance, rhs.maxDistance) &&
                SameFloatForDefaultMigration(lhs.minDistance, rhs.minDistance) &&
                SameFloatForDefaultMigration(lhs.trackingDeadzone, rhs.trackingDeadzone) &&
                SameFloatForDefaultMigration(lhs.flickShotClampMs, rhs.flickShotClampMs) &&
                SameFloatForDefaultMigration(lhs.flickPostFireDelayMs, rhs.flickPostFireDelayMs) &&
                SameFloatForDefaultMigration(lhs.magneticShotIntervalMs, rhs.magneticShotIntervalMs) &&
                SameFloatForDefaultMigration(lhs.magneticPostFirePauseMs, rhs.magneticPostFirePauseMs) &&
                SameFloatForDefaultMigration(lhs.magneticRecoveryMs, rhs.magneticRecoveryMs) &&
                SameFloatForDefaultMigration(lhs.magneticPostFireYawScale, rhs.magneticPostFireYawScale) &&
                SameFloatForDefaultMigration(lhs.magneticPostFirePitchScale, rhs.magneticPostFirePitchScale) &&
                SameFloatForDefaultMigration(lhs.magneticPreFireBoostWindowMs, rhs.magneticPreFireBoostWindowMs) &&
                SameFloatForDefaultMigration(lhs.magneticPreFireBoostScale, rhs.magneticPreFireBoostScale) &&
                lhs.flickTrajectoryWait == rhs.flickTrajectoryWait &&
                SameFloatForDefaultMigration(lhs.flickTrajectoryWaitMs, rhs.flickTrajectoryWaitMs) &&
                SameFloatForDefaultMigration(lhs.flickTrajectoryApexWindowMs, rhs.flickTrajectoryApexWindowMs) &&
                lhs.flick2ndTriggerGate == rhs.flick2ndTriggerGate &&
                SameFloatForDefaultMigration(lhs.flick2ndBoxPadding, rhs.flick2ndBoxPadding) &&
                SameFloatForDefaultMigration(lhs.flick2ndInnerRadius, rhs.flick2ndInnerRadius) &&
                SameFloatForDefaultMigration(lhs.flick2ndInnerSmoothScale, rhs.flick2ndInnerSmoothScale) &&
                lhs.flick2ndInnerMethod == rhs.flick2ndInnerMethod &&
                SameTriggerPresetForDefaultMigration(lhs.trigger, rhs.trigger);
        }

        bool SameHeroSlotForDefaultMigration(const HeroSlotPreset& lhs,
                                             const HeroSlotPreset& rhs)
        {
            if (lhs.present != rhs.present)
                return false;
            if (!lhs.present)
                return true;
            return lhs.enabled == rhs.enabled &&
                lhs.name == rhs.name &&
                SameHeroPresetForDefaultMigration(
                    ValidateHeroPresetValue(lhs.preset),
                    ValidateHeroPresetValue(rhs.preset));
        }

        bool SlotsStillMatchLegacyGeneratedDefaults(
            const std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
            uint64_t heroId,
            HeroPresetSlotKind kind)
        {
            std::array<HeroSlotPreset, kHeroPresetSlotCount> expected{};
            InitializeWeaponGeneratedHeroPresetSlots(expected, heroId, kind);
            for (int slotIndex = 0; slotIndex < kHeroPresetSlotCount; ++slotIndex) {
                if (!SameHeroSlotForDefaultMigration(
                        slots[static_cast<size_t>(slotIndex)],
                        expected[static_cast<size_t>(slotIndex)])) {
                    return false;
                }
            }
            return true;
        }

        bool MigrateDocumentedHeroSlotsIfLegacyDefault(
            std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
            uint64_t heroId,
            HeroPresetSlotKind kind)
        {
            if (gLoadedHeroConfigVersion >= kDocumentedHeroSlotDefaultsVersion)
                return false;
            if ((kind == HeroPresetSlotKind::Aim && DocumentedAimSlotSpecs(heroId).empty()) ||
                (kind == HeroPresetSlotKind::Trigger && DocumentedTriggerSlotSpecs(heroId).empty())) {
                return false;
            }
            if (!SlotsStillMatchLegacyGeneratedDefaults(slots, heroId, kind))
                return false;

            InitializeBasicHeroPresetSlots(slots, heroId, kind);
            gLastHeroConfigNeedsSave = true;
            return true;
        }

        bool MigrateAimScopeLayoutIfV13Default(
            std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
            uint64_t heroId,
            HeroPresetSlotKind kind)
        {
            if (kind != HeroPresetSlotKind::Aim ||
                gLoadedHeroConfigVersion >= kAimScopeRequirementVersion) {
                return false;
            }

            const std::vector<DocumentedAimSlotSpec> legacySpecs =
                LegacyAimScopeLayoutSpecsV13(heroId);
            if (legacySpecs.empty())
                return false;

            std::array<HeroSlotPreset, kHeroPresetSlotCount> expected{};
            InitializeAimPresetSlotsFromSpecs(expected, heroId, legacySpecs);
            for (int slotIndex = 0; slotIndex < kHeroPresetSlotCount; ++slotIndex) {
                if (!SameHeroSlotForDefaultMigration(
                        slots[static_cast<size_t>(slotIndex)],
                        expected[static_cast<size_t>(slotIndex)])) {
                    return false;
                }
            }

            InitializeBasicHeroPresetSlots(slots, heroId, kind);
            gLastHeroConfigNeedsSave = true;
            return true;
        }

        bool MigrateDoomOrisaActionHeldSlotsIfV15Default(
            std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
            uint64_t heroId,
            HeroPresetSlotKind kind)
        {
            if (kind != HeroPresetSlotKind::Aim ||
                gLoadedHeroConfigVersion >= kHeroDefaultAimPolicyVersion ||
                (heroId != static_cast<uint64_t>(OW::eHero::HERO_DOOMFIST) &&
                 heroId != static_cast<uint64_t>(OW::eHero::HERO_ORISA))) {
                return false;
            }

            HeroPreset legacyPrimary{};
            legacyPrimary.fov = 100.0f;
            legacyPrimary.smooth = 5.0f;
            legacyPrimary.aimBehavior = kAimBehaviorTracking;
            legacyPrimary.aimMode = 0;
            legacyPrimary.firePolicy = static_cast<int>(OW::FirePolicyType::HoldWhileTracking);
            legacyPrimary.keepFiring = true;
            legacyPrimary.autoshot = false;
            legacyPrimary.trackingDeadzone = kTrackingDefaultDeadzonePx;
            legacyPrimary.trigger.action = kActionPrimary;
            legacyPrimary = ValidateHeroPresetValueForHero(heroId, legacyPrimary);

            const HeroSlotPreset& primary = slots[0];
            if (!primary.present || !primary.enabled ||
                primary.name != "Primary Tracking" ||
                primary.scopeRequirement != AimScopeRequirement::All ||
                !SameHeroPresetForDefaultMigration(primary.preset, legacyPrimary)) {
                return false;
            }
            for (int slotIndex = 1; slotIndex < kHeroPresetSlotCount; ++slotIndex) {
                if (slots[static_cast<size_t>(slotIndex)].present)
                    return false;
            }

            InitializeBasicHeroPresetSlots(slots, heroId, kind);
            gLastHeroConfigNeedsSave = true;
            return true;
        }

        int LegacyV15DefaultDocumentedFirePolicy(uint64_t heroId,
                                                 int action,
                                                 int behavior)
        {
            if (IsTrackingBehavior(behavior))
                return static_cast<int>(OW::FirePolicyType::HoldWhileTracking);
            if (IsMagneticTriggerBehavior(behavior))
                return static_cast<int>(OW::FirePolicyType::TapOnHitWindow);
            if (const OW::WeaponSpec* weapon = OW::ResolveWeaponSpec(heroId, action))
                return static_cast<int>(weapon->firePolicy.type);
            return static_cast<int>(OW::FirePolicyType::TapOnHitWindow);
        }

        bool SlotsStillMatchV15DocumentedAimDefaults(
            const std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
            uint64_t heroId)
        {
            const std::vector<DocumentedAimSlotSpec> specs = DocumentedAimSlotSpecs(heroId);
            if (specs.empty())
                return false;

            std::array<HeroSlotPreset, kHeroPresetSlotCount> expected{};
            InitializeAimPresetSlotsFromSpecs(expected, heroId, specs);
            const int presentCount = (std::min)(
                static_cast<int>(specs.size()),
                kHeroPresetSlotCount);
            for (int slotIndex = 0; slotIndex < presentCount; ++slotIndex) {
                const DocumentedAimSlotSpec& spec = specs[static_cast<size_t>(slotIndex)];
                HeroPreset& preset = expected[static_cast<size_t>(slotIndex)].preset;
                preset.fov = 100.0f;
                preset.smooth = 5.0f;
                preset.requireActionHeld = false;
                preset.firePolicy = spec.firePolicy >= 0
                    ? spec.firePolicy
                    : LegacyV15DefaultDocumentedFirePolicy(
                        heroId,
                        preset.trigger.action,
                        preset.aimBehavior);
                DeriveLegacyFireFlagsFromPolicy(
                    preset.firePolicy,
                    preset.keepFiring,
                    preset.autoshot);
                preset = ValidateHeroPresetValueForHero(heroId, preset);
            }

            for (int slotIndex = 0; slotIndex < kHeroPresetSlotCount; ++slotIndex) {
                if (!SameHeroSlotForDefaultMigration(
                        slots[static_cast<size_t>(slotIndex)],
                        expected[static_cast<size_t>(slotIndex)])) {
                    return false;
                }
            }
            return true;
        }

        bool MigrateHeroAimDefaultsV16(
            std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
            uint64_t heroId,
            HeroPresetSlotKind kind)
        {
            if (kind != HeroPresetSlotKind::Aim ||
                gLoadedHeroConfigVersion >= kHeroDefaultAimPolicyVersion ||
                !SlotsStillMatchV15DocumentedAimDefaults(slots, heroId)) {
                return false;
            }

            InitializeBasicHeroPresetSlots(slots, heroId, kind);
            gLastHeroConfigNeedsSave = true;
            return true;
        }

        bool MigrateHeroSlotsIfLegacyDefault(
            std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
            uint64_t heroId,
            HeroPresetSlotKind kind)
        {
            if (MigrateDocumentedHeroSlotsIfLegacyDefault(slots, heroId, kind))
                return true;
            if (MigrateAimScopeLayoutIfV13Default(slots, heroId, kind))
                return true;
            if (MigrateDoomOrisaActionHeldSlotsIfV15Default(slots, heroId, kind))
                return true;
            return MigrateHeroAimDefaultsV16(slots, heroId, kind);
        }

        void NormalizeHeroPresetSlots(std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
                                      uint64_t heroId,
                                      HeroPresetSlotKind kind)
        {
            std::array<HeroSlotPreset, kHeroPresetSlotCount> normalized{};
            InitializeHeroPresetSlots(normalized, 0, false);

            int writeIndex = 0;
            for (int slotIndex = 0; slotIndex < kHeroPresetSlotCount && writeIndex < kHeroPresetSlotCount; ++slotIndex) {
                const HeroSlotPreset& source = slots[static_cast<size_t>(slotIndex)];
                if (!source.present)
                    continue;

                HeroSlotPreset slot = source;
                if (!IsHeroWeaponActionValid(heroId, slot.preset.trigger.action))
                    continue;

                slot.present = true;
                slot.preset = ValidateHeroPresetValueForHero(heroId, slot.preset);
                slot.scopeRequirement = kind == HeroPresetSlotKind::Aim
                    ? DefaultAimScopeRequirementForHeroAction(
                        heroId,
                        slot.preset.trigger.action)
                    : AimScopeRequirement::All;
                slot.name = NormalizeHeroSlotName(slot.name, writeIndex);
                if (slot.name == DefaultHeroSlotName(writeIndex))
                    slot.name = BasicHeroSlotName(heroId, slot.preset.trigger.action, writeIndex);
                normalized[static_cast<size_t>(writeIndex)] = slot;
                ++writeIndex;
            }

            if (writeIndex == 0) {
                InitializeBasicHeroPresetSlots(normalized, heroId, kind);
            }

            for (size_t i = 0; i < normalized.size(); ++i) {
                auto& slot = normalized[i];
                if (!slot.present) continue;
                // 旧配置迁入时分配身份，已有身份在压缩和重排中保持。
                bool duplicate = false;
                for (size_t j = 0; j < i; ++j)
                    duplicate |= normalized[j].present && normalized[j].stableId == slot.stableId;
                if (slot.stableId == 0 || duplicate) slot.stableId = NewSlotIdentity();
            }
            slots = normalized;
        }

        void ValidateHeroPresetsUnlocked()
        {
            auto validateStore = [](HeroPresetStore& store, HeroPresetSlotKind kind) {
                for (auto& item : store) {
                    if (!MigrateHeroSlotsIfLegacyDefault(item.second, item.first, kind))
                        NormalizeHeroPresetSlots(item.second, item.first, kind);
                }
            };
            validateStore(heroAimPresets, HeroPresetSlotKind::Aim);
            validateStore(heroTriggerPresets, HeroPresetSlotKind::Trigger);

            auto ensureBasicStore = [](HeroPresetStore& store, HeroPresetSlotKind kind) {
                for (const HeroPresetDefinition& def : kHeroPresetDefinitions) {
                    auto [item, inserted] = store.try_emplace(def.heroId);
                    if (inserted)
                        InitializeBasicHeroPresetSlots(item->second, def.heroId, kind);
                    else if (!MigrateHeroSlotsIfLegacyDefault(item->second, def.heroId, kind))
                        NormalizeHeroPresetSlots(item->second, def.heroId, kind);
                }
            };
            ensureBasicStore(heroAimPresets, HeroPresetSlotKind::Aim);
            ensureBasicStore(heroTriggerPresets, HeroPresetSlotKind::Trigger);
            MigrateDefaultBehaviorModesUnlocked();
        }

        int EnsureDefaultBehaviorModeUnlocked(int behavior, int method)
        {
            constexpr const char* names[] = {
                "Default Tracking", "Default Flick", "Default Flick2nd",
                "Default Reacquire", "Default Magnetic Trigger"
            };
            constexpr const char* methods[] = {
                "Linear", "PID", "Bezier", "Piecewise", "Accel Limited",
                "Constant", "Hybrid PID", "Shuwu", "Error Response Curve", "Koi Proportional"
            };
            const auto motion = CaptureBehaviorMotion(behavior, true);
            const bool builtin = method < 0;
            if (builtin) {
                if (const int id = DefaultAimBehaviorPresetId(behavior); id >= 0) return id;
                method = motion.method;
            }
            std::string name = names[behavior];
            if (method != motion.method)
                name += std::string(" (") + methods[method] + ")";
            for (auto& mode : aimBehaviorPresets)
                if (mode.name == name && mode.behavior == behavior && mode.method == method) {
                    if (builtin) { mode.defaultBehavior = behavior; gDefaultBehaviorModesChanged = true; }
                    return mode.id;
                }
            if (aimBehaviorPresets.size() >= static_cast<size_t>(kMaxAimBehaviorPresets)) {
                LogConfig(Diagnostics::LogLevel::Warn,
                    "Cannot migrate %s: behavior mode list is full; keeping Slot custom.", name.c_str());
                return -1;
            }
            AimBehaviorPreset mode;
            nextAimBehaviorPresetId = (std::max)(nextAimBehaviorPresetId, NextCustomPresetId(aimBehaviorPresets));
            mode.id = nextAimBehaviorPresetId++;
            mode.defaultBehavior = builtin ? behavior : -1;
            mode.name = name;
            mode.behavior = behavior;
            mode.firePolicy = static_cast<int>(OW::DefaultFirePolicyForBehavior(
                static_cast<OW::AimBehaviorType>(behavior)));
            mode.keepFiring = mode.firePolicy == static_cast<int>(OW::FirePolicyType::KeepFiring) ||
                mode.firePolicy == static_cast<int>(OW::FirePolicyType::TrackingWithHold);
            mode.method = method;
            mode.motion = motion;
            mode.motion.method = method;
            mode.baseSpeed = aimBehaviorBaseSpeed[behavior];
            mode.startLimiter = aimBehaviorStartLimiterProfiles[behavior];
            mode.moveSplitEnabled = aimBehaviorMoveSplitEnabled[behavior];
            mode.moveSplitMaxPixels = aimBehaviorMoveSplitMaxPixels[behavior];
            mode.moveSplitDelayUs = aimBehaviorMoveSplitDelayUs[behavior];
            aimBehaviorPresets.push_back(ValidateAimBehaviorPresetValue(mode));
            gDefaultBehaviorModesChanged = true;
            return mode.id;
        }

        void MigrateDefaultBehaviorModesUnlocked()
        {
            for (int behavior = 0; behavior < kAimBehaviorCount; ++behavior)
                EnsureDefaultBehaviorModeUnlocked(behavior);
            for (auto& [hero, slots] : heroAimPresets) {
                for (auto& slot : slots) {
                    auto& preset = slot.preset;
                    if (!slot.present || preset.aimBehaviorPresetId >= 0)
                        continue;
                    const auto* base = FindAimBehaviorPreset(DefaultAimBehaviorPresetId(preset.aimBehavior));
                    const int id = base && base->method == preset.aimMethod ? base->id :
                        EnsureDefaultBehaviorModeUnlocked(preset.aimBehavior, preset.aimMethod);
                    if (id < 0) continue;
                    StoreHeroBehaviorMode(preset);
                    // Copy the Slot's effective values before binding the shared structure.
                    auto config = EnsureSlotBehaviorConfig(preset, -1);
                    config.presetId = id;
                    EnsureSlotBehaviorConfig(preset, id) = std::move(config);
                    preset.aimBehaviorPresetId = id;
                    preset.resolvedModeId = id;
                    ResolveHeroBehaviorMode(preset);
                    gLastHeroConfigNeedsSave = true;
                }
            }
        }

        void ValidateHeroSkillPresetsUnlocked()
        {
            for (auto hero = heroSkillPresets.begin(); hero != heroSkillPresets.end(); ) {
                for (auto skill = hero->second.begin(); skill != hero->second.end(); ) {
                    if (skill->first.empty()) {
                        skill = hero->second.erase(skill);
                        continue;
                    }

                    skill->second = ValidateHeroSkillSettingsValue(skill->second);
                    ++skill;
                }

                if (hero->second.empty())
                    hero = heroSkillPresets.erase(hero);
                else
                    ++hero;
            }
        }

        void ValidateAimCustomPresetsUnlocked()
        {
            auto idUsed = [](const auto& presets, int id, size_t beforeIndex) {
                for (size_t index = 0; index < beforeIndex; ++index) {
                    if (presets[index].id == id)
                        return true;
                }
                return false;
            };

            int nextMethodId = NextCustomPresetId(aimMethodPresets);
            if (aimMethodPresets.size() > static_cast<size_t>(kMaxAimCustomPresets))
                aimMethodPresets.resize(static_cast<size_t>(kMaxAimCustomPresets));
            for (size_t index = 0; index < aimMethodPresets.size(); ++index) {
                if (aimMethodPresets[index].id < 0 || idUsed(aimMethodPresets, aimMethodPresets[index].id, index))
                    aimMethodPresets[index].id = nextMethodId++;
                aimMethodPresets[index] = ValidateAimMethodPresetValue(
                    aimMethodPresets[index],
                    static_cast<int>(index));
            }

            int nextBehaviorId = NextCustomPresetId(aimBehaviorPresets);
            if (aimBehaviorPresets.size() > static_cast<size_t>(kMaxAimBehaviorPresets))
                aimBehaviorPresets.resize(static_cast<size_t>(kMaxAimBehaviorPresets));
            for (size_t index = 0; index < aimBehaviorPresets.size(); ++index) {
                if (aimBehaviorPresets[index].id < 0 || idUsed(aimBehaviorPresets, aimBehaviorPresets[index].id, index))
                    aimBehaviorPresets[index].id = nextBehaviorId++;
                nextAimBehaviorPresetId=(std::max)(nextAimBehaviorPresetId,aimBehaviorPresets[index].id+1);
                aimBehaviorPresets[index] = ValidateAimBehaviorPresetValue(
                    aimBehaviorPresets[index],
                    static_cast<int>(index));
            }

            int nextDynamicFovId = NextCustomPresetId(dynamicFovPresets);
            if (dynamicFovPresets.size() > static_cast<size_t>(kMaxAimCustomPresets))
                dynamicFovPresets.resize(static_cast<size_t>(kMaxAimCustomPresets));
            for (size_t index = 0; index < dynamicFovPresets.size(); ++index) {
                if (dynamicFovPresets[index].id < 0 || idUsed(dynamicFovPresets, dynamicFovPresets[index].id, index))
                    dynamicFovPresets[index].id = nextDynamicFovId++;
                dynamicFovPresets[index] = ValidateDynamicFovPresetForConfig(
                    dynamicFovPresets[index],
                    static_cast<int>(index));
            }

            for (int& presetId : aimBehaviorMethodPreset)
                presetId = ClampAimMethodPresetId(presetId);
            aimBehaviorPresetId = ClampAimBehaviorPresetId(aimBehaviorPresetId);
            aimbotFovMode = ClampFovMode(aimbotFovMode);
            aimbotDynamicFovPresetId = aimbotFovMode == kFovModeDynamicPreset
                ? ClampDynamicFovPresetId(aimbotDynamicFovPresetId)
                : -1;
            if (aimbotFovMode == kFovModeDynamicPreset && aimbotDynamicFovPresetId < 0)
                aimbotFovMode = kFovModeFixed;
            if (gSystemHeroFallbackReady)
                gSystemHeroFallback = ValidateHeroPresetValue(gSystemHeroFallback);
        }

        void ResetHeroDefaultsUnlocked()
        {
            // Defaults match Config.hpp inline initializers for per-hero/runtime aim settings.
            triggerbot = false;           // default: false
            triggerbot2 = false;          // default: false
            Tracking = false;             // default: false
            Flick = false;                // default: false

            Prediction = true;            // V2 prediction is always enabled

            aim_key = 1;                  // default: Left Mouse

            Fov = kDefaultAimFovDeg;      // default: 5 deg
            Fov2 = kDefaultFovDeg;        // default: 15 deg
            Smooth = 20.0f;               // default: 20
            autoscalefov = false;         // default: false
            hitbox = kDefaultHitboxScalePercent;  // default: 100%
            Tracking_smooth = 0.1f;       // default: 0.1
            Flick_smooth = 0.1f;          // default: 0.1

            Bone = kAimBoneHead;          // default: head
            autobone = false;             // default: false
            aimbotBoneMask = kDefaultAimBoneMask;
            aimBoneSelectionMode = 2;
            aimPreferredBone = kAimBoneChest;
            aimPriority = static_cast<int>(AimPriority::HeadOnly);
            aimHitAcceptance = static_cast<int>(HitAcceptance::SelectedOnly);
            aimBarrierPolicy = static_cast<int>(BarrierPolicy::IgnoreBarrier);
            aimRoleUtilityMode = static_cast<int>(RoleUtilityMode::Auto);

            trackcompensate = false;      // default: false
            comarea = 0.01f;              // default: 0.01
            comspeed = 0.5f;              // default: 0.5
            hitboxdelayshoot = false;     // default: false
            hiboxdelaytime = 200;         // default: 200 ms

            GenjiBlade = false;           // default: false
            AutoShiftGenji = false;       // default: false

            AutoShoot = false;            // default: false
            shooted = false;              // default: false
            shooted2 = false;             // default: false
            lasttime = 0;                 // default: 0
            lasthealth = 0.0f;            // default: 0
            skilled = false;              // default: false
            slasttime = 0;                // default: 0
            sskilled = false;             // default: false
            reloading = false;            // default: false
            Qstarttime = 0;               // default: 0
            Qtime = 0;                    // default: 0
            lastenemy = -1;               // default: -1
            doingdelay = false;           // default: false
            timebeforedelay = 0;          // default: 0
            AntiAFK = false;              // default: false

            secondaim = false;            // default: false

            Targetenemyi = -1;            // default: -1
            Targetenemyifov = -1;         // default: -1
            health = 0.0f;                // default: 0
        }

        void ResetAimbotDefaultsUnlocked()
        {
            aimbotAutoshot = false;
            aimbotKeepFiring = false;
            aimbotRequireActionHeld = false;
            aimbotPredictionMode = 0;
            aimbotPredictFovEntry = false;
            aimbotFovEntryPredictionMs = 60.0f;
            aimbotFovEntryMaxOutsideDeg = 1.5f;
            aimBehavior = 0;
            aimbotFirePolicy = 0;
            aimbotMaxHead = 100.0f;
            aimbotStickiness = 100.0f;
            aimbotPitchScale = 1.0f;
            aimbotMaxAim = 100.0f;
            aimbotMinCharge = 5.0f;
            aimbotMaxCharge = 100.0f;
            aimbotIgnoreInvisible = true;
            aimbotContourEnabled = false;
            aimbotTrace = 0;
            aimbotUnlock = 0;
            aimbotLockTime = 20.0f;
            aimbotMaxDist = 100.0f;
            aimbotMinDist = 0.0f;
            aimbotAttack = 0;
            aimbotTeam = 0;
            aimbotPriority = 0;
            aimPlan = {};
            aimModeState = {};
            aimbotTrackingDeadzone = 0.0f;
            aimbotFlickShotClampMs = 0.0f;
            aimbotFlickPostFireDelayMs = 0.0f;
            aimbotMagneticShotIntervalMs = 0.0f;
            aimbotMagneticPostFirePauseMs = 35.0f;
            aimbotMagneticRecoveryMs = 90.0f;
            aimbotMagneticPostFireYawScale = 0.35f;
            aimbotMagneticPostFirePitchScale = 0.0f;
            aimbotMagneticPreFireBoostWindowMs = 45.0f;
            aimbotMagneticPreFireBoostScale = 1.35f;
            aimbotFlickTrajectoryWait = false;
            aimbotFlickTrajectoryWaitMs = 120.0f;
            aimbotFlickTrajectoryApexWindowMs = 60.0f;
            aimbotFlick2ndTriggerGate = true;
            aimbotFlick2ndBoxPadding = 8.0f;
            aimbotFlick2ndInnerRadius = 34.0f;
            aimbotFlick2ndInnerSmoothScale = 0.55f;
            aimbotFlick2ndInnerMethod = 2;
            aimOvershootCurve = false;
            aimOvershootGain = 0.25f;
            aimOvershootResetPixels = 56.0f;
            aimDryRun = false;
            aimVerboseLog = false;
            aimDryRunLogIntervalMs = 100;
            triggerbotMode = 0;
            triggerbotKey = 1;
            triggerbotShotInterval = 0.0f;
            triggerbotChargeAware = false;
            triggerbotMinCharge = 30.0f;
            triggerbotMaxCharge = 100.0f;
            triggerbotDisableWhileReloading = false;
            triggerbotIgnoreInvisible = true;
            triggerbotBoneMask = kDefaultTriggerBoneMask;
        }

        void ResetAimMethodDefaultsUnlocked()
        {
            flickRepeatWindowMs = 120.0f;
            flickRepeatMaxSpeedDegPerSec = 180.0f;
            aimMethod = 0;
            aimBehaviorMethod = { 0, 0, 0, 0, 0 };
            aimBehaviorMethodPreset = { -1, -1, -1, -1, -1 };
            aimBehaviorBaseSpeed = { 100.0f, 100.0f, 100.0f, 100.0f, 100.0f };
            aimBehaviorStartLimiterProfiles = {};
            aimBehaviorMoveSplitEnabled = { true, false, false, true, true };
            aimBehaviorMoveSplitMaxPixels = { 4, 50, 50, 4, 4 };
            aimBehaviorMoveSplitDelayUs = { 800, 0, 0, 800, 800 };
            aimMethodAngularSpeedScale.fill(100.0f);
            aimPidP = 0.5f;
            aimPidI = 0.01f;
            aimPidD = 0.1f;
            aimPidMaxIntegral = 10.0f;
            aimPidDeadzone = 1.0f;
            aimBezierControlPoints = 2;
            aimBezierCurvature = 0.5f;
            aimBezierSpeed = 50.0f;
            aimPiecewiseNearDegrees = 2.0f;
            aimPiecewiseMidDegrees = 6.0f;
            aimPiecewiseFarDegrees = 12.0f;
            aimPiecewiseNearScale = 0.20f;
            aimPiecewiseMidScale = 0.45f;
            aimPiecewiseFarScale = 0.75f;
            aimAccelLimitedAcceleration = 0.1f;
            aimConstantAngularSpeedDeg = 30.0f;
            aimHybridConstantSpeedDeg = 45.0f;
            aimHybridMaxSpeedDeg = 720.0f;
            aimHybridAccelerationDeg = 1800.0f;
            aimHybridDecelerationDeg = 2600.0f;
            aimHybridNearRadiusDeg = 3.0f;
            aimHybridTargetMotionGain = 0.35f;
            aimHybridSuddenMotionBoost = 2.5f;
            aimHybridDeadzoneDeg = 0.10f;
            aimBehaviorPresetId = -1;
            aimMethodPresets.clear();
            aimBehaviorPresets.clear();
            dynamicFovPresets.clear();
            gDefaultBehaviorModesChanged = false;
            aimbotFovMode = kFovModeFixed;
            aimbotDynamicFovPresetId = -1;
        }

        void ResetGlobalDefaultsUnlocked()
        {
            V2::Alerts::SetSettings({});
            // Defaults match Config.hpp inline initializers for global visual/UI settings.
            draw_info = true;             // default: true
            drawbattletag = false;        // default: false
            drawhealth = false;           // current box theme: disable health-gradient line colours
            healthbar = false;            // legacy vertical healthbar is disabled
            healthbar2 = false;           // default: false
            dist = true;                  // default: true
            visualMaxDist = 100.0f;       // default: 100m
            name = false;                 // name labels are no longer shown in the UI
            ult = true;                   // default: true
            gameOutlines = false;
            gameOutlineVisibleOnly = false;
            gameOutlineRainbow = false;
            gameOutlineTargetColor = true;
            draw_skel = false;            // default: incomplete skeleton overlay is opt-in
            draw_avatar = true;           // default: preserve box avatar overlay
            draw_hitbox = false;          // default: hitbox overlay is opt-in
            skillinfo = false;            // default: false
            showOverlayInfo = true;
            showSlotStatus = true;
            heroStatusStyle = 1;
            radarPosX = 1.0f;
            radarPosY = 1.0f;
            radarScale = 1.3f;
            slotPosX = 0.0f;
            slotPosY = 0.5f;
            heroStatusPosX = 0.12f;
            heroStatusPosY = 0.0f;
            heroStatusScale = 0.7f;

            ultimateRosterFilter = 1;     // default: enemy roster
            radar = false;                // default: false
            radarline = false;            // default: false
            drawline = false;             // default: false
            draw_fov = false;             // default: false
            drawTrackingDeadzones = false; // default: false
            draw_hp_pack = false;         // default: false
            crosscircle = false;          // default: false
            eyeray = false;               // default: false
            MenuToggleKey = VK_HOME;      // default: VK_HOME
            CacheRefreshKey = VK_F8;
            ReconnectKey = 0;
            remoteCursorMode = 0;
            remoteCursorKey = VK_F2;
            remoteCursorDelta = 0;
            remoteCursorHostWidth = 0;
            remoteCursorHostHeight = 0;
            lastConfigProfile = "config.ini";

            enargb = ImVec4(1.0f, 0.0f, 0.0f, 1.0f);       // current box theme: visible fill red
            invisnenargb = ImVec4(1.0f, 1.0f, 1.0f, 1.0f); // current box theme: hidden fill white
            targetargb = ImVec4(1.0f, 1.0f, 0.0f, 1.0f);   // current box theme: target fill yellow
            outlineTargetColor = targetargb;
            allyargb = ImVec4(0.0f, 0.0f, 1.0f, 0.0f);     // current box theme: ally fill transparent blue
            EnemyCol = ImVec4(1.0f, 0.0f, 0.0f, 0.0f);     // current box theme: transparent red outline
            fovcol = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);       // default: 1,1,1,1
            aimFovRingStyles = MakeDefaultFovRingStyles(FovRingSlotKind::Aim);

            V2::Output::DeviceSettings::ResetConnections();
            outputCountsPerRadian = 100.0f;       // default: reference-project manual baseline
            gameMouseSensitivity = 15.0f;        // default manual/effective current game sensitivity
            referenceGameSensitivity = 15.0f;    // default calibration point
            autoScaleByGameSensitivity = false;  // default: manual counts-per-radian only
            autoReadGameMouseSensitivity = false; // default: preserve manual game sensitivity
            detectedGameMouseSensitivity = 0.0f;
            gameMouseSensitivityAutoDetected = false;
            calibratedCountsPerRadian = 0.0f;
            calibratedPitchCountsPerRadian = 0.0f;
            hostMouseDpi = kDefaultHostMouseDpi;
            detectedHostMouseDpi = 0.0f;
            hostMouseDpiAutoDetected = false;
            outputInputDelayMs = kDefaultOutputInputDelayMs;
            outputDebugLog = false;        // default: off
            outputSuppressOutputWhileMenuOpen = false;

            manualScreenWidth = 1920;      // default: 1920 px
            manualScreenHeight = 1080;     // default: 1080 px
            overlayFrameLimit = 0;
            entityHotRateHz.store(300, std::memory_order_release);
            overlayTransparentBackground = false;
            overlaySolidBackgroundColor = ImVec4(1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f, 1.0f);

            // Reset [Humanizer], [Tactical], and [Extrapolation] settings so switching to a
            // legacy or new profile never leaks values from the previous profile.
            SetHumanizerMotionMode(kHumanizerMotionOff);
            humanizerCommitmentMs = 16u;
            humanizerUseGlobalRenderer = true;
            humanizerTextureProfile = "default";
            humanizerProfilesDir = "profiles";
            humanizerDllPathOverride.clear();
            humanizerRngSeed = 7u;
            ApplyTacticalPolicyConfig(TacticalPolicyConfig{});
            ApplyExtrapolationSettings(ExtrapolationSettings{});
        }

        void ApplyAimMode(int mode)
        {
            Tracking = false;
            Flick = false;

            switch (std::clamp(mode, 0, 1)) {
            case 0: Tracking = true; break;
            case 1: Flick = true; break;
            default: break;
            }
        }

        int CurrentAimMode()
        {
            if (Tracking) return 0;
            if (Flick) return 1;
            return 0;
        }

        HeroPreset MakeHeroPresetFromCurrentUnlocked()
        {
            HeroPreset preset{};
            if(aimModeState.enabled) {
                static_cast<AimBehaviorTuning&>(preset)=aimModeState.tuning;
                preset.modeConfigVersion=1;preset.resolvedModeId=aimBehaviorPresetId;
                preset.behaviorConfigs=aimModeState.configs;
            }

            preset.fov = Fov;
            preset.fovMode = ClampFovMode(aimbotFovMode);
            preset.dynamicFovPresetId = preset.fovMode == kFovModeDynamicPreset
                ? ClampDynamicFovPresetId(aimbotDynamicFovPresetId)
                : -1;
            preset.smooth = Smooth;
            if (preset.smooth <= 0.0f)
                preset.smooth = Tracking_smooth > 0.0f ? Tracking_smooth : Flick_smooth;
            preset.bone = NormalizeAimBone(Bone);
            preset.autoBone = autobone;
            preset.aimBoneMask = aimbotBoneMask;
            preset.boneSelectionMode = aimBoneSelectionMode;
            preset.preferredBone = aimPreferredBone;
            preset.aimPriority = aimPriority;
            preset.hitAcceptance = aimHitAcceptance;
            preset.barrierPolicy = aimBarrierPolicy;
            preset.roleUtilityMode = aimRoleUtilityMode;
            preset.hitbox = hitbox;
            preset.aimMode = CurrentAimMode();
            if (preset.aimMode < 0 || preset.aimMode > 1)
                preset.aimMode = 0;
            preset.aimBehavior = aimBehavior;
            preset.aimBehaviorPresetId = aimBehaviorPresetId;
            preset.aimMethod = AimBehaviorMethod(aimBehavior);
            preset.pidP = aimPidP;
            preset.pidI = aimPidI;
            preset.pidD = aimPidD;
            preset.pidMaxIntegral = aimPidMaxIntegral;
            preset.pidDeadzone = aimPidDeadzone;
            preset.bezierControlPoints = aimBezierControlPoints;
            preset.bezierCurvature = aimBezierCurvature;
            preset.bezierSpeed = aimBezierSpeed;
            preset.key = aim_key;
            preset.autoshot = aimbotAutoshot;
            preset.keepFiring = aimbotKeepFiring;
            preset.requireActionHeld = aimbotRequireActionHeld;
            preset.prediction = true;
            preset.predictionMode = 0;
            preset.predictFovEntry = aimbotPredictFovEntry;
            preset.fovEntryPredictionMs = aimbotFovEntryPredictionMs;
            preset.fovEntryMaxOutsideDeg = aimbotFovEntryMaxOutsideDeg;
            preset.firePolicy = aimbotFirePolicy;
            preset.maxHeadDistance = aimbotMaxHead;
            preset.stickiness = aimbotStickiness;
            preset.pitchScale = aimbotPitchScale;
            preset.priority = aimbotPriority;
            preset.aimPlan = aimPlan;
            preset.targetTeam = aimbotTeam;
            preset.maxAimTime = aimbotMaxAim;
            preset.minCharge = aimbotMinCharge;
            preset.maxCharge = aimbotMaxCharge;
            preset.ignoreInvisible = aimbotIgnoreInvisible;
            preset.contourEnabled = aimbotContourEnabled;
            preset.traceCondition = aimbotTrace;
            preset.unlockCondition = aimbotUnlock;
            preset.lockTime = aimbotLockTime;
            preset.maxDistance = aimbotMaxDist;
            preset.minDistance = aimbotMinDist;
            preset.trackingDeadzone = aimbotTrackingDeadzone;
            preset.flickShotClampMs = aimbotFlickShotClampMs;
            preset.flickPostFireDelayMs = aimbotFlickPostFireDelayMs;
            preset.magneticShotIntervalMs = aimbotMagneticShotIntervalMs;
            preset.magneticPostFirePauseMs = aimbotMagneticPostFirePauseMs;
            preset.magneticRecoveryMs = aimbotMagneticRecoveryMs;
            preset.magneticPostFireYawScale = aimbotMagneticPostFireYawScale;
            preset.magneticPostFirePitchScale = aimbotMagneticPostFirePitchScale;
            preset.magneticPreFireBoostWindowMs = aimbotMagneticPreFireBoostWindowMs;
            preset.magneticPreFireBoostScale = aimbotMagneticPreFireBoostScale;
            preset.flickTrajectoryWait = aimbotFlickTrajectoryWait;
            preset.flickTrajectoryWaitMs = aimbotFlickTrajectoryWaitMs;
            preset.flickTrajectoryApexWindowMs = aimbotFlickTrajectoryApexWindowMs;
            preset.flick2ndTriggerGate = aimbotFlick2ndTriggerGate;
            preset.flick2ndBoxPadding = aimbotFlick2ndBoxPadding;
            preset.flick2ndInnerRadius = aimbotFlick2ndInnerRadius;
            preset.flick2ndInnerSmoothScale = aimbotFlick2ndInnerSmoothScale;
            preset.flick2ndInnerMethod = aimbotFlick2ndInnerMethod;
            preset.trigger.enabled = triggerbot;
            preset.trigger.action = aimbotAttack;
            preset.trigger.mode = triggerbotMode;
            preset.trigger.key = triggerbotKey;
            preset.trigger.shotInterval = triggerbotShotInterval;
            preset.trigger.chargeAware = triggerbotChargeAware;
            preset.trigger.minCharge = triggerbotMinCharge;
            preset.trigger.maxCharge = triggerbotMaxCharge;
            preset.trigger.disableWhileReloading = triggerbotDisableWhileReloading;
            preset.trigger.ignoreInvisible = triggerbotIgnoreInvisible;
            preset.trigger.boneMask = triggerbotBoneMask;
            return ValidateHeroPresetValue(preset);
        }

        HeroPreset MakeHeroAimPresetFromCurrentUnlocked()
        {
            return MakeHeroPresetFromCurrentUnlocked();
        }

        HeroPreset MakeHeroTriggerPresetFromCurrentUnlocked()
        {
            auto preset = MakeHeroPresetFromCurrentUnlocked();
            preset.aimPlan.groups.clear();
            preset.aimPlan.overrideMotion = false;
            return preset;
        }

        void ApplyHeroAimPresetUnlocked(const HeroPreset& rawPreset)
        {
            const HeroPreset preset = ValidateHeroPresetValue(rawPreset);
            aimModeState={true,static_cast<const AimBehaviorTuning&>(preset),preset.aimPlan.motion,preset.behaviorConfigs};
            Fov = preset.fov;
            aimbotFovMode = preset.fovMode;
            aimbotDynamicFovPresetId = preset.dynamicFovPresetId;
            Smooth = preset.smooth;
            Tracking_smooth = preset.smooth;
            Flick_smooth = preset.smooth;
            Bone = NormalizeAimBone(preset.bone);
            autobone = preset.autoBone;
            aimbotBoneMask = preset.aimBoneMask;
            aimBoneSelectionMode = preset.boneSelectionMode;
            aimPreferredBone = preset.preferredBone;
            aimPriority = preset.aimPriority;
            aimHitAcceptance = preset.hitAcceptance;
            aimBarrierPolicy = preset.barrierPolicy;
            aimRoleUtilityMode = preset.roleUtilityMode;
            hitbox = preset.hitbox;
            Prediction = true;
            aimbotPredictionMode = 0;
            aimbotPredictFovEntry = preset.predictFovEntry;
            aimbotFovEntryPredictionMs = preset.fovEntryPredictionMs;
            aimbotFovEntryMaxOutsideDeg = preset.fovEntryMaxOutsideDeg;
            aimbotPriority = preset.priority;
            aimPlan = preset.aimPlan;
            aimbotTeam = preset.targetTeam;
            aimbotAttack = preset.trigger.action;
            aimBehavior = preset.aimBehavior;
            aimBehaviorPresetId = preset.aimBehaviorPresetId;
            aim_key = preset.key;
            aimbotAutoshot = preset.autoshot;
            aimbotKeepFiring = preset.keepFiring;
            aimbotRequireActionHeld = preset.requireActionHeld;
            aimbotFirePolicy = preset.firePolicy;
            aimbotMaxHead = preset.maxHeadDistance;
            aimbotStickiness = preset.stickiness;
            aimbotPitchScale = preset.pitchScale;
            aimbotMaxAim = preset.maxAimTime;
            aimbotMinCharge = preset.minCharge;
            aimbotMaxCharge = preset.maxCharge;
            aimbotIgnoreInvisible = preset.ignoreInvisible;
            aimbotContourEnabled = preset.contourEnabled;
            aimbotTrace = preset.traceCondition;
            aimbotUnlock = preset.unlockCondition;
            aimbotLockTime = preset.lockTime;
            aimbotMaxDist = preset.maxDistance;
            aimbotMinDist = preset.minDistance;
            aimbotTrackingDeadzone = preset.trackingDeadzone;
            aimbotFlickShotClampMs = preset.flickShotClampMs;
            aimbotFlickPostFireDelayMs = preset.flickPostFireDelayMs;
            aimbotMagneticShotIntervalMs = preset.magneticShotIntervalMs;
            aimbotMagneticPostFirePauseMs = preset.magneticPostFirePauseMs;
            aimbotMagneticRecoveryMs = preset.magneticRecoveryMs;
            aimbotMagneticPostFireYawScale = preset.magneticPostFireYawScale;
            aimbotMagneticPostFirePitchScale = preset.magneticPostFirePitchScale;
            aimbotMagneticPreFireBoostWindowMs = preset.magneticPreFireBoostWindowMs;
            aimbotMagneticPreFireBoostScale = preset.magneticPreFireBoostScale;
            aimbotFlickTrajectoryWait = preset.flickTrajectoryWait;
            aimbotFlickTrajectoryWaitMs = preset.flickTrajectoryWaitMs;
            aimbotFlickTrajectoryApexWindowMs = preset.flickTrajectoryApexWindowMs;
            aimbotFlick2ndTriggerGate = preset.flick2ndTriggerGate;
            aimbotFlick2ndBoxPadding = preset.flick2ndBoxPadding;
            aimbotFlick2ndInnerRadius = preset.flick2ndInnerRadius;
            aimbotFlick2ndInnerSmoothScale = preset.flick2ndInnerSmoothScale;
            aimbotFlick2ndInnerMethod = preset.flick2ndInnerMethod;
            ApplyAimMode(IsTrackingBehavior(preset.aimBehavior) ? 0 : 1);
        }

        void ApplyHeroTriggerPresetUnlocked(const HeroPreset& rawPreset)
        {
            const HeroPreset preset = ValidateHeroPresetValue(rawPreset);
            aimPlan = preset.aimPlan;
            triggerbot = preset.trigger.enabled;
            aimbotAttack = preset.trigger.action;
            triggerbotMode = preset.trigger.mode;
            triggerbotKey = preset.trigger.key;
            if (triggerbotMode == 2)
                triggerbotToggleActive = false;
            triggerbotShotInterval = preset.trigger.shotInterval;
            triggerbotChargeAware = preset.trigger.chargeAware;
            triggerbotMinCharge = preset.trigger.minCharge;
            triggerbotMaxCharge = preset.trigger.maxCharge;
            triggerbotDisableWhileReloading = preset.trigger.disableWhileReloading;
            triggerbotIgnoreInvisible = preset.trigger.ignoreInvisible;
            triggerbotBoneMask = preset.trigger.boneMask;
            aimBarrierPolicy = preset.barrierPolicy;
            triggerbot2 = false;
            triggerbotToggleActive2 = false;
            hitbox = preset.hitbox;
            Prediction = true;
            aimbotTeam = preset.targetTeam;
        }

        void ApplyHeroPresetUnlocked(const HeroPreset& rawPreset)
        {
            ApplyHeroAimPresetUnlocked(rawPreset);
            ApplyHeroTriggerPresetUnlocked(rawPreset);
        }

        template <typename Allocator>
        void AddJsonString(rapidjson::Value& object, const char* key, const std::string& value, Allocator& allocator)
        {
            rapidjson::Value jsonKey;
            jsonKey.SetString(key, allocator);
            rapidjson::Value jsonValue;
            jsonValue.SetString(value.c_str(), static_cast<rapidjson::SizeType>(value.size()), allocator);
            object.AddMember(jsonKey, jsonValue, allocator);
        }

        template <typename Allocator>
        void AddJsonBool(rapidjson::Value& object, const char* key, bool value, Allocator& allocator)
        {
            rapidjson::Value jsonKey;
            jsonKey.SetString(key, allocator);
            object.AddMember(jsonKey, value, allocator);
        }

        template <typename Allocator>
        void AddJsonInt(rapidjson::Value& object, const char* key, int value, Allocator& allocator)
        {
            rapidjson::Value jsonKey;
            jsonKey.SetString(key, allocator);
            object.AddMember(jsonKey, value, allocator);
        }

        template <typename Allocator>
        void AddJsonFloat(rapidjson::Value& object, const char* key, float value, Allocator& allocator)
        {
            rapidjson::Value jsonKey;
            jsonKey.SetString(key, allocator);
            object.AddMember(jsonKey, value, allocator);
        }

        template <typename Allocator>
        rapidjson::Value PredictionProfileToJson(const PredictionProfile& profile,
                                                 Allocator& allocator)
        {
            rapidjson::Value value(rapidjson::kObjectType);
            AddJsonString(value, "profileId", profile.profileId, allocator);
            AddJsonInt(value, "configVersion", profile.configVersion, allocator);
            AddJsonString(value, "heroId", std::to_string(profile.heroId), allocator);
            AddJsonInt(value, "actionId", profile.actionId, allocator);
            AddJsonString(value, "algorithmProfileId", profile.algorithmProfileId, allocator);
            AddJsonInt(value, "algorithm", OW::ClampPredictionAlgorithm(profile.algorithm), allocator);
            AddJsonBool(value, "enabledByDefault", profile.projectile.enabledByDefault, allocator);
            AddJsonFloat(value, "projectileSpeed", profile.projectile.projectileSpeed, allocator);
            AddJsonBool(value, "gravity", profile.projectile.gravity, allocator);
            AddJsonFloat(value, "gravityAcceleration", profile.projectile.gravityAcceleration, allocator);
            AddJsonFloat(value, "projectileRadius", profile.projectile.projectileRadius, allocator);
            if (profile.inheritInstantHitRadius)
                AddJsonBool(value, "inheritInstantHitRadius", *profile.inheritInstantHitRadius, allocator);
            AddJsonFloat(value, "chargeMinSpeed", profile.projectile.chargeMinSpeed, allocator);
            AddJsonFloat(value, "chargeMaxSpeed", profile.projectile.chargeMaxSpeed, allocator);
            AddJsonBool(value, "directHitOnly", profile.projectile.directHitOnly, allocator);
            AddJsonFloat(value, "launchDirectionUpBias", profile.projectile.launchDirectionUpBias, allocator);
            AddJsonFloat(value, "castDelayMs", profile.projectile.castDelayMs, allocator);
            return value;
        }

        template <typename Allocator>
        rapidjson::Value PredictionProfilesToJson(Allocator& allocator, float& instantHitRadius)
        {
            rapidjson::Value value(rapidjson::kObjectType);
            for (const PredictionProfile& profile : SnapshotPredictionProfiles(&instantHitRadius)) {
                rapidjson::Value key;
                key.SetString(profile.profileId.c_str(),
                              static_cast<rapidjson::SizeType>(profile.profileId.size()),
                              allocator);
                value.AddMember(key, PredictionProfileToJson(profile, allocator), allocator);
            }
            return value;
        }

        template <typename Allocator>
        rapidjson::Value TriggerPresetToJson(const TriggerPreset& rawPreset, Allocator& allocator)
        {
            const TriggerPreset preset = ValidateTriggerPresetValue(rawPreset);
            rapidjson::Value value(rapidjson::kObjectType);
            AddJsonBool(value, "enabled", preset.enabled, allocator);
            AddJsonInt(value, "action", preset.action, allocator);
            AddJsonInt(value, "mode", preset.mode, allocator);
            AddJsonInt(value, "key", preset.key, allocator);
            AddJsonFloat(value, "shotInterval", preset.shotInterval, allocator);
            AddJsonBool(value, "chargeAware", preset.chargeAware, allocator);
            AddJsonFloat(value, "minCharge", preset.minCharge, allocator);
            AddJsonFloat(value, "maxCharge", preset.maxCharge, allocator);
            AddJsonBool(value, "disableWhileReloading", preset.disableWhileReloading, allocator);
            AddJsonInt(value, "visibilityMode",
                static_cast<int>(TargetVisibilityFromLegacyIgnoreInvisible(preset.ignoreInvisible)), allocator);
            AddJsonInt(value, "boneMask", static_cast<int>(preset.boneMask), allocator);
            AddJsonBool(value, "drawHitbox", preset.drawHitbox, allocator);
            return value;
        }

        template <typename Allocator>
        rapidjson::Value HeroPresetToJson(const HeroPreset& rawPreset, Allocator& allocator)
        {
            const HeroPreset preset = ValidateHeroPresetValue(rawPreset);
            rapidjson::Value value(rapidjson::kObjectType);
            AddJsonFloat(value, "fov", preset.fov, allocator);
            AddJsonInt(value, "fovMode", preset.fovMode, allocator);
            AddJsonInt(value, "dynamicFovPresetId", preset.dynamicFovPresetId, allocator);
            AddJsonFloat(value, "smooth", preset.smooth, allocator);
            AddJsonInt(value, "bone", preset.bone, allocator);
            AddJsonBool(value, "autoBone", preset.autoBone, allocator);
            AddJsonInt(value, "aimBoneMask", static_cast<int>(preset.aimBoneMask), allocator);
            AddJsonInt(value, "boneSelectionMode", preset.boneSelectionMode, allocator);
            AddJsonInt(value, "preferredBone", preset.preferredBone, allocator);
            AddJsonInt(value, "aimPriority", preset.aimPriority, allocator);
            AddJsonInt(value, "hitAcceptance", preset.hitAcceptance, allocator);
            AddJsonInt(value, "barrierPolicy", preset.barrierPolicy, allocator);
            AddJsonInt(value, "roleUtilityMode", preset.roleUtilityMode, allocator);
            AddJsonFloat(value, "hitboxScale", preset.hitbox, allocator);
            AddJsonInt(value, "aimMode", preset.aimMode, allocator);
            AddJsonInt(value, "aimBehavior", preset.aimBehavior, allocator);
            AddJsonInt(value, "aimBehaviorPresetId", preset.aimBehaviorPresetId, allocator);
            AddJsonInt(value,"aimMethod",preset.aimMethod,allocator);
            AddJsonInt(value, "key", preset.key, allocator);
            AddJsonBool(value, "requireActionHeld", preset.requireActionHeld, allocator);
            AddJsonBool(value, "prediction", preset.prediction, allocator);
            AddJsonInt(value, "predictionMode", preset.predictionMode, allocator);
            AddJsonInt(value, "predictionAlgorithm", preset.predictionAlgorithm, allocator);
            AddJsonBool(value, "predictFovEntry", preset.predictFovEntry, allocator);
            AddJsonFloat(value, "fovEntryPredictionMs", preset.fovEntryPredictionMs, allocator);
            AddJsonFloat(value, "fovEntryMaxOutsideDeg", preset.fovEntryMaxOutsideDeg, allocator);
            AddJsonFloat(value, "maxHeadDistance", preset.maxHeadDistance, allocator);
            AddJsonFloat(value, "stickiness", preset.stickiness, allocator);
            AddJsonFloat(value, "pitchScale", preset.pitchScale, allocator);
            AddJsonInt(value, "priority", preset.priority, allocator);
            value.AddMember("aimPlan", AimPlan::Json::PlanJson(preset.aimPlan,allocator),allocator);
            AddJsonInt(value,"modeConfigVersion",1,allocator);
            AddJsonInt(value,"releaseConfigVersion",preset.releaseConfigVersion,allocator);
            value.AddMember("modeTuning",ModeJson::TuningJson(preset,allocator),allocator);
            value.AddMember("behaviorConfigs",ModeJson::ConfigsJson(preset.behaviorConfigs,allocator),allocator);
            AddJsonInt(value, "allyKey", preset.allyKey, allocator);
            AddJsonFloat(value, "allyHealthMaxPercent", preset.allyHealthMaxPercent, allocator);
            AddJsonInt(value, "allyBoneMask", static_cast<int>(preset.allyBoneMask), allocator);
            AddJsonBool(value, "ignoreSombraStealth", preset.ignoreSombraStealth, allocator);
            AddJsonBool(value, "requireTargetable", preset.requireTargetable, allocator);
            AddJsonInt(value, "targetTeam", preset.targetTeam, allocator);
            AddJsonBool(value, "contourEnabled", preset.contourEnabled, allocator);
            AddJsonFloat(value, "maxAimTime", preset.maxAimTime, allocator);
            AddJsonFloat(value, "minCharge", preset.minCharge, allocator);
            AddJsonFloat(value, "maxCharge", preset.maxCharge, allocator);
            AddJsonInt(value, "visibilityMode",
                static_cast<int>(TargetVisibilityFromLegacyIgnoreInvisible(preset.ignoreInvisible)), allocator);
            AddJsonInt(value, "traceCondition", preset.traceCondition, allocator);
            AddJsonInt(value, "unlockCondition", preset.unlockCondition, allocator);
            AddJsonFloat(value, "lockTime", preset.lockTime, allocator);
            AddJsonFloat(value, "maxDistance", preset.maxDistance, allocator);
            AddJsonFloat(value, "minDistance", preset.minDistance, allocator);
            AddJsonFloat(value, "maxTargetSpeedMps", preset.maxTargetSpeedMps, allocator);
            AddJsonFloat(value, "trackingDeadzone", preset.trackingDeadzone, allocator);
            AddJsonFloat(value, "flickShotClampMs", preset.flickShotClampMs, allocator);
            AddJsonFloat(value, "flickPostFireDelayMs", preset.flickPostFireDelayMs, allocator);
            AddJsonFloat(value, "magneticShotIntervalMs", preset.magneticShotIntervalMs, allocator);
            AddJsonFloat(value, "magneticPostFirePauseMs", preset.magneticPostFirePauseMs, allocator);
            AddJsonFloat(value, "magneticRecoveryMs", preset.magneticRecoveryMs, allocator);
            AddJsonFloat(value, "magneticPostFireYawScale", preset.magneticPostFireYawScale, allocator);
            AddJsonFloat(value, "magneticPostFirePitchScale", preset.magneticPostFirePitchScale, allocator);
            AddJsonFloat(value, "magneticPreFireBoostWindowMs", preset.magneticPreFireBoostWindowMs, allocator);
            AddJsonFloat(value, "magneticPreFireBoostScale", preset.magneticPreFireBoostScale, allocator);
            AddJsonBool(value, "flickTrajectoryWait", preset.flickTrajectoryWait, allocator);
            AddJsonFloat(value, "flickTrajectoryWaitMs", preset.flickTrajectoryWaitMs, allocator);
            AddJsonFloat(value, "flickTrajectoryApexWindowMs", preset.flickTrajectoryApexWindowMs, allocator);
            AddJsonBool(value, "flick2ndTriggerGate", preset.flick2ndTriggerGate, allocator);
            AddJsonFloat(value, "flick2ndBoxPadding", preset.flick2ndBoxPadding, allocator);
            AddJsonFloat(value, "flick2ndInnerRadius", preset.flick2ndInnerRadius, allocator);
            AddJsonFloat(value, "flick2ndInnerSmoothScale", preset.flick2ndInnerSmoothScale, allocator);
            AddJsonInt(value, "flick2ndInnerMethod", preset.flick2ndInnerMethod, allocator);
            rapidjson::Value trigger = TriggerPresetToJson(preset.trigger, allocator);
            rapidjson::Value triggerKey;
            triggerKey.SetString("trigger", allocator);
            value.AddMember(triggerKey, trigger, allocator);
            return value;
        }

        template <typename Allocator>
        rapidjson::Value HeroSlotToJson(const HeroSlotPreset& rawSlot, int slotIndex, Allocator& allocator)
        {
            HeroSlotPreset slot = rawSlot;
            slot.name = NormalizeHeroSlotName(slot.name, slotIndex);
            slot.preset = ValidateHeroPresetValue(slot.preset);

            rapidjson::Value value(rapidjson::kObjectType);
            AddJsonString(value, "name", slot.name, allocator);
            AddJsonString(value, "stableId", std::to_string(slot.stableId), allocator);
            AddJsonBool(value, "present", slot.present, allocator);
            AddJsonBool(value, "enabled", slot.enabled, allocator);
            AddJsonInt(value, "scopeRequirement", static_cast<int>(
                NormalizeAimScopeRequirement(static_cast<int>(slot.scopeRequirement))), allocator);
            rapidjson::Value preset = HeroPresetToJson(slot.preset, allocator);
            if (auto trigger = preset.FindMember("trigger");
                trigger != preset.MemberEnd() && trigger->value.IsObject()) {
                // Hero slots use the outer `enabled` member. Do not persist a
                // second trigger enable switch inside the preset.
                trigger->value.RemoveMember("enabled");
            }
            rapidjson::Value presetKey;
            presetKey.SetString("preset", allocator);
            value.AddMember(presetKey, preset, allocator);
            return value;
        }

        template <typename Allocator>
        rapidjson::Value HeroSlotsToJson(const std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots,
                                         Allocator& allocator)
        {
            rapidjson::Value heroObject(rapidjson::kObjectType);
            rapidjson::Value slotArray(rapidjson::kArrayType);
            for (int slotIndex = 0; slotIndex < kHeroPresetSlotCount; ++slotIndex) {
                rapidjson::Value slot = HeroSlotToJson(
                    slots[static_cast<size_t>(slotIndex)],
                    slotIndex,
                    allocator);
                slotArray.PushBack(slot, allocator);
            }

            rapidjson::Value slotsKey;
            slotsKey.SetString("slots", allocator);
            heroObject.AddMember(slotsKey, slotArray, allocator);
            return heroObject;
        }

        template <typename Allocator>
        rapidjson::Value HeroPresetStoreToJson(const HeroPresetStore& store, Allocator& allocator)
        {
            rapidjson::Value value(rapidjson::kObjectType);
            // Stable key order keeps autosave comparisons and snapshot serialization deterministic.
            std::vector<uint64_t> heroIds;
            heroIds.reserve(store.size());
            for (const auto& item : store)
                heroIds.push_back(item.first);
            std::sort(heroIds.begin(), heroIds.end());
            for (uint64_t heroId : heroIds) {
                const auto item = store.find(heroId);
                if (item == store.end())
                    continue;
                const std::string heroKeyText = ToText(item->first);
                rapidjson::Value heroKey;
                heroKey.SetString(heroKeyText.c_str(),
                                  static_cast<rapidjson::SizeType>(heroKeyText.size()),
                                  allocator);
                rapidjson::Value heroSlots = HeroSlotsToJson(item->second, allocator);
                value.AddMember(heroKey, heroSlots, allocator);
            }
            return value;
        }

        template <typename Allocator>
        rapidjson::Value HeroSkillSequenceStepToJson(const HeroSkillSequenceStep& step, Allocator& allocator)
        {
            rapidjson::Value value(rapidjson::kObjectType);
            AddJsonInt(value, "buttonMask", step.buttonMask, allocator);
            AddJsonInt(value, "durationMs", step.durationMs, allocator);
            AddJsonFloat(value, "speedScale", step.speedScale, allocator);
            AddJsonInt(value, "jitterMs", step.jitterMs, allocator);
            return value;
        }

        template <typename Allocator>
        rapidjson::Value HeroSkillSettingsToJson(const HeroSkillSettings& rawSettings, Allocator& allocator)
        {
            const HeroSkillSettings settings = ValidateHeroSkillSettingsValue(rawSettings);
            rapidjson::Value value(rapidjson::kObjectType);
            AddJsonBool(value, "enabled", settings.enabled, allocator);
            AddJsonInt(value, "key", settings.key, allocator);
            AddJsonInt(value, "skillKey", settings.skillKey, allocator);
            AddJsonFloat(value, "healthThreshold", settings.healthThreshold, allocator);
            AddJsonFloat(value, "enemyHealthThreshold", settings.enemyHealthThreshold, allocator);
            AddJsonFloat(value, "allyHealthThreshold", settings.allyHealthThreshold, allocator);
            AddJsonFloat(value, "distance", settings.distance, allocator);
            AddJsonInt(value, "mode", settings.mode, allocator);
            AddJsonFloat(value, "cooldown", settings.cooldown, allocator);
            AddJsonBool(value, "cooldownGuard", settings.cooldownGuard, allocator);
            AddJsonBool(value, "prediction", settings.prediction, allocator);
            AddJsonInt(value, "predictionAlgorithm", OW::ClampPredictionAlgorithm(settings.predictionAlgorithm), allocator);
            AddJsonInt(value, "minTargets", settings.minTargets, allocator);
            AddJsonFloat(value, "radius", settings.radius, allocator);

            rapidjson::Value sequenceSteps(rapidjson::kArrayType);
            for (const HeroSkillSequenceStep& step : settings.sequenceSteps)
                sequenceSteps.PushBack(HeroSkillSequenceStepToJson(step, allocator), allocator);
            rapidjson::Value sequenceStepsKey;
            sequenceStepsKey.SetString("sequenceSteps", allocator);
            value.AddMember(sequenceStepsKey, sequenceSteps, allocator);

            AddJsonInt(value, "trackingAimBehavior", settings.tracking.aimBehavior, allocator);
            AddJsonInt(value, "trackingAimBehaviorPresetId", settings.tracking.aimBehaviorPresetId, allocator);
            AddJsonFloat(value, "trackingSpeedScale", settings.tracking.speedScale, allocator);
            AddJsonInt(value, "trackingMethod", settings.tracking.method, allocator);
            AddJsonFloat(value, "trackingSmooth", settings.tracking.smooth, allocator);
            AddJsonInt(value, "targetPriority", settings.targetPriority, allocator);
            AddJsonBool(value, "healthTriggerEnabled", settings.healthTriggerEnabled, allocator);
            AddJsonBool(value, "threatTriggerEnabled", settings.threatTriggerEnabled, allocator);
            AddJsonInt(value, "normalThreatMask", settings.normalThreatMask, allocator);
            AddJsonInt(value, "projectileThreatMask", settings.projectileThreatMask, allocator);
            AddJsonBool(value, "projectileThreatEnabled", settings.projectileThreatEnabled, allocator);
            AddJsonBool(value,"automaticAim",settings.automaticAim,allocator);
            AddJsonInt(value,"moveForwardMs",settings.moveForwardMs,allocator);
            AddJsonInt(value,"jumpLeadMs",settings.jumpLeadMs,allocator);
            AddJsonBool(value, "requireVisible", settings.requireVisible, allocator);
            AddJsonBool(value, "allowInvisibleSombra", settings.allowInvisibleSombra, allocator);
            AddJsonInt(value, "targetRoleMask", settings.targetRoleMask, allocator);
            AddJsonBool(value, "pauseAim", settings.pauseAim, allocator);
            AddJsonBool(value, "pauseTrigger", settings.pauseTrigger, allocator);
            AddJsonBool(value, "pauseSkills", settings.pauseSkills, allocator);
            AddJsonFloat(value, "assistanceDelayMs", settings.assistanceDelayMs, allocator);
            AddJsonBool(value, "drawSkillFov", settings.drawSkillFov, allocator);
            AddJsonFloat(value, "skillFovR", settings.skillFovColor.x, allocator);
            AddJsonFloat(value, "skillFovG", settings.skillFovColor.y, allocator);
            AddJsonFloat(value, "skillFovB", settings.skillFovColor.z, allocator);
            AddJsonFloat(value, "skillFovA", settings.skillFovColor.w, allocator);
            AddJsonFloat(value, "trackingFov", settings.tracking.fov, allocator);
            AddJsonInt(value, "trackingBone", settings.tracking.bone, allocator);
            AddJsonFloat(value,"trackingYawScale",settings.tracking.yawScale,allocator);
            AddJsonFloat(value,"trackingPitchScale",settings.tracking.pitchScale,allocator);
            AddJsonFloat(value, "trackingHitboxScale", settings.tracking.hitbox, allocator);
            AddJsonFloat(value, "meleeRadius", settings.meleeRadius, allocator);
            AddJsonInt(value, "meleeHealthMode", settings.meleeHealthMode, allocator);
            AddJsonFloat(value, "meleeHealthPercent", settings.meleeHealthPercent, allocator);
            AddJsonBool(value, "sequencePhaseAwareTracking", settings.sequencePhaseAwareTracking, allocator);
            AddJsonFloat(value, "sequencePostFirePauseMs", settings.sequencePostFirePauseMs, allocator);
            AddJsonFloat(value, "sequenceRecoveryMs", settings.sequenceRecoveryMs, allocator);
            AddJsonFloat(value, "sequencePostFireYawScale", settings.sequencePostFireYawScale, allocator);
            AddJsonFloat(value, "sequencePostFirePitchScale", settings.sequencePostFirePitchScale, allocator);
            AddJsonFloat(value, "sequencePreFireBoostWindowMs", settings.sequencePreFireBoostWindowMs, allocator);
            AddJsonFloat(value, "sequencePreFireBoostScale", settings.sequencePreFireBoostScale, allocator);
            AddJsonInt(value, "pitchDownDurationMs", settings.pitchDownDurationMs, allocator);
            AddJsonFloat(value, "pitchDownDurationJitter", settings.pitchDownDurationJitter, allocator);
            AddJsonFloat(value, "pitchDownTargetAngle", settings.pitchDownTargetAngle, allocator);
            AddJsonFloat(value, "pitchUpOffsetJitter", settings.pitchUpOffsetJitter, allocator);
            AddJsonInt(value, "fireDelayMs", settings.fireDelayMs, allocator);
            AddJsonInt(value, "jumpKeyCode", settings.jumpKeyCode, allocator);
            AddJsonBool(value, "ammoGuard", settings.ammoGuard, allocator);
            AddJsonInt(value, "ammoGuardReserve", settings.ammoGuardReserve, allocator);
            AddJsonInt(value, "zaryaAmmoSource", settings.zaryaAmmoSource, allocator);
            AddJsonInt(value, "zaryaAmmoThreshold", settings.zaryaAmmoThreshold, allocator);
            AddJsonInt(value, "zaryaAmmoJitter", settings.zaryaAmmoJitter, allocator);
            AddJsonFloat(value, "projectileSpeed", settings.projectileSpeed, allocator);
            AddJsonFloat(value, "projectileRadius", settings.projectileRadius, allocator);
            AddJsonBool(value, "projectileGravity", settings.projectileGravity, allocator);
            AddJsonFloat(value, "preFireDelayMs", settings.preFireDelayMs, allocator);
            AddJsonFloat(value, "maxAimTimeMs", settings.maxAimTimeMs, allocator);
            AddJsonFloat(value, "punchMaxHeightAbove", settings.punchMaxHeightAbove, allocator);
            AddJsonFloat(value, "punchMaxHeightBelow", settings.punchMaxHeightBelow, allocator);
            AddJsonFloat(value, "punchFullChargeMs", settings.punchFullChargeMs, allocator);
            AddJsonFloat(value, "punchMaxHoldMs", settings.punchMaxHoldMs, allocator);
            AddJsonFloat(value, "punchReleaseLeadMs", settings.punchReleaseLeadMs, allocator);
            AddJsonInt(value, "punchStateSource", settings.punchStateSource, allocator);
            return value;
        }

        template <typename Allocator>
        rapidjson::Value HeroSkillMapToJson(const std::unordered_map<std::string, HeroSkillSettings>& skills,
                                            Allocator& allocator)
        {
            rapidjson::Value value(rapidjson::kObjectType);
            std::vector<std::string> skillIds;
            skillIds.reserve(skills.size());
            for (const auto& skill : skills) {
                if (!skill.first.empty())
                    skillIds.push_back(skill.first);
            }
            std::sort(skillIds.begin(), skillIds.end());
            for (const std::string& skillId : skillIds) {
                const auto skill = skills.find(skillId);
                if (skill == skills.end())
                    continue;

                rapidjson::Value skillKey;
                skillKey.SetString(skill->first.c_str(),
                                   static_cast<rapidjson::SizeType>(skill->first.size()),
                                   allocator);
                rapidjson::Value settings = HeroSkillSettingsToJson(skill->second, allocator);
                value.AddMember(skillKey, settings, allocator);
            }
            return value;
        }

        template <typename Allocator>
        rapidjson::Value HeroSkillPresetStoreToJson(const HeroSkillPresetStore& store, Allocator& allocator)
        {
            rapidjson::Value value(rapidjson::kObjectType);
            std::vector<uint64_t> heroIds;
            heroIds.reserve(store.size());
            for (const auto& item : store) {
                if (item.first != 0 && !item.second.empty())
                    heroIds.push_back(item.first);
            }
            std::sort(heroIds.begin(), heroIds.end());
            for (uint64_t heroId : heroIds) {
                const auto item = store.find(heroId);
                if (item == store.end())
                    continue;

                const std::string heroKeyText = ToText(item->first);
                rapidjson::Value heroKey;
                heroKey.SetString(heroKeyText.c_str(),
                                  static_cast<rapidjson::SizeType>(heroKeyText.size()),
                                  allocator);
                rapidjson::Value heroSkills = HeroSkillMapToJson(item->second, allocator);
                value.AddMember(heroKey, heroSkills, allocator);
            }
            return value;
        }

        // A failed load must not later be replaced by auto-save or a manual save.
        // Clear only after an explicit successful reload of that sidecar.
        std::vector<std::string> failedHeroLoads;
        bool HeroSaveAllowed(const std::string& path)
        {
            for (const auto& failed : failedHeroLoads)
                if (SamePathText(failed, path))
                    return PersistenceFailure(path, "Reload hero config before saving", ERROR_INVALID_DATA);
            return true;
        }

        // Serializes disk persistence operations independently of Config::mutex.
        // Lock order: persistenceIoMutex -> Config::mutex -> workerMutex_ (never reversed).
        std::mutex persistenceIoMutex;
        // Even = stable, odd = profile/config load in progress; bumped on every full or hero config load
        // so stale queued/in-flight async saves from an old profile can never clobber disk with a newly loaded profile.
        std::atomic<uint64_t> asyncPersistenceEpoch{ 0 };
        void InvalidateAsyncPersistenceForLoad();

        struct ScopedSnapshotConfigView {
            std::unique_ptr<ConfigValues> view;
            ConfigValues* previousView = nullptr;
            bool previousAuthority = false;
            explicit ScopedSnapshotConfigView(const std::shared_ptr<const ConfigValues>& snapshot)
                : view(std::make_unique<ConfigValues>(*snapshot)),
                  previousView(configView),
                  previousAuthority(configAuthority)
            {
                configAuthority = false;
                configView = view.get();
            }
            ~ScopedSnapshotConfigView()
            {
                configView = previousView;
                configAuthority = previousAuthority;
            }
            ScopedSnapshotConfigView(const ScopedSnapshotConfigView&) = delete;
            ScopedSnapshotConfigView& operator=(const ScopedSnapshotConfigView&) = delete;
        };

        std::shared_ptr<const ConfigValues> EnsurePublishedSnapshotUnlocked()
        {
            auto published = publishedConfigValues.load();
            if (!published || published->version != configValuesVersion) {
                published = std::make_shared<const ConfigValues>(CaptureConfigValuesUnlocked());
                publishedConfigValues.store(published);
            }
            return published;
        }

        bool WriteJsonDocumentBody(const std::string& path, const rapidjson::Document& document)
        {
            rapidjson::StringBuffer buffer;
            rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(buffer);
            writer.SetIndent(' ', 2);
            if (!document.Accept(writer)) {
                LogConfig(Diagnostics::LogLevel::Warn,
                    "Failed to serialize hero config JSON for %s.", path.c_str());
                return PersistenceFailure(path, "Serialize hero config", ERROR_INVALID_DATA);
            }
            return WriteAtomicBytes(path, buffer.GetString(), buffer.GetSize());
        }

        bool WriteJsonDocument(const std::string& path, const rapidjson::Document& document)
        {
            if (!HeroSaveAllowed(path)) return false;
            return WriteJsonDocumentBody(path, document);
        }

        bool LoadJsonDocument(const std::string& path, rapidjson::Document& document)
        {
            std::ifstream file(path, std::ios::binary);
            if (!file.is_open())
                return false;

            std::ostringstream buffer;
            buffer << file.rdbuf();
            if (file.bad()) return false;
            const std::string text = buffer.str();
            document.Parse(text.c_str(), text.size());
            if (document.HasParseError() || !document.IsObject()) {
                LogConfig(Diagnostics::LogLevel::Warn,
                    "Ignoring malformed hero config JSON: %s.", path.c_str());
                return false;
            }
            return true;
        }

        bool ReadHeroConfigForLoad(const std::string& path, rapidjson::Document& document)
        {
            const DWORD attributes = GetFileAttributesA(path.c_str());
            const DWORD error = attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
            const bool missing = attributes == INVALID_FILE_ATTRIBUTES &&
                (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND);
            if (!missing && (attributes == INVALID_FILE_ATTRIBUTES ||
                    (attributes & FILE_ATTRIBUTE_DIRECTORY) || !LoadJsonDocument(path, document))) {
                AddUniquePath(failedHeroLoads, path);
                return PersistenceFailure(path, "Load hero config; original file preserved",
                    error == ERROR_SUCCESS ? ERROR_INVALID_DATA : error);
            }
            if (document.IsObject()) {
                const auto version = document.FindMember("version");
                if (version != document.MemberEnd() && version->value.IsInt() &&
                    version->value.GetInt() > kCurrentHeroConfigVersion) {
                    AddUniquePath(failedHeroLoads, path);
                    LogConfig(
                        Diagnostics::LogLevel::Warn,
                        "Rejected newer hero config schema %d in %s. Supported version is %d. Original file preserved.",
                        version->value.GetInt(), path.c_str(), kCurrentHeroConfigVersion);
                    return PersistenceFailure(
                        path, "Load hero config; newer schema preserved", ERROR_REVISION_MISMATCH);
                }
            }
            if(document.IsObject()&&document.HasMember("heroSettings")) {
                rapidjson::StringBuffer buffer;rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);document["heroSettings"].Accept(writer);
                if(!V2::HeroSettings::Decode(buffer.GetString(),false)) {
                    AddUniquePath(failedHeroLoads,path);return PersistenceFailure(path,"Invalid hero UI settings; original file preserved",ERROR_INVALID_DATA);
                }
            }
            std::erase_if(failedHeroLoads, [&](const auto& failed) { return SamePathText(failed, path); });
            return true; // A missing sidecar leaves document null; it is not a parse failure.
        }

        rapidjson::Value* FindOrAddObjectMember(rapidjson::Document& document, const char* key)
        {
            auto& allocator = document.GetAllocator();
            auto member = document.FindMember(key);
            if (member != document.MemberEnd()) {
                if (!member->value.IsObject())
                    member->value.SetObject();
                return &member->value;
            }

            rapidjson::Value jsonKey;
            jsonKey.SetString(key, allocator);
            rapidjson::Value value(rapidjson::kObjectType);
            document.AddMember(jsonKey, value, allocator);
            member = document.FindMember(key);
            return member != document.MemberEnd() ? &member->value : nullptr;
        }

        void UpsertJsonMember(rapidjson::Value& object,
                              const std::string& keyText,
                              rapidjson::Value&& value,
                              rapidjson::Document::AllocatorType& allocator)
        {
            rapidjson::Value key;
            key.SetString(keyText.c_str(), static_cast<rapidjson::SizeType>(keyText.size()), allocator);
            auto member = object.FindMember(key);
            if (member != object.MemberEnd()) {
                member->value = value;
                return;
            }
            object.AddMember(key, value, allocator);
        }

        void AddHeroConfigMetadataWithFallback(rapidjson::Document& document,
                                               const std::string& heroConfigPath,
                                               const std::string& fallbackProfileName)
        {
            auto& allocator = document.GetAllocator();
            const size_t slash = heroConfigPath.find_last_of("\\/");
            std::string profileName = heroConfigPath.substr(slash == std::string::npos ? 0 : slash + 1);
            constexpr const char* suffix = ".heroes.json";
            if (profileName.size() >= std::strlen(suffix) &&
                profileName.compare(profileName.size() - std::strlen(suffix), std::strlen(suffix), suffix) == 0)
                profileName = profileName.substr(0, profileName.size() - std::strlen(suffix)) + ".ini";
            else
                profileName = fallbackProfileName;
            auto version = document.FindMember("version");
            if (version != document.MemberEnd())
                version->value.SetInt(kCurrentHeroConfigVersion);
            else
                AddJsonInt(document, "version", kCurrentHeroConfigVersion, allocator);

            auto profile = document.FindMember("profile");
            if (profile != document.MemberEnd()) {
                profile->value.SetString(profileName.c_str(),
                                         static_cast<rapidjson::SizeType>(profileName.size()),
                                         allocator);
            } else {
                AddJsonString(document, "profile", profileName, allocator);
            }
        }

        void AddHeroConfigMetadata(rapidjson::Document& document, const std::string& heroConfigPath)
        {
            AddHeroConfigMetadataWithFallback(document, heroConfigPath, configFileName);
        }

        rapidjson::Document HeroPresetsDocumentFromSnapshot(
            const std::string& heroConfigPath,
            const std::string& fallbackProfileName,
            const std::shared_ptr<const ConfigValues>& snapshot,
            const std::shared_ptr<const V2::HeroSettings::Store>& heroSettings)
        {
            ScopedSnapshotConfigView viewScope(snapshot);
            rapidjson::Document document;
            document.SetObject();
            auto& allocator = document.GetAllocator();
            AddHeroConfigMetadataWithFallback(document, heroConfigPath, fallbackProfileName);

            rapidjson::Value aimStore = HeroPresetStoreToJson(snapshot->heroAimPresets.Read(), allocator);
            rapidjson::Value triggerStore = HeroPresetStoreToJson(snapshot->heroTriggerPresets.Read(), allocator);
            rapidjson::Value skillStore = HeroSkillPresetStoreToJson(snapshot->heroSkillPresets.Read(), allocator);
            rapidjson::Value aimKey;
            aimKey.SetString("heroAimPresets", allocator);
            rapidjson::Value triggerKey;
            triggerKey.SetString("heroTriggerPresets", allocator);
            rapidjson::Value skillKey;
            skillKey.SetString("heroSkillPresets", allocator);
            rapidjson::Value predictionKey;
            predictionKey.SetString("predictionProfiles", allocator);
            document.AddMember(aimKey, aimStore, allocator);
            document.AddMember(triggerKey, triggerStore, allocator);
            document.AddMember(skillKey, skillStore, allocator);
            float instantHitRadius = kDefaultInstantHitRadius;
            auto predictionProfilesValue = PredictionProfilesToJson(allocator, instantHitRadius);
            document.AddMember(predictionKey, predictionProfilesValue, allocator);
            AddJsonFloat(document, "instantHitDefaultRadius", instantHitRadius, allocator);
            rapidjson::Document runtimeSettings;
            runtimeSettings.Parse(V2::HeroSettings::EncodeSnapshot(heroSettings).c_str());
            rapidjson::Value runtimeCopy; runtimeCopy.CopyFrom(runtimeSettings, allocator);
            document.AddMember("heroSettings", runtimeCopy, allocator);

            return document;
        }

        std::shared_ptr<const std::string> SerializeCompactJsonDocument(const rapidjson::Document& document)
        {
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
            document.Accept(writer);
            return std::make_shared<const std::string>(buffer.GetString(), buffer.GetSize());
        }

        bool SaveHeroPresetsFromSnapshot(
            const std::string& heroConfigPath,
            const std::string& fallbackProfileName,
            const std::shared_ptr<const ConfigValues>& snapshot,
            const std::shared_ptr<const V2::HeroSettings::Store>& heroSettings,
            std::shared_ptr<const std::string>* outCompactJson = nullptr)
        {
            rapidjson::Document document = HeroPresetsDocumentFromSnapshot(
                heroConfigPath, fallbackProfileName, snapshot, heroSettings);
            if (!WriteJsonDocumentBody(heroConfigPath, document))
                return false;
            if (outCompactJson)
                *outCompactJson = SerializeCompactJsonDocument(document);
            return true;
        }

        bool SaveHeroConfigForHeroFromSnapshot(
            const std::string& heroConfigPath,
            const std::string& fallbackProfileName,
            uint64_t heroId,
            const std::shared_ptr<const ConfigValues>& snapshot,
            const std::shared_ptr<const V2::HeroSettings::Store>& heroSettings)
        {
            if (heroId == 0) {
                return SaveHeroPresetsFromSnapshot(heroConfigPath, fallbackProfileName, snapshot, heroSettings);
            }

            ScopedSnapshotConfigView viewScope(snapshot);
            rapidjson::Document document;
            if (!LoadJsonDocument(heroConfigPath, document)) {
                if (PathIsRegularFile(heroConfigPath))
                    return PersistenceFailure(heroConfigPath, "Read existing hero config", ERROR_INVALID_DATA);
                document.SetObject();
            }
            AddHeroConfigMetadataWithFallback(document, heroConfigPath, fallbackProfileName);

            auto& allocator = document.GetAllocator();
            rapidjson::Value* aimObject = FindOrAddObjectMember(document, "heroAimPresets");
            rapidjson::Value* triggerObject = FindOrAddObjectMember(document, "heroTriggerPresets");
            rapidjson::Value* skillObject = FindOrAddObjectMember(document, "heroSkillPresets");
            const std::string heroKey = ToText(heroId);

            const auto& aimPresets = snapshot->heroAimPresets.Read();
            if (aimObject) {
                const auto item = aimPresets.find(heroId);
                if (item != aimPresets.end()) {
                    rapidjson::Value heroSlots = HeroSlotsToJson(item->second, allocator);
                    UpsertJsonMember(*aimObject, heroKey, std::move(heroSlots), allocator);
                }
            }

            const auto& triggerPresets = snapshot->heroTriggerPresets.Read();
            if (triggerObject) {
                const auto item = triggerPresets.find(heroId);
                if (item != triggerPresets.end()) {
                    rapidjson::Value heroSlots = HeroSlotsToJson(item->second, allocator);
                    UpsertJsonMember(*triggerObject, heroKey, std::move(heroSlots), allocator);
                }
            }

            const auto& skillPresets = snapshot->heroSkillPresets.Read();
            if (skillObject) {
                const auto item = skillPresets.find(heroId);
                if (item != skillPresets.end()) {
                    rapidjson::Value heroSkills = HeroSkillMapToJson(item->second, allocator);
                    UpsertJsonMember(*skillObject, heroKey, std::move(heroSkills), allocator);
                }
            }

            float instantHitRadius = kDefaultInstantHitRadius;
            UpsertJsonMember(
                document,
                "predictionProfiles",
                PredictionProfilesToJson(allocator, instantHitRadius),
                allocator);
            UpsertJsonMember(document, "instantHitDefaultRadius", rapidjson::Value(instantHitRadius), allocator);

            const std::string runtimeHeroKey = std::to_string(heroId);
            rapidjson::Document currentUi;
            currentUi.Parse(V2::HeroSettings::EncodeSnapshot(heroSettings).c_str());
            auto* savedUi = FindOrAddObjectMember(document, "heroSettings");
            if (savedUi->ObjectEmpty()) {
                rapidjson::Value copy; copy.CopyFrom(currentUi, allocator); savedUi->Swap(copy);
            } else if (currentUi["heroes"].HasMember(runtimeHeroKey.c_str())) {
                rapidjson::Value* savedHeroes = nullptr;
                if (savedUi->HasMember("heroes") && (*savedUi)["heroes"].IsObject())
                    savedHeroes = &(*savedUi)["heroes"];
                else {
                    rapidjson::Value heroes(rapidjson::kObjectType);
                    if (savedUi->HasMember("heroes")) savedUi->RemoveMember("heroes");
                    savedUi->AddMember("heroes", heroes, allocator);
                    savedHeroes = &(*savedUi)["heroes"];
                }
                rapidjson::Value heroValue;
                heroValue.CopyFrom(currentUi["heroes"][runtimeHeroKey.c_str()], allocator);
                UpsertJsonMember(*savedHeroes, runtimeHeroKey, std::move(heroValue), allocator);
            }
            return WriteJsonDocumentBody(heroConfigPath, document);
        }

        bool SaveHeroSkillConfigFromSnapshot(
            const std::string& heroConfigPath,
            const std::string& fallbackProfileName,
            const std::shared_ptr<const ConfigValues>& snapshot)
        {
            ScopedSnapshotConfigView viewScope(snapshot);
            rapidjson::Document document;
            if (!LoadJsonDocument(heroConfigPath, document)) {
                if (PathIsRegularFile(heroConfigPath))
                    return PersistenceFailure(heroConfigPath, "Read existing hero config", ERROR_INVALID_DATA);
                document.SetObject();
            }
            AddHeroConfigMetadataWithFallback(document, heroConfigPath, fallbackProfileName);

            auto& allocator = document.GetAllocator();
            rapidjson::Value* skillObject = FindOrAddObjectMember(document, "heroSkillPresets");
            if (skillObject) {
                rapidjson::Value skillStore = HeroSkillPresetStoreToJson(snapshot->heroSkillPresets.Read(), allocator);
                skillObject->Swap(skillStore);
            }

            float instantHitRadius = kDefaultInstantHitRadius;
            UpsertJsonMember(
                document,
                "predictionProfiles",
                PredictionProfilesToJson(allocator, instantHitRadius),
                allocator);
            UpsertJsonMember(document, "instantHitDefaultRadius", rapidjson::Value(instantHitRadius), allocator);

            return WriteJsonDocumentBody(heroConfigPath, document);
        }

        rapidjson::Document HeroPresetsDocumentUnlocked(const std::string& heroConfigPath)
        {
            rapidjson::Document document;
            document.SetObject();
            auto& allocator = document.GetAllocator();
            AddHeroConfigMetadata(document, heroConfigPath);

            rapidjson::Value aimStore = HeroPresetStoreToJson(heroAimPresets, allocator);
            rapidjson::Value triggerStore = HeroPresetStoreToJson(heroTriggerPresets, allocator);
            rapidjson::Value skillStore = HeroSkillPresetStoreToJson(heroSkillPresets, allocator);
            rapidjson::Value aimKey;
            aimKey.SetString("heroAimPresets", allocator);
            rapidjson::Value triggerKey;
            triggerKey.SetString("heroTriggerPresets", allocator);
            rapidjson::Value skillKey;
            skillKey.SetString("heroSkillPresets", allocator);
            rapidjson::Value predictionKey;
            predictionKey.SetString("predictionProfiles", allocator);
            document.AddMember(aimKey, aimStore, allocator);
            document.AddMember(triggerKey, triggerStore, allocator);
            document.AddMember(skillKey, skillStore, allocator);
            float instantHitRadius = kDefaultInstantHitRadius;
            auto predictionProfilesValue = PredictionProfilesToJson(allocator, instantHitRadius);
            document.AddMember(predictionKey, predictionProfilesValue, allocator);
            AddJsonFloat(document, "instantHitDefaultRadius", instantHitRadius, allocator);
            rapidjson::Document runtimeSettings;
            runtimeSettings.Parse(V2::HeroSettings::Encode().c_str());
            rapidjson::Value runtimeCopy;runtimeCopy.CopyFrom(runtimeSettings,allocator);
            document.AddMember("heroSettings",runtimeCopy,allocator);

            return document;
        }

        bool SaveHeroPresetsUnlocked(const std::string& heroConfigPath)
        {
            ValidateHeroPresetsUnlocked();
            ValidateHeroSkillPresetsUnlocked();
            return WriteJsonDocument(heroConfigPath, HeroPresetsDocumentUnlocked(heroConfigPath));
        }

        void EnsureCurrentHeroEntryForSaveUnlocked(uint64_t heroId)
        {
            if (heroId == 0)
                return;

            auto ensureStore = [&](HeroPresetSlotKind kind) {
                auto& store = PresetStore(kind);
                auto item = store.find(heroId);
                if (item != store.end()) {
                    NormalizeHeroPresetSlots(item->second, heroId, kind);
                    return;
                }

                auto& slots = store[heroId];
                InitializeBasicHeroPresetSlots(slots, heroId, kind);
            };

            ensureStore(HeroPresetSlotKind::Aim);
            ensureStore(HeroPresetSlotKind::Trigger);
        }

        bool SaveHeroConfigForHeroUnlocked(const std::string& heroConfigPath, uint64_t heroId)
        {
            if (heroId == 0) {
                return SaveHeroPresetsUnlocked(heroConfigPath);
            }
            if (!OW::GameData::IsKnownHeroId(heroId)) {
                LogConfig(
                    Diagnostics::LogLevel::Warn,
                    "Rejected hero config save for unknown hero id 0x%llX.",
                    static_cast<unsigned long long>(heroId));
                return PersistenceFailure(heroConfigPath, "Save unknown hero", ERROR_INVALID_DATA);
            }

            EnsureCurrentHeroEntryForSaveUnlocked(heroId);
            ValidateHeroPresetsUnlocked();
            ValidateHeroSkillPresetsUnlocked();

            rapidjson::Document document;
            if (!LoadJsonDocument(heroConfigPath, document)) {
                if (PathIsRegularFile(heroConfigPath))
                    return PersistenceFailure(heroConfigPath, "Read existing hero config", ERROR_INVALID_DATA);
                document.SetObject();
            }
            AddHeroConfigMetadata(document, heroConfigPath);

            auto& allocator = document.GetAllocator();
            rapidjson::Value* aimObject = FindOrAddObjectMember(document, "heroAimPresets");
            rapidjson::Value* triggerObject = FindOrAddObjectMember(document, "heroTriggerPresets");
            rapidjson::Value* skillObject = FindOrAddObjectMember(document, "heroSkillPresets");
            const std::string heroKey = ToText(heroId);

            if (aimObject) {
                const auto item = heroAimPresets.find(heroId);
                if (item != heroAimPresets.end()) {
                    rapidjson::Value heroSlots = HeroSlotsToJson(item->second, allocator);
                    UpsertJsonMember(*aimObject, heroKey, std::move(heroSlots), allocator);
                }
            }

            if (triggerObject) {
                const auto item = heroTriggerPresets.find(heroId);
                if (item != heroTriggerPresets.end()) {
                    rapidjson::Value heroSlots = HeroSlotsToJson(item->second, allocator);
                    UpsertJsonMember(*triggerObject, heroKey, std::move(heroSlots), allocator);
                }
            }

            if (skillObject) {
                const auto item = heroSkillPresets.find(heroId);
                if (item != heroSkillPresets.end()) {
                    rapidjson::Value heroSkills = HeroSkillMapToJson(item->second, allocator);
                    UpsertJsonMember(*skillObject, heroKey, std::move(heroSkills), allocator);
                }
            }

            float instantHitRadius = kDefaultInstantHitRadius;
            UpsertJsonMember(
                document,
                "predictionProfiles",
                PredictionProfilesToJson(allocator, instantHitRadius),
                allocator);
            UpsertJsonMember(document, "instantHitDefaultRadius", rapidjson::Value(instantHitRadius), allocator);

            const std::string runtimeHeroKey = std::to_string(heroId);
            rapidjson::Document currentUi;currentUi.Parse(V2::HeroSettings::Encode().c_str());
            auto* savedUi=FindOrAddObjectMember(document,"heroSettings");
            if(savedUi->ObjectEmpty()) {rapidjson::Value copy;copy.CopyFrom(currentUi,allocator);savedUi->Swap(copy);}
            else if(currentUi["heroes"].HasMember(runtimeHeroKey.c_str())) {
                rapidjson::Value* savedHeroes=nullptr;
                if(savedUi->HasMember("heroes")&&(*savedUi)["heroes"].IsObject())savedHeroes=&(*savedUi)["heroes"];
                else {rapidjson::Value heroes(rapidjson::kObjectType);if(savedUi->HasMember("heroes"))savedUi->RemoveMember("heroes");savedUi->AddMember("heroes",heroes,allocator);savedHeroes=&(*savedUi)["heroes"];}
                rapidjson::Value heroValue;heroValue.CopyFrom(currentUi["heroes"][runtimeHeroKey.c_str()],allocator);
                UpsertJsonMember(*savedHeroes,runtimeHeroKey,std::move(heroValue),allocator);
            }
            return WriteJsonDocument(heroConfigPath, document);
        }

        bool SaveHeroSkillConfigUnlocked(const std::string& heroConfigPath)
        {
            ValidateHeroSkillPresetsUnlocked();

            rapidjson::Document document;
            if (!LoadJsonDocument(heroConfigPath, document)) {
                if (PathIsRegularFile(heroConfigPath))
                    return PersistenceFailure(heroConfigPath, "Read existing hero config", ERROR_INVALID_DATA);
                document.SetObject();
            }
            AddHeroConfigMetadata(document, heroConfigPath);

            auto& allocator = document.GetAllocator();
            rapidjson::Value* skillObject = FindOrAddObjectMember(document, "heroSkillPresets");
            if (skillObject) {
                rapidjson::Value skillStore = HeroSkillPresetStoreToJson(heroSkillPresets, allocator);
                skillObject->Swap(skillStore);
            }

            float instantHitRadius = kDefaultInstantHitRadius;
            UpsertJsonMember(
                document,
                "predictionProfiles",
                PredictionProfilesToJson(allocator, instantHitRadius),
                allocator);
            UpsertJsonMember(document, "instantHitDefaultRadius", rapidjson::Value(instantHitRadius), allocator);

            return WriteJsonDocument(heroConfigPath, document);
        }

        bool ReadJsonBool(const rapidjson::Value& object, const char* key, bool def)
        {
            const auto item = object.FindMember(key);
            return item != object.MemberEnd() && item->value.IsBool()
                ? item->value.GetBool()
                : def;
        }

        int ReadJsonInt(const rapidjson::Value& object, const char* key, int def)
        {
            const auto item = object.FindMember(key);
            return item != object.MemberEnd() && item->value.IsInt()
                ? item->value.GetInt()
                : def;
        }

        TargetVisibilityMode ReadTargetVisibilityMode(const rapidjson::Value& object,
                                                      const char* key,
                                                      const char* legacyKey,
                                                      bool legacyDefault)
        {
            if (object.HasMember(key))
                return ClampTargetVisibilityMode(ReadJsonInt(
                    object, key,
                    static_cast<int>(TargetVisibilityFromLegacyIgnoreInvisible(legacyDefault))));
            return TargetVisibilityFromLegacyIgnoreInvisible(
                ReadJsonBool(object, legacyKey, legacyDefault));
        }

        float ReadJsonFloat(const rapidjson::Value& object, const char* key, float def)
        {
            const auto item = object.FindMember(key);
            return item != object.MemberEnd() && item->value.IsNumber()
                ? item->value.GetFloat()
                : def;
        }

        float ReadJsonFov(const rapidjson::Value& object,
                          const char* key,
                          float def,
                          bool legacyApertureValue)
        {
            const auto item = object.FindMember(key);
            if (item == object.MemberEnd() || !item->value.IsNumber())
                return def;
            const float value = item->value.GetFloat();
            return legacyApertureValue
                ? DecodeFovDeg(value, true, "HeroConfig", key)
                : value;
        }

        float ReadJsonHitboxScaleCompat(const rapidjson::Value& object,
                                        const char* scaleKey,
                                        const char* legacyRadiusKey,
                                        float def)
        {
            const auto scale = object.FindMember(scaleKey);
            if (scale != object.MemberEnd() && scale->value.IsNumber())
                return ClampHitboxScalePercent(scale->value.GetFloat());

            const auto legacy = object.FindMember(legacyRadiusKey);
            if (legacy != object.MemberEnd() && legacy->value.IsNumber())
                return LegacyHitboxRadiusToScalePercent(legacy->value.GetFloat());

            return ClampHitboxScalePercent(def);
        }

        std::string ReadJsonString(const rapidjson::Value& object, const char* key, const std::string& def)
        {
            const auto item = object.FindMember(key);
            return item != object.MemberEnd() && item->value.IsString()
                ? std::string(item->value.GetString(), item->value.GetStringLength())
                : def;
        }

        PredictionProfile ReadPredictionProfileJson(const rapidjson::Value& value,
                                                     const std::string& fallbackId)
        {
            PredictionProfile profile{};
            if (!value.IsObject()) {
                profile.profileId = fallbackId;
                return profile;
            }
            profile.profileId = ReadJsonString(value, "profileId", fallbackId);
            profile.configVersion = ReadJsonInt(value, "configVersion", 1);
            const std::string heroId = ReadJsonString(value, "heroId", "0");
            try {
                profile.heroId = static_cast<uint64_t>(std::stoull(heroId));
            } catch (...) {
                profile.heroId = 0;
            }
            profile.actionId = ReadJsonInt(value, "actionId", 0);
            profile.algorithmProfileId = ReadJsonString(value, "algorithmProfileId", "default");
            const int storedAlgorithm = ReadJsonInt(value, "algorithm", profile.algorithm);
            profile.algorithm = OW::ClampPredictionAlgorithm(storedAlgorithm);
            if (profile.algorithmProfileId == "default" || storedAlgorithm != profile.algorithm ||
                profile.algorithmProfileId == "legacy_linear_relative_motion" ||
                profile.algorithmProfileId == "ballistic_intercept_relative_motion")
                profile.algorithmProfileId = OW::PredictionAlgorithmId(profile.algorithm);
            profile.projectile.enabledByDefault = ReadJsonBool(value, "enabledByDefault", false);
            profile.projectile.projectileSpeed = ReadJsonFloat(value, "projectileSpeed", 0.0f);
            profile.projectile.gravity = ReadJsonBool(value, "gravity", false);
            profile.projectile.gravityAcceleration = ReadJsonFloat(value, "gravityAcceleration", 9.8f);
            profile.projectile.projectileRadius = ReadJsonFloat(value, "projectileRadius", 0.0f);
            const auto inheritance = value.FindMember("inheritInstantHitRadius");
            if (inheritance != value.MemberEnd() && inheritance->value.IsBool())
                profile.inheritInstantHitRadius = inheritance->value.GetBool();
            profile.projectile.chargeMinSpeed = ReadJsonFloat(value, "chargeMinSpeed", 0.0f);
            profile.projectile.chargeMaxSpeed = ReadJsonFloat(value, "chargeMaxSpeed", 0.0f);
            profile.projectile.directHitOnly = ReadJsonBool(value, "directHitOnly", true);
            profile.projectile.launchDirectionUpBias = ReadJsonFloat(value, "launchDirectionUpBias", 0.0f);
            profile.projectile.castDelayMs = ReadJsonFloat(value, "castDelayMs", 0.0f);
            if (profile.profileId.empty())
                profile.profileId = fallbackId;
            return profile;
        }

        void LoadPredictionProfilesJson(const rapidjson::Value& document)
        {
            std::lock_guard<std::mutex> lock(predictionProfilesMutex);
            predictionProfiles.clear();
            const float radius = document.IsObject()
                ? ReadJsonFloat(document, "instantHitDefaultRadius", kDefaultInstantHitRadius)
                : kDefaultInstantHitRadius;
            instantHitDefaultRadius = std::isfinite(radius)
                ? std::clamp(radius, 0.0f, kMaxPredictionProjectileRadius) : kDefaultInstantHitRadius;
            const auto* store = document.IsObject() && document.HasMember("predictionProfiles")
                ? &document["predictionProfiles"] : nullptr;
            if (store && store->IsObject()) {
                for (auto item = store->MemberBegin(); item != store->MemberEnd(); ++item) {
                    if (!item->name.IsString())
                        continue;
                    const std::string key(item->name.GetString(), item->name.GetStringLength());
                    PredictionProfile profile = ReadPredictionProfileJson(item->value, key);
                    if (!profile.profileId.empty())
                        predictionProfiles[profile.profileId] = std::move(profile);
                }
            }
            // Loading replaces the shared store.  Invalidate the hero-document
            // cache even when the incoming JSON has the same number of rows so
            // a subsequent save cannot reuse a document from another profile.
            predictionProfilesVersion.fetch_add(1, std::memory_order_release);
        }

        HeroSkillSequenceStep ReadHeroSkillSequenceStepJson(const rapidjson::Value& value,
                                                            HeroSkillSequenceStep defaults)
        {
            if (!value.IsObject())
                return defaults;

            defaults.buttonMask = ReadJsonInt(value, "buttonMask", defaults.buttonMask);
            defaults.durationMs = ReadJsonInt(value, "durationMs", defaults.durationMs);
            defaults.speedScale = ReadJsonFloat(value, "speedScale", defaults.speedScale);
            defaults.jitterMs = ReadJsonInt(value, "jitterMs", defaults.jitterMs);
            return defaults;
        }

        HeroSkillSettings ReadHeroSkillSettingsJson(const rapidjson::Value& value,
                                                    HeroSkillSettings defaults,
                                                    bool legacyFovApertureValues)
        {
            if (!value.IsObject())
                return ValidateHeroSkillSettingsValue(defaults);

            defaults.enabled = ReadJsonBool(value, "enabled", defaults.enabled);
            const auto keyItem = value.FindMember("key");
            defaults.key = keyItem != value.MemberEnd()
                ? ReadJsonInt(value, "key", defaults.key)
                : ReadJsonInt(value, "activationKey", defaults.key);
            defaults.skillKey = ReadJsonInt(value, "skillKey", defaults.skillKey);
            defaults.healthThreshold = ReadJsonFloat(value, "healthThreshold", defaults.healthThreshold);
            defaults.enemyHealthThreshold = ReadJsonFloat(value, "enemyHealthThreshold", defaults.enemyHealthThreshold);
            defaults.allyHealthThreshold = ReadJsonFloat(value, "allyHealthThreshold", defaults.allyHealthThreshold);
            defaults.distance = ReadJsonFloat(value, "distance", defaults.distance);
            defaults.mode = ReadJsonInt(value, "mode", defaults.mode);
            defaults.cooldown = ReadJsonFloat(value, "cooldown", defaults.cooldown);
            defaults.cooldownGuard = ReadJsonBool(value, "cooldownGuard", defaults.cooldownGuard);
            // Read the legacy key for compatibility, then normalize below to
            // the V2 always-on prediction contract.
            defaults.prediction = ReadJsonBool(value, "prediction", defaults.prediction);
            defaults.predictionAlgorithm = OW::ClampPredictionAlgorithm(
                ReadJsonInt(value, "predictionAlgorithm", defaults.predictionAlgorithm));
            defaults.minTargets = ReadJsonInt(value, "minTargets", defaults.minTargets);
            defaults.radius = ReadJsonFloat(value, "radius", defaults.radius);

            const auto sequenceSteps = value.FindMember("sequenceSteps");
            if (sequenceSteps != value.MemberEnd() && sequenceSteps->value.IsArray()) {
                defaults.sequenceSteps.clear();
                const rapidjson::SizeType count = (std::min)(
                    sequenceSteps->value.Size(),
                    static_cast<rapidjson::SizeType>(kMaxHeroSkillSequenceSteps));
                defaults.sequenceSteps.reserve(static_cast<size_t>(count));
                for (rapidjson::SizeType index = 0; index < count; ++index) {
                    defaults.sequenceSteps.push_back(
                        ReadHeroSkillSequenceStepJson(sequenceSteps->value[index], HeroSkillSequenceStep{}));
                }
            }

            defaults.tracking.aimBehavior = ClampAimBehaviorIndex(
                ReadJsonInt(value, "trackingAimBehavior", defaults.tracking.aimBehavior));
            defaults.tracking.aimBehaviorPresetId = ReadJsonInt(
                value,
                "trackingAimBehaviorPresetId",
                defaults.tracking.aimBehaviorPresetId);
            defaults.tracking.speedScale = ReadJsonFloat(
                value,
                "trackingSpeedScale",
                defaults.tracking.speedScale);
            defaults.tracking.method = ReadJsonInt(value, "trackingMethod", defaults.tracking.method);
            defaults.tracking.smooth = ReadJsonFloat(value, "trackingSmooth", defaults.tracking.smooth);
            defaults.tracking.fov = ReadJsonFov(
                value,
                "trackingFov",
                defaults.tracking.fov,
                legacyFovApertureValues);
            defaults.targetPriority = ReadJsonInt(value, "targetPriority", defaults.targetPriority);
            defaults.prediction = true;
            defaults.healthTriggerEnabled = ReadJsonBool(value, "healthTriggerEnabled", defaults.healthTriggerEnabled);
            defaults.threatTriggerEnabled = ReadJsonBool(value, "threatTriggerEnabled", defaults.threatTriggerEnabled);
            defaults.normalThreatMask = ReadJsonInt(value, "normalThreatMask", defaults.normalThreatMask);
            defaults.projectileThreatMask = ReadJsonInt(value, "projectileThreatMask", defaults.projectileThreatMask);
            defaults.projectileThreatEnabled = ReadJsonBool(value, "projectileThreatEnabled", defaults.projectileThreatEnabled);
            defaults.automaticAim=ReadJsonBool(value,"automaticAim",defaults.automaticAim);
            defaults.moveForwardMs=ReadJsonInt(value,"moveForwardMs",defaults.moveForwardMs);
            defaults.jumpLeadMs=ReadJsonInt(value,"jumpLeadMs",defaults.jumpLeadMs);
            defaults.requireVisible = ReadJsonBool(value, "requireVisible", defaults.requireVisible);
            defaults.allowInvisibleSombra = ReadJsonBool(value, "allowInvisibleSombra", defaults.allowInvisibleSombra);
            defaults.targetRoleMask = ReadJsonInt(value, "targetRoleMask", defaults.targetRoleMask);
            defaults.pauseAim = ReadJsonBool(value, "pauseAim", defaults.pauseAim);
            defaults.pauseTrigger = ReadJsonBool(value, "pauseTrigger", defaults.pauseTrigger);
            defaults.pauseSkills = ReadJsonBool(value, "pauseSkills", defaults.pauseSkills);
            defaults.assistanceDelayMs = ReadJsonFloat(value, "assistanceDelayMs", defaults.assistanceDelayMs);
            defaults.drawSkillFov = ReadJsonBool(value, "drawSkillFov", defaults.drawSkillFov);
            defaults.skillFovColor.x = ReadJsonFloat(value, "skillFovR", defaults.skillFovColor.x);
            defaults.skillFovColor.y = ReadJsonFloat(value, "skillFovG", defaults.skillFovColor.y);
            defaults.skillFovColor.z = ReadJsonFloat(value, "skillFovB", defaults.skillFovColor.z);
            defaults.skillFovColor.w = ReadJsonFloat(value, "skillFovA", defaults.skillFovColor.w);
            defaults.tracking.bone = ReadJsonInt(value, "trackingBone", defaults.tracking.bone);
            defaults.tracking.yawScale=ReadJsonFloat(value,"trackingYawScale",defaults.tracking.yawScale);
            defaults.tracking.pitchScale=ReadJsonFloat(value,"trackingPitchScale",defaults.tracking.pitchScale);
            defaults.meleeRadius = ReadJsonFloat(value, "meleeRadius", defaults.meleeRadius);
            defaults.meleeHealthMode = ReadJsonInt(value, "meleeHealthMode", defaults.meleeHealthMode);
            defaults.meleeHealthPercent = ReadJsonFloat(value, "meleeHealthPercent", defaults.meleeHealthPercent);
            defaults.tracking.hitbox = ReadJsonHitboxScaleCompat(
                value,
                "trackingHitboxScale",
                "trackingHitbox",
                defaults.tracking.hitbox);
            defaults.sequencePhaseAwareTracking = ReadJsonBool(
                value, "sequencePhaseAwareTracking", defaults.sequencePhaseAwareTracking);
            defaults.sequencePostFirePauseMs = ReadJsonFloat(
                value, "sequencePostFirePauseMs", defaults.sequencePostFirePauseMs);
            defaults.sequenceRecoveryMs = ReadJsonFloat(
                value, "sequenceRecoveryMs", defaults.sequenceRecoveryMs);
            defaults.sequencePostFireYawScale = ReadJsonFloat(
                value, "sequencePostFireYawScale", defaults.sequencePostFireYawScale);
            defaults.sequencePostFirePitchScale = ReadJsonFloat(
                value, "sequencePostFirePitchScale", defaults.sequencePostFirePitchScale);
            defaults.sequencePreFireBoostWindowMs = ReadJsonFloat(
                value, "sequencePreFireBoostWindowMs", defaults.sequencePreFireBoostWindowMs);
            defaults.sequencePreFireBoostScale = ReadJsonFloat(
                value, "sequencePreFireBoostScale", defaults.sequencePreFireBoostScale);
            defaults.pitchDownDurationMs = ReadJsonInt(value, "pitchDownDurationMs", defaults.pitchDownDurationMs);
            defaults.pitchDownDurationJitter = ReadJsonFloat(value, "pitchDownDurationJitter", defaults.pitchDownDurationJitter);
            defaults.pitchDownTargetAngle = ReadJsonFloat(value, "pitchDownTargetAngle", defaults.pitchDownTargetAngle);
            defaults.pitchUpOffsetJitter = ReadJsonFloat(value, "pitchUpOffsetJitter", defaults.pitchUpOffsetJitter);
            defaults.fireDelayMs = ReadJsonInt(value, "fireDelayMs", defaults.fireDelayMs);
            defaults.jumpKeyCode = ReadJsonInt(value, "jumpKeyCode", defaults.jumpKeyCode);
            defaults.ammoGuard = ReadJsonBool(value, "ammoGuard", defaults.ammoGuard);
            defaults.ammoGuardReserve = ReadJsonInt(value, "ammoGuardReserve", defaults.ammoGuardReserve);
            defaults.zaryaAmmoSource = ReadJsonInt(value, "zaryaAmmoSource", defaults.zaryaAmmoSource);
            defaults.zaryaAmmoThreshold = ReadJsonInt(value, "zaryaAmmoThreshold", defaults.zaryaAmmoThreshold);
            defaults.zaryaAmmoJitter = ReadJsonInt(value, "zaryaAmmoJitter", defaults.zaryaAmmoJitter);
            defaults.projectileSpeed = ReadJsonFloat(value, "projectileSpeed", defaults.projectileSpeed);
            defaults.projectileRadius = ReadJsonFloat(value, "projectileRadius", defaults.projectileRadius);
            defaults.projectileGravity = ReadJsonBool(value, "projectileGravity", defaults.projectileGravity);
            defaults.preFireDelayMs = ReadJsonFloat(value, "preFireDelayMs", defaults.preFireDelayMs);
            defaults.maxAimTimeMs = ReadJsonFloat(value, "maxAimTimeMs", defaults.maxAimTimeMs);
            defaults.punchMaxHeightAbove = ReadJsonFloat(value, "punchMaxHeightAbove", defaults.punchMaxHeightAbove);
            defaults.punchMaxHeightBelow = ReadJsonFloat(value, "punchMaxHeightBelow", defaults.punchMaxHeightBelow);
            defaults.punchFullChargeMs = ReadJsonFloat(value, "punchFullChargeMs", defaults.punchFullChargeMs);
            defaults.punchMaxHoldMs = ReadJsonFloat(value, "punchMaxHoldMs", defaults.punchMaxHoldMs);
            defaults.punchReleaseLeadMs = ReadJsonFloat(value, "punchReleaseLeadMs", defaults.punchReleaseLeadMs);
            defaults.punchStateSource = ReadJsonInt(value, "punchStateSource", defaults.punchStateSource);
            return ValidateHeroSkillSettingsValue(defaults);
        }

        bool MigrateAsheKoiCombo(int heroConfigVersion,
                                 uint64_t heroId,
                                 const std::string& skillId,
                                 const rapidjson::Value& value,
                                 HeroSkillSettings& settings)
        {
            if (heroId != static_cast<uint64_t>(OW::eHero::HERO_ASHE) || skillId != "fire-pattern")
                return false;

            const auto defaults = MakeAsheComboSequenceDefaults();
            bool changed = false;
            if (heroConfigVersion < kAsheKoiComboVersion) {
                // Only the exact old, unnamed compile-time tracking default is
                // upgraded. In particular, a user's named Shuwu preset is not
                // identified by its numeric ID and must remain selected.
                const auto& tracking = settings.tracking;
                const bool oldDefault = tracking.aimBehaviorPresetId < 0 &&
                    tracking.aimBehavior == kAimBehaviorTracking &&
                    (tracking.method == 6 || (heroConfigVersion < 15 && tracking.method == 0)) &&
                    SameFloatForDefaultMigration(tracking.smooth, 0.0f) &&
                    (SameFloatForDefaultMigration(tracking.speedScale, 40.0f) ||
                     (heroConfigVersion < 13 && SameFloatForDefaultMigration(tracking.speedScale, 100.0f))) &&
                    SameFloatForDefaultMigration(tracking.fov, kDefaultFovDeg) &&
                    tracking.bone == kAimBoneHead &&
                    SameFloatForDefaultMigration(tracking.hitbox, kDefaultHitboxScalePercent) &&
                    SameFloatForDefaultMigration(tracking.yawScale, 100.0f) &&
                    SameFloatForDefaultMigration(tracking.pitchScale, 100.0f);
                const bool missingLegacyTracking = value.IsObject() &&
                    !value.HasMember("trackingAimBehavior") && !value.HasMember("trackingMethod") &&
                    !value.HasMember("trackingSpeedScale") && tracking.aimBehaviorPresetId < 0 &&
                    tracking.fov <= 0.001f;
                if (oldDefault || missingLegacyTracking) {
                    settings.tracking = defaults.tracking;
                    changed = true;
                }
            }

            // Ashe now always uses its semantic runner. Retire every old table,
            // including custom timing: these fields no longer drive this skill.
            // The fixed vertical pause never activates the old yaw/recovery/boost.
            changed |= !settings.sequenceSteps.empty() || !settings.sequencePhaseAwareTracking ||
                !SameFloatForDefaultMigration(settings.sequencePostFirePauseMs, 35.0f) ||
                !SameFloatForDefaultMigration(settings.sequenceRecoveryMs, 0.0f) ||
                !SameFloatForDefaultMigration(settings.sequencePostFireYawScale, 1.0f) ||
                !SameFloatForDefaultMigration(settings.sequencePostFirePitchScale, 0.0f) ||
                !SameFloatForDefaultMigration(settings.sequencePreFireBoostWindowMs, 0.0f) ||
                !SameFloatForDefaultMigration(settings.sequencePreFireBoostScale, 1.0f);
            settings.sequenceSteps.clear();
            settings.sequencePhaseAwareTracking = true;
            settings.sequencePostFirePauseMs = 35.0f;
            settings.sequenceRecoveryMs = 0.0f;
            settings.sequencePostFireYawScale = 1.0f;
            settings.sequencePostFirePitchScale = 0.0f;
            settings.sequencePreFireBoostWindowMs = 0.0f;
            settings.sequencePreFireBoostScale = 1.0f;
            return changed;
        }

        bool IsProjectileAimSkill(uint64_t heroId, const std::string& skillId)
        {
            return (heroId == static_cast<uint64_t>(OW::eHero::HERO_ANA) && skillId == "sleep-dart") ||
                (heroId == static_cast<uint64_t>(OW::eHero::HERO_ROADHOG) && skillId == "chain-hook") ||
                (heroId == static_cast<uint64_t>(OW::eHero::HERO_HANJO) && skillId == "storm-arrows") ||
                (heroId == static_cast<uint64_t>(OW::eHero::HERO_TRACER) && skillId == "pulse-bomb") ||
                (heroId == static_cast<uint64_t>(OW::eHero::HERO_SOLDIER76) && skillId == "helix-rockets") ||
                (heroId == static_cast<uint64_t>(OW::eHero::HERO_ECHO) && skillId == "sticky-bombs") ||
                (heroId == static_cast<uint64_t>(OW::eHero::HERO_BRIGITTE) && skillId == "whip-shot") ||
                (heroId == static_cast<uint64_t>(OW::eHero::HERO_SIGMA) && skillId == "accretion");
        }

        HeroSkillSettings ProjectileAimSkillDefaults(uint64_t heroId, const std::string& skillId)
        {
            if (heroId == static_cast<uint64_t>(OW::eHero::HERO_ANA) && skillId == "sleep-dart")
                return OW::MakeAnaSleepDartDefaults();
            if (heroId == static_cast<uint64_t>(OW::eHero::HERO_ROADHOG) && skillId == "chain-hook")
                return OW::MakeRoadhogChainHookDefaults();
            if (heroId == static_cast<uint64_t>(OW::eHero::HERO_HANJO) && skillId == "storm-arrows")
                return OW::MakeHanzoStormArrowsDefaults();
            if (heroId == static_cast<uint64_t>(OW::eHero::HERO_TRACER) && skillId == "pulse-bomb")
                return OW::MakeTracerPulseBombDefaults();
            if (heroId == static_cast<uint64_t>(OW::eHero::HERO_SOLDIER76) && skillId == "helix-rockets")
                return OW::MakeSoldierHelixRocketsDefaults();
            if (heroId == static_cast<uint64_t>(OW::eHero::HERO_ECHO) && skillId == "sticky-bombs")
                return OW::MakeEchoStickyBombsDefaults();
            if (heroId == static_cast<uint64_t>(OW::eHero::HERO_BRIGITTE) && skillId == "whip-shot")
                return OW::MakeBrigitteWhipShotDefaults();
            if (heroId == static_cast<uint64_t>(OW::eHero::HERO_SIGMA) && skillId == "accretion")
                return OW::MakeSigmaAccretionDefaults();
            return HeroSkillSettings{};
        }

        bool ShouldMigrateRoadhogChainHookHealthThreshold(int heroConfigVersion,
                                                          uint64_t heroId,
                                                          const std::string& skillId,
                                                          const HeroSkillSettings& settings)
        {
            if (heroConfigVersion >= kRoadhogChainHookFullHealthDefaultVersion)
                return false;
            if (heroId != static_cast<uint64_t>(OW::eHero::HERO_ROADHOG) || skillId != "chain-hook")
                return false;
            return std::fabs(settings.enemyHealthThreshold - 50.0f) <= 0.001f;
        }

        bool ShouldMigrateAnaSleepDartHealthThreshold(int heroConfigVersion,
                                                      uint64_t heroId,
                                                      const std::string& skillId,
                                                      const HeroSkillSettings& settings)
        {
            if (heroConfigVersion >= kAnaSleepDartFullHealthDefaultVersion)
                return false;
            if (heroId != static_cast<uint64_t>(OW::eHero::HERO_ANA) || skillId != "sleep-dart")
                return false;
            return std::fabs(settings.enemyHealthThreshold - 50.0f) <= 0.001f;
        }

        bool RepairBadAnaAbilityKeyLayout(int heroConfigVersion,
                                          uint64_t heroId,
                                          const std::string& skillId,
                                          HeroSkillSettings& settings)
        {
            if (heroConfigVersion != kBadAnaAbilityKeyLayoutVersion)
                return false;
            if (heroId != static_cast<uint64_t>(OW::eHero::HERO_ANA))
                return false;

            bool migrated = false;
            if (skillId == "sleep-dart") {
                if (settings.skillKey == OW::HeroSkillHotkey::EKey) {
                    settings.skillKey = OW::HeroSkillHotkey::LeftShift;
                    migrated = true;
                }
            } else if (skillId == "biotic-grenade") {
                if (settings.key == OW::HeroSkillHotkey::LeftShift) {
                    settings.key = OW::HeroSkillHotkey::EKey;
                    migrated = true;
                }
                if (settings.skillKey == OW::HeroSkillHotkey::LeftShift) {
                    settings.skillKey = OW::HeroSkillHotkey::EKey;
                    migrated = true;
                }
            }

            return migrated;
        }

        bool ShouldRestoreProjectileAimDefaults(uint64_t heroId,
                                                const std::string& skillId,
                                                const rapidjson::Value& value)
        {
            if (!IsProjectileAimSkill(heroId, skillId))
                return false;
            if (!value.IsObject())
                return true;

            return value.FindMember("trackingAimBehavior") == value.MemberEnd() ||
                value.FindMember("projectileSpeed") == value.MemberEnd() ||
                value.FindMember("preFireDelayMs") == value.MemberEnd();
        }

        bool EnsureLegacySkillPredictionProfilesUnlocked()
        {
            bool changed = false;
            for (const auto& definition : AllHeroSkillDefinitions()) {
                if (!definition.skillId || !*definition.skillId)
                    continue;
                const auto hero = heroSkillPresets.find(definition.heroId);
                if (hero == heroSkillPresets.end())
                    continue;
                const auto settingsIt = hero->second.find(definition.skillId);
                if (settingsIt == hero->second.end())
                    continue;

                const std::string profileId = std::string("skill:") + definition.skillId;
                bool profileExists = false;
                {
                    std::lock_guard<std::mutex> lock(predictionProfilesMutex);
                    profileExists = predictionProfiles.find(profileId) != predictionProfiles.end();
                }
                if (profileExists)
                    continue;

                const HeroSkillSettings& settings = settingsIt->second;
                ProjectileSpec fallback{};
                fallback.enabledByDefault =
                    settings.projectileSpeed > 0.0f || definition.defaultSettings.projectileSpeed > 0.0f;
                fallback.projectileSpeed = settings.projectileSpeed > 0.0f
                    ? settings.projectileSpeed : definition.defaultSettings.projectileSpeed;
                fallback.gravity = settings.projectileGravity || definition.defaultSettings.projectileGravity;
                fallback.projectileRadius = settings.projectileRadius > 0.0f
                    ? settings.projectileRadius : definition.defaultSettings.projectileRadius;
                fallback.gravityAcceleration = fallback.gravity ? 9.8f : 0.0f;
                fallback.castDelayMs = settings.preFireDelayMs > 0.0f
                    ? settings.preFireDelayMs : definition.defaultSettings.preFireDelayMs;

                const std::string physicsId = definition.castGroup && *definition.castGroup
                    ? definition.castGroup : definition.skillId;
                const auto* physics = FindProjectilePhysicsProfile(
                    physicsId == "energy-javelin" ? "orisa_energy_javelin" :
                    physicsId == "particle-bomb" ? "zarya_particle_cannon_alt" : physicsId);
                if (physics) {
                    if (fallback.projectileSpeed <= 0.0f)
                        fallback.projectileSpeed = physics->referenceSpeed;
                    fallback.gravity = fallback.gravity || physics->gravityAcceleration > 0.0f;
                    fallback.gravityAcceleration = physics->gravityAcceleration;
                    fallback.launchDirectionUpBias = physics->launchDirectionUpBias;
                    fallback.castDelayMs = (std::max)(fallback.castDelayMs, physics->castDelayMs);
                }

                ResolvePredictionProfile(
                    profileId,
                    definition.heroId,
                    static_cast<int>(definition.inputAction),
                    fallback);
                changed = true;
            }
            return changed;
        }

        TriggerPreset ReadTriggerPresetJson(const rapidjson::Value& value, TriggerPreset defaults)
        {
            if (!value.IsObject())
                return ValidateTriggerPresetValue(defaults);

            defaults.enabled = ReadJsonBool(value, "enabled", defaults.enabled);
            defaults.action = ReadJsonInt(value, "action", defaults.action);
            defaults.mode = ReadJsonInt(value, "mode", defaults.mode);
            defaults.key = ReadJsonInt(value, "key", defaults.key);
            defaults.shotInterval = ReadJsonFloat(value, "shotInterval", defaults.shotInterval);
            defaults.chargeAware = ReadJsonBool(value, "chargeAware", defaults.chargeAware);
            defaults.minCharge = ReadJsonFloat(value, "minCharge", defaults.minCharge);
            defaults.maxCharge = ReadJsonFloat(value, "maxCharge", defaults.maxCharge);
            defaults.disableWhileReloading = ReadJsonBool(
                value,
                "disableWhileReloading",
                defaults.disableWhileReloading);
            defaults.ignoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(
                value, "visibilityMode", "ignoreInvisible", defaults.ignoreInvisible));
            defaults.boneMask = static_cast<TriggerBoneMask>(
                ReadJsonInt(value, "boneMask", static_cast<int>(defaults.boneMask)));
            defaults.drawHitbox = ReadJsonBool(value, "drawHitbox", defaults.drawHitbox);
            return ValidateTriggerPresetValue(defaults);
        }

        HeroPreset ReadHeroPresetJson(const rapidjson::Value& value,
                                      HeroPreset defaults,
                                      bool legacyFovApertureValues,
                                      bool legacyAimBehaviorValues)
        {
            if (!value.IsObject())
                return ValidateHeroPresetValue(defaults);

            defaults.fov = ReadJsonFov(value, "fov", defaults.fov, legacyFovApertureValues);
            defaults.fovMode = ReadJsonInt(value, "fovMode", defaults.fovMode);
            defaults.dynamicFovPresetId = ReadJsonInt(value, "dynamicFovPresetId", defaults.dynamicFovPresetId);
            defaults.smooth = ReadJsonFloat(value, "smooth", defaults.smooth);
            defaults.bone = ReadJsonInt(value, "bone", defaults.bone);
            defaults.autoBone = ReadJsonBool(value, "autoBone", defaults.autoBone);
            const auto aimBoneMask = value.FindMember("aimBoneMask");
            defaults.aimBoneMask = aimBoneMask != value.MemberEnd() && aimBoneMask->value.IsInt()
                ? static_cast<SkeletonBoneMask>(aimBoneMask->value.GetInt())
                : AimBoneMaskFromLegacy(defaults.bone, defaults.autoBone);
            defaults.boneSelectionMode = std::clamp(ReadJsonInt(value, "boneSelectionMode", defaults.boneSelectionMode), 0, 2);
            defaults.preferredBone = NormalizeAimBone(ReadJsonInt(value, "preferredBone", defaults.preferredBone));
            {
                const bool hasAimPriority = value.HasMember("aimPriority") && value["aimPriority"].IsInt();
                const bool hasHitAcceptance = value.HasMember("hitAcceptance") && value["hitAcceptance"].IsInt();
                AimPriority migratedPriority = ClampAimPriority(defaults.aimPriority);
                HitAcceptance migratedAcceptance = ClampHitAcceptance(defaults.hitAcceptance);
                MigrateAimTargetFields(
                    hasAimPriority,
                    hasAimPriority ? value["aimPriority"].GetInt() : defaults.aimPriority,
                    hasHitAcceptance,
                    hasHitAcceptance ? value["hitAcceptance"].GetInt() : defaults.hitAcceptance,
                    defaults.aimBoneMask,
                    defaults.boneSelectionMode,
                    defaults.preferredBone,
                    migratedPriority,
                    migratedAcceptance);
                defaults.aimPriority = static_cast<int>(migratedPriority);
                defaults.hitAcceptance = static_cast<int>(migratedAcceptance);
            }
            defaults.barrierPolicy = static_cast<int>(ClampBarrierPolicy(
                ReadJsonInt(value, "barrierPolicy", defaults.barrierPolicy)));
            defaults.roleUtilityMode = static_cast<int>(ClampRoleUtilityMode(
                ReadJsonInt(value, "roleUtilityMode", defaults.roleUtilityMode)));
            defaults.hitbox = ReadJsonHitboxScaleCompat(
                value,
                "hitboxScale",
                "hitbox",
                defaults.hitbox);
            defaults.aimMode = ReadJsonInt(value, "aimMode", defaults.aimMode);
            const bool hasAimBehavior = value.HasMember("aimBehavior");
            defaults.aimBehavior = NormalizeAimBehaviorForLoad(
                ReadJsonInt(value, "aimBehavior", hasAimBehavior ? defaults.aimBehavior : defaults.aimMode),
                legacyAimBehaviorValues);
            defaults.aimBehaviorPresetId = ReadJsonInt(
                value,
                "aimBehaviorPresetId",
                defaults.aimBehaviorPresetId);
            defaults.aimMethod = ReadJsonInt(value, "aimMethod", defaults.aimMethod);
            defaults.smoothType = ReadJsonInt(value, "smoothType", defaults.smoothType);
            defaults.pidP = ReadJsonFloat(value, "pidP", defaults.pidP);
            defaults.pidI = ReadJsonFloat(value, "pidI", defaults.pidI);
            defaults.pidD = ReadJsonFloat(value, "pidD", defaults.pidD);
            defaults.pidMaxIntegral = ReadJsonFloat(value, "pidMaxIntegral", defaults.pidMaxIntegral);
            defaults.pidDeadzone = ReadJsonFloat(value, "pidDeadzone", defaults.pidDeadzone);
            defaults.bezierControlPoints = ReadJsonInt(value, "bezierControlPoints", defaults.bezierControlPoints);
            defaults.bezierCurvature = ReadJsonFloat(value, "bezierCurvature", defaults.bezierCurvature);
            defaults.bezierSpeed = ReadJsonFloat(value, "bezierSpeed", defaults.bezierSpeed);
            defaults.key = ReadJsonInt(value, "key", defaults.key);
            const bool hasAutoshot = value.HasMember("autoshot");
            const bool hasKeepFiring = value.HasMember("keepFiring");
            defaults.autoshot = ReadJsonBool(value, "autoshot", defaults.autoshot);
            defaults.keepFiring = ReadJsonBool(value, "keepFiring", defaults.keepFiring);
            defaults.requireActionHeld = ReadJsonBool(
                value,
                "requireActionHeld",
                defaults.requireActionHeld);
            defaults.prediction = ReadJsonBool(value, "prediction", defaults.prediction);
            const bool hasPredictionMode = value.HasMember("predictionMode");
            defaults.predictionMode = ReadJsonInt(
                value,
                "predictionMode",
                hasPredictionMode ? defaults.predictionMode : (defaults.prediction ? 1 : 2));
            defaults.predictionAlgorithm = OW::ClampPredictionAlgorithm(
                ReadJsonInt(value, "predictionAlgorithm", defaults.predictionAlgorithm));
            defaults.predictFovEntry = ReadJsonBool(value, "predictFovEntry", defaults.predictFovEntry);
            defaults.fovEntryPredictionMs = ReadJsonFloat(value, "fovEntryPredictionMs", defaults.fovEntryPredictionMs);
            defaults.fovEntryMaxOutsideDeg = ReadJsonFloat(value, "fovEntryMaxOutsideDeg", defaults.fovEntryMaxOutsideDeg);
            const bool hasFirePolicy = value.HasMember("firePolicy");
            defaults.firePolicy = ResolveFirePolicyWithLegacyFallback(
                ReadJsonInt(value, "firePolicy", defaults.firePolicy),
                defaults.aimBehavior,
                hasFirePolicy,
                hasKeepFiring,
                defaults.keepFiring,
                hasAutoshot,
                defaults.autoshot);
            defaults.maxHeadDistance = ReadJsonFloat(value, "maxHeadDistance", defaults.maxHeadDistance);
            defaults.stickiness = ReadJsonFloat(value, "stickiness", defaults.stickiness);
            defaults.pitchScale = ReadJsonFloat(value, "pitchScale", defaults.pitchScale);
            defaults.priority = ReadJsonInt(value, "priority", defaults.priority);
            if(value.HasMember("aimPlan")) defaults.aimPlan = AimPlan::Json::ReadPlan(value["aimPlan"]);
            else defaults.aimPlan = {};
            defaults.allyKey = ReadJsonInt(value,"allyKey",defaults.allyKey);
            defaults.allyHealthMaxPercent = ReadJsonFloat(value,"allyHealthMaxPercent",defaults.allyHealthMaxPercent);
            defaults.allyBoneMask = static_cast<SkeletonBoneMask>(ReadJsonInt(value,"allyBoneMask",static_cast<int>(defaults.allyBoneMask)));
            defaults.ignoreSombraStealth = ReadJsonBool(value,"ignoreSombraStealth",defaults.ignoreSombraStealth);
            defaults.requireTargetable = ReadJsonBool(value,"requireTargetable",defaults.requireTargetable);
            defaults.targetTeam = ReadJsonInt(value, "targetTeam", defaults.targetTeam);
            defaults.contourEnabled = ReadJsonBool(value, "contourEnabled", false);
            defaults.maxAimTime = ReadJsonFloat(value, "maxAimTime", defaults.maxAimTime);
            defaults.minCharge = ReadJsonFloat(value, "minCharge", defaults.minCharge);
            defaults.maxCharge = ReadJsonFloat(value, "maxCharge", defaults.maxCharge);
            defaults.ignoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(
                value, "visibilityMode", "ignoreInvisible", defaults.ignoreInvisible));
            defaults.traceCondition = ReadJsonInt(value, "traceCondition", defaults.traceCondition);
            defaults.unlockCondition = ReadJsonInt(value, "unlockCondition", defaults.unlockCondition);
            defaults.lockTime = ReadJsonFloat(value, "lockTime", defaults.lockTime);
            defaults.maxDistance = ReadJsonFloat(value, "maxDistance", defaults.maxDistance);
            defaults.minDistance = ReadJsonFloat(value, "minDistance", defaults.minDistance);
            defaults.maxTargetSpeedMps = ReadJsonFloat(value, "maxTargetSpeedMps", defaults.maxTargetSpeedMps);
            defaults.trackingDeadzone = ReadJsonFloat(value, "trackingDeadzone", defaults.trackingDeadzone);
            defaults.flickShotClampMs = ReadJsonFloat(value, "flickShotClampMs", defaults.flickShotClampMs);
            defaults.flickPostFireDelayMs = ReadJsonFloat(value, "flickPostFireDelayMs", defaults.flickPostFireDelayMs);
            defaults.magneticShotIntervalMs = ReadJsonFloat(value, "magneticShotIntervalMs", defaults.magneticShotIntervalMs);
            defaults.magneticPostFirePauseMs = ReadJsonFloat(value, "magneticPostFirePauseMs", defaults.magneticPostFirePauseMs);
            defaults.magneticRecoveryMs = ReadJsonFloat(value, "magneticRecoveryMs", defaults.magneticRecoveryMs);
            defaults.magneticPostFireYawScale = ReadJsonFloat(value, "magneticPostFireYawScale", defaults.magneticPostFireYawScale);
            defaults.magneticPostFirePitchScale = ReadJsonFloat(value, "magneticPostFirePitchScale", defaults.magneticPostFirePitchScale);
            defaults.magneticPreFireBoostWindowMs = ReadJsonFloat(value, "magneticPreFireBoostWindowMs", defaults.magneticPreFireBoostWindowMs);
            defaults.magneticPreFireBoostScale = ReadJsonFloat(value, "magneticPreFireBoostScale", defaults.magneticPreFireBoostScale);
            defaults.flickTrajectoryWait = ReadJsonBool(value, "flickTrajectoryWait", defaults.flickTrajectoryWait);
            defaults.flickTrajectoryWaitMs = ReadJsonFloat(value, "flickTrajectoryWaitMs", defaults.flickTrajectoryWaitMs);
            defaults.flickTrajectoryApexWindowMs = ReadJsonFloat(value, "flickTrajectoryApexWindowMs", defaults.flickTrajectoryApexWindowMs);
            defaults.flick2ndTriggerGate = ReadJsonBool(value, "flick2ndTriggerGate", defaults.flick2ndTriggerGate);
            defaults.flick2ndBoxPadding = ReadJsonFloat(value, "flick2ndBoxPadding", defaults.flick2ndBoxPadding);
            defaults.flick2ndInnerRadius = ReadJsonFloat(value, "flick2ndInnerRadius", defaults.flick2ndInnerRadius);
            defaults.flick2ndInnerSmoothScale = ReadJsonFloat(value, "flick2ndInnerSmoothScale", defaults.flick2ndInnerSmoothScale);
            defaults.flick2ndInnerMethod = ReadJsonInt(value, "flick2ndInnerMethod", defaults.flick2ndInnerMethod);
            const auto trigger = value.FindMember("trigger");
            if (trigger != value.MemberEnd())
                defaults.trigger = ReadTriggerPresetJson(trigger->value, defaults.trigger);
            defaults.modeConfigVersion=ReadJsonInt(value,"modeConfigVersion",0);
            defaults.releaseConfigVersion=ReadJsonInt(value,"releaseConfigVersion",0);
            defaults.resolvedModeId=defaults.modeConfigVersion?defaults.aimBehaviorPresetId:-2;
            if(defaults.modeConfigVersion&&!value.HasMember("aimMethod")) defaults.aimMethod=defaults.aimPlan.motion.method;
            defaults.behaviorConfigs=value.HasMember("behaviorConfigs")?ModeJson::ReadConfigs(value["behaviorConfigs"]):std::vector<SlotBehaviorConfig>{};
            if(value.HasMember("modeTuning")) {
                const int slotFirePolicy = defaults.firePolicy;
                const auto& modeTuning = value["modeTuning"];
                const bool modeTuningHasFireFields = modeTuning.IsObject() &&
                    (modeTuning.HasMember("firePolicy") ||
                     modeTuning.HasMember("keepFiring") ||
                     modeTuning.HasMember("autoshot"));
                static_cast<AimBehaviorTuning&>(defaults)=ModeJson::ReadTuning(
                    modeTuning, defaults, defaults.aimBehavior);
                // New behavior tuning owns Fire Policy. A top-level policy is
                // only a fallback for old files whose mode tuning has no fire
                // fields at all.
                if (hasFirePolicy && !modeTuningHasFireFields)
                    defaults.firePolicy = slotFirePolicy;
            }
            return defaults;
        }

        HeroSlotPreset ReadHeroSlotJson(const rapidjson::Value& value,
                                        HeroSlotPreset defaults,
                                        int slotIndex,
                                        bool legacyFovApertureValues,
                                        bool legacyAimBehaviorValues)
        {
            if (!value.IsObject())
                return defaults;

            defaults.name = NormalizeHeroSlotName(
                ReadJsonString(value, "name", DefaultHeroSlotName(slotIndex)),
                slotIndex);
            ParseStrictUint64(ReadJsonString(value, "stableId", "0"), defaults.stableId);
            defaults.present = ReadJsonBool(value, "present", defaults.present);
            defaults.enabled = ReadJsonBool(value, "enabled", defaults.enabled);
            defaults.scopeRequirement = NormalizeAimScopeRequirement(ReadJsonInt(
                value,
                "scopeRequirement",
                static_cast<int>(defaults.scopeRequirement)));
            const auto preset = value.FindMember("preset");
            if (preset != value.MemberEnd())
                defaults.preset = ReadHeroPresetJson(
                    preset->value,
                    defaults.preset,
                    legacyFovApertureValues,
                    legacyAimBehaviorValues);
            // Hero Trigger Slots have one enable switch: the slot itself.
            // Ignore stale nested trigger.enabled values from old profiles.
            defaults.preset.trigger.enabled = defaults.enabled;
            defaults.preset = ValidateHeroPresetValue(defaults.preset);
            return defaults;
        }

        void LoadHeroPresetStoreJson(const rapidjson::Value& storeObject,
                                     HeroPresetSlotKind kind,
                                     HeroPresetStore& store,
                                     bool legacyFovApertureValues,
                                     bool legacyAimBehaviorValues)
        {
            if (!storeObject.IsObject())
                return;

            for (auto hero = storeObject.MemberBegin(); hero != storeObject.MemberEnd(); ++hero) {
                if (!hero->name.IsString() || !hero->value.IsObject())
                    continue;

                uint64_t heroId = 0;
                if (!ParseStrictUint64(hero->name.GetString(), heroId) || heroId == 0)
                    continue;

                std::array<HeroSlotPreset, kHeroPresetSlotCount> slots{};
                InitializeHeroPresetSlots(slots, 0, false);

                const auto slotArray = hero->value.FindMember("slots");
                if (slotArray != hero->value.MemberEnd() && slotArray->value.IsArray()) {
                    const rapidjson::SizeType count = (std::min)(
                        slotArray->value.Size(),
                        static_cast<rapidjson::SizeType>(kHeroPresetSlotCount));
                    for (rapidjson::SizeType index = 0; index < count; ++index) {
                        slots[static_cast<size_t>(index)].preset = MakeHeroPresetFromCurrentUnlocked();
                        slots[static_cast<size_t>(index)] = ReadHeroSlotJson(
                            slotArray->value[index],
                            slots[static_cast<size_t>(index)],
                            static_cast<int>(index),
                            legacyFovApertureValues,
                            legacyAimBehaviorValues);
                    }
                }

                NormalizeHeroPresetSlots(slots, heroId, kind);
                store[heroId] = slots;
            }
        }

        void LoadHeroSkillPresetStoreJson(const rapidjson::Value& storeObject,
                                          int heroConfigVersion,
                                          bool legacyFovApertureValues)
        {
            if (!storeObject.IsObject())
                return;

            for (auto hero = storeObject.MemberBegin(); hero != storeObject.MemberEnd(); ++hero) {
                if (!hero->name.IsString() || !hero->value.IsObject())
                    continue;

                uint64_t heroId = 0;
                if (!ParseStrictUint64(hero->name.GetString(), heroId) || heroId == 0)
                    continue;

                auto& skills = heroSkillPresets[heroId];
                for (auto skill = hero->value.MemberBegin(); skill != hero->value.MemberEnd(); ++skill) {
                    if (!skill->name.IsString())
                        continue;

                    const std::string skillId(skill->name.GetString(), skill->name.GetStringLength());
                    if (skillId.empty())
                        continue;

                    const bool hasSkillKey = skill->value.IsObject() &&
                        skill->value.FindMember("skillKey") != skill->value.MemberEnd();
                    HeroSkillSettings settings = ReadHeroSkillSettingsJson(
                        skill->value,
                        HeroSkillSettings{},
                        legacyFovApertureValues);
                    if (heroId == static_cast<uint64_t>(OW::eHero::HERO_DOOMFIST) &&
                        skillId == "rocket-punch" && skill->value.IsObject() &&
                        !skill->value.HasMember("punchFullChargeMs")) {
                        // The old entry generated its own charge; the new one assists manual charge.
                        settings = MakeDoomfistRocketPunchDefaults();
                    }
                    if (!hasSkillKey &&
                        heroId == static_cast<uint64_t>(OW::eHero::HERO_ZARYA) &&
                        skillId == "propel-jump") {
                        settings.skillKey = OW::HeroSkillHotkey::RightMouse;
                        settings = ValidateHeroSkillSettingsValue(settings);
                    }
                    if (IsProjectileAimSkill(heroId, skillId)) {
                        const HeroSkillSettings defaults = ProjectileAimSkillDefaults(heroId, skillId);
                        if (!hasSkillKey ||
                            (settings.skillKey == settings.key &&
                             settings.key != defaults.skillKey)) {
                            settings.skillKey = defaults.skillKey;
                        }
                        if (ShouldRestoreProjectileAimDefaults(heroId, skillId, skill->value)) {
                            settings.tracking = defaults.tracking;
                            settings.projectileSpeed = defaults.projectileSpeed;
                            settings.projectileRadius = defaults.projectileRadius;
                            settings.projectileGravity = defaults.projectileGravity;
                            settings.preFireDelayMs = defaults.preFireDelayMs;
                        }
                        if (ShouldMigrateRoadhogChainHookHealthThreshold(
                                heroConfigVersion,
                                heroId,
                                skillId,
                                settings)) {
                            settings.enemyHealthThreshold = defaults.enemyHealthThreshold;
                        }
                        if (ShouldMigrateAnaSleepDartHealthThreshold(
                                heroConfigVersion,
                                heroId,
                                skillId,
                                settings)) {
                            settings.enemyHealthThreshold = defaults.enemyHealthThreshold;
                        }
                        settings = ValidateHeroSkillSettingsValue(settings);
                    }
                    if (RepairBadAnaAbilityKeyLayout(heroConfigVersion, heroId, skillId, settings))
                        settings = ValidateHeroSkillSettingsValue(settings);
                    if (MigrateAsheKoiCombo(heroConfigVersion, heroId, skillId, skill->value, settings)) {
                        settings = ValidateHeroSkillSettingsValue(settings);
                        gLastHeroConfigNeedsSave = true;
                        LogConfig(Diagnostics::LogLevel::Info,
                            "Migrated Ashe fire-pattern to checkpoint combo stages; custom tracking is preserved.");
                    }
                    skills[skillId] = settings;
                }
            }
        }

        bool LoadHeroConfigUnlocked(const std::string& heroConfigPath, const rapidjson::Document& document)
        {
            gLastHeroConfigNeedsSave = false;

            const int heroConfigVersion = ReadJsonInt(document, "version", 1);
            gLoadedHeroConfigVersion = heroConfigVersion;
            const bool legacyFovApertureValues =
                heroConfigVersion < kHeroFovAnglesStoredAsHalfAnglesVersion;
            const bool legacyAimBehaviorValues =
                heroConfigVersion < kHeroAimBehaviorSemanticsVersion;
            const bool newHeroSettings=!document.HasMember("heroSettings");
            if(newHeroSettings) {
                // Keep both original files before the first UI/config migration.
                for(const auto& source:{heroConfigPath}) {
                    if(PathIsRegularFile(source)) {
                        const auto backup=source+".before-ui-20261109.bak";
                        if(!CopyFileA(source.c_str(),backup.c_str(),TRUE) && GetLastError()!=ERROR_FILE_EXISTS)
                            return PersistenceFailure(source,"Back up before hero settings migration");
                    }
                }
                V2::HeroSettings::Migrate(V2::Alerts::GetSettings());
                auto display=V2::HeroSettings::Snapshot()->display;
                for(auto& style:display.elements){style.visible=enargb;style.hidden=invisnenargb;style.target=targetargb;style.ally=allyargb;}
                display.radar.radius=std::clamp(126.f*radarScale,40.f,600.f);display.radar.rangeM=70;
                display.radar.markerSize=std::clamp(18.f*radarScale,3.f,48.f);
                display.radar.enemy=enargb;display.radar.ally=allyargb;
                display.elements[int(V2::VisualSettings::Element::Crosshair)].visible=fovcol;
                display.elements[int(V2::VisualSettings::Element::Crosshair)].size=16.0f;
                display.crosshair.color=fovcol;
                display.crosshair.size=16.0f;
                display.world.enabled=draw_hp_pack;display.world.types[0]=draw_hp_pack;
                V2::HeroSettings::SetDisplay(display);
            } else {
                rapidjson::StringBuffer buffer;rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
                document["heroSettings"].Accept(writer);
                if(!V2::HeroSettings::Decode(buffer.GetString()))
                    return PersistenceFailure(heroConfigPath,"Load hero settings",ERROR_INVALID_DATA);
            }
            gLastHeroConfigNeedsSave = heroConfigVersion < kCurrentHeroConfigVersion || newHeroSettings;

            heroAimPresets.clear();
            heroTriggerPresets.clear();
            heroSkillPresets.clear();
            const auto predictionStore = document.FindMember("predictionProfiles");
            LoadPredictionProfilesJson(document);
            if (predictionStore == document.MemberEnd())
                gLastHeroConfigNeedsSave = true;

            const auto aimStore = document.FindMember("heroAimPresets");
            if (aimStore != document.MemberEnd())
                LoadHeroPresetStoreJson(
                    aimStore->value,
                    HeroPresetSlotKind::Aim,
                    heroAimPresets,
                    legacyFovApertureValues,
                    legacyAimBehaviorValues);

            const auto triggerStore = document.FindMember("heroTriggerPresets");
            if (triggerStore != document.MemberEnd())
                LoadHeroPresetStoreJson(
                    triggerStore->value,
                    HeroPresetSlotKind::Trigger,
                    heroTriggerPresets,
                    legacyFovApertureValues,
                    legacyAimBehaviorValues);

            const auto skillStore = document.FindMember("heroSkillPresets");
            if (skillStore != document.MemberEnd())
                LoadHeroSkillPresetStoreJson(
                    skillStore->value,
                    heroConfigVersion,
                    legacyFovApertureValues);

            // Old hero JSON/INI stores kept projectile fields on each skill.
            // Materialize those values into the shared Profile store before
            // any UI snapshot can create default rows for the same skill.
            if (EnsureLegacySkillPredictionProfilesUnlocked())
                gLastHeroConfigNeedsSave = true;

            const bool needsSaveBeforeGeneratedSlots = gLastHeroConfigNeedsSave;
            ValidateHeroPresetsUnlocked();
            ValidateHeroSkillPresetsUnlocked();
            if (heroConfigVersion < 19)
                MigrateDefaultBehaviorModesUnlocked();
            if (aimStore == document.MemberEnd() || (aimStore->value.IsObject() && aimStore->value.ObjectEmpty()))
                gLastHeroConfigNeedsSave = needsSaveBeforeGeneratedSlots;
            LogConfig(Diagnostics::LogLevel::Info,
                "Loaded hero config JSON from %s.", heroConfigPath.c_str());
            return true;
        }

        bool LoadHeroSkillConfigUnlocked(const std::string& heroConfigPath)
        {
            rapidjson::Document document;
            if (!LoadJsonDocument(heroConfigPath, document))
                return false;
            const int heroConfigVersion = ReadJsonInt(document, "version", 1);
            const bool legacyFovApertureValues =
                heroConfigVersion < kHeroFovAnglesStoredAsHalfAnglesVersion;

            heroSkillPresets.clear();
            const auto skillStore = document.FindMember("heroSkillPresets");
            if (skillStore != document.MemberEnd())
                LoadHeroSkillPresetStoreJson(
                    skillStore->value,
                    heroConfigVersion,
                    legacyFovApertureValues);

            ValidateHeroSkillPresetsUnlocked();
            LogConfig(Diagnostics::LogLevel::Info,
                "Loaded hero skill config JSON from %s.", heroConfigPath.c_str());
            return true;
        }

        HeroPreset ReadLegacyHeroPresetSectionUnlocked(const IniFile& ini,
                                                       const char* section,
                                                       HeroPreset defaults,
                                                       bool legacyFovApertureValues,
                                                       bool legacyAimBehaviorValues)
        {
            HeroPreset preset = defaults;
            preset.fov = ReadFov2Compat(ini, section, "FOV", preset.fov, legacyFovApertureValues);
            preset.fovMode = ReadInt(ini, section, "fovMode", preset.fovMode);
            preset.dynamicFovPresetId = ReadInt(ini, section, "dynamicFovPresetId", preset.dynamicFovPresetId);
            const int aimMode = std::clamp(ReadInt(ini, section, "Aim Mode", preset.aimMode), 0, 1);
            const float trackingSmooth = ReadFixedFloat(ini, section, "Tracking_smooth", preset.smooth);
            const float flickSmooth = ReadFixedFloat(ini, section, "Flick_smooth", trackingSmooth);
            preset.smooth = aimMode == 1 ? flickSmooth : trackingSmooth;
            preset.bone = NormalizeAimBone(ReadInt(ini, section, "Bone", preset.bone));
            preset.autoBone = ReadBool(ini, section, "autobone", preset.autoBone);
            preset.aimBoneMask = KeyExists(ini, section, "aimBoneMask")
                ? static_cast<SkeletonBoneMask>(ReadInt(
                    ini, section, "aimBoneMask", static_cast<int>(preset.aimBoneMask)))
                : AimBoneMaskFromLegacy(preset.bone, preset.autoBone);
            {
                AimPriority migratedPriority = ClampAimPriority(preset.aimPriority);
                HitAcceptance migratedAcceptance = ClampHitAcceptance(preset.hitAcceptance);
                MigrateAimTargetFields(
                    KeyExists(ini, section, "aimPriority"),
                    ReadInt(ini, section, "aimPriority", preset.aimPriority),
                    KeyExists(ini, section, "hitAcceptance"),
                    ReadInt(ini, section, "hitAcceptance", preset.hitAcceptance),
                    preset.aimBoneMask,
                    preset.boneSelectionMode,
                    preset.preferredBone,
                    migratedPriority,
                    migratedAcceptance);
                preset.aimPriority = static_cast<int>(migratedPriority);
                preset.hitAcceptance = static_cast<int>(migratedAcceptance);
            }
            preset.barrierPolicy = static_cast<int>(ClampBarrierPolicy(
                ReadInt(ini, section, "barrierPolicy", preset.barrierPolicy)));
            preset.roleUtilityMode = static_cast<int>(ClampRoleUtilityMode(
                ReadInt(ini, section, "roleUtilityMode", preset.roleUtilityMode)));
            preset.hitbox = ReadHitboxScaleCompat(
                ini,
                section,
                "hitboxScale",
                "hitbox",
                preset.hitbox);
            preset.aimMode = aimMode;
            preset.aimBehavior = NormalizeAimBehaviorForLoad(
                ReadInt(ini, section, "aimBehavior", preset.aimMode),
                legacyAimBehaviorValues);
            preset.aimBehaviorPresetId = ReadInt(
                ini,
                section,
                "aimBehaviorPresetId",
                preset.aimBehaviorPresetId);
            preset.aimMethod = ReadInt(ini, section, "aimMethod", preset.aimMethod);
            preset.smoothType = ReadInt(ini, section, "aimbotSmoothType", preset.smoothType);
            preset.pidP = ReadFixedFloat(ini, section, "aimPidP", preset.pidP);
            preset.pidI = ReadFixedFloat(ini, section, "aimPidI", preset.pidI);
            preset.pidD = ReadFixedFloat(ini, section, "aimPidD", preset.pidD);
            preset.pidMaxIntegral = ReadFixedFloat(ini, section, "aimPidMaxIntegral", preset.pidMaxIntegral);
            preset.pidDeadzone = ReadFixedFloat(ini, section, "aimPidDeadzone", preset.pidDeadzone);
            preset.bezierControlPoints = ReadInt(ini, section, "aimBezierControlPoints", preset.bezierControlPoints);
            preset.bezierCurvature = ReadFixedFloat(ini, section, "aimBezierCurvature", preset.bezierCurvature);
            preset.bezierSpeed = ReadFixedFloat(ini, section, "aimBezierSpeed", preset.bezierSpeed);
            preset.key = ReadInt(ini, section, "aim_key", preset.key);
            const bool hasAutoshot = KeyExists(ini, section, "aimbotAutoshot");
            const bool hasKeepFiring = KeyExists(ini, section, "aimbotKeepFiring");
            const bool hasFirePolicy = KeyExists(ini, section, "aimbotFirePolicy");
            preset.autoshot = ReadBool(ini, section, "aimbotAutoshot", preset.autoshot);
            preset.keepFiring = ReadBool(ini, section, "aimbotKeepFiring", preset.keepFiring);
            preset.requireActionHeld = ReadBool(
                ini,
                section,
                "requireActionHeld",
                preset.requireActionHeld);
            preset.prediction = ReadBool(ini, section, "predictdec", preset.prediction);
            preset.predictionMode = ReadInt(ini, section, "aimbotPredictionMode", preset.prediction ? 1 : 2);
            preset.firePolicy = ResolveFirePolicyWithLegacyFallback(
                ReadInt(ini, section, "aimbotFirePolicy", preset.firePolicy),
                preset.aimBehavior,
                hasFirePolicy,
                hasKeepFiring,
                preset.keepFiring,
                hasAutoshot,
                preset.autoshot);
            preset.maxHeadDistance = ReadFixedFloat(ini, section, "aimbotMaxHead", preset.maxHeadDistance);
            preset.stickiness = ReadFixedFloat(ini, section, "aimbotStickiness", preset.stickiness);
            preset.pitchScale = ReadFixedFloat(ini, section, "aimbotPitchScale", preset.pitchScale);
            preset.targetTeam = ReadInt(ini, section, "aimbotTeam", preset.targetTeam);
            preset.maxAimTime = ReadFixedFloat(ini, section, "aimbotMaxAim", preset.maxAimTime);
            preset.minCharge = ReadFixedFloat(ini, section, "aimbotMinCharge", preset.minCharge);
            preset.maxCharge = ReadFixedFloat(ini, section, "aimbotMaxCharge", preset.maxCharge);
            preset.ignoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(
                ini, section, "visibilityMode", "aimbotIgnoreInvisible", preset.ignoreInvisible));
            preset.contourEnabled = ReadBool(ini, section, "aimbotContourEnabled", false);
            preset.traceCondition = ReadInt(ini, section, "aimbotTrace", preset.traceCondition);
            preset.unlockCondition = ReadInt(ini, section, "aimbotUnlock", preset.unlockCondition);
            preset.lockTime = ReadFixedFloat(ini, section, "aimbotLockTime", preset.lockTime);
            preset.maxDistance = ReadFixedFloat(ini, section, "aimbotMaxDist", preset.maxDistance);
            preset.minDistance = ReadFixedFloat(ini, section, "aimbotMinDist", preset.minDistance);
            preset.trackingDeadzone = ReadFixedFloat(ini, section, "trackingDeadzone", preset.trackingDeadzone);
            preset.flickShotClampMs = ReadFixedFloat(ini, section, "flickShotClampMs", preset.flickShotClampMs);
            preset.flickPostFireDelayMs = ReadFixedFloat(ini, section, "flickPostFireDelayMs", preset.flickPostFireDelayMs);
            preset.flickTrajectoryWait = ReadBool(ini, section, "flickTrajectoryWait", preset.flickTrajectoryWait);
            preset.flickTrajectoryWaitMs = ReadFixedFloat(ini, section, "flickTrajectoryWaitMs", preset.flickTrajectoryWaitMs);
            preset.flickTrajectoryApexWindowMs = ReadFixedFloat(ini, section, "flickTrajectoryApexWindowMs", preset.flickTrajectoryApexWindowMs);
            preset.flick2ndTriggerGate = ReadBool(ini, section, "flick2ndTriggerGate",
                ReadBool(ini, section, "aimbotTwoStageTriggerGate", preset.flick2ndTriggerGate));
            preset.flick2ndBoxPadding = ReadFixedFloat(ini, section, "flick2ndBoxPadding",
                ReadFixedFloat(ini, section, "aimbotTwoStageBoxPadding", preset.flick2ndBoxPadding));
            preset.flick2ndInnerRadius = ReadFixedFloat(ini, section, "flick2ndInnerRadius",
                ReadFixedFloat(ini, section, "aimbotTwoStageInnerRadius", preset.flick2ndInnerRadius));
            preset.flick2ndInnerSmoothScale = ReadFixedFloat(ini, section, "flick2ndInnerSmoothScale",
                ReadFixedFloat(ini, section, "aimbotTwoStageInnerSmoothScale", preset.flick2ndInnerSmoothScale));
            preset.flick2ndInnerMethod = ReadInt(ini, section, "flick2ndInnerMethod", preset.flick2ndInnerMethod);
            if (KeyExists(ini, section, "aimbotTwoStage") &&
                ReadBool(ini, section, "aimbotTwoStage", false) &&
                IsFlickBehavior(preset.aimBehavior)) {
                preset.aimBehavior = kAimBehaviorFlick2nd;
            }
            preset.trigger.enabled = ReadBool(ini, section, "triggerbot", preset.trigger.enabled);
            preset.trigger.action = ReadInt(ini, section, "aimbotAttack", preset.trigger.action);
            preset.trigger.ignoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(
                ini, section, "triggerVisibilityMode", "triggerIgnoreInvisible", preset.trigger.ignoreInvisible));
            preset.trigger.boneMask = static_cast<TriggerBoneMask>(
                ReadInt(ini, section, "triggerBoneMask", static_cast<int>(preset.trigger.boneMask)));
            return ValidateHeroPresetValue(preset);
        }

        HeroSlotPreset ReadHeroPresetSectionUnlocked(const IniFile& ini, const char* section,
                                                     HeroSlotPreset defaults, int slotIndex,
                                                     bool storedBoneUsesLegacyPresetIndex,
                                                     bool legacyFovApertureValues,
                                                     bool legacyAimBehaviorValues)
        {
            HeroSlotPreset slot = defaults;
            slot.preset.releaseConfigVersion=0;
            slot.name = NormalizeHeroSlotName(
                ReadString(ini, section, "name", DefaultHeroSlotName(slotIndex).c_str()),
                slotIndex);
            ParseStrictUint64(ReadString(ini, section, "stableId", "0"), slot.stableId);
            const bool hasPresentKey = KeyExists(ini, section, "present");
            slot.enabled = ReadBool(ini, section, "enabled", slot.enabled);
            slot.present = hasPresentKey
                ? ReadBool(ini, section, "present", slot.present)
                : slot.enabled;
            slot.scopeRequirement = NormalizeAimScopeRequirement(ReadInt(
                ini,
                section,
                "scopeRequirement",
                static_cast<int>(slot.scopeRequirement)));
            slot.preset.fov = ReadFov2Compat(ini, section, "fov", slot.preset.fov, legacyFovApertureValues);
            slot.preset.fovMode = ReadInt(ini, section, "fovMode", slot.preset.fovMode);
            slot.preset.dynamicFovPresetId = ReadInt(ini, section, "dynamicFovPresetId", slot.preset.dynamicFovPresetId);
            slot.preset.smooth = ReadFov2Compat(ini, section, "smooth", slot.preset.smooth);
            slot.preset.bone = ReadInt(ini, section, "bone", slot.preset.bone);
            if (storedBoneUsesLegacyPresetIndex)
                slot.preset.bone = LegacyPresetBoneToAimBone(slot.preset.bone);
            slot.preset.autoBone = ReadBool(ini, section, "autoBone", slot.preset.autoBone);
            slot.preset.aimBoneMask = KeyExists(ini, section, "aimBoneMask")
                ? static_cast<SkeletonBoneMask>(ReadInt(
                    ini, section, "aimBoneMask", static_cast<int>(slot.preset.aimBoneMask)))
                : AimBoneMaskFromLegacy(slot.preset.bone, slot.preset.autoBone);
            {
                AimPriority migratedPriority = ClampAimPriority(slot.preset.aimPriority);
                HitAcceptance migratedAcceptance = ClampHitAcceptance(slot.preset.hitAcceptance);
                MigrateAimTargetFields(
                    KeyExists(ini, section, "aimPriority"),
                    ReadInt(ini, section, "aimPriority", slot.preset.aimPriority),
                    KeyExists(ini, section, "hitAcceptance"),
                    ReadInt(ini, section, "hitAcceptance", slot.preset.hitAcceptance),
                    slot.preset.aimBoneMask,
                    slot.preset.boneSelectionMode,
                    slot.preset.preferredBone,
                    migratedPriority,
                    migratedAcceptance);
                slot.preset.aimPriority = static_cast<int>(migratedPriority);
                slot.preset.hitAcceptance = static_cast<int>(migratedAcceptance);
            }
            slot.preset.barrierPolicy = static_cast<int>(ClampBarrierPolicy(
                ReadInt(ini, section, "barrierPolicy", slot.preset.barrierPolicy)));
            slot.preset.roleUtilityMode = static_cast<int>(ClampRoleUtilityMode(
                ReadInt(ini, section, "roleUtilityMode", slot.preset.roleUtilityMode)));
            slot.preset.hitbox = ReadHitboxScaleCompat(
                ini,
                section,
                "hitboxScale",
                "hitbox",
                slot.preset.hitbox);
            slot.preset.aimMode = ReadInt(ini, section, "aimMode", slot.preset.aimMode);
            const bool hasAimBehavior = KeyExists(ini, section, "aimBehavior");
            slot.preset.aimBehavior = NormalizeAimBehaviorForLoad(ReadInt(
                ini,
                section,
                "aimBehavior",
                hasAimBehavior ? slot.preset.aimBehavior : slot.preset.aimMode),
                legacyAimBehaviorValues);
            slot.preset.aimBehaviorPresetId = ReadInt(
                ini,
                section,
                "aimBehaviorPresetId",
                slot.preset.aimBehaviorPresetId);
            slot.preset.aimMethod = ReadInt(ini, section, "aimMethod", slot.preset.aimMethod);
            slot.preset.smoothType = ReadInt(ini, section, "aimbotSmoothType", slot.preset.smoothType);
            slot.preset.pidP = ReadFixedFloat(ini, section, "aimPidP", slot.preset.pidP);
            slot.preset.pidI = ReadFixedFloat(ini, section, "aimPidI", slot.preset.pidI);
            slot.preset.pidD = ReadFixedFloat(ini, section, "aimPidD", slot.preset.pidD);
            slot.preset.pidMaxIntegral = ReadFixedFloat(ini, section, "aimPidMaxIntegral", slot.preset.pidMaxIntegral);
            slot.preset.pidDeadzone = ReadFixedFloat(ini, section, "aimPidDeadzone", slot.preset.pidDeadzone);
            slot.preset.bezierControlPoints = ReadInt(ini, section, "aimBezierControlPoints", slot.preset.bezierControlPoints);
            slot.preset.bezierCurvature = ReadFixedFloat(ini, section, "aimBezierCurvature", slot.preset.bezierCurvature);
            slot.preset.bezierSpeed = ReadFixedFloat(ini, section, "aimBezierSpeed", slot.preset.bezierSpeed);
            if (KeyExists(ini, section, "key"))
                slot.preset.key = ReadInt(ini, section, "key", slot.preset.key);
            else
                slot.preset.key = ReadInt(ini, section, "aim_key", slot.preset.key);
            const bool hasAutoshot = KeyExists(ini, section, "aimbotAutoshot");
            const bool hasKeepFiring = KeyExists(ini, section, "aimbotKeepFiring");
            const bool hasFirePolicy = KeyExists(ini, section, "aimbotFirePolicy");
            slot.preset.autoshot = ReadBool(ini, section, "aimbotAutoshot", slot.preset.autoshot);
            slot.preset.keepFiring = ReadBool(ini, section, "aimbotKeepFiring", slot.preset.keepFiring);
            slot.preset.requireActionHeld = ReadBool(
                ini,
                section,
                "requireActionHeld",
                slot.preset.requireActionHeld);
            slot.preset.prediction = ReadBool(ini, section, "prediction", slot.preset.prediction);
            const bool hasPredictionMode = KeyExists(ini, section, "aimbotPredictionMode");
            slot.preset.predictionMode = ReadInt(
                ini,
                section,
                "aimbotPredictionMode",
                hasPredictionMode ? slot.preset.predictionMode : (slot.preset.prediction ? 1 : 2));
            slot.preset.predictFovEntry = ReadBool(ini, section, "predictFovEntry", slot.preset.predictFovEntry);
            slot.preset.fovEntryPredictionMs = ReadFixedFloat(ini, section, "fovEntryPredictionMs", slot.preset.fovEntryPredictionMs);
            slot.preset.fovEntryMaxOutsideDeg = ReadFixedFloat(ini, section, "fovEntryMaxOutsideDeg", slot.preset.fovEntryMaxOutsideDeg);
            slot.preset.firePolicy = ResolveFirePolicyWithLegacyFallback(
                ReadInt(ini, section, "aimbotFirePolicy", slot.preset.firePolicy),
                slot.preset.aimBehavior,
                hasFirePolicy,
                hasKeepFiring,
                slot.preset.keepFiring,
                hasAutoshot,
                slot.preset.autoshot);
            slot.preset.maxHeadDistance = ReadFixedFloat(ini, section, "aimbotMaxHead", slot.preset.maxHeadDistance);
            slot.preset.stickiness = ReadFixedFloat(ini, section, "aimbotStickiness", slot.preset.stickiness);
            slot.preset.pitchScale = ReadFixedFloat(ini, section, "aimbotPitchScale", slot.preset.pitchScale);
            slot.preset.priority = ReadInt(ini, section, "priority", slot.preset.priority);
            slot.preset.targetTeam = ReadInt(ini, section, "targetTeam", slot.preset.targetTeam);
            slot.preset.maxAimTime = ReadFixedFloat(ini, section, "aimbotMaxAim", slot.preset.maxAimTime);
            slot.preset.minCharge = ReadFixedFloat(ini, section, "aimbotMinCharge", slot.preset.minCharge);
            slot.preset.maxCharge = ReadFixedFloat(ini, section, "aimbotMaxCharge", slot.preset.maxCharge);
            slot.preset.ignoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(
                ini, section, "visibilityMode", "aimbotIgnoreInvisible", slot.preset.ignoreInvisible));
            slot.preset.contourEnabled = ReadBool(ini, section, "aimbotContourEnabled", false);
            slot.preset.traceCondition = ReadInt(ini, section, "aimbotTrace", slot.preset.traceCondition);
            slot.preset.unlockCondition = ReadInt(ini, section, "aimbotUnlock", slot.preset.unlockCondition);
            slot.preset.lockTime = ReadFixedFloat(ini, section, "aimbotLockTime", slot.preset.lockTime);
            slot.preset.maxDistance = ReadFixedFloat(ini, section, "aimbotMaxDist", slot.preset.maxDistance);
            slot.preset.minDistance = ReadFixedFloat(ini, section, "aimbotMinDist", slot.preset.minDistance);
            slot.preset.trackingDeadzone = ReadFixedFloat(ini, section, "trackingDeadzone", slot.preset.trackingDeadzone);
            slot.preset.flickShotClampMs = ReadFixedFloat(ini, section, "flickShotClampMs", slot.preset.flickShotClampMs);
            slot.preset.flickPostFireDelayMs = ReadFixedFloat(ini, section, "flickPostFireDelayMs", slot.preset.flickPostFireDelayMs);
            slot.preset.magneticShotIntervalMs = ReadFixedFloat(ini, section, "magneticShotIntervalMs", slot.preset.magneticShotIntervalMs);
            slot.preset.magneticPostFirePauseMs = ReadFixedFloat(ini, section, "magneticPostFirePauseMs", slot.preset.magneticPostFirePauseMs);
            slot.preset.magneticRecoveryMs = ReadFixedFloat(ini, section, "magneticRecoveryMs", slot.preset.magneticRecoveryMs);
            slot.preset.magneticPostFireYawScale = ReadFixedFloat(ini, section, "magneticPostFireYawScale", slot.preset.magneticPostFireYawScale);
            slot.preset.magneticPostFirePitchScale = ReadFixedFloat(ini, section, "magneticPostFirePitchScale", slot.preset.magneticPostFirePitchScale);
            slot.preset.magneticPreFireBoostWindowMs = ReadFixedFloat(ini, section, "magneticPreFireBoostWindowMs", slot.preset.magneticPreFireBoostWindowMs);
            slot.preset.magneticPreFireBoostScale = ReadFixedFloat(ini, section, "magneticPreFireBoostScale", slot.preset.magneticPreFireBoostScale);
            slot.preset.flickTrajectoryWait = ReadBool(ini, section, "flickTrajectoryWait", slot.preset.flickTrajectoryWait);
            slot.preset.flickTrajectoryWaitMs = ReadFixedFloat(ini, section, "flickTrajectoryWaitMs", slot.preset.flickTrajectoryWaitMs);
            slot.preset.flickTrajectoryApexWindowMs = ReadFixedFloat(ini, section, "flickTrajectoryApexWindowMs", slot.preset.flickTrajectoryApexWindowMs);
            slot.preset.flick2ndTriggerGate = ReadBool(ini, section, "flick2ndTriggerGate",
                ReadBool(ini, section, "aimbotTwoStageTriggerGate", slot.preset.flick2ndTriggerGate));
            slot.preset.flick2ndBoxPadding = ReadFixedFloat(ini, section, "flick2ndBoxPadding",
                ReadFixedFloat(ini, section, "aimbotTwoStageBoxPadding", slot.preset.flick2ndBoxPadding));
            slot.preset.flick2ndInnerRadius = ReadFixedFloat(ini, section, "flick2ndInnerRadius",
                ReadFixedFloat(ini, section, "aimbotTwoStageInnerRadius", slot.preset.flick2ndInnerRadius));
            slot.preset.flick2ndInnerSmoothScale = ReadFixedFloat(ini, section, "flick2ndInnerSmoothScale",
                ReadFixedFloat(ini, section, "aimbotTwoStageInnerSmoothScale", slot.preset.flick2ndInnerSmoothScale));
            slot.preset.flick2ndInnerMethod = ReadInt(ini, section, "flick2ndInnerMethod", slot.preset.flick2ndInnerMethod);
            if (KeyExists(ini, section, "aimbotTwoStage") &&
                ReadBool(ini, section, "aimbotTwoStage", false) &&
                IsFlickBehavior(slot.preset.aimBehavior)) {
                slot.preset.aimBehavior = kAimBehaviorFlick2nd;
            }
            slot.preset.trigger.action = ReadInt(ini, section, "triggerAction", slot.preset.trigger.action);
            slot.preset.trigger.mode = ReadInt(ini, section, "triggerMode", slot.preset.trigger.mode);
            slot.preset.trigger.key = ReadInt(ini, section, "triggerKey", slot.preset.trigger.key);
            slot.preset.trigger.shotInterval = ReadFixedFloat(ini, section, "triggerShotInterval", slot.preset.trigger.shotInterval);
            slot.preset.trigger.chargeAware = ReadBool(ini, section, "triggerChargeAware", slot.preset.trigger.chargeAware);
            slot.preset.trigger.minCharge = ReadFixedFloat(ini, section, "triggerMinCharge", slot.preset.trigger.minCharge);
            slot.preset.trigger.maxCharge = ReadFixedFloat(ini, section, "triggerMaxCharge", slot.preset.trigger.maxCharge);
            slot.preset.trigger.disableWhileReloading = ReadBool(
                ini,
                section,
                "triggerDisableWhileReloading",
                slot.preset.trigger.disableWhileReloading);
            slot.preset.trigger.ignoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(
                ini, section, "triggerVisibilityMode", "triggerIgnoreInvisible", slot.preset.trigger.ignoreInvisible));
            slot.preset.trigger.boneMask = static_cast<TriggerBoneMask>(
                ReadInt(ini, section, "triggerBoneMask", static_cast<int>(slot.preset.trigger.boneMask)));
            slot.preset.trigger.drawHitbox = ReadBool(ini, section, "triggerDrawHitbox", slot.preset.trigger.drawHitbox);
            // Legacy INI triggerEnabled is a stale nested copy.
            slot.preset.trigger.enabled = slot.enabled;
            slot.preset = ValidateHeroPresetValue(slot.preset);
            return slot;
        }

        bool TryLoadLegacyPresetForDefinition(const IniFile& ini,
                                              const HeroPresetDefinition& def,
                                              HeroPreset defaults,
                                              bool legacyFovApertureValues,
                                              bool legacyAimBehaviorValues,
                                              HeroPreset& outPreset)
        {
            if (def.legacyName && SectionExists(ini, def.legacyName)) {
                outPreset = ReadLegacyHeroPresetSectionUnlocked(
                    ini,
                    def.legacyName,
                    defaults,
                    legacyFovApertureValues,
                    legacyAimBehaviorValues);
                return true;
            }
            if (def.legacyAlias && SectionExists(ini, def.legacyAlias)) {
                outPreset = ReadLegacyHeroPresetSectionUnlocked(
                    ini,
                    def.legacyAlias,
                    defaults,
                    legacyFovApertureValues,
                    legacyAimBehaviorValues);
                return true;
            }
            return false;
        }

        void LoadHeroPresetsUnlocked(const IniFile& ini)
        {
            heroAimPresets.clear();
            heroTriggerPresets.clear();
            heroSkillPresets.clear();
            gLoadedHeroConfigVersion = 0;
            const HeroPreset presetDefaults = MakeHeroPresetFromCurrentUnlocked();
            const int fileVersion = ReadInt(ini, kMetaSection, kVersionKey, 0);
            const bool storedBoneUsesLegacyPresetIndex =
                fileVersion < kPresetBonesStoredAsAimBonesVersion;
            const bool legacyFovApertureValues =
                fileVersion < kFovAnglesStoredAsHalfAnglesVersion;
            const bool legacyAimBehaviorValues =
                fileVersion < kAimBehaviorSemanticsVersion;

            for (const HeroPresetDefinition& def : kHeroPresetDefinitions) {
                bool legacyAutoBone = false;
                if (def.legacyName && SectionExists(ini, def.legacyName))
                    legacyAutoBone = ReadBool(ini, def.legacyName, "autobone", false);
                else if (def.legacyAlias && SectionExists(ini, def.legacyAlias))
                    legacyAutoBone = ReadBool(ini, def.legacyAlias, "autobone", false);

                auto makeDefaultSlots = [&]() {
                    std::array<HeroSlotPreset, kHeroPresetSlotCount> slots{};
                    InitializeHeroPresetSlots(slots, 0, false, legacyAutoBone);
                    for (HeroSlotPreset& slot : slots) {
                        slot.preset = presetDefaults;
                        slot.preset.autoBone = legacyAutoBone;
                    }
                    return slots;
                };

                auto loadSlots = [&](HeroPresetSlotKind kind, std::array<HeroSlotPreset, kHeroPresetSlotCount>& slots) {
                    bool loadedAnySlot = false;
                    bool hasScopedSlots = false;
                    for (int slotIndex = 0; slotIndex < kHeroPresetSlotCount; ++slotIndex) {
                        const std::string scopedSection = HeroPresetSlotSectionName(def.presetName, kind, slotIndex);
                        if (SectionExists(ini, scopedSection.c_str())) {
                            hasScopedSlots = true;
                            break;
                        }
                    }

                    for (int slotIndex = 0; slotIndex < kHeroPresetSlotCount; ++slotIndex) {
                        const std::string scopedSection = HeroPresetSlotSectionName(def.presetName, kind, slotIndex);
                        const std::string legacySlotSection = HeroPresetSlotSectionName(def.presetName, slotIndex);
                        const char* sectionToRead = nullptr;
                        if (SectionExists(ini, scopedSection.c_str()))
                            sectionToRead = scopedSection.c_str();
                        else if (!hasScopedSlots && SectionExists(ini, legacySlotSection.c_str()))
                            sectionToRead = legacySlotSection.c_str();

                        if (sectionToRead) {
                            slots[static_cast<size_t>(slotIndex)] = ReadHeroPresetSectionUnlocked(
                                ini,
                                sectionToRead,
                                slots[static_cast<size_t>(slotIndex)],
                                slotIndex,
                                storedBoneUsesLegacyPresetIndex,
                                legacyFovApertureValues,
                                legacyAimBehaviorValues);
                            loadedAnySlot = true;
                        }
                    }

                    if (!loadedAnySlot) {
                        const std::string legacyPresetSection = HeroPresetSectionName(def.presetName);
                        if (SectionExists(ini, legacyPresetSection.c_str())) {
                            slots[0] = ReadHeroPresetSectionUnlocked(
                                ini, legacyPresetSection.c_str(), slots[0], 0,
                                storedBoneUsesLegacyPresetIndex,
                                legacyFovApertureValues,
                                legacyAimBehaviorValues);
                            loadedAnySlot = true;
                        } else {
                            HeroPreset legacyPreset{};
                            if (TryLoadLegacyPresetForDefinition(
                                    ini,
                                    def,
                                    presetDefaults,
                                    legacyFovApertureValues,
                                    legacyAimBehaviorValues,
                                    legacyPreset)) {
                                slots[0].present = true;
                                slots[0].enabled = true;
                                slots[0].preset = legacyPreset;
                                loadedAnySlot = true;
                            }
                        }
                    }

                    return loadedAnySlot;
                };

                auto aimSlots = makeDefaultSlots();
                auto triggerSlots = makeDefaultSlots();
                if (loadSlots(HeroPresetSlotKind::Aim, aimSlots))
                    heroAimPresets[def.heroId] = aimSlots;
                if (loadSlots(HeroPresetSlotKind::Trigger, triggerSlots))
                    heroTriggerPresets[def.heroId] = triggerSlots;
            }

            ValidateHeroPresetsUnlocked();
            MigrateDefaultBehaviorModesUnlocked();
        }

        bool IniHasHeroPresetSections(const IniFile& ini)
        {
            for (const HeroPresetDefinition& def : kHeroPresetDefinitions) {
                const std::string legacyPresetSection = HeroPresetSectionName(def.presetName);
                if (SectionExists(ini, legacyPresetSection.c_str()))
                    return true;
                if (def.legacyName && SectionExists(ini, def.legacyName))
                    return true;
                if (def.legacyAlias && SectionExists(ini, def.legacyAlias))
                    return true;

                for (int slotIndex = 0; slotIndex < kHeroPresetSlotCount; ++slotIndex) {
                    const std::string legacySlotSection = HeroPresetSlotSectionName(def.presetName, slotIndex);
                    if (SectionExists(ini, legacySlotSection.c_str()))
                        return true;

                    const std::string aimSlotSection = HeroPresetSlotSectionName(def.presetName, HeroPresetSlotKind::Aim, slotIndex);
                    if (SectionExists(ini, aimSlotSection.c_str()))
                        return true;

                    const std::string triggerSlotSection = HeroPresetSlotSectionName(def.presetName, HeroPresetSlotKind::Trigger, slotIndex);
                    if (SectionExists(ini, triggerSlotSection.c_str()))
                        return true;
                }
            }

            return false;
        }

        void MigrateLegacyGenjiSkillUnlocked(const IniFile* ini) {
            const uint64_t hero=eHero::HERO_GENJI;
            if (!ini) return;
            for (const auto& definition : AllHeroSkillDefinitions()) {
                if (definition.heroId != hero) continue;
                const std::string id = definition.skillId;
                const char* legacy = id == "auto-swift-strike" ? "AutoShiftGenji"
                    : id == "dragonblade" ? "GenjiBlade" : nullptr;
                if (!legacy || !KeyExists(*ini,"Genji",legacy)) continue;
                const auto existing = heroSkillPresets.find(hero);
                if (existing != heroSkillPresets.end() && existing->second.contains(id)) continue;
                auto settings = definition.defaultSettings;
                settings.enabled = ReadBool(*ini,"Genji",legacy,false);
                heroSkillPresets[hero][id] = settings;
                gLastHeroConfigNeedsSave = true;
            }
        }

        bool LoadHeroConfigOrMigrateUnlocked(const std::string& heroConfigPath, const IniFile* legacyIni,
                                             const rapidjson::Document* prepared = nullptr,
                                             bool deferMigrationSave = false)
        {
            rapidjson::Document read;
            if (!prepared && !ReadHeroConfigForLoad(heroConfigPath, read)) return false;
            const auto& document = prepared ? *prepared : read;
            if (!document.IsNull()) {
                if(!LoadHeroConfigUnlocked(heroConfigPath, document))return false;
                MigrateLegacyGenjiSkillUnlocked(legacyIni);
                if (!gLastHeroConfigNeedsSave || deferMigrationSave) return true;
                const bool saved = SaveHeroPresetsUnlocked(heroConfigPath);
                gLastHeroConfigNeedsSave = !saved;
                return saved;
            }
            heroAimPresets.clear();
            heroTriggerPresets.clear();
            heroSkillPresets.clear();
            if (legacyIni && IniHasHeroPresetSections(*legacyIni)) {
                LoadHeroPresetsUnlocked(*legacyIni);
                MigrateLegacyGenjiSkillUnlocked(legacyIni);
                if (deferMigrationSave) { gLastHeroConfigNeedsSave = true; return true; }
                const bool saved = SaveHeroPresetsUnlocked(heroConfigPath);
                LogConfig(saved ? Diagnostics::LogLevel::Info : Diagnostics::LogLevel::Warn,
                    "Legacy INI hero migration at %s: saved=%d.", heroConfigPath.c_str(), saved ? 1 : 0);
                return saved;
            }
            ValidateHeroPresetsUnlocked();
            MigrateDefaultBehaviorModesUnlocked();
            gLastHeroConfigNeedsSave = false; // No existing sidecar or legacy data to migrate.
            return true;
        }

        void LoadColor(const IniFile& ini, const char* section, const char* prefix, ImVec4& color)
        {
            const std::string x = std::string(prefix) + "x";
            const std::string y = std::string(prefix) + "y";
            const std::string z = std::string(prefix) + "z";
            const std::string w = std::string(prefix) + "w";
            color.x = ReadFixedFloat(ini, section, x.c_str(), color.x);
            color.y = ReadFixedFloat(ini, section, y.c_str(), color.y);
            color.z = ReadFixedFloat(ini, section, z.c_str(), color.z);
            color.w = ReadFixedFloat(ini, section, w.c_str(), color.w);
        }

        std::string FovRingStyleKeyPrefix(FovRingSlotKind kind, int slotIndex)
        {
            char buffer[32] = {};
            std::snprintf(buffer,
                          sizeof(buffer),
                          "%sSlot%d",
                          "aim",
                          slotIndex + 1);
            (void)kind;
            return buffer;
        }

        void LoadFovRingStyle(const IniFile& ini,
                              FovRingSlotKind kind,
                              int slotIndex,
                              FovRingSlotStyle& style)
        {
            constexpr const char* section = "Theme.FovRings";
            const std::string prefix = FovRingStyleKeyPrefix(kind, slotIndex);
            style.visible = ReadBool(ini, section, (prefix + "Visible").c_str(), style.visible);
            LoadColor(ini, section, (prefix + "Color").c_str(), style.color);
            style.thickness = ReadFixedFloat(ini, section, (prefix + "Thickness").c_str(), style.thickness);
            style.lineStyle = ReadInt(ini, section, (prefix + "LineStyle").c_str(), style.lineStyle);
            style.showLabel = ReadBool(ini, section, (prefix + "ShowLabel").c_str(), style.showLabel);
            style = ClampFovRingStyle(style, kind, slotIndex);
        }

        void LoadFovRingStyles(const IniFile& ini)
        {
            for (int slotIndex = 0; slotIndex < kMaxHeroPresetSlots; ++slotIndex) {
                LoadFovRingStyle(ini, FovRingSlotKind::Aim, slotIndex,
                                 aimFovRingStyles[static_cast<size_t>(slotIndex)]);
            }
        }

        void SaveFovRingStyle(const std::string& path,
                              FovRingSlotKind kind,
                              int slotIndex,
                              const FovRingSlotStyle& rawStyle)
        {
            constexpr const char* section = "Theme.FovRings";
            const FovRingSlotStyle style = ClampFovRingStyle(rawStyle, kind, slotIndex);
            const std::string prefix = FovRingStyleKeyPrefix(kind, slotIndex);
            WriteBoolValue(path, section, (prefix + "Visible").c_str(), style.visible);
            WriteColor(path, section, (prefix + "Color").c_str(), style.color);
            WriteFixedFloatValue(path, section, (prefix + "Thickness").c_str(), style.thickness);
            WriteIntValue(path, section, (prefix + "LineStyle").c_str(), style.lineStyle);
            WriteBoolValue(path, section, (prefix + "ShowLabel").c_str(), style.showLabel);
        }

        void SaveFovRingStyles(const std::string& path)
        {
            for (int slotIndex = 0; slotIndex < kMaxHeroPresetSlots; ++slotIndex) {
                SaveFovRingStyle(path,
                                 FovRingSlotKind::Aim,
                                 slotIndex,
                                 aimFovRingStyles[static_cast<size_t>(slotIndex)]);
            }
        }

        void LoadAimbotSettingsUnlocked(const IniFile& ini)
        {
            constexpr const char* section = kAimbotSection;

            const bool hasAutoshot = KeyExists(ini, section, "aimbotAutoshot");
            const bool hasKeepFiring = KeyExists(ini, section, "aimbotKeepFiring");
            const bool hasFirePolicy = KeyExists(ini, section, "aimbotFirePolicy");
            aimbotAutoshot = ReadBool(ini, section, "aimbotAutoshot", aimbotAutoshot);
            aimbotKeepFiring = ReadBool(ini, section, "aimbotKeepFiring", aimbotKeepFiring);
            aimbotRequireActionHeld = ReadBool(
                ini,
                section,
                "aimbotRequireActionHeld",
                aimbotRequireActionHeld);
            aimbotPredictionMode = ReadInt(ini, section, "aimbotPredictionMode", aimbotPredictionMode);
            aimbotPredictFovEntry = ReadBool(ini, section, "aimbotPredictFovEntry", aimbotPredictFovEntry);
            aimbotFovEntryPredictionMs = ReadFixedFloat(ini, section, "aimbotFovEntryPredictionMs", aimbotFovEntryPredictionMs);
            aimbotFovEntryMaxOutsideDeg = ReadFixedFloat(ini, section, "aimbotFovEntryMaxOutsideDeg", aimbotFovEntryMaxOutsideDeg);
            aimBehavior = ReadInt(ini, section, "aimBehavior", aimBehavior);
            aimbotFirePolicy = ResolveFirePolicyWithLegacyFallback(
                ReadInt(ini, section, "aimbotFirePolicy", aimbotFirePolicy),
                aimBehavior,
                hasFirePolicy,
                hasKeepFiring,
                aimbotKeepFiring,
                hasAutoshot,
                aimbotAutoshot);
            aimbotMaxHead = ReadFixedFloat(ini, section, "aimbotMaxHead", aimbotMaxHead);
            aimbotStickiness = ReadFixedFloat(ini, section, "aimbotStickiness", aimbotStickiness);
            aimbotPitchScale = ReadFixedFloat(ini, section, "aimbotPitchScale", aimbotPitchScale);
            aimbotMaxAim = ReadFixedFloat(ini, section, "aimbotMaxAim", aimbotMaxAim);
            aimbotMinCharge = ReadFixedFloat(ini, section, "aimbotMinCharge", aimbotMinCharge);
            aimbotMaxCharge = ReadFixedFloat(ini, section, "aimbotMaxCharge", aimbotMaxCharge);
            aimbotIgnoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(
                ini, section, "visibilityMode", "aimbotIgnoreInvisible", aimbotIgnoreInvisible));
            aimbotContourEnabled = ReadBool(ini, section, "aimbotContourEnabled", false);
            aimbotTrace = ReadInt(ini, section, "aimbotTrace", aimbotTrace);
            aimbotUnlock = ReadInt(ini, section, "aimbotUnlock", aimbotUnlock);
            aimbotLockTime = ReadFixedFloat(ini, section, "aimbotLockTime", aimbotLockTime);
            aimbotMaxDist = ReadFixedFloat(ini, section, "aimbotMaxDist", aimbotMaxDist);
            aimbotMinDist = ReadFixedFloat(ini, section, "aimbotMinDist", aimbotMinDist);
            aimbotAttack = ReadInt(ini, section, "aimbotAttack", aimbotAttack);
            aimbotTeam = ReadInt(ini, section, "aimbotTeam", aimbotTeam);
            aimbotPriority = ReadInt(ini, section, "aimbotPriority", aimbotPriority);
            aimPlan = AimPlan::Json::Decode(ReadString(ini,section,"aimPlanJson","{}"));
            rapidjson::Document modeState;modeState.Parse(ReadString(ini,section,"modeStateJson","{}").c_str());
            aimModeState=ModeJson::ReadState(modeState);
            aimbotTrackingDeadzone = ReadFixedFloat(ini, section, "aimbotTrackingDeadzone", aimbotTrackingDeadzone);
            aimbotBoneMask = static_cast<SkeletonBoneMask>(
                ReadInt(ini, section, "aimbotBoneMask", static_cast<int>(aimbotBoneMask)));
            aimbotFlickShotClampMs = ReadFixedFloat(ini, section, "aimbotFlickShotClampMs", aimbotFlickShotClampMs);
            aimbotFlickPostFireDelayMs = ReadFixedFloat(ini, section, "aimbotFlickPostFireDelayMs", aimbotFlickPostFireDelayMs);
            aimbotMagneticShotIntervalMs = ReadFixedFloat(ini, section, "aimbotMagneticShotIntervalMs", aimbotMagneticShotIntervalMs);
            aimbotMagneticPostFirePauseMs = ReadFixedFloat(ini, section, "aimbotMagneticPostFirePauseMs", aimbotMagneticPostFirePauseMs);
            aimbotMagneticRecoveryMs = ReadFixedFloat(ini, section, "aimbotMagneticRecoveryMs", aimbotMagneticRecoveryMs);
            aimbotMagneticPostFireYawScale = ReadFixedFloat(ini, section, "aimbotMagneticPostFireYawScale", aimbotMagneticPostFireYawScale);
            aimbotMagneticPostFirePitchScale = ReadFixedFloat(ini, section, "aimbotMagneticPostFirePitchScale", aimbotMagneticPostFirePitchScale);
            aimbotMagneticPreFireBoostWindowMs = ReadFixedFloat(ini, section, "aimbotMagneticPreFireBoostWindowMs", aimbotMagneticPreFireBoostWindowMs);
            aimbotMagneticPreFireBoostScale = ReadFixedFloat(ini, section, "aimbotMagneticPreFireBoostScale", aimbotMagneticPreFireBoostScale);
            aimbotFlickTrajectoryWait = ReadBool(ini, section, "aimbotFlickTrajectoryWait", aimbotFlickTrajectoryWait);
            aimbotFlickTrajectoryWaitMs = ReadFixedFloat(ini, section, "aimbotFlickTrajectoryWaitMs", aimbotFlickTrajectoryWaitMs);
            aimbotFlickTrajectoryApexWindowMs = ReadFixedFloat(ini, section, "aimbotFlickTrajectoryApexWindowMs", aimbotFlickTrajectoryApexWindowMs);
            aimbotFlick2ndTriggerGate = ReadBool(ini, section, "aimbotFlick2ndTriggerGate", aimbotFlick2ndTriggerGate);
            aimbotFlick2ndBoxPadding = ReadFixedFloat(ini, section, "aimbotFlick2ndBoxPadding", aimbotFlick2ndBoxPadding);
            aimbotFlick2ndInnerRadius = ReadFixedFloat(ini, section, "aimbotFlick2ndInnerRadius", aimbotFlick2ndInnerRadius);
            aimbotFlick2ndInnerSmoothScale = ReadFixedFloat(ini, section, "aimbotFlick2ndInnerSmoothScale", aimbotFlick2ndInnerSmoothScale);
            aimbotFlick2ndInnerMethod = ReadInt(ini, section, "aimbotFlick2ndInnerMethod", aimbotFlick2ndInnerMethod);
            const bool legacyTwoStage = ReadBool(ini, section, "aimbotTwoStage", false);
            if (!KeyExists(ini, section, "aimbotFlick2ndTriggerGate"))
                aimbotFlick2ndTriggerGate = ReadBool(ini, section, "aimbotTwoStageTriggerGate", aimbotFlick2ndTriggerGate);
            if (!KeyExists(ini, section, "aimbotFlick2ndBoxPadding"))
                aimbotFlick2ndBoxPadding = ReadFixedFloat(ini, section, "aimbotTwoStageBoxPadding", aimbotFlick2ndBoxPadding);
            if (!KeyExists(ini, section, "aimbotFlick2ndInnerRadius"))
                aimbotFlick2ndInnerRadius = ReadFixedFloat(ini, section, "aimbotTwoStageInnerRadius", aimbotFlick2ndInnerRadius);
            if (!KeyExists(ini, section, "aimbotFlick2ndInnerSmoothScale"))
                aimbotFlick2ndInnerSmoothScale = ReadFixedFloat(ini, section, "aimbotTwoStageInnerSmoothScale", aimbotFlick2ndInnerSmoothScale);
            const int fileVersion = ReadInt(ini, kMetaSection, kVersionKey, 0);
            aimBehavior = NormalizeAimBehaviorForLoad(
                aimBehavior,
                fileVersion < kAimBehaviorSemanticsVersion);
            if (legacyTwoStage && IsFlickBehavior(aimBehavior))
                aimBehavior = kAimBehaviorFlick2nd;
            aimOvershootCurve = ReadBool(ini, section, "aimOvershootCurve", aimOvershootCurve);
            aimOvershootGain = ReadFixedFloat(ini, section, "aimOvershootGain", aimOvershootGain);
            aimOvershootResetPixels = ReadFixedFloat(ini, section, "aimOvershootResetPixels", aimOvershootResetPixels);
            aimDryRun = ReadBool(ini, section, "aimDryRun", aimDryRun);
            aimVerboseLog = ReadBool(ini, section, "aimVerboseLog", aimVerboseLog);
            if (aimVerboseLogSessionOverride) {
                aimVerboseLogPersistedPreference = aimVerboseLog;
                aimVerboseLog = true;
            }
            aimDryRunLogIntervalMs = ReadInt(ini, section, "aimDryRunLogIntervalMs", aimDryRunLogIntervalMs);

            triggerbotMode = ReadInt(ini, section, "triggerbotMode", triggerbotMode);
            triggerbotKey = ReadInt(ini, section, "triggerbotKey", triggerbotKey);
            triggerbotShotInterval = ReadFixedFloat(ini, section, "triggerbotShotInterval", triggerbotShotInterval);
            triggerbotChargeAware = ReadBool(ini, section, "triggerbotChargeAware", triggerbotChargeAware);
            triggerbotMinCharge = ReadFixedFloat(ini, section, "triggerbotMinCharge", triggerbotMinCharge);
            triggerbotMaxCharge = ReadFixedFloat(ini, section, "triggerbotMaxCharge", triggerbotMaxCharge);
            triggerbotDisableWhileReloading = ReadBool(
                ini,
                section,
                "triggerbotDisableWhileReloading",
                triggerbotDisableWhileReloading);
            triggerbotIgnoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(
                ini, section, "triggerVisibilityMode", "triggerbotIgnoreInvisible", triggerbotIgnoreInvisible));
            triggerbotBoneMask = static_cast<TriggerBoneMask>(
                ReadInt(ini, section, "triggerbotBoneMask", static_cast<int>(triggerbotBoneMask)));

            triggerbotToggleActive = false;
            triggerbotToggleActive2 = false;
            triggerbotLastFireTick = 0;
        }

        AimMethodPreset ReadAimMethodPresetSection(const IniFile& ini, const char* section, int fallbackIndex)
        {
            AimMethodPreset preset{};
            preset.id = ReadInt(ini, section, "id", fallbackIndex + 1);
            preset.name = ReadString(ini, section, "name", NormalizeAimPresetName("", "Method Preset", fallbackIndex).c_str());
            preset.method = ReadInt(ini, section, "method", preset.method);
            preset.angularSpeedScale = ReadFixedFloat(ini, section, "angularSpeedScale", preset.angularSpeedScale);
            preset.pidP = ReadFixedFloat(ini, section, "pidP", preset.pidP);
            preset.pidI = ReadFixedFloat(ini, section, "pidI", preset.pidI);
            preset.pidD = ReadFixedFloat(ini, section, "pidD", preset.pidD);
            preset.pidMaxIntegral = ReadFixedFloat(ini, section, "pidMaxIntegral", preset.pidMaxIntegral);
            preset.pidDeadzone = ReadFixedFloat(ini, section, "pidDeadzone", preset.pidDeadzone);
            preset.bezierControlPoints = ReadInt(ini, section, "bezierControlPoints", preset.bezierControlPoints);
            preset.bezierCurvature = ReadFixedFloat(ini, section, "bezierCurvature", preset.bezierCurvature);
            preset.bezierSpeed = ReadFixedFloat(ini, section, "bezierSpeed", preset.bezierSpeed);
            preset.piecewiseNearDegrees = ReadFixedFloat(ini, section, "piecewiseNearDegrees", preset.piecewiseNearDegrees);
            preset.piecewiseMidDegrees = ReadFixedFloat(ini, section, "piecewiseMidDegrees", preset.piecewiseMidDegrees);
            preset.piecewiseFarDegrees = ReadFixedFloat(ini, section, "piecewiseFarDegrees", preset.piecewiseFarDegrees);
            preset.piecewiseNearScale = ReadFixedFloat(ini, section, "piecewiseNearScale", preset.piecewiseNearScale);
            preset.piecewiseMidScale = ReadFixedFloat(ini, section, "piecewiseMidScale", preset.piecewiseMidScale);
            preset.piecewiseFarScale = ReadFixedFloat(ini, section, "piecewiseFarScale", preset.piecewiseFarScale);
            preset.accelLimitedAcceleration = ReadFixedFloat(ini, section, "accelLimitedAcceleration", preset.accelLimitedAcceleration);
            preset.constantAngularSpeedDeg = ReadFixedFloat(ini, section, "constantAngularSpeedDeg", preset.constantAngularSpeedDeg);
            preset.hybridConstantSpeedDeg = ReadFixedFloat(ini, section, "hybridConstantSpeedDeg", preset.hybridConstantSpeedDeg);
            preset.hybridMaxSpeedDeg = ReadFixedFloat(ini, section, "hybridMaxSpeedDeg", preset.hybridMaxSpeedDeg);
            preset.hybridAccelerationDeg = ReadFixedFloat(ini, section, "hybridAccelerationDeg", preset.hybridAccelerationDeg);
            preset.hybridDecelerationDeg = ReadFixedFloat(ini, section, "hybridDecelerationDeg", preset.hybridDecelerationDeg);
            preset.hybridNearRadiusDeg = ReadFixedFloat(ini, section, "hybridNearRadiusDeg", preset.hybridNearRadiusDeg);
            preset.hybridTargetMotionGain = ReadFixedFloat(ini, section, "hybridTargetMotionGain", preset.hybridTargetMotionGain);
            preset.hybridSuddenMotionBoost = ReadFixedFloat(ini, section, "hybridSuddenMotionBoost", preset.hybridSuddenMotionBoost);
            preset.hybridDeadzoneDeg = ReadFixedFloat(ini, section, "hybridDeadzoneDeg", preset.hybridDeadzoneDeg);
            rapidjson::Document motion;motion.Parse(ReadString(ini,section,"motionJson","{}").c_str());
            if(motion.IsObject()) static_cast<AimPlan::Motion&>(preset)=AimPlan::Json::ReadMotion(
                motion.HasMember("motion")?motion["motion"]:static_cast<const rapidjson::Value&>(motion),preset);
            return ValidateAimMethodPresetValue(preset, fallbackIndex);
        }

        AimBehaviorPreset ReadAimBehaviorPresetSection(const IniFile& ini, const char* section, int fallbackIndex)
        {
            AimBehaviorPreset preset{};
            preset.id = ReadInt(ini, section, "id", fallbackIndex + 1);
            preset.name = ReadString(ini, section, "name", NormalizeAimPresetName("", "Behavior Preset", fallbackIndex).c_str());
            preset.behavior = ReadInt(ini, section, "behavior", preset.behavior);
            preset.defaultBehavior = ReadInt(ini, section, "defaultBehavior", -1);
            preset.method = ReadInt(ini, section, "method", preset.method);
            preset.methodPresetId = ReadInt(ini, section, "methodPresetId", preset.methodPresetId);
            preset.baseSpeed = ReadFixedFloat(ini, section, "baseSpeed", preset.baseSpeed);
            preset.startLimiter.enabled = ReadBool(
                ini, section, "startLimiterEnabled", preset.startLimiter.enabled);
            preset.startLimiter.initialCapDegPerSec = ReadFixedFloat(
                ini, section, "startLimiterInitialCapDegPerSec", preset.startLimiter.initialCapDegPerSec);
            preset.startLimiter.capRiseDegPerSec2 = ReadFixedFloat(
                ini, section, "startLimiterCapRiseDegPerSec2", preset.startLimiter.capRiseDegPerSec2);
            preset.startLimiter.restartOnTargetChange = ReadBool(
                ini, section, "startLimiterRestartOnTargetChange", preset.startLimiter.restartOnTargetChange);
            preset.moveSplitEnabled = ReadBool(ini, section, "moveSplitEnabled", preset.moveSplitEnabled);
            preset.moveSplitMaxPixels = ReadInt(ini, section, "moveSplitMaxPixels", preset.moveSplitMaxPixels);
            preset.moveSplitDelayUs = ReadInt(ini, section, "moveSplitDelayUs", preset.moveSplitDelayUs);
            if(const auto* method=FindAimMethodPreset(preset.methodPresetId)) preset.motion=*method;
            else preset.motion=CaptureBehaviorMotion(preset.behavior);
            rapidjson::Document mode;mode.Parse(ReadString(ini,section,"modeDefaultsJson","{}").c_str());
            if(mode.IsObject()) {
                if(mode.HasMember("tuning")) static_cast<AimBehaviorTuning&>(preset)=ModeJson::ReadTuning(
                    mode["tuning"], preset, preset.behavior);
                if(mode.HasMember("motion")) preset.motion=AimPlan::Json::ReadMotion(mode["motion"],preset.motion);
            }
            return ValidateAimBehaviorPresetValue(preset, fallbackIndex);
        }

        DynamicFovPreset ReadDynamicFovPresetSection(const IniFile& ini, const char* section, int fallbackIndex)
        {
            DynamicFovPreset preset{};
            preset.id = ReadInt(ini, section, "id", fallbackIndex + 1);
            preset.name = ReadString(ini, section, "name", NormalizeAimPresetName("", "Dynamic FOV", fallbackIndex).c_str());
            preset.smooth = ReadBool(ini, section, "smooth", preset.smooth);
            preset.worldDiameterM = ReadFixedFloat(ini, section, "worldDiameterM", preset.worldDiameterM);
            preset.pointCount = ReadInt(ini, section, "pointCount", preset.pointCount);
            for (int index = 0; index < kMaxDynamicFovPoints; ++index) {
                char distanceKey[32] = {};
                char fovKey[32] = {};
                std::snprintf(distanceKey, sizeof(distanceKey), "point%dDistanceM", index);
                std::snprintf(fovKey, sizeof(fovKey), "point%dFovDeg", index);
                preset.points[static_cast<size_t>(index)].distanceM =
                    ReadFixedFloat(ini, section, distanceKey, preset.points[static_cast<size_t>(index)].distanceM);
                preset.points[static_cast<size_t>(index)].fovDeg =
                    ReadFixedFloat(ini, section, fovKey, preset.points[static_cast<size_t>(index)].fovDeg);
            }
            return ValidateDynamicFovPresetForConfig(preset, fallbackIndex);
        }

        void LoadAimCustomPresetsUnlocked(const IniFile& ini)
        {
            constexpr const char* section = kAimMethodSection;
            const int methodPresetCount = std::clamp(
                ReadInt(ini, section, "methodPresetCount", 0),
                0,
                kMaxAimCustomPresets);
            aimMethodPresets.clear();
            aimMethodPresets.reserve(static_cast<size_t>(methodPresetCount));
            for (int index = 0; index < methodPresetCount; ++index) {
                char presetSection[64] = {};
                std::snprintf(presetSection, sizeof(presetSection), "AimMethodPreset.%d", index);
                if (!SectionExists(ini, presetSection))
                    continue;
                aimMethodPresets.push_back(ReadAimMethodPresetSection(ini, presetSection, index));
            }
            ValidateAimCustomPresetsUnlocked();

            const int behaviorPresetCount = std::clamp(
                ReadInt(ini, section, "behaviorPresetCount", 0),
                0,
                kMaxAimBehaviorPresets);
            nextAimBehaviorPresetId=(std::max)(1,ReadInt(ini,section,"nextBehaviorPresetId",1));
            aimBehaviorPresets.clear();
            aimBehaviorPresets.reserve(static_cast<size_t>(behaviorPresetCount));
            for (int index = 0; index < behaviorPresetCount; ++index) {
                char presetSection[64] = {};
                std::snprintf(presetSection, sizeof(presetSection), "AimBehaviorPreset.%d", index);
                if (!SectionExists(ini, presetSection))
                    continue;
                aimBehaviorPresets.push_back(ReadAimBehaviorPresetSection(ini, presetSection, index));
            }
            ValidateAimCustomPresetsUnlocked();

            const int dynamicFovPresetCount = std::clamp(
                ReadInt(ini, section, "dynamicFovPresetCount", 0),
                0,
                kMaxAimCustomPresets);
            dynamicFovPresets.clear();
            dynamicFovPresets.reserve(static_cast<size_t>(dynamicFovPresetCount));
            for (int index = 0; index < dynamicFovPresetCount; ++index) {
                char presetSection[64] = {};
                std::snprintf(presetSection, sizeof(presetSection), "DynamicFovPreset.%d", index);
                if (!SectionExists(ini, presetSection))
                    continue;
                dynamicFovPresets.push_back(ReadDynamicFovPresetSection(ini, presetSection, index));
            }
            ValidateAimCustomPresetsUnlocked();
        }

        void LoadAimMethodSettingsUnlocked(const IniFile& ini)
        {
            constexpr const char* section = kAimMethodSection;
            flickRepeatWindowMs = OW::FlickRepeat::WindowMs(ReadFixedFloat(
                ini, section, "flickRepeatWindowMs", flickRepeatWindowMs));
            flickRepeatMaxSpeedDegPerSec = OW::FlickRepeat::MaxSpeedDegPerSec(ReadFixedFloat(
                ini, section, "flickRepeatMaxSpeedDegPerSec", flickRepeatMaxSpeedDegPerSec));
            constexpr std::array<const char*, kAimBehaviorCount> methodKeys = {
                "trackingMethod",
                "flickMethod",
                "flick2ndMethod",
                "reacquireMethod",
                "magneticTriggerMethod"
            };
            constexpr std::array<const char*, kAimBehaviorCount> speedKeys = {
                "trackingBaseSpeed",
                "flickBaseSpeed",
                "flick2ndBaseSpeed",
                "reacquireBaseSpeed",
                "magneticTriggerBaseSpeed"
            };
            constexpr std::array<const char*, kAimBehaviorCount> startLimiterEnabledKeys = {
                "trackingStartLimiterEnabled",
                "flickStartLimiterEnabled",
                "flick2ndStartLimiterEnabled",
                "reacquireStartLimiterEnabled",
                "magneticTriggerStartLimiterEnabled"
            };
            constexpr std::array<const char*, kAimBehaviorCount> startLimiterInitialCapKeys = {
                "trackingStartLimiterInitialCapDegPerSec",
                "flickStartLimiterInitialCapDegPerSec",
                "flick2ndStartLimiterInitialCapDegPerSec",
                "reacquireStartLimiterInitialCapDegPerSec",
                "magneticTriggerStartLimiterInitialCapDegPerSec"
            };
            constexpr std::array<const char*, kAimBehaviorCount> startLimiterCapRiseKeys = {
                "trackingStartLimiterCapRiseDegPerSec2",
                "flickStartLimiterCapRiseDegPerSec2",
                "flick2ndStartLimiterCapRiseDegPerSec2",
                "reacquireStartLimiterCapRiseDegPerSec2",
                "magneticTriggerStartLimiterCapRiseDegPerSec2"
            };
            constexpr std::array<const char*, kAimBehaviorCount> startLimiterRestartKeys = {
                "trackingStartLimiterRestartOnTargetChange",
                "flickStartLimiterRestartOnTargetChange",
                "flick2ndStartLimiterRestartOnTargetChange",
                "reacquireStartLimiterRestartOnTargetChange",
                "magneticTriggerStartLimiterRestartOnTargetChange"
            };
            constexpr std::array<const char*, kAimBehaviorCount> methodPresetKeys = {
                "trackingMethodPresetId",
                "flickMethodPresetId",
                "flick2ndMethodPresetId",
                "reacquireMethodPresetId",
                "magneticTriggerMethodPresetId"
            };
            constexpr std::array<const char*, kAimBehaviorCount> splitEnabledKeys = {
                "trackingMoveSplitEnabled",
                "flickMoveSplitEnabled",
                "flick2ndMoveSplitEnabled",
                "reacquireMoveSplitEnabled",
                "magneticTriggerMoveSplitEnabled"
            };
            constexpr std::array<const char*, kAimBehaviorCount> splitMaxPixelsKeys = {
                "trackingMoveSplitMaxPixels",
                "flickMoveSplitMaxPixels",
                "flick2ndMoveSplitMaxPixels",
                "reacquireMoveSplitMaxPixels",
                "magneticTriggerMoveSplitMaxPixels"
            };
            constexpr std::array<const char*, kAimBehaviorCount> splitDelayUsKeys = {
                "trackingMoveSplitDelayUs",
                "flickMoveSplitDelayUs",
                "flick2ndMoveSplitDelayUs",
                "reacquireMoveSplitDelayUs",
                "magneticTriggerMoveSplitDelayUs"
            };
            constexpr std::array<const char*, kAimBehaviorCount> legacyMethodKeys = {
                nullptr, nullptr, nullptr, nullptr, "assistFlickMethod"
            };
            constexpr std::array<const char*, kAimBehaviorCount> legacySpeedKeys = {
                nullptr, nullptr, nullptr, nullptr, "assistFlickBaseSpeed"
            };
            constexpr std::array<const char*, kAimBehaviorCount> legacyMethodPresetKeys = {
                nullptr, nullptr, nullptr, nullptr, "assistFlickMethodPresetId"
            };
            constexpr std::array<const char*, kAimBehaviorCount> legacySplitEnabledKeys = {
                nullptr, nullptr, nullptr, nullptr, "assistFlickMoveSplitEnabled"
            };
            constexpr std::array<const char*, kAimBehaviorCount> legacySplitMaxPixelsKeys = {
                nullptr, nullptr, nullptr, nullptr, "assistFlickMoveSplitMaxPixels"
            };
            constexpr std::array<const char*, kAimBehaviorCount> legacySplitDelayUsKeys = {
                nullptr, nullptr, nullptr, nullptr, "assistFlickMoveSplitDelayUs"
            };
            constexpr std::array angularSpeedKeys = {
                "linearAngularSpeedScale",
                "pidAngularSpeedScale",
                "bezierAngularSpeedScale",
                "piecewiseAngularSpeedScale",
                "accelLimitedAngularSpeedScale",
                "constantAngularSpeedScale",
                "hybridPidAngularSpeedScale",
                "shuwuAngularSpeedScale",
                "errorResponseCurveAngularSpeedScale",
                "koiProportionalAngularSpeedScale"
            };
            static_assert(angularSpeedKeys.size() == kAimMethodCount);

            aimMethod = ReadInt(ini, section, "aimMethod", aimMethod);
            aimPidP = ReadFixedFloat(ini, section, "aimPidP", aimPidP);
            aimPidI = ReadFixedFloat(ini, section, "aimPidI", aimPidI);
            aimPidD = ReadFixedFloat(ini, section, "aimPidD", aimPidD);
            aimPidMaxIntegral = ReadFixedFloat(ini, section, "aimPidMaxIntegral", aimPidMaxIntegral);
            aimPidDeadzone = ReadFixedFloat(ini, section, "aimPidDeadzone", aimPidDeadzone);
            aimBezierControlPoints = ReadInt(ini, section, "aimBezierControlPoints", aimBezierControlPoints);
            aimBezierCurvature = ReadFixedFloat(ini, section, "aimBezierCurvature", aimBezierCurvature);
            aimBezierSpeed = ReadFixedFloat(ini, section, "aimBezierSpeed", aimBezierSpeed);
            aimPiecewiseNearDegrees = ReadFixedFloat(ini, section, "aimPiecewiseNearDegrees", aimPiecewiseNearDegrees);
            aimPiecewiseMidDegrees = ReadFixedFloat(ini, section, "aimPiecewiseMidDegrees", aimPiecewiseMidDegrees);
            aimPiecewiseFarDegrees = ReadFixedFloat(ini, section, "aimPiecewiseFarDegrees", aimPiecewiseFarDegrees);
            aimPiecewiseNearScale = ReadFixedFloat(ini, section, "aimPiecewiseNearScale", aimPiecewiseNearScale);
            aimPiecewiseMidScale = ReadFixedFloat(ini, section, "aimPiecewiseMidScale", aimPiecewiseMidScale);
            aimPiecewiseFarScale = ReadFixedFloat(ini, section, "aimPiecewiseFarScale", aimPiecewiseFarScale);
            aimAccelLimitedAcceleration = ReadFixedFloat(ini, section, "aimAccelLimitedAcceleration", aimAccelLimitedAcceleration);
            aimConstantAngularSpeedDeg = ReadFixedFloat(ini, section, "aimConstantAngularSpeedDeg", aimConstantAngularSpeedDeg);
            aimHybridConstantSpeedDeg = ReadFixedFloat(ini, section, "aimHybridConstantSpeedDeg", aimHybridConstantSpeedDeg);
            aimHybridMaxSpeedDeg = ReadFixedFloat(ini, section, "aimHybridMaxSpeedDeg", aimHybridMaxSpeedDeg);
            aimHybridAccelerationDeg = ReadFixedFloat(ini, section, "aimHybridAccelerationDeg", aimHybridAccelerationDeg);
            aimHybridDecelerationDeg = ReadFixedFloat(ini, section, "aimHybridDecelerationDeg", aimHybridDecelerationDeg);
            aimHybridNearRadiusDeg = ReadFixedFloat(ini, section, "aimHybridNearRadiusDeg", aimHybridNearRadiusDeg);
            aimHybridTargetMotionGain = ReadFixedFloat(ini, section, "aimHybridTargetMotionGain", aimHybridTargetMotionGain);
            aimHybridSuddenMotionBoost = ReadFixedFloat(ini, section, "aimHybridSuddenMotionBoost", aimHybridSuddenMotionBoost);
            aimHybridDeadzoneDeg = ReadFixedFloat(ini, section, "aimHybridDeadzoneDeg", aimHybridDeadzoneDeg);

            for (size_t index = 0; index < aimBehaviorMethod.size(); ++index) {
                const int methodFallback = legacyMethodKeys[index] && KeyExists(ini, section, legacyMethodKeys[index])
                    ? ReadInt(ini, section, legacyMethodKeys[index], aimMethod)
                    : aimMethod;
                const float speedFallback = legacySpeedKeys[index] && KeyExists(ini, section, legacySpeedKeys[index])
                    ? ReadFixedFloat(ini, section, legacySpeedKeys[index], 100.0f)
                    : 100.0f;
                const bool splitEnabledFallback = legacySplitEnabledKeys[index] && KeyExists(ini, section, legacySplitEnabledKeys[index])
                    ? ReadBool(ini, section, legacySplitEnabledKeys[index], aimBehaviorMoveSplitEnabled[index])
                    : aimBehaviorMoveSplitEnabled[index];
                const int splitMaxPixelsFallback = legacySplitMaxPixelsKeys[index] && KeyExists(ini, section, legacySplitMaxPixelsKeys[index])
                    ? ReadInt(ini, section, legacySplitMaxPixelsKeys[index], aimBehaviorMoveSplitMaxPixels[index])
                    : aimBehaviorMoveSplitMaxPixels[index];
                const int splitDelayUsFallback = legacySplitDelayUsKeys[index] && KeyExists(ini, section, legacySplitDelayUsKeys[index])
                    ? ReadInt(ini, section, legacySplitDelayUsKeys[index], aimBehaviorMoveSplitDelayUs[index])
                    : aimBehaviorMoveSplitDelayUs[index];
                aimBehaviorMethod[index] = ReadInt(ini, section, methodKeys[index], methodFallback);
                aimBehaviorBaseSpeed[index] = ReadFixedFloat(ini, section, speedKeys[index], speedFallback);
                AimStartLimiterProfile startLimiter = aimBehaviorStartLimiterProfiles[index];
                startLimiter.enabled = ReadBool(
                    ini, section, startLimiterEnabledKeys[index], startLimiter.enabled);
                startLimiter.initialCapDegPerSec = ReadFixedFloat(
                    ini, section, startLimiterInitialCapKeys[index], startLimiter.initialCapDegPerSec);
                startLimiter.capRiseDegPerSec2 = ReadFixedFloat(
                    ini, section, startLimiterCapRiseKeys[index], startLimiter.capRiseDegPerSec2);
                startLimiter.restartOnTargetChange = ReadBool(
                    ini, section, startLimiterRestartKeys[index], startLimiter.restartOnTargetChange);
                aimBehaviorStartLimiterProfiles[index] =
                    ValidateAimStartLimiterProfile(startLimiter);
                aimBehaviorMoveSplitEnabled[index] = ReadBool(
                    ini,
                    section,
                    splitEnabledKeys[index],
                    splitEnabledFallback);
                aimBehaviorMoveSplitMaxPixels[index] = ReadInt(
                    ini,
                    section,
                    splitMaxPixelsKeys[index],
                    splitMaxPixelsFallback);
                aimBehaviorMoveSplitDelayUs[index] = ReadInt(
                    ini,
                    section,
                    splitDelayUsKeys[index],
                    splitDelayUsFallback);
            }
            if (!KeyExists(ini, section, "flick2ndMethod"))
                aimBehaviorMethod[static_cast<size_t>(kAimBehaviorFlick2nd)] =
                    ReadInt(ini, section, "flickClampMethod", aimBehaviorMethod[static_cast<size_t>(kAimBehaviorFlick2nd)]);
            if (!KeyExists(ini, section, "flick2ndBaseSpeed"))
                aimBehaviorBaseSpeed[static_cast<size_t>(kAimBehaviorFlick2nd)] =
                    ReadFixedFloat(ini, section, "flickClampBaseSpeed", aimBehaviorBaseSpeed[static_cast<size_t>(kAimBehaviorFlick2nd)]);
            for (size_t index = 0; index < aimMethodAngularSpeedScale.size(); ++index)
                aimMethodAngularSpeedScale[index] = ReadFixedFloat(ini, section, angularSpeedKeys[index], 100.0f);
            LoadAimCustomPresetsUnlocked(ini);
            for (size_t index = 0; index < aimBehaviorMethodPreset.size(); ++index) {
                const int methodPresetFallback = legacyMethodPresetKeys[index] && KeyExists(ini, section, legacyMethodPresetKeys[index])
                    ? ReadInt(ini, section, legacyMethodPresetKeys[index], -1)
                    : -1;
                aimBehaviorMethodPreset[index] = ReadInt(ini, section, methodPresetKeys[index], methodPresetFallback);
            }
            aimBehaviorPresetId = ReadInt(ini, section, "aimBehaviorPresetId", aimBehaviorPresetId);
        }

        void SaveAimbotSettingsUnlocked(const std::string& path)
        {
            constexpr const char* section = kAimbotSection;

            WriteBoolValue(path, section, "aimbotAutoshot", aimbotAutoshot);
            WriteBoolValue(path, section, "aimbotKeepFiring", aimbotKeepFiring);
            WriteBoolValue(path, section, "aimbotRequireActionHeld", aimbotRequireActionHeld);
            WriteIntValue(path, section, "aimbotPredictionMode", aimbotPredictionMode);
            WriteBoolValue(path, section, "aimbotPredictFovEntry", aimbotPredictFovEntry);
            WriteFixedFloatValue(path, section, "aimbotFovEntryPredictionMs", ClampFovEntryPredictionMs(aimbotFovEntryPredictionMs));
            WriteFixedFloatValue(path, section, "aimbotFovEntryMaxOutsideDeg", ClampFovEntryMaxOutsideDeg(aimbotFovEntryMaxOutsideDeg));
            WriteIntValue(path, section, "aimBehavior", aimBehavior);
            WriteIntValue(path, section, "aimbotFirePolicy", aimbotFirePolicy);
            WriteFixedFloatValue(path, section, "aimbotMaxHead", aimbotMaxHead);
            WriteFixedFloatValue(path, section, "aimbotStickiness", aimbotStickiness);
            WriteFixedFloatValue(path, section, "aimbotPitchScale", aimbotPitchScale);
            WriteFixedFloatValue(path, section, "aimbotMaxAim", aimbotMaxAim);
            WriteFixedFloatValue(path, section, "aimbotMinCharge", aimbotMinCharge);
            WriteFixedFloatValue(path, section, "aimbotMaxCharge", aimbotMaxCharge);
            WriteIntValue(path, section, "visibilityMode",
                static_cast<int>(TargetVisibilityFromLegacyIgnoreInvisible(aimbotIgnoreInvisible)));
            WriteBoolValue(path, section, "aimbotContourEnabled", aimbotContourEnabled);
            WriteIntValue(path, section, "aimbotTrace", aimbotTrace);
            WriteIntValue(path, section, "aimbotUnlock", aimbotUnlock);
            WriteFixedFloatValue(path, section, "aimbotLockTime", aimbotLockTime);
            WriteFixedFloatValue(path, section, "aimbotMaxDist", aimbotMaxDist);
            WriteFixedFloatValue(path, section, "aimbotMinDist", aimbotMinDist);
            WriteIntValue(path, section, "aimbotAttack", aimbotAttack);
            WriteIntValue(path, section, "aimbotTeam", aimbotTeam);
            WriteIntValue(path, section, "aimbotPriority", aimbotPriority);
            WriteStringValue(path,section,"aimPlanJson",AimPlan::Json::Encode(aimPlan).c_str());
            rapidjson::Document modeState;auto stateValue=ModeJson::StateJson(aimModeState,modeState.GetAllocator());
            WriteStringValue(path,section,"modeStateJson",ModeJson::Encode(stateValue).c_str());
            WriteFixedFloatValue(path, section, "aimbotTrackingDeadzone", aimbotTrackingDeadzone);
            WriteIntValue(path, section, "aimbotBoneMask", static_cast<int>(aimbotBoneMask));
            WriteFixedFloatValue(path, section, "aimbotFlickShotClampMs", aimbotFlickShotClampMs);
            WriteFixedFloatValue(path, section, "aimbotFlickPostFireDelayMs", aimbotFlickPostFireDelayMs);
            WriteFixedFloatValue(path, section, "aimbotMagneticShotIntervalMs", aimbotMagneticShotIntervalMs);
            WriteFixedFloatValue(path, section, "aimbotMagneticPostFirePauseMs", aimbotMagneticPostFirePauseMs);
            WriteFixedFloatValue(path, section, "aimbotMagneticRecoveryMs", aimbotMagneticRecoveryMs);
            WriteFixedFloatValue(path, section, "aimbotMagneticPostFireYawScale", aimbotMagneticPostFireYawScale);
            WriteFixedFloatValue(path, section, "aimbotMagneticPostFirePitchScale", aimbotMagneticPostFirePitchScale);
            WriteFixedFloatValue(path, section, "aimbotMagneticPreFireBoostWindowMs", aimbotMagneticPreFireBoostWindowMs);
            WriteFixedFloatValue(path, section, "aimbotMagneticPreFireBoostScale", aimbotMagneticPreFireBoostScale);
            WriteBoolValue(path, section, "aimbotFlickTrajectoryWait", aimbotFlickTrajectoryWait);
            WriteFixedFloatValue(path, section, "aimbotFlickTrajectoryWaitMs", aimbotFlickTrajectoryWaitMs);
            WriteFixedFloatValue(path, section, "aimbotFlickTrajectoryApexWindowMs", aimbotFlickTrajectoryApexWindowMs);
            WriteBoolValue(path, section, "aimbotFlick2ndTriggerGate", aimbotFlick2ndTriggerGate);
            WriteFixedFloatValue(path, section, "aimbotFlick2ndBoxPadding", aimbotFlick2ndBoxPadding);
            WriteFixedFloatValue(path, section, "aimbotFlick2ndInnerRadius", aimbotFlick2ndInnerRadius);
            WriteFixedFloatValue(path, section, "aimbotFlick2ndInnerSmoothScale", aimbotFlick2ndInnerSmoothScale);
            WriteIntValue(path, section, "aimbotFlick2ndInnerMethod", ClampAimMethodOverride(aimbotFlick2ndInnerMethod));
            WriteBoolValue(path, section, "aimOvershootCurve", aimOvershootCurve);
            WriteFixedFloatValue(path, section, "aimOvershootGain", aimOvershootGain);
            WriteFixedFloatValue(path, section, "aimOvershootResetPixels", aimOvershootResetPixels);
            WriteBoolValue(path, section, "aimDryRun", aimDryRun);
            WriteBoolValue(path, section, "aimVerboseLog",
                aimVerboseLogSessionOverride ? aimVerboseLogPersistedPreference : aimVerboseLog);
            WriteIntValue(path, section, "aimDryRunLogIntervalMs", aimDryRunLogIntervalMs);

            WriteIntValue(path, section, "triggerbotMode", triggerbotMode);
            WriteIntValue(path, section, "triggerbotKey", triggerbotKey);
            WriteFixedFloatValue(path, section, "triggerbotShotInterval", triggerbotShotInterval);
            WriteBoolValue(path, section, "triggerbotChargeAware", triggerbotChargeAware);
            WriteFixedFloatValue(path, section, "triggerbotMinCharge", triggerbotMinCharge);
            WriteFixedFloatValue(path, section, "triggerbotMaxCharge", triggerbotMaxCharge);
            WriteBoolValue(path, section, "triggerbotDisableWhileReloading", triggerbotDisableWhileReloading);
            WriteIntValue(path, section, "triggerVisibilityMode",
                static_cast<int>(TargetVisibilityFromLegacyIgnoreInvisible(triggerbotIgnoreInvisible)));
            WriteIntValue(path, section, "triggerbotBoneMask", static_cast<int>(triggerbotBoneMask));
        }

        void WriteAimMethodPresetSection(const std::string& path,
                                         const char* section,
                                         const AimMethodPreset& rawPreset,
                                         int fallbackIndex)
        {
            const AimMethodPreset preset = ValidateAimMethodPresetValue(rawPreset, fallbackIndex);
            AimPlan::Plan motionPlan; motionPlan.motion=preset;
            WriteStringValue(path,section,"motionJson",AimPlan::Json::Encode(motionPlan).c_str());
            WriteIntValue(path, section, "id", preset.id);
            WriteStringValue(path, section, "name", preset.name.c_str());
            WriteIntValue(path, section, "method", preset.method);
            WriteFixedFloatValue(path, section, "angularSpeedScale", preset.angularSpeedScale);
            WriteFixedFloatValue(path, section, "pidP", preset.pidP);
            WriteFixedFloatValue(path, section, "pidI", preset.pidI);
            WriteFixedFloatValue(path, section, "pidD", preset.pidD);
            WriteFixedFloatValue(path, section, "pidMaxIntegral", preset.pidMaxIntegral);
            WriteFixedFloatValue(path, section, "pidDeadzone", preset.pidDeadzone);
            WriteIntValue(path, section, "bezierControlPoints", preset.bezierControlPoints);
            WriteFixedFloatValue(path, section, "bezierCurvature", preset.bezierCurvature);
            WriteFixedFloatValue(path, section, "bezierSpeed", preset.bezierSpeed);
            WriteFixedFloatValue(path, section, "piecewiseNearDegrees", preset.piecewiseNearDegrees);
            WriteFixedFloatValue(path, section, "piecewiseMidDegrees", preset.piecewiseMidDegrees);
            WriteFixedFloatValue(path, section, "piecewiseFarDegrees", preset.piecewiseFarDegrees);
            WriteFixedFloatValue(path, section, "piecewiseNearScale", preset.piecewiseNearScale);
            WriteFixedFloatValue(path, section, "piecewiseMidScale", preset.piecewiseMidScale);
            WriteFixedFloatValue(path, section, "piecewiseFarScale", preset.piecewiseFarScale);
            WriteFixedFloatValue(path, section, "accelLimitedAcceleration", preset.accelLimitedAcceleration);
            WriteFixedFloatValue(path, section, "constantAngularSpeedDeg", preset.constantAngularSpeedDeg);
            WriteFixedFloatValue(path, section, "hybridConstantSpeedDeg", preset.hybridConstantSpeedDeg);
            WriteFixedFloatValue(path, section, "hybridMaxSpeedDeg", preset.hybridMaxSpeedDeg);
            WriteFixedFloatValue(path, section, "hybridAccelerationDeg", preset.hybridAccelerationDeg);
            WriteFixedFloatValue(path, section, "hybridDecelerationDeg", preset.hybridDecelerationDeg);
            WriteFixedFloatValue(path, section, "hybridNearRadiusDeg", preset.hybridNearRadiusDeg);
            WriteFixedFloatValue(path, section, "hybridTargetMotionGain", preset.hybridTargetMotionGain);
            WriteFixedFloatValue(path, section, "hybridSuddenMotionBoost", preset.hybridSuddenMotionBoost);
            WriteFixedFloatValue(path, section, "hybridDeadzoneDeg", preset.hybridDeadzoneDeg);
        }

        void WriteAimBehaviorPresetSection(const std::string& path,
                                           const char* section,
                                           const AimBehaviorPreset& rawPreset,
                                           int fallbackIndex)
        {
            const AimBehaviorPreset preset = ValidateAimBehaviorPresetValue(rawPreset, fallbackIndex);
            rapidjson::Document mode(rapidjson::kObjectType);auto& allocator=mode.GetAllocator();
            mode.AddMember("tuning",ModeJson::TuningJson(preset,allocator),allocator);
            mode.AddMember("motion",AimPlan::Json::MotionJson(preset.motion,allocator),allocator);
            WriteStringValue(path,section,"modeDefaultsJson",ModeJson::Encode(mode).c_str());
            WriteIntValue(path, section, "id", preset.id);
            WriteStringValue(path, section, "name", preset.name.c_str());
            WriteIntValue(path, section, "behavior", preset.behavior);
            WriteIntValue(path, section, "defaultBehavior", preset.defaultBehavior);
            WriteIntValue(path, section, "method", preset.method);
            WriteIntValue(path, section, "methodPresetId", preset.methodPresetId);
            WriteFixedFloatValue(path, section, "baseSpeed", preset.baseSpeed);
            WriteBoolValue(path, section, "startLimiterEnabled", preset.startLimiter.enabled);
            WriteFixedFloatValue(path, section, "startLimiterInitialCapDegPerSec", preset.startLimiter.initialCapDegPerSec);
            WriteFixedFloatValue(path, section, "startLimiterCapRiseDegPerSec2", preset.startLimiter.capRiseDegPerSec2);
            WriteBoolValue(path, section, "startLimiterRestartOnTargetChange", preset.startLimiter.restartOnTargetChange);
            WriteBoolValue(path, section, "moveSplitEnabled", preset.moveSplitEnabled);
            WriteIntValue(path, section, "moveSplitMaxPixels", preset.moveSplitMaxPixels);
            WriteIntValue(path, section, "moveSplitDelayUs", preset.moveSplitDelayUs);
        }

        void WriteDynamicFovPresetSection(const std::string& path,
                                          const char* section,
                                          const DynamicFovPreset& rawPreset,
                                          int fallbackIndex)
        {
            const DynamicFovPreset preset = ValidateDynamicFovPresetForConfig(rawPreset, fallbackIndex);
            WriteIntValue(path, section, "id", preset.id);
            WriteStringValue(path, section, "name", preset.name.c_str());
            WriteBoolValue(path, section, "smooth", preset.smooth);
            WriteFixedFloatValue(path, section, "worldDiameterM", preset.worldDiameterM);
            WriteIntValue(path, section, "pointCount", preset.pointCount);
            for (int index = 0; index < kMaxDynamicFovPoints; ++index) {
                char distanceKey[32] = {};
                char fovKey[32] = {};
                std::snprintf(distanceKey, sizeof(distanceKey), "point%dDistanceM", index);
                std::snprintf(fovKey, sizeof(fovKey), "point%dFovDeg", index);
                WriteFixedFloatValue(
                    path,
                    section,
                    distanceKey,
                    preset.points[static_cast<size_t>(index)].distanceM);
                WriteFixedFloatValue(
                    path,
                    section,
                    fovKey,
                    preset.points[static_cast<size_t>(index)].fovDeg);
            }
        }

        void SaveAimCustomPresetsUnlocked(const std::string& path)
        {
            ValidateAimCustomPresetsUnlocked();
            constexpr const char* section = kAimMethodSection;
            WriteIntValue(path, section, "methodPresetCount", static_cast<int>(aimMethodPresets.size()));
            for (size_t index = 0; index < aimMethodPresets.size(); ++index) {
                char presetSection[64] = {};
                std::snprintf(presetSection, sizeof(presetSection), "AimMethodPreset.%zu", index);
                WriteAimMethodPresetSection(path, presetSection, aimMethodPresets[index], static_cast<int>(index));
            }

            WriteIntValue(path,section,"nextBehaviorPresetId",nextAimBehaviorPresetId);
            WriteIntValue(path, section, "behaviorPresetCount", static_cast<int>(aimBehaviorPresets.size()));
            for (size_t index = 0; index < aimBehaviorPresets.size(); ++index) {
                char presetSection[64] = {};
                std::snprintf(presetSection, sizeof(presetSection), "AimBehaviorPreset.%zu", index);
                WriteAimBehaviorPresetSection(path, presetSection, aimBehaviorPresets[index], static_cast<int>(index));
            }

            WriteIntValue(path, section, "dynamicFovPresetCount", static_cast<int>(dynamicFovPresets.size()));
            for (size_t index = 0; index < dynamicFovPresets.size(); ++index) {
                char presetSection[64] = {};
                std::snprintf(presetSection, sizeof(presetSection), "DynamicFovPreset.%zu", index);
                WriteDynamicFovPresetSection(path, presetSection, dynamicFovPresets[index], static_cast<int>(index));
            }
        }

        void SaveAimMethodSettingsUnlocked(const std::string& path)
        {
            constexpr const char* section = kAimMethodSection;
            constexpr std::array<const char*, kAimBehaviorCount> methodKeys = {
                "trackingMethod",
                "flickMethod",
                "flick2ndMethod",
                "reacquireMethod",
                "magneticTriggerMethod"
            };
            constexpr std::array<const char*, kAimBehaviorCount> speedKeys = {
                "trackingBaseSpeed",
                "flickBaseSpeed",
                "flick2ndBaseSpeed",
                "reacquireBaseSpeed",
                "magneticTriggerBaseSpeed"
            };
            constexpr std::array<const char*, kAimBehaviorCount> startLimiterEnabledKeys = {
                "trackingStartLimiterEnabled",
                "flickStartLimiterEnabled",
                "flick2ndStartLimiterEnabled",
                "reacquireStartLimiterEnabled",
                "magneticTriggerStartLimiterEnabled"
            };
            constexpr std::array<const char*, kAimBehaviorCount> startLimiterInitialCapKeys = {
                "trackingStartLimiterInitialCapDegPerSec",
                "flickStartLimiterInitialCapDegPerSec",
                "flick2ndStartLimiterInitialCapDegPerSec",
                "reacquireStartLimiterInitialCapDegPerSec",
                "magneticTriggerStartLimiterInitialCapDegPerSec"
            };
            constexpr std::array<const char*, kAimBehaviorCount> startLimiterCapRiseKeys = {
                "trackingStartLimiterCapRiseDegPerSec2",
                "flickStartLimiterCapRiseDegPerSec2",
                "flick2ndStartLimiterCapRiseDegPerSec2",
                "reacquireStartLimiterCapRiseDegPerSec2",
                "magneticTriggerStartLimiterCapRiseDegPerSec2"
            };
            constexpr std::array<const char*, kAimBehaviorCount> startLimiterRestartKeys = {
                "trackingStartLimiterRestartOnTargetChange",
                "flickStartLimiterRestartOnTargetChange",
                "flick2ndStartLimiterRestartOnTargetChange",
                "reacquireStartLimiterRestartOnTargetChange",
                "magneticTriggerStartLimiterRestartOnTargetChange"
            };
            constexpr std::array<const char*, kAimBehaviorCount> methodPresetKeys = {
                "trackingMethodPresetId",
                "flickMethodPresetId",
                "flick2ndMethodPresetId",
                "reacquireMethodPresetId",
                "magneticTriggerMethodPresetId"
            };
            constexpr std::array<const char*, kAimBehaviorCount> splitEnabledKeys = {
                "trackingMoveSplitEnabled",
                "flickMoveSplitEnabled",
                "flick2ndMoveSplitEnabled",
                "reacquireMoveSplitEnabled",
                "magneticTriggerMoveSplitEnabled"
            };
            constexpr std::array<const char*, kAimBehaviorCount> splitMaxPixelsKeys = {
                "trackingMoveSplitMaxPixels",
                "flickMoveSplitMaxPixels",
                "flick2ndMoveSplitMaxPixels",
                "reacquireMoveSplitMaxPixels",
                "magneticTriggerMoveSplitMaxPixels"
            };
            constexpr std::array<const char*, kAimBehaviorCount> splitDelayUsKeys = {
                "trackingMoveSplitDelayUs",
                "flickMoveSplitDelayUs",
                "flick2ndMoveSplitDelayUs",
                "reacquireMoveSplitDelayUs",
                "magneticTriggerMoveSplitDelayUs"
            };
            constexpr std::array angularSpeedKeys = {
                "linearAngularSpeedScale",
                "pidAngularSpeedScale",
                "bezierAngularSpeedScale",
                "piecewiseAngularSpeedScale",
                "accelLimitedAngularSpeedScale",
                "constantAngularSpeedScale",
                "hybridPidAngularSpeedScale",
                "shuwuAngularSpeedScale",
                "errorResponseCurveAngularSpeedScale",
                "koiProportionalAngularSpeedScale"
            };
            static_assert(angularSpeedKeys.size() == kAimMethodCount);

            WriteIntValue(path, section, "aimMethod", aimMethod);
            WriteFixedFloatValue(path, section, "aimPidP", aimPidP);
            WriteFixedFloatValue(path, section, "aimPidI", aimPidI);
            WriteFixedFloatValue(path, section, "aimPidD", aimPidD);
            WriteFixedFloatValue(path, section, "aimPidMaxIntegral", aimPidMaxIntegral);
            WriteFixedFloatValue(path, section, "aimPidDeadzone", aimPidDeadzone);
            WriteIntValue(path, section, "aimBezierControlPoints", aimBezierControlPoints);
            WriteFixedFloatValue(path, section, "aimBezierCurvature", aimBezierCurvature);
            WriteFixedFloatValue(path, section, "aimBezierSpeed", aimBezierSpeed);
            WriteFixedFloatValue(path, section, "aimPiecewiseNearDegrees", AimPiecewiseNearDegrees());
            WriteFixedFloatValue(path, section, "aimPiecewiseMidDegrees", AimPiecewiseMidDegrees());
            WriteFixedFloatValue(path, section, "aimPiecewiseFarDegrees", AimPiecewiseFarDegrees());
            WriteFixedFloatValue(path, section, "aimPiecewiseNearScale", AimPiecewiseNearScale());
            WriteFixedFloatValue(path, section, "aimPiecewiseMidScale", AimPiecewiseMidScale());
            WriteFixedFloatValue(path, section, "aimPiecewiseFarScale", AimPiecewiseFarScale());
            WriteFixedFloatValue(path, section, "aimAccelLimitedAcceleration", AimMethodAcceleration(4));
            WriteFixedFloatValue(path, section, "aimConstantAngularSpeedDeg", AimConstantAngularSpeedDeg());
            WriteFixedFloatValue(path, section, "flickRepeatWindowMs", OW::FlickRepeat::WindowMs(flickRepeatWindowMs));
            WriteFixedFloatValue(path, section, "flickRepeatMaxSpeedDegPerSec", OW::FlickRepeat::MaxSpeedDegPerSec(flickRepeatMaxSpeedDegPerSec));
            WriteFixedFloatValue(path, section, "aimHybridConstantSpeedDeg", aimHybridConstantSpeedDeg);
            WriteFixedFloatValue(path, section, "aimHybridMaxSpeedDeg", aimHybridMaxSpeedDeg);
            WriteFixedFloatValue(path, section, "aimHybridAccelerationDeg", aimHybridAccelerationDeg);
            WriteFixedFloatValue(path, section, "aimHybridDecelerationDeg", aimHybridDecelerationDeg);
            WriteFixedFloatValue(path, section, "aimHybridNearRadiusDeg", aimHybridNearRadiusDeg);
            WriteFixedFloatValue(path, section, "aimHybridTargetMotionGain", aimHybridTargetMotionGain);
            WriteFixedFloatValue(path, section, "aimHybridSuddenMotionBoost", aimHybridSuddenMotionBoost);
            WriteFixedFloatValue(path, section, "aimHybridDeadzoneDeg", aimHybridDeadzoneDeg);
            WriteIntValue(path, section, "aimBehaviorPresetId", ClampAimBehaviorPresetId(aimBehaviorPresetId));

            for (size_t index = 0; index < aimBehaviorMethod.size(); ++index) {
                WriteIntValue(path, section, methodKeys[index], ClampAimMethodIndex(aimBehaviorMethod[index]));
                WriteIntValue(path, section, methodPresetKeys[index], ClampAimMethodPresetId(aimBehaviorMethodPreset[index]));
                const float baseSpeed = std::isfinite(aimBehaviorBaseSpeed[index])
                    ? std::clamp(aimBehaviorBaseSpeed[index], 0.0f, 100.0f)
                    : 100.0f;
                WriteFixedFloatValue(path, section, speedKeys[index], baseSpeed);
                const AimStartLimiterProfile startLimiter =
                    ValidateAimStartLimiterProfile(aimBehaviorStartLimiterProfiles[index]);
                WriteBoolValue(path, section, startLimiterEnabledKeys[index], startLimiter.enabled);
                WriteFixedFloatValue(path, section, startLimiterInitialCapKeys[index], startLimiter.initialCapDegPerSec);
                WriteFixedFloatValue(path, section, startLimiterCapRiseKeys[index], startLimiter.capRiseDegPerSec2);
                WriteBoolValue(path, section, startLimiterRestartKeys[index], startLimiter.restartOnTargetChange);
                WriteBoolValue(path, section, splitEnabledKeys[index], aimBehaviorMoveSplitEnabled[index]);
                WriteIntValue(path, section, splitMaxPixelsKeys[index], ClampMoveSplitMaxPixels(aimBehaviorMoveSplitMaxPixels[index]));
                WriteIntValue(path, section, splitDelayUsKeys[index], ClampMoveSplitDelayUs(aimBehaviorMoveSplitDelayUs[index]));
            }
            for (size_t index = 0; index < aimMethodAngularSpeedScale.size(); ++index)
                WriteFixedFloatValue(path, section, angularSpeedKeys[index],
                    AimMethodAngularSpeedScale(static_cast<int>(index)) * 100.0f);
            SaveAimCustomPresetsUnlocked(path);
        }

        void LoadGlobalSettingsUnlocked(const IniFile& ini)
        {
            constexpr const char* section = "Global";

            draw_hp_pack = ReadBool(ini, section, "draw_hp_pack", draw_hp_pack);
            crosscircle = ReadBool(ini, section, "crosscircle", crosscircle);
            eyeray = ReadBool(ini, section, "eyeray", eyeray);
            draw_info = ReadBool(ini, section, "draw_info", draw_info);
            drawbattletag = ReadBool(ini, section, "drawbattletag", drawbattletag);
            drawhealth = ReadBool(ini, section, "drawhealth", drawhealth);
            healthbar = ReadBool(ini, section, "healthbar", healthbar);
            healthbar2 = ReadBool(ini, section, "healthbar2", healthbar2);
            dist = ReadBool(ini, section, "dist", dist);
            visualMaxDist = ReadFixedFloat(ini, section, "visualMaxDist", visualMaxDist);
            name = ReadBool(ini, section, "name", name);
            ult = ReadBool(ini, section, "ult", ult);
            gameOutlines = ReadBool(ini, section, "gameOutlines", false);
            gameOutlineVisibleOnly = ReadBool(ini, section, "gameOutlineVisibleOnly", false);
            gameOutlineRainbow = ReadBool(ini, section, "gameOutlineRainbow", false);
            gameOutlineTargetColor = ReadBool(ini, section, "gameOutlineTargetColor", true);
            draw_skel = ReadBool(ini, section, "draw_skel", draw_skel);
            draw_avatar = ReadBool(ini, section, "draw_avatar", draw_avatar);
            draw_hitbox = ReadBool(ini, section, "draw_hitbox", draw_hitbox);
            skillinfo = ReadBool(ini, section, "skillinfo", skillinfo);
            ultimateRosterFilter = ReadInt(ini, section, "ultimateRosterFilter", ultimateRosterFilter);
            showOverlayInfo = ReadBool(ini, section, "showOverlayInfo", showOverlayInfo);
            showSlotStatus = ReadBool(ini, section, "showSlotStatus", showSlotStatus);
            heroStatusStyle = ReadInt(ini, section, "heroStatusStyle", heroStatusStyle);
            radarPosX = ReadFixedFloat(ini, section, "radarPosX", radarPosX);
            radarPosY = ReadFixedFloat(ini, section, "radarPosY", radarPosY);
            radarScale = ReadFixedFloat(ini, section, "radarScale", radarScale);
            slotPosX = ReadFixedFloat(ini, section, "slotPosX", slotPosX);
            slotPosY = ReadFixedFloat(ini, section, "slotPosY", slotPosY);
            heroStatusPosX = ReadFixedFloat(ini, section, "heroStatusPosX", heroStatusPosX);
            heroStatusPosY = ReadFixedFloat(ini, section, "heroStatusPosY", heroStatusPosY);
            heroStatusScale = ReadFixedFloat(ini, section, "heroStatusScale", heroStatusScale);

            radar = ReadBool(ini, section, "radar", radar);
            radarline = ReadBool(ini, section, "radarline", radarline);
            drawline = ReadBool(ini, section, "drawline", drawline);
            draw_fov = ReadBool(ini, section, "draw_fov", draw_fov);
            drawTrackingDeadzones = ReadBool(ini, section, "drawTrackingDeadzones", drawTrackingDeadzones);
            boxPerfMode = ReadBool(ini, section, "boxPerfMode", boxPerfMode);
            boxPerfFastRect = ReadBool(ini, section, "boxPerfFastRect", boxPerfFastRect);
            MenuToggleKey = ReadInt(ini, section, "MenuToggleKey", MenuToggleKey);
            CacheRefreshKey = ReadInt(ini, section, "CacheRefreshKey", CacheRefreshKey);
            ReconnectKey = ReadInt(ini, section, "ReconnectKey", ReconnectKey);
            remoteCursorMode = ReadInt(ini, section, "remoteCursorMode", remoteCursorMode);
            remoteCursorKey = ReadInt(ini, section, "remoteCursorKey", remoteCursorKey);
            remoteCursorDelta = std::strtoll(ReadString(ini, section, "remoteCursorDelta", "0").c_str(), nullptr, 10);
            remoteCursorHostWidth = ReadInt(ini, section, "remoteCursorHostWidth", remoteCursorHostWidth);
            remoteCursorHostHeight = ReadInt(ini, section, "remoteCursorHostHeight", remoteCursorHostHeight);
            uiLanguage = ReadInt(ini, section, "uiLanguage", uiLanguage);
            overlayFrameLimit = ReadInt(ini, section, "overlayFrameLimit", overlayFrameLimit);
            entityHotRateHz.store(
                NormalizeEntityHotRateHz(
                    ReadInt(ini, section, "entityHotRateHz", entityHotRateHz.load(std::memory_order_acquire))),
                std::memory_order_release);
            overlayTransparentBackground = ReadBool(ini, section, "overlayTransparentBackground", overlayTransparentBackground);
            LoadColor(ini, section, "overlaySolidBackgroundColor", overlaySolidBackgroundColor);
            overlaySolidBackgroundColor.w = 1.0f;
            manualScreenWidth = ReadInt(ini, section, "manualScreenWidth", manualScreenWidth);
            manualScreenHeight = ReadInt(ini, section, "manualScreenHeight", manualScreenHeight);

            LoadColor(ini, section, "EnemyCol", EnemyCol);
            LoadColor(ini, section, "fovcol", fovcol);
            LoadColor(ini, section, "invisenargb", invisnenargb);
            LoadColor(ini, section, "enargb", enargb);
            LoadColor(ini, section, "targetargb", targetargb);
            outlineTargetColor = targetargb;
            LoadColor(ini, section, "outlineTargetColor", outlineTargetColor);
            LoadColor(ini, section, "allyargb", allyargb);
            LoadFovRingStyles(ini);
        }

        void LoadOutputSettingsUnlocked(const IniFile& ini)
        {
            constexpr const char* section = "KMBox";

            V2::Output::DeviceSettings::LoadConnections(
                [&](const char* key, auto& value) {
                    CopyString(value, ReadString(ini, section, key, value));
                },
                [&](const char* key, int fallback) { return ReadInt(ini, section, key, fallback); },
                [&](const char* key, bool fallback) { return ReadBool(ini, section, key, fallback); });
            outputCountsPerRadian = ReadFixedFloat(
                ini,
                section,
                KeyExists(ini, section, "kmboxCountsPerRadian") ? "kmboxCountsPerRadian" : "kmboxAimSensitivity",
                outputCountsPerRadian);
            gameMouseSensitivity = ReadFixedFloat(ini, section, "gameMouseSensitivity", gameMouseSensitivity);
            autoReadGameMouseSensitivity = ReadBool(
                ini,
                section,
                "autoReadGameMouseSensitivity",
                autoReadGameMouseSensitivity);
            detectedGameMouseSensitivity = 0.0f;
            gameMouseSensitivityAutoDetected = false;
            referenceGameSensitivity = ReadFixedFloat(
                ini,
                section,
                KeyExists(ini, section, "referenceGameSensitivity") ? "referenceGameSensitivity" : "sensReference",
                referenceGameSensitivity);
            autoScaleByGameSensitivity = ReadBool(
                ini,
                section,
                KeyExists(ini, section, "autoScaleByGameSensitivity") ? "autoScaleByGameSensitivity" : "autoSyncSensitivity",
                autoScaleByGameSensitivity);
            calibratedCountsPerRadian = ReadFixedFloat(
                ini,
                section,
                KeyExists(ini, section, "calibratedCountsPerRadian") ? "calibratedCountsPerRadian" : "calibratedPixelsPerRadian",
                calibratedCountsPerRadian);
            calibratedPitchCountsPerRadian = ReadFixedFloat(
                ini,
                section,
                KeyExists(ini, section, "calibratedPitchCountsPerRadian") ? "calibratedPitchCountsPerRadian" : "calibratedPixelsPerRadianPitch",
                calibratedPitchCountsPerRadian);
            hostMouseDpi = ReadFixedFloat(ini, section, "hostMouseDpi", hostMouseDpi);
            detectedHostMouseDpi = 0.0f;
            hostMouseDpiAutoDetected = false;
            outputInputDelayMs = ReadInt(ini, section, "kmboxInputDelayMs", outputInputDelayMs);
            outputDebugLog = ReadBool(ini, section, "kmboxDebugLog", outputDebugLog);
            outputSuppressOutputWhileMenuOpen = ReadBool(
                ini,
                section,
                "kmboxSuppressOutputWhileMenuOpen",
                outputSuppressOutputWhileMenuOpen);

            namespace Profiles = V2::Output::ProfileConfig;
            outputDeviceType = Profiles::NormalizeDeviceId(outputDeviceType);
            auto& profiles = V2::Output::DeviceSettings::Profiles();
            Profiles::MigrateLegacy(profiles, outputDeviceType, CaptureOutputDeviceProjection());
            if (KeyExists(ini, section, "OutputProfiles") &&
                !Profiles::Decode(ReadString(ini, section, "OutputProfiles", ""), profiles)) {
                LogConfig(Diagnostics::LogLevel::Warn,
                    "Invalid OutputProfiles; retained the selected device's legacy parameters.");
            }
            profiles.projectedDeviceId = outputDeviceType;
            auto& selected = Profiles::ForId(profiles, outputDeviceType);
            selected.preferredDeviceId = outputDeviceType;
            ApplyOutputDeviceProjection(selected);
        }

        void SaveOutputSettingsUnlocked(const std::string& path)
        {
            SynchronizeOutputDeviceProfileUnlocked();
            V2::Output::DeviceSettings::SaveConnections(
                [&](const char* key, const char* value) { WriteStringValue(path, "KMBox", key, value); },
                [&](const char* key, int value) { WriteIntValue(path, "KMBox", key, value); },
                [&](const char* key, bool value) { WriteBoolValue(path, "KMBox", key, value); });
            WriteFixedFloatValue(path, "KMBox", "kmboxCountsPerRadian", outputCountsPerRadian);
            WriteFixedFloatValue(path, "KMBox", "kmboxAimSensitivity", outputCountsPerRadian);
            WriteFixedFloatValue(path, "KMBox", "gameMouseSensitivity", gameMouseSensitivity);
            WriteBoolValue(path, "KMBox", "autoReadGameMouseSensitivity", autoReadGameMouseSensitivity);
            WriteFixedFloatValue(path, "KMBox", "referenceGameSensitivity", referenceGameSensitivity);
            WriteFixedFloatValue(path, "KMBox", "sensReference", referenceGameSensitivity);
            WriteBoolValue(path, "KMBox", "autoScaleByGameSensitivity", autoScaleByGameSensitivity);
            WriteBoolValue(path, "KMBox", "autoSyncSensitivity", autoScaleByGameSensitivity);
            WriteFixedFloatValue(path, "KMBox", "calibratedCountsPerRadian", calibratedCountsPerRadian);
            WriteFixedFloatValue(path, "KMBox", "calibratedPitchCountsPerRadian", calibratedPitchCountsPerRadian);
            WriteFixedFloatValue(path, "KMBox", "hostMouseDpi", hostMouseDpi);
            WriteIntValue(path, "KMBox", "kmboxInputDelayMs", outputInputDelayMs);
            WriteBoolValue(path, "KMBox", "kmboxDebugLog", outputDebugLog);
            WriteBoolValue(
                path,
                "KMBox",
                "kmboxSuppressOutputWhileMenuOpen",
                outputSuppressOutputWhileMenuOpen);
            WriteStringValue(path, "KMBox", "OutputProfiles",
                V2::Output::ProfileConfig::Encode(V2::Output::DeviceSettings::Profiles()).c_str());
        }

        template <typename T>
        void ClampSetting(const char* name, T& value, T minValue, T maxValue, T fallback)
        {
            if (value < minValue || value > maxValue) {
                const T oldValue = value;
                value = std::clamp(value, minValue, maxValue);
                LogConfig(Diagnostics::LogLevel::Warn,
                    "%s out of range (%s); clamped to %s.",
                    name, ToText(oldValue).c_str(), ToText(value).c_str());
                if (IsAimDiagnosticSetting(name)) {
                    Diagnostics::Aim("config.clamp name=%s old=%s new=%s min=%s max=%s",
                        name,
                        ToText(oldValue).c_str(),
                        ToText(value).c_str(),
                        ToText(minValue).c_str(),
                        ToText(maxValue).c_str());
                }
            }
            (void)fallback;
        }

        void NormalizeBoneSetting(const char* name, int& value)
        {
            const int normalized = NormalizeAimBone(value);
            if (normalized != value) {
                LogConfig(Diagnostics::LogLevel::Warn,
                    "%s invalid aim-bone choice (%d); using %d (%s).",
                    name, value, normalized, AimBoneName(normalized));
            }
            value = normalized;
        }

        void ClampFloatSetting(const char* name, float& value, float minValue, float maxValue, float fallback)
        {
            if (!std::isfinite(value)) {
                LogConfig(Diagnostics::LogLevel::Warn,
                    "%s is not finite; using default %s.",
                    name, ToText(fallback).c_str());
                if (IsAimDiagnosticSetting(name)) {
                    Diagnostics::Aim("config.clamp name=%s old=non_finite new=%s reason=non_finite",
                        name, ToText(fallback).c_str());
                }
                value = fallback;
            }
            if (value < minValue || value > maxValue) {
                const float oldValue = value;
                value = std::clamp(value, minValue, maxValue);
                LogConfig(Diagnostics::LogLevel::Warn,
                    "%s out of range (%s); clamped to %s.",
                    name, ToText(oldValue).c_str(), ToText(value).c_str());
                if (IsAimDiagnosticSetting(name)) {
                    Diagnostics::Aim("config.clamp name=%s old=%s new=%s min=%.4f max=%.4f",
                        name,
                        ToText(oldValue).c_str(),
                        ToText(value).c_str(),
                        minValue,
                        maxValue);
                }
            }
        }

        void ClampColorChannel(const char* name, float& value)
        {
            ClampFloatSetting(name, value, 0.0f, 1.0f, 1.0f);
        }

        void ClampColor(const char* name, ImVec4& color)
        {
            ClampColorChannel((std::string(name) + ".x").c_str(), color.x);
            ClampColorChannel((std::string(name) + ".y").c_str(), color.y);
            ClampColorChannel((std::string(name) + ".z").c_str(), color.z);
            ClampColorChannel((std::string(name) + ".w").c_str(), color.w);
        }

        void ValidateUnlocked()
        {
            config_version = kCurrentConfigVersion;

            ClampSetting("aim_key", aim_key, 0, MaxAimActivationKeyIndex(), 1);
            ClampSetting("MenuToggleKey", MenuToggleKey, 1, 255, VK_HOME);
            ClampSetting("CacheRefreshKey", CacheRefreshKey, 0, 255, VK_F8);
            if (CacheRefreshKey == MenuToggleKey)
                CacheRefreshKey = 0;
            ClampSetting("ReconnectKey", ReconnectKey, 0, 255, 0);
            if (ReconnectKey == MenuToggleKey || (CacheRefreshKey != 0 && ReconnectKey == CacheRefreshKey))
                ReconnectKey = 0;
            ClampSetting("remoteCursorMode", remoteCursorMode, 0, 2, 0);
            ClampSetting("remoteCursorKey", remoteCursorKey, 0, 255, VK_F2);
            if (remoteCursorKey == MenuToggleKey)
                remoteCursorKey = 0;
            ClampSetting("remoteCursorHostWidth", remoteCursorHostWidth, 0, 7680, 0);
            ClampSetting("remoteCursorHostHeight", remoteCursorHostHeight, 0, 4320, 0);
            overlaySolidBackgroundColor.x = std::clamp(std::isfinite(overlaySolidBackgroundColor.x) ? overlaySolidBackgroundColor.x : 1.0f / 255.0f, 0.0f, 1.0f);
            overlaySolidBackgroundColor.y = std::clamp(std::isfinite(overlaySolidBackgroundColor.y) ? overlaySolidBackgroundColor.y : 1.0f / 255.0f, 0.0f, 1.0f);
            overlaySolidBackgroundColor.z = std::clamp(std::isfinite(overlaySolidBackgroundColor.z) ? overlaySolidBackgroundColor.z : 1.0f / 255.0f, 0.0f, 1.0f);
            overlaySolidBackgroundColor.w = 1.0f;
            ClampSetting("aimDryRunLogIntervalMs", aimDryRunLogIntervalMs, 50, 1000, 100);
            ClampSetting("ultimateRosterFilter", ultimateRosterFilter, 0, 2, 1);
            ClampSetting("heroStatusStyle", heroStatusStyle, 0, 1, 1);
            ClampFloatSetting("radarPosX", radarPosX, 0.0f, 1.0f, 1.0f);
            ClampFloatSetting("radarPosY", radarPosY, 0.0f, 1.0f, 1.0f);
            ClampFloatSetting("radarScale", radarScale, 0.35f, 2.5f, 1.3f);
            ClampFloatSetting("slotPosX", slotPosX, 0.0f, 1.0f, 0.0f);
            ClampFloatSetting("slotPosY", slotPosY, 0.0f, 1.0f, 0.5f);
            ClampFloatSetting("heroStatusPosX", heroStatusPosX, 0.0f, 1.0f, 0.12f);
            ClampFloatSetting("heroStatusPosY", heroStatusPosY, 0.0f, 1.0f, 0.0f);
            ClampFloatSetting("heroStatusScale", heroStatusScale, 0.35f, 2.5f, 0.7f);

            ClampFloatSetting("Fov", Fov, kMinFovDeg, kMaxFovDeg, kDefaultFovDeg);
            ClampFloatSetting("Fov2", Fov2, kMinFovDeg, kMaxFovDeg, kDefaultFovDeg);
            ClampFloatSetting("Smooth", Smooth, 0.0f, 100.0f, 20.0f);
            ClampFloatSetting("hitbox", hitbox, kMinHitboxScalePercent, kMaxHitboxScalePercent, kDefaultHitboxScalePercent);
            ClampFloatSetting("Tracking_smooth", Tracking_smooth, 0.0f, 20.0f, 0.1f);
            ClampFloatSetting("Flick_smooth", Flick_smooth, 0.0f, 20.0f, 0.1f);
            ClampFloatSetting("comarea", comarea, 0.0f, 20.0f, 0.01f);
            ClampFloatSetting("comspeed", comspeed, 0.0f, 20.0f, 0.5f);
            ClampFloatSetting("aimbotMaxHead", aimbotMaxHead, 0.0f, 100.0f, 100.0f);
            ClampFloatSetting("aimPidP", aimPidP, 0.0f, 2.0f, 0.5f);
            ClampFloatSetting("aimPidI", aimPidI, 0.0f, 0.5f, 0.01f);
            ClampFloatSetting("aimPidD", aimPidD, 0.0f, 1.0f, 0.1f);
            ClampFloatSetting("aimPidMaxIntegral", aimPidMaxIntegral, 1.0f, 50.0f, 10.0f);
            ClampFloatSetting("aimPidDeadzone", aimPidDeadzone, 0.0f, 10.0f, 1.0f);
            ClampFloatSetting("aimBezierCurvature", aimBezierCurvature, 0.0f, 1.0f, 0.5f);
            ClampFloatSetting("aimBezierSpeed", aimBezierSpeed, 1.0f, 200.0f, 50.0f);
            ClampFloatSetting("aimPiecewiseNearDegrees", aimPiecewiseNearDegrees, 0.0f, 30.0f, 2.0f);
            ClampFloatSetting("aimPiecewiseMidDegrees", aimPiecewiseMidDegrees, aimPiecewiseNearDegrees, 45.0f, 6.0f);
            ClampFloatSetting("aimPiecewiseFarDegrees", aimPiecewiseFarDegrees, aimPiecewiseMidDegrees, 60.0f, 12.0f);
            ClampFloatSetting("aimPiecewiseNearScale", aimPiecewiseNearScale, 0.0f, 1.0f, 0.20f);
            ClampFloatSetting("aimPiecewiseMidScale", aimPiecewiseMidScale, 0.0f, 1.0f, 0.45f);
            ClampFloatSetting("aimPiecewiseFarScale", aimPiecewiseFarScale, 0.0f, 1.0f, 0.75f);
            ClampFloatSetting("aimAccelLimitedAcceleration", aimAccelLimitedAcceleration, 0.0f, 20.0f, 0.1f);
            ClampFloatSetting("aimConstantAngularSpeedDeg", aimConstantAngularSpeedDeg, 0.0f, kAimConstantAngularSpeedMaxDeg, 30.0f);
            ClampFloatSetting("aimbotStickiness", aimbotStickiness, 0.0f, 100.0f, 100.0f);
            ClampFloatSetting("aimbotPitchScale", aimbotPitchScale, 0.1f, 3.0f, 1.0f);
            ClampFloatSetting("aimbotMaxAim", aimbotMaxAim, 0.0f, 100.0f, 100.0f);
            ClampFloatSetting("aimbotMinCharge", aimbotMinCharge, 0.0f, 100.0f, 5.0f);
            ClampFloatSetting("aimbotMaxCharge", aimbotMaxCharge, 0.0f, 100.0f, 100.0f);
            ClampFloatSetting("aimbotLockTime", aimbotLockTime, 0.0f, 5000.0f, 20.0f);
            ClampFloatSetting("aimbotMaxDist", aimbotMaxDist, 0.0f, 500.0f, 100.0f);
            ClampFloatSetting("aimbotMinDist", aimbotMinDist, 0.0f, 500.0f, 0.0f);
            aimbotTrackingDeadzone = ClampTrackingDeadzonePixels(aimbotTrackingDeadzone);
            aimbotFlickShotClampMs = ClampFlickShotClampMs(aimbotFlickShotClampMs);
            aimbotFlickPostFireDelayMs = ClampFlickPostFireDelayMs(aimbotFlickPostFireDelayMs);
            aimbotMagneticShotIntervalMs = ClampMagneticShotIntervalMs(aimbotMagneticShotIntervalMs);
            aimbotMagneticPostFirePauseMs = ClampMagneticTimingMs(aimbotMagneticPostFirePauseMs, 35.0f);
            aimbotMagneticRecoveryMs = ClampMagneticTimingMs(aimbotMagneticRecoveryMs, 90.0f);
            aimbotMagneticPostFireYawScale = ClampMagneticAxisScale(aimbotMagneticPostFireYawScale, 0.35f);
            aimbotMagneticPostFirePitchScale = ClampMagneticAxisScale(aimbotMagneticPostFirePitchScale, 0.0f);
            aimbotMagneticPreFireBoostWindowMs = ClampMagneticTimingMs(aimbotMagneticPreFireBoostWindowMs, 45.0f);
            aimbotMagneticPreFireBoostScale = ClampMagneticBoostScale(aimbotMagneticPreFireBoostScale);
            aimbotFlickTrajectoryWaitMs = ClampTrajectoryWaitMs(aimbotFlickTrajectoryWaitMs);
            aimbotFlickTrajectoryApexWindowMs = ClampTrajectoryApexWindowMs(aimbotFlickTrajectoryApexWindowMs);
            ClampFloatSetting("aimbotFlick2ndBoxPadding", aimbotFlick2ndBoxPadding, 0.0f, 80.0f, 8.0f);
            ClampFloatSetting("aimbotFlick2ndInnerRadius", aimbotFlick2ndInnerRadius, 0.0f, 250.0f, 34.0f);
            ClampFloatSetting("aimbotFlick2ndInnerSmoothScale", aimbotFlick2ndInnerSmoothScale, 0.1f, 1.0f, 0.55f);
            aimbotFlick2ndInnerMethod = ClampAimMethodOverride(aimbotFlick2ndInnerMethod);
            ClampFloatSetting("aimOvershootGain", aimOvershootGain, 0.0f, 1.0f, 0.25f);
            ClampFloatSetting("aimOvershootResetPixels", aimOvershootResetPixels, 1.0f, 250.0f, 56.0f);
            ClampFloatSetting("visualMaxDist", visualMaxDist, 0.0f, 1000.0f, 100.0f);
            ClampFloatSetting("lasthealth", lasthealth, 0.0f, 1000.0f, 0.0f);
            ClampFloatSetting("health", health, 0.0f, 1000.0f, 0.0f);

            ClampSetting("triggerbotMode", triggerbotMode, 0, 2, 0);
            ClampSetting("triggerbotKey", triggerbotKey, 0, MaxActivationKeyIndex(), 1);
            if (triggerbotMode == 2) {
                triggerbotKey = OW::Labels::kAimActivationKeyNoneIndex;
                triggerbotToggleActive = false;
            }
            ClampFloatSetting("triggerbotShotInterval", triggerbotShotInterval, 0.0f, 100.0f, 0.0f);
            ClampFloatSetting("triggerbotMinCharge", triggerbotMinCharge, 0.0f, 150.0f, 30.0f);
            ClampFloatSetting("triggerbotMaxCharge", triggerbotMaxCharge, triggerbotMinCharge, 150.0f, 100.0f);
            triggerbotBoneMask = NormalizeTriggerBoneMask(triggerbotBoneMask);
            aimbotBoneMask = NormalizeSkeletonBoneMask(aimbotBoneMask);

            NormalizeBoneSetting("Bone", Bone);
            ClampSetting("hiboxdelaytime", hiboxdelaytime, 0, 10000, 200);
            ClampSetting("lasttime", lasttime, 0, (std::numeric_limits<int>::max)(), 0);
            ClampSetting("slasttime", slasttime, 0, (std::numeric_limits<int>::max)(), 0);
            ClampSetting("Qstarttime", Qstarttime, 0, (std::numeric_limits<int>::max)(), 0);
            ClampSetting("Qtime", Qtime, 0, (std::numeric_limits<int>::max)(), 0);
            ClampSetting("lastenemy", lastenemy, -1, 100000, -1);
            ClampSetting("timebeforedelay", timebeforedelay, 0, (std::numeric_limits<int>::max)(), 0);
            ClampSetting("Targetenemyi", Targetenemyi, -1, 100000, -1);
            ClampSetting("Targetenemyifov", Targetenemyifov, -1, 100000, -1);
            ClampSetting("lastheroid", lastheroid, -2, (std::numeric_limits<int>::max)(), -2);
            ClampSetting("aimMethod", aimMethod, 0, kAimMethodCount - 1, 0);
            for (size_t index = 0; index < aimBehaviorMethod.size(); ++index) {
                aimBehaviorMethod[index] = ClampAimMethodIndex(aimBehaviorMethod[index]);
                aimBehaviorMethodPreset[index] = ClampAimMethodPresetId(aimBehaviorMethodPreset[index]);
                if (!std::isfinite(aimBehaviorBaseSpeed[index]))
                    aimBehaviorBaseSpeed[index] = 100.0f;
                aimBehaviorBaseSpeed[index] = std::clamp(aimBehaviorBaseSpeed[index], 0.0f, 100.0f);
                aimBehaviorStartLimiterProfiles[index] =
                    ValidateAimStartLimiterProfile(aimBehaviorStartLimiterProfiles[index]);
                aimBehaviorMoveSplitMaxPixels[index] = ClampMoveSplitMaxPixels(aimBehaviorMoveSplitMaxPixels[index]);
                aimBehaviorMoveSplitDelayUs[index] = ClampMoveSplitDelayUs(aimBehaviorMoveSplitDelayUs[index]);
            }
            for (float& speedScale : aimMethodAngularSpeedScale) {
                if (!std::isfinite(speedScale))
                    speedScale = 100.0f;
                speedScale = std::clamp(speedScale, 0.0f, 200.0f);
            }
            ValidateAimCustomPresetsUnlocked();
            ClampSetting("aimbotPredictionMode", aimbotPredictionMode, 0, 2, 0);
            // Force On/Force Off belonged to the pre-V2 override model. Keep
            // accepting the persisted field, then publish one normalized
            // runtime value for all consumers.
            aimbotPredictionMode = 0;
            Prediction = true;
            aimbotFovEntryPredictionMs = ClampFovEntryPredictionMs(aimbotFovEntryPredictionMs);
            aimbotFovEntryMaxOutsideDeg = ClampFovEntryMaxOutsideDeg(aimbotFovEntryMaxOutsideDeg);
            aimBehavior = ClampAimBehaviorIndex(aimBehavior);
            aimBehaviorPresetId = ClampAimBehaviorPresetId(aimBehaviorPresetId);
            if (const AimBehaviorPreset* behaviorPreset = FindAimBehaviorPreset(aimBehaviorPresetId))
                aimBehavior = ClampAimBehaviorIndex(behaviorPreset->behavior);
            ClampSetting("aimbotFirePolicy", aimbotFirePolicy, 0, 6, 0);
            DeriveLegacyFireFlagsFromPolicy(
                aimbotFirePolicy,
                aimbotKeepFiring,
                aimbotAutoshot);
            ApplyAimMode(IsTrackingBehavior(aimBehavior) ? 0 : 1);
            ClampSetting("aimBezierControlPoints", aimBezierControlPoints, 2, 6, 2);
            ClampFloatSetting("aimHybridConstantSpeedDeg", aimHybridConstantSpeedDeg, 0.0f, kAimConstantAngularSpeedMaxDeg, 45.0f);
            ClampFloatSetting("aimHybridMaxSpeedDeg", aimHybridMaxSpeedDeg, 1.0f, kAimConstantAngularSpeedMaxDeg, 720.0f);
            ClampFloatSetting("aimHybridAccelerationDeg", aimHybridAccelerationDeg, 1.0f, 100000.0f, 1800.0f);
            ClampFloatSetting("aimHybridDecelerationDeg", aimHybridDecelerationDeg, 1.0f, 100000.0f, 2600.0f);
            ClampFloatSetting("aimHybridNearRadiusDeg", aimHybridNearRadiusDeg, 0.05f, 30.0f, 3.0f);
            ClampFloatSetting("aimHybridTargetMotionGain", aimHybridTargetMotionGain, 0.0f, 2.0f, 0.35f);
            ClampFloatSetting("aimHybridSuddenMotionBoost", aimHybridSuddenMotionBoost, 1.0f, 8.0f, 2.5f);
            ClampFloatSetting("aimHybridDeadzoneDeg", aimHybridDeadzoneDeg, 0.0f, 2.0f, 0.10f);
            ClampSetting("aimbotTrace", aimbotTrace, 0, 2, 0);
            ClampSetting("aimbotUnlock", aimbotUnlock, 0, 2, 0);
            ClampSetting("aimbotAttack", aimbotAttack, 0, 7, 0);
            ClampSetting("aimbotTeam", aimbotTeam, 0, 2, 0);
            ClampSetting("aimbotPriority", aimbotPriority, 0, 3, 0);
            AimPlan::Normalize(aimPlan);
            ClampSetting("uiLanguage", uiLanguage, 0, kUiLanguageCount - 1, kUiLanguageEnglish);
            ClampSetting("overlayFrameLimit", overlayFrameLimit, 0, 2000, 0);
            entityHotRateHz.store(
                NormalizeEntityHotRateHz(entityHotRateHz.load(std::memory_order_acquire)),
                std::memory_order_release);
            ClampSetting("catBoxPort", catBoxPort, V2::Output::CatBoxConfig::kMinimumPort,
                V2::Output::CatBoxConfig::kMaximumPort, 0);
            ClampSetting("catBoxMonitorPort", catBoxMonitorPort, V2::Output::CatBoxConfig::kMinimumPort,
                V2::Output::CatBoxConfig::kMaximumPort, 0);
            ClampSetting("dhzBoxPort", dhzBoxPort, V2::Output::DhzBoxConfig::kMinimumPort,
                V2::Output::DhzBoxConfig::kMaximumPort, 8888);
            ClampSetting("dhzBoxRandomShift", dhzBoxRandomShift, V2::Output::DhzBoxConfig::kMinimumShift,
                V2::Output::DhzBoxConfig::kMaximumShift, 0);
            ClampSetting("dhzBoxMonitorPort", dhzBoxMonitorPort, V2::Output::DhzBoxConfig::kMinimumPort,
                V2::Output::DhzBoxConfig::kMaximumPort, 0);
            const int previousDeviceType = outputDeviceType;
            outputDeviceType = V2::Output::NormalizeLegacyDeviceId(outputDeviceType);
            if (previousDeviceType != outputDeviceType) {
                LogConfig(Diagnostics::LogLevel::Warn,
                    "kmboxDeviceType out of range (%d); clamped to %d.",
                    previousDeviceType, outputDeviceType);
                Diagnostics::Aim("config.clamp name=kmboxDeviceType old=%d new=%d",
                    previousDeviceType, outputDeviceType);
            }
            SynchronizeOutputDeviceProfileUnlocked();
            ClampSetting("kmboxPort", outputPort, V2::Output::KmBoxNetConfig::kMinimumCommandPort,
            V2::Output::KmBoxNetConfig::kMaximumCommandPort, kDefaultOutputPort);
            NormalizeOutputPortsUnlocked("validate");
            ClampSetting("kmboxInputDelayMs", outputInputDelayMs, 0, 20, kDefaultOutputInputDelayMs);
            ClampSetting("manualScreenWidth", manualScreenWidth, 0, 16384, 1920);
            ClampSetting("manualScreenHeight", manualScreenHeight, 0, 16384, 1080);
            {
                std::lock_guard<std::mutex> calLock(outputCalibrationMutex);
                ClampFloatSetting("kmboxCountsPerRadian", outputCountsPerRadian, 0.1f, 20000.0f, 100.0f);
                ClampFloatSetting("gameMouseSensitivity", gameMouseSensitivity, 0.01f, 100.0f, 15.0f);
                ClampFloatSetting("referenceGameSensitivity", referenceGameSensitivity, 0.01f, 100.0f, 15.0f);
                if (!autoReadGameMouseSensitivity) {
                    detectedGameMouseSensitivity = 0.0f;
                    gameMouseSensitivityAutoDetected = false;
                } else if (!std::isfinite(detectedGameMouseSensitivity) ||
                           detectedGameMouseSensitivity < 0.01f ||
                           detectedGameMouseSensitivity > 100.0f) {
                    detectedGameMouseSensitivity = 0.0f;
                    gameMouseSensitivityAutoDetected = false;
                }
                ClampFloatSetting("calibratedCountsPerRadian", calibratedCountsPerRadian, 0.0f, 20000.0f, 0.0f);
                ClampFloatSetting("calibratedPitchCountsPerRadian", calibratedPitchCountsPerRadian, 0.0f, 20000.0f, 0.0f);
            }
            ClampFloatSetting("hostMouseDpi", hostMouseDpi, 100.0f, 64000.0f, kDefaultHostMouseDpi);
            const float baseCountsPerRadian = OutputBaseCountsPerRadian();
            const float yawCountsPerRadian = OutputYawCountsPerRadian();
            const float pitchCountsPerRadian = OutputPitchCountsPerRadian();
            Diagnostics::Aim("config.validated outputEnabled=%d deviceType=%d ip=%s commandPort=%d monitorPortSetting=%d effectiveMonitorPort=%d manualOverride=%d countsPerRadian=%.6f calibratedCountsPerRadian=%.6f calibratedPitchCountsPerRadian=%.6f baseCountsPerRadian=%.6f gameMouseSensitivity=%.6f effectiveGameMouseSensitivity=%.6f referenceGameSensitivity=%.6f autoScaleByGameSensitivity=%d autoReadGameMouseSensitivity=%d autoDetected=%d hostMouseDpi=%.6f yawCountsPerRadian=%.6f pitchCountsPerRadian=%.6f inputDelayMs=%d suppressWhileMenuOpen=%d aimKey=%d trackingSmooth=%.6f flickSmooth=%.6f aimMethod=%d pidDeadzone=%.6f bezierSpeed=%.6f",
                outputEnabled ? 1 : 0,
                outputDeviceType,
                outputIp,
                outputPort,
                outputMonitorPort,
                EffectiveOutputMonitorPort(),
                outputMonitorPortManualOverride ? 1 : 0,
                outputCountsPerRadian,
                calibratedCountsPerRadian,
                calibratedPitchCountsPerRadian,
                baseCountsPerRadian,
                gameMouseSensitivity,
                EffectiveGameMouseSensitivity(),
                referenceGameSensitivity,
                autoScaleByGameSensitivity ? 1 : 0,
                autoReadGameMouseSensitivity ? 1 : 0,
                gameMouseSensitivityAutoDetected ? 1 : 0,
                hostMouseDpi,
                yawCountsPerRadian,
                pitchCountsPerRadian,
                outputInputDelayMs,
                outputSuppressOutputWhileMenuOpen ? 1 : 0,
                aim_key,
                Tracking_smooth,
                Flick_smooth,
                aimMethod,
                aimPidDeadzone,
                aimBezierSpeed);
            if (yawCountsPerRadian <= 1.0f) {
                Diagnostics::Aim("config.warning yawCountsPerRadian=%.6f is very low; small angle deltas may remain sub-count for many frames",
                    yawCountsPerRadian);
            }
            ValidateHeroPresetsUnlocked();
            ValidateHeroSkillPresetsUnlocked();

            ClampColor("enargb", enargb);
            ClampColor("invisnenargb", invisnenargb);
            ClampColor("targetargb", targetargb);
            ClampColor("outlineTargetColor", outlineTargetColor);
            ClampColor("allyargb", allyargb);
            ClampColor("EnemyCol", EnemyCol);
            ClampColor("fovcol", fovcol);
            for (int slotIndex = 0; slotIndex < kMaxHeroPresetSlots; ++slotIndex) {
                aimFovRingStyles[static_cast<size_t>(slotIndex)] = ClampFovRingStyle(
                    aimFovRingStyles[static_cast<size_t>(slotIndex)],
                    FovRingSlotKind::Aim,
                    slotIndex);
            }
            // Includes normal loads, missing/newer-profile fallback and explicit
            // validation. Match the final normalized palette, not pre-load values.
            V2::Vision::SyncOutlinePalette();
        }

        std::string ColorText(const ImVec4& value)
        {
            char buffer[128] = {};
            std::snprintf(buffer, sizeof(buffer), "%.3f,%.3f,%.3f,%.3f",
                value.x, value.y, value.z, value.w);
            return buffer;
        }

        void DumpUnlocked(Diagnostics::LogLevel level)
        {
            LogConfig(level, "Dump: config_version=%d", config_version);
            LogConfig(level, "Dump: aim modes triggerbot=%s triggerDisableWhileReloading=%s triggerIgnoreInvisible=%s triggerBoneMask=0x%03X Tracking=%s Flick=%s",
                ToText(triggerbot).c_str(),
                ToText(triggerbotDisableWhileReloading).c_str(),
                ToText(triggerbotIgnoreInvisible).c_str(),
                static_cast<unsigned int>(triggerbotBoneMask),
                ToText(Tracking).c_str(), ToText(Flick).c_str());
            LogConfig(level, "Dump: prediction Prediction=%s",
                ToText(Prediction).c_str());
            LogConfig(level, "Dump: keys aim_key=%d MenuToggleKey=%d",
                aim_key, MenuToggleKey);
            LogConfig(level, "Dump: aim FovDeg=%.3f Fov2Deg=%.3f Smooth=%.3f autoscalefov=%s hitboxScalePct=%.3f",
                Fov, Fov2, Smooth, ToText(autoscalefov).c_str(), hitbox);
            LogConfig(level, "Dump: smoothing Tracking_smooth=%.3f Flick_smooth=%.3f",
                Tracking_smooth, Flick_smooth);
            LogConfig(level, "Dump: bones Bone=%d autobone=%s aimBoneMask=0x%03X",
                Bone, ToText(autobone).c_str(),
                static_cast<unsigned int>(aimbotBoneMask));
            LogConfig(level, "Dump: targeting trackcompensate=%s comarea=%.3f comspeed=%.3f hitboxdelayshoot=%s hiboxdelaytime=%d",
                ToText(trackcompensate).c_str(), comarea, comspeed,
                ToText(hitboxdelayshoot).c_str(), hiboxdelaytime);
            LogConfig(level, "Dump: aimbot ui autoshot=%s keepFiring=%s requireActionHeld=%s predictionMode=%d fovEntry=(enabled=%s horizonMs=%.3f marginDeg=%.3f) behavior=%d firePolicy=%d maxHead=%.3f stickiness=%.3f pitchScale=%.3f maxAim=%.3f minCharge=%.3f maxCharge=%.3f ignoreInvisible=%s trace=%d unlock=%d lockTime=%.3f maxDist=%.3f minDist=%.3f attack=%d team=%d priority=%d",
                ToText(aimbotAutoshot).c_str(), ToText(aimbotKeepFiring).c_str(),
                ToText(aimbotRequireActionHeld).c_str(), aimbotPredictionMode,
                ToText(aimbotPredictFovEntry).c_str(), aimbotFovEntryPredictionMs, aimbotFovEntryMaxOutsideDeg,
                aimBehavior, aimbotFirePolicy,
                aimbotMaxHead, aimbotStickiness, aimbotPitchScale, aimbotMaxAim,
                aimbotMinCharge, aimbotMaxCharge, ToText(aimbotIgnoreInvisible).c_str(), aimbotTrace,
                aimbotUnlock, aimbotLockTime, aimbotMaxDist, aimbotMinDist, aimbotAttack, aimbotTeam,
                aimbotPriority);
            LogConfig(level, "Dump: aim flick2nd triggerGate=%s boxPadding=%.3f innerRadius=%.3f innerSmoothScale=%.3f overshoot=%s overshootGain=%.3f overshootResetPx=%.3f",
                ToText(aimbotFlick2ndTriggerGate).c_str(),
                aimbotFlick2ndBoxPadding, aimbotFlick2ndInnerRadius, aimbotFlick2ndInnerSmoothScale,
                 ToText(aimOvershootCurve).c_str(), aimOvershootGain, aimOvershootResetPixels);
            LogConfig(level, "Dump: magnetic phase intervalMs=%.3f postPauseMs=%.3f recoveryMs=%.3f pauseScale=(yaw=%.3f,pitch=%.3f) preFire=(windowMs=%.3f,scale=%.3f)",
                aimbotMagneticShotIntervalMs,
                aimbotMagneticPostFirePauseMs,
                aimbotMagneticRecoveryMs,
                aimbotMagneticPostFireYawScale,
                aimbotMagneticPostFirePitchScale,
                aimbotMagneticPreFireBoostWindowMs,
                aimbotMagneticPreFireBoostScale);
            LogConfig(level, "Dump: aim method method=%d pidP=%.3f pidI=%.3f pidD=%.3f pidMaxIntegral=%.3f pidDeadzone=%.3f bezierControlPoints=%d bezierCurvature=%.3f bezierSpeed=%.3f piecewiseDeg=(%.3f,%.3f,%.3f) piecewiseScale=(%.3f,%.3f,%.3f) accelLimited=%.3f constantDegPerSec=%.3f hybrid=(constant=%.3f max=%.3f accel=%.3f decel=%.3f near=%.3f motion=%.3f boost=%.3f deadzone=%.3f) speedScale=(%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f)",
                aimMethod, aimPidP, aimPidI, aimPidD, aimPidMaxIntegral, aimPidDeadzone,
                aimBezierControlPoints, aimBezierCurvature, aimBezierSpeed,
                AimPiecewiseNearDegrees(), AimPiecewiseMidDegrees(), AimPiecewiseFarDegrees(),
                AimPiecewiseNearScale(), AimPiecewiseMidScale(), AimPiecewiseFarScale(),
                AimMethodAcceleration(4),
                AimConstantAngularSpeedDeg(),
                aimHybridConstantSpeedDeg, aimHybridMaxSpeedDeg,
                aimHybridAccelerationDeg, aimHybridDecelerationDeg,
                aimHybridNearRadiusDeg, aimHybridTargetMotionGain,
                aimHybridSuddenMotionBoost,
                aimHybridDeadzoneDeg,
                aimMethodAngularSpeedScale[0], aimMethodAngularSpeedScale[1],
                aimMethodAngularSpeedScale[2], aimMethodAngularSpeedScale[3],
                aimMethodAngularSpeedScale[4], aimMethodAngularSpeedScale[5],
                aimMethodAngularSpeedScale[6]);
            LogConfig(level, "Dump: aim behavior moveSplit enabled=(%s,%s,%s,%s) maxPixels=(%d,%d,%d,%d) delayUs=(%d,%d,%d,%d)",
                ToText(AimBehaviorMoveSplitEnabled(0)).c_str(),
                ToText(AimBehaviorMoveSplitEnabled(1)).c_str(),
                ToText(AimBehaviorMoveSplitEnabled(2)).c_str(),
                ToText(AimBehaviorMoveSplitEnabled(3)).c_str(),
                AimBehaviorMoveSplitMaxPixels(0),
                AimBehaviorMoveSplitMaxPixels(1),
                AimBehaviorMoveSplitMaxPixels(2),
                AimBehaviorMoveSplitMaxPixels(3),
                AimBehaviorMoveSplitDelayUs(0),
                AimBehaviorMoveSplitDelayUs(1),
                AimBehaviorMoveSplitDelayUs(2),
                AimBehaviorMoveSplitDelayUs(3));
            const AimStartLimiterProfile trackingStartLimiter =
                ResolveAimStartLimiterProfile(kAimBehaviorTracking);
            const AimBehaviorPreset* trackingBehaviorPreset =
                ActiveAimBehaviorPreset(kAimBehaviorTracking);
            LogConfig(level, "Dump: tracking startLimiter source=%s presetId=%d enabled=%s initialCapDegPerSec=%.3f capRiseDegPerSec2=%.3f restartOnTargetChange=%s",
                trackingBehaviorPreset ? "behavior_preset" : "class_default",
                trackingBehaviorPreset ? trackingBehaviorPreset->id : -1,
                ToText(trackingStartLimiter.enabled).c_str(),
                trackingStartLimiter.initialCapDegPerSec,
                trackingStartLimiter.capRiseDegPerSec2,
                ToText(trackingStartLimiter.restartOnTargetChange).c_str());
            LogConfig(level, "Dump: hero GenjiBlade=%s AutoShiftGenji=%s",
                ToText(GenjiBlade).c_str(), ToText(AutoShiftGenji).c_str());
            LogConfig(level, "Dump: shoot shooted=%s lasttime=%d reloading=%s",
                ToText(shooted).c_str(), lasttime, ToText(reloading).c_str());
            LogConfig(level, "Dump: output enabled=%s deviceType=%d ip=%s commandPort=%d monitorPortSetting=%d effectiveMonitorPort=%d manualOverride=%s mac=%s comPort=%s countsPerRadian=%.3f calibratedCountsPerRadian=%.3f calibratedPitchCountsPerRadian=%.3f gameMouseSensitivity=%.3f effectiveGameMouseSensitivity=%.3f referenceGameSensitivity=%.3f autoScaleByGameSensitivity=%s autoReadGameMouseSensitivity=%s autoDetectedGameSensitivity=%s hostMouseDpi=%.3f detectedHostMouseDpi=%.3f hostMouseDpiAutoDetected=%s inputDelayMs=%d debugLog=%s suppressWhileMenuOpen=%s",
                ToText(outputEnabled).c_str(), outputDeviceType, outputIp, outputPort, outputMonitorPort,
                EffectiveOutputMonitorPort(), ToText(outputMonitorPortManualOverride).c_str(), outputMac,
                outputComPort, outputCountsPerRadian, calibratedCountsPerRadian, calibratedPitchCountsPerRadian,
                gameMouseSensitivity, EffectiveGameMouseSensitivity(), referenceGameSensitivity,
                ToText(autoScaleByGameSensitivity).c_str(),
                ToText(autoReadGameMouseSensitivity).c_str(),
                ToText(gameMouseSensitivityAutoDetected).c_str(),
                hostMouseDpi, detectedHostMouseDpi,
                ToText(hostMouseDpiAutoDetected).c_str(), outputInputDelayMs,
                ToText(outputDebugLog).c_str(),
                ToText(outputSuppressOutputWhileMenuOpen).c_str());
            LogConfig(level, "Dump: manual screen width=%d height=%d",
                manualScreenWidth, manualScreenHeight);
            LogConfig(level, "Dump: visuals draw_info=%s drawbattletag=%s drawhealth=%s healthbar=%s healthbar2=%s dist=%s visualMaxDist=%.3f name=%s ult=%s draw_skel=%s draw_avatar=%s draw_hitbox=%s skillinfo=%s ultimateRosterFilter=%d",
                ToText(draw_info).c_str(), ToText(drawbattletag).c_str(), ToText(drawhealth).c_str(), ToText(healthbar).c_str(),
                ToText(healthbar2).c_str(), ToText(dist).c_str(), visualMaxDist, ToText(name).c_str(), ToText(ult).c_str(),
                ToText(draw_skel).c_str(), ToText(draw_avatar).c_str(), ToText(draw_hitbox).c_str(), ToText(skillinfo).c_str(),
                ultimateRosterFilter);
            LogConfig(level, "Dump: overlays radar=%s radarline=%s drawline=%s draw_fov=%s drawTrackingDeadzones=%s draw_hp_pack=%s crosscircle=%s eyeray=%s boxPerfMode=%s boxPerfFastRect=%s",
                ToText(radar).c_str(), ToText(radarline).c_str(),
                ToText(drawline).c_str(), ToText(draw_fov).c_str(), ToText(drawTrackingDeadzones).c_str(), ToText(draw_hp_pack).c_str(),
                ToText(crosscircle).c_str(), ToText(eyeray).c_str(),
                ToText(boxPerfMode).c_str(), ToText(boxPerfFastRect).c_str());
            LogConfig(level, "Dump: gameOutlines=%s", ToText(gameOutlines).c_str());
            LogConfig(level, "Dump: colors EnemyCol=%s fovcol=%s enargb=%s invisnenargb=%s targetargb=%s allyargb=%s",
                ColorText(EnemyCol).c_str(), ColorText(fovcol).c_str(),
                ColorText(enargb).c_str(), ColorText(invisnenargb).c_str(), ColorText(targetargb).c_str(),
                ColorText(allyargb).c_str());
            LogConfig(level, "Dump: state Targetenemyi=%d health=%.3f runtimeWorkersRunning=%d lastheroid=%d Menu=%s nowhero=%s",
                Targetenemyi, health, RuntimeWorkersRunning() ? 1 : 0, lastheroid, ToText(Menu).c_str(),
                nowhero.c_str());
        }

    } // namespace

    void ResetToDefaults()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        ResetHeroDefaultsUnlocked();
        LogConfig(Diagnostics::LogLevel::Info, "Current per-hero config reset to defaults.");
    }

    void Validate()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        ValidateUnlocked();
    }

    void Dump()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        DumpUnlocked(Diagnostics::LogLevel::Info);
    }

    HeroPreset MakeHeroPresetFromCurrent()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority(false);
        return MakeHeroPresetFromCurrentUnlocked();
    }

    HeroPreset MakeHeroAimPresetFromCurrent()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority(false);
        return MakeHeroAimPresetFromCurrentUnlocked();
    }

    HeroPreset MakeHeroTriggerPresetFromCurrent()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority(false);
        return MakeHeroTriggerPresetFromCurrentUnlocked();
    }

    HeroPreset GetSystemHeroPreset()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority(false);
        return ValidateHeroPresetValue(
            gSystemHeroFallbackReady ? gSystemHeroFallback : MakeHeroPresetFromCurrentUnlocked());
    }

    void SetSystemAimPreset(const HeroPreset& rawPreset)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        const auto preset = ValidateHeroPresetValue(rawPreset);
        if (!gSystemHeroFallbackReady)
            gSystemHeroFallback = MakeHeroPresetFromCurrentUnlocked();
        const auto trigger = gSystemHeroFallback.trigger;
        gSystemHeroFallback = preset;
        gSystemHeroFallback.trigger = trigger;
        gSystemHeroFallback.trigger.action = preset.trigger.action;
        ApplyHeroAimPresetUnlocked(preset);
        gSystemHeroFallbackReady = true;
    }

    void SetSystemTriggerPreset(const HeroPreset& rawPreset)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        const auto preset = ValidateHeroPresetValue(rawPreset);
        if (!gSystemHeroFallbackReady)
            gSystemHeroFallback = MakeHeroPresetFromCurrentUnlocked();
        gSystemHeroFallback.trigger = preset.trigger;
        gSystemHeroFallback.aimPlan = preset.aimPlan;
        gSystemHeroFallback.hitbox = preset.hitbox;
        gSystemHeroFallback.prediction = true;
        gSystemHeroFallback.targetTeam = preset.targetTeam;
        ApplyHeroTriggerPresetUnlocked(preset);
        gSystemHeroFallbackReady = true;
    }

    void NormalizeHeroPresets()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        ValidateHeroPresetsUnlocked();
        ValidateHeroSkillPresetsUnlocked();
    }

    void ApplyHeroPresetToGlobals(const HeroPreset& preset)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        ApplyHeroPresetUnlocked(preset);
    }

    void ApplyHeroAimPresetToGlobals(const HeroPreset& preset)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        ApplyHeroAimPresetUnlocked(preset);
    }

    void ApplyHeroTriggerPresetToGlobals(const HeroPreset& preset)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        ApplyHeroTriggerPresetUnlocked(preset);
    }

    namespace Detail {

        std::string ResolveHeroConfigPath(const std::string& path)
        {
            std::string lowered = path;
            std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            return lowered.size() >= 5 &&
                lowered.substr(lowered.size() - 5) == ".json"
                ? path
                : HeroConfigPath(path);
        }

        void SaveSystemConfigContentsUnlocked(const std::string& path)
        {
            WriteStringValue(path, "Alert", "settingsJson", V2::Alerts::EncodeSettings(V2::Alerts::GetSettings()).c_str());
            WriteIntValue(path, kMetaSection, kVersionKey, kCurrentConfigVersion);
            SaveAimbotSettingsUnlocked(path);
            SaveAimMethodSettingsUnlocked(path);
            SaveOutputSettingsUnlocked(path);
            HumanizerTacticalIni::SaveUnlocked(
                [&](const char* sec, const char* key, int val) { WriteIntValue(path, sec, key, val); },
                [&](const char* sec, const char* key, bool val) { WriteBoolValue(path, sec, key, val); },
                [&](const char* sec, const char* key, float val) { WriteFixedFloatValue(path, sec, key, val); },
                [&](const char* sec, const char* key, const char* val) { WriteStringValue(path, sec, key, val); });
            // The active hero view is transient. Persist the independent global default.
            rapidjson::Document defaults;
            auto value = HeroPresetToJson(
                ValidateHeroPresetValue(gSystemHeroFallbackReady
                    ? gSystemHeroFallback
                    : MakeHeroPresetFromCurrentUnlocked()),
                defaults.GetAllocator());
            WriteStringValue(path, kAimbotSection, "globalDefaultsJson", ModeJson::Encode(value).c_str());

            WriteBoolValue(path, "Global", "draw_hp_pack", draw_hp_pack);
            WriteBoolValue(path, "Global", "crosscircle", crosscircle);
            WriteBoolValue(path, "Global", "eyeray", eyeray);
            WriteBoolValue(path, "Global", "draw_info", draw_info);
            WriteBoolValue(path, "Global", "drawbattletag", drawbattletag);
            WriteBoolValue(path, "Global", "drawhealth", drawhealth);
            WriteBoolValue(path, "Global", "healthbar", healthbar);
            WriteBoolValue(path, "Global", "healthbar2", healthbar2);
            WriteBoolValue(path, "Global", "dist", dist);
            WriteFixedFloatValue(path, "Global", "visualMaxDist", visualMaxDist);
            WriteBoolValue(path, "Global", "name", name);
            WriteBoolValue(path, "Global", "ult", ult);
            WriteBoolValue(path, "Global", "gameOutlines", gameOutlines);
            WriteBoolValue(path, "Global", "gameOutlineVisibleOnly", gameOutlineVisibleOnly);
            WriteBoolValue(path, "Global", "gameOutlineRainbow", gameOutlineRainbow);
            WriteBoolValue(path, "Global", "gameOutlineTargetColor", gameOutlineTargetColor);
            WriteBoolValue(path, "Global", "draw_skel", draw_skel);
            WriteBoolValue(path, "Global", "draw_avatar", draw_avatar);
            WriteBoolValue(path, "Global", "draw_hitbox", draw_hitbox);
            WriteBoolValue(path, "Global", "skillinfo", skillinfo);
            WriteIntValue(path, "Global", "ultimateRosterFilter", ultimateRosterFilter);
            WriteBoolValue(path, "Global", "showOverlayInfo", showOverlayInfo);
            WriteBoolValue(path, "Global", "showSlotStatus", showSlotStatus);
            WriteIntValue(path, "Global", "heroStatusStyle", heroStatusStyle);
            WriteFixedFloatValue(path, "Global", "radarPosX", radarPosX);
            WriteFixedFloatValue(path, "Global", "radarPosY", radarPosY);
            WriteFixedFloatValue(path, "Global", "radarScale", radarScale);
            WriteFixedFloatValue(path, "Global", "slotPosX", slotPosX);
            WriteFixedFloatValue(path, "Global", "slotPosY", slotPosY);
            WriteFixedFloatValue(path, "Global", "heroStatusPosX", heroStatusPosX);
            WriteFixedFloatValue(path, "Global", "heroStatusPosY", heroStatusPosY);
            WriteFixedFloatValue(path, "Global", "heroStatusScale", heroStatusScale);

            WriteBoolValue(path, "Global", "radar", radar);
            WriteBoolValue(path, "Global", "radarline", radarline);
            WriteBoolValue(path, "Global", "drawline", drawline);
            WriteBoolValue(path, "Global", "draw_fov", draw_fov);
            WriteBoolValue(path, "Global", "boxPerfMode", boxPerfMode);
            WriteBoolValue(path, "Global", "boxPerfFastRect", boxPerfFastRect);
            WriteBoolValue(path, "Global", "drawTrackingDeadzones", drawTrackingDeadzones);
            WriteIntValue(path, "Global", "MenuToggleKey", MenuToggleKey);
            WriteIntValue(path, "Global", "CacheRefreshKey", CacheRefreshKey);
            WriteIntValue(path, "Global", "ReconnectKey", ReconnectKey);
            WriteIntValue(path, "Global", "remoteCursorMode", std::clamp(remoteCursorMode, 0, 2));
            WriteIntValue(path, "Global", "remoteCursorKey", remoteCursorKey);
            WriteStringValue(path, "Global", "remoteCursorDelta", std::to_string(remoteCursorDelta).c_str());
            WriteIntValue(path, "Global", "remoteCursorHostWidth", remoteCursorHostWidth);
            WriteIntValue(path, "Global", "remoteCursorHostHeight", remoteCursorHostHeight);
            DeleteValue(path, "Global", "lastConfigProfile");
            WriteIntValue(path, "Global", "uiLanguage", ClampUiLanguage(uiLanguage));
            WriteIntValue(path, "Global", "overlayFrameLimit", std::clamp(overlayFrameLimit, 0, 2000));
            WriteIntValue(path, "Global", "entityHotRateHz",
                NormalizeEntityHotRateHz(entityHotRateHz.load(std::memory_order_acquire)));
            WriteBoolValue(path, "Global", "overlayTransparentBackground", overlayTransparentBackground);
            WriteColor(path, "Global", "overlaySolidBackgroundColor", overlaySolidBackgroundColor);
            WriteIntValue(path, "Global", "manualScreenWidth", manualScreenWidth);
            WriteIntValue(path, "Global", "manualScreenHeight", manualScreenHeight);
            WriteColor(path, "Global", "EnemyCol", EnemyCol);
            WriteColor(path, "Global", "fovcol", fovcol);
            WriteColor(path, "Global", "invisenargb", invisnenargb);
            WriteColor(path, "Global", "enargb", enargb);
            WriteColor(path, "Global", "targetargb", targetargb);
            WriteColor(path, "Global", "outlineTargetColor", outlineTargetColor);
            WriteColor(path, "Global", "allyargb", allyargb);
            SaveFovRingStyles(path);

            DeleteValue(path, "Aimbot", "inputSource");
            DeleteValue(path, "Global", "gafAsyncKeyStateOffset");
            DeleteValue(path, "Global", "gafAsyncKeyStateSize");
            DeleteValue(path, "Global", "gafAsyncKeyStateSessionId");
        }

        struct PersistedConfigContents {
            std::string system;
            std::shared_ptr<const std::string> heroes;
            bool operator==(const PersistedConfigContents& other) const {
                return system == other.system && (heroes == other.heroes ||
                    (heroes && other.heroes && *heroes == *other.heroes));
            }
        };
        struct HeroDocumentCache {
            std::string path;
            uint64_t configVersion = 0;
            uint64_t predictionProfilesVersion = 0;
            std::shared_ptr<const V2::HeroSettings::Store> settings;
            std::shared_ptr<const std::string> contents;
        } heroDocumentCache;
        struct AutoSaveState {
            std::string path;
            PersistedConfigContents observed, saved;
            uint64_t changedMs = 0, retryMs = 0;
            bool pending = false;
        } autoSave;
        constexpr uint64_t kAutoSaveDelayMs = 4000;
#ifdef UNLEASHED_SELF_TESTS
        // Functional assertions count document construction; no timers/benchmarks.
        uint64_t autoSaveHeroDocumentBuilds = 0;
#endif

        PersistedConfigContents CapturePersistedConfigUnlocked(const std::string& path,
                                                               bool reuseHeroDocument = false)
        {
            PersistedConfigContents contents;
            struct CaptureScope {
                std::string* previous = capturedConfig;
                explicit CaptureScope(std::string& target) { capturedConfig = &target; }
                ~CaptureScope() { capturedConfig = previous; }
            } capture(contents.system);
            // These writers are the source of truth for legacy/direct global edits.
            // Keep their small system-field comparison; do not require UI dirty flags.
            SaveSystemConfigContentsUnlocked(path);
            const auto settings = V2::HeroSettings::Snapshot();
            const auto profilesVersion = predictionProfilesVersion.load(std::memory_order_acquire);
            if (!reuseHeroDocument || !heroDocumentCache.contents ||
                heroDocumentCache.path != path ||
                heroDocumentCache.configVersion != configValuesVersion ||
                heroDocumentCache.predictionProfilesVersion != profilesVersion ||
                heroDocumentCache.settings != settings) {
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
                HeroPresetsDocumentUnlocked(HeroConfigPath(path)).Accept(writer);
                auto next = std::make_shared<const std::string>(buffer.GetString(), buffer.GetSize());
                // Retain identity when a publication only changed the runtime view.
                if (heroDocumentCache.contents && *heroDocumentCache.contents == *next)
                    next = heroDocumentCache.contents;
                heroDocumentCache = {
                    path,
                    configValuesVersion,
                    profilesVersion,
                    settings,
                    std::move(next)
                };
#ifdef UNLEASHED_SELF_TESTS
                ++autoSaveHeroDocumentBuilds;
#endif
            }
            contents.heroes = heroDocumentCache.contents;
            return contents;
        }

        void ResetAutoSaveUnlocked(const std::string& path)
        {
            autoSave = {};
            autoSave.path = path;
            // Save/load may normalize authority before its scope publishes a version.
            autoSave.observed = autoSave.saved = CapturePersistedConfigUnlocked(path);
        }

        void CaptureSystemOpsUnlocked(const std::string& path,
                                      std::string& outComparable,
                                      std::vector<IniWriteOp>& outOps)
        {
            outComparable.clear();
            outOps.clear();
            struct CaptureOpsScope {
                std::string* prevConfig = capturedConfig;
                std::vector<IniWriteOp>* prevOps = capturedIniOps;
                CaptureOpsScope(std::string& cfg, std::vector<IniWriteOp>& ops)
                {
                    capturedConfig = &cfg;
                    capturedIniOps = &ops;
                }
                ~CaptureOpsScope()
                {
                    capturedConfig = prevConfig;
                    capturedIniOps = prevOps;
                }
            } scope(outComparable, outOps);
            SaveSystemConfigContentsUnlocked(path);
        }

        bool WriteSystemConfigFromOps(const std::string& path, const std::vector<IniWriteOp>& ops)
        {
            std::string temporary;
            if (!MakeSiblingTemporaryFile(path, temporary))
                return false;
            // Preserve unknown/legacy INI keys without exposing a partial write.
            if (PathIsRegularFile(path) && !CopyFileA(path.c_str(), temporary.c_str(), FALSE)) {
                const DWORD error = GetLastError();
                DeleteFileA(temporary.c_str());
                return PersistenceFailure(path, "Copy existing INI", error);
            }
            if (!SetFileAttributesA(temporary.c_str(), FILE_ATTRIBUTE_NORMAL)) {
                const DWORD error = GetLastError();
                DeleteFileA(temporary.c_str());
                return PersistenceFailure(path, "Prepare temporary INI", error);
            }
            for (const IniWriteOp& op : ops) {
                if (op.isDelete) {
                    if (!WritePrivateProfileStringA(op.section.c_str(), op.key.c_str(), nullptr, temporary.c_str())) {
                        LogConfig(Diagnostics::LogLevel::Warn,
                            "Failed to delete [%s] %s from %s (GetLastError=%lu).",
                            op.section.c_str(), op.key.c_str(), temporary.c_str(),
                            static_cast<unsigned long>(GetLastError()));
                        PersistenceFailure(temporary, "Delete INI value");
                    }
                } else {
                    if (!WritePrivateProfileStringA(op.section.c_str(), op.key.c_str(), op.value.c_str(), temporary.c_str())) {
                        LogConfig(Diagnostics::LogLevel::Warn,
                            "Failed to write [%s] %s to %s (GetLastError=%lu).",
                            op.section.c_str(), op.key.c_str(), temporary.c_str(),
                            static_cast<unsigned long>(GetLastError()));
                        PersistenceFailure(temporary, "Write INI value");
                    }
                }
            }
            // This special cache-flush call can return zero on success and
            // leave an internal cache/registry lookup error in LastError.
            // Individual key writes above report real write failures; flush
            // the actual temporary file before replacing the existing INI.
            WritePrivateProfileStringA(nullptr, nullptr, nullptr, temporary.c_str());
            if (PersistenceError().empty()) {
                HANDLE file = CreateFileA(temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file == INVALID_HANDLE_VALUE)
                    PersistenceFailure(path, "Open temporary INI for flush");
                else {
                    if (!FlushFileBuffers(file))
                        PersistenceFailure(path, "Flush temporary INI");
                    if (!CloseHandle(file))
                        PersistenceFailure(path, "Close temporary INI");
                }
            }
            if (!PersistenceError().empty()) {
                DeleteFileA(temporary.c_str());
                return false;
            }
            return CommitTemporaryFile(temporary, path);
        }

        bool SaveSystemConfigUnlocked(const std::string& path)
        {
            std::string comparable;
            std::vector<IniWriteOp> ops;
            CaptureSystemOpsUnlocked(path, comparable, ops);
            return WriteSystemConfigFromOps(path, ops);
        }

        void LoadSystemConfigUnlocked(const IniFile& ini)
        {
            V2::Alerts::SetSettings(V2::Alerts::DecodeSettings(ReadString(ini, "Alert", "settingsJson", "{}")));
            LoadAimbotSettingsUnlocked(ini);
            LoadAimMethodSettingsUnlocked(ini);
            LoadGlobalSettingsUnlocked(ini);
            if (!KeyExists(ini, kAimbotSection, "aimbotBoneMask"))
                aimbotBoneMask = AimBoneMaskFromLegacy(Bone, autobone);
            {
                AimPriority migratedPriority = ClampAimPriority(aimPriority);
                HitAcceptance migratedAcceptance = ClampHitAcceptance(aimHitAcceptance);
                MigrateAimTargetFields(
                    KeyExists(ini, kAimbotSection, "aimPriority"),
                    ReadInt(ini, kAimbotSection, "aimPriority", aimPriority),
                    KeyExists(ini, kAimbotSection, "hitAcceptance"),
                    ReadInt(ini, kAimbotSection, "hitAcceptance", aimHitAcceptance),
                    aimbotBoneMask,
                    aimBoneSelectionMode,
                    aimPreferredBone,
                    migratedPriority,
                    migratedAcceptance);
                aimPriority = static_cast<int>(migratedPriority);
                aimHitAcceptance = static_cast<int>(migratedAcceptance);
            }
            aimBarrierPolicy = static_cast<int>(ClampBarrierPolicy(
                ReadInt(ini, kAimbotSection, "barrierPolicy", aimBarrierPolicy)));
            aimRoleUtilityMode = static_cast<int>(ClampRoleUtilityMode(
                ReadInt(ini, kAimbotSection, "roleUtilityMode", aimRoleUtilityMode)));
            LoadOutputSettingsUnlocked(ini);
            HumanizerTacticalIni::LoadUnlocked(
                [&](const char* sec, const char* key, int def) { return ReadInt(ini, sec, key, def); },
                [&](const char* sec, const char* key, bool def) { return ReadBool(ini, sec, key, def); },
                [&](const char* sec, const char* key, float def) { return ReadFixedFloat(ini, sec, key, def); },
                [&](const char* sec, const char* key, const char* def) { return ReadString(ini, sec, key, def); });
            V2::HeroSettings::Migrate(V2::Alerts::GetSettings());
            rapidjson::Document defaults;
            defaults.Parse(ReadString(ini, kAimbotSection, "globalDefaultsJson", "{}").c_str());
            if (!defaults.HasParseError() && defaults.IsObject() && !defaults.ObjectEmpty())
                ApplyHeroPresetUnlocked(ReadHeroPresetJson(defaults, MakeHeroPresetFromCurrentUnlocked(), false, false));
        }

        void ApplySystemConfigMigrationDefaultsUnlocked(int fileVersion)
        {
            if (fileVersion < kVisualOverlayCleanupVersion)
                draw_skel = false;
            if (fileVersion >= kDefaultAimPolicyVersion)
                return;

            const bool stillExactV13AimDefaults =
                SameFloatForDefaultMigration(Fov, 100.0f) &&
                SameFloatForDefaultMigration(Fov2, 100.0f) &&
                SameFloatForDefaultMigration(Smooth, 5.0f) &&
                IsTrackingBehavior(aimBehavior) &&
                aimbotFirePolicy == static_cast<int>(OW::FirePolicyType::HoldWhileTracking) &&
                aimbotKeepFiring &&
                !aimbotAutoshot &&
                !aimbotRequireActionHeld;
            if (stillExactV13AimDefaults) {
                Fov = kDefaultFovDeg;
                Fov2 = kDefaultFovDeg;
                Smooth = 20.0f;
                aimbotFirePolicy = static_cast<int>(OW::FirePolicyType::ManualOnly);
                aimbotKeepFiring = false;
                aimbotAutoshot = false;
            }
        }

        void ApplyLoadedHeroPresetsUnlocked(uint64_t heroId)
        {
            if (heroId == 0)
                return;

            HeroPreset preset{};
            if (TryGetHeroPresetFromStore(HeroPresetSlotKind::Aim, heroId, preset))
                ApplyHeroAimPresetUnlocked(preset);
            if (TryGetHeroPresetFromStore(HeroPresetSlotKind::Trigger, heroId, preset))
                ApplyHeroTriggerPresetUnlocked(preset);
        }

    } // anonymous namespace

    bool SaveHeroConfig(const std::string& path)
    {
        std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
        BeginPersistenceOperation();
        const std::string heroPath = ResolveHeroConfigPath(path);
        std::shared_ptr<const ConfigValues> snapshot;
        std::shared_ptr<const V2::HeroSettings::Store> heroSettings;
        std::string fallbackProfileName;
        {
            std::lock_guard<std::mutex> lock(mutex);
            {
                ScopedConfigAuthority authority;
                if (!HeroSaveAllowed(heroPath)) return false;
                ValidateHeroPresetsUnlocked();
                ValidateHeroSkillPresetsUnlocked();
                fallbackProfileName = configFileName;
                heroSettings = V2::HeroSettings::Snapshot();
            }
            snapshot = EnsurePublishedSnapshotUnlocked();
        }
        return SaveHeroPresetsFromSnapshot(heroPath, fallbackProfileName, snapshot, heroSettings);
    }

    bool SaveHeroConfigForHero(const std::string& path, uint64_t heroId)
    {
        std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
        BeginPersistenceOperation();
        const std::string heroPath = ResolveHeroConfigPath(path);
        std::shared_ptr<const ConfigValues> snapshot;
        std::shared_ptr<const V2::HeroSettings::Store> heroSettings;
        std::string fallbackProfileName;
        {
            std::lock_guard<std::mutex> lock(mutex);
            {
                ScopedConfigAuthority authority;
                if (!HeroSaveAllowed(heroPath)) return false;
                if (heroId != 0 && !OW::GameData::IsKnownHeroId(heroId)) {
                    LogConfig(
                        Diagnostics::LogLevel::Warn,
                        "Rejected hero config save for unknown hero id 0x%llX.",
                        static_cast<unsigned long long>(heroId));
                    return PersistenceFailure(heroPath, "Save unknown hero", ERROR_INVALID_DATA);
                }
                if (heroId != 0)
                    EnsureCurrentHeroEntryForSaveUnlocked(heroId);
                ValidateHeroPresetsUnlocked();
                ValidateHeroSkillPresetsUnlocked();
                fallbackProfileName = configFileName;
                heroSettings = V2::HeroSettings::Snapshot();
            }
            snapshot = EnsurePublishedSnapshotUnlocked();
        }
        return SaveHeroConfigForHeroFromSnapshot(heroPath, fallbackProfileName, heroId, snapshot, heroSettings);
    }

    void LoadHeroConfig(const std::string& path)
    {
        std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        if (LoadHeroConfigOrMigrateUnlocked(ResolveHeroConfigPath(path), nullptr)) {
            asyncPersistenceEpoch.fetch_add(2, std::memory_order_acq_rel);
            InvalidateAsyncPersistenceForLoad();
        } else {
            LogConfig(Diagnostics::LogLevel::Warn,
                "%s is missing or unreadable; no hero presets were loaded.",
                path.c_str());
        }
    }

    void LoadHeroSkillConfig(const std::string& path)
    {
        std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        asyncPersistenceEpoch.fetch_add(2, std::memory_order_acq_rel);
        InvalidateAsyncPersistenceForLoad();
        heroSkillPresets.clear();
        if (!LoadHeroSkillConfigUnlocked(ResolveHeroConfigPath(path))) {
            LogConfig(Diagnostics::LogLevel::Warn,
                "%s is missing or unreadable; no hero skill presets were loaded.",
                path.c_str());
        }
    }

    bool SaveHeroSkillConfig(const std::string& path)
    {
        std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
        BeginPersistenceOperation();
        const std::string heroPath = ResolveHeroConfigPath(path);
        std::shared_ptr<const ConfigValues> snapshot;
        std::string fallbackProfileName;
        {
            std::lock_guard<std::mutex> lock(mutex);
            {
                ScopedConfigAuthority authority;
                if (!HeroSaveAllowed(heroPath)) return false;
                ValidateHeroSkillPresetsUnlocked();
                fallbackProfileName = configFileName;
            }
            snapshot = EnsurePublishedSnapshotUnlocked();
        }
        return SaveHeroSkillConfigFromSnapshot(heroPath, fallbackProfileName, snapshot);
    }

    bool TryGetHeroSkillSettings(uint64_t heroId, const std::string& skillId, HeroSkillSettings& outSettings)
    {
        if (configView && !configAuthority) {
            const auto& store = configView->heroSkillPresets.Read();
            const auto hero = store.find(heroId);
            if (hero == store.end())
                return false;
            const auto skill = hero->second.find(skillId);
            if (skill == hero->second.end())
                return false;
            outSettings = ValidateHeroSkillSettingsValue(skill->second);
            return true;
        }

        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority(false);
        const auto hero = heroSkillPresets.find(heroId);
        if (hero == heroSkillPresets.end())
            return false;

        const auto skill = hero->second.find(skillId);
        if (skill == hero->second.end())
            return false;

        outSettings = ValidateHeroSkillSettingsValue(skill->second);
        return true;
    }

    HeroSkillSettings GetHeroSkillSettings(uint64_t heroId, const std::string& skillId)
    {
        return GetHeroSkillSettings(heroId, skillId, HeroSkillSettings{});
    }

    HeroSkillSettings GetHeroSkillSettings(uint64_t heroId,
                                           const std::string& skillId,
                                           const HeroSkillSettings& defaultSettings)
    {
        if (configView && !configAuthority) {
            HeroSkillSettings fallback = defaultSettings;
            if ((heroId & 0xffff) == 0x029 && skillId == "auto-swift-strike")
                fallback.enabled = AutoShiftGenji;
            if ((heroId & 0xffff) == 0x029 && skillId == "dragonblade")
                fallback.enabled = GenjiBlade;
            const auto& store = configView->heroSkillPresets.Read();
            const auto hero = store.find(heroId);
            if (hero == store.end())
                return ValidateHeroSkillSettingsValue(fallback);
            const auto skill = hero->second.find(skillId);
            if (skill == hero->second.end())
                return ValidateHeroSkillSettingsValue(fallback);
            return ValidateHeroSkillSettingsValue(skill->second);
        }

        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority(false);
        // The explicit skill card wins, including enabled=false. Old INI-only
        // profiles retain their switch while the legacy producer is retired.
        HeroSkillSettings fallback = defaultSettings;
        if ((heroId & 0xffff) == 0x029 && skillId == "auto-swift-strike")
            fallback.enabled = AutoShiftGenji;
        if ((heroId & 0xffff) == 0x029 && skillId == "dragonblade")
            fallback.enabled = GenjiBlade;
        const auto hero = heroSkillPresets.find(heroId);
        if (hero == heroSkillPresets.end())
            return ValidateHeroSkillSettingsValue(fallback);

        const auto skill = hero->second.find(skillId);
        if (skill == hero->second.end())
            return ValidateHeroSkillSettingsValue(fallback);

        return ValidateHeroSkillSettingsValue(skill->second);
    }

    void SetHeroSkillSettings(uint64_t heroId, const std::string& skillId, const HeroSkillSettings& settings)
    {
        if (heroId == 0 || skillId.empty())
            return;

        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        heroSkillPresets[heroId][skillId] = ValidateHeroSkillSettingsValue(settings);
    }

    bool SaveConfigForHero(const std::string& path, uint64_t heroId, uint64_t linkBase)
    {
        std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
        BeginPersistenceOperation();
        if (heroId == 0) {
            std::string comparable;
            std::vector<IniWriteOp> iniOps;
            {
                std::lock_guard<std::mutex> lock(mutex);
                ScopedConfigAuthority authority;
                ValidateUnlocked();
                CaptureSystemOpsUnlocked(path, comparable, iniOps);
            }
            const bool saved = WriteSystemConfigFromOps(path, iniOps);
            LogConfig(saved ? Diagnostics::LogLevel::Info : Diagnostics::LogLevel::Warn,
                "System config save at %s without a current hero: saved=%d.", path.c_str(), saved ? 1 : 0);
            return saved;
        }
        if (!OW::GameData::IsKnownHeroId(heroId)) {
            LogConfig(
                Diagnostics::LogLevel::Warn,
                "Rejected config save for unknown hero id 0x%llX.",
                static_cast<unsigned long long>(heroId));
            return PersistenceFailure(path, "Save unknown hero", ERROR_INVALID_DATA);
        }

        const std::string heroPath = HeroConfigPath(path);
        const std::string heroName = HeroSectionName(heroId, linkBase);
        std::shared_ptr<const ConfigValues> snapshot;
        std::shared_ptr<const V2::HeroSettings::Store> heroSettings;
        std::string fallbackProfileName;
        {
            std::lock_guard<std::mutex> lock(mutex);
            {
                ScopedConfigAuthority authority;
                if (!HeroSaveAllowed(heroPath)) return false;
                ValidateUnlocked();
                EnsureCurrentHeroEntryForSaveUnlocked(heroId);
                ValidateHeroPresetsUnlocked();
                ValidateHeroSkillPresetsUnlocked();
                fallbackProfileName = configFileName;
                heroSettings = V2::HeroSettings::Snapshot();
            }
            snapshot = EnsurePublishedSnapshotUnlocked();
        }
        if (!SaveHeroConfigForHeroFromSnapshot(heroPath, fallbackProfileName, heroId, snapshot, heroSettings))
            return false;

        LogConfig(Diagnostics::LogLevel::Info,
            "Saved hero config for %s to %s.", heroName.c_str(), heroPath.c_str());
        return true;
    }

    static ConfigLoadResult LoadFullConfigForHero(const std::string& path, uint64_t heroId, uint64_t linkBase)
    {
        std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        BeginPersistenceOperation();

        if (heroId != 0 && !OW::GameData::IsKnownHeroId(heroId)) {
            LogConfig(
                Diagnostics::LogLevel::Warn,
                "Rejected config load for unknown hero id 0x%llX.",
                static_cast<unsigned long long>(heroId));
            PersistenceFailure(path, "Load unknown hero", ERROR_INVALID_DATA);
            return ConfigLoadResult::Failed;
        }

        rapidjson::Document heroDocument;
        if (!ReadHeroConfigForLoad(HeroConfigPath(path), heroDocument)) return ConfigLoadResult::Failed;
        if(!heroDocument.IsNull() && !heroDocument.HasMember("heroSettings")) {
            for(const auto& source:{path,HeroConfigPath(path)})if(PathIsRegularFile(source)) {
                const auto backup=source+".before-ui-20261109.bak";
                if(!CopyFileA(source.c_str(),backup.c_str(),TRUE)&&GetLastError()!=ERROR_FILE_EXISTS) {
                    PersistenceFailure(source,"Back up profile before UI migration");return ConfigLoadResult::Failed;
                }
            }
        }
        const std::string heroName = HeroSectionName(heroId, linkBase);
        bool migrationSaved = true;
        struct AutoSaveLoadGuard {
            const std::string& path;
            bool& migrationSaved;
            ~AutoSaveLoadGuard() {
                ResetAutoSaveUnlocked(path);
                if (!migrationSaved) {
                    autoSave.saved = {};
                    autoSave.pending = true; // Retry the failed migration even without another edit.
                }
            }
        } autoSaveLoadGuard{path, migrationSaved};
        struct ProfileLoadGuard {
            ProfileLoadGuard() {
                configLoadGeneration.fetch_add(1, std::memory_order_acq_rel);
                asyncPersistenceEpoch.fetch_add(1, std::memory_order_acq_rel);
                InvalidateAsyncPersistenceForLoad();
            }
            ~ProfileLoadGuard() {
                asyncPersistenceEpoch.fetch_add(1, std::memory_order_release);
                configLoadGeneration.fetch_add(1, std::memory_order_release);
            }
        } profileLoadGuard;
        const bool hadOutputProfiles = V2::Output::DeviceSettings::Profiles().projectedDeviceId >= 0;
        if (hadOutputProfiles) SynchronizeOutputDeviceProfileUnlocked();
        const auto previousOutputProfiles = V2::Output::DeviceSettings::Profiles();
        ResetHeroDefaultsUnlocked();
        ResetAimbotDefaultsUnlocked();
        ResetAimMethodDefaultsUnlocked();
        ResetGlobalDefaultsUnlocked();
        gSystemHeroFallbackReady = false;

        IniFile ini;
        if (!LoadIniFile(path, ini)) {
            config_version = kCurrentConfigVersion;
            migrationSaved = LoadHeroConfigOrMigrateUnlocked(HeroConfigPath(path), nullptr, &heroDocument);
            LogConfig(Diagnostics::LogLevel::Warn,
                "%s is missing or unreadable; using all documented defaults.",
                path.c_str());
            gSystemHeroFallback = MakeHeroPresetFromCurrentUnlocked();
            gSystemHeroFallbackReady = true;
            ApplyLoadedHeroPresetsUnlocked(heroId);
            ValidateUnlocked();
            DumpUnlocked(Diagnostics::LogLevel::Debug);
            return migrationSaved ? ConfigLoadResult::Loaded : ConfigLoadResult::MigrationSaveFailed;
        }

        const int fileVersion = ReadInt(ini, kMetaSection, kVersionKey, 0);
        if (fileVersion > kCurrentConfigVersion) {
            config_version = kCurrentConfigVersion;
            LogConfig(Diagnostics::LogLevel::Warn,
                "Config version %d is newer than supported version %d; resetting to defaults.",
                fileVersion, kCurrentConfigVersion);
            migrationSaved = LoadHeroConfigOrMigrateUnlocked(HeroConfigPath(path), nullptr, &heroDocument);
            gSystemHeroFallback = MakeHeroPresetFromCurrentUnlocked();
            gSystemHeroFallbackReady = true;
            ApplyLoadedHeroPresetsUnlocked(heroId);
            ValidateUnlocked();
            DumpUnlocked(Diagnostics::LogLevel::Debug);
            return migrationSaved ? ConfigLoadResult::Loaded : ConfigLoadResult::MigrationSaveFailed;
        }

        const bool needsMigration = fileVersion < kCurrentConfigVersion;
        if (needsMigration) {
            LogConfig(Diagnostics::LogLevel::Warn,
                "Migrating config version %d to %d.",
                fileVersion, kCurrentConfigVersion);
        }
        config_version = kCurrentConfigVersion;

        LoadSystemConfigUnlocked(ini);
        if (hadOutputProfiles && KeyExists(ini, "KMBox", "OutputProfiles")) {
            V2::Output::ProfileConfig::Store decodedProfiles;
            if (!V2::Output::ProfileConfig::Decode(
                    ReadString(ini, "KMBox", "OutputProfiles", ""), decodedProfiles)) {
                auto& profiles = V2::Output::DeviceSettings::Profiles();
                profiles = previousOutputProfiles;
                profiles.projectedDeviceId = outputDeviceType;
                auto& selected = V2::Output::ProfileConfig::ForId(profiles, outputDeviceType);
                selected.preferredDeviceId = outputDeviceType;
                ApplyOutputDeviceProjection(selected);
                LogConfig(Diagnostics::LogLevel::Warn,
                    "Invalid OutputProfiles reload; preserved all previously valid device profiles.");
            }
        }
        if (needsMigration)
            ApplySystemConfigMigrationDefaultsUnlocked(fileVersion);
        migrationSaved = LoadHeroConfigOrMigrateUnlocked(HeroConfigPath(path), &ini, &heroDocument, true);
        gSystemHeroFallback = MakeHeroPresetFromCurrentUnlocked();
        gSystemHeroFallbackReady = true;
        ApplyLoadedHeroPresetsUnlocked(heroId);
        ValidateUnlocked();
        const bool migratedModes = heroDocument.IsNull() || ReadJsonInt(heroDocument, "version", 1) < 19;
        if ((needsMigration || migratedModes || gDefaultBehaviorModesChanged) && !SaveSystemConfigUnlocked(path)) migrationSaved = false;
        // Persist definitions first so a failed INI write cannot leave dangling Slot IDs.
        if (migrationSaved && gLastHeroConfigNeedsSave) {
            migrationSaved = SaveHeroPresetsUnlocked(HeroConfigPath(path));
            gLastHeroConfigNeedsSave = !migrationSaved;
        }
        DumpUnlocked(Diagnostics::LogLevel::Debug);

        LogConfig(Diagnostics::LogLevel::Info,
            "Loaded config for hero %s from %s.", heroName.c_str(), path.c_str());
        return migrationSaved ? ConfigLoadResult::Loaded : ConfigLoadResult::MigrationSaveFailed;
    }

    void LoadConfigForHero(const std::string& path, uint64_t heroId, uint64_t linkBase)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        if (heroId != 0 && !OW::GameData::IsKnownHeroId(heroId)) {
            LogConfig(Diagnostics::LogLevel::Warn, "Rejected unknown hero during profile switch.");
            return;
        }
        // Hero stores were loaded at startup/profile selection. A hero switch
        // must preserve unsaved system settings and edits to other heroes.
        ApplyHeroPresetUnlocked(gSystemHeroFallback);
        ApplyLoadedHeroPresetsUnlocked(heroId);
        LogConfig(Diagnostics::LogLevel::Info, "Selected hero %s from current config %s.",
                  HeroSectionName(heroId, linkBase).c_str(), path.c_str());
    }

    bool SaveConfig(const std::string& path)
    {
        std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
        BeginPersistenceOperation();
        std::string comparable;
        std::vector<IniWriteOp> iniOps;
        {
            std::lock_guard<std::mutex> lock(mutex);
            ScopedConfigAuthority authority;
            ValidateUnlocked();
            CaptureSystemOpsUnlocked(path, comparable, iniOps);
        }
        if (!WriteSystemConfigFromOps(path, iniOps))
            return false;
        LogConfig(Diagnostics::LogLevel::Info,
            "Saved system config to %s.", path.c_str());
        return true;
    }

    namespace {
        struct AllConfigSaveSnapshot {
            std::string path;
            std::string heroPath;
            std::string fallbackProfileName;
            std::string systemComparable;
            std::vector<IniWriteOp> iniOps;
            std::shared_ptr<const ConfigValues> configSnapshot;
            std::shared_ptr<const V2::HeroSettings::Store> heroSettings;
            uint64_t configVersion = 0;
            uint64_t profilesVersion = 0;
        };

        bool PrepareAllConfigSaveSnapshotLocked(const std::string& path, AllConfigSaveSnapshot& out)
        {
            const std::string heroPath = HeroConfigPath(path);
            {
                ScopedConfigAuthority authority(true);
                if (!HeroSaveAllowed(heroPath)) return false;
                ValidateUnlocked();
                CaptureSystemOpsUnlocked(path, out.systemComparable, out.iniOps);
                out.fallbackProfileName = configFileName;
                out.heroSettings = V2::HeroSettings::Snapshot();
                out.profilesVersion = predictionProfilesVersion.load(std::memory_order_acquire);
            }
            out.path = path;
            out.heroPath = heroPath;
            out.configSnapshot = EnsurePublishedSnapshotUnlocked();
            out.configVersion = configValuesVersion;
            return true;
        }

        bool WriteAllConfigSnapshotUnlockedIo(const AllConfigSaveSnapshot& snap,
                                              std::shared_ptr<const std::string>& outCompactHero)
        {
            if (!WriteSystemConfigFromOps(snap.path, snap.iniOps))
                return false;
            if (!SaveHeroPresetsFromSnapshot(
                    snap.heroPath,
                    snap.fallbackProfileName,
                    snap.configSnapshot,
                    snap.heroSettings,
                    &outCompactHero)) {
                PersistenceError() = "System settings saved; hero settings were not saved. " + PersistenceError();
                return false;
            }
            return true;
        }

        void CommitSavedAllConfigAutoSaveLocked(const AllConfigSaveSnapshot& snap,
                                                std::shared_ptr<const std::string> savedCompactHero)
        {
            if (heroDocumentCache.contents && savedCompactHero && *heroDocumentCache.contents == *savedCompactHero)
                savedCompactHero = heroDocumentCache.contents;
            if (configValuesVersion == snap.configVersion &&
                predictionProfilesVersion.load(std::memory_order_acquire) == snap.profilesVersion &&
                V2::HeroSettings::Snapshot() == snap.heroSettings) {
                heroDocumentCache = {
                    snap.path,
                    snap.configVersion,
                    snap.profilesVersion,
                    snap.heroSettings,
                    savedCompactHero
                };
            }
            if (autoSave.path == snap.path) {
                autoSave.saved = PersistedConfigContents{ snap.systemComparable, savedCompactHero };
                // Record the exact persisted snapshot as last observed so any concurrent INI or hero edit
                // made during disk I/O is detected on the next PollAutoSave with a fresh debounce window
                // (or flushed immediately when flush=true) without firing on a stale changedMs timestamp.
                autoSave.observed = autoSave.saved;
                autoSave.pending = false;
                autoSave.retryMs = 0;
            }
        }

        enum class AsyncSaveAttempt { Stale, Saved, Failed };

        AsyncSaveAttempt SaveAllConfigIfEpochMatches(const std::string& path, uint64_t expectedEpoch)
        {
            std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
            if ((expectedEpoch & 1u) != 0 ||
                asyncPersistenceEpoch.load(std::memory_order_acquire) != expectedEpoch) {
                return AsyncSaveAttempt::Stale;
            }
            BeginPersistenceOperation();
            AllConfigSaveSnapshot snap;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (asyncPersistenceEpoch.load(std::memory_order_acquire) != expectedEpoch)
                    return AsyncSaveAttempt::Stale;
                if (!PrepareAllConfigSaveSnapshotLocked(path, snap))
                    return AsyncSaveAttempt::Failed;
            }
            std::shared_ptr<const std::string> savedCompactHero;
            if (!WriteAllConfigSnapshotUnlockedIo(snap, savedCompactHero))
                return AsyncSaveAttempt::Failed;
            {
                std::lock_guard<std::mutex> lock(mutex);
                CommitSavedAllConfigAutoSaveLocked(snap, std::move(savedCompactHero));
            }
            return AsyncSaveAttempt::Saved;
        }

        AutoSaveResult PollAutoSaveInternal(const std::string& path,
                                            uint64_t nowMs,
                                            bool flush,
                                            const uint64_t* expectedEpoch)
        {
            std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
            if (expectedEpoch && ((*expectedEpoch & 1u) != 0 ||
                asyncPersistenceEpoch.load(std::memory_order_acquire) != *expectedEpoch)) {
                return AutoSaveResult::Idle;
            }
            const std::string heroPath = HeroConfigPath(path);

            AllConfigSaveSnapshot saveSnap;
            bool shouldSave = false;
            for (int attempt = 0; attempt < 2; ++attempt) {
                // Phase 1: briefly hold Config::mutex to capture comparable system text and decide
                // whether the hero JSON comparison cache must be rebuilt outside Config::mutex.
                std::string currentSystem;
                std::shared_ptr<const std::string> cachedHeroContents;
                std::shared_ptr<const ConfigValues> heroBuildSnapshot;
                std::shared_ptr<const V2::HeroSettings::Store> heroBuildSettings;
                std::string heroBuildFallbackName;
                uint64_t heroBuildConfigVersion = 0;
                uint64_t heroBuildProfilesVersion = 0;
                bool needsReset = false;
                bool needsHeroBuild = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    {
                        ScopedConfigAuthority authority(false);
                        if (!HeroSaveAllowed(heroPath)) return AutoSaveResult::Failed;
                        needsReset = (autoSave.path != path);
                        std::vector<IniWriteOp> unusedOps;
                        CaptureSystemOpsUnlocked(path, currentSystem, unusedOps);
                        heroBuildSettings = V2::HeroSettings::Snapshot();
                        heroBuildProfilesVersion = predictionProfilesVersion.load(std::memory_order_acquire);
                        heroBuildConfigVersion = configValuesVersion;
                        needsHeroBuild = needsReset || !heroDocumentCache.contents ||
                            heroDocumentCache.path != path ||
                            heroDocumentCache.configVersion != heroBuildConfigVersion ||
                            heroDocumentCache.predictionProfilesVersion != heroBuildProfilesVersion ||
                            heroDocumentCache.settings != heroBuildSettings;
                        if (needsHeroBuild) {
                            heroBuildFallbackName = configFileName;
                        } else {
                            cachedHeroContents = heroDocumentCache.contents;
                        }
                    }
                    if (needsHeroBuild)
                        heroBuildSnapshot = EnsurePublishedSnapshotUnlocked();
                }

                // Phase 2: build compact hero JSON outside Config::mutex so readers/UI never block.
                std::shared_ptr<const std::string> builtHeroContents;
                if (needsHeroBuild) {
                    rapidjson::Document doc = HeroPresetsDocumentFromSnapshot(
                        heroPath, heroBuildFallbackName, heroBuildSnapshot, heroBuildSettings);
                    builtHeroContents = SerializeCompactJsonDocument(doc);
                }

                // Phase 3: briefly hold Config::mutex to update observation state and capture save snapshot if due.
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    std::shared_ptr<const std::string> currentHeroContents;
                    if (needsHeroBuild) {
                        auto next = std::move(builtHeroContents);
                        if (heroDocumentCache.contents && *heroDocumentCache.contents == *next)
                            next = heroDocumentCache.contents;
                        heroDocumentCache = {
                            path,
                            heroBuildConfigVersion,
                            heroBuildProfilesVersion,
                            heroBuildSettings,
                            std::move(next)
                        };
#ifdef UNLEASHED_SELF_TESTS
                        ++autoSaveHeroDocumentBuilds;
#endif
                        currentHeroContents = heroDocumentCache.contents;
                        // Refresh system comparable state so INI edits made while Phase 2 serialized JSON
                        // are observed immediately (especially important when flush=true at shutdown).
                        std::vector<IniWriteOp> unusedOps;
                        ScopedConfigAuthority authority(false);
                        CaptureSystemOpsUnlocked(path, currentSystem, unusedOps);
                    } else {
                        currentHeroContents = std::move(cachedHeroContents);
                    }

                    PersistedConfigContents current{ std::move(currentSystem), std::move(currentHeroContents) };
                    if (autoSave.path != path) {
                        autoSave = {};
                        autoSave.path = path;
                        autoSave.observed = autoSave.saved = current;
                    }
                    if (current != autoSave.observed) {
                        autoSave.observed = current;
                        autoSave.pending = current != autoSave.saved;
                        autoSave.changedMs = nowMs;
                        autoSave.retryMs = 0;
                    }
                    if (flush && needsHeroBuild && !autoSave.pending && attempt == 0 &&
                        (configValuesVersion != heroBuildConfigVersion ||
                         predictionProfilesVersion.load(std::memory_order_acquire) != heroBuildProfilesVersion ||
                         V2::HeroSettings::Snapshot() != heroBuildSettings)) {
                        continue;
                    }
                    if (!autoSave.pending || (!flush &&
                        (nowMs - autoSave.changedMs < kAutoSaveDelayMs || nowMs < autoSave.retryMs))) {
                        return AutoSaveResult::Idle;
                    }
                    BeginPersistenceOperation();
                    if (!PrepareAllConfigSaveSnapshotLocked(path, saveSnap)) {
                        autoSave.retryMs = nowMs + kAutoSaveDelayMs;
                        LogConfig(Diagnostics::LogLevel::Warn, "Auto-save failed: %s", PersistenceError().c_str());
                        return AutoSaveResult::Failed;
                    }
                    shouldSave = true;
                    break;
                }
            }

            if (!shouldSave)
                return AutoSaveResult::Idle;

            // Phase 4: perform disk I/O completely outside Config::mutex.
            std::shared_ptr<const std::string> savedCompactHero;
            const bool saved = WriteAllConfigSnapshotUnlockedIo(saveSnap, savedCompactHero);

            // Phase 5: commit auto-save state under Config::mutex.
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (saved) {
                    CommitSavedAllConfigAutoSaveLocked(saveSnap, std::move(savedCompactHero));
                    return AutoSaveResult::Saved;
                }
                autoSave.retryMs = nowMs + kAutoSaveDelayMs;
            }
            LogConfig(Diagnostics::LogLevel::Warn, "Auto-save failed: %s", PersistenceError().c_str());
            return AutoSaveResult::Failed;
        }
    }

    bool SaveAllConfig(const std::string& path)
    {
        std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
        BeginPersistenceOperation();
        AllConfigSaveSnapshot snap;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!PrepareAllConfigSaveSnapshotLocked(path, snap))
                return false;
        }
        std::shared_ptr<const std::string> savedCompactHero;
        if (!WriteAllConfigSnapshotUnlockedIo(snap, savedCompactHero))
            return false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            CommitSavedAllConfigAutoSaveLocked(snap, std::move(savedCompactHero));
        }
        return true;
    }

    AutoSaveResult PollAutoSave(const std::string& path, uint64_t nowMs, bool flush)
    {
        return PollAutoSaveInternal(path, nowMs, flush, nullptr);
    }

    namespace {
        class AsyncConfigPersistenceWorker {
        public:
            ~AsyncConfigPersistenceWorker()
            {
                StopAndJoin();
            }

            void RequestAutoSavePoll(const std::string& path, uint64_t nowMs)
            {
                const uint64_t epoch = asyncPersistenceEpoch.load(std::memory_order_acquire);
                if ((epoch & 1u) != 0)
                    return;
                std::unique_lock<std::mutex> lock(workerMutex_);
                stopCv_.wait(lock, [this]() { return !stopping_; });
                if (asyncPersistenceEpoch.load(std::memory_order_acquire) != epoch)
                    return;
                pendingPoll_ = true;
                pendingPollPath_ = path;
                pendingPollNowMs_ = nowMs;
                pendingPollEpoch_ = epoch;
                EnsureStartedLocked();
                cv_.notify_one();
            }

            void RequestSaveAll(const std::string& path)
            {
                const uint64_t epoch = asyncPersistenceEpoch.load(std::memory_order_acquire);
                if ((epoch & 1u) != 0)
                    return;
                std::unique_lock<std::mutex> lock(workerMutex_);
                stopCv_.wait(lock, [this]() { return !stopping_; });
                if (asyncPersistenceEpoch.load(std::memory_order_acquire) != epoch)
                    return;
                pendingManualSave_ = true;
                pendingManualPath_ = path;
                pendingManualEpoch_ = epoch;
                EnsureStartedLocked();
                cv_.notify_one();
            }

            void InvalidateForLoad()
            {
                std::lock_guard<std::mutex> lock(workerMutex_);
                pendingPoll_ = false;
                pendingManualSave_ = false;
                hasCompletion_ = false;
                latestCompletion_ = {};
            }

            bool ConsumeCompletion(AsyncPersistenceCompletion& out)
            {
                std::lock_guard<std::mutex> lock(workerMutex_);
                if (!hasCompletion_)
                    return false;
                out = std::move(latestCompletion_);
                latestCompletion_ = {};
                hasCompletion_ = false;
                return true;
            }

            void StopAndJoin()
            {
                std::thread toJoin;
                {
                    std::unique_lock<std::mutex> lock(workerMutex_);
                    stopCv_.wait(lock, [this]() { return !stopping_; });
                    if (!worker_.joinable()) {
                        pendingPoll_ = false;
                        pendingManualSave_ = false;
                        return;
                    }
                    stopping_ = true;
                    ++activeGeneration_;
                    pendingPoll_ = false;
                    cv_.notify_all();
                    toJoin = std::move(worker_);
                }
                if (toJoin.joinable())
                    toJoin.join();
                {
                    std::lock_guard<std::mutex> lock(workerMutex_);
                    stopping_ = false;
                }
                stopCv_.notify_all();
            }

        private:
            void EnsureStartedLocked()
            {
                if (worker_.joinable())
                    return;
                const uint64_t myGen = activeGeneration_;
                worker_ = std::thread([this, myGen]() { WorkerLoop(myGen); });
            }

            void WorkerLoop(uint64_t myGen)
            {
                for (;;) {
                    bool doManual = false;
                    bool doPoll = false;
                    std::string path;
                    uint64_t nowMs = 0;
                    uint64_t jobEpoch = 0;
                    {
                        std::unique_lock<std::mutex> lock(workerMutex_);
                        cv_.wait(lock, [this, myGen]() {
                            return activeGeneration_ != myGen || pendingManualSave_ || pendingPoll_;
                        });
                        if (pendingManualSave_) {
                            doManual = true;
                            pendingManualSave_ = false;
                            path = pendingManualPath_;
                            jobEpoch = pendingManualEpoch_;
                        } else if (activeGeneration_ != myGen) {
                            break;
                        } else if (pendingPoll_) {
                            doPoll = true;
                            pendingPoll_ = false;
                            path = pendingPollPath_;
                            nowMs = pendingPollNowMs_;
                            jobEpoch = pendingPollEpoch_;
                        }
                    }

                    if (doManual) {
                        const AsyncSaveAttempt attempt = SaveAllConfigIfEpochMatches(path, jobEpoch);
                        if (attempt != AsyncSaveAttempt::Stale) {
                            const bool ok = (attempt == AsyncSaveAttempt::Saved);
                            const std::string err = ok ? std::string() : LastPersistenceError();
                            std::lock_guard<std::mutex> lock(workerMutex_);
                            if (asyncPersistenceEpoch.load(std::memory_order_acquire) == jobEpoch) {
                                latestCompletion_.result = ok ? AutoSaveResult::Saved : AutoSaveResult::Failed;
                                latestCompletion_.isManual = true;
                                latestCompletion_.error = err;
                                hasCompletion_ = true;
                            }
                        }
                    } else if (doPoll) {
                        const AutoSaveResult res = PollAutoSaveInternal(path, nowMs, false, &jobEpoch);
                        if (res != AutoSaveResult::Idle) {
                            const std::string err = (res == AutoSaveResult::Saved)
                                ? std::string()
                                : LastPersistenceError();
                            std::lock_guard<std::mutex> lock(workerMutex_);
                            // Do not overwrite an unconsumed manual completion or publish across a profile load.
                            if (asyncPersistenceEpoch.load(std::memory_order_acquire) == jobEpoch &&
                                (!hasCompletion_ || !latestCompletion_.isManual)) {
                                latestCompletion_.result = res;
                                latestCompletion_.isManual = false;
                                latestCompletion_.error = err;
                                hasCompletion_ = true;
                            }
                        }
                    }
                }
            }

            std::mutex workerMutex_;
            std::condition_variable cv_;
            std::condition_variable stopCv_;
            std::thread worker_;
            uint64_t activeGeneration_ = 0;
            bool stopping_ = false;
            bool pendingPoll_ = false;
            std::string pendingPollPath_;
            uint64_t pendingPollNowMs_ = 0;
            uint64_t pendingPollEpoch_ = 0;
            bool pendingManualSave_ = false;
            std::string pendingManualPath_;
            uint64_t pendingManualEpoch_ = 0;
            bool hasCompletion_ = false;
            AsyncPersistenceCompletion latestCompletion_;
        };

        AsyncConfigPersistenceWorker& AsyncPersistence()
        {
            static AsyncConfigPersistenceWorker worker;
            return worker;
        }
    }

    namespace Detail {
        void InvalidateAsyncPersistenceForLoad()
        {
            AsyncPersistence().InvalidateForLoad();
        }
    }

    void RequestAsyncAutoSavePoll(const std::string& path, uint64_t nowMs)
    {
        AsyncPersistence().RequestAutoSavePoll(path, nowMs);
    }

    void RequestAsyncSaveAllConfig(const std::string& path)
    {
        AsyncPersistence().RequestSaveAll(path);
    }

    bool ConsumeAsyncPersistenceCompletion(AsyncPersistenceCompletion& out)
    {
        return AsyncPersistence().ConsumeCompletion(out);
    }

    AutoSaveResult FlushAndShutdownAsyncPersistence(const std::string& path, uint64_t nowMs)
    {
        AsyncPersistence().StopAndJoin();
        return PollAutoSave(path, nowMs, true);
    }

    bool CreateConfigProfileFromCurrent(const std::string& path)
    {
        std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
        BeginPersistenceOperation();
        const size_t slash = path.find_last_of("\\/");
        if (!IsProfileFileName(path.substr(slash == std::string::npos ? 0 : slash + 1)))
            return PersistenceFailure(path, "Create profile name", ERROR_INVALID_NAME);
        const std::string heroPath = HeroConfigPath(path);
        if (GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesA(heroPath.c_str()) != INVALID_FILE_ATTRIBUTES)
            return PersistenceFailure(path, "Create profile: already exists", ERROR_ALREADY_EXISTS);

        AllConfigSaveSnapshot snap;
        {
            std::lock_guard<std::mutex> lock(mutex);
            {
                ScopedConfigAuthority authority;
                ValidateUnlocked();
                CaptureSystemOpsUnlocked(path, snap.systemComparable, snap.iniOps);
                snap.fallbackProfileName = configFileName;
                snap.heroSettings = V2::HeroSettings::Snapshot();
                snap.profilesVersion = predictionProfilesVersion.load(std::memory_order_acquire);
            }
            snap.path = path;
            snap.heroPath = heroPath;
            snap.configSnapshot = EnsurePublishedSnapshotUnlocked();
            snap.configVersion = configValuesVersion;
        }
        if (!WriteSystemConfigFromOps(path, snap.iniOps))
            return false;
        if (!SaveHeroPresetsFromSnapshot(heroPath, snap.fallbackProfileName, snap.configSnapshot, snap.heroSettings)) {
            // This operation owns only its newly created INI. Never remove a
            // source profile or a pre-existing hero sidecar on failure.
            DeleteFileA(path.c_str());
            return false;
        }
        return true;
    }

    std::string LastPersistenceError()
    {
        return PersistenceError();
    }

    namespace Detail {
        constexpr const char* kAppStateFile = "app-state.ini";

        bool IsProfileFileName(const std::string& name)
        {
            if (name.size() < 5 || name.find_first_of("\\/:<>\"|?*") != std::string::npos)
                return false;
            for (unsigned char ch : name)
                if (ch < 32) return false;
            std::string lowered = name;
            std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            return lowered != kAppStateFile && lowered.substr(lowered.size() - 4) == ".ini";
        }
    }

    bool InitializeActiveConfigProfile(const std::string& requestedDirectory)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        BeginPersistenceOperation();
        const std::string directory = requestedDirectory.empty() ? ConfigDirectoryPath() : requestedDirectory;
        IniFile state;
        std::string selected;
        if (LoadIniFile(JoinPathRaw(directory, kAppStateFile), state))
            state.TryGet("Application", "activeProfile", selected);
        if (!IsProfileFileName(selected) || !PathIsRegularFile(JoinPathRaw(directory, selected)))
            selected = "config.ini";
        configFileName = selected;
        lastConfigProfile = selected;
        return true;
    }

    bool PersistActiveConfigProfile(const std::string& profileName, const std::string& requestedDirectory)
    {
        std::lock_guard<std::mutex> ioLock(persistenceIoMutex);
        BeginPersistenceOperation();
        const std::string directory = requestedDirectory.empty() ? ConfigDirectoryPath() : requestedDirectory;
        if (!IsProfileFileName(profileName) || !PathIsRegularFile(JoinPathRaw(directory, profileName)))
            return PersistenceFailure(profileName, "Select existing profile", ERROR_INVALID_NAME);
        const std::string path = JoinPathRaw(directory, kAppStateFile);
        const std::string contents = "[Application]\r\nactiveProfile=" + profileName + "\r\n";
        if (!WriteAtomicBytes(path, contents.data(), contents.size()))
            return false;
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        lastConfigProfile = profileName;
        return true;
    }

    bool AimBehaviorPresetInUse(int id) {
        std::lock_guard<std::mutex> lock(mutex);ScopedConfigAuthority authority(false);
        if (const auto* mode = FindAimBehaviorPreset(id); mode && mode->defaultBehavior >= 0) return true;
        if(aimBehaviorPresetId==id || gSystemHeroFallback.aimBehaviorPresetId==id) return true;
        for(const auto& [hero,slots]:heroAimPresets) for(const auto& slot:slots)
            if(slot.present && slot.preset.aimBehaviorPresetId==id) return true;
        for(const auto& [hero,skills]:heroSkillPresets) for(const auto& [key,skill]:skills)
            if(skill.tracking.aimBehaviorPresetId==id) return true;
        return false;
    }
    void RefreshBehaviorModeSlots() {
        std::lock_guard<std::mutex> lock(mutex);ScopedConfigAuthority authority;
        for(auto& [hero,slots]:heroAimPresets) for(auto& slot:slots)
            if(slot.present) slot.preset=ValidateHeroPresetValueForHero(hero,slot.preset);
        ResolveHeroBehaviorMode(gSystemHeroFallback);
    }

    void NormalizeOutputPorts()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        ClampSetting("kmboxPort", outputPort, V2::Output::KmBoxNetConfig::kMinimumCommandPort,
            V2::Output::KmBoxNetConfig::kMaximumCommandPort, kDefaultOutputPort);
        NormalizeOutputPortsUnlocked("runtime");
    }

    ConfigLoadResult LoadConfig(const std::string& path)
    {
        const OW::c_entity localSnapshot = OW::SnapshotLocalEntity();
        return LoadFullConfigForHero(path, localSnapshot.HeroID, localSnapshot.LinkBase);
    }

#ifdef UNLEASHED_SELF_TESTS
#include "ConfigPersistenceSelfTest.inl"
#endif

}} // namespace OW::Config

namespace OW { namespace Config {

        void ApplyLocalHeroAimPreset(const HeroPreset& rawPreset)
        {
            const HeroPreset preset = ValidateHeroPresetValue(rawPreset);
            PopulateSlotTargetRulesFromPreset(slotTargetRules, preset, preset.ignoreInvisible);
            View_aimModeState()={true,static_cast<const AimBehaviorTuning&>(preset),preset.aimPlan.motion,preset.behaviorConfigs};
            View_Fov() = preset.fov;
            View_aimbotFovMode() = preset.fovMode;
            View_aimbotDynamicFovPresetId() = preset.dynamicFovPresetId;
            View_Smooth() = preset.smooth;
            View_Tracking_smooth() = preset.smooth;
            View_Flick_smooth() = preset.smooth;
            View_Bone() = NormalizeAimBone(preset.bone);
            View_autobone() = preset.autoBone;
            View_aimbotBoneMask() = preset.aimBoneMask;
            View_hitbox() = preset.hitbox;
            View_Prediction() = true;
            View_aimbotPredictionMode() = 0;
            View_aimbotPredictFovEntry() = preset.predictFovEntry;
            View_aimbotFovEntryPredictionMs() = preset.fovEntryPredictionMs;
            View_aimbotFovEntryMaxOutsideDeg() = preset.fovEntryMaxOutsideDeg;
            View_aimbotPriority() = preset.priority;
            View_aimPlan() = preset.aimPlan;
            View_aimbotTeam() = preset.targetTeam;
            View_aimbotAttack() = preset.trigger.action;
            View_aimBehavior() = preset.aimBehavior;
            View_aimBehaviorPresetId() = preset.aimBehaviorPresetId;
            View_aim_key() = preset.key;
            View_aimbotAutoshot() = preset.autoshot;
            View_aimbotKeepFiring() = preset.keepFiring;
            View_aimbotRequireActionHeld() = preset.requireActionHeld;
            View_aimbotFirePolicy() = preset.firePolicy;
            View_aimbotMaxHead() = preset.maxHeadDistance;
            View_aimbotStickiness() = preset.stickiness;
            View_aimbotPitchScale() = preset.pitchScale;
            View_aimbotMaxAim() = preset.maxAimTime;
            View_aimbotMinCharge() = preset.minCharge;
            View_aimbotMaxCharge() = preset.maxCharge;
            View_aimbotIgnoreInvisible() = preset.ignoreInvisible;
            View_aimbotContourEnabled() = preset.contourEnabled;
            View_aimbotTrace() = preset.traceCondition;
            View_aimbotUnlock() = preset.unlockCondition;
            View_aimbotLockTime() = preset.lockTime;
            View_aimbotMaxDist() = preset.maxDistance;
            View_aimbotMinDist() = preset.minDistance;
            View_aimbotTrackingDeadzone() = preset.trackingDeadzone;
            View_aimbotFlickShotClampMs() = preset.flickShotClampMs;
            View_aimbotFlickPostFireDelayMs() = preset.flickPostFireDelayMs;
            View_aimbotMagneticShotIntervalMs() = preset.magneticShotIntervalMs;
            View_aimbotMagneticPostFirePauseMs() = preset.magneticPostFirePauseMs;
            View_aimbotMagneticRecoveryMs() = preset.magneticRecoveryMs;
            View_aimbotMagneticPostFireYawScale() = preset.magneticPostFireYawScale;
            View_aimbotMagneticPostFirePitchScale() = preset.magneticPostFirePitchScale;
            View_aimbotMagneticPreFireBoostWindowMs() = preset.magneticPreFireBoostWindowMs;
            View_aimbotMagneticPreFireBoostScale() = preset.magneticPreFireBoostScale;
            View_aimbotFlickTrajectoryWait() = preset.flickTrajectoryWait;
            View_aimbotFlickTrajectoryWaitMs() = preset.flickTrajectoryWaitMs;
            View_aimbotFlickTrajectoryApexWindowMs() = preset.flickTrajectoryApexWindowMs;
            View_aimbotFlick2ndTriggerGate() = preset.flick2ndTriggerGate;
            View_aimbotFlick2ndBoxPadding() = preset.flick2ndBoxPadding;
            View_aimbotFlick2ndInnerRadius() = preset.flick2ndInnerRadius;
            View_aimbotFlick2ndInnerSmoothScale() = preset.flick2ndInnerSmoothScale;
            View_aimbotFlick2ndInnerMethod() = preset.flick2ndInnerMethod;
            View_Tracking() = IsTrackingBehavior(preset.aimBehavior); View_Flick() = !View_Tracking();
        }

        void ApplyLocalHeroTriggerPreset(const HeroPreset& rawPreset)
        {
            const HeroPreset preset = ValidateHeroPresetValue(rawPreset);
            PopulateSlotTargetRulesFromPreset(slotTargetRules, preset, preset.trigger.ignoreInvisible);
            View_aimPlan() = {};
            View_aimPlan().selection = preset.aimPlan.selection;
            View_triggerbot() = preset.trigger.enabled;
            View_aimbotAttack() = preset.trigger.action;
            View_triggerbotMode() = preset.trigger.mode;
            View_triggerbotKey() = preset.trigger.key;

            View_triggerbotShotInterval() = preset.trigger.shotInterval;
            View_triggerbotChargeAware() = preset.trigger.chargeAware;
            View_triggerbotMinCharge() = preset.trigger.minCharge;
            View_triggerbotMaxCharge() = preset.trigger.maxCharge;
            View_triggerbotDisableWhileReloading() = preset.trigger.disableWhileReloading;
            View_triggerbotIgnoreInvisible() = preset.trigger.ignoreInvisible;
            View_triggerbotBoneMask() = preset.trigger.boneMask;
            View_triggerbot2() = false;

            View_hitbox() = preset.hitbox;
            View_Prediction() = true;
            View_aimbotPredictionMode() = 0;
            View_aimbotTeam() = preset.targetTeam;
            View_aimBehavior() = kAimBehaviorTracking;
            View_aimbotFlick2ndTriggerGate() = false;
            View_aimbotMinDist() = 0.0f;
            View_aimbotMaxDist() = 0.0f;
        }

}}

#ifdef UNLEASHED_SELF_TESTS
#include "ConfigConcurrencySelfTest.inl"
#endif
