#pragma once
#include "AppleMotion.hpp"
#include "Theme.hpp"
#include <imgui.h>
#include <imgui_internal.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>

namespace UI {
inline constexpr float kColorSwatchWidth = 28.0f;

// Apple elevated glass color swatch & origin-anchored color card.
inline bool ColorPicker(const char* id, ImVec4& color, const std::function<void()>& details = {}) {
    ImGui::PushID(id);
    bool changed = false;
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float height = (std::max)(26.0f * scale, ImGui::GetFontSize() + 10.0f);
    const float swatchW = kColorSwatchWidth * scale;

    const ImVec2 swPos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##swatch", ImVec2(swatchW, height));
    const ImGuiID swId = ImGui::GetItemID();
    const bool swHovered = ImGui::IsItemHovered();
    const bool swActive = ImGui::IsItemActive();

    auto& springs = Apple::Springs();
    const float swScale = springs.StepReducedMotionAware(
        swId ^ 0xC01001u, swActive ? 0.94f : (swHovered ? 1.04f : 1.0f),
        Apple::kSpringPress, -1.0f, Apple::MotionChannel::Scale);

    ImVec2 rMin = swPos;
    ImVec2 rMax(swPos.x + swatchW, swPos.y + height);
    const ImVec2 swCenter((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f);
    Apple::ScaleRectFromAnchor(rMin, rMax, swCenter, swScale);

    auto* swDraw = ImGui::GetWindowDrawList();
    const float swRound = Theme::kRadiusControl * scale;
    const ImU32 opaqueCol = ImGui::ColorConvertFloat4ToU32(ImVec4(color.x, color.y, color.z, 1.0f));
    const ImU32 alphaCol = ImGui::ColorConvertFloat4ToU32(color);

    if (swHovered) {
        Apple::DrawSoftShadow(swDraw, rMin, rMax, swRound, 0.55f, 0.9f);
    }

    // Subtle checkerboard visible when alpha < 1
    if (color.w < 0.99f) {
        swDraw->PushClipRect(rMin, rMax, true);
        const float cell = 5.0f * scale;
        const int cols = static_cast<int>((rMax.x - rMin.x) / cell) + 1;
        const int rows = static_cast<int>((rMax.y - rMin.y) / cell) + 1;
        for (int r = 0; r < rows; ++r) {
            for (int c = 0; c < cols; ++c) {
                swDraw->AddRectFilled(
                    ImVec2(rMin.x + c * cell, rMin.y + r * cell),
                    ImVec2((std::min)(rMax.x, rMin.x + (c + 1) * cell), (std::min)(rMax.y, rMin.y + (r + 1) * cell)),
                    ((r + c) % 2) ? IM_COL32(150, 152, 160, 255) : IM_COL32(215, 217, 224, 255));
            }
        }
        swDraw->PopClipRect();
    }

    // Split preview: solid RGB on left half, live RGBA on right half
    const float midX = (rMin.x + rMax.x) * 0.5f;
    swDraw->AddRectFilled(rMin, ImVec2(midX, rMax.y), opaqueCol, swRound, ImDrawFlags_RoundCornersLeft);
    swDraw->AddRectFilled(ImVec2(midX, rMin.y), rMax, alphaCol, swRound, ImDrawFlags_RoundCornersRight);

    // Top specular catch + hairline ring
    swDraw->AddLine(ImVec2(rMin.x + swRound * 0.65f, rMin.y + 0.8f),
                    ImVec2(rMax.x - swRound * 0.65f, rMin.y + 0.8f),
                    IM_COL32(255, 255, 255, swHovered ? 110 : 72), 1.0f);
    const ImU32 ringCol = springs.StepColorU32(
        swId ^ 0xC01002u,
        swHovered ? Theme::kColHairlineStrong : Theme::kColHairline, 0.12f);
    swDraw->AddRect(rMin, rMax, ringCol, swRound, 0, Apple::Context().BorderThickness(1.0f));

    if (clicked)
        ImGui::OpenPopup("##colorCard");

#ifdef IMGUI_ENABLE_TEST_ENGINE
    ImGuiContext& g = *ImGui::GetCurrentContext();
    IMGUI_TEST_ENGINE_ITEM_INFO(swId, "Color swatch", g.LastItemData.StatusFlags);
#endif

    const bool popupOpen = ImGui::IsPopupOpen("##colorCard", ImGuiPopupFlags_None);
    const ImGuiID popScaleId = swId ^ 0xC01010u;
    const ImGuiID popAlphaId = swId ^ 0xC01011u;
    if (!popupOpen) {
        springs.Snap(popScaleId, 0.94f);
        springs.Snap(popAlphaId, 0.0f);
    }

    const float popW = 266.0f * scale;
    const auto* vp = ImGui::GetMainViewport();
    const float popMinX = vp->WorkPos.x + 10.0f;
    const float popMaxX = (std::max)(popMinX, vp->WorkPos.x + vp->WorkSize.x - popW - 10.0f);
    const float popX = std::clamp(swPos.x, popMinX, popMaxX);
    const float popY = swPos.y + height + 6.0f * scale;
    const bool flipUp = (popY + 310.0f * scale > vp->WorkPos.y + vp->WorkSize.y - 10.0f);
    const float popRound = Theme::kRadiusPopup * scale;
    ImGui::SetNextWindowPos(
        flipUp ? ImVec2(popX, swPos.y - 6.0f * scale) : ImVec2(popX, popY),
        ImGuiCond_Appearing,
        flipUp ? ImVec2(0.0f, 1.0f) : ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(popW, 0.0f), ImVec2(popW, 1000.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale, 14.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, popRound);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
    const bool colorPopupOpened = ImGui::BeginPopup("##colorCard");
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);

    if (colorPopupOpened) {
        const float matScale = springs.StepReducedMotionAware(
            popScaleId, 1.0f, Apple::kSpringSnappy, -1.0f, Apple::MotionChannel::Scale);
        const float popAlpha = springs.StepReducedMotionAware(
            popAlphaId, 1.0f, Apple::kSpringSnappy, -1.0f, Apple::MotionChannel::Opacity);

        const ImVec2 pPos = ImGui::GetWindowPos();
        const ImVec2 pSz = ImGui::GetWindowSize();
        ImVec2 gMin = pPos;
        ImVec2 gMax(pPos.x + pSz.x, pPos.y + pSz.y);
        const ImVec2 anchor(std::clamp(swCenter.x, pPos.x, pPos.x + pSz.x),
                            flipUp ? (pPos.y + pSz.y) : pPos.y);
        Apple::ScaleRectFromAnchor(gMin, gMax, anchor, matScale);

        auto* draw = ImGui::GetWindowDrawList();
        draw->PushClipRectFullScreen();
        Apple::DrawGlassSurface(
            draw, gMin, gMax, popRound,
            Apple::WithAlpha(Theme::kColPopoverBg, popAlpha),
            Apple::WithAlpha(Theme::kColSpecularTop, popAlpha),
            Apple::WithAlpha(Theme::kColHairlineStrong, popAlpha),
            2.6f * popAlpha);
        draw->PopClipRect();

        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, popAlpha);
        auto* state = ImGui::GetStateStorage();
        float hue = state->GetFloat(ImGui::GetID("hue"), 0.0f);
        float saturation = state->GetFloat(ImGui::GetID("sat"), 0.0f);
        float value = state->GetFloat(ImGui::GetID("val"), 0.0f);
        bool external = false;
        for (int i = 0; i < 4; ++i)
            external |= state->GetFloat(ImGui::GetID(i == 0 ? "lastR" : i == 1 ? "lastG" : i == 2 ? "lastB" : "lastA"), -1.0f) != (&color.x)[i];
        if (external) {
            float h = 0.0f, s = 0.0f, v = 0.0f;
            ImGui::ColorConvertRGBtoHSV(color.x, color.y, color.z, h, s, v);
            if (s > 0.0f && v > 0.0f) hue = h;
            if (v > 0.0f) saturation = s;
            value = v;
        }

        const float width = (std::max)(1.0f, ImGui::GetContentRegionAvail().x);
        const auto start = ImGui::GetCursorScreenPos();
        const ImVec2 fieldSize(width, (std::max)(1.0f, width * 0.78f));
        const ImVec2 fieldEnd(start.x + width, start.y + fieldSize.y);
        float r = 1.0f, g = 0.0f, b = 0.0f;
        ImGui::ColorConvertHSVtoRGB(hue, 1.0f, 1.0f, r, g, b);
        const auto hueColor = ImGui::ColorConvertFloat4ToU32(ImVec4(r, g, b, 1.0f));

        draw->AddRectFilledMultiColor(start, fieldEnd, IM_COL32_WHITE, hueColor, hueColor, IM_COL32_WHITE);
        draw->AddRectFilledMultiColor(start, fieldEnd, 0, 0, IM_COL32_BLACK, IM_COL32_BLACK);
        draw->AddRect(start, fieldEnd, Theme::kColHairline, 0.0f, 0, 1.0f);

        ImGui::InvisibleButton("##sv", fieldSize);
        const ImGuiID svId = ImGui::GetItemID();
        const bool svActive = ImGui::IsItemActive() && ImGui::IsMouseDown(0);
        const bool svHovered = ImGui::IsItemHovered();
        if (svActive) {
            const auto mouse = ImGui::GetIO().MousePos;
            saturation = std::clamp((mouse.x - start.x) / width, 0.0f, 1.0f);
            value = std::clamp(1.0f - (mouse.y - start.y) / fieldSize.y, 0.0f, 1.0f);
            changed = true;
        }
        if (ImGui::IsItemFocused()) {
            const float step = ImGui::GetIO().KeyShift ? 0.1f : 0.01f;
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow))  { saturation = (std::max)(0.0f, saturation - step); changed = true; }
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) { saturation = (std::min)(1.0f, saturation + step); changed = true; }
            if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))    { value = (std::min)(1.0f, value + step); changed = true; }
            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))  { value = (std::max)(0.0f, value - step); changed = true; }
        }

        // Crisp floating circular SV loupe thumb
        const float svR = springs.StepReducedMotionAware(
            svId ^ 0x5701u, svActive ? 7.6f * scale : (svHovered ? 6.6f * scale : 5.8f * scale),
            Apple::kSpringSnappy, -1.0f, Apple::MotionChannel::Scale);
        float liveR = 0.0f, liveG = 0.0f, liveB = 0.0f;
        ImGui::ColorConvertHSVtoRGB(hue, saturation, value, liveR, liveG, liveB);
        const ImVec2 knob(start.x + saturation * width, start.y + (1.0f - value) * fieldSize.y);
        draw->AddCircle(ImVec2(knob.x, knob.y + 1.0f), svR + 1.2f, IM_COL32(0, 0, 0, 125), 28, 2.5f);
        draw->AddCircleFilled(knob, svR - 1.2f, ImGui::ColorConvertFloat4ToU32(ImVec4(liveR, liveG, liveB, 1.0f)), 24);
        draw->AddCircle(knob, svR, IM_COL32_WHITE, 28, 2.0f);

        ImGui::Dummy(ImVec2(0.0f, 5.0f * scale));

        auto bar = [&](const char* name, float& channel, bool alphaBar) {
            const auto p = ImGui::GetCursorScreenPos();
            const float barH = 11.0f * scale;
            const float hitH = 18.0f * scale;
            const float trackY = p.y + (hitH - barH) * 0.5f;
            const ImVec2 tMin(p.x, trackY);
            const ImVec2 tMax(p.x + width, trackY + barH);

            if (alphaBar) {
                const ImVec4 rgb(r, g, b, 1.0f);
                const float cell = 5.5f * scale;
                const int cells = static_cast<int>(width / cell) + 1;
                for (int i = 0; i < cells; ++i)
                    for (int row = 0; row < 2; ++row)
                        draw->AddRectFilled(
                            ImVec2(tMin.x + i * cell, tMin.y + row * (barH * 0.5f)),
                            ImVec2((std::min)(tMax.x, tMin.x + (i + 1) * cell), tMin.y + (row + 1) * (barH * 0.5f)),
                            (i + row) % 2 ? IM_COL32(142, 144, 152, 255) : IM_COL32(204, 206, 212, 255));
                draw->AddRectFilledMultiColor(tMin, tMax, 0, ImGui::ColorConvertFloat4ToU32(rgb), ImGui::ColorConvertFloat4ToU32(rgb), 0);
            } else {
                for (int i = 0; i < 6; ++i) {
                    ImVec4 ca(0, 0, 0, 1), cb(0, 0, 0, 1);
                    ImGui::ColorConvertHSVtoRGB(i / 6.0f, 1.0f, 1.0f, ca.x, ca.y, ca.z);
                    ImGui::ColorConvertHSVtoRGB((i + 1) / 6.0f, 1.0f, 1.0f, cb.x, cb.y, cb.z);
                    const auto uA = ImGui::ColorConvertFloat4ToU32(ca);
                    const auto uB = ImGui::ColorConvertFloat4ToU32(cb);
                    draw->AddRectFilledMultiColor(
                        ImVec2(tMin.x + width * i / 6.0f, tMin.y),
                        ImVec2(tMin.x + width * (i + 1) / 6.0f, tMax.y),
                        uA, uB, uB, uA);
                }
            }
            draw->AddRect(tMin, tMax, Theme::kColHairline, 3.0f * scale, 0, 1.0f);

            ImGui::InvisibleButton(name, ImVec2(width, hitH));
            const ImGuiID barId = ImGui::GetItemID();
            const bool barActive = ImGui::IsItemActive() && ImGui::IsMouseDown(0);
            const bool barHovered = ImGui::IsItemHovered();
            if (barActive) {
                channel = std::clamp((ImGui::GetIO().MousePos.x - p.x) / width, 0.0f, 1.0f);
                changed = true;
            }
            if (ImGui::IsItemFocused()) {
                if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow))  { channel = (std::max)(0.0f, channel - 0.01f); changed = true; }
                if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) { channel = (std::min)(1.0f, channel + 0.01f); changed = true; }
            }

            const float thumbR = springs.StepReducedMotionAware(
                barId ^ 0xBA01u, barActive ? 7.2f * scale : (barHovered ? 6.5f * scale : 5.8f * scale),
                Apple::kSpringSnappy, -1.0f, Apple::MotionChannel::Scale);
            const float thumbLo = p.x + thumbR * 0.5f;
            const float thumbHi = (std::max)(thumbLo, p.x + width - thumbR * 0.5f);
            const float thumbX = std::clamp(p.x + channel * width, thumbLo, thumbHi);
            const ImVec2 thumbC(thumbX, p.y + hitH * 0.5f);
            draw->AddCircleFilled(ImVec2(thumbC.x, thumbC.y + 1.0f), thumbR + 0.6f, IM_COL32(0, 0, 0, 110), 24);
            draw->AddCircleFilled(thumbC, thumbR, IM_COL32_WHITE, 24);
            draw->AddCircle(thumbC, thumbR, IM_COL32(0, 0, 0, 48), 24, 1.0f);
        };

        bar("##hue", hue, false);
        ImGui::ColorConvertHSVtoRGB(hue, saturation, value, r, g, b);
        bar("##alpha", color.w, true);
        if (changed) { color.x = r; color.y = g; color.z = b; }

        ImGui::Dummy(ImVec2(0.0f, 4.0f * scale));
        int mode = state->GetInt(ImGui::GetID("format"), 0);
        const float fmtW = 60.0f * scale;
        const float opW = 48.0f * scale;
        const float fieldW = (std::max)(80.0f, width - fmtW - opW - ImGui::GetStyle().ItemSpacing.x * 2.0f);

        ImGui::SetNextItemWidth(fmtW);
        const char* formats[] = { "HEX", "RGB" };
        if (ImGui::Combo("##format", &mode, formats, 2))
            state->SetInt(ImGui::GetID("format"), mode);
        ImGui::SameLine();

        ImFont* monoFont = Theme::ResolveFont(Theme::gFontMono);
        if (monoFont) ImGui::PushFont(monoFont);
        if (mode == 0) {
            char hex[12];
            std::snprintf(hex, sizeof(hex), "#%02X%02X%02X%02X",
                          int(color.x * 255 + 0.5f), int(color.y * 255 + 0.5f),
                          int(color.z * 255 + 0.5f), int(color.w * 255 + 0.5f));
            ImGui::SetNextItemWidth(fieldW);
            if (ImGui::InputText("##hex", hex, sizeof(hex), ImGuiInputTextFlags_CharsUppercase)) {
                const char* digits = hex[0] == '#' ? hex + 1 : hex;
                const auto length = std::strlen(digits);
                unsigned parsed = 0;
                bool valid = length == 6 || length == 8;
                for (size_t i = 0; i < length; ++i)
                    valid &= (digits[i] >= '0' && digits[i] <= '9') || (digits[i] >= 'A' && digits[i] <= 'F');
                if (valid && std::sscanf(digits, "%x", &parsed) == 1) {
                    if (length == 6) parsed = (parsed << 8) | unsigned(color.w * 255 + 0.5f);
                    color = ImVec4(((parsed >> 24) & 255) / 255.0f, ((parsed >> 16) & 255) / 255.0f,
                                   ((parsed >> 8) & 255) / 255.0f, (parsed & 255) / 255.0f);
                    changed = true;
                }
            }
        } else {
            int rgb[3] = { int(color.x * 255 + 0.5f), int(color.y * 255 + 0.5f), int(color.z * 255 + 0.5f) };
            ImGui::SetNextItemWidth(fieldW);
            if (ImGui::InputInt3("##rgb", rgb)) {
                color.x = std::clamp(rgb[0], 0, 255) / 255.0f;
                color.y = std::clamp(rgb[1], 0, 255) / 255.0f;
                color.z = std::clamp(rgb[2], 0, 255) / 255.0f;
                changed = true;
            }
        }
        ImGui::SameLine();
        int percent = int(color.w * 100 + 0.5f);
        ImGui::SetNextItemWidth(opW);
        if (ImGui::DragInt("##opacity", &percent, 1, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) {
            color.w = std::clamp(percent, 0, 100) / 100.0f;
            changed = true;
        }
        if (monoFont) ImGui::PopFont();

        if (changed) {
            float h = 0.0f, s = 0.0f, v = 0.0f;
            ImGui::ColorConvertRGBtoHSV(color.x, color.y, color.z, h, s, v);
            if (s > 0.0f && v > 0.0f) hue = h;
            if (v > 0.0f) saturation = s;
            value = v;
        }
        state->SetFloat(ImGui::GetID("hue"), hue);
        state->SetFloat(ImGui::GetID("sat"), saturation);
        state->SetFloat(ImGui::GetID("val"), value);
        for (int i = 0; i < 4; ++i)
            state->SetFloat(ImGui::GetID(i == 0 ? "lastR" : i == 1 ? "lastG" : i == 2 ? "lastB" : "lastA"), (&color.x)[i]);
        if (details) {
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            details();
        }
        ImGui::PopStyleVar();
        ImGui::EndPopup();
    }
    ImGui::PopID();
    return changed;
}

} // namespace UI
