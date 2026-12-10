#pragma once

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <mutex>
#include <memory>
#include <limits>
#include <cassert>
#include <utility>
#include <unordered_map>
#include <vector>
#include <imgui.h>

#include "Game/AimStartLimiter.hpp"
#include "Game/PredictionAlgorithm.hpp"
#include "Game/PredictionProfile.hpp"
#include "Game/AimPlan.hpp"
#include "Game/AimBehaviorMode.hpp"
#include "Game/BehaviorPreset.hpp"
#include "Game/GameData.hpp"
#include "Utils/InputLabels.hpp"
#include "Game/TargetSolutionTypes.hpp"
#include "Game/TriggerBoneSelection.hpp"
#include "output/DeviceSettings.hpp"
#include "output/DeviceRegistry.hpp"

// -----------------------------------------------------------------------
// OW::Config -- Single source of truth for all cheat configuration.
// All variables are inline (C++17) globals.
// -----------------------------------------------------------------------

namespace OW { namespace Config {

    // Odd while a full profile is loading; even when its settings are stable.
    inline std::atomic<std::uint64_t> configLoadGeneration{ 0 };

    inline constexpr int kAimBoneChest = 0;
    inline constexpr int kAimBoneHead  = 1;
    inline constexpr int kAimBoneNeck  = 2;
    inline constexpr int kAimBoneClosest = 3; // Choose the closest valid core aim sphere.
    inline constexpr int kMaxHeroPresetSlots = 12;
    inline constexpr float kMinFovDeg = 0.0f;
    inline constexpr float kMaxFovDeg = 180.0f;
    inline constexpr float kDefaultFovDeg = 15.0f;
    inline constexpr float kDefaultAimFovDeg = 5.0f;
    inline constexpr float kLegacyDefaultHitboxRadius = 0.13f;
    inline constexpr float kMinHitboxScalePercent = 0.0f;
    inline constexpr float kMaxHitboxScalePercent = 150.0f;
    inline constexpr float kDefaultHitboxScalePercent = 100.0f;
    inline constexpr int kFovModeFixed = 0;
    inline constexpr int kFovModeDynamicPreset = 1;
    inline constexpr int kFovModeCount = 2;
    inline constexpr int kMaxDynamicFovPoints = 5;
    inline constexpr float kMinDynamicFovDistanceM = 0.0f;
    inline constexpr float kMaxDynamicFovDistanceM = 500.0f;

    int NormalizeAimBone(int aimBone);
    const char* AimBoneName(int aimBone);
    inline float ClampFovDeg(float fovDeg)
    {
        return std::clamp(std::isfinite(fovDeg) ? fovDeg : kDefaultFovDeg,
                          kMinFovDeg,
                          kMaxFovDeg);
    }

    inline float FovCircleRenderAngleDeg(float fovDeg)
    {
        return ClampFovDeg(fovDeg);
    }

    inline float LegacyFovApertureToAngleDeg(float fovApertureDeg)
    {
        return ClampFovDeg(std::isfinite(fovApertureDeg)
            ? fovApertureDeg * 0.5f
            : kDefaultFovDeg);
    }

    inline float ClampHitboxScalePercent(float scalePercent)
    {
        return std::clamp(std::isfinite(scalePercent) ? scalePercent : kDefaultHitboxScalePercent,
                          kMinHitboxScalePercent,
                          kMaxHitboxScalePercent);
    }

    inline float HitboxScaleMultiplier(float scalePercent)
    {
        return ClampHitboxScalePercent(scalePercent) / 100.0f;
    }

    inline int ClampFovMode(int value)
    {
        return std::clamp(value, 0, kFovModeCount - 1);
    }

    inline float ClampDynamicFovDistanceM(float distanceM)
    {
        return std::clamp(std::isfinite(distanceM) ? distanceM : 0.0f,
                          kMinDynamicFovDistanceM,
                          kMaxDynamicFovDistanceM);
    }

    struct RuntimeDrawFovState {
        bool active = false;
        float fovDeg = kDefaultFovDeg;
        int slotKind = 0;
        int slotIndex = -1;
    };

    inline std::atomic<float> runtimeDrawFovDeg{ kDefaultFovDeg };
    inline std::atomic<bool> runtimeDrawFovActive{ false };
    inline std::atomic<int> runtimeDrawFovSlotKind{ 0 };
    inline std::atomic<int> runtimeDrawFovSlotIndex{ -1 };

    inline RuntimeDrawFovState SnapshotRuntimeDrawFov()
    {
        return {
            runtimeDrawFovActive.load(std::memory_order_acquire),
            ClampFovDeg(runtimeDrawFovDeg.load(std::memory_order_acquire)),
            runtimeDrawFovSlotKind.load(std::memory_order_acquire),
            runtimeDrawFovSlotIndex.load(std::memory_order_acquire)
        };
    }

    inline void SetRuntimeDrawFov(float fovDeg, int slotKind = 0, int slotIndex = -1)
    {
        runtimeDrawFovDeg.store(ClampFovDeg(fovDeg), std::memory_order_release);
        runtimeDrawFovSlotKind.store(slotKind, std::memory_order_release);
        runtimeDrawFovSlotIndex.store(slotIndex, std::memory_order_release);
        runtimeDrawFovActive.store(true, std::memory_order_release);
    }

    inline void RestoreRuntimeDrawFov(const RuntimeDrawFovState& state)
    {
        runtimeDrawFovDeg.store(ClampFovDeg(state.fovDeg), std::memory_order_release);
        runtimeDrawFovSlotKind.store(state.slotKind, std::memory_order_release);
        runtimeDrawFovSlotIndex.store(state.slotIndex, std::memory_order_release);
        runtimeDrawFovActive.store(state.active, std::memory_order_release);
    }

    inline float RuntimeDrawFovOrDefault(float fallbackFovDeg)
    {
        return runtimeDrawFovActive.load(std::memory_order_acquire)
            ? ClampFovDeg(runtimeDrawFovDeg.load(std::memory_order_acquire))
            : ClampFovDeg(fallbackFovDeg);
    }

    inline std::string configFileName = "config.ini";
    inline std::string lastConfigProfile = "config.ini";
    inline constexpr int kUiLanguageEnglish = 0;
    inline constexpr int kUiLanguageChineseSimplified = 1;
    inline constexpr int kUiLanguageCount = 2;
    inline int uiLanguage = kUiLanguageEnglish;
    inline int overlayFrameLimit = 0; // 0 = unlimited; canvas only, menu stays at ~60 Hz.
    inline std::atomic<int> entityHotRateHz{ 300 }; // Interleaved entity hot scatter rate (150/200/240/300 Hz); ViewMatrix stays at 300 Hz.
    inline constexpr int NormalizeEntityHotRateHz(int hz) noexcept
    {
        if (hz <= 175) return 150;
        if (hz <= 220) return 200;
        if (hz <= 270) return 240;
        return 300;
    }
    inline bool overlayTransparentBackground = false; // false = Dual-PC fuser (solid), true = Single-PC (transparent click-through)
    inline ImVec4 overlaySolidBackgroundColor = ImVec4(1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f, 1.0f);
    inline int ClampUiLanguage(int value)
    {
        return std::clamp(value, 0, kUiLanguageCount - 1);
    }
    std::string ConfigDirectoryPath();
    std::string ConfigPath();
    bool InitializeActiveConfigProfile(const std::string& directory = {});
    bool PersistActiveConfigProfile(const std::string& profileName, const std::string& directory = {});
    std::string LastPersistenceError();
#ifdef UNLEASHED_SELF_TESTS
    int RunPersistenceSelfTest();
    int RunConfigConcurrencySelfTest(bool functionalOnly = false);
#endif
    std::string HeroConfigPath();
    std::string HeroConfigPath(const std::string& configPath);
    std::string BehaviorPresetsPath();
    std::string BehaviorPresetsPath(const std::string& configPath);

    // ---- Synchronisation ----
    inline std::mutex mutex;
    struct ConfigValues;
    inline thread_local bool configAuthority = false;
    inline thread_local ConfigValues* configView = nullptr;
    struct ScopedConfigRead {
        std::unique_ptr<ConfigValues> value;
        ConfigValues* previous;
        ScopedConfigRead();
        ~ScopedConfigRead();
        ScopedConfigRead(const ScopedConfigRead&) = delete;
    };


    // ---- Aim modes ----
    inline bool triggerbot    = false;
    inline decltype(triggerbot)& View_triggerbot();
    inline bool triggerbot2   = false;
    inline decltype(triggerbot2)& View_triggerbot2();
    inline bool Tracking      = false;
    inline decltype(Tracking)& View_Tracking();
    inline bool Flick         = false;
    inline decltype(Flick)& View_Flick();

    // ---- Triggerbot (primary) ----
    inline int   triggerbotMode = 0;
    inline decltype(triggerbotMode)& View_triggerbotMode();          // 0=Hold, 1=Toggle, 2=Always
    inline int   triggerbotKey  = 1;
    inline decltype(triggerbotKey)& View_triggerbotKey();          // key index (reuses activation key VK list; None maps to VK 0)
    inline float triggerbotShotInterval = 0.0f;
    inline decltype(triggerbotShotInterval)& View_triggerbotShotInterval();   // scaled 0-100 → 0-500ms (slider value)
    inline bool  triggerbotChargeAware  = false;
    inline decltype(triggerbotChargeAware)& View_triggerbotChargeAware();  // wait for charge before firing
    inline float triggerbotMinCharge    = 30.0f;
    inline decltype(triggerbotMinCharge)& View_triggerbotMinCharge();  // minimum charge % (0-150, for charge-aware)
    inline float triggerbotMaxCharge    = 100.0f;
    inline decltype(triggerbotMaxCharge)& View_triggerbotMaxCharge();  // maximum charge % (0-150, for charge-aware)
    inline bool  triggerbotDisableWhileReloading = false;
    inline decltype(triggerbotDisableWhileReloading)& View_triggerbotDisableWhileReloading();
    inline bool  triggerbotIgnoreInvisible = true;
    inline decltype(triggerbotIgnoreInvisible)& View_triggerbotIgnoreInvisible();
    inline TriggerBoneMask triggerbotBoneMask = kDefaultTriggerBoneMask;
    inline decltype(triggerbotBoneMask)& View_triggerbotBoneMask();
    // ---- Pure Trigger timing, confirmed-shot release, Head-Intent Defer & sweep gate ----
    inline float triggerbotDelayMinMs = 0.0f;
    inline decltype(triggerbotDelayMinMs)& View_triggerbotDelayMinMs();
    inline float triggerbotDelayMaxMs = 0.0f;
    inline decltype(triggerbotDelayMaxMs)& View_triggerbotDelayMaxMs();
    inline float triggerbotClickHoldMaxMs = 36.0f;
    inline decltype(triggerbotClickHoldMaxMs)& View_triggerbotClickHoldMaxMs();
    inline bool  triggerbotReleaseOnShotConfirmed = true;
    inline decltype(triggerbotReleaseOnShotConfirmed)& View_triggerbotReleaseOnShotConfirmed();
    inline bool  triggerbotHeadIntentDeferEnabled = true;
    inline decltype(triggerbotHeadIntentDeferEnabled)& View_triggerbotHeadIntentDeferEnabled();
    inline float triggerbotHeadIntentMaxWaitMs = 40.0f;
    inline decltype(triggerbotHeadIntentMaxWaitMs)& View_triggerbotHeadIntentMaxWaitMs();
    inline bool  triggerbotMaxSweepSpeedGateEnabled = true;
    inline decltype(triggerbotMaxSweepSpeedGateEnabled)& View_triggerbotMaxSweepSpeedGateEnabled();
    inline float triggerbotMaxSweepSpeedDegPerSec = 450.0f;
    inline decltype(triggerbotMaxSweepSpeedDegPerSec)& View_triggerbotMaxSweepSpeedDegPerSec();

    // ---- Triggerbot & Ghost runtime state (not persisted) ----
    inline bool  triggerbotToggleActive  = false;  // current toggle state (mode=Toggle)
    inline bool  triggerbotToggleActive2 = false;  // legacy compat state (unused at runtime)
    inline DWORD triggerbotLastFireTick  = 0;      // GetTickCount of last primary fire
    inline bool  ghostToggleActive       = false;  // current toggle state for Ghost (mode=Toggle)

    // ---- Prediction ----
    inline bool Prediction      = true;
    inline decltype(Prediction)& View_Prediction();
    // ---- Keys ----
    inline int aim_key     = 1;
    inline decltype(aim_key)& View_aim_key();      // Left Mouse
    inline int MenuToggleKey = VK_HOME;
    inline int CacheRefreshKey = VK_F8;
    inline int ReconnectKey = 0; // 0 = unbound; triggers ProcessConnection::RequestReconnect()
    inline int remoteCursorMode = 0; // 0 = Off, 1 = Toggle, 2 = Hold (host mouse controls secondary menu)
    inline int remoteCursorKey = VK_F2;
    inline int64_t remoteCursorDelta = 0; // Saved offset from gafAsyncKeyState to host POINT cursor
    inline int remoteCursorHostWidth = 0;
    inline int remoteCursorHostHeight = 0;

    // ---- General aim ----
    inline float Fov        = kDefaultAimFovDeg;
    inline decltype(Fov)& View_Fov();
    inline float Fov2       = kDefaultFovDeg;
    inline decltype(Fov2)& View_Fov2();
    inline float Smooth     = 20.0f;
    inline decltype(Smooth)& View_Smooth();
    inline bool  autoscalefov = false;
    inline decltype(autoscalefov)& View_autoscalefov();
    inline float hitbox     = kDefaultHitboxScalePercent;
    inline decltype(hitbox)& View_hitbox(); // scale applied to resolved bone+projectile window

    inline float Tracking_smooth  = 0.1f;
    inline decltype(Tracking_smooth)& View_Tracking_smooth();
    inline float Flick_smooth     = 0.1f;
    inline decltype(Flick_smooth)& View_Flick_smooth();

    inline int  Bone        = kAimBoneHead;
    inline decltype(Bone)& View_Bone();
    inline bool autobone    = false;
    inline decltype(autobone)& View_autobone();
    inline SkeletonBoneMask aimbotBoneMask = kDefaultAimBoneMask;
    inline decltype(aimbotBoneMask)& View_aimbotBoneMask();
    // 0 = only the mask, 1 = prefer the configured point while it is valid,
    // 2 = closest point in the mask.  The actor lock and bone lock are kept
    // separate so a target can move from head to chest without a hard actor
    // retarget.
    inline int aimBoneSelectionMode = 2;
    inline int aimPreferredBone = kAimBoneChest;
    inline int aimPriority = static_cast<int>(AimPriority::HeadOnly);
    inline int aimHitAcceptance = static_cast<int>(HitAcceptance::SelectedOnly);
    inline int aimBarrierPolicy = static_cast<int>(BarrierPolicy::IgnoreBarrier);
    inline int aimRoleUtilityMode = static_cast<int>(RoleUtilityMode::Auto);

    inline bool trackcompensate = false;
    inline float comarea   = 0.01f;
    inline float comspeed  = 0.5f;

    inline bool hitboxdelayshoot = false;
    inline int  hiboxdelaytime   = 200;

    // ---- Aimbot UI options ----
    inline constexpr int kAimBehaviorTracking = 0;
    inline constexpr int kAimBehaviorFlick = 1;
    inline constexpr int kAimBehaviorFlick2nd = 2;
    inline constexpr int kAimBehaviorReacquire = 3;
    inline constexpr int kAimBehaviorMagneticTrigger = 4;
    inline constexpr int kAimBehaviorCount = 5;
    inline bool  aimbotAutoshot = false;
    inline decltype(aimbotAutoshot)& View_aimbotAutoshot();
    inline bool  aimbotKeepFiring = false;
    inline decltype(aimbotKeepFiring)& View_aimbotKeepFiring();
    inline bool  aimbotRequireActionHeld = false;
    inline decltype(aimbotRequireActionHeld)& View_aimbotRequireActionHeld();
    inline int   aimbotPredictionMode = 0;
    inline decltype(aimbotPredictionMode)& View_aimbotPredictionMode(); // legacy compatibility, normalized to Auto
    inline bool  aimbotPredictFovEntry = false;
    inline decltype(aimbotPredictFovEntry)& View_aimbotPredictFovEntry();
    inline float aimbotFovEntryPredictionMs = 60.0f;
    inline decltype(aimbotFovEntryPredictionMs)& View_aimbotFovEntryPredictionMs();
    inline float aimbotFovEntryMaxOutsideDeg = 1.5f;
    inline decltype(aimbotFovEntryMaxOutsideDeg)& View_aimbotFovEntryMaxOutsideDeg();
    inline int   aimBehavior = kAimBehaviorTracking;
    inline decltype(aimBehavior)& View_aimBehavior(); // 0=Tracking, 1=Flick, 2=Flick2nd, 3=Reacquire, 4=MagneticTrigger
    inline int   aimbotFirePolicy = 0;
    inline decltype(aimbotFirePolicy)& View_aimbotFirePolicy();     // 0=Manual, 1=TrackingHold, 2=SingleShot, 3=ReleaseDelay, 4=TimedBurst, 5=ChargeRelease, 6=KeepFiring
    inline float aimbotMaxHead = 100.0f;
    inline decltype(aimbotMaxHead)& View_aimbotMaxHead();
    inline int   aimMethod = 0;
    inline decltype(aimMethod)& View_aimMethod(); // 0=HybridPid, 1=ResponseCurve, 2=Bezier
    inline constexpr int kAimMethodCount = AimPlan::kMotionMethodCount; // 3 orthogonal rule planners
    inline constexpr float kAimConstantAngularSpeedMaxDeg = 3600.0f;
    // Aim-wide ordinary Flick repeat controls; hero slots do not override these.
    inline float flickRepeatWindowMs = 120.0f;
    inline float flickRepeatMaxSpeedDegPerSec = 180.0f;

    // Strong-reference Remake behavior preset library (schema v2).
    inline std::vector<OW::Remake::BehaviorPreset> behaviorPresets =
        OW::Remake::MakeBuiltInBehaviorPresets();
    inline decltype(behaviorPresets)& View_behaviorPresets();
    inline const decltype(behaviorPresets)& Read_behaviorPresets();
    inline int nextBehaviorPresetId = OW::Remake::kBuiltInPresetCount;
    inline int& View_nextBehaviorPresetId();
    inline OW::Remake::BehaviorPresetRef activeBehaviorRef{};
    inline decltype(activeBehaviorRef)& View_activeBehaviorRef();
    inline OW::Remake::BehaviorPreset activeResolvedBehaviorPreset =
        OW::Remake::MakeBuiltInBehaviorPresets().front();
    inline decltype(activeResolvedBehaviorPreset)& View_activeResolvedBehaviorPreset();
    inline AimBehaviorTuning activeBehaviorTuning{};
    inline decltype(activeBehaviorTuning)& View_activeBehaviorTuning();
    const AimBehaviorTuning* ActiveSlotBehaviorTuning();

    struct DynamicFovPoint {
        float distanceM = 0.0f;
        float fovDeg = kDefaultFovDeg;
    };

    struct DynamicFovPreset {
        int id = -1;
        std::string name = "Dynamic FOV";
        bool smooth = true;
        float worldDiameterM = 0.0f; // Positive: exact angular curve for a fixed world-space diameter.
        int pointCount = 5;
        std::array<DynamicFovPoint, kMaxDynamicFovPoints> points{{
            { 0.0f, 180.0f },
            { 5.0f, 180.0f },
            { 10.0f, 30.0f },
            { 20.0f, 8.0f },
            { 30.0f, 5.0f },
        }};
    };

    inline std::vector<DynamicFovPreset> dynamicFovPresets{};
    inline decltype(dynamicFovPresets)& View_dynamicFovPresets();
    inline const decltype(dynamicFovPresets)& Read_dynamicFovPresets();
    inline int   aimbotFovMode = kFovModeFixed;
    inline decltype(aimbotFovMode)& View_aimbotFovMode();
    inline int   aimbotDynamicFovPresetId = -1;
    inline decltype(aimbotDynamicFovPresetId)& View_aimbotDynamicFovPresetId();
    inline float aimbotStickiness = 100.0f;
    inline decltype(aimbotStickiness)& View_aimbotStickiness();
    inline float aimbotPitchScale = 1.0f;
    inline decltype(aimbotPitchScale)& View_aimbotPitchScale();
    inline float aimbotMaxAim = 100.0f;
    inline decltype(aimbotMaxAim)& View_aimbotMaxAim();
    inline float aimbotMinCharge = 5.0f;
    inline decltype(aimbotMinCharge)& View_aimbotMinCharge();
    inline float aimbotMaxCharge = 100.0f;
    inline decltype(aimbotMaxCharge)& View_aimbotMaxCharge();
    inline bool  aimbotIgnoreInvisible = true;
    inline decltype(aimbotIgnoreInvisible)& View_aimbotIgnoreInvisible();
    inline bool aimbotContourEnabled = false;
    inline decltype(aimbotContourEnabled)& View_aimbotContourEnabled();
    inline int   aimbotTrace = 0;
    inline decltype(aimbotTrace)& View_aimbotTrace(); // 0=Strict, 1=Relaxed, 2=Off
    inline int   aimbotUnlock = 0;
    inline decltype(aimbotUnlock)& View_aimbotUnlock(); // 0=Anytime, 1=On Release, 2=Never
    inline float aimbotLockTime = 20.0f;
    inline decltype(aimbotLockTime)& View_aimbotLockTime();
    inline float aimbotMaxDist = 100.0f;
    inline decltype(aimbotMaxDist)& View_aimbotMaxDist();
    inline float aimbotMinDist = 0.0f;
    inline decltype(aimbotMinDist)& View_aimbotMinDist();
    inline int   aimbotAttack = 0;
    inline decltype(aimbotAttack)& View_aimbotAttack(); // action profile: primary/secondary/scoped/unscoped/ability/ultimate
    inline int   aimbotTeam = 0;
    inline decltype(aimbotTeam)& View_aimbotTeam(); // 0=Enemies, 1=Allies, 2=All
    inline thread_local float selectedAimFovDeg = 0;
    inline AimPlan::Plan aimPlan{};
    inline AimPlan::Plan& View_aimPlan();
    // Worker-local selection result; never part of persistent/shared config.
    inline thread_local AimPlan::Effective selectedAimPlan{};
    inline thread_local uint64_t selectedAimPlanTarget = 0;
    inline thread_local uint64_t selectedAimHero = 0;
    inline thread_local uint64_t selectedAimSample = 0;
    inline thread_local uint64_t selectedAimActor=0, selectedAimEpoch=0, selectedAimScene=0;
    struct SlotTargetRules {
        bool active=false, ignoreSombraStealth=false, requireTargetable=false;
        float allyHealthMaxPercent=100;
        float maxTargetSpeedMps=0.0f;
        SkeletonBoneMask allyBoneMask=kDefaultAimBoneMask;
        int predictionAlgorithm = static_cast<int>(PredictionAlgorithm::BallisticIntercept);
        int boneSelectionMode = 2;
        int preferredBone = kAimBoneChest;
        int aimPriority = static_cast<int>(AimPriority::HeadOnly);
        int hitAcceptance = static_cast<int>(HitAcceptance::SelectedOnly);
        int barrierPolicy = static_cast<int>(BarrierPolicy::IgnoreBarrier);
        int roleUtilityMode = static_cast<int>(RoleUtilityMode::Auto);
    };
    inline thread_local SlotTargetRules slotTargetRules{};
    inline thread_local bool targetAimPlanEnabled = false;
    inline int   aimbotPriority = 0;
    inline decltype(aimbotPriority)& View_aimbotPriority(); // 0=FOV, 1=HP, 2=Distance, 3=weighted
    inline float aimbotEffectiveHitWindow = kLegacyDefaultHitboxRadius; // runtime-only scaled TargetCandidate window
    inline float aimbotTrackingDeadzone = 0.0f;
    inline decltype(aimbotTrackingDeadzone)& View_aimbotTrackingDeadzone();
    inline float aimbotFlickShotClampMs = 0.0f;
    inline decltype(aimbotFlickShotClampMs)& View_aimbotFlickShotClampMs();
    inline float aimbotFlickPostFireDelayMs = 0.0f;
    inline decltype(aimbotFlickPostFireDelayMs)& View_aimbotFlickPostFireDelayMs();
    inline float aimbotMagneticShotIntervalMs = 0.0f;
    inline decltype(aimbotMagneticShotIntervalMs)& View_aimbotMagneticShotIntervalMs(); // 0 = conservative weapon-class fallback
    inline float aimbotMagneticPostFirePauseMs = 35.0f;
    inline decltype(aimbotMagneticPostFirePauseMs)& View_aimbotMagneticPostFirePauseMs();
    inline float aimbotMagneticRecoveryMs = 90.0f;
    inline decltype(aimbotMagneticRecoveryMs)& View_aimbotMagneticRecoveryMs();
    inline float aimbotMagneticPostFireYawScale = 0.35f;
    inline decltype(aimbotMagneticPostFireYawScale)& View_aimbotMagneticPostFireYawScale();
    inline float aimbotMagneticPostFirePitchScale = 0.0f;
    inline decltype(aimbotMagneticPostFirePitchScale)& View_aimbotMagneticPostFirePitchScale();
    inline float aimbotMagneticPreFireBoostWindowMs = 45.0f;
    inline decltype(aimbotMagneticPreFireBoostWindowMs)& View_aimbotMagneticPreFireBoostWindowMs();
    inline float aimbotMagneticPreFireBoostScale = 1.35f;
    inline decltype(aimbotMagneticPreFireBoostScale)& View_aimbotMagneticPreFireBoostScale();
    inline bool  aimbotFlick2ndTriggerGate = true;
    inline decltype(aimbotFlick2ndTriggerGate)& View_aimbotFlick2ndTriggerGate();
    inline float aimbotFlick2ndBoxPadding = 8.0f;
    inline decltype(aimbotFlick2ndBoxPadding)& View_aimbotFlick2ndBoxPadding();
    inline float aimbotFlick2ndInnerRadius = 34.0f;
    inline decltype(aimbotFlick2ndInnerRadius)& View_aimbotFlick2ndInnerRadius();
    inline float aimbotFlick2ndInnerSmoothScale = 0.55f;
    inline decltype(aimbotFlick2ndInnerSmoothScale)& View_aimbotFlick2ndInnerSmoothScale();
    inline int   aimbotFlick2ndInnerMethod = 1;
    inline decltype(aimbotFlick2ndInnerMethod)& View_aimbotFlick2ndInnerMethod();
    inline float aimbotTrackingMinCharge = 0.0f;
    inline decltype(aimbotTrackingMinCharge)& View_aimbotTrackingMinCharge();
    inline float aimbotTrackingChargeFallbackMs = 0.0f;
    inline decltype(aimbotTrackingChargeFallbackMs)& View_aimbotTrackingChargeFallbackMs();

    inline int ClampAimBehaviorIndex(int value)
    {
        return std::clamp(value, 0, kAimBehaviorCount - 1);
    }

    inline bool IsTrackingBehavior(int behavior)
    {
        return ClampAimBehaviorIndex(behavior) == kAimBehaviorTracking;
    }

    inline bool IsFlickBehavior(int behavior)
    {
        const int normalized = ClampAimBehaviorIndex(behavior);
        return normalized == kAimBehaviorFlick ||
               normalized == kAimBehaviorFlick2nd;
    }

    inline bool IsFlick2ndBehavior(int behavior)
    {
        return ClampAimBehaviorIndex(behavior) == kAimBehaviorFlick2nd;
    }

    inline bool IsMagneticTriggerBehavior(int behavior)
    {
        return ClampAimBehaviorIndex(behavior) == kAimBehaviorMagneticTrigger;
    }

    inline bool UsesTrackingDeadzone(int behavior)
    {
        const int normalized = ClampAimBehaviorIndex(behavior);
        return normalized == kAimBehaviorTracking ||
               normalized == kAimBehaviorMagneticTrigger;
    }

    inline bool UsesFlickFireControls(int behavior)
    {
        return IsFlickBehavior(behavior) || IsMagneticTriggerBehavior(behavior);
    }

    inline float ClampTrackingDeadzonePixels(float value)
    {
        return std::clamp(std::isfinite(value) ? value : 0.0f, 0.0f, 250.0f);
    }

    inline float TrackingDeadzoneDampingWidthPixels(float radiusPixels)
    {
        const float radius = ClampTrackingDeadzonePixels(radiusPixels);
        if (radius <= 0.0f)
            return 0.0f;
        return std::clamp(radius * 0.5f, 8.0f, 48.0f);
    }

    inline float TrackingDeadzoneDampingScale(float distancePixels, float radiusPixels)
    {
        const float radius = ClampTrackingDeadzonePixels(radiusPixels);
        if (radius <= 0.0f)
            return 1.0f;
        if (!std::isfinite(distancePixels) || distancePixels <= radius)
            return 0.0f;

        const float width = TrackingDeadzoneDampingWidthPixels(radius);
        if (width <= 0.0f)
            return 1.0f;

        const float t = std::clamp((distancePixels - radius) / width, 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    inline float ClampFlickShotClampMs(float value)
    {
        return std::clamp(std::isfinite(value) ? value : 0.0f, 0.0f, 1000.0f);
    }

    inline float ClampFlickPostFireDelayMs(float value)
    {
        return std::clamp(std::isfinite(value) ? value : 0.0f, 0.0f, 500.0f);
    }

    inline float ClampFovEntryPredictionMs(float value)
    {
        return std::clamp(std::isfinite(value) ? value : 60.0f, 0.0f, 250.0f);
    }

    inline float ClampFovEntryMaxOutsideDeg(float value)
    {
        return std::clamp(std::isfinite(value) ? value : 1.5f, 0.0f, 15.0f);
    }

    inline float ClampMagneticTimingMs(float value, float fallback = 0.0f)
    {
        return std::clamp(std::isfinite(value) ? value : fallback, 0.0f, 2000.0f);
    }

    inline float ClampMagneticShotIntervalMs(float value, float fallback = 0.0f)
    {
        return std::clamp(std::isfinite(value) ? value : fallback, 0.0f, 5000.0f);
    }

    inline float ClampMagneticAxisScale(float value, float fallback)
    {
        return std::clamp(std::isfinite(value) ? value : fallback, 0.0f, 1.0f);
    }

    inline float ClampMagneticBoostScale(float value)
    {
        return std::clamp(std::isfinite(value) ? value : 1.35f, 1.0f, 3.0f);
    }

    inline int ClampAimMethodIndex(int value)
    {
        return std::clamp(value, 0, kAimMethodCount - 1);
    }

    inline int ClampAimMethodOverride(int value)
    {
        return std::clamp(value, -1, kAimMethodCount - 1);
    }

    inline float ClampAimMethodAngularSpeedScalePercent(float value)
    {
        return std::isfinite(value) ? std::clamp(value, 0.0f, 300.0f) : 100.0f;
    }

    inline OW::Remake::BehaviorPreset* FindMutableBehaviorPreset(int presetId)
    {
        assert(configAuthority || configView);
        if (presetId < 0)
            return nullptr;
        auto& presets = View_behaviorPresets();
        auto item = std::find_if(presets.begin(), presets.end(),
            [presetId](const OW::Remake::BehaviorPreset& preset) { return preset.id == presetId; });
        return item != presets.end() ? &(*item) : nullptr;
    }

    inline const OW::Remake::BehaviorPreset* FindBehaviorPreset(int presetId)
    {
        assert(configAuthority || configView);
        if (presetId < 0)
            return nullptr;
        const auto& presets = Read_behaviorPresets();
        const auto item = std::find_if(presets.begin(), presets.end(),
            [presetId](const OW::Remake::BehaviorPreset& preset) { return preset.id == presetId; });
        return item != presets.end() ? &(*item) : nullptr;
    }

    inline OW::Remake::BehaviorPreset ResolveBehaviorPreset(const OW::Remake::BehaviorPresetRef& rawRef)
    {
        ScopedConfigRead configRead;
        OW::Remake::BehaviorPresetRef ref = rawRef;
        OW::Remake::NormalizeBehaviorPresetRef(ref);
        if (const auto* found = FindBehaviorPreset(ref.presetId))
            return OW::Remake::ResolveEffectiveBehaviorPreset(*found, ref);
        const auto& presets = Read_behaviorPresets();
        if (!presets.empty())
            return OW::Remake::ResolveEffectiveBehaviorPreset(presets.front(), ref);
        return OW::Remake::ResolveEffectiveBehaviorPreset(
            OW::Remake::MakeBuiltInBehaviorPresets().front(), ref);
    }

    inline AimBehaviorTuning BehaviorTuningFromPreset(const OW::Remake::BehaviorPreset& rawPreset)
    {
        OW::Remake::BehaviorPreset p = rawPreset;
        OW::Remake::NormalizeBehaviorPreset(p);
        AimBehaviorTuning t{};
        t.smooth = p.speedScale;
        t.firePolicy = p.firePolicy;
        t.keepFiring = p.firePolicy == static_cast<int>(OW::FirePolicyType::KeepFiring) ||
                       p.firePolicy == static_cast<int>(OW::FirePolicyType::TrackingWithHold);
        t.autoshot = p.firePolicy != static_cast<int>(OW::FirePolicyType::ManualOnly) && !t.keepFiring;
        t.pitchScale = p.pitchScale;
        t.maxAimTime = p.maxAimTimeMs > 0.0f ? std::clamp(p.maxAimTimeMs / 20.0f, 0.0f, 100.0f) : 100.0f;
        t.minCharge = p.minCharge;
        t.maxCharge = p.maxCharge;
        t.trackingDeadzone = p.trackingDeadzone;
        t.flickShotClampMs = p.flickShotClampMs;
        t.flickPostFireDelayMs = p.flickPostFireDelayMs;
        t.magneticShotIntervalMs = p.magneticShotIntervalMs;
        t.magneticPostFirePauseMs = p.magneticPostFirePauseMs;
        t.magneticRecoveryMs = p.magneticRecoveryMs;
        t.magneticPostFireYawScale = p.magneticPostFireYawScale;
        t.magneticPostFirePitchScale = p.magneticPostFirePitchScale;
        t.magneticPreFireBoostWindowMs = p.magneticPreFireBoostWindowMs;
        t.magneticPreFireBoostScale = p.magneticPreFireBoostScale;
        t.flick2ndTriggerGate = p.flick2ndTriggerGate;
        t.flick2ndBoxPadding = p.flick2ndBoxPadding;
        t.flick2ndInnerRadius = p.flick2ndInnerRadius;
        t.flick2ndInnerSmoothScale = p.flick2ndInnerSmoothScale;
        t.flick2ndInnerMethod = OW::Remake::IsRulePlanner(p.flick2ndInnerPlanner)
            ? OW::Remake::RulePlannerIndex(p.flick2ndInnerPlanner)
            : 1;
        t.startLimiter = p.startLimiter;
        t.stopAssistInsideHitbox = p.stopAssistInsideHitbox;
        t.releaseToFire = p.releaseToFire;
        t.autoCharge = p.autoCharge;
        t.chargeFallbackMs = p.chargeFallbackMs;
        t.releaseExecution = p.releaseExecution;
        t.releaseAimTimeoutMs = p.releaseAimTimeoutMs;
        NormalizeBehaviorTuning(t);
        return t;
    }

    int CountBehaviorPresetReferences(int presetId);
    bool CanDeleteBehaviorPreset(int presetId);
    bool DeleteBehaviorPreset(int presetId);
    int UpsertBehaviorPreset(OW::Remake::BehaviorPreset preset);

    inline DynamicFovPreset* FindMutableDynamicFovPreset(int presetId)
    {
        // Caller owns a read/edit scope or the authority lock.
        assert(configAuthority || configView);
        if (presetId < 0)
            return nullptr;
        auto item = std::find_if(View_dynamicFovPresets().begin(), View_dynamicFovPresets().end(),
            [presetId](const DynamicFovPreset& preset) { return preset.id == presetId; });
        return item != View_dynamicFovPresets().end() ? &(*item) : nullptr;
    }

    inline const DynamicFovPreset* FindDynamicFovPreset(int presetId)
    {
        assert(configAuthority || configView);
        if (presetId < 0) return nullptr;
        const auto& presets = Read_dynamicFovPresets();
        const auto item = std::find_if(presets.begin(), presets.end(),
            [presetId](const DynamicFovPreset& preset) { return preset.id == presetId; });
        return item != presets.end() ? &(*item) : nullptr;
    }

    inline int ClampDynamicFovPresetId(int presetId)
    {
        ScopedConfigRead configRead;
        return FindDynamicFovPreset(presetId) ? presetId : -1;
    }

    inline DynamicFovPreset ValidateDynamicFovPresetValue(DynamicFovPreset preset, int fallbackIndex = -1)
    {
        if (preset.name.empty()) {
            preset.name = "Dynamic FOV";
            if (fallbackIndex >= 0) {
                preset.name += " ";
                preset.name += std::to_string(fallbackIndex + 1);
            }
        }
        if (preset.name.size() > 63)
            preset.name.resize(63);

        preset.worldDiameterM = std::isfinite(preset.worldDiameterM) ? std::clamp(preset.worldDiameterM, 0.0f, 50.0f) : 0.0f;
        preset.pointCount = std::clamp(preset.pointCount, 2, kMaxDynamicFovPoints);
        for (int index = 0; index < preset.pointCount; ++index) {
            preset.points[static_cast<size_t>(index)].distanceM =
                ClampDynamicFovDistanceM(preset.points[static_cast<size_t>(index)].distanceM);
            preset.points[static_cast<size_t>(index)].fovDeg =
                ClampFovDeg(preset.points[static_cast<size_t>(index)].fovDeg);
        }

        std::sort(preset.points.begin(), preset.points.begin() + preset.pointCount,
            [](const DynamicFovPoint& lhs, const DynamicFovPoint& rhs) {
                return lhs.distanceM < rhs.distanceM;
            });

        for (int index = 1; index < preset.pointCount; ++index) {
            DynamicFovPoint& current = preset.points[static_cast<size_t>(index)];
            const DynamicFovPoint& previous = preset.points[static_cast<size_t>(index - 1)];
            if (current.distanceM <= previous.distanceM)
                current.distanceM = ClampDynamicFovDistanceM(previous.distanceM + 0.01f);
        }

        for(int index=preset.pointCount-2;index>=0;--index)
            preset.points[index].distanceM=(std::min)(preset.points[index].distanceM,preset.points[index+1].distanceM-0.01f);
        return preset;
    }

    inline float EvaluateDynamicFovPreset(const DynamicFovPreset& rawPreset,
                                          float distanceM,
                                          float fallbackFovDeg = kDefaultFovDeg)
    {
        const DynamicFovPreset preset = ValidateDynamicFovPresetValue(rawPreset);
        const float distance = ClampDynamicFovDistanceM(distanceM);
        if (preset.worldDiameterM > 0.0f) {
            const float worldDistance = std::isfinite(distanceM) ? (std::max)(0.0f, distanceM) : 0.0f;
            return ClampFovDeg(RAD2DEG(std::atan2(preset.worldDiameterM * 0.5f, worldDistance)));
        }
        if (preset.pointCount < 2)
            return ClampFovDeg(fallbackFovDeg);

        const DynamicFovPoint& first = preset.points[0];
        if (distance <= first.distanceM)
            return ClampFovDeg(first.fovDeg);

        for (int index = 1; index < preset.pointCount; ++index) {
            const DynamicFovPoint& previous = preset.points[static_cast<size_t>(index - 1)];
            const DynamicFovPoint& current = preset.points[static_cast<size_t>(index)];
            if (distance > current.distanceM)
                continue;

            const float span = current.distanceM - previous.distanceM;
            float t = span > 0.0001f ? (distance - previous.distanceM) / span : 1.0f;
            t = std::clamp(t, 0.0f, 1.0f);
            if (preset.smooth)
                t = t * t * (3.0f - 2.0f * t);
            return ClampFovDeg(previous.fovDeg + (current.fovDeg - previous.fovDeg) * t);
        }

        return ClampFovDeg(preset.points[static_cast<size_t>(preset.pointCount - 1)].fovDeg);
    }

    inline bool IsDynamicAimFovActive()
    {
        ScopedConfigRead configRead;
        return !View_autoscalefov() &&
               ClampFovMode(View_aimbotFovMode()) == kFovModeDynamicPreset &&
               FindDynamicFovPreset(View_aimbotDynamicFovPresetId()) != nullptr;
    }

    inline float ResolveDynamicAimFovForDistance(float fixedFovDeg, float distanceM)
    {
        ScopedConfigRead configRead;
        const float fallback = ClampFovDeg(fixedFovDeg);
        if (!IsDynamicAimFovActive())
            return fallback;
        return EvaluateDynamicFovPreset(
            *FindDynamicFovPreset(View_aimbotDynamicFovPresetId()),
            distanceM,
            fallback);
    }

    inline int ActiveRuleMotionMethod()
    {
        if (targetAimPlanEnabled && selectedAimPlan.overrideMotion)
            return ClampAimMethodIndex(selectedAimPlan.motion.method);
        return View_activeResolvedBehaviorPreset().EffectiveRulePlannerIndex();
    }

    inline AimPlan::Motion ActiveBehaviorMotion(int methodOverride = -1, bool inheritTargetMotion = true)
    {
        AimPlan::Motion motion = View_activeResolvedBehaviorPreset().motionParams;
        if (inheritTargetMotion && targetAimPlanEnabled && selectedAimPlan.overrideMotion)
            motion = selectedAimPlan.motion;
        if (methodOverride >= 0)
            motion.method = ClampAimMethodIndex(methodOverride);
        AimPlan::NormalizeMotion(motion);
        return motion;
    }

    inline int AimBehaviorMethod(int /*behavior*/)
    {
        return ActiveRuleMotionMethod();
    }

    inline AimStartLimiterProfile ResolveAimStartLimiterProfile(int /*behavior*/)
    {
        return ValidateAimStartLimiterProfile(View_activeResolvedBehaviorPreset().startLimiter);
    }

    inline bool AimBehaviorStopAssistInsideHitbox(int /*behavior*/)
    {
        return View_activeResolvedBehaviorPreset().stopAssistInsideHitbox;
    }

    inline float AimBehaviorSmoothInput(int /*behavior*/, float scalePercent, float runtimeScale = 1.0f)
    {
        const float scale = std::isfinite(scalePercent) ? std::clamp(scalePercent, 0.0f, 300.0f) : 100.0f;
        const float extraScale = std::isfinite(runtimeScale) ? std::clamp(runtimeScale, 0.0f, 2.0f) : 1.0f;
        return (scale / 100.0f) * extraScale;
    }

    // ---- Hero-specific legacy INI migration flags ----
    inline bool GenjiBlade       = false;
    inline bool AutoShiftGenji   = false;

    // ---- Shoot / fire (legacy compat state; unused at runtime unless noted) ----
    inline bool  AutoShoot  = false;
    inline bool  shooted    = false;
    inline bool  shooted2   = false;
    inline int   lasttime   = 0;
    inline float lasthealth = 0.f;
    inline bool  skilled    = false;
    inline int   slasttime  = 0;
    inline bool  sskilled   = false;
    inline bool  reloading  = false;

    // ---- Legacy compat runtime fields (unused at runtime; preserved for offline test harnesses) ----
    inline int  Qstarttime  = 0;
    inline int  Qtime       = 0;
    inline int  lastenemy   = -1;

    inline bool doingdelay      = false;
    inline int  timebeforedelay = 0;

    inline bool AntiAFK        = false;
    inline bool secondaim   = false;

    // ---- ESP toggles ----
    inline bool draw_info       = true;
    inline bool drawbattletag   = false;
    inline bool drawhealth      = false;
    inline bool healthbar       = false;
    inline bool healthbar2      = false;
    inline bool dist            = true;
    inline float visualMaxDist  = 100.f;
    inline bool name            = false;
    inline bool ult             = true;
    inline bool gameOutlines    = false;
    inline bool gameOutlineVisibleOnly = false;
    inline bool gameOutlineRainbow = false;
    inline bool gameOutlineTargetColor = true;
    inline bool draw_skel       = false;
    inline bool draw_avatar     = true;
    inline bool draw_hitbox     = false;
    inline bool skillinfo       = false;
    inline bool showOverlayInfo = true;
    inline bool showSlotStatus = true;
    // The legacy "ult" key now enables the complete hero status widget.
    inline int heroStatusStyle = 1; // 0=ED compact, 1=custom portrait/skills/ring
    inline float radarPosX = 1.0f;
    inline float radarPosY = 1.0f;
    inline float radarScale = 1.3f;
    inline float slotPosX = 0.0f;
    inline float slotPosY = 0.5f;
    inline float heroStatusPosX = 0.12f;
    inline float heroStatusPosY = 0.0f;
    inline float heroStatusScale = 0.7f;
    // Ultimate roster team filter: 0=All, 1=Enemy, 2=Ally.
    inline int ultimateRosterFilter = 1;
    inline bool radar           = false;
    inline bool radarline       = false;
    inline bool drawline        = false;
    inline bool draw_fov        = false;
    inline bool drawTrackingDeadzones = false;
    inline bool draw_hp_pack    = false;
    inline bool crosscircle     = false;
    inline bool eyeray          = false;
    inline bool boxPerfMode     = false;
    inline bool boxPerfFastRect = true;

    // Legacy compat shim (not persisted, unused at runtime).
    extern bool manualsave;

    // ---- Outline colours (float4, 0-1 range) ----
    inline ImVec4 enargb        = ImVec4(1.f, 0.f, 0.f, 1.f);
    inline ImVec4 invisnenargb  = ImVec4(1.f, 1.f, 1.f, 1.f);
    inline ImVec4 targetargb    = ImVec4(1.f, 1.f, 0.f, 1.f);
    inline ImVec4 outlineTargetColor = ImVec4(1.f, 1.f, 0.f, 1.f);
    inline ImVec4 allyargb      = ImVec4(0.f, 0.f, 1.f, 0.f);

    // ---- Box/fov colours ----
    inline ImVec4 EnemyCol   = ImVec4(1.f, 0.f, 0.f, 0.f);
    inline ImVec4 fovcol     = ImVec4(1.f, 1.f, 1.f, 1.f);

    enum class FovRingSlotKind : int {
        Aim = 0
    };

    struct FovRingSlotStyle {
        bool visible = true;
        ImVec4 color = ImVec4(1.0f, 1.0f, 1.0f, 0.75f);
        float thickness = 1.5f;
        int lineStyle = 0; // 0=solid, 1=dashed
        bool showLabel = false;
    };

    inline ImVec4 DefaultFovRingColor(FovRingSlotKind kind, int slotIndex)
    {
        (void)kind;
        constexpr float palette[][3] = {
            { 1.00f, 0.92f, 0.20f },
            { 0.15f, 0.78f, 1.00f },
            { 1.00f, 0.38f, 0.74f },
            { 0.35f, 1.00f, 0.55f },
            { 1.00f, 0.56f, 0.22f },
            { 0.62f, 0.54f, 1.00f },
            { 0.24f, 0.92f, 0.82f },
            { 1.00f, 0.28f, 0.28f },
            { 0.76f, 1.00f, 0.26f },
            { 0.30f, 0.48f, 1.00f },
            { 1.00f, 0.72f, 0.90f },
            { 0.62f, 1.00f, 0.34f }
        };
        constexpr int paletteCount = static_cast<int>(sizeof(palette) / sizeof(palette[0]));
        const int paletteIndex = std::clamp(slotIndex, 0, kMaxHeroPresetSlots - 1) % paletteCount;
        const int shiftedIndex = paletteIndex;
        return ImVec4(
            palette[shiftedIndex][0],
            palette[shiftedIndex][1],
            palette[shiftedIndex][2],
            0.78f);
    }

    inline FovRingSlotStyle DefaultFovRingStyle(FovRingSlotKind kind, int slotIndex)
    {
        FovRingSlotStyle style{};
        style.visible = true;
        style.color = DefaultFovRingColor(kind, slotIndex);
        style.thickness = 1.5f;
        style.lineStyle = 0;
        style.showLabel = false;
        return style;
    }

    inline std::array<FovRingSlotStyle, kMaxHeroPresetSlots> MakeDefaultFovRingStyles(FovRingSlotKind kind)
    {
        std::array<FovRingSlotStyle, kMaxHeroPresetSlots> styles{};
        for (int slotIndex = 0; slotIndex < kMaxHeroPresetSlots; ++slotIndex)
            styles[static_cast<size_t>(slotIndex)] = DefaultFovRingStyle(kind, slotIndex);
        return styles;
    }

    inline FovRingSlotStyle ClampFovRingStyle(FovRingSlotStyle style, FovRingSlotKind kind, int slotIndex)
    {
        const FovRingSlotStyle fallback = DefaultFovRingStyle(kind, slotIndex);
        auto clampChannel = [](float value, float fallbackValue) {
            return std::clamp(std::isfinite(value) ? value : fallbackValue, 0.0f, 1.0f);
        };
        style.color.x = clampChannel(style.color.x, fallback.color.x);
        style.color.y = clampChannel(style.color.y, fallback.color.y);
        style.color.z = clampChannel(style.color.z, fallback.color.z);
        style.color.w = clampChannel(style.color.w, fallback.color.w);
        style.thickness = std::clamp(std::isfinite(style.thickness) ? style.thickness : fallback.thickness,
                                     0.5f,
                                     6.0f);
        style.lineStyle = std::clamp(style.lineStyle, 0, 1);
        return style;
    }

    inline std::array<FovRingSlotStyle, kMaxHeroPresetSlots> aimFovRingStyles =
        MakeDefaultFovRingStyles(FovRingSlotKind::Aim);

    inline FovRingSlotStyle& FovRingStyleFor(FovRingSlotKind kind, int slotIndex)
    {
        const int clampedSlot = std::clamp(slotIndex, 0, kMaxHeroPresetSlots - 1);
        (void)kind;
        return aimFovRingStyles[static_cast<size_t>(clampedSlot)];
    }

    // ---- Targeting state ----
    inline int  Targetenemyi    = -1;
    inline int  Targetenemyifov = -1;
    inline float health         = 0.f;

    // ---- Game state ----
    inline int  lastheroid   = -2;
    inline std::atomic<bool> Menu{ true };
    inline std::string nowhero = "Unknown";

    // Existing configuration names remain aliases to the owning settings model.
    inline auto& catBoxIp = V2::Output::DeviceSettings::CatBox().ip;
    inline int& catBoxPort = V2::Output::DeviceSettings::CatBox().commandPort;
    inline auto& catBoxUuid = V2::Output::DeviceSettings::CatBox().uuid;
    inline int& catBoxMonitorPort = V2::Output::DeviceSettings::CatBox().monitorPort;
    inline auto& dhzBoxIp = V2::Output::DeviceSettings::DhzBox().ip;
    inline int& dhzBoxPort = V2::Output::DeviceSettings::DhzBox().commandPort;
    inline int& dhzBoxRandomShift = V2::Output::DeviceSettings::DhzBox().randomShift;
    inline int& dhzBoxMonitorPort = V2::Output::DeviceSettings::DhzBox().monitorPort;

    inline bool& outputEnabled = V2::Output::DeviceSettings::Selection().enabled;
    inline bool& outputAutoDetect = V2::Output::DeviceSettings::Selection().autoDetect;
    inline int& outputDeviceType = V2::Output::DeviceSettings::Selection().legacyDeviceId;
    inline auto& outputIp = V2::Output::DeviceSettings::Network().ip;
    inline int& outputPort = V2::Output::DeviceSettings::Network().commandPort;
    inline int& outputMonitorPort = V2::Output::DeviceSettings::Network().monitorPort;
    inline bool& outputMonitorPortManualOverride = V2::Output::DeviceSettings::Network().manualMonitorPort;
    inline auto& outputMac = V2::Output::DeviceSettings::Network().mac;
    inline auto& outputComPort = V2::Output::DeviceSettings::Serial().port;
    inline auto& outputSerialInstanceId = V2::Output::DeviceSettings::Serial().instanceId;

    using OutputDeviceProfile = V2::Output::ProfileConfig::Profile;
    // Unlocked variants require Config::mutex. The legacy output fields remain
    // a projection of the currently selected family's saved parameters.
    void SynchronizeOutputDeviceProfileUnlocked();
    void SelectOutputDeviceProfileUnlocked(int id);
    void SelectOutputDeviceProfile(int id);
    OutputDeviceProfile GetOutputDeviceProfileUnlocked(int id);
    OutputDeviceProfile GetOutputDeviceProfile(int id);
    bool SetOutputDeviceProfileUnlocked(int id, const OutputDeviceProfile& profile);
    bool SetOutputDeviceProfile(int id, const OutputDeviceProfile& profile);
    inline float outputCountsPerRadian = 100.0f;       // KMBox relative mouse counts needed for one radian at the reference game sens
    inline float gameMouseSensitivity = 15.0f;        // manual/effective current in-game sensitivity used for scaling
    inline float referenceGameSensitivity = 15.0f;    // game sens used when counts-per-radian was measured
    inline bool  autoScaleByGameSensitivity = false;  // scale counts by reference/current game sensitivity
    inline bool  autoReadGameMouseSensitivity = false; // read current game sens from DMA when available
    inline bool  autoScopedZoomCompensation = true;    // compensate counts/rad by 100/scopedRelativeSensitivityPercent when scoped
    inline float scopedRelativeSensitivityPercent = 37.89f; // in-game relative aim sensitivity while zoomed (10-100%)
    inline float detectedGameMouseSensitivity = 0.0f;  // runtime-only DMA-read current game sens
    inline bool  gameMouseSensitivityAutoDetected = false;
    inline float& outputAimSensitivity = outputCountsPerRadian;     // legacy config/code alias
    inline float& sensReference = referenceGameSensitivity;       // legacy config/code alias
    inline bool&  autoSyncSensitivity = autoScaleByGameSensitivity; // legacy config/code alias
    inline float hostMouseDpi = 1600.0f;       // manual/effective host mouse DPI fallback
    inline float detectedHostMouseDpi = 0.0f;  // runtime-only automatic detection result
    inline bool  hostMouseDpiAutoDetected = false;
    inline int   outputInputDelayMs = 0;
    inline bool outputDebugLog = false;
    inline std::atomic<bool> outputSuppressOutputWhileMenuOpen{ false };
    inline constexpr int kOutputSuppressedStatus = -9010;

    inline bool OutputSuppressedByMenu()
    {
        return
            outputSuppressOutputWhileMenuOpen.load(std::memory_order_acquire) &&
            Menu.load(std::memory_order_acquire);
    }

    inline int RecommendedOutputMonitorPort(int commandPort)
    {
        return V2::Output::KmBoxNetConfig::RecommendedMonitorPort(commandPort);
    }

    inline bool IsValidOutputUdpPort(int port)
    {
        return V2::Output::DeviceSettings::IsValidUdpPort(port);
    }

    inline int EffectiveOutputMonitorPort()
    {
        return V2::Output::KmBoxNetConfig::EffectiveMonitorPort(
            V2::Output::DeviceSettings::Network());
    }

    // ---- Diagnostics / Dry-run ----
    inline bool aimDryRun = false;              // Dry-run mode: log everything, don't move cursor
    inline bool aimVerboseLog = false;          // Extra verbose per-tick logging
    // CLI-only override: persistence writes the loaded preference, not this
    // session's effective logging value (including automatic UI saves).
    inline bool aimVerboseLogSessionOverride = false;
    inline bool aimVerboseLogPersistedPreference = false;
    inline int aimDryRunLogIntervalMs = 100;    // Min interval between dry-run log lines (avoid spam)

    // ---- Sensitivity auto-calibration ----
    inline std::atomic<bool> calibrationInProgress{ false };
    inline float calibratedCountsPerRadian = 0.0f;       // 0 = not calibrated, use manual outputCountsPerRadian
    inline float calibratedPitchCountsPerRadian = 0.0f;  // Separate pitch calibration if >5% different from yaw
    inline float& calibratedPixelsPerRadian = calibratedCountsPerRadian;           // legacy alias
    inline float& calibratedPixelsPerRadianPitch = calibratedPitchCountsPerRadian; // legacy alias
    inline int calibrationMovePixels = 200;          // KMBox relative counts to send for calibration
    inline int calibrationStabilityWaitMs = 50;      // Wait time before/after move for stable read
    inline int calibrationSampleCount = 3;           // Number of calibration samples to average

    // Leaf mutex protecting calibration/sensitivity conversion fields; never acquire Config::mutex while held.
    inline std::mutex outputCalibrationMutex;

    struct OutputConversionSnapshot {
        float baseYaw = 100.0f;
        float basePitch = 100.0f;
        float sensitivityScale = 1.0f;
        float yawCountsPerRadian = 100.0f;
        float pitchCountsPerRadian = 100.0f;
        float effectiveGameSensitivity = 15.0f;
        float manualGameSensitivity = 15.0f;
        float detectedGameSensitivity = 0.0f;
        float referenceGameSensitivity = 15.0f;
        bool autoReadGameMouseSensitivity = false;
        bool gameMouseSensitivityAutoDetected = false;
        bool autoScaleByGameSensitivity = false;
        bool autoScopedZoomCompensation = true;
        float scopedRelativeSensitivityPercent = 37.89f;
        float scopedCountsMultiplier = 100.0f / 37.89f;
    };

    inline OutputConversionSnapshot ReadOutputConversionSnapshot()
    {
        std::lock_guard<std::mutex> lock(outputCalibrationMutex);
        OutputConversionSnapshot snapshot;
        snapshot.baseYaw = calibratedCountsPerRadian > 0.0f
            ? std::clamp(calibratedCountsPerRadian, 0.1f, 20000.0f)
            : std::clamp(outputCountsPerRadian, 0.1f, 20000.0f);
        snapshot.basePitch = calibratedPitchCountsPerRadian > 0.0f
            ? std::clamp(calibratedPitchCountsPerRadian, 0.1f, 20000.0f)
            : snapshot.baseYaw;
        snapshot.manualGameSensitivity = gameMouseSensitivity;
        snapshot.detectedGameSensitivity = detectedGameMouseSensitivity;
        snapshot.referenceGameSensitivity = referenceGameSensitivity;
        snapshot.autoReadGameMouseSensitivity = autoReadGameMouseSensitivity;
        snapshot.gameMouseSensitivityAutoDetected = gameMouseSensitivityAutoDetected;
        snapshot.autoScaleByGameSensitivity = autoScaleByGameSensitivity;
        snapshot.autoScopedZoomCompensation = autoScopedZoomCompensation;
        snapshot.scopedRelativeSensitivityPercent =
            std::isfinite(scopedRelativeSensitivityPercent)
                ? std::clamp(scopedRelativeSensitivityPercent, 10.0f, 100.0f)
                : 37.89f;
        snapshot.scopedCountsMultiplier = 100.0f / snapshot.scopedRelativeSensitivityPercent;
        snapshot.effectiveGameSensitivity =
            (autoReadGameMouseSensitivity &&
             gameMouseSensitivityAutoDetected &&
             std::isfinite(detectedGameMouseSensitivity) &&
             detectedGameMouseSensitivity > 0.0f)
                ? detectedGameMouseSensitivity
                : gameMouseSensitivity;
        if (autoScaleByGameSensitivity &&
            std::isfinite(snapshot.effectiveGameSensitivity) &&
            std::isfinite(referenceGameSensitivity) &&
            snapshot.effectiveGameSensitivity > 0.0f &&
            referenceGameSensitivity > 0.0f) {
            snapshot.sensitivityScale = referenceGameSensitivity / snapshot.effectiveGameSensitivity;
        }
        snapshot.yawCountsPerRadian = snapshot.baseYaw * snapshot.sensitivityScale;
        snapshot.pitchCountsPerRadian = snapshot.basePitch * snapshot.sensitivityScale;
        return snapshot;
    }

    inline void SetAutoDetectedGameMouseSensitivity(float sensitivity, bool detected)
    {
        std::lock_guard<std::mutex> lock(outputCalibrationMutex);
        if (detected && std::isfinite(sensitivity) && sensitivity >= 0.01f && sensitivity <= 100.0f) {
            detectedGameMouseSensitivity = sensitivity;
            gameMouseSensitivityAutoDetected = true;
        } else {
            detectedGameMouseSensitivity = 0.0f;
            gameMouseSensitivityAutoDetected = false;
        }
    }

    inline void SetManualGameMouseSensitivity(float sensitivity)
    {
        if (!std::isfinite(sensitivity))
            return;
        std::lock_guard<std::mutex> lock(outputCalibrationMutex);
        gameMouseSensitivity = std::clamp(sensitivity, 0.01f, 100.0f);
    }

    inline void SetReferenceGameSensitivity(float sensitivity)
    {
        if (!std::isfinite(sensitivity))
            return;
        std::lock_guard<std::mutex> lock(outputCalibrationMutex);
        referenceGameSensitivity = std::clamp(sensitivity, 0.01f, 100.0f);
    }

    inline void SetAutoReadGameMouseSensitivity(bool enabled)
    {
        std::lock_guard<std::mutex> lock(outputCalibrationMutex);
        autoReadGameMouseSensitivity = enabled;
        if (!enabled) {
            detectedGameMouseSensitivity = 0.0f;
            gameMouseSensitivityAutoDetected = false;
        }
    }

    inline void SetAutoScaleByGameSensitivity(bool enabled)
    {
        std::lock_guard<std::mutex> lock(outputCalibrationMutex);
        autoScaleByGameSensitivity = enabled;
    }

    inline void SetAutoScopedZoomCompensation(bool enabled)
    {
        std::lock_guard<std::mutex> lock(outputCalibrationMutex);
        autoScopedZoomCompensation = enabled;
    }

    inline void SetScopedRelativeSensitivityPercent(float percent)
    {
        if (!std::isfinite(percent))
            return;
        std::lock_guard<std::mutex> lock(outputCalibrationMutex);
        scopedRelativeSensitivityPercent = std::clamp(percent, 10.0f, 100.0f);
    }

    inline float OutputBaseCountsPerRadian()
    {
        return ReadOutputConversionSnapshot().baseYaw;
    }

    inline void CommitCalibratedCountsPerRadian(
        float yaw,
        float pitch,
        float referenceSensitivity,
        bool calibrateBothAxes = true)
    {
        if (!std::isfinite(yaw) || yaw <= 0.0f)
            return;
        const float clampedYaw = std::clamp(yaw, 0.1f, 20000.0f);
        const float clampedPitch =
            (calibrateBothAxes && std::isfinite(pitch) && pitch > 0.0f &&
             std::fabs(pitch - yaw) / yaw > 0.05f)
                ? std::clamp(pitch, 0.1f, 20000.0f)
                : 0.0f;
        std::lock_guard<std::mutex> lock(outputCalibrationMutex);
        outputCountsPerRadian = clampedYaw;
        calibratedCountsPerRadian = clampedYaw;
        calibratedPitchCountsPerRadian = clampedPitch;
        if (std::isfinite(referenceSensitivity) && referenceSensitivity > 0.0f)
            referenceGameSensitivity = std::clamp(referenceSensitivity, 0.01f, 100.0f);
    }

    inline void ApplyManualBaseCountsPerRadian(float value)
    {
        if (!std::isfinite(value))
            return;
        const float clamped = std::clamp(value, 0.1f, 20000.0f);
        std::lock_guard<std::mutex> lock(outputCalibrationMutex);
        outputCountsPerRadian = clamped;
        calibratedCountsPerRadian = 0.0f;
        calibratedPitchCountsPerRadian = 0.0f;
    }

    inline float OutputPitchBaseCountsPerRadian()
    {
        return ReadOutputConversionSnapshot().basePitch;
    }

    inline float OutputGameSensitivityScale()
    {
        return ReadOutputConversionSnapshot().sensitivityScale;
    }

    inline float EffectiveGameMouseSensitivity()
    {
        return ReadOutputConversionSnapshot().effectiveGameSensitivity;
    }

    inline float OutputYawCountsPerRadian()
    {
        return ReadOutputConversionSnapshot().yawCountsPerRadian;
    }

    inline float OutputPitchCountsPerRadian()
    {
        return ReadOutputConversionSnapshot().pitchCountsPerRadian;
    }

    // ---- Per-hero aim/trigger presets ----
    struct TriggerPreset {
        // This flag belongs to the global trigger preset. Hero trigger slots
        // use HeroSlotPreset::enabled; their nested copy is ignored on load
        // and omitted on save.
        bool enabled = false;
        int action = 0;          // 0=Primary, 1=Secondary, 2=Scoped, 3=Unscoped, 4-6=Abilities, 7=Ultimate
        int mode = 0;            // 0=Hold, 1=Toggle, 2=Always
        int key = 1;             // key index (reuses activation key VK list; None maps to VK 0)
        float shotInterval = 0.0f;
        bool chargeAware = false;
        float minCharge = 30.0f;
        float maxCharge = 100.0f;
        bool disableWhileReloading = false;
        bool ignoreInvisible = true;
        TriggerBoneMask boneMask = kDefaultTriggerBoneMask;
        bool drawHitbox = false;
        // Pure Trigger timing, confirmed-shot release, Head-Intent Defer & sweep gate.
        float delayMinMs = 0.0f;
        float delayMaxMs = 0.0f;
        float clickHoldMaxMs = 36.0f;
        bool releaseOnShotConfirmed = true;
        bool headIntentDeferEnabled = true;
        float headIntentMaxWaitMs = 40.0f;
        bool maxSweepSpeedGateEnabled = true;
        float maxSweepSpeedDegPerSec = 450.0f;
    };

    // ---- Peer module: Ghost (1kHz passive sensitivity compression / aim slowdown) ----
    struct GhostPreset {
        bool enabled = false;
        int mode = 0;                        // 0=Hold, 1=Toggle, 2=Always
        int key = 1;                         // reuses AimActivationIndex (None=none when Always)
        float minYawGain = 0.55f;            // [0.20, 1.00]
        float minPitchGain = 0.70f;          // [0.20, 1.00]
        float innerRadiusScale = 1.0f;       // [0.50, 1.50] * hitbox capsule radius
        float outerRadiusScale = 2.2f;       // [1.20, 4.00] * hitbox capsule radius (> inner + 0.2)
        float gainSmoothEnterMs = 12.0f;     // [2, 60] ms scalar gain enter half-life
        float gainSmoothExitMs = 25.0f;      // [5, 100] ms scalar gain exit half-life
        float escapeSpeedStartDeg = 260.0f;  // [0=Off, 80..900] deg/s
        float escapeSpeedFullDeg = 460.0f;   // [escapeStart+40 .. 1200] deg/s
        float lowSpeedReleaseGain = 0.85f;   // 0=Off; [0.50..1.00] micro-adjust release inside hitbox
        float lowSpeedCutoffDeg = 22.0f;     // [5..80] deg/s speed cutoff for micro-adjust release
        float exitDirectionGain = 0.0f;      // 0=isotropic; [0.50..1.00] release floor when pulling away
        TriggerBoneMask boneMask = kTriggerBoneHead | kTriggerBoneNeck | kTriggerBoneChest;
        int targetTeam = 0;                  // 0=Enemy, 1=Ally, 2=Both
        bool ignoreInvisible = true;
        bool requireTargetable = false;
        float maxDistance = 100.0f;          // [5, 250] m
        float detectionScale = 100.0f;       // [50, 200] %
        bool operator==(const GhostPreset&) const = default;
    };

    constexpr bool ShouldBlockTriggerForReload(bool disableWhileReloading,
                                               bool reloading)
    {
        return disableWhileReloading && reloading;
    }

    struct HeroPreset : AimBehaviorTuning {
        int releaseConfigVersion = 1;
        // Strong reference to the shared OW::Remake::BehaviorPreset library.
        OW::Remake::BehaviorPresetRef behaviorRef{};
        // Tracking activation charge gate (0 = disabled; fallback ms = 0 means no timeout fallback).
        float trackingMinCharge = 0.0f;
        float trackingChargeFallbackMs = 0.0f;
        AimPlan::Plan aimPlan{};
        float fov = kDefaultFovDeg; // angular separation from current view direction, in degrees
        int fovMode = kFovModeFixed; // 0=fixed fov, 1=dynamic preset by distance
        int dynamicFovPresetId = -1;
        int bone = kAimBoneHead;  // aim-bone choice: 0=chest, 1=head, 2=neck
        bool autoBone = false;    // true = choose closest visible skeleton bone at runtime
        SkeletonBoneMask aimBoneMask = kDefaultAimBoneMask;
        int boneSelectionMode = 2;
        int preferredBone = kAimBoneChest;
        int aimPriority = static_cast<int>(AimPriority::HeadOnly);
        int hitAcceptance = static_cast<int>(HitAcceptance::SelectedOnly);
        int barrierPolicy = static_cast<int>(BarrierPolicy::IgnoreBarrier);
        int roleUtilityMode = static_cast<int>(RoleUtilityMode::Auto);
        float hitbox = kDefaultHitboxScalePercent; // percentage of resolved bone+projectile window
        int aimMode = 0;         // 0=Tracking, 1=Flick (projected from resolved behaviorRef)
        int aimBehavior = kAimBehaviorTracking; // projected from resolved behaviorRef
        int key = 1;             // aim activation key index (reuses activation key VK list)
        bool requireActionHeld = false; // legacy compatibility projection; no longer an activation gate
        bool prediction = true; // legacy compatibility projection; prediction is always enabled
        int predictionMode = 0;   // legacy compatibility, normalized to Auto
        int predictionAlgorithm = static_cast<int>(OW::PredictionAlgorithm::BallisticIntercept);
        bool predictFovEntry = false;
        float fovEntryPredictionMs = 60.0f;
        float fovEntryMaxOutsideDeg = 1.5f;
        float maxHeadDistance = 100.0f;
        float stickiness = 100.0f;
        int priority = 0;        // 0=FOV, 1=HP, 2=Distance
        int allyKey = OW::Labels::kAimActivationKeyNoneIndex;
        float allyHealthMaxPercent = 100.0f;
        SkeletonBoneMask allyBoneMask = kDefaultAimBoneMask;
        bool ignoreSombraStealth = false;
        bool requireTargetable = false;
        int targetTeam = 0;      // 0=Enemies, 1=Allies, 2=All
        bool ignoreInvisible = true;
        bool contourEnabled = false;
        int traceCondition = 0;   // 0=Strict, 1=Relaxed, 2=Off
        int unlockCondition = 0;  // 0=Anytime, 1=On Release, 2=Never
        float lockTime = 20.0f;
        float maxDistance = 100.0f;
        float minDistance = 0.0f;
        // 0 means unlimited. This is a Basic hard eligibility gate.
        float maxTargetSpeedMps = 0.0f;
        TriggerPreset trigger{};
    };

    // Synchronize runtime projection fields of HeroPreset from its strong-referenced BehaviorPreset.
    inline void ProjectBehaviorPresetToHeroPreset(HeroPreset& p) {
        OW::Remake::NormalizeBehaviorPresetRef(p.behaviorRef);
        const OW::Remake::BehaviorPreset resolved = ResolveBehaviorPreset(p.behaviorRef);
        const AimBehaviorTuning tuning = BehaviorTuningFromPreset(resolved);
        static_cast<AimBehaviorTuning&>(p) = tuning;
        p.aimBehavior = OW::Remake::LegacyBehaviorIndexFromKind(resolved.behavior);
        p.aimMode = IsTrackingBehavior(p.aimBehavior) ? 0 : 1;
        p.aimPlan.motion = resolved.motionParams;
    }

    inline float ResolveHeroPresetFovForDistance(const HeroPreset& preset, float distanceM)
    {
        ScopedConfigRead configRead;
        const float fallback = ClampFovDeg(preset.fov);
        if (ClampFovMode(preset.fovMode) != kFovModeDynamicPreset)
            return fallback;
        const DynamicFovPreset* dynamicPreset = FindDynamicFovPreset(preset.dynamicFovPresetId);
        if (!dynamicPreset)
            return fallback;
        return EvaluateDynamicFovPreset(*dynamicPreset, distanceM, fallback);
    }

    inline float ResolveRuntimeHeroPresetFovForDistance(const HeroPreset& preset, float distanceM)
    {
        ScopedConfigRead configRead;
        const float fallback = ClampFovDeg(preset.fov);
        if (View_autoscalefov())
            return fallback;
        return ResolveHeroPresetFovForDistance(preset, distanceM);
    }

    enum class AimScopeRequirement : int {
        All = 0,
        ScopedOnly = 1,
    };

    inline AimScopeRequirement NormalizeAimScopeRequirement(int value)
    {
        return value == static_cast<int>(AimScopeRequirement::ScopedOnly)
            ? AimScopeRequirement::ScopedOnly
            : AimScopeRequirement::All;
    }

    inline const char* AimScopeRequirementName(AimScopeRequirement requirement)
    {
        return NormalizeAimScopeRequirement(static_cast<int>(requirement)) ==
                AimScopeRequirement::ScopedOnly
            ? "ScopedOnly"
            : "All";
    }

    inline bool AimScopeRequirementMatches(AimScopeRequirement requirement, bool rmbHeld)
    {
        return NormalizeAimScopeRequirement(static_cast<int>(requirement)) ==
                AimScopeRequirement::All ||
            rmbHeld;
    }

    // Higher values win. Activation-key setting 0 is RMB; explicit scoped
    // hotkeys must outrank the RMB-bound scoped tracking baseline.
    inline int AimScopePressedSelectionPriority(AimScopeRequirement requirement,
                                                bool rmbHeld,
                                                int activationKeySetting)
    {
        requirement = NormalizeAimScopeRequirement(static_cast<int>(requirement));
        if (!AimScopeRequirementMatches(requirement, rmbHeld))
            return -1;
        if (requirement == AimScopeRequirement::ScopedOnly)
            return activationKeySetting == 0 ? 2 : 3;
        return 1;
    }

    inline int AimScopeFallbackSelectionPriority(AimScopeRequirement requirement,
                                                 bool rmbHeld)
    {
        requirement = NormalizeAimScopeRequirement(static_cast<int>(requirement));
        if (!AimScopeRequirementMatches(requirement, rmbHeld))
            return -1;
        return requirement == AimScopeRequirement::ScopedOnly ? 1 : 0;
    }

    struct HeroSlotPreset {
        uint64_t stableId = 0; // 持久身份；显示编号和数组位置不是身份。
        std::string name = "Preset";
        bool present = false;
        bool enabled = false;
        AimScopeRequirement scopeRequirement = AimScopeRequirement::All;
        HeroPreset preset{};
    };

    enum class HeroSkillInputChannel : int {
        Primary = 0,
        Secondary = 1
    };

    inline constexpr int kMaxHeroSkillSequenceSteps = 64;

    struct HeroSkillSequenceStep {
        int buttonMask = 1;   // bit0=left, bit1=right, bit2=middle
        int durationMs = 0;
        float speedScale = 1.0f;
        int jitterMs = 0;
    };

    struct HeroSkillTrackingParams {
        float fov = 0.0f;
        int bone = kAimBoneChest;
        float hitbox = 0.0f;     // percentage of resolved bone+projectile window; 0 disables the gate
        OW::Remake::BehaviorPresetRef behaviorRef{ OW::Remake::kBuiltInPresetSkillProjectile };
    };

    enum AutoMeleeHealthMode { kMeleeAnyHealth = 0, kMeleeHealthPercent = 1, kMeleeHealthAbsolute = 2 };
    enum ZaryaAmmoSource { kZaryaAmmoLeftHoldEstimate = 0, kZaryaAmmoHudRecognition = 1, kZaryaAmmoDmaMemory = 2 };
    enum PunchStateSource { kPunchStateInferred = 0, kPunchStateDirect = 1 };
    enum BlinkTurnMode { kBlinkTurnTargetReacquire = 0, kBlinkTurnFixed180 = 1 };

    struct HeroSkillSettings {
        bool enabled = false;
        int key = 0;
        float healthThreshold = 50.0f;
        float enemyHealthThreshold = 50.0f;
        float allyHealthThreshold = 50.0f;
        float distance = 30.0f;
        int mode = 0;
        float cooldown = 0.0f;
        bool cooldownGuard = true;
        // V2 skill prediction is always part of the runtime target-point
        // pipeline.  Keep the field for loading older profiles and for the
        // JSON compatibility projection, but do not expose it as a runtime
        // enable/disable switch.
        bool prediction = true;
        int predictionAlgorithm = static_cast<int>(OW::PredictionAlgorithm::BallisticIntercept);
        int minTargets = 1;
        float radius = 0.0f;
        float meleeRadius = 0.35f; // extra world-space tolerance around every melee bone
        int meleeHealthMode = kMeleeHealthAbsolute; // Missing legacy field preserves the HP threshold.
        float meleeHealthPercent = 50.0f;
        std::vector<HeroSkillSequenceStep> sequenceSteps{};
        HeroSkillTrackingParams tracking{};
        bool sequencePhaseAwareTracking = false;
        float sequencePostFirePauseMs = 35.0f;
        float sequenceRecoveryMs = 90.0f;
        float sequencePostFireYawScale = 0.35f;
        float sequencePostFirePitchScale = 0.0f;
        float sequencePreFireBoostWindowMs = 45.0f;
        float sequencePreFireBoostScale = 1.35f;
        int pitchDownDurationMs = 45;
        float pitchDownDurationJitter = 10.0f;
        float pitchDownTargetAngle = 90.0f;
        float pitchUpOffsetJitter = 1.5f;
        int fireDelayMs = 50;
        int jumpKeyCode = VK_SPACE;
        bool ammoGuard = false;
        int ammoGuardReserve = 1;
        int skillKey = -1; // Legacy storage only; runtime output uses hero action mapping.
        int runtimeOutputVk = 0; // Resolved per execution, never serialized.
        int runtimeJumpVk = VK_SPACE;
        float projectileSpeed = 0.0f;
        float projectileRadius = 0.0f;
        bool projectileGravity = false;
        float preFireDelayMs = 0.0f; // skill wind-up added to lead prediction
        int targetPriority = 0; // 0 angular error, 1 health percentage, 2 distance
        float assistanceDelayMs = 0.0f; // wait before aim assistance, separate from projectile wind-up
        bool drawSkillFov = false;
        ImVec4 skillFovColor{0.80f, 0.35f, 0.45f, 0.85f};
        float maxAimTimeMs = 650.0f; // 0 disables the acquisition-session timeout
        float punchMaxHeightAbove = 2.0f;
        float punchMaxHeightBelow = 2.0f;
        float punchFullChargeMs = 1000.0f;
        float punchMaxHoldMs = 2000.0f; // estimated total hold until automatic release; calibrate in game
        float punchReleaseLeadMs = 80.0f;
        int punchStateSource = kPunchStateInferred;
        bool healthTriggerEnabled = true;
        bool threatTriggerEnabled = true;
        int normalThreatMask = 15;
        bool requireVisible = true;
        bool allowInvisibleSombra = false;
        int targetRoleMask = 7; // 1 damage, 2 tank, 4 support; unknown roles pass only with all selected.
        bool pauseAim = true;
        bool pauseTrigger = true;
        bool pauseSkills = true;
        bool automaticAim = true;
        int moveForwardMs = 300;
        int jumpLeadMs = 50;
        int projectileThreatMask = 3; // 1 Ana grenade, 2 Bastion grenade; separate from active-cast threats.
        bool projectileThreatEnabled = false;
        int zaryaAmmoSource = kZaryaAmmoLeftHoldEstimate;
        int zaryaAmmoThreshold = 6;
        int zaryaAmmoJitter = 2;
        int blinkTurnMode = kBlinkTurnTargetReacquire; // 0 = Target Reacquire, 1 = Fixed 180 deg Yaw Flip
        int blinkTurnDelayMs = 90;                     // 0..250 ms post-blink settle delay (early-triggers on >= 4m jump)
        int blinkTurnWindowMs = 240;                   // 60..500 ms bounded turn execution window
        bool blinkTurnInstantSnap = true;              // true = directSnap fast turn, false = preset rule planner
    };

    using HeroSkillPresetStore = std::unordered_map<uint64_t, std::unordered_map<std::string, HeroSkillSettings>>;
    using HeroGhostPresetStore = std::unordered_map<uint64_t, GhostPreset>;

    inline std::unordered_map<uint64_t, std::array<HeroSlotPreset, kMaxHeroPresetSlots>> heroAimPresets;
    inline decltype(heroAimPresets)& View_heroAimPresets();
    inline const decltype(heroAimPresets)& Read_heroAimPresets();
    inline std::unordered_map<uint64_t, std::array<HeroSlotPreset, kMaxHeroPresetSlots>> heroTriggerPresets;
    inline decltype(heroTriggerPresets)& View_heroTriggerPresets();
    inline const decltype(heroTriggerPresets)& Read_heroTriggerPresets();
    inline HeroSkillPresetStore heroSkillPresets;
    inline HeroGhostPresetStore heroGhostPresets;
    inline GhostPreset systemGhostPreset{};
    using PredictionProfileStore = std::unordered_map<std::string, PredictionProfile>;
    // Shared by Aim, Trigger and Hero Skill prediction consumers.  Access is
    // serialized in WeaponSpec.cpp so runtime reads receive a complete copy.
    inline PredictionProfileStore predictionProfiles;
    inline std::mutex predictionProfilesMutex;
    inline float instantHitDefaultRadius = kDefaultInstantHitRadius; // guarded by predictionProfilesMutex
    inline std::atomic<std::uint64_t> predictionProfilesVersion{0};

    // UI-only placeholders for heroes not present in the current local eHero enum.
    inline constexpr uint64_t HERO_PRESET_FREJA  = 0xFFFFFFFFFFFF0001ull;
    inline constexpr uint64_t HERO_PRESET_HAZARD = 0xFFFFFFFFFFFF0002ull;
    inline constexpr uint64_t HERO_PRESET_JUNO   = 0xFFFFFFFFFFFF0003ull;

    // ---- Target-machine display fallback ----
    // Used only when the target viewport cannot be read through DMA.
    inline int manualScreenWidth = 1920;
    inline int manualScreenHeight = 1080;

    // ---- Persistence ----
    HeroPreset MakeHeroPresetFromCurrent();
    HeroPreset MakeHeroAimPresetFromCurrent();
    HeroPreset MakeHeroTriggerPresetFromCurrent();
    bool TryGetHeroPreset(uint64_t heroId, HeroPreset& outPreset);
    bool TryGetHeroAimPreset(uint64_t heroId, HeroPreset& outPreset);
    bool TryGetHeroTriggerPreset(uint64_t heroId, HeroPreset& outPreset);
    bool HasHeroPreset(uint64_t heroId);
    bool HasHeroAimPreset(uint64_t heroId);
    bool HasHeroTriggerPreset(uint64_t heroId);
    HeroPreset GetHeroPresetOrDefault(uint64_t heroId);
    HeroPreset GetHeroPresetOrDefault(uint64_t heroId, int slotIndex);
    HeroPreset GetHeroAimPresetOrDefault(uint64_t heroId, int slotIndex);
    HeroPreset GetHeroTriggerPresetOrDefault(uint64_t heroId, int slotIndex);
    void SetHeroPreset(uint64_t heroId, const HeroPreset& preset);
    void SetHeroPreset(uint64_t heroId, int slotIndex, const HeroPreset& preset);
    void SetHeroAimPreset(uint64_t heroId, int slotIndex, const HeroPreset& preset);
    void SetHeroTriggerPreset(uint64_t heroId, int slotIndex, const HeroPreset& preset);
    inline bool HeroUsesScopedWeaponActionSplit(uint64_t heroId)
    {
        // This helper is used by the configuration-only migration and self-test
        // targets, which must remain linkable without the weapon catalog.  The
        // action selector still validates the actual catalog at runtime.
        switch (heroId) {
        case OW::GameData::MakeHeroId(0x00A): // Widowmaker
        case OW::GameData::MakeHeroId(0x13B): // Ana
        case OW::GameData::MakeHeroId(0x200): // Ashe
        case OW::GameData::MakeHeroId(0x32A): // Freja
        case OW::GameData::MakeHeroId(0x4D8): // Emre
            return true;
        default:
            return false;
        }
    }

    inline AimScopeRequirement DefaultAimScopeRequirementForHeroAction(uint64_t heroId,
                                                                       int action)
    {
        return HeroUsesScopedWeaponActionSplit(heroId) && action == 2
            ? AimScopeRequirement::ScopedOnly
            : AimScopeRequirement::All;
    }

    void SetHeroAimSlotScopeRequirement(uint64_t heroId,
                                        int slotIndex,
                                        AimScopeRequirement requirement);
    std::string GetHeroSlotName(uint64_t heroId, int slotIndex);
    std::string GetHeroAimSlotName(uint64_t heroId, int slotIndex);
    std::string GetHeroTriggerSlotName(uint64_t heroId, int slotIndex);
    bool TryGetHeroAimSlot(uint64_t heroId, int slotIndex, HeroSlotPreset& outSlot);
    bool TryGetHeroTriggerSlot(uint64_t heroId, int slotIndex, HeroSlotPreset& outSlot);
    bool IsHeroSlotEnabled(uint64_t heroId, int slotIndex);
    bool IsHeroAimSlotEnabled(uint64_t heroId, int slotIndex);
    bool IsHeroTriggerSlotEnabled(uint64_t heroId, int slotIndex);
    void SetHeroSlotEnabled(uint64_t heroId, int slotIndex, bool enabled);
    void SetHeroAimSlotEnabled(uint64_t heroId, int slotIndex, bool enabled);
    void SetHeroTriggerSlotEnabled(uint64_t heroId, int slotIndex, bool enabled);
    int GetHeroAimSlotCount(uint64_t heroId);
    int GetHeroTriggerSlotCount(uint64_t heroId);
    int AddHeroAimSlot(uint64_t heroId, const HeroPreset& seedPreset);
    int AddHeroTriggerSlot(uint64_t heroId, const HeroPreset& seedPreset);
    bool DeleteHeroAimSlot(uint64_t heroId, int slotIndex);
    bool DeleteHeroTriggerSlot(uint64_t heroId, int slotIndex);
    void NormalizeHeroPresets();
    void ApplyHeroPresetToGlobals(const HeroPreset& preset);
    void ApplyHeroAimPresetToGlobals(const HeroPreset& preset);
    void ApplyHeroTriggerPresetToGlobals(const HeroPreset& preset);
    HeroPreset GetSystemHeroPreset();
    void SetSystemAimPreset(const HeroPreset& preset);
    void SetSystemTriggerPreset(const HeroPreset& preset);
    GhostPreset ValidateGhostPreset(GhostPreset preset);
    GhostPreset GetSystemGhostPreset();
    void SetSystemGhostPreset(const GhostPreset& preset);
    bool HasHeroGhostPreset(uint64_t heroId);
    GhostPreset GetHeroGhostPresetOrDefault(uint64_t heroId);
    void SetHeroGhostPreset(uint64_t heroId, const GhostPreset& preset);
    void ClearHeroGhostPreset(uint64_t heroId);
    GhostPreset ResolveEffectiveGhostPreset(uint64_t heroId);
    bool SaveHeroConfig(const std::string& path);
    bool SaveHeroConfigForHero(const std::string& path, uint64_t heroId);
    void LoadHeroConfig(const std::string& path);
    void LoadHeroSkillConfig(const std::string& path);
    bool SaveHeroSkillConfig(const std::string& path);
    bool TryGetHeroSkillSettings(uint64_t heroId, const std::string& skillId, HeroSkillSettings& outSettings);
    HeroSkillSettings GetHeroSkillSettings(uint64_t heroId, const std::string& skillId);
    HeroSkillSettings GetHeroSkillSettings(uint64_t heroId,
                                           const std::string& skillId,
                                           const HeroSkillSettings& defaultSettings);
    void SetHeroSkillSettings(uint64_t heroId, const std::string& skillId, const HeroSkillSettings& settings);
    bool SaveConfigForHero(const std::string& path, uint64_t heroId, uint64_t linkBase);
    void LoadConfigForHero(const std::string& path, uint64_t heroId, uint64_t linkBase);
    void NormalizeOutputPorts();
    int EffectiveOutputMonitorPort();
    bool SaveConfig(const std::string& path);
    bool SaveAllConfig(const std::string& path);
    enum class AutoSaveResult { Idle, Saved, Failed };
    AutoSaveResult PollAutoSave(const std::string& path, uint64_t nowMs, bool flush = false);
    struct AsyncPersistenceCompletion {
        AutoSaveResult result = AutoSaveResult::Idle;
        bool isManual = false;
        std::string error;
    };
    void RequestAsyncAutoSavePoll(const std::string& path, uint64_t nowMs);
    void RequestAsyncSaveAllConfig(const std::string& path);
    bool ConsumeAsyncPersistenceCompletion(AsyncPersistenceCompletion& out);
    AutoSaveResult FlushAndShutdownAsyncPersistence(const std::string& path, uint64_t nowMs);
    bool CreateConfigProfileFromCurrent(const std::string& path);
    // Failed leaves live values untouched; MigrationSaveFailed has loaded the new profile.
    enum class ConfigLoadResult { Failed, Loaded, MigrationSaveFailed };
    ConfigLoadResult LoadConfig(const std::string& path);


    // Runtime scopes share the immutable libraries. A local editor/override detaches
    // only the library it explicitly writes; published versions never share authority.
    template<class T> class SharedConfigStore {
        std::shared_ptr<T> data = std::make_shared<T>();
    public:
        SharedConfigStore() = default;
        SharedConfigStore(const SharedConfigStore&) = default;
        SharedConfigStore(SharedConfigStore&&) = default;
        SharedConfigStore& operator=(const SharedConfigStore&) = default;
        SharedConfigStore& operator=(SharedConfigStore&&) = default;
        SharedConfigStore& operator=(const T& source) {
            data = std::make_shared<T>(source);
            return *this;
        }
        const T& Read() const { return *data; }
        T& Write() {
            if (data.use_count() != 1) data = std::make_shared<T>(*data);
            return *data;
        }
        auto begin() const { return Read().begin(); }
        auto end() const { return Read().end(); }
    };

    // Authority is written only under Config::mutex. Published versions own all data.
#define OW_CONFIG_VALUE_SCALAR_FIELDS(X) \
    X(Bone) X(Flick) X(Flick_smooth) X(Fov) X(Fov2) X(Prediction) X(Smooth) \
    X(Tracking) X(Tracking_smooth) X(activeBehaviorRef) \
    X(activeResolvedBehaviorPreset) X(activeBehaviorTuning) \
    X(aimBehavior) X(aimMethod) \
    X(aim_key) X(aimbotAttack) X(aimbotAutoshot) X(aimbotBoneMask) \
    X(aimbotDynamicFovPresetId) X(aimbotFirePolicy) X(aimbotFlick2ndBoxPadding) \
    X(aimbotFlick2ndInnerMethod) X(aimbotFlick2ndInnerRadius) \
    X(aimbotFlick2ndInnerSmoothScale) X(aimbotFlick2ndTriggerGate) \
    X(aimbotFlickPostFireDelayMs) X(aimbotFlickShotClampMs) \
    X(aimbotFovEntryMaxOutsideDeg) \
    X(aimbotFovEntryPredictionMs) X(aimbotFovMode) X(aimbotIgnoreInvisible) \
    X(aimbotContourEnabled) X(aimbotKeepFiring) X(aimbotLockTime) \
    X(aimbotMagneticPostFirePauseMs) X(aimbotMagneticPostFirePitchScale) \
    X(aimbotMagneticPostFireYawScale) X(aimbotMagneticPreFireBoostScale) \
    X(aimbotMagneticPreFireBoostWindowMs) X(aimbotMagneticRecoveryMs) \
    X(aimbotMagneticShotIntervalMs) X(aimbotMaxAim) X(aimbotMaxCharge) \
    X(aimbotMaxDist) X(aimbotMaxHead) X(aimbotMinCharge) X(aimbotMinDist) \
    X(aimbotPitchScale) X(aimbotPredictFovEntry) X(aimbotPredictionMode) \
    X(aimPlan) X(aimbotPriority) X(aimbotRequireActionHeld) X(aimbotStickiness) \
    X(aimbotTeam) X(aimbotTrace) X(aimbotTrackingChargeFallbackMs) \
    X(aimbotTrackingDeadzone) X(aimbotTrackingMinCharge) X(aimbotUnlock) \
    X(autobone) X(autoscalefov) X(hitbox) X(triggerbot) X(triggerbot2) \
    X(triggerbotBoneMask) X(triggerbotChargeAware) \
    X(triggerbotDisableWhileReloading) X(triggerbotIgnoreInvisible) \
    X(triggerbotKey) X(triggerbotMinCharge) X(triggerbotMaxCharge) \
    X(triggerbotMode) X(triggerbotShotInterval) \
    X(triggerbotDelayMinMs) X(triggerbotDelayMaxMs) \
    X(triggerbotClickHoldMaxMs) X(triggerbotReleaseOnShotConfirmed) \
    X(triggerbotHeadIntentDeferEnabled) X(triggerbotHeadIntentMaxWaitMs) \
    X(triggerbotMaxSweepSpeedGateEnabled) X(triggerbotMaxSweepSpeedDegPerSec)

#define OW_CONFIG_VALUE_MERGED_STORES(X) \
    X(behaviorPresets) X(dynamicFovPresets)

#define OW_CONFIG_VALUE_HERO_STORES(X) \
    X(heroAimPresets) X(heroTriggerPresets)

    struct ConfigValues {
        std::uint64_t version = 0;
        int nextBehaviorPresetId = OW::Remake::kBuiltInPresetCount;
#define OW_CFG_DECL(name) decltype(Config::name) name{};
        OW_CONFIG_VALUE_SCALAR_FIELDS(OW_CFG_DECL)
#undef OW_CFG_DECL
#define OW_CFG_STORE(name) SharedConfigStore<decltype(Config::name)> name;
        OW_CONFIG_VALUE_MERGED_STORES(OW_CFG_STORE)
        OW_CONFIG_VALUE_HERO_STORES(OW_CFG_STORE)
#undef OW_CFG_STORE
        SharedConfigStore<HeroSkillPresetStore> heroSkillPresets;
        SharedConfigStore<HeroGhostPresetStore> heroGhostPresets;
        GhostPreset systemGhostPreset{};
    };
    inline std::atomic<std::shared_ptr<const ConfigValues>> publishedConfigValues;
    inline std::uint64_t configValuesVersion = 0; // guarded by mutex
    inline ConfigValues CaptureConfigValuesUnlocked() {
        ConfigValues value;
        value.version = configValuesVersion;
        value.nextBehaviorPresetId = nextBehaviorPresetId;
#define OW_CFG_COPY(name) value.name = name;
        OW_CONFIG_VALUE_SCALAR_FIELDS(OW_CFG_COPY)
        OW_CONFIG_VALUE_MERGED_STORES(OW_CFG_COPY)
        OW_CONFIG_VALUE_HERO_STORES(OW_CFG_COPY)
#undef OW_CFG_COPY
        value.heroSkillPresets = heroSkillPresets;
        value.heroGhostPresets = heroGhostPresets;
        value.systemGhostPreset = systemGhostPreset;
        return value;
    }
    inline void PublishConfigValuesUnlocked() {
        ++configValuesVersion;
        auto value = std::make_shared<const ConfigValues>(CaptureConfigValuesUnlocked());
        publishedConfigValues.store(std::move(value));
    }
    inline std::shared_ptr<const ConfigValues> SnapshotConfigValues() {
        auto value = publishedConfigValues.load();
        if (!value) {
            std::lock_guard<std::mutex> lock(mutex);
            value = publishedConfigValues.load();
            if (!value) {
                PublishConfigValuesUnlocked();
                value = publishedConfigValues.load();
            }
        }
        return value;
    }
    inline ConfigValues& CurrentConfigValues() {
        if (configView) return *configView;
        // Single-value compatibility reads. Multi-value consumers establish a scope.
        thread_local ConfigValues single;
        single = *SnapshotConfigValues();
        return single;
    }
#define OW_CFG_VIEW(name) inline decltype(name)& View_##name() { return configAuthority ? name : CurrentConfigValues().name; }
    OW_CONFIG_VALUE_SCALAR_FIELDS(OW_CFG_VIEW)
#undef OW_CFG_VIEW
#define OW_CFG_STORE_VIEW(name) \
    inline decltype(name)& View_##name() { return configAuthority ? name : CurrentConfigValues().name.Write(); } \
    inline const decltype(name)& Read_##name() { return configAuthority ? name : CurrentConfigValues().name.Read(); }
    OW_CONFIG_VALUE_MERGED_STORES(OW_CFG_STORE_VIEW)
    OW_CONFIG_VALUE_HERO_STORES(OW_CFG_STORE_VIEW)
#undef OW_CFG_STORE_VIEW
    inline const HeroSkillPresetStore& Read_heroSkillPresets() { return configAuthority ? heroSkillPresets : CurrentConfigValues().heroSkillPresets.Read(); }
    inline const HeroGhostPresetStore& Read_heroGhostPresets() { return configAuthority ? heroGhostPresets : CurrentConfigValues().heroGhostPresets.Read(); }
    inline const GhostPreset& Read_systemGhostPreset() { return configAuthority ? systemGhostPreset : CurrentConfigValues().systemGhostPreset; }
    inline int& View_nextBehaviorPresetId() { return configAuthority ? nextBehaviorPresetId : CurrentConfigValues().nextBehaviorPresetId; }
    inline const AimBehaviorTuning* ActiveSlotBehaviorTuning() { return &View_activeBehaviorTuning(); }
    inline ScopedConfigRead::ScopedConfigRead() : previous(configView) {
        if (!previous && !configAuthority) { value = std::make_unique<ConfigValues>(*SnapshotConfigValues()); configView = value.get(); }
    }
    inline ScopedConfigRead::~ScopedConfigRead() { configView = previous; }
    void ApplyLocalHeroAimPreset(const HeroPreset& preset);
    void ApplyLocalHeroTriggerPreset(const HeroPreset& preset);
    struct ScopedLocalConfigOverride {
        ScopedConfigRead read;
        ConfigValues original = CurrentConfigValues();
        ~ScopedLocalConfigOverride() { CurrentConfigValues() = std::move(original); }
    };
    inline bool CommitConfigEditUnlocked(const ConfigValues& before, const ConfigValues& after);
    inline thread_local ConfigValues* configEditBase = nullptr;
    struct ScopedConfigEdit {
        ConfigValues before, value;
        ConfigValues* previous;
        ScopedConfigEdit() : before(*SnapshotConfigValues()), value(before), previous(configView) {
            configView = &value; configEditBase = &before;
        }
        ~ScopedConfigEdit() {
            std::lock_guard<std::mutex> lock(mutex);
            if (CommitConfigEditUnlocked(before, value)) PublishConfigValuesUnlocked();
            configEditBase = nullptr; configView = previous;
        }
    };
    // Used under Config::mutex. Read-only getters skip publication unless they commit a pending UI edit.
    struct ScopedConfigAuthority {
        bool previous = configAuthority;
        bool publish;
        explicit ScopedConfigAuthority(bool writable = true) : publish(writable) {
            if (configEditBase) publish |= CommitConfigEditUnlocked(*configEditBase, *configView);
            configAuthority = true;
        }
        ~ScopedConfigAuthority() {
            if (publish) PublishConfigValuesUnlocked();
            if (configEditBase) { *configView = *publishedConfigValues.load(); *configEditBase = *configView; }
            configAuthority = previous;
        }
    };

    template<class T> inline bool ConfigEqual(const T& a, const T& b) { return a == b; }
    template<class T, size_t N> inline bool ConfigEqual(const std::array<T,N>& a, const std::array<T,N>& b);
    template<class T> inline bool ConfigEqual(const std::vector<T>& a, const std::vector<T>& b);

    inline bool ConfigEqual(const DynamicFovPoint& a, const DynamicFovPoint& b) { return ConfigEqual(a.distanceM, b.distanceM) && ConfigEqual(a.fovDeg, b.fovDeg); }
    inline bool ConfigEqual(const DynamicFovPreset& a, const DynamicFovPreset& b) { return ConfigEqual(a.id, b.id) && ConfigEqual(a.name, b.name) && ConfigEqual(a.smooth, b.smooth) && ConfigEqual(a.worldDiameterM, b.worldDiameterM) && ConfigEqual(a.pointCount, b.pointCount) && ConfigEqual(a.points, b.points); }
    inline bool ConfigEqual(const AimStartLimiterProfile& a, const AimStartLimiterProfile& b) { return a.enabled == b.enabled && a.initialCapDegPerSec == b.initialCapDegPerSec && a.capRiseDegPerSec2 == b.capRiseDegPerSec2 && a.restartOnTargetChange == b.restartOnTargetChange; }
    inline bool ConfigEqual(const OW::Remake::BehaviorPreset& a, const OW::Remake::BehaviorPreset& b) { return a == b; }

    template<class T, size_t N> inline bool ConfigEqual(const std::array<T,N>& a, const std::array<T,N>& b) {
        for (size_t i=0;i<N;++i) if (!ConfigEqual(a[i],b[i])) return false; return true;
    }
    template<class T> inline bool ConfigEqual(const std::vector<T>& a, const std::vector<T>& b) {
        if (a.size()!=b.size()) return false;
        for (size_t i=0;i<a.size();++i) if (!ConfigEqual(a[i],b[i])) return false; return true;
    }
    template<class T> inline bool MergeConfigPresets(const std::vector<T>& before, const std::vector<T>& after, std::vector<T>& current) {
        bool changed = false;
        auto find = [](auto& values, int id) { return std::find_if(values.begin(), values.end(), [id](const auto& p) { return p.id == id; }); };
        for (const auto& old : before) if (find(after, old.id) == after.end())
            changed |= std::erase_if(current, [&](const auto& p) { return p.id == old.id; }) != 0;
        for (const auto& value : after) {
            auto old = find(before, value.id);
            if (old != before.end() && ConfigEqual(*old, value)) continue;
            auto item = find(current, value.id);
            if (item == current.end()) { current.push_back(value); changed = true; }
            else if (!ConfigEqual(*item, value)) { *item = value; changed = true; }
        }
        return changed;
    }
    inline bool CommitConfigEditUnlocked(const ConfigValues& before, const ConfigValues& after) {
        bool changed = false;
        const auto assign = [&](const auto& old, const auto& value, auto& current) {
            if (!ConfigEqual(old, value) && !ConfigEqual(current, value)) {
                current = value;
                changed = true;
            }
        };
        // Only edited fields commit. Concurrent edits to the same field: last explicit commit wins.
        nextBehaviorPresetId = (std::max)(nextBehaviorPresetId, after.nextBehaviorPresetId);
#define OW_CFG_ASSIGN(name) assign(before.name, after.name, name);
        OW_CONFIG_VALUE_SCALAR_FIELDS(OW_CFG_ASSIGN)
#undef OW_CFG_ASSIGN
#define OW_CFG_MERGE(name) changed |= MergeConfigPresets(before.name.Read(), after.name.Read(), name);
        OW_CONFIG_VALUE_MERGED_STORES(OW_CFG_MERGE)
#undef OW_CFG_MERGE
#undef OW_CONFIG_VALUE_SCALAR_FIELDS
#undef OW_CONFIG_VALUE_MERGED_STORES
#undef OW_CONFIG_VALUE_HERO_STORES

        // Deletion and every hero reference repair are one publication.
        auto repair = [&](auto& store) {
            for (auto& hero : store) for (auto& slot : hero.second) {
                if (slot.preset.dynamicFovPresetId >= 0 &&
                    std::none_of(dynamicFovPresets.begin(), dynamicFovPresets.end(), [&](const auto& p) { return p.id == slot.preset.dynamicFovPresetId; })) {
                    slot.preset.dynamicFovPresetId = -1; slot.preset.fovMode = kFovModeFixed; changed = true;
                }
                if (slot.present &&
                    std::none_of(behaviorPresets.begin(), behaviorPresets.end(), [&](const auto& p) { return p.id == slot.preset.behaviorRef.presetId; })) {
                    slot.preset.behaviorRef.presetId = OW::Remake::DefaultBehaviorPresetIdForBehavior(
                        OW::Remake::BehaviorKindFromLegacyIndex(slot.preset.aimBehavior));
                    changed = true;
                }
            }
        };
        repair(heroAimPresets); repair(heroTriggerPresets);
        for (auto& hero : heroSkillPresets) {
            for (auto& skill : hero.second) {
                if (std::none_of(behaviorPresets.begin(), behaviorPresets.end(),
                                 [&](const auto& p) { return p.id == skill.second.tracking.behaviorRef.presetId; })) {
                    skill.second.tracking.behaviorRef.presetId = OW::Remake::kBuiltInPresetSkillProjectile;
                    changed = true;
                }
            }
        }
        if (aimbotDynamicFovPresetId >= 0 && std::none_of(dynamicFovPresets.begin(), dynamicFovPresets.end(), [&](const auto& p) { return p.id == aimbotDynamicFovPresetId; })) {
            aimbotDynamicFovPresetId = -1; aimbotFovMode = kFovModeFixed; changed = true;
        }
        OW::Remake::NormalizeBehaviorPresetRef(activeBehaviorRef);
        if (std::none_of(behaviorPresets.begin(), behaviorPresets.end(), [&](const auto& p) { return p.id == activeBehaviorRef.presetId; })) {
            activeBehaviorRef.presetId = OW::Remake::kBuiltInPresetHitscanTrack;
            changed = true;
        }
        if (changed) {
            const auto found = std::find_if(behaviorPresets.begin(), behaviorPresets.end(),
                [&](const auto& p) { return p.id == activeBehaviorRef.presetId; });
            const OW::Remake::BehaviorPreset basePreset = (found != behaviorPresets.end())
                ? *found
                : (!behaviorPresets.empty() ? behaviorPresets.front() : OW::Remake::MakeBuiltInBehaviorPresets().front());
            activeResolvedBehaviorPreset = OW::Remake::ResolveEffectiveBehaviorPreset(basePreset, activeBehaviorRef);
            activeBehaviorTuning = BehaviorTuningFromPreset(activeResolvedBehaviorPreset);
        }
        return changed;
    }

    // ---- 1kHz ABCurves Humanizer (append-only section) ----
    inline constexpr int kHumanizerMotionOff = 0;
    inline constexpr int kHumanizerMotionAbCurvesContinuous = 1;
    inline constexpr int kHumanizerMotionAbCurvesStatic = 2;
    inline constexpr int kHumanizerMotionRendererOnly = 3; // Rule planner trajectory + ABCurves 1kHz GRU renderer

    inline int humanizerMotionMode = kHumanizerMotionOff;
    inline std::uint32_t humanizerCommitmentMs = 16u; // 8, 16, or 32 ms embedded model
    inline bool humanizerUseGlobalRenderer = true;
    inline std::string humanizerTextureProfile = "default";
    inline std::string humanizerProfilesDir = "profiles";
    inline std::string humanizerDllPathOverride{};
    inline std::uint64_t humanizerRngSeed = 7u;

    // ABCurves Static (A->B->C) initiation-takeover parameters
    inline float humanizerStaticMinSpeedDegPerSec = 18.0f;
    inline float humanizerStaticAlignmentThreshold = 0.65f;
    inline float humanizerStaticTakeoverFovDeg = 12.0f;
    inline bool humanizerStaticMicroAdjustHandsOff = true;
    inline float humanizerStaticMicroAdjustThresholdDeg = 0.85f;

    // Runtime backend status flags (atomic for lock-free 300Hz / 1kHz / UI reads).
    // Default fallback=true so IsHumanizerMotionActive() stays false until abcurves.dll
    // (or explicit mock mode) is successfully initialized.
    inline std::atomic<bool> humanizerDllLoaded{ false };
    inline std::atomic<bool> humanizerFallbackToTraditional{ true };

    inline bool IsHumanizerSelected() noexcept
    {
        return humanizerMotionMode == kHumanizerMotionAbCurvesContinuous ||
               humanizerMotionMode == kHumanizerMotionAbCurvesStatic ||
               humanizerMotionMode == kHumanizerMotionRendererOnly;
    }

    inline bool IsHumanizerNeuralPlannerSelected() noexcept
    {
        return humanizerMotionMode == kHumanizerMotionAbCurvesContinuous ||
               humanizerMotionMode == kHumanizerMotionAbCurvesStatic;
    }

    inline bool IsHumanizerRendererOnlySelected() noexcept
    {
        return humanizerMotionMode == kHumanizerMotionRendererOnly;
    }

    inline bool IsHumanizerStaticSelected() noexcept
    {
        return humanizerMotionMode == kHumanizerMotionAbCurvesStatic;
    }

    inline bool IsHumanizerMotionActive() noexcept
    {
        return IsHumanizerSelected() &&
               !humanizerFallbackToTraditional.load(std::memory_order_acquire);
    }

    inline void SyncHumanizerBypassGuards() noexcept
    {
        // Only bypass rule-side start limiter when ABCurves neural planner drives the macro trajectory.
        OW::SetAimStartLimiterBypassedForHumanizer(
            IsHumanizerNeuralPlannerSelected() &&
            !humanizerFallbackToTraditional.load(std::memory_order_acquire));
    }

    inline void SetHumanizerMotionMode(int mode) noexcept
    {
        humanizerMotionMode = std::clamp(mode, kHumanizerMotionOff, kHumanizerMotionRendererOnly);
        SyncHumanizerBypassGuards();
    }

    // 3-Axis Orthogonal Sync from BehaviorPreset:
    //   AbCurvesNeural + InitiationTakeover -> kHumanizerMotionAbCurvesStatic
    //   AbCurvesNeural + Immediate          -> kHumanizerMotionAbCurvesContinuous
    //   Rule planner   + AbCurves1kHzGru    -> kHumanizerMotionRendererOnly
    //   Rule planner   + Direct300HzQ16     -> kHumanizerMotionOff
    inline void SyncHumanizerFromBehaviorPreset(const OW::Remake::BehaviorPreset& resolved) noexcept
    {
        int mode = kHumanizerMotionOff;
        if (resolved.UsesAbCurvesNeuralPlanner()) {
            mode = resolved.UsesStaticTakeover()
                ? kHumanizerMotionAbCurvesStatic
                : kHumanizerMotionAbCurvesContinuous;
        } else if (resolved.UsesAbCurves1kHzRenderer()) {
            mode = kHumanizerMotionRendererOnly;
        }
        humanizerCommitmentMs = (resolved.abCurvesCommitMs == 8u ||
                                 resolved.abCurvesCommitMs == 16u ||
                                 resolved.abCurvesCommitMs == 32u)
            ? resolved.abCurvesCommitMs
            : 16u;
        humanizerUseGlobalRenderer = resolved.UsesAbCurves1kHzRenderer();
        humanizerStaticMinSpeedDegPerSec = resolved.abCurvesStaticMinSpeedDegPerSec;
        humanizerStaticAlignmentThreshold = resolved.abCurvesStaticAlignThreshold;
        humanizerStaticTakeoverFovDeg = resolved.abCurvesStaticTakeoverFovDeg;
        humanizerStaticMicroAdjustHandsOff = resolved.abCurvesStaticMicroHandsOff;
        humanizerStaticMicroAdjustThresholdDeg = resolved.abCurvesStaticMicroThresholdDeg;
        SetHumanizerMotionMode(mode);
    }

    inline void SetHumanizerRuntimeState(bool dllLoaded, bool fallbackToTraditional) noexcept
    {
        humanizerDllLoaded.store(dllLoaded, std::memory_order_release);
        humanizerFallbackToTraditional.store(fallbackToTraditional, std::memory_order_release);
        SyncHumanizerBypassGuards();
    }

    inline bool ShouldBypassAiAimNoise() noexcept
    {
        return IsHumanizerMotionActive();
    }

    // ---- Wave 2 Tactical Policies & Human Timing (append-only section) ----
    inline bool  tacticalEnabled = true;                  // Master switch for all 6 tactical controllers
    inline bool  tacticalInitiationTakeover = true;       // Links to humanizerStatic* A->B->C takeover knobs
    inline bool  tacticalEmbreePeekHold = true;           // Mode 3 Embree only: shoulder-peek filter + dynamic corner park
    inline float tacticalShoulderPeekMaxExposure = 0.28f; // [0.05, 0.90] exposure ratio below which peek is a shoulder peek
    inline float tacticalShoulderPeekMaxMs = 90.0f;       // [10, 300] ms max duration treated as a shoulder peek
    inline float tacticalDynamicParkMarginM = 0.25f;      // [0.0, 1.5] m lead margin along peekDirection while parked
    inline bool  tacticalAirborneMixedPolicy = true;      // Mode 3 Embree + ballistic tracker: probabilistic landing-hold vs apex-flick
    inline float tacticalAirborneHoldProb = 0.80f;        // [0.0, 1.0] probability of holding landing point (vs minority apex flick)
    inline bool  tacticalPostKillInertia = true;          // Post-kill residual velocity glide with immediate reverse-pull yield
    inline float tacticalPostKillLagMinMs = 90.0f;        // [20, 300] ms minimum post-kill recognition lag
    inline float tacticalPostKillLagMaxMs = 160.0f;       // [lagMin, 400] ms maximum post-kill recognition lag
    inline float tacticalPostKillDecayTauMs = 55.0f;      // [10, 250] ms exponential glide decay time constant
    inline bool  tacticalRandomizedReaction = true;       // Continuous shifted-Gaussian/lognormal reaction gate
    inline float tacticalReactionStdMeanMs = 155.0f;      // [40, 400] ms standard target reaction mean
    inline float tacticalReactionStdSigmaMs = 28.0f;      // [0, 150] ms standard target reaction sigma
    inline float tacticalReactionHiMobMeanMs = 210.0f;    // [60, 500] ms high-mobility target reaction mean
    inline float tacticalReactionHiMobSigmaMs = 35.0f;    // [0, 180] ms high-mobility target reaction sigma
    inline float tacticalReactionPreparedMeanMs = 50.0f;  // [10, 200] ms prepared-hold / pre-aimed reaction mean
    inline bool  tacticalTargetMicroOffset = true;        // Low-frequency per-lock Gaussian micro-offset inside capsule safety zone
    inline bool  tacticalTelemetryGuard = true;           // Rolling baseline drift monitor (flags >+/-5% abrupt tuning jumps)

    struct TacticalPolicyConfig {
        bool  tacticalEnabled = true;
        bool  tacticalInitiationTakeover = true;
        bool  tacticalEmbreePeekHold = true;
        float tacticalShoulderPeekMaxExposure = 0.28f;
        float tacticalShoulderPeekMaxMs = 90.0f;
        float tacticalDynamicParkMarginM = 0.25f;
        bool  tacticalAirborneMixedPolicy = true;
        float tacticalAirborneHoldProb = 0.80f;
        bool  tacticalPostKillInertia = true;
        float tacticalPostKillLagMinMs = 90.0f;
        float tacticalPostKillLagMaxMs = 160.0f;
        float tacticalPostKillDecayTauMs = 55.0f;
        bool  tacticalRandomizedReaction = true;
        float tacticalReactionStdMeanMs = 155.0f;
        float tacticalReactionStdSigmaMs = 28.0f;
        float tacticalReactionHiMobMeanMs = 210.0f;
        float tacticalReactionHiMobSigmaMs = 35.0f;
        float tacticalReactionPreparedMeanMs = 50.0f;
        bool  tacticalTargetMicroOffset = true;
        bool  tacticalTelemetryGuard = true;
        float staticMinSpeedDegPerSec = 18.0f;
        float staticAlignmentThreshold = 0.65f;
        float staticTakeoverFovDeg = 12.0f;
        bool  staticMicroAdjustHandsOff = true;
        float staticMicroAdjustThresholdDeg = 0.85f;
        bool operator==(const TacticalPolicyConfig&) const = default;
    };

    namespace Detail {
        inline float ClampFiniteValue(float v, float fallback, float lo, float hi) noexcept {
            return std::clamp(std::isfinite(v) ? v : fallback, lo, hi);
        }
        template <typename Cfg, typename Fn>
        inline void VisitTacticalPolicyBindings(Cfg& c, Fn&& fn) noexcept {
            fn(c.tacticalEnabled, tacticalEnabled); fn(c.tacticalInitiationTakeover, tacticalInitiationTakeover);
            fn(c.tacticalEmbreePeekHold, tacticalEmbreePeekHold); fn(c.tacticalShoulderPeekMaxExposure, tacticalShoulderPeekMaxExposure);
            fn(c.tacticalShoulderPeekMaxMs, tacticalShoulderPeekMaxMs); fn(c.tacticalDynamicParkMarginM, tacticalDynamicParkMarginM);
            fn(c.tacticalAirborneMixedPolicy, tacticalAirborneMixedPolicy); fn(c.tacticalAirborneHoldProb, tacticalAirborneHoldProb);
            fn(c.tacticalPostKillInertia, tacticalPostKillInertia); fn(c.tacticalPostKillLagMinMs, tacticalPostKillLagMinMs);
            fn(c.tacticalPostKillLagMaxMs, tacticalPostKillLagMaxMs); fn(c.tacticalPostKillDecayTauMs, tacticalPostKillDecayTauMs);
            fn(c.tacticalRandomizedReaction, tacticalRandomizedReaction); fn(c.tacticalReactionStdMeanMs, tacticalReactionStdMeanMs);
            fn(c.tacticalReactionStdSigmaMs, tacticalReactionStdSigmaMs); fn(c.tacticalReactionHiMobMeanMs, tacticalReactionHiMobMeanMs);
            fn(c.tacticalReactionHiMobSigmaMs, tacticalReactionHiMobSigmaMs); fn(c.tacticalReactionPreparedMeanMs, tacticalReactionPreparedMeanMs);
            fn(c.tacticalTargetMicroOffset, tacticalTargetMicroOffset); fn(c.tacticalTelemetryGuard, tacticalTelemetryGuard);
            fn(c.staticMinSpeedDegPerSec, humanizerStaticMinSpeedDegPerSec); fn(c.staticAlignmentThreshold, humanizerStaticAlignmentThreshold);
            fn(c.staticTakeoverFovDeg, humanizerStaticTakeoverFovDeg); fn(c.staticMicroAdjustHandsOff, humanizerStaticMicroAdjustHandsOff);
            fn(c.staticMicroAdjustThresholdDeg, humanizerStaticMicroAdjustThresholdDeg);
        }
    }

    inline TacticalPolicyConfig NormalizeTacticalPolicyConfig(TacticalPolicyConfig c) noexcept
    {
        using Detail::ClampFiniteValue;
        c.tacticalShoulderPeekMaxExposure = ClampFiniteValue(c.tacticalShoulderPeekMaxExposure, 0.28f, 0.05f, 0.90f);
        c.tacticalShoulderPeekMaxMs = ClampFiniteValue(c.tacticalShoulderPeekMaxMs, 90.0f, 10.0f, 300.0f);
        c.tacticalDynamicParkMarginM = ClampFiniteValue(c.tacticalDynamicParkMarginM, 0.25f, 0.0f, 1.50f);
        c.tacticalAirborneHoldProb = ClampFiniteValue(c.tacticalAirborneHoldProb, 0.80f, 0.0f, 1.0f);
        c.tacticalPostKillLagMinMs = ClampFiniteValue(c.tacticalPostKillLagMinMs, 90.0f, 20.0f, 300.0f);
        c.tacticalPostKillLagMaxMs = ClampFiniteValue(c.tacticalPostKillLagMaxMs, 160.0f, c.tacticalPostKillLagMinMs, 400.0f);
        c.tacticalPostKillDecayTauMs = ClampFiniteValue(c.tacticalPostKillDecayTauMs, 55.0f, 10.0f, 250.0f);
        c.tacticalReactionStdMeanMs = ClampFiniteValue(c.tacticalReactionStdMeanMs, 155.0f, 40.0f, 400.0f);
        c.tacticalReactionStdSigmaMs = ClampFiniteValue(c.tacticalReactionStdSigmaMs, 28.0f, 0.0f, 150.0f);
        c.tacticalReactionHiMobMeanMs = ClampFiniteValue(c.tacticalReactionHiMobMeanMs, 210.0f, 60.0f, 500.0f);
        c.tacticalReactionHiMobSigmaMs = ClampFiniteValue(c.tacticalReactionHiMobSigmaMs, 35.0f, 0.0f, 180.0f);
        c.tacticalReactionPreparedMeanMs = ClampFiniteValue(c.tacticalReactionPreparedMeanMs, 50.0f, 10.0f, 200.0f);
        c.staticMinSpeedDegPerSec = ClampFiniteValue(c.staticMinSpeedDegPerSec, 18.0f, 0.0f, 360.0f);
        c.staticAlignmentThreshold = ClampFiniteValue(c.staticAlignmentThreshold, 0.65f, 0.0f, 1.0f);
        c.staticTakeoverFovDeg = ClampFiniteValue(c.staticTakeoverFovDeg, 12.0f, 0.5f, 90.0f);
        c.staticMicroAdjustThresholdDeg = ClampFiniteValue(c.staticMicroAdjustThresholdDeg, 0.85f, 0.0f, 5.0f);
        return c;
    }

    inline TacticalPolicyConfig ReadTacticalPolicyConfig() noexcept
    {
        TacticalPolicyConfig cfg{};
        Detail::VisitTacticalPolicyBindings(cfg, [](auto& field, const auto& global) noexcept { field = global; });
        return NormalizeTacticalPolicyConfig(cfg);
    }

    inline void ApplyTacticalPolicyConfig(const TacticalPolicyConfig& rawCfg) noexcept
    {
        const TacticalPolicyConfig cfg = NormalizeTacticalPolicyConfig(rawCfg);
        Detail::VisitTacticalPolicyBindings(cfg, [](const auto& field, auto& global) noexcept { global = field; });
    }

    // Lock-free SessionTelemetryGuard live readout published by Wave 2A (300Hz) and read by SettingsPages.cpp (UI).
    struct TacticalTelemetryReadout {
        std::uint32_t sampleCount = 0u;
        float rollingReactionMeanMs = 0.0f;
        float rollingLockToHeadMs = 0.0f;
        float rollingLockToHeadRatio = 0.0f;
        float rollingHeadshotRatio = 0.0f;
        float maxBaselineDriftPercent = 0.0f;
        bool abruptJumpFlagged = false;
        std::uint32_t shoulderPeekSuppressedCount = 0u;
        std::uint32_t airborneHoldCount = 0u;
        std::uint32_t airborneApexFlickCount = 0u;
    };

    namespace TacticalTelemetryDetail {
        inline std::atomic<std::uint32_t> sampleCount{ 0u }, shoulderPeekSuppressedCount{ 0u }, airborneHoldCount{ 0u }, airborneApexFlickCount{ 0u };
        inline std::atomic<float> rollingReactionMeanMs{ 0.0f }, rollingLockToHeadMs{ 0.0f }, rollingLockToHeadRatio{ 0.0f }, rollingHeadshotRatio{ 0.0f }, maxBaselineDriftPercent{ 0.0f };
        inline std::atomic<bool> abruptJumpFlagged{ false };
        template <typename R, typename Fn>
        inline void VisitRelaxed(R& r, Fn&& fn) noexcept {
            fn(r.sampleCount, sampleCount); fn(r.rollingReactionMeanMs, rollingReactionMeanMs);
            fn(r.rollingLockToHeadMs, rollingLockToHeadMs); fn(r.rollingLockToHeadRatio, rollingLockToHeadRatio);
            fn(r.rollingHeadshotRatio, rollingHeadshotRatio); fn(r.maxBaselineDriftPercent, maxBaselineDriftPercent);
            fn(r.shoulderPeekSuppressedCount, shoulderPeekSuppressedCount); fn(r.airborneHoldCount, airborneHoldCount);
            fn(r.airborneApexFlickCount, airborneApexFlickCount);
        }
    }

    inline void PublishTacticalTelemetryReadout(const TacticalTelemetryReadout& r) noexcept
    {
        TacticalTelemetryDetail::VisitRelaxed(r, [](const auto& v, auto& a) noexcept { a.store(v, std::memory_order_relaxed); });
        TacticalTelemetryDetail::abruptJumpFlagged.store(r.abruptJumpFlagged, std::memory_order_release);
    }

    inline TacticalTelemetryReadout ReadTacticalTelemetryReadout() noexcept
    {
        TacticalTelemetryReadout r{};
        r.abruptJumpFlagged = TacticalTelemetryDetail::abruptJumpFlagged.load(std::memory_order_acquire);
        TacticalTelemetryDetail::VisitRelaxed(r, [](auto& v, const auto& a) noexcept { v = a.load(std::memory_order_relaxed); });
        return r;
    }

    // ---- Read-Only Kinematic Extrapolation (append-only section) ----
    inline constexpr int kExtrapolationModeOff = 0;
    inline constexpr int kExtrapolationModeSampleAgeOnly = 1;
    inline constexpr int kExtrapolationModeAdaptiveKinematic = 2;
    inline constexpr int kExtrapolationModeBallisticOnly = 3;
    inline constexpr int kExtrapolationModeCount = 4;

    inline bool  extrapolationEnabled = true;
    inline int   extrapolationMode = kExtrapolationModeAdaptiveKinematic;
    inline float extrapolationPipelineLatencyMs = 8.0f;
    inline float extrapolationMaxHorizonMs = 45.0f;
    inline float extrapolationMaxDisplacementM = 0.65f;
    inline float extrapolationAccelWeight = 0.35f;
    inline float extrapolationReversalDampMs = 110.0f;
    inline float extrapolationStationaryDeadbandMps = 0.30f;
    inline bool  extrapolationBallisticGravity = true;
    inline bool  extrapolationEmbreeWorldClip = true;
    inline bool  extrapolationSimClockSync = true;
    inline bool  extrapolationApplyToTriggerbot = true;
    inline bool  extrapolationVisualDebugOverlay = false;

    struct ExtrapolationSettings {
        bool  enabled = true;
        int   mode = kExtrapolationModeAdaptiveKinematic;
        float pipelineLatencyMs = 8.0f;
        float maxHorizonMs = 45.0f;
        float maxDisplacementM = 0.65f;
        float accelWeight = 0.35f;
        float reversalDampMs = 110.0f;
        float stationaryDeadbandMps = 0.30f;
        bool  ballisticGravity = true;
        bool  embreeWorldClip = true;
        bool  simClockSync = true;
        bool  applyToTriggerbot = true;
        bool  visualDebugOverlay = false;
        bool operator==(const ExtrapolationSettings&) const = default;
    };

    namespace Detail {
        template <typename Cfg, typename Fn>
        inline void VisitExtrapolationBindings(Cfg& c, Fn&& fn) noexcept {
            fn(c.enabled, extrapolationEnabled); fn(c.mode, extrapolationMode);
            fn(c.pipelineLatencyMs, extrapolationPipelineLatencyMs); fn(c.maxHorizonMs, extrapolationMaxHorizonMs);
            fn(c.maxDisplacementM, extrapolationMaxDisplacementM); fn(c.accelWeight, extrapolationAccelWeight);
            fn(c.reversalDampMs, extrapolationReversalDampMs); fn(c.stationaryDeadbandMps, extrapolationStationaryDeadbandMps);
            fn(c.ballisticGravity, extrapolationBallisticGravity); fn(c.embreeWorldClip, extrapolationEmbreeWorldClip);
            fn(c.simClockSync, extrapolationSimClockSync); fn(c.applyToTriggerbot, extrapolationApplyToTriggerbot);
            fn(c.visualDebugOverlay, extrapolationVisualDebugOverlay);
        }
    }

    inline ExtrapolationSettings NormalizeExtrapolationSettings(ExtrapolationSettings c) noexcept
    {
        using Detail::ClampFiniteValue;
        c.mode = std::clamp(c.mode, 0, kExtrapolationModeCount - 1);
        c.pipelineLatencyMs = ClampFiniteValue(c.pipelineLatencyMs, 8.0f, 0.0f, 35.0f);
        c.maxHorizonMs = ClampFiniteValue(c.maxHorizonMs, 45.0f, 0.0f, 80.0f);
        c.maxDisplacementM = ClampFiniteValue(c.maxDisplacementM, 0.65f, 0.05f, 1.50f);
        c.accelWeight = ClampFiniteValue(c.accelWeight, 0.35f, 0.0f, 1.0f);
        c.reversalDampMs = ClampFiniteValue(c.reversalDampMs, 110.0f, 20.0f, 250.0f);
        c.stationaryDeadbandMps = ClampFiniteValue(c.stationaryDeadbandMps, 0.30f, 0.0f, 2.0f);
        return c;
    }

    inline ExtrapolationSettings ReadExtrapolationSettings() noexcept
    {
        ExtrapolationSettings cfg{};
        Detail::VisitExtrapolationBindings(cfg, [](auto& field, const auto& global) noexcept { field = global; });
        return NormalizeExtrapolationSettings(cfg);
    }

    inline void ApplyExtrapolationSettings(const ExtrapolationSettings& rawCfg) noexcept
    {
        const ExtrapolationSettings cfg = NormalizeExtrapolationSettings(rawCfg);
        Detail::VisitExtrapolationBindings(cfg, [](const auto& field, auto& global) noexcept { global = field; });
    }

}} // namespace OW::Config
