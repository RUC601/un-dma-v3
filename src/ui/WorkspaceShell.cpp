#include "Search.hpp"
#include "runtime/LauncherBridge.hpp"
#include "WorkspaceShell.hpp"
#include "AppleMotion.hpp"
#include "Theme.hpp"
#include "config/UiPreferences.hpp"
#include "Utils/Config.hpp"
#include <imgui_internal.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>

namespace UI::Workspace {
namespace {

struct RectF {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;

    bool Contains(float x, float y, float pad = 0.0f) const noexcept {
        return x1 > x0 && y1 > y0 &&
               x >= (x0 - pad) && x <= (x1 + pad) &&
               y >= (y0 - pad) && y <= (y1 + pad);
    }
};

struct LiveDragZones {
    bool valid = false;
    bool blockedByPopup = false;
    RectF brandHero{};
    RectF rightToolbar{};
    std::array<RectF, 4> interactiveExclusions{};
    int exclusionCount = 0;
};

LiveDragZones g_dragZones{};

ImU32 ApplyAlpha(ImU32 col, float alphaMul) noexcept {
    return Apple::WithAlpha(col, std::clamp(alphaMul, 0.0f, 1.0f));
}

float ScaledFontPx(ImFont* font, float fallbackBasePx) noexcept {
    const auto& style = ImGui::GetStyle();
    const float globalScale = (std::max)(0.5f, style.FontScaleMain * style.FontScaleDpi);
    const float base = (font && font->LegacySize > 0.0f) ? font->LegacySize : fallbackBasePx;
    return base * globalScale;
}

bool IsSavingMessage(const std::string& status) noexcept {
    return status.find("保存中") != std::string::npos ||
           status.find("正在保存") != std::string::npos ||
           status.find("Saving") != std::string::npos;
}

// ============================================================================
// Apple Dynamic Notification Toast (§4, §7, §12, §13, §14)
// Generous NeverLose floating popover curve (kRadiusPopup = 15px) + spring slide.
// ============================================================================
void StatusToast(const Model& model, float scale) {
    static std::string s_cachedStatus;
    static bool s_cachedFailed = false;
    static float s_cachedAge = 0.0f;

    const bool hasLive = !model.status.empty() &&
                         (model.saveFailed || model.statusAge < 3.65f);
    if (hasLive) {
        s_cachedStatus = model.status;
        s_cachedFailed = model.saveFailed;
        s_cachedAge = model.statusAge;
    }

    auto& springs = Apple::Springs();
    const ImGuiID slideId = ImHashStr("##AppleToastSlide");
    const ImGuiID alphaId = ImHashStr("##AppleToastAlpha");

    const float alpha = springs.StepFromReducedMotionAware(
        alphaId, 0.0f, hasLive ? 1.0f : 0.0f,
        Apple::kSpringSnappy, -1.0f, Apple::MotionChannel::Opacity);
    const float motion = springs.StepFromReducedMotionAware(
        slideId, 0.0f, hasLive ? 1.0f : 0.0f,
        Apple::kSpringDefault, -1.0f, Apple::MotionChannel::Spatial);

    if (alpha <= 0.01f || s_cachedStatus.empty()) {
        if (!hasLive)
            s_cachedStatus.clear();
        return;
    }

    const auto& ctx = Apple::Context();
    const auto* viewport = ImGui::GetMainViewport();
    const float margin = 16.0f * scale;
    const float maxW = (std::max)(1.0f, (std::min)(316.0f * scale, viewport->WorkSize.x - margin * 2.0f));
    const float minW = (std::min)(184.0f * scale, maxW);

    ImFont* bodyFont = Theme::ResolveFont(Theme::gFontBodyBold);
    const float bodySize = ScaledFontPx(bodyFont, 14.5f);
    const float textMaxW = (std::max)(1.0f, maxW - 60.0f * scale);
    const ImVec2 textSize = bodyFont
        ? bodyFont->CalcTextSizeA(bodySize, FLT_MAX, textMaxW, s_cachedStatus.c_str())
        : ImGui::CalcTextSize(s_cachedStatus.c_str(), nullptr, false, textMaxW);

    const float width = std::clamp(textSize.x + 62.0f * scale, minW, maxW);
    const float height = (std::max)(44.0f * scale, textSize.y + 22.0f * scale);
    const float rounding = (std::min)(height * 0.46f, Theme::kRadiusPopup * scale);

    const float slideOffsetX = ctx.reducedMotion ? 0.0f : (1.0f - motion) * 24.0f * scale;
    const float slideOffsetY = ctx.reducedMotion ? 0.0f : (1.0f - motion) * 8.0f * scale;
    const float matScale = ctx.reducedMotion ? 1.0f : (0.95f + 0.05f * motion);

    ImVec2 pos(viewport->WorkPos.x + viewport->WorkSize.x - margin - width + slideOffsetX,
               viewport->WorkPos.y + viewport->WorkSize.y - margin - height + slideOffsetY);
    ImVec2 end(pos.x + width, pos.y + height);
    Apple::ScaleRectFromAnchor(pos, end, end, matScale);

    const bool isSaving = !s_cachedFailed && IsSavingMessage(s_cachedStatus);
    const ImU32 semColor = s_cachedFailed
        ? Theme::kColDanger
        : (isSaving ? Theme::kColInfo : Theme::kColSuccess);
    const ImU32 semSoft = s_cachedFailed
        ? Theme::kColDangerSoft
        : (isSaving ? Theme::kColInfoSoft : Theme::kColSuccessSoft);

    auto* draw = ImGui::GetForegroundDrawList();
    const ImU32 fillCol = ApplyAlpha(Theme::kColPopoverBg, alpha);
    const ImU32 specCol = ApplyAlpha(Theme::kColSpecularTop, alpha);
    const ImU32 borderCol = ApplyAlpha(
        Apple::LerpColorU32(Theme::kColHairlineStrong, semColor, s_cachedFailed ? 0.45f : 0.20f),
        alpha);

    Apple::DrawGlassSurface(draw, pos, end, rounding, fillCol, specCol, borderCol, 2.2f * alpha);

    const float curH = end.y - pos.y;
    const float badgeR = 11.0f * scale * matScale;
    const ImVec2 badge(pos.x + 22.0f * scale * matScale, pos.y + curH * 0.5f);
    draw->AddCircleFilled(badge, badgeR, ApplyAlpha(semSoft, alpha), 28);
    draw->AddCircle(badge, badgeR, ApplyAlpha(semColor, alpha * 0.42f), 28, 1.0f);

    const ImU32 iconCol = ApplyAlpha(semColor, alpha);
    if (s_cachedFailed) {
        draw->AddLine(ImVec2(badge.x, badge.y - 4.4f * scale), ImVec2(badge.x, badge.y + 1.0f * scale), iconCol, 1.8f * scale);
        draw->AddCircleFilled(ImVec2(badge.x, badge.y + 4.4f * scale), 1.1f * scale, iconCol, 12);
    } else if (isSaving) {
        const float t = ctx.reducedMotion ? 0.0f : static_cast<float>(ImGui::GetTime()) * 5.2f;
        draw->PathArcTo(badge, 4.8f * scale, t, t + 4.2f, 18);
        draw->PathStroke(iconCol, 0, 1.7f * scale);
    } else {
        draw->AddLine(ImVec2(badge.x - 4.2f * scale, badge.y + 0.3f * scale),
                      ImVec2(badge.x - 1.0f * scale, badge.y + 3.5f * scale), iconCol, 1.8f * scale);
        draw->AddLine(ImVec2(badge.x - 1.0f * scale, badge.y + 3.5f * scale),
                      ImVec2(badge.x + 4.8f * scale, badge.y - 3.3f * scale), iconCol, 1.8f * scale);
    }

    const ImVec2 textPos(pos.x + 41.0f * scale * matScale, pos.y + (curH - textSize.y) * 0.5f);
    draw->AddText(bodyFont ? bodyFont : ImGui::GetFont(), bodySize, textPos,
                  ApplyAlpha(Theme::kColTextVibrant, alpha), s_cachedStatus.c_str(), nullptr, textMaxW);

    if (!s_cachedFailed && !isSaving) {
        const float remaining = std::clamp(1.0f - s_cachedAge / 3.65f, 0.0f, 1.0f);
        const float barInset = rounding * 0.80f;
        const float barW = (std::max)(0.0f, (end.x - pos.x - barInset * 2.0f) * remaining);
        if (barW > 1.0f) {
            draw->AddRectFilled(
                ImVec2(pos.x + barInset, end.y - 2.8f * scale),
                ImVec2(pos.x + barInset + barW, end.y - 1.0f * scale),
                ApplyAlpha(semColor, alpha * 0.68f),
                1.0f * scale);
        }
    }
}

void Icon(ImDrawList* draw, ImVec2 p, int index, ImU32 color) {
    const float x = p.x + 8.0f, y = p.y + 8.0f;
    if (index == 0) {
        draw->AddCircle(ImVec2(x, y), 5.5f, color, 20, 1.35f); draw->AddCircleFilled(ImVec2(x, y), 1.4f, color);
        draw->AddLine(ImVec2(x - 8, y), ImVec2(x + 8, y), color, 1.25f); draw->AddLine(ImVec2(x, y - 8), ImVec2(x, y + 8), color, 1.25f);
    } else if (index == 1) {
        draw->AddRect(ImVec2(x - 4.5f, y - 7.5f), ImVec2(x + 4.5f, y + 7.5f), color, 4.5f, 0, 1.35f); draw->AddLine(ImVec2(x, y - 6.5f), ImVec2(x, y - 1), color, 1.35f);
    } else if (index == 2) {
        draw->AddCircle(ImVec2(x, y), 7.0f, color, 24, 1.25f);
        draw->AddCircle(ImVec2(x, y), 3.9f, color, 20, 1.25f);
        draw->AddCircleFilled(ImVec2(x, y), 1.5f, color);
    } else if (index == 3) {
        const ImVec2 points[] = {{x + 1.8f, y - 8}, {x - 5.5f, y + 1}, {x, y + 1}, {x - 1.8f, y + 8}, {x + 5.5f, y - 1.8f}, {x, y - 1.8f}};
        draw->AddPolyline(points, 6, color, ImDrawFlags_Closed, 1.45f);
    } else if (index == 4) {
        for (int i = 0; i < 3; ++i) {
            const float xx = x - 6.5f + i * 6.5f;
            draw->AddRect(ImVec2(xx - 1.8f, y - 4.5f), ImVec2(xx + 1.8f, y + 4.5f), color, 1, 0, 1.35f);
            if (i < 2) draw->AddLine(ImVec2(xx + 1.8f, y), ImVec2(xx + 4.7f, y), color, 1.35f);
        }
    } else if (index == 5) {
        draw->AddBezierCubic(ImVec2(x - 6.5f, y + 4.5f), ImVec2(x - 5.5f, y - 9), ImVec2(x + 5.5f, y - 9), ImVec2(x + 6.5f, y + 4.5f), color, 1.35f);
        draw->AddLine(ImVec2(x - 7.5f, y + 4.5f), ImVec2(x + 7.5f, y + 4.5f), color, 1.35f); draw->AddCircleFilled(ImVec2(x, y + 7.2f), 1.4f, color);
    } else if (index == 6) {
        draw->AddRect(ImVec2(x - 7.5f, y - 4.5f), ImVec2(x + 7.5f, y + 4.5f), color, 4.5f, 0, 1.35f); draw->AddCircle(ImVec2(x, y), 2.8f, color, 16, 1.35f);
    } else if (index == 7) {
        draw->AddCircle(ImVec2(x, y), 7.2f, color, 24, 1.35f); draw->AddCircleFilled(ImVec2(x - 2.8f, y - 2.8f), 1.4f, color);
        draw->AddCircleFilled(ImVec2(x + 2.8f, y - 2.8f), 1.4f, color); draw->AddCircleFilled(ImVec2(x - 3.6f, y + 1.8f), 1.4f, color);
    } else if (index == 8) {
        draw->AddCircle(ImVec2(x, y), 7.2f, color, 24, 1.35f); draw->AddCircle(ImVec2(x, y), 3.6f, color, 20, 1.35f);
    } else if (index == 9) {
        draw->AddCircle(ImVec2(x - 4.5f, y - 5.5f), 2.0f, color, 12, 1.35f); draw->AddCircle(ImVec2(x - 4.5f, y + 5.5f), 2.0f, color, 12, 1.35f);
        draw->AddCircle(ImVec2(x + 4.5f, y - 2.8f), 2.0f, color, 12, 1.35f);
        draw->AddLine(ImVec2(x - 4.5f, y - 3.5f), ImVec2(x - 4.5f, y + 3.5f), color, 1.35f);
        draw->AddBezierCubic(ImVec2(x + 4.5f, y - .8f), ImVec2(x + 4.5f, y + 2.8f), ImVec2(x - 4.5f, y + 1), ImVec2(x - 4.5f, y + 3.5f), color, 1.35f);
    } else if (index == 11) {
        draw->PathArcTo(ImVec2(x, y + 2.8f), 7.2f, IM_PI, 2 * IM_PI, 20); draw->PathStroke(color, 0, 1.35f);
        draw->AddLine(ImVec2(x - 7.2f, y + 2.8f), ImVec2(x - 5.0f, y + 2.8f), color, 1.35f); draw->AddLine(ImVec2(x + 5.0f, y + 2.8f), ImVec2(x + 7.2f, y + 2.8f), color, 1.35f);
        draw->AddLine(ImVec2(x, y + 2.8f), ImVec2(x + 3.6f, y - 2.2f), color, 1.45f); draw->AddCircleFilled(ImVec2(x, y + 2.8f), 1.6f, color);
    } else if (index == 12) {
        draw->AddRect(ImVec2(x - 4.5f, y - 3.6f), ImVec2(x + 4.5f, y + 2.8f), color, 1.5f, 0, 1.35f);
        draw->AddLine(ImVec2(x - 2.2f, y - 7.2f), ImVec2(x - 2.2f, y - 3.6f), color, 1.35f); draw->AddLine(ImVec2(x + 2.2f, y - 7.2f), ImVec2(x + 2.2f, y - 3.6f), color, 1.35f);
        draw->AddLine(ImVec2(x, y + 2.8f), ImVec2(x, y + 5.5f), color, 1.35f); draw->AddBezierCubic(ImVec2(x, y + 5.5f), ImVec2(x, y + 8), ImVec2(x + 4.5f, y + 8), ImVec2(x + 5.5f, y + 8), color, 1.35f);
    } else if (index == 13) {
        draw->AddRect(ImVec2(x - 8, y - 6.5f), ImVec2(x + 8, y + 3.6f), color, 2, 0, 1.35f);
        draw->AddLine(ImVec2(x, y + 3.6f), ImVec2(x, y + 7.2f), color, 1.35f); draw->AddLine(ImVec2(x - 3.6f, y + 7.2f), ImVec2(x + 3.6f, y + 7.2f), color, 1.35f);
        draw->AddLine(ImVec2(x - 2.8f, y - 3.6f), ImVec2(x + 2.8f, y - 3.6f), color, 1.35f); draw->AddLine(ImVec2(x, y - 3.6f), ImVec2(x, y + 1.4f), color, 1.35f);
    } else if (index == 14) {
        for (int sx = -1; sx <= 1; sx += 2) for (int sy = -1; sy <= 1; sy += 2) {
            draw->AddLine(ImVec2(x + sx * 7.2f, y + sy * 7.2f), ImVec2(x + sx * 3.6f, y + sy * 7.2f), color, 1.35f);
            draw->AddLine(ImVec2(x + sx * 7.2f, y + sy * 7.2f), ImVec2(x + sx * 7.2f, y + sy * 3.6f), color, 1.35f);
        }
        draw->AddCircle(ImVec2(x, y - 2.2f), 1.9f, color, 12, 1.35f);
        draw->AddBezierCubic(ImVec2(x - 3.6f, y + 4.0f), ImVec2(x - 3.2f, y + .5f), ImVec2(x + 3.2f, y + .5f), ImVec2(x + 3.6f, y + 4.0f), color, 1.35f);
    } else if (index == 15) {
        for (int i = 0; i < 8; ++i) {
            const float angle = i * IM_PI / 4, dx = std::cos(angle), dy = std::sin(angle);
            draw->AddLine(ImVec2(x + dx * 5.0f, y + dy * 5.0f), ImVec2(x + dx * 7.8f, y + dy * 7.8f), color, 2.3f);
        }
        draw->AddCircle(ImVec2(x, y), 5.4f, color, 24, 1.35f); draw->AddCircle(ImVec2(x, y), 2.2f, color, 16, 1.35f);
    } else if (index == 16) {
        const ImVec2 points[] = {{x - 8, y}, {x - 4.5f, y}, {x - 2.8f, y - 5.5f}, {x + 1, y + 6.5f}, {x + 3.2f, y - 1.8f}, {x + 4.5f, y}, {x + 8, y}};
        draw->AddPolyline(points, 7, color, ImDrawFlags_None, 1.45f);
    } else if (index == 17) {
        draw->AddRect(ImVec2(x - 8, y - 5.5f), ImVec2(x + 8, y + 5.5f), color, 2, 0, 1.35f);
        for (int row = 0; row < 2; ++row) for (int col = 0; col < 4; ++col)
            draw->AddCircleFilled(ImVec2(x - 5.4f + col * 3.6f, y - 2.6f + row * 4.5f), .8f, color);
    } else if (index == 18) {
        for (int i = 0; i < 5; ++i) {
            const float t = i * .2f, u = 1 - t;
            draw->AddCircleFilled(ImVec2(u * u * (x - 7.2f) + 2 * u * t * (x - 1) + t * t * (x + 4.5f),
                                         u * u * (y + 6.4f) + 2 * u * t * (y - 9.8f) + t * t * (y + 1)), 1.1f, color);
        }
        draw->AddCircle(ImVec2(x + 4.5f, y + 1), 2.8f, color, 16, 1.35f); draw->AddCircleFilled(ImVec2(x + 4.5f, y + 1), 1, color);
    } else {
        for (int row = 0; row < 3; ++row) {
            const float yy = y - 5.4f + row * 5.4f;
            draw->AddLine(ImVec2(x - 7.2f, yy), ImVec2(x + 7.2f, yy), color, 1.35f);
            draw->AddCircleFilled(ImVec2(x + (row == 1 ? 3.6f : -2.8f), yy), 2.2f, color);
        }
    }
}

// ============================================================================
// Commanding Sidebar Brand Hero Block (106px expanded -> 52px collapsed)
// Frameless 48px circular brand logo + bold 24.5px tracked UNLEASHED wordmark.
// ============================================================================
void DrawSidebarBrandHero(ImDrawList* draw, const Model& model, ImVec2 railOrigin,
                          float navWidth, float brandH, float expandT, float scale) {
    const float collapsedLogo = 36.0f * scale;
    const float expandedLogo = 48.0f * scale;
    const float logoSize = collapsedLogo + (expandedLogo - collapsedLogo) * expandT;

    // Frameless logo smoothly glides from centered (collapsed) to upper-hero (expanded)
    const float collapsedY = railOrigin.y + (brandH - logoSize) * 0.5f;
    const float expandedY = railOrigin.y + 13.0f * scale;
    const float logoY = collapsedY + (expandedY - collapsedY) * expandT;
    const float logoX = railOrigin.x + (navWidth - logoSize) * 0.5f;
    const ImVec2 lMin(logoX, logoY);
    const ImVec2 lMax(logoX + logoSize, logoY + logoSize);

    if (model.brandIcon) {
        draw->AddImage(model.brandIcon, lMin, lMax,
                       ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), IM_COL32_WHITE);
    } else {
        ImFont* dispFont = Theme::ResolveFont(Theme::gFontDisplay);
        const float gFs = 24.0f * scale;
        const ImVec2 gSz = dispFont ? dispFont->CalcTextSizeA(gFs, FLT_MAX, 0.0f, "U") : ImGui::CalcTextSize("U");
        draw->AddText(dispFont ? dispFont : ImGui::GetFont(), gFs,
                      ImVec2(lMin.x + (logoSize - gSz.x) * 0.5f, lMin.y + (logoSize - gSz.y) * 0.5f),
                      Theme::kColAccent, "U");
    }

    // Bold, commanding UNLEASHED wordmark cleanly centered below the frameless logo
    if (expandT > 0.25f) {
        const float textAlpha = std::clamp((expandT - 0.25f) / 0.75f, 0.0f, 1.0f);
        ImFont* dispFont = Theme::ResolveFont(Theme::gFontDisplay);
        const float wordFs = 24.5f * scale;
        const float track = Apple::kTrackingDisplay * 1.2f * scale;
        const float unW = Apple::CalcTrackedTextSize(dispFont, wordFs, "UN", track).x;
        const float leashedW = Apple::CalcTrackedTextSize(dispFont, wordFs, "LEASHED", track).x;
        const float totalW = unW + track + leashedW;
        const float textX = railOrigin.x + (navWidth - totalW) * 0.5f;
        const float textY = lMax.y + 7.0f * scale;

        draw->PushClipRect(railOrigin, ImVec2(railOrigin.x + navWidth, railOrigin.y + brandH), true);
        Apple::DrawTrackedText(draw, dispFont, wordFs, ImVec2(textX, textY),
                               ApplyAlpha(Theme::kColAccent, textAlpha), "UN", track);
        Apple::DrawTrackedText(draw, dispFont, wordFs, ImVec2(textX + unW + track, textY),
                               ApplyAlpha(Theme::kColTextVibrant, textAlpha), "LEASHED", track);
        draw->PopClipRect();
    }

    // Refined inset hairline separating Brand Hero from nav groups
    const float divInset = 12.0f * scale;
    const float divY = railOrigin.y + brandH - 0.5f;
    if (navWidth > divInset * 2.0f + 4.0f) {
        draw->AddLine(ImVec2(railOrigin.x + divInset, divY),
                      ImVec2(railOrigin.x + navWidth - divInset, divY),
                      Theme::kColRowDivider, 1.0f);
    }
}

// ============================================================================
// Top-Right Save Button (Crisp NeverLose toolbar pill kRadiusNavPill = 6px,
// instant pointer-down scale(0.97), calm clean vs. prominent unsaved/error)
// ============================================================================
void DrawSaveButton(const Model& model, const char* label, float width, float height, float scale,
                    const std::function<void()>& onSave) {
    const auto pos = ImGui::GetCursorScreenPos();
    const ImVec2 size(width, height);
    const bool pressed = ImGui::InvisibleButton("##SaveAllButton", size);
    const ImGuiID btnId = ImGui::GetItemID();
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();

    const bool justSaved = !model.saveFailed && !model.status.empty() &&
                           !IsSavingMessage(model.status) && model.statusAge < 1.35f;
    const bool prominent = model.hasUnsavedChanges || model.saveFailed;

    auto& springs = Apple::Springs();
    const float pressScale = springs.StepReducedMotionAware(
        btnId ^ 0x5A7E01u,
        active ? 0.97f : 1.0f,
        Apple::kSpringPress, -1.0f, Apple::MotionChannel::Scale);

    ImVec2 rMin = pos;
    ImVec2 rMax(pos.x + size.x, pos.y + size.y);
    const ImVec2 center((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f);
    Apple::ScaleRectFromAnchor(rMin, rMax, center, pressScale);

    const float rounding = Theme::kRadiusNavPill * scale;
    const auto& ctx = Apple::Context();

    ImU32 targetFill = Theme::kColControl;
    ImU32 targetBorder = Theme::kColHairline;
    ImU32 targetSpec = Theme::kColSpecularSubtle;
    ImU32 targetFg = Theme::kColTextVibrant;

    if (model.saveFailed) {
        targetFill = active ? Apple::LerpColorU32(Theme::kColDanger, IM_COL32(0, 0, 0, 255), 0.16f)
                            : (hovered ? Apple::LerpColorU32(Theme::kColDanger, IM_COL32(255, 255, 255, 255), 0.08f)
                                       : Theme::kColDanger);
        targetBorder = IM_COL32(255, 255, 255, 64);
        targetSpec = IM_COL32(255, 255, 255, 76);
        targetFg = IM_COL32(255, 255, 255, 252);
    } else if (justSaved) {
        targetFill = hovered ? Apple::LerpColorU32(Theme::kColSuccessSoft, Theme::kColControlHover, 0.35f)
                             : Theme::kColSuccessSoft;
        targetBorder = ApplyAlpha(Theme::kColSuccess, 0.52f);
        targetSpec = Theme::kColSpecularSubtle;
        targetFg = Theme::kColSuccess;
    } else if (prominent) {
        targetFill = active ? Apple::LerpColorU32(Theme::kColAccent, IM_COL32(0, 0, 0, 255), 0.14f)
                            : (hovered ? Theme::kColAccentHot : Theme::kColAccent);
        targetBorder = IM_COL32(255, 255, 255, hovered ? 86 : 52);
        targetSpec = IM_COL32(255, 255, 255, hovered ? 102 : 72);
        targetFg = Theme::kColTextOnAccent;
    } else {
        targetFill = active ? Theme::kColControlHot
                            : (hovered ? Theme::kColControlHover : Theme::kColCardBg);
        targetBorder = hovered ? Theme::kColHairlineStrong : Theme::kColHairline;
        targetSpec = Theme::kColSpecularSubtle;
        targetFg = hovered ? Theme::kColTextVibrant : Theme::kColText;
    }

    const ImU32 fillCol = springs.StepColorU32(btnId ^ 0x5A7E02u, targetFill, 0.13f);
    const ImU32 borderCol = springs.StepColorU32(btnId ^ 0x5A7E03u, targetBorder, 0.13f);
    const ImU32 fgCol = springs.StepColorU32(btnId ^ 0x5A7E04u, targetFg, 0.13f);

    auto* draw = ImGui::GetWindowDrawList();
    const float elev = (prominent || hovered) ? 0.55f : 0.0f;
    Apple::DrawGlassSurface(draw, rMin, rMax, rounding, fillCol, targetSpec, borderCol, elev);

    if (prominent && !ctx.highContrast) {
        draw->AddRectFilledMultiColor(
            ImVec2(rMin.x + 1.0f, rMin.y + 1.0f),
            ImVec2(rMax.x - 1.0f, rMax.y - 1.0f),
            IM_COL32(255, 255, 255, 16), IM_COL32(255, 255, 255, 16),
            IM_COL32(0, 0, 0, 20), IM_COL32(0, 0, 0, 20));
    }

    ImFont* font = Theme::ResolveFont(Theme::gFontBodyBold);
    const float fontSize = ScaledFontPx(font, 14.5f);
    const ImVec2 textSize = font
        ? font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, label)
        : ImGui::CalcTextSize(label);

    const float iconSize = 11.5f * scale * pressScale;
    const float gap = 6.5f * scale;
    const float dotExtra = (model.hasUnsavedChanges && !model.saveFailed && !justSaved) ? 8.0f * scale : 0.0f;
    const float totalW = dotExtra + iconSize + gap + textSize.x;
    const float curW = rMax.x - rMin.x;
    const float curH = rMax.y - rMin.y;
    float x = rMin.x + (curW - totalW) * 0.5f;
    const float midY = rMin.y + curH * 0.5f;

    if (dotExtra > 0.0f) {
        draw->AddCircleFilled(ImVec2(x + 2.2f * scale, midY), 2.4f * scale, fgCol, 14);
        x += dotExtra;
    }

    const float iconY = midY - iconSize * 0.5f;
    const ImU32 iconCol = (!prominent && !justSaved && !model.saveFailed)
        ? Apple::LerpColorU32(Theme::kColAccent, fgCol, hovered ? 0.35f : 0.65f)
        : fgCol;

    if (justSaved) {
        draw->AddLine(ImVec2(x + 1.0f * scale, midY + 0.5f * scale),
                      ImVec2(x + 4.2f * scale, midY + 4.0f * scale), iconCol, 1.7f * scale);
        draw->AddLine(ImVec2(x + 4.2f * scale, midY + 4.0f * scale),
                      ImVec2(x + 10.6f * scale, midY - 3.4f * scale), iconCol, 1.7f * scale);
    } else {
        draw->AddRect(ImVec2(x, iconY), ImVec2(x + iconSize, iconY + iconSize), iconCol, 2.0f * scale, 0, 1.3f * scale);
        draw->AddRect(ImVec2(x + 2.6f * scale, iconY), ImVec2(x + iconSize - 3.0f * scale, iconY + 4.0f * scale), iconCol, 0.0f, 0, 1.1f * scale);
        draw->AddRect(ImVec2(x + 2.4f * scale, iconY + 6.4f * scale), ImVec2(x + iconSize - 2.4f * scale, iconY + iconSize), iconCol, 0.0f, 0, 1.1f * scale);
    }

    draw->AddText(font ? font : ImGui::GetFont(), fontSize,
                  ImVec2(x + iconSize + gap, midY - textSize.y * 0.5f), fgCol, label);

    if (pressed && onSave) onSave();
}

// ============================================================================
// Bottom-Left Business Card ("名片" — crisp NeverLose membership card,
// kRadiusNavPill = 6px, 28px avatar, username + Till: Lifetime + trailing >)
// ============================================================================
void AccountCard(const Model& model, float width, float height, float scale, bool collapsed, float expandT, bool zh,
                 const std::function<void(ImVec2, ImVec2, float, bool)>& accountPopup) {
    const auto pos = ImGui::GetCursorScreenPos();
    const auto& username = V2::Launcher::username;
    const char* name = username.empty() ? "—" : username.c_str();
    const bool popupOpen = ImGui::IsPopupOpen("##AccountPopup", ImGuiPopupFlags_None);
    if (ImGui::InvisibleButton("##AccountCard", ImVec2(width, height))) {
        ImGui::OpenPopup("##AccountPopup");
    }
    const ImGuiID cardId = ImGui::GetItemID();
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();

    const char* connection = model.connected ? (zh ? "已连接" : "Connected") : (zh ? "未连接" : "Disconnected");
    ImGui::SetItemTooltip("%s\nTill: Lifetime\n%s%s%s%s%s%s%s",
        name, connection,
        model.connected && !model.region.empty() ? " · " : "",
        model.connected ? model.region.c_str() : "",
        model.connected && !model.buildVersion.empty() ? " · " : "",
        model.connected ? model.buildVersion.c_str() : "",
        !model.visibilityShort.empty() ? "\n" : "",
        !model.visibilityShort.empty() ? model.visibilityShort.c_str() : "");

    auto& springs = Apple::Springs();
    const float pressScale = springs.StepReducedMotionAware(
        cardId ^ 0xAC01u, active ? 0.975f : 1.0f,
        Apple::kSpringPress, -1.0f, Apple::MotionChannel::Scale);

    const ImU32 cardFillTarget = popupOpen
        ? Theme::kColNavSelected
        : (hovered ? Apple::LerpColorU32(Theme::kColCardBg, Theme::kColNavSelected, 0.72f)
                   : Theme::kColCardBg);
    const ImU32 cardBorderTarget = (popupOpen || hovered) ? Theme::kColHairlineStrong : Theme::kColHairline;
    const ImU32 cardFill = springs.StepColorU32(cardId ^ 0xAC02u, cardFillTarget, 0.13f);
    const ImU32 cardBorder = springs.StepColorU32(cardId ^ 0xAC03u, cardBorderTarget, 0.13f);

    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 end(pos.x + width, pos.y + height);

    const float cardInsetX = 8.0f * scale;
    const float cardInsetTop = 4.0f * scale;
    const float cardInsetBot = 8.0f * scale;
    ImVec2 cMin(pos.x + cardInsetX, pos.y + cardInsetTop);
    ImVec2 cMax(end.x - cardInsetX, end.y - cardInsetBot);
    const ImVec2 cCenter((cMin.x + cMax.x) * 0.5f, (cMin.y + cMax.y) * 0.5f);
    Apple::ScaleRectFromAnchor(cMin, cMax, cCenter, pressScale);

    const float cardRound = Theme::kRadiusNavPill * scale;
    Apple::DrawGlassSurface(
        draw, cMin, cMax, cardRound, cardFill,
        (hovered || popupOpen) ? Theme::kColSpecularTop : Theme::kColSpecularSubtle,
        cardBorder, (hovered || popupOpen) ? 0.45f : 0.20f);

    const float avRadius = 13.5f * scale * pressScale;
    const float collapsedCx = cCenter.x;
    const float expandedCx = cMin.x + 8.0f * scale + avRadius;
    const float cx = collapsedCx + (expandedCx - collapsedCx) * expandT;
    const float cy = cCenter.y;

    draw->AddCircleFilled(ImVec2(cx, cy), avRadius, Theme::kColControl, 28);
    draw->AddCircle(ImVec2(cx, cy), avRadius, Theme::kColHairlineStrong, 28, 1.0f);
    const ImU32 avatar = Theme::kColTextDim;
    draw->AddCircleFilled(ImVec2(cx, cy - 3.5f * scale), 3.8f * scale, avatar, 20);
    draw->PathLineTo(ImVec2(cx - 7.0f * scale, cy + 6.4f * scale));
    draw->PathBezierCubicCurveTo(ImVec2(cx - 6.3f * scale, cy + 0.3f * scale),
        ImVec2(cx + 6.3f * scale, cy + 0.3f * scale), ImVec2(cx + 7.0f * scale, cy + 6.4f * scale));
    draw->PathBezierCubicCurveTo(ImVec2(cx + 3.5f * scale, cy + 8.6f * scale),
        ImVec2(cx - 3.5f * scale, cy + 8.6f * scale), ImVec2(cx - 7.0f * scale, cy + 6.4f * scale));
    draw->PathFillConvex(avatar);

    const ImU32 connectionColor = model.connected ? Theme::kColSuccess : Theme::kColDanger;
    const ImVec2 badge(cx + 9.4f * scale, cy + 8.4f * scale);
    draw->AddCircleFilled(badge, 4.0f * scale, cardFill, 20);
    draw->AddCircleFilled(badge, 2.7f * scale, connectionColor, 20);

    if (expandT > 0.25f) {
        const float textAlpha = std::clamp((expandT - 0.25f) / 0.75f, 0.0f, 1.0f);
        ImFont* bodyFont = Theme::ResolveFont(Theme::gFontBodyBold);
        ImFont* capFont = Theme::ResolveFont(Theme::gFontCaption);
        const float fontSize = ScaledFontPx(bodyFont, 14.0f);
        const float smallSize = ScaledFontPx(capFont, 11.5f);
        const float blockH = fontSize + smallSize + 1.0f * scale;
        const float textY = cy - blockH * 0.5f;
        const float textX = cMin.x + 8.0f * scale + avRadius * 2.0f + 8.5f * scale;
        const float chevX = cMax.x - 9.5f * scale;
        const float textRight = chevX - 7.0f * scale;

        if (textRight > textX) {
            draw->PushClipRect(ImVec2(textX, cMin.y), ImVec2(textRight, cMax.y), true);
            draw->AddText(bodyFont ? bodyFont : ImGui::GetFont(), fontSize, ImVec2(textX, textY),
                          ApplyAlpha(Theme::kColTextVibrant, textAlpha), name);
            draw->AddText(capFont ? capFont : ImGui::GetFont(), smallSize,
                          ImVec2(textX, textY + fontSize + 1.0f * scale),
                          ApplyAlpha(Theme::kColTextDim, textAlpha), "Till: Lifetime");
            draw->PopClipRect();
        }

        const ImU32 chevCol = ApplyAlpha((hovered || popupOpen) ? Theme::kColTextVibrant : Theme::kColTextDim, textAlpha);
        draw->AddLine(ImVec2(chevX - 2.3f * scale, cy - 3.4f * scale), ImVec2(chevX + 1.1f * scale, cy), chevCol, 1.35f * scale);
        draw->AddLine(ImVec2(chevX + 1.1f * scale, cy), ImVec2(chevX - 2.3f * scale, cy + 3.4f * scale), chevCol, 1.35f * scale);
    }
    (void)collapsed;

    const float popupWidth = 248.0f * scale;
    const auto* viewport = ImGui::GetMainViewport();
    const float anchorMinX = viewport->WorkPos.x + 8.0f * scale;
    const float anchorMaxX = (std::max)(anchorMinX, viewport->WorkPos.x + viewport->WorkSize.x - popupWidth - 12.0f * scale);
    const float anchorX = std::clamp(end.x + 10.0f * scale, anchorMinX, anchorMaxX);
    const float anchorY = cMax.y;

    const ImGuiID popMatId = ImHashStr("##AppleAccountPopupMat");
    const ImGuiID popAlphaId = ImHashStr("##AppleAccountPopupAlpha");
    if (!popupOpen) {
        springs.Snap(popMatId, 0.95f);
        springs.Snap(popAlphaId, 0.0f);
    }

    const float popRound = Theme::kRadiusPopup * scale;
    ImGui::SetNextWindowPos(ImVec2(anchorX, anchorY), ImGuiCond_Appearing, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(popupWidth, 0.0f), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(11.0f * scale, 11.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, popRound);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
    const bool accountPopupOpened = ImGui::BeginPopup("##AccountPopup", ImGuiWindowFlags_NoMove);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    if (accountPopupOpened) {
        const float matScale = springs.StepReducedMotionAware(
            popMatId, 1.0f, Apple::kSpringSnappy, -1.0f, Apple::MotionChannel::Scale);
        const float popAlpha = springs.StepReducedMotionAware(
            popAlphaId, 1.0f, Apple::kSpringSnappy, -1.0f, Apple::MotionChannel::Opacity);

        const ImVec2 popupPos = ImGui::GetWindowPos();
        const ImVec2 popupSize = ImGui::GetWindowSize();
        ImVec2 gMin = popupPos;
        ImVec2 gMax(popupPos.x + popupSize.x, popupPos.y + popupSize.y);
        Apple::ScaleRectFromAnchor(gMin, gMax, ImVec2(popupPos.x, popupPos.y + popupSize.y), matScale);

        auto* popDraw = ImGui::GetWindowDrawList();
        popDraw->PushClipRectFullScreen();
        Apple::DrawGlassSurface(
            popDraw, gMin, gMax, popRound,
            ApplyAlpha(Theme::kColPopoverBg, popAlpha),
            ApplyAlpha(Theme::kColSpecularTop, popAlpha),
            ApplyAlpha(Theme::kColHairlineStrong, popAlpha),
            2.5f * popAlpha);
        popDraw->PopClipRect();

        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, popAlpha);
        if (accountPopup) {
            accountPopup(popupPos, popupSize, scale, zh);
        } else {
            ImGui::TextDisabled("UNLEASHED");
            ImGui::Spacing();
            ImGui::TextWrapped("%s", name);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(Theme::kColAccent), "Till: Lifetime");
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(connectionColor), "%s%s%s", connection,
                model.connected && !model.region.empty() ? " · " : "", model.connected ? model.region.c_str() : "");
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::BeginDisabled(username.empty());
            if (ImGui::Selectable(zh ? "复制 ID" : "Copy ID")) {
                ImGui::SetClipboardText(username.c_str());
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
        }
        ImGui::PopStyleVar();
        ImGui::EndPopup();
    }
}

// ============================================================================
// Compact 30x30 Sidebar Toggle Button (kRadiusNavPill = 6px, 0.97 press scale)
// Positioned at the far left of the Right Utility Toolbar (macOS / Arc pattern).
// ============================================================================
bool DrawSidebarToggleButton(bool collapsed, float width, float height, float scale, bool zh) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const char* btnLabel = collapsed ? ">##Expand" : "<##Collapse";
    const bool pressed = ImGui::InvisibleButton(btnLabel, ImVec2(width, height));
    const ImGuiID id = ImGui::GetItemID();
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();

    auto& springs = Apple::Springs();
    const float pressScale = springs.StepReducedMotionAware(
        id ^ 0x51DB01u, active ? 0.97f : 1.0f,
        Apple::kSpringPress, -1.0f, Apple::MotionChannel::Scale);
    const ImU32 bgCol = springs.StepColorU32(
        id ^ 0x51DB02u,
        active ? Theme::kColControlHot : (hovered ? Theme::kColControlHover : Theme::kColCardBg),
        0.12f);
    const ImU32 fgCol = springs.StepColorU32(
        id ^ 0x51DB03u,
        hovered ? Theme::kColTextVibrant : Theme::kColTextMuted,
        0.12f);

    ImVec2 rMin = pos;
    ImVec2 rMax(pos.x + width, pos.y + height);
    Apple::ScaleRectFromAnchor(rMin, rMax, ImVec2((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f), pressScale);

    auto* draw = ImGui::GetWindowDrawList();
    Apple::DrawGlassSurface(draw, rMin, rMax, Theme::kRadiusNavPill * scale, bgCol,
                            Theme::kColSpecularSubtle,
                            hovered ? Theme::kColHairlineStrong : Theme::kColHairline, 0.0f);

    const float cx = (rMin.x + rMax.x) * 0.5f;
    const float cy = (rMin.y + rMax.y) * 0.5f;
    const float bw = 13.0f * scale;
    const float bh = 10.0f * scale;
    const ImVec2 bMin(cx - bw * 0.5f, cy - bh * 0.5f);
    const ImVec2 bMax(cx + bw * 0.5f, cy + bh * 0.5f);
    draw->AddRect(bMin, bMax, fgCol, 2.2f * scale, 0, 1.25f * scale);
    const float splitX = bMin.x + 4.4f * scale;
    draw->AddLine(ImVec2(splitX, bMin.y + 0.8f), ImVec2(splitX, bMax.y - 0.8f), fgCol, 1.2f * scale);
    if (collapsed) {
        draw->AddLine(ImVec2(splitX + 2.4f * scale, cy - 2.1f * scale), ImVec2(splitX + 4.9f * scale, cy), fgCol, 1.25f * scale);
        draw->AddLine(ImVec2(splitX + 4.9f * scale, cy), ImVec2(splitX + 2.4f * scale, cy + 2.1f * scale), fgCol, 1.25f * scale);
    } else {
        draw->AddLine(ImVec2(splitX + 4.9f * scale, cy - 2.1f * scale), ImVec2(splitX + 2.4f * scale, cy), fgCol, 1.25f * scale);
        draw->AddLine(ImVec2(splitX + 2.4f * scale, cy), ImVec2(splitX + 4.9f * scale, cy + 2.1f * scale), fgCol, 1.25f * scale);
    }

    ImGui::SetItemTooltip("%s", collapsed ? (zh ? "展开导航" : "Expand navigation") : (zh ? "收起导航" : "Collapse navigation"));
    return pressed;
}

} // namespace

bool HasPublishedDragZones() noexcept {
    return g_dragZones.valid;
}

bool IsPointInDragZone(float clientX, float clientY) noexcept {
    if (!g_dragZones.valid || g_dragZones.blockedByPopup)
        return false;

    if (g_dragZones.brandHero.Contains(clientX, clientY))
        return true;

    if (g_dragZones.rightToolbar.Contains(clientX, clientY)) {
        for (int i = 0; i < g_dragZones.exclusionCount; ++i) {
            if (g_dragZones.interactiveExclusions[static_cast<size_t>(i)].Contains(clientX, clientY, 2.0f))
                return false;
        }
        return true;
    }

    return false;
}

void Render(Model& model, const std::function<void()>& save,
            const std::function<void(int)>& body,
            const std::function<void(float, bool)>& header,
            const std::function<void(ImVec2, ImVec2, float, bool)>& accountPopup) {
    const bool zh = OW::Config::uiLanguage == 1;
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    auto& preferences = Preferences::values;
    auto& springs = Apple::Springs();
    const auto* viewport = ImGui::GetMainViewport();

    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    if (ImGui::Begin("UNDMA V3##workspace", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
        auto* draw = ImGui::GetWindowDrawList();
        const ImVec2 origin = ImGui::GetWindowPos();
        const ImVec2 size = ImGui::GetWindowSize();
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float rowGap = ImGui::GetStyle().ItemSpacing.y;

        // Tier-1 calm workspace canvas fills full window
        draw->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y), Theme::kColCanvasBg);

        // ====================================================================
        // 1. Full-Height Left Sidebar Rail (x: 0 -> navWidth, y: 0 -> size.y)
        // ====================================================================
        const bool collapsed = preferences.sidebarCollapsed;
        const float collapsedW = 58.0f * scale;
        const float expandedW = (std::min)(190.0f * scale, (std::max)(178.0f * scale, size.x * 0.22f));
        const float targetNavW = collapsed ? collapsedW : expandedW;

        const ImGuiID navWId = ImHashStr("##AppleSidebarWidth");
        const float navWidth = springs.StepReducedMotionAware(
            navWId, targetNavW, Apple::kSpringDefault, -1.0f, Apple::MotionChannel::Spatial);
        const float expandT = std::clamp((navWidth - collapsedW) / (std::max)(1.0f, expandedW - collapsedW), 0.0f, 1.0f);

        // Brand Hero height smoothly springs 106px (expanded) <-> 52px (collapsed)
        const float rightBarBaseH = 52.0f * scale;
        const float brandHeroH = rightBarBaseH + (106.0f * scale - rightBarBaseH) * expandT;

        const ImVec2 sideMin = origin;
        const ImVec2 sideMax(origin.x + navWidth, origin.y + size.y);
        if (preferences.consoleLayers) {
            draw->AddRectFilledMultiColor(
                sideMin, sideMax,
                Theme::kColChromeBgTop, Theme::kColChromeBgTop,
                Theme::kColChromeBgBottom, Theme::kColChromeBgBottom);
            draw->AddLine(ImVec2(sideMin.x + 12.0f, sideMin.y + 0.5f),
                          ImVec2(sideMax.x - 1.0f, sideMin.y + 0.5f),
                          Theme::kColSpecularSubtle, 1.0f);
        } else {
            draw->AddRectFilled(sideMin, sideMax, Theme::kColChromeBg);
        }

        // Top Brand Hero Block inside the Left Sidebar Rail
        DrawSidebarBrandHero(draw, model, sideMin, navWidth, brandHeroH, expandT, scale);

        // Sidebar Navigation List + Bottom-Left Membership Business Card
        const float cardScale = collapsed ? scale : (std::min)(scale, (std::max)(0.85f, navWidth / 182.0f));
        const float cardHeight = (std::max)(54.0f * cardScale, ImGui::GetFontSize() * 2.0f + 22.0f);
        const float navPadX = 9.0f * scale;
        const float navBodyY = sideMin.y + brandHeroH + 4.0f * scale;
        const float navListH = (std::max)(1.0f, size.y - cardHeight - (navBodyY - sideMin.y) - 2.0f * scale);

        ImGui::SetCursorScreenPos(ImVec2(sideMin.x, navBodyY));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(navPadX, 3.0f * scale));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, 3.0f * scale));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        ImGui::BeginChild("BusinessNavigation", ImVec2(navWidth, navListH), ImGuiChildFlags_AlwaysUseWindowPadding,
                          collapsed ? ImGuiWindowFlags_NoScrollbar : ImGuiWindowFlags_None);
        {
            auto* navDraw = ImGui::GetWindowDrawList();
            const ImVec2 childPos = ImGui::GetWindowPos();
            const ImVec2 childSize = ImGui::GetWindowSize();
            const float scrollY = ImGui::GetScrollY();
            const float scrollMaxY = ImGui::GetScrollMaxY();

            ImDrawListSplitter navSplit;
            navSplit.Split(navDraw, 2);
            navSplit.SetCurrentChannel(navDraw, 1);

            const char* group = nullptr;
            const float navRowHeight = (std::max)(29.5f * scale, ImGui::GetFontSize() + 11.0f * scale);
            const float navRound = Theme::kRadiusNavPill * scale;
            ImFont* capFont = Theme::ResolveFont(Theme::gFontCaption);
            ImFont* labelFontReg = Theme::ResolveFont(Theme::gFontBody);
            ImFont* labelFontBold = Theme::ResolveFont(Theme::gFontBodyBold);
            const float capSize = ScaledFontPx(capFont, 11.2f);

            bool foundSelected = false;
            float selectedLocalY = 0.0f;
            float selectedRowX = childPos.x + navPadX;
            float selectedRowW = (std::max)(1.0f, navWidth - navPadX * 2.0f);

            for (int order = 0; order < static_cast<int>(model.pages.size()); ++order) {
                const int i = model.pages.size() == 16 ? (order == 12 ? 15 : order > 12 ? order - 1 : order) : order;
                const auto& page = model.pages[i];
                if (!page.visible) continue;
                if (!group || std::strcmp(group, page.group) != 0) {
                    if (group) ImGui::Dummy(ImVec2(0.0f, 3.0f * scale));
                    if (expandT > 0.25f) {
                        const float grpAlpha = std::clamp((expandT - 0.25f) / 0.75f, 0.0f, 1.0f);
                        const ImVec2 gp = ImGui::GetCursorScreenPos();
                        Apple::DrawTrackedText(
                            navDraw, capFont, capSize,
                            ImVec2(gp.x + 8.0f * scale, gp.y + 1.0f * scale),
                            ApplyAlpha(Theme::kColTextDim, grpAlpha * 0.88f),
                            page.group, Apple::kTrackingCaption * scale);
                        ImGui::Dummy(ImVec2(0.0f, capSize + 2.0f * scale));
                    } else if (group) {
                        const ImVec2 gp = ImGui::GetCursorScreenPos();
                        navDraw->AddLine(ImVec2(gp.x + 6.0f * scale, gp.y),
                                         ImVec2(gp.x + ImGui::GetContentRegionAvail().x - 6.0f * scale, gp.y),
                                         Theme::kColHairline, 1.0f);
                        ImGui::Dummy(ImVec2(0.0f, 2.5f * scale));
                    }
                    group = page.group;
                }

                ImGui::PushID(i);
                const bool selected = (model.selected == i);
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float rowWidth = ImGui::GetContentRegionAvail().x;
                if (ImGui::InvisibleButton("##Page", ImVec2(rowWidth, navRowHeight)))
                    model.selected = i;
                const ImGuiID rowId = ImGui::GetItemID();
                const bool hovered = ImGui::IsItemHovered();
                const bool active = ImGui::IsItemActive();

                if (selected) {
                    foundSelected = true;
                    selectedLocalY = (p.y - childPos.y) + scrollY;
                    selectedRowX = p.x;
                    selectedRowW = rowWidth;
                }

                const float pressScale = springs.StepReducedMotionAware(
                    rowId ^ 0xA101u, active ? 0.98f : 1.0f,
                    Apple::kSpringPress, -1.0f, Apple::MotionChannel::Scale);

                const ImU32 hoverCol = springs.StepColorU32(
                    rowId ^ 0xA102u,
                    (!selected && hovered)
                        ? (active ? Theme::kColControlHot : ApplyAlpha(Theme::kColControlHover, 0.58f))
                        : ApplyAlpha(Theme::kColControlHover, 0.0f),
                    0.11f);
                if (!selected && (hoverCol & IM_COL32_A_MASK) > 2) {
                    navSplit.SetCurrentChannel(navDraw, 0);
                    ImVec2 hMin = p;
                    ImVec2 hMax(p.x + rowWidth, p.y + navRowHeight);
                    Apple::ScaleRectFromAnchor(hMin, hMax, ImVec2((hMin.x + hMax.x) * 0.5f, (hMin.y + hMax.y) * 0.5f), pressScale);
                    navDraw->AddRectFilled(hMin, hMax, hoverCol, navRound);
                    navSplit.SetCurrentChannel(navDraw, 1);
                }

                const ImU32 iconColor = springs.StepColorU32(
                    rowId ^ 0xA103u,
                    selected ? Theme::kColAccent : (hovered ? Theme::kColTextVibrant : Theme::kColTextDim),
                    0.13f);
                const ImU32 textColor = springs.StepColorU32(
                    rowId ^ 0xA104u,
                    selected ? Theme::kColTextVibrant : (hovered ? Theme::kColText : Theme::kColTextMuted),
                    0.13f);

                const float collapsedIconX = p.x + (rowWidth - 16.0f) * 0.5f;
                const float expandedIconX = p.x + 10.0f * scale;
                const float iconX = collapsedIconX + (expandedIconX - collapsedIconX) * expandT;
                const float iconY = p.y + (navRowHeight - 16.0f) * 0.5f;
                Icon(navDraw, ImVec2(iconX, iconY), i, iconColor);

                if (expandT > 0.25f) {
                    const float lblAlpha = std::clamp((expandT - 0.25f) / 0.75f, 0.0f, 1.0f);
                    ImFont* rowFont = selected ? labelFontBold : labelFontReg;
                    const float rowFs = ScaledFontPx(rowFont, 14.2f);
                    const float lblX = p.x + 33.0f * scale;
                    const float lblMaxX = p.x + rowWidth - 6.0f * scale;
                    if (lblMaxX > lblX) {
                        navDraw->PushClipRect(ImVec2(lblX, p.y), ImVec2(lblMaxX, p.y + navRowHeight), true);
                        navDraw->AddText(rowFont ? rowFont : ImGui::GetFont(), rowFs,
                                         ImVec2(lblX, p.y + (navRowHeight - rowFs) * 0.5f),
                                         ApplyAlpha(textColor, lblAlpha), page.label);
                        navDraw->PopClipRect();
                    }
                }

                ImGui::SetItemTooltip("%s / %s", page.group, page.label);
                ImGui::PopID();
            }

            if (foundSelected) {
                const ImGuiID pillYId = ImHashStr("##AppleNavPillLocalY");
                const float animLocalY = springs.StepReducedMotionAware(
                    pillYId, selectedLocalY, Apple::kSpringSnappy, -1.0f, Apple::MotionChannel::Spatial);
                const float pillScreenY = childPos.y + animLocalY - scrollY;
                const ImVec2 pillMin(selectedRowX, pillScreenY);
                const ImVec2 pillMax(selectedRowX + selectedRowW, pillScreenY + navRowHeight);

                navSplit.SetCurrentChannel(navDraw, 0);
                Apple::DrawGlassSurface(
                    navDraw, pillMin, pillMax, navRound,
                    Theme::kColNavSelected, Theme::kColSpecularSubtle, Theme::kColHairline, 0.0f);
            }

            navSplit.Merge(navDraw);

            Apple::DrawScrollEdgeFades(navDraw, childPos, ImVec2(childPos.x + childSize.x, childPos.y + childSize.y),
                                       Theme::kColChromeBg, scrollY, scrollMaxY, 16.0f * scale);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor();

        ImGui::SetCursorScreenPos(ImVec2(sideMin.x, origin.y + size.y - cardHeight));
        AccountCard(model, navWidth, cardHeight, cardScale, collapsed, expandT, zh, accountPopup);

        // ====================================================================
        // 2. Independent Compact Right Utility Toolbar (x: navWidth -> size.x)
        // ====================================================================
        const float rightX = origin.x + navWidth;
        const float rightW = (std::max)(1.0f, size.x - navWidth);
        const float barPadX = 14.0f * scale;
        const float innerW = (std::max)(1.0f, rightW - barPadX * 2.0f);
        const float frameHeight = ImGui::GetFrameHeight();
        const float itemH = (std::max)(30.0f * scale, frameHeight + 1.0f * scale);
        const float toggleBtnW = itemH; // Crisp square 30x30 toggle button
        const float ctrlGap = 10.0f * scale;

        ImFont* saveFont = Theme::ResolveFont(Theme::gFontBodyBold);
        const float saveFontPx = ScaledFontPx(saveFont, 14.5f);
        const float saveTextW = saveFont
            ? saveFont->CalcTextSizeA(saveFontPx, FLT_MAX, 0.0f, model.saveLabel).x
            : ImGui::CalcTextSize(model.saveLabel).x;
        const float saveWidth = (std::max)(112.0f * scale, saveTextW + 42.0f * scale);

        const bool stackedHeader = model.headerWidth > innerW;
        const float headerWidth = header ? (stackedHeader ? model.headerColumnWidth : model.headerWidth) : 0.0f;
        const float headerHeight = stackedHeader ? (itemH * 2.0f + rowGap) : itemH;

        const float rightGroupW = (headerWidth > 0.0f ? (headerWidth + 8.0f * scale) : 0.0f) + saveWidth;
        const float searchMin = 136.0f * scale;
        const float searchMax = 264.0f * scale;
        const float leftSearchAvail = innerW - toggleBtnW - ctrlGap - rightGroupW - ctrlGap * 1.5f;
        const bool singleRowBar = !stackedHeader && leftSearchAvail >= searchMin;

        float searchW = singleRowBar
            ? std::clamp(leftSearchAvail, searchMin, searchMax)
            : std::clamp(innerW - toggleBtnW - ctrlGap, 1.0f, searchMax);

        const float topBarPadY = 11.0f * scale;
        const float row1Y = origin.y + topBarPadY;
        const float row2Y = row1Y + itemH + rowGap;
        float rightBarH = rightBarBaseH;

        const ImVec2 togglePos(rightX + barPadX, row1Y);
        const ImVec2 searchPos(togglePos.x + toggleBtnW + ctrlGap, row1Y);
        ImVec2 headerPos(0.0f, 0.0f);
        ImVec2 savePos(0.0f, 0.0f);

        if (singleRowBar) {
            rightBarH = (std::max)(rightBarBaseH, itemH + topBarPadY * 2.0f);
            const float centerRowY = origin.y + (rightBarH - itemH) * 0.5f;
            const float rightEdge = rightX + rightW - barPadX;
            savePos = ImVec2(rightEdge - saveWidth, centerRowY);
            headerPos = ImVec2(savePos.x - 8.0f * scale - headerWidth, centerRowY);
        } else {
            const float rightEdge = rightX + rightW - barPadX;
            if (headerWidth + 8.0f * scale + saveWidth <= innerW) {
                savePos = ImVec2(rightEdge - saveWidth, row2Y);
                headerPos = ImVec2(savePos.x - 8.0f * scale - headerWidth, row2Y);
                rightBarH = (row2Y + (std::max)(itemH, headerHeight) - origin.y) + topBarPadY;
            } else {
                headerPos = ImVec2(rightX + barPadX, row2Y);
                savePos = ImVec2((std::max)(rightX + barPadX, rightEdge - saveWidth), row2Y + headerHeight + rowGap);
                rightBarH = (savePos.y + itemH - origin.y) + topBarPadY;
            }
        }

        const float row1AlignedY = singleRowBar ? (origin.y + (rightBarH - itemH) * 0.5f) : row1Y;
        const ImVec2 finalTogglePos(togglePos.x, row1AlignedY);
        const ImVec2 finalSearchPos(searchPos.x, row1AlignedY);
        const ImVec2 finalSearchEnd(finalSearchPos.x + searchW, finalSearchPos.y + itemH);

        // Tier-0 Right Utility Toolbar background (seamless with full-height sidebar chrome)
        const ImVec2 rBarMin(rightX, origin.y);
        const ImVec2 rBarMax(origin.x + size.x, origin.y + rightBarH);
        if (preferences.consoleLayers) {
            draw->AddRectFilledMultiColor(
                rBarMin, rBarMax,
                Theme::kColChromeBgTop, Theme::kColChromeBgTop,
                Theme::kColChromeBgBottom, Theme::kColChromeBgBottom);
            draw->AddLine(ImVec2(rBarMin.x + 1.0f, rBarMin.y + 0.5f),
                          ImVec2(rBarMax.x - 12.0f, rBarMin.y + 0.5f),
                          Theme::kColSpecularSubtle, 1.0f);
        } else {
            draw->AddRectFilled(rBarMin, rBarMax, Theme::kColChromeBg);
        }
        draw->AddLine(ImVec2(rBarMin.x, rBarMax.y - 0.5f),
                      ImVec2(rBarMax.x, rBarMax.y - 0.5f),
                      Theme::kColHairline, Apple::Context().BorderThickness(1.0f));

        // Full-height vertical hairline + subtle shadow separating Left Rail from Right Side
        const ImU32 edgeShadowL = ApplyAlpha(Theme::kColShadow, Apple::Context().isLightTheme ? 0.16f : 0.26f);
        const ImU32 edgeShadowR = Apple::SetAlpha(Theme::kColShadow, 0);
        draw->AddRectFilledMultiColor(
            ImVec2(sideMax.x, origin.y + rightBarH),
            ImVec2(sideMax.x + 6.0f * scale, origin.y + size.y),
            edgeShadowL, edgeShadowR, edgeShadowR, edgeShadowL);
        draw->AddLine(ImVec2(sideMax.x - 0.5f, origin.y),
                      ImVec2(sideMax.x - 0.5f, origin.y + size.y),
                      Theme::kColHairline, Apple::Context().BorderThickness(1.0f));

        // Left of Right Toolbar: 30x30 Sidebar Collapse Toggle button
        ImGui::SetCursorScreenPos(finalTogglePos);
        if (DrawSidebarToggleButton(collapsed, toggleBtnW, itemH, scale, zh)) {
            preferences.sidebarCollapsed = !preferences.sidebarCollapsed;
            Preferences::Save();
        }

        // Next to Toggle: Crisp Global Search (kRadiusControl = 5px) + 15px glass popover
        static char query[128]{};
        const float searchRadius = Theme::kRadiusControl * scale;
        const ImGuiID searchAnimId = ImHashStr("##AppleGlobalSearchFocus");
        const bool searchPopupOpen = ImGui::IsPopupOpen("##SearchResults", ImGuiPopupFlags_None);
        const bool searchHovered = ImGui::IsMouseHoveringRect(finalSearchPos, finalSearchEnd);
        const float focusT = springs.StepReducedMotionAware(
            searchAnimId, searchPopupOpen ? 1.0f : (searchHovered ? 0.35f : 0.0f),
            Apple::kSpringSnappy, -1.0f, Apple::MotionChannel::Color);

        const ImU32 searchBg = Apple::LerpColorU32(Theme::kColControl, Theme::kColControlHover, focusT * 0.60f);
        const ImU32 searchBorder = Apple::LerpColorU32(Theme::kColHairline, Theme::kColAccent, searchPopupOpen ? 0.80f : focusT * 0.35f);

        Apple::DrawGlassSurface(draw, finalSearchPos, finalSearchEnd, searchRadius,
                                searchBg, Theme::kColSpecularSubtle, searchBorder, 0.0f);

        const float glassCx = finalSearchPos.x + 13.0f * scale;
        const float glassCy = finalSearchPos.y + itemH * 0.5f - 0.5f * scale;
        const ImU32 glassCol = Apple::LerpColorU32(Theme::kColTextDim, Theme::kColAccent, searchPopupOpen ? 0.85f : focusT * 0.4f);
        draw->AddCircle(ImVec2(glassCx, glassCy), 4.1f * scale, glassCol, 18, 1.3f * scale);
        draw->AddLine(ImVec2(glassCx + 3.0f * scale, glassCy + 3.0f * scale),
                      ImVec2(glassCx + 5.8f * scale, glassCy + 5.8f * scale), glassCol, 1.45f * scale);

        ImGui::SetCursorScreenPos(ImVec2(finalSearchPos.x + 22.0f * scale, finalSearchPos.y));
        ImGui::SetNextItemWidth((std::max)(1.0f, searchW - 28.0f * scale));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, searchRadius);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                            ImVec2(4.0f * scale, (std::max)(0.0f, (itemH - ImGui::GetTextLineHeight()) * 0.5f)));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(0, 0, 0, 0));
        ImGui::InputTextWithHint("##GlobalSearch", zh ? "搜索设置…" : "Search...", query, sizeof(query));
        const bool searchActivated = ImGui::IsItemActivated() || ImGui::IsItemEdited();
        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar(3);

        if (searchActivated)
            ImGui::OpenPopup("##SearchResults");

        // Origin-anchored glass Search Results Popover (kRadiusPopup = 15px)
        const ImGuiID searchPopScaleId = ImHashStr("##AppleSearchPopScale");
        const ImGuiID searchPopAlphaId = ImHashStr("##AppleSearchPopAlpha");
        if (!ImGui::IsPopupOpen("##SearchResults", ImGuiPopupFlags_None)) {
            springs.Snap(searchPopScaleId, 0.95f);
            springs.Snap(searchPopAlphaId, 0.0f);
        }

        const float searchPopW = (std::max)(316.0f * scale, searchW + 40.0f * scale);
        const float searchPopMinX = viewport->WorkPos.x + 10.0f;
        const float searchPopMaxX = (std::max)(searchPopMinX, viewport->WorkPos.x + viewport->WorkSize.x - searchPopW - 10.0f);
        const float searchPopX = std::clamp(finalSearchPos.x, searchPopMinX, searchPopMaxX);
        const float searchPopRound = Theme::kRadiusPopup * scale;
        ImGui::SetNextWindowPos(ImVec2(searchPopX, finalSearchEnd.y + 6.0f * scale), ImGuiCond_Appearing);
        ImGui::SetNextWindowSizeConstraints(ImVec2(searchPopW, 0.0f), ImVec2(searchPopW, 360.0f * scale));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(11.0f * scale, 11.0f * scale));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, searchPopRound);
        ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
        const bool searchPopupOpened = ImGui::BeginPopup("##SearchResults");
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(3);
        if (searchPopupOpened) {
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, Theme::kRadiusPopupRow * scale);
            const float popS = springs.StepReducedMotionAware(
                searchPopScaleId, 1.0f, Apple::kSpringSnappy, -1.0f, Apple::MotionChannel::Scale);
            const float popA = springs.StepReducedMotionAware(
                searchPopAlphaId, 1.0f, Apple::kSpringSnappy, -1.0f, Apple::MotionChannel::Opacity);

            const ImVec2 pPos = ImGui::GetWindowPos();
            const ImVec2 pSz = ImGui::GetWindowSize();
            ImVec2 gMin = pPos;
            ImVec2 gMax(pPos.x + pSz.x, pPos.y + pSz.y);
            Apple::ScaleRectFromAnchor(gMin, gMax, ImVec2(pPos.x + searchW * 0.5f, pPos.y), popS);

            auto* pDraw = ImGui::GetWindowDrawList();
            pDraw->PushClipRectFullScreen();
            Apple::DrawGlassSurface(
                pDraw, gMin, gMax, searchPopRound,
                ApplyAlpha(Theme::kColPopoverBg, popA),
                ApplyAlpha(Theme::kColSpecularTop, popA),
                ApplyAlpha(Theme::kColHairlineStrong, popA),
                2.5f * popA);
            pDraw->PopClipRect();

            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, popA);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, Theme::kRadiusControl * scale);
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputTextWithHint("##searchQuery", zh ? "搜索设置…" : "Search settings...", query, sizeof(query));
            ImGui::PopStyleVar();
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere(-1);
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            bool matched = false;
            const bool allowMemoryWrite = Preferences::ActiveAllowMemoryWrite();
            for (const auto& entry : Search::entries) {
                if (!Search::EntryVisible(entry, allowMemoryWrite)) continue;
                if (entry.page < 0 || entry.page >= static_cast<int>(model.pages.size()) || !model.pages[entry.page].visible) continue;
                const auto* localized = UI::Text::Label(entry.label, zh);
                if (!query[0] || (!ImStristr(entry.label, nullptr, query, nullptr) && !ImStristr(localized, nullptr, query, nullptr))) continue;
                matched = true;
                ImGui::PushID(&entry);
                const auto label = std::string(model.pages[entry.page].label) + "  /  " + localized;
                if (ImGui::Selectable(label.c_str(), false, 0, ImVec2(0.0f, 25.0f * scale))) {
                    model.selected = entry.page;
                    Search::Go(entry.label, entry.page);
                    query[0] = 0;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::PopID();
            }
            for (int i = 0; i < static_cast<int>(model.pages.size()); ++i) {
                const auto& page = model.pages[i];
                if (!page.visible) continue;
                if (!ImStristr(page.label, nullptr, query, nullptr) && !ImStristr(page.group, nullptr, query, nullptr)) continue;
                matched = true;
                const auto label = std::string(page.group) + "  /  " + page.label;
                if (ImGui::Selectable(label.c_str(), false, 0, ImVec2(0.0f, 25.0f * scale))) {
                    model.selected = i;
                    query[0] = 0;
                    ImGui::CloseCurrentPopup();
                }
            }
            if (!matched) {
                ImGui::TextDisabled("%s", zh ? "没有匹配项" : "No matching settings");
            }
            ImGui::PopStyleVar(2);
            ImGui::EndPopup();
        }

        // Far Right of Right Toolbar: Follow Hero pill + Save All button
        if (header) {
            ImGui::SetCursorScreenPos(headerPos);
            header(itemH, stackedHeader);
        }
        ImGui::SetCursorScreenPos(savePos);
        DrawSaveButton(model, model.saveLabel, saveWidth, itemH, scale, save);

        // Publish exact client-pixel drag zones for WM_NCHITTEST & remote cursor dragging
        auto toClient = [origin](ImVec2 mn, ImVec2 mx) noexcept {
            return RectF{ mn.x - origin.x, mn.y - origin.y, mx.x - origin.x, mx.y - origin.y };
        };
        g_dragZones.valid = true;
        g_dragZones.blockedByPopup = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
        g_dragZones.brandHero = RectF{ 0.0f, 0.0f, navWidth, brandHeroH };
        g_dragZones.rightToolbar = RectF{ navWidth, 0.0f, size.x, rightBarH };
        g_dragZones.exclusionCount = 0;
        g_dragZones.interactiveExclusions[g_dragZones.exclusionCount++] =
            toClient(finalTogglePos, ImVec2(finalTogglePos.x + toggleBtnW, finalTogglePos.y + itemH));
        g_dragZones.interactiveExclusions[g_dragZones.exclusionCount++] =
            toClient(finalSearchPos, finalSearchEnd);
        if (header) {
            g_dragZones.interactiveExclusions[g_dragZones.exclusionCount++] =
                toClient(headerPos, ImVec2(headerPos.x + headerWidth, headerPos.y + headerHeight));
        }
        g_dragZones.interactiveExclusions[g_dragZones.exclusionCount++] =
            toClient(savePos, ImVec2(savePos.x + saveWidth, savePos.y + itemH));

        // ====================================================================
        // 3. Main Content Canvas (x: navWidth -> size.x, y: rightBarH -> size.y)
        // ====================================================================
        const float bodyTopY = origin.y + rightBarH;
        const float bodyHeight = (std::max)(100.0f, origin.y + size.y - bodyTopY);
        ImGui::SetCursorScreenPos(ImVec2(rightX, bodyTopY));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * scale, 12.0f * scale));
        ImGui::BeginChild("PageBody", ImVec2(rightW, bodyHeight), ImGuiChildFlags_AlwaysUseWindowPadding);
        {
            Search::currentPage = model.selected;
            body(model.selected);

            auto* bodyDraw = ImGui::GetWindowDrawList();
            const ImVec2 bPos = ImGui::GetWindowPos();
            const ImVec2 bSize = ImGui::GetWindowSize();
            Apple::DrawScrollEdgeFades(
                bodyDraw, bPos, ImVec2(bPos.x + bSize.x, bPos.y + bSize.y),
                Theme::kColCanvasBg, ImGui::GetScrollY(), ImGui::GetScrollMaxY(), 20.0f * scale);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();

        // Refresh popup-blocking flag after page body so modals/popups opened inside pages block drag immediately.
        g_dragZones.blockedByPopup = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    }
    ImGui::End();
    ImGui::PopStyleVar();
    StatusToast(model, scale);
}

} // namespace UI::Workspace
