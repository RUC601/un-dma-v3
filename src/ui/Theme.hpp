#pragma once
#include <algorithm>
#include <cmath>
#include <imgui.h>

namespace UI::Theme {

// ============================================================================
// Core Palette Tokens (legacy names preserved 100% for backward compatibility)
// ============================================================================
inline ImU32 kColShell0       = IM_COL32(0x12, 0x13, 0x19, 0xFF); // Tier 1 workspace canvas
inline ImU32 kColShell1       = IM_COL32(0x0D, 0x0E, 0x13, 0xF5); // Tier 0 structural chrome (sidebar/header)
inline ImU32 kColShell2       = IM_COL32(0x0A, 0x0B, 0x0F, 0xFF); // Deepest ambient stop
inline ImU32 kColPanel        = IM_COL32(0x1A, 0x1C, 0x24, 0xF6); // Tier 2 elevated card
inline ImU32 kColPanelSoft    = IM_COL32(0x17, 0x19, 0x21, 0xE6); // Tier 2 soft/translucent card
inline ImU32 kColControl      = IM_COL32(0x24, 0x27, 0x31, 0xFF); // Interactive control resting
inline ImU32 kColControlHover = IM_COL32(0x2E, 0x32, 0x3E, 0xFF); // Interactive control hovered
inline ImU32 kColControlHot   = IM_COL32(0x38, 0x3D, 0x4B, 0xFF); // Interactive control pressed/active
inline ImU32 kColStroke       = IM_COL32(0xFF, 0xFF, 0xFF, 0x1A); // Refined hairline border
inline ImU32 kColStrokeDark   = IM_COL32(0x06, 0x07, 0x0A, 0xE8); // Outer contrast bevel
inline ImU32 kColText         = IM_COL32(0xF2, 0xF4, 0xF8, 0xFF); // Primary body text
inline ImU32 kColTextMuted    = IM_COL32(0xC4, 0xC9, 0xD6, 0xFF); // Secondary text
inline ImU32 kColTextDim      = IM_COL32(0x8C, 0x93, 0xA4, 0xFF); // Tertiary / caption text
inline ImU32 kColAccent       = IM_COL32(0xE8, 0x1D, 0x48, 0xFF); // Primary accent
inline ImU32 kColAccentDark   = IM_COL32(0xA6, 0x12, 0x34, 0xFF); // Pressed / deep accent
inline ImU32 kColAccentSoft   = IM_COL32(0xE8, 0x1D, 0x48, 0x32); // Soft tinted accent pill fill
inline ImU32 kColAccentGlow   = IM_COL32(0xE8, 0x1D, 0x48, 0x1C); // Subtle accent ambient halo

// ============================================================================
// Apple 3-Tier Material Hierarchy, Depth & Semantic Vibrancy Tokens (§12, §16)
// ============================================================================
inline ImU32 kColChromeBg       = IM_COL32(0x0D, 0x0E, 0x13, 0xF2); // Tier 0: Sidebar / Top Header shell
inline ImU32 kColChromeBgTop    = IM_COL32(0x11, 0x13, 0x1A, 0xF4); // Tier 0 subtle top gradient stop
inline ImU32 kColChromeBgBottom = IM_COL32(0x0B, 0x0C, 0x10, 0xF6); // Tier 0 subtle bottom gradient stop
inline ImU32 kColCanvasBg       = IM_COL32(0x12, 0x13, 0x19, 0xFF); // Tier 1: Calm recessed main canvas
inline ImU32 kColCardBg         = IM_COL32(0x1A, 0x1C, 0x24, 0xF6); // Tier 2: Lifted content card
inline ImU32 kColCardBgHover    = IM_COL32(0x1F, 0x22, 0x2C, 0xF8); // Tier 2: Hovered card surface
inline ImU32 kColPopoverBg      = IM_COL32(0x18, 0x19, 0x22, 0xF5); // Tier 2+: Floating popover / modal / toast
inline ImU32 kColNavSelected    = IM_COL32(0x27, 0x2B, 0x36, 0xFF); // Quiet NeverLose active nav / row pill
inline ImU32 kColRowDivider     = IM_COL32(0x1C, 0x1F, 0x28, 0xFF); // Subtle inset hairline between card rows
inline ImU32 kColScrim          = IM_COL32(0x05, 0x06, 0x0A, 0x76); // Modal dimming backdrop scrim

// ============================================================================
// NeverLose + Apple Corner Radius Hierarchy (Generous outer vs crisp inner)
// ============================================================================
inline constexpr float kRadiusWindow   = 14.0f; // Outer shell window corners
inline constexpr float kRadiusPopup    = 15.0f; // Floating popovers / dropdowns / modals (14-16px)
inline constexpr float kRadiusCard     = 14.0f; // Settings cards / child boxes (13-14px)
inline constexpr float kRadiusPopupRow = 10.0f; // Hovered option row inside floating popovers
inline constexpr float kRadiusToggle   =  9.0f; // Compact 29x18 pill toggle (exact half-height)
inline constexpr float kRadiusNavPill  =  6.0f; // Sidebar nav pills, top toolbar pills, bottom user card
inline constexpr float kRadiusControl  =  5.0f; // Inner form controls: combos, inputs, value pills, swatches
inline constexpr float kRadiusSlider   =  2.0f; // Slim 3px slider track

inline ImU32 kColSpecularTop    = IM_COL32(0xFF, 0xFF, 0xFF, 0x1C); // 1px light-catching top specular edge
inline ImU32 kColSpecularSubtle = IM_COL32(0xFF, 0xFF, 0xFF, 0x10); // Subtle highlight for chips / controls
inline ImU32 kColHairline       = IM_COL32(0xFF, 0xFF, 0xFF, 0x1A); // Refined 1px hairline border
inline ImU32 kColHairlineStrong = IM_COL32(0xFF, 0xFF, 0xFF, 0x34); // Focused / active elevated border
inline ImU32 kColShadow         = IM_COL32(0x00, 0x00, 0x00, 0x58); // Soft elevation shadow tint
inline ImU32 kColTextVibrant    = IM_COL32(0xFF, 0xFF, 0xFF, 0xFC); // Vibrant text over translucent chrome
inline ImU32 kColTextOnAccent   = IM_COL32(0xFF, 0xFF, 0xFF, 0xFF); // Guaranteed contrast text on accent fills
inline ImU32 kColAccentHot      = IM_COL32(0xF6, 0x36, 0x5F, 0xFF); // Bright hover/active accent

// Semantic feedback tokens (status/info, completion/success, warning, error/danger)
inline ImU32 kColSuccess        = IM_COL32(0x30, 0xD1, 0x58, 0xFF);
inline ImU32 kColSuccessSoft    = IM_COL32(0x30, 0xD1, 0x58, 0x2A);
inline ImU32 kColWarning        = IM_COL32(0xFF, 0x9F, 0x0A, 0xFF);
inline ImU32 kColWarningSoft    = IM_COL32(0xFF, 0x9F, 0x0A, 0x2A);
inline ImU32 kColDanger         = IM_COL32(0xFF, 0x45, 0x3A, 0xFF);
inline ImU32 kColDangerSoft     = IM_COL32(0xFF, 0x45, 0x3A, 0x2A);
inline ImU32 kColInfo           = IM_COL32(0x0A, 0x84, 0xFF, 0xFF);
inline ImU32 kColInfoSoft       = IM_COL32(0x0A, 0x84, 0xFF, 0x2A);

// ============================================================================
// Optical Typography Font Roles (§15) + Legacy Aliases
// ============================================================================
extern ImFont* gFontDisplay;  // 22.0px SemiBold  (display / brand / modal titles)
extern ImFont* gFontSection;  // 16.0px SemiBold  (section / card headers)
extern ImFont* gFontBody;     // 14.5px Regular   (body copy, labels)
extern ImFont* gFontBodyBold; // 14.5px SemiBold  (emphasized labels, active nav, primary CTA)
extern ImFont* gFontCaption;  // 12.0px Medium    (metadata, badges, hints)
extern ImFont* gFontMono;     // 13.5px Monospace (tabular numbers, FPS, offsets, paths)

// Legacy font pointers (aliased to optical roles so existing callers keep working seamlessly)
extern ImFont* s_regularFont;
extern ImFont* s_boldFont;
extern ImFont* s_titleFont;

inline ImFont* ResolveFont(ImFont* preferred) noexcept {
    if (preferred) return preferred;
    if (gFontBody) return gFontBody;
    return ImGui::GetFont();
}

// Clamps base dark surface color luminance so light text stays readable regardless of picker choice.
inline ImVec4 SanitizeBaseDarkColor(ImVec4 color) noexcept {
    const auto safe = [](float v) noexcept {
        return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
    };
    float r = safe(color.x);
    float g = safe(color.y);
    float b = safe(color.z);
    // Cap relative luminance at 0.175 so bright white/muted text always maintains high contrast.
    constexpr float kMaxBaseLuminance = 0.175f;
    const float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    if (lum > kMaxBaseLuminance && lum > 1e-5f) {
        const float scale = kMaxBaseLuminance / lum;
        r *= scale;
        g *= scale;
        b *= scale;
    }
    return ImVec4(r, g, b, 1.0f);
}

// Clamps base light surface color luminance so dark ink text stays crisp and high-contrast.
inline ImVec4 SanitizeBaseLightColor(ImVec4 color) noexcept {
    const auto safe = [](float v) noexcept {
        return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.96f;
    };
    float r = safe(color.x);
    float g = safe(color.y);
    float b = safe(color.z);
    constexpr float kMinLightLuminance = 0.86f;
    const float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    if (lum < kMinLightLuminance) {
        const float lift = kMinLightLuminance - lum;
        r = std::clamp(r + lift, 0.0f, 1.0f);
        g = std::clamp(g + lift, 0.0f, 1.0f);
        b = std::clamp(b + lift, 0.0f, 1.0f);
    }
    return ImVec4(r, g, b, 1.0f);
}

bool Initialize();
void Apply();
void StepTransition(float dt);
void SnapTransition();
bool IsLightTheme() noexcept;
bool IsTransitioning() noexcept;

} // namespace UI::Theme
