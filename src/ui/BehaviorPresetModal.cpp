#include "ui/BehaviorPresetModal.hpp"

#include "ui/AimPlanEditor.hpp"
#include "ui/AppleMotion.hpp"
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
#include <cmath>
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
    int activeTab = 0;
    int pendingDeletePresetId = -1;
    BehaviorPreset draft{};
    bool dirty = false;
    bool wasModalOpen = false;
    char nameBuf[64] = {};
    char searchBuf[64] = {};
    std::string feedback;
    bool feedbackIsError = false;
    uint64_t lastConfigGeneration = 0;
    int lastTabSwitched = 0;
    float tabFadeTrigger = 1.0f;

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
        pendingDeletePresetId = -1;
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

// ============================================================================
// Apple Design Modal UI Primitives (Local to BehaviorPresetModal)
// ============================================================================
enum class AppleBtnTier {
    Primary,
    Secondary,
    Ghost,
    Danger,
};

bool DrawAppleButton(const char* label,
                     const char* id,
                     ImVec2 size,
                     AppleBtnTier tier,
                     bool enabled = true) {
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    ImFont* font = ResolveFont(tier == AppleBtnTier::Primary ? gFontBodyBold : gFontBody);
    const float fs = ImGui::GetFontSize();
    const ImVec2 txtSz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, label);
    const float h = size.y > 0.0f ? size.y : ControlHeight();
    const float w = size.x > 0.0f ? size.x : (std::max)(72.0f * scale, txtSz.x + 22.0f * scale);

    ImGui::BeginDisabled(!enabled);
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    const ImGuiID itemId = ImGui::GetItemID();
    const bool hovered = enabled && ImGui::IsItemHovered();
    const bool active = enabled && ImGui::IsItemActive();
    const ImVec2 rMin = ImGui::GetItemRectMin();
    const ImVec2 rMax = ImGui::GetItemRectMax();
    ImGui::EndDisabled();

    auto& springs = UI::Apple::Springs();
    const float hoverT = springs.StepReducedMotionAware(
        itemId ^ 0x1101u, hovered ? 1.0f : 0.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Color);
    const float pressScale = springs.StepReducedMotionAware(
        itemId ^ 0x2202u, active ? 0.97f : 1.0f, UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);

    ImVec2 bMin = rMin;
    ImVec2 bMax = rMax;
    const ImVec2 center((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f);
    UI::Apple::ScaleRectFromAnchor(bMin, bMax, center, pressScale);

    const float rounding = kRadiusControl * scale;
    const float disabledAlpha = enabled ? 1.0f : 0.42f;
    ImU32 fillCol = 0;
    ImU32 borderCol = 0;
    ImU32 specCol = 0;
    ImU32 textCol = kColText;

    switch (tier) {
    case AppleBtnTier::Primary: {
        const ImU32 rest = kColAccent;
        const ImU32 hov = kColAccentHot;
        fillCol = active ? UI::Apple::LerpColorU32(rest, kColAccentDark, 0.35f)
                         : UI::Apple::LerpColorU32(rest, hov, hoverT);
        specCol = UI::Apple::WithAlpha(IM_COL32(255, 255, 255, 76), disabledAlpha);
        borderCol = UI::Apple::WithAlpha(kColHairlineStrong, 0.45f * disabledAlpha);
        textCol = kColTextOnAccent;
        break;
    }
    case AppleBtnTier::Secondary: {
        fillCol = active ? kColControlHot
                         : UI::Apple::LerpColorU32(kColControl, kColControlHover, hoverT);
        specCol = UI::Apple::WithAlpha(kColSpecularSubtle, disabledAlpha);
        borderCol = UI::Apple::LerpColorU32(kColHairline, kColHairlineStrong, hoverT);
        textCol = UI::Apple::LerpColorU32(kColTextMuted, kColText, hoverT);
        break;
    }
    case AppleBtnTier::Ghost: {
        fillCol = active ? UI::Apple::WithAlpha(kColControlHot, 0.85f)
                         : UI::Apple::WithAlpha(kColControlHover, hoverT * 0.72f);
        borderCol = UI::Apple::WithAlpha(kColHairline, hoverT * 0.85f);
        textCol = UI::Apple::LerpColorU32(kColTextMuted, kColText, hoverT);
        break;
    }
    case AppleBtnTier::Danger: {
        fillCol = active ? kColDanger
                         : UI::Apple::LerpColorU32(kColDangerSoft, kColDanger, 0.25f + 0.55f * hoverT);
        specCol = UI::Apple::WithAlpha(IM_COL32(255, 255, 255, 52), hoverT * disabledAlpha);
        borderCol = UI::Apple::WithAlpha(kColDanger, 0.65f);
        textCol = (hoverT > 0.45f || active) ? kColTextOnAccent : kColDanger;
        break;
    }
    }

    auto* dl = ImGui::GetWindowDrawList();
    UI::Apple::DrawGlassSurface(
        dl, bMin, bMax, rounding,
        UI::Apple::WithAlpha(fillCol, disabledAlpha),
        specCol,
        UI::Apple::WithAlpha(borderCol, disabledAlpha),
        (tier == AppleBtnTier::Primary && enabled) ? 0.35f : 0.0f);

    const ImVec2 textPos(
        center.x - txtSz.x * 0.5f,
        center.y - txtSz.y * 0.5f);
    dl->AddText(font, fs, textPos, UI::Apple::WithAlpha(textCol, disabledAlpha), label);

    return clicked;
}

void DrawSectionHeading(const char* title, const char* note, bool accentActive, float scale) {
    ImGui::Dummy(ImVec2(0.0f, 3.0f * scale));
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float availW = ImGui::GetContentRegionAvail().x;
    ImFont* font = ResolveFont(gFontBodyBold);
    const float fs = ImGui::GetFontSize();
    const ImVec2 titleSz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, title);
    const float rowH = titleSz.y + 5.0f * scale;
    auto* dl = ImGui::GetWindowDrawList();

    dl->AddText(font, fs, p, accentActive ? kColText : kColTextMuted, title);

    if (note && *note) {
        ImFont* capFont = ResolveFont(gFontCaption);
        const float capFs = 11.5f * scale;
        dl->AddText(capFont, capFs,
                    ImVec2(p.x + titleSz.x + 8.0f * scale, p.y + (titleSz.y - capFs) * 0.5f + 0.5f),
                    kColTextDim, note);
    }

    dl->AddLine(
        ImVec2(p.x, p.y + rowH),
        ImVec2(p.x + availW, p.y + rowH),
        kColRowDivider, 1.0f);

    ImGui::Dummy(ImVec2(availW, rowH + 4.0f * scale));
}

bool DrawAppleDisclosure(const char* id, const char* title, bool defaultOpen, float scale) {
    ImGuiStorage* storage = ImGui::GetStateStorage();
    const ImGuiID key = ImGui::GetID(id);
    bool open = storage->GetInt(key, defaultOpen ? 1 : 0) != 0;

    const float availW = (std::max)(100.0f, ImGui::GetContentRegionAvail().x - kControlRightPadding);
    const float h = 28.0f * scale;
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(availW, h));
    if (clicked) {
        open = !open;
        storage->SetInt(key, open ? 1 : 0);
    }

    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    const ImVec2 rMin = ImGui::GetItemRectMin();
    const ImVec2 rMax = ImGui::GetItemRectMax();

    auto& springs = UI::Apple::Springs();
    const float rotT = springs.StepReducedMotionAware(
        key ^ 0x3303u, open ? 1.0f : 0.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Spatial);
    const float hovT = springs.StepReducedMotionAware(
        key ^ 0x4404u, hovered ? 1.0f : 0.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Color);

    auto* dl = ImGui::GetWindowDrawList();
    const ImU32 fillCol = active
        ? kColControlHot
        : UI::Apple::LerpColorU32(kColPanelSoft, kColControlHover, hovT);
    UI::Apple::DrawGlassSurface(
        dl, rMin, rMax, kRadiusNavPill * scale, fillCol,
        kColSpecularSubtle,
        UI::Apple::LerpColorU32(kColHairline, kColHairlineStrong, hovT));

    // Rotating vector chevron (0 deg right -> 90 deg down)
    const float angle = rotT * (UI::Apple::kPi * 0.5f);
    const float ca = std::cos(angle);
    const float sa = std::sin(angle);
    const ImVec2 chevC(rMin.x + 13.0f * scale, (rMin.y + rMax.y) * 0.5f);
    const float arm = 3.4f * scale;
    auto rotPt = [&](float lx, float ly) {
        return ImVec2(chevC.x + lx * ca - ly * sa, chevC.y + lx * sa + ly * ca);
    };
    const ImVec2 pts[3] = { rotPt(-arm * 0.45f, -arm), rotPt(arm * 0.55f, 0.0f), rotPt(-arm * 0.45f, arm) };
    dl->AddPolyline(pts, 3, open ? kColAccent : kColTextMuted, ImDrawFlags_None, 1.55f * scale);

    ImFont* font = ResolveFont(gFontBodyBold);
    const float fs = ImGui::GetFontSize() * 0.94f;
    const ImVec2 tSz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, title);
    dl->AddText(font, fs, ImVec2(rMin.x + 25.0f * scale, (rMin.y + rMax.y - tSz.y) * 0.5f), kColText, title);
    return open;
}

bool DrawAppleSegmentedControl(const char* id,
                               int& activeIdx,
                               const char* const* labels,
                               int count,
                               float scale) {
    if (count <= 0) return false;
    activeIdx = std::clamp(activeIdx, 0, count - 1);
    bool changed = false;

    const float availW = (std::max)(200.0f, ImGui::GetContentRegionAvail().x);
    const float trackH = 32.0f * scale;
    const float pad = 2.5f * scale;
    const float segW = (availW - pad * 2.0f) / static_cast<float>(count);
    const ImVec2 trackMin = ImGui::GetCursorScreenPos();
    const ImVec2 trackMax(trackMin.x + availW, trackMin.y + trackH);

    auto* dl = ImGui::GetWindowDrawList();
    const ImGuiID ctrlId = ImGui::GetID(id);

    // Recessed Tier-0 glass track (crisp NeverLose 6px radius)
    UI::Apple::DrawGlassSurface(
        dl, trackMin, trackMax, kRadiusNavPill * scale,
        kColChromeBg, 0, kColHairline, 0.0f);

    // Spring-animated sliding elevated pill (interruptible, velocity-preserving §3/§4)
    const float targetPillX = pad + static_cast<float>(activeIdx) * segW;
    const float pillX = UI::Apple::Springs().StepReducedMotionAware(
        ctrlId ^ 0x5501u, targetPillX, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Spatial);

    const ImVec2 pillMin(trackMin.x + pillX, trackMin.y + pad);
    const ImVec2 pillMax(pillMin.x + segW, trackMax.y - pad);
    const ImU32 pillFill = UI::Theme::IsLightTheme() ? kColCardBg : kColNavSelected;
    const float pillRounding = (std::max)(3.5f * scale, (kRadiusNavPill - 1.5f) * scale);
    UI::Apple::DrawGlassSurface(
        dl, pillMin, pillMax, pillRounding,
        pillFill, kColSpecularTop, kColHairlineStrong, 0.35f);

    // Subtle accent indicator bar along bottom of active pill
    const float indW = (std::min)(segW * 0.34f, 24.0f * scale);
    const float indCx = (pillMin.x + pillMax.x) * 0.5f;
    dl->AddRectFilled(
        ImVec2(indCx - indW * 0.5f, pillMax.y - 2.2f * scale),
        ImVec2(indCx + indW * 0.5f, pillMax.y - 0.7f * scale),
        kColAccent, 1.0f * scale);

    ImGui::PushID(id);
    for (int i = 0; i < count; ++i) {
        const ImVec2 sMin(trackMin.x + pad + static_cast<float>(i) * segW, trackMin.y + pad);
        const ImVec2 sMax(sMin.x + segW, trackMax.y - pad);
        ImGui::SetCursorScreenPos(sMin);
        ImGui::PushID(i);
        const bool clicked = ImGui::InvisibleButton("##seg", ImVec2(segW, trackH - pad * 2.0f));
        const ImGuiID segId = ImGui::GetItemID();
        const bool hovered = ImGui::IsItemHovered();
        const bool held = ImGui::IsItemActive();
        ImGui::PopID();

        if (clicked && activeIdx != i) {
            activeIdx = i;
            changed = true;
        }

        const bool isActive = (activeIdx == i);
        const float hovT = UI::Apple::Springs().StepReducedMotionAware(
            segId ^ 0x6601u, (hovered && !isActive) ? 1.0f : 0.0f,
            UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Color);
        const float pressScale = UI::Apple::Springs().StepReducedMotionAware(
            segId ^ 0x6602u, held ? 0.97f : 1.0f,
            UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);

        if (!isActive && hovT > 0.02f) {
            dl->AddRectFilled(
                sMin, sMax,
                UI::Apple::WithAlpha(kColControl, hovT * 0.50f),
                pillRounding);
        }

        ImFont* font = ResolveFont(isActive ? gFontBodyBold : gFontBody);
        const float fs = ImGui::GetFontSize() * (0.93f * pressScale);
        const ImVec2 tSz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, labels[i]);
        const ImU32 textCol = isActive
            ? kColTextVibrant
            : UI::Apple::LerpColorU32(kColTextMuted, kColText, hovT);

        const ImVec2 tPos(
            sMin.x + (segW - tSz.x) * 0.5f,
            sMin.y + (trackH - pad * 2.0f - tSz.y) * 0.5f);
        dl->PushClipRect(sMin, sMax, true);
        dl->AddText(font, fs, tPos, textCol, labels[i]);
        dl->PopClipRect();
    }
    ImGui::PopID();

    ImGui::SetCursorScreenPos(ImVec2(trackMin.x, trackMax.y));
    ImGui::Dummy(ImVec2(availW, 5.0f * scale));
    return changed;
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
    const float scale = (std::max)(1.0f, ImGui::GetFontSize() / 14.5f);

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
        SettingTooltip(zh
            ? "按住跟枪策略主要用于 Tracking，Flick / 磁吸建议选单发击发或持续开火。"
            : "Tracking With Hold is intended for Tracking; Flick / Magnetic works best with Single Shot or Keep Firing.");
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
        DrawSectionHeading(zh ? "Tracking 专属参数" : "Tracking Parameters", nullptr, true, scale);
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
        DrawSectionHeading(zh ? "松键开火与蓄力控制" : "Release-to-Fire & Charge Control", nullptr, true, scale);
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
        DrawSectionHeading(zh ? "Flick2nd 两段修头节奏" : "Flick2nd Two-Stage Cadence", nullptr, true, scale);
        ImGui::BeginDisabled(isNeuralPlanner);
        int innerIdx = std::clamp(RulePlannerIndex(draft.flick2ndInnerPlanner), 0, kRulePlannerCount - 1);
        SettingRow(zh ? "内段精修规划器" : "Inner Stage Planner");
        PushControlWidth();
        if (UISelect("##wbF2InnerPlanner", &innerIdx, kAimMethod, IM_ARRAYSIZE(kAimMethod))) {
            draft.flick2ndInnerPlanner = RulePlannerFromIndex(innerIdx);
            changed = true;
        }
        ImGui::PopItemWidth();
        if (isNeuralPlanner) {
            SettingTooltip(zh
                ? "内段规划器与内圈倍率仅作用于规则规划器（可搭配 1kHz GRU 纹理渲染）。"
                : "Inner-stage planner and smooth scale apply to Rule Planners (including with 1kHz GRU texture).");
        }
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
        DrawSectionHeading(zh ? "MagneticTrigger 磁吸节拍" : "MagneticTrigger Cadence", nullptr, true, scale);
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
    const float scale = (std::max)(1.0f, ImGui::GetFontSize() / 14.5f);

    DrawSectionHeading(
        zh ? "ContinuousAnchor · 连续主干与下肢承接" : "ContinuousAnchor · Trunk & Passive Catch",
        !isTracking ? (zh ? "(当前行为非 Tracking)" : "(Inactive for non-Tracking)") : "Tracking",
        isTracking, scale);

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

    DrawSectionHeading(
        zh ? "PrecisionCore · 四肢剔除与漏打/斩杀放行" : "PrecisionCore · Limb Exclusion & Execute",
        isTracking ? (zh ? "(主要用于 Flick / 磁吸)" : "(Primary for Flick / Magnetic)") : "Flick / Magnetic",
        !isTracking, scale);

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
    const float scale = (std::max)(1.0f, ImGui::GetFontSize() / 14.5f);

    // ---- Axis 1: Engagement Gate (Immediate vs Static A->B->C Initiation Takeover) ----
    DrawSectionHeading(zh ? "轴 1 · 介入方式" : "Axis 1 · Engagement Gate", "Engagement Gate", true, scale);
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

    // ---- Axis 2: Trajectory Planner (3 Rule Planners + ABCurves Neural Planner) ----
    DrawSectionHeading(zh ? "轴 2 · 轨迹规划器" : "Axis 2 · Trajectory Planner", "Trajectory Planner", true, scale);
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
        SettingTooltip(zh
            ? "神经规划器独立生成轨迹动力学；主速度比例 / Flick2nd 内段 / 磁吸轴缩放仅对规则规划器生效。"
            : "Neural Planner owns its own kinematics; Speed Scale / Flick2nd inner planner / Magnetic axis scaling apply to Rule Planners.");

        if (DrawAppleDisclosure("##wbFallbackRuleDisc",
                zh ? "回退规则规划器（仅 DLL 缺失时生效）" : "Fallback Rule Planner (DLL-missing fallback only)",
                false, scale)) {
            ImGui::Spacing();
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
                      zh ? "Flick2nd 内段规划器参数 (%s)"
                         : "Flick2nd Inner-Stage Planner (%s)",
                      TrajectoryPlannerName(draft.flick2ndInnerPlanner));
        if (DrawAppleDisclosure("##wbInnerPlannerSec", innerHeader, true, scale)) {
            SettingTooltip(zh
                ? "内段速度由第 1 页「内圈平滑倍率」独立缩放，下方仅编辑该内段规划器专属参数。"
                : "Inner-stage speed is scaled by Tab 1 'Inner Smooth Scale'; controls below edit planner-specific tuning.");
            ImGui::Spacing();
            const int savedOuterMethod = draft.motionParams.method;
            draft.motionParams.method = RulePlannerIndex(draft.flick2ndInnerPlanner);
            ImGui::PushID("flick2ndInnerRule");
            changed |= UI::AimPlanEditor::Motion(draft.motionParams, false, false);
            ImGui::PopID();
            draft.motionParams.method = savedOuterMethod;
        }
    }

    // ---- Axis 3: Output Renderer (Direct 300Hz Q16 vs 1kHz ABCurves GRU Texture) ----
    DrawSectionHeading(zh ? "轴 3 · 输出渲染器与计数换算" : "Axis 3 · Output Renderer & Conversion", "Output Renderer", true, scale);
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
        ImGui::AlignTextToFramePadding();
        if (humStatus.dllLoaded) {
            ImGui::PushStyleColor(ImGuiCol_Text, kColSuccess);
            ImGui::Text(zh ? "已加载 (ABI v%u.%u · %s)" : "Loaded (ABI v%u.%u · %s)",
                humStatus.abiMajor, humStatus.abiMinor, humStatus.textureProfileName.c_str());
            ImGui::PopStyleColor();
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, kColWarning);
            ImGui::TextUnformatted(zh ? "未加载（运行时自动回退 300Hz Direct Q16）"
                                      : "Not loaded (falls back to 300Hz Direct Q16)");
            ImGui::PopStyleColor();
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
    const float scale = (std::max)(1.0f, ImGui::GetFontSize() / 14.5f);

    DrawSectionHeading(zh ? "KinematicTail · 动作收尾惯性" : "KinematicTail · Action Exit Motion", nullptr, true, scale);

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

    DrawSectionHeading(zh ? "手柄级目标切换" : "Controller-Grade Target Switching", "Switching Feel", true, scale);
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
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);

    DrawSectionHeading(zh ? "Embree 探头与滞空策略" : "Embree Peek & Airborne Policy",
                       embreeActive ? nullptr : (zh ? "(需 Mode 3)" : "(Mode 3)"),
                       embreeActive, scale);
    SettingRow(zh ? "Embree 探头抑制与架点" : "Embree Peek Hold");
    changed |= UICheckbox("##wbTacPeek", &tac.embreePeekHold);
    if (!embreeActive) {
        SettingTooltip(zh
            ? "当前全局可见性非 Mode 3 混合射线；可提前配置，切换至 Mode 3 后自动生效。"
            : "Current visibility mode is not Mode 3 Hybrid; editable now and activates in Mode 3.");
    }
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

    DrawSectionHeading(zh ? "反应门控与微偏移" : "Reaction Gate & Micro-Offset", nullptr, true, scale);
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
    if (DrawAppleButton(editBtnLabel, "##openWorkbenchBtn", ImVec2(editBtnW, ControlHeight()), AppleBtnTier::Secondary)) {
        auto& st = ModalState();
        st.ownerModalId = myModalOwnerId;
        st.LoadPreset(ref.presetId);
        st.searchBuf[0] = '\0';
        st.feedback.clear();
        st.feedbackIsError = false;
        st.pendingDeletePresetId = -1;
        st.lastConfigGeneration = OW::Config::configLoadGeneration.load(std::memory_order_acquire);
        const ImGuiID modalAnimAlphaId = ImGui::GetID("##wbModalAlpha");
        const ImGuiID modalAnimScaleId = ImGui::GetID("##wbModalScale");
        UI::Apple::Springs().Snap(modalAnimAlphaId, 0.0f);
        UI::Apple::Springs().Snap(modalAnimScaleId, UI::Apple::Context().reducedMotion ? 1.0f : 0.96f);
        ImGui::OpenPopup(modalTitle);
    }

    // ---- Centered Split-Pane Apple Sheet Modal ----
    auto& st = ModalState();
    const float scale = (std::max)(1.0f, ImGui::GetFontSize() / 14.5f);
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float maxW = (std::max)(640.0f, vp->WorkSize.x - 40.0f);
    const float maxH = (std::max)(440.0f, vp->WorkSize.y - 40.0f);
    const float modalW = (std::min)(1080.0f * scale, maxW);
    const float modalH = (std::min)(736.0f * scale, maxH);

    const ImGuiID modalAnimAlphaId = ImGui::GetID("##wbModalAlpha");
    const ImGuiID modalAnimScaleId = ImGui::GetID("##wbModalScale");
    const bool popupIsOpen = ImGui::IsPopupOpen(modalTitle);
    const float openAlpha = popupIsOpen
        ? UI::Apple::Springs().StepFromReducedMotionAware(
              modalAnimAlphaId, 0.0f, 1.0f, UI::Apple::kSpringDefault, -1.0f, UI::Apple::MotionChannel::Opacity)
        : 0.0f;
    const float openScale = popupIsOpen
        ? UI::Apple::Springs().StepFromReducedMotionAware(
              modalAnimScaleId, 0.96f, 1.0f, UI::Apple::kSpringDefault, -1.0f, UI::Apple::MotionChannel::Scale)
        : 0.96f;

    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(modalW, modalH), ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2((std::min)(760.0f * scale, maxW), (std::min)(500.0f * scale, maxH)),
                                        ImVec2(maxW, maxH));

    // Smoothly dim-to-focus scrim (§7, §12, §14) + frameless custom glass sheet
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, UI::Apple::WithAlpha(kColScrim, openAlpha));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale, 12.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, (std::max)(0.05f, openAlpha));

    const ImGuiWindowFlags modalFlags =
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoBackground;

    bool modalOpen = true;
    if (ImGui::BeginPopupModal(modalTitle, &modalOpen, modalFlags)) {
        st.wasModalOpen = true;
        const uint64_t gen = OW::Config::configLoadGeneration.load(std::memory_order_acquire);
        if (st.ownerModalId != myModalOwnerId || st.lastConfigGeneration != gen ||
            !OW::Config::FindBehaviorPreset(st.editingPresetId)) {
            st.ownerModalId = myModalOwnerId;
            st.LoadPreset(ref.presetId);
            st.lastConfigGeneration = gen;
        }

        // Escape closes modal (or disarms pending delete confirmation first)
        if (ImGui::IsKeyPressed(ImGuiKey_Escape) && !ImGui::IsAnyItemActive()) {
            if (st.pendingDeletePresetId >= 0) {
                st.pendingDeletePresetId = -1;
            } else {
                ImGui::CloseCurrentPopup();
            }
        }

        // ---- Materialize Sheet Backdrop + Soft Elevation Shadow (NeverLose 15px outer popup radius) ----
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        ImVec2 cardMin = winPos;
        ImVec2 cardMax(winPos.x + winSize.x, winPos.y + winSize.y);
        const ImVec2 cardCenter((cardMin.x + cardMax.x) * 0.5f, (cardMin.y + cardMax.y) * 0.5f);
        UI::Apple::ScaleRectFromAnchor(cardMin, cardMax, cardCenter, openScale);

        auto* winDl = ImGui::GetWindowDrawList();
        const float cardRounding = kRadiusPopup * scale;
        winDl->PushClipRectFullScreen();
        UI::Apple::DrawSoftShadow(winDl, cardMin, cardMax, cardRounding, 2.2f, openAlpha);
        UI::Apple::DrawGlassSurface(
            winDl, cardMin, cardMax, cardRounding,
            UI::Apple::WithAlpha(kColPopoverBg, openAlpha),
            UI::Apple::WithAlpha(kColSpecularTop, openAlpha),
            UI::Apple::WithAlpha(kColHairlineStrong, openAlpha),
            0.0f);
        winDl->PopClipRect();

        // ==== CUSTOM HEADER BAR (Quiet Display Title + Drag + Close Button) ====
        const float headerH = 38.0f * scale;
        const ImVec2 headerMin = ImGui::GetCursorScreenPos();
        const float availW = ImGui::GetContentRegionAvail().x;
        const ImVec2 headerMax(headerMin.x + availW, headerMin.y + headerH);

        // Close button (top-right, pointer-down 0.97 tactile scale)
        const float closeSize = 26.0f * scale;
        const ImVec2 closeMin(headerMax.x - closeSize, headerMin.y + (headerH - closeSize) * 0.5f - 2.0f * scale);
        ImGui::SetCursorScreenPos(closeMin);
        const bool closeBtnClicked = ImGui::InvisibleButton("##wbHeaderClose", ImVec2(closeSize, closeSize));
        const ImGuiID closeBtnId = ImGui::GetItemID();
        const bool closeHov = ImGui::IsItemHovered();
        const bool closeAct = ImGui::IsItemActive();

        const float closeHovT = UI::Apple::Springs().StepReducedMotionAware(
            closeBtnId ^ 0x7701u, closeHov ? 1.0f : 0.0f, UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Color);
        const float closeScale = UI::Apple::Springs().StepReducedMotionAware(
            closeBtnId ^ 0x7702u, closeAct ? 0.97f : 1.0f, UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);

        ImVec2 cbMin = closeMin;
        ImVec2 cbMax(closeMin.x + closeSize, closeMin.y + closeSize);
        const ImVec2 cbCenter((cbMin.x + cbMax.x) * 0.5f, (cbMin.y + cbMax.y) * 0.5f);
        UI::Apple::ScaleRectFromAnchor(cbMin, cbMax, cbCenter, closeScale);
        UI::Apple::DrawGlassSurface(
            winDl, cbMin, cbMax, kRadiusControl * scale,
            closeAct ? kColControlHot : UI::Apple::LerpColorU32(kColControl, kColControlHover, closeHovT),
            kColSpecularSubtle,
            UI::Apple::LerpColorU32(kColHairline, kColHairlineStrong, closeHovT));

        // Crisp vector X glyph inside close button
        const float xHalf = 4.2f * scale * closeScale;
        const ImU32 xCol = UI::Apple::LerpColorU32(kColTextMuted, kColText, closeHovT);
        winDl->AddLine(ImVec2(cbCenter.x - xHalf, cbCenter.y - xHalf),
                       ImVec2(cbCenter.x + xHalf, cbCenter.y + xHalf), xCol, 1.55f * scale);
        winDl->AddLine(ImVec2(cbCenter.x + xHalf, cbCenter.y - xHalf),
                       ImVec2(cbCenter.x - xHalf, cbCenter.y + xHalf), xCol, 1.55f * scale);
        if (closeHov)
            ImGui::SetTooltip("%s", zh ? "关闭工作台 (Esc)" : "Close Workbench (Esc)");
        if (closeBtnClicked) {
            st.pendingDeletePresetId = -1;
            ImGui::CloseCurrentPopup();
        }

        // Draggable header title strip (left of close button)
        const float dragW = (std::max)(80.0f, availW - closeSize - 12.0f * scale);
        ImGui::SetCursorScreenPos(headerMin);
        ImGui::InvisibleButton("##wbHeaderDrag", ImVec2(dragW, headerH - 4.0f * scale));
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
            const ImVec2 delta = ImGui::GetIO().MouseDelta;
            ImGui::SetWindowPos(ImVec2(winPos.x + delta.x, winPos.y + delta.y));
        }

        // Optical Section/Display Title (§15 negative tracking, zero header pill clutter)
        ImFont* dispFont = ResolveFont(gFontSection);
        const float dispFs = 17.0f * scale;
        const char* headerTitleText = zh ? "行为模式预设工作台" : "Behavior Preset Workbench";
        const ImVec2 titleSz = UI::Apple::CalcTrackedTextSize(dispFont, dispFs, headerTitleText, UI::Apple::kTrackingSection);
        UI::Apple::DrawTrackedText(
            winDl, dispFont, dispFs,
            ImVec2(headerMin.x, headerMin.y + (headerH - 4.0f * scale - titleSz.y) * 0.5f),
            kColTextVibrant, headerTitleText, UI::Apple::kTrackingSection);

        // Subtle hairline beneath header
        winDl->AddLine(
            ImVec2(headerMin.x, headerMax.y - 1.0f),
            ImVec2(headerMax.x, headerMax.y - 1.0f),
            kColRowDivider, 1.0f);

        ImGui::SetCursorScreenPos(ImVec2(headerMin.x, headerMax.y + 8.0f * scale));

        const float footerH = ControlHeight() + 20.0f * scale;
        const float bodyH = (std::max)(200.0f, ImGui::GetContentRegionAvail().y - footerH);
        const float splitGap = 12.0f * scale;
        const float leftW = std::clamp(availW * 0.28f, 232.0f * scale, 336.0f * scale);
        const float rightW = (std::max)(280.0f, availW - leftW - splitGap);

        // ==== LEFT PANE (~28%): Recessed Glass Master Sidebar (NeverLose 14px card) ====
        const ImVec2 leftMin = ImGui::GetCursorScreenPos();
        const ImVec2 leftMax(leftMin.x + leftW, leftMin.y + bodyH);
        UI::Apple::DrawGlassSurface(
            winDl, leftMin, leftMax, kRadiusCard * scale,
            kColChromeBg, 0, kColHairline, 0.0f);

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * scale, 10.0f * scale));
        ImGui::BeginChild("##wbLeftPane", ImVec2(leftW, bodyH),
                          ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        {
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputTextWithHint("##wbSearch", zh ? "搜索预设名 / 内核..." : "Search presets / kernel...",
                                     st.searchBuf, sizeof(st.searchBuf));
            ImGui::Dummy(ImVec2(0.0f, 3.0f * scale));

            // Action strip: + New | Duplicate | Delete (restrained 2-step delete confirmation §16)
            const int editingRefCount = OW::Config::CountBehaviorPresetReferences(st.editingPresetId);
            const bool canDelete = OW::Config::CanDeleteBehaviorPreset(st.editingPresetId);
            const bool deleteArmed = canDelete && (st.pendingDeletePresetId == st.editingPresetId);
            const float btnGap = 5.0f * scale;
            const float btnW3 = (std::max)(48.0f, (ImGui::GetContentRegionAvail().x - btnGap * 2.0f) / 3.0f);

            if (DrawAppleButton(zh ? "+ 新建" : "+ New", "##wbNewBtn", ImVec2(btnW3, ControlHeight()), AppleBtnTier::Secondary)) {
                st.pendingDeletePresetId = -1;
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
            if (DrawAppleButton(zh ? "复制" : "Duplicate", "##wbDupBtn", ImVec2(btnW3, ControlHeight()), AppleBtnTier::Secondary)) {
                st.pendingDeletePresetId = -1;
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
            const char* delLabel = deleteArmed
                ? (zh ? "确认?" : "Confirm?")
                : (zh ? "删除" : "Delete");
            if (DrawAppleButton(delLabel, "##wbDelBtn", ImVec2(btnW3, ControlHeight()),
                                deleteArmed ? AppleBtnTier::Danger : AppleBtnTier::Secondary,
                                canDelete)) {
                if (!deleteArmed) {
                    st.pendingDeletePresetId = st.editingPresetId;
                    st.feedback = zh ? "再次点击「确认?」将永久删除此自定义预设"
                                     : "Click 'Confirm?' again to permanently delete this preset";
                    st.feedbackIsError = true;
                } else {
                    const int delId = st.editingPresetId;
                    st.pendingDeletePresetId = -1;
                    if (OW::Config::DeleteBehaviorPreset(delId)) {
                        const auto& remaining = OW::Config::Read_behaviorPresets();
                        const int nextId = remaining.empty() ? kBuiltInPresetHitscanTrack : remaining.front().id;
                        st.LoadPreset(nextId);
                        st.feedback = zh ? "已删除预设" : "Deleted preset";
                        st.feedbackIsError = false;
                    }
                }
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                const auto* persistedEditing = OW::Config::FindBehaviorPreset(st.editingPresetId);
                if ((persistedEditing && persistedEditing->builtIn) || st.draft.builtIn) {
                    ImGui::SetTooltip("%s", zh ? "内置预设受保护，不可删除（可修改参数或恢复默认）。"
                                               : "Built-in presets are protected and cannot be deleted (you can edit or restore defaults).");
                } else if (editingRefCount > 0) {
                    ImGui::SetTooltip(zh ? "该预设正被 %d 处配置引用，请先解绑后再删除。"
                                         : "Protected: currently used by %d reference(s). Unbind before deleting.",
                                      editingRefCount);
                } else if (deleteArmed) {
                    ImGui::SetTooltip("%s", zh ? "再次点击永久删除此预设；按 Esc 或切换预设取消。"
                                               : "Click again to permanently delete; press Esc or switch presets to cancel.");
                } else {
                    ImGui::SetTooltip("%s", zh ? "删除此未被引用的自定义预设（需二次确认）。"
                                               : "Delete this unreferenced custom preset (requires confirmation).");
                }
            }

            ImGui::Dummy(ImVec2(0.0f, 5.0f * scale));
            {
                const ImVec2 sepP = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddLine(
                    sepP, ImVec2(sepP.x + ImGui::GetContentRegionAvail().x, sepP.y), kColHairline, 1.0f);
                ImGui::Dummy(ImVec2(0.0f, 5.0f * scale));
            }

            // Grouped scrollable preset list with smooth scroll-edge fades (§12)
            const ImVec2 listOrigin = ImGui::GetCursorScreenPos();
            const ImVec2 listAvail = ImGui::GetContentRegionAvail();
            ImGui::BeginChild("##wbPresetList", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
            const auto presetsSnap = OW::Config::Read_behaviorPresets();
            int visibleCount = 0;
            ImFont* capFont = ResolveFont(gFontCaption);
            ImFont* bodyFont = ResolveFont(gFontBody);
            ImFont* boldFont = ResolveFont(gFontBodyBold);
            const float capFs = 11.5f * scale;
            const float bodyFs = ImGui::GetFontSize();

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
                            ImGui::Dummy(ImVec2(0.0f, 7.0f * scale));
                        const ImVec2 ghPos = ImGui::GetCursorScreenPos();
                        const char* ghLabel = BehaviorLabel(kind, zh);
                        UI::Apple::DrawTrackedText(
                            ImGui::GetWindowDrawList(), capFont, capFs,
                            ImVec2(ghPos.x + 4.0f * scale, ghPos.y),
                            kColTextDim, ghLabel, UI::Apple::kTrackingCaption);
                        ImGui::Dummy(ImVec2(0.0f, capFs + 5.0f * scale));
                        groupHeaderDrawn = true;
                    }
                    ++visibleCount;

                    ImGui::PushID(preset.id);
                    const bool isEditing = (preset.id == st.editingPresetId);
                    const bool isBoundHere = (preset.id == ref.presetId);
                    const int refs = OW::Config::CountBehaviorPresetReferences(preset.id);

                    const float rowH = bodyFs + capFs + 18.0f * scale;
                    const ImVec2 pos = ImGui::GetCursorScreenPos();
                    const float rowW = ImGui::GetContentRegionAvail().x;
                    const bool clicked = ImGui::InvisibleButton("##presetRow", ImVec2(rowW, rowH));
                    const ImGuiID rowId = ImGui::GetItemID();
                    const bool rowHovered = ImGui::IsItemHovered();
                    const bool rowHeld = ImGui::IsItemActive();

                    const float selT = UI::Apple::Springs().StepReducedMotionAware(
                        rowId ^ 0x8101u, isEditing ? 1.0f : 0.0f,
                        UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Color);
                    const float hovT = UI::Apple::Springs().StepReducedMotionAware(
                        rowId ^ 0x8102u, (rowHovered && !isEditing) ? 1.0f : 0.0f,
                        UI::Apple::kSpringSnappy, -1.0f, UI::Apple::MotionChannel::Color);
                    const float rowPress = UI::Apple::Springs().StepReducedMotionAware(
                        rowId ^ 0x8103u, rowHeld ? 0.985f : 1.0f,
                        UI::Apple::kSpringPress, -1.0f, UI::Apple::MotionChannel::Scale);

                    auto* draw = ImGui::GetWindowDrawList();
                    ImVec2 rMin = pos;
                    ImVec2 rMax(pos.x + rowW, pos.y + rowH);
                    const ImVec2 rCenter((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f);
                    UI::Apple::ScaleRectFromAnchor(rMin, rMax, rCenter, rowPress);
                    const float rowRounding = kRadiusNavPill * scale;

                    // Quiet NeverLose selection pill (kColNavSelected, no crimson wash or thick bar)
                    if (selT > 0.01f) {
                        UI::Apple::DrawGlassSurface(
                            draw, rMin, rMax, rowRounding,
                            UI::Apple::WithAlpha(kColNavSelected, selT),
                            UI::Apple::WithAlpha(kColSpecularSubtle, selT),
                            UI::Apple::WithAlpha(kColHairlineStrong, selT * 0.7f));
                    } else if (hovT > 0.01f) {
                        draw->AddRectFilled(
                            rMin, rMax,
                            UI::Apple::WithAlpha(kColControl, hovT * 0.52f),
                            rowRounding);
                    }

                    const float padX = 10.0f * scale;

                    // Quiet right-aligned mono reference counter (zero bordered pill clutter)
                    ImFont* monoFont = ResolveFont(gFontMono);
                    const float monoFs = 11.5f * scale;
                    char refTag[24]{};
                    std::snprintf(refTag, sizeof(refTag), zh ? "引用 %d" : "%d", refs);
                    const ImVec2 refSz = monoFont->CalcTextSizeA(monoFs, FLT_MAX, 0.0f, refTag);
                    const float titleMaxX = rMax.x - refSz.x - 12.0f * scale;

                    float nameStartX = rMin.x + padX;
                    if (isBoundHere) {
                        const float dotR = 2.8f * scale;
                        draw->AddCircleFilled(
                            ImVec2(nameStartX + dotR, rMin.y + 6.0f * scale + bodyFs * 0.52f),
                            dotR, kColAccent, 14);
                        nameStartX += dotR * 2.0f + 6.0f * scale;
                    }

                    draw->PushClipRect(ImVec2(nameStartX, rMin.y), ImVec2((std::max)(nameStartX, titleMaxX), rMax.y), true);
                    draw->AddText(
                        isEditing ? boldFont : bodyFont, bodyFs,
                        ImVec2(nameStartX, rMin.y + 5.5f * scale),
                        isEditing ? kColTextVibrant : UI::Apple::LerpColorU32(kColTextMuted, kColText, hovT),
                        preset.name.c_str());
                    draw->PopClipRect();

                    const ImU32 refCol = isEditing
                        ? kColTextMuted
                        : (refs > 0 ? kColTextDim : UI::Apple::WithAlpha(kColTextDim, 0.65f));
                    draw->AddText(
                        monoFont, monoFs,
                        ImVec2(rMax.x - refSz.x - 8.0f * scale, rMin.y + 6.5f * scale),
                        refCol, refTag);

                    // Line 2: 3-axis badge + Built-in/Custom
                    const std::string axesShort = FormatMotionAxesShort(preset, zh);
                    char subLine[128]{};
                    std::snprintf(subLine, sizeof(subLine), "%s · %s",
                                  axesShort.c_str(),
                                  preset.builtIn ? (zh ? "内置" : "Built-in") : (zh ? "自定义" : "Custom"));
                    draw->PushClipRect(ImVec2(rMin.x + padX, rMin.y), ImVec2(rMax.x - 8.0f * scale, rMax.y), true);
                    draw->AddText(capFont, capFs,
                                  ImVec2(rMin.x + padX, rMin.y + bodyFs + 8.0f * scale),
                                  isEditing ? kColTextMuted : kColTextDim, subLine);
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
                    ImGui::Dummy(ImVec2(0.0f, 2.0f * scale));
                }
            }
            if (visibleCount == 0) {
                ImGui::Spacing();
                ImGui::TextDisabled("%s", zh ? "无匹配预设" : "No matching presets");
            }
            const float listScrollY = ImGui::GetScrollY();
            const float listScrollMaxY = ImGui::GetScrollMaxY();
            ImGui::EndChild();

            // Smooth scroll-edge fades over list edges (§12)
            UI::Apple::DrawScrollEdgeFades(
                ImGui::GetWindowDrawList(),
                listOrigin, ImVec2(listOrigin.x + listAvail.x, listOrigin.y + listAvail.y),
                kColChromeBg, listScrollY, listScrollMaxY, 22.0f * scale);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();

        ImGui::SameLine(0.0f, splitGap);

        // ==== RIGHT PANE (~72%): Elevated Glass Inspector (NeverLose 14px card) ====
        const ImVec2 rightMin = ImGui::GetCursorScreenPos();
        const ImVec2 rightMax(rightMin.x + rightW, rightMin.y + bodyH);
        UI::Apple::DrawGlassSurface(
            winDl, rightMin, rightMax, kRadiusCard * scale,
            kColCardBg, kColSpecularTop, kColHairline, 0.30f);

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * scale, 10.0f * scale));
        ImGui::BeginChild("##wbRightPane", ImVec2(rightW, bodyH),
                          ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        {
            const int curRefs = OW::Config::CountBehaviorPresetReferences(st.editingPresetId);

            // Clean Inspector Header: Preset Name Input + Quiet Inline Metadata (summary in hover tooltip only)
            char metaText[64]{};
            std::snprintf(metaText, sizeof(metaText),
                          zh ? "%s · 引用 %d%s" : "%s · %d refs%s",
                          st.draft.builtIn ? (zh ? "内置" : "Built-in") : (zh ? "自定义" : "Custom"),
                          curRefs,
                          st.dirty ? " *" : "");
            ImFont* metaFont = ResolveFont(gFontCaption);
            const float metaFs = 12.0f * scale;
            const float metaW = metaFont->CalcTextSizeA(metaFs, FLT_MAX, 0.0f, metaText).x + 8.0f * scale;

            SettingRow(zh ? "预设名称" : "Preset Name", 92.0f);
            const float nameW = MaxFloat(120.0f, ImGui::GetContentRegionAvail().x - metaW - 8.0f * scale);
            ImGui::SetNextItemWidth(nameW);
            if (ImGui::InputText("##wbPresetName", st.nameBuf, sizeof(st.nameBuf))) {
                st.draft.name = NormalizeUiPresetName(st.nameBuf, "Behavior Preset", -1);
                st.RefreshDirtyFlag();
            }
            if (st.draft.builtIn) {
                const char* summary = BuiltInBehaviorPresetSummary(st.draft.id, zh);
                if (summary && *summary)
                    SettingTooltip(summary);
            }

            ImGui::SameLine(0.0f, 8.0f * scale);
            ImGui::AlignTextToFramePadding();
            ImGui::PushFont(metaFont);
            ImGui::PushStyleColor(ImGuiCol_Text, st.dirty ? kColWarning : kColTextDim);
            ImGui::TextUnformatted(metaText);
            ImGui::PopStyleColor();
            ImGui::PopFont();
            if (st.draft.builtIn) {
                const char* summary = BuiltInBehaviorPresetSummary(st.draft.id, zh);
                if (summary && *summary)
                    SettingTooltip(summary);
            }

            ImGui::Dummy(ImVec2(0.0f, 5.0f * scale));

            // 5-Section Apple Segmented Control (replaces raw ImGui blue BeginTabBar!)
            const char* tabLabelsZh[5] = {
                "基础与火控", "骨骼策略", "L3 运动与渲染", "尾迹与切人", "L2 战术策略"
            };
            const char* tabLabelsEn[5] = {
                "Semantics & Fire", "Bone Policy", "L3 Motion", "Tail & Switch", "L2 Tactical"
            };
            if (DrawAppleSegmentedControl("##wbSegmentedTabs", st.activeTab, zh ? tabLabelsZh : tabLabelsEn, 5, scale)) {
                UI::Apple::Springs().Snap(ImGui::GetID("##wbTabFade"), 0.45f);
            }

            const float tabAlpha = UI::Apple::Springs().StepFromReducedMotionAware(
                ImGui::GetID("##wbTabFade"), 1.0f, 1.0f,
                UI::Apple::kSpringReducedFade, -1.0f, UI::Apple::MotionChannel::Opacity);

            // Scrollable Inspector Body with smooth scroll-edge fades (§12)
            const ImVec2 tabAreaMin = ImGui::GetCursorScreenPos();
            const ImVec2 tabAreaAvail = ImGui::GetContentRegionAvail();
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (std::clamp)(tabAlpha, 0.35f, 1.0f));
            ImGui::BeginChild("##wbTabBodyScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
            bool draftEdited = false;
            switch (st.activeTab) {
            case 0: draftEdited |= DrawSectionSemanticsAndFire(st.draft, zh); break;
            case 1: draftEdited |= DrawSectionBonePolicy(st.draft, zh); break;
            case 2: draftEdited |= DrawSectionMotionAndConvergence(st.draft, zh); break;
            case 3: draftEdited |= DrawSectionTailAndSwitching(st.draft, zh); break;
            case 4: draftEdited |= DrawSectionTacticalPolicies(st.draft, zh); break;
            default: draftEdited |= DrawSectionSemanticsAndFire(st.draft, zh); break;
            }
            if (draftEdited) {
                NormalizeBehaviorPreset(st.draft);
                st.RefreshDirtyFlag();
            }
            const float bodyScrollY = ImGui::GetScrollY();
            const float bodyScrollMaxY = ImGui::GetScrollMaxY();
            ImGui::EndChild();
            ImGui::PopStyleVar();

            UI::Apple::DrawScrollEdgeFades(
                ImGui::GetWindowDrawList(),
                tabAreaMin, ImVec2(tabAreaMin.x + tabAreaAvail.x, tabAreaMin.y + tabAreaAvail.y),
                kColCardBg, bodyScrollY, bodyScrollMaxY, 22.0f * scale);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();

        // ==== BOTTOM ACTION BAR ====
        ImGui::Dummy(ImVec2(0.0f, 6.0f * scale));
        {
            const ImVec2 fSep = ImGui::GetCursorScreenPos();
            winDl->AddLine(fSep, ImVec2(fSep.x + availW, fSep.y), kColRowDivider, 1.0f);
            ImGui::Dummy(ImVec2(0.0f, 6.0f * scale));
        }

        const int syncRefs = OW::Config::CountBehaviorPresetReferences(st.editingPresetId);
        char saveLabel[96]{};
        std::snprintf(saveLabel, sizeof(saveLabel),
                      zh ? "保存更改（同步 %d 处引用）" : "Save Changes (syncs %d refs)",
                      syncRefs);

        if (DrawAppleButton(saveLabel, "##wbSaveBtn", ImVec2(0.0f, ControlHeight()), AppleBtnTier::Primary)) {
            st.pendingDeletePresetId = -1;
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

        ImGui::SameLine(0.0f, 8.0f * scale);
        if (DrawAppleButton(zh ? "另存为新预设" : "Save As New", "##wbSaveNewBtn", ImVec2(0.0f, ControlHeight()), AppleBtnTier::Secondary)) {
            st.pendingDeletePresetId = -1;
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

        ImGui::SameLine(0.0f, 8.0f * scale);
        if (DrawAppleButton(zh ? "恢复默认" : "Restore Defaults", "##wbRestoreBtn", ImVec2(0.0f, ControlHeight()), AppleBtnTier::Secondary)) {
            st.pendingDeletePresetId = -1;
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
            ImGui::SameLine(0.0f, 8.0f * scale);
            if (DrawAppleButton(zh ? "选用此预设" : "Use Preset", "##wbUseBtn", ImVec2(0.0f, ControlHeight()), AppleBtnTier::Secondary)) {
                st.pendingDeletePresetId = -1;
                ref.presetId = st.editingPresetId;
                resultChanged = true;
                st.feedback = zh ? "已绑定到当前槽位" : "Bound to current slot";
                st.feedbackIsError = false;
            }
        }

        const char* closeLabel = zh ? "关闭" : "Close";
        const float closeW = (std::max)(74.0f * scale, ImGui::CalcTextSize(closeLabel).x + 26.0f * scale);
        const float closeX = ImGui::GetWindowContentRegionMax().x - closeW;

        if (!st.feedback.empty()) {
            ImGui::SameLine(0.0f, 10.0f * scale);
            const float feedbackAvailW = closeX - ImGui::GetCursorPosX() - 10.0f * scale;
            if (feedbackAvailW > 40.0f * scale) {
                const ImVec2 fbMin = ImGui::GetCursorScreenPos();
                const float rowH = ControlHeight();
                const ImU32 fbFg = st.feedbackIsError ? kColDanger : kColSuccess;
                ImFont* fbFont = ResolveFont(gFontCaption);
                const float fbFs = 12.0f * scale;
                const ImVec2 fbSize = fbFont->CalcTextSizeA(fbFs, FLT_MAX, 0.0f, st.feedback.c_str());
                const ImVec2 fbMax(fbMin.x + feedbackAvailW, fbMin.y + rowH);
                ImGui::PushFont(fbFont);
                ImGui::PushStyleColor(ImGuiCol_Text, fbFg);
                ImGui::RenderTextEllipsis(
                    winDl,
                    ImVec2(fbMin.x, fbMin.y + (rowH - fbSize.y) * 0.5f),
                    fbMax, fbMax.x,
                    st.feedback.c_str(), nullptr, &fbSize);
                ImGui::PopStyleColor();
                ImGui::PopFont();
                ImGui::Dummy(ImVec2((std::min)(feedbackAvailW, fbSize.x), rowH));
                if (fbSize.x > feedbackAvailW && ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", st.feedback.c_str());
            }
        }

        ImGui::SameLine();
        if (closeX > ImGui::GetCursorPosX() + 8.0f) {
            ImGui::SetCursorPosX(closeX);
        }
        if (DrawAppleButton(closeLabel, "##wbCloseBtn", ImVec2(closeW, ControlHeight()), AppleBtnTier::Ghost)) {
            st.pendingDeletePresetId = -1;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    } else if (st.wasModalOpen && st.ownerModalId == myModalOwnerId) {
        st.wasModalOpen = false;
        st.pendingDeletePresetId = -1;
    }

    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();

    ImGui::PopID();
    return resultChanged;
}

} // namespace UI
