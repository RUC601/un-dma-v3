#include <Windows.h>

#include "Features/UI.hpp"
#include "Features/UiLabels.hpp"
#include "Features/UiValueFormat.hpp"
#include "Features/ghost/GhostController.hpp"
#include "Features/ghost/GhostRuntime.hpp"
#include "Utils/Config.hpp"
#include "output/DeviceCapabilities.hpp"
#include "output/OutputRuntime.hpp"
#include "ui/EditorSupport.hpp"
#include "ui/Search.hpp"
#include "ui/Text.hpp"
#include "ui/Theme.hpp"

#include <imgui.h>
#include <algorithm>
#include <cstdio>

using namespace UI::Theme;
using namespace UI::ValueFormat;

void UI::GhostPage() {
    state.selectedTypeIndex = ClampHeroSelectionIndex(state.selectedTypeIndex);
    const HeroOption* selectedHero = &kHeroOptions[state.selectedTypeIndex];
    const uint64_t heroId = selectedHero->heroId;
    const bool isGlobal = (heroId == 0);
    const bool zh = OW::Config::uiLanguage == OW::Config::kUiLanguageChineseSimplified;

    OW::Config::GhostPreset ghost = isGlobal
        ? OW::Config::GetSystemGhostPreset()
        : OW::Config::GetHeroGhostPresetOrDefault(heroId);
    const bool hasHeroOverride = !isGlobal && OW::Config::HasHeroGhostPreset(heroId);

    const auto runtimeSnap = V2::Output::ActiveRuntimeSnapshot();
    const auto deviceInfo = V2::Output::Describe(runtimeSnap.descriptor);
    const auto ghostTier = OW::Ghost::ResolveGhostHardwareTier(deviceInfo);

    bool changed = false;
    bool resetToGlobal = false;

    ImGui::PushID(isGlobal ? "GhostGlobal" : "GhostHero");
    ImGui::PushID(static_cast<int>(heroId & 0xFFFFFFFFull));

    UIGroupPair(zh ? "幽灵激活与硬件" : "Ghost Activation", [&]() {
        UI::Search::Anchor("Ghost Activation");

        const char* statusText = nullptr;
        ImVec4 statusColor(0.70f, 0.74f, 0.80f, 1.0f);
        switch (ghostTier) {
        case OW::Ghost::GhostHardwareTier::HardwareAxisScale:
            statusText = zh ? "Tier 1 MCU 原生方向轴缩放就绪" : "Tier 1 Hardware Axis Scale Ready";
            statusColor = ImVec4(0.30f, 0.92f, 0.52f, 1.0f);
            break;
        case OW::Ghost::GhostHardwareTier::Passthrough1kHz:
            statusText = zh ? "1kHz 硬件透传就绪" : "1kHz Passthrough Ready";
            statusColor = ImVec4(0.30f, 0.92f, 0.52f, 1.0f);
            break;
        case OW::Ghost::GhostHardwareTier::Unsupported:
        default:
            statusText = zh ? "当前输出设备不支持幽灵轴缩放" : "Unsupported on current device";
            statusColor = ImVec4(0.95f, 0.62f, 0.25f, 1.0f);
            break;
        }

        SettingRow(zh ? "硬件状态" : "Hardware Status");
        ImGui::AlignTextToFramePadding();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(statusColor, "%s (%s)", statusText, deviceInfo.name);
        ImGui::PopTextWrapPos();
        SettingTooltip(zh
            ? "幽灵仅在支持 axisMask + physicalMotionStream（如 Ferrum / KMBox Net）或 Tier 1 hardwareAxisScale 的硬件上运行；不支持的设备自动安全禁用，绝不强锁轴。"
            : "Ghost requires axisMask + physicalMotionStream (e.g. Ferrum / KMBox Net) or Tier 1 hardwareAxisScale. Unsupported devices stay fail-safe disabled.");

        SettingRow(zh ? "启用幽灵" : "Enable Ghost");
        UI::Search::Anchor("Enable Ghost");
        changed |= UICheckbox("##ghostEnabled", &ghost.enabled);
        SettingTooltip(zh
            ? "准心经过目标 3D 胶囊体包络时被动压缩物理鼠标输出（纯降敏，0 主动拉枪，0 反向脉冲）；与 Trigger 并行协同，对 Aim / 技能 / 序列自动 1 帧让路。"
            : "Passively compresses physical mouse motion inside target 3D capsule envelopes (zero active pull, zero reverse pulses). Runs in parallel with Trigger and yields in 1 frame to Aim / Skills / Sequences.");

        SettingRow("Mode");
        PushControlWidth();
        if (UISelect("##ghostMode", &ghost.mode,
                     OW::Labels::kTriggerbotModes, OW::Labels::TriggerbotModeCount())) {
            if (ghost.mode == 2)
                ghost.key = OW::Labels::kAimActivationKeyNoneIndex;
            changed = true;
        }
        ImGui::PopItemWidth();
        SettingTooltip(zh
            ? "按住：按住热键期间开启 1kHz 透传零切锁延迟；切换/常驻：空地原生直通，准心进外圈自动锁轴降敏，离圈 180 ms 后自动解锁。"
            : "Hold: locks 1kHz passthrough while held for zero lock-switch latency. Toggle/Always: native passthrough in open space, locks on entering outer envelope and unlocks 180 ms after exit.");

        SettingRow("Activation Key");
        PushControlWidth();
        const bool ghostAlways = (ghost.mode == 2);
        if (ghostAlways) {
            ghost.key = OW::Labels::kAimActivationKeyNoneIndex;
            ImGui::BeginDisabled();
        }
        changed |= UIKeyBinding("##ghostKey", &ghost.key, KeyBindingStorage::AimActivationIndex);
        if (ghostAlways)
            ImGui::EndDisabled();
        ImGui::PopItemWidth();

        if (!isGlobal) {
            SettingRow(zh ? "配置来源" : "Override Scope");
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", hasHeroOverride
                ? (zh ? "当前英雄独立覆盖" : "Hero-specific override")
                : (zh ? "继承全局 (All) 默认" : "Inheriting Global (All)"));
            if (hasHeroOverride) {
                ImGui::SameLine();
                if (ImGui::SmallButton(zh ? "恢复继承全局##ghostReset" : "Reset to Global##ghostReset")) {
                    resetToGlobal = true;
                }
            }
        }
    }, zh ? "灵敏度压缩曲线" : "Sensitivity Compression", [&]() {
        UI::Search::Anchor("Sensitivity Compression");
        ImGui::BeginDisabled(ghostTier == OW::Ghost::GhostHardwareTier::Unsupported);

        SettingRow(zh ? "水平最低倍率 (Yaw)" : "Min Yaw Gain");
        UI::Search::Anchor("Min Yaw Gain");
        PushControlWidth();
        changed |= UISlider("##ghostMinYawGain", &ghost.minYawGain, 0.20f, 1.00f, Number(2, "x"));
        ImGui::PopItemWidth();

        SettingRow(zh ? "垂直最低倍率 (Pitch)" : "Min Pitch Gain");
        UI::Search::Anchor("Min Pitch Gain");
        PushControlWidth();
        changed |= UISlider("##ghostMinPitchGain", &ghost.minPitchGain, 0.20f, 1.00f, Number(2, "x"));
        ImGui::PopItemWidth();

        SettingRow(zh ? "内核满降敏半径" : "Inner Envelope Scale");
        UI::Search::Anchor("Inner Envelope Scale");
        PushControlWidth();
        if (UISlider("##ghostInnerScale", &ghost.innerRadiusScale, 0.50f, 1.50f, Number(2, "x R"))) {
            if (ghost.outerRadiusScale < ghost.innerRadiusScale + 0.20f)
                ghost.outerRadiusScale = std::clamp(ghost.innerRadiusScale + 0.20f, 1.20f, 4.00f);
            changed = true;
        }
        ImGui::PopItemWidth();

        SettingRow(zh ? "外围过渡半径" : "Outer Envelope Scale");
        UI::Search::Anchor("Outer Envelope Scale");
        PushControlWidth();
        if (UISlider("##ghostOuterScale", &ghost.outerRadiusScale, 1.20f, 4.00f, Number(2, "x R"))) {
            if (ghost.outerRadiusScale < ghost.innerRadiusScale + 0.20f)
                ghost.innerRadiusScale = std::clamp(ghost.outerRadiusScale - 0.20f, 0.50f, 1.50f);
            changed = true;
        }
        ImGui::PopItemWidth();

        SettingRow(zh ? "进靶增益半衰期" : "Gain Enter Smooth");
        PushControlWidth();
        changed |= UISlider("##ghostEnterSmooth", &ghost.gainSmoothEnterMs, 2.0f, 60.0f, Number(0, " ms"));
        ImGui::PopItemWidth();

        SettingRow(zh ? "离靶回权半衰期" : "Gain Exit Smooth");
        PushControlWidth();
        changed |= UISlider("##ghostExitSmooth", &ghost.gainSmoothExitMs, 5.0f, 100.0f, Number(0, " ms"));
        ImGui::PopItemWidth();

        SettingRow(zh ? "高速逃逸起始角速" : "Velocity Escape Start");
        UI::Search::Anchor("Velocity Escape Start");
        PushControlWidth();
        if (UISlider("##ghostEscapeStart", &ghost.escapeSpeedStartDeg, 0.0f, 900.0f,
                     AtOrBelow(zh ? "关闭" : "Off", 0, Number(0, " deg/s")))) {
            if (ghost.escapeSpeedStartDeg > 0.0f) {
                ghost.escapeSpeedStartDeg = (std::max)(80.0f, ghost.escapeSpeedStartDeg);
                if (ghost.escapeSpeedFullDeg < ghost.escapeSpeedStartDeg + 40.0f)
                    ghost.escapeSpeedFullDeg = (std::min)(1200.0f, ghost.escapeSpeedStartDeg + 40.0f);
            }
            changed = true;
        }
        ImGui::PopItemWidth();

        if (ghost.escapeSpeedStartDeg > 0.0f) {
            SettingRow(zh ? "高速逃逸完全释放" : "Velocity Escape Full");
            PushControlWidth();
            changed |= UISlider("##ghostEscapeFull", &ghost.escapeSpeedFullDeg,
                                (std::min)(1160.0f, ghost.escapeSpeedStartDeg + 40.0f),
                                1200.0f, Number(0, " deg/s"));
            ImGui::PopItemWidth();
        }

        SettingRow(zh ? "低速微调松绑倍率" : "Low-Speed Micro Release");
        UI::Search::Anchor("Low-Speed Micro Release");
        PushControlWidth();
        if (UISlider("##ghostLowSpeedGain", &ghost.lowSpeedReleaseGain, 0.0f, 1.00f,
                     AtOrBelow(zh ? "关闭" : "Off", 0, Number(2, "x")))) {
            if (ghost.lowSpeedReleaseGain > 0.0f && ghost.lowSpeedReleaseGain < 0.50f)
                ghost.lowSpeedReleaseGain = 0.50f;
            changed = true;
        }
        ImGui::PopItemWidth();
        SettingTooltip(zh
            ? "准心已在 hitbox 内且手速极慢（精细微调）时温和回升倍率，避免低速发粘；中速扫靶仍保持完整降敏刹车。"
            : "Gently relaxes slowdown during very slow micro-adjustments inside the hitbox while preserving full braking on medium sweeps.");

        if (ghost.lowSpeedReleaseGain > 0.0f) {
            SettingRow(zh ? "微调松绑角速阈值" : "Micro Release Cutoff");
            UI::Search::Anchor("Micro Release Cutoff");
            PushControlWidth();
            changed |= UISlider("##ghostLowSpeedCutoff", &ghost.lowSpeedCutoffDeg, 5.0f, 80.0f, Number(0, " deg/s"));
            ImGui::PopItemWidth();
        }

        SettingRow(zh ? "离靶方向放行倍率" : "Exit Direction Release");
        UI::Search::Anchor("Exit Direction Release");
        PushControlWidth();
        if (UISlider("##ghostExitDirGain", &ghost.exitDirectionGain, 0.0f, 1.00f,
                     AtOrBelow(zh ? "各向同性" : "Isotropic", 0, Number(2, "x")))) {
            if (ghost.exitDirectionGain > 0.0f && ghost.exitDirectionGain < 0.50f)
                ghost.exitDirectionGain = 0.50f;
            changed = true;
        }
        ImGui::PopItemWidth();
        SettingTooltip(zh
            ? "0 = 各向同性（完全等价降低灵敏度）；设为 0.50x-1.00x 时，明确往远离目标方向拉动鼠标将自动放宽阻力。"
            : "0 = isotropic slowdown; setting 0.50x-1.00x relaxes resistance when pulling away from the target.");

        ImGui::EndDisabled();
    });

    UIGroupPair(zh ? "幽灵目标过滤" : "Ghost Target Filter", [&]() {
        UI::Search::Anchor("Ghost Target Filter");

        SettingRow("Skeleton");
        PushControlWidth();
        changed |= UISkeletonBoneMultiSelect("##ghostSkeleton", &ghost.boneMask);
        ImGui::PopItemWidth();

        SettingRow("Target Team");
        PushControlWidth();
        changed |= UISelect("##ghostTeam", &ghost.targetTeam, kTeam, IM_ARRAYSIZE(kTeam));
        ImGui::PopItemWidth();

        SettingRow(L("Visibility"));
        PushControlWidth();
        static const char* const kVisibility[] = { "Visible Only", "All" };
        int visibility = ghost.ignoreInvisible ? 0 : 1;
        if (UISelect("##ghostVisibility", &visibility, kVisibility, IM_ARRAYSIZE(kVisibility))) {
            ghost.ignoreInvisible = (visibility == 0);
            changed = true;
        }
        ImGui::PopItemWidth();

        SettingRow(L("Protection filter"));
        changed |= UICheckbox("##ghostTargetableFilter", &ghost.requireTargetable);

        SettingRow("Max Distance");
        PushControlWidth();
        changed |= UISlider("##ghostMaxDist", &ghost.maxDistance, 5.0f, 250.0f, Number(0, " m"));
        ImGui::PopItemWidth();

        SettingRow("Detection Scale");
        PushControlWidth();
        changed |= UISlider("##ghostDetectionScale", &ghost.detectionScale, 50.0f, 200.0f, Number(0, " %"));
        ImGui::PopItemWidth();
    }, zh ? "运行与协同状态" : "Runtime & Arbitration", [&]() {
        const auto& rt = OW::Ghost::ActiveGhostRuntime();
        const bool liveLocked = rt.IsLocked();
        const float liveYaw = rt.LastYawGain();
        const float livePitch = rt.LastPitchGain();

        SettingRow(zh ? "实时轴锁状态" : "Live Lock State");
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(
            liveLocked ? ImVec4(0.30f, 0.92f, 0.52f, 1.0f) : ImVec4(0.65f, 0.70f, 0.78f, 1.0f),
            "%s",
            liveLocked ? (zh ? "1kHz 降敏透传中" : "1kHz Scaled Passthrough")
                       : (zh ? "原生直通 (未锁轴)" : "Native Passthrough (Idle)"));

        SettingRow(zh ? "当前实时倍率" : "Live Gain (X / Y)");
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%.2fx / %.2fx", liveYaw, livePitch);

        ImGui::Spacing();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", zh
            ? "协同规则：幽灵与纯扳机可并行工作（过头降敏 + 精准击发）；当瞄准、英雄技能、序列或菜单激活时，幽灵在 1 帧内自动释放硬件轴锁，绝不抢轴。"
            : "Arbitration: Ghost runs in parallel with pure Trigger, and releases hardware axis masks within 1 frame whenever Aim, Hero Skills, Sequences, or the menu activate.");
        ImGui::PopTextWrapPos();
    });

    if (resetToGlobal) {
        OW::Config::ClearHeroGhostPreset(heroId);
    } else if (changed) {
        if (isGlobal)
            OW::Config::SetSystemGhostPreset(ghost);
        else
            OW::Config::SetHeroGhostPreset(heroId, ghost);
    }

    ImGui::PopID();
    ImGui::PopID();
}
