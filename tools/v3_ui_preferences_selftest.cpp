#include "config/UiPreferences.hpp"
#include "config/RayBackendMigration.hpp"
#include "ui/AppleMotion.hpp"
#include "ui/Search.hpp"
#include "ui/Theme.hpp"

#include <Windows.h>
#include <rapidjson/document.h>

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {
std::string g_testConfigDir;
} // namespace

namespace OW::Config {
std::string ConfigDirectoryPath() {
    return g_testConfigDir;
}
} // namespace OW::Config

namespace {

bool Near(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

int Fail(const char* msg) {
    std::cerr << "FAIL " << msg << '\n';
    return EXIT_FAILURE;
}

std::string PrefsPath() {
    return g_testConfigDir + "/ui-preferences.json";
}

bool WriteTextFile(const std::string& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    return static_cast<bool>(out);
}

bool ReadTextFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)), {});
    return true;
}

bool RemovePrefsFile() {
    std::error_code ec;
    std::filesystem::remove(PrefsPath(), ec);
    return !std::filesystem::exists(PrefsPath(), ec);
}

bool TestFirstLoadDefaults() {
    if (!RemovePrefsFile()) return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(1)) return false;
    if (!UI::Preferences::Loaded() || !UI::Preferences::Error().empty()) return false;
    if (UI::Preferences::values.language != 1) return false;
    if (UI::Preferences::ActiveVisibilityMode() != 0 || UI::Preferences::ActiveRayBackend() != 0) return false;
    if (UI::Preferences::values.allowMemoryWrite || UI::Preferences::ActiveAllowMemoryWrite()) return false;
    if (UI::Preferences::values.activeThemeId != "crimson") return false;
    if (!UI::Preferences::values.customThemes.empty()) return false;
    return true;
}

bool TestV1AndV2Migration() {
    // v1: no visibilityMode, no rayBackend, customAccent=true with accent override.
    if (!WriteTextFile(PrefsPath(),
            R"({"version":1,"language":1,"skin":2,"customAccent":true,"accent":[0.1,0.8,0.4,1.0]})"))
        return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (UI::Preferences::ActiveVisibilityMode() != 0 || UI::Preferences::ActiveRayBackend() != 0) return false;
    if (UI::Preferences::values.language != 1) return false;
    if (!UI::Preferences::values.activeThemeId.empty() || !UI::Preferences::values.customAccent) return false;
    if (!Near(UI::Preferences::values.accent.x, 0.1f) || !Near(UI::Preferences::values.accent.y, 0.8f) ||
        !Near(UI::Preferences::values.accent.z, 0.4f))
        return false;

    // v2 with rayBackend=1 -> migrates to VisibilityMode::Ray (2) and upgrades to v3 on Save().
    if (!WriteTextFile(PrefsPath(),
            R"({"version":2,"language":0,"rayBackend":1,"skin":1,"customAccent":false})"))
        return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(1)) return false;
    if (UI::Preferences::ActiveVisibilityMode() != 2 || UI::Preferences::ActiveRayBackend() != 1) return false;
    if (UI::Preferences::values.activeThemeId != "graphite") return false;
    if (!UI::Preferences::Save()) return false;

    std::string savedRaw;
    if (!ReadTextFile(PrefsPath(), savedRaw)) return false;
    rapidjson::Document doc;
    doc.Parse(savedRaw.c_str(), savedRaw.size());
    if (doc.HasParseError() || !doc.IsObject()) return false;
    if (!doc.HasMember("version") || doc["version"].GetInt() != UI::Preferences::kCurrentVersion) return false;
    if (!doc.HasMember("visibilityMode") || doc["visibilityMode"].GetInt() != 2) return false;
    if (!doc.HasMember("rayBackend") || doc["rayBackend"].GetInt() != 1) return false;

    // v2 with rayBackend=0 -> migrates to VisibilityMode::Lite (0).
    if (!WriteTextFile(PrefsPath(), R"({"version":2,"rayBackend":0,"skin":0})")) return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (UI::Preferences::ActiveVisibilityMode() != 0 || UI::Preferences::ActiveRayBackend() != 0) return false;
    return true;
}

bool TestMalformedPreservation() {
    // 1. Corrupt JSON must fail Load(), refuse Save(), and leave original bytes intact on disk.
    const std::string brokenJson = "{ \"version\": 3, \"broken\": [1, 2, ";
    if (!WriteTextFile(PrefsPath(), brokenJson)) return false;
    UI::Preferences::ResetForTesting();
    if (UI::Preferences::Load(0)) return false;
    if (UI::Preferences::Error().rfind("Invalid UI preferences", 0) != 0) return false;
    if (UI::Preferences::Save()) return false;
    std::string afterSave;
    if (!ReadTextFile(PrefsPath(), afterSave) || afterSave != brokenJson) return false;

    // 2. Unsupported future version must also preserve original bytes.
    const std::string futureJson = R"({"version":99,"visibilityMode":2})";
    if (!WriteTextFile(PrefsPath(), futureJson)) return false;
    UI::Preferences::ResetForTesting();
    if (UI::Preferences::Load(0)) return false;
    if (UI::Preferences::Error().rfind("Invalid UI preferences", 0) != 0) return false;
    if (UI::Preferences::Save()) return false;
    if (!ReadTextFile(PrefsPath(), afterSave) || afterSave != futureJson) return false;
    return true;
}

bool TestCustomThemeRoundTripAndSanitization() {
    // 1. Save custom theme + Vision mode -> reload -> verify exact round-trip.
    if (!RemovePrefsFile()) return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    UI::Preferences::SetActiveVisibilityMode(static_cast<int>(UI::Preferences::VisibilityMode::Vision));
    const ImVec4 dark(0.05f, 0.08f, 0.12f, 1.0f);
    const ImVec4 accent(0.18f, 0.88f, 0.66f, 1.0f);
    const std::string createdId = UI::Preferences::AddCustomThemePreset("  Neon Mint  ", dark, accent);
    if (createdId.empty()) return false;
    if (UI::Preferences::values.activeThemeId != createdId) return false;
    if (!UI::Preferences::Save()) return false;

    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (UI::Preferences::ActiveVisibilityMode() != 1 || UI::Preferences::ActiveRayBackend() != 0) return false;
    if (UI::Preferences::values.activeThemeId != createdId) return false;
    if (UI::Preferences::values.customThemes.size() != 1) return false;
    if (UI::Preferences::values.customThemes[0].name != "Neon Mint") return false;
    if (!Near(UI::Preferences::values.baseDark.x, 0.05f) || !Near(UI::Preferences::values.baseDark.z, 0.12f)) return false;
    if (!Near(UI::Preferences::values.accent.y, 0.88f) || !Near(UI::Preferences::values.accent.z, 0.66f)) return false;

    // Deleting built-in must fail; deleting active custom theme clears activeThemeId.
    if (UI::Preferences::DeleteCustomThemePreset("crimson")) return false;
    if (!UI::Preferences::DeleteCustomThemePreset(createdId)) return false;
    if (!UI::Preferences::values.activeThemeId.empty() || !UI::Preferences::values.customThemes.empty()) return false;

    // Regression: passing an aliased reference directly from FindThemePreset(id)->id must stay safe
    // for both middle-element erasure (shifted vector storage) and tail-element erasure.
    {
        const std::string firstId = UI::Preferences::AddCustomThemePreset("Alias First", dark, accent);
        const std::string midId = UI::Preferences::AddCustomThemePreset("Alias Mid", dark, accent);
        const std::string tailId = UI::Preferences::AddCustomThemePreset("Alias Tail", dark, accent);
        if (firstId.empty() || midId.empty() || tailId.empty() || UI::Preferences::values.customThemes.size() != 3)
            return false;

        if (!UI::Preferences::ApplyThemePreset(midId)) return false;
        const auto* midPreset = UI::Preferences::FindThemePreset(midId);
        if (!midPreset || !UI::Preferences::DeleteCustomThemePreset(midPreset->id)) return false;
        if (!UI::Preferences::values.activeThemeId.empty()) return false;
        if (UI::Preferences::values.customThemes.size() != 2) return false;
        if (!UI::Preferences::FindThemePreset(firstId) || !UI::Preferences::FindThemePreset(tailId)) return false;

        if (!UI::Preferences::ApplyThemePreset(tailId)) return false;
        const auto* tailPreset = UI::Preferences::FindThemePreset(tailId);
        if (!tailPreset || !UI::Preferences::DeleteCustomThemePreset(tailPreset->id)) return false;
        if (!UI::Preferences::values.activeThemeId.empty()) return false;
        if (UI::Preferences::values.customThemes.size() != 1 || !UI::Preferences::FindThemePreset(firstId)) return false;

        const auto* firstPreset = UI::Preferences::FindThemePreset(firstId);
        if (!firstPreset || !UI::Preferences::DeleteCustomThemePreset(firstPreset->id)) return false;
        if (!UI::Preferences::values.customThemes.empty()) return false;
    }

    // 2. Duplicate IDs, built-in ID collision, invalid color arrays, and out-of-range color clamping.
    const std::string dirtyV3 = R"({
        "version": 3,
        "visibilityMode": 1,
        "activeThemeId": "dup-1",
        "baseDark": [0.06, 0.07, 0.09, 1.0],
        "accent": [1.5, -0.25, 0.5, 0.2],
        "customThemes": [
            {"id": "dup-1", "name": "First Valid", "baseDark": [0.04, 0.05, 0.06], "accent": [0.2, 0.6, 0.9, 1.0]},
            {"id": "dup-1", "name": "Duplicate Ignored", "baseDark": [0.1, 0.1, 0.1], "accent": [0.9, 0.1, 0.1]},
            {"id": "crimson", "name": "Builtin Collision", "baseDark": [0.1, 0.1, 0.1], "accent": [0.1, 0.9, 0.1]},
            {"id": "bad-color-len", "name": "Short Color", "baseDark": [0.1, 0.1], "accent": [0.2, 0.3, 0.4]},
            {"id": "bad-color-type", "name": "String Color", "baseDark": ["x", 0.1, 0.1], "accent": [0.2, 0.3, 0.4]},
            {"id": "empty-name", "name": "   ", "baseDark": [0.1, 0.1, 0.1], "accent": [0.2, 0.3, 0.4]},
            {"id": "clamped-2", "name": "Clamped", "baseDark": [2.0, -1.0, 0.1, 0.1], "accent": [-0.5, 1.8, 0.3, 0.4]}
        ]
    })";
    if (!WriteTextFile(PrefsPath(), dirtyV3)) return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (UI::Preferences::values.customThemes.size() != 2) return false;
    if (UI::Preferences::values.customThemes[0].id != "dup-1" ||
        UI::Preferences::values.customThemes[0].name != "First Valid")
        return false;
    if (UI::Preferences::values.customThemes[1].id != "clamped-2")
        return false;
    const ImVec4 clampedBase = UI::Preferences::values.customThemes[1].baseDark;
    const ImVec4 clampedAcc = UI::Preferences::values.customThemes[1].accent;
    if (!Near(clampedBase.x, 1.0f) || !Near(clampedBase.y, 0.0f) || !Near(clampedBase.w, 1.0f)) return false;
    if (!Near(clampedAcc.x, 0.0f) || !Near(clampedAcc.y, 1.0f) || !Near(clampedAcc.w, 1.0f)) return false;
    if (!Near(UI::Preferences::values.accent.x, 1.0f) || !Near(UI::Preferences::values.accent.y, 0.0f) ||
        !Near(UI::Preferences::values.accent.w, 1.0f))
        return false;

    return true;
}

bool TestConcurrentVisibilityModeReads() {
    UI::Preferences::ResetForTesting();
    std::atomic<bool> stop{false};
    std::atomic<bool> bad{false};
    std::thread writer([&]() {
        for (int i = 0; i < 4000; ++i) {
            UI::Preferences::SetActiveVisibilityMode(i % 3);
        }
        stop.store(true, std::memory_order_release);
    });
    std::thread reader([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            const int m = UI::Preferences::ActiveVisibilityMode();
            const int r = UI::Preferences::ActiveRayBackend();
            if (m < 0 || m > 2 || (r != 0 && r != 1)) {
                bad.store(true, std::memory_order_release);
                break;
            }
        }
    });
    writer.join();
    reader.join();
    if (bad.load(std::memory_order_acquire)) return false;

    // Verify exact deterministic projection after writer finishes.
    for (int m = 0; m < 3; ++m) {
        UI::Preferences::SetActiveVisibilityMode(m);
        if (UI::Preferences::ActiveVisibilityMode() != m) return false;
        if (UI::Preferences::ActiveRayBackend() != (m == 2 ? 1 : 0)) return false;
    }
    return true;
}

bool TestAllowMemoryWritePreferenceAndSearchGating() {
    // 1. Legacy v3 file without allowMemoryWrite must default to false.
    if (!WriteTextFile(PrefsPath(), R"({"version":3,"language":1,"visibilityMode":0})"))
        return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (UI::Preferences::values.allowMemoryWrite || UI::Preferences::ActiveAllowMemoryWrite())
        return false;

    // 2. Enabling allowMemoryWrite persists across Save/Load round-trip.
    UI::Preferences::SetActiveAllowMemoryWrite(true);
    if (!UI::Preferences::values.allowMemoryWrite || !UI::Preferences::ActiveAllowMemoryWrite())
        return false;
    if (!UI::Preferences::Save()) return false;

    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (!UI::Preferences::values.allowMemoryWrite || !UI::Preferences::ActiveAllowMemoryWrite())
        return false;

    // 3. Disabling allowMemoryWrite persists across Save/Load round-trip.
    UI::Preferences::SetActiveAllowMemoryWrite(false);
    if (UI::Preferences::values.allowMemoryWrite || UI::Preferences::ActiveAllowMemoryWrite())
        return false;
    if (!UI::Preferences::Save()) return false;

    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (UI::Preferences::values.allowMemoryWrite || UI::Preferences::ActiveAllowMemoryWrite())
        return false;

    // 4. Non-boolean allowMemoryWrite field is ignored (stays safe false).
    if (!WriteTextFile(PrefsPath(), R"({"version":3,"allowMemoryWrite":"true"})"))
        return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (UI::Preferences::values.allowMemoryWrite || UI::Preferences::ActiveAllowMemoryWrite())
        return false;

    // 5. Concurrent atomic reads/writes stay consistent.
    std::atomic<bool> stop{false};
    std::thread writer([&]() {
        for (int i = 0; i < 4000; ++i)
            UI::Preferences::SetActiveAllowMemoryWrite((i & 1) != 0);
        stop.store(true, std::memory_order_release);
    });
    std::thread reader([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            (void)UI::Preferences::ActiveAllowMemoryWrite();
        }
    });
    writer.join();
    reader.join();
    UI::Preferences::SetActiveAllowMemoryWrite(false);
    if (UI::Preferences::ActiveAllowMemoryWrite()) return false;

    // 6. Search entries: outline settings hidden when allowMemoryWrite=false and visible when true;
    // "Allow memory write" itself is always visible on General/Configuration page (15).
    bool sawAllowToggle = false;
    int gatedOutlineCount = 0;
    for (const auto& entry : UI::Search::entries) {
        if (std::string(entry.label) == "Allow memory write") {
            sawAllowToggle = (entry.page == 15) &&
                UI::Search::EntryVisible(entry, false) &&
                UI::Search::EntryVisible(entry, true);
        }
        if (std::string(entry.label) == "Game Outlines" ||
            std::string(entry.label) == "Rainbow Color" ||
            std::string(entry.label) == "Native Outline Brightness (%)") {
            if (UI::Search::EntryVisible(entry, false)) return false;
            if (!UI::Search::EntryVisible(entry, true)) return false;
            ++gatedOutlineCount;
        }
    }
    if (!sawAllowToggle || gatedOutlineCount != 3) return false;

    // 7. Phase 6 + Trigger/Ghost sidebar cleanup: no search entry may point to retired pages 7, 9, or 10;
    // folded engine, pure trigger, ghost, and behavior preset entries must resolve to their live owner pages
    // and have real Chinese translations in UI::Text::Label.
    bool sawExtrap = false;
    bool sawTeleGuard = false;
    bool sawTriggerTiming = false;
    bool sawHeadIntentDefer = false;
    bool sawMaxSweepGate = false;
    bool sawGhostActivation = false;
    bool sawGhostCompression = false;
    bool sawPresetAim = false;
    bool sawPresetSkill = false;
    bool sawPresetSeq = false;
    bool sawTrackingMinCharge = false;
    for (const auto& entry : UI::Search::entries) {
        if (entry.page == 7 || entry.page == 9 || entry.page == 10)
            return false;
        const std::string lbl(entry.label);
        if (lbl == "Behavior mode" || lbl == "Aim Behavior" || lbl == "Post-Trigger Viscous Brake")
            return false;
        if (lbl == "Kinematic Extrapolation" && entry.page == 15) sawExtrap = true;
        if (lbl == "Session Telemetry Guard" && entry.page == 15) sawTeleGuard = true;
        if (lbl == "Trigger Timing & Intent" && entry.page == 1) sawTriggerTiming = true;
        if (lbl == "Head-Intent Defer" && entry.page == 1) sawHeadIntentDefer = true;
        if (lbl == "Max Sweep Speed Gate" && entry.page == 1) sawMaxSweepGate = true;
        if (lbl == "Ghost Activation" && entry.page == 2) sawGhostActivation = true;
        if (lbl == "Sensitivity Compression" && entry.page == 2) sawGhostCompression = true;
        if (lbl == "Behavior Preset" && entry.page == 0) sawPresetAim = true;
        if (lbl == "Behavior Preset" && entry.page == 3) sawPresetSkill = true;
        if (lbl == "Behavior Preset" && entry.page == 4) sawPresetSeq = true;
        if (lbl == "Tracking Min Charge" && entry.page == 0) sawTrackingMinCharge = true;
    }
    if (!sawExtrap || !sawTeleGuard || !sawTriggerTiming || !sawHeadIntentDefer ||
        !sawMaxSweepGate || !sawGhostActivation || !sawGhostCompression ||
        !sawPresetAim || !sawPresetSkill || !sawPresetSeq || !sawTrackingMinCharge)
        return false;

    const char* const kLocalizedPhase6Keys[] = {
        "Kinematic Extrapolation",
        "Session Telemetry Guard",
        "Trigger Timing & Intent",
        "Head-Intent Defer",
        "Max Sweep Speed Gate",
        "Click Hold Fallback",
        "Early Release on Shot",
        "Ghost",
        "Ghost Activation",
        "Enable Ghost",
        "Sensitivity Compression",
        "Min Yaw Gain",
        "Min Pitch Gain",
        "Velocity Escape Start",
        "Ghost Target Filter",
        "Tracking Min Charge",
        "Behavior Preset",
        "Motion kernel",
        "Kernel speed scale",
        "Linear / Proportional Mode",
    };
    for (const char* key : kLocalizedPhase6Keys) {
        const char* zhLabel = UI::Text::Label(key, true);
        if (!zhLabel || std::string(zhLabel) == std::string(key))
            return false;
    }

    // 8. Wave 2 UI search entries, Chinese localization coverage, and atlas-safe glyph audit.
    const char* const kWave2SkillSearchKeys[] = {
        "Blink Turn (180)",
        "Blink Turn Mode",
        "Blink Turn Delay",
        "Blink Turn Window",
        "Instant Snap Turn",
        "Reload Cancel",
    };
    for (const char* searchKey : kWave2SkillSearchKeys) {
        bool foundOnSkillsPage = false;
        for (const auto& entry : UI::Search::entries) {
            if (std::string(entry.label) == searchKey && entry.page == 3) {
                foundOnSkillsPage = true;
                break;
            }
        }
        if (!foundOnSkillsPage)
            return false;
    }

    auto hasDisallowedGlyph = [](const char* utf8) -> bool {
        if (!utf8) return true;
        const auto* p = reinterpret_cast<const unsigned char*>(utf8);
        while (*p) {
            uint32_t cp = 0;
            if (*p < 0x80) {
                cp = *p++;
            } else if ((*p & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
                cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
                p += 2;
            } else if ((*p & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
                cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
                p += 3;
            } else if ((*p & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
                cp = ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
                p += 4;
            } else {
                return true; // invalid UTF-8
            }
            // Reject arrows, box-drawing, dingbats, emoji, degree sign, ellipsis/smart quotes.
            if (cp == 0x00B0 || (cp >= 0x2018 && cp <= 0x2026) ||
                (cp >= 0x2190 && cp <= 0x21FF) || (cp >= 0x2500 && cp <= 0x27BF) ||
                cp >= 0x1F000) {
                return true;
            }
        }
        return false;
    };

    const char* const kWave2LocalizedKeys[] = {
        "Blink Turn (180)",
        "Reload Cancel",
        "Blink Turn Mode",
        "Target Reacquire",
        "Fixed 180 deg Yaw Flip",
        "Blink Turn Delay",
        "Blink Turn Window",
        "Instant Snap Turn",
        "Trigger Timing & Intent",
        "Head-Intent Defer",
        "Max Sweep Speed Gate",
        "Click Hold Fallback",
        "Early Release on Shot",
        "Ghost",
        "Ghost Activation",
        "Enable Ghost",
        "Sensitivity Compression",
        "Min Yaw Gain",
        "Min Pitch Gain",
        "Inner Envelope Scale",
        "Outer Envelope Scale",
        "Velocity Escape Start",
        "Low-Speed Micro Release",
        "Micro Release Cutoff",
        "Exit Direction Release",
        "Ghost Target Filter",
    };
    for (const char* key : kWave2LocalizedKeys) {
        const char* zhLabel = UI::Text::Label(key, true);
        if (!zhLabel || std::string(zhLabel) == std::string(key))
            return false;
        if (hasDisallowedGlyph(key) || hasDisallowedGlyph(zhLabel))
            return false;
    }
    return true;
}

bool TestOverlayMonitorPreferenceRoundTrip() {
    if (!RemovePrefsFile()) return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (!UI::Preferences::values.overlayMonitorDevice.empty()) return false;

    UI::Preferences::values.overlayMonitorDevice = R"(\\.\DISPLAY2)";
    if (!UI::Preferences::Save()) return false;

    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (UI::Preferences::values.overlayMonitorDevice != R"(\\.\DISPLAY2)") return false;

    // Missing field in an older v4 file defaults cleanly to empty (Primary).
    if (!WriteTextFile(PrefsPath(), R"({"version":4,"language":1,"visibilityMode":0})")) return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (!UI::Preferences::values.overlayMonitorDevice.empty()) return false;
    return true;
}

bool TestSanitizeBaseDarkColor() {
    const ImVec4 bright = UI::Theme::SanitizeBaseDarkColor(ImVec4(1.0f, 1.0f, 1.0f, 0.3f));
    const float brightLum = 0.2126f * bright.x + 0.7152f * bright.y + 0.0722f * bright.z;
    if (brightLum > 0.1755f || !Near(bright.w, 1.0f)) return false;

    const ImVec4 darkIn(0.06f, 0.07f, 0.09f, 0.8f);
    const ImVec4 darkOut = UI::Theme::SanitizeBaseDarkColor(darkIn);
    if (!Near(darkOut.x, darkIn.x) || !Near(darkOut.y, darkIn.y) || !Near(darkOut.z, darkIn.z) || !Near(darkOut.w, 1.0f))
        return false;

    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const ImVec4 weird = UI::Theme::SanitizeBaseDarkColor(ImVec4(nanVal, -2.0f, 5.0f, nanVal));
    const float weirdLum = 0.2126f * weird.x + 0.7152f * weird.y + 0.0722f * weird.z;
    if (!std::isfinite(weird.x) || !std::isfinite(weird.y) || !std::isfinite(weird.z) ||
        weird.x < 0.0f || weird.y < 0.0f || weird.z < 0.0f || weirdLum > 0.1755f || !Near(weird.w, 1.0f))
        return false;
    return true;
}

bool TestLightThemeAndAccessibilityAndSpringPhysics() {
    // 1. Built-in light preset (apple_frost) stays light when editing accent/base and persists across Save/Load.
    if (!RemovePrefsFile()) return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (!UI::Preferences::ApplyThemePreset("apple_frost")) return false;
    if (!UI::Preferences::IsActiveThemeLight()) return false;

    // Simulating accent edit in SettingsPages: clears activeThemeId, must remain light.
    UI::Preferences::values.accent = ImVec4(0.95f, 0.20f, 0.45f, 1.0f);
    UI::Preferences::values.activeThemeId.clear();
    UI::Preferences::values.customAccent = true;
    if (!UI::Preferences::IsActiveThemeLight()) return false;

    // Accessibility + UI scale round-trip + clamping.
    UI::Preferences::values.reducedMotion = true;
    UI::Preferences::values.reducedTransparency = true;
    UI::Preferences::values.highContrast = true;
    UI::Preferences::values.uiScale = 1.25f;
    if (!UI::Preferences::Save()) return false;

    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (!UI::Preferences::IsActiveThemeLight()) return false;
    if (!UI::Preferences::values.reducedMotion ||
        !UI::Preferences::values.reducedTransparency ||
        !UI::Preferences::values.highContrast ||
        !Near(UI::Preferences::values.uiScale, 1.25f))
        return false;

    // Saving custom preset from light mode preserves isLight across Save/Load.
    const std::string lightCustomId = UI::Preferences::AddCustomThemePreset(
        "Snow Custom", UI::Preferences::values.baseDark, UI::Preferences::values.accent);
    if (lightCustomId.empty() || !UI::Preferences::IsActiveThemeLight()) return false;
    if (!UI::Preferences::Save()) return false;

    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (UI::Preferences::values.activeThemeId != lightCustomId) return false;
    if (!UI::Preferences::IsActiveThemeLight()) return false;

    // Switching back to a dark built-in flips IsActiveThemeLight() back to false.
    if (!UI::Preferences::ApplyThemePreset("apple_obsidian")) return false;
    if (UI::Preferences::IsActiveThemeLight()) return false;

    // Out-of-range uiScale in JSON is clamped to [kMinUiScale, kMaxUiScale].
    if (!WriteTextFile(PrefsPath(), R"({"version":4,"uiScale":9.5})")) return false;
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0)) return false;
    if (!Near(UI::Preferences::values.uiScale, UI::Preferences::kMaxUiScale)) return false;

    // 2. SanitizeBaseLightColor floor & NaN resilience.
    const ImVec4 tooDark = UI::Theme::SanitizeBaseLightColor(ImVec4(0.1f, 0.1f, 0.1f, 0.5f));
    const float tooDarkLum = 0.2126f * tooDark.x + 0.7152f * tooDark.y + 0.0722f * tooDark.z;
    if (tooDarkLum < 0.859f || !Near(tooDark.w, 1.0f)) return false;
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const ImVec4 nanLight = UI::Theme::SanitizeBaseLightColor(ImVec4(nanVal, -1.0f, 3.0f, nanVal));
    if (!std::isfinite(nanLight.x) || !std::isfinite(nanLight.y) || !std::isfinite(nanLight.z) || !Near(nanLight.w, 1.0f))
        return false;

    // 3. Analytical Spring1D frame-rate invariance (1x 16ms vs 16x 1ms) & zero overshoot when critically damped.
    UI::Apple::Spring1D sCoarse;
    UI::Apple::Spring1D sFine;
    sCoarse.Snap(0.0f);
    sFine.Snap(0.0f);
    const UI::Apple::SpringParams crit = UI::Apple::kSpringDefault;
    for (int f = 0; f < 10; ++f) {
        const float vC = sCoarse.Step(100.0f, crit, 0.016f);
        float vF = 0.0f;
        for (int sub = 0; sub < 16; ++sub)
            vF = sFine.Step(100.0f, crit, 0.001f);
        if (!Near(vC, vF, 1e-2f)) return false;
        if (vC < -1e-3f || vC > 100.01f) return false;
    }
    // NaN target resilience must not poison spring state.
    const float beforeNan = sCoarse.value;
    sCoarse.Step(nanVal, crit, 0.016f);
    if (!std::isfinite(sCoarse.value) || !Near(sCoarse.value, beforeNan)) return false;

    // Rubberband must be strictly bounded below dimension and antisymmetric.
    const float rbPos = UI::Apple::Rubberband(500.0f, 40.0f, 0.55f);
    const float rbNeg = UI::Apple::Rubberband(-500.0f, 40.0f, 0.55f);
    if (rbPos <= 0.0f || rbPos >= 40.0f || !Near(rbPos, -rbNeg)) return false;
    if (!Near(UI::Apple::Rubberband(nanVal, 40.0f), 0.0f)) return false;

    return true;
}

bool TestLegacyConfigFallbackAndMigration() {
    const std::string savedDir = g_testConfigDir;
    std::error_code ec;
    const auto root = std::filesystem::path(savedDir) / "legacy_unify_root";
    const auto legacyDir = root / "config";
    const auto remakeDir = root / "config_remake";
    std::filesystem::create_directories(legacyDir, ec);
    std::filesystem::create_directories(remakeDir, ec);
    if (ec) return false;

    const auto restore = [&]() { g_testConfigDir = savedDir; };
    g_testConfigDir = remakeDir.string();

    // Only legacy config/ui-preferences.json exists -> Load() reads it cleanly.
    const std::string legacyPrefs = (legacyDir / "ui-preferences.json").string();
    const std::string primaryPrefs = (remakeDir / "ui-preferences.json").string();
    if (!WriteTextFile(legacyPrefs,
            R"({"version":4,"language":1,"visibilityMode":3,"highContrast":true,"activeThemeId":"apple_frost"})")) {
        restore();
        return false;
    }
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(0) ||
        UI::Preferences::values.language != 1 ||
        UI::Preferences::ActiveVisibilityMode() != 3 ||
        !UI::Preferences::values.highContrast ||
        !UI::Preferences::IsActiveThemeLight()) {
        restore();
        return false;
    }
    // Save() writes to config_remake/ui-preferences.json and subsequent Load() prefers it.
    UI::Preferences::values.language = 0;
    if (!UI::Preferences::Save() || !std::filesystem::is_regular_file(primaryPrefs, ec)) {
        restore();
        return false;
    }
    UI::Preferences::ResetForTesting();
    if (!UI::Preferences::Load(1) || UI::Preferences::values.language != 0 ||
        UI::Preferences::ActiveVisibilityMode() != 3) {
        restore();
        return false;
    }

    restore();
    return true;
}

} // namespace

int main() {
    std::error_code ec;
    const auto tempDir = std::filesystem::temp_directory_path(ec) /
        ("un_dma_v3_uiprefs_selftest_" + std::to_string(GetCurrentProcessId()));
    if (ec) return Fail("resolve temp directory");
    std::filesystem::create_directories(tempDir, ec);
    if (ec) return Fail("create temp directory");
    g_testConfigDir = tempDir.string();

    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() {
            std::error_code cleanupEc;
            std::filesystem::remove_all(dir, cleanupEc);
        }
    } cleanup{tempDir};

    if (!TestFirstLoadDefaults()) return Fail("first-load defaults");
    if (!TestV1AndV2Migration()) return Fail("v1/v2 migration and v3 save upgrade");
    if (!TestMalformedPreservation()) return Fail("malformed JSON / unsupported version preservation");
    if (!TestCustomThemeRoundTripAndSanitization()) return Fail("v3 customThemes round-trip, duplicates, and color sanitization");
    if (!TestConcurrentVisibilityModeReads()) return Fail("concurrent visibility mode reads/writes");
    if (!TestAllowMemoryWritePreferenceAndSearchGating()) return Fail("allowMemoryWrite persistence, atomic access, and search gating");
    if (!TestOverlayMonitorPreferenceRoundTrip()) return Fail("overlayMonitorDevice persistence round-trip");
    if (!TestSanitizeBaseDarkColor()) return Fail("UI::Theme::SanitizeBaseDarkColor luminance cap");
    if (!TestLightThemeAndAccessibilityAndSpringPhysics()) return Fail("light theme, accessibility persistence, and AppleMotion spring physics");
    if (!TestLegacyConfigFallbackAndMigration()) return Fail("legacy config/ui-preferences.json fallback and config_remake migration");

    std::cout << "PASS V3UiPreferencesSelfTest: defaults + v1/v2/v3 migration + malformed preservation + customThemes + concurrent mode + allowMemoryWrite + SanitizeBaseDarkColor\n";
    return EXIT_SUCCESS;
}
