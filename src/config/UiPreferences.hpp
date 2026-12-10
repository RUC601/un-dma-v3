#pragma once
#include <cstddef>
#include <string>
#include <vector>
#include <imgui.h>

namespace UI::Preferences {

enum class VisibilityMode : int {
    Lite = 0,         // Entity Vis + local native Hitbox only (zero capture, zero ray, zero Embree)
    Vision = 1,       // Entity Vis + global Capture/Contour exposure fallback (Aim + Trigger, zero ray)
    Ray = 2,          // UniCore 6-engine async ray pipeline (+ optional per-slot BarrierPolicy)
    HybridEmbree = 3, // Embree 4 CPU static world + UniCore dynamic colliders (+ barrier layer)
};

inline constexpr bool IsLiteVisibilityMode(int mode) noexcept {
    return mode == static_cast<int>(VisibilityMode::Lite);
}

inline constexpr bool IsVisionVisibilityMode(int mode) noexcept {
    return mode == static_cast<int>(VisibilityMode::Vision);
}

inline constexpr bool IsRayVisibilityMode(int mode) noexcept {
    return mode == static_cast<int>(VisibilityMode::Ray) ||
           mode == static_cast<int>(VisibilityMode::HybridEmbree);
}

inline constexpr bool IsHybridEmbreeVisibilityMode(int mode) noexcept {
    return mode == static_cast<int>(VisibilityMode::HybridEmbree);
}

struct ThemePreset {
    std::string id;
    std::string name;
    ImVec4 baseDark{17.f / 255.f, 18.f / 255.f, 23.f / 255.f, 1.f};
    ImVec4 accent{232.f / 255.f, 29.f / 255.f, 72.f / 255.f, 1.f};
    bool builtin = false;
    bool isLight = false;
};

inline constexpr std::size_t kMaxCustomThemePresets = 24;
inline constexpr float kMinUiScale = 0.85f;
inline constexpr float kMaxUiScale = 1.35f;

struct Values {
    int language = 0;
    int skin = 0;
    int rayBackend = 0;      // Derived mirror: IsRayVisibilityMode(visibilityMode) ? 1 : 0
    int visibilityMode = 0;  // 0=Lite, 1=Vision, 2=Ray, 3=HybridEmbree
    bool reducedMotion = false;
    bool reducedTransparency = false;
    bool highContrast = false;
    bool loginGlass = true;
    bool consoleLayers = true;
    bool sidebarCollapsed = false;
    bool preventDisplaySleep = false;
    bool allowMemoryWrite = false;
    float uiScale = 1.0f;
    int windowWidth = 1160, windowHeight = 800;
    ImVec4 baseDark{17.f / 255.f, 18.f / 255.f, 23.f / 255.f, 1.f};
    ImVec4 accent{232.f / 255.f, 29.f / 255.f, 72.f / 255.f, 1.f};
    bool customAccent = false;
    bool isLight = false;
    std::string activeThemeId = "crimson";
    std::string overlayMonitorDevice;
    std::vector<ThemePreset> customThemes;
};

extern Values values;

bool Load(int legacyLanguage);
bool Save();

int ActiveVisibilityMode() noexcept;
void SetActiveVisibilityMode(int value) noexcept;

// Derived 2-state ray backend projection (0 = NativeOnly, 1 = Hybrid) for existing callers.
// Returns 1 for both Ray (UniCore) and HybridEmbree (Embree+UniCore).
int ActiveRayBackend() noexcept;
void SetActiveRayBackend(int value) noexcept;

// True strictly when VisibilityMode::HybridEmbree (3) is active.
bool ActiveUsesEmbree() noexcept;

bool ActiveAllowMemoryWrite() noexcept;
void SetActiveAllowMemoryWrite(bool value) noexcept;

const std::vector<ThemePreset>& BuiltinThemePresets();
const ThemePreset* FindThemePreset(const std::string& id);
bool IsActiveThemeLight() noexcept;
bool ApplyThemePreset(const std::string& id);
std::string AddCustomThemePreset(const std::string& rawName, ImVec4 baseDark, ImVec4 accent);
bool DeleteCustomThemePreset(const std::string& id);

const std::string& Error();
bool Loaded();
void ResetForTesting();
}
