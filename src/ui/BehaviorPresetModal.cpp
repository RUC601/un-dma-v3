#include "ui/BehaviorPresetModal.hpp"

#include "ui/AimPlanEditor.hpp"
#include "ui/EditorSupport.hpp"
#include "ui/Theme.hpp"
#include "config/UiPreferences.hpp"
#include "Features/humanizer/HumanizerRuntime.hpp"
#include "output/DeviceCapabilities.hpp"
#include "output/OutputRuntime.hpp"
#include "Utils/Config.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace UI {
namespace {

using namespace OW::Remake;
using namespace UI::Theme;

bool BehaviorAllowed(BehaviorKind kind, uint32_t mask) noexcept {
    if (mask == 0u)
        return true;
    const uint32_t bit = 1u << static_cast<uint32_t>(kind);
    return (mask & bit) != 0u;
}

const char* BehaviorLabel(BehaviorKind kind, bool zh) noexcept {
    switch (kind) {
    case BehaviorKind::Tracking:        return zh ? "跟枪 (Tracking)" : "Tracking";
    case BehaviorKind::Flick:           return zh ? "甩枪 (Flick)" : "Flick";
    case BehaviorKind::Flick2nd:        return zh ? "两段修头 (Flick2nd)" : "Flick2nd";
    case BehaviorKind::MagneticTrigger: return zh ? "磁吸扳机 (Magnetic)" : "MagneticTrigger";
    default:                            return zh ? "跟枪 (Tracking)" : "Tracking";
    }
}

const char* BehaviorBadgeShort(BehaviorKind kind, bool zh) noexcept {
    switch (kind) {
    case BehaviorKind::Tracking:        return zh ? "跟枪" : "Track";
    case BehaviorKind::Flick:           return zh ? "甩枪" : "Flick";
    case BehaviorKind::Flick2nd:        return zh ? "两段" : "Flick2nd";
    case BehaviorKind::MagneticTrigger: return zh ? "磁吸" : "Magnetic";
    default:                            return zh ? "跟枪" : "Track";
    }
}

const char* PlannerBadgeShort(TrajectoryPlannerKind kind, bool zh) noexcept {
    switch (kind) {
    case TrajectoryPlannerKind::HybridPid:      return "HybridPID";
    case TrajectoryPlannerKind::ResponseCurve:  return zh ? "响应曲线" : "Curve";
    case TrajectoryPlannerKind::Bezier:         return "Bezier";
    case TrajectoryPlannerKind::AbCurvesNeural: return "ABC Neural";
    default:                                    return "HybridPID";
    }
}

const char* RendererBadgeShort(OutputRendererKind kind) noexcept {
    switch (kind) {
    case OutputRendererKind::Direct300HzQ16:  return "300Hz Q16";
    case OutputRendererKind::AbCurves1kHzGru: return "1kHz GRU";
    default:                                  return "300Hz Q16";
    }
}

const char* FirePolicyLabel(int policy, bool zh) noexcept {
    switch (OW::ClampFirePolicy(policy)) {
    case OW::FirePolicyType::ManualOnly:        return zh ? "手动开火" : "Manual";
    case OW::FirePolicyType::TrackingWithHold:  return zh ? "按住跟枪" : "Tracking With Hold";
    case OW::FirePolicyType::SingleShot:        return zh ? "单发击发" : "Single Shot";
    case OW::FirePolicyType::ReleaseAfterDelay: return zh ? "延迟释放" : "Release After Delay";
    case OW::FirePolicyType::TimedBurst:        return zh ? "定时连发" : "Timed Burst";
    case OW::FirePolicyType::ChargeRelease:     return zh ? "蓄力释放" : "Charge Release";
    case OW::FirePolicyType::KeepFiring:        return zh ? "持续开火" : "Keep Firing";
    default:                                    return zh ? "手动开火" : "Manual";
    }
}

std::string FormatMotionAxesShort(const BehaviorPreset& p, bool zh) {
    std::string out = PlannerBadgeShort(p.planner, zh);
    out += " + ";
    out += RendererBadgeShort(p.renderer);
    if (p.UsesStaticTakeover())
        out += " + Static";
    return out;
}

std::string FormatInlineBadge(const BehaviorPreset& p, bool zh) {
    return p.name + "  [" + BehaviorBadgeShort(p.behavior, zh) + " | " + FormatMotionAxesShort(p, zh) + "]";
}

bool MatchesSearch(const BehaviorPreset& p, const char* query, bool zh) {
    if (!query || !query[0])
        return true;
    if (ImStristr(p.name.c_str(), nullptr, query, nullptr))
        return true;
    if (ImStristr(BehaviorKindName(p.behavior), nullptr, query, nullptr))
        return true;
    if (ImStristr(BehaviorLabel(p.behavior, zh), nullptr, query, nullptr))
        return true;
    if (ImStristr(EngagementGateName(p.engagementGate), nullptr, query, nullptr))
        return true;
    if (ImStristr(TrajectoryPlannerName(p.planner), nullptr, query, nullptr))
        return true;
    if (ImStristr(PlannerBadgeShort(p.planner, zh), nullptr, query, nullptr))
        return true;
    if (ImStristr(OutputRendererName(p.renderer), nullptr, query, nullptr))
        return true;
    if (ImStristr(RendererBadgeShort(p.renderer), nullptr, query, nullptr))
        return true;
    return false;
}

struct WorkbenchModalState {
    ImGuiID ownerModalId = 0;
    int editingPresetId = -1;
    BehaviorPreset draft{};
    bool dirty = false;
    char nameBuf[64] = {};
    char searchBuf[64] = {};
    std::string feedback;
    bool feedbackIsError = false;
    uint64_t lastConfigGeneration = 0;

    void LoadPreset(int presetId) {
        const BehaviorPreset* found = OW::Config::FindBehaviorPreset(presetId);
        if (!found) {
            const auto& all = OW::Config::Read_behaviorPresets();
            found = all.empty() ? nullptr : &all.front();
        }
        if (found) {
            editingPresetId = found->id;
            draft = *found;
        } else {
            const auto builtIns = MakeBuiltInBehaviorPresets();
            editingPresetId = builtIns.front().id;
            draft = builtIns.front();
        }
        NormalizeBehaviorPreset(draft);
        CopyPresetNameToBuffer(draft.name, nameBuf);
        dirty = false;
    }

    void RefreshDirtyFlag() {
        const BehaviorPreset* stored = OW::Config::FindBehaviorPreset(editingPresetId);
        if (!stored) {
            dirty = true;
            return;
        }
        BehaviorPreset normalizedDraft = draft;
        NormalizeBehaviorPreset(normalizedDraft);
        BehaviorPreset normalizedStored = *stored;
        NormalizeBehaviorPreset(normalizedStored);
        dirty = !(normalizedDraft == normalizedStored);
    }
};

WorkbenchModalState& ModalState() {
    static WorkbenchModalState s_state;
    return s_state;
}

bool DrawFloatRow(const char* label, const char* id, float& value, float minVal, float maxVal,
                  const Spec& fmt) {
    SettingRow(label);
    PushControlWidth();
    const bool changed = UISlider(id, &value, minVal, maxVal, fmt);
    ImGui::PopItemWidth();
    return changed;
}

bool DrawSectionSemanticsAndFire(BehaviorPreset& draft, bool zh) {
    bool changed = false;

    const char* behaviorItems[] = {
        BehaviorLabel(BehaviorKind::Tracking, zh),
        BehaviorLabel(BehaviorKind::Flick, zh),
        BehaviorLabel(BehaviorKind::Flick2nd, zh),
        BehaviorLabel(BehaviorKind::MagneticTrigger, zh)
    };
    int behaviorIdx = static_cast<int>(draft.behavior);
    SettingRow(zh ? "行为语义" : "Behavior Kind");
    PushControlWidth();
    if (UISelect("##wbBehaviorKind", &behaviorIdx, behaviorItems, IM_ARRAYSIZE(behaviorItems), false)) {
        draft.behavior = ClampBehaviorKind(behaviorIdx);
        if (draft.behavior == BehaviorKind::Tracking) {
            draft.releaseToFire = false;
            draft.autoCharge = false;
        }
        changed = true;
    }
    ImGui::PopItemWidth();

    const char* fireItems[] = {
        FirePolicyLabel(0, zh),
        FirePolicyLabel(1, zh),
        FirePolicyLabel(2, zh),
        FirePolicyLabel(3, zh),
        FirePolicyLabel(4, zh),
        FirePolicyLabel(5, zh),
        FirePolicyLabel(6, zh)
    };
    SettingRow(zh ? "开火策略" : "Fire Policy");
    PushControlWidth();
    changed |= UISelect("##wbFirePolicy", &draft.firePolicy, fireItems, IM_ARRAYSIZE(fireItems), false);
    ImGui::PopItemWidth();
    if (draft.behavior != BehaviorKind::Tracking &&
        OW::ClampFirePolicy(draft.firePolicy) == OW::FirePolicyType::TrackingWithHold) {
        ImGui::TextColored(ImVec4(0.96f, 0.72f, 0.24f, 1.0f), "%s",
            zh ? "提示：按住跟枪策略主要用于 Tracking，Flick/磁吸建议选单发击发或持续开火。"
               : "Note: Tracking With Hold is intended for Tracking; Flick/Magnetic works best with Single Shot or Keep Firing.");
    }

    const bool isNeuralPlanner = draft.UsesAbCurvesNeuralPlanner();
    ImGui::BeginDisabled(isNeuralPlanner);
    changed |= DrawFloatRow(zh ? "主速度比例" : "Speed Scale", "##wbSpeedScale",
                            draft.speedScale, 5.0f, 300.0f, Number(1, " %"));
    ImGui::EndDisabled();
    SettingTooltip(isNeuralPlanner
        ? (zh ? "ABCurves 神经规划器自带轨迹动力学，主速度比例仅对规则规划器（含 1kHz GRU 纹理渲染）生效。"
              : "ABCurves Neural Planner generates its own kinematics; Speed Scale applies to Rule Planners (including with 1kHz GRU texture).")
        : (zh ? "该预设唯一的主速度倍率（5% - 300%），统一控制规则规划器角速度与跟随节奏。"
              : "Single authoritative speed scale (5% - 300%) for this preset's rule trajectory planner."));
    changed |= DrawFloatRow(zh ? "俯仰缩放" : "Pitch Scale", "##wbPitchScale",
                            draft.pitchScale, 0.1f, 3.0f, Number(2, "x"));
    changed |= DrawFloatRow(zh ? "最大瞄准时长" : "Max Aim Time", "##wbMaxAimTime",
                            draft.maxAimTimeMs, 0.0f, 5000.0f,
                            AtOrBelow(zh ? "无限制" : "Unlimited", 0.0f, Number(0, " ms")));

    SettingRow(zh ? "命中框内停止助力" : "Stop Assist Inside Hitbox");
    changed |= UICheckbox("##wbStopInHitbox", &draft.stopAssistInsideHitbox);
    SettingTooltip(zh
        ? "开启：准星进入允许命中框后停止拉枪（仅保留微幅跟随）。\n关闭：继续平滑拉向所选骨骼中心（适合抛物线/大体积投射技能）。"
        : "ON: Stop pulling once crosshair enters an allowed hitbox edge.\nOFF: Continue pulling smoothly toward the guidance bone center (recommended for arcing/large projectiles).");

    if (draft.behavior == BehaviorKind::Tracking) {
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s",
            zh ? "Tracking 专属参数" : "Tracking Parameters");
        changed |= DrawFloatRow(zh ? "跟枪死区" : "Tracking Deadzone", "##wbTrackDeadzone",
                                draft.trackingDeadzone, 0.0f, 250.0f, Number(1, " px"));

        ImGui::BeginDisabled(isNeuralPlanner);
        SettingRow(zh ? "起步限速" : "Start Speed Limit");
        changed |= UICheckbox("##wbStartLimit", &draft.startLimiter.enabled);
        if (isNeuralPlanner) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", zh ? "(ABCurves 神经规划器接管时自动绕过)" : "(Bypassed under ABCurves Neural Planner)");
        }
        if (draft.startLimiter.enabled) {
            changed |= DrawFloatRow(zh ? "初始速度上限" : "Initial Speed Cap", "##wbStartCap",
                                    draft.startLimiter.initialCapDegPerSec, 0.0f, 3600.0f, Number(0, " deg/s"));
            changed |= DrawFloatRow(zh ? "速度上限增幅" : "Cap Rise Rate", "##wbStartRise",
                                    draft.startLimiter.capRiseDegPerSec2, 0.0f, 100000.0f, Number(0, " deg/s2"));
            SettingRow(zh ? "换目标重新起步" : "Restart On Target Change");
            changed |= UICheckbox("##wbStartRestart", &draft.startLimiter.restartOnTargetChange);
        }
        ImGui::EndDisabled();
    } else {
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s",
            zh ? "松键开火与蓄力控制" : "Release-to-Fire & Charge Control");
        SettingRow(zh ? "松键开火 (Release-to-Fire)" : "Release to Fire");
        changed |= UICheckbox("##wbReleaseToFire", &draft.releaseToFire);
        if (draft.releaseToFire) {
            const char* chargeModes[] = {
                zh ? "手动按住蓄力" : "Hold manually",
                zh ? "自动蓄力" : "Charge automatically"
            };
            int chargeSource = draft.autoCharge ? 1 : 0;
            SettingRow(zh ? "蓄力控制方式" : "Charge Control");
            PushControlWidth();
            if (UISelect("##wbChargeSource", &chargeSource, chargeModes, 2, false)) {
                draft.autoCharge = (chargeSource == 1);
                changed = true;
            }
            ImGui::PopItemWidth();
            if (BeginSettingTooltip()) {
                ImGui::TextUnformatted(draft.autoCharge
                    ? (zh ? "自动蓄力需使用独立瞄准激活键；停止时自动释放持有的开火键。"
                          : "Automatic charging requires a separate aim activation key; stopping releases the owned button.")
                    : (zh ? "按住开火键蓄力，每次助力开火后松开再按下。"
                          : "Hold the fire button. Release and press again after each assisted shot."));
                if (!draft.autoCharge &&
                    (!V2::Output::SupportsMouseMask(V2::Output::ActiveRuntimeSnapshot().descriptor) ||
                     !V2::Output::ActivePhysicalInput().available)) {
                    ImGui::TextUnformatted(zh
                        ? "当前设备缺少物理按键监测/屏蔽能力，手动松键模式不可用。"
                        : "Manual release unavailable: output device needs physical-button monitoring and masking.");
                }
                EndSettingTooltip();
            }
            if (draft.autoCharge) {
                const char* timings[] = {
                    zh ? "按住辅助键期间瞄准并开火" : "While holding auxiliary key",
                    zh ? "松开辅助键后瞄准并开火" : "After releasing auxiliary key"
                };
                SettingRow(zh ? "开火时机" : "Aim & Fire Timing");
                PushControlWidth();
                changed |= UISelect("##wbReleaseExec", &draft.releaseExecution, timings, 2, false);
                ImGui::PopItemWidth();
                if (draft.releaseExecution == 1) {
                    changed |= DrawFloatRow(zh ? "松键后瞄准限时" : "Release Aim Timeout", "##wbRelTimeout",
                                            draft.releaseAimTimeoutMs, 50.0f, 5000.0f, Number(0, " ms"));
                }
            }
            changed |= DrawFloatRow(zh ? "最低开火蓄力" : "Min Fire Charge", "##wbMinCharge",
                                    draft.minCharge, 0.0f, 150.0f, Number(0, " %"));
            if (draft.maxCharge < draft.minCharge)
                draft.maxCharge = draft.minCharge;
            changed |= DrawFloatRow(zh ? "最高开火蓄力" : "Max Fire Charge", "##wbMaxCharge",
                                    draft.maxCharge, 0.0f, 150.0f, Number(0, " %"));
            if (draft.maxCharge < draft.minCharge)
                draft.minCharge = draft.maxCharge;
            changed |= DrawFloatRow(zh ? "蓄力兜底等待" : "Charge Fallback Wait", "##wbChargeFallback",
                                    draft.chargeFallbackMs, 0.0f, 10000.0f, Number(0, " ms"));
        }

        changed |= DrawFloatRow(zh ? "击发前窗口限幅" : "Shot Clamp", "##wbShotClamp",
                                draft.flickShotClampMs, 0.0f, 1000.0f, Number(0, " ms"));
        changed |= DrawFloatRow(zh ? "击发后延迟" : "Post-fire Delay", "##wbPostFireDelay",
                                draft.flickPostFireDelayMs, 0.0f, 500.0f, Number(0, " ms"));
    }

    if (draft.behavior == BehaviorKind::Flick2nd) {
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s",
            zh ? "Flick2nd 两段修头节奏" : "Flick2nd Two-Stage Cadence");
        if (isNeuralPlanner) {
            ImGui::TextColored(ImVec4(0.96f, 0.72f, 0.24f, 1.0f), "%s",
                zh ? "提示：内段规划器与内圈倍率仅作用于规则规划器（可搭配 1kHz GRU 纹理渲染）。"
                   : "Note: Inner-stage planner and smooth scale apply to Rule Planners (including with 1kHz GRU texture).");
        }
        ImGui::BeginDisabled(isNeuralPlanner);
        int innerIdx = std::clamp(RulePlannerIndex(draft.flick2ndInnerPlanner), 0, kRulePlannerCount - 1);
        SettingRow(zh ? "内段精修规划器" : "Inner Stage Planner");
        PushControlWidth();
        if (UISelect("##wbF2InnerPlanner", &innerIdx, kAimMethod, IM_ARRAYSIZE(kAimMethod))) {
            draft.flick2ndInnerPlanner = RulePlannerFromIndex(innerIdx);
            changed = true;
        }
        ImGui::PopItemWidth();
        ImGui::EndDisabled();
        SettingRow(zh ? "外框门控开关" : "Trigger Gate");
        changed |= UICheckbox("##wbF2Gate", &draft.flick2ndTriggerGate);
        changed |= DrawFloatRow(zh ? "躯干框外扩" : "Box Padding", "##wbF2Pad",
                                draft.flick2ndBoxPadding, 0.0f, 80.0f, Number(1, " px"));
        changed |= DrawFloatRow(zh ? "内圈半径" : "Inner Radius", "##wbF2InnerRad",
                                draft.flick2ndInnerRadius, 0.0f, 250.0f, Number(1, " px"));
        ImGui::BeginDisabled(isNeuralPlanner);
        changed |= DrawFloatRow(zh ? "内圈平滑倍率" : "Inner Smooth Scale", "##wbF2InnerSmooth",
                                draft.flick2ndInnerSmoothScale, 0.1f, 1.0f, Number(2, "x"));
        ImGui::EndDisabled();
    }

    if (draft.behavior == BehaviorKind::MagneticTrigger) {
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextMuted), "%s",
            zh ? "MagneticTrigger 磁吸节拍" : "MagneticTrigger Cadence");
        if (isNeuralPlanner) {
            ImGui::TextColored(ImVec4(0.96f, 0.72f, 0.24f, 1.0f), "%s",
                zh ? "提示：暂停轴缩放与射前加速仅对规则规划器生效；如需磁吸节拍 + 1kHz 纹理，请选规则规划器 + 1kHz GRU 渲染器。"
                   : "Note: Pause axis scaling and pre-fire boost apply to Rule Planners; pair a Rule Planner with 1kHz GRU Renderer for textured cadence.");
        }
        changed |= DrawFloatRow(zh ? "连发间隔" : "Shot Interval", "##wbMagInterval",
                                draft.magneticShotIntervalMs, 0.0f, 5000.0f,
                                AtOrBelow(zh ? "自动" : "Auto", 0.0f, Number(0, " ms")));
        changed |= DrawFloatRow(zh ? "射后瞄准暂停" : "Post-fire Pause", "##wbMagPause",
                                draft.magneticPostFirePauseMs, 0.0f, 500.0f, Number(0, " ms"));
        changed |= DrawFloatRow(zh ? "暂停恢复时长" : "Recovery Duration", "##wbMagRecovery",
                                draft.magneticRecoveryMs, 0.0f, 1000.0f, Number(0, " ms"));
        ImGui::BeginDisabled(isNeuralPlanner);
        changed |= DrawFloatRow(zh ? "暂停水平缩放" : "Pause Yaw Scale", "##wbMagYaw",
                                draft.magneticPostFireYawScale, 0.0f, 1.0f, Number(2, "x"));
        changed |= DrawFloatRow(zh ? "暂停垂直缩放" : "Pause Pitch Scale", "##wbMagPitch",
                                draft.magneticPostFirePitchScale, 0.0f, 1.0f, Number(2, "x"));
        changed |= DrawFloatRow(zh ? "射前加速窗口" : "Pre-fire Boost Window", "##wbMagBoostWin",
                                draft.magneticPreFireBoostWindowMs, 0.0f, 250.0f, Number(0, " ms"));
        changed |= DrawFloatRow(zh ? "射前加速倍率" : "Pre-fire Boost Scale", "##wbMagBoostScale",
                                draft.magneticPreFireBoostScale, 1.0f, 3.0f, Number(2, "x"));
        ImGui::EndDisabled();
    }

    return changed;
}

bool DrawSectionBonePolicy(BehaviorPreset& draft, bool zh) {
    bool changed = false;
    auto& bp = draft.bonePolicy;
    const bool isTracking = (draft.behavior == BehaviorKind::Tracking);

    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(isTracking ? kColAccent : kColTextMuted), "%s",
        zh ? "ContinuousAnchor · 连续主干与下肢承接 (Tracking)"
           : "ContinuousAnchor · Trunk & Passive Lower-Body Catch (Tracking)");
    if (!isTracking) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", zh ? "(当前行为非 Tracking)" : "(Inactive for non-Tracking)");
    }

    SettingRow(zh ? "启用连续锚点" : "Enable Continuous Anchor");
    changed |= UICheckbox("##wbContAnchor", &bp.continuousAnchorEnabled);
    SettingTooltip(zh
        ? "在目标局部坐标的 Pelvis-Chest-Neck 连续安全包络内跟走，避免死钉胸口或切换骨骼跳变。"
        : "Tracks inside the target-local Pelvis-Chest-Neck continuous capsule envelope to eliminate rigid bone snapping.");

    ImGui::BeginDisabled(!bp.continuousAnchorEnabled);
    SettingRow(zh ? "下肢被动承接带" : "Lower-Body Passive Catch");
    changed |= UICheckbox("##wbLowerBodyCatch", &bp.lowerBodyPassiveCatch);
    SettingTooltip(zh
        ? "主动起手不锁脚，但手动压枪/错位落入原生双腿胶囊体时就地承接跟走，不与手部拔河。"
        : "Never initiates on legs, but passively catches onto native leg capsules when manual aim slides down.");

    changed |= DrawFloatRow(zh ? "安全包络内缩比" : "Safe Envelope Scale", "##wbSafeEnv",
                            bp.safeEnvelopeRadiusScale, 0.50f, 1.00f, Number(2, "x"));
    changed |= DrawFloatRow(zh ? "X 轴柔回中常数" : "X Recenter Tau", "##wbXRecenter",
                            bp.xRecenterTauMs, 50.0f, 30000.0f, Number(0, " ms"));
    changed |= DrawFloatRow(zh ? "Y 轴柔回中常数" : "Y Recenter Tau", "##wbYRecenter",
                            bp.yRecenterTauMs, 50.0f, 60000.0f, Number(0, " ms"));
    SettingTooltip(zh
        ? "光束类武器（如查莉娅）可设为 20000–60000 ms 实现近似零垂直回中。"
        : "Beam weapons (e.g. Zarya) can use 20000-60000 ms for near-zero vertical recentering.");
    changed |= DrawFloatRow(zh ? "手移驻留冻结" : "Hand Dwell Freeze", "##wbHandDwell",
                            bp.handDwellFreezeMs, 0.0f, 3000.0f, Number(0, " ms"));
    changed |= DrawFloatRow(zh ? "跨胶囊体过渡时长" : "Cross-Capsule Transition", "##wbBoneTrans",
                            bp.boneTransitionMs, 0.0f, 500.0f, Number(0, " ms"));
    ImGui::EndDisabled();

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(!isTracking ? kColAccent : kColTextMuted), "%s",
        zh ? "PrecisionCore · 四肢剔除与漏打/斩杀放行 (Flick / Flick2nd / Magnetic)"
           : "PrecisionCore · Limb Exclusion & Leak/Execute Allowance");
    if (isTracking) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", zh ? "(主要用于 Flick / 磁吸)" : "(Primary for Flick / Magnetic)");
    }

    SettingRow(zh ? "常规剔除四肢" : "Exclude Limbs By Default");
    changed |= UICheckbox("##wbExcludeLimbs", &bp.excludeLimbsByDefault);
    SettingTooltip(zh
        ? "常规状态严格剔除手臂与腿部开火窗，防止甩枪或磁吸擦过手臂早泄。"
        : "Excludes arm/leg capsules from fire acceptance under normal visibility to prevent premature arm shots.");

    ImGui::BeginDisabled(!bp.excludeLimbsByDefault);
    SettingRow(zh ? "核心遮挡时漏打放行" : "Allow Limbs On Leak Shot");
    changed |= UICheckbox("##wbLeakShotLimbs", &bp.allowLimbsOnLeakShot);
    SettingTooltip(zh
        ? "当 Mode 3 Embree 判定核心（头/颈/胸/盆）全被遮挡时，临时放行露出的四肢胶囊体。"
        : "Allows exposed limb capsules when Mode 3 Embree reports coreOccluded.");

    SettingRow(zh ? "残血斩杀线放行四肢" : "Allow Limbs On Execute HP");
    changed |= UICheckbox("##wbExecuteLimbs", &bp.allowLimbsOnExecuteHp);
    SettingTooltip(zh
        ? "敌方当前血量低于等于当前武器单发身体伤时，临时放行四肢确保收割。"
        : "Allows limbs when target HP is within single-shot body execute damage.");
    ImGui::EndDisabled();

    return changed;
}

bool DrawSectionMotionAndConvergence(BehaviorPreset& draft, bool zh) {
    bool changed = false;

    // ---- Axis 1: Engagement Gate (Immediate vs Static A->B->C Initiation Takeover) ----
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColAccent), "%s",
        zh ? "轴 1 · 介入方式 (Engagement Gate)" : "Axis 1 · Engagement Gate");
    const char* gateItems[] = {
        zh ? "即时介入（按键即跟）" : "Immediate (On Key)",
        zh ? "起手接管（Static A->B->C）" : "Initiation Takeover (Static A->B->C)"
    };
    int gateIdx = static_cast<int>(draft.engagementGate);
    SettingRow(zh ? "介入方式" : "Engagement Gate");
    PushControlWidth();
    if (UISelect("##wbEngagementGate", &gateIdx, gateItems, IM_ARRAYSIZE(gateItems), false)) {
        draft.engagementGate = ClampEngagementGateKind(gateIdx);
        changed = true;
    }
    ImGui::PopItemWidth();
    SettingTooltip(zh
        ? "与轨迹规划器正交：按键立即介入，或等待玩家手部朝目标起手后再接管（Static A->B->C），适用于所有规划器。"
        : "Orthogonal to Trajectory Planner: engage immediately on key press, or wait for human hand initiation toward target (Static A->B->C) with any planner.");

    if (draft.UsesStaticTakeover()) {
        changed |= DrawFloatRow(zh ? "最小起手速度" : "Min Initiation Speed", "##wbAbcMinSpd",
                                draft.abCurvesStaticMinSpeedDegPerSec, 0.0f, 360.0f, Number(1, " deg/s"));
        changed |= DrawFloatRow(zh ? "方向对齐阈值" : "Alignment Threshold", "##wbAbcAlign",
                                draft.abCurvesStaticAlignThreshold, 0.0f, 1.0f, Number(2));
        changed |= DrawFloatRow(zh ? "接管视角范围" : "Takeover FOV", "##wbAbcFov",
                                draft.abCurvesStaticTakeoverFovDeg, 0.5f, 90.0f, Number(1, " deg"));
        SettingRow(zh ? "微调免介入" : "Micro-Adjust Hands-Off");
        changed |= UICheckbox("##wbAbcMicroOff", &draft.abCurvesStaticMicroHandsOff);
        if (draft.abCurvesStaticMicroHandsOff) {
            changed |= DrawFloatRow(zh ? "微调免介入角度" : "Micro-Adjust Threshold", "##wbAbcMicroDeg",
                                    draft.abCurvesStaticMicroThresholdDeg, 0.0f, 5.0f, Number(2, " deg"));
        }
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // ---- Axis 2: Trajectory Planner (3 Rule Planners + ABCurves Neural Planner) ----
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColAccent), "%s",
        zh ? "轴 2 · 轨迹规划器 (Trajectory Planner)" : "Axis 2 · Trajectory Planner");
    const char* plannerItems[] = {
        zh ? "混合 PID (Hybrid PID)" : "Hybrid PID",
        zh ? "误差响应曲线 (Error Response Curve)" : "Error Response Curve",
        zh ? "贝塞尔曲线 (Bezier)" : "Bezier",
        zh ? "ABCurves 神经规划器 (Neural Planner)" : "ABCurves Neural Planner"
    };
    int plannerIdx = static_cast<int>(draft.planner);
    SettingRow(zh ? "轨迹规划器" : "Trajectory Planner");
    PushControlWidth();
    if (UISelect("##wbTrajectoryPlanner", &plannerIdx, plannerItems, IM_ARRAYSIZE(plannerItems), false)) {
        draft.planner = ClampTrajectoryPlannerKind(plannerIdx);
        if (IsRulePlanner(draft.planner)) {
            draft.motionParams.method = RulePlannerIndex(draft.planner);
        }
        changed = true;
    }
    ImGui::PopItemWidth();
    SettingTooltip(zh
        ? "决定每帧如何计算目标轨迹：3 个正交规则规划器，或 ABCurves 神经规划器（需 abcurves.dll）。"
        : "Determines how trajectories are planned: 3 orthogonal Rule Planners or ABCurves Neural Planner (requires abcurves.dll).");

    if (draft.UsesAbCurvesNeuralPlanner()) {
        const char* commitItems[] = { "8 ms", "16 ms", "32 ms" };
        int commitIdx = draft.abCurvesCommitMs <= 12u ? 0 : (draft.abCurvesCommitMs <= 24u ? 1 : 2);
        SettingRow(zh ? "规划周期" : "Planner Commitment");
        PushControlWidth();
        if (UISelect("##wbAbcCommit", &commitIdx, commitItems, 3, false)) {
            draft.abCurvesCommitMs = (commitIdx == 0) ? 8u : (commitIdx == 1 ? 16u : 32u);
            changed = true;
        }
        ImGui::PopItemWidth();
        ImGui::TextDisabled("%s", zh
            ? "神经规划器独立生成轨迹动力学；主速度比例 / Flick2nd 内段 / 磁吸轴缩放仅对规则规划器生效。"
            : "Neural Planner owns its own kinematics; Speed Scale / Flick2nd inner planner / Magnetic axis scaling apply to Rule Planners.");

        ImGui::Spacing();
        if (ImGui::CollapsingHeader(zh ? "回退规则规划器（仅 DLL 缺失时生效）" : "Fallback Rule Planner (DLL-missing fallback only)")) {
            ImGui::PushID("fallbackRule");
            changed |= UI::AimPlanEditor::Motion(draft.motionParams, true, false);
            ImGui::PopID();
        }
    } else {
        draft.motionParams.method = RulePlannerIndex(draft.planner);
        ImGui::PushID("activeRule");
        changed |= UI::AimPlanEditor::Motion(draft.motionParams, false, false);
        ImGui::PopID();
    }

    if (draft.behavior == BehaviorKind::Flick2nd &&
        draft.UsesRulePlanner() &&
        IsRulePlanner(draft.flick2ndInnerPlanner) &&
        draft.flick2ndInnerPlanner != draft.planner) {
        ImGui::Spacing();
        char innerHeader[128]{};
        std::snprintf(innerHeader, sizeof(innerHeader),
                      zh ? "Flick2nd 内段规划器参数 (%s)###wbInnerPlannerSec"
                         : "Flick2nd Inner-Stage Planner (%s)###wbInnerPlannerSec",
                      TrajectoryPlannerName(draft.flick2ndInnerPlanner));
        if (ImGui::CollapsingHeader(innerHeader, ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::TextDisabled("%s", zh
                ? "内段速度由第 1 页「内圈平滑倍率」独立缩放，下方仅编辑该内段规划器专属参数。"
                : "Inner-stage speed is scaled by Tab 1 'Inner Smooth Scale'; controls below edit planner-specific tuning.");
            const int savedOuterMethod = draft.motionParams.method;
            draft.motionParams.method = RulePlannerIndex(draft.flick2ndInnerPlanner);
            ImGui::PushID("flick2ndInnerRule");
            changed |= UI::AimPlanEditor::Motion(draft.motionParams, false, false);
            ImGui::PopID();
            draft.motionParams.method = savedOuterMethod;
        }
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // ---- Axis 3: Output Renderer (Direct 300Hz Q16 vs 1kHz ABCurves GRU Texture) ----
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColAccent), "%s",
        zh ? "轴 3 · 输出渲染器与计数换算 (Output Renderer)" : "Axis 3 · Output Renderer & Conversion");
    const char* rendererItems[] = {
        zh ? "300Hz 直出 + Q16 无损收敛" : "300Hz Direct Q16",
        zh ? "1kHz ABCurves GRU 鼠标纹理渲染" : "1kHz ABCurves GRU Texture"
    };
    int rendererIdx = static_cast<int>(draft.renderer);
    SettingRow(zh ? "输出渲染器" : "Output Renderer");
    PushControlWidth();
    if (UISelect("##wbOutputRenderer", &rendererIdx, rendererItems, IM_ARRAYSIZE(rendererItems), false)) {
        draft.renderer = ClampOutputRendererKind(rendererIdx);
        changed = true;
    }
    ImGui::PopItemWidth();
    SettingTooltip(zh
        ? "与轨迹规划器正交：规则规划器与神经规划器均可叠加 1kHz GRU 个人鼠标神经肌肉微纹理；若 DLL 缺失自动无缝回退 300Hz Direct Q16。"
        : "Orthogonal to Trajectory Planner: both Rule Planners and Neural Planner can output through the 1kHz GRU personal mouse texture renderer (falls back to 300Hz Direct Q16 if DLL is missing).");

    if (draft.UsesAbCurves1kHzRenderer() || draft.UsesAbCurvesNeuralPlanner()) {
        const auto humStatus = OW::Humanizer::ActiveHumanizerRuntime().Status();
        SettingRow(zh ? "abcurves.dll 状态" : "abcurves.dll Status");
        if (humStatus.dllLoaded) {
            ImGui::TextColored(ImVec4(0.30f, 0.90f, 0.45f, 1.0f),
                zh ? "已加载 (ABI v%u.%u | 纹理: %s)" : "Loaded (ABI v%u.%u | Profile: %s)",
                humStatus.abiMajor, humStatus.abiMinor, humStatus.textureProfileName.c_str());
        } else {
            ImGui::TextColored(ImVec4(0.96f, 0.68f, 0.22f, 1.0f), "%s",
                zh ? "未加载 abcurves.dll — 运行时自动回退 300Hz Direct Q16"
                   : "abcurves.dll not loaded — runtime falls back to 300Hz Direct Q16");
        }
    }

    const char* countModelItems[] = {
        zh ? "UN 弧度换算 (UN Angle)" : "UN Angle",
        zh ? "ED 水平弧度 + 竖直 sin 差 (ED Sine Pitch)" : "ED Sine Pitch",
        zh ? "纯像素比例换算 (Pure Pixels)" : "Pure Pixels",
        zh ? "先角度大拉、近窗切像素 (Angle Then Pixels)" : "Angle Then Pixels"
    };
    int countModelIdx = static_cast<int>(draft.countModel);
    SettingRow(zh ? "计数换算模型" : "Count Conversion");
    PushControlWidth();
    if (UISelect("##wbCountModel", &countModelIdx, countModelItems, IM_ARRAYSIZE(countModelItems), false)) {
        draft.countModel = ClampCountConversionKind(countModelIdx);
        changed = true;
    }
    ImGui::PopItemWidth();

    if (draft.countModel == CountConversionKind::AngleThenPixels) {
        changed |= DrawFloatRow(zh ? "切像素精修窗口" : "Pixels Fine Window", "##wbAtpWin",
                                draft.angleThenPixelsWindowDeg, 0.25f, 30.0f, Number(2, " deg"));
    }

    SettingRow(zh ? "Q16 无损收敛累加" : "Q16 Lossless Convergence");
    changed |= UICheckbox("##wbQ16Conv", &draft.useQ16Convergence);
    SettingTooltip(zh
        ? "开启 Q16 定点亚像素余数累加器与近窗单调防震荡守卫（300Hz 直出及 DLL 缺失回退路径均生效）。"
        : "Enables Q16 fixed-point sub-pixel residual convergence and opposite-sign instant residual clearing (applies to 300Hz Direct and DLL-missing fallback).");

    return changed;
}

bool DrawSectionTailAndSwitching(BehaviorPreset& draft, bool zh) {
    bool changed = false;
    auto& tm = draft.tailMotion;
    auto& sw = draft.switchingFeel;

    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColAccent), "%s",
        zh ? "KinematicTail · 动作收尾惯性" : "KinematicTail · Action Exit Motion");

    SettingRow(zh ? "击杀后惯性滑行" : "Post-Kill Dropout Glide");
    changed |= UICheckbox("##wbTailKill", &tm.postKillEnabled);
    if (tm.postKillEnabled) {
        changed |= DrawFloatRow(zh ? "最小识别延迟" : "Min Recognition Lag", "##wbPkMin",
                                tm.postKillLagMinMs, 20.0f, 300.0f, Number(0, " ms"));
        if (tm.postKillLagMaxMs < tm.postKillLagMinMs)
            tm.postKillLagMaxMs = tm.postKillLagMinMs;
        changed |= DrawFloatRow(zh ? "最大识别延迟" : "Max Recognition Lag", "##wbPkMax",
                                tm.postKillLagMaxMs, tm.postKillLagMinMs, 400.0f, Number(0, " ms"));
        changed |= DrawFloatRow(zh ? "惯性衰减时间常数" : "Decay Tau", "##wbPkTau",
                                tm.postKillDecayTauMs, 10.0f, 250.0f, Number(0, " ms"));
    }

    ImGui::Spacing();
    SettingRow(zh ? "Tracking 松键 C1 滑行" : "Tracking Release C1 Glide");
    changed |= UICheckbox("##wbTailRel", &tm.postReleaseEnabled);
    if (tm.postReleaseEnabled) {
        changed |= DrawFloatRow(zh ? "残余速度系数 Alpha" : "Release Alpha", "##wbRelAlpha",
                                tm.postReleaseAlpha, 0.0f, 1.0f, Number(2));
        changed |= DrawFloatRow(zh ? "滑行持续时长" : "Glide Duration", "##wbRelDur",
                                tm.postReleaseDurationMs, 0.0f, 250.0f, Number(0, " ms"));
        changed |= DrawFloatRow(zh ? "最大滑行角度封顶" : "Max Glide Angle", "##wbRelMaxDeg",
                                tm.postReleaseMaxDeg, 0.0f, 5.0f, Number(2, " deg"));
    }

    ImGui::Spacing();
    SettingRow(zh ? "Flick / 磁吸开火随挥" : "Post-Fire Follow-Through");
    changed |= UICheckbox("##wbTailFire", &tm.postFireEnabled);
    if (tm.postFireEnabled) {
        changed |= DrawFloatRow(zh ? "开火提交栅栏" : "Submit Fence", "##wbFireFence",
                                tm.postFireSubmitFenceMs, 0.0f, 20.0f, Number(1, " ms"));
        SettingTooltip(zh
            ? "击发后 4–8 ms 静默栅栏，严禁在开火同帧把准星推离命中窗。"
            : "4-8 ms post-fire submit fence ensuring zero displacement on the shot commit frame.");
        changed |= DrawFloatRow(zh ? "随挥残余系数 Alpha" : "Follow-Through Alpha", "##wbFireAlpha",
                                tm.postFireAlpha, 0.0f, 1.0f, Number(2));
        changed |= DrawFloatRow(zh ? "随挥时长" : "Follow-Through Duration", "##wbFireDur",
                                tm.postFireDurationMs, 0.0f, 200.0f, Number(0, " ms"));
        changed |= DrawFloatRow(zh ? "Pitch 后坐力衰减比" : "Pitch Recoil Scale", "##wbFirePitch",
                                tm.postFirePitchRecoilScale, 0.0f, 1.0f, Number(2, "x"));
        changed |= DrawFloatRow(zh ? "随挥最大角度封顶" : "Max Follow-Through Deg", "##wbFireMaxDeg",
                                tm.postFireMaxDeg, 0.0f, 5.0f, Number(2, " deg"));
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColAccent), "%s",
        zh ? "手柄级目标切换 (Switching Feel)" : "Controller-Grade Target Switching");
    changed |= DrawFloatRow(zh ? "顺手甩枪爬坡 (Manual)" : "Ramp-in Manual", "##wbRampMan",
                            sw.rampInManualMs, 0.0f, 500.0f, Number(0, " ms"));
    changed |= DrawFloatRow(zh ? "自动切人爬坡 (Auto)" : "Ramp-in Auto", "##wbRampAuto",
                            sw.rampInAutoMs, 0.0f, 1000.0f, Number(0, " ms"));
    SettingRow(zh ? "高速横穿路人免疫" : "Crossover Rejection");
    changed |= UICheckbox("##wbCrossover", &sw.crossoverRejectionEnabled);
    if (sw.crossoverRejectionEnabled) {
        changed |= DrawFloatRow(zh ? "最小驻留门槛" : "Crossover Min Dwell", "##wbCrossDwell",
                                sw.crossoverMinDwellMs, 0.0f, 500.0f, Number(0, " ms"));
    }
    changed |= DrawFloatRow(zh ? "击杀后选人空窗" : "Post-Kill Switch Window", "##wbPkSwitchWin",
                            sw.postKillSwitchWindowMs, 0.0f, 1000.0f, Number(0, " ms"));

    return changed;
}

bool DrawSectionTacticalPolicies(BehaviorPreset& draft, bool zh) {
    bool changed = false;
    auto& tac = draft.tactical;
    const bool embreeActive = UI::Preferences::ActiveUsesEmbree();

    if (!embreeActive) {
        ImGui::TextColored(ImVec4(0.96f, 0.68f, 0.22f, 1.0f), "%s",
            zh ? "提示：当前全局可见性非 Mode 3 混合射线；以下 Embree 策略可提前配置，切换至 Mode 3 后生效。"
               : "Note: Current visibility mode is not Mode 3 Hybrid; Embree policies below remain editable and activate in Mode 3.");
        ImGui::Spacing();
    }

    SettingRow(zh ? "Embree 探头抑制与架点" : "Embree Peek Hold");
    changed |= UICheckbox("##wbTacPeek", &tac.embreePeekHold);
    if (tac.embreePeekHold) {
        changed |= DrawFloatRow(zh ? "假探头最大暴露度" : "Shoulder Peek Max Exposure", "##wbTacExp",
                                tac.shoulderPeekMaxExposure, 0.05f, 0.90f, Number(2));
        changed |= DrawFloatRow(zh ? "假探头最大时长" : "Shoulder Peek Max Duration", "##wbTacPeekMs",
                                tac.shoulderPeekMaxMs, 10.0f, 300.0f, Number(0, " ms"));
        changed |= DrawFloatRow(zh ? "动态架点提前量" : "Dynamic Park Margin", "##wbTacParkM",
                                tac.dynamicParkMarginM, 0.0f, 1.50f, Number(2, " m"));
    }

    ImGui::Spacing();
    SettingRow(zh ? "滞空混合策略" : "Airborne Mixed Policy");
    changed |= UICheckbox("##wbTacAir", &tac.airborneMixedPolicy);
    if (tac.airborneMixedPolicy) {
        changed |= DrawFloatRow(zh ? "落点架枪概率" : "Airborne Landing Hold Prob", "##wbTacAirProb",
                                tac.airborneHoldProb, 0.0f, 1.0f, Number(2));
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    SettingRow(zh ? "随机反应门控" : "Randomized Reaction Gate");
    changed |= UICheckbox("##wbTacReact", &tac.randomizedReaction);
    if (tac.randomizedReaction) {
        changed |= DrawFloatRow(zh ? "常规目标均值" : "Standard Mean", "##wbReactStdM",
                                tac.reactionStdMeanMs, 40.0f, 400.0f, Number(0, " ms"));
        changed |= DrawFloatRow(zh ? "常规目标标准差" : "Standard Sigma", "##wbReactStdS",
                                tac.reactionStdSigmaMs, 0.0f, 150.0f, Number(0, " ms"));
        changed |= DrawFloatRow(zh ? "高机动目标均值" : "High-Mobility Mean", "##wbReactHiM",
                                tac.reactionHiMobMeanMs, 60.0f, 500.0f, Number(0, " ms"));
        changed |= DrawFloatRow(zh ? "高机动目标标准差" : "High-Mobility Sigma", "##wbReactHiS",
                                tac.reactionHiMobSigmaMs, 0.0f, 180.0f, Number(0, " ms"));
        changed |= DrawFloatRow(zh ? "架点预瞄均值" : "Prepared Hold Mean", "##wbReactPrepM",
                                tac.reactionPreparedMeanMs, 10.0f, 200.0f, Number(0, " ms"));
    }

    ImGui::Spacing();
    SettingRow(zh ? "锁定微偏移" : "Target Micro-Offset");
    changed |= UICheckbox("##wbTacMicroOff", &tac.targetMicroOffset);
    SettingTooltip(zh
        ? "在胶囊体安全区内生成低频高斯微偏移，单次锁定期间保持固定。"
        : "Applies a low-frequency Gaussian micro-offset inside the capsule safety zone, held fixed per target lock.");

    return changed;
}

} // namespace

bool UIBehaviorPresetSelectorAndModal(
    const char* id,
    OW::Remake::BehaviorPresetRef& ref,
    uint32_t allowedBehaviorsMask)
{
    const bool zh = OW::Config::uiLanguage == OW::Config::kUiLanguageChineseSimplified;
    bool resultChanged = false;

    NormalizeBehaviorPresetRef(ref);

    // Ensure ref.presetId points to an existing, allowed preset.
    const auto& allPresets = OW::Config::Read_behaviorPresets();
    const BehaviorPreset* currentPreset = OW::Config::FindBehaviorPreset(ref.presetId);
    if (!currentPreset || !BehaviorAllowed(currentPreset->behavior, allowedBehaviorsMask)) {
        int fallbackId = -1;
        for (const auto& p : allPresets) {
            if (BehaviorAllowed(p.behavior, allowedBehaviorsMask)) {
                fallbackId = p.id;
                break;
            }
        }
        if (fallbackId < 0 && !allPresets.empty())
            fallbackId = allPresets.front().id;
        if (fallbackId >= 0 && ref.presetId != fallbackId) {
            ref.presetId = fallbackId;
            resultChanged = true;
            currentPreset = OW::Config::FindBehaviorPreset(ref.presetId);
        }
    }

    ImGui::PushID(id);
    const ImGuiID myModalOwnerId = ImGui::GetID("##workbenchOwner");
    const char* modalTitle = zh
        ? "行为模式预设工作台###BehaviorPresetWorkbenchModal"
        : "Behavior Preset Workbench###BehaviorPresetWorkbenchModal";

    // ---- Inline Row: Preset Selector Dropdown + "Edit preset..." button ----
    SettingRow(zh ? "行为预设" : "Behavior Preset");
    const char* editBtnLabel = zh ? "编辑预设..." : "Edit preset...";
    const float editBtnW = (std::max)(96.0f, ImGui::CalcTextSize(editBtnLabel).x + 22.0f);
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float comboW = MaxFloat(110.0f, ImGui::GetContentRegionAvail().x - editBtnW - gap - kControlRightPadding);

    const std::string preview = currentPreset
        ? FormatInlineBadge(*currentPreset, zh)
        : std::string(zh ? "选择行为预设" : "Select Behavior Preset");

    ImGui::SetNextItemWidth(comboW);
    if (ImGui::BeginCombo("##presetCombo", preview.c_str())) {
        for (int b = 0; b < kBehaviorKindCount; ++b) {
            const BehaviorKind kind = static_cast<BehaviorKind>(b);
            if (!BehaviorAllowed(kind, allowedBehaviorsMask))
                continue;
            bool anyInGroup = false;
            for (const auto& p : OW::Config::Read_behaviorPresets()) {
                if (p.behavior == kind) {
                    anyInGroup = true;
                    break;
                }
            }
            if (!anyInGroup)
                continue;
            ImGui::TextDisabled("%s", BehaviorLabel(kind, zh));
            for (const auto& p : OW::Config::Read_behaviorPresets()) {
                if (p.behavior != kind)
                    continue;
                ImGui::PushID(p.id);
                const int refs = OW::Config::CountBehaviorPresetReferences(p.id);
                const std::string axesShort = FormatMotionAxesShort(p, zh);
                char itemLabel[192]{};
                std::snprintf(itemLabel, sizeof(itemLabel), "%s  [%s | %s] (%d)",
                              p.name.c_str(),
                              axesShort.c_str(),
                              p.builtIn ? (zh ? "内置" : "Built-in") : (zh ? "自定义" : "Custom"),
                              refs);
                const bool selected = (ref.presetId == p.id);
                if (ImGui::Selectable(itemLabel, selected)) {
                    ref.presetId = p.id;
                    resultChanged = true;
                }
                if (selected)
                    ImGui::SetItemDefaultFocus();
                ImGui::PopID();
            }
            ImGui::Separator();
        }
        ImGui::EndCombo();
    }
    if (currentPreset && BeginSettingTooltip()) {
        const std::string axesShort = FormatMotionAxesShort(*currentPreset, zh);
        ImGui::Text("%s  [%s | %s]",
            currentPreset->name.c_str(),
            BehaviorLabel(currentPreset->behavior, zh),
            axesShort.c_str());
        if (currentPreset->builtIn) {
            const char* summary = BuiltInBehaviorPresetSummary(currentPreset->id, zh);
            if (summary && *summary)
                ImGui::TextUnformatted(summary);
        }
        ImGui::TextDisabled(zh ? "当前被 %d 处配置引用 | 点击右侧「编辑预设...」打开完整工作台"
                               : "Referenced by %d slot(s) | Click 'Edit preset...' to open the full workbench",
                            OW::Config::CountBehaviorPresetReferences(currentPreset->id));
        EndSettingTooltip();
    }

    ImGui::SameLine();
    if (ImGui::Button(editBtnLabel, ImVec2(editBtnW, ControlHeight()))) {
        auto& st = ModalState();
        st.ownerModalId = myModalOwnerId;
        st.LoadPreset(ref.presetId);
        st.searchBuf[0] = '\0';
        st.feedback.clear();
        st.feedbackIsError = false;
        st.lastConfigGeneration = OW::Config::configLoadGeneration.load(std::memory_order_acquire);
        ImGui::OpenPopup(modalTitle);
    }

    // ---- Centered Split-Pane Workbench Modal ----
    auto& st = ModalState();
    const float scale = (std::max)(1.0f, ImGui::GetFontSize() / 15.0f);
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float maxW = (std::max)(640.0f, vp->WorkSize.x - 40.0f);
    const float maxH = (std::max)(440.0f, vp->WorkSize.y - 40.0f);
    const float modalW = (std::min)(1060.0f * scale, maxW);
    const float modalH = (std::min)(720.0f * scale, maxH);

    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(modalW, modalH), ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2((std::min)(720.0f * scale, maxW), (std::min)(480.0f * scale, maxH)),
                                        ImVec2(maxW, maxH));

    bool modalOpen = true;
    if (ImGui::BeginPopupModal(modalTitle, &modalOpen, ImGuiWindowFlags_NoSavedSettings)) {
        const uint64_t gen = OW::Config::configLoadGeneration.load(std::memory_order_acquire);
        if (st.ownerModalId != myModalOwnerId || st.lastConfigGeneration != gen ||
            !OW::Config::FindBehaviorPreset(st.editingPresetId)) {
            st.ownerModalId = myModalOwnerId;
            st.LoadPreset(ref.presetId);
            st.lastConfigGeneration = gen;
        }

        const float availW = ImGui::GetContentRegionAvail().x;
        const float footerH = ControlHeight() + 26.0f * scale;
        const float bodyH = (std::max)(200.0f, ImGui::GetContentRegionAvail().y - footerH);
        const float splitGap = 12.0f * scale;
        const float leftW = std::clamp(availW * 0.28f, 220.0f * scale, 340.0f * scale);
        const float rightW = (std::max)(260.0f, availW - leftW - splitGap);

        // ==== LEFT PANE (~28%): Search + CRUD + Grouped Preset List ====
        ImGui::BeginChild("##wbLeftPane", ImVec2(leftW, bodyH), ImGuiChildFlags_Borders);
        {
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputTextWithHint("##wbSearch", zh ? "搜索预设名 / 内核..." : "Search presets / kernel...",
                                     st.searchBuf, sizeof(st.searchBuf));
            ImGui::Spacing();

            // Action strip: + New Preset | Duplicate | Delete
            const int editingRefCount = OW::Config::CountBehaviorPresetReferences(st.editingPresetId);
            const bool canDelete = OW::Config::CanDeleteBehaviorPreset(st.editingPresetId);
            const float btnGap = 4.0f * scale;
            const float btnW3 = (std::max)(48.0f, (ImGui::GetContentRegionAvail().x - btnGap * 2.0f) / 3.0f);

            if (ImGui::Button(zh ? "+ 新建" : "+ New", ImVec2(btnW3, ControlHeight()))) {
                BehaviorKind newKind = st.draft.behavior;
                if (!BehaviorAllowed(newKind, allowedBehaviorsMask)) {
                    for (int b = 0; b < kBehaviorKindCount; ++b) {
                        const BehaviorKind candidate = static_cast<BehaviorKind>(b);
                        if (BehaviorAllowed(candidate, allowedBehaviorsMask)) {
                            newKind = candidate;
                            break;
                        }
                    }
                }
                BehaviorPreset created{};
                if (!MakeBuiltInBehaviorPresetById(DefaultBehaviorPresetIdForBehavior(newKind), created)) {
                    created = MakeBuiltInBehaviorPresets().front();
                }
                created.id = -1;
                created.builtIn = false;
                created.name = NormalizeUiPresetName(
                    zh ? "新建行为预设" : "New Behavior Preset",
                    "Behavior Preset",
                    static_cast<int>(OW::Config::Read_behaviorPresets().size()));
                const int newId = OW::Config::UpsertBehaviorPreset(created);
                if (newId >= 0) {
                    st.LoadPreset(newId);
                    st.feedback = zh ? "已创建新预设" : "Created new preset";
                    st.feedbackIsError = false;
                } else {
                    st.feedback = zh ? "预设数量已达上限" : "Preset limit reached";
                    st.feedbackIsError = true;
                }
            }
            SettingTooltip(zh ? "新建一个自定义行为预设。" : "Create a new custom behavior preset.");

            ImGui::SameLine(0.0f, btnGap);
            if (ImGui::Button(zh ? "复制" : "Duplicate", ImVec2(btnW3, ControlHeight()))) {
                BehaviorPreset copy = st.draft;
                copy.id = -1;
                copy.builtIn = false;
                copy.name = NormalizeUiPresetName((st.draft.name + " Copy").c_str(), "Behavior Preset", -1);
                const int newId = OW::Config::UpsertBehaviorPreset(copy);
                if (newId >= 0) {
                    st.LoadPreset(newId);
                    st.feedback = zh ? "已复制预设" : "Duplicated preset";
                    st.feedbackIsError = false;
                } else {
                    st.feedback = zh ? "预设数量已达上限" : "Preset limit reached";
                    st.feedbackIsError = true;
                }
            }
            SettingTooltip(zh ? "以当前右侧草稿为基础复制为新预设。" : "Duplicate the current draft as a new custom preset.");

            ImGui::SameLine(0.0f, btnGap);
            ImGui::BeginDisabled(!canDelete);
            if (ImGui::Button(zh ? "删除" : "Delete", ImVec2(btnW3, ControlHeight()))) {
                const int delId = st.editingPresetId;
                if (OW::Config::DeleteBehaviorPreset(delId)) {
                    const auto& remaining = OW::Config::Read_behaviorPresets();
                    const int nextId = remaining.empty() ? kBuiltInPresetHitscanTrack : remaining.front().id;
                    st.LoadPreset(nextId);
                    st.feedback = zh ? "已删除预设" : "Deleted preset";
                    st.feedbackIsError = false;
                }
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                const auto* persistedEditing = OW::Config::FindBehaviorPreset(st.editingPresetId);
                if ((persistedEditing && persistedEditing->builtIn) || st.draft.builtIn) {
                    ImGui::SetTooltip("%s", zh ? "内置预设受保护，不可删除（可修改参数或恢复默认）。"
                                               : "Built-in presets are protected and cannot be deleted (you can edit or restore defaults).");
                } else if (editingRefCount > 0) {
                    ImGui::SetTooltip(zh ? "该预设正被 %d 处配置引用，请先解绑后再删除。"
                                         : "Protected: currently used by %d reference(s). Unbind before deleting.",
                                      editingRefCount);
                } else {
                    ImGui::SetTooltip("%s", zh ? "删除此未被引用的自定义预设。" : "Delete this unreferenced custom preset.");
                }
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            // Grouped scrollable preset list
            ImGui::BeginChild("##wbPresetList", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
            const auto presetsSnap = OW::Config::Read_behaviorPresets();
            int visibleCount = 0;
            for (int b = 0; b < kBehaviorKindCount; ++b) {
                const BehaviorKind kind = static_cast<BehaviorKind>(b);
                bool groupHeaderDrawn = false;
                for (const auto& preset : presetsSnap) {
                    if (preset.behavior != kind)
                        continue;
                    if (!MatchesSearch(preset, st.searchBuf, zh))
                        continue;

                    if (!groupHeaderDrawn) {
                        if (visibleCount > 0)
                            ImGui::Spacing();
                        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColTextDim), "%s",
                                           BehaviorLabel(kind, zh));
                        groupHeaderDrawn = true;
                    }
                    ++visibleCount;

                    ImGui::PushID(preset.id);
                    const bool isEditing = (preset.id == st.editingPresetId);
                    const bool isBoundHere = (preset.id == ref.presetId);
                    const int refs = OW::Config::CountBehaviorPresetReferences(preset.id);

                    const float rowH = ImGui::GetFontSize() * 2.2f + 10.0f * scale;
                    const ImVec2 pos = ImGui::GetCursorScreenPos();
                    const float rowW = ImGui::GetContentRegionAvail().x;
                    if (isEditing)
                        ImGui::PushStyleColor(ImGuiCol_Header, kColAccentDark);
                    const bool clicked = ImGui::Selectable("##presetRow", isEditing,
                                                           ImGuiSelectableFlags_AllowDoubleClick,
                                                           ImVec2(rowW, rowH));
                    if (isEditing)
                        ImGui::PopStyleColor();

                    auto* draw = ImGui::GetWindowDrawList();
                    const ImVec2 end(pos.x + rowW, pos.y + rowH);
                    if (isEditing) {
                        draw->AddRectFilled(pos, ImVec2(pos.x + 3.0f * scale, end.y), kColAccent, 1.5f);
                    }
                    const float padX = 10.0f * scale;
                    const float smallFs = ImGui::GetFontSize() * 0.84f;

                    // Line 1: Preset name + vector bound marker (avoid non-atlas Unicode glyphs)
                    char refTag[32]{};
                    std::snprintf(refTag, sizeof(refTag), zh ? "引用 %d" : "Used by %d", refs);
                    const float refTagW = ImGui::GetFont()->CalcTextSizeA(smallFs, FLT_MAX, 0.0f, refTag).x;
                    const float titleMaxX = end.x - refTagW - 10.0f * scale;
                    float nameStartX = pos.x + padX;
                    if (isBoundHere) {
                        const float dotR = 3.2f * scale;
                        draw->AddCircleFilled(
                            ImVec2(nameStartX + dotR, pos.y + 4.0f * scale + ImGui::GetFontSize() * 0.52f),
                            dotR, kColAccent, 16);
                        nameStartX += dotR * 2.0f + 5.0f * scale;
                    }
                    draw->PushClipRect(ImVec2(nameStartX, pos.y), ImVec2((std::max)(nameStartX, titleMaxX), end.y), true);
                    draw->AddText(ImVec2(nameStartX, pos.y + 4.0f * scale),
                                  isEditing ? kColText : kColTextMuted,
                                  preset.name.c_str());
                    draw->PopClipRect();
                    draw->AddText(ImGui::GetFont(), smallFs,
                                  ImVec2(end.x - refTagW - 6.0f * scale, pos.y + 5.0f * scale),
                                  refs > 0 ? kColAccent : kColTextDim,
                                  refTag);

                    // Line 2: 3-axis badge + Built-in/Custom
                    const std::string axesShort = FormatMotionAxesShort(preset, zh);
                    char subLine[128]{};
                    std::snprintf(subLine, sizeof(subLine), "%s | %s",
                                  axesShort.c_str(),
                                  preset.builtIn ? (zh ? "内置" : "Built-in") : (zh ? "自定义" : "Custom"));
                    draw->PushClipRect(ImVec2(pos.x + padX, pos.y), ImVec2(end.x - 6.0f * scale, end.y), true);
                    draw->AddText(ImGui::GetFont(), smallFs,
                                  ImVec2(pos.x + padX, pos.y + ImGui::GetFontSize() + 6.0f * scale),
                                  kColTextDim, subLine);
                    draw->PopClipRect();

                    if (clicked) {
                        if (st.editingPresetId != preset.id) {
                            st.LoadPreset(preset.id);
                            st.feedback.clear();
                        }
                        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
                            BehaviorAllowed(preset.behavior, allowedBehaviorsMask)) {
                            ref.presetId = preset.id;
                            resultChanged = true;
                            st.feedback = zh ? "已绑定到当前槽位" : "Bound to current slot";
                            st.feedbackIsError = false;
                        }
                    }
                    ImGui::PopID();
                }
            }
            if (visibleCount == 0) {
                ImGui::TextDisabled("%s", zh ? "无匹配预设" : "No matching presets");
            }
            ImGui::EndChild();
        }
        ImGui::EndChild();

        ImGui::SameLine(0.0f, splitGap);

        // ==== RIGHT PANE (~72%): Sectioned Full-Parameter Editor ====
        ImGui::BeginChild("##wbRightPane", ImVec2(rightW, bodyH), ImGuiChildFlags_Borders);
        {
            const int curRefs = OW::Config::CountBehaviorPresetReferences(st.editingPresetId);

            // Header bar: Name input + Built-in/Custom + Ref count + Dirty marker
            SettingRow(zh ? "预设名称" : "Preset Name", 110.0f);
            const char* badgeText = st.draft.builtIn ? (zh ? "[内置]" : "[Built-in]") : (zh ? "[自定义]" : "[Custom]");
            char refBadge[48]{};
            std::snprintf(refBadge, sizeof(refBadge), zh ? "%s · 引用 %d%s" : "%s · Used by %d%s",
                          badgeText, curRefs, st.dirty ? " *" : "");
            const float badgeW = ImGui::CalcTextSize(refBadge).x + 12.0f * scale;
            const float nameW = MaxFloat(120.0f, ImGui::GetContentRegionAvail().x - badgeW - kControlRightPadding);
            ImGui::SetNextItemWidth(nameW);
            if (ImGui::InputText("##wbPresetName", st.nameBuf, sizeof(st.nameBuf))) {
                st.draft.name = NormalizeUiPresetName(st.nameBuf, "Behavior Preset", -1);
                st.RefreshDirtyFlag();
            }
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(st.dirty ? ImVec4(0.96f, 0.72f, 0.24f, 1.0f)
                                        : ImGui::ColorConvertU32ToFloat4(kColTextMuted),
                               "%s", refBadge);

            if (st.draft.builtIn) {
                const char* summary = BuiltInBehaviorPresetSummary(st.draft.id, zh);
                if (summary && *summary)
                    ImGui::TextDisabled("%s", summary);
            }

            ImGui::Spacing();

            // 5-Section Tab Bar covering all Remake Phase 1-5 parameters
            if (ImGui::BeginTabBar("##wbSectionTabs")) {
                bool draftEdited = false;
                if (ImGui::BeginTabItem(zh ? "基础与火控" : "Semantics & Fire")) {
                    ImGui::BeginChild("##tabSemanticsScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
                    draftEdited |= DrawSectionSemanticsAndFire(st.draft, zh);
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem(zh ? "骨骼策略" : "Bone Policy")) {
                    ImGui::BeginChild("##tabBoneScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
                    draftEdited |= DrawSectionBonePolicy(st.draft, zh);
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem(zh ? "L3 运动与渲染" : "L3 Motion & Renderer")) {
                    ImGui::BeginChild("##tabKernelScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
                    draftEdited |= DrawSectionMotionAndConvergence(st.draft, zh);
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem(zh ? "尾迹与切人" : "Tail & Switching")) {
                    ImGui::BeginChild("##tabTailScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
                    draftEdited |= DrawSectionTailAndSwitching(st.draft, zh);
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem(zh ? "L2 战术策略" : "L2 Tactical")) {
                    ImGui::BeginChild("##tabTacticalScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
                    draftEdited |= DrawSectionTacticalPolicies(st.draft, zh);
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
                if (draftEdited) {
                    NormalizeBehaviorPreset(st.draft);
                    st.RefreshDirtyFlag();
                }
                ImGui::EndTabBar();
            }
        }
        ImGui::EndChild();

        // ==== BOTTOM ACTION BAR ====
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        const int syncRefs = OW::Config::CountBehaviorPresetReferences(st.editingPresetId);
        char saveLabel[96]{};
        std::snprintf(saveLabel, sizeof(saveLabel),
                      zh ? "保存更改（同步 %d 处引用）" : "Save Changes (syncs %d references)",
                      syncRefs);

        ImGui::PushStyleColor(ImGuiCol_Button, kColAccentDark);
        if (ImGui::Button(saveLabel, ImVec2(0.0f, ControlHeight()))) {
            st.draft.name = NormalizeUiPresetName(st.nameBuf, "Behavior Preset", -1);
            NormalizeBehaviorPreset(st.draft);
            const int savedId = OW::Config::UpsertBehaviorPreset(st.draft);
            if (savedId >= 0) {
                OW::Humanizer::ActiveHumanizerRuntime().SyncFromConfig(false);
                st.LoadPreset(savedId);
                if (savedId == ref.presetId)
                    resultChanged = true;
                st.feedback = zh ? "已保存并同步全部引用" : "Saved and synced all references";
                st.feedbackIsError = false;
            } else {
                st.feedback = zh ? "保存失败" : "Save failed";
                st.feedbackIsError = true;
            }
        }
        ImGui::PopStyleColor();

        ImGui::SameLine();
        if (ImGui::Button(zh ? "另存为新预设" : "Save As New Preset", ImVec2(0.0f, ControlHeight()))) {
            BehaviorPreset copy = st.draft;
            copy.id = -1;
            copy.builtIn = false;
            std::string baseName = NormalizeUiPresetName(st.nameBuf, "Behavior Preset", -1);
            if (const auto* existing = OW::Config::FindBehaviorPreset(st.editingPresetId);
                existing && existing->name == baseName) {
                baseName += " Copy";
            }
            copy.name = NormalizeUiPresetName(baseName.c_str(), "Behavior Preset", -1);
            NormalizeBehaviorPreset(copy);
            const int newId = OW::Config::UpsertBehaviorPreset(copy);
            if (newId >= 0) {
                OW::Humanizer::ActiveHumanizerRuntime().SyncFromConfig(false);
                st.LoadPreset(newId);
                if (BehaviorAllowed(copy.behavior, allowedBehaviorsMask)) {
                    ref.presetId = newId;
                    resultChanged = true;
                }
                st.feedback = zh ? "已另存为新预设并选中" : "Saved as new preset";
                st.feedbackIsError = false;
            } else {
                st.feedback = zh ? "预设数量已达上限" : "Preset limit reached";
                st.feedbackIsError = true;
            }
        }

        ImGui::SameLine();
        if (ImGui::Button(zh ? "恢复该预设默认" : "Restore Preset Defaults", ImVec2(0.0f, ControlHeight()))) {
            BehaviorPreset restored{};
            if (st.draft.builtIn && MakeBuiltInBehaviorPresetById(st.draft.id, restored)) {
                st.draft = std::move(restored);
            } else {
                const int keepId = st.draft.id;
                const std::string keepName = st.draft.name;
                const bool keepBuiltIn = st.draft.builtIn;
                if (!MakeBuiltInBehaviorPresetById(DefaultBehaviorPresetIdForBehavior(st.draft.behavior), restored)) {
                    restored = MakeBuiltInBehaviorPresets().front();
                }
                restored.id = keepId;
                restored.name = keepName;
                restored.builtIn = keepBuiltIn;
                st.draft = std::move(restored);
            }
            NormalizeBehaviorPreset(st.draft);
            CopyPresetNameToBuffer(st.draft.name, st.nameBuf);
            st.RefreshDirtyFlag();
            st.feedback = zh ? "已恢复草稿默认值（点击「保存更改」生效）"
                             : "Restored defaults to draft (click Save Changes to apply)";
            st.feedbackIsError = false;
        }

        const auto* persistedEditing = OW::Config::FindBehaviorPreset(st.editingPresetId);
        if (persistedEditing &&
            st.editingPresetId != ref.presetId &&
            BehaviorAllowed(persistedEditing->behavior, allowedBehaviorsMask)) {
            ImGui::SameLine();
            if (ImGui::Button(zh ? "选用此预设" : "Use Preset", ImVec2(0.0f, ControlHeight()))) {
                ref.presetId = st.editingPresetId;
                resultChanged = true;
                st.feedback = zh ? "已绑定到当前槽位" : "Bound to current slot";
                st.feedbackIsError = false;
            }
        }

        const char* closeLabel = zh ? "关闭" : "Close";
        const float closeW = (std::max)(72.0f, ImGui::CalcTextSize(closeLabel).x + 24.0f);
        const float closeX = ImGui::GetWindowContentRegionMax().x - closeW;

        if (!st.feedback.empty()) {
            ImGui::SameLine(0.0f, 12.0f * scale);
            const float feedbackAvailW = closeX - ImGui::GetCursorPosX() - 10.0f * scale;
            if (feedbackAvailW > 40.0f * scale) {
                const ImVec2 fbMin = ImGui::GetCursorScreenPos();
                const ImVec2 fbMax(fbMin.x + feedbackAvailW, fbMin.y + ControlHeight());
                const ImVec2 fbSize = ImGui::CalcTextSize(st.feedback.c_str());
                const ImU32 fbCol = ImGui::ColorConvertFloat4ToU32(
                    st.feedbackIsError ? ImVec4(1.0f, 0.35f, 0.30f, 1.0f)
                                       : ImVec4(0.30f, 0.90f, 0.45f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, fbCol);
                ImGui::RenderTextEllipsis(
                    ImGui::GetWindowDrawList(),
                    ImVec2(fbMin.x, fbMin.y + (ControlHeight() - fbSize.y) * 0.5f),
                    fbMax, fbMax.x, st.feedback.c_str(), nullptr, &fbSize);
                ImGui::PopStyleColor();
                ImGui::Dummy(ImVec2((std::min)(feedbackAvailW, fbSize.x), ControlHeight()));
                if (fbSize.x > feedbackAvailW && ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", st.feedback.c_str());
            }
        }

        ImGui::SameLine();
        if (closeX > ImGui::GetCursorPosX() + 8.0f) {
            ImGui::SetCursorPosX(closeX);
        }
        if (ImGui::Button(closeLabel, ImVec2(closeW, ControlHeight()))) {
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }

    ImGui::PopID();
    return resultChanged;
}

} // namespace UI
