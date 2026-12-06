#include "ui/FontFile.hpp"
#include <Windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include "features/visuals/RayScene.hpp"

#include "Features/UI.hpp"
#include "ui/WorkspaceShell.hpp"
#include "ui/SlotSelector.hpp"
#include "ui/Text.hpp"
#include "ui/Theme.hpp"
#include "config/UiPreferences.hpp"
#include "ui/DynamicFovEditor.hpp"
#include "ui/vision/ContourPanel.hpp"
using UI::Text::UiText;
using UI::Text::kUiLanguageOptions;
#include "game/profiles/ProfileState.hpp"
#include "Features/UiLabels.hpp"
#include "Features/UiValueFormat.hpp"
using namespace UI::ValueFormat;
#include "output/OutputRuntime.hpp"
#include "Utils/Config.hpp"
#include "Game/HeroSkills.hpp"
#include "Game/HeroSettings.hpp"
#include "Game/Offsets.hpp"
#include "Game/OutlineBrightness.hpp"
#include "Game/Overwatch.hpp"
#include "Game/Target.hpp"
#include "Game/ExtrapolationRuntime.hpp"
#include "Game/SimulationClock.hpp"
#include "Game/Structs.hpp"
#include "Game/WeaponSpec.hpp"
#include "Renderer/Overlay.hpp"
#include "Renderer/Renderer.hpp"
#include "Memory/RemoteMenuCursor.hpp"
#include "Utils/Diagnostics.hpp"
#include "Utils/DisplayWakeLock.hpp"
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
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ui/EditorSupport.hpp"
#include "ui/AimPlanEditor.hpp"
#include "ui/BehaviorTuningEditor.hpp"
using namespace UI::Theme;

void DrawMiscGeneralPage();
void DrawMiscDiagnosticsPage();
void DrawMiscBehaviorPage();
void DrawMiscMethodPage();
void DrawMiscDynamicFovPage();
void DrawMiscOutputPage();
void DrawMiscScreenPage();
void DrawMiscCapturePage();

void UI::MiscPage() {
    ImGui::PushID("MiscPage");

    state.miscSubTab = ImClamp(state.miscSubTab, 0, kMiscSubTabCount - 1);
    switch (state.miscSubTab) {
        case 0:
            DrawMiscGeneralPage();
            break;
        case 1:
            DrawMiscDiagnosticsPage();
            break;
        case 2:
            DrawMiscBehaviorPage();
            break;
        case 3:
            DrawMiscMethodPage();
            break;
        case 4:
            DrawMiscDynamicFovPage();
            break;
        case 5:
            DrawMiscOutputPage();
            break;
        case 6:
            DrawMiscScreenPage();
            break;
        case 7:
            DrawMiscCapturePage();
            break;
        default:
            DrawMiscGeneralPage();
            break;
    }

    CloseGroupBox();

    ImGui::PopID();
}

// =====================================================================
// Misc page sections
// =====================================================================
void DrawOverlayMonitorSelector(const char* idSuffix, bool zh, bool showMoveMenuButton) {
    ImGui::PushID(idSuffix);
    static std::vector<OW::OverlayMonitor::MonitorInfo> cachedMonitors;
    static ULONGLONG lastEnumMs = 0;
    const ULONGLONG nowMs = GetTickCount64();
    if (cachedMonitors.empty() || nowMs - lastEnumMs >= 1500) {
        cachedMonitors = g_Overlay.EnumerateMonitors();
        lastEnumMs = nowMs;
    }

    const std::string targetDevice = g_Overlay.TargetMonitorDevice();
    const bool savedMissing = g_Overlay.IsSavedMonitorMissing();
    const char* refreshLabel = zh ? "刷新" : "Refresh";
    const float refreshW = (std::max)(60.0f, ImGui::CalcTextSize(refreshLabel).x + 20.0f);

    SettingRow(zh ? "覆盖层显示器" : "Overlay display");
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float comboW = MaxFloat(110.0f, ImGui::GetContentRegionAvail().x - refreshW - spacing - kControlRightPadding);

    std::string previewLabel = zh ? "主显示器 (自动)" : "Primary (Auto)";
    if (!targetDevice.empty()) {
        bool found = false;
        for (size_t i = 0; i < cachedMonitors.size(); ++i) {
            if (cachedMonitors[i].deviceName == targetDevice) {
                previewLabel = OW::OverlayMonitor::FormatMonitorLabel(cachedMonitors[i], i + 1, zh);
                found = true;
                break;
            }
        }
        if (!found) {
            previewLabel = zh ? "已断开 -> 主显示器" : "Disconnected -> Primary";
        }
    }

    ImGui::SetNextItemWidth(comboW);
    if (ImGui::BeginCombo("##overlayMonitorSelect", previewLabel.c_str())) {
        const bool primarySelected = targetDevice.empty();
        if (ImGui::Selectable(zh ? "主显示器 (自动)" : "Primary (Auto)", primarySelected)) {
            g_Overlay.SetTargetMonitorDevice("");
        }
        if (primarySelected)
            ImGui::SetItemDefaultFocus();
        for (size_t i = 0; i < cachedMonitors.size(); ++i) {
            const auto& mon = cachedMonitors[i];
            const std::string itemLabel = OW::OverlayMonitor::FormatMonitorLabel(mon, i + 1, zh);
            const bool selected = (!targetDevice.empty() && targetDevice == mon.deviceName);
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::Selectable(itemLabel.c_str(), selected)) {
                g_Overlay.SetTargetMonitorDevice(mon.deviceName);
            }
            if (selected)
                ImGui::SetItemDefaultFocus();
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", zh
            ? "选择全屏 ESP 覆盖层画布显示的显示器；选「主显示器 (自动)」时跟随系统主屏。"
            : "Select which monitor displays the full-screen ESP overlay canvas. 'Primary (Auto)' follows the Windows primary display.");
    }
    ImGui::SameLine();
    if (ImGui::Button(refreshLabel, ImVec2(refreshW, ControlHeight()))) {
        cachedMonitors = g_Overlay.EnumerateMonitors();
        lastEnumMs = GetTickCount64();
        g_Overlay.RequestMonitorRefresh();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", zh ? "重新枚举当前已连接的显示器并刷新画布位置。" : "Re-enumerate connected monitors and refresh canvas bounds.");
    }

    if (savedMissing) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.30f, 1.0f));
        ImGui::TextWrapped(zh ? "已保存的显示器 (%s) 当前未连接，已回退到主显示器。"
                              : "Saved display (%s) is disconnected; falling back to primary display.",
                           targetDevice.c_str());
        ImGui::PopStyleColor();
    }
    if (showMoveMenuButton && cachedMonitors.size() > 1) {
        SettingRow(zh ? "菜单窗口位置" : "Menu window");
        if (ImGui::Button(zh ? "将菜单移至覆盖层显示器" : "Move menu to overlay display", ImVec2(0, ControlHeight()))) {
            g_Overlay.MoveMenuToCanvasMonitor();
        }
    }
    ImGui::PopID();
}

void DrawRenderBackendSelector(const char* idSuffix, bool zh) {
    ImGui::PushID(idSuffix);
    const bool connected = OW::ProcessConnection::IsConnected();
    const auto backendState = V2::Profiles::SnapshotRenderBackend();
    const bool busy = backendState.reprobeInProgress ||
        backendState.status == V2::Profiles::RenderBackendProbeStatus::Reading;

    const char* rereadLabel = busy
        ? (zh ? "读取中..." : "Reading...")
        : (zh ? "再次读取" : "Re-read");
    const float rereadW = (std::max)(78.0f, ImGui::CalcTextSize(zh ? "再次读取" : "Reading...").x + 22.0f);

    SettingRow(zh ? "渲染设备类型" : "Render device type");
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float comboW = MaxFloat(110.0f, ImGui::GetContentRegionAvail().x - rereadW - spacing - kControlRightPadding);

    const char* previewText = V2::Profiles::RenderBackendComboPreview(backendState, connected, zh);
    ImGui::SetNextItemWidth(comboW);
    if (ImGui::BeginCombo("##renderBackendCombo", previewText)) {
        const bool isDx11 = backendState.effective == OW::offset::RenderBackend::DirectX11;
        const bool isDx12 = backendState.effective == OW::offset::RenderBackend::DirectX12;
        if (ImGui::Selectable("DirectX 11", isDx11)) {
            V2::Profiles::RequestManualRenderBackend(OW::offset::RenderBackend::DirectX11);
        }
        if (isDx11)
            ImGui::SetItemDefaultFocus();
        if (ImGui::Selectable("DirectX 12", isDx12)) {
            V2::Profiles::RequestManualRenderBackend(OW::offset::RenderBackend::DirectX12);
        }
        if (isDx12)
            ImGui::SetItemDefaultFocus();
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", zh
            ? "连接游戏后自动探测当前渲染设备类型（DirectX 11 / DirectX 12）。\n手动选择仅强制 UN 的相机/投影读取布局，不修改游戏设置、不切换游戏后端。\n点击右侧「再次读取」可重新探测并覆盖手动选择。"
            : "Automatically detected after connecting to Overwatch (DirectX 11 / DirectX 12).\nManual selection only forces UN's camera/projection read layout without changing game settings.\nClick Re-read to detect again and overwrite any manual override.");
    }

    ImGui::SameLine();
    ImGui::BeginDisabled(busy);
    if (ImGui::Button(rereadLabel, ImVec2(rereadW, ControlHeight()))) {
        V2::Profiles::RequestRenderBackendReprobe();
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", zh
            ? "重新读取当前游戏的渲染设备类型并覆盖此前的手动选择（异步执行，不阻塞界面）。"
            : "Re-read the active render device type from the game and overwrite any manual override (non-blocking).");
    }

    // Concise status feedback line for non-trivial states (or detail).
    const char* statusText = V2::Profiles::RenderBackendStatusText(backendState.status, zh);
    ImVec4 statusCol(0.62f, 0.65f, 0.70f, 1.0f);
    if (backendState.status == V2::Profiles::RenderBackendProbeStatus::Detected)
        statusCol = ImVec4(0.25f, 1.0f, 0.45f, 1.0f);
    else if (backendState.status == V2::Profiles::RenderBackendProbeStatus::ManualApplied ||
             backendState.status == V2::Profiles::RenderBackendProbeStatus::Reading ||
             backendState.status == V2::Profiles::RenderBackendProbeStatus::DeviceNotReady)
        statusCol = ImVec4(1.0f, 0.78f, 0.30f, 1.0f);
    else if (backendState.status == V2::Profiles::RenderBackendProbeStatus::ReadFailed ||
             backendState.status == V2::Profiles::RenderBackendProbeStatus::UnknownValue ||
             backendState.status == V2::Profiles::RenderBackendProbeStatus::MatrixMismatch ||
             backendState.status == V2::Profiles::RenderBackendProbeStatus::IdentityChanged)
        statusCol = ImVec4(1.0f, 0.45f, 0.35f, 1.0f);

    SettingRow(zh ? "探测状态" : "Backend status");
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, statusCol);
    if (backendState.rawValueValid) {
        ImGui::TextWrapped("%s (device+0x2C = %u)", statusText, backendState.rawValue);
    } else {
        ImGui::TextWrapped("%s", statusText);
    }
    ImGui::PopStyleColor();
    ImGui::PopID();
}

void DrawMiscGeneralPage() {
    const bool zh = OW::Config::uiLanguage == 1;
    const float scale = (std::max)(1.0f, ImGui::GetFontSize() / 15.0f);
    const float availWidth = ImGui::GetContentRegionAvail().x;
    const bool twoColumns = availWidth >= 660.0f * scale;
    const float colHeight = (std::max)(240.0f, ImGui::GetContentRegionAvail().y);
    const float colWidth = twoColumns ? (availWidth - 16.0f) * 0.5f : 0.0f;

    // ---- Left column: Profiles & Menu Appearance ----
    ImGui::BeginChild("GeneralLeft", ImVec2(colWidth, twoColumns ? colHeight : 0.0f),
                      twoColumns ? ImGuiChildFlags_None : ImGuiChildFlags_AutoResizeY);
    UIGroupBox(T(UiText::GroupConfigProfile));
    {
        static char profileName[kConfigProfileNameBufferSize] = "";
        static char newProfileName[kConfigProfileNameBufferSize] = "";
        static bool profileNameInitialized = false;

        std::vector<std::string> profiles = EnumerateConfigProfiles();
        std::vector<const char*> profileItems;
        profileItems.reserve(profiles.size());
        for (const std::string& profile : profiles)
            profileItems.push_back(profile.c_str());

        if (!profileNameInitialized) {
            CopyConfigProfileName(profileName, OW::Config::configFileName);
            profileNameInitialized = true;
        }

        SettingRow(T(UiText::ActiveProfile));
        PushControlWidth();
        int selectedProfileIndex = FindConfigProfileIndex(profiles, OW::Config::configFileName);
        if (UISelect("##configProfile", &selectedProfileIndex,
                     profileItems.data(), static_cast<int>(profileItems.size()), false)) {
            const std::string selectedProfile = profiles[static_cast<size_t>(selectedProfileIndex)];
            if (SelectConfigProfile(selectedProfile.c_str(), profileName))
                SetPersistenceStatus(PersistLastConfigProfile(), T(UiText::SavedAllChanges));
            else
                SetPersistenceStatus(false, "");
        }
        ImGui::PopItemWidth();

        SettingTooltip(T(UiText::SavePolicyNotice));

        const float profileActionButtonWidth = (std::max)(
            68.0f,
            (std::max)(ImGui::CalcTextSize(T(UiText::Open)).x, ImGui::CalcTextSize(T(UiText::Create)).x) + 24.0f);
        SettingRow(T(UiText::Folder));
        {
            char folderBuffer[MAX_PATH] = {};
            const std::string configDirectory = OW::Config::ConfigDirectoryPath();
            std::snprintf(folderBuffer, sizeof(folderBuffer), "%s", configDirectory.c_str());
            const float spacing = ImGui::GetStyle().ItemSpacing.x + kControlRightPadding;
            const float folderWidth = MaxFloat(
                90.0f,
                ImGui::GetContentRegionAvail().x - profileActionButtonWidth - spacing);
            ImGui::PushItemWidth(folderWidth);
            ImGui::InputText("##configFolder", folderBuffer, IM_ARRAYSIZE(folderBuffer),
                             ImGuiInputTextFlags_ReadOnly);
            ImGui::PopItemWidth();
            ImGui::SameLine();
            if (ImGui::Button(T(UiText::Open), ImVec2(profileActionButtonWidth, ControlHeight())))
                ShellExecuteA(nullptr, "open", configDirectory.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }

        SettingRow(T(UiText::NewProfile));
        {
            const float spacing = ImGui::GetStyle().ItemSpacing.x + kControlRightPadding;
            const float inputWidth = MaxFloat(
                90.0f,
                ImGui::GetContentRegionAvail().x - profileActionButtonWidth - spacing);
            ImGui::PushItemWidth(inputWidth);
            ImGui::InputText("##newConfigProfile", newProfileName, IM_ARRAYSIZE(newProfileName));
            ImGui::PopItemWidth();
            ImGui::SameLine();
            if (ImGui::Button(T(UiText::Create), ImVec2(profileActionButtonWidth, ControlHeight()))) {
                const std::string normalizedProfile = NormalizeProfileFileName(newProfileName);
                if (CreateConfigProfileFromCurrent(normalizedProfile) &&
                    SelectConfigProfile(normalizedProfile.c_str(), profileName, false)) {
                    const bool remembered = PersistLastConfigProfile();
                    newProfileName[0] = '\0';
                    SetPersistenceStatus(remembered, T(UiText::CreatedConfigProfile));
                } else {
                    SetPersistenceStatus(false, "");
                }
            }
        }
    }
    CloseGroupBox();

    UIGroupBox(T(UiText::GroupMenu));
    {
        SettingRow(T(UiText::Language));
        PushControlWidth();
        int uiLanguage = OW::Config::ClampUiLanguage(OW::Config::uiLanguage);
        if (UISelect("##uiLanguage", &uiLanguage, kUiLanguageOptions, IM_ARRAYSIZE(kUiLanguageOptions)))
        {
            OW::Config::uiLanguage = OW::Config::ClampUiLanguage(uiLanguage);
            UI::Preferences::values.language=OW::Config::uiLanguage;
            UI::Preferences::Save();
        }
        ImGui::PopItemWidth();

        auto& preferences = UI::Preferences::values;
        bool preferenceChanged = false;
        std::vector<const UI::Preferences::ThemePreset*> allThemes;
        std::vector<const char*> themeNames;
        int activeThemeIndex = -1;
        for (const auto& p : UI::Preferences::BuiltinThemePresets()) {
            if (p.id == preferences.activeThemeId) activeThemeIndex = static_cast<int>(allThemes.size());
            allThemes.push_back(&p);
            themeNames.push_back(p.name.c_str());
        }
        for (const auto& p : preferences.customThemes) {
            if (p.id == preferences.activeThemeId) activeThemeIndex = static_cast<int>(allThemes.size());
            allThemes.push_back(&p);
            themeNames.push_back(p.name.c_str());
        }
        const char* customLabel = zh ? "自定义" : "Custom";
        if (activeThemeIndex < 0) {
            activeThemeIndex = static_cast<int>(themeNames.size());
            themeNames.push_back(customLabel);
        }
        SettingRow(zh ? "界面预设" : "Theme preset");
        PushControlWidth();
        if (UISelect("##menuSkin", &activeThemeIndex, themeNames.data(), static_cast<int>(themeNames.size()), false)) {
            if (activeThemeIndex >= 0 && activeThemeIndex < static_cast<int>(allThemes.size())) {
                UI::Preferences::ApplyThemePreset(allThemes[static_cast<size_t>(activeThemeIndex)]->id);
                preferenceChanged = true;
            }
        }
        ImGui::PopItemWidth();

        if (UIColorEdit(zh ? "菜单暗底色" : "Base dark color", &preferences.baseDark)) {
            preferences.baseDark.w = 1.0f;
            preferences.activeThemeId.clear();
            preferences.customAccent = true;
            preferenceChanged = true;
        }
        if (UIColorEdit(zh ? "强调色" : "Accent color", &preferences.accent)) {
            preferences.accent.w = 1.0f;
            preferences.activeThemeId.clear();
            preferences.customAccent = true;
            preferenceChanged = true;
        }
        {
            static char newThemeBuf[48] = "";
            const bool full = preferences.customThemes.size() >= UI::Preferences::kMaxCustomThemePresets;
            const char* saveBtnText = zh ? "存为预设" : "Save preset";
            const float btnW = (std::max)(82.0f, ImGui::CalcTextSize(saveBtnText).x + 20.0f);
            SettingRow(zh ? "新建外观预设" : "New theme preset");
            ImGui::BeginDisabled(full);
            const float inputW = MaxFloat(80.0f, ImGui::GetContentRegionAvail().x - btnW - ImGui::GetStyle().ItemSpacing.x - kControlRightPadding);
            ImGui::PushItemWidth(inputW);
            const bool enterSave = ImGui::InputText("##newThemePresetName", newThemeBuf, sizeof(newThemeBuf), ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::PopItemWidth();
            ImGui::SameLine();
            if ((enterSave || ImGui::Button(saveBtnText, ImVec2(btnW, ControlHeight()))) && !full) {
                if (!UI::Preferences::AddCustomThemePreset(newThemeBuf, preferences.baseDark, preferences.accent).empty()) {
                    newThemeBuf[0] = '\0';
                    preferenceChanged = true;
                }
            }
            ImGui::EndDisabled();
            const auto* activeCustom = UI::Preferences::FindThemePreset(preferences.activeThemeId);
            if (activeCustom && !activeCustom->builtin) {
                SettingRow(zh ? "删除当前预设" : "Delete active preset");
                if (ImGui::Button(zh ? "删除此自定义预设" : "Delete custom preset", ImVec2(0, ControlHeight()))) {
                    UI::Preferences::DeleteCustomThemePreset(activeCustom->id);
                    preferenceChanged = true;
                }
            }
        }
        SettingRow(zh ? "减少动画" : "Reduce motion");
        preferenceChanged |= UICheckbox("##reduceMotion", &preferences.reducedMotion);
        SettingRow(zh ? "登录毛玻璃" : "Login glass");
        preferenceChanged |= UICheckbox("##loginGlass", &preferences.loginGlass);
        SettingRow(zh ? "控制台分层" : "Console layers");
        preferenceChanged |= UICheckbox("##consoleLayers", &preferences.consoleLayers);
        if (preferenceChanged) {
            UI::Theme::Apply();
            UI::Preferences::Save();
        }
        if (!UI::Preferences::Error().empty()) ImGui::TextWrapped("%s", UI::Preferences::Error().c_str());
    }
    CloseGroupBox();
    ImGui::EndChild();

    // ---- Right column: Overlay Mode, Host Mouse Passthrough & Visibility ----
    if (twoColumns) ImGui::SameLine(0.0f, 16.0f);
    ImGui::BeginChild("GeneralRight", ImVec2(0.0f, twoColumns ? colHeight : 0.0f),
                      twoColumns ? ImGuiChildFlags_None : ImGuiChildFlags_AutoResizeY);

    UIGroupBox(zh ? "覆盖层与运行" : "Overlay & runtime");
    {
        const float availBtn = MaxFloat(120.0f, ImGui::GetContentRegionAvail().x - kControlRightPadding);

        SettingRow(zh ? "运行模式" : "Overlay mode");
        PushControlWidth();
        const char* modeLabelsZh[] = { "双机模式", "单机模式" };
        const char* modeLabelsEn[] = { "Dual-PC", "Single-PC" };
        int overlayMode = OW::Config::overlayTransparentBackground ? 1 : 0;
        if (UISelect("##overlayBackgroundMode", &overlayMode, zh ? modeLabelsZh : modeLabelsEn, 2, false)) {
            const bool transparentBackground = (overlayMode == 1);
            if (!g_Overlay.SetCanvasTransparentBackground(transparentBackground))
                OW::Config::overlayTransparentBackground = g_Overlay.IsCanvasTransparentBackground();
            else
                OW::Config::overlayTransparentBackground = transparentBackground;
        }
        ImGui::PopItemWidth();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", zh
                ? "双机模式：全速实色全屏画布供融合器叠加，可自定义底色。\n单机模式：逐像素透明画布并自动穿透点击，适合同桌面叠加。"
                : "Dual-PC: full-speed solid canvas for hardware fusers.\nSingle-PC: per-pixel transparent click-through overlay.");

        if (!OW::Config::overlayTransparentBackground) {
            if (UIColorEdit(zh ? "双机画布底色" : "Solid canvas color", &OW::Config::overlaySolidBackgroundColor)) {
                OW::Config::overlaySolidBackgroundColor.w = 1.0f;
            }
            SettingRow(zh ? "默认纯黑" : "Reset solid color");
            if (ImGui::Button(zh ? "恢复融合器纯黑" : "Reset to fuser black", ImVec2((std::min)(180.0f, availBtn), ControlHeight()))) {
                OW::Config::overlaySolidBackgroundColor = ImVec4(1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f, 1.0f);
            }
        }

        DrawOverlayMonitorSelector("general", zh, true);

        SettingRow(L("Overlay frame limit"));
        PushControlWidth();
        UISlider("##overlayFrameLimit", &OW::Config::overlayFrameLimit, 0, 2000,
                 AtOrBelow(L("Unlimited"), 0, Number(0, " FPS")));
        ImGui::PopItemWidth();

        SettingRow(L("Actual overlay FPS"));
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%.0f FPS", Diagnostics::RenderFps());

        {
            static constexpr int kHotRateValues[] = { 150, 200, 240, 300 };
            const char* hotRateLabelsZh[] = { "150 Hz (2:1 省流)", "200 Hz", "240 Hz", "300 Hz (全速)" };
            const char* hotRateLabelsEn[] = { "150 Hz (2:1 Eco)", "200 Hz", "240 Hz", "300 Hz (Full)" };
            const int currentHz = OW::Config::NormalizeEntityHotRateHz(
                OW::Config::entityHotRateHz.load(std::memory_order_acquire));
            int rateIndex = 3;
            for (int idx = 0; idx < 4; ++idx) {
                if (kHotRateValues[idx] == currentHz) {
                    rateIndex = idx;
                    break;
                }
            }
            SettingRow(zh ? "实体热读频率" : "Entity hot read rate");
            PushControlWidth();
            if (UISelect("##entityHotRateHz", &rateIndex, zh ? hotRateLabelsZh : hotRateLabelsEn, 4, false)) {
                rateIndex = std::clamp(rateIndex, 0, 3);
                OW::Config::entityHotRateHz.store(kHotRateValues[rateIndex], std::memory_order_release);
            }
            ImGui::PopItemWidth();
            SettingTooltip(zh
                ? "保持 ViewMatrix 固定 300 Hz（瞄准与 1kHz 拟人相机反馈不变），实体热读按设定频率在单线程内交错执行。150 Hz 与 300 Hz 严格 2:1 锁相，可大幅降低 DMA 带宽占空比。"
                : "Keeps ViewMatrix locked at 300 Hz for aimbot/1kHz humanizer camera feedback while interleaving entity hot scatter at the selected rate inside entity_thread. 150 Hz is cleanly 2:1 phase-locked with 300 Hz.");
        }

        SettingRow(L("Prevent display sleep"));
        if (UICheckbox("##preventDisplaySleep", &UI::Preferences::values.preventDisplaySleep)) {
            OW::DisplayWakeLock::Apply(UI::Preferences::values.preventDisplaySleep);
            UI::Preferences::Save();
        }
        SettingTooltip(zh
            ? "阻止当前运行 V3 的电脑（副机）因空闲自动熄屏或休眠，适合双机融合器长期挂机。不影响手动 Win+L 锁屏。"
            : "Prevents this PC running V3 from turning off the display or sleeping while idle. Ideal for dual-PC fuser setups; does not block manual Win+L lock.");

        SettingRow(L("Allow memory write"));
#ifdef UNLEASHED_OBSERVATION_ONLY
        {
            bool allowWrite = false;
            ImGui::BeginDisabled();
            UICheckbox("##allowMemoryWrite", &allowWrite);
            ImGui::EndDisabled();
            SettingTooltip(zh
                ? "当前为只读观察构建（UNLEASHED_OBSERVATION_ONLY），编译期已禁用所有内存写入。"
                : "This build was compiled with UNLEASHED_OBSERVATION_ONLY; all memory writes are disabled at build time.");
        }
#else
        {
            bool allowWrite = UI::Preferences::ActiveAllowMemoryWrite();
            if (UICheckbox("##allowMemoryWrite", &allowWrite)) {
                UI::Preferences::SetActiveAllowMemoryWrite(allowWrite);
                if (!allowWrite) {
                    OW::Config::gameOutlines = false;
                    OW::OutlineBrightness::Disable();
                }
                UI::Preferences::Save();
            }
            SettingTooltip(zh
                ? "开启后允许写入游戏内存以控制游戏描边与原生轮廓亮度，并在视觉页面显示「游戏描边」设置；关闭时隐藏相关开关并停止描边写入。"
                : "Allows writing game memory for Game Outlines and Native Outline Brightness, and shows the Game Outlines card in Visuals. When off, outline controls are hidden and outline writes are disabled.");
        }
#endif

        const bool reconnectBusy = OW::ProcessConnection::IsRecoveryBusy();
        SettingRow("DMA");
        if (reconnectBusy) ImGui::BeginDisabled();
        if (ImGui::Button(L("Rebuild DMA connection"), ImVec2((std::min)(180.0f, availBtn), ControlHeight()))) {
            StopFirePatternRecorder();
            OW::ProcessConnection::RequestDmaRecovery();
        }
        if (reconnectBusy) ImGui::EndDisabled();

        const bool connected = OW::ProcessConnection::IsConnected();
        const bool connecting = OW::ProcessConnection::IsConnecting();
        const ImVec4 statusColor = connected
            ? ImVec4(0.25f, 1.0f, 0.45f, 1.0f)
            : connecting
                ? ImVec4(1.0f, 0.75f, 0.25f, 1.0f)
                : ImVec4(1.0f, 0.45f, 0.35f, 1.0f);

        SettingRow(T(UiText::RuntimeVersion));
        ImGui::AlignTextToFramePadding();
        const auto layout = V2::Profiles::Snapshot();
        const auto* matched = V2::Profiles::MatchedProfile(layout.detection);
        if (connected && matched) {
            ImGui::PushStyleColor(ImGuiCol_Text, statusColor);
            ImGui::Text("%s %s", matched->region, matched->build);
            ImGui::PopStyleColor();
        } else {
            ImGui::TextDisabled("%s", zh ? "未识别" : "Unrecognized");
        }

        SettingRow(T(UiText::Process));
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, statusColor);
        if (connected) {
            ImGui::Text("PID %d", OW::ProcessConnection::ConnectedPid());
        } else {
            ImGui::TextUnformatted(connecting ? (zh ? "连接中..." : "Connecting...") : (zh ? "未连接" : "Disconnected"));
        }
        ImGui::PopStyleColor();

        DrawRenderBackendSelector("general", zh);
    }
    CloseGroupBox();

    UIGroupBox(zh ? "主机鼠标控菜单" : "Host mouse menu control");
    {
        const char* passModesZh[] = { "关闭", "按键切换", "按住有效" };
        const char* passModesEn[] = { "Off", "Toggle", "Hold" };
        SettingRow(zh ? "鼠标直通" : "Mouse passthrough");
        PushControlWidth();
        UISelect("##remoteCursorMode", &OW::Config::remoteCursorMode, zh ? passModesZh : passModesEn, 3, false);
        ImGui::PopItemWidth();
        SettingTooltip(zh
            ? "通过 DMA 读取游戏主机光标位置与鼠标按键，用主机鼠标直接隔空操作副机菜单。"
            : "Reads the game PC cursor via DMA so your host mouse can operate this menu directly.");

        if (OW::Config::remoteCursorMode != 0) {
            SettingRow(zh ? "直通开关热键" : "Passthrough key");
            PushControlWidth();
            UIKeyBinding("##remoteCursorKey", &OW::Config::remoteCursorKey, KeyBindingStorage::VirtualKey);
            ImGui::PopItemWidth();
            if (OW::Config::remoteCursorKey == OW::Config::MenuToggleKey)
                OW::Config::remoteCursorKey = 0;

            const auto snap = RemoteMenuCursor::Snapshot();
            const bool learning = snap.state == RemoteMenuCursor::State::Learning;
            const bool dmaKeyReady = KeyState::IsDmaKeyStateReady();

            SettingRow(zh ? "光标校准" : "Cursor calibration");
            if (!learning) {
                ImGui::BeginDisabled(!dmaKeyReady);
                if (ImGui::Button(zh ? "自动配置光标" : "Auto-configure cursor", ImVec2(0, ControlHeight()))) {
                    const int detectedW = OW::detectedScreenWidth.load();
                    const int detectedH = OW::detectedScreenHeight.load();
                    const int hostW = detectedW > 0 ? detectedW : OW::Config::manualScreenWidth;
                    const int hostH = detectedH > 0 ? detectedH : OW::Config::manualScreenHeight;
                    RemoteMenuCursor::StartCalibration(hostW, hostH);
                }
                ImGui::EndDisabled();
                if (OW::Config::remoteCursorDelta != 0 || snap.state == RemoteMenuCursor::State::Locked) {
                    ImGui::SameLine();
                    if (ImGui::Button(zh ? "清除" : "Clear", ImVec2(0, ControlHeight()))) {
                        RemoteMenuCursor::ClearCalibration();
                        OW::Config::remoteCursorDelta = 0;
                        OW::Config::remoteCursorHostWidth = 0;
                        OW::Config::remoteCursorHostHeight = 0;
                    }
                }
            } else {
                if (ImGui::Button(zh ? "取消学习" : "Cancel", ImVec2(0, ControlHeight())))
                    RemoteMenuCursor::CancelCalibration();
            }

            SettingRow(zh ? "校准状态" : "Status");
            ImGui::AlignTextToFramePadding();
            if (!dmaKeyReady) {
                ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.30f, 1.0f), "%s",
                    zh ? "DMA 键鼠未就绪" : "DMA KeyState not ready");
            } else if (snap.state == RemoteMenuCursor::State::Learning) {
                ImGui::TextColored(ImVec4(0.45f, 0.78f, 1.0f, 1.0f),
                    zh ? "学习中（候选 %zu · 采样 %d），请在主机上画圈晃动鼠标..."
                       : "Learning (%zu candidates, %d samples) - keep moving host mouse...",
                    snap.candidates, snap.samples);
            } else if (snap.state == RemoteMenuCursor::State::Locked) {
                ImGui::TextColored(ImVec4(0.25f, 1.0f, 0.45f, 1.0f),
                    zh ? "已锁定 (%dx%d · delta %lld)" : "Locked (%dx%d · delta %lld)",
                    snap.hostWidth, snap.hostHeight, static_cast<long long>(snap.delta));
            } else if (snap.state == RemoteMenuCursor::State::Failed) {
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s",
                    snap.detail.empty() ? (zh ? "校准失败，请重试" : "Calibration failed") : snap.detail.c_str());
            } else if (OW::Config::remoteCursorDelta != 0) {
                ImGui::TextDisabled(zh ? "已有校准记录，等待恢复 (delta %lld)" : "Saved calibration pending restore (delta %lld)",
                    static_cast<long long>(OW::Config::remoteCursorDelta));
            } else {
                ImGui::TextDisabled("%s", zh ? "未校准：点击「自动配置光标」并在主机晃动鼠标" : "Uncalibrated: click Auto-configure and move host mouse");
            }
        }
    }
    CloseGroupBox();

    UIGroupBox(zh ? "可见性与射线" : "Visibility and rays");
    {
        SettingRow(zh ? "全局可见性模式" : "Visibility mode");
        PushControlWidth();
        const char* visModesZh[] = { "实体", "轮廓", "射线 (UniCore)", "混合射线 (Embree+UniCore)" };
        const char* visModesEn[] = { "Lite", "Vision", "Ray (UniCore)", "Hybrid (Embree+UniCore)" };
        int visMode = UI::Preferences::ActiveVisibilityMode();
        if (UISelect("##visibilityMode", &visMode, zh ? visModesZh : visModesEn, 4, false)) {
            UI::Preferences::SetActiveVisibilityMode(visMode);
            SetPersistenceStatus(UI::Preferences::Save(), T(UiText::SavedAllChanges));
        }
        ImGui::PopItemWidth();
        {
            const int activeRayBackend = UI::Preferences::ActiveRayBackend();
            const bool serviceBound = OW::RayRuntime::HasAttachedService();
            const uint64_t sceneEpoch = OW::RayRuntime::SceneEpoch();
            const bool embreeLoaded = OW::RayRuntime::HasLoadedEmbreeMap();
            if (UI::Preferences::ActiveUsesEmbree()) {
                if (embreeLoaded) {
                    const auto meta = OW::RayRuntime::EmbreeScene().Metadata();
                    ImGui::TextColored(ImVec4(0.45f, 0.92f, 0.60f, 1.0f),
                        zh ? "Embree 静态地图已加载：0x%04X (%s · %u 三角) | 动态碰撞体：%s"
                           : "Embree map loaded: 0x%04X (%s · %u tris) | Dynamic: %s",
                        meta.mapIndex, meta.mapName.c_str(), meta.triangleCount,
                        (serviceBound && sceneEpoch != 0)
                            ? (zh ? "UniCore 就绪" : "UniCore active")
                            : (zh ? "仅静态+护盾几何" : "Static + Barrier only"));
                } else {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.30f, 1.0f));
                    ImGui::TextWrapped("%s", (serviceBound && sceneEpoch != 0)
                        ? (zh ? "当前地图未加载离线 .tri，已自动回退到 UniCore 射线。"
                              : "No offline .tri loaded for current map; automatically falling back to UniCore.")
                        : (zh ? "等待地图识别加载 Embree .tri，且 UniCore 场景尚未建立。"
                              : "Waiting for map .tri load and UniCore scene binding."));
                    ImGui::PopStyleColor();
                }
            } else if (OW::RayPolicyNeedsServiceNotice(activeRayBackend, serviceBound, sceneEpoch)) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.30f, 1.0f));
                ImGui::TextWrapped("%s", !serviceBound
                    ? (zh ? "已选射线模式，但当前无活动射线服务。"
                          : "Ray mode is selected but no ray service is attached.")
                    : (zh ? "射线场景尚未建立（未进对局或切图中）。"
                          : "Ray scene not ready yet (not in match or loading)."));
                ImGui::PopStyleColor();
            }
        }
    }
    CloseGroupBox();
    ImGui::EndChild();
}

void DrawMiscDiagnosticsPage() {
    const auto profile = V2::Profiles::Snapshot();
    const auto* matched = V2::Profiles::MatchedProfile(profile.detection);
    const bool zh = OW::Config::uiLanguage == 1;
    UIGroupBox(zh ? "版本与布局" : "Version and layout");
    int selected = V2::Profiles::requestedProfile.load() + 1;
    const char* choicesEn[] = {"Auto", "CN", "World", "Nexon"};
    const char* choicesZh[] = {"自动识别 (Auto)", "国服 (CN)", "国际服 (World)", "韩服 (Nexon)"};
    SettingRow(zh ? "目标区服" : "Target region");
    PushControlWidth();
    if (UISelect("##RequestedProfile", &selected, zh ? choicesZh : choicesEn, 4, false)) {
        V2::Profiles::requestedProfile.store(selected - 1);
        OW::ProcessConnection::RequestReconnect();
    }
    ImGui::PopItemWidth();
    SettingRow(zh ? "匹配状态" : "Layout status");
    ImGui::AlignTextToFramePadding();
    if (matched)
        ImGui::TextWrapped(zh ? "已识别 %s · %s" : "Matched %s · %s", matched->region, matched->build);
    else
        ImGui::TextWrapped("%s", V2::Profiles::StatusText(profile.detection.status));
    DrawRenderBackendSelector("diag", zh);
    if (matched && OW::ProcessConnection::IsConnected()) {
        const auto runtime = Diagnostics::Snapshot();
        ImGui::Text("已发布实体 %zu", runtime.entityCount);
        if (runtime.entityCount == 0)
            ImGui::TextWrapped("等待实体字段完成采集");
        if (!matched->Offsets().VisibilityValueOffset)
            ImGui::TextWrapped("该版本缺少可见性布局");
        if (!matched->Offsets().InputMouseScaleX_RVA)
            ImGui::TextWrapped("该版本缺少游戏鼠标缩放偏移");
    }
    CloseGroupBox();

    DrawRuntimeReadinessDetails();
    UIGroupBox(T(UiText::GroupDiagnostics));
    {
        ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.0f, 1),
            "DMA KeyState reads host Windows VK state (keyboard and mouse)");
        const uint64_t keyStateAddress = KeyState::gafAsyncKeyStateAddr.load();
        const KeyState::ResolverDiagnostics resolver = KeyState::SnapshotResolverDiagnostics();
        if (KeyState::initialized.load() && keyStateAddress != 0) {
            ImGui::TextColored(ImVec4(0.25f, 1.0f, 0.45f, 1),
                "DMA KeyState ready: build=%lu profile=%s method=%s module=%s session=%lu proxyPid=%lu addr=0x%llX size=%zu slotsRva=0x%llX slotsMethod=%s keyOffset=0x%llX keyMethod=%s",
                static_cast<unsigned long>(resolver.build),
                resolver.profile.c_str(),
                resolver.method.c_str(),
                resolver.module.c_str(),
                static_cast<unsigned long>(resolver.resolvedSessionId),
                static_cast<unsigned long>(resolver.proxyPid),
                static_cast<unsigned long long>(keyStateAddress),
                KeyState::keyStateByteCount.load(),
                static_cast<unsigned long long>(resolver.slotsRva),
                resolver.slotsMethod.c_str(),
                static_cast<unsigned long long>(resolver.keyStateOffset),
                resolver.keyOffsetMethod.c_str());
        } else {
            ImGui::TextColored(ImVec4(1, 0.35f, 0.2f, 1),
                "DMA KeyState resolver pending/failed: build=%lu profile=%s method=%s module=%s; check Diagnostic Log",
                static_cast<unsigned long>(resolver.build),
                resolver.profile.c_str(),
                resolver.method.c_str(),
                resolver.module.c_str());
            if (!resolver.lastFailureDetails.empty()) {
                ImGui::TextWrapped("Last resolver failure: %s", resolver.lastFailureDetails.c_str());
            }
        }

        DrawAimHotkeyProbe();
        ImGui::Spacing();

        SettingRow(T(UiText::FireRecorder));
        if (IsFirePatternRecorderRunning()) {
            if (UIActionButton(T(UiText::Stop), 72.0f))
                StopFirePatternRecorder();
        } else {
            if (UIActionButton(T(UiText::Start), 72.0f))
                StartFirePatternRecorder();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", L("Records left/right mouse button down/up edges from DMA KeyState for up to 8 seconds.\nPerform one full fire-pattern cycle plus the first press of the next cycle, then press Stop.\nResults are written to undma_cn_aim_diag.log and the log overlay."));
        }
        ImGui::SameLine();
        bool recorderInterrupted = false;
        const std::string recorderStatus = GetFirePatternRecorderStatus(recorderInterrupted);
        ImGui::PushTextWrapPos();
        ImGui::TextColored(recorderInterrupted ? ImVec4(1.0f, 0.45f, 0.35f, 1.0f)
                                               : ImVec4(0.60f, 0.60f, 0.60f, 1.0f),
                           "%s", L(recorderStatus.c_str()));
        ImGui::PopTextWrapPos();

        ImGui::Spacing();
        SettingRow(T(UiText::DryRunLogOnly));
        UICheckbox("##DryRunLogOnly", &OW::Config::aimDryRun);
        if (OW::Config::aimDryRun) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ImVec4(1, 0.5f, 0, 1), "%s", T(UiText::NoCursorMovement));
        }
        bool showLogOverlay = Diagnostics::IsLogOverlayVisible();
        SettingRow(T(UiText::ShowLogOverlay));
        if (UICheckbox("##ShowLogOverlay", &showLogOverlay))
            Diagnostics::SetLogOverlayVisible(showLogOverlay);
        ImGui::SameLine(0, 10);
        if (ImGui::Button(T(UiText::ClearLog), ImVec2(0, ControlHeight())))
            Diagnostics::ClearLogLines();
        SettingRow(T(UiText::VerboseAimLogs));
        UICheckbox("##VerboseAimLogs", &OW::Config::aimVerboseLog);
        SettingTooltip(T(UiText::VerboseLogsWarning));
        SettingRow(T(UiText::LogIntervalMs));
        PushControlWidth();
        UISlider("##LogInterval", &OW::Config::aimDryRunLogIntervalMs, 50.0f, 1000.0f, Number(0, " ms"));
        ImGui::PopItemWidth();
    }
    CloseGroupBox();
}

void DrawMiscBehaviorPage() {
    using namespace OW::Config;
    static int selectedId=View_aimBehaviorPresets().empty()?-1:View_aimBehaviorPresets().front().id,lastId=-2;
    static AimBehaviorPreset draft{};
    static char name[64]="Behavior Preset";
    bool changed=false;
    UIGroupBox("Behavior modes");
    SettingRow("Behavior mode");PushControlWidth();
    if(UISelectAimBehaviorPreset("##modeDefinition",&selectedId,-1,"New mode")) lastId=-2;
    ImGui::PopItemWidth();
    auto* selected=FindMutableAimBehaviorPreset(selectedId);
    if(lastId!=selectedId) {
        draft=selected?*selected:AimBehaviorPreset{};
        CopyPresetNameToBuffer(draft.name,name);lastId=selectedId;
    }
    auto& mode=selected?*selected:draft;
    SettingRow("Preset Name");PushControlWidth();
    if(ImGui::InputText("##modeName",name,IM_ARRAYSIZE(name))) {mode.name=NormalizeUiPresetName(name,"Behavior Preset",-1);changed=true;}
    ImGui::PopItemWidth();
    SettingRow("Aim Behavior");PushControlWidth();
    ImGui::BeginDisabled(mode.defaultBehavior >= 0);
    if(UISelect("##modeBehavior",&mode.behavior,kAimBehavior,IM_ARRAYSIZE(kAimBehavior))) {
        if(!selected) {
            mode.firePolicy=static_cast<int>(OW::DefaultFirePolicyForBehavior(
                static_cast<OW::AimBehaviorType>(mode.behavior)));
            mode.keepFiring=mode.firePolicy==static_cast<int>(OW::FirePolicyType::KeepFiring) ||
                mode.firePolicy==static_cast<int>(OW::FirePolicyType::TrackingWithHold);
        }
        changed=true;
    }
    ImGui::PopItemWidth();
    ImGui::EndDisabled();
    SettingTooltip(L("Edit mode structure and defaults here. Existing Slot parameters stay independent."));
    changed|=UI::BehaviorTuningEditor(mode,mode.behavior);
    changed|=UI::AimPlanEditor::Motion(mode.motion);
    mode.method=mode.motion.method;mode.methodPresetId=-1;
    const bool modeListFull = std::count_if(Read_aimBehaviorPresets().begin(), Read_aimBehaviorPresets().end(),
        [](const auto& p) { return p.defaultBehavior < 0; }) >= 64;
    SettingRow(OW::Config::uiLanguage == 1 ? "模式操作" : "Mode actions");
    ImGui::BeginDisabled(modeListFull);
    if(UIActionButton(L("Save as new mode"),124.f)) {
        auto created=CaptureBehaviorPresetFromCurrent(mode.behavior,mode.method,-1,mode.baseSpeed,
            mode.startLimiter,mode.moveSplitEnabled,mode.moveSplitMaxPixels,mode.moveSplitDelayUs,name);
        static_cast<AimBehaviorTuning&>(created)=mode;created.motion=mode.motion;
        View_aimBehaviorPresets().push_back(created);selectedId=created.id;lastId=-2;changed=true;
    }
    ImGui::EndDisabled();
    if(modeListFull) SettingTooltip(L("The mode list is full (64). Delete an unused mode to add another."));
    if(selectedId>=0) {
        const auto* deleteCandidate=FindAimBehaviorPreset(selectedId);
        const bool protectedDefault=deleteCandidate && deleteCandidate->defaultBehavior>=0;
        const bool used=AimBehaviorPresetInUse(selectedId);
        ImGui::SameLine();ImGui::BeginDisabled(used);
        if(UIActionButton(L("Delete mode"),124.f)) {
            std::erase_if(View_aimBehaviorPresets(),[&](const auto& p){return p.id==selectedId && p.defaultBehavior<0;});
            selectedId=-1;lastId=-2;changed=true;
        }
        ImGui::EndDisabled();
        if(protectedDefault) SettingTooltip(L("Default modes cannot be deleted."));
        else if(used) SettingTooltip(L("This mode is in use. Choose another mode in its Slots before deleting it."));
    }
    CloseGroupBox();
    UIGroupBox("Output shaping");
    {
        const bool humanizerActive = OW::Config::IsHumanizerSelected();
        ImGui::BeginDisabled(humanizerActive);
        SettingRow(T(UiText::OvershootCurve));
        UICheckbox("##miscOvershootCurve",&aimOvershootCurve);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", OW::Config::uiLanguage == 1
            ? (humanizerActive ? "(仅传统 Method 0-5；1kHz 拟人启用时自动绕过)" : "(仅传统 Method 0-5)")
            : (humanizerActive ? "(Traditional Method 0-5 only; bypassed by Humanizer)" : "(Traditional Method 0-5 only)"));
        if(aimOvershootCurve) {
            UI::AimPlanEditor::Float("Overshoot Gain","##overshootGain",aimOvershootGain,0,1);
            UI::AimPlanEditor::Float("Overshoot Reset","##overshootReset",aimOvershootResetPixels,1,250," counts");
        }
        ImGui::EndDisabled();
    }
    CloseGroupBox();

    // ---- Human Timing & Tactical Policies (Wave 2C) ----
    UIGroupBox(OW::Config::uiLanguage == 1 ? "拟人时序与战术策略" : "Human Timing & Tactical Policies");
    {
        const bool zh = OW::Config::uiLanguage == 1;
        const bool embreeActive = UI::Preferences::ActiveUsesEmbree();
        bool tacticalChanged = false;

        SettingRow(zh ? "启用战术拟人策略" : "Enable Tactical Policies");
        tacticalChanged |= UICheckbox("##tacticalEnabled", &tacticalEnabled);
        ImGui::SameLine();
        if (UIActionButton(zh ? "恢复默认" : "Reset defaults", 108.0f)) {
            ApplyTacticalPolicyConfig(TacticalPolicyConfig{});
            tacticalChanged = true;
        }

        ImGui::BeginDisabled(!tacticalEnabled);

        SettingRow(zh ? "起手接管门控 (A->B->C)" : "Initiation Takeover (A->B->C)");
        tacticalChanged |= UICheckbox("##tacticalInitTakeover", &tacticalInitiationTakeover);
        ImGui::SameLine();
        ImGui::TextDisabled(zh ? "(联动 ABCurves Static: %.0f deg/s · 对齐 %.2f · %.0f deg)"
                               : "(Linked to ABCurves Static: %.0f deg/s | align %.2f | %.0f deg)",
                            humanizerStaticMinSpeedDegPerSec,
                            humanizerStaticAlignmentThreshold,
                            humanizerStaticTakeoverFovDeg);

        // Embree-dependent controllers: Mode 3 HybridEmbree only
        ImGui::Spacing();
        ImGui::BeginDisabled(!embreeActive);
        SettingRow(zh ? "Embree 探头抑制与架点" : "Embree Peek Hold");
        tacticalChanged |= UICheckbox("##tacticalEmbreePeekHold", &tacticalEmbreePeekHold);
        ImGui::SameLine();
        if (embreeActive) {
            ImGui::TextDisabled("%s", zh ? "(仅 Mode 3 Embree)" : "(Mode 3 Embree only)");
        } else {
            ImGui::TextColored(ImVec4(0.96f, 0.68f, 0.22f, 1.0f), "%s",
                zh ? "(仅 Mode 3 Embree；当前可见性模式已禁用)"
                   : "(Mode 3 Embree only; disabled in current visibility mode)");
        }
        if (tacticalEmbreePeekHold && ImGui::TreeNode("##tacticalEmbreePeekParams", "%s",
                zh ? "探头抑制与动态架点参数 (Mode 3 Embree)" : "Shoulder Peek & Dynamic Park Tuning (Mode 3 Embree)")) {
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "假探头最大暴露度" : "Shoulder Peek Max Exposure",
                "##tacShoulderExp", tacticalShoulderPeekMaxExposure, 0.05f, 0.90f);
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "假探头最大时长" : "Shoulder Peek Max Duration",
                "##tacShoulderMs", tacticalShoulderPeekMaxMs, 10.0f, 300.0f, " ms");
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "动态架点提前量" : "Dynamic Park Margin",
                "##tacParkMargin", tacticalDynamicParkMarginM, 0.0f, 1.50f, " m");
            ImGui::TreePop();
        }

        SettingRow(zh ? "滞空混合策略" : "Airborne Mixed Policy");
        tacticalChanged |= UICheckbox("##tacticalAirborneMixed", &tacticalAirborneMixedPolicy);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", zh ? "(仅 Mode 3 Embree · 落点架枪/顶点甩枪概率混合)"
                                     : "(Mode 3 Embree only · probabilistic landing hold vs apex flick)");
        if (tacticalAirborneMixedPolicy) {
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "落点架枪概率" : "Airborne Landing Hold Prob",
                "##tacAirHoldProb", tacticalAirborneHoldProb, 0.0f, 1.0f);
        }
        ImGui::EndDisabled();

        // Mode-agnostic human timing controllers
        ImGui::Spacing();
        SettingRow(zh ? "击杀后惯性滑行" : "Post-Kill Inertia Glide");
        tacticalChanged |= UICheckbox("##tacticalPostKillInertia", &tacticalPostKillInertia);
        if (tacticalPostKillInertia && ImGui::TreeNode("##tacticalPostKillParams", "%s",
                zh ? "击杀惯性参数" : "Post-Kill Inertia Parameters")) {
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "最小识别延迟" : "Min Recognition Lag",
                "##tacPkLagMin", tacticalPostKillLagMinMs, 20.0f, 300.0f, " ms");
            if (tacticalPostKillLagMaxMs < tacticalPostKillLagMinMs)
                tacticalPostKillLagMaxMs = tacticalPostKillLagMinMs;
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "最大识别延迟" : "Max Recognition Lag",
                "##tacPkLagMax", tacticalPostKillLagMaxMs, tacticalPostKillLagMinMs, 400.0f, " ms");
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "惯性衰减时间常数" : "Glide Decay Tau",
                "##tacPkDecayTau", tacticalPostKillDecayTauMs, 10.0f, 250.0f, " ms");
            ImGui::TreePop();
        }

        SettingRow(zh ? "随机反应门控" : "Randomized Reaction Gate");
        tacticalChanged |= UICheckbox("##tacticalRandReaction", &tacticalRandomizedReaction);
        if (tacticalRandomizedReaction && ImGui::TreeNode("##tacticalReactionParams", "%s",
                zh ? "反应分布参数" : "Reaction Distribution Parameters")) {
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "常规目标均值" : "Standard Mean",
                "##tacReactStdMean", tacticalReactionStdMeanMs, 40.0f, 400.0f, " ms");
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "常规目标标准差" : "Standard Sigma",
                "##tacReactStdSigma", tacticalReactionStdSigmaMs, 0.0f, 150.0f, " ms");
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "高机动目标均值" : "High-Mobility Mean",
                "##tacReactHiMean", tacticalReactionHiMobMeanMs, 60.0f, 500.0f, " ms");
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "高机动目标标准差" : "High-Mobility Sigma",
                "##tacReactHiSigma", tacticalReactionHiMobSigmaMs, 0.0f, 180.0f, " ms");
            tacticalChanged |= UI::AimPlanEditor::Float(zh ? "架点预瞄均值" : "Prepared Hold Mean",
                "##tacReactPrepMean", tacticalReactionPreparedMeanMs, 10.0f, 200.0f, " ms");
            ImGui::TreePop();
        }

        SettingRow(zh ? "锁定微偏移" : "Target Micro-Offset");
        tacticalChanged |= UICheckbox("##tacticalMicroOffset", &tacticalTargetMicroOffset);
        SettingTooltip(zh
            ? "在胶囊安全区内生成低频高斯微偏移，单次目标锁定期间保持固定。"
            : "Applies a low-frequency Gaussian micro-offset inside the capsule safety zone, held fixed per target lock.");

        SettingRow(zh ? "会话遥测基线守护" : "Session Telemetry Guard");
        tacticalChanged |= UICheckbox("##tacticalTelemetryGuard", &tacticalTelemetryGuard);
        ImGui::SameLine();
        {
            const TacticalTelemetryReadout tele = ReadTacticalTelemetryReadout();
            if (tele.sampleCount == 0u) {
                ImGui::TextDisabled("%s", zh ? "等待实时采样..." : "Waiting for session samples...");
            } else if (tele.abruptJumpFlagged) {
                ImGui::TextColored(ImVec4(1.00f, 0.36f, 0.28f, 1.0f),
                    zh ? "检测到 >5%% 突变 (偏差 %.1f%% · N=%u)" : "Abrupt >5%% Jump Flagged (drift %.1f%% · N=%u)",
                    tele.maxBaselineDriftPercent, tele.sampleCount);
            } else {
                ImGui::TextColored(ImVec4(0.30f, 0.90f, 0.45f, 1.0f),
                    zh ? "基线正常 (偏差 %.1f%% · N=%u)" : "Baseline Stable (drift %.1f%% · N=%u)",
                    tele.maxBaselineDriftPercent, tele.sampleCount);
            }
            if (tele.sampleCount > 0u) {
                ImGui::Indent(kDefaultLabelWidth);
                ImGui::TextDisabled(
                    "RT %.0f ms | Lock->Head %.0f ms | HS %.1f%% | PeekSuppr %u | Air H/A %u/%u",
                    tele.rollingReactionMeanMs,
                    tele.rollingLockToHeadMs,
                    tele.rollingHeadshotRatio * 100.0f,
                    tele.shoulderPeekSuppressedCount,
                    tele.airborneHoldCount,
                    tele.airborneApexFlickCount);
                ImGui::Unindent(kDefaultLabelWidth);
            }
        }

        ImGui::EndDisabled();
        if (tacticalChanged)
            ApplyTacticalPolicyConfig(ReadTacticalPolicyConfig());
    }
    CloseGroupBox();

    // ---- Read-Only Kinematic Extrapolation (Experimental Branch) ----
    UIGroupBox(OW::Config::uiLanguage == 1 ? "只读运动外推 (Extrapolation)" : "Kinematic Extrapolation (Read-Only)");
    {
        const bool zh = OW::Config::uiLanguage == 1;
        const bool embreeActive = UI::Preferences::ActiveUsesEmbree();
        OW::Config::ExtrapolationSettings ext = OW::Config::ReadExtrapolationSettings();
        bool extChanged = false;

        SettingRow(zh ? "启用运动外推" : "Enable Extrapolation");
        extChanged |= UICheckbox("##extrapEnabled", &ext.enabled);
        ImGui::SameLine();
        if (UIActionButton(zh ? "恢复默认" : "Reset defaults", 108.0f)) {
            ext = OW::Config::ExtrapolationSettings{};
            extChanged = true;
        }
        SettingTooltip(zh
            ? "纯只读运动学外推，仅补偿本地 DMA/处理/输出管线延迟（绝不补偿网络 RTT/IND）。开启时自动替代旧版 TrackingSampleAge 0.03m 偏移与 TriggerSampleAge，并协调衰减 HitboxMotionAssist 防双重提前。"
            : "Strictly read-only kinematic extrapolation compensating local DMA/processing/output latency (never network RTT/IND). Automatically supersedes legacy TrackingSampleAge/TriggerSampleAge and deconflicts HitboxMotionAssist.");

        ImGui::BeginDisabled(!ext.enabled);

        const char* modeLabelsZh[] = {
            "关闭 (沿用旧管线)",
            "仅补偿采样年龄 (保守)",
            "自适应运动学 (推荐)",
            "仅滞空弹道"
        };
        const char* modeLabelsEn[] = {
            "Off (Legacy Pipeline)",
            "Sample Age Only (Conservative)",
            "Adaptive Kinematic (Recommended)",
            "Ballistic Airborne Only"
        };
        SettingRow(zh ? "外推模式" : "Extrapolation Mode");
        PushControlWidth();
        extChanged |= UISelect("##extrapMode", &ext.mode,
            zh ? modeLabelsZh : modeLabelsEn, OW::Config::kExtrapolationModeCount, false);
        ImGui::PopItemWidth();

        ImGui::BeginDisabled(ext.mode == OW::Config::kExtrapolationModeOff);

        if (ext.mode != OW::Config::kExtrapolationModeSampleAgeOnly) {
            extChanged |= UI::AimPlanEditor::Float(
                zh ? "本地管线延迟" : "Local Pipeline Latency",
                "##extrapPipeMs", ext.pipelineLatencyMs, 0.0f, 35.0f, " ms");
            SettingTooltip(zh
                ? "仅补偿副机本地 DMA 采集 + 计算 + 键鼠硬件传输延迟（默认 8 ms）。弹道武器自动扣除 outputInputDelayMs 避免与弹道解算重复计入。"
                : "Local external DMA + processing + output transport latency budget (default 8 ms). Projectile weapons automatically exclude outputInputDelayMs to avoid double-counting.");
        }

        extChanged |= UI::AimPlanEditor::Float(
            zh ? "最大外推时窗" : "Max Horizon Cap",
            "##extrapMaxHorizonMs", ext.maxHorizonMs, 0.0f, 80.0f, " ms");
        extChanged |= UI::AimPlanEditor::Float(
            zh ? "最大位移限幅" : "Max Displacement Clamp",
            "##extrapMaxDispM", ext.maxDisplacementM, 0.05f, 1.50f, " m");

        if (ImGui::TreeNode("##extrapAdvancedTuning", "%s",
                zh ? "高级动力学与协调参数" : "Advanced Kinematic & Deconfliction Tuning")) {
            extChanged |= UI::AimPlanEditor::Float(
                zh ? "水平加速度权重" : "Horizontal Accel Weight",
                "##extrapAccelWeight", ext.accelWeight, 0.0f, 1.0f);
            extChanged |= UI::AimPlanEditor::Float(
                zh ? "变向/急停阻尼窗口" : "Reversal Damping Window",
                "##extrapRevDampMs", ext.reversalDampMs, 20.0f, 250.0f, " ms");
            extChanged |= UI::AimPlanEditor::Float(
                zh ? "静止死区速度" : "Stationary Deadband",
                "##extrapDeadband", ext.stationaryDeadbandMps, 0.0f, 2.0f, " m/s");

            SettingRow(zh ? "滞空实测重力 (17.5 m/s²)" : "Ballistic Gravity (17.5 m/s²)");
            extChanged |= UICheckbox("##extrapGravity", &ext.ballisticGravity);

            ImGui::BeginDisabled(!embreeActive);
            SettingRow(zh ? "Embree 墙体/地面裁剪" : "Embree Wall & Floor Clip");
            extChanged |= UICheckbox("##extrapEmbreeClip", &ext.embreeWorldClip);
            ImGui::SameLine();
            ImGui::TextDisabled("%s", embreeActive
                ? (zh ? "(Mode 3 已就绪)" : "(Mode 3 Ready)")
                : (zh ? "(需 Mode 3 Embree)" : "(Requires Mode 3 Embree)"));
            ImGui::EndDisabled();

            SettingRow(zh ? "游戏时钟同步 (只读)" : "Game SimClock Sync (Read-Only)");
            extChanged |= UICheckbox("##extrapSimClock", &ext.simClockSync);
            SettingTooltip(zh
                ? "从只读 ClientGame->+0x30->+0x2E0->+0x50 读取游戏仿真 tick/subtick 消除 300Hz 采样的 62.5Hz 混叠；不可用时自动无感回落 QPC 单调时钟。"
                : "Reads game simulation tick/subtick from read-only interp_context to deduplicate 300Hz vs 62.5Hz ticks; falls back seamlessly to QPC monotonic clock when unavailable.");

            SettingRow(zh ? "统一接入扳机 (Triggerbot)" : "Apply to Triggerbot");
            extChanged |= UICheckbox("##extrapTriggerbot", &ext.applyToTriggerbot);

            SettingRow(zh ? "覆盖层外推矢量调试" : "Visual Lead Vector Overlay");
            extChanged |= UICheckbox("##extrapVisualDebug", &ext.visualDebugOverlay);
            ImGui::TreePop();
        }

        ImGui::EndDisabled();
        ImGui::EndDisabled();

        // Live SimulationClock & Extrapolation Telemetry Strip (always readable & resettable)
        ImGui::Spacing();
        const auto simSnap = OW::SimulationClock::Global().Read();
        SettingRow(zh ? "游戏仿真时钟" : "Simulation Clock");
        ImGui::AlignTextToFramePadding();
        if (simSnap.valid) {
            ImGui::TextColored(ImVec4(0.30f, 0.90f, 0.48f, 1.0f),
                "Live tick=%u (%.1f Hz | subtick=%u us | delay=%.1f ms | IND=%.1f ms [RO])",
                simSnap.currentTick,
                simSnap.measuredTickHz,
                simSnap.subtickUs,
                simSnap.baseDelayMs,
                simSnap.cachedIndMs);
        } else {
            ImGui::TextDisabled(zh ? "QPC 单调时钟回落 (%s)" : "QPC Monotonic Fallback (%s)",
                OW::SimulationClock::StatusName(simSnap.status));
        }

        const auto extTele = OW::ExtrapolationRuntime::Global().ReadTelemetry();
        SettingRow(zh ? "实时外推状态" : "Live Extrapolation");
        ImGui::AlignTextToFramePadding();
        if (extTele.evalCount == 0u) {
            ImGui::TextDisabled("%s", zh ? "等待目标评估..." : "Waiting for target evaluation...");
        } else {
            ImGui::Text("%s | %.1f ms (age %.1f + pipe %.1f) | %.1f cm | conf %.0f%%",
                OW::Extrapolation::RegimeName(extTele.lastRegime),
                extTele.lastAppliedHorizonMs,
                extTele.lastSampleAgeMs,
                extTele.lastPipelineLeadMs,
                extTele.lastDisplacementCm,
                extTele.lastConfidence * 100.0f);
        }

        SettingRow(zh ? "在线误差自检" : "Online MAE Validation");
        ImGui::AlignTextToFramePadding();
        if (extTele.validationSamples == 0u) {
            ImGui::TextDisabled("%s", zh ? "等待运动目标闭环对比..." : "Waiting for moving-target validation...");
        } else {
            const float gainPct = extTele.rawMaeCm > 0.05f
                ? ((extTele.rawMaeCm - extTele.extrapMaeCm) / extTele.rawMaeCm) * 100.0f
                : 0.0f;
            const ImVec4 maeColor = gainPct >= 0.0f
                ? ImVec4(0.30f, 0.92f, 0.52f, 1.0f)
                : ImVec4(1.00f, 0.55f, 0.30f, 1.0f);
            ImGui::TextColored(maeColor,
                "Raw %.1f cm -> Extrap %.1f cm (%+.1f%% | N=%llu)",
                extTele.rawMaeCm,
                extTele.extrapMaeCm,
                -gainPct,
                static_cast<unsigned long long>(extTele.validationSamples));
            ImGui::SameLine();
            if (ImGui::SmallButton(zh ? "清零##extStatsReset" : "Reset##extStatsReset")) {
                OW::ExtrapolationRuntime::Global().ResetValidationStatsAndTelemetry();
            }
            ImGui::Indent(kDefaultLabelWidth);
            ImGui::TextDisabled(
                "Rev %llu | Strafe %llu | Clip %llu | WallPush %llu | Air %llu | TP %llu",
                static_cast<unsigned long long>(extTele.reversalDampCount),
                static_cast<unsigned long long>(extTele.strafeDampCount),
                static_cast<unsigned long long>(extTele.worldClipCount),
                static_cast<unsigned long long>(extTele.wallPushSuppressedCount),
                static_cast<unsigned long long>(extTele.airborneBallisticCount),
                static_cast<unsigned long long>(extTele.teleportResetCount));
            ImGui::Unindent(kDefaultLabelWidth);
        }

        if (extChanged)
            OW::Config::ApplyExtrapolationSettings(ext);
    }
    CloseGroupBox();
    if(ImGui::CollapsingHeader(OW::Config::uiLanguage==1?"兼容方法库":"Legacy methods"))
        DrawMiscMethodPage();
    if(changed) RefreshBehaviorModeSlots();
}

void DrawMiscMethodPage() {
    UIGroupBox(T(UiText::GroupMethod));
    {
        static int selectedMethod = 0;
        static int selectedMethodPresetId = -1;
        static int lastMethodPresetId = -2;
        static char methodPresetName[64] = "Method Preset";
        selectedMethod = OW::Config::ClampAimMethodIndex(selectedMethod);

        SettingRow(T(UiText::SubMethod));
        PushControlWidth();
        if (UISelect("##miscMethodSelector", &selectedMethod, kAimMethod, IM_ARRAYSIZE(kAimMethod))) {
            if (const OW::Config::AimMethodPreset* selectedPreset =
                    OW::Config::FindAimMethodPreset(selectedMethodPresetId)) {
                if (OW::Config::ClampAimMethodIndex(selectedPreset->method) != selectedMethod)
                    selectedMethodPresetId = -1;
            }
        }
        ImGui::PopItemWidth();

        SettingRow(T(UiText::Preset));
        PushControlWidth();
        if (UISelectAimMethodPreset("##miscMethodPreset", &selectedMethodPresetId, selectedMethod)) {
            if (const OW::Config::AimMethodPreset* selectedPreset =
                    OW::Config::FindAimMethodPreset(selectedMethodPresetId)) {
                selectedMethod = OW::Config::ClampAimMethodIndex(selectedPreset->method);
                CopyPresetNameToBuffer(selectedPreset->name, methodPresetName);
            }
        }
        ImGui::PopItemWidth();

        OW::Config::AimMethodPreset* selectedPreset =
            OW::Config::FindMutableAimMethodPreset(selectedMethodPresetId);
        if (selectedPreset &&
            OW::Config::ClampAimMethodIndex(selectedPreset->method) != selectedMethod) {
            selectedMethodPresetId = -1;
            selectedPreset = nullptr;
        }
        if (lastMethodPresetId != selectedMethodPresetId) {
            if (selectedPreset)
                CopyPresetNameToBuffer(selectedPreset->name, methodPresetName);
            else
                CopyPresetNameToBuffer("Method Preset", methodPresetName);
            lastMethodPresetId = selectedMethodPresetId;
        }

        SettingRow(T(UiText::PresetName));
        PushControlWidth();
        if (ImGui::InputText("##miscMethodPresetName", methodPresetName, IM_ARRAYSIZE(methodPresetName))) {
            if (selectedPreset)
                selectedPreset->name = NormalizeUiPresetName(methodPresetName, "Method Preset", -1);
        }
        ImGui::PopItemWidth();

        selectedMethod = OW::Config::ClampAimMethodIndex(selectedMethod);
        float& angularSpeedScale = selectedPreset
            ? selectedPreset->angularSpeedScale
            : OW::Config::aimMethodAngularSpeedScale[static_cast<size_t>(selectedMethod)];

        auto drawAngularSpeed = [&](const char* id) {
            SettingRow(T(UiText::AngularSpeed));
            PushControlWidth();
            UISlider(id, &angularSpeedScale, 0.0f, 200.0f, Number(0, " %"));
            ImGui::PopItemWidth();
        };

        switch (selectedMethod) {
        case 0:
            drawAngularSpeed("##methodLinearAngularSpeed");
            break;
        case 1:
            SettingRow(T(UiText::PGain));
            PushControlWidth();
            UISlider("##methodPidP", selectedPreset ? &selectedPreset->pidP : &OW::Config::View_aimPidP(), 0.0f, 2.0f, Number(2, ""));
            ImGui::PopItemWidth();

            SettingRow(T(UiText::IGain));
            PushControlWidth();
            UISlider("##methodPidI", selectedPreset ? &selectedPreset->pidI : &OW::Config::View_aimPidI(), 0.0f, 0.5f, Number(3, ""));
            ImGui::PopItemWidth();

            SettingRow(T(UiText::DGain));
            PushControlWidth();
            UISlider("##methodPidD", selectedPreset ? &selectedPreset->pidD : &OW::Config::View_aimPidD(), 0.0f, 1.0f, Number(2, ""));
            ImGui::PopItemWidth();

            SettingRow(T(UiText::MaxIntegral));
            PushControlWidth();
            UISlider("##methodPidMaxI", selectedPreset ? &selectedPreset->pidMaxIntegral : &OW::Config::View_aimPidMaxIntegral(), 1.0f, 50.0f, Number(1, ""));
            ImGui::PopItemWidth();

            SettingRow(T(UiText::Deadzone));
            PushControlWidth();
            UISlider("##methodPidDeadzone", selectedPreset ? &selectedPreset->pidDeadzone : &OW::Config::View_aimPidDeadzone(), 0.0f, 10.0f, Number(1, " deg"));
            ImGui::PopItemWidth();
            break;
        case 6:
            drawAngularSpeed("##methodHybridAngularSpeedScale");

            SettingRow(T(UiText::PGain));
            PushControlWidth();
            UISlider("##methodHybridP", selectedPreset ? &selectedPreset->pidP : &OW::Config::View_aimPidP(), 0.0f, 2.0f, Number(2, ""));
            ImGui::PopItemWidth();

            SettingRow(T(UiText::IGain));
            PushControlWidth();
            UISlider("##methodHybridI", selectedPreset ? &selectedPreset->pidI : &OW::Config::View_aimPidI(), 0.0f, 0.5f, Number(3, ""));
            ImGui::PopItemWidth();

            SettingRow(T(UiText::DGain));
            PushControlWidth();
            UISlider("##methodHybridD", selectedPreset ? &selectedPreset->pidD : &OW::Config::View_aimPidD(), 0.0f, 1.0f, Number(2, ""));
            ImGui::PopItemWidth();

            SettingRow("Deadzone");
            PushControlWidth();
            UISlider("##methodHybridDeadzone", selectedPreset ? &selectedPreset->hybridDeadzoneDeg : &OW::Config::aimHybridDeadzoneDeg, 0.0f, 2.0f, Number(2, " deg"));
            ImGui::PopItemWidth();

            SettingRow("Constant Feed");
            PushControlWidth();
            UISlider("##methodHybridConstant", selectedPreset ? &selectedPreset->hybridConstantSpeedDeg : &OW::Config::aimHybridConstantSpeedDeg, 0.0f, 720.0f, Number(0, " deg/s"));
            ImGui::PopItemWidth();

            SettingRow("Maximum Speed");
            PushControlWidth();
            UISlider("##methodHybridMax", selectedPreset ? &selectedPreset->hybridMaxSpeedDeg : &OW::Config::aimHybridMaxSpeedDeg, 1.0f, OW::Config::kAimConstantAngularSpeedMaxDeg, Number(0, " deg/s"));
            ImGui::PopItemWidth();

            SettingRow("Acceleration");
            PushControlWidth();
            UISlider("##methodHybridAccel", selectedPreset ? &selectedPreset->hybridAccelerationDeg : &OW::Config::aimHybridAccelerationDeg, 1.0f, 10000.0f, Number(0, " deg/s2"));
            ImGui::PopItemWidth();

            SettingRow("Braking");
            PushControlWidth();
            UISlider("##methodHybridDecel", selectedPreset ? &selectedPreset->hybridDecelerationDeg : &OW::Config::aimHybridDecelerationDeg, 1.0f, 10000.0f, Number(0, " deg/s2"));
            ImGui::PopItemWidth();

            SettingRow("Near Radius");
            PushControlWidth();
            UISlider("##methodHybridNear", selectedPreset ? &selectedPreset->hybridNearRadiusDeg : &OW::Config::aimHybridNearRadiusDeg, 0.05f, 15.0f, Number(1, " deg"));
            ImGui::PopItemWidth();

            SettingRow("Target Motion Feed");
            PushControlWidth();
            UISlider("##methodHybridMotion", selectedPreset ? &selectedPreset->hybridTargetMotionGain : &OW::Config::aimHybridTargetMotionGain, 0.0f, 2.0f, Number(2, "x"));
            ImGui::PopItemWidth();

            SettingRow("Sudden Motion Boost");
            PushControlWidth();
            UISlider("##methodHybridBoost", selectedPreset ? &selectedPreset->hybridSuddenMotionBoost : &OW::Config::aimHybridSuddenMotionBoost, 1.0f, 8.0f, Number(1, "x"));
            ImGui::PopItemWidth();
            break;
        case 2:
            SettingRow(T(UiText::ControlPoints));
            PushControlWidth();
            UISlider("##methodBezierControlPoints", selectedPreset ? &selectedPreset->bezierControlPoints : &OW::Config::View_aimBezierControlPoints(), 2.0f, 6.0f, Number(0, ""));
            ImGui::PopItemWidth();

            SettingRow(T(UiText::Curvature));
            PushControlWidth();
            UISlider("##methodBezierCurvature", selectedPreset ? &selectedPreset->bezierCurvature : &OW::Config::View_aimBezierCurvature(), 0.0f, 1.0f, Number(2, ""));
            ImGui::PopItemWidth();

            SettingRow(T(UiText::CurveSpeed));
            PushControlWidth();
            UISlider("##methodBezierSpeed", selectedPreset ? &selectedPreset->bezierSpeed : &OW::Config::View_aimBezierSpeed(), 1.0f, 200.0f, Number(1, ""));
            ImGui::PopItemWidth();
            break;
        case 3: {
            drawAngularSpeed("##methodPiecewiseAngularSpeed");

            SettingRow(T(UiText::NearDegrees));
            PushControlWidth();
            UISlider("##methodPiecewiseNearDegrees", selectedPreset ? &selectedPreset->piecewiseNearDegrees : &OW::Config::aimPiecewiseNearDegrees, 0.0f, 30.0f, Number(1, " deg"));
            ImGui::PopItemWidth();

            float& midDegrees = selectedPreset ? selectedPreset->piecewiseMidDegrees : OW::Config::aimPiecewiseMidDegrees;
            midDegrees = (std::max)(midDegrees, OW::Config::AimPiecewiseNearDegrees(selectedPreset));
            SettingRow(T(UiText::MidDegrees));
            PushControlWidth();
            UISlider("##methodPiecewiseMidDegrees", &midDegrees,
                     OW::Config::AimPiecewiseNearDegrees(selectedPreset), 45.0f, Number(1, " deg"));
            ImGui::PopItemWidth();

            float& farDegrees = selectedPreset ? selectedPreset->piecewiseFarDegrees : OW::Config::aimPiecewiseFarDegrees;
            farDegrees = (std::max)(farDegrees, OW::Config::AimPiecewiseMidDegrees(selectedPreset));
            SettingRow(T(UiText::FarDegrees));
            PushControlWidth();
            UISlider("##methodPiecewiseFarDegrees", &farDegrees,
                     OW::Config::AimPiecewiseMidDegrees(selectedPreset), 60.0f, Number(1, " deg"));
            ImGui::PopItemWidth();

            SettingRow(T(UiText::NearScale));
            PushControlWidth();
            UISlider("##methodPiecewiseNearScale", selectedPreset ? &selectedPreset->piecewiseNearScale : &OW::Config::aimPiecewiseNearScale, 0.0f, 1.0f, Number(2, ""));
            ImGui::PopItemWidth();

            SettingRow(T(UiText::MidScale));
            PushControlWidth();
            UISlider("##methodPiecewiseMidScale", selectedPreset ? &selectedPreset->piecewiseMidScale : &OW::Config::aimPiecewiseMidScale, 0.0f, 1.0f, Number(2, ""));
            ImGui::PopItemWidth();

            SettingRow(T(UiText::FarScale));
            PushControlWidth();
            UISlider("##methodPiecewiseFarScale", selectedPreset ? &selectedPreset->piecewiseFarScale : &OW::Config::aimPiecewiseFarScale, 0.0f, 1.0f, Number(2, ""));
            ImGui::PopItemWidth();
            break;
        }
        case 4:
            drawAngularSpeed("##methodAccelAngularSpeed");

            SettingRow(T(UiText::Acceleration));
            PushControlWidth();
            UISlider("##methodAccelAcceleration", selectedPreset ? &selectedPreset->accelLimitedAcceleration : &OW::Config::aimAccelLimitedAcceleration, 0.0f, 20.0f, Number(2, ""));
            ImGui::PopItemWidth();
            break;
        case 5:
            SettingRow(T(UiText::AngularSpeed));
            PushControlWidth();
            UISlider("##methodConstantAngularSpeed",
                     selectedPreset ? &selectedPreset->constantAngularSpeedDeg : &OW::Config::aimConstantAngularSpeedDeg,
                     0.0f, OW::Config::kAimConstantAngularSpeedMaxDeg, Number(0, " deg/s"));
            ImGui::PopItemWidth();
            break;
        case 7: {
            drawAngularSpeed("##methodShuwuAngularSpeed");
            koi::ShuwuConfig defaults{};
            if (!selectedPreset)
                SettingTooltip(L("Save a new method preset to edit Shuwu parameters."));
            ImGui::BeginDisabled(!selectedPreset);
            UI::AimPlanEditor::Shuwu(selectedPreset ? selectedPreset->shuwu : defaults);
            ImGui::EndDisabled();
            break;
        }
        case 8: {
            drawAngularSpeed("##methodResponseAngularSpeed");
            OW::AimResponseCurve::Points defaults;
            if(!selectedPreset) SettingTooltip(L("Save a new method preset to edit response curve parameters."));
            ImGui::BeginDisabled(!selectedPreset);
            UI::ResponseCurveEditor(selectedPreset?selectedPreset->responseCurve:defaults);
            ImGui::EndDisabled();break;
        }
        case 9:
            drawAngularSpeed("##methodKoiAngularSpeed");
            SettingTooltip(L("Follows the remaining aim error proportionally. Speed scale adjusts response."));
            break;
        default:
            break;
        }

        if (selectedPreset) {
            selectedPreset->method = selectedMethod;
            selectedPreset->name = NormalizeUiPresetName(methodPresetName, "Method Preset", -1);
        }

        SettingRow(OW::Config::uiLanguage == 1 ? "预设操作" : "Preset actions");
        if (UIActionButton(T(UiText::SaveNew), 112.0f)) {
            OW::Config::AimMethodPreset preset =
                selectedPreset ? *selectedPreset : CaptureMethodPresetFromCurrent(selectedMethod, methodPresetName);
            preset.id = NextAimMethodPresetId();
            preset.name = NormalizeUiPresetName(methodPresetName, "Method Preset", static_cast<int>(OW::Config::View_aimMethodPresets().size()));
            preset.method = selectedMethod;
            OW::Config::View_aimMethodPresets().push_back(preset);
            selectedMethodPresetId = preset.id;
            lastMethodPresetId = -2;
            selectedPreset = nullptr;
        }
        if (selectedPreset) {
            ImGui::SameLine(0.0f, 8.0f);
            if (UIActionButton(T(UiText::Delete), 72.0f)) {
                const int deletedId = selectedMethodPresetId;
                OW::Config::View_aimMethodPresets().erase(
                    std::remove_if(OW::Config::View_aimMethodPresets().begin(),
                                   OW::Config::View_aimMethodPresets().end(),
                                   [deletedId](const OW::Config::AimMethodPreset& preset) {
                                       return preset.id == deletedId;
                                   }),
                    OW::Config::View_aimMethodPresets().end());
                for (int& methodPresetId : OW::Config::View_aimBehaviorMethodPreset()) {
                    if (methodPresetId == deletedId)
                        methodPresetId = -1;
                }
                for (OW::Config::AimBehaviorPreset& behaviorPreset : OW::Config::View_aimBehaviorPresets()) {
                    if (behaviorPreset.methodPresetId == deletedId)
                        behaviorPreset.methodPresetId = -1;
                }
                selectedMethodPresetId = -1;
                lastMethodPresetId = -2;
            }
        }
    }
    CloseGroupBox();
}

void DrawMiscDynamicFovPage() {
    UIGroupBox("Dynamic FOV Presets");
    {
        static int selectedPresetId = -1;
        static bool initializedSelection = false;
        static int lastPresetId = -2;
        static char presetName[64] = "Dynamic FOV";
        static OW::Config::DynamicFovPreset draft{};
        static uint64_t lastProfileGeneration = 0;
        const auto generation = OW::Config::configLoadGeneration.load(std::memory_order_acquire);
        if (!initializedSelection || generation != lastProfileGeneration) {
            if (!OW::Config::FindDynamicFovPreset(selectedPresetId)) {
                const auto& presets = OW::Config::Read_dynamicFovPresets();
                selectedPresetId = presets.empty() ? -1 : presets.front().id;
            }
            lastPresetId = -2;
            lastProfileGeneration = generation;
            initializedSelection = true;
        }

        const OW::Config::DynamicFovPreset* selectedPreset =
            OW::Config::FindDynamicFovPreset(selectedPresetId);
        if (lastPresetId != selectedPresetId) {
            if (selectedPreset) {
                draft = *selectedPreset;
                CopyPresetNameToBuffer(selectedPreset->name, presetName);
            } else {
                draft = OW::Config::DynamicFovPreset{};
                CopyPresetNameToBuffer("Dynamic FOV", presetName);
            }
            lastPresetId = selectedPresetId;
        }

        SettingRow("Preset");
        PushControlWidth();
        if (UISelectDynamicFovPreset("##miscDynamicFovPreset", &selectedPresetId, true, "New preset")) {
            selectedPreset = OW::Config::FindDynamicFovPreset(selectedPresetId);
            if (selectedPreset) {
                draft = *selectedPreset;
                CopyPresetNameToBuffer(selectedPreset->name, presetName);
            } else {
                draft = OW::Config::DynamicFovPreset{};
                CopyPresetNameToBuffer("Dynamic FOV", presetName);
            }
            lastPresetId = selectedPresetId;
        }
        ImGui::PopItemWidth();

        selectedPreset = OW::Config::FindDynamicFovPreset(selectedPresetId);
        OW::Config::DynamicFovPreset& editPreset = draft;

        SettingRow("Preset Name");
        PushControlWidth();
        ImGui::InputText("##miscDynamicFovName", presetName, IM_ARRAYSIZE(presetName));
        ImGui::PopItemWidth();

        SettingRow(OW::Config::uiLanguage == 1 ? "覆盖宽度（米）" : "Coverage width (m)");
        PushControlWidth();
        UISlider("##worldDiameterM", &editPreset.worldDiameterM, 0.0f, 50.0f, Number(2, " m"));
        ImGui::SetItemTooltip("%s", OW::Config::uiLanguage == 1 ? "0：编辑曲线节点；大于 0：按距离保持固定的覆盖宽度。" : "0 edits curve points; a positive value keeps this world-space width at every distance.");
        ImGui::PopItemWidth();
        SettingRow("Smooth Curve");
        UICheckbox("##miscDynamicFovSmooth", &editPreset.smooth);

        UI::DynamicFovEditor(editPreset);

        editPreset = OW::Config::ValidateDynamicFovPresetValue(editPreset);

        const float preview5 = OW::Config::EvaluateDynamicFovPreset(editPreset, 5.0f, OW::Config::kDefaultFovDeg);
        const float preview10 = OW::Config::EvaluateDynamicFovPreset(editPreset, 10.0f, OW::Config::kDefaultFovDeg);
        const float preview20 = OW::Config::EvaluateDynamicFovPreset(editPreset, 20.0f, OW::Config::kDefaultFovDeg);
        const float preview30 = OW::Config::EvaluateDynamicFovPreset(editPreset, 30.0f, OW::Config::kDefaultFovDeg);
        char preview[128] = {};
        std::snprintf(preview,
                      sizeof(preview),
                      "5m %.0f deg   10m %.0f deg   20m %.0f deg   30m %.0f deg",
                      preview5,
                      preview10,
                      preview20,
                      preview30);
        SettingRow(OW::Config::uiLanguage == 1 ? "距离采样" : "Sampled FOV");
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(0.78f, 0.84f, 0.92f, 1.0f), "%s", preview);

        SettingRow(OW::Config::uiLanguage == 1 ? "预设操作" : "Preset actions");
        if (selectedPreset && UIActionButton(OW::Config::uiLanguage == 1 ? "更新预设" : "Update Preset", 112.0f)) {
            editPreset.name = NormalizeUiPresetName(presetName, "Dynamic FOV", -1);
            editPreset.id = selectedPresetId;
            if (auto* destination = OW::Config::FindMutableDynamicFovPreset(selectedPresetId))
                *destination = OW::Config::ValidateDynamicFovPresetValue(editPreset);
        }
        if (selectedPreset) ImGui::SameLine(0.0f, 8.0f);
        if (UIActionButton(T(UiText::SaveNew), 112.0f)) {
            OW::Config::DynamicFovPreset preset = editPreset;
            preset.id = NextDynamicFovPresetId();
            preset.name = NormalizeUiPresetName(
                presetName,
                "Dynamic FOV",
                static_cast<int>(OW::Config::View_dynamicFovPresets().size()));
            preset = OW::Config::ValidateDynamicFovPresetValue(preset);
            OW::Config::View_dynamicFovPresets().push_back(preset);
            selectedPresetId = preset.id;
            lastPresetId = -2;
            selectedPreset = nullptr;
        }

        if (selectedPreset) {
            ImGui::SameLine(0.0f, 8.0f);
            if (UIActionButton(T(UiText::Delete), 72.0f)) {
                const int deletedId = selectedPresetId;
                OW::Config::View_dynamicFovPresets().erase(
                    std::remove_if(OW::Config::View_dynamicFovPresets().begin(),
                                   OW::Config::View_dynamicFovPresets().end(),
                                   [deletedId](const OW::Config::DynamicFovPreset& preset) {
                                       return preset.id == deletedId;
                                   }),
                    OW::Config::View_dynamicFovPresets().end());
                if (OW::Config::View_aimbotDynamicFovPresetId() == deletedId) {
                    OW::Config::View_aimbotFovMode() = OW::Config::kFovModeFixed;
                    OW::Config::View_aimbotDynamicFovPresetId() = -1;
                }
                for (auto& heroSlots : OW::Config::View_heroAimPresets()) {
                    for (OW::Config::HeroSlotPreset& slot : heroSlots.second) {
                        if (slot.preset.dynamicFovPresetId == deletedId) {
                            slot.preset.fovMode = OW::Config::kFovModeFixed;
                            slot.preset.dynamicFovPresetId = -1;
                        }
                    }
                }
                selectedPresetId = -1;
                lastPresetId = -2;
            }
        }
    }
    CloseGroupBox();
}

void DrawMiscScreenPage() {
    auto display=V2::HeroSettings::Snapshot()->display;
    bool displayChanged=false;
    UIGroupBox(OW::Config::uiLanguage==1?"ESP / HUD 字体":"ESP / HUD fonts");
    auto fontInput=[&](const char* label,std::string& path) {
        char text[1024]{};std::snprintf(text,sizeof(text),"%s",path.c_str());
        SettingRow(label);PushControlWidth();
        if(ImGui::InputText("##fontPath",text,sizeof(text),ImGuiInputTextFlags_EnterReturnsTrue)){path=text;displayChanged=true;}
        ImGui::PopItemWidth();
    };
    ImGui::PushID("latin");fontInput(OW::Config::uiLanguage==1?"西文字体":"Font",display.font);ImGui::PopID();
    ImGui::PushID("chinese");fontInput(OW::Config::uiLanguage==1?"中文回退字体":"Chinese fallback",display.chineseFont);ImGui::PopID();
    SettingRow(OW::Config::uiLanguage==1?"默认字体":"Default fonts");
    if(ImGui::Button(OW::Config::uiLanguage==1?"恢复默认字体":"Restore default fonts", ImVec2(0, ControlHeight()))) {
        display.font="C:/Windows/Fonts/consola.ttf";display.chineseFont="C:/Windows/Fonts/msyh.ttc";displayChanged=true;
    }
    ImGui::SetItemTooltip("%s",OW::Config::uiLanguage==1?"输入字体文件完整路径，按 Enter 应用；不影响菜单字体":"Enter a font file path and press Enter; menu fonts are separate");
    for(const auto& path:{display.font,display.chineseFont})if(GetFileAttributesW(std::filesystem::u8path(path).c_str())==INVALID_FILE_ATTRIBUTES)
        ImGui::TextColored(ImVec4(1,.65f,.5f,1),"%s: %s",OW::Config::uiLanguage==1?"字体不可用，将回退":"Font unavailable; using fallback",path.c_str());
    if(!UI::OverlayFonts::error.empty())ImGui::TextWrapped("%s",UI::OverlayFonts::error.c_str());
    CloseGroupBox();
    UIGroupBox(OW::Config::uiLanguage==1?"主机状态暂停":"Host state pause");
    const auto host=V2::HostInteraction::published.load(std::memory_order_acquire);
    const bool fresh=V2::HostInteraction::Fresh(*host,OW::ProcessConnection::ConnectionEpoch(),GetTickCount());
    ImGui::BeginDisabled(!(fresh&&host->chatKnown)&&!display.pauseOnChat);
    SettingRow(OW::Config::uiLanguage==1?"聊天开启时暂停":"Pause while chatting");displayChanged|=UICheckbox("##chatPause",&display.pauseOnChat);
    if (!(fresh && host->chatKnown))
        SettingTooltip(OW::Config::uiLanguage == 1 ? "主机状态不可用" : "Host state unavailable");
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!(fresh&&host->focusKnown)&&!display.pauseOnFocusLoss);
    SettingRow(OW::Config::uiLanguage==1?"游戏失焦时暂停":"Pause when game loses focus");displayChanged|=UICheckbox("##focusPause",&display.pauseOnFocusLoss);
    if (!(fresh && host->focusKnown))
        SettingTooltip(OW::Config::uiLanguage == 1 ? "主机状态不可用" : "Host state unavailable");
    ImGui::EndDisabled();

    CloseGroupBox();
    if(displayChanged)V2::HeroSettings::SetDisplay(std::move(display));

    UIGroupBox(T(UiText::GroupTargetScreen));
    {
        const bool zh = OW::Config::uiLanguage == 1;
        DrawOverlayMonitorSelector("screen", zh, false);

        bool screenChanged = false;
        int localWidth = GetSystemMetrics(SM_CXSCREEN);
        int localHeight = GetSystemMetrics(SM_CYSCREEN);
        RECT canvasRect = {};
        if (HWND canvasWindow = g_Overlay.GetOverlayWindow();
            canvasWindow && GetWindowRect(canvasWindow, &canvasRect)) {
            const int canvasWidth = canvasRect.right - canvasRect.left;
            const int canvasHeight = canvasRect.bottom - canvasRect.top;
            if (canvasWidth > 0 && canvasHeight > 0) {
                localWidth = canvasWidth;
                localHeight = canvasHeight;
            }
        }
        int detectedWidth = OW::detectedScreenWidth;
        int detectedHeight = OW::detectedScreenHeight;

        SettingRow(T(UiText::LocalWidth));
        PushControlWidth();
        ImGui::InputInt("##localScreenWidth", &localWidth, 0, 0,
                        ImGuiInputTextFlags_ReadOnly);
        ImGui::PopItemWidth();

        SettingRow(T(UiText::LocalHeight));
        PushControlWidth();
        ImGui::InputInt("##localScreenHeight", &localHeight, 0, 0,
                        ImGuiInputTextFlags_ReadOnly);
        ImGui::PopItemWidth();

        const float hudAutoScale = OW::OverlayStatus::ResolutionScale(
            static_cast<float>(localWidth), static_cast<float>(localHeight));
        SettingRow(OW::Config::uiLanguage == 1 ? "HUD 基准缩放" : "HUD layout scale");
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%.2fx (%dx%d -> 1080p)", hudAutoScale, localWidth, localHeight);
        SettingTooltip(OW::Config::uiLanguage == 1
            ? "以 1920x1080 为 1.00x 基准，在 2K/4K 画布上自动保持一致的 HUD 与 ESP 排布比例。"
            : "Relative to the 1920x1080 (1.00x) baseline so 2K/4K canvases keep consistent HUD and ESP proportions.");

        SettingRow(T(UiText::DmaWidth));
        PushControlWidth();
        ImGui::InputInt("##detectedScreenWidth", &detectedWidth, 0, 0,
                        ImGuiInputTextFlags_ReadOnly);
        ImGui::PopItemWidth();

        SettingRow(T(UiText::DmaHeight));
        PushControlWidth();
        ImGui::InputInt("##detectedScreenHeight", &detectedHeight, 0, 0,
                        ImGuiInputTextFlags_ReadOnly);
        ImGui::PopItemWidth();

        SettingRow(T(UiText::FallbackWidth));
        PushControlWidth();
        screenChanged |= ImGui::InputInt("##manualScreenWidth", &OW::Config::manualScreenWidth, 0, 0);
        if (OW::Config::manualScreenWidth < 0)
            OW::Config::manualScreenWidth = 0;
        ImGui::PopItemWidth();

        SettingRow(T(UiText::FallbackHeight));
        PushControlWidth();
        screenChanged |= ImGui::InputInt("##manualScreenHeight", &OW::Config::manualScreenHeight, 0, 0);
        if (OW::Config::manualScreenHeight < 0)
            OW::Config::manualScreenHeight = 0;
        ImGui::PopItemWidth();

        if (screenChanged)
            OW::RefreshScreenSizeFromConfig();
    }
    CloseGroupBox();
}

void DrawMiscCapturePage() {
    UI::Vision::DrawPage();
}

void DrawHeroKeyPage() {
    using namespace V2::HeroSettings;
    const auto hero=CurrentHeroOption();
    const bool zh=OW::Config::uiLanguage==1;
    auto settings=Get(hero.heroId);
    bool changed=false;
    const bool hasHero = hero.heroId != 0;
    const auto drawHeroKeys = [&](Action first, Action end) {
        for (int i = static_cast<int>(first); i < static_cast<int>(end); ++i) {
            ImGui::PushID(i);
            SettingRow(kActionNames[i]);
            PushControlWidth();
            changed |= UIKeyBinding("##heroActionKey", &settings.keys[i],
                                    KeyBindingStorage::VirtualKey, false);
            if (hasHero)
                SettingTooltip(zh ? "鼠标侧键输出、键盘物理按住释放尚不支持；蓄力释放请用鼠标动作键。"
                                       : "Side-button output and physical keyboard release are unavailable; use mouse action keys for charged releases.");
            else
                SettingTooltip(zh ? "选择英雄以编辑按键" : "Select a hero to edit action keys");
            ImGui::PopItemWidth();
            ImGui::PopID();
        }
    };

    ImGui::BeginDisabled(!hasHero);
    UIGroupPair(zh ? "英雄游戏按键" : "Hero action keys", [&]() {
        drawHeroKeys(Action::Primary, Action::Jump);
    }, zh ? "移动与其他按键" : "Movement and other keys", [&]() {
        drawHeroKeys(Action::Jump, Action::Count);
        SettingRow(zh ? "默认设置" : "Default keys");
        const float avail = MaxFloat(80.0f, ImGui::GetContentRegionAvail().x - kControlRightPadding);
        if (ImGui::Button(zh ? "恢复当前英雄默认键" : "Reset this hero to default keys", ImVec2(avail, ControlHeight()))) {
            settings.keys = kDefaultKeys;
            changed = true;
            UIKeyBindingCancelCapture();
        }
    });
    ImGui::EndDisabled();
    if(changed) {
        std::lock_guard transition(OW::RuntimeOutputProducerTransitionMutex());
        const bool wasEnabled=OW::RuntimeOutputSessionEnabled();
        OW::SetRuntimeOutputSessionEnabled(false);
        OW::InvalidateRuntimeOutputContinuity();
        OW::CancelActiveSkill();
        OW::RuntimeOutputScheduler().CancelAllAndJoin();
        Set(hero.heroId,std::move(settings));
        OW::SetRuntimeOutputSessionEnabled(wasEnabled);
    }
    UIGroupPair(zh ? "全局快捷键" : "Global shortcuts", [&]() {
        SettingRow(T(UiText::ToggleKey));
        PushControlWidth();
        UIKeyBinding("##globalMenuKey", &OW::Config::MenuToggleKey, KeyBindingStorage::VirtualKey);
        ImGui::PopItemWidth();

        SettingRow(L("Cache refresh key"));
        PushControlWidth();
        UIKeyBinding("##globalRefreshKey", &OW::Config::CacheRefreshKey, KeyBindingStorage::VirtualKey);
        ImGui::PopItemWidth();
        if (OW::Config::CacheRefreshKey == OW::Config::MenuToggleKey)
            OW::Config::CacheRefreshKey = 0;

        SettingRow(zh ? "重连进程热键" : "Reconnect process key");
        PushControlWidth();
        UIKeyBinding("##globalReconnectKey", &OW::Config::ReconnectKey, KeyBindingStorage::VirtualKey);
        ImGui::PopItemWidth();
        if (OW::Config::ReconnectKey == OW::Config::MenuToggleKey ||
            (OW::Config::CacheRefreshKey != 0 && OW::Config::ReconnectKey == OW::Config::CacheRefreshKey))
            OW::Config::ReconnectKey = 0;
        SettingTooltip(zh ? "可选热键，按下后重新附加到游戏进程（0 为未绑定）。"
                          : "Optional hotkey to reattach to the game process (unbound by default).");
    });
}

namespace {

struct PredictionActionCard {
    const PredictionProfile* profile;
    const OW::WeaponSpec* weapon = nullptr;
    const OW::HeroSkillDefinition* skill = nullptr;
};

ID3D11ShaderResourceView* PredictionWeaponIcon(const HeroOption& hero, const OW::WeaponSpec& weapon) {
    auto* icons = Render::GetIconManager();
    if (!icons) return nullptr;

    std::string iconSlug;
    for (unsigned char ch : weapon.weaponName) {
        if (std::isalnum(ch)) {
            iconSlug += static_cast<char>(std::tolower(ch));
        } else if (ch != '\'' && !iconSlug.empty() && iconSlug.back() != '-') {
            iconSlug += '-';
        }
    }
    if (!iconSlug.empty() && iconSlug.back() == '-') iconSlug.pop_back();
    if (weapon.weaponId == "cassidy_ads_perk") iconSlug = "peacekeeper";
    const std::string heroSlug = OW::HeroDisplayNameToSlug(hero.label);
    const std::string key = heroSlug + "/" + iconSlug;
    if (auto* icon = icons->GetIcon(key)) return icon;
    icons->LoadAbilityIcons(heroSlug, {iconSlug});
    return icons->GetIcon(key);
}

std::vector<PredictionActionCard> PredictionActionCards(
    const HeroOption& hero, const std::vector<PredictionProfile>& profiles) {
    const auto findProfile = [&](std::string_view id) -> const PredictionProfile* {
        const auto found = std::lower_bound(profiles.begin(), profiles.end(), id,
            [](const PredictionProfile& profile, std::string_view id) { return profile.profileId < id; });
        return found != profiles.end() && found->profileId == id ? &*found : nullptr;
    };
    std::vector<PredictionActionCard> cards;
    for (auto weapon = OW::WeaponSpecsBegin(); weapon != OW::WeaponSpecsEnd(); ++weapon) {
        if (weapon->heroId != hero.heroId || weapon->weaponId.empty()) continue;
        if (const auto* profile = findProfile(weapon->weaponId)) cards.push_back({profile, weapon});
    }
    std::stable_sort(cards.begin(), cards.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.weapon->order < rhs.weapon->order;
    });
    const auto listed = [&](const PredictionProfile* profile) {
        return std::any_of(cards.begin(), cards.end(),
            [&](const auto& card) { return card.profile == profile; });
    };
    const auto skillStart = cards.size();
    for (const auto& skill : OW::AllHeroSkillDefinitions()) {
        if (skill.heroId != hero.heroId || !skill.skillId || !*skill.skillId) continue;
        if (const auto* profile = findProfile(std::string("skill:") + skill.skillId);
            profile && (!profile->heroId || profile->heroId == hero.heroId) && !listed(profile)) {
            cards.push_back({profile, nullptr, &skill});
        }
    }
    std::stable_sort(cards.begin() + skillStart, cards.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.skill->inputAction < rhs.skill->inputAction;
    });
    for (const auto& profile : profiles) {
        if (profile.heroId == hero.heroId && !listed(&profile)) cards.push_back({&profile});
    }
    return cards;
}

const char* PredictionActionTitle(const PredictionActionCard& card) {
    if (card.weapon) return L(card.weapon->weaponName.data());
    if (card.skill && card.skill->displayName) return L(card.skill->displayName);
    return card.profile->profileId.c_str();
}

} // namespace

void UI::DrawPredictionDataPage() {
    const bool zh = OW::Config::uiLanguage == OW::Config::kUiLanguageChineseSimplified;
    const auto& hero = DrawPredictionHeroPicker();
    float defaultRadius = OW::kDefaultInstantHitRadius;
    const auto profiles = OW::SnapshotPredictionProfiles(&defaultRadius);
    const auto cards = PredictionActionCards(hero, profiles);
    UIGroupBox(zh ? "预测数据" : "Prediction Data");
    SettingRow(zh ? "即时命中公共半径" : "Default instant-hit radius");
    PushControlWidth();
    if (UISlider("##instantHitDefaultRadius", &defaultRadius, 0.0f,
                 OW::kMaxPredictionProjectileRadius, Number(3, " m")))
        OW::SetInstantHitDefaultRadius(defaultRadius);
    ImGui::PopItemWidth();
    ImGui::Spacing();
    if (cards.empty()) {
        ImGui::TextDisabled("%s", zh ? "当前英雄还没有预测数据" : "No prediction data for this hero.");
        CloseGroupBox();
        return;
    }

    static std::string selectedProfileId;
    auto selected = std::find_if(cards.begin(), cards.end(),
        [](const auto& card) { return card.profile->profileId == selectedProfileId; });
    if (selected == cards.end()) {
        selected = cards.begin();
        selectedProfileId = selected->profile->profileId;
    }

    const float iconSide = ImGui::GetFontSize() * 2.0f;
    SettingRow(zh ? "武器与技能" : "Weapon / Skill");
    const float stripContentWidth = static_cast<float>(cards.size()) *
        (iconSide + 2.0f * ImGui::GetStyle().FramePadding.x + ImGui::GetStyle().ItemSpacing.x);
    const bool needsScrollbar = stripContentWidth > ImGui::GetContentRegionAvail().x;
    const float rowHeight = iconSide + 2.0f * ImGui::GetStyle().FramePadding.y +
        (needsScrollbar ? ImGui::GetStyle().ScrollbarSize + 6.0f : 2.0f);
    ImGui::PushID(static_cast<int>(&hero - kHeroOptions));
    if (ImGui::BeginChild("##predictionActions", ImVec2(0.0f, rowHeight), false,
                          ImGuiWindowFlags_HorizontalScrollbar)) {
        for (auto card = cards.begin(); card != cards.end(); ++card) {
            if (card != cards.begin()) ImGui::SameLine();
            ImGui::PushID(card->profile->profileId.c_str());
            const bool active = card == selected;
            if (active) ImGui::PushStyleColor(ImGuiCol_Button,
                ImGui::ColorConvertU32ToFloat4(kColAccentDark));
            const char* title = PredictionActionTitle(*card);
            auto* icon = card->weapon ? PredictionWeaponIcon(hero, *card->weapon)
                : card->skill ? HeroSkillIconForDefinition(*card->skill) : nullptr;
            const bool pressed = icon
                ? ImGui::ImageButton(title, reinterpret_cast<ImTextureID>(icon), ImVec2(iconSide, iconSide))
                : ImGui::Button(title, ImVec2(0.0f, iconSide + 2.0f * ImGui::GetStyle().FramePadding.y));
#ifdef IMGUI_ENABLE_TEST_ENGINE
            ImGuiContext& g = *ImGui::GetCurrentContext();
            IMGUI_TEST_ENGINE_ITEM_INFO(ImGui::GetItemID(), title, g.LastItemData.StatusFlags);
#endif
            if (active) ImGui::PopStyleColor();
            const bool cardBallistic = card->profile->projectile.enabledByDefault;
            ImGui::SetItemTooltip("%s  [%s]", title,
                cardBallistic ? (zh ? "弹道投射" : "Projectile") : (zh ? "即时命中" : "Instant hit"));
            if (pressed) {
                selected = card;
                selectedProfileId = card->profile->profileId;
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::PopID();

    PredictionProfile profile = *selected->profile;
    ImGui::PushID(profile.profileId.c_str());
    SettingRow(zh ? "当前动作" : "Active action");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(PredictionActionTitle(*selected));
    ImGui::SameLine(0, 8);
    ImGui::TextDisabled("· %s", profile.projectile.enabledByDefault
        ? (zh ? "弹道投射" : "Projectile")
        : (zh ? "即时命中" : "Instant hit"));
    ImGui::SameLine(0, 12);
    if (ImGui::SmallButton(zh ? "恢复默认" : "Reset")) {
        OW::ResetPredictionProfile(profile.profileId);
        ImGui::PopID();
        CloseGroupBox();
        return;
    }
    bool changed = false;

    SettingRow(zh ? "命中类型" : "Delivery type");
    const char* deliveryTypes[] = {
        zh ? "即时命中" : "Instant hit",
        zh ? "弹道投射" : "Projectile"
    };
    int deliveryIdx = profile.projectile.enabledByDefault ? 1 : 0;
    PushControlWidth();
    if (UISelect("##predictionDeliveryType", &deliveryIdx, deliveryTypes, IM_ARRAYSIZE(deliveryTypes), false)) {
        const bool nextBallistic = (deliveryIdx == 1);
        profile.projectile.enabledByDefault = nextBallistic;
        if (!nextBallistic) {
            profile.projectile.projectileSpeed = 0.0f;
            profile.projectile.gravity = false;
            profile.projectile.chargeMinSpeed = 0.0f;
            profile.projectile.chargeMaxSpeed = 0.0f;
            if (!profile.inheritInstantHitRadius.has_value())
                profile.inheritInstantHitRadius = true;
        } else {
            profile.inheritInstantHitRadius.reset();
            if (profile.projectile.projectileSpeed <= 0.0f) {
                if (selected->weapon && selected->weapon->projectile.projectileSpeed > 0.0f)
                    profile.projectile.projectileSpeed = selected->weapon->projectile.projectileSpeed;
                else
                    profile.projectile.projectileSpeed = 80.0f;
            }
        }
        changed = true;
    }
    ImGui::PopItemWidth();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", zh
            ? "维护该动作属于即时命中还是弹道投射。\n即时命中动作会在 Aim / Trigger 槽位自动隐藏弹道预判算法，仅保留命中半径与施法延迟。"
            : "Classifies this action as Instant hit or Projectile.\nInstant-hit actions hide ballistic prediction algorithm selectors in Aim & Trigger slots.");

    const bool isBallistic = profile.projectile.enabledByDefault;
    if (isBallistic) {
        SettingRow(zh ? "投射速度" : "Projectile speed");
        PushControlWidth();
        changed |= UISlider("##predictionSpeed", &profile.projectile.projectileSpeed, 0.0f, 500.0f, Number(2, " m/s"));
        ImGui::PopItemWidth();
    }
    if (!isBallistic && profile.inheritInstantHitRadius.has_value()) {
        SettingRow(zh ? "半径来源" : "Radius source");
        const char* radiusSources[] = { zh ? "继承公共半径" : "Inherit default", zh ? "动作单独覆盖" : "Override for this action" };
        int source = *profile.inheritInstantHitRadius ? 0 : 1;
        PushControlWidth();
        if (UISelect("##predictionRadiusSource", &source, radiusSources, IM_ARRAYSIZE(radiusSources))) {
            profile.inheritInstantHitRadius = source == 0;
            profile.projectile.projectileRadius = defaultRadius;
            changed = true;
        }
        ImGui::PopItemWidth();
    }
    SettingRow(isBallistic ? (zh ? "投射物半径" : "Projectile radius") : (zh ? "命中半径" : "Hit radius"));
    if (!isBallistic && profile.inheritInstantHitRadius.value_or(false)) {
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%.3f m", defaultRadius);
    } else {
        PushControlWidth();
        changed |= UISlider("##predictionRadius", &profile.projectile.projectileRadius, 0.0f,
                            OW::kMaxPredictionProjectileRadius, Number(3, " m"));
        ImGui::PopItemWidth();
    }
    if (isBallistic) {
        SettingRow(zh ? "重力" : "Gravity");
        changed |= UICheckbox("##predictionGravity", &profile.projectile.gravity);
        if (profile.projectile.gravity) {
            SettingRow(zh ? "重力加速度" : "Gravity acceleration");
            PushControlWidth();
            changed |= UISlider("##predictionGravityAcceleration", &profile.projectile.gravityAcceleration, 0.0f, 30.0f, Number(2, " m/s²"));
            ImGui::PopItemWidth();
        }
    }
    SettingRow(zh ? "施法延迟" : "Cast delay");
    PushControlWidth();
    changed |= UISlider("##predictionCastDelay", &profile.projectile.castDelayMs, 0.0f, 1000.0f, Number(0, " ms"));
    ImGui::PopItemWidth();
    if (isBallistic) {
        SettingRow(zh ? "发射方向修正" : "Launch direction bias");
        PushControlWidth();
        changed |= UISlider("##predictionUpBias", &profile.projectile.launchDirectionUpBias, -1.0f, 1.0f, Number(3));
        ImGui::PopItemWidth();
        const bool hasChargeSpeed = profile.projectile.chargeMinSpeed > 0.0f || profile.projectile.chargeMaxSpeed > 0.0f ||
            (selected->weapon && selected->weapon->projectile.chargeMaxSpeed > 0.0f);
        if (hasChargeSpeed) {
            SettingRow(zh ? "最低蓄力速度" : "Minimum charge speed");
            PushControlWidth();
            changed |= UISlider("##predictionChargeMin", &profile.projectile.chargeMinSpeed, 0.0f, 500.0f, Number(2, " m/s"));
            ImGui::PopItemWidth();
            SettingRow(zh ? "最高蓄力速度" : "Maximum charge speed");
            PushControlWidth();
            changed |= UISlider("##predictionChargeMax", &profile.projectile.chargeMaxSpeed, 0.0f, 500.0f, Number(2, " m/s"));
            ImGui::PopItemWidth();
            if (profile.projectile.chargeMaxSpeed < profile.projectile.chargeMinSpeed)
                profile.projectile.chargeMaxSpeed = profile.projectile.chargeMinSpeed;
        }
    }
    if (changed)
        OW::UpdatePredictionProfile(profile);
    ImGui::PopID();
    CloseGroupBox();
}
