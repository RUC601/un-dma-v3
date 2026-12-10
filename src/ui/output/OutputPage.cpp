#include "DevicePanels.hpp"
#include "ui/EditorSupport.hpp"
#include "output/DeviceCapabilities.hpp"
#include "output/OutputRuntime.hpp"
#include "output/AutomaticDeviceSelection.hpp"
#include "Game/Target.hpp"
#include "features/aim/BehaviorController.hpp"
#include "Features/humanizer/HumanizerRuntime.hpp"
#include "Utils/Diagnostics.hpp"
#include "Utils/ProcessConnection.hpp"
#include <imgui_internal.h>
#include <cstdio>

using namespace UI::Theme;

void DrawMiscOutputPage() {
    const bool zh = OW::Config::uiLanguage == 1;
    bool outputRuntimeReinitRequested = false;
    static bool outputConnectionTestOk = false;
    static std::string outputConnectionTestMessage;
    static uint64_t pendingOutputApplySeq = 0;
    static bool pendingOutputApplyDisabled = false;
    static bool gameSensitivityReadOk = false;
    static std::string gameSensitivityReadMessage;
    static uint64_t pendingSensReqSeq = 0;
    static bool pendingSensManual = false;

    if (pendingOutputApplySeq != 0) {
        const auto asyncStatus = SnapshotAsyncOutputRuntimeApplyStatus();
        if (asyncStatus.latestRequestSeq > pendingOutputApplySeq) {
            pendingOutputApplySeq = asyncStatus.latestRequestSeq;
            pendingOutputApplyDisabled = !OW::Config::outputEnabled;
        }
        if (!asyncStatus.pending &&
            asyncStatus.completedSeq >= pendingOutputApplySeq &&
            asyncStatus.completedSeq == asyncStatus.latestRequestSeq) {
            outputConnectionTestOk = asyncStatus.ok;
            outputConnectionTestMessage =
                (asyncStatus.ok && pendingOutputApplyDisabled)
                    ? T(UiText::Disabled)
                    : asyncStatus.message;
            pendingOutputApplySeq = 0;
        }
    }

    if (pendingSensReqSeq != 0) {
        const auto sensStatus = OW::SnapshotGameSensitivityRequestStatus();
        if (sensStatus.completedSeq >= pendingSensReqSeq) {
            const bool manualResult =
                (sensStatus.completedSeq == pendingSensReqSeq)
                    ? pendingSensManual
                    : sensStatus.manualRead;
            gameSensitivityReadOk = sensStatus.ok;
            char buffer[96] = {};
            if (manualResult) {
                if (sensStatus.ok)
                    std::snprintf(buffer, sizeof(buffer), "read %.2f", sensStatus.value);
                else
                    std::snprintf(buffer, sizeof(buffer), "read failed");
            } else {
                if (sensStatus.ok)
                    std::snprintf(buffer, sizeof(buffer), "live %.2f", sensStatus.value);
                else
                    std::snprintf(buffer, sizeof(buffer), "not available");
            }
            gameSensitivityReadMessage = buffer;
            pendingSensReqSeq = 0;
        } else if (!OW::ProcessConnection::IsConnected()) {
            gameSensitivityReadOk = false;
            gameSensitivityReadMessage = pendingSensManual ? "read failed" : "not available";
            pendingSensReqSeq = 0;
        }
    }

    auto scheduleAsyncOutputApply = [&]() {
        pendingOutputApplyDisabled = !OW::Config::outputEnabled;
        pendingOutputApplySeq = RequestAsyncOutputRuntimeApply();
        if (pendingOutputApplySeq != 0) {
            outputConnectionTestOk = true;
            outputConnectionTestMessage = zh ? "应用中..." : "Applying...";
        }
    };
    auto markOutputRuntimeConfigChanged = [&]() {
        outputConnectionTestMessage.clear();
        UI::OutputSettings::ResetDeviceFeedback();
        if (OW::Config::outputEnabled)
            outputRuntimeReinitRequested = true;
    };

    ImGui::PushID("OutputSettings");

    UIGroupPair(T(UiText::GroupOutputSettings), [&]() {
        SettingRow(T(UiText::EnableOutput));
        const bool wasOutputEnabled = OW::Config::outputEnabled;
        if (UICheckbox("##Enable", &OW::Config::outputEnabled)) {
            UI::OutputSettings::ResetDeviceFeedback();
            if (OW::Config::outputEnabled != wasOutputEnabled) {
                scheduleAsyncOutputApply();
            }
        }
        if (!outputConnectionTestMessage.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(
                outputConnectionTestOk ? ImVec4(0.30f, 0.90f, 0.45f, 1.0f)
                                       : ImVec4(1.00f, 0.28f, 0.28f, 1.0f),
                "%s",
                outputConnectionTestMessage.c_str());
        }

        SettingRow(L("Automatically select connected device"));
        if (UICheckbox("##AutoDetectDevice", &OW::Config::outputAutoDetect))
            markOutputRuntimeConfigChanged();
        SettingTooltip(L("Each device keeps its connection, calibration and delay settings. A working device stays selected; after disconnecting, saved devices are checked again."));
        const auto detection = V2::Output::GetAutomaticDeviceStatus();
        if (OW::Config::outputAutoDetect && !detection.message.empty())
            ImGui::TextWrapped("%s", L(detection.message.c_str()));

        SettingRow(T(UiText::DeviceType));
        PushControlWidth();
        int selectedDevice = OW::Config::outputDeviceType;
        if (UI::OutputSettings::SelectDevice("##DeviceType", selectedDevice)) {
            OW::Config::SelectOutputDeviceProfile(selectedDevice);
            markOutputRuntimeConfigChanged();
        }
        ImGui::PopItemWidth();
        if (BeginSettingTooltip()) {
            const auto device = V2::Output::Describe(V2::Output::ActiveRuntimeSnapshot().descriptor);
            ImGui::TextWrapped("%s · 移动 %s / 鼠标 %s / 键盘 %s / 物理监测 %s",
                device.name, device.move ? "可用" : "不支持", device.buttons ? "可用" : "不支持",
                device.keyboard ? "可用" : "不支持", device.physicalMonitor ? "可用" : "不支持");
            ImGui::TextWrapped("身份 %s · %s · 能力来源 %s",
                device.identityConfirmed ? "已确认" : "未确认",
                device.identityTag ? device.identityTag : "unknown",
                device.capabilitySource ? device.capabilitySource : "unknown");
            ImGui::TextWrapped("%s", L("Device rate is not measured in this build."));
            ImGui::TextWrapped("%s", L("MAKCU Controller / Medius: unavailable until their action mapping and protocol are established."));
            UI::OutputSettings::DrawDeviceNotes(OW::Config::outputDeviceType,
                                                V2::Output::ActivePhysicalInput().available);
            EndSettingTooltip();
        }

        UI::OutputSettings::DrawConnectionFields(
            OW::Config::outputDeviceType, markOutputRuntimeConfigChanged);
        if (OW::Config::outputAutoDetect) {
            SettingRow(zh ? "连接探测" : "Device scan");
            if (UIActionButton(L("Detect again"), 104.0f))
                markOutputRuntimeConfigChanged();
        }

        SettingRow(T(UiText::BlockOutputWhenMenuOpen));
        bool suppressOutputWhileMenuOpen =
            OW::Config::outputSuppressOutputWhileMenuOpen.load(
                std::memory_order_acquire);
        if (UICheckbox("##SuppressOutputWhileMenuOpen", &suppressOutputWhileMenuOpen)) {
            OW::Config::outputSuppressOutputWhileMenuOpen.store(
                suppressOutputWhileMenuOpen,
                std::memory_order_release);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("When enabled, device mouse and keyboard output commands are skipped while this menu is open."));

        SettingRow(T(UiText::ConnectionTest));
        if (UIActionButton(T(UiText::Test), 72.0f)) {
            pendingOutputApplySeq = 0;
            const OutputConnectionTestResult testResult = TestOutputConnection();
            outputConnectionTestOk = testResult.ok;
            outputConnectionTestMessage = testResult.message;
        }
        if (!outputConnectionTestMessage.empty()) {
            ImGui::PushTextWrapPos();
            ImGui::TextColored(
                outputConnectionTestOk ? ImVec4(0.30f, 0.90f, 0.45f, 1.0f)
                                       : ImVec4(1.00f, 0.28f, 0.28f, 1.0f),
                "%s",
                outputConnectionTestMessage.c_str());
            ImGui::PopTextWrapPos();
        }
    }, zh ? "灵敏度与计数换算" : "Sensitivity & Conversion", [&]() {
        SettingRow(T(UiText::BaseCountsRad));
        PushControlWidth();
        float baseCountsPerRadian = OW::Config::OutputBaseCountsPerRadian();
        const bool baseCountsChanged = ImGui::InputFloat(
            "##CountsPerRadian", &baseCountsPerRadian, 1.0f, 10.0f, "%.1f");
        if (ImGui::IsItemDeactivatedAfterEdit() ||
            (baseCountsChanged && !ImGui::IsItemActive())) {
            OW::Config::ApplyManualBaseCountsPerRadian(baseCountsPerRadian);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("Device relative mouse counts per radian. Calibration updates this value directly; editing it manually clears the previous calibration."));
        ImGui::PopItemWidth();

        auto convSnapshot = OW::Config::ReadOutputConversionSnapshot();
        SettingRow(T(UiText::CurrentGameSens));
        {
            const bool autoReadActive =
                convSnapshot.autoReadGameMouseSensitivity &&
                convSnapshot.gameMouseSensitivityAutoDetected &&
                std::isfinite(convSnapshot.detectedGameSensitivity) &&
                convSnapshot.detectedGameSensitivity > 0.0f;
            const char* sourceTag = autoReadActive
                ? (zh ? "DMA 实时" : "DMA live")
                : (convSnapshot.autoReadGameMouseSensitivity
                    ? (zh ? "手动回退" : "Manual fallback")
                    : nullptr);
            if (sourceTag) {
                const float tagWidth = ImGui::CalcTextSize(sourceTag).x + 8.0f;
                const float tagSpacing = ImGui::GetStyle().ItemSpacing.x;
                const float sensWidth = MaxFloat(
                    80.0f,
                    ImGui::GetContentRegionAvail().x - tagWidth - tagSpacing - kControlRightPadding);
                ImGui::PushItemWidth(sensWidth);
            } else {
                PushControlWidth();
            }
            if (autoReadActive) {
                float liveSensitivity = convSnapshot.effectiveGameSensitivity;
                ImGui::InputFloat("##GameSensLive", &liveSensitivity,
                                  0.0f, 0.0f, "%.2f",
                                  ImGuiInputTextFlags_ReadOnly);
            } else {
                float manualSensitivity = convSnapshot.manualGameSensitivity;
                const bool manualChanged = ImGui::InputFloat("##GameSens", &manualSensitivity,
                                  0.0f, 0.0f, "%.2f");
                if (ImGui::IsItemDeactivatedAfterEdit() ||
                    (manualChanged && !ImGui::IsItemActive())) {
                    OW::Config::SetManualGameMouseSensitivity(manualSensitivity);
                }
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", L("Current in-game sensitivity used for scaling and calibration. Shows live DMA value when Auto Read is active; otherwise editable manually."));
            ImGui::PopItemWidth();
            if (sourceTag) {
                ImGui::SameLine();
                ImGui::TextColored(
                    autoReadActive ? ImVec4(0.30f, 0.90f, 0.45f, 1.0f)
                                   : ImVec4(0.65f, 0.65f, 0.70f, 1.0f),
                    "%s",
                    sourceTag);
            }
        }

        SettingRow(T(UiText::AutoReadGameSens));
        bool autoReadEnabled = convSnapshot.autoReadGameMouseSensitivity;
        if (UICheckbox("##AutoReadGameSens", &autoReadEnabled)) {
            OW::Config::SetAutoReadGameMouseSensitivity(autoReadEnabled);
            gameSensitivityReadMessage.clear();
            pendingSensReqSeq = 0;
            if (autoReadEnabled) {
                if (!OW::ProcessConnection::IsConnected()) {
                    gameSensitivityReadOk = false;
                    gameSensitivityReadMessage = "not available";
                } else {
                    pendingSensManual = false;
                    pendingSensReqSeq = OW::RequestUrgentGameMouseSensitivityRefresh(false);
                    gameSensitivityReadOk = true;
                    gameSensitivityReadMessage = "reading...";
                }
            }
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("Reads current in-game sensitivity from the live singleton path when available, with input.MouseScaleX/Y as the World fallback. Manual sensitivity remains the final fallback."));
        ImGui::SameLine();
        if (UIActionButton(T(UiText::ReadGameSens), 64.0f)) {
            if (!OW::ProcessConnection::IsConnected()) {
                pendingSensReqSeq = 0;
                gameSensitivityReadOk = false;
                gameSensitivityReadMessage = "read failed";
            } else {
                pendingSensManual = true;
                pendingSensReqSeq = OW::RequestUrgentGameMouseSensitivityRefresh(true);
                gameSensitivityReadOk = true;
                gameSensitivityReadMessage = "reading...";
            }
        }
        if (!gameSensitivityReadMessage.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(
                gameSensitivityReadOk ? ImVec4(0.30f, 0.90f, 0.45f, 1.0f)
                                      : ImVec4(1.00f, 0.28f, 0.28f, 1.0f),
                "%s",
                gameSensitivityReadMessage.c_str());
        }

        convSnapshot = OW::Config::ReadOutputConversionSnapshot();
        SettingRow(T(UiText::ReferenceGameSens));
        const float useCurrentButtonWidth = 88.0f;
        const float useCurrentSpacing = ImGui::GetStyle().ItemSpacing.x;
        const float referenceWidth = MaxFloat(
            80.0f,
            ImGui::GetContentRegionAvail().x - useCurrentButtonWidth - useCurrentSpacing - kControlRightPadding);
        ImGui::PushItemWidth(referenceWidth);
        float referenceSensitivity = convSnapshot.referenceGameSensitivity;
        const bool referenceChanged = ImGui::InputFloat("##ReferenceGameSens", &referenceSensitivity,
                          0.0f, 0.0f, "%.2f");
        if (ImGui::IsItemDeactivatedAfterEdit() ||
            (referenceChanged && !ImGui::IsItemActive())) {
            OW::Config::SetReferenceGameSensitivity(referenceSensitivity);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("The in-game sensitivity used when Base Counts/Rad or calibration was measured. Used only when Auto Sens Scale is enabled."));
        ImGui::PopItemWidth();
        ImGui::SameLine();
        if (ImGui::Button(T(UiText::UseCurrent), ImVec2(useCurrentButtonWidth, ControlHeight()))) {
            OW::Config::SetReferenceGameSensitivity(OW::Config::EffectiveGameMouseSensitivity());
        }

        SettingRow(T(UiText::AutoSensScale));
        bool autoScaleEnabled = convSnapshot.autoScaleByGameSensitivity;
        if (UICheckbox("##AutoScaleGameSens", &autoScaleEnabled))
            OW::Config::SetAutoScaleByGameSensitivity(autoScaleEnabled);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", L("Scales device counts by reference game sensitivity divided by current game sensitivity."));

        SettingRow(zh ? "自动开镜灵敏度补偿" : "Auto Scoped Zoom Compensation");
        bool autoScopedComp = convSnapshot.autoScopedZoomCompensation;
        if (UICheckbox("##AutoScopedZoomComp", &autoScopedComp))
            OW::Config::SetAutoScopedZoomCompensation(autoScopedComp);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", zh
                ? "黑百合 / 安娜 / 艾什开镜时按 100% / 开镜相对灵敏度 自动补偿设备计数，消除开镜与不开镜的拉枪速度落差。"
                : "Compensates counts/rad by 100% / Scoped Relative Sensitivity while scoped (Widowmaker / Ana / Ashe), matching hipfire and scoped aim speed.");

        ImGui::BeginDisabled(!autoScopedComp);
        SettingRow(zh ? "开镜相对灵敏度" : "Scoped Relative Sensitivity");
        PushControlWidth();
        float scopedRelPct = convSnapshot.scopedRelativeSensitivityPercent;
        if (UISlider("##ScopedRelSensPct", &scopedRelPct, 10.0f, 100.0f, Number(2, " %"))) {
            OW::Config::SetScopedRelativeSensitivityPercent(scopedRelPct);
        }
        ImGui::PopItemWidth();
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", zh
                ? "填写游戏内「开镜时的相对瞄准灵敏度」（黑百合 / 安娜 1:1 默认 37.89%，艾什约 51.47%）。"
                : "Match your in-game 'Relative Aim Sensitivity While Zoomed' (37.89% for Widowmaker/Ana 1:1, ~51.47% for Ashe).");

        SettingRow(T(UiText::InputDelayMs));
        PushControlWidth();
        UISlider("##InputDelay", &OW::Config::outputInputDelayMs,
                 0.0f, 20.0f, Number(0, " ms"));
        ImGui::PopItemWidth();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", zh
                ? "传统移动路径的设备平滑时长（Move_Auto）。启用 1kHz 原始计数拟人直通路径时会自动绕过 Move_Auto（automoveRuntimeMs = 0）。"
                : "Device Move_Auto smoothing duration for traditional paths. The 1kHz Raw-Count Humanizer direct path auto-bypasses Move_Auto (automoveRuntimeMs = 0).");
        }
        ImGui::TextDisabled("%s", zh
            ? "1kHz Raw-Count 直通路径自动绕过 Move_Auto"
            : "1kHz Raw-Count direct path auto-bypasses Move_Auto");
    });

    UIGroupPair(zh ? "1kHz 拟人引擎与纹理校准" : "1kHz Humanizer & Texture", [&]() {
        auto& humanizerRt = OW::Humanizer::ActiveHumanizerRuntime();
        static bool humanizerSyncedOnce = false;
        if (!humanizerSyncedOnce && OW::Config::IsHumanizerSelected()) {
            humanizerRt.SyncFromConfig(false);
            humanizerSyncedOnce = true;
        }
        const auto humStatus = humanizerRt.Status();
        const auto calSnap = humanizerRt.TextureCalibrationSnapshot();

        SettingRow(zh ? "1kHz 拟人引擎" : "1kHz Humanizer");
        if (UIActionButton(zh ? "重载 DLL" : "Reload DLL", 84.0f)) {
            humanizerRt.SyncFromConfig(true);
        }
        ImGui::PushTextWrapPos(0.0f);
        if (humStatus.dllLoaded) {
            ImGui::TextColored(ImVec4(0.30f, 0.90f, 0.45f, 1.0f),
                zh ? "abcurves.dll 已加载 (ABI v%u.%u · %ums)"
                   : "abcurves.dll Loaded (ABI v%u.%u · %ums)",
                humStatus.abiMajor,
                humStatus.abiMinor,
                humStatus.commitmentMs);
        } else if (!OW::Config::IsHumanizerSelected()) {
            ImGui::TextDisabled("%s",
                zh ? "待机（当前使用规则内核，按需延迟加载）"
                   : "Standby (Rule kernel active; lazy-loaded on demand)");
        } else {
            ImGui::TextColored(ImVec4(0.96f, 0.68f, 0.22f, 1.0f), "%s",
                zh ? "回退规则内核（未找到 abcurves.dll）"
                   : "Fallback to Rule Kernel (abcurves.dll missing)");
        }
        ImGui::PopTextWrapPos();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s\nPath: %s",
                humStatus.statusMessage.c_str(),
                humStatus.dllPath.c_str());
        }

        static char textureNameBuf[48] = {};
        static std::string lastSyncedTextureName;
        if (lastSyncedTextureName != OW::Config::humanizerTextureProfile) {
            std::snprintf(textureNameBuf, sizeof(textureNameBuf), "%s",
                          OW::Config::humanizerTextureProfile.c_str());
            lastSyncedTextureName = OW::Config::humanizerTextureProfile;
        }

        SettingRow(zh ? "纹理配置" : "Texture Profile");
        PushControlWidth();
        const char* previewName = OW::Config::humanizerTextureProfile.empty()
            ? "default"
            : OW::Config::humanizerTextureProfile.c_str();
        if (ImGui::BeginCombo("##HumanizerTextureProfile", previewName)) {
            const std::vector<std::string> profiles = humanizerRt.EnumerateTextureProfiles();
            if (profiles.empty()) {
                ImGui::TextDisabled("%s", zh ? "尚无已校准配置" : "No calibrated profiles yet");
            } else {
                for (const auto& prof : profiles) {
                    const bool isSelected = (prof == OW::Config::humanizerTextureProfile);
                    if (ImGui::Selectable(prof.c_str(), isSelected)) {
                        OW::Config::humanizerTextureProfile = prof;
                        std::snprintf(textureNameBuf, sizeof(textureNameBuf), "%s", prof.c_str());
                        lastSyncedTextureName = prof;
                        humanizerRt.SyncFromConfig(false);
                    }
                    if (isSelected)
                        ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::PopItemWidth();

        SettingRow(zh ? "新配置名称" : "Profile Name");
        PushControlWidth();
        if (ImGui::InputText("##HumanizerTextureNameInput", textureNameBuf, sizeof(textureNameBuf))) {
            OW::Config::humanizerTextureProfile =
                OW::Humanizer::RawInputTextureCalibrator::SanitizeProfileName(textureNameBuf);
            lastSyncedTextureName = OW::Config::humanizerTextureProfile;
        }
        ImGui::PopItemWidth();

        SettingRow(zh ? "本地纹理校准" : "Texture Calibration");
        const bool isCapturing = (calSnap.state == OW::Humanizer::CalibratorState::Capturing);
        if (!isCapturing) {
            if (UIActionButton(zh ? "3秒本地 Raw Input 纹理校准" : "3s Raw Input Texture Calibration", 200.0f)) {
                const std::string targetName = textureNameBuf[0] != '\0'
                    ? std::string(textureNameBuf)
                    : std::string("default");
                humanizerRt.StartTextureCalibration(targetName);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", zh
                    ? "通过本地 Win32 WM_INPUT 采集 3 秒真实 1kHz 物理鼠标包，自动提取 0.256s（256 点）有效运动纹理并原子保存至 profiles/mouse_texture_<name>.json。绝不使用 Ferrum 聚合 Axes。"
                    : "Captures 3 seconds of genuine local 1kHz Win32 WM_INPUT raw mouse packets (never uses Ferrum coalesced Axes), extracts a clean 0.256s (256-sample) texture window, and saves atomically to profiles/mouse_texture_<name>.json.");
            }
        } else {
            if (UIActionButton(zh ? "取消校准" : "Cancel", 80.0f)) {
                humanizerRt.CancelTextureCalibration();
            }
            char progLabel[64] = {};
            std::snprintf(progLabel, sizeof(progLabel), "%.1fs / %.1fs (%u pkts · %.0f Hz)",
                static_cast<double>(calSnap.elapsedMs) / 1000.0,
                static_cast<double>(calSnap.durationMs) / 1000.0,
                calSnap.capturedPackets,
                calSnap.liveMeasuredHz);
            const float progW = MaxFloat(120.0f, ImGui::GetContentRegionAvail().x - kControlRightPadding);
            ImGui::ProgressBar(calSnap.progress, ImVec2(progW, ControlHeight()), progLabel);
        }

        const auto activeProfile = humanizerRt.Backend().ActiveTextureProfile();
        const auto& stats = (calSnap.state == OW::Humanizer::CalibratorState::Completed)
            ? calSnap.stats
            : activeProfile.stats;
        if (stats.valid || calSnap.state == OW::Humanizer::CalibratorState::Failed) {
            SettingRow(zh ? "纹理统计" : "Texture Stats");
            ImGui::PushTextWrapPos(0.0f);
            if (calSnap.state == OW::Humanizer::CalibratorState::Failed) {
                ImGui::TextColored(ImVec4(1.00f, 0.28f, 0.28f, 1.0f), "%s", calSnap.statusMessage.c_str());
            } else {
                ImGui::TextColored(
                    activeProfile.loaded ? ImVec4(0.30f, 0.90f, 0.45f, 1.0f) : ImVec4(0.75f, 0.75f, 0.80f, 1.0f),
                    "%.0f Hz | zero %.1f%% | mean %.2f | p95 %.1f | flip %.1f%%",
                    stats.measuredHz,
                    stats.zeroPacketRatio * 100.0,
                    stats.meanStepSize,
                    stats.p95StepSize,
                    stats.signFlipRate * 100.0);
            }
            ImGui::PopTextWrapPos();
        }
    }, L("Advanced device tools"), [&]() {
        SettingRow(T(UiText::DebugLogging));
        UICheckbox("##Debug", &OW::Config::outputDebugLog);

        UI::OutputSettings::DrawDiagnosticTools(OW::Config::outputDeviceType);

        SettingRow(T(UiText::CountsCalibration));
        {
            static std::string calibrationStatus;
            static bool calibrationFailed = false;
            const bool wasCalibrated = OW::Config::calibratedCountsPerRadian > 0.0f;
            if (ImGui::Button(OW::Config::calibrationInProgress ? T(UiText::Calibrating) : T(UiText::Calibrate),
                              ImVec2(72.0f, ControlHeight()))) {
                if (!OW::Config::calibrationInProgress) {
                    if (OW::Config::autoReadGameMouseSensitivity)
                        OW::RequestUrgentGameMouseSensitivityRefresh(false);
                    const float result = OW::CalibrateSensitivity();
                    calibrationFailed = !(result > 0.0f);
                    calibrationStatus = L(calibrationFailed
                        ? "Calibration failed. Previous values were kept; check connection, camera, output device and output pause state."
                        : "Calibration completed. Settings will save automatically after 4 seconds.");
                }
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", L("Sends a known device movement and measures the view angle change to compute actual counts per radian.\nRequires the game to be running and in a state where mouse movement changes view angles.\nWarning: This will move the remote machine's mouse cursor!"));
            ImGui::PushTextWrapPos(0.0f);
            if (wasCalibrated) {
                char buf[128];
                std::snprintf(buf, sizeof(buf), "Yaw: %.1f c/rad @ %.2f",
                    OW::Config::calibratedCountsPerRadian,
                    OW::Config::referenceGameSensitivity);
                if (OW::Config::calibratedPitchCountsPerRadian > 0.0f) {
                    std::snprintf(buf, sizeof(buf), "Yaw: %.1f / Pitch: %.1f c/rad @ %.2f",
                        OW::Config::calibratedCountsPerRadian,
                        OW::Config::calibratedPitchCountsPerRadian,
                        OW::Config::referenceGameSensitivity);
                }
                ImGui::TextColored(ImVec4(0.30f, 0.90f, 0.45f, 1.0f), "%s", buf);
            } else {
                ImGui::TextColored(ImVec4(0.60f, 0.60f, 0.60f, 1.0f), "%s", T(UiText::NotCalibrated));
            }
            if (!calibrationStatus.empty())
                ImGui::TextColored(calibrationFailed ? ImVec4(1.0f, 0.45f, 0.35f, 1.0f)
                                                     : ImVec4(0.30f, 0.90f, 0.45f, 1.0f),
                                   "%s", calibrationStatus.c_str());
            ImGui::PopTextWrapPos();
        }

        UI::OutputSettings::DrawMaintenanceTools(OW::Config::outputDeviceType);
    });

    if (outputRuntimeReinitRequested) {
        scheduleAsyncOutputApply();
    }

    ImGui::PopID();
}
