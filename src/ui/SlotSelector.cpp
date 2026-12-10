#include "SlotSelector.hpp"
#include "ui/AppleMotion.hpp"
#include "ui/EditorSupport.hpp"
#include "ui/Theme.hpp"
#include <imgui.h>
#include <imgui_internal.h>
#include <algorithm>
#include <cstdio>
#include <string>

namespace UI::Slots {

namespace {

float ScaledFontPx(ImFont* font, float fallbackBasePx) noexcept {
    const auto& style = ImGui::GetStyle();
    const float globalScale = (std::max)(0.5f, style.FontScaleMain * style.FontScaleDpi);
    const float base = (font && font->LegacySize > 0.0f) ? font->LegacySize : fallbackBasePx;
    return base * globalScale;
}

bool DrawTactileIconAction(const char* id, bool isAdd, bool enabled, float width, float height, float scale) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!enabled);
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(width, height));
    const ImGuiID itemId = ImGui::GetItemID();
    const bool hovered = enabled && ImGui::IsItemHovered();
    const bool active = enabled && ImGui::IsItemActive();
    ImGui::EndDisabled();

    auto& springs = Apple::Springs();
    const float pressScale = springs.StepReducedMotionAware(
        itemId ^ 0x51A001u, active ? 0.94f : (hovered ? 1.03f : 1.0f),
        Apple::kSpringPress, -1.0f, Apple::MotionChannel::Scale);

    const ImU32 targetBg = !enabled
        ? Apple::WithAlpha(Theme::kColControl, 0.45f)
        : (active
               ? (isAdd ? Theme::kColAccent : Theme::kColDanger)
               : (hovered
                      ? (isAdd ? Theme::kColControlHover : Theme::kColDangerSoft)
                      : Theme::kColControl));
    const ImU32 targetBorder = !enabled
        ? Apple::WithAlpha(Theme::kColHairline, 0.55f)
        : (hovered
               ? (isAdd ? Theme::kColHairlineStrong : Apple::WithAlpha(Theme::kColDanger, 0.65f))
               : Theme::kColHairline);
    const ImU32 targetGlyph = !enabled
        ? Apple::WithAlpha(Theme::kColTextDim, 0.5f)
        : (active
               ? Theme::kColTextOnAccent
               : (hovered
                      ? (isAdd ? Theme::kColTextVibrant : Theme::kColDanger)
                      : Theme::kColTextMuted));

    const ImU32 bgCol = springs.StepColorU32(itemId ^ 0x51A002u, targetBg, 0.13f);
    const ImU32 borderCol = springs.StepColorU32(itemId ^ 0x51A003u, targetBorder, 0.13f);
    const ImU32 glyphCol = springs.StepColorU32(itemId ^ 0x51A004u, targetGlyph, 0.13f);

    ImVec2 rMin = pos;
    ImVec2 rMax(pos.x + width, pos.y + height);
    const ImVec2 center((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f);
    Apple::ScaleRectFromAnchor(rMin, rMax, center, pressScale);

    auto* draw = ImGui::GetWindowDrawList();
    Apple::DrawGlassSurface(
        draw, rMin, rMax, Theme::kRadiusControl * scale, bgCol,
        enabled ? Theme::kColSpecularSubtle : 0,
        borderCol, hovered ? 0.35f : 0.0f);

    const float arm = 4.6f * scale * pressScale;
    const float thick = 1.6f * scale;
    draw->AddLine(ImVec2(center.x - arm, center.y), ImVec2(center.x + arm, center.y), glyphCol, thick);
    if (isAdd) {
        draw->AddLine(ImVec2(center.x, center.y - arm), ImVec2(center.x, center.y + arm), glyphCol, thick);
    }

    return clicked;
}

} // namespace

Command Render(std::span<const Item> items, int selected, int limit, bool chinese) {
    Command command;
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    auto& springs = Apple::Springs();

    ImFont* capFont = Theme::ResolveFont(Theme::gFontCaption);
    ImFont* segFont = Theme::ResolveFont(Theme::gFontBodyBold);
    ImFont* segFontReg = Theme::ResolveFont(Theme::gFontBody);
    const float segFontPx = ScaledFontPx(segFont, 14.5f);
    const float height = ControlHeight();

    // Label aligned cleanly with segmented control
    const char* titleText = chinese ? "方案" : "Scheme";
    ImGui::AlignTextToFramePadding();
    if (capFont) ImGui::PushFont(capFont);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(Theme::kColTextDim), "%s", titleText);
    if (capFont) ImGui::PopFont();
    ImGui::SameLine(0.0f, 10.0f * scale);

    const float available = ImGui::GetContentRegionAvail().x;
    const float actionW = (std::max)(30.0f * scale, height);
    const float actionsBlockW = actionW * 2.0f + 6.0f * scale + 10.0f * scale;
    const float pad = 2.0f * scale;
    const float segGap = 2.0f * scale;
    const float segH = (std::max)(20.0f * scale, height - pad * 2.0f);
    const float buttonWidth = (std::max)(40.0f * scale, ImGui::CalcTextSize("12 *").x + 14.0f * scale);
    const int itemCount = static_cast<int>(items.size());
    const float trackAvail = (std::max)(buttonWidth + pad * 2.0f, available - actionsBlockW);
    const int perRow = (std::max)(1, static_cast<int>((trackAvail - pad * 2.0f + segGap) / (buttonWidth + segGap)));
    const int rows = itemCount > 0 ? ((itemCount + perRow - 1) / perRow) : 1;
    const int colsUsed = itemCount > 0 ? (std::min)(itemCount, perRow) : 1;

    const float trackW = pad * 2.0f + colsUsed * buttonWidth + (std::max)(0, colsUsed - 1) * segGap;
    const float trackH = pad * 2.0f + rows * segH + (std::max)(0, rows - 1) * segGap;
    const ImVec2 trackOrigin = ImGui::GetCursorScreenPos();
    const ImVec2 trackEnd(trackOrigin.x + trackW, trackOrigin.y + trackH);
    const float trackRounding = Theme::kRadiusNavPill * scale;
    const float segRounding = Theme::kRadiusControl * scale;

    auto* draw = ImGui::GetWindowDrawList();
    ImDrawListSplitter splitter;
    splitter.Split(draw, 2);

    // Draw recessed Apple Segmented Control container on channel 0
    splitter.SetCurrentChannel(draw, 0);
    const bool isLight = Apple::Context().isLightTheme;
    const ImU32 trackBg = isLight
        ? Apple::LerpColorU32(Theme::kColControl, Theme::kColChromeBg, 0.45f)
        : Apple::LerpColorU32(Theme::kColCanvasBg, Theme::kColControl, 0.55f);
    draw->AddRectFilled(trackOrigin, trackEnd, trackBg, trackRounding);
    draw->AddRect(trackOrigin, trackEnd, Theme::kColHairline, trackRounding, 0, Apple::Context().BorderThickness(1.0f));

    // Interactive segment buttons + labels on channel 1
    splitter.SetCurrentChannel(draw, 1);
    ImVec2 activeLocalTarget(pad, pad);
    bool hasActive = false;

    for (int i = 0; i < itemCount; ++i) {
        const int row = i / perRow;
        const int col = i % perRow;
        const ImVec2 localPos(pad + col * (buttonWidth + segGap), pad + row * (segH + segGap));
        const ImVec2 btnPos(trackOrigin.x + localPos.x, trackOrigin.y + localPos.y);
        const ImVec2 btnEnd(btnPos.x + buttonWidth, btnPos.y + segH);
        const auto& item = items[i];
        const bool isSelected = (i == selected);
        if (isSelected) {
            activeLocalTarget = localPos;
            hasActive = true;
        }

        ImGui::PushID(std::to_string(item.id).c_str());
        ImGui::SetCursorScreenPos(btnPos);
        const std::string label = std::to_string(i + 1) + (item.enabled ? " *" : "");
        if (ImGui::InvisibleButton(label.c_str(), ImVec2(buttonWidth, segH))) {
            command = { Action::Select, i };
        }
        const ImGuiID segId = ImGui::GetItemID();
        const bool hovered = ImGui::IsItemHovered();
        const bool active = ImGui::IsItemActive();

        ImGui::SetItemTooltip("%s · %s", item.name.c_str(),
            chinese ? (item.enabled ? "已启用" : "已停用") : (item.enabled ? "Enabled" : "Disabled"));

        const float pressScale = springs.StepReducedMotionAware(
            segId ^ 0x5E6001u, active ? 0.96f : 1.0f,
            Apple::kSpringPress, -1.0f, Apple::MotionChannel::Scale);

        // Subtle hover highlight for unselected segments on channel 0
        const ImU32 hoverBg = springs.StepColorU32(
            segId ^ 0x5E6002u,
            (!isSelected && hovered) ? Apple::WithAlpha(Theme::kColControlHover, 0.72f) : 0,
            0.12f);
        if (!isSelected && (hoverBg & IM_COL32_A_MASK) > 2) {
            splitter.SetCurrentChannel(draw, 0);
            ImVec2 hMin = btnPos;
            ImVec2 hMax = btnEnd;
            Apple::ScaleRectFromAnchor(hMin, hMax, ImVec2((hMin.x + hMax.x) * 0.5f, (hMin.y + hMax.y) * 0.5f), pressScale);
            draw->AddRectFilled(hMin, hMax, hoverBg, segRounding);
            splitter.SetCurrentChannel(draw, 1);
        }

        const ImU32 textCol = springs.StepColorU32(
            segId ^ 0x5E6003u,
            isSelected ? Theme::kColTextOnAccent : (hovered ? Theme::kColTextVibrant : Theme::kColTextMuted),
            0.13f);

        ImFont* font = isSelected ? segFont : segFontReg;
        const std::string numStr = std::to_string(i + 1);
        const ImVec2 numSize = (font ? font : ImGui::GetFont())->CalcTextSizeA(segFontPx, FLT_MAX, 0.0f, numStr.c_str());
        const float dotReserve = item.enabled ? 8.5f * scale : 0.0f;
        const float contentW = numSize.x + dotReserve;
        const float cx = btnPos.x + (buttonWidth - contentW) * 0.5f;
        const float cy = btnPos.y + (segH - numSize.y) * 0.5f;

        draw->AddText(font ? font : ImGui::GetFont(), segFontPx, ImVec2(cx, cy), textCol, numStr.c_str());
        if (item.enabled) {
            const ImU32 dotCol = isSelected ? Theme::kColTextOnAccent : Theme::kColAccent;
            draw->AddCircleFilled(ImVec2(cx + numSize.x + 5.0f * scale, btnPos.y + segH * 0.5f),
                                  2.5f * scale, dotCol, 14);
        }

        ImGui::PopID();
    }

    // Spring-sliding elevated glass selection pill on channel 0 (2D independent X/Y springs)
    if (hasActive) {
        const ImGuiID pillPosId = ImGui::GetID("##AppleSlotPill2D");
        const ImVec2 animLocal = springs.Step2DReducedMotionAware(pillPosId, activeLocalTarget, Apple::kSpringSnappy);
        const ImVec2 pMin(trackOrigin.x + animLocal.x, trackOrigin.y + animLocal.y);
        const ImVec2 pMax(pMin.x + buttonWidth, pMin.y + segH);
        splitter.SetCurrentChannel(draw, 0);
        Apple::DrawGlassSurface(
            draw, pMin, pMax, segRounding,
            Theme::kColAccent,
            IM_COL32(255, 255, 255, 72),
            IM_COL32(255, 255, 255, 44),
            0.45f);
    }

    splitter.Merge(draw);

    // Advance ImGui cursor cleanly past the segmented track
    ImGui::SetCursorScreenPos(trackOrigin);
    ImGui::Dummy(ImVec2(trackW, trackH));

    // Place + / - buttons alongside when space permits, otherwise wrap cleanly
    const bool placeInline = !items.empty() && (available - trackW >= actionW * 2.0f + 16.0f * scale);
    if (placeInline) {
        ImGui::SetCursorScreenPos(ImVec2(trackEnd.x + 8.0f * scale, trackOrigin.y + (trackH - height) * 0.5f));
    }

    const bool atLimit = itemCount >= limit;
    if (DrawTactileIconAction("+##AddScheme", true, !atLimit, actionW, height, scale)) {
        command = { Action::Add, selected };
    }
    if (atLimit) {
        char hint[96]{};
        std::snprintf(hint, sizeof(hint), chinese ? "已达到 %d 个方案上限" : "Maximum of %d schemes", limit);
        SettingTooltip(hint);
    } else {
        SettingTooltip(chinese ? "新增方案：复制参数，清空绑定并停用" : "Add scheme: copy settings, clear bindings and disable");
    }

    ImGui::SameLine(0.0f, 6.0f * scale);
    const bool canDelete = items.size() > 1;
    if (DrawTactileIconAction("-##DeleteScheme", false, canDelete, actionW, height, scale)) {
        command = { Action::Remove, selected };
    }
    SettingTooltip(items.size() <= 1
        ? (chinese ? "至少保留一个方案" : "Keep at least one scheme")
        : (chinese ? "删除当前方案" : "Delete selected scheme"));

    if (placeInline) {
        // Restore cursor below the tallest element of the row
        ImGui::SetCursorScreenPos(ImVec2(trackOrigin.x, (std::max)(trackEnd.y, trackOrigin.y + height)));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
    }
    ImGui::Spacing();
    return command;
}

} // namespace UI::Slots
