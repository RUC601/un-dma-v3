#pragma once

#include "Game/AimArchitecture.hpp"
#include "Game/HeroPerkRuntime.hpp"
#include "Utils/Config.hpp"
#include "Utils/InputLabels.hpp"
#include "output/InputOrchestrator.hpp"
#include "Game/Structs.hpp"
#include "Game/SkillConditions.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <tuple>

namespace OW {

namespace HeroSkillDetail {

enum class SequenceWorkerExitReason : std::uint8_t {
    Running,
    StopRequested,
    ActivationReleased,
    RuntimeChanged,
    AmmoBudget,
    OutputFailure
};

constexpr bool SequenceWorkerExitRequiresRelease(SequenceWorkerExitReason reason)
{
    return reason == SequenceWorkerExitReason::RuntimeChanged ||
        reason == SequenceWorkerExitReason::AmmoBudget ||
        reason == SequenceWorkerExitReason::OutputFailure;
}

// Returns true only when a sequence may enter its normal start/update path.
// A blocked sequence consumes one observed release tick before it can rearm.
constexpr bool AdvanceSequenceRearmGate(bool& blockedUntilRelease, bool held)
{
    if (!blockedUntilRelease)
        return true;
    if (!held)
        blockedUntilRelease = false;
    return false;
}

constexpr bool SequenceWorkerRuntimeMatches(std::uint64_t startGeneration,
                                            std::uint64_t currentGeneration,
                                            bool outputGateOpen)
{
    return outputGateOpen && startGeneration != 0 &&
        startGeneration == currentGeneration;
}

// A running sequence owns all lower-priority aim/fire producers. Merely
// holding an enabled sequence hotkey also reserves Trigger so an Always slot
// cannot inject shots while the sequence is waiting on an ammo/cooldown gate.
constexpr bool SequenceClaimsExecution(bool sequenceActive,
                                       bool activationHeld,
                                       ExecutionSource requester)
{
    return sequenceActive ||
        (activationHeld && requester == ExecutionSource::Trigger);
}

// Hero-skill tracking still exposes the legacy single-bone selector. Convert
// it explicitly so a temporary tracking overlay cannot inherit a multi-bone
// mask from the currently selected Aim Slot.
constexpr SkeletonBoneMask TrackingBoneMaskForSelection(int aimBone)
{
    switch (aimBone) {
    case Config::kAimBoneChest:
        return kSkeletonBoneChest;
    case Config::kAimBoneNeck:
        return kSkeletonBoneNeck;
    case Config::kAimBoneClosest:
        return kSkeletonBoneHead | kSkeletonBoneNeck | kSkeletonBoneChest;
    case Config::kAimBoneHead:
    default:
        return kSkeletonBoneHead;
    }
}

} // namespace HeroSkillDetail

enum class HeroSkillCategory {
    Skill,
    Ultimate
};

enum class HeroSkillInputAction {
    PrimaryFire,
    SecondaryFire,
    Ability1,
    Ability2,
    Ability3,
    Ultimate,
    Jump,
    Crouch,
    QuickMelee
};

using HeroSkillControlFlags = uint32_t;

namespace HeroSkillControls {
    inline constexpr HeroSkillControlFlags Enabled = 1u << 0;
    inline constexpr HeroSkillControlFlags Key = 1u << 1;
    inline constexpr HeroSkillControlFlags HealthThreshold = 1u << 2;
    inline constexpr HeroSkillControlFlags EnemyHealthThreshold = 1u << 3;
    inline constexpr HeroSkillControlFlags AllyHealthThreshold = 1u << 4;
    inline constexpr HeroSkillControlFlags Distance = 1u << 5;
    inline constexpr HeroSkillControlFlags Mode = 1u << 6;
    inline constexpr HeroSkillControlFlags CooldownGuard = 1u << 7;
    inline constexpr HeroSkillControlFlags Prediction = 1u << 8;
    inline constexpr HeroSkillControlFlags MinTargets = 1u << 9;
    inline constexpr HeroSkillControlFlags Radius = 1u << 10;
    inline constexpr HeroSkillControlFlags Cooldown = 1u << 11;
    inline constexpr HeroSkillControlFlags SequenceSteps = 1u << 12;
    inline constexpr HeroSkillControlFlags TrackingOverlay = 1u << 13;
    inline constexpr HeroSkillControlFlags PitchControl = 1u << 14;
    inline constexpr HeroSkillControlFlags PhaseTiming = 1u << 15;
    inline constexpr HeroSkillControlFlags AmmoGuard = 1u << 16;
    inline constexpr HeroSkillControlFlags EnemyHealthAbsolute = 1u << 17;
    inline constexpr HeroSkillControlFlags Bone = 1u << 18;
    inline constexpr HeroSkillControlFlags Hitbox = 1u << 19;
    inline constexpr HeroSkillControlFlags HealthAbsolute = 1u << 20;
    inline constexpr HeroSkillControlFlags ComboAction = 1u << 21;
    inline constexpr HeroSkillControlFlags PunchAssist = 1u << 22;
    inline constexpr HeroSkillControlFlags MeleeRange = 1u << 23;
    inline constexpr HeroSkillControlFlags PausePolicy = 1u << 24;
    inline constexpr HeroSkillControlFlags DefensiveConditions = 1u << 25;
    inline constexpr HeroSkillControlFlags HealthAction = 1u << 26;
    inline constexpr HeroSkillControlFlags TrajectoryAction = 1u << 27;
    inline constexpr HeroSkillControlFlags GroupCondition = 1u << 28;
    inline constexpr HeroSkillControlFlags DefensiveAction = 1u << 29;
    inline constexpr HeroSkillControlFlags LowAmmoRightClick = 1u << 30;
}

namespace HeroSkillHotkey {
    inline constexpr int RightMouse = 0;
    inline constexpr int LeftMouse = 1;
    inline constexpr int Mouse4 = 2;
    inline constexpr int Mouse5 = 3;
    inline constexpr int LeftShift = 4;
    inline constexpr int LeftAlt = 5;
    inline constexpr int VKey = 6;
    inline constexpr int LeftCtrl = 7;
    inline constexpr int Tab = 8;
    inline constexpr int EKey = 9;
    inline constexpr int QKey = 10;
    inline constexpr int FKey = 11;
    inline constexpr int CapsLock = 12;
    inline constexpr int Space = 13;
    inline constexpr int None = 14;
}

enum class SkillAutomation {
    None, Reticle, LowEnemyHealth, NormalInterrupt, FollowAim,
    RecastReturn, EmreJump, GenjiBlade, RecentDamageDeflect, HealthSurvival, ShieldBash,
    MercyBeam, LucioSong, ProjectileDefense, TracerBlinkTurn
};

struct HeroSkillDefinition {
    uint64_t heroId;
    const char* heroSlug;
    const char* skillId;
    const char* displayName;
    const char* iconSlug;
    HeroSkillInputAction inputAction;
    HeroSkillCategory category;
    HeroSkillControlFlags controls;
    Config::HeroSkillSettings defaultSettings;
    RuntimeVariantRequirement variantRequirement = RuntimeVariantRequirement::None;
    const char* variantId = "";
    const char* replacesSkillId = "";
    SkillAutomation automation = SkillAutomation::None;
    const char* castGroup = ""; // Manual/automatic variants spend the same ability.
};

inline constexpr bool HasHeroSkillControl(const HeroSkillDefinition& definition,
                                          HeroSkillControlFlags control)
{
    return (definition.controls & control) != 0;
}

inline constexpr const char* HeroSkillCategoryName(HeroSkillCategory category)
{
    return category == HeroSkillCategory::Ultimate ? "Ultimate" : "Skill";
}

inline constexpr int DefaultHeroSkillOutputHotkey(HeroSkillInputAction action)
{
    switch (action) {
    case HeroSkillInputAction::PrimaryFire: return HeroSkillHotkey::LeftMouse;
    case HeroSkillInputAction::SecondaryFire: return HeroSkillHotkey::RightMouse;
    case HeroSkillInputAction::Ability1: return HeroSkillHotkey::LeftShift;
    case HeroSkillInputAction::Ability2: return HeroSkillHotkey::EKey;
    case HeroSkillInputAction::Ability3: return HeroSkillHotkey::FKey;
    case HeroSkillInputAction::Ultimate: return HeroSkillHotkey::QKey;
    case HeroSkillInputAction::Jump: return HeroSkillHotkey::Space;
    case HeroSkillInputAction::Crouch: return HeroSkillHotkey::LeftCtrl;
    case HeroSkillInputAction::QuickMelee: return HeroSkillHotkey::VKey;
    default: return -1;
    }
}

inline constexpr int ResolveHeroSkillOutputHotkey(int configuredHotkey,
                                                  HeroSkillInputAction action)
{
    return Labels::IsHeroSkillOutputHotkey(configuredHotkey)
        ? configuredHotkey
        : DefaultHeroSkillOutputHotkey(action);
}

inline constexpr const char* HeroSkillInputActionName(HeroSkillInputAction action)
{
    switch (action) {
    case HeroSkillInputAction::PrimaryFire: return "Primary Fire";
    case HeroSkillInputAction::SecondaryFire: return "Secondary Fire";
    case HeroSkillInputAction::Ability1: return "Ability 1";
    case HeroSkillInputAction::Ability2: return "Ability 2";
    case HeroSkillInputAction::Ability3: return "Ability 3";
    case HeroSkillInputAction::Ultimate: return "Ultimate";
    case HeroSkillInputAction::Jump: return "Jump";
    case HeroSkillInputAction::Crouch: return "Crouch";
    case HeroSkillInputAction::QuickMelee: return "Quick Melee";
    default: return "Unknown";
    }
}

enum class HeroSkillRunState {
    InProgress,
    Completed,
    Cancelled
};

void RunInputSequence(const std::string& skillId,
                      const std::vector<Config::HeroSkillSequenceStep>& steps,
                      int key,
                      const Config::HeroSkillTrackingParams& trackingParams,
                      bool prediction,
                      const Config::HeroSkillSettings& phaseSettings,
                      bool ammoGuardEnabled,
                      int ammoGuardReserve);
HeroSkillRunState RunViewpointController(const std::string& skillId,
                                         const Config::HeroSkillSettings& params);
bool AnyInputSequenceActive();
bool AnyInputSequenceActivationHeld();
ExecutionToken ActiveInputSequenceToken();
bool ShouldBlockForActiveSequence(ExecutionSource requester);
bool ShouldPauseHeroAssist(ExecutionSource requester);
bool HasEnabledDefensiveHeroSkill(uint64_t heroId);
SkillConditions::ObservationNeeds HeroSkillObservationNeeds();
bool HeroSkillNeedsProjectileObservations(uint64_t localHero);
void CancelActiveSkill();
void ProcessHeroSkills();

inline Config::HeroSkillSettings MakeDoomfistRocketPunchDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.key = HeroSkillHotkey::Mouse4;
    settings.skillKey = HeroSkillHotkey::RightMouse;
    settings.enemyHealthThreshold = 100.0f;
    settings.distance = 15.0f;
    settings.prediction = true;
    settings.cooldownGuard = false;
    settings.tracking.fov = 30.0f;
    settings.tracking.bone = Config::kAimBoneChest;
    settings.tracking.hitbox = Config::kDefaultHitboxScalePercent;
    settings.tracking.behaviorRef = OW::Remake::BehaviorPresetRef{ OW::Remake::kBuiltInPresetSkillProjectile };
    return settings;
}

inline Config::HeroSkillSettings MakeAsheComboSequenceDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::Mouse4;
    settings.healthThreshold = 50.0f;
    settings.enemyHealthThreshold = 50.0f;
    settings.allyHealthThreshold = 50.0f;
    settings.distance = 30.0f;
    settings.mode = 0;
    settings.cooldown = 0.0f;
    settings.cooldownGuard = true;
    settings.prediction = true;
    settings.minTargets = 1;
    settings.radius = 0.0f;
    settings.tracking = {
        Config::kDefaultFovDeg,
        Config::kAimBoneHead,
        Config::kDefaultHitboxScalePercent,
        OW::Remake::BehaviorPresetRef{ OW::Remake::kBuiltInPresetSequenceCombo }
    };
    settings.sequencePhaseAwareTracking = true;
    settings.sequencePostFirePauseMs = 35.0f;
    settings.sequenceRecoveryMs = 0.0f;
    settings.sequencePostFireYawScale = 1.0f;
    settings.sequencePostFirePitchScale = 0.0f;
    settings.sequencePreFireBoostWindowMs = 0.0f;
    settings.sequencePreFireBoostScale = 1.0f;
    settings.ammoGuard = true;
    settings.ammoGuardReserve = 1;

    // AsheCombo::Runner owns semantic actions and checkpoint release handling.
    // Generic button tables remain available to other heroes only.
    settings.sequenceSteps.clear();
    return settings;
}

inline std::vector<Config::HeroSkillSequenceStep> MakeAsheBruteLeftSequenceSteps()
{
    // Experimental recovery pattern: keep right held through a scoped window and
    // over-sample left-click edges so the rate limiter can accept the first valid tap.
    return {
        { 0x01, 73, 1.0f, 0 },  // opening left press
        { 0x03, 11, 1.0f, 0 },  // right joins
        { 0x02, 95, 1.0f, 0 },  // left release, hold scoped state
        { 0x03, 18, 1.0f, 0 },
        { 0x02, 28, 1.0f, 0 },
        { 0x03, 18, 1.0f, 0 },
        { 0x02, 28, 1.0f, 0 },
        { 0x03, 18, 1.0f, 0 },
        { 0x02, 28, 1.0f, 0 },
        { 0x03, 18, 1.0f, 0 },
        { 0x02, 28, 1.0f, 0 },
        { 0x03, 18, 1.0f, 0 },
        { 0x02, 28, 1.0f, 0 },
        { 0x00, 16, 1.0f, 0 },  // release scope
        { 0x01, 34, 1.0f, 0 },  // hip-fire retry at the cycle boundary
        { 0x00, 87, 1.0f, 0 },
    };
}

inline std::vector<Config::HeroSkillSequenceStep> MakeAsheSpacedLeftSequenceSteps()
{
    // Experimental stable pattern: keep the 518 ms cycle, but space the scoped
    // left taps farther apart than the hand-measured baseline.
    return {
        { 0x01,  73, 1.0f, 0 },
        { 0x03,  11, 1.0f, 0 },
        { 0x02, 125, 1.0f, 0 },
        { 0x03,  24, 1.0f, 0 },
        { 0x02, 105, 1.0f, 0 },
        { 0x03,  24, 1.0f, 0 },
        { 0x02,  15, 1.0f, 0 },
        { 0x00,  16, 1.0f, 0 },
        { 0x01,  42, 1.0f, 0 },
        { 0x00,  83, 1.0f, 0 },
    };
}

inline Config::HeroSkillSettings MakeFrejaSequenceSetDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::Mouse4;
    settings.healthThreshold = 50.0f;
    settings.enemyHealthThreshold = 50.0f;
    settings.allyHealthThreshold = 50.0f;
    settings.distance = 30.0f;
    settings.mode = 0;
    settings.cooldown = 0.0f;
    settings.cooldownGuard = true;
    settings.prediction = true;
    settings.minTargets = 1;
    settings.radius = 0.0f;
    settings.tracking = {
        Config::kDefaultFovDeg,
        Config::kAimBoneChest,
        Config::kDefaultHitboxScalePercent,
        OW::Remake::BehaviorPresetRef{ OW::Remake::kBuiltInPresetSequenceCombo }
    };
    settings.ammoGuard = false;
    settings.ammoGuardReserve = 1;

    // Editable Freja placeholder: two primary taps, then a secondary hold/release.
    // Keep this visible in the UI so we can tune the timing after range tests.
    settings.sequenceSteps = {
        { 0x01,  45 },
        { 0x00, 110 },
        { 0x01,  45 },
        { 0x00, 110 },
        { 0x02, 180 },
        { 0x00, 180 },
    };
    return settings;
}

inline Config::HeroSkillSettings MakeGenjiDashComboDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::Mouse4;
    settings.healthThreshold = 50.0f;
    settings.enemyHealthThreshold = 100.0f;
    settings.allyHealthThreshold = 50.0f;
    settings.distance = 20.0f;
    settings.mode = 0;
    settings.cooldown = 0.0f;
    settings.cooldownGuard = true;
    settings.prediction = true;
    settings.minTargets = 1;
    settings.radius = 0.0f;
    settings.tracking = {
        30.0f,
        Config::kAimBoneHead,
        Config::kDefaultHitboxScalePercent,
        OW::Remake::BehaviorPresetRef{ OW::Remake::kBuiltInPresetSkillProjectile }
    };
    settings.projectileSpeed = 75.0f;
    settings.projectileRadius = 0.125f;
    settings.projectileGravity = false;
    settings.preFireDelayMs = 0.0f;
    return settings;
}

inline Config::HeroSkillSettings MakeZaryaPropelJumpDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::Mouse4;
    settings.skillKey = HeroSkillHotkey::RightMouse;
    settings.healthThreshold = 50.0f;
    settings.enemyHealthThreshold = 50.0f;
    settings.allyHealthThreshold = 50.0f;
    settings.distance = 30.0f;
    settings.mode = 0;
    settings.cooldown = 0.0f;
    settings.cooldownGuard = false;
    settings.prediction = false;
    settings.minTargets = 1;
    settings.radius = 0.0f;

    // Pitch down: duration-driven. Target angle / randomized duration -> speed.
    // fireDelayMs is the gap between the secondary-fire pulse and jump key.
    settings.pitchDownDurationMs = 45;
    settings.pitchDownDurationJitter = 10.0f;
    settings.pitchDownTargetAngle = 90.0f;
    settings.pitchUpOffsetJitter = 1.5f;
    settings.fireDelayMs = 50;
    settings.jumpKeyCode = VK_SPACE;
    return settings;
}

inline Config::HeroSkillSettings MakeZaryaReloadAmmoProbeDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::RightMouse;
    settings.cooldownGuard = false;
    settings.cooldown = 0.0f;
    settings.prediction = false;
    settings.ammoGuard = false;
    settings.ammoGuardReserve = 1;
    settings.zaryaAmmoSource = Config::kZaryaAmmoLeftHoldEstimate;
    settings.zaryaAmmoThreshold = 6;
    settings.zaryaAmmoJitter = 2;
    return settings;
}

inline Config::HeroSkillSettings MakeAutoMeleeDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::VKey;
    settings.skillKey = HeroSkillHotkey::VKey;
    settings.healthThreshold = 50.0f;
    settings.enemyHealthThreshold = 40.0f;
    settings.allyHealthThreshold = 50.0f;
    settings.distance = 3.0f;
    settings.mode = 0;
    settings.cooldown = 0.55f;
    settings.cooldownGuard = false;
    settings.prediction = false;
    settings.minTargets = 1;
    settings.radius = 0.0f;
    settings.tracking = {
        Config::kDefaultFovDeg,
        Config::kAimBoneClosest,
        Config::kMaxHitboxScalePercent,
        OW::Remake::BehaviorPresetRef{ OW::Remake::kBuiltInPresetSequenceCombo }
    };
    settings.ammoGuard = false;
    settings.ammoGuardReserve = 1;
    return settings;
}

inline Config::HeroSkillSettings MakeProjectileAimSkillDefaults(float distance,
                                                                float cooldown,
                                                                float projectileSpeed,
                                                                float projectileRadius,
                                                                float preFireDelayMs,
                                                                int skillKey = HeroSkillHotkey::LeftShift,
                                                                bool projectileGravity = false)
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::Mouse4;
    settings.skillKey = skillKey;
    settings.healthThreshold = 50.0f;
    settings.enemyHealthThreshold = 50.0f;
    settings.allyHealthThreshold = 50.0f;
    settings.distance = distance;
    settings.mode = 0;
    settings.cooldown = cooldown;
    settings.cooldownGuard = true;
    settings.prediction = true;
    settings.minTargets = 1;
    settings.radius = 0.0f;
    settings.tracking = {
        Config::kDefaultFovDeg,
        Config::kAimBoneChest,
        Config::kDefaultHitboxScalePercent,
        OW::Remake::BehaviorPresetRef{ OW::Remake::kBuiltInPresetSkillProjectile }
    };
    settings.projectileSpeed = projectileSpeed;
    settings.projectileRadius = projectileRadius;
    settings.projectileGravity = projectileGravity;
    settings.preFireDelayMs = preFireDelayMs;
    return settings;
}

inline Config::HeroSkillSettings MakeAnaSleepDartDefaults()
{
    Config::HeroSkillSettings settings =
        MakeProjectileAimSkillDefaults(45.0f, 14.0f, 60.0f, 0.2f, 320.0f);
    settings.enemyHealthThreshold = 100.0f;
    return settings;
}

inline Config::HeroSkillSettings MakeAnaBioticGrenadeDefaults()
{
    Config::HeroSkillSettings settings =
        MakeProjectileAimSkillDefaults(35.0f, 12.0f, 30.0f, 0.2f, 0.0f,
                                       HeroSkillHotkey::EKey, true);
    settings.enemyHealthThreshold = 100.0f;
    settings.radius = 4.0f;
    return settings;
}

inline Config::HeroSkillSettings MakeRoadhogChainHookDefaults()
{
    Config::HeroSkillSettings settings =
        MakeProjectileAimSkillDefaults(20.0f, 7.0f, 62.0f, 0.5f, 100.0f);
    settings.enemyHealthThreshold = 100.0f;
    return settings;
}

inline Config::HeroSkillSettings MakeTracerPulseBombDefaults()
{
    Config::HeroSkillSettings settings =
        MakeProjectileAimSkillDefaults(5.0f, 0.0f, 15.0f, 0.0f, 0.0f,
                                       HeroSkillHotkey::QKey, true);
    settings.enemyHealthThreshold = 100.0f;
    settings.radius = 3.0f;
    return settings;
}

inline Config::HeroSkillSettings MakeTracerRecallDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::EKey;
    settings.skillKey = HeroSkillHotkey::EKey;
    settings.healthThreshold = 30.0f;
    settings.cooldown = 12.0f;
    settings.cooldownGuard = true;
    return settings;
}

inline Config::HeroSkillSettings MakeTracerBlinkTurnDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::RightMouse;
    settings.skillKey = HeroSkillHotkey::RightMouse;
    settings.distance = 25.0f;
    settings.cooldown = 0.0f;
    settings.cooldownGuard = false;
    settings.prediction = false;
    settings.requireVisible = true;
    settings.tracking = {
        Config::kMaxFovDeg,
        Config::kAimBoneChest,
        Config::kDefaultHitboxScalePercent,
        OW::Remake::BehaviorPresetRef{ OW::Remake::kBuiltInPresetSkillProjectile }
    };
    settings.blinkTurnMode = Config::kBlinkTurnTargetReacquire;
    settings.blinkTurnDelayMs = 90;
    settings.blinkTurnWindowMs = 240;
    settings.blinkTurnInstantSnap = true;
    return settings;
}

inline Config::HeroSkillSettings MakeReaperWraithFormDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::LeftShift;
    settings.skillKey = HeroSkillHotkey::LeftShift;
    settings.healthThreshold = 30.0f;
    settings.distance = 30.0f;
    settings.cooldown = 8.0f;
    settings.cooldownGuard = true;
    return settings;
}

inline Config::HeroSkillSettings MakeReaperReloadCancelDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::VKey;
    settings.skillKey = HeroSkillHotkey::VKey;
    settings.cooldownGuard = false;
    settings.cooldown = 0.0f;
    return settings;
}

inline Config::HeroSkillSettings MakeZenyattaTranscendenceDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = false;
    settings.key = HeroSkillHotkey::QKey;
    settings.skillKey = HeroSkillHotkey::QKey;
    settings.distance = 15.0f;
    settings.cooldown = 0.0f;
    settings.cooldownGuard = true;
    return settings;
}

inline Config::HeroSkillSettings MakeSoldierHelixRocketsDefaults()
{
    return MakeProjectileAimSkillDefaults(40.0f, 6.0f, 50.0f, 0.32f, 0.0f,
                                          HeroSkillHotkey::RightMouse);
}

inline Config::HeroSkillSettings MakeEchoStickyBombsDefaults()
{
    return MakeProjectileAimSkillDefaults(35.0f, 6.0f, 50.0f, 0.2f, 0.0f,
                                          HeroSkillHotkey::RightMouse);
}

inline Config::HeroSkillSettings MakeBrigitteWhipShotDefaults()
{
    return MakeProjectileAimSkillDefaults(20.0f, 4.0f, 80.0f, 0.3f, 0.0f,
                                          HeroSkillHotkey::LeftShift);
}

inline Config::HeroSkillSettings MakeSigmaAccretionDefaults()
{
    return MakeProjectileAimSkillDefaults(35.0f, 10.0f, 37.5f, 0.5f, 0.0f,
                                          HeroSkillHotkey::EKey, true);
}

inline Config::HeroSkillSettings MakeHanzoStormArrowsDefaults()
{
    return MakeProjectileAimSkillDefaults(30.0f, 8.0f, 110.0f, 0.125f, 0.0f,
                                          HeroSkillHotkey::EKey, true);
}

inline Config::HeroSkillSettings MakeHealthActionDefaults(float hp, float cooldown)
{
    Config::HeroSkillSettings settings{};
    settings.healthThreshold = hp;
    settings.cooldown = cooldown;
    return settings;
}

inline Config::HeroSkillSettings MakePausePolicyDefaults()
{
    Config::HeroSkillSettings settings{};
    settings.enabled = true;
    return settings;
}

inline const HeroSkillDefinition kHeroSkillDefinitions[] = {
    {
        OW::eHero::HERO_ASHE,
        "ashe",
        "coach-gun",
        "Coach Gun",
        "coach-gun",
        HeroSkillInputAction::Ability1,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown,
        { false, HeroSkillHotkey::LeftShift, 50.0f, 50.0f, 50.0f, 15.0f, 0, 10.0f, true, true, static_cast<int>(OW::PredictionAlgorithm::BallisticIntercept), 1, 0.0f }
    },
    {
        OW::eHero::HERO_HANJO,
        "hanzo",
        "storm-arrows",
        "Storm Arrows",
        "storm-arrows",
        HeroSkillInputAction::Ability2,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::CooldownGuard |
            HeroSkillControls::Prediction | HeroSkillControls::Cooldown |
            HeroSkillControls::TrackingOverlay | HeroSkillControls::TrajectoryAction,
        MakeHanzoStormArrowsDefaults()
    },
    {
        OW::eHero::HERO_ASHE,
        "ashe",
        "fire-pattern",
        "Fire Pattern",
        "the-viper",
        HeroSkillInputAction::PrimaryFire,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown |
            HeroSkillControls::AmmoGuard |
            HeroSkillControls::TrackingOverlay |
            HeroSkillControls::SequenceSteps,
        MakeAsheComboSequenceDefaults()
    },
    {
        OW::eHero::HERO_FREJA,
        "freja",
        "sequence-set",
        "Sequence Set",
        "quick-dash",
        HeroSkillInputAction::PrimaryFire,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown |
            HeroSkillControls::AmmoGuard | HeroSkillControls::TrackingOverlay |
            HeroSkillControls::SequenceSteps,
        MakeFrejaSequenceSetDefaults()
    },
    // Hanzo Lunge (double-jump) has no runtime handler; omitted so no inert UI card appears.
    {
        OW::eHero::HERO_GENJI,
        "genji",
        "dash-combo",
        "Dash Combo",
        "swift-strike",
        HeroSkillInputAction::Ability1,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Prediction |
            HeroSkillControls::Cooldown | HeroSkillControls::TrackingOverlay |
            HeroSkillControls::ComboAction,
        MakeGenjiDashComboDefaults()
    },
    {
        OW::eHero::HERO_GENJI,
        "genji",
        "swift-strike",
        "Swift Strike",
        "swift-strike",
        HeroSkillInputAction::Ability1,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown,
        { false, HeroSkillHotkey::LeftShift, 50.0f, 45.0f, 50.0f, 15.0f, 0, 8.0f, true, true, static_cast<int>(OW::PredictionAlgorithm::BallisticIntercept), 1, 0.0f }
    },
    {
        OW::eHero::HERO_GENJI,
        "genji",
        "deflect",
        "Deflect",
        "deflect",
        HeroSkillInputAction::Ability2,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::HealthThreshold | HeroSkillControls::CooldownGuard |
            HeroSkillControls::Cooldown,
        { false, HeroSkillHotkey::EKey, 60.0f, 50.0f, 50.0f, 30.0f, 0, 8.0f, true, true, static_cast<int>(OW::PredictionAlgorithm::BallisticIntercept), 1, 0.0f }
    },
    {
        OW::eHero::HERO_ANA,
        "ana",
        "sleep-dart",
        "Sleep Dart",
        "sleep-dart",
        HeroSkillInputAction::Ability1,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Prediction |
            HeroSkillControls::MinTargets | HeroSkillControls::Cooldown |
            HeroSkillControls::TrackingOverlay,
        MakeAnaSleepDartDefaults()
    },
    {
        OW::eHero::HERO_SOLDIER76,
        "soldier-76",
        "helix-rockets",
        "Helix Rockets",
        "helix-rockets",
        HeroSkillInputAction::SecondaryFire,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Prediction |
            HeroSkillControls::Cooldown | HeroSkillControls::TrackingOverlay,
        MakeSoldierHelixRocketsDefaults()
    },
    {
        OW::eHero::HERO_ANA,
        "ana",
        "biotic-grenade",
        "Biotic Grenade",
        "biotic-grenade",
        HeroSkillInputAction::Ability2,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold |
            HeroSkillControls::Distance | HeroSkillControls::CooldownGuard |
            HeroSkillControls::Prediction | HeroSkillControls::Radius |
            HeroSkillControls::Cooldown | HeroSkillControls::TrackingOverlay |
            HeroSkillControls::TrajectoryAction,
        MakeAnaBioticGrenadeDefaults()
    },
    {
        OW::eHero::HERO_ZARYA,
        "zarya",
        "propel-jump",
        "Propel Jump",
        "particle-cannon-alt-fire",
        HeroSkillInputAction::SecondaryFire,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown |
            HeroSkillControls::PitchControl | HeroSkillControls::PhaseTiming,
        MakeZaryaPropelJumpDefaults()
    },
    {
        OW::eHero::HERO_ZARYA,
        "zarya",
        "reload-ammo-probe",
        "Low Ammo Right Click",
        "particle-cannon-alt-fire",
        HeroSkillInputAction::SecondaryFire,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::LowAmmoRightClick,
        MakeZaryaReloadAmmoProbeDefaults()
    },
    {
        OW::eHero::HERO_ECHO,
        "echo",
        "sticky-bombs",
        "Sticky Bombs",
        "sticky-bombs",
        HeroSkillInputAction::SecondaryFire,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Prediction |
            HeroSkillControls::Cooldown | HeroSkillControls::TrackingOverlay,
        MakeEchoStickyBombsDefaults()
    },
    {
        OW::eHero::HERO_ROADHOG,
        "roadhog",
        "chain-hook",
        "Chain Hook",
        "chain-hook",
        HeroSkillInputAction::Ability1,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Prediction |
            HeroSkillControls::Cooldown | HeroSkillControls::TrackingOverlay,
        MakeRoadhogChainHookDefaults()
    },
    {
        OW::eHero::HERO_DOOMFIST,
        "doomfist",
        "rocket-punch",
        "Rocket Punch",
        "rocket-punch",
        HeroSkillInputAction::SecondaryFire,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::Prediction | HeroSkillControls::PunchAssist,
        MakeDoomfistRocketPunchDefaults()
    },
    {
        OW::eHero::HERO_REAPER,
        "reaper",
        "wraith-form",
        "Wraith Form",
        "wraith-form",
        HeroSkillInputAction::Ability1,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled |
            HeroSkillControls::HealthAbsolute |
            HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard |
            HeroSkillControls::Cooldown,
        MakeReaperWraithFormDefaults()
    },
    {
        OW::eHero::HERO_BRIGITTE,
        "brigitte",
        "whip-shot",
        "Whip Shot",
        "whip-shot",
        HeroSkillInputAction::Ability1,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Prediction |
            HeroSkillControls::Cooldown | HeroSkillControls::TrackingOverlay,
        MakeBrigitteWhipShotDefaults()
    },
    {
        OW::eHero::HERO_SIGMA,
        "sigma",
        "accretion",
        "Accretion",
        "accretion",
        HeroSkillInputAction::Ability2,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Prediction |
            HeroSkillControls::Cooldown | HeroSkillControls::TrackingOverlay,
        MakeSigmaAccretionDefaults()
    },
    {
        OW::eHero::HERO_TRACER,
        "tracer",
        "recall",
        "Recall",
        "recall",
        HeroSkillInputAction::Ability2,
        HeroSkillCategory::Skill,
        HeroSkillControls::Enabled |
            HeroSkillControls::HealthAbsolute | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard |
            HeroSkillControls::Cooldown,
        MakeTracerRecallDefaults()
    },
    {
        OW::eHero::HERO_ZENYATTA,
        "zenyatta",
        "transcendence",
        "Transcendence",
        "transcendence",
        HeroSkillInputAction::Ultimate,
        HeroSkillCategory::Ultimate,
        HeroSkillControls::Enabled |
            HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard |
            HeroSkillControls::Cooldown,
        MakeZenyattaTranscendenceDefaults()
    },
    {
        OW::eHero::HERO_TRACER,
        "tracer",
        "pulse-bomb",
        "Pulse Bomb",
        "pulse-bomb",
        HeroSkillInputAction::Ultimate,
        HeroSkillCategory::Ultimate,
        HeroSkillControls::Enabled | HeroSkillControls::Key |
            HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Prediction |
            HeroSkillControls::Radius | HeroSkillControls::TrackingOverlay,
        MakeTracerPulseBombDefaults()
    }
};

struct HeroSkillHeroEntry {
    uint64_t heroId;
    const char* heroSlug;
};

inline constexpr HeroSkillHeroEntry kHeroSkillAutoMeleeHeroes[] = {
    { OW::eHero::HERO_TRACER,       "tracer" },
    { OW::eHero::HERO_WIDOWMAKER,   "widowmaker" },
    { OW::eHero::HERO_SOLDIER76,    "soldier-76" },
    { OW::eHero::HERO_GENJI,        "genji" },
    { OW::eHero::HERO_HANJO,        "hanzo" },
    { OW::eHero::HERO_MCCREE,       "cassidy" },
    { OW::eHero::HERO_PHARAH,       "pharah" },
    { OW::eHero::HERO_REAPER,       "reaper" },
    { OW::eHero::HERO_SOMBRA,       "sombra" },
    { OW::eHero::HERO_SYMMETRA,     "symmetra" },
    { OW::eHero::HERO_TORBJORN,     "torbjorn" },
    { OW::eHero::HERO_BASTION,      "bastion" },
    { OW::eHero::HERO_JUNKRAT,      "junkrat" },
    { OW::eHero::HERO_MEI,          "mei" },
    { OW::eHero::HERO_ASHE,         "ashe" },
    { OW::eHero::HERO_SOJOURN,      "sojourn" },
    { OW::eHero::HERO_VENTURE,      "venture" },
    { OW::eHero::HERO_ECHO,         "echo" },
    { OW::eHero::HERO_EMRE,         "emre" },
    { OW::eHero::HERO_FREJA,        "freja" },
    { OW::eHero::HERO_SIERRA,       "sierra" },
    { OW::eHero::HERO_VENDETTA,     "vendetta" },
    { OW::eHero::HERO_ANRAN,        "anran" },
    { OW::eHero::HERO_SHION,        "shion" },
    { OW::eHero::HERO_HUDSON,       "hudson" },
    { OW::eHero::HERO_REINHARDT,    "reinhardt" },
    { OW::eHero::HERO_WINSTON,      "winston" },
    { OW::eHero::HERO_ZARYA,        "zarya" },
    { OW::eHero::HERO_DVA,          "dva" },
    { OW::eHero::HERO_DMON,         "dmon" },
    { OW::eHero::HERO_DOMINA,       "domina" },
    { OW::eHero::HERO_DOCTRINE,     "doctrine" },
    { OW::eHero::HERO_ROADHOG,      "roadhog" },
    { OW::eHero::HERO_ORISA,        "orisa" },
    { OW::eHero::HERO_WRECKINGBALL, "wrecking-ball" },
    { OW::eHero::HERO_SIGMA,        "sigma" },
    { OW::eHero::HERO_DOOMFIST,     "doomfist" },
    { OW::eHero::HERO_RAMATTRA,     "ramattra" },
    { OW::eHero::HERO_JUNKERQUEEN,  "junker-queen" },
    { OW::eHero::HERO_MAUGA,        "mauga" },
    { OW::eHero::HERO_HAZARD,       "hazard" },
    { OW::eHero::HERO_MERCY,        "mercy" },
    { OW::eHero::HERO_LUCIO,        "lucio" },
    { OW::eHero::HERO_ZENYATTA,     "zenyatta" },
    { OW::eHero::HERO_ANA,          "ana" },
    { OW::eHero::HERO_BRIGITTE,     "brigitte" },
    { OW::eHero::HERO_MOIRA,        "moira" },
    { OW::eHero::HERO_BAPTISTE,     "baptiste" },
    { OW::eHero::HERO_KIRIKO,       "kiriko" },
    { OW::eHero::HERO_LIFEWEAVER,   "lifeweaver" },
    { OW::eHero::HERO_ILLARI,       "illari" },
    { OW::eHero::HERO_MIZUKI,       "mizuki" },
    { OW::eHero::HERO_JUNO,         "juno" },
    { OW::eHero::HERO_WUYANG,       "wuyang" },
    { OW::eHero::HERO_JETPACKCAT,   "jetpack-cat" },
};

inline size_t AutoMeleeHeroDefinitionCount()
{
    return sizeof(kHeroSkillAutoMeleeHeroes) / sizeof(kHeroSkillAutoMeleeHeroes[0]);
}

inline const std::vector<HeroSkillDefinition>& AllHeroSkillDefinitions()
{
    static const std::vector<HeroSkillDefinition> definitions = [] {
        std::vector<HeroSkillDefinition> result;
        result.reserve(
            sizeof(kHeroSkillDefinitions) / sizeof(kHeroSkillDefinitions[0]) +
            AutoMeleeHeroDefinitionCount());

        for (const HeroSkillDefinition& definition : kHeroSkillDefinitions)
            result.push_back(definition);

        // New actions reuse the existing runtime and hero action-key mapping.
        const auto health = [&](uint64_t hero, const char* slug, const char* id,
                                const char* name, HeroSkillInputAction action, float hp, float cd) {
            auto settings = MakeHealthActionDefaults(hp, cd);
            settings.key = settings.skillKey = DefaultHeroSkillOutputHotkey(action);
            result.push_back({hero, slug, id, name, id, action, HeroSkillCategory::Skill,
                HeroSkillControls::Enabled | HeroSkillControls::HealthAbsolute |
                HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown |
                HeroSkillControls::HealthAction, settings});
        };
        health(eHero::HERO_BAPTISTE, "baptiste", "regenerative-burst", "Regenerative Burst", HeroSkillInputAction::Ability1, 120, 12);
        health(eHero::HERO_JETPACKCAT, "jetpack-cat", "purr", "Purr", HeroSkillInputAction::Ability2, 120, 12);
        health(eHero::HERO_JUNKERQUEEN, "junker-queen", "commanding-shout", "Commanding Shout", HeroSkillInputAction::Ability1, 200, 10);
        health(eHero::HERO_MEI, "mei", "cryo-freeze", "Cryo-Freeze", HeroSkillInputAction::Ability1, 100, 12);
        health(eHero::HERO_MOIRA, "moira", "fade", "Fade", HeroSkillInputAction::Ability1, 80, 6);
        health(eHero::HERO_ORISA, "orisa", "fortify", "Fortify", HeroSkillInputAction::Ability1, 200, 15.5f);
        health(eHero::HERO_SOLDIER76, "soldier-76", "biotic-field", "Biotic Field", HeroSkillInputAction::Ability2, 100, 15);
        health(eHero::HERO_VENTURE, "venture", "burrow", "Burrow", HeroSkillInputAction::Ability1, 100, 8);
        // No documented health default for Anran: zero leaves the threshold inert.
        health(eHero::HERO_ANRAN, "anran", "dancing-blaze", "Dancing Blaze", HeroSkillInputAction::Ability2, 0, 8);
        // Pure 1106 0xE5520 / 0xE4DD0. The common health default is 40%.
        const auto survival = [&](uint64_t hero, const char* slug, const char* id,
                                  const char* name, HeroSkillInputAction action, float interval) {
            auto settings = MakeHealthActionDefaults(40, interval);
            settings.key = settings.skillKey = DefaultHeroSkillOutputHotkey(action);
            result.push_back({hero,slug,id,name,id,action,
                action == HeroSkillInputAction::Ultimate ? HeroSkillCategory::Ultimate : HeroSkillCategory::Skill,
                HeroSkillControls::Enabled | HeroSkillControls::HealthThreshold |
                HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown | HeroSkillControls::HealthAction,settings});
            result.back().automation = SkillAutomation::HealthSurvival;
        };
        survival(eHero::HERO_WINSTON,"winston","barrier-projector","Barrier Projector",HeroSkillInputAction::Ability2,10);
        survival(eHero::HERO_ZARYA,"zarya","particle-barrier","Particle Barrier",HeroSkillInputAction::Ability1,12);
        survival(eHero::HERO_ROADHOG,"roadhog","take-a-breather","Take a Breather (Tap)",HeroSkillInputAction::Ability2,4);
        survival(eHero::HERO_SIGMA,"sigma","kinetic-grasp","Kinetic Grasp",HeroSkillInputAction::Ability1,12);
        survival(eHero::HERO_ZENYATTA,"zenyatta","transcendence-self","Transcendence (Self Health)",HeroSkillInputAction::Ultimate,1);
        const auto groupHeal = [&](uint64_t hero, const char* slug, const char* id,
                                   const char* name, const char* icon, HeroSkillInputAction action, float cd) {
            auto settings = MakeHealthActionDefaults(0, cd);
            settings.key = settings.skillKey = DefaultHeroSkillOutputHotkey(action);
            settings.allyHealthThreshold = 50;
            settings.minTargets = 2;
            settings.radius = 0; // No measured range in the supplied screenshots: set before enabling.
            result.push_back({hero, slug, id, name, icon, action, HeroSkillCategory::Skill,
                HeroSkillControls::Enabled | HeroSkillControls::AllyHealthThreshold |
                HeroSkillControls::MinTargets | HeroSkillControls::Radius |
                HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown |
                HeroSkillControls::GroupCondition, settings});
        };
        groupHeal(eHero::HERO_BAPTISTE, "baptiste", "regenerative-burst-allies", "Regenerative Burst (Allies)",
            "regenerative-burst", HeroSkillInputAction::Ability1, 12);
        groupHeal(eHero::HERO_JETPACKCAT, "jetpack-cat", "purr-allies", "Purr (Allies)",
            "purr", HeroSkillInputAction::Ability2, 12);
        auto emp = MakeHealthActionDefaults(0, 0);
        emp.key = emp.skillKey = HeroSkillHotkey::QKey;
        emp.radius = 15;
        emp.minTargets = 3;
        result.push_back({eHero::HERO_SOMBRA, "sombra", "emp", "EMP", "emp",
            HeroSkillInputAction::Ultimate, HeroSkillCategory::Ultimate,
            HeroSkillControls::Enabled | HeroSkillControls::MinTargets | HeroSkillControls::Radius |
            HeroSkillControls::CooldownGuard | HeroSkillControls::GroupCondition, emp});
        auto meteor = MakeHealthActionDefaults(150, 0);
        meteor.key = meteor.skillKey = HeroSkillHotkey::QKey;
        result.push_back({eHero::HERO_DOOMFIST, "doomfist", "meteor-strike", "Meteor Strike", "meteor-strike",
            HeroSkillInputAction::Ultimate, HeroSkillCategory::Ultimate,
            HeroSkillControls::Enabled | HeroSkillControls::HealthAbsolute |
            HeroSkillControls::CooldownGuard | HeroSkillControls::HealthAction, meteor});

        const auto projectile = [&](uint64_t hero, const char* slug, const char* id, const char* name,
                                    HeroSkillInputAction action, Config::HeroSkillSettings settings) {
            settings.enemyHealthThreshold = 100;
            HeroSkillDefinition definition{hero, slug, id, name, id, action, HeroSkillCategory::Skill,
                HeroSkillControls::Enabled | HeroSkillControls::Key |
                HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Distance |
                HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown |
                HeroSkillControls::Prediction | HeroSkillControls::TrackingOverlay |
                HeroSkillControls::TrajectoryAction, settings};
            const auto existing = std::find_if(result.begin(),result.end(),[&](const auto& item) {
                return item.heroId == hero && std::string(item.skillId) == id;
            });
            if (existing == result.end()) result.push_back(definition);
            else *existing = definition;
        };
        projectile(eHero::HERO_JUNKERQUEEN, "junker-queen", "jagged-blade", "Jagged Blade",
            HeroSkillInputAction::SecondaryFire,
            MakeProjectileAimSkillDefaults(20, 6, 35, 0, 0, HeroSkillHotkey::RightMouse, true));
        projectile(eHero::HERO_ORISA, "orisa", "energy-javelin", "Energy Javelin",
            HeroSkillInputAction::SecondaryFire,
            MakeProjectileAimSkillDefaults(40, 6, 70, 0, 304, HeroSkillHotkey::RightMouse, true));

        // Data notes and per-source values: docs/un-dma-v2/SKILL_IMPLEMENTATION_20261111.zh-CN.md.
        projectile(eHero::HERO_MIZUKI, "mizuki", "binding-chain", "Binding Chain", HeroSkillInputAction::Ability2,
            MakeProjectileAimSkillDefaults(20,12,60,0.3f,0,HeroSkillHotkey::EKey));
        projectile(eHero::HERO_SIERRA, "sierra", "tracking-shot", "Tracking Shot", HeroSkillInputAction::SecondaryFire,
            MakeProjectileAimSkillDefaults(60,10,140,0,0,HeroSkillHotkey::RightMouse));
        projectile(eHero::HERO_BASTION, "bastion", "a-36-tactical-grenade", "Tactical Grenade", HeroSkillInputAction::SecondaryFire,
            MakeProjectileAimSkillDefaults(35,8,40,0,0,HeroSkillHotkey::RightMouse,true));
        projectile(eHero::HERO_ZARYA, "zarya", "particle-bomb", "Particle Bomb Assist", HeroSkillInputAction::SecondaryFire,
            MakeProjectileAimSkillDefaults(40,1,25,0,0,HeroSkillHotkey::RightMouse,true));
        projectile(eHero::HERO_GENJI, "genji", "manual-fan", "Manual Fan", HeroSkillInputAction::SecondaryFire,
            MakeProjectileAimSkillDefaults(10,0.85f,75,0.125f,0,HeroSkillHotkey::RightMouse));
        projectile(eHero::HERO_SOMBRA,"sombra","cyberspace","Cyberspace Assist",HeroSkillInputAction::Ability1,
            MakeProjectileAimSkillDefaults(30,13,50,0.3f,450,HeroSkillHotkey::LeftShift));
        auto coach=MakeProjectileAimSkillDefaults(15,10,0,0,160,HeroSkillHotkey::LeftShift);
        coach.prediction=false;
        projectile(eHero::HERO_ASHE,"ashe","coach-gun","Coach Gun Assist",HeroSkillInputAction::Ability1,coach);
        for (auto& definition : result)
            if (definition.heroId == eHero::HERO_ASHE && std::string(definition.skillId) == "coach-gun")
                definition.controls &= ~HeroSkillControls::Prediction;
        for (auto& d : result) {
            if (std::string(d.skillId)=="swift-strike") {
                d.controls |= HeroSkillControls::TrackingOverlay | HeroSkillControls::EnemyHealthAbsolute | HeroSkillControls::TrajectoryAction;
                d.controls &= ~(HeroSkillControls::EnemyHealthThreshold | HeroSkillControls::Prediction);
                d.defaultSettings = MakeProjectileAimSkillDefaults(15,8,0,0,0,HeroSkillHotkey::LeftShift);
                d.defaultSettings.prediction = false;
                d.defaultSettings.enemyHealthThreshold = 70;
                d.castGroup = "swift-strike";
            }
        }
        auto addAuto = [&](uint64_t hero,const char* source,const char* id,const char* name,SkillAutomation mode) {
            for (size_t i=0;i<result.size();++i) {
                if(result[i].heroId!=hero || std::string(result[i].skillId)!=source) continue;
                auto copy=result[i];
                copy.skillId=id;copy.displayName=name;copy.automation=mode;copy.castGroup=source;
                copy.defaultSettings.enabled=false;
                if(mode==SkillAutomation::NormalInterrupt)copy.defaultSettings.normalThreatMask=55;
                copy.controls &= ~HeroSkillControls::Key;
                result.push_back(copy);return;
            }
        };
        auto blade = MakeProjectileAimSkillDefaults(20,0,0,0,0,HeroSkillHotkey::QKey);
        blade.key = HeroSkillHotkey::QKey;
        blade.prediction = false;
        blade.enemyHealthThreshold = 100;
        blade.tracking.fov = Config::kMaxFovDeg;
        blade.tracking.behaviorRef = OW::Remake::BehaviorPresetRef{ OW::Remake::kBuiltInPresetSequenceCombo };
        blade.targetPriority = 2;
        result.push_back({eHero::HERO_GENJI,"genji","dragonblade","Dragonblade Assist","dragonblade",
            HeroSkillInputAction::Ultimate,HeroSkillCategory::Ultimate,
            HeroSkillControls::Enabled | HeroSkillControls::Distance | HeroSkillControls::TrackingOverlay,blade});
        result.back().automation = SkillAutomation::GenjiBlade;
        addAuto(eHero::HERO_GENJI,"swift-strike","auto-swift-strike","Auto Swift Strike",SkillAutomation::LowEnemyHealth);
        addAuto(eHero::HERO_GENJI,"manual-fan","auto-fan","Auto Fan",SkillAutomation::Reticle);
        addAuto(eHero::HERO_ROADHOG,"chain-hook","reticle-hook","On-target Chain Hook",SkillAutomation::Reticle);
        addAuto(eHero::HERO_SIERRA,"tracking-shot","tracking-shot-follow","Tracking Shot Follow-up",SkillAutomation::FollowAim);
        for (const auto& spec : std::array{
            std::tuple{eHero::HERO_ANA,"sleep-dart","auto-sleep-normal","Sleep Dart Interrupt (Skills)"},
            std::tuple{eHero::HERO_ROADHOG,"chain-hook","auto-hook-normal","Chain Hook Interrupt (Skills)"},
            std::tuple{eHero::HERO_ORISA,"energy-javelin","auto-javelin-normal","Javelin Interrupt (Skills)"},
            std::tuple{eHero::HERO_SIGMA,"accretion","auto-rock-normal","Accretion Interrupt (Skills)"}}) {
            addAuto(std::get<0>(spec),std::get<1>(spec),std::get<2>(spec),std::get<3>(spec),SkillAutomation::NormalInterrupt);
        }
        addAuto(eHero::HERO_MIZUKI,"binding-chain","auto-binding-chain","Auto Binding Chain",SkillAutomation::LowEnemyHealth);
        for (auto& d : result) if(std::string(d.skillId)=="auto-binding-chain")d.defaultSettings.enemyHealthThreshold=100;
        auto returnSettings=MakeHealthActionDefaults(100,0.5f);
        returnSettings.key=returnSettings.skillKey=HeroSkillHotkey::LeftShift;
        result.push_back({eHero::HERO_MIZUKI,"mizuki","katashiro-return","Katashiro Return","katashiro-return",
            HeroSkillInputAction::Ability1,HeroSkillCategory::Skill,
            HeroSkillControls::Enabled | HeroSkillControls::HealthAbsolute,returnSettings});
        result.back().automation=SkillAutomation::RecastReturn;
        auto jump=MakeZaryaPropelJumpDefaults();jump.cooldown=12;jump.cooldownGuard=true;
        jump.key=HeroSkillHotkey::Mouse4;jump.skillKey=HeroSkillHotkey::EKey;
        result.push_back({eHero::HERO_EMRE,"emre","super-jump","Super Jump","cyber-frag",HeroSkillInputAction::Ability2,
            HeroSkillCategory::Skill,HeroSkillControls::Enabled | HeroSkillControls::Key | HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown,jump});
        result.back().automation=SkillAutomation::EmreJump;
        // Current healing radius from Overlab; old explicit user values remain authoritative.
        for (auto& d : result) {
            if(std::string(d.skillId)=="regenerative-burst-allies")d.defaultSettings.radius=12;
            if(std::string(d.skillId)=="purr-allies")d.defaultSettings.radius=10;
            if(std::string(d.skillId)=="deflect") {
                d.controls = HeroSkillControls::Enabled | HeroSkillControls::HealthThreshold |
                    HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown | HeroSkillControls::HealthAction;
                d.defaultSettings.healthThreshold=60;
                d.defaultSettings.cooldown=8;
            }
            if(std::string(d.skillId)=="dancing-blaze") {
                d.controls |= HeroSkillControls::DefensiveAction | HeroSkillControls::DefensiveConditions |
                    HeroSkillControls::Distance;
                d.defaultSettings.normalThreatMask=2; // Only hook is requested for this response.
                d.defaultSettings.distance=20;
            }
        }

        auto damageDeflect = MakeHealthActionDefaults(65, 8);
        damageDeflect.key = damageDeflect.skillKey = HeroSkillHotkey::EKey;
        damageDeflect.distance = 20;
        result.push_back({eHero::HERO_GENJI,"genji","deflect-recent-damage","Deflect (Recent Damage)","deflect",
            HeroSkillInputAction::Ability2,HeroSkillCategory::Skill,
            HeroSkillControls::Enabled | HeroSkillControls::HealthThreshold | HeroSkillControls::Distance |
            HeroSkillControls::CooldownGuard | HeroSkillControls::Cooldown | HeroSkillControls::HealthAction,
            damageDeflect});
        result.back().automation = SkillAutomation::RecentDamageDeflect;
        result.back().castGroup = "deflect";

        auto bash = MakeProjectileAimSkillDefaults(8.5f,5,0,0,0,HeroSkillHotkey::LeftMouse);
        bash.prediction = false;
        bash.enemyHealthThreshold = 100;
        result.push_back({eHero::HERO_BRIGITTE,"brigitte","shield-bash","Shield Bash (On Target)","shield-bash",
            HeroSkillInputAction::PrimaryFire,HeroSkillCategory::Skill,
            HeroSkillControls::Enabled | HeroSkillControls::Distance | HeroSkillControls::Cooldown |
            HeroSkillControls::TrackingOverlay,bash});
        result.back().automation = SkillAutomation::ShieldBash;

        auto beam = MakeHealthActionDefaults(90, 0);
        beam.key = HeroSkillHotkey::Mouse4;
        beam.skillKey = HeroSkillHotkey::LeftMouse;
        result.push_back({eHero::HERO_MERCY,"mercy","beam-switch","Healing / Damage Boost","caduceus-staff",
            HeroSkillInputAction::PrimaryFire,HeroSkillCategory::Skill,
            HeroSkillControls::Enabled | HeroSkillControls::Key | HeroSkillControls::AllyHealthThreshold,beam});
        result.back().defaultSettings.allyHealthThreshold = 90;
        result.back().automation = SkillAutomation::MercyBeam;

        auto song = MakeHealthActionDefaults(0, 0);
        song.key = song.skillKey = HeroSkillHotkey::LeftShift;
        song.allyHealthThreshold = 90; song.minTargets = 1; song.radius = 12;
        song.assistanceDelayMs = 800;
        result.push_back({eHero::HERO_LUCIO,"lucio","crossfade","Automatic Crossfade","crossfade",
            HeroSkillInputAction::Ability1,HeroSkillCategory::Skill,
            HeroSkillControls::Enabled | HeroSkillControls::AllyHealthThreshold |
            HeroSkillControls::MinTargets | HeroSkillControls::Radius,song});
        result.back().automation = SkillAutomation::LucioSong;

        // Existing low-health cards keep their thresholds and saved settings.
        // Incoming projectiles use a distinct whitelist, but the same action/cooldown.
        for (auto& d : result) {
            if ((d.heroId == eHero::HERO_GENJI && std::string(d.skillId) == "deflect") ||
                (d.heroId == eHero::HERO_SIGMA && std::string(d.skillId) == "kinetic-grasp")) {
                d.automation = SkillAutomation::ProjectileDefense;
                d.controls |= HeroSkillControls::Distance;
                d.defaultSettings.distance = 10;
            }
        }
        const auto defense = [&](uint64_t hero, const char* slug, const char* id,
                                 const char* name, HeroSkillInputAction action, float interval) {
            auto s = MakeHealthActionDefaults(40, interval);
            s.key = s.skillKey = DefaultHeroSkillOutputHotkey(action);
            s.healthTriggerEnabled = false; s.distance = 10; s.automaticAim = false;
            s.projectileThreatEnabled = true;
            s.tracking = MakeProjectileAimSkillDefaults(10,interval,0,0,0).tracking;
            s.tracking.fov = 180;
            result.push_back({hero,slug,id,name,id,action,HeroSkillCategory::Skill,
                HeroSkillControls::Enabled | HeroSkillControls::HealthThreshold | HeroSkillControls::Distance |
                HeroSkillControls::Cooldown | HeroSkillControls::CooldownGuard,s});
            result.back().automation = SkillAutomation::ProjectileDefense;
        };
        defense(eHero::HERO_DVA,"dva","defense-matrix","Defense Matrix",HeroSkillInputAction::SecondaryFire,1);
        result.back().controls |= HeroSkillControls::TrackingOverlay;
        defense(eHero::HERO_ORISA,"orisa","javelin-spin","Javelin Spin",HeroSkillInputAction::Ability2,8);

        result.push_back({
            eHero::HERO_TRACER, "tracer", "blink-turn", "Blink Turn (180)", "blink",
            HeroSkillInputAction::SecondaryFire, HeroSkillCategory::Skill,
            HeroSkillControls::Enabled | HeroSkillControls::Key |
                HeroSkillControls::Distance | HeroSkillControls::TrackingOverlay,
            MakeTracerBlinkTurnDefaults()
        });
        result.back().automation = SkillAutomation::TracerBlinkTurn;

        result.push_back({
            eHero::HERO_REAPER, "reaper", "reload-cancel", "Reload Cancel", "hellfire-shotguns",
            HeroSkillInputAction::QuickMelee, HeroSkillCategory::Skill,
            HeroSkillControls::Enabled,
            MakeReaperReloadCancelDefaults()
        });

        for (const auto hero : {eHero::HERO_REAPER, eHero::HERO_TRACER, eHero::HERO_MEI,
                                eHero::HERO_VENTURE, eHero::HERO_DOOMFIST}) {
            const char* slug = hero == eHero::HERO_REAPER ? "reaper" : hero == eHero::HERO_TRACER ? "tracer"
                : hero == eHero::HERO_MEI ? "mei" : hero == eHero::HERO_VENTURE ? "venture" : "doomfist";
            result.push_back({hero, slug, "assist-pause", "Pause Assists During Skills", nullptr,
                HeroSkillInputAction::PrimaryFire, HeroSkillCategory::Skill,
                HeroSkillControls::Enabled | HeroSkillControls::PausePolicy, MakePausePolicyDefaults()});
        }
        for (auto& definition : result) {
            const std::string id = definition.skillId;
            if (definition.heroId == eHero::HERO_ZARYA && id == "particle-bomb")
                definition.iconSlug = "particle-cannon-alt-fire";
            if (id == "sleep-dart" || id == "biotic-grenade" || id == "chain-hook" || id == "pulse-bomb" ||
                id == "helix-rockets" || id == "sticky-bombs" || id == "whip-shot" || id == "accretion")
                definition.controls |= HeroSkillControls::TrajectoryAction;
            if (id == "wraith-form" || id == "recall" || id == "transcendence")
                definition.controls |= HeroSkillControls::DefensiveAction;
            if (id == "wraith-form" || id == "recall")
                definition.controls |= HeroSkillControls::DefensiveConditions;
        }

        for (const HeroSkillHeroEntry& hero : kHeroSkillAutoMeleeHeroes) {
            result.push_back({
                hero.heroId,
                hero.heroSlug,
                "auto-melee",
                "Auto Melee",
                nullptr,
                HeroSkillInputAction::QuickMelee,
                HeroSkillCategory::Skill,
                HeroSkillControls::Enabled |
                    HeroSkillControls::EnemyHealthAbsolute |
                    HeroSkillControls::Distance |
                    HeroSkillControls::MeleeRange,
                MakeAutoMeleeDefaults()
            });
        }

        return result;
    }();
    return definitions;
}

inline size_t HeroSkillDefinitionCount()
{
    return AllHeroSkillDefinitions().size();
}

inline bool IsHeroSkillVariantRequirementSatisfied(const HeroSkillDefinition& definition,
                                                   uint64_t heroId)
{
    switch (definition.variantRequirement) {
    case RuntimeVariantRequirement::PerkOn:
        return HeroPerkRuntime::IsEffectivePerkOn(heroId);
    case RuntimeVariantRequirement::None:
    default:
        return true;
    }
}

inline bool IsHeroSkillDefinitionActiveForRuntime(const HeroSkillDefinition& definition,
                                                  uint64_t heroId)
{
    if (definition.heroId != heroId)
        return false;
    if (!IsHeroSkillVariantRequirementSatisfied(definition, heroId))
        return false;

    if (definition.variantRequirement == RuntimeVariantRequirement::None) {
        const char* skillId = definition.skillId ? definition.skillId : "";
        for (const HeroSkillDefinition& candidate : AllHeroSkillDefinitions()) {
            if (candidate.heroId != heroId ||
                candidate.variantRequirement == RuntimeVariantRequirement::None ||
                !candidate.replacesSkillId ||
                std::string(candidate.replacesSkillId) != skillId) {
                continue;
            }

            if (IsHeroSkillVariantRequirementSatisfied(candidate, heroId))
                return false;
        }
    }

    return true;
}

inline int CountHeroSkillDefinitions(uint64_t heroId)
{
    int count = 0;
    for (const HeroSkillDefinition& definition : AllHeroSkillDefinitions()) {
        if (IsHeroSkillDefinitionActiveForRuntime(definition, heroId))
            ++count;
    }
    return count;
}

} // namespace OW
