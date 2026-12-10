#include <Windows.h>
#include <shellapi.h>

#include "Features/UI.hpp"
#include "ui/AppleMotion.hpp"
#include "ui/WorkspaceShell.hpp"
#include "ui/SlotSelector.hpp"
#include "ui/Text.hpp"
#include "ui/Theme.hpp"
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
#include "Game/WeaponCharge.hpp"
#include "Game/WeaponSpec.hpp"
#include "Renderer/Overlay.hpp"
#include "Renderer/Renderer.hpp"
#include "Utils/Diagnostics.hpp"
#include "Utils/InputLabels.hpp"
#include "Utils/ProcessConnection.hpp"
#include "resource.h"
#include <imgui.h>
#include <imgui_internal.h>
#include <algorithm>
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
#include "ui/AimPlanEditor.hpp"
#include "ui/BehaviorPresetModal.hpp"
#include "Features/humanizer/HumanizerRuntime.hpp"
using namespace UI::Theme;

namespace {

void DrawAimDisclosureBar(bool& expanded, bool zh) {
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    const float availW = (std::max)(180.0f, ImGui::GetContentRegionAvail().x);
    const float barH = 36.0f * scale;

    const bool clicked = ImGui::InvisibleButton("##aimAdvancedDisclosure", ImVec2(availW, barH));
    if (clicked)
        expanded = !expanded;

    const ImGuiID barId = ImGui::GetItemID();
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();
    const ImVec2 rMin = ImGui::GetItemRectMin();
    const ImVec2 rMax = ImGui::GetItemRectMax();

    auto& springs = UI::Apple::Springs();
    const float rotT = springs.StepReducedMotionAware(
        barId ^ 0x3101u, expanded ? 1.0f : 0.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Spatial);
    const float hovT = springs.StepReducedMotionAware(
        barId ^ 0x3102u, hovered ? 1.0f : 0.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Color);
    const float pressScale = springs.StepReducedMotionAware(
        barId ^ 0x3103u, held ? 0.99f : 1.0f, UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);

    ImVec2 bMin = rMin;
    ImVec2 bMax = rMax;
    const ImVec2 center((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f);
    UI::Apple::ScaleRectFromAnchor(bMin, bMax, center, pressScale);

    auto* dl = ImGui::GetWindowDrawList();
    const ImU32 restFill = expanded ? kColNavSelected : kColCardBg;
    const ImU32 fillCol = held ? kColControlHot : UI::Apple::LerpColorU32(restFill, kColCardBgHover, hovT);
    const ImU32 borderCol = UI::Apple::LerpColorU32(kColHairline, kColHairlineStrong, expanded ? 0.65f : hovT);

    UI::Apple::DrawGlassSurface(
        dl, bMin, bMax, kRadiusCard * scale, fillCol,
        kColSpecularTop, borderCol, 0.35f);

    // Crisp rotating vector chevron (0° right -> 90° down)
    const float angle = rotT * (UI::Apple::kPi * 0.5f);
    const float ca = std::cos(angle);
    const float sa = std::sin(angle);
    const ImVec2 chevC(bMin.x + 16.0f * scale, center.y);
    const float arm = 3.8f * scale;
    auto rotPt = [&](float lx, float ly) {
        return ImVec2(chevC.x + lx * ca - ly * sa, chevC.y + lx * sa + ly * ca);
    };
    const ImVec2 chevPts[3] = {
        rotPt(-arm * 0.42f, -arm),
        rotPt(arm * 0.58f, 0.0f),
        rotPt(-arm * 0.42f, arm)
    };
    const ImU32 chevCol = expanded
        ? kColAccent
        : UI::Apple::LerpColorU32(kColTextMuted, kColText, hovT);
    dl->AddPolyline(chevPts, 3, chevCol, ImDrawFlags_None, 1.7f * scale);

    ImFont* titleFont = ResolveFont(gFontBodyBold);
    const float titleFs = ImGui::GetFontSize();
    const char* titleText = L("Advanced Options");
    const ImVec2 titleSz = titleFont->CalcTextSizeA(titleFs, FLT_MAX, 0.0f, titleText);
    dl->AddText(
        titleFont, titleFs,
        ImVec2(bMin.x + 30.0f * scale, center.y - titleSz.y * 0.5f),
        kColTextVibrant, titleText);

    if (hovered) {
        ImGui::SetTooltip("%s", zh
            ? "展开/收起：FOV 与预判入框、目标切换、排序策略、英雄例外"
            : "Toggle: FOV & prediction entry, target switching, ranking, hero overrides");
    }

    ImGui::Dummy(ImVec2(0.0f, 4.0f * scale));
}

} // namespace

void UI::AimbotPage() {
    state.selectedTypeIndex = ClampHeroSelectionIndex(state.selectedTypeIndex);
    const HeroOption* selectedHero = &kHeroOptions[state.selectedTypeIndex];
    constexpr ActionSlotKind slotKind = ActionSlotKind::Aim;

    // ---- Enabled action-slot selector for the current hero ----
    const int previousSlot = state.aimHeroSegActive;
    const bool slotSelectorChanged = UIActionSlotSelector(slotKind, selectedHero->heroId);
    state.aimHeroSegActive = ActiveHeroPresetSlotIndex(slotKind);
    if (slotSelectorChanged || previousSlot != state.aimHeroSegActive)
        ApplySelectedTypePreset();

    bool presetChanged = false;
    bool slotEnabledChanged = false;
    OW::Config::HeroPreset activePreset{};
    OW::Config::AimScopeRequirement activeScopeRequirement =
        OW::Config::AimScopeRequirement::All;

    auto refreshActivePreset = [&]() {
        state.selectedTypeIndex = ClampHeroSelectionIndex(state.selectedTypeIndex);
        selectedHero = &kHeroOptions[state.selectedTypeIndex];
        const bool isGlobal = selectedHero->heroId == 0;
        activePreset = isGlobal
            ? OW::Config::GetSystemHeroPreset()
            : GetHeroActionPresetOrDefault(slotKind, selectedHero->heroId, state.aimHeroSegActive);
        activeScopeRequirement = OW::Config::AimScopeRequirement::All;
        if (!isGlobal) {
            OW::Config::HeroSlotPreset activeSlot{};
            if (OW::Config::TryGetHeroAimSlot(
                    selectedHero->heroId,
                    state.aimHeroSegActive,
                    activeSlot)) {
                activeScopeRequirement = activeSlot.scopeRequirement;
            }
        }
    };
    refreshActivePreset();
    OW::Config::ProjectBehaviorPresetToHeroPreset(activePreset);
    // Prediction is now an automatic runtime capability.  Keep the legacy
    // fields readable for migration, but normalize the active Slot to the
    // single new semantic before it is saved again.
    if (activePreset.predictionMode != static_cast<int>(OW::PredictionOverrideMode::Auto) ||
        !activePreset.prediction) {
        activePreset.predictionMode = static_cast<int>(OW::PredictionOverrideMode::Auto);
        activePreset.prediction = true;
        presetChanged = true;
    }

    PushHeroActionSlotControlId(slotKind, selectedHero->heroId, state.aimHeroSegActive);

    UIGroupPair("Target Eligibility", [&]() {
        // Target Team
        SettingRow(L("Target Team"));
        PushControlWidth();
        const char* const kTeamLabels[] = { L("Enemies"), L("Allies"), L("All") };
        presetChanged |= UISelect("##aimTeam", &activePreset.targetTeam, kTeamLabels, IM_ARRAYSIZE(kTeamLabels));
        ImGui::PopItemWidth();
        // Enemy-only Slots do not need ally-specific controls.  Keep the
        // stored ally values for a later All/Ally selection, but only
        // expose them when the selected target team can include allies.
        if (activePreset.targetTeam != 0) {
            SettingRow(L("Ally key"));
            PushControlWidth();
            presetChanged |= UIKeyBinding("##allyKey", &activePreset.allyKey,
                                          KeyBindingStorage::AimActivationIndex);
            ImGui::PopItemWidth();
            SettingRow(L("Ally HP limit"));
            PushControlWidth();
            presetChanged |= UISlider("##allyHp", &activePreset.allyHealthMaxPercent,0.f,100.f,Number(0," %"));
            ImGui::PopItemWidth();
            SettingRow(L("Ally skeleton"));
            PushControlWidth();
            presetChanged |= UISkeletonBoneMultiSelect("##allyBones",&activePreset.allyBoneMask);
            ImGui::PopItemWidth();
        }
        SettingRow(L("Protection filter"));
        presetChanged |= UICheckbox("##targetableFilter",&activePreset.requireTargetable);
        if(ImGui::IsItemHovered())ImGui::SetTooltip("%s",L("Skips targets with a fresh, explicitly known protection signal."));

        // Visibility is the user-facing form of the legacy ignoreInvisible bool.
        SettingRow(L("Visibility"));
        PushControlWidth();
        const char* const kVisibility[] = { L("Visible Only"), L("All") };
        int visibility = activePreset.ignoreInvisible ? 0 : 1;
        if (UISelect("##aimVisibility", &visibility, kVisibility, IM_ARRAYSIZE(kVisibility))) {
            activePreset.ignoreInvisible = visibility == 0;
            presetChanged = true;
        }
        ImGui::PopItemWidth();

        {
            const bool zh = OW::Config::uiLanguage == 1;
            const int visMode = UI::Preferences::ActiveVisibilityMode();
            const char* modeDesc =
                visMode == static_cast<int>(UI::Preferences::VisibilityMode::HybridEmbree)
                    ? (zh ? "混合射线" : "Hybrid")
                : visMode == static_cast<int>(UI::Preferences::VisibilityMode::Ray)
                    ? (zh ? "射线" : "Ray")
                : visMode == static_cast<int>(UI::Preferences::VisibilityMode::Vision)
                    ? (zh ? "轮廓" : "Vision")
                    : (zh ? "实体" : "Lite");
            SettingRow(zh ? "可见性来源" : "Visibility source");
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", modeDesc);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", zh ? "可在左下角名片菜单或设置中统一切换（实体 / 轮廓 / 射线 / 混合射线）。"
                                           : "Switch globally (Lite / Vision / Ray / Hybrid) from the bottom-left account menu or Settings.");

            if (visMode == static_cast<int>(UI::Preferences::VisibilityMode::Vision)) {
                V2::Vision::Settings captureSettings;
                const auto captureFrame = V2::Vision::GetService().Snapshot(captureSettings);
                const auto captureStatus = V2::Vision::GetService().Status();
                const char* captureMessage = nullptr;
                if (!captureSettings.enabled || captureStatus.state == V2::Vision::ServiceState::Stopped)
                    captureMessage = zh ? "轮廓采集已停止：请从左下角名片或采集页启动。" : "Contour capture stopped: start it from the account menu or Capture page.";
                else if (captureStatus.state == V2::Vision::ServiceState::Faulted)
                    captureMessage = zh ? "轮廓采集失败：请检查采集卡设备。" : "Contour capture failed: check the capture device.";
                else if (captureStatus.state == V2::Vision::ServiceState::Starting)
                    captureMessage = zh ? "轮廓采集连接中…" : "Contour capture starting...";
                else if (!captureFrame)
                    captureMessage = zh ? "轮廓采集等待新鲜画面…" : "Contour capture waiting for a fresh frame...";
                if (captureMessage) {
                    SettingRow(zh ? "采集状态" : "Capture status");
                    ImGui::AlignTextToFramePadding();
                    ImGui::PushStyleColor(ImGuiCol_Text, kColWarning);
                    ImGui::TextWrapped("%s", captureMessage);
                    ImGui::PopStyleColor();
                }
            }
        }
    }, "Activation & Action", [&]() {
        slotEnabledChanged |= UIActionSlotEnabledCheckbox(slotKind, *selectedHero, "##aimSlotEnabled");

        SettingRow(L("Aim Activation Key"));
        PushControlWidth();
        presetChanged |= UIKeyBinding("##aimActivationKey", &activePreset.key,
                                      KeyBindingStorage::AimActivationIndex);
        ImGui::PopItemWidth();

        int scopeFilter = -1;
        if (OW::HeroUsesScopedStanceActions(selectedHero->heroId)) {
            const char* const scopeLabels[] = { L("All"), L("Scoped Only") };
            scopeFilter = static_cast<int>(activeScopeRequirement);
            SettingRow(L("Scope Requirement"));
            PushControlWidth();
            presetChanged |= UISelect("##aimScopeRequirement", &scopeFilter, scopeLabels, IM_ARRAYSIZE(scopeLabels));
            ImGui::PopItemWidth();
        }

        // Action Profile
        SettingRow(L("Action Profile"));
        PushControlWidth();
        presetChanged |= UIAttackActionSelect("##aimAttack", &activePreset.trigger.action,
                                              selectedHero->heroId, scopeFilter);
        ImGui::PopItemWidth();
    });

    UIGroupPair("Target Limits", [&]() {
        // Max Distance
        SettingRow(L("Max Distance"));
        PushControlWidth();
        presetChanged |= UISlider("##aimMaxDist", &activePreset.maxDistance, 0.0f, 500.0f, Number(0, " m"));
        ImGui::PopItemWidth();

        // Min Distance
        SettingRow(L("Min Distance"));
        PushControlWidth();
        presetChanged |= UISlider("##aimMinDist", &activePreset.minDistance, 0.0f, 500.0f, Number(0, " m"));
        ImGui::PopItemWidth();

        SettingRow(L("Max Head Distance"));
        PushControlWidth();
        presetChanged |= UISlider("##aimMaxHead", &activePreset.maxHeadDistance, 0.0f, 500.0f, Number(0, " m"));
        ImGui::PopItemWidth();

        SettingRow(L("Fast Target Limit"));
        PushControlWidth();
        presetChanged |= UISlider("##aimMaxTargetSpeed", &activePreset.maxTargetSpeedMps,
                                  0.0f, 100.0f, AtOrBelow(OW::Config::uiLanguage == 1 ? "无限制" : "Unlimited", 0, Number(1, " m/s")));
        ImGui::PopItemWidth();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", OW::Config::uiLanguage == 1
                ? "0 表示不限制；移动速度超过该阈值的目标不进入基础候选集。"
                : "0 means unlimited. Faster targets stay out of the Basic candidate set.");
        presetChanged |= UI::AimPlanEditor::HealthLimits(activePreset);
        if (selectedHero->heroId == 0 ||
            OW::HeroSupportsWeaponCharge(selectedHero->heroId, activePreset.trigger.action)) {
            const bool zh = OW::Config::uiLanguage == 1;
            const float chargeCap = OW::WeaponChargeSliderMax(selectedHero->heroId);

            activePreset.trackingMinCharge = std::clamp(activePreset.trackingMinCharge, 0.0f, chargeCap);
            SettingRow(zh ? "跟枪蓄力门槛" : "Tracking Min Charge");
            PushControlWidth();
            presetChanged |= UISlider("##aimTrackingMinCharge", &activePreset.trackingMinCharge, 0.0f, chargeCap,
                                      AtOrBelow(zh ? "关闭" : "Off", 0, Number(0, " %")));
            ImGui::PopItemWidth();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", zh
                    ? "Tracking 模式下，武器蓄力未达此百分比前保持 0 输出自由手控；达到门槛瞬间通过 Ramp-in 平滑介入。"
                    : "In Tracking mode, keeps 0 output for free manual aiming until charge reaches this threshold, then smoothly ramps in.");

            if (activePreset.trackingMinCharge > 0.0f) {
                activePreset.trackingChargeFallbackMs = std::clamp(activePreset.trackingChargeFallbackMs, 0.0f, 5000.0f);
                SettingRow(zh ? "蓄力门槛兜底时长" : "Tracking Charge Fallback");
                PushControlWidth();
                presetChanged |= UISlider("##aimTrackingChargeFallbackMs", &activePreset.trackingChargeFallbackMs,
                                          0.0f, 5000.0f,
                                          AtOrBelow(zh ? "不超时" : "Off", 0, Number(0, " ms")));
                ImGui::PopItemWidth();
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", zh
                        ? "蓄力进度读取不可用或超时时的兜底等待毫秒数（0 表示仅以实时蓄力为准）。"
                        : "Fallback wait in ms if live charge telemetry is unavailable (0 disables timeout fallback).");
            }

            if (selectedHero->heroId != 0) {
                const OW::c_entity localSnap = OW::TargetingDetail::SnapshotLocalEntity();
                if (localSnap.HeroID == selectedHero->heroId) {
                    const float liveCharge = OW::ReadWeaponChargePercent(localSnap, activePreset.trigger.action);
                    SettingRow(zh ? "当前蓄力" : "Live Charge");
                    ImGui::AlignTextToFramePadding();
                    if (liveCharge >= 0.0f) {
                        ImGui::PushFont(ResolveFont(gFontMono));
                        ImGui::PushStyleColor(ImGuiCol_Text, kColSuccess);
                        ImGui::Text("%.0f %%", liveCharge);
                        ImGui::PopStyleColor();
                        ImGui::PopFont();
                    } else {
                        ImGui::TextDisabled("%s", zh ? "待读取" : "N/A");
                    }
                }
            }
        }
    }, "Behavior", [&]() {
        if (UI::UIBehaviorPresetSelectorAndModal("##aimBehaviorPreset",
                                                 activePreset.behaviorRef,
                                                 UI::kBehaviorMaskAll)) {
            OW::Config::ProjectBehaviorPresetToHeroPreset(activePreset);
            presetChanged = true;
        }
        {
            const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
            ImGui::Dummy(ImVec2(0.0f, 2.0f * scale));
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float w = (std::max)(40.0f, ImGui::GetContentRegionAvail().x - kControlRightPadding);
            ImGui::GetWindowDrawList()->AddLine(p, ImVec2(p.x + w, p.y), kColRowDivider, 1.0f);
            ImGui::Dummy(ImVec2(0.0f, 2.0f * scale));
        }

        SettingRow(L("Skeleton"));
        PushControlWidth();
        presetChanged |= UISkeletonBoneMultiSelect("##aimSkeleton", &activePreset.aimBoneMask);
        ImGui::PopItemWidth();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("Choose All or combine groups, for example Head + Feet."));
        SettingRow(L("Aim priority"));
        const char* aimPriorities[] = {
            L("Head only"), L("Head then body"), L("Neck spread"), L("Body center"), L("Nearest hitbox")
        };
        activePreset.aimPriority = static_cast<int>(OW::ClampAimPriority(activePreset.aimPriority));
        PushControlWidth();
        presetChanged |= UISelect("##aimGuidancePriority", &activePreset.aimPriority,
                                  aimPriorities, IM_ARRAYSIZE(aimPriorities));
        ImGui::PopItemWidth();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("Controls where crosshair guidance pulls, decoupled from hit acceptance."));

        SettingRow(L("Hit acceptance"));
        const char* hitAcceptances[] = { L("Selected only"), L("Any valid hitbox") };
        activePreset.hitAcceptance = static_cast<int>(OW::ClampHitAcceptance(activePreset.hitAcceptance));
        PushControlWidth();
        presetChanged |= UISelect("##aimHitAcceptance", &activePreset.hitAcceptance,
                                  hitAcceptances, IM_ARRAYSIZE(hitAcceptances));
        ImGui::PopItemWidth();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("Controls whether firing requires the selected guidance bone or accepts any allowed hitbox."));

        if (UI::Preferences::ActiveVisibilityMode() !=
            static_cast<int>(UI::Preferences::VisibilityMode::Vision)) {
            SettingRow(L("Barrier policy"));
            const char* barrierPolicies[] = { L("Ignore barrier"), L("Wait barrier drop") };
            activePreset.barrierPolicy = static_cast<int>(OW::ClampBarrierPolicy(activePreset.barrierPolicy));
            PushControlWidth();
            presetChanged |= UISelect("##aimBarrierPolicy", &activePreset.barrierPolicy,
                                      barrierPolicies, IM_ARRAYSIZE(barrierPolicies));
            ImGui::PopItemWidth();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", L("Wait barrier drop blocks targets behind enemy barriers (sphere + oriented shield geometry, plus engine barrier ray when available)."));
        }

        SettingRow(L("Role utility"));
        const char* roleUtilityModes[] = { L("Auto"), L("Off"), L("Smart Ana") };
        activePreset.roleUtilityMode = static_cast<int>(OW::ClampRoleUtilityMode(activePreset.roleUtilityMode));
        PushControlWidth();
        presetChanged |= UISelect("##aimRoleUtilityMode", &activePreset.roleUtilityMode,
                                  roleUtilityModes, IM_ARRAYSIZE(roleUtilityModes));
        ImGui::PopItemWidth();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("Pluggable Stage 1/2 hero utility scoring (Auto enables Smart Ana ally-crisis vs enemy-execute when playing Ana)."));

        // Legacy NearestHitbox velocity tie-breaker: only visible when Aim priority is Nearest hitbox (Finding #13).
        if (activePreset.aimPriority == static_cast<int>(OW::AimPriority::NearestHitbox)) {
            SettingRow(L("Nearest tie-breaker"));
            const char* boneSelectionModes[] = { L("Only"), L("Prefer"), L("Closest") };
            activePreset.boneSelectionMode = std::clamp(activePreset.boneSelectionMode, 0, 2);
            PushControlWidth();
            presetChanged |= UISelect("##aimBoneSelectionMode", &activePreset.boneSelectionMode,
                                      boneSelectionModes, IM_ARRAYSIZE(boneSelectionModes));
            ImGui::PopItemWidth();
            if (activePreset.boneSelectionMode == 1) {
                SettingRow(L("Preferred bone"));
                const char* preferredBones[] = { L("Chest"), L("Head"), L("Neck") };
                activePreset.preferredBone = OW::Config::NormalizeAimBone(activePreset.preferredBone);
                PushControlWidth();
                presetChanged |= UISelect("##aimPreferredBone", &activePreset.preferredBone,
                                          preferredBones, IM_ARRAYSIZE(preferredBones));
                ImGui::PopItemWidth();
            }
        }
    });

    const bool zhPage = OW::Config::uiLanguage == 1;
    DrawAimDisclosureBar(state.aimAdvanced, zhPage);
    const ImGuiID advRevealId = ImGui::GetID("##aimAdvRevealAlpha");
    const float advOpenT = UI::Apple::Springs().StepFromReducedMotionAware(
        advRevealId,
        state.aimAdvanced ? 1.0f : 0.0f,
        state.aimAdvanced ? 1.0f : 0.0f,
        UI::Apple::kSpringDefault,
        -1.0f,
        UI::Apple::MotionChannel::Opacity);

    static float s_aimAdvMeasuredHeight = 0.0f;
    if (advOpenT > 0.015f) {
        const bool animatingHeight = !UI::Apple::Context().reducedMotion &&
                                     advOpenT < 0.985f &&
                                     s_aimAdvMeasuredHeight > 20.0f;
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (std::clamp)(advOpenT, 0.0f, 1.0f));
        if (animatingHeight) {
            ImGui::BeginChild("##aimAdvRevealClip",
                              ImVec2(0.0f, (std::max)(1.0f, s_aimAdvMeasuredHeight * advOpenT)),
                              ImGuiChildFlags_None,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoInputs);
        }
        const float contentStartY = ImGui::GetCursorPosY();
        UIGroupPair("FOV & Prediction Entry", [&]() {
            const char* const kFovModeLabels[] = { L("Fixed"), L("Dynamic Preset") };
            const bool hasDynamicPresets = !OW::Config::Read_dynamicFovPresets().empty();
            activePreset.fovMode = OW::Config::ClampFovMode(activePreset.fovMode);
            if (activePreset.fovMode == OW::Config::kFovModeDynamicPreset &&
                !OW::Config::FindDynamicFovPreset(activePreset.dynamicFovPresetId)) {
                activePreset.fovMode = OW::Config::kFovModeFixed;
                activePreset.dynamicFovPresetId = -1;
            }

            // Keep UI on "Dynamic Preset" with an inline hint when no Dynamic FOV
            // presets exist yet, instead of snapping back to "Fixed" on the next frame
            // while keeping persisted/runtime Config on a valid Fixed FOV state.
            static uint64_t s_pendingDynamicHeroId = 0;
            static int s_pendingDynamicSlotIndex = -1;
            static uint64_t s_pendingDynamicGeneration = 0;
            static bool s_pendingDynamicNoPreset = false;
            const uint64_t currentHeroKey = selectedHero->heroId;
            const int currentSlotKey = selectedHero->heroId == 0 ? -1 : state.aimHeroSegActive;
            const uint64_t currentGeneration =
                OW::Config::configLoadGeneration.load(std::memory_order_acquire);
            if (hasDynamicPresets ||
                s_pendingDynamicHeroId != currentHeroKey ||
                s_pendingDynamicSlotIndex != currentSlotKey ||
                s_pendingDynamicGeneration != currentGeneration) {
                s_pendingDynamicNoPreset = false;
                s_pendingDynamicHeroId = currentHeroKey;
                s_pendingDynamicSlotIndex = currentSlotKey;
                s_pendingDynamicGeneration = currentGeneration;
            }

            int displayFovMode = s_pendingDynamicNoPreset
                ? OW::Config::kFovModeDynamicPreset
                : activePreset.fovMode;

            SettingRow(L("FOV Mode"));
            PushControlWidth();
            if (UISelect("##aimFovMode", &displayFovMode, kFovModeLabels, IM_ARRAYSIZE(kFovModeLabels))) {
                displayFovMode = OW::Config::ClampFovMode(displayFovMode);
                if (displayFovMode == OW::Config::kFovModeFixed) {
                    s_pendingDynamicNoPreset = false;
                    if (activePreset.fovMode != OW::Config::kFovModeFixed ||
                        activePreset.dynamicFovPresetId != -1) {
                        activePreset.fovMode = OW::Config::kFovModeFixed;
                        activePreset.dynamicFovPresetId = -1;
                        presetChanged = true;
                    }
                } else if (hasDynamicPresets) {
                    s_pendingDynamicNoPreset = false;
                    activePreset.fovMode = OW::Config::kFovModeDynamicPreset;
                    activePreset.dynamicFovPresetId = OW::Config::Read_dynamicFovPresets().front().id;
                    presetChanged = true;
                } else {
                    s_pendingDynamicNoPreset = true;
                    s_pendingDynamicHeroId = currentHeroKey;
                    s_pendingDynamicSlotIndex = currentSlotKey;
                    s_pendingDynamicGeneration = currentGeneration;
                }
            }
            ImGui::PopItemWidth();

            if (displayFovMode == OW::Config::kFovModeDynamicPreset) {
                SettingRow(L("FOV Preset"));
                PushControlWidth();
                ImGui::BeginDisabled(!hasDynamicPresets);
                if (UISelectDynamicFovPreset("##aimDynamicFovPreset",
                                             &activePreset.dynamicFovPresetId,
                                             false)) {
                    activePreset.fovMode = OW::Config::kFovModeDynamicPreset;
                    presetChanged = true;
                }
                ImGui::EndDisabled();
                ImGui::PopItemWidth();
                if (!hasDynamicPresets || !OW::Config::FindDynamicFovPreset(activePreset.dynamicFovPresetId)) {
                    const char* hint = L("Create a Dynamic FOV preset in Shared settings -> Dynamic FOV first.");
                    SettingTooltip(hint);
                    const bool zh = OW::Config::uiLanguage == 1;
                    SettingRow(zh ? "提示" : "Notice");
                    ImGui::AlignTextToFramePadding();
                    ImGui::PushStyleColor(ImGuiCol_Text, kColWarning);
                    ImGui::TextWrapped("%s", hint);
                    ImGui::PopStyleColor();
                    if (!hasDynamicPresets) {
                        SettingRow("");
                        if (UIActionButton(L("Open Dynamic FOV"), 136.0f)) {
                            state.activeTab = TAB_MISC;
                            state.miscSubTab = 2;
                        }
                    }
                }
            } else {
                SettingRow(L("FOV (deg)"));
                PushControlWidth();
                presetChanged |= UISlider("##aimFov", &activePreset.fov,
                                          OW::Config::kMinFovDeg, OW::Config::kMaxFovDeg, Number(0, " deg"));
                ImGui::PopItemWidth();
            }

            SettingRow(L("Predict FOV Entry"));
            presetChanged |= UICheckbox("##aimPredictFovEntry", &activePreset.predictFovEntry);
            if (activePreset.predictFovEntry) {
                SettingRow(L("Entry Horizon"));
                PushControlWidth();
                presetChanged |= UISlider("##aimFovEntryHorizon", &activePreset.fovEntryPredictionMs, 0.0f, 250.0f, Number(0, " ms"));
                ImGui::PopItemWidth();

                SettingRow(L("Outside Margin"));
                PushControlWidth();
                presetChanged |= UISlider("##aimFovEntryMargin", &activePreset.fovEntryMaxOutsideDeg, 0.0f, 15.0f, Number(1, " deg"));
                ImGui::PopItemWidth();
            }

            if (selectedHero->heroId == 0 ||
                OW::ActionUsesBallisticPrediction(selectedHero->heroId, activePreset.trigger.action)) {
                presetChanged |= UIPredictionAlgorithmSelect("##aimPredictionAlgorithm",
                    &activePreset.predictionAlgorithm);
            }

            {
                const bool zh = OW::Config::uiLanguage == 1;
                OW::Config::ExtrapolationSettings ext = OW::Config::ReadExtrapolationSettings();
                SettingRow(zh ? "只读运动外推" : "Kinematic Extrapolation");
                bool extEnabled = ext.enabled && ext.mode != OW::Config::kExtrapolationModeOff;
                if (UICheckbox("##aimQuickExtrapolation", &extEnabled)) {
                    ext.enabled = extEnabled;
                    if (extEnabled && ext.mode == OW::Config::kExtrapolationModeOff)
                        ext.mode = OW::Config::kExtrapolationModeAdaptiveKinematic;
                    OW::Config::ApplyExtrapolationSettings(ext);
                }
                ImGui::SameLine();
                const char* modeShort =
                    !extEnabled ? (zh ? "已关闭" : "Off")
                    : ext.mode == OW::Config::kExtrapolationModeSampleAgeOnly ? (zh ? "仅采样年龄" : "SampleAge")
                    : ext.mode == OW::Config::kExtrapolationModeBallisticOnly ? (zh ? "仅滞空弹道" : "Ballistic")
                    : (zh ? "自适应运动学" : "Adaptive");
                if (!extEnabled || ext.mode == OW::Config::kExtrapolationModeSampleAgeOnly) {
                    ImGui::TextDisabled("%s · %s",
                        modeShort,
                        zh ? "详细调参见 设置->配置与界面" : "Tune in Settings->Configuration");
                } else {
                    ImGui::TextDisabled("%s (%.0f ms) · %s",
                        modeShort,
                        ext.pipelineLatencyMs,
                        zh ? "详细调参见 设置->配置与界面" : "Tune in Settings->Configuration");
                }
            }

        }, "Target Switching", [&]() {
            const char* const kTraceLabels[] = { L("Strict"), L("Relaxed"), L("Off") };
            const char* const kUnlockLabels[] = { L("Anytime"), L("On Release"), L("Never") };
            SettingRow(L("Trace Condition"));
            PushControlWidth();
            presetChanged |= UISelect("##aimTrace", &activePreset.traceCondition, kTraceLabels, IM_ARRAYSIZE(kTraceLabels));
            ImGui::PopItemWidth();

            // Retarget hysteresis
            SettingRow(L("Retarget Hysteresis"));
            PushControlWidth();
            presetChanged |= UISlider("##aimStick", &activePreset.stickiness, 0.0f, 100.0f, AtOrAbove("Max", 100, Number(1, " %")));
            ImGui::PopItemWidth();

            // Unlock Condition
            SettingRow(L("Unlock Condition"));
            PushControlWidth();
            presetChanged |= UISelect("##aimUnlock", &activePreset.unlockCondition, kUnlockLabels, IM_ARRAYSIZE(kUnlockLabels));
            ImGui::PopItemWidth();

            // Lock Time
            SettingRow(L("Lock Time"));
            PushControlWidth();
            presetChanged |= UISlider("##aimLockTime", &activePreset.lockTime, 0.0f, 100.0f, Number(0, " ms", 10));
            ImGui::PopItemWidth();

        });

        UIGroupPair("Target Ranking", [&]() {
            const char* const kPriorityLabels[] = { L("Lowest FOV"), L("Lowest HP"), L("Distance"), L("Smart") };
            SettingRow(L("Target Priority"));
            PushControlWidth();
            presetChanged |= UISelect("##aimPriority", &activePreset.priority, kPriorityLabels, IM_ARRAYSIZE(kPriorityLabels));
            ImGui::PopItemWidth();
            presetChanged |= UI::AimPlanEditor::Policy(activePreset, true, false);
        }, "Behavior Tuning", [&]() {
            const bool zh = OW::Config::uiLanguage == 1;
            SettingRow(L("Hitbox Scale"));
            PushControlWidth();
            presetChanged |= UISlider("##aimHitbox", &activePreset.hitbox,
                                      OW::Config::kMinHitboxScalePercent,
                                      OW::Config::kMaxHitboxScalePercent, Number(0, " %"));
            ImGui::PopItemWidth();
            SettingRow(zh ? "目标英雄例外" : "Hero exceptions");
            const float avail = MaxFloat(120.0f, ImGui::GetContentRegionAvail().x - kControlRightPadding);
            if (ImGui::Button(L("Edit hero overrides..."), ImVec2(avail, ControlHeight())))
                ImGui::OpenPopup("##ExceptionEditor");
        });
        ImGui::SetNextWindowSizeConstraints(ImVec2(300,180),ImVec2(ImGui::GetMainViewport()->WorkSize.x-24,ImGui::GetMainViewport()->WorkSize.y-24));
        ImGui::SetNextWindowSize(ImVec2(680,650),ImGuiCond_FirstUseEver);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        const bool exceptionPopupOpen = ImGui::BeginPopup("##ExceptionEditor", ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground);
        ImGui::PopStyleVar(2);
        if (exceptionPopupOpen) {
            const float exScale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
            auto* exDl = ImGui::GetWindowDrawList();
            const ImVec2 exMin = ImGui::GetWindowPos();
            const ImVec2 exMax(exMin.x + ImGui::GetWindowSize().x, exMin.y + ImGui::GetWindowSize().y);
            exDl->PushClipRectFullScreen();
            UI::Apple::DrawSoftShadow(exDl, exMin, exMax, kRadiusPopup * exScale, 2.0f);
            UI::Apple::DrawGlassSurface(exDl, exMin, exMax, kRadiusPopup * exScale,
                                        kColPopoverBg, kColSpecularTop, kColHairlineStrong, 0.0f);
            exDl->PopClipRect();
            presetChanged|=UI::AimPlanEditor::Editor(activePreset);
            ImGui::EndPopup();
        }

        if (!animatingHeight && state.aimAdvanced) {
            const float measured = ImGui::GetCursorPosY() - contentStartY;
            if (measured > 20.0f)
                s_aimAdvMeasuredHeight = measured;
        }
        if (animatingHeight) {
            ImGui::EndChild();
        }
        ImGui::PopStyleVar();
    }

    if (selectedHero->heroId == 0) {
        if (presetChanged) {
            OW::Config::SetSystemAimPreset(activePreset);
            OW::Humanizer::ActiveHumanizerRuntime().SyncFromConfig(false);
        }
    } else {
        if (presetChanged) {
            SetHeroActionPreset(slotKind, selectedHero->heroId, state.aimHeroSegActive, activePreset);
            ApplyHeroActionPresetToGlobals(slotKind, activePreset);
            OW::Humanizer::ActiveHumanizerRuntime().SyncFromConfig(false);
        } else if (slotEnabledChanged &&
                   IsHeroActionSlotEnabled(slotKind, selectedHero->heroId, state.aimHeroSegActive)) {
            ApplyHeroActionPresetToGlobals(slotKind, activePreset);
            OW::Humanizer::ActiveHumanizerRuntime().SyncFromConfig(false);
        }
    }

    ImGui::PopID();
}

// =====================================================================
// UI::TriggerPage
// =====================================================================
