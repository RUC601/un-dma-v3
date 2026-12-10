#include <Windows.h>
#include <shellapi.h>

#include "Features/UI.hpp"
#include "ui/WorkspaceShell.hpp"
#include "ui/SlotSelector.hpp"
#include "ui/Text.hpp"
#include "ui/Theme.hpp"
#include "config/UiPreferences.hpp"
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
#include "ui/AimPlanEditor.hpp"
#include "ui/Search.hpp"
using namespace UI::Theme;

void UI::TriggerPage() {
    state.selectedTypeIndex = ClampHeroSelectionIndex(state.selectedTypeIndex);
    const HeroOption* selectedHero = &kHeroOptions[state.selectedTypeIndex];
    constexpr ActionSlotKind slotKind = ActionSlotKind::Trigger;

    const int previousSlot = state.triggerHeroSegActive;
    const bool slotSelectorChanged = UIActionSlotSelector(slotKind, selectedHero->heroId);
    state.triggerHeroSegActive = ActiveHeroPresetSlotIndex(slotKind);
    if (slotSelectorChanged || previousSlot != state.triggerHeroSegActive)
        ApplySelectedTypePreset();

    bool presetChanged = false;
    bool slotEnabledChanged = false;
    OW::Config::HeroPreset activePreset{};

    auto refreshActivePreset = [&]() {
        state.selectedTypeIndex = ClampHeroSelectionIndex(state.selectedTypeIndex);
        selectedHero = &kHeroOptions[state.selectedTypeIndex];
        const bool isGlobal = selectedHero->heroId == 0;
        activePreset = isGlobal
            ? OW::Config::GetSystemHeroPreset()
            : GetHeroActionPresetOrDefault(slotKind, selectedHero->heroId, state.triggerHeroSegActive);
    };
    refreshActivePreset();

    PushHeroActionSlotControlId(slotKind, selectedHero->heroId, state.triggerHeroSegActive);

    UIGroupPair("Trigger Slot", [&]() {
        // The outer Trigger Slot switch is the only enable state for hero slots.
        bool triggerEnabled = selectedHero->heroId == 0
            ? activePreset.trigger.enabled
            : IsHeroActionSlotEnabled(slotKind, selectedHero->heroId, state.triggerHeroSegActive);
        SettingRow("Enable Trigger");
        if (UICheckbox("##triggerEnabled", &triggerEnabled)) {
            activePreset.trigger.enabled = triggerEnabled;
            if (selectedHero->heroId != 0)
                OW::Config::SetHeroTriggerSlotEnabled(selectedHero->heroId, state.triggerHeroSegActive, triggerEnabled);
            presetChanged = slotEnabledChanged = true;
        }
        SettingRow("Action");
        PushControlWidth();
        presetChanged |= UIAttackActionSelect("##triggerSlotAction", &activePreset.trigger.action, selectedHero->heroId);
        ImGui::PopItemWidth();

        SettingRow("Mode");
        PushControlWidth();
        if (UISelect("##triggerSlotMode", &activePreset.trigger.mode,
                     OW::Labels::kTriggerbotModes, OW::Labels::TriggerbotModeCount())) {
            if (activePreset.trigger.mode == 2)
                activePreset.trigger.key = OW::Labels::kAimActivationKeyNoneIndex;
            presetChanged = true;
        }
        ImGui::PopItemWidth();

        SettingRow("Activation Key");
        PushControlWidth();
        const bool triggerAlways = activePreset.trigger.mode == 2;
        if (triggerAlways) {
            activePreset.trigger.key = OW::Labels::kAimActivationKeyNoneIndex;
            ImGui::BeginDisabled();
        }
        presetChanged |= UIKeyBinding("##triggerSlotKey", &activePreset.trigger.key,
                                      KeyBindingStorage::AimActivationIndex);
        if (triggerAlways)
            ImGui::EndDisabled();
        ImGui::PopItemWidth();
    }, "Trigger Conditions", [&]() {
        SettingRow("Shot Interval");
        PushControlWidth();
        presetChanged |= UISlider("##triggerSlotInterval", &activePreset.trigger.shotInterval,
                                  0.0f, 100.0f, AtOrBelow("Auto", 0, Number(0, " ms", 5)));
        ImGui::PopItemWidth();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("0 uses trigger_cycle_interval_ms for the current WeaponSpec. A non-zero value remains the manual override."));

        SettingRow("Disable During Reload");
        presetChanged |= UICheckbox(
            "##triggerSlotDisableWhileReloading",
            &activePreset.trigger.disableWhileReloading);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("Skip this Trigger Slot while the local hero is reloading."));

        SettingRow("Skeleton");
        PushControlWidth();
        presetChanged |= UISkeletonBoneMultiSelect(
            "##triggerSlotSkeleton",
            &activePreset.trigger.boneMask);
        ImGui::PopItemWidth();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("Choose All or combine groups, for example Head + Feet."));

        if (selectedHero->heroId == 0 ||
            OW::HeroSupportsWeaponCharge(selectedHero->heroId, activePreset.trigger.action)) {
            const bool zh = OW::Config::uiLanguage == 1;
            const float chargeCap = OW::WeaponChargeSliderMax(selectedHero->heroId);
            SettingRow(zh ? "蓄力限制" : "Charge Aware");
            presetChanged |= UICheckbox("##triggerSlotChargeAware", &activePreset.trigger.chargeAware);
            if (activePreset.trigger.chargeAware) {
                activePreset.trigger.minCharge = std::clamp(activePreset.trigger.minCharge, 0.0f, chargeCap);
                activePreset.trigger.maxCharge = std::clamp(activePreset.trigger.maxCharge, activePreset.trigger.minCharge, chargeCap);

                SettingRow(zh ? "最低蓄力" : "Min Charge");
                PushControlWidth();
                if (UISlider("##triggerSlotMinCharge", &activePreset.trigger.minCharge, 0.0f, chargeCap,
                             AtOrBelow(zh ? "不限" : "Off", 0, Number(0, " %")))) {
                    if (activePreset.trigger.maxCharge < activePreset.trigger.minCharge)
                        activePreset.trigger.maxCharge = activePreset.trigger.minCharge;
                    presetChanged = true;
                }
                ImGui::PopItemWidth();

                SettingRow(zh ? "最高蓄力" : "Max Charge");
                PushControlWidth();
                if (UISlider("##triggerSlotMaxCharge", &activePreset.trigger.maxCharge, 0.0f, chargeCap,
                             AtOrAbove(zh ? "不限" : "Max", chargeCap, Number(0, " %")))) {
                    if (activePreset.trigger.maxCharge < activePreset.trigger.minCharge)
                        activePreset.trigger.minCharge = activePreset.trigger.maxCharge;
                    presetChanged = true;
                }
                ImGui::PopItemWidth();

                if (selectedHero->heroId != 0) {
                    const OW::c_entity localSnap = OW::TargetingDetail::SnapshotLocalEntity();
                    if (localSnap.HeroID == selectedHero->heroId) {
                        const float liveCharge = OW::ReadWeaponChargePercent(localSnap, activePreset.trigger.action);
                        SettingRow(zh ? "当前蓄力" : "Live Charge");
                        ImGui::AlignTextToFramePadding();
                        if (liveCharge >= 0.0f) {
                            ImGui::TextColored(ImVec4(0.32f, 0.92f, 0.56f, 1.0f), "%.0f %%", liveCharge);
                        } else {
                            ImGui::TextDisabled("%s", zh ? "待读取" : "N/A");
                        }
                    }
                }
            }
        }
    });

    UIGroupPair("Target Filter", [&]() {
        SettingRow("Target Team");
        PushControlWidth();
        presetChanged |= UISelect("##triggerSlotTeam", &activePreset.targetTeam,
                                  kTeam, IM_ARRAYSIZE(kTeam));
        ImGui::PopItemWidth();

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
        if(ImGui::IsItemHovered())ImGui::SetTooltip("%s",L("Existing protection signals; full targetability pending validation."));
        SettingRow(L("Visibility"));
        PushControlWidth();
        static const char* const kVisibility[] = { "Visible Only", "All" };
        int visibility = activePreset.trigger.ignoreInvisible ? 0 : 1;
        if (UISelect("##triggerSlotVisibility", &visibility, kVisibility, IM_ARRAYSIZE(kVisibility))) {
            activePreset.trigger.ignoreInvisible = visibility == 0;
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
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.64f, 0.25f, 1.0f));
                    ImGui::TextWrapped("%s", captureMessage);
                    ImGui::PopStyleColor();
                }
            }
            if (visMode != static_cast<int>(UI::Preferences::VisibilityMode::Vision)) {
                SettingRow(L("Barrier policy"));
                const char* barrierPolicies[] = { L("Ignore barrier"), L("Wait barrier drop") };
                activePreset.barrierPolicy = static_cast<int>(OW::ClampBarrierPolicy(activePreset.barrierPolicy));
                PushControlWidth();
                presetChanged |= UISelect("##triggerBarrierPolicy", &activePreset.barrierPolicy,
                                          barrierPolicies, IM_ARRAYSIZE(barrierPolicies));
                ImGui::PopItemWidth();
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", L("Wait barrier drop holds Trigger on targets behind enemy barriers (sphere + oriented shield geometry, plus engine barrier ray when available)."));
            }
        }

        SettingRow("Fast Target Limit");
        PushControlWidth();
        presetChanged |= UISlider("##triggerMaxTargetSpeed", &activePreset.maxTargetSpeedMps,
                                  0.0f, 100.0f, AtOrBelow("Unlimited", 0, Number(1, " m/s")));
        ImGui::PopItemWidth();
    }, "Target preference", [&]() {
        presetChanged |= UI::AimPlanEditor::Policy(activePreset, false);
    });

    {
        const bool zh = OW::Config::uiLanguage == 1;
        auto& trg = activePreset.trigger;

        UIGroupPair(zh ? "触发节奏与意图" : "Trigger Timing & Intent", [&]() {
            UI::Search::Anchor("Trigger Timing & Intent");

            SettingRow(zh ? "最小触发延迟" : "Trigger Delay Min");
            UI::Search::Anchor("Trigger Delay Min");
            PushControlWidth();
            if (UISlider("##triggerDelayMin", &trg.delayMinMs, 0.0f, 200.0f,
                         AtOrBelow(zh ? "即时" : "Instant", 0, Number(0, " ms")))) {
                if (trg.delayMaxMs < trg.delayMinMs)
                    trg.delayMaxMs = trg.delayMinMs;
                presetChanged = true;
            }
            ImGui::PopItemWidth();
            SettingTooltip(zh
                ? "独立触发前延迟下限（0 ms 即时击发，无隐藏反应门控）。到期时用最新帧二次射线重验同一目标。"
                : "Independent pre-fire delay lower bound (0 ms fires immediately). Re-verifies the same target on the freshest frame at expiry.");

            SettingRow(zh ? "最大触发延迟" : "Trigger Delay Max");
            UI::Search::Anchor("Trigger Delay Max");
            PushControlWidth();
            if (UISlider("##triggerDelayMax", &trg.delayMaxMs, 0.0f, 200.0f,
                         AtOrBelow(zh ? "即时" : "Instant", 0, Number(0, " ms")))) {
                if (trg.delayMinMs > trg.delayMaxMs)
                    trg.delayMinMs = trg.delayMaxMs;
                presetChanged = true;
            }
            ImGui::PopItemWidth();

            SettingRow(zh ? "点击兜底脉宽" : "Click Hold Fallback");
            UI::Search::Anchor("Click Hold Fallback");
            PushControlWidth();
            presetChanged |= UISlider("##triggerClickHoldMax", &trg.clickHoldMaxMs,
                                      16.0f, 80.0f, Number(0, " ms"));
            ImGui::PopItemWidth();
            SettingTooltip(zh
                ? "非阻塞按键兜底时长（默认 36 ms，覆盖 OW2 两个 62.5Hz tick 防丢枪）。"
                : "Non-blocking fallback fire-button hold width (default 36 ms covers two OW2 62.5Hz ticks).");

            SettingRow(zh ? "确认击发提前松键" : "Early Release on Shot");
            UI::Search::Anchor("Early Release on Shot");
            presetChanged |= UICheckbox("##triggerEarlyRelease", &trg.releaseOnShotConfirmed);
            SettingTooltip(zh
                ? "缓存弹药下降确认开火后立即释放击发键（0 DMA）；弹药遥测不可用时自动按兜底脉宽释放。"
                : "Releases the fire button immediately once cached ammo drops confirming the shot (0 DMA).");

            SettingRow(zh ? "意图等头" : "Head-Intent Defer");
            UI::Search::Anchor("Head-Intent Defer");
            presetChanged |= UICheckbox("##triggerHeadIntentDefer", &trg.headIntentDeferEnabled);
            SettingTooltip(zh
                ? "同时勾选头与身体且先扫到身体时，若检测到人手正明显朝可见头部移动，则短暂暂缓等待爆头；稳在身体或超时立即打身。"
                : "When Head + body bones are both enabled and a body bone hits first while your hand moves directly toward the visible head, briefly defers for a headshot.");

            if (trg.headIntentDeferEnabled) {
                SettingRow(zh ? "等头最大窗口" : "Head Wait Limit");
                PushControlWidth();
                presetChanged |= UISlider("##triggerHeadWaitMs", &trg.headIntentMaxWaitMs,
                                          15.0f, 70.0f, Number(0, " ms"));
                ImGui::PopItemWidth();
            }

            SettingRow(zh ? "高速转身防误触" : "Max Sweep Speed Gate");
            UI::Search::Anchor("Max Sweep Speed Gate");
            presetChanged |= UICheckbox("##triggerMaxSweepGate", &trg.maxSweepSpeedGateEnabled);
            SettingTooltip(zh
                ? "大幅度快速转身（角速度超过阈值）路过敌人时跳过击发，避免暴露位置或浪费子弹。"
                : "Suppresses accidental shots while whipping the camera past a target above the angular speed threshold.");

            if (trg.maxSweepSpeedGateEnabled) {
                SettingRow(zh ? "最大横扫角速度" : "Max Sweep Speed");
                PushControlWidth();
                presetChanged |= UISlider("##triggerMaxSweepSpeed", &trg.maxSweepSpeedDegPerSec,
                                          100.0f, 1000.0f, Number(0, " deg/s"));
                ImGui::PopItemWidth();
            }
        }, zh ? "范围与检测" : "Range & Target", [&]() {
            SettingRow("Detection Scale");
            PushControlWidth();
            presetChanged |= UISlider("##triggerSlotHitboxMain", &activePreset.hitbox,
                                      OW::Config::kMinHitboxScalePercent,
                                      OW::Config::kMaxHitboxScalePercent, Number(0, " %"));
            ImGui::PopItemWidth();
            if (selectedHero->heroId == 0 ||
                OW::ActionUsesBallisticPrediction(selectedHero->heroId, activePreset.trigger.action)) {
                presetChanged |= UIPredictionAlgorithmSelect("##triggerPredictionAlgorithmMain",
                    &activePreset.predictionAlgorithm);
            }
        });
    }

    if (selectedHero->heroId == 0) {
        if (presetChanged)
            OW::Config::SetSystemTriggerPreset(activePreset);
    } else {
        if (presetChanged) {
            SetHeroActionPreset(slotKind, selectedHero->heroId, state.triggerHeroSegActive, activePreset);
            ApplyHeroActionPresetToGlobals(slotKind, activePreset);
        } else if (slotEnabledChanged &&
                   IsHeroActionSlotEnabled(slotKind, selectedHero->heroId, state.triggerHeroSegActive)) {
            ApplyHeroActionPresetToGlobals(slotKind, activePreset);
        }
    }

    ImGui::PopID();
}
