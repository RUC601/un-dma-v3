#pragma once
#include "ui/EditorSupport.hpp"
#include "ui/ResponseCurveEditor.hpp"
#include <imgui.h>
#include <cstdio>

namespace UI::AimPlanEditor {
using namespace OW;
inline bool Float(const char* label,const char* id,float& v,float lo,float hi,const char* unit="") {
    SettingRow(label); PushControlWidth();
    const bool changed=UISlider(id,&v,lo,hi,Number(2,unit));
    ImGui::PopItemWidth(); return changed;
}
inline bool Double(const char* label,double& v,float lo,float hi) {
    float f=float(v); ImGui::PushID(label);
    const bool changed=Float(label,"##value",f,lo,hi);
    if(changed) v=f; ImGui::PopID(); return changed;
}
inline bool Heroes(const char* id,std::vector<uint64_t>& heroes,const AimPlan::Plan* plan=nullptr,uint64_t ownGroup=0) {
    return UIHeroMultiSelect(id, heroes, plan, ownGroup);
}
inline bool Motion(AimPlan::Motion& m,bool chooseMethod=true,bool showAngularSpeedScale=true) {
    bool changed=false;
    m.method = std::clamp(m.method, 0, AimPlan::kMotionMethodCount - 1);
    if(chooseMethod) { SettingRow("Motion kernel"); PushControlWidth();
    changed|=UISelect("##motionMethod",&m.method,kAimMethod,IM_ARRAYSIZE(kAimMethod)); ImGui::PopItemWidth(); }
    if (showAngularSpeedScale)
        changed|=Float("Kernel speed scale","##methodScale",m.angularSpeedScale,0,300," %");
    if(m.method==0) {
        changed|=Float("PID P","##p",m.pidP,0,2);
        changed|=Float("PID I","##i",m.pidI,0,.5f);
        changed|=Float("PID D","##d",m.pidD,0,1);
        changed|=Float("Integral limit","##integral",m.pidMaxIntegral,1,50);
        changed|=Float("Cruise speed","##cruise",m.hybridConstantSpeedDeg,0,7200," deg/s");
        changed|=Float("Max angular speed","##maxSpeed",m.hybridMaxSpeedDeg,0,7200," deg/s");
        changed|=Float("Acceleration","##hybridAccel",m.hybridAccelerationDeg,0,100000," deg/s2");
        changed|=Float("Deceleration","##decel",m.hybridDecelerationDeg,0,100000," deg/s2");
        changed|=Float("Near angle","##hybridNear",m.hybridNearRadiusDeg,.001f,180," deg");
        changed|=Float("Motion gain","##motionGain",m.hybridTargetMotionGain,0,10);
        changed|=Float("Sudden motion boost","##boost",m.hybridSuddenMotionBoost,0,10);
        changed|=Float("Deadzone","##hybridDeadzone",m.hybridDeadzoneDeg,0,180," deg");
    }
    if(m.method==1) {
        SettingRow("Linear / Proportional Mode");
        changed|=UICheckbox("##responsePropMode",&m.responseCurveProportionalMode);
        if(!m.responseCurveProportionalMode)
            changed|=UI::ResponseCurveEditor(m.responseCurve);
    }
    if(m.method==2) {
        SettingRow("Bezier points"); PushControlWidth();
        changed|=UISlider("##points",&m.bezierControlPoints,2,6,Number(0)); ImGui::PopItemWidth();
        changed|=Float("Bezier curvature","##curve",m.bezierCurvature,0,1);
        changed|=Float("Bezier speed","##bezierSpeed",m.bezierSpeed,10.0f,3600.0f," deg/s");
    }
    return changed;
}
inline bool HealthLimits(OW::Config::HeroPreset& preset) {
    auto& s = preset.aimPlan.selection;
    bool changed = false;
    changed |= Float("Minimum HP", "##minHP", s.minHealth, 0, 2000, " HP");
    changed |= Float("Maximum HP (0 = any)", "##maxHP", s.maxHealth, 0, 2000, " HP");
    return changed;
}

inline bool SelectionRuleList(const char* sectionLabel,
                              const char* tooltipText,
                              const char* addButtonLabel,
                              const char* idPrefix,
                              std::vector<AimPlan::SelectionRule>& rules) {
    static const char* measures[] = {
        "Selected heroes", "Full health", "Visible",
        "Health range", "Distance range", "Angle range"
    };
    bool changed = false;
    ImGui::PushID(idPrefix);
    SettingRow(sectionLabel);
    if (ImGui::SmallButton(L(addButtonLabel)) && rules.size() < AimPlan::kMaxSelectionRules) {
        AimPlan::SelectionRule rule{};
        rule.measure = static_cast<int>(AimPlan::RuleMeasure::Hero);
        rules.push_back(std::move(rule));
        changed = true;
    }
    SettingTooltip(L(tooltipText));
    int removeIndex = -1;
    for (size_t i = 0; i < rules.size(); ++i) {
        auto& rule = rules[i];
        ImGui::PushID(static_cast<int>(i));
        SettingRow("Rule condition");
        PushControlWidth();
        const int previousMeasure = rule.measure;
        if (UISelect("##measure", &rule.measure, measures, IM_ARRAYSIZE(measures))) {
            if (rule.measure != previousMeasure) {
                rule.heroes.clear();
                rule.minValue = 0.0f;
                rule.maxValue = 0.0f;
            }
            changed = true;
        }
        ImGui::PopItemWidth();
        if (rule.measure == static_cast<int>(AimPlan::RuleMeasure::Hero)) {
            changed |= Heroes("##ruleHeroes", rule.heroes);
        } else if (rule.measure == static_cast<int>(AimPlan::RuleMeasure::Health)) {
            changed |= Float("Minimum HP", "##ruleMinHp", rule.minValue, 0.0f, 2000.0f, " HP");
            changed |= Float("Maximum HP (0 = any)", "##ruleMaxHp", rule.maxValue, 0.0f, 2000.0f, " HP");
        } else if (rule.measure == static_cast<int>(AimPlan::RuleMeasure::Distance)) {
            changed |= Float("Min Distance", "##ruleMinDist", rule.minValue, 0.0f, 500.0f, " m");
            changed |= Float("Max Distance (0 = any)", "##ruleMaxDist", rule.maxValue, 0.0f, 500.0f, " m");
        } else if (rule.measure == static_cast<int>(AimPlan::RuleMeasure::Angle)) {
            changed |= Float("Min Angle", "##ruleMinAngle", rule.minValue, 0.0f, 180.0f, " deg");
            changed |= Float("Max Angle (0 = any)", "##ruleMaxAngle", rule.maxValue, 0.0f, 180.0f, " deg");
        }
        if (ImGui::SmallButton(L("Remove rule")))
            removeIndex = static_cast<int>(i);
        ImGui::PopID();
    }
    if (removeIndex >= 0) {
        rules.erase(rules.begin() + removeIndex);
        changed = true;
    }
    ImGui::PopID();
    return changed;
}

inline bool Policy(OW::Config::HeroPreset& preset,
                   bool weightedRanking = true,
                   bool includeHealthLimits = true) {
    auto& p=preset.aimPlan; auto& s=p.selection; bool changed=false;
    AimPlan::MaterializeLegacyRules(s);
    AimPlan::Normalize(p);
    bool rulesChanged = false;
    rulesChanged |= SelectionRuleList(
        "Only rules",
        "Only: target must satisfy every Only rule. An empty hero rule selects nobody.",
        "Add Only rule",
        "onlyRules",
        s.onlyRules);
    rulesChanged |= SelectionRuleList(
        "Prefer rules",
        "Prefer: targets matching any Prefer rule rank ahead of others. An active minimum lock expires first.",
        "Add Prefer rule",
        "preferRules",
        s.preferRules);
    if (rulesChanged) {
        AimPlan::SyncLegacySelectionSummary(s);
        AimPlan::Normalize(p);
        changed = true;
    }
    if (includeHealthLimits)
        changed |= HealthLimits(preset);
    if(weightedRanking && preset.priority==3) {
        changed|=Float("Angle weight","##angleWeight",s.angleWeight,0,100);
        SettingTooltip(L("Smart compares normalized angle, distance and remaining health fraction. Zero weights use angle."));
        changed|=Float("Distance weight","##distanceWeight",s.distanceWeight,0,100);
        changed|=Float("Health weight","##healthWeight",s.healthWeight,0,100);
    }
    return changed;
}
inline bool Editor(OW::Config::HeroPreset& preset) {
    bool changed=false; auto& p=preset.aimPlan;
    const bool zh = OW::Config::uiLanguage == 1;
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI::Theme::kColText), "%s",
                       zh ? "目标英雄例外规则" : "Target Hero Exceptions");
    ImGui::SetItemTooltip("%s", L("Hero exceptions change settings for the selected heroes."));
    ImGui::TextDisabled("%s", zh
        ? "默认运动配方由上方「行为预设工作台」统一管理；此处仅配置针对特定敌方英雄的例外覆盖。"
        : "Default motion comes from the Behavior Preset Workbench; configure per-target hero overrides below.");
    ImGui::Spacing();
    int remove=-1;
    for(size_t i=0;i<p.groups.size();++i) {
        auto& g=p.groups[i]; ImGui::PushID(reinterpret_cast<void*>(uintptr_t(g.id)));
        std::string summary=g.name+" ("+std::to_string(g.heroes.size())+")";
        summary+=" / "; summary+=L(g.overrideMotion?"Motion override":"Inherited motion");
        if(g.overrideLimits) {summary+=" / ";summary+=L("Range override");}
        if(g.overrideAimPoint) {summary+=" / ";summary+=L("Aim point override");}
        const std::string groupId="##targetRule-"+std::to_string(g.id);
        if(ImGui::TreeNodeEx(groupId.c_str(),0,"%s",summary.c_str())) {
            char name[128]; std::snprintf(name,sizeof(name),"%s",g.name.c_str());
            ImGui::SetNextItemWidth(-1); if(ImGui::InputText("##name",name,sizeof(name))) {g.name=name;changed=true;}
            changed|=Heroes("##exceptionHeroes",g.heroes,&p,g.id);
            ImGui::SetItemTooltip("%s", L("Unchecked sections inherit the current default. A hero can belong to one exception."));
            if (ImGui::BeginTabBar("##heroOverrideSections")) {
                if (ImGui::BeginTabItem(L("Target Rule Overrides"))) {
                    const bool wasLimits=g.overrideLimits;
                    changed|=UICheckbox(L("Override range and health"),&g.overrideLimits);
                    if(!wasLimits && g.overrideLimits) g.limits={preset.minDistance,preset.maxDistance,preset.fov,p.selection.minHealth,p.selection.maxHealth};
                    if(g.overrideLimits) {
                        changed|=Float("FOV (deg)","##fov",g.limits.fov,0,180," deg");
                        changed|=Float("Min Distance","##minDist",g.limits.minDistance,0,500," m");
                        changed|=Float("Max Distance (0 = any)","##maxDist",g.limits.maxDistance,0,500," m");
                        changed|=Float("Minimum HP","##minHP",g.limits.minHealth,0,2000," HP");
                        changed|=Float("Maximum HP (0 = any)","##maxHP",g.limits.maxHealth,0,2000," HP");
                    }
                    const bool wasPoint=g.overrideAimPoint;
                    changed|=UICheckbox(L("Override aim point"),&g.overrideAimPoint);
                    if(!wasPoint && g.overrideAimPoint)
                        g.point={uint16_t(preset.aimBoneMask),static_cast<int>(OW::PredictionOverrideMode::Auto)};
                    if(g.overrideAimPoint) {
                        int bone=g.point.boneMask==1?1:g.point.boneMask==2?2:g.point.boneMask==4?0:3;
                        static const char* bones[]={"Chest","Head","Neck","Closest"};
                        SettingRow("Aim Bone"); PushControlWidth();
                        if(UISelect("##bone",&bone,bones,4)) {g.point.boneMask=bone==0?4:bone==1?1:bone==2?2:7;changed=true;} ImGui::PopItemWidth();
                        g.point.predictionMode = static_cast<int>(OW::PredictionOverrideMode::Auto);
                    }
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem(L("Behavior Overrides"))) {
                    const bool wasMotion=g.overrideMotion;
                    changed|=UICheckbox(L("Override motion"),&g.overrideMotion);
                    if(!wasMotion && g.overrideMotion) {
                        g.motion=Config::ResolveBehaviorPreset(preset.behaviorRef).motionParams;
                    }
                    if(g.overrideMotion) changed|=Motion(g.motion,true,true);
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
            if(ImGui::SmallButton(L("Remove hero exception"))) remove=int(i);
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if(remove>=0) {p.groups.erase(p.groups.begin()+remove);changed=true;}
    ImGui::BeginDisabled(p.groups.size()>=AimPlan::kMaxGroups);
    if(ImGui::Button(L("Add hero exception"))) {
        AimPlan::Group g; g.id=1;
        while(std::any_of(p.groups.begin(),p.groups.end(),[&](const auto& old){return old.id==g.id;})) ++g.id;
        g.name=L("Hero exception"); g.motion=Config::ResolveBehaviorPreset(preset.behaviorRef).motionParams;
        g.limits={preset.minDistance,preset.maxDistance,preset.fov,p.selection.minHealth,p.selection.maxHealth};
        g.point={uint16_t(preset.aimBoneMask),static_cast<int>(OW::PredictionOverrideMode::Auto)};
        p.groups.push_back(std::move(g));changed=true;
    }
    ImGui::EndDisabled();
    if(changed) AimPlan::Normalize(p); return changed;
}
} // namespace UI::AimPlanEditor
