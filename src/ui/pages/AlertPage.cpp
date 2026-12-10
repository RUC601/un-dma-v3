#include "Game/HeroSettings.hpp"
#include "ui/EditorSupport.hpp"
#include "Alerts/Service.hpp"
#include "Game/AbilityIcons.hpp"
#include "features/alerts/Speech.hpp"
#include <cstring>

namespace {
using namespace V2::Alerts;

bool EditMessage(const char* id, std::string& message, const char* hint, float width = -1) {
    char buffer[kMaxMessageBytes+1]{};
    std::memcpy(buffer, message.data(), (std::min)(message.size(), kMaxMessageBytes));
    ImGui::SetNextItemWidth(width > 0 ? width : (std::max)(1.0f, ImGui::GetContentRegionAvail().x - kControlRightPadding));
    if (!ImGui::InputTextWithHint(id, hint, buffer, sizeof(buffer))) return false;
    message = buffer;
    return true;
}

float PreviewButtonWidth(bool zh) {
    return (std::max)(58.0f, ImGui::CalcTextSize(zh ? "试听" : "Preview").x + 20.0f);
}

void PreviewButton(const std::string& message, std::string& preview, bool zh) {
    if (ImGui::Button(zh ? "试听###preview" : "Preview###preview", ImVec2(PreviewButtonWidth(zh), ControlHeight())))
        preview = message;
}

void ReservedAlertBody(bool zh) {
    bool enabled = false;
    ImGui::BeginDisabled();
    SettingRow(zh ? "启用预警" : "Enabled");
    UICheckbox(zh ? "开启###enabled" : "Enable###enabled", &enabled);
    ImGui::EndDisabled();
    SettingTooltip(zh ? "预留，等待接入检测" : "Detection pending");
}
}

void UI::AlertPage() {
    using namespace V2::Alerts;
    const bool zh = OW::Config::uiLanguage == OW::Config::kUiLanguageChineseSimplified;
    const uint64_t localHero=CurrentHeroOption().heroId;
    auto heroSettings=V2::HeroSettings::Get(localHero);
    auto settings=heroSettings.alerts;
    const auto shared=GetSettings();
    settings.voice=shared.voice;settings.volume=shared.volume;settings.outputDevice=shared.outputDevice;
    bool edited = false;
    std::string preview;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    ImGui::PushID("AlertPage");

    UIGroupPair(zh ? "声音与输出" : "Voice and output", [&]() {
        static auto devices = PlaybackDevices();
        SettingRow(zh ? "输出设备" : "Playback device", kDefaultLabelWidth);
        PushControlWidth();
        const auto foundDevice = std::find_if(devices.begin(), devices.end(), [&](const auto& item) { return item.id == settings.outputDevice; });
        const char* selected = settings.outputDevice.empty() ? (zh ? "系统默认播放设备" : "System playback default")
            : foundDevice != devices.end() ? foundDevice->name.c_str() : (zh ? "所选设备不可用" : "Selected device unavailable");
        if (ImGui::BeginCombo("##device", selected)) {
            for (const auto& device : devices) {
                const char* label = device.name.empty() ? (zh ? "系统默认播放设备" : "System playback default") : device.name.c_str();
                ImGui::PushID(device.id.c_str());
                if (ImGui::Selectable(label, device.id == settings.outputDevice)) {
                    settings.outputDevice = device.id; edited = true;
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        ImGui::PopItemWidth();
        SettingTooltip(zh ? "使用离线 Kokoro 中文声音。传给 Oopz 队友：此处选择虚拟音频线的播放端，副机 Oopz 的麦克风选择同一音频线的录音端。"
            : "Uses offline Kokoro Chinese voices. For Oopz, choose the virtual cable playback end here and its recording end as Oopz's microphone on this PC.");
        SettingRow(zh ? "播报声音" : "Voice", kDefaultLabelWidth);
        const char* voicesZh[]{"中文女声", "中文男声"};
        const char* voicesEn[]{"Chinese / Female", "Chinese / Male"};
        PushControlWidth();
        edited |= UISelect("##voice", &settings.voice, zh ? voicesZh : voicesEn, 2);
        ImGui::PopItemWidth();
        SettingRow(zh ? "音量" : "Volume", kDefaultLabelWidth);
        PushControlWidth();
        edited |= UISlider("##volume", &settings.volume, 0.0f, 100.0f, Number(0, "%"));
        ImGui::PopItemWidth();
        SettingRow(zh ? "声音状态" : "Voice status", kDefaultLabelWidth);
        if (ImGui::Button(zh ? "刷新设备与声音" : "Refresh devices and voice", ImVec2(0, ControlHeight()))) {
            devices = PlaybackDevices(); RetrySpeech();
        }
        const auto speech = GetStatus();
        const char* state = zh ? "声音未启动" : "Voice stopped";
        switch (speech.state) {
        case SpeechState::Preparing: state = zh ? "正在准备离线声音…" : "Preparing offline voice..."; break;
        case SpeechState::Ready: state = zh ? "离线声音已就绪" : "Offline voice ready"; break;
        case SpeechState::Speaking: state = zh ? "正在播报" : "Speaking"; break;
        case SpeechState::Failed:
            state = speech.error == "voice_missing"
                ? (zh ? "离线声音资源未安装，请先完成声音资源准备。" : "Offline voice files are missing. Prepare the voice resources first.")
                : speech.error == "audio_device_missing"
                ? (zh ? "所选输出设备不可用，请重新选择。" : "Selected playback device is unavailable. Choose another device.")
                : (zh ? "声音准备或播放失败，请刷新后重试。" : "Could not prepare or play the voice. Refresh and retry.");
            break;
        default: break;
        }
        ImGui::TextWrapped("%s", state);
    }, zh ? "当前英雄预警" : "Current hero alerts", [&]() {
        ImGui::BeginDisabled(localHero == 0);
        SettingRow(zh ? "启用当前英雄预警" : "Enable alerts for this hero", kDefaultLabelWidth);
        edited |= UICheckbox(zh ? "启用当前英雄预警" : "Enable alerts for this hero", &heroSettings.alertsEnabled);
        ImGui::EndDisabled();
        if (localHero == 0) {
            ImGui::TextDisabled("%s", zh ? "请先在顶部英雄栏选择具体英雄以配置预警规则。"
                                         : "Select a specific hero in the top hero bar to configure hero alert rules.");
        }
    });

    ImGui::BeginDisabled(localHero == 0 || !heroSettings.alertsEnabled);

    UIGroupPair(zh ? "绕后预警" : "Flanking warning", [&]() {
        ImGui::PushID("flankAlert");
        ReservedAlertBody(zh);
        ImGui::PopID();
    }, zh ? "被瞄准预警" : "Being aimed at", [&]() {
        ImGui::PushID("aimThreatAlert");
        ReservedAlertBody(zh);
        ImGui::PopID();
    });

    UIGroupPair(zh ? "技能预警" : "Skill alerts", [&]() {
        ImGui::PushID("skillAlert");
        SettingRow(zh ? "开启技能预警" : "Enable skill alerts", kDefaultLabelWidth);
        edited |= UICheckbox(zh ? "开启技能预警###enabled" : "Enable skill alerts###enabled", &settings.skillEnabled);
        SettingTooltip(zh ? "敌方英雄使用所选技能时播报一次。" : "Announces once when an enemy uses a selected skill.");
        static uint64_t skillHero = kAnaHeroId;
        UIAlertHeroSelect("skillBrowse", skillHero, [&](uint64_t hero) {
            for (size_t i = 0; i < kDefinitions.size(); ++i)
                if (kDefinitions[i].hero == hero && settings.rules[i].enabled) return true;
            return false;
        });
        bool hasRules = false;
        float skillLabelWidth = kDefaultLabelWidth * (std::max)(1.0f, ImGui::GetFontSize() / 15.0f);
        for (const auto& definition : kDefinitions)
            if (definition.hero == skillHero)
                skillLabelWidth = (std::max)(skillLabelWidth, ImGui::CalcTextSize(zh ? definition.skillNameZh : definition.skillName).x + ToggleWidth() + gap * 2.0f);
        for (size_t i = 0; i < kDefinitions.size(); ++i) {
            const auto& definition = kDefinitions[i];
            if (definition.hero != skillHero) continue;
            hasRules = true;
            auto& rule = settings.rules[i];
            ImGui::PushID(definition.id);
            ImGui::Spacing();
            const char* label = zh ? definition.skillNameZh : definition.skillName;
            const float width = ImGui::GetContentRegionAvail().x;
            const float previewWidth = PreviewButtonWidth(zh);
            const bool inlineRow = width >= skillLabelWidth + previewWidth + ImGui::GetFontSize() * 12 + gap * 2;
            edited |= UICheckbox(label, &rule.enabled);
            if (inlineRow) ImGui::SameLine(ImGui::GetCursorStartPos().x + skillLabelWidth);
            const auto inputId = std::string("##message-") + definition.id;
            edited |= EditMessage(inputId.c_str(), rule.message, definition.defaultMessage,
                inlineRow ? (std::max)(1.0f, ImGui::GetContentRegionAvail().x - previewWidth - gap - kControlRightPadding) : -1);
            if (inlineRow) ImGui::SameLine();
            PreviewButton(rule.message.empty() ? definition.defaultMessage : rule.message, preview, zh);
            ImGui::PopID();
        }
        if (!hasRules) {
            for (const auto& hero : kHeroOptions) {
                if (hero.heroId != skillHero) continue;
                if (const auto* abilities = OW::GetAbilityIcons(hero.label)) {
                    for (const auto* ability : {abilities->ability1Icon, abilities->ability2Icon, abilities->ability3Icon}) {
                        if (!ability) continue;
                        std::string label = ability;
                        std::replace(label.begin(), label.end(), '-', ' ');
                        if (!label.empty() && label.front() >= 'a' && label.front() <= 'z') label.front() -= 'a' - 'A';
                        ImGui::TextDisabled("%s", label.c_str());
                    }
                }
                break;
            }
            ImGui::TextWrapped("%s", zh ? "该英雄还没有可用的技能预警。" : "Skill alerts are unavailable for this hero.");
        }
        ImGui::PopID();
    }, zh ? "大招预警" : "Ultimate alerts", [&]() {
        ImGui::PushID("ultimateAlert");
        SettingRow(zh ? "开启大招预警" : "Enable ultimate alerts", kDefaultLabelWidth);
        edited |= UICheckbox(zh ? "开启大招预警###enabled" : "Enable ultimate alerts###enabled", &settings.ultimateEnabled);
        SettingTooltip(zh ? "敌方大招充能达到 100% 时播报一次。" : "Announces once when an enemy's ultimate charge reaches 100%.");
        ImGui::PushID("global");
        SettingRow(zh ? "全局默认开启" : "Enabled for all by default", kDefaultLabelWidth);
        edited |= UICheckbox(zh ? "全局默认开启###all" : "Enabled for all by default###all", &settings.ultimateAll);
        SettingRow(zh ? "全局播报文案" : "Default announcement", kDefaultLabelWidth);
        const float ultPreviewW = PreviewButtonWidth(zh);
        edited |= EditMessage("##ultimateDefault", settings.ultimateMessage, kDefaultUltimateMessage,
            (std::max)(80.0f, ImGui::GetContentRegionAvail().x - ultPreviewW - gap - kControlRightPadding));
        ImGui::SameLine();
        PreviewButton(settings.ultimateMessage.empty() ? kDefaultUltimateMessage : settings.ultimateMessage, preview, zh);
        ImGui::PopID();
        static uint64_t ultimateHero = 0;
        UIAlertHeroSelect("ultimateBrowse", ultimateHero, [&](uint64_t hero) { return UltimateHeroEnabled(settings, hero); });
        if (UltimateHeroSupported(ultimateHero)) {
            const auto* existing = UltimateForHero(settings, ultimateHero);
            auto rule = existing ? *existing : UltimateRule{ultimateHero};
            const char* modesZh[]{settings.ultimateAll ? "跟随全局（开）" : "跟随全局（关）", "单独关闭", "单独开启"};
            const char* modesEn[]{settings.ultimateAll ? "Use default (on)" : "Use default (off)", "Always off", "Always on"};
            int mode = rule.mode + 1;
            ImGui::PushID("hero");
            SettingRow(zh ? "该英雄策略" : "Hero policy", kDefaultLabelWidth);
            PushControlWidth();
            bool changed = UISelect("##heroMode", &mode, zh ? modesZh : modesEn, 3);
            ImGui::PopItemWidth();
            rule.mode = mode - 1;
            SettingRow(zh ? "英雄专属文案" : "Hero announcement", kDefaultLabelWidth);
            changed |= EditMessage("##ultimateHeroMessage", rule.message, settings.ultimateMessage.c_str(),
                (std::max)(80.0f, ImGui::GetContentRegionAvail().x - ultPreviewW - gap - kControlRightPadding));
            ImGui::SameLine();
            PreviewButton(rule.message.empty() ? settings.ultimateMessage : rule.message, preview, zh);
            if (changed) {
                if (existing) settings.ultimates[size_t(existing - settings.ultimates.data())] = std::move(rule);
                else settings.ultimates.push_back(std::move(rule));
                edited = true;
            }
            ImGui::PopID();
        }
        ImGui::PopID();
    });

    ImGui::EndDisabled();
    if(edited) {
        auto global=GetSettings();global.voice=settings.voice;global.volume=settings.volume;global.outputDevice=settings.outputDevice;
        SetSettings(std::move(global));
        heroSettings.alerts=std::move(settings);V2::HeroSettings::Set(localHero,std::move(heroSettings));
    }
    if (!preview.empty()) Preview(std::move(preview));
    ImGui::PopID();
}
