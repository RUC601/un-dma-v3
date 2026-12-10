#include "Theme.hpp"
#include "AppleMotion.hpp"
#include "config/UiPreferences.hpp"
#include "Utils/Config.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>

namespace UI::Theme {

ImFont* gFontDisplay  = nullptr;
ImFont* gFontSection  = nullptr;
ImFont* gFontBody     = nullptr;
ImFont* gFontBodyBold = nullptr;
ImFont* gFontCaption  = nullptr;
ImFont* gFontMono     = nullptr;

ImFont* s_regularFont = nullptr;
ImFont* s_boldFont    = nullptr;
ImFont* s_titleFont   = nullptr;

namespace {

struct Palette {
    ImVec4 shell0{};
    ImVec4 shell1{};
    ImVec4 shell2{};
    ImVec4 panel{};
    ImVec4 panelSoft{};
    ImVec4 control{};
    ImVec4 controlHover{};
    ImVec4 controlHot{};
    ImVec4 stroke{};
    ImVec4 strokeDark{};
    ImVec4 text{};
    ImVec4 textMuted{};
    ImVec4 textDim{};
    ImVec4 accent{};
    ImVec4 accentDark{};
    ImVec4 accentSoft{};
    ImVec4 accentGlow{};

    ImVec4 chromeBg{};
    ImVec4 chromeBgTop{};
    ImVec4 chromeBgBottom{};
    ImVec4 canvasBg{};
    ImVec4 cardBg{};
    ImVec4 cardBgHover{};
    ImVec4 popoverBg{};
    ImVec4 navSelected{};
    ImVec4 rowDivider{};
    ImVec4 scrim{};

    ImVec4 specularTop{};
    ImVec4 specularSubtle{};
    ImVec4 hairline{};
    ImVec4 hairlineStrong{};
    ImVec4 shadow{};
    ImVec4 textVibrant{};
    ImVec4 textOnAccent{};
    ImVec4 accentHot{};

    ImVec4 success{};
    ImVec4 successSoft{};
    ImVec4 warning{};
    ImVec4 warningSoft{};
    ImVec4 danger{};
    ImVec4 dangerSoft{};
    ImVec4 info{};
    ImVec4 infoSoft{};
    ImVec4 scrollGrab{};
    ImVec4 scrollGrabHover{};
    ImVec4 tableAlt{};
};

Palette g_current{};
Palette g_target{};
bool g_hasPalette = false;
bool g_transitioning = false;
bool g_isLight = false;
int g_lastStepFrame = -1;

ImVec4 ClampRgb(ImVec4 c, float alpha = 1.0f) noexcept {
    const auto safe = [](float v) noexcept {
        return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
    };
    return ImVec4(safe(c.x), safe(c.y), safe(c.z), std::clamp(alpha, 0.0f, 1.0f));
}

ImVec4 ShiftRgb(ImVec4 base, float dr, float dg, float db, float alpha = 1.0f) noexcept {
    return ImVec4(
        std::clamp(base.x + dr, 0.0f, 1.0f),
        std::clamp(base.y + dg, 0.0f, 1.0f),
        std::clamp(base.z + db, 0.0f, 1.0f),
        std::clamp(alpha, 0.0f, 1.0f));
}

ImVec4 ShiftUniform(ImVec4 base, float delta, float alpha = 1.0f) noexcept {
    return ShiftRgb(base, delta, delta, delta, alpha);
}

ImVec4 MixRgb(ImVec4 a, ImVec4 b, float t, float alpha = 1.0f) noexcept {
    const float k = std::clamp(t, 0.0f, 1.0f);
    return ImVec4(
        std::clamp(a.x + (b.x - a.x) * k, 0.0f, 1.0f),
        std::clamp(a.y + (b.y - a.y) * k, 0.0f, 1.0f),
        std::clamp(a.z + (b.z - a.z) * k, 0.0f, 1.0f),
        std::clamp(alpha, 0.0f, 1.0f));
}

ImVec4 Rgba(int r, int g, int b, float a = 1.0f) noexcept {
    return ImVec4(
        static_cast<float>(r) / 255.0f,
        static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f,
        std::clamp(a, 0.0f, 1.0f));
}

float RelativeLuminance(const ImVec4& c) noexcept {
    return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
}

float MaxPaletteDelta(const Palette& a, const Palette& b) noexcept {
    auto d4 = [](const ImVec4& x, const ImVec4& y) noexcept {
        return (std::max)({
            std::fabs(x.x - y.x),
            std::fabs(x.y - y.y),
            std::fabs(x.z - y.z),
            std::fabs(x.w - y.w)
        });
    };
    float m = 0.0f;
    m = (std::max)(m, d4(a.shell0, b.shell0));
    m = (std::max)(m, d4(a.shell1, b.shell1));
    m = (std::max)(m, d4(a.panel, b.panel));
    m = (std::max)(m, d4(a.control, b.control));
    m = (std::max)(m, d4(a.stroke, b.stroke));
    m = (std::max)(m, d4(a.text, b.text));
    m = (std::max)(m, d4(a.textMuted, b.textMuted));
    m = (std::max)(m, d4(a.textDim, b.textDim));
    m = (std::max)(m, d4(a.textOnAccent, b.textOnAccent));
    m = (std::max)(m, d4(a.accent, b.accent));
    m = (std::max)(m, d4(a.accentSoft, b.accentSoft));
    m = (std::max)(m, d4(a.accentHot, b.accentHot));
    m = (std::max)(m, d4(a.chromeBg, b.chromeBg));
    m = (std::max)(m, d4(a.cardBg, b.cardBg));
    m = (std::max)(m, d4(a.popoverBg, b.popoverBg));
    m = (std::max)(m, d4(a.navSelected, b.navSelected));
    m = (std::max)(m, d4(a.scrim, b.scrim));
    m = (std::max)(m, d4(a.specularTop, b.specularTop));
    m = (std::max)(m, d4(a.hairline, b.hairline));
    m = (std::max)(m, d4(a.hairlineStrong, b.hairlineStrong));
    return m;
}

void LerpPalette(Palette& dst, const Palette& target, float k) noexcept {
    auto step = [k](ImVec4& cur, const ImVec4& tgt) noexcept {
        cur = UI::Apple::LerpColor(cur, tgt, k);
    };
    step(dst.shell0, target.shell0);
    step(dst.shell1, target.shell1);
    step(dst.shell2, target.shell2);
    step(dst.panel, target.panel);
    step(dst.panelSoft, target.panelSoft);
    step(dst.control, target.control);
    step(dst.controlHover, target.controlHover);
    step(dst.controlHot, target.controlHot);
    step(dst.stroke, target.stroke);
    step(dst.strokeDark, target.strokeDark);
    step(dst.text, target.text);
    step(dst.textMuted, target.textMuted);
    step(dst.textDim, target.textDim);
    step(dst.accent, target.accent);
    step(dst.accentDark, target.accentDark);
    step(dst.accentSoft, target.accentSoft);
    step(dst.accentGlow, target.accentGlow);

    step(dst.chromeBg, target.chromeBg);
    step(dst.chromeBgTop, target.chromeBgTop);
    step(dst.chromeBgBottom, target.chromeBgBottom);
    step(dst.canvasBg, target.canvasBg);
    step(dst.cardBg, target.cardBg);
    step(dst.cardBgHover, target.cardBgHover);
    step(dst.popoverBg, target.popoverBg);
    step(dst.navSelected, target.navSelected);
    step(dst.rowDivider, target.rowDivider);
    step(dst.scrim, target.scrim);

    step(dst.specularTop, target.specularTop);
    step(dst.specularSubtle, target.specularSubtle);
    step(dst.hairline, target.hairline);
    step(dst.hairlineStrong, target.hairlineStrong);
    step(dst.shadow, target.shadow);
    step(dst.textVibrant, target.textVibrant);
    step(dst.textOnAccent, target.textOnAccent);
    step(dst.accentHot, target.accentHot);

    step(dst.success, target.success);
    step(dst.successSoft, target.successSoft);
    step(dst.warning, target.warning);
    step(dst.warningSoft, target.warningSoft);
    step(dst.danger, target.danger);
    step(dst.dangerSoft, target.dangerSoft);
    step(dst.info, target.info);
    step(dst.infoSoft, target.infoSoft);
    step(dst.scrollGrab, target.scrollGrab);
    step(dst.scrollGrabHover, target.scrollGrabHover);
    step(dst.tableAlt, target.tableAlt);
}

Palette BuildTargetPalette(const Preferences::Values& prefs, bool isLight) noexcept {
    Palette p{};
    const bool reducedTrans = prefs.reducedTransparency || !prefs.consoleLayers;
    const bool highContrast = prefs.highContrast;
    const ImVec4 accent = ClampRgb(prefs.accent, 1.0f);

    // Choose dark vs white text on accent buttons automatically for optimal contrast
    p.textOnAccent = (RelativeLuminance(accent) > 0.62f)
        ? Rgba(15, 17, 22, 1.0f)
        : Rgba(255, 255, 255, 1.0f);

    if (!isLight) {
        // ====================================================================
        // Dark Apple Material Hierarchy (UN Crimson, Graphite, ED Violet, Obsidian)
        // ====================================================================
        const ImVec4 base = SanitizeBaseDarkColor(prefs.baseDark);
        const float chromeAlpha  = (highContrast || reducedTrans) ? 1.0f : 0.945f;
        const float cardAlpha    = (highContrast || reducedTrans) ? 1.0f : 0.960f;
        const float softAlpha    = (highContrast || reducedTrans) ? 1.0f : 0.880f;
        const float popoverAlpha = (highContrast || reducedTrans) ? 1.0f : 0.965f;

        // Tier 0: Structural chrome (sidebar rail & top bar) — deep quiet NeverLose ink
        p.chromeBg       = ShiftRgb(base, -0.002f,  0.002f,  0.014f, chromeAlpha);
        p.chromeBgTop    = ShiftRgb(base, -0.018f, -0.015f, -0.008f, chromeAlpha);
        p.chromeBgBottom = ShiftRgb(base, -0.014f, -0.012f, -0.004f, chromeAlpha);

        // Tier 1: Calm dark workspace shell canvas
        p.canvasBg = ShiftRgb(base, -0.016f, -0.014f, -0.006f, 1.0f);

        // Tier 2: Crisp 14px settings cards & elevated popovers (subtle quiet contrast)
        p.cardBg      = ShiftRgb(base,  0.010f,  0.014f,  0.024f, cardAlpha);
        p.cardBgHover = ShiftRgb(base,  0.026f,  0.031f,  0.044f, cardAlpha);
        p.popoverBg   = ShiftRgb(base,  0.032f,  0.036f,  0.050f, popoverAlpha);
        p.navSelected = ShiftRgb(base,  0.086f,  0.096f,  0.122f, 1.0f);
        p.rowDivider  = ShiftRgb(base,  0.044f,  0.050f,  0.068f, highContrast ? 0.90f : 0.72f);
        p.scrim       = Rgba(4, 5, 9, highContrast ? 0.64f : 0.48f);

        p.control      = ShiftRgb(base,  0.036f,  0.043f,  0.058f, 1.0f);
        p.controlHover = ShiftRgb(base,  0.068f,  0.078f,  0.098f, 1.0f);
        p.controlHot   = ShiftRgb(base,  0.100f,  0.112f,  0.138f, 1.0f);

        // Specular & crisp hairline border tokens (NeverLose quiet restraint + Apple 1px catch)
        p.specularTop    = highContrast ? Rgba(255, 255, 255, 0.00f) : Rgba(255, 255, 255, 0.088f);
        p.specularSubtle = highContrast ? Rgba(255, 255, 255, 0.00f) : Rgba(255, 255, 255, 0.055f);
        p.hairline       = highContrast ? Rgba(255, 255, 255, 0.56f) : Rgba(255, 255, 255, 0.092f);
        p.hairlineStrong = highContrast ? Rgba(255, 255, 255, 0.80f) : Rgba(255, 255, 255, 0.185f);
        p.shadow         = Rgba(0, 0, 0, highContrast ? 0.25f : 0.44f);

        // Legacy surface aliases aligned to the 3-tier hierarchy
        p.shell0     = p.canvasBg;
        p.shell1     = p.chromeBg;
        p.shell2     = p.chromeBgBottom;
        p.panel      = p.cardBg;
        p.panelSoft  = ShiftRgb(base, 0.026f, 0.029f, 0.036f, softAlpha);
        p.stroke     = p.hairline;
        p.strokeDark = Rgba(5, 6, 10, 0.90f);

        // Vibrancy typography ramp
        p.textVibrant = Rgba(255, 255, 255, 0.99f);
        p.text        = highContrast ? Rgba(255, 255, 255, 1.0f) : Rgba(242, 244, 248, 1.0f);
        p.textMuted   = highContrast ? Rgba(236, 240, 248, 1.0f) : Rgba(196, 201, 214, 1.0f);
        p.textDim     = highContrast ? Rgba(202, 208, 222, 1.0f) : Rgba(142, 149, 166, 1.0f);

        // Accent ramp
        p.accent     = accent;
        p.accentDark = MixRgb(base, accent, 0.34f, 1.0f);
        p.accentHot  = ShiftUniform(ImVec4(accent.x * 1.08f, accent.y * 1.08f, accent.z * 1.08f, 1.0f), 0.04f, 1.0f);
        p.accentSoft = ClampRgb(accent, highContrast ? 0.34f : 0.20f);
        p.accentGlow = ClampRgb(accent, highContrast ? 0.22f : 0.11f);

        // Apple Dark Semantic Feedback palette
        p.success     = Rgba(48, 209, 88, 1.0f);
        p.successSoft = Rgba(48, 209, 88, highContrast ? 0.28f : 0.17f);
        p.warning     = Rgba(255, 159, 10, 1.0f);
        p.warningSoft = Rgba(255, 159, 10, highContrast ? 0.28f : 0.17f);
        p.danger      = Rgba(255, 69, 58, 1.0f);
        p.dangerSoft  = Rgba(255, 69, 58, highContrast ? 0.28f : 0.17f);
        p.info        = Rgba(10, 132, 255, 1.0f);
        p.infoSoft    = Rgba(10, 132, 255, highContrast ? 0.28f : 0.17f);
        p.scrollGrab      = Rgba(255, 255, 255, highContrast ? 0.46f : 0.20f);
        p.scrollGrabHover = Rgba(255, 255, 255, highContrast ? 0.68f : 0.36f);
        p.tableAlt        = Rgba(255, 255, 255, 0.025f);
    } else {
        // ====================================================================
        // Light Apple Material Hierarchy (Apple Frost Light)
        // ====================================================================
        const ImVec4 base = SanitizeBaseLightColor(prefs.baseDark);
        const float chromeAlpha  = (highContrast || reducedTrans) ? 1.0f : 0.940f;
        const float cardAlpha    = (highContrast || reducedTrans) ? 1.0f : 0.975f;
        const float softAlpha    = (highContrast || reducedTrans) ? 1.0f : 0.920f;
        const float popoverAlpha = (highContrast || reducedTrans) ? 1.0f : 0.980f;

        // Tier 0: Frosted cool structural sidebar/header (slightly tinted below canvas)
        p.chromeBg       = ShiftRgb(base, -0.036f, -0.032f, -0.022f, chromeAlpha);
        p.chromeBgTop    = ShiftRgb(base, -0.024f, -0.020f, -0.012f, chromeAlpha);
        p.chromeBgBottom = ShiftRgb(base, -0.048f, -0.044f, -0.034f, chromeAlpha);

        // Tier 1: Calm alabaster main workspace canvas
        p.canvasBg = ShiftRgb(base, 0.002f, 0.003f, 0.005f, 1.0f);

        // Tier 2: Pure crisp white elevated cards & floating popovers
        p.cardBg      = Rgba(255, 255, 255, cardAlpha);
        p.cardBgHover = Rgba(250, 251, 254, cardAlpha);
        p.popoverBg   = Rgba(255, 255, 255, popoverAlpha);
        p.navSelected = ShiftRgb(base, -0.090f, -0.080f, -0.062f, 1.0f);
        p.rowDivider  = Rgba(15, 23, 42, highContrast ? 0.30f : 0.08f);
        p.scrim       = Rgba(14, 18, 28, highContrast ? 0.42f : 0.26f);

        p.control      = ShiftRgb(base, -0.030f, -0.026f, -0.018f, 1.0f);
        p.controlHover = ShiftRgb(base, -0.068f, -0.062f, -0.050f, 1.0f);
        p.controlHot   = ShiftRgb(base, -0.106f, -0.098f, -0.082f, 1.0f);

        // Specular & hairline borders
        p.specularTop    = highContrast ? Rgba(255, 255, 255, 0.00f) : Rgba(255, 255, 255, 0.85f);
        p.specularSubtle = highContrast ? Rgba(255, 255, 255, 0.00f) : Rgba(255, 255, 255, 0.55f);
        p.hairline       = highContrast ? Rgba(15, 20, 30, 0.58f)    : Rgba(15, 23, 42, 0.11f);
        p.hairlineStrong = highContrast ? Rgba(15, 20, 30, 0.82f)    : Rgba(15, 23, 42, 0.22f);
        p.shadow         = Rgba(15, 23, 42, highContrast ? 0.14f : 0.18f);

        p.shell0     = p.canvasBg;
        p.shell1     = p.chromeBg;
        p.shell2     = p.chromeBgBottom;
        p.panel      = p.cardBg;
        p.panelSoft  = ShiftRgb(base, 0.020f, 0.020f, 0.022f, softAlpha);
        p.stroke     = p.hairline;
        p.strokeDark = Rgba(195, 202, 214, 0.90f);

        // Dark ink vibrancy typography ramp
        p.textVibrant = Rgba(12, 14, 20, 0.98f);
        p.text        = highContrast ? Rgba(0, 0, 0, 1.0f)    : Rgba(22, 24, 31, 1.0f);
        p.textMuted   = highContrast ? Rgba(28, 32, 42, 1.0f) : Rgba(74, 82, 99, 1.0f);
        p.textDim     = highContrast ? Rgba(56, 62, 76, 1.0f) : Rgba(118, 126, 144, 1.0f);

        // Accent ramp
        p.accent     = accent;
        p.accentDark = MixRgb(Rgba(240, 244, 252, 1.0f), accent, 0.22f, 1.0f);
        p.accentHot  = MixRgb(accent, Rgba(0, 0, 0, 1.0f), 0.12f, 1.0f);
        p.accentSoft = ClampRgb(accent, highContrast ? 0.24f : 0.14f);
        p.accentGlow = ClampRgb(accent, highContrast ? 0.14f : 0.08f);

        // Apple Light Semantic Feedback palette
        p.success     = Rgba(40, 205, 65, 1.0f);
        p.successSoft = Rgba(40, 205, 65, highContrast ? 0.22f : 0.14f);
        p.warning     = Rgba(255, 149, 0, 1.0f);
        p.warningSoft = Rgba(255, 149, 0, highContrast ? 0.22f : 0.14f);
        p.danger      = Rgba(255, 59, 48, 1.0f);
        p.dangerSoft  = Rgba(255, 59, 48, highContrast ? 0.22f : 0.14f);
        p.info        = Rgba(0, 122, 255, 1.0f);
        p.infoSoft    = Rgba(0, 122, 255, highContrast ? 0.22f : 0.14f);
        p.scrollGrab      = Rgba(15, 23, 42, highContrast ? 0.44f : 0.22f);
        p.scrollGrabHover = Rgba(15, 23, 42, highContrast ? 0.62f : 0.38f);
        p.tableAlt        = Rgba(15, 23, 42, 0.03f);
    }

    return p;
}

void PublishTokensAndStyle(const Palette& p, const Preferences::Values& prefs, bool isLight) {
    auto u32 = [](const ImVec4& c) noexcept {
        return ImGui::ColorConvertFloat4ToU32(c);
    };

    kColShell0       = u32(p.shell0);
    kColShell1       = u32(p.shell1);
    kColShell2       = u32(p.shell2);
    kColPanel        = u32(p.panel);
    kColPanelSoft    = u32(p.panelSoft);
    kColControl      = u32(p.control);
    kColControlHover = u32(p.controlHover);
    kColControlHot   = u32(p.controlHot);
    kColStroke       = u32(p.stroke);
    kColStrokeDark   = u32(p.strokeDark);
    kColText         = u32(p.text);
    kColTextMuted    = u32(p.textMuted);
    kColTextDim      = u32(p.textDim);
    kColAccent       = u32(p.accent);
    kColAccentDark   = u32(p.accentDark);
    kColAccentSoft   = u32(p.accentSoft);
    kColAccentGlow   = u32(p.accentGlow);

    kColChromeBg       = u32(p.chromeBg);
    kColChromeBgTop    = u32(p.chromeBgTop);
    kColChromeBgBottom = u32(p.chromeBgBottom);
    kColCanvasBg       = u32(p.canvasBg);
    kColCardBg         = u32(p.cardBg);
    kColCardBgHover    = u32(p.cardBgHover);
    kColPopoverBg      = u32(p.popoverBg);
    kColNavSelected    = u32(p.navSelected);
    kColRowDivider     = u32(p.rowDivider);
    kColScrim          = u32(p.scrim);

    kColSpecularTop    = u32(p.specularTop);
    kColSpecularSubtle = u32(p.specularSubtle);
    kColHairline       = u32(p.hairline);
    kColHairlineStrong = u32(p.hairlineStrong);
    kColShadow         = u32(p.shadow);
    kColTextVibrant    = u32(p.textVibrant);
    kColTextOnAccent   = u32(p.textOnAccent);
    kColAccentHot      = u32(p.accentHot);

    kColSuccess        = u32(p.success);
    kColSuccessSoft    = u32(p.successSoft);
    kColWarning        = u32(p.warning);
    kColWarningSoft    = u32(p.warningSoft);
    kColDanger         = u32(p.danger);
    kColDangerSoft     = u32(p.dangerSoft);
    kColInfo           = u32(p.info);
    kColInfoSoft       = u32(p.infoSoft);

    if (ImGui::GetCurrentContext() == nullptr)
        return;

    const float uiScale = std::clamp(
        std::isfinite(prefs.uiScale) ? prefs.uiScale : 1.0f,
        Preferences::kMinUiScale,
        Preferences::kMaxUiScale);

    ImGuiStyle& style = ImGui::GetStyle();
    const float dpiScale = (std::max)(1.0f, style.FontScaleDpi);
    const float s = dpiScale * uiScale;

    style.FontScaleMain       = uiScale;
    style.AntiAliasedLines    = true;
    style.AntiAliasedLinesUseTex = true;
    style.AntiAliasedFill     = true;
    style.CurveTessellationTol = 0.85f;
    style.CircleTessellationMaxError = 0.25f;

    // NeverLose + Apple radius hierarchy: generous 14-15px cards/popovers vs crisp 5-6px controls/pills
    style.WindowRounding    = 0.0f; // Outer window corners handled by DWM DWMWCP_ROUND (14px fallback)
    style.ChildRounding     = kRadiusCard * s;
    style.FrameRounding     = kRadiusControl * s;
    style.PopupRounding     = kRadiusPopup * s;
    style.ScrollbarRounding = 4.0f * s;
    style.GrabRounding      = kRadiusControl * s;
    style.TabRounding       = kRadiusNavPill * s;

    const float borderPx    = prefs.highContrast ? 1.5f : 1.0f;
    style.WindowBorderSize  = 0.0f;
    style.ChildBorderSize   = borderPx;
    style.FrameBorderSize   = borderPx;
    style.PopupBorderSize   = borderPx;
    style.TabBorderSize     = 0.0f;

    style.WindowPadding     = ImVec2(0.0f, 0.0f);
    style.FramePadding      = ImVec2(10.0f * s, 6.0f * s);
    style.CellPadding       = ImVec2(8.0f * s, 5.0f * s);
    style.ItemSpacing       = ImVec2(9.0f * s, 7.0f * s);
    style.ItemInnerSpacing  = ImVec2(6.0f * s, 5.0f * s);
    style.IndentSpacing     = 16.0f * s;
    style.ScrollbarSize     = 6.5f * s;
    style.GrabMinSize       = 12.0f * s;

    // Populate EVERY ImGuiCol slot so zero legacy ImGui default blue ever leaks through
    (void)isLight;
    ImVec4* colors = style.Colors;
    const ImVec4 transparent(0.0f, 0.0f, 0.0f, 0.0f);
    const ImVec4 scrollGrab = p.scrollGrab;
    const ImVec4 scrollGrabHover = p.scrollGrabHover;
    const ImVec4 scrollGrabActive = p.accent;
    const ImVec4 tableAlt = p.tableAlt;

    colors[ImGuiCol_Text]                   = p.text;
    colors[ImGuiCol_TextDisabled]           = p.textDim;
    colors[ImGuiCol_WindowBg]               = p.canvasBg;
    colors[ImGuiCol_ChildBg]                = transparent;
    colors[ImGuiCol_PopupBg]                = p.popoverBg;
    colors[ImGuiCol_Border]                 = p.hairline;
    colors[ImGuiCol_BorderShadow]           = transparent;

    colors[ImGuiCol_FrameBg]                = p.control;
    colors[ImGuiCol_FrameBgHovered]         = p.controlHover;
    colors[ImGuiCol_FrameBgActive]          = p.controlHot;

    colors[ImGuiCol_TitleBg]                = p.chromeBg;
    colors[ImGuiCol_TitleBgActive]          = p.chromeBg;
    colors[ImGuiCol_TitleBgCollapsed]       = p.chromeBg;
    colors[ImGuiCol_MenuBarBg]              = p.chromeBg;

    colors[ImGuiCol_ScrollbarBg]            = transparent;
    colors[ImGuiCol_ScrollbarGrab]          = scrollGrab;
    colors[ImGuiCol_ScrollbarGrabHovered]   = scrollGrabHover;
    colors[ImGuiCol_ScrollbarGrabActive]    = scrollGrabActive;

    colors[ImGuiCol_CheckMark]              = p.textOnAccent;
    colors[ImGuiCol_CheckboxSelectedBg]     = p.accent;
    colors[ImGuiCol_SliderGrab]             = p.accent;
    colors[ImGuiCol_SliderGrabActive]       = p.accentHot;

    colors[ImGuiCol_Button]                 = p.control;
    colors[ImGuiCol_ButtonHovered]          = p.controlHover;
    colors[ImGuiCol_ButtonActive]           = p.controlHot;

    colors[ImGuiCol_Header]                 = p.accentSoft;
    colors[ImGuiCol_HeaderHovered]          = MixRgb(p.controlHover, p.accent, 0.35f, 0.92f);
    colors[ImGuiCol_HeaderActive]           = p.accent;

    colors[ImGuiCol_Separator]              = p.hairline;
    colors[ImGuiCol_SeparatorHovered]       = p.hairlineStrong;
    colors[ImGuiCol_SeparatorActive]        = p.accent;

    colors[ImGuiCol_ResizeGrip]             = transparent;
    colors[ImGuiCol_ResizeGripHovered]      = p.accentSoft;
    colors[ImGuiCol_ResizeGripActive]       = p.accent;
    colors[ImGuiCol_InputTextCursor]        = p.accent;

    colors[ImGuiCol_Tab]                    = p.control;
    colors[ImGuiCol_TabHovered]             = p.controlHover;
    colors[ImGuiCol_TabSelected]            = p.accentSoft;
    colors[ImGuiCol_TabSelectedOverline]    = p.accent;
    colors[ImGuiCol_TabDimmed]              = p.panelSoft;
    colors[ImGuiCol_TabDimmedSelected]      = p.control;
    colors[ImGuiCol_TabDimmedSelectedOverline] = p.hairlineStrong;

    colors[ImGuiCol_PlotLines]              = p.accent;
    colors[ImGuiCol_PlotLinesHovered]       = p.accentHot;
    colors[ImGuiCol_PlotHistogram]          = p.accent;
    colors[ImGuiCol_PlotHistogramHovered]   = p.accentHot;

    colors[ImGuiCol_TableHeaderBg]          = p.control;
    colors[ImGuiCol_TableBorderStrong]      = p.hairlineStrong;
    colors[ImGuiCol_TableBorderLight]       = p.hairline;
    colors[ImGuiCol_TableRowBg]             = transparent;
    colors[ImGuiCol_TableRowBgAlt]          = tableAlt;

    colors[ImGuiCol_TextLink]               = p.info;
    colors[ImGuiCol_TextSelectedBg]         = p.accentSoft;
    colors[ImGuiCol_TreeLines]              = p.hairlineStrong;
    colors[ImGuiCol_DragDropTarget]         = p.accent;
    colors[ImGuiCol_DragDropTargetBg]       = p.accentGlow;
    colors[ImGuiCol_UnsavedMarker]          = p.accent;
    colors[ImGuiCol_NavCursor]              = p.accent;
    colors[ImGuiCol_NavWindowingHighlight]  = p.hairlineStrong;
    colors[ImGuiCol_NavWindowingDimBg]      = p.scrim;
    colors[ImGuiCol_ModalWindowDimBg]       = p.scrim;
}

const char* FirstExistingFont(std::initializer_list<const char*> candidates) noexcept {
    std::error_code ec;
    for (const char* path : candidates) {
        if (path && std::filesystem::exists(path, ec))
            return path;
    }
    return nullptr;
}

} // namespace

bool Initialize() {
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigErrorRecoveryEnableTooltip = false;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    if (!gFontBody && !io.Fonts->Locked) {
        const char* latinRegular  = FirstExistingFont({
            "C:\\Windows\\Fonts\\segoeui.ttf",
            "C:\\Windows\\Fonts\\SegUIVar.ttf"
        });
        const char* latinSemiBold = FirstExistingFont({
            "C:\\Windows\\Fonts\\seguisb.ttf",
            "C:\\Windows\\Fonts\\segoeuib.ttf",
            "C:\\Windows\\Fonts\\segoeui.ttf"
        });
        const char* latinMono = FirstExistingFont({
            "C:\\Windows\\Fonts\\CascadiaMono.ttf",
            "C:\\Windows\\Fonts\\consola.ttf",
            "C:\\Windows\\Fonts\\segoeui.ttf"
        });
        const char* cjkRegular = FirstExistingFont({
            "C:\\Windows\\Fonts\\msyh.ttc",
            "C:\\Windows\\Fonts\\msyhl.ttc"
        });
        const char* cjkBold = FirstExistingFont({
            "C:\\Windows\\Fonts\\msyhbd.ttc",
            "C:\\Windows\\Fonts\\msyh.ttc"
        });

        auto addOpticalFont = [&](const char* primaryPath,
                                  const char* fallbackPath,
                                  float sizePx,
                                  float rasterizerMul) -> ImFont* {
            if (!primaryPath) return nullptr;
            ImFontConfig cfg;
            cfg.OversampleH = 3;
            cfg.OversampleV = 2;
            cfg.PixelSnapH = false;
            cfg.RasterizerMultiply = rasterizerMul;
            ImFont* font = io.Fonts->AddFontFromFileTTF(primaryPath, sizePx, &cfg);
            if (font && fallbackPath) {
                ImFontConfig mergeCfg;
                mergeCfg.MergeMode = true;
                mergeCfg.OversampleH = cfg.OversampleH;
                mergeCfg.OversampleV = cfg.OversampleV;
                mergeCfg.PixelSnapH = cfg.PixelSnapH;
                mergeCfg.RasterizerMultiply = rasterizerMul;
                io.Fonts->AddFontFromFileTTF(fallbackPath, sizePx, &mergeCfg,
                                             io.Fonts->GetGlyphRangesChineseFull());
            }
            return font;
        };

        // Load optical typography hierarchy (§15):
        // Distinct sizes & weights so headings, body, captions, and numeric readouts separate cleanly.
        gFontBody     = addOpticalFont(latinRegular,  cjkRegular, 14.5f, 1.06f);
        gFontBodyBold = addOpticalFont(latinSemiBold, cjkBold,    14.5f, 1.08f);
        gFontSection  = addOpticalFont(latinSemiBold, cjkBold,    16.0f, 1.08f);
        gFontDisplay  = addOpticalFont(latinSemiBold, cjkBold,    22.0f, 1.06f);
        gFontCaption  = addOpticalFont(latinSemiBold, cjkRegular, 12.0f, 1.02f);
        gFontMono     = addOpticalFont(latinMono,     cjkRegular, 13.5f, 1.04f);

        // Graceful fallbacks if any system font file is unavailable
        if (!gFontBodyBold) gFontBodyBold = gFontBody;
        if (!gFontSection)  gFontSection  = gFontBodyBold;
        if (!gFontDisplay)  gFontDisplay  = gFontSection;
        if (!gFontCaption)  gFontCaption  = gFontBody;
        if (!gFontMono)     gFontMono     = gFontBody;

        // Legacy aliases preserved 100%
        s_regularFont = gFontBody;
        s_boldFont    = gFontBodyBold;
        s_titleFont   = gFontDisplay ? gFontDisplay : gFontSection;

        if (gFontBody)
            io.FontDefault = gFontBody;
    } else if (gFontBody) {
        io.FontDefault = gFontBody;
    }

    Preferences::Load(OW::Config::uiLanguage);
    g_hasPalette = false;
    Apply();
    return gFontBody != nullptr || !io.Fonts->Locked;
}

void StepTransition(float dt) {
    if (!g_hasPalette) {
        g_current = g_target;
        g_hasPalette = true;
        g_transitioning = false;
        UI::Apple::Context().themeTransitionProgress = 1.0f;
        return;
    }

    const float delta = MaxPaletteDelta(g_current, g_target);
    constexpr float kConvergeEps = 1.0f / 512.0f;
    if (delta <= kConvergeEps) {
        g_current = g_target;
        g_transitioning = false;
        UI::Apple::Context().themeTransitionProgress = 1.0f;
        return;
    }

    // Smooth ~220ms theme cross-fade (kept smooth even in Reduced Motion per §14
    // to prevent abrupt brightness jumps on Dark <-> Light changes).
    const float duration = (std::max)(0.05f, UI::Apple::Context().themeTransitionDuration);
    const float k = UI::Apple::SmoothExpFactor(UI::Apple::ResolveFrameDt(dt), duration);
    LerpPalette(g_current, g_target, k);
    g_transitioning = MaxPaletteDelta(g_current, g_target) > kConvergeEps;
    if (!g_transitioning) {
        g_current = g_target;
        UI::Apple::Context().themeTransitionProgress = 1.0f;
    } else {
        auto& ctx = UI::Apple::Context();
        ctx.themeTransitionProgress = std::clamp(
            ctx.themeTransitionProgress + (1.0f - ctx.themeTransitionProgress) * k,
            0.0f, 0.99f);
    }
}

void SnapTransition() {
    g_current = g_target;
    g_hasPalette = true;
    g_transitioning = false;
    UI::Apple::Context().themeTransitionProgress = 1.0f;
}

void Apply() {
    const auto& preferences = Preferences::values;
    g_isLight = Preferences::IsActiveThemeLight();

    // Sync runtime AppleUiContext & spring store frame clock
    auto& ctx = UI::Apple::Context();
    ctx.reducedMotion       = preferences.reducedMotion;
    ctx.reducedTransparency = preferences.reducedTransparency;
    ctx.highContrast        = preferences.highContrast;
    ctx.isLightTheme        = g_isLight;
    ctx.uiScale             = std::clamp(
        std::isfinite(preferences.uiScale) ? preferences.uiScale : 1.0f,
        Preferences::kMinUiScale,
        Preferences::kMaxUiScale);

    const bool hasImGui = (ImGui::GetCurrentContext() != nullptr);
    const int frameCount = hasImGui ? ImGui::GetFrameCount() : -1;
    if (hasImGui && frameCount != g_lastStepFrame) {
        UI::Apple::Springs().BeginFrame(frameCount);
    }

    const Palette nextTarget = BuildTargetPalette(preferences, g_isLight);
    const bool targetChanged = !g_hasPalette || (MaxPaletteDelta(g_target, nextTarget) > (1.0f / 512.0f));
    g_target = nextTarget;

    if (!g_hasPalette || !hasImGui) {
        // Snap immediately on startup or headless calls (zero initial flash)
        SnapTransition();
    } else {
        if (targetChanged && !g_transitioning) {
            ctx.themeTransitionProgress = 0.0f;
            g_transitioning = true;
        }
        // Advance smooth transition at most once per rendered frame
        if (frameCount != g_lastStepFrame) {
            g_lastStepFrame = frameCount;
            StepTransition(ImGui::GetIO().DeltaTime);
        }
    }

    PublishTokensAndStyle(g_current, preferences, g_isLight);
}

bool IsLightTheme() noexcept {
    return g_isLight;
}

bool IsTransitioning() noexcept {
    return g_transitioning;
}

} // namespace UI::Theme
