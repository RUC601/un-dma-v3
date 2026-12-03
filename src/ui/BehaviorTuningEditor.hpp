#pragma once
#include "ui/AimPlanEditor.hpp"
#include "output/OutputRuntime.hpp"
#include "output/DeviceCapabilities.hpp"

namespace UI {
inline bool BehaviorTuningEditor(OW::Config::AimBehaviorTuning& t,int behavior,
                                 bool showFirePolicy = true) {
    using namespace AimPlanEditor;
    bool changed=false;
    changed|=Float("Speed Scale","##smooth",t.smooth,0,100," %");
    changed|=Float("Base Speed Scale","##base",t.baseSpeed,0,100," %");
    changed|=Float("Pitch Scale","##pitch",t.pitchScale,.1f,3);
    if (showFirePolicy) {
        static const char* const userFireModes[] = {
            "Keep Firing", "Single Shot", "Tracking With Hold"
        };
        const auto policy = OW::ClampFirePolicy(t.firePolicy);
        int mode = policy == OW::FirePolicyType::KeepFiring ? 0
            : policy == OW::FirePolicyType::SingleShot ? 1
            : policy == OW::FirePolicyType::TrackingWithHold ? 2 : -1;
        if (mode < 0) {
            SettingRow("Fire Policy");
            ImGui::TextDisabled("Legacy: %s", OW::FirePolicyName(policy));
            ImGui::SetItemTooltip("Select a new Fire Behavior to migrate this mode.");
            SettingRow("Migrate to");
            mode = 2;
        } else {
            SettingRow("Fire Policy");
        }
        PushControlWidth();
        if(UISelect("##policy",&mode,userFireModes,IM_ARRAYSIZE(userFireModes))) {
            t.firePolicy = mode == 0
                ? static_cast<int>(OW::FirePolicyType::KeepFiring)
                : mode == 1
                    ? static_cast<int>(OW::FirePolicyType::SingleShot)
                    : static_cast<int>(OW::FirePolicyType::TrackingWithHold);
            t.keepFiring=t.firePolicy==static_cast<int>(OW::FirePolicyType::KeepFiring) ||
                t.firePolicy==static_cast<int>(OW::FirePolicyType::TrackingWithHold);
            t.autoshot=t.firePolicy==static_cast<int>(OW::FirePolicyType::SingleShot);
            changed=true;
        }
        ImGui::PopItemWidth();
        if ((behavior == 1 || behavior == 2 || behavior == 4) &&
            OW::ClampFirePolicy(t.firePolicy) == OW::FirePolicyType::TrackingWithHold) {
            ImGui::TextColored(ImVec4(0.96f, 0.72f, 0.24f, 1.0f), "%s",
                OW::Config::uiLanguage == 1
                    ? "提示：按住跟枪策略用于 Tracking，Flick 模式建议选 Single Shot 或 Keep Firing"
                    : "Note: Tracking With Hold is intended for Tracking; Flick works best with Single Shot or Keep Firing.");
        }
    }
    SettingRow(OW::Config::uiLanguage == 1 ? "命中框内停止助力" : "Stop Assist Inside Hitbox");
    changed |= UICheckbox("##stopAssistInsideHitbox", &t.stopAssistInsideHitbox);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", OW::Config::uiLanguage == 1
            ? "开启：准星进入允许命中框边缘即停止拉枪（仅保留微幅跟随）。\n关闭：进入命中框后继续平滑拉向所选骨骼中心（适合抛物线/大体积弹道，如毛妹右键、西格玛左键/E）。"
            : "ON: Stop pulling once crosshair enters an allowed hitbox edge (light motion follow only).\nOFF: Continue pulling smoothly toward the guidance bone center inside the hitbox (recommended for slow/arcing/large projectiles).");
    }
    if(behavior==1||behavior==2||behavior==4) {
        SettingRow("Release to fire");changed|=UICheckbox("##releaseToFire",&t.releaseToFire);
        if(t.releaseToFire) {
            const char* sources[]={"Hold manually","Charge automatically"};int source=t.autoCharge?1:0;
            SettingRow("Charge control");PushControlWidth();
            if(UISelect("##chargeControl",&source,sources,2)) {t.autoCharge=source==1;changed=true;}
            ImGui::PopItemWidth();
            if (BeginSettingTooltip()) {
                ImGui::TextUnformatted(L(t.autoCharge
                    ?"Automatic charging needs a separate aim activation key. Stopping releases the owned button."
                    :"Hold the fire button. Release and press it again after each assisted shot."));
                if(!t.autoCharge && (!V2::Output::SupportsMouseMask(V2::Output::ActiveRuntimeSnapshot().descriptor)||!V2::Output::ActivePhysicalInput().available))
                    ImGui::TextUnformatted(L("Manual release is unavailable: this output device needs physical-button monitoring and masking."));
                EndSettingTooltip();
            }
            if(t.autoCharge) {
                const char* timings[]={"While holding the auxiliary key","After releasing the auxiliary key"};
                SettingRow("Aim and fire timing");PushControlWidth();
                changed|=UISelect("##releaseExecution",&t.releaseExecution,timings,2);
                ImGui::PopItemWidth();
                if(t.releaseExecution==1) {
                    changed|=Float("Release aim limit","##releaseAimLimit",t.releaseAimTimeoutMs,50,5000," ms");
                    SettingTooltip(L("Hold to charge anywhere. Release to aim and fire once. With no target, or when the aim limit expires, fire at the current crosshair."));
                }
            }
            changed|=Float("Minimum fire charge","##chargeMin",t.minCharge,0,150," %");
            if (t.maxCharge < t.minCharge) t.maxCharge = t.minCharge;
            changed|=Float("Maximum fire charge","##chargeMax",t.maxCharge,0,150," %");
            if (t.maxCharge < t.minCharge) t.maxCharge = t.minCharge;
            changed|=Float("Charge fallback wait","##chargeFallback",t.chargeFallbackMs,0,10000," ms");

        }
        changed|=Float("Shot Clamp","##shotClamp",t.flickShotClampMs,0,1000," ms");
        changed|=Float("Post-fire Delay","##postFire",t.flickPostFireDelayMs,0,500," ms");
        SettingRow("Trajectory Wait");changed|=UICheckbox("##trajectory",&t.flickTrajectoryWait);
        if(t.flickTrajectoryWait) {
            changed|=Float("Wait Limit","##wait",t.flickTrajectoryWaitMs,0,3000," ms");
            changed|=Float("Apex Window","##apex",t.flickTrajectoryApexWindowMs,0,1000," ms");
        }
    }
    const bool humanizerActive = OW::Config::IsHumanizerSelected();
    if(behavior==0||behavior==3) {
        changed|=Float("Deadzone","##deadzone",t.trackingDeadzone,0,250," px");
        ImGui::BeginDisabled(humanizerActive);
        SettingRow("Start Speed Limit");changed|=UICheckbox("##startLimit",&t.startLimiter.enabled);
        if(humanizerActive) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", OW::Config::uiLanguage == 1
                ? "(1kHz 拟人启用时自动禁用)"
                : "(Disabled when Humanizer active)");
        }
        if(t.startLimiter.enabled) {
            changed|=Float("Initial Speed Cap","##startCap",t.startLimiter.initialCapDegPerSec,0,3600," deg/s");
            changed|=Float("Cap Rise","##capRise",t.startLimiter.capRiseDegPerSec2,0,100000," deg/s2");
            SettingRow("Restart On Target Change");changed|=UICheckbox("##restart",&t.startLimiter.restartOnTargetChange);
        }
        ImGui::EndDisabled();
    }
    if(behavior==2) {
        const char* methods[]={"Inherit","Linear","PID","Bezier","Piecewise","Accel Limited","Constant","Hybrid PID","Shuwu","Error response curve","Koi proportional"};
        static_assert(std::size(methods) == OW::Config::kAimMethodCount + 1);
        int index=t.flick2ndInnerMethod+1;SettingRow("Second Method");PushControlWidth();
        if(UISelect("##secondMethod",&index,methods,IM_ARRAYSIZE(methods))) {t.flick2ndInnerMethod=index-1;changed=true;}
        ImGui::PopItemWidth();
        SettingRow("Trigger Gate");changed|=UICheckbox("##gate",&t.flick2ndTriggerGate);
        changed|=Float("Box Padding","##box",t.flick2ndBoxPadding,0,80," px");
        changed|=Float("Inner Radius","##inner",t.flick2ndInnerRadius,0,250," px");
        changed|=Float("Inner Smooth","##innerSmooth",t.flick2ndInnerSmoothScale,.1f,1,"x");
    }
    if(behavior==4) {
        changed|=Float("Repeat Interval","##interval",t.magneticShotIntervalMs,0,5000," ms");
        changed|=Float("Aim Pause","##pause",t.magneticPostFirePauseMs,0,500," ms");
        changed|=Float("Aim Recovery","##recovery",t.magneticRecoveryMs,0,1000," ms");
        changed|=Float("Pause X Scale","##pauseX",t.magneticPostFireYawScale,0,1);
        changed|=Float("Pause Y Scale","##pauseY",t.magneticPostFirePitchScale,0,1);
        changed|=Float("Pre-fire Window","##boostWindow",t.magneticPreFireBoostWindowMs,0,250," ms");
        changed|=Float("Pre-fire Boost","##boost",t.magneticPreFireBoostScale,1,3,"x");
    }
    SettingRow("Max Aim Time");PushControlWidth();
    changed|=UISlider("##maxAimTime",&t.maxAimTime,0,100,AtOrAbove("Endless",100,AtOrBelow("Endless",0,Number(0," ms",20))));
    ImGui::PopItemWidth();
    ImGui::BeginDisabled(humanizerActive);
    SettingRow("Move Split");changed|=UICheckbox("##split",&t.moveSplitEnabled);
    if(humanizerActive) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", OW::Config::uiLanguage == 1
            ? "(1kHz 原始计数直通时自动禁用)"
            : "(Disabled when Humanizer active)");
    }
    if(t.moveSplitEnabled) {
        SettingRow("Split Chunk");PushControlWidth();changed|=UISlider("##chunk",&t.moveSplitMaxPixels,1,50,Number(0," counts"));ImGui::PopItemWidth();
        SettingRow("Split Delay");PushControlWidth();changed|=UISlider("##delay",&t.moveSplitDelayUs,0,10000,Number(0," us"));ImGui::PopItemWidth();
    }
    ImGui::EndDisabled();
    OW::Config::NormalizeBehaviorTuning(t);return changed;
}
}
