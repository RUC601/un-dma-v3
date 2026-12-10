#include "output/DeviceRegistry.hpp"
#ifndef _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#define _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#endif

#include "Utils/Config.hpp"
#include "config/FileTransaction.hpp"
#include "config/ContourSettings.hpp"
#include "vision/ContourDetection.hpp"
#include "config/AimPlanJson.hpp"
#include "config/BehaviorPresetJson.hpp"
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
        const std::string directory = JoinPathRaw(ExecutableDirectoryPath(), "config_remake");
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

    std::string BehaviorPresetsPath(const std::string& configPath)
    {
        const size_t slash = configPath.find_last_of("\\/");
        if (slash == std::string::npos)
            return JoinPathRaw(ConfigDirectoryPath(), "behavior_presets.json");
        return JoinPathRaw(configPath.substr(0, slash), "behavior_presets.json");
    }

    std::string BehaviorPresetsPath()
    {
        return JoinPathRaw(ConfigDirectoryPath(), "behavior_presets.json");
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
        // Version 21 records the Action Profile / Fire Policy and shared
        // Prediction Profile normalization.  Loading an older sidecar marks
        // it for the normal save path so legacy booleans are projected back
        // from the new runtime sources.
        constexpr int kCurrentHeroConfigVersion = 21;
        constexpr int kHeroFovAnglesStoredAsHalfAnglesVersion = 2;
        constexpr int kHeroAimBehaviorSemanticsVersion = 3;
        constexpr int kAsheKoiComboVersion = 20;
        constexpr const char* kMetaSection = "Meta";
        constexpr const char* kVersionKey = "config_version";
        constexpr const char* kRemakeSchemaVersionKey = "remake_schema_version";
        constexpr const char* kAimbotSection = "Aimbot";
        constexpr const char* kAimMethodSection = "AimMethod";
        constexpr int kMaxAimCustomPresets = 64;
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

        DynamicFovPreset ValidateDynamicFovPresetForConfig(DynamicFovPreset preset, int fallbackIndex = -1)
        {
            preset.name = NormalizeAimPresetName(preset.name, "Dynamic FOV", fallbackIndex);
            return ValidateDynamicFovPresetValue(preset, fallbackIndex);
        }

        template <typename Preset>
        int NextCustomPresetId(const std::vector<Preset>& presets)
        {
            int nextId = 1;
            for (const Preset& preset : presets)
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
            { OW::eHero::HERO_HUDSON,       "Hudson",       nullptr,          nullptr },
            { OW::eHero::HERO_DMON,         "DMon",         "D.Mon",          nullptr },
            { OW::eHero::HERO_DOMINA,       "Domina",       nullptr,          nullptr },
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
        std::atomic<int> gSystemHeroFallbackPresetId{ -1 };
        void SyncSystemHeroFallbackPresetIdUnlocked() noexcept {
            gSystemHeroFallbackPresetId.store(
                gSystemHeroFallbackReady ? gSystemHeroFallback.behaviorRef.presetId : -1,
                std::memory_order_release);
        }
        TriggerPreset ValidateTriggerPresetValue(TriggerPreset preset);
        HeroPreset ValidateHeroPresetValue(HeroPreset preset);

        HeroPreset ValidateHeroPresetValueForHero(uint64_t heroId, HeroPreset preset);
        bool gLastHeroConfigNeedsSave = false;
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
            int mode = 0;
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

        DocumentedTriggerSlotSpec AlwaysTriggerSlot(const char* name, int action)
        {
            DocumentedTriggerSlotSpec spec = TriggerSlot(
                name,
                action,
                OW::Labels::kAimActivationKeyNoneIndex,
                true);
            spec.mode = 2;
            return spec;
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
            case static_cast<uint64_t>(OW::eHero::HERO_KIRIKO):
                return {
                    AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse),
                    AimSlot("Secondary Flick", kActionSecondary, kAimBehaviorFlick, kKeyMouse5),
                };
            case static_cast<uint64_t>(OW::eHero::HERO_ANRAN):
                return {
                    AimSlot("Primary Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5),
                    AimSlot("Secondary Tracking", kActionSecondary, kAimBehaviorTracking, kKeyRightMouse),
                };
            case static_cast<uint64_t>(OW::eHero::HERO_VENDETTA):
                return { AimSlot("Secondary Flick", kActionSecondary, kAimBehaviorFlick, kKeyMouse5) };
            case static_cast<uint64_t>(OW::eHero::HERO_SHION):
                return {
                    AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse),
                    AimSlot("Secondary Flick", kActionSecondary, kAimBehaviorFlick, kKeyMouse5),
                };
            case static_cast<uint64_t>(OW::eHero::HERO_MIZUKI):
            case static_cast<uint64_t>(OW::eHero::HERO_DOCTRINE):
            case static_cast<uint64_t>(OW::eHero::HERO_HUDSON):
                return { AimSlot("Primary Flick", kActionPrimary, kAimBehaviorFlick, kKeyMouse5) };
            case static_cast<uint64_t>(OW::eHero::HERO_DOMINA):
            case static_cast<uint64_t>(OW::eHero::HERO_DMON):
                return { AimSlot("Primary Tracking", kActionPrimary, kAimBehaviorTracking, kKeyLeftMouse) };
            default:
                return {};
            }
        }

        std::vector<DocumentedTriggerSlotSpec> DocumentedTriggerSlotSpecs(uint64_t heroId)
        {
            switch (heroId) {
            case static_cast<uint64_t>(OW::eHero::HERO_KIRIKO):
            case static_cast<uint64_t>(OW::eHero::HERO_VENDETTA):
            case static_cast<uint64_t>(OW::eHero::HERO_SHION):
                return { AlwaysTriggerSlot("Secondary Trigger", kActionSecondary) };
            case static_cast<uint64_t>(OW::eHero::HERO_ANRAN):
            case static_cast<uint64_t>(OW::eHero::HERO_MIZUKI):
            case static_cast<uint64_t>(OW::eHero::HERO_DOCTRINE):
            case static_cast<uint64_t>(OW::eHero::HERO_HUDSON):
                return { AlwaysTriggerSlot("Primary Trigger", kActionPrimary) };
            case static_cast<uint64_t>(OW::eHero::HERO_DOMINA):
            case static_cast<uint64_t>(OW::eHero::HERO_DMON):
                return { DisabledTriggerSlot() };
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

        int DefaultBehaviorPresetIdForDocumentedSpec(OW::Remake::BehaviorKind behaviorKind,
                                                     int specFirePolicy)
        {
            if (specFirePolicy == static_cast<int>(OW::FirePolicyType::ManualOnly)) {
                if (behaviorKind == OW::Remake::BehaviorKind::Flick)
                    return OW::Remake::kBuiltInPresetSkillProjectile;
                if (behaviorKind == OW::Remake::BehaviorKind::Tracking)
                    return OW::Remake::kBuiltInPresetSequenceCombo;
            }
            return OW::Remake::DefaultBehaviorPresetIdForBehavior(behaviorKind);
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
            const auto behaviorKind = OW::Remake::BehaviorKindFromLegacyIndex(preset.aimBehavior);
            preset.behaviorRef.presetId = DefaultBehaviorPresetIdForDocumentedSpec(
                behaviorKind,
                spec.firePolicy);
            ProjectBehaviorPresetToHeroPreset(preset);
            preset.requireActionHeld = spec.requireActionHeld;
            preset.targetTeam = spec.targetTeam;
            if (spec.minDistance >= 0.0f)
                preset.minDistance = spec.minDistance;
            if (spec.maxDistance >= 0.0f)
                preset.maxDistance = spec.maxDistance;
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
            preset.trigger.mode = std::clamp(spec.mode, 0, 2);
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
            preset.delayMinMs = std::clamp(
                std::isfinite(preset.delayMinMs) ? preset.delayMinMs : 0.0f, 0.0f, 200.0f);
            preset.delayMaxMs = std::clamp(
                std::isfinite(preset.delayMaxMs) ? preset.delayMaxMs : 0.0f, preset.delayMinMs, 200.0f);
            preset.clickHoldMaxMs = std::clamp(
                std::isfinite(preset.clickHoldMaxMs) ? preset.clickHoldMaxMs : 36.0f, 16.0f, 80.0f);
            preset.headIntentMaxWaitMs = std::clamp(
                std::isfinite(preset.headIntentMaxWaitMs) ? preset.headIntentMaxWaitMs : 40.0f, 15.0f, 70.0f);
            preset.maxSweepSpeedDegPerSec = std::clamp(
                std::isfinite(preset.maxSweepSpeedDegPerSec) ? preset.maxSweepSpeedDegPerSec : 450.0f, 100.0f, 1000.0f);
            return preset;
        }

        GhostPreset ValidateGhostPresetValue(GhostPreset preset)
        {
            const auto clampF = [](float v, float def, float lo, float hi) {
                return std::clamp(std::isfinite(v) ? v : def, lo, hi);
            };
            preset.mode = std::clamp(preset.mode, 0, 2);
            preset.key = std::clamp(preset.key, 0, MaxAimActivationKeyIndex());
            if (preset.mode == 2)
                preset.key = OW::Labels::kAimActivationKeyNoneIndex;
            preset.minYawGain = clampF(preset.minYawGain, 0.55f, 0.20f, 1.00f);
            preset.minPitchGain = clampF(preset.minPitchGain, 0.70f, 0.20f, 1.00f);
            preset.innerRadiusScale = clampF(preset.innerRadiusScale, 1.0f, 0.50f, 1.50f);
            preset.outerRadiusScale = clampF(
                preset.outerRadiusScale, 2.2f, (std::max)(1.20f, preset.innerRadiusScale + 0.20f), 4.00f);
            preset.gainSmoothEnterMs = clampF(preset.gainSmoothEnterMs, 12.0f, 2.0f, 60.0f);
            preset.gainSmoothExitMs = clampF(preset.gainSmoothExitMs, 25.0f, 5.0f, 100.0f);
            if (!std::isfinite(preset.escapeSpeedStartDeg) || preset.escapeSpeedStartDeg <= 0.0f) {
                preset.escapeSpeedStartDeg = 0.0f;
                preset.escapeSpeedFullDeg = clampF(preset.escapeSpeedFullDeg, 460.0f, 120.0f, 1200.0f);
            } else {
                preset.escapeSpeedStartDeg = std::clamp(preset.escapeSpeedStartDeg, 80.0f, 900.0f);
                preset.escapeSpeedFullDeg = clampF(
                    preset.escapeSpeedFullDeg,
                    (std::max)(460.0f, preset.escapeSpeedStartDeg + 40.0f),
                    preset.escapeSpeedStartDeg + 40.0f,
                    1200.0f);
            }
            if (!std::isfinite(preset.lowSpeedReleaseGain) || preset.lowSpeedReleaseGain <= 0.0f) {
                preset.lowSpeedReleaseGain = 0.0f;
            } else {
                preset.lowSpeedReleaseGain = std::clamp(preset.lowSpeedReleaseGain, 0.50f, 1.00f);
            }
            preset.lowSpeedCutoffDeg = clampF(preset.lowSpeedCutoffDeg, 22.0f, 5.0f, 80.0f);
            if (!std::isfinite(preset.exitDirectionGain) || preset.exitDirectionGain <= 0.0f) {
                preset.exitDirectionGain = 0.0f;
            } else {
                preset.exitDirectionGain = std::clamp(preset.exitDirectionGain, 0.50f, 1.00f);
            }
            preset.boneMask = NormalizeTriggerBoneMask(preset.boneMask);
            preset.targetTeam = std::clamp(preset.targetTeam, 0, 2);
            preset.maxDistance = clampF(preset.maxDistance, 100.0f, 5.0f, 250.0f);
            preset.detectionScale = clampF(preset.detectionScale, 100.0f, 50.0f, 200.0f);
            return preset;
        }

        void ValidateHeroGhostPresetsUnlocked()
        {
            systemGhostPreset = ValidateGhostPresetValue(systemGhostPreset);
            for (auto it = heroGhostPresets.begin(); it != heroGhostPresets.end(); ) {
                if (it->first == 0) {
                    it = heroGhostPresets.erase(it);
                } else {
                    it->second = ValidateGhostPresetValue(it->second);
                    ++it;
                }
            }
        }

        inline float ClampFinite(float v, float def, float lo, float hi)
        {
            return std::clamp(std::isfinite(v) ? v : def, lo, hi);
        }

        HeroPreset ValidateHeroPresetValue(HeroPreset preset)
        {
            preset.fov = ClampFovDeg(std::isfinite(preset.fov) ? preset.fov : kDefaultFovDeg);
            preset.fovMode = ClampFovMode(preset.fovMode);
            preset.dynamicFovPresetId = preset.fovMode == kFovModeDynamicPreset ? ClampDynamicFovPresetId(preset.dynamicFovPresetId) : -1;
            if (preset.fovMode == kFovModeDynamicPreset && preset.dynamicFovPresetId < 0) preset.fovMode = kFovModeFixed;
            preset.smooth = ClampFinite(preset.smooth, 100.0f, 0.0f, 300.0f);
            preset.bone = NormalizeAimBone(preset.bone);
            preset.aimBoneMask = NormalizeSkeletonBoneMask(preset.aimBoneMask);
            preset.boneSelectionMode = std::clamp(preset.boneSelectionMode, 0, 2);
            preset.preferredBone = NormalizeAimBone(preset.preferredBone);
            preset.aimPriority = static_cast<int>(ClampAimPriority(preset.aimPriority));
            preset.hitAcceptance = static_cast<int>(ClampHitAcceptance(preset.hitAcceptance));
            preset.barrierPolicy = static_cast<int>(ClampBarrierPolicy(preset.barrierPolicy));
            preset.roleUtilityMode = static_cast<int>(ClampRoleUtilityMode(preset.roleUtilityMode));
            preset.hitbox = ClampHitboxScalePercent(std::isfinite(preset.hitbox) ? preset.hitbox : kDefaultHitboxScalePercent);
            preset.aimMode = std::clamp(preset.aimMode, 0, 1);
            if (preset.aimMode == 1 && preset.aimBehavior == 0) preset.aimBehavior = kAimBehaviorFlick;
            preset.aimBehavior = ClampAimBehaviorIndex(preset.aimBehavior);
            OW::Remake::NormalizeBehaviorPresetRef(preset.behaviorRef);
            {
                ScopedConfigRead configRead;
                if (!FindBehaviorPreset(preset.behaviorRef.presetId)) {
                    preset.behaviorRef.presetId = OW::Remake::DefaultBehaviorPresetIdForBehavior(
                        OW::Remake::BehaviorKindFromLegacyIndex(preset.aimBehavior));
                }
            }
            preset.trackingMinCharge = ClampFinite(preset.trackingMinCharge, 0.0f, 0.0f, 150.0f);
            preset.trackingChargeFallbackMs = ClampFinite(preset.trackingChargeFallbackMs, 0.0f, 0.0f, 10000.0f);
            preset.aimMode = IsTrackingBehavior(preset.aimBehavior) ? 0 : 1;
            preset.key = std::clamp(preset.key, 0, MaxAimActivationKeyIndex());
            preset.requireActionHeld = false;
            preset.predictionMode = 0;
            preset.predictionAlgorithm = OW::ClampPredictionAlgorithm(preset.predictionAlgorithm);
            preset.prediction = true;
            preset.fovEntryPredictionMs = ClampFovEntryPredictionMs(std::isfinite(preset.fovEntryPredictionMs) ? preset.fovEntryPredictionMs : 60.0f);
            preset.fovEntryMaxOutsideDeg = ClampFovEntryMaxOutsideDeg(std::isfinite(preset.fovEntryMaxOutsideDeg) ? preset.fovEntryMaxOutsideDeg : 1.5f);
            preset.firePolicy = std::clamp(preset.firePolicy, 0, 6);
            DeriveLegacyFireFlagsFromPolicy(preset.firePolicy, preset.keepFiring, preset.autoshot);
            preset.maxHeadDistance = ClampFinite(preset.maxHeadDistance, 100.0f, 0.0f, 500.0f);
            preset.stickiness = ClampFinite(preset.stickiness, 100.0f, 0.0f, 100.0f);
            preset.pitchScale = ClampFinite(preset.pitchScale, 1.0f, 0.1f, 3.0f);
            preset.priority = std::clamp(preset.priority, 0, 3);
            AimPlan::Normalize(preset.aimPlan);
            auto unknown = [](uint64_t h) { return !GameData::IsKnownHeroId(h); };
            std::erase_if(preset.aimPlan.selection.heroes, unknown);
            for (auto& rule : preset.aimPlan.selection.onlyRules) std::erase_if(rule.heroes, unknown);
            for (auto& rule : preset.aimPlan.selection.preferRules) std::erase_if(rule.heroes, unknown);
            for (auto& group : preset.aimPlan.groups) std::erase_if(group.heroes, unknown);
            preset.allyKey = std::clamp(preset.allyKey, 0, OW::Labels::AimActivationKeyCount() - 1);
            preset.allyHealthMaxPercent = ClampFinite(preset.allyHealthMaxPercent, 100.f, 0.f, 100.f);
            preset.allyBoneMask = NormalizeSkeletonBoneMask(preset.allyBoneMask);
            preset.targetTeam = std::clamp(preset.targetTeam, 0, 2);
            preset.maxAimTime = ClampFinite(preset.maxAimTime, 100.0f, 0.0f, 100.0f);
            preset.minCharge = ClampFinite(preset.minCharge, 5.0f, 0.0f, 150.0f);
            preset.maxCharge = ClampFinite(preset.maxCharge, 100.0f, preset.minCharge, 150.0f);
            preset.traceCondition = std::clamp(preset.traceCondition, 0, 2);
            preset.unlockCondition = std::clamp(preset.unlockCondition, 0, 2);
            preset.lockTime = ClampFinite(preset.lockTime, 20.0f, 0.0f, 5000.0f);
            preset.maxDistance = ClampFinite(preset.maxDistance, 100.0f, 0.0f, 500.0f);
            preset.minDistance = ClampFinite(preset.minDistance, 0.0f, 0.0f, 500.0f);
            preset.maxTargetSpeedMps = ClampFinite(preset.maxTargetSpeedMps, 0.0f, 0.0f, 250.0f);
            preset.trackingDeadzone = ClampTrackingDeadzonePixels(std::isfinite(preset.trackingDeadzone) ? preset.trackingDeadzone : 0.0f);
            preset.flickShotClampMs = ClampFlickShotClampMs(std::isfinite(preset.flickShotClampMs) ? preset.flickShotClampMs : 0.0f);
            preset.flickPostFireDelayMs = ClampFlickPostFireDelayMs(std::isfinite(preset.flickPostFireDelayMs) ? preset.flickPostFireDelayMs : 0.0f);
            preset.magneticShotIntervalMs = ClampMagneticShotIntervalMs(std::isfinite(preset.magneticShotIntervalMs) ? preset.magneticShotIntervalMs : 0.0f);
            preset.magneticPostFirePauseMs = ClampMagneticTimingMs(std::isfinite(preset.magneticPostFirePauseMs) ? preset.magneticPostFirePauseMs : 35.0f, 35.0f);
            preset.magneticRecoveryMs = ClampMagneticTimingMs(std::isfinite(preset.magneticRecoveryMs) ? preset.magneticRecoveryMs : 90.0f, 90.0f);
            preset.magneticPostFireYawScale = ClampMagneticAxisScale(std::isfinite(preset.magneticPostFireYawScale) ? preset.magneticPostFireYawScale : 0.35f, 0.35f);
            preset.magneticPostFirePitchScale = ClampMagneticAxisScale(std::isfinite(preset.magneticPostFirePitchScale) ? preset.magneticPostFirePitchScale : 0.0f, 0.0f);
            preset.magneticPreFireBoostWindowMs = ClampMagneticTimingMs(std::isfinite(preset.magneticPreFireBoostWindowMs) ? preset.magneticPreFireBoostWindowMs : 45.0f, 45.0f);
            preset.magneticPreFireBoostScale = ClampMagneticBoostScale(std::isfinite(preset.magneticPreFireBoostScale) ? preset.magneticPreFireBoostScale : 1.35f);
            preset.flick2ndBoxPadding = ClampFinite(preset.flick2ndBoxPadding, 8.0f, 0.0f, 80.0f);
            preset.flick2ndInnerRadius = ClampFinite(preset.flick2ndInnerRadius, 34.0f, 0.0f, 250.0f);
            preset.flick2ndInnerSmoothScale = ClampFinite(preset.flick2ndInnerSmoothScale, 0.55f, 0.1f, 1.0f);
            preset.flick2ndInnerMethod = ClampAimMethodOverride(preset.flick2ndInnerMethod);
            preset.trigger = ValidateTriggerPresetValue(preset.trigger);
            NormalizeBehaviorTuning(preset);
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
            }
            preset.trigger.action = NormalizeHeroWeaponAction(heroId, preset.trigger.action);
            if(migrate && heroId!=eHero::HERO_HANJO && UsesFlickFireControls(preset.aimBehavior)) {
                const auto* weapon=OW::ResolveWeaponSpec(heroId,preset.trigger.action);
                if(weapon && weapon->firePolicy.type==OW::FirePolicyType::ChargeRelease) {
                    preset.releaseToFire=true;preset.autoCharge=false;preset.chargeFallbackMs=0;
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

        HeroSkillSettings ValidateHeroSkillSettingsValue(HeroSkillSettings s)
        {
            if (s.meleeHealthMode < kMeleeAnyHealth || s.meleeHealthMode > kMeleeHealthAbsolute)
                s.meleeHealthMode = kMeleeHealthAbsolute;
            s.key = std::clamp(s.key, 0, MaxActivationKeyIndex());
            s.skillKey = s.skillKey < 0 ? s.key : std::clamp(s.skillKey, 0, MaxActivationKeyIndex());
            s.healthThreshold = ClampFinite(s.healthThreshold, 50.0f, 0.0f, 500.0f);
            s.enemyHealthThreshold = ClampFinite(s.enemyHealthThreshold, 50.0f, 0.0f, 500.0f);
            s.allyHealthThreshold = ClampFinite(s.allyHealthThreshold, 50.0f, 0.0f, 500.0f);
            s.distance = ClampFinite(s.distance, 30.0f, 0.0f, 100.0f);
            s.mode = std::clamp(s.mode, 0, 2);
            s.cooldown = ClampFinite(s.cooldown, 0.0f, 0.0f, 60.0f);
            s.prediction = true;
            s.predictionAlgorithm = OW::ClampPredictionAlgorithm(s.predictionAlgorithm);
            s.minTargets = std::clamp(s.minTargets, 1, 8);
            s.radius = ClampFinite(s.radius, 0.0f, 0.0f, 30.0f);
            s.meleeRadius = ClampFinite(s.meleeRadius, 0.35f, 0.0f, 2.0f);
            s.meleeHealthPercent = ClampFinite(s.meleeHealthPercent, 50.0f, 0.0f, 100.0f);
            if (s.sequenceSteps.size() > static_cast<size_t>(kMaxHeroSkillSequenceSteps))
                s.sequenceSteps.resize(static_cast<size_t>(kMaxHeroSkillSequenceSteps));
            for (HeroSkillSequenceStep& step : s.sequenceSteps) {
                step.buttonMask = std::clamp(step.buttonMask, 0, 7);
                step.durationMs = std::clamp(step.durationMs, 0, 1000);
                step.speedScale = ClampFinite(step.speedScale, 1.0f, 0.5f, 2.0f);
                step.jitterMs = std::clamp(step.jitterMs, 0, 50);
            }
            OW::Remake::NormalizeBehaviorPresetRef(s.tracking.behaviorRef);
            {
                ScopedConfigRead configRead;
                if (!FindBehaviorPreset(s.tracking.behaviorRef.presetId)) {
                    s.tracking.behaviorRef.presetId = OW::Remake::kBuiltInPresetSkillProjectile;
                }
            }
            s.tracking.fov = ClampFovDeg(std::isfinite(s.tracking.fov) ? s.tracking.fov : 0.0f);
            s.tracking.bone = s.tracking.bone == kAimBoneClosest ? kAimBoneClosest : NormalizeAimBone(s.tracking.bone);
            s.tracking.hitbox = ClampHitboxScalePercent(std::isfinite(s.tracking.hitbox) ? s.tracking.hitbox : 0.0f);
            s.targetPriority = std::clamp(s.targetPriority, 0, 2);
            s.assistanceDelayMs = ClampFinite(s.assistanceDelayMs, 0.0f, 0.0f, 1000.0f);
            float* skillColor = &s.skillFovColor.x;
            for (int c = 0; c < 4; ++c) skillColor[c] = ClampFinite(skillColor[c], 1.0f, 0.0f, 1.0f);
            s.sequencePostFirePauseMs = ClampFinite(s.sequencePostFirePauseMs, 35.0f, 0.0f, 500.0f);
            s.sequenceRecoveryMs = ClampFinite(s.sequenceRecoveryMs, 90.0f, 0.0f, 1000.0f);
            s.sequencePostFireYawScale = ClampFinite(s.sequencePostFireYawScale, 0.35f, 0.0f, 1.0f);
            s.sequencePostFirePitchScale = ClampFinite(s.sequencePostFirePitchScale, 0.0f, 0.0f, 1.0f);
            s.sequencePreFireBoostWindowMs = ClampFinite(s.sequencePreFireBoostWindowMs, 45.0f, 0.0f, 500.0f);
            s.sequencePreFireBoostScale = ClampFinite(s.sequencePreFireBoostScale, 1.35f, 1.0f, 3.0f);
            s.pitchDownDurationMs = std::clamp(s.pitchDownDurationMs, 20, 100);
            s.pitchDownDurationJitter = ClampFinite(s.pitchDownDurationJitter, 10.0f, 0.0f, 50.0f);
            s.pitchDownTargetAngle = ClampFinite(s.pitchDownTargetAngle, 90.0f, 0.0f, 180.0f);
            s.pitchUpOffsetJitter = ClampFinite(s.pitchUpOffsetJitter, 1.5f, 0.0f, 20.0f);
            s.fireDelayMs = std::clamp(s.fireDelayMs, 0, 100);
            s.jumpKeyCode = std::clamp(s.jumpKeyCode, 0, 255);
            s.ammoGuardReserve = std::clamp(s.ammoGuardReserve, 0, 50);
            s.zaryaAmmoSource = (s.zaryaAmmoSource >= kZaryaAmmoLeftHoldEstimate && s.zaryaAmmoSource <= kZaryaAmmoDmaMemory)
                ? s.zaryaAmmoSource : kZaryaAmmoLeftHoldEstimate;
            s.zaryaAmmoThreshold = std::clamp(s.zaryaAmmoThreshold, 1, 100);
            s.zaryaAmmoJitter = std::clamp(s.zaryaAmmoJitter, 0, 99);
            s.projectileSpeed = ClampFinite(s.projectileSpeed, 0.0f, 0.0f, 300.0f);
            s.projectileRadius = ClampFinite(s.projectileRadius, 0.0f, 0.0f, 2.0f);
            s.preFireDelayMs = ClampFinite(s.preFireDelayMs, 0.0f, 0.0f, 1000.0f);
            s.maxAimTimeMs = ClampFinite(s.maxAimTimeMs, 650.0f, 0.0f, 5000.0f);
            s.targetRoleMask &= 7;
            s.normalThreatMask &= (1 << OW::SkillConditions::kNormalThreats.size()) - 1;
            s.projectileThreatMask &= 3;
            s.moveForwardMs = std::clamp(s.moveForwardMs, 50, 1000);
            s.jumpLeadMs = std::clamp(s.jumpLeadMs, 0, 500);
            s.punchMaxHeightAbove = ClampFinite(s.punchMaxHeightAbove, 2.0f, 0.0f, 5.0f);
            s.punchMaxHeightBelow = ClampFinite(s.punchMaxHeightBelow, 2.0f, 0.0f, 5.0f);
            s.punchFullChargeMs = ClampFinite(s.punchFullChargeMs, 1000.0f, 200.0f, 2000.0f);
            s.punchMaxHoldMs = ClampFinite(s.punchMaxHoldMs, 2000.0f, s.punchFullChargeMs + 100.0f, 5000.0f);
            s.punchReleaseLeadMs = ClampFinite(s.punchReleaseLeadMs, 80.0f, 20.0f, s.punchMaxHoldMs - 50.0f);
            s.punchStateSource = s.punchStateSource == kPunchStateDirect ? kPunchStateDirect : kPunchStateInferred;
            s.blinkTurnMode = s.blinkTurnMode == kBlinkTurnFixed180 ? kBlinkTurnFixed180 : kBlinkTurnTargetReacquire;
            s.blinkTurnDelayMs = std::clamp(s.blinkTurnDelayMs, 0, 250);
            s.blinkTurnWindowMs = std::clamp(s.blinkTurnWindowMs, 60, 500);
            return s;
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
                slot.enabled = (kind == HeroPresetSlotKind::Aim);
                slot.preset = basePreset;
                slot.preset.key = DefaultAimActivationKeyForAction(action);
                slot.preset.trigger.action = action;
                slot.preset.trigger.key = DefaultTriggerActivationKeyForAction(action);
                slot.preset = ValidateHeroPresetValueForHero(heroId, slot.preset);
                slot.scopeRequirement = DefaultAimScopeRequirementForHeroAction(heroId, slot.preset.trigger.action);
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
                slot.scopeRequirement = DefaultAimScopeRequirementForHeroAction(heroId, slot.preset.trigger.action);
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
                slot.scopeRequirement = DefaultAimScopeRequirementForHeroAction(
                    heroId,
                    slot.preset.trigger.action);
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
                for (auto& item : store)
                    NormalizeHeroPresetSlots(item.second, item.first, kind);
            };
            validateStore(heroAimPresets, HeroPresetSlotKind::Aim);
            validateStore(heroTriggerPresets, HeroPresetSlotKind::Trigger);

            auto ensureBasicStore = [](HeroPresetStore& store, HeroPresetSlotKind kind) {
                for (const HeroPresetDefinition& def : kHeroPresetDefinitions) {
                    auto [item, inserted] = store.try_emplace(def.heroId);
                    if (inserted)
                        InitializeBasicHeroPresetSlots(item->second, def.heroId, kind);
                    else
                        NormalizeHeroPresetSlots(item->second, def.heroId, kind);
                }
            };
            ensureBasicStore(heroAimPresets, HeroPresetSlotKind::Aim);
            ensureBasicStore(heroTriggerPresets, HeroPresetSlotKind::Trigger);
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

            BehaviorPresetJson::EnsureBuiltInPresets(behaviorPresets);
            nextBehaviorPresetId = (std::max)(
                OW::Remake::kBuiltInPresetCount,
                (std::max)(nextBehaviorPresetId, NextCustomPresetId(behaviorPresets)));

            OW::Remake::NormalizeBehaviorPresetRef(activeBehaviorRef);
            if (!FindBehaviorPreset(activeBehaviorRef.presetId))
                activeBehaviorRef.presetId = OW::Remake::kBuiltInPresetHitscanTrack;
            activeResolvedBehaviorPreset = ResolveBehaviorPreset(activeBehaviorRef);
            activeBehaviorTuning = BehaviorTuningFromPreset(activeResolvedBehaviorPreset);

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

            aimbotFovMode = ClampFovMode(aimbotFovMode);
            aimbotDynamicFovPresetId = aimbotFovMode == kFovModeDynamicPreset
                ? ClampDynamicFovPresetId(aimbotDynamicFovPresetId)
                : -1;
            if (aimbotFovMode == kFovModeDynamicPreset && aimbotDynamicFovPresetId < 0)
                aimbotFovMode = kFovModeFixed;
            if (gSystemHeroFallbackReady) {
                gSystemHeroFallback = ValidateHeroPresetValue(gSystemHeroFallback);
                SyncSystemHeroFallbackPresetIdUnlocked();
            }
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
            aimbotTrackingDeadzone = 0.0f;
            aimbotTrackingMinCharge = 0.0f;
            aimbotTrackingChargeFallbackMs = 0.0f;
            aimbotFlickShotClampMs = 0.0f;
            aimbotFlickPostFireDelayMs = 0.0f;
            aimbotMagneticShotIntervalMs = 0.0f;
            aimbotMagneticPostFirePauseMs = 35.0f;
            aimbotMagneticRecoveryMs = 90.0f;
            aimbotMagneticPostFireYawScale = 0.35f;
            aimbotMagneticPostFirePitchScale = 0.0f;
            aimbotMagneticPreFireBoostWindowMs = 45.0f;
            aimbotMagneticPreFireBoostScale = 1.35f;
            aimbotFlick2ndTriggerGate = true;
            aimbotFlick2ndBoxPadding = 8.0f;
            aimbotFlick2ndInnerRadius = 34.0f;
            aimbotFlick2ndInnerSmoothScale = 0.55f;
            aimbotFlick2ndInnerMethod = 2;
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
            triggerbotDelayMinMs = 0.0f;
            triggerbotDelayMaxMs = 0.0f;
            triggerbotClickHoldMaxMs = 36.0f;
            triggerbotReleaseOnShotConfirmed = true;
            triggerbotHeadIntentDeferEnabled = true;
            triggerbotHeadIntentMaxWaitMs = 40.0f;
            triggerbotMaxSweepSpeedGateEnabled = true;
            triggerbotMaxSweepSpeedDegPerSec = 450.0f;
            systemGhostPreset = {};
            heroGhostPresets.clear();
            ghostToggleActive = false;
        }

        void ResetAimMethodDefaultsUnlocked()
        {
            flickRepeatWindowMs = 120.0f;
            flickRepeatMaxSpeedDegPerSec = 180.0f;
            aimMethod = 0;
            behaviorPresets = OW::Remake::MakeBuiltInBehaviorPresets();
            nextBehaviorPresetId = OW::Remake::kBuiltInPresetCount;
            activeBehaviorRef = {};
            activeResolvedBehaviorPreset = behaviorPresets.front();
            activeBehaviorTuning = BehaviorTuningFromPreset(activeResolvedBehaviorPreset);
            dynamicFovPresets.clear();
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
            autoScopedZoomCompensation = true;
            scopedRelativeSensitivityPercent = 37.89f;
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

        template <typename Preset, typename Bind>
        void VisitHeroAimGlobalBindings(Preset& p, Bind&& bind)
        {
            bind(p.fov, Fov);
            bind(p.autoBone, autobone);
            bind(p.aimBoneMask, aimbotBoneMask);
            bind(p.boneSelectionMode, aimBoneSelectionMode);
            bind(p.preferredBone, aimPreferredBone);
            bind(p.aimPriority, aimPriority);
            bind(p.hitAcceptance, aimHitAcceptance);
            bind(p.barrierPolicy, aimBarrierPolicy);
            bind(p.roleUtilityMode, aimRoleUtilityMode);
            bind(p.hitbox, hitbox);
            bind(p.aimBehavior, aimBehavior);
            bind(p.behaviorRef, activeBehaviorRef);
            bind(p.trackingMinCharge, aimbotTrackingMinCharge);
            bind(p.trackingChargeFallbackMs, aimbotTrackingChargeFallbackMs);
            bind(p.key, aim_key);
            bind(p.autoshot, aimbotAutoshot);
            bind(p.keepFiring, aimbotKeepFiring);
            bind(p.requireActionHeld, aimbotRequireActionHeld);
            bind(p.predictFovEntry, aimbotPredictFovEntry);
            bind(p.fovEntryPredictionMs, aimbotFovEntryPredictionMs);
            bind(p.fovEntryMaxOutsideDeg, aimbotFovEntryMaxOutsideDeg);
            bind(p.firePolicy, aimbotFirePolicy);
            bind(p.maxHeadDistance, aimbotMaxHead);
            bind(p.stickiness, aimbotStickiness);
            bind(p.pitchScale, aimbotPitchScale);
            bind(p.priority, aimbotPriority);
            bind(p.aimPlan, aimPlan);
            bind(p.targetTeam, aimbotTeam);
            bind(p.maxAimTime, aimbotMaxAim);
            bind(p.minCharge, aimbotMinCharge);
            bind(p.maxCharge, aimbotMaxCharge);
            bind(p.ignoreInvisible, aimbotIgnoreInvisible);
            bind(p.contourEnabled, aimbotContourEnabled);
            bind(p.traceCondition, aimbotTrace);
            bind(p.unlockCondition, aimbotUnlock);
            bind(p.lockTime, aimbotLockTime);
            bind(p.maxDistance, aimbotMaxDist);
            bind(p.minDistance, aimbotMinDist);
            bind(p.trackingDeadzone, aimbotTrackingDeadzone);
            bind(p.flickShotClampMs, aimbotFlickShotClampMs);
            bind(p.flickPostFireDelayMs, aimbotFlickPostFireDelayMs);
            bind(p.magneticShotIntervalMs, aimbotMagneticShotIntervalMs);
            bind(p.magneticPostFirePauseMs, aimbotMagneticPostFirePauseMs);
            bind(p.magneticRecoveryMs, aimbotMagneticRecoveryMs);
            bind(p.magneticPostFireYawScale, aimbotMagneticPostFireYawScale);
            bind(p.magneticPostFirePitchScale, aimbotMagneticPostFirePitchScale);
            bind(p.magneticPreFireBoostWindowMs, aimbotMagneticPreFireBoostWindowMs);
            bind(p.magneticPreFireBoostScale, aimbotMagneticPreFireBoostScale);
            bind(p.flick2ndTriggerGate, aimbotFlick2ndTriggerGate);
            bind(p.flick2ndBoxPadding, aimbotFlick2ndBoxPadding);
            bind(p.flick2ndInnerRadius, aimbotFlick2ndInnerRadius);
            bind(p.flick2ndInnerSmoothScale, aimbotFlick2ndInnerSmoothScale);
            bind(p.flick2ndInnerMethod, aimbotFlick2ndInnerMethod);
        }

        template <typename Trigger, typename Bind>
        void VisitHeroTriggerGlobalBindings(Trigger& t, Bind&& bind)
        {
            bind(t.enabled, triggerbot);
            bind(t.action, aimbotAttack);
            bind(t.mode, triggerbotMode);
            bind(t.key, triggerbotKey);
            bind(t.shotInterval, triggerbotShotInterval);
            bind(t.chargeAware, triggerbotChargeAware);
            bind(t.minCharge, triggerbotMinCharge);
            bind(t.maxCharge, triggerbotMaxCharge);
            bind(t.disableWhileReloading, triggerbotDisableWhileReloading);
            bind(t.ignoreInvisible, triggerbotIgnoreInvisible);
            bind(t.boneMask, triggerbotBoneMask);
            bind(t.delayMinMs, triggerbotDelayMinMs);
            bind(t.delayMaxMs, triggerbotDelayMaxMs);
            bind(t.clickHoldMaxMs, triggerbotClickHoldMaxMs);
            bind(t.releaseOnShotConfirmed, triggerbotReleaseOnShotConfirmed);
            bind(t.headIntentDeferEnabled, triggerbotHeadIntentDeferEnabled);
            bind(t.headIntentMaxWaitMs, triggerbotHeadIntentMaxWaitMs);
            bind(t.maxSweepSpeedGateEnabled, triggerbotMaxSweepSpeedGateEnabled);
            bind(t.maxSweepSpeedDegPerSec, triggerbotMaxSweepSpeedDegPerSec);
        }

        HeroPreset MakeHeroPresetFromCurrentUnlocked()
        {
            HeroPreset preset{};
            static_cast<AimBehaviorTuning&>(preset) = activeBehaviorTuning;
            VisitHeroAimGlobalBindings(preset, [](auto& field, const auto& global) { field = global; });
            VisitHeroTriggerGlobalBindings(preset.trigger, [](auto& field, const auto& global) { field = global; });
            preset.fovMode = ClampFovMode(aimbotFovMode);
            preset.dynamicFovPresetId = preset.fovMode == kFovModeDynamicPreset ? ClampDynamicFovPresetId(aimbotDynamicFovPresetId) : -1;
            preset.smooth = Smooth > 0.0f ? Smooth : (Tracking_smooth > 0.0f ? Tracking_smooth : Flick_smooth);
            preset.bone = NormalizeAimBone(Bone);
            preset.aimMode = (CurrentAimMode() < 0 || CurrentAimMode() > 1) ? 0 : CurrentAimMode();
            preset.prediction = true; preset.predictionMode = 0;
            return ValidateHeroPresetValue(preset);
        }

        HeroPreset MakeHeroAimPresetFromCurrentUnlocked() { return MakeHeroPresetFromCurrentUnlocked(); }

        HeroPreset MakeHeroTriggerPresetFromCurrentUnlocked()
        {
            auto preset = MakeHeroPresetFromCurrentUnlocked();
            preset.aimPlan.groups.clear();
            preset.aimPlan.overrideMotion = false;
            return preset;
        }

        void SyncActiveGlobalsFromResolvedPresetUnlocked(bool syncHumanizer = true)
        {
            OW::Remake::NormalizeBehaviorPresetRef(activeBehaviorRef);
            if (!FindBehaviorPreset(activeBehaviorRef.presetId))
                activeBehaviorRef.presetId = OW::Remake::kBuiltInPresetHitscanTrack;
            activeResolvedBehaviorPreset = ResolveBehaviorPreset(activeBehaviorRef);
            activeBehaviorTuning = BehaviorTuningFromPreset(activeResolvedBehaviorPreset);
            const int resolvedBehavior = OW::Remake::LegacyBehaviorIndexFromKind(activeResolvedBehaviorPreset.behavior);
            aimBehavior = resolvedBehavior;
            aimMethod = ActiveRuleMotionMethod();
            Smooth = Tracking_smooth = Flick_smooth = activeBehaviorTuning.smooth;
            aimbotAutoshot = activeBehaviorTuning.autoshot;
            aimbotKeepFiring = activeBehaviorTuning.keepFiring;
            aimbotFirePolicy = activeBehaviorTuning.firePolicy;
            aimbotPitchScale = activeBehaviorTuning.pitchScale;
            aimbotMaxAim = activeBehaviorTuning.maxAimTime;
            aimbotMinCharge = activeBehaviorTuning.minCharge;
            aimbotMaxCharge = activeBehaviorTuning.maxCharge;
            aimbotTrackingDeadzone = activeBehaviorTuning.trackingDeadzone;
            aimbotFlickShotClampMs = activeBehaviorTuning.flickShotClampMs;
            aimbotFlickPostFireDelayMs = activeBehaviorTuning.flickPostFireDelayMs;
            aimbotMagneticShotIntervalMs = activeBehaviorTuning.magneticShotIntervalMs;
            aimbotMagneticPostFirePauseMs = activeBehaviorTuning.magneticPostFirePauseMs;
            aimbotMagneticRecoveryMs = activeBehaviorTuning.magneticRecoveryMs;
            aimbotMagneticPostFireYawScale = activeBehaviorTuning.magneticPostFireYawScale;
            aimbotMagneticPostFirePitchScale = activeBehaviorTuning.magneticPostFirePitchScale;
            aimbotMagneticPreFireBoostWindowMs = activeBehaviorTuning.magneticPreFireBoostWindowMs;
            aimbotMagneticPreFireBoostScale = activeBehaviorTuning.magneticPreFireBoostScale;
            aimbotFlick2ndTriggerGate = activeBehaviorTuning.flick2ndTriggerGate;
            aimbotFlick2ndBoxPadding = activeBehaviorTuning.flick2ndBoxPadding;
            aimbotFlick2ndInnerRadius = activeBehaviorTuning.flick2ndInnerRadius;
            aimbotFlick2ndInnerSmoothScale = activeBehaviorTuning.flick2ndInnerSmoothScale;
            aimbotFlick2ndInnerMethod = activeBehaviorTuning.flick2ndInnerMethod;
            ApplyAimMode(IsTrackingBehavior(resolvedBehavior) ? 0 : 1);
            if (syncHumanizer)
                SyncHumanizerFromBehaviorPreset(activeResolvedBehaviorPreset);
        }

        void ReprojectHeroStoresForPresetUnlocked(int presetId)
        {
            for (auto& [heroId, slots] : heroAimPresets) {
                (void)heroId;
                for (auto& slot : slots) {
                    if (slot.present && slot.preset.behaviorRef.presetId == presetId) {
                        ProjectBehaviorPresetToHeroPreset(slot.preset);
                    }
                }
            }
            if (gSystemHeroFallbackReady && gSystemHeroFallback.behaviorRef.presetId == presetId) {
                ProjectBehaviorPresetToHeroPreset(gSystemHeroFallback);
                SyncSystemHeroFallbackPresetIdUnlocked();
            }
        }

        void ApplyHeroAimPresetUnlocked(const HeroPreset& rawPreset, bool syncHumanizer = true)
        {
            HeroPreset preset = ValidateHeroPresetValue(rawPreset);
            ProjectBehaviorPresetToHeroPreset(preset);
            activeBehaviorRef = preset.behaviorRef;
            VisitHeroAimGlobalBindings(preset, [](const auto& field, auto& global) { global = field; });
            aimbotFovMode = preset.fovMode;
            aimbotDynamicFovPresetId = preset.dynamicFovPresetId;
            Bone = NormalizeAimBone(preset.bone);
            Prediction = true; aimbotPredictionMode = 0;
            aimbotAttack = preset.trigger.action;
            SyncActiveGlobalsFromResolvedPresetUnlocked(syncHumanizer);
        }

        void ApplyHeroTriggerPresetUnlocked(const HeroPreset& rawPreset)
        {
            const HeroPreset preset = ValidateHeroPresetValue(rawPreset);
            aimPlan = preset.aimPlan;
            VisitHeroTriggerGlobalBindings(preset.trigger, [](const auto& field, auto& global) { global = field; });
            if (triggerbotMode == 2) triggerbotToggleActive = false;
            aimBarrierPolicy = preset.barrierPolicy;
            triggerbot2 = false; triggerbotToggleActive2 = false;
            hitbox = preset.hitbox; Prediction = true; aimbotTeam = preset.targetTeam;
        }

        void ApplyHeroPresetUnlocked(const HeroPreset& rawPreset, bool syncHumanizer = true)
        {
            ApplyHeroAimPresetUnlocked(rawPreset, syncHumanizer);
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

        template <typename T, typename Allocator>
        void AddJsonVal(rapidjson::Value& object, const char* key, T value, Allocator& allocator)
        {
            rapidjson::Value jsonKey;
            jsonKey.SetString(key, allocator);
            object.AddMember(jsonKey, value, allocator);
        }
        template <typename Allocator> void AddJsonBool(rapidjson::Value& o, const char* k, bool v, Allocator& a) { AddJsonVal(o, k, v, a); }
        template <typename Allocator> void AddJsonInt(rapidjson::Value& o, const char* k, int v, Allocator& a) { AddJsonVal(o, k, v, a); }
        template <typename Allocator> void AddJsonFloat(rapidjson::Value& o, const char* k, float v, Allocator& a) { AddJsonVal(o, k, v, a); }

        template <typename P, typename VB, typename VF>
        void VisitPredictionProjectileFields(P& p, VB&& onBool, VF&& onFloat)
        {
            onBool("enabledByDefault", p.enabledByDefault);
            onFloat("projectileSpeed", p.projectileSpeed);
            onBool("gravity", p.gravity);
            onFloat("gravityAcceleration", p.gravityAcceleration);
            onFloat("projectileRadius", p.projectileRadius);
            onFloat("chargeMinSpeed", p.chargeMinSpeed);
            onFloat("chargeMaxSpeed", p.chargeMaxSpeed);
            onBool("directHitOnly", p.directHitOnly);
            onFloat("launchDirectionUpBias", p.launchDirectionUpBias);
            onFloat("castDelayMs", p.castDelayMs);
        }

        template <typename Allocator>
        rapidjson::Value PredictionProfileToJson(const PredictionProfile& profile, Allocator& allocator)
        {
            rapidjson::Value value(rapidjson::kObjectType);
            AddJsonString(value, "profileId", profile.profileId, allocator);
            AddJsonInt(value, "configVersion", profile.configVersion, allocator);
            AddJsonString(value, "heroId", std::to_string(profile.heroId), allocator);
            AddJsonInt(value, "actionId", profile.actionId, allocator);
            AddJsonString(value, "algorithmProfileId", profile.algorithmProfileId, allocator);
            AddJsonInt(value, "algorithm", OW::ClampPredictionAlgorithm(profile.algorithm), allocator);
            if (profile.inheritInstantHitRadius)
                AddJsonBool(value, "inheritInstantHitRadius", *profile.inheritInstantHitRadius, allocator);
            VisitPredictionProjectileFields(profile.projectile,
                [&](const char* k, bool v) { AddJsonBool(value, k, v, allocator); },
                [&](const char* k, float v) { AddJsonFloat(value, k, v, allocator); });
            return value;
        }

        template <typename Allocator>
        rapidjson::Value PredictionProfilesToJson(Allocator& allocator, float& instantHitRadius)
        {
            rapidjson::Value value(rapidjson::kObjectType);
            for (const PredictionProfile& profile : SnapshotPredictionProfiles(&instantHitRadius)) {
                rapidjson::Value key;
                key.SetString(profile.profileId.c_str(), static_cast<rapidjson::SizeType>(profile.profileId.size()), allocator);
                value.AddMember(key, PredictionProfileToJson(profile, allocator), allocator);
            }
            return value;
        }

        template <typename T, typename VB, typename VI, typename VF>
        void VisitTriggerPresetScalars(T& t, VB&& onBool, VI&& onInt, VF&& onFloat)
        {
            onBool("enabled", t.enabled);
            onInt("action", t.action);
            onInt("mode", t.mode);
            onInt("key", t.key);
            onFloat("shotInterval", t.shotInterval);
            onBool("chargeAware", t.chargeAware);
            onFloat("minCharge", t.minCharge);
            onFloat("maxCharge", t.maxCharge);
            onBool("disableWhileReloading", t.disableWhileReloading);
            onBool("drawHitbox", t.drawHitbox);
            onFloat("delayMinMs", t.delayMinMs);
            onFloat("delayMaxMs", t.delayMaxMs);
            onFloat("clickHoldMaxMs", t.clickHoldMaxMs);
            onBool("releaseOnShotConfirmed", t.releaseOnShotConfirmed);
            onBool("headIntentDeferEnabled", t.headIntentDeferEnabled);
            onFloat("headIntentMaxWaitMs", t.headIntentMaxWaitMs);
            onBool("maxSweepSpeedGateEnabled", t.maxSweepSpeedGateEnabled);
            onFloat("maxSweepSpeedDegPerSec", t.maxSweepSpeedDegPerSec);
        }

        template <typename G, typename VB, typename VI, typename VF>
        void VisitGhostPresetScalars(G& g, VB&& onBool, VI&& onInt, VF&& onFloat)
        {
            onBool("enabled", g.enabled);
            onInt("mode", g.mode);
            onInt("key", g.key);
            onFloat("minYawGain", g.minYawGain);
            onFloat("minPitchGain", g.minPitchGain);
            onFloat("innerRadiusScale", g.innerRadiusScale);
            onFloat("outerRadiusScale", g.outerRadiusScale);
            onFloat("gainSmoothEnterMs", g.gainSmoothEnterMs);
            onFloat("gainSmoothExitMs", g.gainSmoothExitMs);
            onFloat("escapeSpeedStartDeg", g.escapeSpeedStartDeg);
            onFloat("escapeSpeedFullDeg", g.escapeSpeedFullDeg);
            onFloat("lowSpeedReleaseGain", g.lowSpeedReleaseGain);
            onFloat("lowSpeedCutoffDeg", g.lowSpeedCutoffDeg);
            onFloat("exitDirectionGain", g.exitDirectionGain);
            onInt("targetTeam", g.targetTeam);
            onBool("ignoreInvisible", g.ignoreInvisible);
            onBool("requireTargetable", g.requireTargetable);
            onFloat("maxDistance", g.maxDistance);
            onFloat("detectionScale", g.detectionScale);
        }

        template <typename Allocator>
        rapidjson::Value GhostPresetToJson(const GhostPreset& rawPreset, Allocator& allocator)
        {
            const GhostPreset preset = ValidateGhostPresetValue(rawPreset);
            rapidjson::Value value(rapidjson::kObjectType);
            VisitGhostPresetScalars(preset,
                [&](const char* k, bool v) { AddJsonBool(value, k, v, allocator); },
                [&](const char* k, int v) { AddJsonInt(value, k, v, allocator); },
                [&](const char* k, float v) { AddJsonFloat(value, k, v, allocator); });
            AddJsonInt(value, "boneMask", static_cast<int>(preset.boneMask), allocator);
            return value;
        }

        template <typename Allocator>
        rapidjson::Value HeroGhostPresetStoreToJson(const HeroGhostPresetStore& store, Allocator& allocator)
        {
            rapidjson::Value object(rapidjson::kObjectType);
            std::vector<uint64_t> heroIds;
            heroIds.reserve(store.size());
            for (const auto& [heroId, preset] : store) {
                if (heroId != 0)
                    heroIds.push_back(heroId);
            }
            std::sort(heroIds.begin(), heroIds.end());
            for (uint64_t heroId : heroIds) {
                const auto it = store.find(heroId);
                if (it == store.end())
                    continue;
                rapidjson::Value key;
                const std::string heroText = ToText(heroId);
                key.SetString(heroText.c_str(), static_cast<rapidjson::SizeType>(heroText.size()), allocator);
                object.AddMember(key, GhostPresetToJson(it->second, allocator), allocator);
            }
            return object;
        }

        template <typename Allocator>
        rapidjson::Value TriggerPresetToJson(const TriggerPreset& rawPreset, Allocator& allocator)
        {
            const TriggerPreset preset = ValidateTriggerPresetValue(rawPreset);
            rapidjson::Value value(rapidjson::kObjectType);
            VisitTriggerPresetScalars(preset,
                [&](const char* k, bool v) { AddJsonBool(value, k, v, allocator); },
                [&](const char* k, int v) { AddJsonInt(value, k, v, allocator); },
                [&](const char* k, float v) { AddJsonFloat(value, k, v, allocator); });
            AddJsonInt(value, "visibilityMode",
                static_cast<int>(TargetVisibilityFromLegacyIgnoreInvisible(preset.ignoreInvisible)), allocator);
            AddJsonInt(value, "boneMask", static_cast<int>(preset.boneMask), allocator);
            return value;
        }

        template <typename Preset, typename VisitBool, typename VisitInt, typename VisitFloat>
        void VisitHeroPresetCombatFields(Preset& preset, VisitBool&& onBool, VisitInt&& onInt, VisitFloat&& onFloat)
        {
            onInt("traceCondition", preset.traceCondition);
            onInt("unlockCondition", preset.unlockCondition);
            onFloat("lockTime", preset.lockTime);
            onFloat("maxDistance", preset.maxDistance);
            onFloat("minDistance", preset.minDistance);
            onFloat("maxTargetSpeedMps", preset.maxTargetSpeedMps);
            onFloat("trackingDeadzone", preset.trackingDeadzone);
            onFloat("flickShotClampMs", preset.flickShotClampMs);
            onFloat("flickPostFireDelayMs", preset.flickPostFireDelayMs);
            onFloat("magneticShotIntervalMs", preset.magneticShotIntervalMs);
            onFloat("magneticPostFirePauseMs", preset.magneticPostFirePauseMs);
            onFloat("magneticRecoveryMs", preset.magneticRecoveryMs);
            onFloat("magneticPostFireYawScale", preset.magneticPostFireYawScale);
            onFloat("magneticPostFirePitchScale", preset.magneticPostFirePitchScale);
            onFloat("magneticPreFireBoostWindowMs", preset.magneticPreFireBoostWindowMs);
            onFloat("magneticPreFireBoostScale", preset.magneticPreFireBoostScale);
            onBool("flick2ndTriggerGate", preset.flick2ndTriggerGate);
            onFloat("flick2ndBoxPadding", preset.flick2ndBoxPadding);
            onFloat("flick2ndInnerRadius", preset.flick2ndInnerRadius);
            onFloat("flick2ndInnerSmoothScale", preset.flick2ndInnerSmoothScale);
            onInt("flick2ndInnerMethod", preset.flick2ndInnerMethod);
            onFloat("trackingMinCharge", preset.trackingMinCharge);
            onFloat("trackingChargeFallbackMs", preset.trackingChargeFallbackMs);
        }

        template <typename Preset, typename VisitBool, typename VisitInt, typename VisitFloat>
        void VisitHeroPresetSimpleJsonFields(Preset& p, VisitBool&& onBool, VisitInt&& onInt, VisitFloat&& onFloat)
        {
            onInt("fovMode", p.fovMode);
            onInt("dynamicFovPresetId", p.dynamicFovPresetId);
            onFloat("smooth", p.smooth);
            onInt("bone", p.bone);
            onBool("autoBone", p.autoBone);
            onInt("aimMode", p.aimMode);
            onInt("key", p.key);
            onBool("requireActionHeld", p.requireActionHeld);
            onBool("prediction", p.prediction);
            onBool("predictFovEntry", p.predictFovEntry);
            onFloat("fovEntryPredictionMs", p.fovEntryPredictionMs);
            onFloat("fovEntryMaxOutsideDeg", p.fovEntryMaxOutsideDeg);
            onFloat("maxHeadDistance", p.maxHeadDistance);
            onFloat("stickiness", p.stickiness);
            onFloat("pitchScale", p.pitchScale);
            onInt("priority", p.priority);
            onInt("allyKey", p.allyKey);
            onFloat("allyHealthMaxPercent", p.allyHealthMaxPercent);
            onBool("ignoreSombraStealth", p.ignoreSombraStealth);
            onBool("requireTargetable", p.requireTargetable);
            onInt("targetTeam", p.targetTeam);
            onFloat("maxAimTime", p.maxAimTime);
            onFloat("minCharge", p.minCharge);
            onFloat("maxCharge", p.maxCharge);
        }

        template <typename Allocator>
        rapidjson::Value HeroPresetToJson(const HeroPreset& rawPreset, Allocator& allocator)
        {
            const HeroPreset preset = ValidateHeroPresetValue(rawPreset);
            rapidjson::Value value(rapidjson::kObjectType);
            auto addB = [&](const char* k, bool v) { AddJsonBool(value, k, v, allocator); };
            auto addI = [&](const char* k, int v) { AddJsonInt(value, k, v, allocator); };
            auto addF = [&](const char* k, float v) { AddJsonFloat(value, k, v, allocator); };
            addF("fov", preset.fov);
            VisitHeroPresetSimpleJsonFields(preset, addB, addI, addF);
            addI("aimBoneMask", static_cast<int>(preset.aimBoneMask));
            addI("boneSelectionMode", preset.boneSelectionMode);
            addI("preferredBone", preset.preferredBone);
            addI("aimPriority", preset.aimPriority);
            addI("hitAcceptance", preset.hitAcceptance);
            addI("barrierPolicy", preset.barrierPolicy);
            addI("roleUtilityMode", preset.roleUtilityMode);
            addF("hitboxScale", preset.hitbox);
            addI("aimBehavior", preset.aimBehavior);
            addI("predictionMode", preset.predictionMode);
            addI("predictionAlgorithm", preset.predictionAlgorithm);
            value.AddMember("aimPlan", AimPlan::Json::PlanJson(preset.aimPlan, allocator), allocator);
            value.AddMember("behaviorRef", BehaviorPresetJson::RefToJson(preset.behaviorRef, allocator), allocator);
            addI("releaseConfigVersion", preset.releaseConfigVersion);
            addI("allyBoneMask", static_cast<int>(preset.allyBoneMask));
            addB("contourEnabled", preset.contourEnabled);
            addI("visibilityMode", static_cast<int>(TargetVisibilityFromLegacyIgnoreInvisible(preset.ignoreInvisible)));
            VisitHeroPresetCombatFields(preset, addB, addI, addF);
            AddJsonVal(value, "trigger", TriggerPresetToJson(preset.trigger, allocator), allocator);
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

        template <typename Map, typename KeyFilter, typename KeyToString, typename ValueToJson, typename Allocator>
        rapidjson::Value SortedMapToJson(const Map& map, KeyFilter&& includeKey, KeyToString&& formatKey, ValueToJson&& toJson, Allocator& allocator)
        {
            rapidjson::Value value(rapidjson::kObjectType);
            using KeyT = typename Map::key_type;
            std::vector<KeyT> keys;
            keys.reserve(map.size());
            for (const auto& item : map)
                if (includeKey(item)) keys.push_back(item.first);
            std::sort(keys.begin(), keys.end());
            for (const KeyT& k : keys) {
                const auto it = map.find(k);
                if (it == map.end()) continue;
                const std::string keyText = formatKey(it->first);
                rapidjson::Value jsonKey;
                jsonKey.SetString(keyText.c_str(), static_cast<rapidjson::SizeType>(keyText.size()), allocator);
                value.AddMember(jsonKey, toJson(it->second), allocator);
            }
            return value;
        }

        template <typename Allocator>
        rapidjson::Value HeroPresetStoreToJson(const HeroPresetStore& store, Allocator& allocator)
        {
            return SortedMapToJson(store,
                [](const auto&) { return true; },
                [](uint64_t id) { return ToText(id); },
                [&](const auto& slots) { return HeroSlotsToJson(slots, allocator); },
                allocator);
        }

        template <typename Step, typename VI, typename VF>
        void VisitHeroSkillSequenceStepFields(Step& s, VI&& onInt, VF&& onFloat)
        {
            onInt("buttonMask", s.buttonMask);
            onInt("durationMs", s.durationMs);
            onFloat("speedScale", s.speedScale);
            onInt("jitterMs", s.jitterMs);
        }

        template <typename Allocator>
        rapidjson::Value HeroSkillSequenceStepToJson(const HeroSkillSequenceStep& step, Allocator& allocator)
        {
            rapidjson::Value value(rapidjson::kObjectType);
            VisitHeroSkillSequenceStepFields(step,
                [&](const char* k, int v) { AddJsonInt(value, k, v, allocator); },
                [&](const char* k, float v) { AddJsonFloat(value, k, v, allocator); });
            return value;
        }

        template <typename S, typename VB, typename VI, typename VF>
        void VisitHeroSkillSettingsScalars(S& s, VB&& onBool, VI&& onInt, VF&& onFloat)
        {
            onBool("enabled", s.enabled);
            onInt("skillKey", s.skillKey);
            onFloat("healthThreshold", s.healthThreshold);
            onFloat("enemyHealthThreshold", s.enemyHealthThreshold);
            onFloat("allyHealthThreshold", s.allyHealthThreshold);
            onFloat("distance", s.distance);
            onInt("mode", s.mode);
            onFloat("cooldown", s.cooldown);
            onBool("cooldownGuard", s.cooldownGuard);
            onBool("prediction", s.prediction);
            onInt("minTargets", s.minTargets);
            onFloat("radius", s.radius);
            onInt("targetPriority", s.targetPriority);
            onBool("healthTriggerEnabled", s.healthTriggerEnabled);
            onBool("threatTriggerEnabled", s.threatTriggerEnabled);
            onInt("normalThreatMask", s.normalThreatMask);
            onInt("projectileThreatMask", s.projectileThreatMask);
            onBool("projectileThreatEnabled", s.projectileThreatEnabled);
            onBool("automaticAim", s.automaticAim);
            onInt("moveForwardMs", s.moveForwardMs);
            onInt("jumpLeadMs", s.jumpLeadMs);
            onBool("requireVisible", s.requireVisible);
            onBool("allowInvisibleSombra", s.allowInvisibleSombra);
            onInt("targetRoleMask", s.targetRoleMask);
            onBool("pauseAim", s.pauseAim);
            onBool("pauseTrigger", s.pauseTrigger);
            onBool("pauseSkills", s.pauseSkills);
            onFloat("assistanceDelayMs", s.assistanceDelayMs);
            onBool("drawSkillFov", s.drawSkillFov);
            onFloat("skillFovR", s.skillFovColor.x);
            onFloat("skillFovG", s.skillFovColor.y);
            onFloat("skillFovB", s.skillFovColor.z);
            onFloat("skillFovA", s.skillFovColor.w);
            onInt("trackingBone", s.tracking.bone);
            onFloat("meleeRadius", s.meleeRadius);
            onInt("meleeHealthMode", s.meleeHealthMode);
            onFloat("meleeHealthPercent", s.meleeHealthPercent);
            onBool("sequencePhaseAwareTracking", s.sequencePhaseAwareTracking);
            onFloat("sequencePostFirePauseMs", s.sequencePostFirePauseMs);
            onFloat("sequenceRecoveryMs", s.sequenceRecoveryMs);
            onFloat("sequencePostFireYawScale", s.sequencePostFireYawScale);
            onFloat("sequencePostFirePitchScale", s.sequencePostFirePitchScale);
            onFloat("sequencePreFireBoostWindowMs", s.sequencePreFireBoostWindowMs);
            onFloat("sequencePreFireBoostScale", s.sequencePreFireBoostScale);
            onInt("pitchDownDurationMs", s.pitchDownDurationMs);
            onFloat("pitchDownDurationJitter", s.pitchDownDurationJitter);
            onFloat("pitchDownTargetAngle", s.pitchDownTargetAngle);
            onFloat("pitchUpOffsetJitter", s.pitchUpOffsetJitter);
            onInt("fireDelayMs", s.fireDelayMs);
            onInt("jumpKeyCode", s.jumpKeyCode);
            onBool("ammoGuard", s.ammoGuard);
            onInt("ammoGuardReserve", s.ammoGuardReserve);
            onInt("zaryaAmmoSource", s.zaryaAmmoSource);
            onInt("zaryaAmmoThreshold", s.zaryaAmmoThreshold);
            onInt("zaryaAmmoJitter", s.zaryaAmmoJitter);
            onFloat("projectileSpeed", s.projectileSpeed);
            onFloat("projectileRadius", s.projectileRadius);
            onBool("projectileGravity", s.projectileGravity);
            onFloat("preFireDelayMs", s.preFireDelayMs);
            onFloat("maxAimTimeMs", s.maxAimTimeMs);
            onFloat("punchMaxHeightAbove", s.punchMaxHeightAbove);
            onFloat("punchMaxHeightBelow", s.punchMaxHeightBelow);
            onFloat("punchFullChargeMs", s.punchFullChargeMs);
            onFloat("punchMaxHoldMs", s.punchMaxHoldMs);
            onFloat("punchReleaseLeadMs", s.punchReleaseLeadMs);
            onInt("punchStateSource", s.punchStateSource);
            onInt("blinkTurnMode", s.blinkTurnMode);
            onInt("blinkTurnDelayMs", s.blinkTurnDelayMs);
            onInt("blinkTurnWindowMs", s.blinkTurnWindowMs);
            onBool("blinkTurnInstantSnap", s.blinkTurnInstantSnap);
        }

        template <typename Allocator>
        rapidjson::Value HeroSkillSettingsToJson(const HeroSkillSettings& rawSettings, Allocator& allocator)
        {
            const HeroSkillSettings settings = ValidateHeroSkillSettingsValue(rawSettings);
            rapidjson::Value value(rapidjson::kObjectType);
            AddJsonInt(value, "key", settings.key, allocator);
            AddJsonInt(value, "predictionAlgorithm", OW::ClampPredictionAlgorithm(settings.predictionAlgorithm), allocator);
            AddJsonVal(value, "trackingBehaviorRef",
                BehaviorPresetJson::RefToJson(settings.tracking.behaviorRef, allocator), allocator);
            AddJsonFloat(value, "trackingFov", settings.tracking.fov, allocator);
            AddJsonFloat(value, "trackingHitboxScale", settings.tracking.hitbox, allocator);
            VisitHeroSkillSettingsScalars(settings,
                [&](const char* k, bool v) { AddJsonBool(value, k, v, allocator); },
                [&](const char* k, int v) { AddJsonInt(value, k, v, allocator); },
                [&](const char* k, float v) { AddJsonFloat(value, k, v, allocator); });
            rapidjson::Value sequenceSteps(rapidjson::kArrayType);
            for (const HeroSkillSequenceStep& step : settings.sequenceSteps)
                sequenceSteps.PushBack(HeroSkillSequenceStepToJson(step, allocator), allocator);
            AddJsonVal(value, "sequenceSteps", std::move(sequenceSteps), allocator);
            return value;
        }

        template <typename Allocator>
        rapidjson::Value HeroSkillMapToJson(const std::unordered_map<std::string, HeroSkillSettings>& skills, Allocator& allocator)
        {
            return SortedMapToJson(skills,
                [](const auto& item) { return !item.first.empty(); },
                [](const std::string& id) { return id; },
                [&](const auto& s) { return HeroSkillSettingsToJson(s, allocator); },
                allocator);
        }

        template <typename Allocator>
        rapidjson::Value HeroSkillPresetStoreToJson(const HeroSkillPresetStore& store, Allocator& allocator)
        {
            return SortedMapToJson(store,
                [](const auto& item) { return item.first != 0 && !item.second.empty(); },
                [](uint64_t id) { return ToText(id); },
                [&](const auto& m) { return HeroSkillMapToJson(m, allocator); },
                allocator);
        }

        // A failed load must not later be replaced by auto-save or a manual save.
        // Clear only after an explicit successful reload of that sidecar.
        std::vector<std::string> failedHeroLoads;
        std::vector<std::string> failedBehaviorPresetLoads;
        bool HeroSaveAllowed(const std::string& path)
        {
            for (const auto& failed : failedHeroLoads)
                if (SamePathText(failed, path))
                    return PersistenceFailure(path, "Reload hero config before saving", ERROR_INVALID_DATA);
            return true;
        }
        bool BehaviorPresetsSaveAllowed(const std::string& path)
        {
            for (const auto& failed : failedBehaviorPresetLoads)
                if (SamePathText(failed, path))
                    return PersistenceFailure(path, "Reload behavior presets before saving", ERROR_INVALID_DATA);
            return true;
        }
        bool ReadBehaviorPresetsForLoad(const std::string& path,
                                        std::vector<OW::Remake::BehaviorPreset>& outPresets)
        {
            std::string backupPath;
            std::string detailError;
            const auto status = BehaviorPresetJson::LoadLibraryFromFileDetailed(
                path, outPresets, true, &backupPath, &detailError);
            if (status == BehaviorPresetJson::LoadLibraryStatus::Invalid) {
                AddUniquePath(failedBehaviorPresetLoads, path);
                LogConfig(Diagnostics::LogLevel::Warn,
                    "Ignoring malformed or unsupported behavior presets JSON: %s (%s). Original file preserved.",
                    path.c_str(),
                    detailError.empty() ? "invalid schema or syntax" : detailError.c_str());
                const std::string op = detailError.empty()
                    ? std::string("Load behavior presets; original file preserved")
                    : ("Load behavior presets (" + detailError + "); original file preserved");
                return PersistenceFailure(path, op.c_str(), ERROR_INVALID_DATA);
            }
            if (status == BehaviorPresetJson::LoadLibraryStatus::MigratedFromV1) {
                size_t customCount = 0;
                for (const auto& preset : outPresets) {
                    if (!preset.builtIn)
                        ++customCount;
                }
                LogConfig(Diagnostics::LogLevel::Info,
                    "Migrated behavior presets JSON from schema v1 to v%d: %s (backup=%s, total=%zu, custom=%zu).",
                    OW::Remake::kRemakeSchemaVersion,
                    path.c_str(),
                    backupPath.c_str(),
                    outPresets.size(),
                    customCount);
            }
            std::erase_if(failedBehaviorPresetLoads, [&](const auto& failed) { return SamePathText(failed, path); });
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
            rapidjson::Value ghostStore = HeroGhostPresetStoreToJson(snapshot->heroGhostPresets.Read(), allocator);
            rapidjson::Value systemGhostValue = GhostPresetToJson(snapshot->systemGhostPreset, allocator);
            rapidjson::Value aimKey;
            aimKey.SetString("heroAimPresets", allocator);
            rapidjson::Value triggerKey;
            triggerKey.SetString("heroTriggerPresets", allocator);
            rapidjson::Value skillKey;
            skillKey.SetString("heroSkillPresets", allocator);
            rapidjson::Value ghostKey;
            ghostKey.SetString("heroGhostPresets", allocator);
            rapidjson::Value systemGhostKey;
            systemGhostKey.SetString("systemGhost", allocator);
            rapidjson::Value predictionKey;
            predictionKey.SetString("predictionProfiles", allocator);
            document.AddMember(aimKey, aimStore, allocator);
            document.AddMember(triggerKey, triggerStore, allocator);
            document.AddMember(skillKey, skillStore, allocator);
            document.AddMember(ghostKey, ghostStore, allocator);
            document.AddMember(systemGhostKey, systemGhostValue, allocator);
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

            rapidjson::Value* ghostObject = FindOrAddObjectMember(document, "heroGhostPresets");
            const auto& ghostPresets = snapshot->heroGhostPresets.Read();
            if (ghostObject) {
                const auto item = ghostPresets.find(heroId);
                if (item != ghostPresets.end()) {
                    UpsertJsonMember(*ghostObject, heroKey, GhostPresetToJson(item->second, allocator), allocator);
                } else {
                    ghostObject->RemoveMember(heroKey.c_str());
                }
            }
            UpsertJsonMember(document, "systemGhost", GhostPresetToJson(snapshot->systemGhostPreset, allocator), allocator);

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
            rapidjson::Value ghostStore = HeroGhostPresetStoreToJson(heroGhostPresets, allocator);
            rapidjson::Value systemGhostValue = GhostPresetToJson(systemGhostPreset, allocator);
            rapidjson::Value aimKey;
            aimKey.SetString("heroAimPresets", allocator);
            rapidjson::Value triggerKey;
            triggerKey.SetString("heroTriggerPresets", allocator);
            rapidjson::Value skillKey;
            skillKey.SetString("heroSkillPresets", allocator);
            rapidjson::Value ghostKey;
            ghostKey.SetString("heroGhostPresets", allocator);
            rapidjson::Value systemGhostKey;
            systemGhostKey.SetString("systemGhost", allocator);
            rapidjson::Value predictionKey;
            predictionKey.SetString("predictionProfiles", allocator);
            document.AddMember(aimKey, aimStore, allocator);
            document.AddMember(triggerKey, triggerStore, allocator);
            document.AddMember(skillKey, skillStore, allocator);
            document.AddMember(ghostKey, ghostStore, allocator);
            document.AddMember(systemGhostKey, systemGhostValue, allocator);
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

            rapidjson::Value* ghostObject = FindOrAddObjectMember(document, "heroGhostPresets");
            if (ghostObject) {
                const auto item = heroGhostPresets.find(heroId);
                if (item != heroGhostPresets.end()) {
                    UpsertJsonMember(*ghostObject, heroKey, GhostPresetToJson(item->second, allocator), allocator);
                } else {
                    ghostObject->RemoveMember(heroKey.c_str());
                }
            }
            UpsertJsonMember(document, "systemGhost", GhostPresetToJson(systemGhostPreset, allocator), allocator);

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
            const auto inheritance = value.FindMember("inheritInstantHitRadius");
            if (inheritance != value.MemberEnd() && inheritance->value.IsBool())
                profile.inheritInstantHitRadius = inheritance->value.GetBool();
            VisitPredictionProjectileFields(profile.projectile,
                [&](const char* k, bool& v) { v = ReadJsonBool(value, k, v); },
                [&](const char* k, float& v) { v = ReadJsonFloat(value, k, v); });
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
            VisitHeroSkillSequenceStepFields(defaults,
                [&](const char* k, int& v) { v = ReadJsonInt(value, k, v); },
                [&](const char* k, float& v) { v = ReadJsonFloat(value, k, v); });
            return defaults;
        }

        HeroSkillSettings ReadHeroSkillSettingsJson(const rapidjson::Value& value,
                                                    HeroSkillSettings defaults,
                                                    bool legacyFovApertureValues)
        {
            if (!value.IsObject())
                return ValidateHeroSkillSettingsValue(defaults);

            const auto keyItem = value.FindMember("key");
            defaults.key = keyItem != value.MemberEnd()
                ? ReadJsonInt(value, "key", defaults.key)
                : ReadJsonInt(value, "activationKey", defaults.key);
            defaults.predictionAlgorithm = OW::ClampPredictionAlgorithm(
                ReadJsonInt(value, "predictionAlgorithm", defaults.predictionAlgorithm));
            if (value.HasMember("trackingBehaviorRef") && value["trackingBehaviorRef"].IsObject()) {
                defaults.tracking.behaviorRef = BehaviorPresetJson::RefFromJson(
                    value["trackingBehaviorRef"], defaults.tracking.behaviorRef);
            }
            defaults.tracking.fov = ReadJsonFov(value, "trackingFov", defaults.tracking.fov, legacyFovApertureValues);
            defaults.tracking.hitbox = ReadJsonHitboxScaleCompat(value, "trackingHitboxScale", "trackingHitbox", defaults.tracking.hitbox);
            VisitHeroSkillSettingsScalars(defaults,
                [&](const char* k, bool& v) { v = ReadJsonBool(value, k, v); },
                [&](const char* k, int& v) { v = ReadJsonInt(value, k, v); },
                [&](const char* k, float& v) { v = ReadJsonFloat(value, k, v); });
            // Normalize legacy prediction flag to the V2 always-on prediction contract.
            defaults.prediction = true;

            const auto sequenceSteps = value.FindMember("sequenceSteps");
            if (sequenceSteps != value.MemberEnd() && sequenceSteps->value.IsArray()) {
                defaults.sequenceSteps.clear();
                const rapidjson::SizeType count = (std::min)(
                    sequenceSteps->value.Size(),
                    static_cast<rapidjson::SizeType>(kMaxHeroSkillSequenceSteps));
                defaults.sequenceSteps.reserve(static_cast<size_t>(count));
                for (rapidjson::SizeType index = 0; index < count; ++index)
                    defaults.sequenceSteps.push_back(ReadHeroSkillSequenceStepJson(sequenceSteps->value[index], HeroSkillSequenceStep{}));
            }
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
                const auto& tracking = settings.tracking;
                const bool oldDefault = tracking.behaviorRef.presetId == OW::Remake::kBuiltInPresetSkillProjectile &&
                    SameFloatForDefaultMigration(tracking.fov, kDefaultFovDeg) &&
                    tracking.bone == kAimBoneHead &&
                    SameFloatForDefaultMigration(tracking.hitbox, kDefaultHitboxScalePercent);
                const bool missingLegacyTracking = value.IsObject() &&
                    !value.HasMember("trackingBehaviorRef") &&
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

        struct ProjectileAimSkillEntry {
            uint64_t heroId;
            const char* skillId;
            HeroSkillSettings (*makeDefaults)();
        };
        const ProjectileAimSkillEntry* FindProjectileAimSkill(uint64_t heroId, const std::string& skillId)
        {
            static constexpr ProjectileAimSkillEntry kTable[] = {
                { static_cast<uint64_t>(OW::eHero::HERO_ANA),       "sleep-dart",    &OW::MakeAnaSleepDartDefaults },
                { static_cast<uint64_t>(OW::eHero::HERO_ANA),       "biotic-grenade",&OW::MakeAnaBioticGrenadeDefaults },
                { static_cast<uint64_t>(OW::eHero::HERO_ROADHOG),   "chain-hook",    &OW::MakeRoadhogChainHookDefaults },
                { static_cast<uint64_t>(OW::eHero::HERO_HANJO),     "storm-arrows",  &OW::MakeHanzoStormArrowsDefaults },
                { static_cast<uint64_t>(OW::eHero::HERO_TRACER),    "pulse-bomb",    &OW::MakeTracerPulseBombDefaults },
                { static_cast<uint64_t>(OW::eHero::HERO_SOLDIER76), "helix-rockets", &OW::MakeSoldierHelixRocketsDefaults },
                { static_cast<uint64_t>(OW::eHero::HERO_ECHO),      "sticky-bombs",  &OW::MakeEchoStickyBombsDefaults },
                { static_cast<uint64_t>(OW::eHero::HERO_BRIGITTE),  "whip-shot",     &OW::MakeBrigitteWhipShotDefaults },
                { static_cast<uint64_t>(OW::eHero::HERO_SIGMA),     "accretion",     &OW::MakeSigmaAccretionDefaults },
            };
            for (const auto& entry : kTable)
                if (entry.heroId == heroId && skillId == entry.skillId) return &entry;
            return nullptr;
        }
        bool IsProjectileAimSkill(uint64_t heroId, const std::string& skillId)
        {
            return FindProjectileAimSkill(heroId, skillId) != nullptr;
        }
        HeroSkillSettings ProjectileAimSkillDefaults(uint64_t heroId, const std::string& skillId)
        {
            const auto* entry = FindProjectileAimSkill(heroId, skillId);
            return entry ? entry->makeDefaults() : HeroSkillSettings{};
        }

        bool ShouldRestoreProjectileAimDefaults(uint64_t heroId,
                                                const std::string& skillId,
                                                const rapidjson::Value& value)
        {
            if (!IsProjectileAimSkill(heroId, skillId))
                return false;
            if (!value.IsObject())
                return true;

            return value.FindMember("trackingBehaviorRef") == value.MemberEnd() ||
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
            VisitTriggerPresetScalars(defaults,
                [&](const char* k, bool& v) { v = ReadJsonBool(value, k, v); },
                [&](const char* k, int& v) { v = ReadJsonInt(value, k, v); },
                [&](const char* k, float& v) { v = ReadJsonFloat(value, k, v); });
            defaults.ignoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(
                value, "visibilityMode", "ignoreInvisible", defaults.ignoreInvisible));
            defaults.boneMask = static_cast<TriggerBoneMask>(
                ReadJsonInt(value, "boneMask", static_cast<int>(defaults.boneMask)));
            return ValidateTriggerPresetValue(defaults);
        }

        GhostPreset ReadGhostPresetJson(const rapidjson::Value& value, GhostPreset defaults = {})
        {
            if (!value.IsObject())
                return ValidateGhostPresetValue(defaults);
            VisitGhostPresetScalars(defaults,
                [&](const char* k, bool& v) { v = ReadJsonBool(value, k, v); },
                [&](const char* k, int& v) { v = ReadJsonInt(value, k, v); },
                [&](const char* k, float& v) { v = ReadJsonFloat(value, k, v); });
            if (value.HasMember("boneMask")) {
                defaults.boneMask = NormalizeTriggerBoneMask(
                    static_cast<TriggerBoneMask>(ReadJsonInt(value, "boneMask", static_cast<int>(defaults.boneMask))));
            }
            return ValidateGhostPresetValue(defaults);
        }

        void LoadHeroGhostPresetStoreJson(const rapidjson::Value& storeObject)
        {
            if (!storeObject.IsObject())
                return;
            for (auto it = storeObject.MemberBegin(); it != storeObject.MemberEnd(); ++it) {
                if (!it->name.IsString() || !it->value.IsObject())
                    continue;
                uint64_t heroId = 0;
                if (!ParseStrictUint64(it->name.GetString(), heroId) || heroId == 0)
                    continue;
                heroGhostPresets[heroId] = ReadGhostPresetJson(it->value, GhostPreset{});
            }
        }

        HeroPreset ReadHeroPresetJson(const rapidjson::Value& value,
                                      HeroPreset defaults,
                                      bool legacyFovApertureValues,
                                      bool legacyAimBehaviorValues)
        {
            if (!value.IsObject())
                return ValidateHeroPresetValue(defaults);
            auto rdB = [&](const char* k, bool& v) { v = ReadJsonBool(value, k, v); };
            auto rdI = [&](const char* k, int& v) { v = ReadJsonInt(value, k, v); };
            auto rdF = [&](const char* k, float& v) { v = ReadJsonFloat(value, k, v); };
            defaults.fov = ReadJsonFov(value, "fov", defaults.fov, legacyFovApertureValues);
            VisitHeroPresetSimpleJsonFields(defaults, rdB, rdI, rdF);
            const auto aimBoneMask = value.FindMember("aimBoneMask");
            defaults.aimBoneMask = aimBoneMask != value.MemberEnd() && aimBoneMask->value.IsInt()
                ? static_cast<SkeletonBoneMask>(aimBoneMask->value.GetInt())
                : AimBoneMaskFromLegacy(defaults.bone, defaults.autoBone);
            defaults.boneSelectionMode = std::clamp(ReadJsonInt(value, "boneSelectionMode", defaults.boneSelectionMode), 0, 2);
            defaults.preferredBone = NormalizeAimBone(ReadJsonInt(value, "preferredBone", defaults.preferredBone));
            {
                const bool hasP = value.HasMember("aimPriority") && value["aimPriority"].IsInt();
                const bool hasA = value.HasMember("hitAcceptance") && value["hitAcceptance"].IsInt();
                AimPriority mp = ClampAimPriority(defaults.aimPriority);
                HitAcceptance ma = ClampHitAcceptance(defaults.hitAcceptance);
                MigrateAimTargetFields(hasP, hasP ? value["aimPriority"].GetInt() : defaults.aimPriority,
                    hasA, hasA ? value["hitAcceptance"].GetInt() : defaults.hitAcceptance,
                    defaults.aimBoneMask, defaults.boneSelectionMode, defaults.preferredBone, mp, ma);
                defaults.aimPriority = static_cast<int>(mp);
                defaults.hitAcceptance = static_cast<int>(ma);
            }
            defaults.barrierPolicy = static_cast<int>(ClampBarrierPolicy(ReadJsonInt(value, "barrierPolicy", defaults.barrierPolicy)));
            defaults.roleUtilityMode = static_cast<int>(ClampRoleUtilityMode(ReadJsonInt(value, "roleUtilityMode", defaults.roleUtilityMode)));
            defaults.hitbox = ReadJsonHitboxScaleCompat(value, "hitboxScale", "hitbox", defaults.hitbox);
            const bool hasAimBehavior = value.HasMember("aimBehavior");
            defaults.aimBehavior = NormalizeAimBehaviorForLoad(
                ReadJsonInt(value, "aimBehavior", hasAimBehavior ? defaults.aimBehavior : defaults.aimMode), legacyAimBehaviorValues);
            if (value.HasMember("behaviorRef") && value["behaviorRef"].IsObject()) {
                defaults.behaviorRef = BehaviorPresetJson::RefFromJson(value["behaviorRef"], defaults.behaviorRef);
            } else {
                defaults.behaviorRef.presetId = OW::Remake::DefaultBehaviorPresetIdForBehavior(
                    OW::Remake::BehaviorKindFromLegacyIndex(defaults.aimBehavior));
            }
            const bool hasAutoshot = value.HasMember("autoshot");
            const bool hasKeepFiring = value.HasMember("keepFiring");
            defaults.autoshot = ReadJsonBool(value, "autoshot", defaults.autoshot);
            defaults.keepFiring = ReadJsonBool(value, "keepFiring", defaults.keepFiring);
            const bool hasPredictionMode = value.HasMember("predictionMode");
            defaults.predictionMode = ReadJsonInt(value, "predictionMode", hasPredictionMode ? defaults.predictionMode : (defaults.prediction ? 1 : 2));
            defaults.predictionAlgorithm = OW::ClampPredictionAlgorithm(ReadJsonInt(value, "predictionAlgorithm", defaults.predictionAlgorithm));
            const bool hasFirePolicy = value.HasMember("firePolicy");
            defaults.firePolicy = ResolveFirePolicyWithLegacyFallback(
                ReadJsonInt(value, "firePolicy", defaults.firePolicy), defaults.aimBehavior,
                hasFirePolicy, hasKeepFiring, defaults.keepFiring, hasAutoshot, defaults.autoshot);
            defaults.aimPlan = value.HasMember("aimPlan") ? AimPlan::Json::ReadPlan(value["aimPlan"]) : AimPlan::Plan{};
            defaults.allyBoneMask = static_cast<SkeletonBoneMask>(ReadJsonInt(value, "allyBoneMask", static_cast<int>(defaults.allyBoneMask)));
            defaults.contourEnabled = ReadJsonBool(value, "contourEnabled", false);
            defaults.ignoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(value, "visibilityMode", "ignoreInvisible", defaults.ignoreInvisible));
            VisitHeroPresetCombatFields(defaults, rdB, rdI, rdF);
            if (const auto trigger = value.FindMember("trigger"); trigger != value.MemberEnd())
                defaults.trigger = ReadTriggerPresetJson(trigger->value, defaults.trigger);
            defaults.releaseConfigVersion = ReadJsonInt(value, "releaseConfigVersion", 1);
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
                        settings = ValidateHeroSkillSettingsValue(settings);
                    }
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
            heroGhostPresets.clear();
            systemGhostPreset = {};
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

            const auto ghostStore = document.FindMember("heroGhostPresets");
            if (ghostStore != document.MemberEnd())
                LoadHeroGhostPresetStoreJson(ghostStore->value);

            const auto sysGhost = document.FindMember("systemGhost");
            if (sysGhost != document.MemberEnd() && sysGhost->value.IsObject())
                systemGhostPreset = ReadGhostPresetJson(sysGhost->value, GhostPreset{});

            ValidateHeroGhostPresetsUnlocked();

            // Old hero JSON/INI stores kept projectile fields on each skill.
            // Materialize those values into the shared Profile store before
            // any UI snapshot can create default rows for the same skill.
            if (EnsureLegacySkillPredictionProfilesUnlocked())
                gLastHeroConfigNeedsSave = true;

            const bool needsSaveBeforeGeneratedSlots = gLastHeroConfigNeedsSave;
            ValidateHeroPresetsUnlocked();
            ValidateHeroSkillPresetsUnlocked();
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

            const auto ghostStore = document.FindMember("heroGhostPresets");
            if (ghostStore != document.MemberEnd())
                LoadHeroGhostPresetStoreJson(ghostStore->value);

            const auto sysGhost = document.FindMember("systemGhost");
            if (sysGhost != document.MemberEnd() && sysGhost->value.IsObject())
                systemGhostPreset = ReadGhostPresetJson(sysGhost->value, GhostPreset{});

            ValidateHeroGhostPresetsUnlocked();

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
            preset.behaviorRef.presetId = OW::Remake::DefaultBehaviorPresetIdForBehavior(
                OW::Remake::BehaviorKindFromLegacyIndex(preset.aimBehavior));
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
            slot.preset.behaviorRef.presetId = OW::Remake::DefaultBehaviorPresetIdForBehavior(
                OW::Remake::BehaviorKindFromLegacyIndex(slot.preset.aimBehavior));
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
            heroGhostPresets.clear();
            systemGhostPreset = {};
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
            heroGhostPresets.clear();
            systemGhostPreset = {};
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

        template <typename VisitBool, typename VisitInt, typename VisitFloat>
        void VisitAimbotDirectSettings(VisitBool&& onBool, VisitInt&& onInt, VisitFloat&& onFloat)
        {
            onBool("aimbotAutoshot", aimbotAutoshot);
            onBool("aimbotKeepFiring", aimbotKeepFiring);
            onBool("aimbotRequireActionHeld", aimbotRequireActionHeld);
            onInt("aimbotPredictionMode", aimbotPredictionMode);
            onBool("aimbotPredictFovEntry", aimbotPredictFovEntry);
            onFloat("aimbotMaxHead", aimbotMaxHead);
            onFloat("aimbotStickiness", aimbotStickiness);
            onFloat("aimbotPitchScale", aimbotPitchScale);
            onFloat("aimbotMaxAim", aimbotMaxAim);
            onFloat("aimbotMinCharge", aimbotMinCharge);
            onFloat("aimbotMaxCharge", aimbotMaxCharge);
            onInt("aimbotTrace", aimbotTrace);
            onInt("aimbotUnlock", aimbotUnlock);
            onFloat("aimbotLockTime", aimbotLockTime);
            onFloat("aimbotMaxDist", aimbotMaxDist);
            onFloat("aimbotMinDist", aimbotMinDist);
            onInt("aimbotAttack", aimbotAttack);
            onInt("aimbotTeam", aimbotTeam);
            onInt("aimbotPriority", aimbotPriority);
            onFloat("aimbotTrackingDeadzone", aimbotTrackingDeadzone);
            onFloat("aimbotFlickShotClampMs", aimbotFlickShotClampMs);
            onFloat("aimbotFlickPostFireDelayMs", aimbotFlickPostFireDelayMs);
            onFloat("aimbotMagneticShotIntervalMs", aimbotMagneticShotIntervalMs);
            onFloat("aimbotMagneticPostFirePauseMs", aimbotMagneticPostFirePauseMs);
            onFloat("aimbotMagneticRecoveryMs", aimbotMagneticRecoveryMs);
            onFloat("aimbotMagneticPostFireYawScale", aimbotMagneticPostFireYawScale);
            onFloat("aimbotMagneticPostFirePitchScale", aimbotMagneticPostFirePitchScale);
            onFloat("aimbotMagneticPreFireBoostWindowMs", aimbotMagneticPreFireBoostWindowMs);
            onFloat("aimbotMagneticPreFireBoostScale", aimbotMagneticPreFireBoostScale);
            onBool("aimbotFlick2ndTriggerGate", aimbotFlick2ndTriggerGate);
            onFloat("aimbotFlick2ndBoxPadding", aimbotFlick2ndBoxPadding);
            onFloat("aimbotFlick2ndInnerRadius", aimbotFlick2ndInnerRadius);
            onFloat("aimbotFlick2ndInnerSmoothScale", aimbotFlick2ndInnerSmoothScale);
            onFloat("aimbotTrackingMinCharge", aimbotTrackingMinCharge);
            onFloat("aimbotTrackingChargeFallbackMs", aimbotTrackingChargeFallbackMs);
            onBool("aimDryRun", aimDryRun);
            onInt("aimDryRunLogIntervalMs", aimDryRunLogIntervalMs);
            onInt("triggerbotMode", triggerbotMode);
            onInt("triggerbotKey", triggerbotKey);
            onFloat("triggerbotShotInterval", triggerbotShotInterval);
            onBool("triggerbotChargeAware", triggerbotChargeAware);
            onFloat("triggerbotMinCharge", triggerbotMinCharge);
            onFloat("triggerbotMaxCharge", triggerbotMaxCharge);
            onBool("triggerbotDisableWhileReloading", triggerbotDisableWhileReloading);
            onFloat("triggerbotDelayMinMs", triggerbotDelayMinMs);
            onFloat("triggerbotDelayMaxMs", triggerbotDelayMaxMs);
            onFloat("triggerbotClickHoldMaxMs", triggerbotClickHoldMaxMs);
            onBool("triggerbotReleaseOnShotConfirmed", triggerbotReleaseOnShotConfirmed);
            onBool("triggerbotHeadIntentDeferEnabled", triggerbotHeadIntentDeferEnabled);
            onFloat("triggerbotHeadIntentMaxWaitMs", triggerbotHeadIntentMaxWaitMs);
            onBool("triggerbotMaxSweepSpeedGateEnabled", triggerbotMaxSweepSpeedGateEnabled);
            onFloat("triggerbotMaxSweepSpeedDegPerSec", triggerbotMaxSweepSpeedDegPerSec);
        }

        void LoadAimbotSettingsUnlocked(const IniFile& ini)
        {
            constexpr const char* section = kAimbotSection;

            const bool hasAutoshot = KeyExists(ini, section, "aimbotAutoshot");
            const bool hasKeepFiring = KeyExists(ini, section, "aimbotKeepFiring");
            const bool hasFirePolicy = KeyExists(ini, section, "aimbotFirePolicy");
            VisitAimbotDirectSettings(
                [&](const char* key, bool& v) { v = ReadBool(ini, section, key, v); },
                [&](const char* key, int& v) { v = ReadInt(ini, section, key, v); },
                [&](const char* key, float& v) { v = ReadFixedFloat(ini, section, key, v); });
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
            aimbotIgnoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(
                ini, section, "visibilityMode", "aimbotIgnoreInvisible", aimbotIgnoreInvisible));
            aimbotContourEnabled = ReadBool(ini, section, "aimbotContourEnabled", false);
            aimPlan = AimPlan::Json::Decode(ReadString(ini,section,"aimPlanJson","{}"));
            activeBehaviorRef.presetId = ReadInt(ini, section, "activeBehaviorPresetId", activeBehaviorRef.presetId);
            OW::Remake::NormalizeBehaviorPresetRef(activeBehaviorRef);
            aimbotBoneMask = static_cast<SkeletonBoneMask>(
                ReadInt(ini, section, "aimbotBoneMask", static_cast<int>(aimbotBoneMask)));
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
            aimVerboseLog = ReadBool(ini, section, "aimVerboseLog", aimVerboseLog);
            if (aimVerboseLogSessionOverride) {
                aimVerboseLogPersistedPreference = aimVerboseLog;
                aimVerboseLog = true;
            }
            triggerbotIgnoreInvisible = LegacyIgnoreInvisible(ReadTargetVisibilityMode(
                ini, section, "triggerVisibilityMode", "triggerbotIgnoreInvisible", triggerbotIgnoreInvisible));
            triggerbotBoneMask = static_cast<TriggerBoneMask>(
                ReadInt(ini, section, "triggerbotBoneMask", static_cast<int>(triggerbotBoneMask)));

            triggerbotToggleActive = false;
            triggerbotToggleActive2 = false;
            triggerbotLastFireTick = 0;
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

        template <typename Vec, typename Reader>
        void LoadPresetVector(const IniFile& ini, const char* countKey, int maxCount, const char* sectionFmt, Vec& dst, Reader&& readFn)
        {
            const int count = std::clamp(ReadInt(ini, kAimMethodSection, countKey, 0), 0, maxCount);
            dst.clear(); dst.reserve(static_cast<size_t>(count));
            for (int i = 0; i < count; ++i) {
                char sec[64] = {}; std::snprintf(sec, sizeof(sec), sectionFmt, i);
                if (SectionExists(ini, sec)) dst.push_back(readFn(ini, sec, i));
            }
            ValidateAimCustomPresetsUnlocked();
        }

        void LoadAimCustomPresetsUnlocked(const IniFile& ini)
        {
            LoadPresetVector(ini, "dynamicFovPresetCount", kMaxAimCustomPresets, "DynamicFovPreset.%d", dynamicFovPresets, ReadDynamicFovPresetSection);
        }

        void LoadAimMethodSettingsUnlocked(const IniFile& ini)
        {
            constexpr const char* section = kAimMethodSection;
            flickRepeatWindowMs = OW::FlickRepeat::WindowMs(ReadFixedFloat(
                ini, section, "flickRepeatWindowMs", flickRepeatWindowMs));
            flickRepeatMaxSpeedDegPerSec = OW::FlickRepeat::MaxSpeedDegPerSec(ReadFixedFloat(
                ini, section, "flickRepeatMaxSpeedDegPerSec", flickRepeatMaxSpeedDegPerSec));
            aimMethod = ClampAimMethodIndex(ReadInt(ini, section, "aimMethod", aimMethod));
            LoadAimCustomPresetsUnlocked(ini);
        }

        void SaveAimbotSettingsUnlocked(const std::string& path)
        {
            constexpr const char* section = kAimbotSection;
            VisitAimbotDirectSettings(
                [&](const char* key, bool v) { WriteBoolValue(path, section, key, v); },
                [&](const char* key, int v) { WriteIntValue(path, section, key, v); },
                [&](const char* key, float v) { WriteFixedFloatValue(path, section, key, v); });
            WriteFixedFloatValue(path, section, "aimbotFovEntryPredictionMs", ClampFovEntryPredictionMs(aimbotFovEntryPredictionMs));
            WriteFixedFloatValue(path, section, "aimbotFovEntryMaxOutsideDeg", ClampFovEntryMaxOutsideDeg(aimbotFovEntryMaxOutsideDeg));
            WriteIntValue(path, section, "aimBehavior", aimBehavior);
            WriteIntValue(path, section, "aimbotFirePolicy", aimbotFirePolicy);
            WriteIntValue(path, section, "visibilityMode",
                static_cast<int>(TargetVisibilityFromLegacyIgnoreInvisible(aimbotIgnoreInvisible)));
            WriteBoolValue(path, section, "aimbotContourEnabled", aimbotContourEnabled);
            WriteStringValue(path,section,"aimPlanJson",AimPlan::Json::Encode(aimPlan).c_str());
            OW::Remake::BehaviorPresetRef normRef = activeBehaviorRef;
            OW::Remake::NormalizeBehaviorPresetRef(normRef);
            WriteIntValue(path, section, "activeBehaviorPresetId", normRef.presetId);
            WriteIntValue(path, section, "aimbotBoneMask", static_cast<int>(aimbotBoneMask));
            WriteIntValue(path, section, "aimbotFlick2ndInnerMethod", ClampAimMethodOverride(aimbotFlick2ndInnerMethod));
            WriteBoolValue(path, section, "aimVerboseLog",
                aimVerboseLogSessionOverride ? aimVerboseLogPersistedPreference : aimVerboseLog);
            WriteIntValue(path, section, "triggerVisibilityMode",
                static_cast<int>(TargetVisibilityFromLegacyIgnoreInvisible(triggerbotIgnoreInvisible)));
            WriteIntValue(path, section, "triggerbotBoneMask", static_cast<int>(triggerbotBoneMask));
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
            WriteIntValue(path, kAimMethodSection, "dynamicFovPresetCount", static_cast<int>(dynamicFovPresets.size()));
            for (size_t i = 0; i < dynamicFovPresets.size(); ++i) {
                char sec[64] = {}; std::snprintf(sec, sizeof(sec), "DynamicFovPreset.%zu", i);
                WriteDynamicFovPresetSection(path, sec, dynamicFovPresets[i], static_cast<int>(i));
            }
        }

        void SaveAimMethodSettingsUnlocked(const std::string& path)
        {
            constexpr const char* section = kAimMethodSection;
            WriteIntValue(path, section, "aimMethod", ClampAimMethodIndex(aimMethod));
            WriteFixedFloatValue(path, section, "flickRepeatWindowMs", OW::FlickRepeat::WindowMs(flickRepeatWindowMs));
            WriteFixedFloatValue(path, section, "flickRepeatMaxSpeedDegPerSec", OW::FlickRepeat::MaxSpeedDegPerSec(flickRepeatMaxSpeedDegPerSec));
            SaveAimCustomPresetsUnlocked(path);
        }

        template <typename VisitBool, typename VisitInt, typename VisitFloat>
        void VisitGlobalDirectSettings(VisitBool&& onBool, VisitInt&& onInt, VisitFloat&& onFloat)
        {
            onBool("draw_hp_pack", draw_hp_pack);
            onBool("crosscircle", crosscircle);
            onBool("eyeray", eyeray);
            onBool("draw_info", draw_info);
            onBool("drawbattletag", drawbattletag);
            onBool("drawhealth", drawhealth);
            onBool("healthbar", healthbar);
            onBool("healthbar2", healthbar2);
            onBool("dist", dist);
            onFloat("visualMaxDist", visualMaxDist);
            onBool("name", name);
            onBool("ult", ult);
            onBool("draw_skel", draw_skel);
            onBool("draw_avatar", draw_avatar);
            onBool("draw_hitbox", draw_hitbox);
            onBool("skillinfo", skillinfo);
            onInt("ultimateRosterFilter", ultimateRosterFilter);
            onBool("showOverlayInfo", showOverlayInfo);
            onBool("showSlotStatus", showSlotStatus);
            onInt("heroStatusStyle", heroStatusStyle);
            onFloat("radarPosX", radarPosX);
            onFloat("radarPosY", radarPosY);
            onFloat("radarScale", radarScale);
            onFloat("slotPosX", slotPosX);
            onFloat("slotPosY", slotPosY);
            onFloat("heroStatusPosX", heroStatusPosX);
            onFloat("heroStatusPosY", heroStatusPosY);
            onFloat("heroStatusScale", heroStatusScale);
            onBool("radar", radar);
            onBool("radarline", radarline);
            onBool("drawline", drawline);
            onBool("draw_fov", draw_fov);
            onBool("drawTrackingDeadzones", drawTrackingDeadzones);
            onBool("boxPerfMode", boxPerfMode);
            onBool("boxPerfFastRect", boxPerfFastRect);
            onInt("MenuToggleKey", MenuToggleKey);
            onInt("CacheRefreshKey", CacheRefreshKey);
            onInt("ReconnectKey", ReconnectKey);
            onInt("remoteCursorKey", remoteCursorKey);
            onInt("remoteCursorHostWidth", remoteCursorHostWidth);
            onInt("remoteCursorHostHeight", remoteCursorHostHeight);
            onBool("overlayTransparentBackground", overlayTransparentBackground);
            onInt("manualScreenWidth", manualScreenWidth);
            onInt("manualScreenHeight", manualScreenHeight);
        }

        void LoadGlobalSettingsUnlocked(const IniFile& ini)
        {
            constexpr const char* section = "Global";
            VisitGlobalDirectSettings(
                [&](const char* key, bool& v) { v = ReadBool(ini, section, key, v); },
                [&](const char* key, int& v) { v = ReadInt(ini, section, key, v); },
                [&](const char* key, float& v) { v = ReadFixedFloat(ini, section, key, v); });
            gameOutlines = ReadBool(ini, section, "gameOutlines", false);
            gameOutlineVisibleOnly = ReadBool(ini, section, "gameOutlineVisibleOnly", false);
            gameOutlineRainbow = ReadBool(ini, section, "gameOutlineRainbow", false);
            gameOutlineTargetColor = ReadBool(ini, section, "gameOutlineTargetColor", true);
            remoteCursorMode = ReadInt(ini, section, "remoteCursorMode", remoteCursorMode);
            remoteCursorDelta = std::strtoll(ReadString(ini, section, "remoteCursorDelta", "0").c_str(), nullptr, 10);
            uiLanguage = ReadInt(ini, section, "uiLanguage", uiLanguage);
            overlayFrameLimit = ReadInt(ini, section, "overlayFrameLimit", overlayFrameLimit);
            entityHotRateHz.store(
                NormalizeEntityHotRateHz(
                    ReadInt(ini, section, "entityHotRateHz", entityHotRateHz.load(std::memory_order_acquire))),
                std::memory_order_release);
            LoadColor(ini, section, "overlaySolidBackgroundColor", overlaySolidBackgroundColor);
            overlaySolidBackgroundColor.w = 1.0f;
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
            autoScopedZoomCompensation = ReadBool(
                ini,
                KeyExists(ini, "Output", "autoScopedZoomCompensation") ? "Output" : section,
                "autoScopedZoomCompensation",
                autoScopedZoomCompensation);
            scopedRelativeSensitivityPercent = ReadFixedFloat(
                ini,
                KeyExists(ini, "Output", "scopedRelativeSensitivityPercent") ? "Output" : section,
                "scopedRelativeSensitivityPercent",
                scopedRelativeSensitivityPercent);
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
            WriteBoolValue(path, "Output", "autoScopedZoomCompensation", autoScopedZoomCompensation);
            WriteFixedFloatValue(path, "Output", "scopedRelativeSensitivityPercent", scopedRelativeSensitivityPercent);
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
            struct FloatSpec { const char* name; float* ptr; float lo; float hi; float def; };
            for (const FloatSpec& s : {
                FloatSpec{"radarPosX", &radarPosX, 0.0f, 1.0f, 1.0f},
                FloatSpec{"radarPosY", &radarPosY, 0.0f, 1.0f, 1.0f},
                FloatSpec{"radarScale", &radarScale, 0.35f, 2.5f, 1.3f},
                FloatSpec{"slotPosX", &slotPosX, 0.0f, 1.0f, 0.0f},
                FloatSpec{"slotPosY", &slotPosY, 0.0f, 1.0f, 0.5f},
                FloatSpec{"heroStatusPosX", &heroStatusPosX, 0.0f, 1.0f, 0.12f},
                FloatSpec{"heroStatusPosY", &heroStatusPosY, 0.0f, 1.0f, 0.0f},
                FloatSpec{"heroStatusScale", &heroStatusScale, 0.35f, 2.5f, 0.7f},
                FloatSpec{"Fov", &Fov, kMinFovDeg, kMaxFovDeg, kDefaultFovDeg},
                FloatSpec{"Fov2", &Fov2, kMinFovDeg, kMaxFovDeg, kDefaultFovDeg},
                FloatSpec{"Smooth", &Smooth, 0.0f, 300.0f, 100.0f},
                FloatSpec{"hitbox", &hitbox, kMinHitboxScalePercent, kMaxHitboxScalePercent, kDefaultHitboxScalePercent},
                FloatSpec{"Tracking_smooth", &Tracking_smooth, 0.0f, 300.0f, 100.0f},
                FloatSpec{"Flick_smooth", &Flick_smooth, 0.0f, 300.0f, 100.0f},
                FloatSpec{"comarea", &comarea, 0.0f, 20.0f, 0.01f},
                FloatSpec{"comspeed", &comspeed, 0.0f, 20.0f, 0.5f},
                FloatSpec{"aimbotMaxHead", &aimbotMaxHead, 0.0f, 100.0f, 100.0f},
                FloatSpec{"aimbotStickiness", &aimbotStickiness, 0.0f, 100.0f, 100.0f},
                FloatSpec{"aimbotPitchScale", &aimbotPitchScale, 0.1f, 3.0f, 1.0f},
                FloatSpec{"aimbotMaxAim", &aimbotMaxAim, 0.0f, 100.0f, 100.0f},
                FloatSpec{"aimbotMinCharge", &aimbotMinCharge, 0.0f, 100.0f, 5.0f},
                FloatSpec{"aimbotMaxCharge", &aimbotMaxCharge, 0.0f, 100.0f, 100.0f},
                FloatSpec{"aimbotTrackingMinCharge", &aimbotTrackingMinCharge, 0.0f, 150.0f, 0.0f},
                FloatSpec{"aimbotTrackingChargeFallbackMs", &aimbotTrackingChargeFallbackMs, 0.0f, 10000.0f, 0.0f},
                FloatSpec{"aimbotLockTime", &aimbotLockTime, 0.0f, 5000.0f, 20.0f},
                FloatSpec{"aimbotMaxDist", &aimbotMaxDist, 0.0f, 500.0f, 100.0f},
                FloatSpec{"aimbotMinDist", &aimbotMinDist, 0.0f, 500.0f, 0.0f},
                FloatSpec{"aimbotFlick2ndBoxPadding", &aimbotFlick2ndBoxPadding, 0.0f, 80.0f, 8.0f},
                FloatSpec{"aimbotFlick2ndInnerRadius", &aimbotFlick2ndInnerRadius, 0.0f, 250.0f, 34.0f},
                FloatSpec{"aimbotFlick2ndInnerSmoothScale", &aimbotFlick2ndInnerSmoothScale, 0.1f, 1.0f, 0.55f},
                FloatSpec{"visualMaxDist", &visualMaxDist, 0.0f, 1000.0f, 100.0f},
                FloatSpec{"lasthealth", &lasthealth, 0.0f, 1000.0f, 0.0f},
                FloatSpec{"health", &health, 0.0f, 1000.0f, 0.0f},
            }) ClampFloatSetting(s.name, *s.ptr, s.lo, s.hi, s.def);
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
            aimbotFlick2ndInnerMethod = ClampAimMethodOverride(aimbotFlick2ndInnerMethod);

            ClampSetting("triggerbotMode", triggerbotMode, 0, 2, 0);
            ClampSetting("triggerbotKey", triggerbotKey, 0, MaxActivationKeyIndex(), 1);
            if (triggerbotMode == 2) {
                triggerbotKey = OW::Labels::kAimActivationKeyNoneIndex;
                triggerbotToggleActive = false;
            }
            ClampFloatSetting("triggerbotShotInterval", triggerbotShotInterval, 0.0f, 100.0f, 0.0f);
            ClampFloatSetting("triggerbotMinCharge", triggerbotMinCharge, 0.0f, 150.0f, 30.0f);
            ClampFloatSetting("triggerbotMaxCharge", triggerbotMaxCharge, triggerbotMinCharge, 150.0f, 100.0f);
            ClampFloatSetting("triggerbotDelayMinMs", triggerbotDelayMinMs, 0.0f, 200.0f, 0.0f);
            ClampFloatSetting("triggerbotDelayMaxMs", triggerbotDelayMaxMs, triggerbotDelayMinMs, 200.0f, 0.0f);
            ClampFloatSetting("triggerbotClickHoldMaxMs", triggerbotClickHoldMaxMs, 16.0f, 80.0f, 36.0f);
            ClampFloatSetting("triggerbotHeadIntentMaxWaitMs", triggerbotHeadIntentMaxWaitMs, 15.0f, 70.0f, 40.0f);
            ClampFloatSetting("triggerbotMaxSweepSpeedDegPerSec", triggerbotMaxSweepSpeedDegPerSec, 100.0f, 1000.0f, 450.0f);
            ValidateHeroGhostPresetsUnlocked();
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
            ValidateAimCustomPresetsUnlocked();
            ClampSetting("aimbotPredictionMode", aimbotPredictionMode, 0, 2, 0);
            aimbotPredictionMode = 0;
            Prediction = true;
            aimbotFovEntryPredictionMs = ClampFovEntryPredictionMs(aimbotFovEntryPredictionMs);
            aimbotFovEntryMaxOutsideDeg = ClampFovEntryMaxOutsideDeg(aimbotFovEntryMaxOutsideDeg);
            aimBehavior = ClampAimBehaviorIndex(aimBehavior);
            ClampSetting("aimbotFirePolicy", aimbotFirePolicy, 0, 6, 0);
            DeriveLegacyFireFlagsFromPolicy(
                aimbotFirePolicy,
                aimbotKeepFiring,
                aimbotAutoshot);
            ApplyAimMode(IsTrackingBehavior(aimBehavior) ? 0 : 1);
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
                ClampFloatSetting("scopedRelativeSensitivityPercent", scopedRelativeSensitivityPercent, 10.0f, 100.0f, 37.89f);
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
            Diagnostics::Aim("config.validated outputEnabled=%d deviceType=%d ip=%s commandPort=%d monitorPortSetting=%d effectiveMonitorPort=%d manualOverride=%d countsPerRadian=%.6f calibratedCountsPerRadian=%.6f calibratedPitchCountsPerRadian=%.6f baseCountsPerRadian=%.6f gameMouseSensitivity=%.6f effectiveGameMouseSensitivity=%.6f referenceGameSensitivity=%.6f autoScaleByGameSensitivity=%d autoReadGameMouseSensitivity=%d autoDetected=%d hostMouseDpi=%.6f yawCountsPerRadian=%.6f pitchCountsPerRadian=%.6f inputDelayMs=%d suppressWhileMenuOpen=%d aimKey=%d trackingSmooth=%.6f flickSmooth=%.6f aimMethod=%d behaviorPresetId=%d",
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
                activeBehaviorRef.presetId);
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
            LogConfig(level, "Dump: aim flick2nd triggerGate=%s boxPadding=%.3f innerRadius=%.3f innerSmoothScale=%.3f",
                ToText(aimbotFlick2ndTriggerGate).c_str(),
                aimbotFlick2ndBoxPadding, aimbotFlick2ndInnerRadius, aimbotFlick2ndInnerSmoothScale);
            LogConfig(level, "Dump: magnetic phase intervalMs=%.3f postPauseMs=%.3f recoveryMs=%.3f pauseScale=(yaw=%.3f,pitch=%.3f) preFire=(windowMs=%.3f,scale=%.3f)",
                aimbotMagneticShotIntervalMs,
                aimbotMagneticPostFirePauseMs,
                aimbotMagneticRecoveryMs,
                aimbotMagneticPostFireYawScale,
                aimbotMagneticPostFirePitchScale,
                aimbotMagneticPreFireBoostWindowMs,
                aimbotMagneticPreFireBoostScale);
            LogConfig(level, "Dump: remake behaviorPreset id=%d name=%s gate=%s planner=%s renderer=%s countModel=%s q16=%s speedScale=%.1f",
                activeResolvedBehaviorPreset.id,
                activeResolvedBehaviorPreset.name.c_str(),
                OW::Remake::EngagementGateName(activeResolvedBehaviorPreset.engagementGate),
                OW::Remake::TrajectoryPlannerName(activeResolvedBehaviorPreset.planner),
                OW::Remake::OutputRendererName(activeResolvedBehaviorPreset.renderer),
                OW::Remake::CountConversionKindName(activeResolvedBehaviorPreset.countModel),
                ToText(activeResolvedBehaviorPreset.useQ16Convergence).c_str(),
                activeResolvedBehaviorPreset.speedScale);
            LogConfig(level, "Dump: hero GenjiBlade=%s AutoShiftGenji=%s",
                ToText(GenjiBlade).c_str(), ToText(AutoShiftGenji).c_str());
            LogConfig(level, "Dump: shoot shooted=%s lasttime=%d reloading=%s",
                ToText(shooted).c_str(), lasttime, ToText(reloading).c_str());
            LogConfig(level, "Dump: output enabled=%s deviceType=%d ip=%s commandPort=%d monitorPortSetting=%d effectiveMonitorPort=%d manualOverride=%s mac=%s comPort=%s countsPerRadian=%.3f calibratedCountsPerRadian=%.3f calibratedPitchCountsPerRadian=%.3f gameMouseSensitivity=%.3f effectiveGameMouseSensitivity=%.3f referenceGameSensitivity=%.3f autoScaleByGameSensitivity=%s autoReadGameMouseSensitivity=%s autoDetectedGameSensitivity=%s autoScopedZoomCompensation=%s scopedRelativeSensitivityPercent=%.2f hostMouseDpi=%.3f detectedHostMouseDpi=%.3f hostMouseDpiAutoDetected=%s inputDelayMs=%d debugLog=%s suppressWhileMenuOpen=%s",
                ToText(outputEnabled).c_str(), outputDeviceType, outputIp, outputPort, outputMonitorPort,
                EffectiveOutputMonitorPort(), ToText(outputMonitorPortManualOverride).c_str(), outputMac,
                outputComPort, outputCountsPerRadian, calibratedCountsPerRadian, calibratedPitchCountsPerRadian,
                gameMouseSensitivity, EffectiveGameMouseSensitivity(), referenceGameSensitivity,
                ToText(autoScaleByGameSensitivity).c_str(),
                ToText(autoReadGameMouseSensitivity).c_str(),
                ToText(gameMouseSensitivityAutoDetected).c_str(),
                ToText(autoScopedZoomCompensation).c_str(),
                scopedRelativeSensitivityPercent,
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
        gSystemHeroFallbackReady = false;
        SyncSystemHeroFallbackPresetIdUnlocked();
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
        SyncSystemHeroFallbackPresetIdUnlocked();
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
        SyncSystemHeroFallbackPresetIdUnlocked();
    }

    GhostPreset ValidateGhostPreset(GhostPreset preset)
    {
        return ValidateGhostPresetValue(std::move(preset));
    }

    GhostPreset GetSystemGhostPreset()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority(false);
        return ValidateGhostPresetValue(systemGhostPreset);
    }

    void SetSystemGhostPreset(const GhostPreset& preset)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        systemGhostPreset = ValidateGhostPresetValue(preset);
        if (systemGhostPreset.mode == 2)
            ghostToggleActive = false;
    }

    bool HasHeroGhostPreset(uint64_t heroId)
    {
        if (heroId == 0)
            return false;
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority(false);
        return heroGhostPresets.find(heroId) != heroGhostPresets.end();
    }

    GhostPreset GetHeroGhostPresetOrDefault(uint64_t heroId)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority(false);
        if (heroId != 0) {
            const auto it = heroGhostPresets.find(heroId);
            if (it != heroGhostPresets.end())
                return ValidateGhostPresetValue(it->second);
        }
        return ValidateGhostPresetValue(systemGhostPreset);
    }

    void SetHeroGhostPreset(uint64_t heroId, const GhostPreset& preset)
    {
        if (heroId == 0) {
            SetSystemGhostPreset(preset);
            return;
        }
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        const GhostPreset validated = ValidateGhostPresetValue(preset);
        heroGhostPresets[heroId] = validated;
        if (validated.mode == 2)
            ghostToggleActive = false;
    }

    void ClearHeroGhostPreset(uint64_t heroId)
    {
        if (heroId == 0)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        heroGhostPresets.erase(heroId);
    }

    GhostPreset ResolveEffectiveGhostPreset(uint64_t heroId)
    {
        ScopedConfigRead readScope;
        if (heroId != 0) {
            const auto& store = Read_heroGhostPresets();
            const auto it = store.find(heroId);
            if (it != store.end())
                return ValidateGhostPresetValue(it->second);
        }
        return ValidateGhostPresetValue(Read_systemGhostPreset());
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
            WriteIntValue(path, kMetaSection, kRemakeSchemaVersionKey, OW::Remake::kRemakeSchemaVersion);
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
            rapidjson::StringBuffer globalBuf;
            rapidjson::Writer<rapidjson::StringBuffer> globalWriter(globalBuf);
            value.Accept(globalWriter);
            WriteStringValue(path, kAimbotSection, "globalDefaultsJson", globalBuf.GetString());

            VisitGlobalDirectSettings(
                [&](const char* key, bool v) { WriteBoolValue(path, "Global", key, v); },
                [&](const char* key, int v) { WriteIntValue(path, "Global", key, v); },
                [&](const char* key, float v) { WriteFixedFloatValue(path, "Global", key, v); });
            WriteBoolValue(path, "Global", "gameOutlines", gameOutlines);
            WriteBoolValue(path, "Global", "gameOutlineVisibleOnly", gameOutlineVisibleOnly);
            WriteBoolValue(path, "Global", "gameOutlineRainbow", gameOutlineRainbow);
            WriteBoolValue(path, "Global", "gameOutlineTargetColor", gameOutlineTargetColor);
            WriteIntValue(path, "Global", "remoteCursorMode", std::clamp(remoteCursorMode, 0, 2));
            WriteStringValue(path, "Global", "remoteCursorDelta", std::to_string(remoteCursorDelta).c_str());
            DeleteValue(path, "Global", "lastConfigProfile");
            WriteIntValue(path, "Global", "uiLanguage", ClampUiLanguage(uiLanguage));
            WriteIntValue(path, "Global", "overlayFrameLimit", std::clamp(overlayFrameLimit, 0, 2000));
            WriteIntValue(path, "Global", "entityHotRateHz",
                NormalizeEntityHotRateHz(entityHotRateHz.load(std::memory_order_acquire)));
            WriteColor(path, "Global", "overlaySolidBackgroundColor", overlaySolidBackgroundColor);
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
            std::shared_ptr<const std::string> behaviorPresets;
            bool operator==(const PersistedConfigContents& other) const {
                const bool sameHeroes = heroes == other.heroes ||
                    (heroes && other.heroes && *heroes == *other.heroes);
                const bool samePresets = behaviorPresets == other.behaviorPresets ||
                    (behaviorPresets && other.behaviorPresets && *behaviorPresets == *other.behaviorPresets);
                return system == other.system && sameHeroes && samePresets;
            }
        };
        struct HeroDocumentCache {
            std::string path;
            uint64_t configVersion = 0;
            uint64_t predictionProfilesVersion = 0;
            std::shared_ptr<const V2::HeroSettings::Store> settings;
            std::shared_ptr<const std::string> contents;
        } heroDocumentCache;
        struct BehaviorPresetsCache {
            std::string path;
            uint64_t configVersion = 0;
            std::shared_ptr<const std::string> contents;
        } behaviorPresetsCache;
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
            if (!reuseHeroDocument || !behaviorPresetsCache.contents ||
                behaviorPresetsCache.path != path ||
                behaviorPresetsCache.configVersion != configValuesVersion) {
                auto nextPresets = std::make_shared<const std::string>(
                    BehaviorPresetJson::EncodeLibrary(behaviorPresets, false));
                if (behaviorPresetsCache.contents && *behaviorPresetsCache.contents == *nextPresets)
                    nextPresets = behaviorPresetsCache.contents;
                behaviorPresetsCache = { path, configValuesVersion, std::move(nextPresets) };
            }
            contents.behaviorPresets = behaviorPresetsCache.contents;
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
                ApplyHeroPresetUnlocked(ReadHeroPresetJson(defaults, MakeHeroPresetFromCurrentUnlocked(), false, false), /*syncHumanizer=*/false);
        }

        void ApplyLoadedHeroPresetsUnlocked(uint64_t heroId, bool syncHumanizer = true)
        {
            if (heroId == 0)
                return;

            HeroPreset preset{};
            if (TryGetHeroPresetFromStore(HeroPresetSlotKind::Aim, heroId, preset))
                ApplyHeroAimPresetUnlocked(preset, syncHumanizer);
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
        std::vector<OW::Remake::BehaviorPreset> loadedBehaviorPresets;
        if (!ReadBehaviorPresetsForLoad(BehaviorPresetsPath(path), loadedBehaviorPresets))
            return ConfigLoadResult::Failed;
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
        SyncSystemHeroFallbackPresetIdUnlocked();

        IniFile ini;
        if (!LoadIniFile(path, ini)) {
            config_version = kCurrentConfigVersion;
            behaviorPresets = std::move(loadedBehaviorPresets);
            nextBehaviorPresetId = (std::max)(
                OW::Remake::kBuiltInPresetCount,
                NextCustomPresetId(behaviorPresets));
            migrationSaved = LoadHeroConfigOrMigrateUnlocked(HeroConfigPath(path), nullptr, &heroDocument);
            LogConfig(Diagnostics::LogLevel::Warn,
                "%s is missing or unreadable; using all documented defaults.",
                path.c_str());
            gSystemHeroFallback = MakeHeroPresetFromCurrentUnlocked();
            gSystemHeroFallbackReady = true;
            SyncSystemHeroFallbackPresetIdUnlocked();
            ApplyLoadedHeroPresetsUnlocked(heroId, /*syncHumanizer=*/false);
            ValidateUnlocked();
            DumpUnlocked(Diagnostics::LogLevel::Debug);
            return migrationSaved ? ConfigLoadResult::Loaded : ConfigLoadResult::MigrationSaveFailed;
        }

        const int fileVersion = ReadInt(ini, kMetaSection, kVersionKey, 0);
        if (fileVersion > kCurrentConfigVersion) {
            config_version = kCurrentConfigVersion;
            behaviorPresets = std::move(loadedBehaviorPresets);
            nextBehaviorPresetId = (std::max)(
                OW::Remake::kBuiltInPresetCount,
                NextCustomPresetId(behaviorPresets));
            LogConfig(Diagnostics::LogLevel::Warn,
                "Config version %d is newer than supported version %d; resetting to defaults.",
                fileVersion, kCurrentConfigVersion);
            migrationSaved = LoadHeroConfigOrMigrateUnlocked(HeroConfigPath(path), nullptr, &heroDocument);
            gSystemHeroFallback = MakeHeroPresetFromCurrentUnlocked();
            gSystemHeroFallbackReady = true;
            SyncSystemHeroFallbackPresetIdUnlocked();
            ApplyLoadedHeroPresetsUnlocked(heroId, /*syncHumanizer=*/false);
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

        behaviorPresets = std::move(loadedBehaviorPresets);
        nextBehaviorPresetId = (std::max)(
            OW::Remake::kBuiltInPresetCount,
            NextCustomPresetId(behaviorPresets));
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
        migrationSaved = LoadHeroConfigOrMigrateUnlocked(HeroConfigPath(path), &ini, &heroDocument, true);
        gSystemHeroFallback = MakeHeroPresetFromCurrentUnlocked();
        gSystemHeroFallbackReady = true;
        SyncSystemHeroFallbackPresetIdUnlocked();
        ApplyLoadedHeroPresetsUnlocked(heroId, /*syncHumanizer=*/false);
        ValidateUnlocked();
        const bool migratedModes = heroDocument.IsNull() || ReadJsonInt(heroDocument, "version", 1) < 19;
        if ((needsMigration || migratedModes) && !SaveSystemConfigUnlocked(path)) migrationSaved = false;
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
            std::string behaviorPresetsPath;
            std::string fallbackProfileName;
            std::string systemComparable;
            std::vector<IniWriteOp> iniOps;
            std::shared_ptr<const ConfigValues> configSnapshot;
            std::shared_ptr<const V2::HeroSettings::Store> heroSettings;
            std::shared_ptr<const std::string> compactBehaviorPresets;
            uint64_t configVersion = 0;
            uint64_t profilesVersion = 0;
        };

        bool PrepareAllConfigSaveSnapshotLocked(const std::string& path, AllConfigSaveSnapshot& out)
        {
            const std::string heroPath = HeroConfigPath(path);
            const std::string presetsPath = BehaviorPresetsPath(path);
            {
                ScopedConfigAuthority authority(true);
                if (!HeroSaveAllowed(heroPath)) return false;
                if (!BehaviorPresetsSaveAllowed(presetsPath)) return false;
                ValidateUnlocked();
                CaptureSystemOpsUnlocked(path, out.systemComparable, out.iniOps);
                out.fallbackProfileName = configFileName;
                out.heroSettings = V2::HeroSettings::Snapshot();
                out.profilesVersion = predictionProfilesVersion.load(std::memory_order_acquire);
            }
            out.path = path;
            out.heroPath = heroPath;
            out.behaviorPresetsPath = presetsPath;
            out.configSnapshot = EnsurePublishedSnapshotUnlocked();
            out.configVersion = configValuesVersion;
            return true;
        }

        bool WriteAllConfigSnapshotUnlockedIo(const AllConfigSaveSnapshot& snap,
                                              std::shared_ptr<const std::string>& outCompactHero,
                                              std::shared_ptr<const std::string>* outCompactPresets = nullptr)
        {
            // Persist BehaviorPreset definitions FIRST so a failed write can never leave
            // config.ini or config.heroes.json referencing dangling preset IDs on disk.
            if (snap.configSnapshot) {
                const auto& presets = snap.configSnapshot->behaviorPresets.Read();
                std::string presetErr;
                if (!BehaviorPresetJson::SaveLibraryAtomic(snap.behaviorPresetsPath, presets, &presetErr)) {
                    PersistenceError() = "Behavior presets were not saved; system/hero unchanged. " + presetErr;
                    return false;
                }
                if (outCompactPresets) {
                    *outCompactPresets = std::make_shared<const std::string>(
                        BehaviorPresetJson::EncodeLibrary(presets, false));
                }
            }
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
                                                std::shared_ptr<const std::string> savedCompactHero,
                                                std::shared_ptr<const std::string> savedCompactPresets = nullptr)
        {
            if (heroDocumentCache.contents && savedCompactHero && *heroDocumentCache.contents == *savedCompactHero)
                savedCompactHero = heroDocumentCache.contents;
            if (behaviorPresetsCache.contents && savedCompactPresets && *behaviorPresetsCache.contents == *savedCompactPresets)
                savedCompactPresets = behaviorPresetsCache.contents;
            if (configValuesVersion == snap.configVersion) {
                if (savedCompactPresets) {
                    behaviorPresetsCache = {
                        snap.path,
                        snap.configVersion,
                        savedCompactPresets
                    };
                }
                if (predictionProfilesVersion.load(std::memory_order_acquire) == snap.profilesVersion &&
                    V2::HeroSettings::Snapshot() == snap.heroSettings) {
                    heroDocumentCache = {
                        snap.path,
                        snap.configVersion,
                        snap.profilesVersion,
                        snap.heroSettings,
                        savedCompactHero
                    };
                }
            }
            if (autoSave.path == snap.path) {
                autoSave.saved = PersistedConfigContents{ snap.systemComparable, savedCompactHero, savedCompactPresets };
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
            std::shared_ptr<const std::string> savedCompactPresets;
            if (!WriteAllConfigSnapshotUnlockedIo(snap, savedCompactHero, &savedCompactPresets))
                return AsyncSaveAttempt::Failed;
            {
                std::lock_guard<std::mutex> lock(mutex);
                CommitSavedAllConfigAutoSaveLocked(snap, std::move(savedCompactHero), std::move(savedCompactPresets));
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
            const std::string presetsPath = BehaviorPresetsPath(path);

            AllConfigSaveSnapshot saveSnap;
            bool shouldSave = false;
            for (int attempt = 0; attempt < 2; ++attempt) {
                // Phase 1: briefly hold Config::mutex to capture comparable system text and decide
                // whether hero JSON or behavior presets JSON comparison caches must be rebuilt outside Config::mutex.
                std::string currentSystem;
                std::shared_ptr<const std::string> cachedHeroContents;
                std::shared_ptr<const std::string> cachedPresetsContents;
                std::shared_ptr<const ConfigValues> heroBuildSnapshot;
                std::shared_ptr<const V2::HeroSettings::Store> heroBuildSettings;
                std::string heroBuildFallbackName;
                uint64_t heroBuildConfigVersion = 0;
                uint64_t heroBuildProfilesVersion = 0;
                bool needsReset = false;
                bool needsHeroBuild = false;
                bool needsPresetsBuild = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    {
                        ScopedConfigAuthority authority(false);
                        if (!HeroSaveAllowed(heroPath) || !BehaviorPresetsSaveAllowed(presetsPath))
                            return AutoSaveResult::Failed;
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
                        needsPresetsBuild = needsReset || !behaviorPresetsCache.contents ||
                            behaviorPresetsCache.path != path ||
                            behaviorPresetsCache.configVersion != heroBuildConfigVersion;
                        if (needsHeroBuild) {
                            heroBuildFallbackName = configFileName;
                        } else {
                            cachedHeroContents = heroDocumentCache.contents;
                        }
                        if (!needsPresetsBuild) {
                            cachedPresetsContents = behaviorPresetsCache.contents;
                        }
                    }
                    if (needsHeroBuild || needsPresetsBuild)
                        heroBuildSnapshot = EnsurePublishedSnapshotUnlocked();
                }

                // Phase 2: build compact hero & behavior-presets JSON outside Config::mutex so readers/UI never block.
                std::shared_ptr<const std::string> builtHeroContents;
                std::shared_ptr<const std::string> builtPresetsContents;
                if (needsHeroBuild) {
                    rapidjson::Document doc = HeroPresetsDocumentFromSnapshot(
                        heroPath, heroBuildFallbackName, heroBuildSnapshot, heroBuildSettings);
                    builtHeroContents = SerializeCompactJsonDocument(doc);
                }
                if (needsPresetsBuild && heroBuildSnapshot) {
                    builtPresetsContents = std::make_shared<const std::string>(
                        BehaviorPresetJson::EncodeLibrary(heroBuildSnapshot->behaviorPresets.Read(), false));
                }

                // Phase 3: briefly hold Config::mutex to update observation state and capture save snapshot if due.
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    std::shared_ptr<const std::string> currentHeroContents;
                    std::shared_ptr<const std::string> currentPresetsContents;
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
                    } else {
                        currentHeroContents = std::move(cachedHeroContents);
                    }
                    if (needsPresetsBuild && builtPresetsContents) {
                        auto nextPresets = std::move(builtPresetsContents);
                        if (behaviorPresetsCache.contents && *behaviorPresetsCache.contents == *nextPresets)
                            nextPresets = behaviorPresetsCache.contents;
                        behaviorPresetsCache = {
                            path,
                            heroBuildConfigVersion,
                            std::move(nextPresets)
                        };
                        currentPresetsContents = behaviorPresetsCache.contents;
                    } else {
                        currentPresetsContents = std::move(cachedPresetsContents);
                    }
                    if (needsHeroBuild || needsPresetsBuild) {
                        // Refresh system comparable state so INI edits made while Phase 2 serialized JSON
                        // are observed immediately (especially important when flush=true at shutdown).
                        std::vector<IniWriteOp> unusedOps;
                        ScopedConfigAuthority authority(false);
                        CaptureSystemOpsUnlocked(path, currentSystem, unusedOps);
                    }

                    PersistedConfigContents current{
                        std::move(currentSystem),
                        std::move(currentHeroContents),
                        std::move(currentPresetsContents)
                    };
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
                    if (flush && (needsHeroBuild || needsPresetsBuild) && !autoSave.pending && attempt == 0 &&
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
            std::shared_ptr<const std::string> savedCompactPresets;
            const bool saved = WriteAllConfigSnapshotUnlockedIo(saveSnap, savedCompactHero, &savedCompactPresets);

            // Phase 5: commit auto-save state under Config::mutex.
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (saved) {
                    CommitSavedAllConfigAutoSaveLocked(saveSnap, std::move(savedCompactHero), std::move(savedCompactPresets));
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
        std::shared_ptr<const std::string> savedCompactPresets;
        if (!WriteAllConfigSnapshotUnlockedIo(snap, savedCompactHero, &savedCompactPresets))
            return false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            CommitSavedAllConfigAutoSaveLocked(snap, std::move(savedCompactHero), std::move(savedCompactPresets));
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
            snap.behaviorPresetsPath = BehaviorPresetsPath(path);
            snap.configSnapshot = EnsurePublishedSnapshotUnlocked();
            snap.configVersion = configValuesVersion;
        }
        if (snap.configSnapshot) {
            std::string presetErr;
            if (!BehaviorPresetJson::SaveLibraryAtomic(
                    snap.behaviorPresetsPath,
                    snap.configSnapshot->behaviorPresets.Read(),
                    &presetErr)) {
                PersistenceError() = "Create profile: behavior presets save failed. " + presetErr;
                return false;
            }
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

    int CountBehaviorPresetReferences(int presetId)
    {
        if (presetId < 0)
            return 0;
        auto countFromStores = [presetId](const auto& aimStore, const auto& skillStore) {
            int count = (gSystemHeroFallbackPresetId.load(std::memory_order_acquire) == presetId) ? 1 : 0;
            for (const auto& [hero, slots] : aimStore) {
                (void)hero;
                for (const auto& slot : slots) {
                    if (slot.present && slot.preset.behaviorRef.presetId == presetId)
                        ++count;
                }
            }
            for (const auto& [hero, skills] : skillStore) {
                (void)hero;
                for (const auto& [skillId, skill] : skills) {
                    (void)skillId;
                    if (skill.tracking.behaviorRef.presetId == presetId)
                        ++count;
                }
            }
            return count;
        };

        if (configAuthority)
            return countFromStores(heroAimPresets, heroSkillPresets);
        if (configView)
            return countFromStores(configView->heroAimPresets.Read(), configView->heroSkillPresets.Read());

        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority(false);
        return countFromStores(heroAimPresets, heroSkillPresets);
    }

    bool CanDeleteBehaviorPreset(int presetId)
    {
        if (presetId < 0)
            return false;
        ScopedConfigRead configRead;
        const auto* preset = FindBehaviorPreset(presetId);
        if (!preset || preset->builtIn)
            return false;
        return CountBehaviorPresetReferences(presetId) == 0;
    }

    bool DeleteBehaviorPreset(int presetId)
    {
        if (presetId < 0)
            return false;
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        const auto* preset = FindBehaviorPreset(presetId);
        if (!preset || preset->builtIn)
            return false;
        if (CountBehaviorPresetReferences(presetId) > 0)
            return false;
        const size_t removed = std::erase_if(behaviorPresets,
            [presetId](const OW::Remake::BehaviorPreset& p) { return p.id == presetId && !p.builtIn; });
        if (removed == 0)
            return false;
        if (activeBehaviorRef.presetId == presetId) {
            activeBehaviorRef.presetId = OW::Remake::kBuiltInPresetHitscanTrack;
            SyncActiveGlobalsFromResolvedPresetUnlocked();
        }
        return true;
    }

    int UpsertBehaviorPreset(OW::Remake::BehaviorPreset preset)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ScopedConfigAuthority authority;
        OW::Remake::NormalizeBehaviorPreset(preset);
        if (preset.id >= 0) {
            for (auto& existing : behaviorPresets) {
                if (existing.id == preset.id) {
                    preset.builtIn = existing.builtIn;
                    existing = preset;
                    ReprojectHeroStoresForPresetUnlocked(preset.id);
                    if (activeBehaviorRef.presetId == preset.id) {
                        SyncActiveGlobalsFromResolvedPresetUnlocked();
                    }
                    return preset.id;
                }
            }
        }
        if (behaviorPresets.size() >= static_cast<size_t>(OW::Remake::kMaxBehaviorPresets))
            return -1;
        int assignedId = preset.id >= OW::Remake::kBuiltInPresetCount
            ? preset.id
            : (std::max)(OW::Remake::kBuiltInPresetCount,
                         (std::max)(nextBehaviorPresetId, NextCustomPresetId(behaviorPresets)));
        preset.id = assignedId;
        preset.builtIn = false;
        nextBehaviorPresetId = (std::max)(nextBehaviorPresetId, assignedId + 1);
        behaviorPresets.push_back(std::move(preset));
        return assignedId;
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
            const OW::Remake::BehaviorPreset resolved = ResolveBehaviorPreset(preset.behaviorRef);
            const AimBehaviorTuning tuning = BehaviorTuningFromPreset(resolved);
            PopulateSlotTargetRulesFromPreset(slotTargetRules, preset, preset.ignoreInvisible);
            View_activeBehaviorRef() = preset.behaviorRef;
            View_activeResolvedBehaviorPreset() = resolved;
            View_activeBehaviorTuning() = tuning;
            View_Fov() = preset.fov;
            View_aimbotFovMode() = preset.fovMode;
            View_aimbotDynamicFovPresetId() = preset.dynamicFovPresetId;
            View_Smooth() = tuning.smooth;
            View_Tracking_smooth() = tuning.smooth;
            View_Flick_smooth() = tuning.smooth;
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
            const int resolvedBehavior = OW::Remake::LegacyBehaviorIndexFromKind(resolved.behavior);
            View_aimBehavior() = resolvedBehavior;
            View_aimMethod() = ActiveRuleMotionMethod();
            View_aim_key() = preset.key;
            View_aimbotAutoshot() = tuning.autoshot;
            View_aimbotKeepFiring() = tuning.keepFiring;
            View_aimbotRequireActionHeld() = preset.requireActionHeld;
            View_aimbotFirePolicy() = tuning.firePolicy;
            View_aimbotMaxHead() = preset.maxHeadDistance;
            View_aimbotStickiness() = preset.stickiness;
            View_aimbotPitchScale() = tuning.pitchScale;
            View_aimbotMaxAim() = tuning.maxAimTime;
            View_aimbotMinCharge() = tuning.minCharge;
            View_aimbotMaxCharge() = tuning.maxCharge;
            View_aimbotTrackingMinCharge() = preset.trackingMinCharge;
            View_aimbotTrackingChargeFallbackMs() = preset.trackingChargeFallbackMs;
            View_aimbotIgnoreInvisible() = preset.ignoreInvisible;
            View_aimbotContourEnabled() = preset.contourEnabled;
            View_aimbotTrace() = preset.traceCondition;
            View_aimbotUnlock() = preset.unlockCondition;
            View_aimbotLockTime() = preset.lockTime;
            View_aimbotMaxDist() = preset.maxDistance;
            View_aimbotMinDist() = preset.minDistance;
            View_aimbotTrackingDeadzone() = tuning.trackingDeadzone;
            View_aimbotFlickShotClampMs() = tuning.flickShotClampMs;
            View_aimbotFlickPostFireDelayMs() = tuning.flickPostFireDelayMs;
            View_aimbotMagneticShotIntervalMs() = tuning.magneticShotIntervalMs;
            View_aimbotMagneticPostFirePauseMs() = tuning.magneticPostFirePauseMs;
            View_aimbotMagneticRecoveryMs() = tuning.magneticRecoveryMs;
            View_aimbotMagneticPostFireYawScale() = tuning.magneticPostFireYawScale;
            View_aimbotMagneticPostFirePitchScale() = tuning.magneticPostFirePitchScale;
            View_aimbotMagneticPreFireBoostWindowMs() = tuning.magneticPreFireBoostWindowMs;
            View_aimbotMagneticPreFireBoostScale() = tuning.magneticPreFireBoostScale;
            View_aimbotFlick2ndTriggerGate() = tuning.flick2ndTriggerGate;
            View_aimbotFlick2ndBoxPadding() = tuning.flick2ndBoxPadding;
            View_aimbotFlick2ndInnerRadius() = tuning.flick2ndInnerRadius;
            View_aimbotFlick2ndInnerSmoothScale() = tuning.flick2ndInnerSmoothScale;
            View_aimbotFlick2ndInnerMethod() = tuning.flick2ndInnerMethod;
            View_Tracking() = IsTrackingBehavior(resolvedBehavior);
            View_Flick() = !View_Tracking();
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
            View_triggerbotDelayMinMs() = preset.trigger.delayMinMs;
            View_triggerbotDelayMaxMs() = preset.trigger.delayMaxMs;
            View_triggerbotClickHoldMaxMs() = preset.trigger.clickHoldMaxMs;
            View_triggerbotReleaseOnShotConfirmed() = preset.trigger.releaseOnShotConfirmed;
            View_triggerbotHeadIntentDeferEnabled() = preset.trigger.headIntentDeferEnabled;
            View_triggerbotHeadIntentMaxWaitMs() = preset.trigger.headIntentMaxWaitMs;
            View_triggerbotMaxSweepSpeedGateEnabled() = preset.trigger.maxSweepSpeedGateEnabled;
            View_triggerbotMaxSweepSpeedDegPerSec() = preset.trigger.maxSweepSpeedDegPerSec;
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
