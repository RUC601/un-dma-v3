#include "ui/Search.hpp"
#include "Game/OutlineBrightness.hpp"
#include <Windows.h>
#include <shellapi.h>

#include "Features/UI.hpp"
#include "ui/AppleMotion.hpp"
#include "ui/WorkspaceShell.hpp"
#include "ui/SlotSelector.hpp"
#include "ui/Text.hpp"
#include "ui/Theme.hpp"
#include "ui/ColorPicker.hpp"
#include "config/UiPreferences.hpp"
#include "config/ContourSettings.hpp"
#include "vision/ContourService.hpp"
using UI::Text::UiText;
using UI::Text::kUiLanguageOptions;
#include "output/DeviceCapabilities.hpp"
#include "game/profiles/ProfileState.hpp"
#include "Features/UiLabels.hpp"
#include "Features/UiValueFormat.hpp"
using namespace UI::ValueFormat;
#include "output/MockDiagnostics.hpp"
#include "output/OutputRuntime.hpp"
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
#include "Renderer/Crosshair.hpp"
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

#include "ui/EditorSupport.hpp"
using namespace UI::Theme;

namespace {
using V2::VisualSettings::Element;
using V2::VisualSettings::Settings;
using V2::VisualSettings::Style;
using V2::VisualSettings::CrosshairSettings;
using V2::VisualSettings::CrosshairPrimitiveKind;
bool StyleDetails(Style& style,Element element) {
    const bool size=element==Element::Name||element==Element::BattleTag||element==Element::Health||element==Element::Resources||element==Element::Distance||element==Element::Avatar||element==Element::Skills||element==Element::Ultimate||element==Element::Prediction||element==Element::Offscreen||element==Element::Crosshair||element==Element::CenterArrow;
    const bool line=element==Element::Box||element==Element::Health||element==Element::Resources||element==Element::Skeleton||element==Element::Prediction||element==Element::Hitbox||element==Element::Snapline||element==Element::EyeRay||element==Element::Crosshair;
    bool changed=false;
    ImGui::Dummy(ImVec2(260.0f, 0.0f));
    if(size){SettingRow(L("Size"), 92.0f);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##size",&style.size,6,80,Number(1,""));}
    if(element==Element::CenterArrow||element==Element::Offscreen){SettingRow(L("Ring Radius"), 92.0f);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##ringRadius",&style.radius,40,600,Number(0," px"));}
    if(line){SettingRow(L("Thickness"), 92.0f);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##thickness",&style.thickness,.5f,8,Number(1," px"));}
    SettingRow("X", 92.0f);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##offsetX",&style.offsetX,-300,300,Number(0," px"));
    SettingRow("Y", 92.0f);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##offsetY",&style.offsetY,-300,300,Number(0," px"));
    return changed;
}
constexpr float kEspDetailsWidth = 26.0f;

// Refined color swatch pill — UI::ColorPicker owns its spring scale, hover soft shadow, and hairline ring.
bool AppleColorSwatch(const char* id, ImVec4& color, const std::function<void()>& details = {}) {
    return UI::ColorPicker(id, color, details);
}

bool DrawDetailsDotsButton(const char* id, const char* tooltip) {
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float w = kEspDetailsWidth;
    const float h = ControlHeight();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    const ImGuiID btnId = ImGui::GetItemID();
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();
    const ImVec2 rMin = ImGui::GetItemRectMin();
    const ImVec2 rMax = ImGui::GetItemRectMax();

    auto& springs = UI::Apple::Springs();
    const float hovT = springs.StepReducedMotionAware(
        btnId ^ 0xB101u, hovered ? 1.0f : 0.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Color);
    const float pressScale = springs.StepReducedMotionAware(
        btnId ^ 0xB102u, held ? 0.95f : 1.0f, UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);

    ImVec2 bMin = rMin;
    ImVec2 bMax = rMax;
    const ImVec2 center((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f);
    UI::Apple::ScaleRectFromAnchor(bMin, bMax, center, pressScale);

    auto* dl = ImGui::GetWindowDrawList();
    UI::Apple::DrawGlassSurface(
        dl, bMin, bMax, kRadiusControl * scale,
        held ? kColControlHot : UI::Apple::LerpColorU32(kColControl, kColControlHover, hovT),
        kColSpecularSubtle,
        UI::Apple::LerpColorU32(kColHairline, kColHairlineStrong, hovT),
        0.25f * hovT);

    // Three crisp antialiased horizontal dots
    const float dotR = 1.4f * scale;
    const float spacing = 4.5f * scale;
    const ImU32 dotCol = UI::Apple::LerpColorU32(kColTextMuted, kColText, hovT);
    for (int i = -1; i <= 1; ++i) {
        dl->AddCircleFilled(ImVec2(center.x + static_cast<float>(i) * spacing, center.y), dotR, dotCol, 12);
    }

    if (tooltip && *tooltip)
        ImGui::SetItemTooltip("%s", tooltip);
    return clicked;
}

bool BeginAppleDetailsPopup(const char* popupId, const char* title) {
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const ImGuiID popKey = ImGui::GetID(popupId);
    const bool isOpen = ImGui::IsPopupOpen(popupId);
    if (!isOpen) {
        UI::Apple::Springs().Snap(popKey ^ 0xC101u, 0.0f);
        UI::Apple::Springs().Snap(popKey ^ 0xC102u, UI::Apple::Context().reducedMotion ? 1.0f : 0.96f);
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale, 12.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const bool opened = ImGui::BeginPopup(popupId, ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar(2);
    if (!opened)
        return false;

    const float popAlpha = UI::Apple::Springs().StepFromReducedMotionAware(
        popKey ^ 0xC101u, 0.0f, 1.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Opacity);
    const float popScale = UI::Apple::Springs().StepFromReducedMotionAware(
        popKey ^ 0xC102u, 0.96f, 1.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Scale);

    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, (std::max)(0.05f, popAlpha));

    const ImVec2 winPos = ImGui::GetWindowPos();
    const ImVec2 winSize = ImGui::GetWindowSize();
    ImVec2 cardMin = winPos;
    ImVec2 cardMax(winPos.x + winSize.x, winPos.y + winSize.y);
    const ImVec2 anchor(cardMin.x + winSize.x * 0.5f, cardMin.y + 12.0f * scale);
    UI::Apple::ScaleRectFromAnchor(cardMin, cardMax, anchor, popScale);

    auto* dl = ImGui::GetWindowDrawList();
    const float r = kRadiusPopup * scale;
    dl->PushClipRectFullScreen();
    UI::Apple::DrawSoftShadow(dl, cardMin, cardMax, r, 2.0f, popAlpha);
    UI::Apple::DrawGlassSurface(dl, cardMin, cardMax, r,
                                UI::Apple::WithAlpha(kColPopoverBg, popAlpha),
                                UI::Apple::WithAlpha(kColSpecularTop, popAlpha),
                                UI::Apple::WithAlpha(kColHairlineStrong, popAlpha), 0.0f);
    dl->PopClipRect();

    if (title && *title) {
        ImFont* hdrFont = ResolveFont(gFontBodyBold);
        const float hdrFs = ImGui::GetFontSize();
        const ImVec2 tPos = ImGui::GetCursorScreenPos();
        const ImVec2 tSz = hdrFont->CalcTextSizeA(hdrFs, FLT_MAX, 0.0f, title);
        dl->AddText(hdrFont, hdrFs, tPos, UI::Apple::WithAlpha(kColTextVibrant, popAlpha), title);
        const float lineW = (std::max)(tSz.x, ImGui::GetContentRegionAvail().x);
        dl->AddLine(
            ImVec2(tPos.x, tPos.y + tSz.y + 5.0f * scale),
            ImVec2(tPos.x + lineW, tPos.y + tSz.y + 5.0f * scale),
            UI::Apple::WithAlpha(kColRowDivider, popAlpha), 1.0f);
        ImGui::Dummy(ImVec2(tSz.x, tSz.y + 9.0f * scale));
    }
    return true;
}

void DrawChildCardBackdrop(ImDrawList* dl, ImVec2 wp, ImVec2 ws, float radius) {
    if (!dl || ws.x <= 4.0f || ws.y <= 4.0f)
        return;
    ImGuiWindow* curWin = ImGui::GetCurrentWindow();
    ImGuiWindow* parentWin = curWin ? curWin->ParentWindow : nullptr;
    if (parentWin) {
        constexpr float kShadowPad = 12.0f;
        if (wp.y + ws.y + kShadowPad < parentWin->ClipRect.Min.y ||
            wp.y - kShadowPad > parentWin->ClipRect.Max.y ||
            wp.x + ws.x + kShadowPad < parentWin->ClipRect.Min.x ||
            wp.x - kShadowPad > parentWin->ClipRect.Max.x) {
            return;
        }
        dl->PushClipRect(parentWin->ClipRect.Min, parentWin->ClipRect.Max, false);
    }
    UI::Apple::DrawGlassSurface(
        dl, wp, ImVec2(wp.x + ws.x, wp.y + ws.y),
        radius, kColCardBg, kColSpecularTop, kColHairline, 0.45f);
    if (parentWin)
        dl->PopClipRect();
}

void EndAppleDetailsPopup() {
    ImGui::PopStyleVar();
    ImGui::EndPopup();
}

void EspSettingRow(const char* label) {
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float controls = ToggleWidth() + 4.0f * (UI::kColorSwatchWidth * scale) + kEspDetailsWidth
        + ImGui::GetStyle().ItemSpacing.x * 5.0f;
    const float width = ImGui::GetContentRegionAvail().x;
    const float labelWidth = (std::min)(kDefaultLabelWidth, (std::max)(64.0f, std::floor((width - controls) / scale)));
    SettingRow(label, labelWidth, controls);
}

bool ElementRow(Settings& settings,Element element,bool& enabled) {
    const int index=int(element);ImGui::PushID(index);
    EspSettingRow(V2::VisualSettings::kElementNames[index]);
    bool changed=UICheckbox("##enabled",&enabled);
    auto& style=settings.elements[index];
    const bool zh = OW::Config::uiLanguage == 1;
    ImGui::SameLine();changed|=AppleColorSwatch("visible",style.visible);
    ImGui::SetItemTooltip("%s",zh?"可见敌人":"Visible Enemy");
    ImGui::SameLine();changed|=AppleColorSwatch("hidden",style.hidden);
    ImGui::SetItemTooltip("%s",zh?"不可见敌人":"Invisible Enemy");
    ImGui::SameLine();changed|=AppleColorSwatch("target",style.target);
    ImGui::SetItemTooltip("%s",L("Target"));
    ImGui::SameLine();changed|=AppleColorSwatch("ally",style.ally);
    ImGui::SetItemTooltip("%s",L("Ally"));
    const std::string detailsLabel=std::string("##dots_")+V2::VisualSettings::kElementNames[index];
    ImGui::SameLine();
    if(DrawDetailsDotsButton(detailsLabel.c_str(), zh ? "更多设置" : "More settings"))
        ImGui::OpenPopup("##details");
    const char* typeLabel=element==Element::Box?"Box Type":element==Element::Name?"Name Type":nullptr;
    if(typeLabel&&UI::Search::Pending()&&UI::Search::requested==typeLabel)ImGui::OpenPopup("##details");
    if(BeginAppleDetailsPopup("##details", L(V2::VisualSettings::kElementNames[index]))){
        if(typeLabel){
            UI::Search::Anchor(typeLabel);
            const char* boxes[]={"Corner","Rectangle","Filled"};
            const char* names[]={"Hero Name","BattleTag","Hero / BattleTag"};
            SettingRow(L(typeLabel), 92.0f);
            ImGui::SetNextItemWidth(-FLT_MIN);
            changed|=UISelect(element==Element::Box?"##boxType":"##nameType",
                element==Element::Box?&settings.boxType:&settings.nameType,element==Element::Box?boxes:names,3);
        }
        if(element==Element::Health){
            const char* styles[]={zh?"1 · ED 侧边细条":"1 · ED side line",zh?"2 · 框上方横条":"2 · Above box",zh?"3 · 游戏分类血条":"3 · Game resource pools"};
            int healthStyle=settings.healthBarStyle-1;
            SettingRow(zh?"血条样式":"Health Bar Style", 92.0f);
            ImGui::SetNextItemWidth(-FLT_MIN);
            if(UISelect("##healthBarStyle",&healthStyle,styles,3)){settings.healthBarStyle=healthStyle+1;changed=true;}
        }
        if(element==Element::Offscreen){
            auto& ind=settings.indicator;
            const char* orbits[]={zh?"中心圆环":"Center ring",zh?"矩形贴边":"Screen edge"};
            SettingRow(zh?"轨道样式":"Orbit", 92.0f);
            ImGui::SetNextItemWidth(-FLT_MIN);
            changed|=UISelect("##indOrbit",&ind.orbit,orbits,int(V2::VisualSettings::IndicatorOrbit::Count),false);
            const char* scopes[]={zh?"仅屏外":"Offscreen only",zh?"仅身后":"Behind only",zh?"全部目标":"All targets"};
            SettingRow(zh?"指示范围":"Scope", 92.0f);
            ImGui::SetNextItemWidth(-FLT_MIN);
            changed|=UISelect("##indScope",&ind.scope,scopes,int(V2::VisualSettings::IndicatorScope::Count),false);
            SettingRow(zh?"按距离缩放":"Scale by dist", 92.0f);
            changed|=UICheckbox("##indScaleDist",&ind.scaleByDistance);
            if(ind.orbit==int(V2::VisualSettings::IndicatorOrbit::Ring)){
                SettingRow(zh?"防画布裁切":"Clamp to screen", 92.0f);
                changed|=UICheckbox("##indClamp",&ind.clampToCanvas);
            }
            SettingRow(zh?"显示距离":"Show distance", 92.0f);
            changed|=UICheckbox("##indDist",&ind.showDistance);
            SettingRow(zh?"显示头像":"Show avatar", 92.0f);
            changed|=UICheckbox("##indAvatar",&ind.showAvatar);
            if(ind.showAvatar){
                SettingRow(zh?"头像尺寸":"Avatar size", 92.0f);
                ImGui::SetNextItemWidth(-FLT_MIN);
                changed|=UISlider("##indAvatarSize",&ind.avatarSize,12,42,Number(0," px"));
            }
        }
        changed|=StyleDetails(style,element);
        EndAppleDetailsPopup();
    }
    ImGui::PopID();return changed;
}
bool CustomStyleRow(const char* label,const char* id,Style& style,bool& enabled, bool stateColors=true,
                    bool showThickness=true) {
    const bool zh = OW::Config::uiLanguage == 1;
    ImGui::PushID(id);
    EspSettingRow(label);
    bool changed=UICheckbox("##enabled",&enabled);
    if (stateColors) {
        ImGui::SameLine();changed|=AppleColorSwatch("visible",style.visible);
        ImGui::SetItemTooltip("%s",zh?"可见敌人":"Visible Enemy");
        ImGui::SameLine();changed|=AppleColorSwatch("hidden",style.hidden);
        ImGui::SetItemTooltip("%s",zh?"不可见敌人":"Invisible Enemy");
        ImGui::SameLine();changed|=AppleColorSwatch("target",style.target);
        ImGui::SetItemTooltip("%s",L("Target"));
        ImGui::SameLine();changed|=AppleColorSwatch("ally",style.ally);
        ImGui::SetItemTooltip("%s",L("Ally"));
    }
    ImGui::SameLine();
    if(DrawDetailsDotsButton("##detailsBtn", zh ? "更多设置" : "More settings"))
        ImGui::OpenPopup("##details");
    if(BeginAppleDetailsPopup("##details", L(label))) {
        changed|=StyleDetails(style,showThickness ? Element::Hitbox : Element::Count);
        EndAppleDetailsPopup();
    }
    ImGui::PopID();return changed;
}
void HitboxControls(Settings& settings, bool& changed) {
    const bool zh = OW::Config::uiLanguage == 1;
    auto& wireStyle = settings.elements[int(Element::Hitbox)];
    changed |= CustomStyleRow("Hitbox wireframe", "hitboxWire", wireStyle, OW::Config::draw_hitbox,
                              !settings.hitboxFillByClass, true);
    changed |= CustomStyleRow(zh ? "碰撞体轮廓" : "Hitbox contour", "hitboxContour",
                              settings.hitboxContourStyle, settings.hitboxContour);
    changed |= CustomStyleRow(zh ? "碰撞体填色" : "Hitbox fill", "hitboxFill",
                              settings.hitboxFillStyle, settings.hitboxFill, !settings.hitboxFillByClass, false);
    EspSettingRow(zh ? "按分类着色" : "Color by class");
    changed |= UICheckbox("##fillByClass", &settings.hitboxFillByClass);
    if (settings.hitboxFillByClass) {
        const auto classRow = [&](const char* id, const char* name,
                                  ImVec4& wireVis, ImVec4& wireHid, ImVec4& wireAlly,
                                  ImVec4& fillVis, ImVec4& fillHid, ImVec4& fillAlly) {
            ImGui::PushID(id);
            EspSettingRow(name);
            changed |= AppleColorSwatch("wv", wireVis);
            ImGui::SetItemTooltip("%s", zh ? "线框 · 可见敌人" : "Wireframe · Visible Enemy");
            ImGui::SameLine();
            changed |= AppleColorSwatch("wh", wireHid);
            ImGui::SetItemTooltip("%s", zh ? "线框 · 不可见敌人" : "Wireframe · Invisible Enemy");
            ImGui::SameLine();
            changed |= AppleColorSwatch("wa", wireAlly);
            ImGui::SetItemTooltip("%s", zh ? "线框 · 队友" : "Wireframe · Ally");
            ImGui::SameLine(0.0f, 14.0f);
            changed |= AppleColorSwatch("fv", fillVis);
            ImGui::SetItemTooltip("%s", zh ? "填充 · 可见敌人" : "Fill · Visible Enemy");
            ImGui::SameLine();
            changed |= AppleColorSwatch("fh", fillHid);
            ImGui::SetItemTooltip("%s", zh ? "填充 · 不可见敌人" : "Fill · Invisible Enemy");
            ImGui::SameLine();
            changed |= AppleColorSwatch("fa", fillAlly);
            ImGui::SetItemTooltip("%s", zh ? "填充 · 队友" : "Fill · Ally");
            ImGui::PopID();
        };
        auto& w = settings.hitboxWireColors;
        auto& f = settings.hitboxFillColors;
        classRow("critical", zh ? "要害" : "Critical",
                 w.critical, w.criticalHidden, w.criticalAlly,
                 f.critical, f.criticalHidden, f.criticalAlly);
        classRow("ordinary", zh ? "普通" : "Ordinary",
                 w.ordinary, w.ordinaryHidden, w.ordinaryAlly,
                 f.ordinary, f.ordinaryHidden, f.ordinaryAlly);
        classRow("unknown", zh ? "未知" : "Unknown",
                 w.unknown, w.unknownHidden, w.unknownAlly,
                 f.unknown, f.unknownHidden, f.unknownAlly);
    }
}
bool CrosshairRow(Settings& settings,bool& enabled) {
    auto& crosshair=settings.crosshair;
    const bool zh=OW::Config::uiLanguage==1;
    const char* stylesZh[]={"圆圈","十字","圆圈 + 十字","实心点","方框","四点","T 形","十字 + 点","圆圈 + 点","括号","菱形","X 形"};
    const char* stylesEn[]={"Circle","Cross","Circle + Cross","Dot","Square","Four Dots","T","Cross + Dot","Circle + Dot","Brackets","Diamond","X-Shape"};
    const char* const* styles=zh?stylesZh:stylesEn;
    bool changed=false;
    ImGui::PushID("crosshair");
    EspSettingRow("Crosshair");
    changed|=UICheckbox("##enabled",&enabled);
    ImGui::SameLine();
    if(DrawDetailsDotsButton("##detailsBtn", zh ? "调整样式、颜色、间隙、粗细、旋转和轮廓" : "Adjust style, color, gap, thickness, rotation and outline"))
        ImGui::OpenPopup("##details");
    if(BeginAppleDetailsPopup("##details", zh ? "准星样式" : "Crosshair style")) {
        const float popupScale = (std::max)(0.85f, ImGui::GetFontSize() / 15.0f);
        ImGui::Dummy(ImVec2(310.0f * popupScale, 0.0f));
        constexpr float kCrossLabel = 108.0f;
        SettingRow(zh?"样式":"Style", kCrossLabel);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISelect("##popupStyle",&crosshair.style,styles,int(V2::VisualSettings::CrosshairStyle::Count),false);
        SettingRow(zh?"颜色":"Color", kCrossLabel);changed|=AppleColorSwatch("##popupColor",crosshair.color);
        SettingRow(zh?"轮廓颜色":"Outline color", kCrossLabel);changed|=AppleColorSwatch("##outlineColor",crosshair.outlineColor);
        SettingRow(zh?"显示轮廓":"Show outline", kCrossLabel);changed|=UICheckbox("##outline",&crosshair.outline);
        SettingRow(zh?"整体尺寸":"Size", kCrossLabel);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##size",&crosshair.size,2,80,Number(0," px"));
        SettingRow(zh?"线条粗细":"Thickness", kCrossLabel);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##thickness",&crosshair.thickness,.5f,8,Number(1," px"));
        SettingRow(zh?"中心间隙":"Center gap", kCrossLabel);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##gap",&crosshair.gap,0,40,Number(0," px"));
        SettingRow(zh?"点大小":"Dot size", kCrossLabel);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##dotSize",&crosshair.dotSize,1,24,Number(1," px"));
        SettingRow(zh?"旋转角度":"Rotation", kCrossLabel);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##rotation",&crosshair.rotation,0,360,Number(0," deg"));
        SettingRow(zh?"轮廓粗细":"Outline thickness", kCrossLabel);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##outlineThickness",&crosshair.outlineThickness,0,6,Number(1," px"));
        SettingRow("X", kCrossLabel);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##offsetX",&crosshair.offsetX,-300,300,Number(0," px"));
        SettingRow("Y", kCrossLabel);ImGui::SetNextItemWidth(-FLT_MIN);changed|=UISlider("##offsetY",&crosshair.offsetY,-300,300,Number(0," px"));
        EndAppleDetailsPopup();
    }
    ImGui::PopID();
    return changed;
}
void DrawCrosshairPreview(ImDrawList* draw,const ImVec2& center,const CrosshairSettings& settings) {
    auto pass=[&](ImU32 color,float thickness,float expand) {
        V2::VisualSettings::ForEachCrosshairPrimitive(settings,center.x,center.y,[&](const V2::VisualSettings::CrosshairPrimitive& primitive) {
            if(primitive.kind==CrosshairPrimitiveKind::Line)draw->AddLine(ImVec2(primitive.x1,primitive.y1),ImVec2(primitive.x2,primitive.y2),color,thickness);
            else if(primitive.filled)draw->AddCircleFilled(ImVec2(primitive.x1,primitive.y1),primitive.radius+expand,color,48);
            else draw->AddCircle(ImVec2(primitive.x1,primitive.y1),primitive.radius,color,48,thickness);
        });
    };
    if(settings.outline&&settings.outlineThickness>0)pass(ImGui::ColorConvertFloat4ToU32(settings.outlineColor),settings.thickness+2*settings.outlineThickness,settings.outlineThickness);
    pass(ImGui::ColorConvertFloat4ToU32(settings.color),settings.thickness,0);
}
void OutlineControls() {
    bool paletteChanged=false;
    SettingRow("Game Outlines");UICheckbox("##gameOutlines",&OW::Config::gameOutlines);
    SettingTooltip(OW::Config::uiLanguage == 1 ? "仅更改游戏原生轮廓颜色，遮挡由游戏处理。" : "Changes native outline colors only; the game handles occlusion.");
    ImGui::SameLine();paletteChanged|=AppleColorSwatch("outlineVisible",OW::Config::enargb);
    ImGui::SetItemTooltip("%s",L("Visible"));
    ImGui::SameLine();paletteChanged|=AppleColorSwatch("outlineHidden",OW::Config::invisnenargb);
    ImGui::SetItemTooltip("%s",L("Hidden"));
    SettingRow(OW::Config::uiLanguage==1?"选中目标改色":"Selected target color");
    UICheckbox("##outlineTargetEnabled",&OW::Config::gameOutlineTargetColor);
    ImGui::SameLine();paletteChanged|=AppleColorSwatch("outlineTarget",OW::Config::outlineTargetColor);
    ImGui::SetItemTooltip("%s",L("Target"));
    const bool contourCaptureEnabled=V2::Vision::GetService().GetSettings().enabled;
    ImGui::BeginDisabled(contourCaptureEnabled);
    SettingRow("Rainbow Color");UICheckbox("##outlineRainbow",&OW::Config::gameOutlineRainbow);
    ImGui::EndDisabled();
    if(contourCaptureEnabled)SettingTooltip(OW::Config::uiLanguage==1?"轮廓采集开启时使用固定三色，彩虹暂停。":"Capture uses three fixed colors; rainbow is paused while capture is enabled.");
    if(paletteChanged)V2::Vision::SyncOutlinePalette();
#ifndef UNLEASHED_OBSERVATION_ONLY
    namespace Brightness = OW::OutlineBrightness;
    static float brightnessDraft = 100.f;
    const auto brightnessCommand = Brightness::Snapshot();
    SettingRow("Native Outline Brightness (%)");
    const float buttonWidth = ImGui::CalcTextSize(L("Apply")).x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetNextItemWidth((std::max)(80.f, ImGui::GetContentRegionAvail().x - buttonWidth - ImGui::GetStyle().ItemSpacing.x));
    ImGui::InputFloat("##outlineBrightnessPercentDraft", &brightnessDraft, 0.f, 0.f, "%.7g");
    if (BeginSettingTooltip()) {
        ImGui::TextUnformatted(L("Uses the game's original outline brightness setting, independently of Game Outlines. Values above 100% are allowed."));
        ImGui::TextUnformatted(L("New objects use the new brightness; existing objects may not update immediately. Reopening game settings limits the value to the game's range."));
        EndSettingTooltip();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!Brightness::Valid(brightnessDraft));
    if (ImGui::Button(L("Apply"))) Brightness::Submit(brightnessDraft);
    ImGui::EndDisabled();
    if (!Brightness::Valid(brightnessDraft)) SettingTooltip(L("Enter a finite percentage of zero or greater."));
    if (brightnessCommand.enabled || Brightness::RestoreCount.load()) {
        if (ImGui::Button(L("Restore Original Setting"))) Brightness::Disable();
        ImGui::SameLine();
        ImGui::Text(L("Submitted Brightness: %.7g%%"), brightnessCommand.value);
        ImGui::Text(L("Applied: %u / Failed: %u / Restore pending: %u"), Brightness::AppliedCount.load(),
            Brightness::FailureCount.load(), Brightness::RestoreCount.load());
    }
    const char* brightnessStatus = nullptr;
    switch (Brightness::LastResult.load()) {
    case Brightness::Result::Restored:
        brightnessStatus = "Original brightness setting restored."; break;
    case Brightness::Result::Changed:
        brightnessStatus = "The game changed this setting. Click Apply to use your value again."; break;
    case Brightness::Result::InvalidValue:
        brightnessStatus = "Enter a finite percentage of zero or greater."; break;
    case Brightness::Result::UnsupportedProfile:
    case Brightness::Result::IdentityMismatch:
    case Brightness::Result::SignatureMismatch:
        brightnessStatus = "This game version is not supported. Use the game's brightness setting until support is available."; break;
    case Brightness::Result::ReadFailed:
        brightnessStatus = "Could not read brightness. Check the game connection, then click Apply again."; break;
    case Brightness::Result::SettingMissing:
    case Brightness::Result::AmbiguousSetting:
    case Brightness::Result::InvalidTarget:
        brightnessStatus = "Could not locate the brightness setting. Reconnect to the game, then click Apply again."; break;
    case Brightness::Result::TargetChanged:
        brightnessStatus = "The game setting changed while applying. Click Apply again."; break;
    case Brightness::Result::WriteFailed:
        brightnessStatus = "Could not apply brightness. Check the game connection, then click Apply again."; break;
    case Brightness::Result::WriteReadbackFailed:
    case Brightness::Result::WriteMismatch:
        brightnessStatus = "Brightness could not be confirmed after applying. Check the game connection before trying again."; break;
    case Brightness::Result::RestorePending:
        brightnessStatus = "Waiting to restore the original setting. Keep the game connected."; break;
    case Brightness::Result::RestoreReadFailed:
    case Brightness::Result::RestoreWriteFailed:
    case Brightness::Result::RestoreReadbackFailed:
    case Brightness::Result::RestoreMismatch:
        brightnessStatus = "Could not confirm the original setting was restored. Check the game connection, then try Restore Original Setting again."; break;
    default: break;
    }
    if (brightnessStatus) ImGui::TextWrapped("%s", L(brightnessStatus));
#endif
}
void Card(const char* title,const std::function<void()>& content) {
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    ImGui::PushID(title);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * scale, 10.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::BeginChild("Card", ImVec2(0, 0),
        ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysAutoResize | ImGuiChildFlags_AlwaysUseWindowPadding,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const ImVec2 winPos = ImGui::GetWindowPos();
    const ImVec2 winSize = ImGui::GetWindowSize();
    auto* dl = ImGui::GetWindowDrawList();
    DrawChildCardBackdrop(dl, winPos, winSize, kRadiusCard * scale);

    UI::Search::Anchor(title);
    ImGuiStorage* storage = ImGui::GetStateStorage();
    const ImGuiID openKey = ImGui::GetID("##cardOpen");
    bool open = storage->GetInt(openKey, 1) != 0;
    if (UI::Search::Pending())
        open = true;

    const float hdrW = (std::max)(80.0f, ImGui::GetContentRegionAvail().x);
    const float hdrH = 24.0f * scale;
    const bool toggled = ImGui::InvisibleButton("##cardHdr", ImVec2(hdrW, hdrH));
    if (toggled) {
        open = !open;
        storage->SetInt(openKey, open ? 1 : 0);
    }
    const ImGuiID hdrId = ImGui::GetItemID();
    const bool hdrHov = ImGui::IsItemHovered();
    const ImVec2 hMin = ImGui::GetItemRectMin();
    const ImVec2 hMax = ImGui::GetItemRectMax();
    const float rotT = UI::Apple::Springs().StepReducedMotionAware(
        hdrId ^ 0xD101u, open ? 1.0f : 0.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Spatial);
    const float hovT = UI::Apple::Springs().StepReducedMotionAware(
        hdrId ^ 0xD102u, hdrHov ? 1.0f : 0.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Color);

    const float angle = rotT * (UI::Apple::kPi * 0.5f);
    const float ca = std::cos(angle);
    const float sa = std::sin(angle);
    const ImVec2 chevC(hMin.x + 6.0f * scale, (hMin.y + hMax.y) * 0.5f);
    const float arm = 3.5f * scale;
    auto rotPt = [&](float lx, float ly) {
        return ImVec2(chevC.x + lx * ca - ly * sa, chevC.y + lx * sa + ly * ca);
    };
    const ImVec2 pts[3] = { rotPt(-arm * 0.42f, -arm), rotPt(arm * 0.58f, 0.0f), rotPt(-arm * 0.42f, arm) };
    dl->AddPolyline(pts, 3,
                    open ? kColAccent : UI::Apple::LerpColorU32(kColTextDim, kColTextMuted, hovT),
                    ImDrawFlags_None, 1.6f * scale);

    ImFont* secFont = ResolveFont(gFontSection);
    const float secFs = 15.0f * scale;
    const char* localizedTitle = L(title);
    const ImVec2 tSz = UI::Apple::CalcTrackedTextSize(secFont, secFs, localizedTitle, UI::Apple::kTrackingSection);
    UI::Apple::DrawTrackedText(
        dl, secFont, secFs,
        ImVec2(hMin.x + 18.0f * scale, (hMin.y + hMax.y - tSz.y) * 0.5f),
        kColTextVibrant, localizedTitle, UI::Apple::kTrackingSection);

    if (open) {
        dl->AddLine(
            ImVec2(hMin.x, hMax.y + 3.0f * scale),
            ImVec2(hMax.x, hMax.y + 3.0f * scale),
            kColRowDivider, 1.0f);
        ImGui::Dummy(ImVec2(0.0f, 6.0f * scale));
        content();
    }

    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    ImGui::Dummy(ImVec2(0.0f, 6.0f * scale));
    ImGui::PopID();
}
void Preview(const Settings& settings) {
    static bool visible=true;
    const bool zh = OW::Config::uiLanguage == 1;
    const float uiScale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    SettingRow(zh ? "可见状态预览" : "Visible state");
    UICheckbox("##previewVisible",&visible);
    SettingTooltip(zh ? "开启预览可见敌人样式，关闭预览遮挡敌人样式。"
                      : "ON previews visible enemy styling; OFF previews occluded enemy styling.");

    ImGui::Dummy(ImVec2(0.0f, 3.0f * uiScale));
    const ImVec2 p=ImGui::GetCursorScreenPos();
    const float width=ImGui::GetContentRegionAvail().x;
    const float stageH = 320.0f;
    ImGui::Dummy(ImVec2(width, stageH));
    auto* draw=ImGui::GetWindowDrawList();
    const ImVec2 stageMax(p.x + width, p.y + stageH);
    const float stageRounding = kRadiusCard * uiScale;

    // Apple Tier-2 elevated dark tactical glass viewport stage (keeps ESP neon colors crisp in both Dark & Light themes)
    const ImU32 stageBg = UI::Theme::IsLightTheme()
        ? IM_COL32(22, 26, 36, 245)
        : IM_COL32(13, 15, 22, 242);
    UI::Apple::DrawGlassSurface(
        draw, p, stageMax, stageRounding,
        stageBg, kColSpecularTop, kColHairlineStrong, 0.80f);

    draw->PushClipRect(ImVec2(p.x + 1.0f, p.y + 1.0f), ImVec2(stageMax.x - 1.0f, stageMax.y - 1.0f), true);

    // Subtle tactical viewport grid & center crosshair guides
    const float gridStep = 28.0f * uiScale;
    const ImU32 gridCol = IM_COL32(255, 255, 255, 11);
    const float cx=p.x+width*.5f, top=p.y+62, bottom=p.y+260, left=cx-48, right=cx+48;
    const float cy = p.y + stageH * 0.5f;
    for (float gx = cx; gx < stageMax.x; gx += gridStep)
        draw->AddLine(ImVec2(gx, p.y), ImVec2(gx, stageMax.y), gridCol, 1.0f);
    for (float gx = cx - gridStep; gx > p.x; gx -= gridStep)
        draw->AddLine(ImVec2(gx, p.y), ImVec2(gx, stageMax.y), gridCol, 1.0f);
    for (float gy = cy; gy < stageMax.y; gy += gridStep)
        draw->AddLine(ImVec2(p.x, gy), ImVec2(stageMax.x, gy), gridCol, 1.0f);
    for (float gy = cy - gridStep; gy > p.y; gy -= gridStep)
        draw->AddLine(ImVec2(p.x, gy), ImVec2(stageMax.x, gy), gridCol, 1.0f);

    const ImU32 axisCol = IM_COL32(255, 255, 255, 22);
    draw->AddLine(ImVec2(cx, p.y + 10.0f), ImVec2(cx, stageMax.y - 10.0f), axisCol, 1.0f);
    draw->AddLine(ImVec2(p.x + 10.0f, cy), ImVec2(stageMax.x - 10.0f, cy), axisCol, 1.0f);

    // Corner viewport calibration ticks
    const ImU32 tickCol = IM_COL32(255, 255, 255, 36);
    const float tickLen = 10.0f * uiScale;
    const float tickPad = 10.0f * uiScale;
    for (int sx = 0; sx < 2; ++sx) {
        for (int sy = 0; sy < 2; ++sy) {
            const float x0 = sx ? (stageMax.x - tickPad) : (p.x + tickPad);
            const float y0 = sy ? (stageMax.y - tickPad) : (p.y + tickPad);
            draw->AddLine(ImVec2(x0, y0), ImVec2(x0 + (sx ? -tickLen : tickLen), y0), tickCol, 1.0f);
            draw->AddLine(ImVec2(x0, y0), ImVec2(x0, y0 + (sy ? -tickLen : tickLen)), tickCol, 1.0f);
        }
    }

    auto style=[&](Element e)->const Style&{return settings.elements[int(e)];};
    auto position=[&](Element e,float x,float y){return ImVec2(x+style(e).offsetX,y+style(e).offsetY);};
    auto color=[&](Element e){return ImGui::ColorConvertFloat4ToU32(V2::VisualSettings::Color(style(e),true,visible));};
    const float scale=settings.dynamicFont?1.6f:1.f;
    auto text=[&](Element e,float x,float y,const char* value){auto* font=ImGui::GetFont();const float size=style(e).size*scale;const float w=font->CalcTextSizeA(size,FLT_MAX,0,value).x;draw->AddText(font,size,position(e,x-w*.5f,y),color(e),value);};
    const ImU32 silhouette=IM_COL32(138,146,168,68);
    draw->AddCircleFilled(ImVec2(cx,top+30),12,silhouette,24);
    const std::pair<ImVec2,ImVec2> bones[]={{{cx,top+46},{cx,bottom-65}},{{cx,top+65},{left+4,top+115}},{{cx,top+65},{right-4,top+115}},{{cx,bottom-65},{left+8,bottom}},{{cx,bottom-65},{right-8,bottom}}};
    for(const auto& bone:bones)draw->AddLine(bone.first,bone.second,silhouette,8);
    if(OW::Config::draw_skel){const auto c=color(Element::Skeleton);draw->AddCircle(position(Element::Skeleton,cx,top+30),12,c,24,style(Element::Skeleton).thickness);
        for(const auto& bone:bones)draw->AddLine(position(Element::Skeleton,bone.first.x,bone.first.y),position(Element::Skeleton,bone.second.x,bone.second.y),c,style(Element::Skeleton).thickness);}
    if(OW::Config::draw_info){const auto c=color(Element::Box);const float thickness=style(Element::Box).thickness;
        const auto a=position(Element::Box,left,top),b=position(Element::Box,right,bottom);
        if(settings.boxType==2)draw->AddRectFilled(a,b,(c&~IM_COL32_A_MASK)|(((((c>>IM_COL32_A_SHIFT)&255u)*45u)/255u)<<IM_COL32_A_SHIFT));
        if(settings.boxType!=0)draw->AddRect(a,b,c,0,0,thickness);
        else for(int side=0;side<2;++side)for(int row=0;row<2;++row){const auto point=position(Element::Box,side?right:left,row?bottom:top);
            draw->AddLine(point,ImVec2(point.x+(side?-20:20),point.y),c,thickness);draw->AddLine(point,ImVec2(point.x,point.y+(row?-20:20)),c,thickness);}}
    if(OW::Config::name){const char* label=settings.nameType==1?"Player":settings.nameType==2?"Ana / Player":"Ana";text(Element::Name,cx,top-22,label);}
    if(OW::Config::drawbattletag)text(Element::BattleTag,cx,top-40,"Player");
    if(OW::Config::draw_avatar){auto* icons=Render::GetIconManager();auto* image=icons?icons->LoadHeroAvatar("ana"):nullptr;const float size=style(Element::Avatar).size;
        if(image){const auto a=position(Element::Avatar,cx-size*.5f,top-size-10);draw->AddImageRounded(reinterpret_cast<ImTextureID>(image),a,ImVec2(a.x+size,a.y+size),ImVec2(0,0),ImVec2(1,1),color(Element::Avatar),4);}}
    if(OW::Config::healthbar || OW::Config::healthbar2) {
        const auto& st=style(Element::Health);
        if(settings.healthBarStyle==1) {
            const auto a=position(Element::Health,left-5,top);
            draw->AddRectFilled(a,ImVec2(a.x+st.thickness,a.y+bottom-top),kColControl);
            draw->AddRectFilled(ImVec2(a.x,a.y+40),ImVec2(a.x+st.thickness,a.y+bottom-top),color(Element::Health));
        } else {
            const float w=settings.healthBarStyle==2?right-left:st.size*5,h=st.thickness*(settings.healthBarStyle==2?1:3);
            const auto a=position(Element::Health,cx-w*.5f,top-h-4);
            draw->AddRectFilled(a,ImVec2(a.x+w,a.y+h),kColControl);
            if(settings.healthBarStyle==2)draw->AddRectFilled(a,ImVec2(a.x+w*.8f,a.y+h),color(Element::Health));
            else {
                draw->AddRectFilled(a,ImVec2(a.x+w*.5f,a.y+h),IM_COL32(245,245,245,255));
                draw->AddRectFilled(ImVec2(a.x+w*.5f,a.y),ImVec2(a.x+w*.7f,a.y+h),IM_COL32(255,150,35,255));
                draw->AddRectFilled(ImVec2(a.x+w*.7f,a.y),ImVec2(a.x+w*.8f,a.y+h),IM_COL32(70,170,255,255));
                for(int i=1;i<10;++i)draw->AddLine(ImVec2(a.x+w*i/10,a.y),ImVec2(a.x+w*i/10,a.y+h),IM_COL32(0,0,0,150));
            }
        }
    }
    if(settings.worldUltimate)text(Element::Ultimate,right+18,top,"67%");
    if(OW::Config::skillinfo){const float size=style(Element::Skills).size;for(int i=0;i<2;++i){const auto a=position(Element::Skills,right+8+i*(size+3),top+20);draw->AddRect(a,ImVec2(a.x+size,a.y+size),color(Element::Skills),3,0,style(Element::Skills).thickness);draw->AddText(ImGui::GetFont(),size*.67f,ImVec2(a.x+2,a.y+2),color(Element::Skills),i?"--":"4");}}
    if(OW::Config::dist)text(Element::Distance,cx,bottom+4,"14 m");
    if(settings.prediction)draw->AddCircle(position(Element::Prediction,cx+25,top+75),style(Element::Prediction).size*.25f,color(Element::Prediction),20,style(Element::Prediction).thickness);
    const auto sampleShape = [&](float y, float radius, const ImVec4& wireClass, const ImVec4& fillClass) {
        const auto center = position(Element::Hitbox, cx, y);
        if (settings.hitboxFill) {
            const auto& fillStyle = settings.hitboxFillStyle;
            const ImVec4 rgba = settings.hitboxFillByClass
                ? fillClass : V2::VisualSettings::Color(fillStyle, true, visible);
            draw->AddCircleFilled(ImVec2(center.x + fillStyle.offsetX, center.y + fillStyle.offsetY),
                                  radius, ImGui::ColorConvertFloat4ToU32(rgba));
        }
        if (OW::Config::draw_hitbox) {
            const ImVec4 wireRgba = settings.hitboxFillByClass
                ? wireClass : V2::VisualSettings::Color(style(Element::Hitbox), true, visible);
            draw->AddCircle(center, radius, ImGui::ColorConvertFloat4ToU32(wireRgba),
                            24, style(Element::Hitbox).thickness);
        }
    };
    const auto& pw = settings.hitboxWireColors;
    const auto& pf = settings.hitboxFillColors;
    sampleShape(top+30, 16, visible ? pw.critical : pw.criticalHidden, visible ? pf.critical : pf.criticalHidden);
    sampleShape(top+66, 18, visible ? pw.ordinary : pw.ordinaryHidden, visible ? pf.ordinary : pf.ordinaryHidden);
    sampleShape(top+100, 14, visible ? pw.unknown : pw.unknownHidden, visible ? pf.unknown : pf.unknownHidden);
    if(OW::Config::drawline)draw->AddLine(ImVec2(cx,p.y+315),position(Element::Snapline,cx,bottom),color(Element::Snapline),style(Element::Snapline).thickness);
    if(OW::Config::eyeray)draw->AddLine(position(Element::EyeRay,cx,top+30),position(Element::EyeRay,right+30,top+40),color(Element::EyeRay),style(Element::EyeRay).thickness);
    if(settings.offscreen || settings.centerArrow){
        const auto& st=style(Element::Offscreen);
        const float size=st.size;
        const ImU32 c=color(Element::Offscreen);
        const ImU32 ol=IM_COL32(0,0,0,185);
        auto drawDart=[&](ImVec2 tip, ImVec2 dir) {
            const ImVec2 perp(-dir.y, dir.x);
            const ImVec2 tl(tip.x - dir.x * size + perp.x * size * 0.56f, tip.y - dir.y * size + perp.y * size * 0.56f);
            const ImVec2 tr(tip.x - dir.x * size - perp.x * size * 0.56f, tip.y - dir.y * size - perp.y * size * 0.56f);
            const ImVec2 notch(tip.x - dir.x * size * 0.76f, tip.y - dir.y * size * 0.76f);
            draw->AddTriangleFilled(tip, tl, notch, c);
            draw->AddTriangleFilled(tip, notch, tr, c);
            const ImVec2 poly[4]={tip, tl, notch, tr};
            draw->AddPolyline(poly, 4, ol, ImDrawFlags_Closed, 1.1f);
        };
        if(settings.indicator.orbit == int(V2::VisualSettings::IndicatorOrbit::Ring)) {
            const ImVec2 center(cx+st.offsetX,top+100+st.offsetY);
            const float radius=(std::min)(st.radius,(std::min)(width*.5f-size-10.f,135.f));
            const int count = settings.indicator.scope == int(V2::VisualSettings::IndicatorScope::BehindOnly) ? 3 : 6;
            const float startA = settings.indicator.scope == int(V2::VisualSettings::IndicatorScope::BehindOnly) ? (IM_PI * 0.25f) : 0.0f;
            const float stepA = settings.indicator.scope == int(V2::VisualSettings::IndicatorScope::BehindOnly) ? (IM_PI * 0.25f) : (IM_PI * 2.f / 6.f);
            for(int i=0;i<count;++i){
                const float a=startA+stepA*float(i);
                const ImVec2 dir(std::cos(a),std::sin(a));
                const ImVec2 tip(center.x+dir.x*radius,center.y+dir.y*radius);
                drawDart(tip, dir);
            }
        } else {
            const auto tip=position(Element::Offscreen,p.x+width-18,top+110);
            drawDart(tip, ImVec2(1.0f, 0.0f));
        }
    }
    if(OW::Config::crosscircle){const auto& crosshair=settings.crosshair;DrawCrosshairPreview(draw,ImVec2(cx+crosshair.offsetX,top+100+crosshair.offsetY),crosshair);}

    draw->PopClipRect();
}

void RadarPreview(const Settings& settings) {
    const auto& radar = settings.radar;
    const float uiScale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float stageH = 148.0f * uiScale;
    ImGui::Dummy(ImVec2(width, stageH));

    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 stageMax(p.x + width, p.y + stageH);
    const float rounding = kRadiusCard * uiScale;

    const ImU32 stageBg = UI::Theme::IsLightTheme()
        ? IM_COL32(22, 26, 36, 245)
        : IM_COL32(13, 15, 22, 242);
    UI::Apple::DrawGlassSurface(
        draw, p, stageMax, rounding,
        stageBg, kColSpecularTop, kColHairlineStrong, 0.75f);

    draw->PushClipRect(ImVec2(p.x + 1.0f, p.y + 1.0f), ImVec2(stageMax.x - 1.0f, stageMax.y - 1.0f), true);

    const ImVec2 center(p.x + width * 0.5f, p.y + stageH * 0.5f);
    const float discR = (std::min)(width * 0.36f, stageH * 0.41f);
    const float bgAlpha = std::clamp(radar.backgroundAlpha, 0.0f, 1.0f);
    const float activeDim = OW::Config::radar ? 1.0f : 0.35f;

    // Subtle background grid
    const float gridStep = 24.0f * uiScale;
    const ImU32 gridCol = IM_COL32(255, 255, 255, 10);
    for (float gx = center.x; gx < stageMax.x; gx += gridStep)
        draw->AddLine(ImVec2(gx, p.y), ImVec2(gx, stageMax.y), gridCol, 1.0f);
    for (float gx = center.x - gridStep; gx > p.x; gx -= gridStep)
        draw->AddLine(ImVec2(gx, p.y), ImVec2(gx, stageMax.y), gridCol, 1.0f);
    for (float gy = center.y; gy < stageMax.y; gy += gridStep)
        draw->AddLine(ImVec2(p.x, gy), ImVec2(stageMax.x, gy), gridCol, 1.0f);
    for (float gy = center.y - gridStep; gy > p.y; gy -= gridStep)
        draw->AddLine(ImVec2(p.x, gy), ImVec2(stageMax.x, gy), gridCol, 1.0f);

    // Radar disc fill reflecting live backgroundAlpha
    draw->AddCircleFilled(center, discR, IM_COL32(8, 10, 15, static_cast<int>(bgAlpha * 215.0f * activeDim)), 48);

    // Concentric range rings + crisp crosshair axes
    const ImU32 ringCol = IM_COL32(255, 255, 255, static_cast<int>(28.0f * activeDim));
    draw->AddCircle(center, discR * 0.35f, ringCol, 36, 1.0f);
    draw->AddCircle(center, discR * 0.68f, ringCol, 42, 1.0f);
    draw->AddCircle(center, discR, IM_COL32(255, 255, 255, static_cast<int>(64.0f * activeDim)), 48, 1.2f);
    draw->AddLine(ImVec2(center.x - discR, center.y), ImVec2(center.x + discR, center.y), ringCol, 1.0f);
    draw->AddLine(ImVec2(center.x, center.y - discR), ImVec2(center.x, center.y + discR), ringCol, 1.0f);

    // Optional FOV cone lines
    if (OW::Config::radarline) {
        const float halfFov = 0.68f;
        const ImVec2 fL(center.x - std::sin(halfFov) * discR, center.y - std::cos(halfFov) * discR);
        const ImVec2 fR(center.x + std::sin(halfFov) * discR, center.y - std::cos(halfFov) * discR);
        draw->AddTriangleFilled(center, fL, fR, IM_COL32(255, 255, 255, static_cast<int>(18.0f * activeDim)));
        const ImU32 coneLine = IM_COL32(255, 255, 255, static_cast<int>(62.0f * activeDim));
        draw->AddLine(center, fL, coneLine, 1.0f);
        draw->AddLine(center, fR, coneLine, 1.0f);
    }

    // Center player chevron
    const float chSz = 5.5f * uiScale;
    const ImVec2 pTip(center.x, center.y - chSz);
    const ImVec2 pL(center.x - chSz * 0.72f, center.y + chSz * 0.62f);
    const ImVec2 pR(center.x + chSz * 0.72f, center.y + chSz * 0.62f);
    draw->AddTriangleFilled(pTip, pL, pR, IM_COL32(245, 248, 255, static_cast<int>(240.0f * activeDim)));

    // Sample enemy / ally markers reflecting live markerSize & colors
    const float blipR = std::clamp(radar.markerSize * 0.32f * uiScale, 2.5f * uiScale, 9.5f * uiScale);
    const ImU32 enemyCol = UI::Apple::WithAlpha(ImGui::ColorConvertFloat4ToU32(radar.enemy), activeDim);
    const ImU32 allyCol  = UI::Apple::WithAlpha(ImGui::ColorConvertFloat4ToU32(radar.ally), activeDim);
    const ImVec2 enemySamples[3] = {
        ImVec2(center.x + discR * 0.34f, center.y - discR * 0.50f),
        ImVec2(center.x - discR * 0.44f, center.y - discR * 0.28f),
        ImVec2(center.x + discR * 0.56f, center.y + discR * 0.16f)
    };
    for (const ImVec2& pt : enemySamples) {
        draw->AddCircleFilled(pt, blipR + 1.4f, IM_COL32(0, 0, 0, static_cast<int>(140.0f * activeDim)), 18);
        draw->AddCircleFilled(pt, blipR, enemyCol, 18);
    }
    if (radar.allies) {
        const ImVec2 allySamples[2] = {
            ImVec2(center.x - discR * 0.28f, center.y + discR * 0.46f),
            ImVec2(center.x + discR * 0.22f, center.y + discR * 0.52f)
        };
        for (const ImVec2& pt : allySamples) {
            draw->AddCircleFilled(pt, blipR + 1.2f, IM_COL32(0, 0, 0, static_cast<int>(125.0f * activeDim)), 18);
            draw->AddCircleFilled(pt, blipR, allyCol, 18);
        }
    }

    draw->PopClipRect();
    ImGui::Dummy(ImVec2(0.0f, 5.0f * uiScale));
}

}
void UI::VisualsPage() {
    auto settings=V2::HeroSettings::Snapshot()->display;
    bool changed=false;
    const float width=ImGui::GetContentRegionAvail().x;
    const bool columns=width>=650*(std::max)(0.85f,ImGui::GetFontSize()/15.f);
    const float height=(std::max)(200.f,ImGui::GetContentRegionAvail().y);
    const float leftW = columns ? (width - 16.0f) * 0.5f : width;
    const ImVec2 leftOrigin = ImGui::GetCursorScreenPos();
    ImGui::BeginChild("VisualsLeft",ImVec2(columns?leftW:0,columns?height:0),columns?ImGuiChildFlags_None:ImGuiChildFlags_AutoResizeY);
    Card("Players",[&]{
        SettingRow(L("Enabled"));changed|=UICheckbox("##playersEnabled",&settings.enabled);
        SettingRow(L("Draw Enemy"));changed|=UICheckbox("##enemies",&settings.enemies);
        SettingRow(L("Draw Ally"));changed|=UICheckbox("##allies",&settings.allies);
        SettingRow(L("Visible Only"));changed|=UICheckbox("##visibleOnly",&settings.visibleOnly);
        SettingRow("Max Distance");PushControlWidth();UISlider("##maxDistance",&OW::Config::visualMaxDist,0,1000,Number(0," m"));ImGui::PopItemWidth();
    });
    Card("Player ESP",[&]{
        EspSettingRow("Dynamic Font Scaling");changed|=UICheckbox("##dynamicFont",&settings.dynamicFont);
        changed|=ElementRow(settings,Element::Box,OW::Config::draw_info);
        changed|=ElementRow(settings,Element::Name,OW::Config::name);
        changed|=ElementRow(settings,Element::BattleTag,OW::Config::drawbattletag);
        bool healthEnabled=OW::Config::healthbar || OW::Config::healthbar2;
        changed|=ElementRow(settings,Element::Health,healthEnabled);
        OW::Config::healthbar=healthEnabled;OW::Config::healthbar2=false;
        changed|=ElementRow(settings,Element::Distance,OW::Config::dist);
        changed|=ElementRow(settings,Element::Avatar,OW::Config::draw_avatar);
        changed|=ElementRow(settings,Element::Ultimate,settings.worldUltimate);
        changed|=ElementRow(settings,Element::Skeleton,OW::Config::draw_skel);
        changed|=ElementRow(settings,Element::Skills,OW::Config::skillinfo);
        changed|=ElementRow(settings,Element::Prediction,settings.prediction);
        changed|=ElementRow(settings,Element::Offscreen,settings.offscreen);
        settings.centerArrow=false;
        changed|=ElementRow(settings,Element::Snapline,OW::Config::drawline);
        changed|=ElementRow(settings,Element::EyeRay,OW::Config::eyeray);
        changed|=CrosshairRow(settings,OW::Config::crosscircle);
    });
    Card(OW::Config::uiLanguage==1 ? "碰撞体" : "Hitboxes",[&]{HitboxControls(settings, changed);});
    if (UI::Preferences::ActiveAllowMemoryWrite())
        Card("Game Outlines",[]{OutlineControls();});
    Card("World",[&]{
        auto& world=settings.world;
        SettingRow("Enabled");changed|=UICheckbox("##worldEnabled",&world.enabled);
        SettingTooltip(OW::Config::uiLanguage == 1 ? "物品识别与字段待现场核验；轮胎缺少可靠身份" : "Object capture pending live validation; tire identity unavailable");
        SettingRow("Box");changed|=UICheckbox("##worldBox",&world.box);
        SettingRow("Name");changed|=UICheckbox("##worldName",&world.name);
        SettingRow("Icon");changed|=UICheckbox("##worldIcon",&world.icon);
        SettingRow("Distance");changed|=UICheckbox("##worldDistance",&world.distance);
        SettingRow("Hide Friendly Objects");changed|=UICheckbox("##worldHideTeam",&world.hideTeam);
        SettingRow("Health Bar");changed|=UICheckbox("##worldHealth",&world.health);
        SettingRow("Health Text");changed|=UICheckbox("##worldHealthText",&world.healthText);
        SettingRow("Max Distance");PushControlWidth();changed|=UISlider("##worldMaxDistance",&world.maxDistance,0,1000,Number(0," m"));ImGui::PopItemWidth();
        SettingRow("Font Size");PushControlWidth();changed|=UISlider("##worldSize",&world.size,6,80,Number(0," px"));ImGui::PopItemWidth();
        SettingRow("Icon Size");PushControlWidth();changed|=UISlider("##worldIconSize",&world.iconSize,6,80,Number(0," px"));ImGui::PopItemWidth();
        const auto group=[&](const char* title,V2::WorldObjects::Group category,bool* enabled) {
            ImGui::Spacing();
            if(!ImGui::CollapsingHeader(L(title),ImGuiTreeNodeFlags_DefaultOpen))return;
            ImGui::PushID(title);
            if(enabled){SettingRow("Enabled");changed|=UICheckbox("##groupEnabled",enabled);}
            for(int i=0;i<int(V2::VisualSettings::kObjects.size());++i) {
                const auto& objectType=V2::VisualSettings::kObjects[i];
                if(objectType.group!=category)continue;
                ImGui::PushID(i);SettingRow(L(objectType.name));
                ImGui::BeginDisabled(objectType.id==0||(enabled&&!*enabled));
                changed|=UICheckbox("##object",&world.types[i]);ImGui::SameLine();changed|=AppleColorSwatch("color",world.colors[i]);ImGui::EndDisabled();
                ImGui::SetItemTooltip("%s",objectType.id==0?L("Identity unavailable"):L("Candidate identification; live verification required"));
                ImGui::PopID();
            }
            ImGui::PopID();
        };
        group("Health Packs",V2::WorldObjects::Group::Health,nullptr);
        group("Deployables",V2::WorldObjects::Group::Deployable,&world.deployables);
        group("Projectiles",V2::WorldObjects::Group::Projectile,&world.projectiles);
    });
    const float leftScrollY = ImGui::GetScrollY();
    const float leftScrollMaxY = ImGui::GetScrollMaxY();
    ImGui::EndChild();
    if (columns) {
        UI::Apple::DrawScrollEdgeFades(
            ImGui::GetWindowDrawList(),
            leftOrigin, ImVec2(leftOrigin.x + leftW, leftOrigin.y + height),
            kColCanvasBg, leftScrollY, leftScrollMaxY, 22.0f);
    }
    if(columns)ImGui::SameLine(0,16);
    const ImVec2 rightOrigin = ImGui::GetCursorScreenPos();
    const float rightAvailW = ImGui::GetContentRegionAvail().x;
    ImGui::BeginChild("VisualsRight",ImVec2(0,columns?height:0),columns?ImGuiChildFlags_None:ImGuiChildFlags_AutoResizeY);
    Card("Appearance preview",[&]{Preview(settings);});
    Card("Radar",[&]{auto& radar=settings.radar;
        RadarPreview(settings);
        SettingRow("Enabled");UICheckbox("##radarEnabled",&OW::Config::radar);
        auto slider=[&](const char* label,const char* id,float& value,float low,float high,const char* unit){SettingRow(label);PushControlWidth();changed|=UISlider(id,&value,low,high,Number(1,unit));ImGui::PopItemWidth();};
        slider("Size","##radarRadius",radar.radius,40,600," px");slider("Display distance","##radarRange",radar.rangeM,5,500," m");
        slider("Marker Size","##markerSize",radar.markerSize,3,48," px");slider("Background Opacity","##radarAlpha",radar.backgroundAlpha,0,1,"");
        SettingRow("Draw Ally");changed|=UICheckbox("##radarAllies",&radar.allies);
        SettingRow("Rotate with view");changed|=UICheckbox("##radarRotate",&radar.rotate);
        SettingRow("Radar Lines");UICheckbox("##radarLines",&OW::Config::radarline);
        changed|=UIColorEdit("Enemy",&radar.enemy);changed|=UIColorEdit("Ally",&radar.ally);
        slider("Horizontal position","##radarX",OW::Config::radarPosX,0,1,"");slider("Vertical position","##radarY",OW::Config::radarPosY,0,1,"");
    });
    Card("HUD",[&]{
        const bool zh = OW::Config::uiLanguage == 1;
        int canvasW = GetSystemMetrics(SM_CXSCREEN);
        int canvasH = GetSystemMetrics(SM_CYSCREEN);
        RECT canvasRect{};
        if (HWND canvasWindow = g_Overlay.GetOverlayWindow();
            canvasWindow && GetWindowRect(canvasWindow, &canvasRect)) {
            if (canvasRect.right > canvasRect.left && canvasRect.bottom > canvasRect.top) {
                canvasW = canvasRect.right - canvasRect.left;
                canvasH = canvasRect.bottom - canvasRect.top;
            }
        }
        const float autoScale = OW::OverlayStatus::ResolutionScale(static_cast<float>(canvasW), static_cast<float>(canvasH));
        SettingRow(zh ? "分辨率自适应" : "Resolution scale");
        ImGui::AlignTextToFramePadding();
        ImGui::PushFont(ResolveFont(gFontMono));
        ImGui::TextDisabled("%.2fx (%dx%d)", autoScale, canvasW, canvasH);
        ImGui::PopFont();
        SettingTooltip(zh ? "HUD 与视觉元素按当前画布分辨率相对 1920x1080 自动缩放，下方缩放滑条在此基础上微调。"
                          : "HUD and overlay elements automatically scale from the 1920x1080 baseline to match the active canvas resolution; sliders below multiply on top.");
        auto placement=[](const char* id,float& x,float& y,float* scale){ImGui::PushID(id);bool edited=false;
            SettingRow("Horizontal position");PushControlWidth();edited|=UISlider("##x",&x,0,1,Number(3,""));ImGui::PopItemWidth();
            SettingRow("Vertical position");PushControlWidth();edited|=UISlider("##y",&y,0,1,Number(3,""));ImGui::PopItemWidth();
            if(scale){SettingRow("Scale");PushControlWidth();edited|=UISlider("##scale",scale,.35f,2.5f,Number(2,"x"));ImGui::PopItemWidth();}ImGui::PopID();return edited;};
        SettingRow("Top-left Info");UICheckbox("##info",&OW::Config::showOverlayInfo);
        changed|=placement("info",settings.infoX,settings.infoY,&settings.infoScale);
        SettingRow("Hero Status");UICheckbox("##heroStatus",&OW::Config::ult);
        const char* styles[]={"ED Compact","Custom Status"};SettingRow("Style");PushControlWidth();UISelect("##heroStyle",&OW::Config::heroStatusStyle,styles,2);ImGui::PopItemWidth();
        changed|=placement("hero",OW::Config::heroStatusPosX,OW::Config::heroStatusPosY,&OW::Config::heroStatusScale);
        const char* teams[]={"All","Enemy","Ally"};SettingRow("Hero Status Team");PushControlWidth();UISelect("##roster",&OW::Config::ultimateRosterFilter,teams,3);ImGui::PopItemWidth();
        SettingRow("Behavior and Slots");UICheckbox("##slotStatus",&OW::Config::showSlotStatus);
        changed|=placement("slots",OW::Config::slotPosX,OW::Config::slotPosY,nullptr);
    });
    const float rightScrollY = ImGui::GetScrollY();
    const float rightScrollMaxY = ImGui::GetScrollMaxY();
    ImGui::EndChild();
    if (columns) {
        UI::Apple::DrawScrollEdgeFades(
            ImGui::GetWindowDrawList(),
            rightOrigin, ImVec2(rightOrigin.x + rightAvailW, rightOrigin.y + height),
            kColCanvasBg, rightScrollY, rightScrollMaxY, 22.0f);
    }
    if(changed)V2::HeroSettings::SetDisplay(std::move(settings));
}
static void DrawFovRingCard(OW::Config::FovRingSlotKind kind,
                              int slotIndex,
                              bool slotEnabled,
                              float slotFovDeg,
                              bool dynamicFov) {
    OW::Config::FovRingSlotStyle& style = OW::Config::FovRingStyleFor(kind, slotIndex);
    style = OW::Config::ClampFovRingStyle(style, kind, slotIndex);

    bool changed = false;
    ImGui::PushID(static_cast<int>(kind) * 100 + slotIndex);

    const float cardScale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    char slotLabel[32] = {};
    std::snprintf(slotLabel, sizeof(slotLabel), L("Slot %d"), slotIndex + 1);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * cardScale, 12.0f * cardScale));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    ImGui::BeginChild("RingCard", ImVec2(0, 0),
        ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysAutoResize | ImGuiChildFlags_AlwaysUseWindowPadding,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    {
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        auto* dl = ImGui::GetWindowDrawList();
        DrawChildCardBackdrop(dl, wp, ws, kRadiusCard * cardScale);
    }

    ImGui::PushFont(ResolveFont(gFontBodyBold));
    ImGui::TextUnformatted(slotLabel);
    ImGui::PopFont();
    ImGui::SameLine(0.0f, 6.0f * cardScale);
    if (!slotEnabled) {
        ImGui::TextDisabled("· %s", L("Off"));
    } else if (dynamicFov) {
        ImGui::TextDisabled("· %s", L("Dynamic FOV"));
    } else {
        ImGui::PushFont(ResolveFont(gFontMono));
        ImGui::TextDisabled("· %s %.0f°", L("Fixed"), OW::Config::ClampFovDeg(slotFovDeg));
        ImGui::PopFont();
    }

    ImGui::Spacing();
    constexpr float kRingLabelWidth = 72.0f;
    if (dynamicFov) {
        SettingRow(L("Draw FOV"), kRingLabelWidth);
        ImGui::TextDisabled("%s", L("Dynamic FOV is not drawn"));
    } else {
        SettingRow(L("Draw FOV"), kRingLabelWidth);
        changed |= UICheckbox("##draw", &style.visible);
    }
    ImGui::SameLine(0, 8);
    changed |= AppleColorSwatch("##color", style.color);
    ImGui::SetItemTooltip("%s",L("Color"));
    SettingRow(L("Thickness"), kRingLabelWidth);
    ImGui::SetNextItemWidth(-FLT_MIN);
    changed |= UISlider("##thickness", &style.thickness, 0.5f, 6.0f, Number(1, " px"));

    static const char* kLineStyles[] = { "Solid", "Dashed" };
    SettingRow(OW::Config::uiLanguage==1?"线型":"Line style", kRingLabelWidth);
    ImGui::SetNextItemWidth(-FLT_MIN);
    changed |= UISelect("##lineStyle", &style.lineStyle, kLineStyles, IM_ARRAYSIZE(kLineStyles));

    SettingRow(L("Label"), kRingLabelWidth);
    changed |= UICheckbox(L("Label"), &style.showLabel);

    if (changed)
        style = OW::Config::ClampFovRingStyle(style, kind, slotIndex);

    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    ImGui::PopID();
}

static void DrawFovRingStyleGroup(OW::Config::FovRingSlotKind kind,
                                  const HeroOption& selectedHero) {
    ImGui::TextUnformatted(L("Aim Slot Rings"));
    ImGui::Spacing();
    const int slotCount = selectedHero.heroId == 0
        ? OW::Config::kMaxHeroPresetSlots
        : ImClamp(OW::Config::GetHeroAimSlotCount(selectedHero.heroId),
            1,
            OW::Config::kMaxHeroPresetSlots);
    const float scale=(std::max)(1.f,ImGui::GetFontSize()/15.f);
    const float gap=12.f*scale;
    const int maxColumns = (std::min)(4, (std::max)(1, slotCount));
    const int columns=std::clamp(int((ImGui::GetContentRegionAvail().x+gap)/(190.f*scale+gap)),1,maxColumns);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding,ImVec2(gap*.5f,gap*.5f));
    if(ImGui::BeginTable("FovRingCards",columns,ImGuiTableFlags_SizingStretchSame|ImGuiTableFlags_NoPadOuterX)) {

        for (int slotIndex = 0; slotIndex < slotCount; ++slotIndex) {
            OW::Config::HeroSlotPreset slot{};
            const bool hasSlot = selectedHero.heroId != 0 &&
                OW::Config::TryGetHeroAimSlot(selectedHero.heroId, slotIndex, slot);
            const bool slotEnabled = hasSlot && slot.enabled;
            const float fovDeg = hasSlot ? slot.preset.fov : OW::Config::kDefaultFovDeg;
            const bool dynamicFov = selectedHero.heroId == 0
                ? OW::Config::ClampFovMode(OW::Config::View_aimbotFovMode()) == OW::Config::kFovModeDynamicPreset
                : OW::Config::ClampFovMode(slot.preset.fovMode) == OW::Config::kFovModeDynamicPreset;

            ImGui::TableNextColumn();
            DrawFovRingCard(kind, slotIndex, selectedHero.heroId == 0 || slotEnabled, fovDeg, dynamicFov);
        }
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
}

void DrawThemeFovRingsPage() {
    const HeroOption& selectedHero = CurrentHeroOption();
    DrawFovRingStyleGroup(OW::Config::FovRingSlotKind::Aim, selectedHero);
}

void UI::ThemePage() {
    ImGui::PushID("ThemePage");

    state.themeSubTab = ImClamp(state.themeSubTab, 0, kThemeSubTabCount - 1);
    if (state.themeSubTab == 0)
        VisualsPage();
    else
        DrawThemeFovRingsPage();

    ImGui::PopID();
}

// =====================================================================
// UI::MiscPage
// =====================================================================
