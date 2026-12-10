#pragma once

#include <d3d11.h>

namespace UI {

    enum class KeyBindingStorage {
        AimActivationIndex,
        VirtualKey,
    };

    enum Tab { TAB_AIMING = 0, TAB_VISUALS = 1, TAB_THEME = 2, TAB_MISC = 3, TAB_ALERT = 4, TAB_KEYS = 5, TAB_PREDICTION = 6 };

    struct State {
        Tab   activeTab      = TAB_AIMING;
        int   aimingSubTab   = 0;   // 0 = Aimbot, 1 = Trigger, 2 = Ghost, 3 = Skills, 4 = Combo
        int   visualsSubTab  = 0;   // 0 = Players
        int   themeSubTab    = 0;   // 0 = General, 1 = Aim FOV
        int   miscSubTab     = 0;   // General, Diagnostics, Dynamic FOV, Device, Screen, Capture and contours
        int   aimHeroSegActive = 0;     // Current hero Aim config slot (0-11)
        int   triggerHeroSegActive = 0; // Current hero Trigger config slot (0-11)
        int   selectedTypeIndex = 0; // 0 edits current runtime settings
        bool  followDetectedHero = true;
        bool  aimAdvanced = false;
        bool  triggerAdvanced = false;
        bool  initialized    = false;
    };
    inline State state;

    struct MenuClientSize {
        float width = 0.0f;
        float height = 0.0f;
    };

    void InitStyle();
    void InitializeResources(ID3D11Device* device);
    void ShutdownResources();
    void ShutdownAsyncOutputRuntimeWorker();
    void AutoSave(bool flush = false);
    bool UIKeyBinding(const char* id,
                      int* value,
                      KeyBindingStorage storage,
                      bool allowSideButtons = true);
    void UIKeyBindingCancelCapture();
    MenuClientSize DesiredMenuClientSize();
    void Render();

    // Per-page render functions
    void AimbotPage();
    void TriggerPage();
    void GhostPage();
    void SkillsPage();
    void SequencesPage();
    void AlertPage();
    void VisualsPage();
    void ThemePage();
    void MiscPage();
    void DrawPredictionDataPage();

} // namespace UI
