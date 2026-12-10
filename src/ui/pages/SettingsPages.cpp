#include "ui/FontFile.hpp"
#include <Windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include "features/visuals/RayScene.hpp"

#include "Features/UI.hpp"
#include "ui/AppleMotion.hpp"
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
#include "ui/Search.hpp"
using namespace UI::Theme;

void DrawMiscGeneralPage();
void DrawMiscDiagnosticsPage();
void DrawMiscDynamicFovPage();
void DrawMiscOutputPage();
void DrawMiscScreenPage();
void DrawMiscCapturePage();

namespace {

void DrawQuietStatusText(const char* text,
                         ImU32 fgCol,
                         bool mono = false,
                         bool showDot = false,
                         ImU32 dotCol = 0) {
    if (!text || !*text) return;
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    ImFont* font = ResolveFont(mono ? gFontMono : gFontBody);
    const float fs = mono ? (13.0f * scale) : ImGui::GetFontSize();
    const ImVec2 txtSz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text);
    const float dotR = 2.6f * scale;
    const float dotSpan = showDot ? (dotR * 2.0f + 6.0f * scale) : 0.0f;
    const float rowH = ControlHeight();
    const float maxRowW = (std::max)(dotSpan + 16.0f * scale, ImGui::GetContentRegionAvail().x - kControlRightPadding);
    const float maxTextW = (std::max)(1.0f, maxRowW - dotSpan);
    const ImVec2 cur = ImGui::GetCursorScreenPos();
    auto* dl = ImGui::GetWindowDrawList();

    float tx = cur.x;
    if (showDot) {
        const ImU32 dc = (dotCol != 0) ? dotCol : fgCol;
        dl->AddCircleFilled(ImVec2(tx + dotR, cur.y + rowH * 0.5f), dotR, dc, 14);
        tx += dotSpan;
    }
    const bool truncated = txtSz.x > maxTextW;
    if (truncated)
        dl->PushClipRect(ImVec2(tx, cur.y), ImVec2(tx + maxTextW, cur.y + rowH), true);
    dl->AddText(font, fs, ImVec2(tx, cur.y + (rowH - txtSz.y) * 0.5f), fgCol, text);
    if (truncated)
        dl->PopClipRect();
    ImGui::Dummy(ImVec2((std::min)(maxRowW, dotSpan + txtSz.x), rowH));
    if (truncated && ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", text);
}

void DrawSubtleDivider() {
    const float scale = (std::max)(0.85f, ImGui::GetFontSize() / 14.5f);
    ImGui::Dummy(ImVec2(0.0f, 3.0f * scale));
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float availW = (std::max)(40.0f, ImGui::GetContentRegionAvail().x - kControlRightPadding);
    ImGui::GetWindowDrawList()->AddLine(p, ImVec2(p.x + availW, p.y), kColRowDivider, 1.0f);
    ImGui::Dummy(ImVec2(0.0f, 3.0f * scale));
}

} // namespace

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
            DrawMiscDynamicFovPage();
            break;
        case 3:
            DrawMiscOutputPage();
            break;
        case 4:
            DrawMiscScreenPage();
            break;
        case 5:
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

    // Concise quiet status readout for render backend detection.
    const char* statusText = V2::Profiles::RenderBackendStatusText(backendState.status, zh);
    ImU32 statusFg = kColTextDim;
    ImU32 dotCol = 0;
    bool showDot = false;
    if (backendState.status == V2::Profiles::RenderBackendProbeStatus::Detected) {
        statusFg = kColTextMuted;
        dotCol = kColSuccess;
        showDot = true;
    } else if (backendState.status == V2::Profiles::RenderBackendProbeStatus::ManualApplied ||
               backendState.status == V2::Profiles::RenderBackendProbeStatus::Reading ||
               backendState.status == V2::Profiles::RenderBackendProbeStatus::DeviceNotReady) {
        statusFg = kColWarning;
        dotCol = kColWarning;
        showDot = true;
    } else if (backendState.status == V2::Profiles::RenderBackendProbeStatus::ReadFailed ||
               backendState.status == V2::Profiles::RenderBackendProbeStatus::UnknownValue ||
               backendState.status == V2::Profiles::RenderBackendProbeStatus::MatrixMismatch ||
               backendState.status == V2::Profiles::RenderBackendProbeStatus::IdentityChanged) {
        statusFg = kColDanger;
        dotCol = kColDanger;
        showDot = true;
    }

    SettingRow(zh ? "探测状态" : "Backend status");
    char backendBuf[160]{};
    if (backendState.rawValueValid) {
        std::snprintf(backendBuf, sizeof(backendBuf), "%s (0x2C=%u)", statusText, backendState.rawValue);
    } else {
        std::snprintf(backendBuf, sizeof(backendBuf), "%s", statusText);
    }
    DrawQuietStatusText(backendBuf, statusFg, backendState.rawValueValid, showDot, dotCol);
    ImGui::PopID();
}

void DrawMiscGeneralPage() {
    const bool zh = OW::Config::uiLanguage == 1;

    // Pair 1: Config Profile + Menu Appearance
    UIGroupPair(T(UiText::GroupConfigProfile), [&]() {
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
            76.0f,
            (std::max)(ImGui::CalcTextSize(T(UiText::Open)).x, ImGui::CalcTextSize(T(UiText::Create)).x) + 26.0f);
        const float btnGap = ImGui::GetStyle().ItemSpacing.x;

        SettingRow(T(UiText::Folder));
        {
            char folderBuffer[MAX_PATH] = {};
            const std::string configDirectory = OW::Config::ConfigDirectoryPath();
            std::snprintf(folderBuffer, sizeof(folderBuffer), "%s", configDirectory.c_str());
            const float folderWidth = MaxFloat(
                90.0f,
                ImGui::GetContentRegionAvail().x - profileActionButtonWidth - btnGap - kControlRightPadding);
            ImGui::PushFont(ResolveFont(gFontMono));
            ImGui::PushItemWidth(folderWidth);
            ImGui::InputText("##configFolder", folderBuffer, IM_ARRAYSIZE(folderBuffer),
                             ImGuiInputTextFlags_ReadOnly);
            ImGui::PopItemWidth();
            ImGui::PopFont();
            ImGui::SameLine(0.0f, btnGap);
            if (ImGui::Button(T(UiText::Open), ImVec2(profileActionButtonWidth, ControlHeight())))
                ShellExecuteA(nullptr, "open", configDirectory.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }

        SettingRow(T(UiText::NewProfile));
        {
            const float inputWidth = MaxFloat(
                90.0f,
                ImGui::GetContentRegionAvail().x - profileActionButtonWidth - btnGap - kControlRightPadding);
            ImGui::PushItemWidth(inputWidth);
            ImGui::InputTextWithHint("##newConfigProfile",
                                     zh ? "输入新配置名称..." : "New profile name...",
                                     newProfileName, IM_ARRAYSIZE(newProfileName));
            ImGui::PopItemWidth();
            ImGui::SameLine(0.0f, btnGap);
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
            SettingTooltip(zh
                ? "基于当前配置创建新档案并自动切换保存；随时可通过右上角「保存全部改动」手动落盘。"
                : "Creates a new profile from active settings and switches immediately; use top-right Save All anytime.");
        }
    }, T(UiText::GroupMenu), [&]() {
        SettingRow(T(UiText::Language));
        PushControlWidth();
        int uiLanguage = OW::Config::ClampUiLanguage(OW::Config::uiLanguage);
        if (UISelect("##uiLanguage", &uiLanguage, kUiLanguageOptions, IM_ARRAYSIZE(kUiLanguageOptions))) {
            OW::Config::uiLanguage = OW::Config::ClampUiLanguage(uiLanguage);
            UI::Preferences::values.language = OW::Config::uiLanguage;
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
        SettingTooltip(zh
            ? "支持深色（UN Crimson / Graphite / ED Violet / Apple Obsidian）与浅色（Apple Frost）预设，切换时平滑过渡。"
            : "Includes Dark (UN Crimson, Graphite, ED Violet, Apple Obsidian) and Light (Apple Frost) presets with smooth transitions.");

        const bool isLight = UI::Preferences::IsActiveThemeLight();
        if (UIColorEdit(isLight ? (zh ? "菜单浅底色" : "Base light color")
                                : (zh ? "菜单暗底色" : "Base dark color"),
                        &preferences.baseDark)) {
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
            const float btnGap = ImGui::GetStyle().ItemSpacing.x;
            const float btnW = (std::max)(84.0f, ImGui::CalcTextSize(saveBtnText).x + 22.0f);
            SettingRow(zh ? "新建外观预设" : "New theme preset");
            ImGui::BeginDisabled(full);
            const float inputW = MaxFloat(80.0f, ImGui::GetContentRegionAvail().x - btnW - btnGap - kControlRightPadding);
            ImGui::PushItemWidth(inputW);
            const bool enterSave = ImGui::InputTextWithHint(
                "##newThemePresetName",
                zh ? "预设名称..." : "Preset name...",
                newThemeBuf, sizeof(newThemeBuf), ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::PopItemWidth();
            ImGui::SameLine(0.0f, btnGap);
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

        // ---- Apple Accessibility Signals (§14) & Live Dynamic Scale (§15) ----
        DrawSubtleDivider();

        SettingRow(zh ? "减少动画" : "Reduce motion");
        preferenceChanged |= UICheckbox("##reduceMotion", &preferences.reducedMotion);
        SettingTooltip(zh
            ? "以柔和的透明度淡入淡出替代弹簧位移与缩放动画，减少视觉动效刺激。"
            : "Replaces spatial springs and scaling with gentle opacity cross-fades.");

        SettingRow(zh ? "降低透明度" : "Reduced transparency");
        preferenceChanged |= UICheckbox("##reduceTransparency", &preferences.reducedTransparency);
        SettingTooltip(zh
            ? "提高面板与浮层背景不透明度，使半透明玻璃材质转为稳重磨砂实底，增强文字辨识度。"
            : "Raises surface opacity to turn translucent layers into solid frosted backdrops for clarity.");

        SettingRow(zh ? "增强对比度" : "High contrast");
        preferenceChanged |= UICheckbox("##highContrast", &preferences.highContrast);
        SettingTooltip(zh
            ? "采用高对比度实色底板、纯色文字及 1.5px 清晰描边，显著提升界面边界可读性。"
            : "Uses solid high-contrast surfaces, crisp text contrast, and 1.5px defined borders.");

        {
            const char* resetLabel = zh ? "重置" : "Reset";
            const float resetW = (std::max)(58.0f, ImGui::CalcTextSize(resetLabel).x + 20.0f);
            const float gap = ImGui::GetStyle().ItemSpacing.x;
            const bool isDefaultScale = std::fabs(preferences.uiScale - 1.0f) < 0.005f;
            SettingRow(zh ? "界面缩放" : "UI scale");
            const float sliderW = MaxFloat(88.0f, ImGui::GetContentRegionAvail().x - resetW - gap - kControlRightPadding);
            ImGui::PushItemWidth(sliderW);
            float scaleDraft = std::clamp(preferences.uiScale, UI::Preferences::kMinUiScale, UI::Preferences::kMaxUiScale);
            if (UISlider("##uiScale", &scaleDraft, UI::Preferences::kMinUiScale, UI::Preferences::kMaxUiScale, Number(2, "x"))) {
                // Quantize gently to 0.05x steps for crisp optical font metrics while dragging smoothly
                preferences.uiScale = std::clamp(std::round(scaleDraft * 20.0f) / 20.0f,
                                                 UI::Preferences::kMinUiScale,
                                                 UI::Preferences::kMaxUiScale);
                preferenceChanged = true;
            }
            ImGui::PopItemWidth();
            SettingTooltip(zh
                ? "实时调整全局字体、控件与间距缩放比例（0.85x – 1.35x），适配不同分辨率与观看距离。"
                : "Live global typography and layout scale (0.85x - 1.35x) for comfortable viewing.");
            ImGui::SameLine(0.0f, gap);
            ImGui::BeginDisabled(isDefaultScale);
            if (ImGui::Button(resetLabel, ImVec2(resetW, ControlHeight()))) {
                preferences.uiScale = 1.0f;
                preferenceChanged = true;
            }
            ImGui::EndDisabled();
        }

        DrawSubtleDivider();

        SettingRow(zh ? "登录毛玻璃" : "Login glass");
        preferenceChanged |= UICheckbox("##loginGlass", &preferences.loginGlass);
        SettingRow(zh ? "控制台分层" : "Console layers");
        preferenceChanged |= UICheckbox("##consoleLayers", &preferences.consoleLayers);
        if (preferenceChanged) {
            UI::Theme::Apply();
            UI::Preferences::Save();
        }
        if (!UI::Preferences::Error().empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, kColDanger);
            ImGui::TextWrapped("%s", UI::Preferences::Error().c_str());
            ImGui::PopStyleColor();
        }
    });

    // Pair 2: Overlay & Runtime + Host Mouse Menu Control
    UIGroupPair(zh ? "覆盖层与运行" : "Overlay & runtime", [&]() {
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
        {
            const double fps = Diagnostics::RenderFps();
            char fpsBuf[32]{};
            std::snprintf(fpsBuf, sizeof(fpsBuf), "%.0f FPS", fps);
            DrawQuietStatusText(fpsBuf, fps >= 58.0 ? kColText : kColWarning, true, false);
        }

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

        SettingRow(T(UiText::RuntimeVersion));
        {
            const auto layout = V2::Profiles::Snapshot();
            const auto* matched = V2::Profiles::MatchedProfile(layout.detection);
            if (connected && matched) {
                char verBuf[96]{};
                std::snprintf(verBuf, sizeof(verBuf), "%s %s", matched->region, matched->build);
                DrawQuietStatusText(verBuf, kColTextMuted, true, true, kColSuccess);
            } else {
                DrawQuietStatusText(zh ? "未识别" : "Unrecognized", kColTextDim, false, false);
            }
        }

        SettingRow(T(UiText::Process));
        if (connected) {
            char pidBuf[48]{};
            std::snprintf(pidBuf, sizeof(pidBuf), "PID %d", OW::ProcessConnection::ConnectedPid());
            DrawQuietStatusText(pidBuf, kColTextMuted, true, true, kColSuccess);
        } else if (connecting) {
            DrawQuietStatusText(zh ? "连接中..." : "Connecting...", kColWarning, false, true, kColWarning);
        } else {
            DrawQuietStatusText(zh ? "未连接" : "Disconnected", kColTextDim, false, true, kColDanger);
        }

        DrawRenderBackendSelector("general", zh);
    }, zh ? "主机鼠标控菜单" : "Host mouse menu control", [&]() {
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
    });

    // Pair 3: Visibility & Rays + Session Telemetry Guard
    UIGroupPair(zh ? "可见性与射线" : "Visibility and rays", [&]() {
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
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(ImVec4(0.45f, 0.92f, 0.60f, 1.0f),
                        zh ? "Embree 静态地图已加载：0x%04X (%s · %u 三角) | 动态碰撞体：%s"
                           : "Embree map loaded: 0x%04X (%s · %u tris) | Dynamic: %s",
                        meta.mapIndex, meta.mapName.c_str(), meta.triangleCount,
                        (serviceBound && sceneEpoch != 0)
                            ? (zh ? "UniCore 就绪" : "UniCore active")
                            : (zh ? "仅静态+护盾几何" : "Static + Barrier only"));
                    ImGui::PopTextWrapPos();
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
    }, zh ? "全局遥测守护" : "Session Telemetry Guard", [&]() {
        bool tacticalChanged = false;
        SettingRow(zh ? "启用 L2 战术管线" : "Enable Tactical Pipeline");
        tacticalChanged |= UICheckbox("##globalTacticalEnabled", &OW::Config::tacticalEnabled);
        SettingTooltip(zh
            ? "L2 战术策略总开关；探头抑制、滞空策略、随机反应门与微偏移参数已在各行为预设工作台中按预设独立配置。"
            : "Master switch for L2 tactical policies. Per-preset peek/airborne/reaction/micro-offset parameters live in the Behavior Preset Workbench.");

        SettingRow(zh ? "会话遥测基线守护" : "Session Telemetry Guard");
        tacticalChanged |= UICheckbox("##globalTelemetryGuard", &OW::Config::tacticalTelemetryGuard);
        SettingTooltip(zh
            ? "持续监控滚动反应时长、锁头耗时与爆头率，若参数突变导致指标偏移 >5% 即标红提示。"
            : "Monitors rolling reaction time, lock-to-head latency, and headshot ratio; flags >5% abrupt baseline drift.");

        const OW::Config::TacticalTelemetryReadout tele = OW::Config::ReadTacticalTelemetryReadout();
        SettingRow(zh ? "基线状态" : "Baseline Status");
        if (tele.sampleCount == 0u) {
            DrawQuietStatusText(zh ? "等待实时采样..." : "Waiting for samples...", kColTextDim, false, false);
        } else if (tele.abruptJumpFlagged) {
            char driftBuf[96]{};
            std::snprintf(driftBuf, sizeof(driftBuf),
                zh ? ">5%% 突变 (偏差 %.1f%% · N=%u)" : "Drift >5%% (%.1f%% · N=%u)",
                tele.maxBaselineDriftPercent, tele.sampleCount);
            DrawQuietStatusText(driftBuf, kColDanger, true, true, kColDanger);
        } else {
            char stableBuf[96]{};
            std::snprintf(stableBuf, sizeof(stableBuf),
                zh ? "基线正常 (偏差 %.1f%% · N=%u)" : "Stable (%.1f%% · N=%u)",
                tele.maxBaselineDriftPercent, tele.sampleCount);
            DrawQuietStatusText(stableBuf, kColTextMuted, true, true, kColSuccess);
        }
        if (tele.sampleCount > 0u) {
            ImGui::PushFont(ResolveFont(gFontMono));
            ImGui::PushStyleColor(ImGuiCol_Text, kColTextDim);
            ImGui::TextWrapped(
                "RT %.0f ms | Lock->Head %.0f ms | HS %.1f%% | Peek %u | Air %u/%u",
                tele.rollingReactionMeanMs,
                tele.rollingLockToHeadMs,
                tele.rollingHeadshotRatio * 100.0f,
                tele.shoulderPeekSuppressedCount,
                tele.airborneHoldCount,
                tele.airborneApexFlickCount);
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
        if (tacticalChanged)
            OW::Config::ApplyTacticalPolicyConfig(OW::Config::ReadTacticalPolicyConfig());
    });

    // Pair 4: Read-Only Kinematic Extrapolation + Live Extrapolation Telemetry
    {
        const bool embreeActive = UI::Preferences::ActiveUsesEmbree();
        OW::Config::ExtrapolationSettings ext = OW::Config::ReadExtrapolationSettings();
        bool extChanged = false;

        UIGroupPair(zh ? "只读运动外推 (Extrapolation)" : "Kinematic Extrapolation (Read-Only)", [&]() {
            UI::Search::Anchor("Kinematic Extrapolation");
            SettingRow(zh ? "启用运动外推" : "Enable Extrapolation");
            extChanged |= UICheckbox("##extrapEnabled", &ext.enabled);
            ImGui::SameLine();
            if (UIActionButton(zh ? "恢复默认" : "Reset defaults", 104.0f)) {
                ext = OW::Config::ExtrapolationSettings{};
                extChanged = true;
            }
            SettingTooltip(zh
                ? "纯只读运动学外推，仅补偿本地 DMA/处理/输出管线延迟（绝不补偿网络 RTT/IND）。开启时自动替代旧版 SampleAge 偏移并协调衰减 HitboxMotionAssist。"
                : "Strictly read-only kinematic extrapolation compensating local DMA/processing/output latency (never network RTT/IND). Automatically deconflicts HitboxMotionAssist.");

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
                    ? (zh ? "(Mode 3 就绪)" : "(Mode 3 Ready)")
                    : (zh ? "(需 Mode 3)" : "(Requires Mode 3)"));
                ImGui::EndDisabled();

                SettingRow(zh ? "游戏时钟同步 (只读)" : "Game SimClock Sync (Read-Only)");
                extChanged |= UICheckbox("##extrapSimClock", &ext.simClockSync);

                SettingRow(zh ? "统一接入扳机 (Triggerbot)" : "Apply to Triggerbot");
                extChanged |= UICheckbox("##extrapTriggerbot", &ext.applyToTriggerbot);

                SettingRow(zh ? "覆盖层外推矢量调试" : "Visual Lead Vector Overlay");
                extChanged |= UICheckbox("##extrapVisualDebug", &ext.visualDebugOverlay);
                ImGui::TreePop();
            }

            ImGui::EndDisabled();
            ImGui::EndDisabled();
        }, zh ? "外推时钟与误差遥测" : "Extrapolation Telemetry", [&]() {
            const auto simSnap = OW::SimulationClock::Global().Read();
            SettingRow(zh ? "游戏仿真时钟" : "Simulation Clock");
            ImGui::AlignTextToFramePadding();
            ImGui::PushTextWrapPos(0.0f);
            if (simSnap.valid) {
                ImGui::TextColored(ImVec4(0.30f, 0.90f, 0.48f, 1.0f),
                    "tick=%u (%.1f Hz | subtick=%u us | delay=%.1f ms | IND=%.1f ms)",
                    simSnap.currentTick,
                    simSnap.measuredTickHz,
                    simSnap.subtickUs,
                    simSnap.baseDelayMs,
                    simSnap.cachedIndMs);
            } else {
                ImGui::TextDisabled(zh ? "QPC 单调时钟回落 (%s)" : "QPC Monotonic Fallback (%s)",
                    OW::SimulationClock::StatusName(simSnap.status));
            }
            ImGui::PopTextWrapPos();

            const auto extTele = OW::ExtrapolationRuntime::Global().ReadTelemetry();
            SettingRow(zh ? "实时外推状态" : "Live Extrapolation");
            ImGui::AlignTextToFramePadding();
            if (extTele.evalCount == 0u) {
                ImGui::TextDisabled("%s", zh ? "等待目标评估..." : "Waiting for target evaluation...");
            } else {
                ImGui::TextWrapped("%s | %.1f ms (age %.1f + pipe %.1f) | %.1f cm | conf %.0f%%",
                    OW::Extrapolation::RegimeName(extTele.lastRegime),
                    extTele.lastAppliedHorizonMs,
                    extTele.lastSampleAgeMs,
                    extTele.lastPipelineLeadMs,
                    extTele.lastDisplacementCm,
                    extTele.lastConfidence * 100.0f);
            }

            SettingRow(zh ? "在线误差自检" : "Online MAE Validation");
            ImGui::AlignTextToFramePadding();
            ImGui::PushTextWrapPos(0.0f);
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
                if (ImGui::SmallButton(zh ? "清零##extStatsReset" : "Reset##extStatsReset")) {
                    OW::ExtrapolationRuntime::Global().ResetValidationStatsAndTelemetry();
                }
                ImGui::TextDisabled(
                    "Rev %llu | Strafe %llu | Clip %llu | Wall %llu | Air %llu | TP %llu",
                    static_cast<unsigned long long>(extTele.reversalDampCount),
                    static_cast<unsigned long long>(extTele.strafeDampCount),
                    static_cast<unsigned long long>(extTele.worldClipCount),
                    static_cast<unsigned long long>(extTele.wallPushSuppressedCount),
                    static_cast<unsigned long long>(extTele.airborneBallisticCount),
                    static_cast<unsigned long long>(extTele.teleportResetCount));
            }
            ImGui::PopTextWrapPos();
        });

        if (extChanged)
            OW::Config::ApplyExtrapolationSettings(ext);
    }
}

void DrawMiscDiagnosticsPage() {
    const auto profile = V2::Profiles::Snapshot();
    const auto* matched = V2::Profiles::MatchedProfile(profile.detection);
    const bool zh = OW::Config::uiLanguage == 1;

    UIGroupPair(zh ? "版本与布局" : "Version and layout", [&]() {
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
    }, L("Connection status"), [&]() {
        DrawRuntimeReadinessDetailsBody();
    });

    UIGroupPair(zh ? "DMA 按键与热键探测" : "DMA KeyState & Hotkey Probe", [&]() {
        ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.0f, 1),
            "DMA KeyState reads host Windows VK state (keyboard and mouse)");
        const uint64_t keyStateAddress = KeyState::gafAsyncKeyStateAddr.load();
        const KeyState::ResolverDiagnostics resolver = KeyState::SnapshotResolverDiagnostics();
        if (KeyState::initialized.load() && keyStateAddress != 0) {
            ImGui::PushTextWrapPos();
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
            ImGui::PopTextWrapPos();
        } else {
            ImGui::PushTextWrapPos();
            ImGui::TextColored(ImVec4(1, 0.35f, 0.2f, 1),
                "DMA KeyState resolver pending/failed: build=%lu profile=%s method=%s module=%s; check Diagnostic Log",
                static_cast<unsigned long>(resolver.build),
                resolver.profile.c_str(),
                resolver.method.c_str(),
                resolver.module.c_str());
            if (!resolver.lastFailureDetails.empty()) {
                ImGui::TextWrapped("Last resolver failure: %s", resolver.lastFailureDetails.c_str());
            }
            ImGui::PopTextWrapPos();
        }
        DrawAimHotkeyProbe();
    }, T(UiText::GroupDiagnostics), [&]() {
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
    });
}

void DrawMiscDynamicFovPage() {
    const bool zh = OW::Config::uiLanguage == 1;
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

    OW::Config::DynamicFovPreset& editPreset = draft;

    UIGroupPair("Dynamic FOV Presets", [&]() {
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

        SettingRow("Preset Name");
        PushControlWidth();
        ImGui::InputText("##miscDynamicFovName", presetName, IM_ARRAYSIZE(presetName));
        ImGui::PopItemWidth();

        SettingRow(zh ? "覆盖宽度（米）" : "Coverage width (m)");
        PushControlWidth();
        UISlider("##worldDiameterM", &editPreset.worldDiameterM, 0.0f, 50.0f, Number(2, " m"));
        ImGui::SetItemTooltip("%s", zh ? "0：编辑曲线节点；大于 0：按距离保持固定的覆盖宽度。" : "0 edits curve points; a positive value keeps this world-space width at every distance.");
        ImGui::PopItemWidth();

        SettingRow("Smooth Curve");
        UICheckbox("##miscDynamicFovSmooth", &editPreset.smooth);

        editPreset = OW::Config::ValidateDynamicFovPresetValue(editPreset);

        const float preview5 = OW::Config::EvaluateDynamicFovPreset(editPreset, 5.0f, OW::Config::kDefaultFovDeg);
        const float preview10 = OW::Config::EvaluateDynamicFovPreset(editPreset, 10.0f, OW::Config::kDefaultFovDeg);
        const float preview20 = OW::Config::EvaluateDynamicFovPreset(editPreset, 20.0f, OW::Config::kDefaultFovDeg);
        const float preview30 = OW::Config::EvaluateDynamicFovPreset(editPreset, 30.0f, OW::Config::kDefaultFovDeg);
        char preview[128] = {};
        std::snprintf(preview, sizeof(preview),
                      "5m %.0f deg  10m %.0f deg  20m %.0f deg  30m %.0f deg",
                      preview5, preview10, preview20, preview30);
        SettingRow(zh ? "距离采样" : "Sampled FOV");
        ImGui::AlignTextToFramePadding();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(ImVec4(0.78f, 0.84f, 0.92f, 1.0f), "%s", preview);
        ImGui::PopTextWrapPos();

        SettingRow(zh ? "预设操作" : "Preset actions");
        if (selectedPreset && UIActionButton(zh ? "更新预设" : "Update Preset", 104.0f)) {
            editPreset.name = NormalizeUiPresetName(presetName, "Dynamic FOV", -1);
            editPreset.id = selectedPresetId;
            if (auto* destination = OW::Config::FindMutableDynamicFovPreset(selectedPresetId))
                *destination = OW::Config::ValidateDynamicFovPresetValue(editPreset);
        }
        if (selectedPreset) ImGui::SameLine(0.0f, 8.0f);
        if (UIActionButton(T(UiText::SaveNew), 104.0f)) {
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
            if (UIActionButton(T(UiText::Delete), 68.0f)) {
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
    }, zh ? "动态范围曲线" : "Dynamic FOV Curve", [&]() {
        UI::DynamicFovEditor(editPreset);
        editPreset = OW::Config::ValidateDynamicFovPresetValue(editPreset);
    });
}

void DrawMiscScreenPage() {
    const bool zh = OW::Config::uiLanguage == 1;
    auto display = V2::HeroSettings::Snapshot()->display;
    bool displayChanged = false;

    UIGroupPair(zh ? "ESP / HUD 字体" : "ESP / HUD fonts", [&]() {
        auto fontInput = [&](const char* label, std::string& path) {
            char text[1024]{};
            std::snprintf(text, sizeof(text), "%s", path.c_str());
            SettingRow(label);
            PushControlWidth();
            if (ImGui::InputText("##fontPath", text, sizeof(text), ImGuiInputTextFlags_EnterReturnsTrue)) {
                path = text;
                displayChanged = true;
            }
            ImGui::PopItemWidth();
        };
        ImGui::PushID("latin"); fontInput(zh ? "西文字体" : "Font", display.font); ImGui::PopID();
        ImGui::PushID("chinese"); fontInput(zh ? "中文回退字体" : "Chinese fallback", display.chineseFont); ImGui::PopID();
        SettingRow(zh ? "默认字体" : "Default fonts");
        if (ImGui::Button(zh ? "恢复默认字体" : "Restore default fonts", ImVec2(0, ControlHeight()))) {
            display.font = "C:/Windows/Fonts/consola.ttf";
            display.chineseFont = "C:/Windows/Fonts/msyh.ttc";
            displayChanged = true;
        }
        ImGui::SetItemTooltip("%s", zh ? "输入字体文件完整路径，按 Enter 应用；不影响菜单字体" : "Enter a font file path and press Enter; menu fonts are separate");
        for (const auto& path : {display.font, display.chineseFont}) {
            if (GetFileAttributesW(std::filesystem::u8path(path).c_str()) == INVALID_FILE_ATTRIBUTES) {
                ImGui::TextColored(ImVec4(1, .65f, .5f, 1), "%s: %s",
                    zh ? "字体不可用，将回退" : "Font unavailable; using fallback", path.c_str());
            }
        }
        if (!UI::OverlayFonts::error.empty())
            ImGui::TextWrapped("%s", UI::OverlayFonts::error.c_str());
    }, zh ? "主机状态暂停" : "Host state pause", [&]() {
        const auto host = V2::HostInteraction::published.load(std::memory_order_acquire);
        const bool fresh = V2::HostInteraction::Fresh(*host, OW::ProcessConnection::ConnectionEpoch(), GetTickCount());
        ImGui::BeginDisabled(!(fresh && host->chatKnown) && !display.pauseOnChat);
        SettingRow(zh ? "聊天开启时暂停" : "Pause while chatting");
        displayChanged |= UICheckbox("##chatPause", &display.pauseOnChat);
        if (!(fresh && host->chatKnown))
            SettingTooltip(zh ? "主机状态不可用" : "Host state unavailable");
        ImGui::EndDisabled();
        ImGui::BeginDisabled(!(fresh && host->focusKnown) && !display.pauseOnFocusLoss);
        SettingRow(zh ? "游戏失焦时暂停" : "Pause when game loses focus");
        displayChanged |= UICheckbox("##focusPause", &display.pauseOnFocusLoss);
        if (!(fresh && host->focusKnown))
            SettingTooltip(zh ? "主机状态不可用" : "Host state unavailable");
        ImGui::EndDisabled();
    });

    if (displayChanged)
        V2::HeroSettings::SetDisplay(std::move(display));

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
    bool screenChanged = false;

    UIGroupPair(zh ? "覆盖层显示与缩放" : "Overlay Display & Scale", [&]() {
        DrawOverlayMonitorSelector("screen", zh, false);

        SettingRow(T(UiText::LocalWidth));
        PushControlWidth();
        ImGui::InputInt("##localScreenWidth", &localWidth, 0, 0, ImGuiInputTextFlags_ReadOnly);
        ImGui::PopItemWidth();

        SettingRow(T(UiText::LocalHeight));
        PushControlWidth();
        ImGui::InputInt("##localScreenHeight", &localHeight, 0, 0, ImGuiInputTextFlags_ReadOnly);
        ImGui::PopItemWidth();

        const float hudAutoScale = OW::OverlayStatus::ResolutionScale(
            static_cast<float>(localWidth), static_cast<float>(localHeight));
        SettingRow(zh ? "HUD 基准缩放" : "HUD layout scale");
        {
            char scaleBuf[64]{};
            std::snprintf(scaleBuf, sizeof(scaleBuf), "%.2fx (%dx%d -> 1080p)", hudAutoScale, localWidth, localHeight);
            DrawQuietStatusText(scaleBuf, kColTextDim, true, false);
        }
        SettingTooltip(zh
            ? "以 1920x1080 为 1.00x 基准，在 2K/4K 画布上自动保持一致的 HUD 与 ESP 排布比例。"
            : "Relative to the 1920x1080 (1.00x) baseline so 2K/4K canvases keep consistent HUD and ESP proportions.");
    }, T(UiText::GroupTargetScreen), [&]() {
        SettingRow(T(UiText::DmaWidth));
        PushControlWidth();
        ImGui::InputInt("##detectedScreenWidth", &detectedWidth, 0, 0, ImGuiInputTextFlags_ReadOnly);
        ImGui::PopItemWidth();

        SettingRow(T(UiText::DmaHeight));
        PushControlWidth();
        ImGui::InputInt("##detectedScreenHeight", &detectedHeight, 0, 0, ImGuiInputTextFlags_ReadOnly);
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
    });

    if (screenChanged)
        OW::RefreshScreenSizeFromConfig();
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

    if (cards.empty()) {
        UIGroupPair(zh ? "预测数据" : "Prediction Data", [&]() {
            SettingRow(zh ? "即时命中公共半径" : "Default instant-hit radius");
            PushControlWidth();
            if (UISlider("##instantHitDefaultRadius", &defaultRadius, 0.0f,
                         OW::kMaxPredictionProjectileRadius, Number(3, " m")))
                OW::SetInstantHitDefaultRadius(defaultRadius);
            ImGui::PopItemWidth();
            ImGui::Spacing();
            ImGui::TextDisabled("%s", zh ? "当前英雄还没有预测数据" : "No prediction data for this hero.");
        });
        return;
    }

    static std::string selectedProfileId;
    auto selected = std::find_if(cards.begin(), cards.end(),
        [](const auto& card) { return card.profile->profileId == selectedProfileId; });
    if (selected == cards.end()) {
        selected = cards.begin();
        selectedProfileId = selected->profile->profileId;
    }

    PredictionProfile profile = *selected->profile;
    bool changed = false;
    bool resetRequested = false;

    UIGroupPair(zh ? "预测数据" : "Prediction Data", [&]() {
        SettingRow(zh ? "即时命中公共半径" : "Default instant-hit radius");
        PushControlWidth();
        if (UISlider("##instantHitDefaultRadius", &defaultRadius, 0.0f,
                     OW::kMaxPredictionProjectileRadius, Number(3, " m")))
            OW::SetInstantHitDefaultRadius(defaultRadius);
        ImGui::PopItemWidth();
        ImGui::Spacing();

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
                    profile = *selected->profile;
                }
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        ImGui::PopID();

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
            resetRequested = true;
        }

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
        ImGui::PopID();
    }, zh ? "动作参数" : "Action Parameters", [&]() {
        if (resetRequested)
            return;
        ImGui::PushID(profile.profileId.c_str());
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
        ImGui::PopID();
    });

    if (changed && !resetRequested)
        OW::UpdatePredictionProfile(profile);
}
