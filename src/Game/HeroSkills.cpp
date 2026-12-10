#include "Game/HeroSettings.hpp"
#include <Windows.h>

#include "Game/HeroSkills.hpp"
#include "Game/HeroGeometrySpec.hpp"
#ifdef UNLEASHED_SELF_TESTS
#include "output/devices/mock/Backend.hpp"
#include "output/game_actions/MemoryPulse.hpp"
#endif

#include "Game/AimFirePhase.hpp"
#include "Game/AsheCombo.hpp"
#include "vision/AsheAmmo.hpp"
#include "vision/ZaryaAmmo.hpp"
#include "Game/AutoMelee.hpp"
#include "Game/DoomfistPunch.hpp"
#include "Game/Overwatch.hpp"
#include "Game/Target.hpp"
#include "Game/ProjectilePhysics.hpp"
#include "Game/SkillCooldownTimers.hpp"
#include "Game/SkillConditions.hpp"
#include "Game/GenjiAssist.hpp"
#include "Game/ProjectileThreat.hpp"
#include "output/OutputRuntime.hpp"
#include "output/MicroTickOutputPacer.hpp"
#include "output/GameMemoryActions.hpp"
#include "output/Quantization.hpp"
#include "Features/aim/UnifiedAimExecutor.hpp"
#include "Features/humanizer/HumanizerRuntime.hpp"
#include "Utils/Diagnostics.hpp"
#include "Utils/InputLabels.hpp"
#include "Utils/ProcessConnection.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <functional>

namespace OW {
namespace {

    using Clock = std::chrono::steady_clock;

    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kDegToRad = kPi / 180.0f;
    constexpr float kRadToDeg = 180.0f / kPi;
    constexpr auto kBriefPulse = std::chrono::milliseconds(20);
    constexpr auto kActionPulseDebounce = std::chrono::milliseconds(500);
    constexpr float kPitchDoneEpsilonRad = 0.35f * kDegToRad;
    constexpr float kYawDoneEpsilonRad = 0.35f * kDegToRad;
    constexpr float kViewpointPitchLimitRad = 89.85f * kDegToRad;
    constexpr float kViewpointFloorReadyPitchRad = 88.5f * kDegToRad;
    constexpr float kViewpointReturnDoneEpsilonRad = 2.0f * kDegToRad;
    constexpr float kViewpointYawReturnEpsilonRad = 2.0f * kDegToRad;
    constexpr auto kViewpointFloorSettle = std::chrono::milliseconds(18);
    constexpr auto kViewpointReturnTimeout = std::chrono::milliseconds(450);
    constexpr auto kViewpointYawRestoreBudget = std::chrono::milliseconds(140);
    constexpr auto kViewpointDebugInterval = std::chrono::milliseconds(100);
    constexpr int kZaryaAmmoClipSize = 100;
    constexpr double kZaryaPrimaryAmmoPerSecond = 20.0;
    constexpr double kZaryaSecondaryAmmoCost = 25.0;
    constexpr int kZaryaAutoRightHoldBaseMs = 200;
    constexpr int kZaryaAutoRightHoldJitterMs = 10;
    constexpr int kZaryaAutoRightLeftReleaseBaseMs = 100;
    constexpr int kZaryaAutoRightLeftReleaseJitterMs = 5;
    constexpr auto kZaryaAutoRightRestoreSettle = std::chrono::milliseconds(10);
    constexpr auto kZaryaReloadSuccessMinDuration = std::chrono::milliseconds(900);
    constexpr auto kZaryaBudgetLogInterval = std::chrono::milliseconds(250);
    constexpr float kGenjiComboMinDistance = 10.0f;
    constexpr float kGenjiComboFallbackFollowupRange = 8.0f;
    constexpr int kGenjiComboOpeningFlickMs = 8;
    constexpr int kGenjiComboFinalFlickMs = 8;
    constexpr int kGenjiComboFrontTurnMs = 20;
    constexpr int kGenjiComboOverheadTurnMs = 14;
    constexpr int kGenjiComboBehindTurnMs = 8;
    constexpr int kGenjiComboRightHoldMs = 22;
    constexpr int kGenjiComboShiftHoldMs = 35;
    constexpr int kGenjiComboMeleeHoldMs = 24;
    constexpr int kGenjiComboAfterOpeningFireMs = 18;
    constexpr int kGenjiComboAfterTurnMs = 12;
    constexpr int kGenjiComboAfterFinalFireMs = 18;
    constexpr int kGenjiComboMinDashWaitMs = 180;
    constexpr int kGenjiComboMaxDashWaitMs = 380;
    constexpr float kGenjiComboDashMsPerMeter = 18.0f;
    using SequenceWorkerExitReason = HeroSkillDetail::SequenceWorkerExitReason;

    struct SequenceTimeline {
        size_t stepIndex = 0;
        Clock::time_point stepStarted{};
        int stepDurationMs = 0;
        Clock::time_point lastShotStarted{};
        AsheCombo::Stage asheStage = AsheCombo::Stage::Idle;
        int asheShot = 0;
        std::uint64_t submittedShots = 0;
    };

    struct SequenceWorkerCompletion {
        std::atomic<SequenceWorkerExitReason> reason{
            SequenceWorkerExitReason::Running };
        std::atomic<bool> activationHeld{true};
        // Aim must see the phase and its timestamps from the same output step.
        std::mutex timelineMutex;
        SequenceTimeline timeline{};

        void Publish(const SequenceTimeline& value) {
            std::lock_guard lock(timelineMutex);
            timeline = value;
        }
        SequenceTimeline Snapshot() {
            std::lock_guard lock(timelineMutex);
            return timeline;
        }
    };

    struct SequenceRuntime {
        bool active = false;
        int activationKey = -1;
        bool rearmBlockedUntilRelease = false;
        size_t stepIndex = 0;
        int currentMask = 0;
        Clock::time_point stepStarted{};
        int effectiveDurationMs = 0;
        Clock::time_point lastShotStarted{};
        std::jthread worker{};
        std::shared_ptr<SequenceWorkerCompletion> workerCompletion{};
        SkillConditions::BodyIdentity aimTarget{};
        OW::Remake::AimExecutorInstanceState executorState{};
        Clock::time_point hitMonitorStarted{};
        Clock::time_point hitLastChange{};
        uint64_t hitTargetAddress = 0;
        float hitLastHealth = std::numeric_limits<float>::quiet_NaN();
        int hitDamageEvents = 0;
        bool hitHasSample = false;
    };

    enum class GenjiDashPositionClass {
        Front,
        Overhead,
        Behind
    };

    namespace GenjiComboPhase {
        constexpr int Idle = 0;
        constexpr int OpeningFire = 1;
        constexpr int AfterOpeningFire = 2;
        constexpr int Shift = 3;
        constexpr int DashWait = 4;
        constexpr int AfterTurn = 5;
        constexpr int FinalFire = 6;
        constexpr int AfterFinalFire = 7;
        constexpr int Melee = 8;
        constexpr int Completed = 9;
        constexpr int Cancelled = 10;
    }

    struct GenjiComboRuntime {
        bool active = false;
        bool prevKeyDown = false;
        int phase = GenjiComboPhase::Idle;
        Clock::time_point phaseStarted{};
        uint64_t targetKey = 0;
        float initialDistance = 0.0f;
        int dashWaitMs = kGenjiComboMinDashWaitMs;
        GenjiDashPositionClass dashClass = GenjiDashPositionClass::Front;
        bool rightDown = false;
        bool shiftDown = false;
        bool meleeDown = false;
        OW::Remake::AimExecutorInstanceState executorState{};
    };

    namespace ViewpointPhase {
        constexpr int Idle = 0;
        constexpr int PitchDown = 1;
        constexpr int PitchUp = 2;
        constexpr int Completed = 3;
        constexpr int Cancelled = 4;
    }

    struct ViewpointRuntime {
        int phase = 0;        // 0=idle, 1=pitchDown, 2=pitchUp, 3=completed, 4=cancelled
        bool prevKeyDown = false;
        Clock::time_point phaseStarted{};
        Clock::time_point lastTick{};
        Clock::time_point lastDebugLog{};
        Clock::time_point floorReadyStarted{};
        Clock::time_point secondaryPressedAt{};
        Clock::time_point fireDelayStarted{};
        Clock::time_point jumpPressedAt{};
        Vector3 initialAngles{};
        float pitchDownSpeedDeg = 0.0f;
        float pitchUpTargetAngle = 0.0f;
        float pitchUpSpeedDeg = 0.0f;
        int skillVk = VK_RBUTTON;
        int jumpVk = 0;
        bool fired = false;
        bool jumped = false;
        bool secondaryDown = false;
        bool jumpDown = false;
    };

    struct TrajectoryParams {
        float speed = 60.0f;
        float maxRange = 45.0f;
        float gravity = 0.0f;
        float projectileRadius = 0.0f;
        float preFireDelayMs = 0.0f;
        float launchDirectionUpBias = 0.0f;
    };

    struct SkillProjectileRuntime {
        float speed = 0.0f;
        float maxRange = 0.0f;
        bool gravity = false;
        float projectileRadius = 0.0f;
        float preFireDelayMs = 0.0f;
        float launchDirectionUpBias = 0.0f;
        float gravityAcceleration = 9.8f;
        int algorithm = static_cast<int>(PredictionAlgorithm::BallisticIntercept);

        ProjectileRuntimeSpec LeadSpec() const {
            return {speed, gravity, false, launchDirectionUpBias, gravityAcceleration,
                preFireDelayMs, projectileRadius, algorithm};
        }
    };

    struct SkillAimCandidate {
        // Dynamic objects supply their own motion identity and original position
        // sample. They must not be represented as fictitious player entities.
        SkillConditions::BodyIdentity motionIdentity{};
        uint32_t motionSampleTick = 0;
        bool valid = false;
        c_entity entity{};
        int entityIndex = -1;
        uint64_t entityKey = 0;
        int boneId = 0;
        float distance = 0.0f;
        float vitalityPercent = 0.0f;
        float fovScore = 0.0f;
        float hitWindow = 0.0f;
        int threatSlot = -1;
        Vector3 rawAimPoint{};
        Vector3 aimPoint{};
    };

    using SkillAimSessionRuntime = SkillConditions::AimSession;

    struct SkillAimMotionRuntime {
        SkillConditions::BodyIdentity target{};
        OW::Remake::AimExecutorInstanceState executor{};
    };

    struct AmmoGuardSample {
        int ammo = -1;
        int stateAmmo = -1;
        int reserveAmmoPath = -1;
        int reserveState = -1;
        int rawStateAmmo = -1;
        int rawReserveState = -1;
        int budgetAmmo = -1;
        int source = 0;
        uint64_t skillBase = 0;
        uint64_t heroId = 0;
    };

    struct AmmoGuardLogState {
        int ammo = -2;
        int stateAmmo = -2;
        int reserveAmmoPath = -2;
        int reserveState = -2;
        int rawStateAmmo = -2;
        int rawReserveState = -2;
        int budgetAmmo = -2;
        int source = -1;
        Clock::time_point lastLog{};
    };

    struct ZaryaAmmoProbeRuntime {
        int source = -1;
        bool captureRequested = false;
        bool lastReloading = false;
        Clock::time_point reloadStarted{};
        bool reloadQualified = false;
        bool budgetArmed = false;
        double ammo = -1.0;
        bool leftWasDown = false;
        bool rightWasDown = false;
        bool autoRightSent = false;
        int autoRightThreshold = 0;
        std::uint64_t hudSequence = 0, hudEpoch = 0;
        int lastHudAmmo = -1;
        double hudNotBeforeMs = 0.0;
        bool hudReloadPending = false;
        Clock::time_point lastObserved{};
        Clock::time_point lastBudgetLog{};
        int lastLoggedAmmo = -1000;
    };

    struct ZaryaAutoRightTiming {
        std::chrono::milliseconds rightHold{};
        std::chrono::milliseconds leftReleaseDelay{};
        std::chrono::milliseconds afterLeftRelease{};
    };

    struct SequenceAmmoBudgetState {
        int remaining = -1;
        int reserve = 1;
        bool blocked = false;
        bool reloadObserved = false;
        bool lastReloading = false;
    };

    std::unordered_map<std::string, SequenceRuntime> g_sequences;
    std::unordered_map<std::string, GenjiComboRuntime> g_genjiCombos;
    std::unordered_map<std::string, ViewpointRuntime> g_viewpoints;
    // ProcessHeroSkills runs on the hero runtime thread while disconnect
    // cleanup is initiated by the process-connection thread. Serialize every
    // access to the mutable hero runtime containers across that boundary.
    std::mutex g_heroSkillRuntimeMutex;
    std::unordered_map<std::string, Clock::time_point> g_lastActionExecutions;
    std::unordered_map<int, Clock::time_point> g_lastOutputActions;
    std::unordered_map<int, Clock::time_point> g_confirmedOutputActions;
    std::unordered_map<std::string, int> g_skillOutputVks;
    struct PendingSkillCast { int vk; unsigned activeSlot; SkillConditions::CastConfirmation confirmation; };
    std::unordered_map<std::string, PendingSkillCast> g_pendingSkillCasts;
    struct SkillMemoryOwnership {
        std::string key;
        uint64_t releaseAt = 0;
        bool releasing = false;
    };
    SkillMemoryOwnership g_skillMemoryOwnership;
    std::atomic<bool> g_projectileOwnsAim{false};
    std::unordered_map<std::string, Clock::time_point> g_lastSkillGuardLogs;
    std::unordered_map<std::string, AmmoGuardLogState> g_lastAmmoGuardSamples;
    std::unordered_map<std::string, ZaryaAmmoProbeRuntime> g_zaryaAmmoProbes;
    std::unordered_map<std::string, SequenceAmmoBudgetState> g_sequenceAmmoBudgets;
    std::unordered_map<std::string, SkillAimSessionRuntime> g_skillAimSessions;
    std::unordered_map<std::string, SkillAimMotionRuntime> g_skillAimMotions;
    std::mutex g_sequenceAmmoBudgetMutex;
    std::mt19937 g_random{ std::random_device{}() };
    std::mutex g_randomMutex;
    std::atomic<bool> g_anyInputSequenceActive{ false };
    std::atomic<bool> g_anyInputSequenceActivationHeld{ false };
    std::mutex g_skillGlobalAimPreemptMutex;
    std::uint64_t g_skillGlobalAimPreemptLease = 0;

    void DisarmGlobalAimPacerForSkillTakeover() noexcept {
        OW::RuntimeMicroTickPacer().SetArmed(false);
        OW::Humanizer::ActiveHumanizerRuntime().OnTransition(
            OW::Humanizer::HumanizerTransition::HardReset);
    }

    void SyncSkillGlobalAimPreemptLease(bool active, bool clearTrailingHold = false) noexcept {
        std::lock_guard<std::mutex> lock(g_skillGlobalAimPreemptMutex);
        if (active) {
            if (g_skillGlobalAimPreemptLease == 0) {
                DisarmGlobalAimPacerForSkillTakeover();
                g_skillGlobalAimPreemptLease = RuntimeMouseMoveOwnership().Acquire(
                    MouseMoveOwner::HeroSkill,
                    /*trailingSoftMuteHoldUs=*/25000ULL);
            }
            return;
        }
        if (g_skillGlobalAimPreemptLease != 0) {
            RuntimeMouseMoveOwnership().Release(g_skillGlobalAimPreemptLease);
            g_skillGlobalAimPreemptLease = 0;
        }
        if (clearTrailingHold) {
            RuntimeMouseMoveOwnership().ClearSoftMuteHold();
        }
    }
    std::uint64_t g_lastTimedOutputGeneration = 0;
    bool g_lastTimedOutputGateOpen = false;
    SkillConditions::BodyIdentity g_lastSkillBody{};
    SkillConditions::RecentDamage g_recentDamage;
    struct ThreatState {
        SkillConditions::BodyIdentity body{};
        std::array<SkillConditions::ActiveEvent, 2> events{};
        std::array<std::unordered_set<std::string>, 2> responders{};
        std::array<uint32_t,2> samples{},started{};
        uint32_t observed = 0;
    };
    std::unordered_map<uint64_t, ThreatState> g_defensiveThreats;

    SkillConditions::BodyIdentity SkillBodyIdentity(const c_entity& entity) {
        return {entity.address, entity.HeroID, entity.actor_generation,
            entity.connection_epoch, entity.scene_generation, entity.body_absence_revision};
    }

    void ObserveDefensiveThreats() {
        const uint32_t now = GetTickCount();
        for (const auto& entity : TargetingDetail::SnapshotEntities()) {
            if (!entity.address || !entity.HasUsableBody(now, EntitySceneGeneration())) continue;
            auto& state = g_defensiveThreats[entity.address];
            const auto body = SkillBodyIdentity(entity);
            if (state.body != body) { state = {}; state.body = body; }
            state.observed = now;
            for (size_t slot = 0; slot < 2; ++slot)
                if (entity.skill_active_tick_ms[slot] && uint32_t(now - entity.skill_active_tick_ms[slot]) <= 250)
                {
                    const bool active = slot == 0 ? entity.skill1act : entity.skill2act;
                    const auto sampled=entity.skill_active_tick_ms[slot];
                    if(state.samples[slot] && uint32_t(sampled-state.samples[slot])>250) {
                        state.events[slot]={};state.responders[slot].clear();state.started[slot]=0;
                    }
                    if(state.events[slot].observed && !state.events[slot].active && active)
                        state.started[slot]=sampled;
                    if(!active)state.started[slot]=0;
                    state.samples[slot]=sampled;
                    if (!active) state.responders[slot].clear();
                    state.events[slot].Observe(active);
                }
        }
        for (auto it = g_defensiveThreats.begin(); it != g_defensiveThreats.end();) {
            if (uint32_t(now - it->second.observed) > 250) it = g_defensiveThreats.erase(it);
            else ++it;
        }
    }

    unsigned HeroStatePauseMask(const c_entity& local) {
        const uint32_t now = GetTickCount();
        if (!local.HasUsableBody(now, EntitySceneGeneration())) return SkillConditions::NoPause;
        // Keep a previously observed active pause until a successful inactive
        // sample arrives. A failed/late status read must not resume firing.
        const bool first = local.skill1act;
        const bool second = local.skill2act;
        const bool punchHeld = local.HeroID == eHero::HERO_DOOMFIST &&
            AimbotDetail::IsInputVkDown(V2::HeroSettings::Key(local.HeroID, V2::HeroSettings::Action::Secondary));
        unsigned mask = SkillConditions::StatePause(local.HeroID, first, second, punchHeld);
        if (!mask) return mask;
        const auto settings = Config::GetHeroSkillSettings(local.HeroID, "assist-pause", MakePausePolicyDefaults());
        if (!settings.enabled) return SkillConditions::NoPause;
        if (!settings.pauseAim) mask &= ~SkillConditions::Aim;
        if (!settings.pauseTrigger) mask &= ~SkillConditions::Trigger;
        if (!settings.pauseSkills) mask &= ~SkillConditions::Skills;
        return mask;
    }

    struct RocketPunchRuntime {
        DoomfistPunch::ChargeSession charge{};
        DoomfistPunch::EmpowermentEstimate empowerment{};
        uint32_t ultimateSampleTick = 0;
        uint32_t blockSampleTick = 0;
        uint64_t punchMotionUntil = 0;
        float lastUltimate = 0.0f;
        bool blockActive = false;
        bool primaryWasUp = false;
        bool punchMotionObserved = false;
        int stateSource = Config::kPunchStateInferred;
        std::string maskKey;
        uint64_t generation = 0;
        uint64_t scene = 0;
        uint64_t connection = 0;
        uint64_t releasedAtMs = 0;
        uint64_t unmaskedAtMs = 0;
        bool masked = false;
        OW::Remake::AimExecutorInstanceState executorState{};
    };
    RocketPunchRuntime g_rocketPunch;
    std::atomic<bool> g_rocketPunchOwnsAim{ false };
    std::atomic<bool> g_blinkTurnOwnsAim{ false };

    void RefreshAnyInputSequenceActive();
    bool IsActionDebounced(const std::string& runtimeKey);
    bool TryStartGenjiDash(const std::string& key, int vk, const c_entity& local,
                           uint32_t memoryMask = 0);
    uint64_t g_lastGenjiDashTry = 0;
    bool ShouldLogSkillGuard(const std::string& runtimeKey);
    void MarkActionExecuted(const std::string& runtimeKey);
    OutputScheduler& TimedOutputScheduler();
    bool TryMapVkToOutputControl(int vk, OutputControl& control);
    bool StartSkillMemoryPulse(const std::string& runtimeKey, const c_entity& local,
                               uint32_t actionMask, uint64_t holdMs = 55);
    uint32_t MemoryMaskForInputAction(HeroSkillInputAction action);
    void CancelSkillMemoryPulse(const std::string& runtimeKey);
    bool StartSkillOutput(const std::string& runtimeKey,
                          const HeroSkillDefinition& definition,
                          const Config::HeroSkillSettings& settings,
                          const c_entity& local,
                          std::chrono::milliseconds duration = std::chrono::milliseconds(20));
    bool ConsumeSequenceAmmoBudgetForStep(const std::string& runtimeKey,
                                          int previousMask,
                                          int nextMask,
                                          bool ammoGuardEnabled,
                                          int reserveAmmo);

    int MapHotkeyToVK(int hotkey);

    bool SkillLogicalOutputAllowed()
    {
        return !Config::aimDryRun && RuntimeOutputSessionEnabled() &&
            !V2::HostInteraction::paused.load(std::memory_order_acquire) &&
            !Config::calibrationInProgress.load(std::memory_order_acquire) &&
            !Config::OutputSuppressedByMenu();
    }

    bool FreshHealthForSkill(const c_entity& entity)
    {
        return SkillConditions::FreshHealth(entity.PlayerHealth, entity.PlayerHealthMax,
            entity.health_sample_tick_ms, GetTickCount());
    }

    bool FreshLocalActionReady(const HeroSkillDefinition& definition, const c_entity& local)
    {
        const auto now = GetTickCount();
        switch (definition.inputAction) {
        case HeroSkillInputAction::Ability1:
            return SkillConditions::FreshSample(local.skill_active_tick_ms[0], now) && !local.skill1act;
        case HeroSkillInputAction::Ability2:
            return SkillConditions::FreshSample(local.skill_active_tick_ms[1], now) && !local.skill2act;
        case HeroSkillInputAction::Ultimate:
            return SkillConditions::FreshSample(local.display_ultimate_tick, now) &&
                std::isfinite(local.ultimate) && local.ultimate >= 100.f;
        default:
            return true;
        }
    }

    bool CanSubmitSkillAction(const std::string& runtimeKey, int vk)
    {
        if (std::any_of(g_pendingSkillCasts.begin(), g_pendingSkillCasts.end(), [&](const auto& item) {
                return item.first == runtimeKey || item.second.vk == vk;
            })) return false;
        const auto previous = g_lastOutputActions.find(vk);
        return previous == g_lastOutputActions.end() || Clock::now() - previous->second >= kActionPulseDebounce;
    }

    bool UpdateOwnedSkillMemoryPulse(bool keepHolding)
    {
        g_skillMemoryOwnership.releasing |= !keepHolding;
        const bool ok = V2::Output::GameActions::UpdateSkill(keepHolding && !g_skillMemoryOwnership.releasing);
        if (ok && (g_skillMemoryOwnership.releasing || GetTickCount64() >= g_skillMemoryOwnership.releaseAt))
            g_skillMemoryOwnership = {};
        return ok;
    }

    void CancelSkillMemoryPulse(const std::string& runtimeKey)
    {
        if (g_skillMemoryOwnership.key == runtimeKey)
            UpdateOwnedSkillMemoryPulse(false);
    }

    bool UseSequenceWorker()
    {
        static const bool enabled = [] {
            char value[16] = {};
            const DWORD length = GetEnvironmentVariableA(
                "UNLEASHED_SEQUENCE_WORKER",
                value,
                static_cast<DWORD>(sizeof(value)));
            const bool workerEnabled = length == 0 || length >= sizeof(value) || value[0] != '0';
            Diagnostics::Aim("sequence.worker_mode enabled=%d", workerEnabled ? 1 : 0);
            return workerEnabled;
        }();

        return enabled;
    }

    bool SkillControls(const HeroSkillDefinition& definition, HeroSkillControlFlags control)
    {
        return HasHeroSkillControl(definition, control);
    }

    bool IsZaryaReloadAmmoProbeDefinition(const HeroSkillDefinition& definition)
    {
        return definition.heroId == static_cast<uint64_t>(eHero::HERO_ZARYA) &&
            std::string(definition.skillId ? definition.skillId : "") == "reload-ammo-probe";
    }

    bool IsGenjiDashComboDefinition(const HeroSkillDefinition& definition)
    {
        return definition.heroId == static_cast<uint64_t>(eHero::HERO_GENJI) &&
            std::string(definition.skillId ? definition.skillId : "") == "dash-combo";
    }

    int PickZaryaAutoRightThreshold(const Config::HeroSkillSettings& settings)
    {
        const int base = std::clamp(settings.zaryaAmmoThreshold, 1, kZaryaAmmoClipSize);
        const int jitter = std::clamp(settings.zaryaAmmoJitter, 0, kZaryaAmmoClipSize - 1);
        std::uniform_int_distribution<int> distribution(
            (std::max)(1, base - jitter),
            (std::min)(kZaryaAmmoClipSize, base + jitter));
        std::lock_guard<std::mutex> lock(g_randomMutex);
        return distribution(g_random);
    }

    int PickZaryaJitteredMs(int baseMs, int jitterMs, int minMs, int maxMs)
    {
        std::uniform_int_distribution<int> distribution(-jitterMs, jitterMs);
        std::lock_guard<std::mutex> lock(g_randomMutex);
        return std::clamp(baseMs + distribution(g_random), minMs, maxMs);
    }

    ZaryaAutoRightTiming PickZaryaAutoRightTiming()
    {
        const int rightHoldMs = PickZaryaJitteredMs(
            kZaryaAutoRightHoldBaseMs,
            kZaryaAutoRightHoldJitterMs,
            1,
            1000);
        const int leftReleaseDelayMs = PickZaryaJitteredMs(
            kZaryaAutoRightLeftReleaseBaseMs,
            kZaryaAutoRightLeftReleaseJitterMs,
            0,
            rightHoldMs);
        return {
            std::chrono::milliseconds(rightHoldMs),
            std::chrono::milliseconds(leftReleaseDelayMs),
            std::chrono::milliseconds(rightHoldMs - leftReleaseDelayMs)
        };
    }

    struct PhysicalPreferredKeySample {
        bool available = false;
        bool down = false;
        bool fromPhysical = false;
    };

    std::uint32_t PhysicalMouseButtonMaskForVk(int vk)
    {
        switch (vk) {
        case VK_LBUTTON:  return 0x01u;
        case VK_RBUTTON:  return 0x02u;
        case VK_MBUTTON:  return 0x04u;
        case VK_XBUTTON1: return 0x08u;
        case VK_XBUTTON2: return 0x10u;
        default:          return 0u;
        }
    }

    PhysicalPreferredKeySample SampleActivationKeyPhysicalPreferred(int activationKey)
    {
        const int vk = Labels::AimActivationKeyVk(activationKey);
        if (vk <= 0)
            return { false, false, false };

        const std::uint32_t mouseMask = PhysicalMouseButtonMaskForVk(vk);
        if (mouseMask != 0u) {
            const auto physical = V2::Output::ActivePhysicalInput();
            if (physical.available)
                return { true, (physical.buttons & mouseMask) != 0u, true };
        }

        const auto input = KeyState::SampleVk(vk);
        return { input.available, input.down, false };
    }

    bool IsActivationKeyHeld(int activationKey)
    {
        const int vk = Labels::AimActivationKeyVk(activationKey);
        if (vk <= 0)
            return false;

        // Prefer true physical mouse button state when a hardware monitor is active
        // so sequences outputting RMB/LMB cannot self-latch on their own generated output.
        const std::uint32_t mouseMask = PhysicalMouseButtonMaskForVk(vk);
        if (mouseMask != 0u) {
            const auto physical = V2::Output::ActivePhysicalInput();
            if (physical.available)
                return (physical.buttons & mouseMask) != 0u;
        }

        return AimbotDetail::IsInputVkDown(vk, activationKey);
    }

    constexpr std::uint32_t kAshePhysicalMouse4Mask = 0x08u;

    struct AsheActivationSample {
        bool available;
        bool down;
    };

    AsheActivationSample SampleAsheActivation(int activationKey, bool trace = false)
    {
        const int vk = Labels::AimActivationKeyVk(activationKey);
        const std::uint32_t mouseMask = PhysicalMouseButtonMaskForVk(vk);
        if (mouseMask == 0u) {
            const auto input = KeyState::SampleVk(vk);
            return { input.available, input.down };
        }

        const auto physical = V2::Output::ActivePhysicalInput();
        if (!physical.available) {
            const auto input = KeyState::SampleVk(vk);
            return { input.available, input.down };
        }
        const auto buttons = physical.buttons & (1u | mouseMask);
        if (trace && Config::aimVerboseLog && vk == VK_XBUTTON1) {
            static int lastState = -2;
            const int state = physical.available ? static_cast<int>(buttons) : -1;
            if (state != lastState) {
                Diagnostics::Info(
                    "[ASHE-INPUT] source=physical_monitor available=%d mouse4=%d left=%d sampled_at_ms=%llu",
                    physical.available, (buttons & kAshePhysicalMouse4Mask) != 0,
                    (buttons & 1u) != 0, static_cast<unsigned long long>(physical.sampledAtMs));
                lastState = state;
            }
        }
        return { physical.available, (buttons & mouseMask) != 0u };
    }

    bool SequenceDiagnosticsEnabled()
    {
        return Config::aimVerboseLog;
    }

    std::string SequenceOwnerKey(const std::string& skillId)
    {
        return "hero:sequence:" + skillId;
    }

    std::string ViewpointOwnerKey(const std::string& skillId)
    {
        return "hero:viewpoint:" + skillId;
    }

    std::string GenjiComboOwnerKey(const std::string& runtimeKey)
    {
        return "hero:genji_combo:" + runtimeKey;
    }

    bool AddOutputControlForVk(std::vector<OutputControl>& controls,int vk);

    std::vector<OutputControl> MouseControlsForMask(int mask)
    {
        std::vector<OutputControl> controls;
        mask &= 0x07;
        controls.reserve(3);
        for (int bit = 0; bit < 3; ++bit) {
            if ((mask & (1 << bit)) != 0) {
                const auto action=bit==0?V2::HeroSettings::Action::Primary:bit==1?V2::HeroSettings::Action::Secondary:V2::HeroSettings::Action::Middle;
                if(!AddOutputControlForVk(controls,V2::HeroSettings::Key(TargetingDetail::SnapshotLocalEntity().HeroID,action)))return {};

            }
        }
        return controls;
    }

    bool SetSequenceButtonMask(const std::string& skillId,
                               int prevMask,
                               int newMask,
                               std::uint64_t expectedGeneration = 0)
    {
        prevMask &= 0x07;
        newMask &= 0x07;
        if (prevMask == newMask)
            return true;

        std::vector<OutputControl> controls = MouseControlsForMask(newMask);
        if(newMask && controls.empty())return false;
        const bool accepted = expectedGeneration == 0
            ? TimedOutputScheduler().SetManualControls(
                SequenceOwnerKey(skillId),
                OutputOwnerSource::Sequence,
                std::move(controls))
            : TimedOutputScheduler().SetManualControlsForGeneration(
                SequenceOwnerKey(skillId),
                OutputOwnerSource::Sequence,
                std::move(controls),
                expectedGeneration);
        if (!accepted) {
            Diagnostics::Warn(
                "Hero skill sequence output failed. skill=%s prevMask=0x%02X newMask=0x%02X",
                skillId.c_str(),
                prevMask,
                newMask);
            return false;
        }

        if (SequenceDiagnosticsEnabled()) {
            Diagnostics::Aim(
                "sequence.button_owner skill=%s prevMask=0x%02X newMask=0x%02X",
                skillId.c_str(),
                prevMask,
                newMask);
        }
        return true;
    }

    // VK → USB HID key code for the most common game keys.
    // Unmapped VK codes return 0 (no-op).
    unsigned char VkToHidKeyCode(int vk) {return V2::HeroSettings::HidUsage(vk);}

    bool AddOutputControlForVk(std::vector<OutputControl>& controls, int vk)
    {
        OutputControl control{};
        if (!TryMapVkToOutputControl(vk, control))
            return false;
        if (std::find(controls.begin(), controls.end(), control) == controls.end())
            controls.push_back(control);
        return true;
    }

    bool SetViewpointOutputs(const std::string& skillId, const ViewpointRuntime& runtime)
    {
        std::vector<OutputControl> controls;
        controls.reserve(2);
        if (runtime.secondaryDown && !AddOutputControlForVk(controls, runtime.skillVk))
            return false;
        if (runtime.jumpDown && !AddOutputControlForVk(controls, runtime.jumpVk))
            return false;
        return TimedOutputScheduler().SetManualControls(
            ViewpointOwnerKey(skillId),
            OutputOwnerSource::Viewpoint,
            std::move(controls));
    }

    [[nodiscard]] bool BeginSecondaryPulse(const std::string& skillId,
                                           ViewpointRuntime& runtime,
                                           Clock::time_point now)
    {
        if (runtime.secondaryDown)
            return true;

        if (runtime.skillVk <= 0) {
            Diagnostics::Warn("Hero skill viewpoint skill pulse failed. skill=%s vk=%d",
                skillId.c_str(),
                runtime.skillVk);
            return false;
        }

        runtime.secondaryDown = true;
        if (!SetViewpointOutputs(skillId, runtime)) {
            runtime.secondaryDown = false;
            Diagnostics::Warn("Hero skill viewpoint skill pulse failed. skill=%s vk=%d",
                skillId.c_str(),
                runtime.skillVk);
            return false;
        }

        Diagnostics::Info("Hero skill viewpoint skill pulse start. skill=%s vk=%d",
            skillId.c_str(),
            runtime.skillVk);
        runtime.secondaryPressedAt = now;
        return true;
    }

    [[nodiscard]] bool BeginKeyboardPulse(const std::string& skillId,
                                          ViewpointRuntime& runtime,
                                          int vk,
                                          Clock::time_point now)
    {
        if (vk <= 0 || vk > 255)
            return false;
        if (runtime.jumpDown)
            return true;

        runtime.jumpDown = true;
        if (!SetViewpointOutputs(skillId, runtime)) {
            runtime.jumpDown = false;
            return false;
        }

        Diagnostics::Info("Hero skill viewpoint keyboard pulse start. skill=%s vk=%d",
            skillId.c_str(), vk);
        runtime.jumpPressedAt = now;
        return true;
    }

    void UpdateViewpointPulses(const std::string& skillId, ViewpointRuntime& runtime, Clock::time_point now)
    {
        if (runtime.secondaryDown && now - runtime.secondaryPressedAt >= kBriefPulse) {
            runtime.secondaryDown = false;
            if (!SetViewpointOutputs(skillId, runtime)) {
                (void)TimedOutputScheduler().Cancel(ViewpointOwnerKey(skillId));
                runtime.jumpDown = false;
                runtime.phase = ViewpointPhase::Cancelled;
                RefreshAnyInputSequenceActive();
                Diagnostics::Warn(
                    "Hero skill viewpoint secondary release failed. skill=%s",
                    skillId.c_str());
                return;
            }
            runtime.fired = true;
            runtime.fireDelayStarted = now;
            Diagnostics::Info("Hero skill viewpoint secondary pulse end. skill=%s", skillId.c_str());
        }

        if (runtime.jumpDown && now - runtime.jumpPressedAt >= kBriefPulse) {
            runtime.jumpDown = false;
            if (!SetViewpointOutputs(skillId, runtime)) {
                (void)TimedOutputScheduler().Cancel(ViewpointOwnerKey(skillId));
                runtime.secondaryDown = false;
                runtime.phase = ViewpointPhase::Cancelled;
                RefreshAnyInputSequenceActive();
                Diagnostics::Warn(
                    "Hero skill viewpoint keyboard release failed. skill=%s vk=%d",
                    skillId.c_str(),
                    runtime.jumpVk);
                return;
            }
            Diagnostics::Info("Hero skill viewpoint keyboard pulse end. skill=%s vk=%d",
                skillId.c_str(), runtime.jumpVk);
        }
    }

    long long MillisecondsSince(Clock::time_point start, Clock::time_point now)
    {
        if (start.time_since_epoch().count() == 0)
            return 0;
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
    }

    void LogSequenceHitSummary(const std::string& skillId, const SequenceRuntime& runtime)
    {
        if (!runtime.hitHasSample)
            return;

        const Clock::time_point now = Clock::now();
        Diagnostics::Aim("sequence.hit_summary skill=%s target=0x%llX damageEvents=%d durationMs=%lld lastHealth=%.1f",
            skillId.c_str(),
            static_cast<unsigned long long>(runtime.hitTargetAddress),
            runtime.hitDamageEvents,
            MillisecondsSince(runtime.hitMonitorStarted, now),
            runtime.hitLastHealth);
    }

    bool IsSequenceHitCandidate(const c_entity& entity, const c_entity& local, bool requireEnemyTeam)
    {
        if (!entity.address || entity.address == local.address)
            return false;
        if (!entity.HasUsableBody(GetTickCount(),EntitySceneGeneration()))
            return false;
        if (!std::isfinite(entity.PlayerHealth) || entity.PlayerHealth <= 0.0f)
            return false;
        if (requireEnemyTeam && !TargetingDetail::TargetTeamMatches(entity, 0, local))
            return false;
        return true;
    }

    Vector3 SequenceHitProbePosition(const c_entity& entity)
    {
        if (!TargetingDetail::IsZeroVector(entity.chest_pos))
            return entity.chest_pos;
        if (!TargetingDetail::IsZeroVector(entity.neck_pos))
            return entity.neck_pos;
        if (!TargetingDetail::IsZeroVector(entity.head_pos))
            return entity.head_pos;
        return entity.pos;
    }

    bool TryPickSequenceHitTarget(const std::vector<c_entity>& snapshot,
                                  const c_entity& local,
                                  const SequenceRuntime& runtime,
                                  c_entity& outTarget,
                                  int& outIndex)
    {
        if (runtime.hitTargetAddress != 0) {
            for (size_t index = 0; index < snapshot.size(); ++index) {
                const c_entity& entity = snapshot[index];
                if (entity.address == runtime.hitTargetAddress &&
                    IsSequenceHitCandidate(entity, local, false)) {
                    outTarget = entity;
                    outIndex = static_cast<int>(index);
                    return true;
                }
            }
        }

        const int configuredIndex = Config::Targetenemyi;
        if (TargetingDetail::IsValidIndex(configuredIndex, snapshot.size())) {
            const c_entity& configured = snapshot[static_cast<size_t>(configuredIndex)];
            if (IsSequenceHitCandidate(configured, local, false)) {
                outTarget = configured;
                outIndex = configuredIndex;
                return true;
            }
        }

        const Vector2 crosshair = TargetingDetail::CrosshairCenter();
        const Matrix view = SnapshotViewMatrix();
        float bestScore = (std::numeric_limits<float>::max)();
        int bestIndex = -1;
        bool found = false;

        auto scan = [&](bool requireEnemyTeam) {
            for (size_t index = 0; index < snapshot.size(); ++index) {
                const c_entity& entity = snapshot[index];
                if (!IsSequenceHitCandidate(entity, local, requireEnemyTeam))
                    continue;

                const Vector3 position = SequenceHitProbePosition(entity);
                if (TargetingDetail::IsZeroVector(position))
                    continue;

                Vector2 projected{};
                if (!view.WorldToScreen(position, &projected, ScreenSizeSnapshot(), false))
                    continue;

                if (!std::isfinite(projected.X) || !std::isfinite(projected.Y))
                    continue;

                const float score = crosshair.Distance(projected);
                if (score < bestScore) {
                    bestScore = score;
                    bestIndex = static_cast<int>(index);
                    found = true;
                }
            }
        };

        scan(true);
        if (!found)
            scan(false);

        if (!found || !TargetingDetail::IsValidIndex(bestIndex, snapshot.size()))
            return false;

        outTarget = snapshot[static_cast<size_t>(bestIndex)];
        outIndex = bestIndex;
        return true;
    }

    void UpdateSequenceHitTiming(const std::string& skillId, SequenceRuntime& runtime)
    {
        const std::vector<c_entity> snapshot = TargetingDetail::SnapshotEntities();
        const c_entity local = TargetingDetail::SnapshotLocalEntity();
        c_entity target{};
        int targetIndex = -1;
        if (!TryPickSequenceHitTarget(snapshot, local, runtime, target, targetIndex))
            return;

        const Clock::time_point now = Clock::now();
        if (runtime.hitMonitorStarted.time_since_epoch().count() == 0)
            runtime.hitMonitorStarted = now;

        if (!runtime.hitHasSample || runtime.hitTargetAddress != target.address) {
            runtime.hitTargetAddress = target.address;
            runtime.hitLastHealth = target.PlayerHealth;
            runtime.hitLastChange = now;
            runtime.hitHasSample = true;
            runtime.hitDamageEvents = 0;
            Diagnostics::Aim("sequence.hit_target skill=%s index=%d target=0x%llX health=%.1f hero=0x%llX",
                skillId.c_str(),
                targetIndex,
                static_cast<unsigned long long>(target.address),
                target.PlayerHealth,
                static_cast<unsigned long long>(target.HeroID));
            return;
        }

        const float delta = target.PlayerHealth - runtime.hitLastHealth;
        if (std::fabs(delta) < 0.5f)
            return;

        if (delta < 0.0f)
            ++runtime.hitDamageEvents;

        Diagnostics::Aim("sequence.hit_timing skill=%s target=0x%llX index=%d tMs=%lld dtMs=%lld health=%.1f delta=%.1f damageEvents=%d",
            skillId.c_str(),
            static_cast<unsigned long long>(target.address),
            targetIndex,
            MillisecondsSince(runtime.hitMonitorStarted, now),
            MillisecondsSince(runtime.hitLastChange, now),
            target.PlayerHealth,
            delta,
            runtime.hitDamageEvents);

        runtime.hitLastHealth = target.PlayerHealth;
        runtime.hitLastChange = now;
    }

    void ReleaseViewpointOutputs(const std::string& skillId, ViewpointRuntime& runtime)
    {
        (void)TimedOutputScheduler().Cancel(ViewpointOwnerKey(skillId));
        runtime.secondaryDown = false;
        runtime.jumpDown = false;
    }

    void CancelSequence(const std::string& skillId, SequenceRuntime& runtime, const char* reason)
    {
        const bool hadWorker = runtime.worker.joinable();
        if (hadWorker) {
            runtime.worker.request_stop();
            runtime.worker.join();
        }

        (void)TimedOutputScheduler().Cancel(SequenceOwnerKey(skillId));
        runtime.currentMask = 0;

        LogSequenceHitSummary(skillId, runtime);

        if (runtime.active || hadWorker) {
            runtime.executorState.Reset();
            Diagnostics::Info("Hero skill sequence cancelled. skill=%s reason=%s",
                skillId.c_str(), reason ? reason : "unknown");
        }
        runtime = SequenceRuntime{};
        RefreshAnyInputSequenceActive();
    }

    void CancelSequenceAndBlockUntilRelease(const std::string& skillId,
                                            SequenceRuntime& runtime,
                                            const char* reason)
    {
        CancelSequence(skillId, runtime, reason);
        runtime.rearmBlockedUntilRelease = true;
        Diagnostics::Warn(
            "Hero skill sequence rearm blocked until activation release. skill=%s reason=%s",
            skillId.c_str(),
            reason ? reason : "unknown");
    }

    void CancelViewpoint(const std::string& skillId, ViewpointRuntime& runtime, const char* reason)
    {
        const bool wasActive = runtime.phase == ViewpointPhase::PitchDown ||
            runtime.phase == ViewpointPhase::PitchUp;
        ReleaseViewpointOutputs(skillId, runtime);
        runtime.phase = ViewpointPhase::Cancelled;
        runtime.lastTick = Clock::now();
        RefreshAnyInputSequenceActive();
        if (wasActive) {
            Diagnostics::Warn("Hero skill viewpoint controller cancelled. skill=%s reason=%s",
                skillId.c_str(), reason ? reason : "unknown");
        }
    }

    bool TryReadCurrentViewAngles(Vector3& angles)
    {
        Vector3 direction = ReadPlayerControllerViewDirection(
            SDK ? SDK->g_player_controller.load(std::memory_order_acquire) : 0);
        float length = std::sqrt(direction.X * direction.X + direction.Y * direction.Y + direction.Z * direction.Z);
        if (std::isfinite(direction.X) && std::isfinite(direction.Y) &&
            std::isfinite(direction.Z) && length > 0.5f && length < 1.5f) {
            angles = DirectionToAimEuler(direction);
            return true;
        }

        Matrix view{}, viewXor{};
        GetViewMatricesSnapshot(view, viewXor);
        (void)view;
        const DirectX::XMFLOAT3 forward = viewXor.get_rotation();
        length = std::sqrt(forward.x * forward.x + forward.y * forward.y + forward.z * forward.z);
        if (!std::isfinite(forward.x) || !std::isfinite(forward.y) ||
            !std::isfinite(forward.z) || length <= 0.5f || length >= 1.5f) {
            return false;
        }

        angles = DirectionToAimEuler(Vector3(forward.x, forward.y, forward.z));
        return true;
    }

    float NormalizeAngle(float value)
    {
        while (value > kPi)
            value -= 2.0f * kPi;
        while (value < -kPi)
            value += 2.0f * kPi;
        return value;
    }

    float ClampDelta(float delta, float maxStep)
    {
        return std::clamp(delta, -maxStep, maxStep);
    }

    float ClampViewPitchTarget(float pitchRad)
    {
        return std::clamp(pitchRad, -kViewpointPitchLimitRad, kViewpointPitchLimitRad);
    }

    const char* ViewpointPhaseName(int phase)
    {
        switch (phase) {
        case ViewpointPhase::Idle: return "idle";
        case ViewpointPhase::PitchDown: return "pitchDown";
        case ViewpointPhase::PitchUp: return "pitchUp";
        case ViewpointPhase::Completed: return "completed";
        case ViewpointPhase::Cancelled: return "cancelled";
        default: return "unknown";
        }
    }

    bool ShouldLogViewpointTick(ViewpointRuntime& runtime, Clock::time_point now)
    {
        if (runtime.lastDebugLog.time_since_epoch().count() != 0 &&
            now - runtime.lastDebugLog < kViewpointDebugInterval) {
            return false;
        }

        runtime.lastDebugLog = now;
        return true;
    }

    bool IsPitchWithin(float targetPitch, float epsilonRad)
    {
        Vector3 current{};
        return TryReadCurrentViewAngles(current) &&
            std::fabs(targetPitch - current.X) <= epsilonRad;
    }

    bool IsYawWithin(float targetYaw, float epsilonRad)
    {
        Vector3 current{};
        return TryReadCurrentViewAngles(current) &&
            std::fabs(NormalizeAngle(targetYaw - current.Y)) <= epsilonRad;
    }

    void LogViewpointTick(const std::string& skillId,
                          ViewpointRuntime& runtime,
                          float targetPitch,
                          float targetYaw,
                          float speedDeg,
                          float deltaSeconds,
                          Clock::time_point now)
    {
        if (!Config::aimVerboseLog)
            return;
        if (!ShouldLogViewpointTick(runtime, now))
            return;

        Vector3 current{};
        if (!TryReadCurrentViewAngles(current)) {
            Diagnostics::Warn("Hero skill viewpoint tick read failed. skill=%s phase=%s",
                skillId.c_str(), ViewpointPhaseName(runtime.phase));
            return;
        }

        Diagnostics::Info("Hero skill viewpoint tick. skill=%s phase=%s currentPitch=%.2f targetPitch=%.2f deltaPitch=%.2f currentYaw=%.2f targetYaw=%.2f deltaYaw=%.2f speed=%.2f dt=%.4f fired=%d jumped=%d",
            skillId.c_str(),
            ViewpointPhaseName(runtime.phase),
            current.X * kRadToDeg,
            targetPitch * kRadToDeg,
            (targetPitch - current.X) * kRadToDeg,
            current.Y * kRadToDeg,
            targetYaw * kRadToDeg,
            NormalizeAngle(targetYaw - current.Y) * kRadToDeg,
            speedDeg,
            deltaSeconds,
            runtime.fired ? 1 : 0,
            runtime.jumped ? 1 : 0);
    }

    float DeltaSeconds(ViewpointRuntime& runtime, Clock::time_point now)
    {
        if (runtime.lastTick.time_since_epoch().count() == 0) {
            runtime.lastTick = now;
            return 1.0f / 144.0f;
        }

        const float dt = std::chrono::duration<float>(now - runtime.lastTick).count();
        runtime.lastTick = now;
        return std::clamp(dt, 1.0f / 1000.0f, 0.1f);
    }

    float PickPhaseSpeed(float baseSpeed, float randomRange)
    {
        baseSpeed = std::clamp(baseSpeed, 0.0f, 4000.0f);
        randomRange = std::clamp(randomRange, 0.0f, 4000.0f);
        if (randomRange <= 0.0f)
            return baseSpeed;

        const float low = (std::max)(0.0f, baseSpeed - randomRange);
        const float high = (std::min)(4000.0f, baseSpeed + randomRange);
        if (high <= low)
            return low;

        std::uniform_real_distribution<float> distribution(low, high);
        std::lock_guard<std::mutex> lock(g_randomMutex);
        return distribution(g_random);
    }

    float PickSignedJitter(float range)
    {
        range = std::clamp(range, 0.0f, 20.0f);
        if (range <= 0.0f)
            return 0.0f;

        std::uniform_real_distribution<float> distribution(-range, range);
        std::lock_guard<std::mutex> lock(g_randomMutex);
        return distribution(g_random);
    }

    int PickSequenceDurationMs(const Config::HeroSkillSequenceStep& step)
    {
        float speedScale = step.speedScale;
        if (!std::isfinite(speedScale))
            speedScale = 1.0f;
        speedScale = std::clamp(speedScale, 0.5f, 2.0f);

        float duration = static_cast<float>(std::clamp(step.durationMs, 0, 1000)) * speedScale;
        const int jitterMs = std::clamp(step.jitterMs, 0, 50);
        if (jitterMs > 0) {
            std::uniform_int_distribution<int> distribution(-jitterMs, jitterMs);
            std::lock_guard<std::mutex> lock(g_randomMutex);
            duration += static_cast<float>(distribution(g_random));
        }

        return std::clamp(static_cast<int>(std::lround(duration)), 5, 1000);
    }

    int NominalSequenceDurationMs(const Config::HeroSkillSequenceStep& step)
    {
        float speedScale = std::isfinite(step.speedScale) ? step.speedScale : 1.0f;
        speedScale = std::clamp(speedScale, 0.5f, 2.0f);
        const float duration =
            static_cast<float>(std::clamp(step.durationMs, 0, 1000)) * speedScale;
        return std::clamp(static_cast<int>(std::lround(duration)), 5, 1000);
    }

    bool SequenceShotEdge(int previousMask, int nextMask)
    {
        return (nextMask & 0x01) != 0 && (previousMask & 0x01) == 0;
    }

    AimFirePhase::Tuning SequenceFirePhaseTuning(const Config::HeroSkillSettings& settings)
    {
        AimFirePhase::Tuning tuning{};
        tuning.pauseMs = settings.sequencePostFirePauseMs;
        tuning.recoveryMs = settings.sequenceRecoveryMs;
        tuning.pauseYawScale = settings.sequencePostFireYawScale;
        tuning.pausePitchScale = settings.sequencePostFirePitchScale;
        tuning.preFireBoostWindowMs = settings.sequencePreFireBoostWindowMs;
        tuning.preFireBoostScale = settings.sequencePreFireBoostScale;
        return tuning;
    }

    float TimeUntilNextSequenceShotMs(
        const std::vector<Config::HeroSkillSequenceStep>& steps,
        size_t stepIndex,
        float elapsedInStepMs,
        int effectiveDurationMs)
    {
        if (steps.empty())
            return 0.0f;

        stepIndex %= steps.size();
        float remaining = (std::max)(
            0.0f,
            static_cast<float>(effectiveDurationMs) - (std::max)(0.0f, elapsedInStepMs));
        int previousMask = steps[stepIndex].buttonMask;
        for (size_t offset = 1; offset <= steps.size(); ++offset) {
            const size_t nextIndex = (stepIndex + offset) % steps.size();
            const int nextMask = steps[nextIndex].buttonMask;
            if (SequenceShotEdge(previousMask, nextMask))
                return remaining;

            remaining += static_cast<float>(NominalSequenceDurationMs(steps[nextIndex]));
            previousMask = nextMask;
        }

        return 2000.0f;
    }

    AimFirePhase::Phase ResolveSequenceTrackingPhase(
        const std::vector<Config::HeroSkillSequenceStep>& steps,
        const Config::HeroSkillSettings& settings,
        size_t stepIndex,
        Clock::time_point stepStarted,
        int effectiveDurationMs,
        Clock::time_point lastShotStarted)
    {
        if (!settings.sequencePhaseAwareTracking || steps.empty() ||
            stepStarted.time_since_epoch().count() <= 0) {
            return {};
        }

        const Clock::time_point now = Clock::now();
        const float elapsedInStepMs = static_cast<float>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - stepStarted).count()) /
            1000.0f;
        const bool shotObserved = lastShotStarted.time_since_epoch().count() > 0;
        const float elapsedSinceShotMs = shotObserved
            ? static_cast<float>(
                std::chrono::duration_cast<std::chrono::microseconds>(now - lastShotStarted).count()) /
                1000.0f
            : 0.0f;
        const float untilNextShotMs = TimeUntilNextSequenceShotMs(
            steps,
            stepIndex,
            elapsedInStepMs,
            effectiveDurationMs);
        return AimFirePhase::ResolveTimeline(
            elapsedSinceShotMs,
            untilNextShotMs,
            shotObserved,
            SequenceFirePhaseTuning(settings));
    }

    bool EnterSequenceStep(const std::string& skillId,
                           int& currentMask,
                           const Config::HeroSkillSequenceStep& step,
                           std::uint64_t expectedGeneration = 0)
    {
        if (!SetSequenceButtonMask(
                skillId,
                currentMask,
                step.buttonMask,
                expectedGeneration)) {
            return false;
        }
        currentMask = step.buttonMask;
        return true;
    }

    void SleepUntilSequenceDeadline(std::stop_token stopToken, Clock::time_point deadline)
    {
        while (!stopToken.stop_requested()) {
            const Clock::time_point now = Clock::now();
            if (now >= deadline)
                return;

            const auto remaining = deadline - now;
            if (remaining > std::chrono::milliseconds(2))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            else
                std::this_thread::yield();
        }
    }

    const char* SequenceWorkerExitReasonName(SequenceWorkerExitReason reason)
    {
        switch (reason) {
        case SequenceWorkerExitReason::Running:       return "running";
        case SequenceWorkerExitReason::StopRequested: return "stop_requested";
        case SequenceWorkerExitReason::ActivationReleased:return "activation_checkpoint";
        case SequenceWorkerExitReason::RuntimeChanged:return "runtime_changed";
        case SequenceWorkerExitReason::AmmoBudget:    return "ammo_guard_budget";
        case SequenceWorkerExitReason::OutputFailure: return "output_failed";
        default:                                      return "unknown";
        }
    }

    bool SequenceWorkerRuntimeStillValid(std::uint64_t startGeneration)
    {
        const OutputRuntimeState current = CurrentOutputRuntimeState();
        return HeroSkillDetail::SequenceWorkerRuntimeMatches(
            startGeneration,
            current.backendGeneration,
            current.outputGateOpen);
    }

    void RunSequenceWorker(std::stop_token stopToken,
                           std::string skillId,
                           std::vector<Config::HeroSkillSequenceStep> steps,
                           bool ammoGuardEnabled,
                           int ammoGuardReserve,
                           std::uint64_t startGeneration,
                           std::shared_ptr<SequenceWorkerCompletion> completion)
    {
        timeBeginPeriod(1);

        int currentMask = 0;
        size_t stepIndex = 0;
        Clock::time_point lastShotStarted{};
        SequenceWorkerExitReason exitReason = SequenceWorkerExitReason::StopRequested;
        Diagnostics::Info("Hero skill sequence worker started. skill=%s steps=%zu",
            skillId.c_str(), steps.size());

        while (!stopToken.stop_requested() && !steps.empty()) {
            if (!SequenceWorkerRuntimeStillValid(startGeneration)) {
                exitReason = SequenceWorkerExitReason::RuntimeChanged;
                break;
            }
            if (stepIndex >= steps.size())
                stepIndex = 0;

            const Config::HeroSkillSequenceStep& step = steps[stepIndex];
            const int durationMs = PickSequenceDurationMs(step);
            if (ConsumeSequenceAmmoBudgetForStep(
                    skillId,
                    currentMask,
                    step.buttonMask,
                    ammoGuardEnabled,
                    ammoGuardReserve)) {
                exitReason = SequenceWorkerExitReason::AmmoBudget;
                break;
            }
            if (!SequenceWorkerRuntimeStillValid(startGeneration)) {
                exitReason = SequenceWorkerExitReason::RuntimeChanged;
                break;
            }
            const int previousMask = currentMask;
            if (!EnterSequenceStep(
                    skillId,
                    currentMask,
                    step,
                    startGeneration)) {
                exitReason = SequenceWorkerRuntimeStillValid(startGeneration)
                    ? SequenceWorkerExitReason::OutputFailure
                    : SequenceWorkerExitReason::RuntimeChanged;
                break;
            }

            const Clock::time_point stepStarted = Clock::now();
            if (SequenceShotEdge(previousMask, step.buttonMask))
                lastShotStarted = stepStarted;
            if (completion) {
                completion->Publish({stepIndex, stepStarted, durationMs, lastShotStarted});
            }

            if (SequenceDiagnosticsEnabled()) {
                Diagnostics::Aim("sequence.step skill=%s step=%zu mask=0x%02X durationMs=%d baseMs=%d scale=%.3f jitterMs=%d",
                    skillId.c_str(),
                    stepIndex + 1,
                    step.buttonMask,
                    durationMs,
                    step.durationMs,
                    step.speedScale,
                    step.jitterMs);
            }

            SleepUntilSequenceDeadline(
                stopToken,
                stepStarted + std::chrono::milliseconds(durationMs));
            ++stepIndex;
        }

        (void)TimedOutputScheduler().Cancel(SequenceOwnerKey(skillId));
        timeEndPeriod(1);
        if (completion) {
            completion->reason.store(exitReason, std::memory_order_release);
        }
        Diagnostics::Info(
            "Hero skill sequence worker stopped. skill=%s reason=%s",
            skillId.c_str(),
            SequenceWorkerExitReasonName(exitReason));
    }

    void RunAsheComboWorker(std::stop_token stopToken,
                            std::string skillId,
                            int activationKey,
                            bool ammoGuardEnabled,
                            int ammoGuardReserve,
                            std::uint64_t startGeneration,
                            std::shared_ptr<SequenceWorkerCompletion> completion)
    {
        timeBeginPeriod(1);
        AsheCombo::Runner runner;
        runner.Start();
        AsheCombo::AmmoGate ammoGate;
        if (ammoGuardEnabled && activationKey >= 0)
            (void)V2::Vision::RequestAsheAmmoCapture();
        int currentMask = 0;
        SequenceTimeline timeline;
        SequenceWorkerExitReason reason = SequenceWorkerExitReason::StopRequested;
        const auto microseconds = [](Clock::time_point value) {
            return std::chrono::duration_cast<std::chrono::microseconds>(
                value.time_since_epoch()).count();
        };
        AsheActivationSample activation{};
        const auto valid = [&] {
            if (stopToken.stop_requested()) return false;
            activation = activationKey >= 0 ? SampleAsheActivation(activationKey)
                : AsheActivationSample{true, completion->activationHeld.load(std::memory_order_acquire)};
            if (!RuntimeWorkersRunning() || !SkillLogicalOutputAllowed() ||
                Config::Menu.load(std::memory_order_acquire) ||
                !activation.available ||
                !SequenceWorkerRuntimeStillValid(startGeneration)) {
                reason = SequenceWorkerExitReason::RuntimeChanged;
                return false;
            }
            return true;
        };
        const auto wait = [&](Clock::time_point until) {
            while (Clock::now() < until) {
                if (!valid()) return false;
                if (until - Clock::now() > std::chrono::milliseconds(2))
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                else std::this_thread::yield();
            }
            return valid();
        };
        const auto setMask = [&](int nextMask) {
            if (!valid()) return false;
            if (!SetSequenceButtonMask(skillId, currentMask, nextMask, startGeneration)) {
                reason = SequenceWorkerExitReason::OutputFailure;
                return false;
            }
            currentMask = nextMask;
            return true;
        };
        Diagnostics::Info("Ashe KOI combo started. skill=%s scopeMs=%d followupMs=%d clickMs=%d shotClock=submitted_complete_click",
            skillId.c_str(), AsheCombo::kScopeWaitMs, AsheCombo::kFollowupWaitMs, AsheCombo::kClickHoldMs);
        while (valid()) {
            const auto now = Clock::now();
            const auto decision = runner.Advance(microseconds(now), activation.down);
            if (decision.finished) {
                reason = SequenceWorkerExitReason::ActivationReleased;
                break;
            }
            timeline.asheStage = decision.stage;
            timeline.asheShot = decision.shot;
            timeline.stepStarted = now;
            timeline.stepDurationMs = decision.deadlineUs > 0
                ? static_cast<int>((std::max)(std::int64_t{0}, decision.deadlineUs - microseconds(now)) / 1000) : 0;
            completion->Publish(timeline);
            if (decision.action == AsheCombo::Action::None) {
                // Poll hard cancellation independently of the ordinary skill
                // tick. Activation release is read only at runner checkpoints.
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            if (decision.action == AsheCombo::Action::Click) {
                V2::Vision::AsheAmmoSnapshot ammo;
                bool permitted = false;
                bool waitingReported = false;
                const auto ammoWaitStarted = Clock::now();
                while (valid()) {
                    ammo = V2::Vision::ReadAsheAmmo(true);
                    const auto permit = ammoGate.Check(ammoGuardEnabled, ammo.known,
                        ammo.remaining, ammoGuardReserve, ammo.sequence, ammo.epoch);
                    if (permit == AsheCombo::ShotPermit::Allow) { permitted = true; break; }
                    if (permit == AsheCombo::ShotPermit::ReserveReached) {
                        reason = SequenceWorkerExitReason::AmmoBudget;
                        break;
                    }
                    // Unknown OCR is not an empty/full clip. Wait for actual
                    // HUD evidence, with immediate release of owned controls
                    // if the user lets go while this shot is still uncommitted.
                    if (!activation.down) { reason = SequenceWorkerExitReason::ActivationReleased; break; }
                    if (!waitingReported && Clock::now() - ammoWaitStarted >= std::chrono::milliseconds(150)) {
                        Diagnostics::Info("Ashe ammo wait. skill=%s shot=%d reason=%s sequence=%llu ageMs=%.1f",
                            skillId.c_str(), decision.shot, ammo.known ? "awaiting_new_frame" : "hud_unknown",
                            static_cast<unsigned long long>(ammo.sequence), ammo.ageMs);
                        waitingReported = true;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (!permitted) break;
                if (!setMask(currentMask | 0x01)) break;
                if (!wait(Clock::now() + std::chrono::milliseconds(AsheCombo::kClickHoldMs))) break;
                if (!setMask(currentMask & ~0x01)) break;
                // Only the pitch pause follows submitted input. The observed
                // HUD owns ammunition; rejected game clicks never consume an
                // estimated bullet or prematurely stop the tail of a clip.
                timeline.lastShotStarted = Clock::now();
                ++timeline.submittedShots;
                ammoGate.Submitted(ammo.sequence, ammo.epoch);
                completion->Publish(timeline);
                Diagnostics::Aim("sequence.submitted_shot skill=%s shot=%d total=%llu phase=%d proxy=complete_click",
                    skillId.c_str(), decision.shot,
                    static_cast<unsigned long long>(timeline.submittedShots),
                    static_cast<int>(decision.stage));
            } else if (!setMask(decision.action == AsheCombo::Action::ScopeDown ? 0x02 : 0x00)) {
                break;
            }
            runner.Complete(microseconds(Clock::now()));
        }
        (void)TimedOutputScheduler().Cancel(SequenceOwnerKey(skillId));
        runner.Cancel();
        completion->reason.store(reason, std::memory_order_release);
        timeEndPeriod(1);
        Diagnostics::Info("Ashe KOI combo stopped. skill=%s reason=%s",
            skillId.c_str(), SequenceWorkerExitReasonName(reason));
    }

    void BeginViewpoint(const std::string& skillId,
                        ViewpointRuntime& runtime,
                        const Config::HeroSkillSettings& params)
    {
        const bool prevKeyDown = runtime.prevKeyDown;
        runtime = ViewpointRuntime{};
        runtime.prevKeyDown = prevKeyDown;

        const int activationVk = Labels::AimActivationKeyVk(params.key);
        if (activationVk > 0 && params.runtimeOutputVk > 0 && activationVk == params.runtimeOutputVk) {
            runtime.phase = ViewpointPhase::Cancelled;
            RefreshAnyInputSequenceActive();
            if (ShouldLogSkillGuard(skillId + ":viewpoint_key_conflict")) {
                Diagnostics::Warn(
                    "Hero skill viewpoint blocked: activation key conflicts with secondary-fire output. skill=%s vk=%d",
                    skillId.c_str(), activationVk);
            }
            return;
        }

        Vector3 currentAngles{};
        if (!TryReadCurrentViewAngles(currentAngles)) {
            runtime.phase = ViewpointPhase::Cancelled;
            Diagnostics::Warn("Hero skill viewpoint start failed: no view angle. skill=%s", skillId.c_str());
            return;
        }

        runtime.initialAngles = currentAngles;

        const float pitchDownTargetDeg = std::clamp(params.pitchDownTargetAngle, 0.0f, 180.0f);
        const float effectivePitchDownTarget = ClampViewPitchTarget(pitchDownTargetDeg * kDegToRad);
        const float effectivePitchDownTargetDeg = effectivePitchDownTarget * kRadToDeg;
        const int durationBaseMs = std::clamp(params.pitchDownDurationMs, 20, 100);
        const float durationJitterMs = std::clamp(params.pitchDownDurationJitter, 0.0f, 50.0f);
        const float pitchUpReturnJitterDeg = PickSignedJitter(params.pitchUpOffsetJitter);
        const float durationMs = (std::max)(
            1.0f,
            PickPhaseSpeed(static_cast<float>(durationBaseMs),
                           durationJitterMs));

        runtime.pitchDownSpeedDeg = std::clamp((pitchDownTargetDeg / durationMs) * 1000.0f, 0.0f, 4000.0f);
        runtime.pitchUpTargetAngle = ClampViewPitchTarget(runtime.initialAngles.X + pitchUpReturnJitterDeg * kDegToRad);
        const float pitchUpTravelDeg = std::fabs(effectivePitchDownTargetDeg - runtime.pitchUpTargetAngle * kRadToDeg);
        runtime.pitchUpSpeedDeg = std::clamp((pitchUpTravelDeg / durationMs) * 1000.0f, 0.0f, 4000.0f);
        runtime.skillVk = params.runtimeOutputVk;
        runtime.jumpVk = params.runtimeJumpVk;
        runtime.phase = ViewpointPhase::PitchDown;
        runtime.phaseStarted = Clock::now();
        runtime.lastTick = runtime.phaseStarted;
        g_anyInputSequenceActive.store(true, std::memory_order_release);
        SyncSkillGlobalAimPreemptLease(true);
        TimedOutputScheduler().CancelSource(OutputOwnerSource::GlobalAim);
        TimedOutputScheduler().CancelSource(OutputOwnerSource::Trigger);

        Diagnostics::Info("Hero skill viewpoint started. skill=%s durationMs=%.2f requestedDownTarget=%.2f effectiveDownTarget=%.2f downSpeed=%.2f returnJitter=%.2f effectiveUpTarget=%.2f upSpeed=%.2f initialPitch=%.2f initialYaw=%.2f",
            skillId.c_str(),
            durationMs,
            pitchDownTargetDeg,
            effectivePitchDownTargetDeg,
            runtime.pitchDownSpeedDeg,
            pitchUpReturnJitterDeg,
            runtime.pitchUpTargetAngle * kRadToDeg,
            runtime.pitchUpSpeedDeg,
            runtime.initialAngles.X * kRadToDeg,
            runtime.initialAngles.Y * kRadToDeg);
    }

    // Rough device-counts-per-degree constant for fast viewpoint moves.
    // Bypasses sensitivity calibration and move-splitting — we just want raw speed.
    constexpr float kViewpointCountsPerDegree = 18.0f;

    void FastRawMouseMove(float pitchDeg, float yawDeg)
    {
        const int px = static_cast<int>(std::lround(yawDeg * kViewpointCountsPerDegree));
        const int py = static_cast<int>(std::lround(pitchDeg * kViewpointCountsPerDegree));

        if (px == 0 && py == 0)
            return;
        if (ShouldSuppressOutput("fast_raw_mouse_move"))
            return;
        const OutputRuntimeState runtime = CurrentOutputRuntimeState();
        if (!runtime.outputGateOpen || runtime.backendGeneration == 0)
            return;
        ScopedMouseMoveOwnership skillMouseLease(
            MouseMoveOwner::HeroSkill,
            /*trailingSoftMuteHoldUs=*/25000ULL);
        const int status = V2::Output::DispatchMouseMoveForGeneration(
            runtime.backendGeneration,
            px,
            py,
            0);
        const float yaw = Config::OutputYawCountsPerRadian();
        const float pitch = Config::OutputPitchCountsPerRadian();
        if (status == 0 && yaw > 0.0f && pitch > 0.0f) {
            TargetingDetail::RecordIntentProgramSent(
                Vector3{ static_cast<float>(py) / pitch, -static_cast<float>(px) / yaw, 0.0f });
        }
    }

    bool MovePitchToward(float targetPitch, float speedDeg, float deltaSeconds)
    {
        Vector3 current{};
        if (!TryReadCurrentViewAngles(current))
            return false;

        const float deltaPitch = targetPitch - current.X;
        if (std::fabs(deltaPitch) <= kPitchDoneEpsilonRad)
            return true;

        const float maxStepRad = (std::max)(0.0f, speedDeg) * kDegToRad * deltaSeconds;
        if (maxStepRad <= 0.0f)
            return false;

        const float stepRad = ClampDelta(deltaPitch, maxStepRad);
        FastRawMouseMove(stepRad * kRadToDeg, 0.0f);

        return false;
    }

    bool MoveYawToward(float targetYaw, float speedDeg, float deltaSeconds)
    {
        Vector3 current{};
        if (!TryReadCurrentViewAngles(current))
            return false;

        const float deltaYaw = NormalizeAngle(targetYaw - current.Y);
        if (std::fabs(deltaYaw) <= kYawDoneEpsilonRad)
            return true;

        const float maxStepRad = (std::max)(0.0f, speedDeg) * kDegToRad * deltaSeconds;
        if (maxStepRad <= 0.0f)
            return false;

        const float stepRad = ClampDelta(deltaYaw, maxStepRad);
        FastRawMouseMove(0.0f, stepRad * kRadToDeg);

        return false;
    }

    constexpr AimPriority TrackingAimPriorityForSelection(int aimBone) noexcept
    {
        switch (aimBone) {
        case Config::kAimBoneChest:
            return AimPriority::BodyCenter;
        case Config::kAimBoneNeck:
            return AimPriority::NeckSpread;
        case Config::kAimBoneClosest:
            return AimPriority::NearestHitbox;
        case Config::kAimBoneHead:
        default:
            return AimPriority::HeadOnly;
        }
    }

    struct ScopedTrackingConfig {
        Config::ScopedLocalConfigOverride configOverride;
        float previousSelectedFov = Config::selectedAimFovDeg;
        bool previousAimPlanEnabled = Config::targetAimPlanEnabled;
        Config::SlotTargetRules previousTargetRules = Config::slotTargetRules;
        explicit ScopedTrackingConfig(const Config::HeroSkillTrackingParams& params)
        {
            Config::HeroPreset overlay = Config::MakeHeroPresetFromCurrent();
            overlay.behaviorRef = params.behaviorRef;
            OW::Remake::NormalizeBehaviorPresetRef(overlay.behaviorRef);
            const auto resolvedPreset = Config::ResolveBehaviorPreset(overlay.behaviorRef);
            overlay.aimBehavior = OW::Remake::LegacyBehaviorIndexFromKind(resolvedPreset.behavior);
            overlay.aimMode = Config::IsTrackingBehavior(overlay.aimBehavior) ? 0 : 1;
            overlay.aimPlan = {};
            overlay.aimPlan.overrideMotion = true;
            overlay.aimPlan.motion = resolvedPreset.motionParams;
            overlay.aimPlan.motion.method = resolvedPreset.EffectiveRulePlannerIndex();
            overlay.fov = params.fov;
            overlay.smooth = resolvedPreset.speedScale;
            // Skill tracking has its own FOV and bone selection. The ordinary
            // Aim Slot's capture/contour, distance-FOV, range, team, and
            // candidate target rules cannot narrow or drop skill targets.
            overlay.fovMode=Config::kFovModeFixed;
            overlay.dynamicFovPresetId=-1;
            overlay.contourEnabled=false;
            overlay.predictionMode=0;
            overlay.targetTeam=0;
            overlay.minDistance=0.0f;
            overlay.maxDistance=0.0f;
            overlay.maxHeadDistance=0.0f;
            overlay.requireTargetable=false;
            overlay.ignoreSombraStealth=false;
            overlay.maxTargetSpeedMps=0.0f;
            overlay.allyHealthMaxPercent=100.0f;
            overlay.bone=params.bone;overlay.autoBone=params.bone==Config::kAimBoneClosest;
            overlay.aimBoneMask=HeroSkillDetail::TrackingBoneMaskForSelection(params.bone);
            overlay.allyBoneMask=overlay.aimBoneMask;
            overlay.boneSelectionMode=params.bone==Config::kAimBoneClosest ? 2 : 0;
            overlay.preferredBone=params.bone==Config::kAimBoneClosest
                ? Config::kAimBoneChest
                : Config::NormalizeAimBone(params.bone);
            overlay.aimPriority=static_cast<int>(TrackingAimPriorityForSelection(params.bone));
            overlay.hitAcceptance=static_cast<int>(params.bone==Config::kAimBoneClosest
                ? HitAcceptance::AnyValidHitbox
                : HitAcceptance::SelectedOnly);
            overlay.barrierPolicy=static_cast<int>(BarrierPolicy::IgnoreBarrier);
            overlay.roleUtilityMode=static_cast<int>(RoleUtilityMode::Auto);
            overlay.hitbox=params.hitbox;
            Config::ApplyLocalHeroAimPreset(overlay);
            Config::targetAimPlanEnabled = false;
            Config::SlotTargetRules trackingRules{};
            trackingRules.active = true;
            trackingRules.allyBoneMask = overlay.aimBoneMask;
            trackingRules.predictionAlgorithm = overlay.predictionAlgorithm;
            trackingRules.boneSelectionMode = overlay.boneSelectionMode;
            trackingRules.preferredBone = overlay.preferredBone;
            trackingRules.aimPriority = overlay.aimPriority;
            trackingRules.hitAcceptance = overlay.hitAcceptance;
            trackingRules.barrierPolicy = overlay.barrierPolicy;
            trackingRules.roleUtilityMode = overlay.roleUtilityMode;
            Config::slotTargetRules = trackingRules;
            // Custom skill targeting can bypass GetVector3/PublishSelectedAimPlan.
            Config::selectedAimFovDeg = Config::View_Fov();
        }
        ~ScopedTrackingConfig() {
            Config::selectedAimFovDeg = previousSelectedFov;
            Config::targetAimPlanEnabled = previousAimPlanEnabled;
            Config::slotTargetRules = previousTargetRules;
        }
    };

    bool IsConfiguredAimSlotKeyDown(int keySetting, bool rmbHeld)
    {
        if (keySetting == 0)
            return rmbHeld;
        const int vk = Labels::AimActivationKeyVk(keySetting);
        return vk > 0 && AimbotDetail::IsInputVkDown(vk, keySetting);
    }

    bool TryResolveActiveHeroAimSlot(uint64_t heroId,
                                     Config::HeroSlotPreset& outSlot,
                                     bool& outHasConfiguredSlots,
                                     bool& outKeyMatched)
    {
        outSlot = {};
        outHasConfiguredSlots = false;
        outKeyMatched = false;
        if (!heroId)
            return false;

        Config::ScopedConfigRead configRead;
        const bool rmbHeld = AimbotDetail::IsInputVkDown(
            V2::HeroSettings::Key(heroId, V2::HeroSettings::Action::Secondary));

        Config::HeroSlotPreset fallbackSlot{};
        int fallbackPriority = -1;
        Config::HeroSlotPreset pressedSlot{};
        int pressedPriority = -1;

        for (int slotIndex = 0; slotIndex < Config::kMaxHeroPresetSlots; ++slotIndex) {
            Config::HeroSlotPreset slot{};
            if (!Config::TryGetHeroAimSlot(heroId, slotIndex, slot))
                continue;
            outHasConfiguredSlots = true;
            if (!slot.enabled)
                continue;

            if (slot.preset.targetTeam != 0 &&
                slot.preset.allyKey != Labels::kAimActivationKeyNoneIndex &&
                IsConfiguredAimSlotKeyDown(slot.preset.allyKey, rmbHeld) &&
                Config::AimScopeFallbackSelectionPriority(slot.scopeRequirement, rmbHeld) >= 0) {
                outSlot = slot;
                outKeyMatched = true;
                return true;
            }

            const int pressedPrio = Config::AimScopePressedSelectionPriority(
                slot.scopeRequirement, rmbHeld, slot.preset.key);
            if (pressedPrio > pressedPriority &&
                IsConfiguredAimSlotKeyDown(slot.preset.key, rmbHeld)) {
                pressedSlot = slot;
                pressedPriority = pressedPrio;
            }

            const int fallbackPrio = Config::AimScopeFallbackSelectionPriority(
                slot.scopeRequirement, rmbHeld);
            if (fallbackPrio > fallbackPriority) {
                fallbackSlot = slot;
                fallbackPriority = fallbackPrio;
            }
        }

        if (pressedPriority >= 0) {
            outSlot = pressedSlot;
            outKeyMatched = true;
            return true;
        }
        if (fallbackPriority >= 0) {
            outSlot = fallbackSlot;
            return true;
        }
        return false;
    }

    bool IsActiveHeroAimKeyDown(uint64_t heroId)
    {
        Config::HeroSlotPreset activeSlot{};
        bool hasConfiguredSlots = false;
        bool keyMatched = false;
        if (TryResolveActiveHeroAimSlot(heroId, activeSlot, hasConfiguredSlots, keyMatched))
            return keyMatched;
        if (hasConfiguredSlots)
            return false;
        Config::ScopedConfigRead configRead;
        return AimbotDetail::IsInputVkDown(
            Labels::AimActivationKeyVk(Config::View_aim_key()));
    }

    bool ResolveHeroIgnoreInvisible(uint64_t heroId)
    {
        Config::HeroSlotPreset activeSlot{};
        bool hasConfiguredSlots = false;
        bool keyMatched = false;
        if (TryResolveActiveHeroAimSlot(heroId, activeSlot, hasConfiguredSlots, keyMatched))
            return activeSlot.preset.ignoreInvisible;
        Config::ScopedConfigRead configRead;
        return Config::View_aimbotIgnoreInvisible();
    }

    uint64_t HashSkillBodyIdentity(const SkillConditions::BodyIdentity& body) noexcept
    {
        uint64_t h = 14695981039346656037ULL;
        for (const uint64_t part : body) {
            h ^= part;
            h *= 1099511628211ULL;
        }
        return h ? h : 1ULL;
    }

    bool TryReadSkillCameraPose(Vector3& outLocalAngle,
                                Vector3& outCameraPos,
                                Matrix& outViewMatrix,
                                Vector2& outScreenSize)
    {
        if (!RuntimeWorkersRunning() || !HasFreshViewMatrices())
            return false;
        Matrix viewXor{};
        GetViewMatricesSnapshot(outViewMatrix, viewXor);
        const DirectX::XMFLOAT3 cam = viewXor.get_location();
        const float camLen = std::sqrt(cam.x * cam.x + cam.y * cam.y + cam.z * cam.z);
        if (!std::isfinite(camLen) || camLen < 1.0f)
            return false;
        if (!TryReadCurrentViewAngles(outLocalAngle) ||
            !std::isfinite(outLocalAngle.X) || !std::isfinite(outLocalAngle.Y)) {
            return false;
        }
        outCameraPos = Vector3(cam.x, cam.y, cam.z);
        outScreenSize = ScreenSizeSnapshot();
        return true;
    }

    void PopulateCommonSkillStepInput(OW::Remake::UnifiedAimStepInput& stepIn,
                                      const Vector3& localAngle,
                                      const Vector3& cameraPos,
                                      const Vector3& targetWorldPos,
                                      const Matrix& viewMatrix,
                                      const Vector2& screenSize,
                                      const OW::Remake::BehaviorPresetRef& behaviorRef,
                                      float fovDeg,
                                      uint64_t targetKey,
                                      uint64_t sampleTimeUs)
    {
        const auto conversion = Config::ReadOutputConversionSnapshot();
        float yawCpr = 0.0f;
        float pitchCpr = 0.0f;
        OW::ResolveEffectiveOutputCountsPerRadian(
            conversion,
            TargetingDetail::SnapshotLocalEntity().HeroID,
            viewMatrix,
            yawCpr,
            pitchCpr);

        stepIn.behaviorRef = behaviorRef;
        OW::Remake::NormalizeBehaviorPresetRef(stepIn.behaviorRef);
        stepIn.hasBehaviorRef = true;
        stepIn.localAngle = localAngle;
        stepIn.cameraPos = cameraPos;
        stepIn.targetWorldPos = targetWorldPos;
        stepIn.hasCameraAndTargetPos = true;
        stepIn.viewMatrix = viewMatrix;
        stepIn.screenSize = screenSize;
        stepIn.hasScreenProjection = (screenSize.X >= 64.0f && screenSize.Y >= 64.0f);
        stepIn.effectiveFovDeg = (std::isfinite(fovDeg) && fovDeg > 0.0f) ? fovDeg : 15.0f;
        stepIn.sampleTimeUs = sampleTimeUs;
        stepIn.targetKey = targetKey;
        stepIn.sessionGeneration = CurrentOutputRuntimeState().backendGeneration;
        stepIn.connectionEpoch = ProcessConnection::ConnectionEpoch();
        stepIn.yawCountsPerRad = yawCpr;
        stepIn.pitchCountsPerRad = pitchCpr;
        stepIn.effectiveGameSensitivity =
            (std::isfinite(conversion.effectiveGameSensitivity) && conversion.effectiveGameSensitivity > 0.0f)
                ? conversion.effectiveGameSensitivity
                : 5.0f;
        stepIn.moveTimeMs = Config::outputInputDelayMs;
        stepIn.acquireHeroSkillLease = true;
        stepIn.heroSkillTrailingSoftMuteUs = 25000ULL;
        stepIn.recordIntentProgramSent = true;
        stepIn.recordIntoAimKinematicTail = false; // Strictly isolated from Aim KinematicTail
        stepIn.allowAbCurvesHandoff = false;
    }

    OW::Remake::UnifiedAimDispatchCallbacks MakeHeroSkillExecutorCallbacks()
    {
        OW::Remake::UnifiedAimDispatchCallbacks cb{};
        cb.resolvePreset = [](const OW::Remake::BehaviorPresetRef& ref) {
            return Config::ResolveBehaviorPreset(ref);
        };
        cb.ownershipArbiter = &RuntimeMouseMoveOwnership();
        cb.sendMouseMove = [](const Vector3& deltaRad,
                              int moveTimeMs,
                              const MouseMoveQuantizationOptions& options) {
            return SendMouseMove(deltaRad, moveTimeMs, options);
        };
        cb.recordIntentProgramSent = [](const Vector3& acceptedAngularRad, uint64_t dispatchMidUs) {
            TargetingDetail::RecordIntentProgramSent(acceptedAngularRad, dispatchMidUs);
        };
        cb.recordAimKinematicTail = {};
        cb.monotonicNowUs = []() {
            return TargetingDetail::MonotonicNowUs();
        };
        return cb;
    }

    void RunTrackingOverlayTick(const std::string& skillId,
                                SequenceRuntime& runtime,
                                const Config::HeroSkillTrackingParams& params,
                                bool prediction,
                                const AimFirePhase::Phase& phase = {})
    {
        const auto resolvedPreset = Config::ResolveBehaviorPreset(params.behaviorRef);
        const float trackingScale = std::clamp(phase.trackingScale, 0.0f, 3.0f);
        if (params.fov <= 0.0f || resolvedPreset.speedScale <= 0.0f || trackingScale <= 0.0f) {
            if (runtime.executorState.contextInitialized) {
                runtime.executorState.HoldClock();
                runtime.executorState.inFlight.Reset();
            }
            return;
        }

        TargetCandidate candidate{};
        {
            ScopedTrackingConfig trackingOverride(params);
            candidate = AcquireCurrentAimTarget(prediction);
        }
        const Vector3 targetVector =
            (candidate.valid &&
             candidate.tier == VisibilityTier::Engageable &&
             candidate.reactionRemainingMs <= 0.0f)
                ? candidate.aimPoint
                : Vector3{};
        const c_entity& target = candidate.entitySnapshot;
        if (AimbotDetail::IsZeroVector(targetVector) ||
            !AimbotDetail::IsPrimaryTargetSnapshotActionable(target)) {
            if (runtime.aimTarget[0]) {
                runtime.executorState.Reset();
                runtime.aimTarget = {};
            }
            return;
        }
        const auto body = SkillBodyIdentity(target);
        if (runtime.aimTarget != body) {
            runtime.executorState.Reset();
            runtime.aimTarget = body;
        }

        Vector3 localAngle{}, cameraPos{};
        Matrix viewMatrix{};
        Vector2 screenSize{};
        if (!TryReadSkillCameraPose(localAngle, cameraPos, viewMatrix, screenSize))
            return;

        const uint64_t sampleTimeUs = target.sample_time_us
            ? target.sample_time_us
            : static_cast<uint64_t>(target.anchor_sample_tick_ms) * 1000ULL;
        OW::Remake::UnifiedAimStepInput stepIn{};
        PopulateCommonSkillStepInput(
            stepIn,
            localAngle,
            cameraPos,
            targetVector,
            viewMatrix,
            screenSize,
            params.behaviorRef,
            params.fov,
            HashSkillBodyIdentity(body),
            sampleTimeUs);
        stepIn.externalSpeedScale = trackingScale;
        stepIn.yawScale = std::clamp(phase.yawScale, 0.0f, 1.0f);
        stepIn.pitchScale = std::clamp(phase.pitchScale, 0.0f, 1.0f);
        stepIn.deduplicateInFlightMove = true;
        stepIn.nowMs = GetTickCount64();

        const auto stepRes = OW::Remake::UnifiedAimExecutor::ExecuteWithCallbacks(
            runtime.executorState, stepIn, MakeHeroSkillExecutorCallbacks());
        if (stepRes.valid && Config::aimVerboseLog) {
            const int behavior = OW::Remake::LegacyBehaviorIndexFromKind(stepRes.resolvedPreset.behavior);
            Diagnostics::Aim("sequence.aim_tick skill=%s preset=%d behavior=%d method=%d speedScale=%.3f phaseScale=%.3f yawScale=%.3f pitchScale=%.3f paused=%d recovery=%d prefire=%d fov=%.3f prediction=%d purePx=%d targetIndex=%d",
                skillId.c_str(),
                stepRes.resolvedPreset.id,
                behavior,
                stepRes.resolvedRuleMethod,
                stepRes.resolvedPreset.speedScale * stepIn.externalSpeedScale,
                trackingScale,
                stepIn.yawScale,
                stepIn.pitchScale,
                phase.paused ? 1 : 0,
                phase.recovering ? 1 : 0,
                phase.preFireBoost ? 1 : 0,
                params.fov,
                prediction ? 1 : 0,
                stepRes.usedPurePixels ? 1 : 0,
                Config::Targetenemyi);
        }
    }

    bool IsFiniteVector(const Vector3& value)
    {
        return std::isfinite(value.X) && std::isfinite(value.Y) && std::isfinite(value.Z);
    }

    bool IsUsablePosition(const Vector3& value)
    {
        return IsFiniteVector(value) && value != Vector3(0.0f, 0.0f, 0.0f);
    }

    Vector3 SourcePositionForAction(const c_entity& local)
    {
        const Vector3 camera = TargetingDetail::CameraPosition();
        if (IsUsablePosition(camera))
            return camera;
        if (IsUsablePosition(local.head_pos))
            return local.head_pos;
        return local.pos;
    }

    Vector3 CandidatePositionForAction(const c_entity& entity)
    {
        if (IsUsablePosition(entity.head_pos))
            return entity.head_pos;
        if (IsUsablePosition(entity.chest_pos))
            return entity.chest_pos;
        if (IsUsablePosition(entity.neck_pos))
            return entity.neck_pos;
        return entity.pos;
    }

    float VitalityPercent(const c_entity& entity)
    {
        if (!std::isfinite(entity.PlayerHealth) || entity.PlayerHealth <= 0.0f)
            return 100.0f;

        float maxHealth = entity.PlayerHealthMax;
        if (!std::isfinite(maxHealth) || maxHealth <= 0.0f)
            maxHealth = entity.MaxHealth;
        if (!std::isfinite(maxHealth) || maxHealth <= 0.0f)
            return 100.0f;

        return std::clamp((entity.PlayerHealth / maxHealth) * 100.0f, 0.0f, 100.0f);
    }

    TrajectoryParams GetTrajectoryParams(const HeroSkillDefinition& definition)
    {
        const auto& defaults = definition.defaultSettings;
        TrajectoryParams params{defaults.projectileSpeed, defaults.distance,
            defaults.projectileGravity ? 9.8f : 0.f, defaults.projectileRadius, defaults.preFireDelayMs};
        const std::string id = definition.skillId;
        const std::string physicsId = definition.castGroup && *definition.castGroup ? definition.castGroup : id;
        if (const auto* physics = FindProjectilePhysicsProfile(
                physicsId == "energy-javelin" ? "orisa_energy_javelin" :
                physicsId == "particle-bomb" ? "zarya_particle_cannon_alt" : physicsId)) {
            if (params.speed <= 0) params.speed = physics->referenceSpeed;
            params.gravity = physics->gravityAcceleration;
            params.launchDirectionUpBias = physics->launchDirectionUpBias;
            params.preFireDelayMs = (std::max)(params.preFireDelayMs, physics->castDelayMs);
        }
        return params;
    }

    SkillProjectileRuntime ResolveSkillProjectileRuntime(const Config::HeroSkillSettings& settings,
                                                         const TrajectoryParams& params,
                                                         std::string_view profileId = {})
    {
        ProjectileSpec fallback{};
        fallback.enabledByDefault = params.speed > 0.0f;
        // Legacy skill fields are used only while creating a missing shared
        // profile. Once created, all consumers read the shared profile.
        fallback.projectileSpeed = settings.projectileSpeed > 0.0f
            ? settings.projectileSpeed : params.speed;
        fallback.gravity = settings.projectileGravity || params.gravity > 0.0f;
        fallback.projectileRadius = settings.projectileRadius > 0.0f
            ? settings.projectileRadius : params.projectileRadius;
        fallback.gravityAcceleration = params.gravity > 0.0f ? params.gravity : 9.8f;
        fallback.launchDirectionUpBias = params.launchDirectionUpBias;
        fallback.castDelayMs = settings.preFireDelayMs > 0.0f
            ? settings.preFireDelayMs : params.preFireDelayMs;
        const PredictionProfile profile = profileId.empty()
            ? PredictionProfile{}
            : ResolvePredictionProfile(profileId, 0, 0, fallback);
        const ProjectileSpec& shared = profileId.empty() ? fallback : profile.projectile;
        SkillProjectileRuntime runtime{};
        runtime.speed = shared.projectileSpeed;
        runtime.maxRange = params.maxRange;
        runtime.gravity = shared.gravity;
        runtime.gravityAcceleration = shared.gravityAcceleration > 0.0f
            ? shared.gravityAcceleration : (runtime.gravity ? 9.8f : 0.0f);
        runtime.launchDirectionUpBias = shared.launchDirectionUpBias;
        runtime.projectileRadius = shared.projectileRadius;
        runtime.preFireDelayMs = shared.castDelayMs;
        runtime.algorithm = OW::ClampPredictionAlgorithm(settings.predictionAlgorithm);
        return runtime;
    }



    Vector3 SkillAimPointForEntity(c_entity& entity, int boneSetting)
    {
        Vector3 aimPoint = TargetingDetail::ConfiguredBonePosition(entity, boneSetting);
        if (IsUsablePosition(aimPoint))
            return aimPoint;
        return CandidatePositionForAction(entity);
    }

    bool ResolveSkillAimPointForEntity(c_entity& entity,
                                       int boneSetting,
                                       const TargetingDetail::FovRuntimeContext& fovContext,
                                       int& outBoneId,
                                       Vector3& outPoint,
                                       int pinnedBoneId = -1)
    {
        if (pinnedBoneId >= 0) {
            outBoneId = pinnedBoneId;
            outPoint = TargetingDetail::CoreBoneHitboxCenter(entity, pinnedBoneId);
            return IsUsablePosition(outPoint) && outPoint != entity.pos;
        }
        if (boneSetting == Config::kAimBoneClosest) {
            const Matrix view = OW::SnapshotViewMatrix();
            const Vector2 crosshair = TargetingDetail::CrosshairCenter();
            if (TargetingDetail::TrySelectClosestCoreAimPoint(
                    entity,
                    fovContext,
                    view,
                    crosshair,
                    outBoneId,
                    outPoint)) {
                return true;
            }
        }

        const int normalizedBone = Config::NormalizeAimBone(boneSetting);
        outBoneId = AimBoneToSkeletonBoneId(normalizedBone);
        outPoint = SkillAimPointForEntity(entity, normalizedBone);
        return IsUsablePosition(outPoint);
    }

    float ResolveSkillHitWindow(const c_entity& entity,
                                int boneId,
                                const SkillProjectileRuntime& projectile,
                                float hitboxScalePercent)
    {
        // Aim, Trigger and Hero Skill consumers use the same native-shape
        // resolver.  The compiled bone radius remains the documented offline
        // fallback when the current native sample is unavailable.
        return ResolveEffectiveHitWindow(
            entity,
            boneId,
            nullptr,
            hitboxScalePercent,
            Config::kLegacyDefaultHitboxRadius,
            projectile.projectileRadius);
    }

    float ResolveMeleeHitWindow(const c_entity& entity,
                                int boneId,
                                float hitboxScalePercent,
                                float expansion)
    {
        // Melee range expansion is a separate world-space trigger margin. It
        // must not be treated as projectile radius or be scaled by the
        // per-skill hitbox percentage.
        const float baseWindow = ResolveEffectiveHitWindow(
            entity,
            boneId,
            nullptr,
            hitboxScalePercent,
            Config::kLegacyDefaultHitboxRadius);
        return (std::max)(0.0f, baseWindow) + (std::max)(0.0f, expansion);
    }

    struct AutoMeleeScanStats {
        int selectable = 0;
        int healthReady = 0;
        int rangeReadyBones = 0;
    };

    SkillAimCandidate FindBestAutoMeleeCandidate(const Config::HeroSkillSettings& settings,
                                                AutoMeleeScanStats& stats)
    {
        SkillAimCandidate best{};
        const float effectiveRange = settings.distance;
        if (!std::isfinite(effectiveRange) || effectiveRange <= 0.0f)
            return best;

        const c_entity local = TargetingDetail::SnapshotLocalEntity();
        const TargetingDetail::FovRuntimeContext view =
            TargetingDetail::SnapshotFovRuntimeContext();
        if (!view.valid)
            return best;

        const std::vector<c_entity> snapshot = TargetingDetail::SnapshotEntities();
        const float expansion = std::clamp(settings.meleeRadius, 0.0f, 2.0f);
        const bool ignoreInvisible = ResolveHeroIgnoreInvisible(local.HeroID);
        const EmbreeWorld::CompiledScenePtr embreeSnap =
            (ignoreInvisible && UI::Preferences::ActiveUsesEmbree())
                ? RayRuntime::SnapshotEmbreeScene()
                : EmbreeWorld::CompiledScenePtr{};
        const bool checkEmbreeStaticWall = embreeSnap && embreeSnap->Valid();
        float bestScore = (std::numeric_limits<float>::max)();
        float bestDistance = (std::numeric_limits<float>::max)();

        for (size_t index = 0; index < snapshot.size(); ++index) {
            const c_entity& entity = snapshot[index];
            if (!TargetingDetail::IsSelectableCandidate(entity, 0, local))
                continue;
            if (ignoreInvisible && !checkEmbreeStaticWall &&
                !TargetingDetail::SelectionVisible(entity))
                continue;
            if (ignoreInvisible && entity.HeroID == eHero::HERO_SOMBRA &&
                entity.sombraStealthKnown && entity.sombraStealth)
                continue;
            if (entity.skill1act && entity.HeroID == eHero::HERO_VENTURE)
                continue;
            ++stats.selectable;
            if (!AutoMelee::HealthEligible(entity.PlayerHealth, entity.PlayerHealthMax, settings))
                continue;
            ++stats.healthReady;

            // Check each window before ranking: a small, closer-to-center bone
            // must not hide a wider valid hit on another part of the body.
            for (size_t slot = 0; slot < entity.skeleton_bones.size(); ++slot) {
                int boneId = 0;
                Vector3 point{};
                if (!TargetingDetail::TryResolveSkeletonBonePoint(entity, slot, boneId, point))
                    continue;
                const float distance = view.camera.DistTo(point);
                if (!std::isfinite(distance) || distance > effectiveRange)
                    continue;
                ++stats.rangeReadyBones;
                const float radius = ResolveMeleeHitWindow(
                    entity,
                    boneId,
                    settings.tracking.hitbox,
                    expansion);
                if (!AutoMelee::InWindow(view, point, radius, effectiveRange))
                    continue;
                if (checkEmbreeStaticWall && embreeSnap->IsSegmentOccluded(view.camera, point))
                    continue;
                const float score = TargetingDetail::FovScoreDeg(view, point);
                if (!std::isfinite(score) ||
                    !(score < bestScore ||
                      (std::fabs(score - bestScore) <= 0.001f && distance < bestDistance)))
                    continue;

                best.valid = true;
                best.entity = entity;
                best.entityIndex = static_cast<int>(index);
                best.entityKey = entity.address ? entity.address : entity.LinkBase;
                best.boneId = boneId;
                best.distance = distance;
                best.vitalityPercent = entity.PlayerHealth;
                best.fovScore = score;
                best.hitWindow = radius;
                best.rawAimPoint = point;
                best.aimPoint = point;
                bestScore = score;
                bestDistance = distance;
            }
        }
        return best;
    }

    bool SkillAimWindowContains(const Vector3& observed, const Vector3& source,
                                const Vector3& point, float radius)
    {
        if (!IsFiniteVector(observed) || !IsFiniteVector(source) || !IsFiniteVector(point) ||
            !std::isfinite(radius) || radius <= 0.f) return false;
        const auto delta = point - source;
        const float distance = delta.Size();
        if (!std::isfinite(distance) || distance <= 0.0001f) return false;
        auto direction = delta / distance;
        direction.Y = std::clamp(direction.Y, -1.f, 1.f);
        auto target = DirectionToAimEuler(direction);
        // Compare the shortest yaw difference across the +/-pi boundary.
        target.Y = observed.Y + NormalizeAngle(target.Y - observed.Y);
        return IsFiniteVector(target) && OW::in_range(observed, target, source, point, radius);
    }

    SkillAimCandidate FindBestSkillAimCandidate(const Config::HeroSkillSettings& settings,
                                                const SkillProjectileRuntime& projectile,
                                                float minRange = 0.0f,
                                                bool absoluteHealth = false,
                                                const std::function<bool(const c_entity&)>& filter = {},
                                                bool reticleOnly = false,
                                                int pinnedBoneId = -1)
    {
        SkillAimCandidate best{};
        const float effectiveRange = settings.distance > 0.0f
            ? (std::min)(settings.distance, projectile.maxRange)
            : projectile.maxRange;
        if (!std::isfinite(effectiveRange) || effectiveRange <= 0.0f)
            return best;
        const float effectiveMinRange = std::clamp(
            std::isfinite(minRange) ? minRange : 0.0f,
            0.0f,
            effectiveRange);

        const c_entity local = TargetingDetail::SnapshotLocalEntity();
        const Vector3 source = SourcePositionForAction(local);
        if (!IsUsablePosition(source))
            return best;
        Vector3 observedAngles{};
        if (reticleOnly && !TryReadCurrentViewAngles(observedAngles)) return best;

        const std::vector<c_entity> snapshot = TargetingDetail::SnapshotEntities();
        const int requiredTargets = (std::max)(1, settings.minTargets);
        const int boneSetting = settings.tracking.bone == Config::kAimBoneClosest
            ? Config::kAimBoneClosest
            : Config::NormalizeAimBone(settings.tracking.bone);
        const TargetingDetail::FovRuntimeContext fovContext =
            TargetingDetail::SnapshotFovRuntimeContext();
        const ProjectileRuntimeSpec projectileSpec = projectile.LeadSpec();
        const EmbreeWorld::CompiledScenePtr embreeSnap =
            (settings.requireVisible && UI::Preferences::ActiveUsesEmbree())
                ? RayRuntime::SnapshotEmbreeScene()
                : EmbreeWorld::CompiledScenePtr{};
        const bool checkEmbreeLoS = embreeSnap && embreeSnap->Valid();

        int matchingTargets = 0;
        float bestScore = (std::numeric_limits<float>::max)();
        float bestDistance = (std::numeric_limits<float>::max)();

        for (size_t index = 0; index < snapshot.size(); ++index) {
            c_entity entity = snapshot[index];
            if (filter && !filter(entity)) continue;
            if (!TargetingDetail::IsSelectableCandidate(entity, 0, local))
                continue;
            if (settings.requireVisible && !entity.Vis)
                continue;
            if (!FreshHealthForSkill(entity)) continue;
            if (!SkillConditions::RoleAllowed(entity.HeroID, settings.targetRoleMask))
                continue;
            if (settings.requireVisible && entity.HeroID == eHero::HERO_SOMBRA &&
                (!entity.sombraStealthKnown || entity.sombraStealth))
                continue;
            const float vitality = VitalityPercent(entity);
            if ((absoluteHealth ? entity.PlayerHealth : vitality) > settings.enemyHealthThreshold)
                continue;

            int selectedBoneId = BONE_CHEST;
            Vector3 rawAimPoint{};
            if (!ResolveSkillAimPointForEntity(
                    entity,
                    boneSetting,
                    fovContext,
                    selectedBoneId,
                    rawAimPoint,
                    pinnedBoneId)) {
                continue;
            }

            const float rawDistance = source.DistTo(rawAimPoint);
            if (!std::isfinite(rawDistance) ||
                rawDistance < effectiveMinRange ||
                rawDistance > effectiveRange) {
                continue;
            }

            Vector3 aimPoint = rawAimPoint;
            LeadPredictionResult lead{};
            bool hasLead = false;
            if (projectile.speed > 0.0f || projectile.preFireDelayMs > 0.0f) {
                lead = TargetingDetail::ResolveLeadPrediction(
                    entity,
                    rawAimPoint,
                    projectileSpec,
                    true,
                    false);
                hasLead = true;
                aimPoint = lead.finalAimPoint;
            }

            if (!IsUsablePosition(aimPoint))
                continue;
            if (checkEmbreeLoS) {
                if (projectileSpec.projectileSpeed > 0.0f &&
                    projectileSpec.gravity &&
                    projectileSpec.gravityAcceleration > 0.0f) {
                    const TrajectoryRay::ParabolicChordPlan chordPlan =
                        TrajectoryRay::BuildParabolicChordPlan(
                            source,
                            hasLead ? lead.preFireAimPoint : rawAimPoint,
                            hasLead ? lead.targetVelocity : entity.velocity,
                            projectileSpec.projectileSpeed,
                            projectileSpec.gravityAcceleration,
                            aimPoint);
                    bool parabolicOccluded = false;
                    for (uint8_t segIdx = 0; segIdx < chordPlan.segmentCount; ++segIdx) {
                        if (embreeSnap->IsSegmentOccluded(
                                chordPlan.segments[segIdx].first,
                                chordPlan.segments[segIdx].second)) {
                            parabolicOccluded = true;
                            break;
                        }
                    }
                    if (parabolicOccluded)
                        continue;
                } else if (embreeSnap->IsSegmentOccluded(source, aimPoint)) {
                    continue;
                }
            }

            const float aimedDistance = source.DistTo(aimPoint);
            if (!std::isfinite(aimedDistance) ||
                aimedDistance > effectiveRange + projectile.projectileRadius) {
                continue;
            }

            FovGeometry::CandidateFovEvaluation fovEvaluation{};
            if (!TargetingDetail::EvaluateCandidateFov(
                    fovContext,
                    rawAimPoint,
                    aimPoint,
                    settings.tracking.fov,
                    nullptr,
                    fovEvaluation)) {
                continue;
            }
            const float fovScore = fovEvaluation.scoreDeg;

            const float hitWindow=ResolveSkillHitWindow(entity,selectedBoneId,projectile,settings.tracking.hitbox);
            if (reticleOnly && !SkillAimWindowContains(observedAngles,source,aimPoint,hitWindow))
                continue;
            ++matchingTargets;

            const float priorityScore = settings.targetPriority == 1 ? vitality
                : settings.targetPriority == 2 ? aimedDistance : fovScore;
            if (priorityScore < bestScore ||
                (std::fabs(priorityScore - bestScore) <= 0.001f && aimedDistance < bestDistance)) {
                best.valid = true;
                best.entity = entity;
                best.entityIndex = static_cast<int>(index);
                best.entityKey = entity.address ? entity.address : entity.LinkBase;
                best.boneId = selectedBoneId;
                best.distance = aimedDistance;
                best.vitalityPercent = vitality;
                best.fovScore = fovScore;
                best.rawAimPoint = rawAimPoint;
                best.aimPoint = aimPoint;
                best.hitWindow = hitWindow;
                bestScore = priorityScore;
                bestDistance = aimedDistance;
            }
        }

        if (matchingTargets < requiredTargets)
            return SkillAimCandidate{};
        return best;
    }

    void RecordTrajectoryCast(const std::string& key, const HeroSkillDefinition& definition,
                              const Config::HeroSkillSettings& settings) {
        const auto action=definition.inputAction;
        if(action==HeroSkillInputAction::Ability1 || action==HeroSkillInputAction::Ability2) {
            const auto local=TargetingDetail::SnapshotLocalEntity();
            const unsigned slot=action==HeroSkillInputAction::Ability1?0u:1u;
            const bool alreadyActive=slot==0?local.skill1act:local.skill2act;
            g_pendingSkillCasts[key]={settings.runtimeOutputVk,
                slot,{GetTickCount(),!alreadyActive}};
        } else {
            MarkActionExecuted(key);
            g_confirmedOutputActions[settings.runtimeOutputVk]=Clock::now();
        }
    }

    void ObservePendingSkillCasts(const c_entity& local) {
        const auto now=GetTickCount();
        for(auto it=g_pendingSkillCasts.begin();it!=g_pendingSkillCasts.end();) {
            auto& pending=it->second;
            const bool active=pending.activeSlot==0?local.skill1act:local.skill2act;
            if(pending.confirmation.Confirmed(active,local.skill_active_tick_ms[pending.activeSlot],now)) {
                MarkActionExecuted(it->first);
                g_confirmedOutputActions[pending.vk]=Clock::now();
                Diagnostics::Info("Skill cast observed. skill=%s",it->first.c_str());
                it=g_pendingSkillCasts.erase(it);
            } else if(pending.confirmation.Expired(now)) {
                Diagnostics::Info("Skill cast unconfirmed; cooldown not started. skill=%s",it->first.c_str());
                it=g_pendingSkillCasts.erase(it);
            } else ++it;
        }
    }

    bool MoveSkillAimAndCheckReady(const std::string& runtimeKey,
                                   const Config::HeroSkillSettings& settings,
                                   const SkillAimCandidate& candidate,
                                   const SkillProjectileRuntime& projectile)
    {
        const auto resolvedPreset = Config::ResolveBehaviorPreset(settings.tracking.behaviorRef);
        if (!candidate.valid || !IsUsablePosition(candidate.aimPoint) ||
            candidate.hitWindow <= 0.0f ||
            settings.tracking.fov <= 0.0f || resolvedPreset.speedScale <= 0.0f) {
            return false;
        }

        auto& motion = g_skillAimMotions[runtimeKey];
        const bool hasMotionIdentity = candidate.motionIdentity != SkillConditions::BodyIdentity{};
        const auto target = hasMotionIdentity ? candidate.motionIdentity : SkillBodyIdentity(candidate.entity);
        if (motion.target != target) {
            motion = {};
            motion.target = target;
        }

        Vector3 localAngle{}, cameraPos{};
        Matrix viewMatrix{};
        Vector2 screenSize{};
        if (!TryReadSkillCameraPose(localAngle, cameraPos, viewMatrix, screenSize))
            return false;

        const float dist = cameraPos.DistTo(candidate.aimPoint);
        if (!std::isfinite(dist) || dist <= 0.0001f)
            return false;

        const Vector3 targetAngle = OW::Remake::UnifiedAimExecutor::ComputeWrappedTargetEuler(
            cameraPos, candidate.aimPoint, localAngle);
        if (!IsFiniteVector(targetAngle))
            return false;

        const bool hitBeforeMove = OW::in_range(
            localAngle,
            targetAngle,
            cameraPos,
            candidate.aimPoint,
            candidate.hitWindow);

        bool hitAfterMove = hitBeforeMove;
        int resolvedBehavior = OW::Remake::LegacyBehaviorIndexFromKind(resolvedPreset.behavior);
        int resolvedMethod = resolvedPreset.EffectiveRulePlannerIndex();
        float resolvedSpeedScale = resolvedPreset.speedScale;
        bool usedPurePx = false;
        if (hitBeforeMove) {
            motion.executor.inFlight.Reconcile(localAngle, GetTickCount64());
            motion.executor.lastTick = std::chrono::steady_clock::now();
        } else {
            const uint64_t sampleTimeUs = hasMotionIdentity
                ? static_cast<uint64_t>(candidate.motionSampleTick) * 1000ULL
                : (candidate.entity.sample_time_us
                       ? candidate.entity.sample_time_us
                       : static_cast<uint64_t>(candidate.entity.anchor_sample_tick_ms) * 1000ULL);
            OW::Remake::UnifiedAimStepInput stepIn{};
            PopulateCommonSkillStepInput(
                stepIn,
                localAngle,
                cameraPos,
                candidate.aimPoint,
                viewMatrix,
                screenSize,
                settings.tracking.behaviorRef,
                settings.tracking.fov,
                HashSkillBodyIdentity(target),
                sampleTimeUs);
            stepIn.targetAngle = targetAngle;
            stepIn.targetAngleValid = true;
            stepIn.externalSpeedScale = 1.0f;
            stepIn.yawScale = 1.0f;
            stepIn.pitchScale = 1.0f;
            stepIn.deduplicateInFlightMove = true;
            stepIn.nowMs = GetTickCount64();

            const auto stepRes = OW::Remake::UnifiedAimExecutor::ExecuteWithCallbacks(
                motion.executor, stepIn, MakeHeroSkillExecutorCallbacks());
            if (stepRes.valid) {
                resolvedBehavior = OW::Remake::LegacyBehaviorIndexFromKind(stepRes.resolvedPreset.behavior);
                resolvedMethod = stepRes.resolvedRuleMethod;
                resolvedSpeedScale = stepRes.resolvedPreset.speedScale;
                usedPurePx = stepRes.usedPurePixels;
                // Only confirm hitAfterMove when output dispatch succeeded (status == 0)
                // and output was not suppressed (e.g. menu open / paused / disconnected),
                // using the actual post-dispatch predicted camera orientation (including
                // accepted quantized counts) rather than the unquantized proposed angle.
                if (stepRes.quantization.status == 0 &&
                    (stepRes.dispatched || !ShouldSuppressOutput("mouse_move"))) {
                    const Vector3 outstandingAfter =
                        motion.executor.inFlight.Outstanding(stepRes.localAngle, stepIn.nowMs);
                    const Vector3 predictedAfterMove(
                        stepRes.localAngle.X + outstandingAfter.X,
                        stepRes.localAngle.Y + OW::Remake::UnifiedAimExecutor::WrapAngleRad(outstandingAfter.Y),
                        0.0f);
                    hitAfterMove = OW::in_range(
                        predictedAfterMove,
                        stepRes.targetAngle,
                        cameraPos,
                        candidate.aimPoint,
                        candidate.hitWindow);
                }
            }
        }

        if (Config::aimVerboseLog) {
            Diagnostics::Aim("skill.aim_tick skill=%s behavior=%d method=%d speedScale=%.3f fov=%.3f prediction=%d projectileSpeed=%.3f preFireMs=%.3f purePx=%d targetIndex=%d fovScore=%.3f distance=%.3f hitWindow=%.3f ready[before/after]=%d/%d raw=(%.3f,%.3f,%.3f) aim=(%.3f,%.3f,%.3f)",
                runtimeKey.c_str(),
                resolvedBehavior,
                resolvedMethod,
                resolvedSpeedScale,
                settings.tracking.fov,
                1,
                projectile.speed,
                projectile.preFireDelayMs,
                usedPurePx ? 1 : 0,
                candidate.entityIndex,
                candidate.fovScore,
                candidate.distance,
                candidate.hitWindow,
                hitBeforeMove ? 1 : 0,
                hitAfterMove ? 1 : 0,
                candidate.rawAimPoint.X,
                candidate.rawAimPoint.Y,
                candidate.rawAimPoint.Z,
                candidate.aimPoint.X,
                candidate.aimPoint.Y,
                candidate.aimPoint.Z);
        }

        // Keyboard/button skill commands are intentionally prioritized ahead
        // of queued motion. Fire only from the observed pre-move state so the
        // output queue cannot execute the skill before its aiming correction.
        return hitBeforeMove;
    }

    int MapHotkeyToVK(int hotkey)
    {
        return Labels::AimActivationKeyVk(hotkey);
    }

    int SkillOutputVk(const Config::HeroSkillSettings& settings)
    {
        return settings.runtimeOutputVk;
    }

    OutputScheduler& TimedOutputScheduler()
    {
        return RuntimeOutputScheduler();
    }

    bool TryMapVkToOutputControl(int vk, OutputControl& control)
    {
        switch (vk) {
        case VK_LBUTTON:
            control = { OutputControlKind::MouseButton, 0 };
            return true;
        case VK_RBUTTON:
            control = { OutputControlKind::MouseButton, 1 };
            return true;
        case VK_MBUTTON:
            control = { OutputControlKind::MouseButton, 2 };
            return true;
        case VK_XBUTTON1:case VK_XBUTTON2:return false;
        default:
            break;
        }

        const unsigned char hidCode = VkToHidKeyCode(vk);
        if (hidCode == 0)
            return false;
        control = {
            hidCode >= 0xE0 && hidCode <= 0xE7
                ? OutputControlKind::KeyboardModifier
                : OutputControlKind::KeyboardUsage,
            hidCode
        };
        return true;
    }

    bool StartTimedHotkey(const std::string& runtimeKey, int vk, std::chrono::milliseconds duration)
    {
        if (!CanSubmitSkillAction(runtimeKey, vk)) return false;
        const auto local = TargetingDetail::SnapshotLocalEntity();
        if (mem.IsProcessInitialized() && local.HeroID) {
            const auto key = [&](V2::HeroSettings::Action action) {
                return V2::HeroSettings::Key(local.HeroID, action);
            };
            uint32_t memoryMask = 0;
            if (vk == key(V2::HeroSettings::Action::Ability1)) memoryMask = V2::Output::GameActions::ActionMask(V2::Output::GameActions::Action::Ability1);
            else if (vk == key(V2::HeroSettings::Action::Ability2)) memoryMask = V2::Output::GameActions::ActionMask(V2::Output::GameActions::Action::Ability2);
            else if (vk == key(V2::HeroSettings::Action::Ability3)) memoryMask = V2::Output::GameActions::ActionMask(V2::Output::GameActions::Action::Ability3);
            else if (vk == key(V2::HeroSettings::Action::Ultimate)) memoryMask = V2::Output::GameActions::ActionMask(V2::Output::GameActions::Action::Ultimate);
            else if (vk == key(V2::HeroSettings::Action::Melee)) memoryMask = V2::Output::GameActions::ActionMask(V2::Output::GameActions::Action::Melee);
            if (memoryMask)
                return StartSkillMemoryPulse(runtimeKey, local, memoryMask, 55);
        }
        OutputControl control{};
        if (vk <= 0 || !TryMapVkToOutputControl(vk, control))
            return false;
        duration = (std::max)(duration, kBriefPulse);
        const bool scheduled = TimedOutputScheduler().ScheduleTimedHold(
            runtimeKey,
            OutputOwnerSource::HeroTimedAction,
            { control },
            duration);
        if (scheduled) g_lastOutputActions[vk] = Clock::now();
        return scheduled;
    }

    bool TryStartGenjiDash(const std::string& key, int vk, const c_entity& local,
                           uint32_t memoryMask) {
        const auto now = GetTickCount64();
        if (!GenjiAssist::MayTryDash(local.skill1act,local.skill_active_tick_ms[0],
                GetTickCount(),g_lastGenjiDashTry,now)) return false;
        if (memoryMask) {
#ifdef UNLEASHED_SELF_TESTS
            if (!mem.IsProcessInitialized()) {
                if (!StartTimedHotkey(key, vk, std::chrono::milliseconds(40))) return false;
            } else
#endif
            if (!StartSkillMemoryPulse(key, local, memoryMask)) return false;
        } else if (!StartTimedHotkey(key, vk, std::chrono::milliseconds(40))) return false;
        g_lastGenjiDashTry = now;
        return true;
    }

    int MappedMouseButton(V2::HeroSettings::Action action) {
        const int vk=V2::HeroSettings::Key(TargetingDetail::SnapshotLocalEntity().HeroID,action);
        return vk==VK_LBUTTON?0:vk==VK_RBUTTON?1:vk==VK_MBUTTON?2:-1;
    }

    bool StartZaryaAutoRightPulse(const std::string& runtimeKey,
                                  bool releaseLeftDuringPulse,
                                  ZaryaAutoRightTiming timing)
    {
        const int primary=MappedMouseButton(V2::HeroSettings::Action::Primary);
        OutputControl secondary{};
        if(!TryMapVkToOutputControl(V2::HeroSettings::Key(TargetingDetail::SnapshotLocalEntity().HeroID,V2::HeroSettings::Action::Secondary),secondary))return false;
        if(releaseLeftDuringPulse&&primary<0)return false;
        struct PulseState
        {
            std::atomic<bool> maskedLeft{ false };
            std::atomic<bool> releasedLeft{ false };
            std::atomic<bool> rightPressed{ false };
            std::atomic<bool> restoredLeft{ false };
            std::atomic<bool> completed{ false };
        };

        const auto state = std::make_shared<PulseState>();
        const std::string physicalLeftMaskKey =
            runtimeKey + ":physical_lmb_mask";
        const auto logCompletion = [runtimeKey, releaseLeftDuringPulse, timing, state](
            const char* outcome) {
            Diagnostics::Aim(
                "zarya.ammo_probe pulse_done skill=%s outcome=%s releaseLeft=%d releasedLeft=%d rightPressed=%d restoredLeft=%d xMs=%lld yMs=%lld zMs=%lld",
                runtimeKey.c_str(),
                outcome,
                releaseLeftDuringPulse ? 1 : 0,
                state->releasedLeft.load(std::memory_order_acquire) ? 1 : 0,
                state->rightPressed.load(std::memory_order_acquire) ? 1 : 0,
                state->restoredLeft.load(std::memory_order_acquire) ? 1 : 0,
                static_cast<long long>(timing.rightHold.count()),
                static_cast<long long>(timing.leftReleaseDelay.count()),
                static_cast<long long>(timing.afterLeftRelease.count()));
        };

        OutputActionPlan plan{};
        plan.key = runtimeKey;
        plan.ownerSource = OutputOwnerSource::ZaryaPulse;
        plan.acquire = { secondary };

        const auto generatedLeftOwnerHeld = [primary]() {
            return TimedOutputScheduler().IsControlHeld(
                { OutputControlKind::MouseButton, static_cast<uint16_t>(primary) });
        };

        if (releaseLeftDuringPulse) {
            OutputActionStep releaseLeft{};
            releaseLeft.afterStart = timing.leftReleaseDelay;
            releaseLeft.callback = [
                state,primary,
                generatedLeftOwnerHeld,
                physicalLeftMaskKey](std::uint64_t generation) {
                // Temporarily mask physical LMB rather than inventing a
                // positive "physical" lease. Generated owners remain usable
                // while the mask is active and cannot later steal the user's
                // still-held physical button when their final lease releases.
                if (generatedLeftOwnerHeld())
                    return;
                if (!OW::AcquirePhysicalMouseMaskLease(
                        physicalLeftMaskKey,
                        OutputOwnerSource::ZaryaPulse,
                        uint32_t(1u<<primary),
                        generation)) {
                    return;
                }
                state->maskedLeft.store(true, std::memory_order_release);
                const bool released =
                    V2::Output::DispatchForceReleaseMouseButtonForGeneration(
                        generation, primary) == success;
                state->releasedLeft.store(released, std::memory_order_release);
                if (!released) {
                    state->restoredLeft.store(
                        OW::ReleasePhysicalMouseMaskLease(
                            physicalLeftMaskKey,
                            OutputOwnerSource::ZaryaPulse,
                            generation),
                        std::memory_order_release);
                    throw std::runtime_error("Zarya physical LMB release failed");
                }
            };
            plan.steps.push_back(std::move(releaseLeft));
        }

        OutputActionStep releaseRight{};
        releaseRight.afterStart = timing.rightHold;
        releaseRight.release = { secondary };
        if (!releaseLeftDuringPulse) {
            releaseRight.callback = [state, logCompletion](std::uint64_t) {
                state->completed.store(true, std::memory_order_release);
                logCompletion("completed");
            };
            releaseRight.complete = true;
        }
        plan.steps.push_back(std::move(releaseRight));

        if (releaseLeftDuringPulse) {
            OutputActionStep restoreLeft{};
            restoreLeft.afterStart = timing.rightHold + kZaryaAutoRightRestoreSettle;
            restoreLeft.callback = [
                state,
                logCompletion,
                physicalLeftMaskKey](std::uint64_t generation) {
                if (state->maskedLeft.load(std::memory_order_acquire) &&
                    !state->restoredLeft.load(std::memory_order_acquire)) {
                    const bool restored = OW::ReleasePhysicalMouseMaskLease(
                        physicalLeftMaskKey,
                        OutputOwnerSource::ZaryaPulse,
                        generation);
                    state->restoredLeft.store(restored, std::memory_order_release);
                    if (!restored)
                        throw std::runtime_error("Zarya physical LMB unmask failed");
                }
                state->completed.store(true, std::memory_order_release);
                logCompletion("completed");
            };
            restoreLeft.complete = true;
            plan.steps.push_back(std::move(restoreLeft));
        }

        plan.cancelCleanup = [state, logCompletion, physicalLeftMaskKey](
            OutputActionCancelReason reason,
            std::uint64_t generation) {
            if (state->maskedLeft.load(std::memory_order_acquire) &&
                !state->restoredLeft.load(std::memory_order_acquire)) {
                state->restoredLeft.store(
                    OW::ReleasePhysicalMouseMaskLease(
                        physicalLeftMaskKey,
                        OutputOwnerSource::ZaryaPulse,
                        generation),
                    std::memory_order_release);
            }
            if (!state->completed.load(std::memory_order_acquire)) {
                logCompletion(
                    reason == OutputActionCancelReason::RuntimeChanged
                        ? "runtime_changed"
                        : (reason == OutputActionCancelReason::OutputFailure
                            ? "output_failure"
                            : "cancelled"));
            }
        };

        const bool scheduled = TimedOutputScheduler().Schedule(std::move(plan));
        if (scheduled)
            state->rightPressed.store(true, std::memory_order_release);
        return scheduled;
    }

    const char* GenjiDashPositionClassName(GenjiDashPositionClass value)
    {
        switch (value) {
        case GenjiDashPositionClass::Front: return "front";
        case GenjiDashPositionClass::Overhead: return "overhead";
        case GenjiDashPositionClass::Behind: return "behind";
        default: return "unknown";
        }
    }

    const char* GenjiComboPhaseName(int phase)
    {
        switch (phase) {
        case GenjiComboPhase::Idle: return "idle";
        case GenjiComboPhase::OpeningFire: return "opening_fire";
        case GenjiComboPhase::AfterOpeningFire: return "after_opening_fire";
        case GenjiComboPhase::Shift: return "shift";
        case GenjiComboPhase::DashWait: return "dash_wait";
        case GenjiComboPhase::AfterTurn: return "after_turn";
        case GenjiComboPhase::FinalFire: return "final_fire";
        case GenjiComboPhase::AfterFinalFire: return "after_final_fire";
        case GenjiComboPhase::Melee: return "melee";
        case GenjiComboPhase::Completed: return "completed";
        case GenjiComboPhase::Cancelled: return "cancelled";
        default: return "unknown";
        }
    }

    uint64_t EntityRuntimeKey(const c_entity& entity)
    {
        return entity.address ? entity.address : entity.LinkBase;
    }

    int ScaledGenjiMoveMs(int baseMs, const Config::HeroSkillSettings& settings)
    {
        const auto resolvedPreset = Config::ResolveBehaviorPreset(settings.tracking.behaviorRef);
        const float speedScale = std::clamp(
            std::isfinite(resolvedPreset.speedScale) ? resolvedPreset.speedScale / 100.0f : 1.0f,
            0.25f,
            3.0f);
        return std::clamp(static_cast<int>(std::lround(static_cast<float>(baseMs) / speedScale)), 1, 20);
    }

    int GenjiTurnMoveMs(GenjiDashPositionClass dashClass, const Config::HeroSkillSettings& settings)
    {
        switch (dashClass) {
        case GenjiDashPositionClass::Behind:
            return ScaledGenjiMoveMs(kGenjiComboBehindTurnMs, settings);
        case GenjiDashPositionClass::Overhead:
            return ScaledGenjiMoveMs(kGenjiComboOverheadTurnMs, settings);
        case GenjiDashPositionClass::Front:
        default:
            return ScaledGenjiMoveMs(kGenjiComboFrontTurnMs, settings);
        }
    }

    int GenjiDashWaitMs(float distance)
    {
        if (!std::isfinite(distance) || distance <= 0.0f)
            return kGenjiComboMinDashWaitMs;

        return std::clamp(
            static_cast<int>(std::lround(distance * kGenjiComboDashMsPerMeter)),
            kGenjiComboMinDashWaitMs,
            kGenjiComboMaxDashWaitMs);
    }

    bool BuildSkillAimCandidateFromEntity(const Config::HeroSkillSettings& settings,
                                          const SkillProjectileRuntime& projectile,
                                          const c_entity& local,
                                          c_entity entity,
                                          int entityIndex,
                                          float maxRange,
                                          SkillAimCandidate& outCandidate)
    {
        const Vector3 source = SourcePositionForAction(local);
        if (!IsUsablePosition(source))
            return false;

        const int boneSetting = settings.tracking.bone == Config::kAimBoneClosest
            ? Config::kAimBoneClosest
            : Config::NormalizeAimBone(settings.tracking.bone);
        const TargetingDetail::FovRuntimeContext fovContext =
            TargetingDetail::SnapshotFovRuntimeContext();
        int selectedBoneId = BONE_CHEST;
        Vector3 rawAimPoint{};
        if (!ResolveSkillAimPointForEntity(
                entity,
                boneSetting,
                fovContext,
                selectedBoneId,
                rawAimPoint)) {
            return false;
        }

        const float rawDistance = source.DistTo(rawAimPoint);
        if (!std::isfinite(rawDistance) || rawDistance > maxRange)
            return false;

        Vector3 aimPoint = rawAimPoint;
        if (projectile.speed > 0.0f || projectile.preFireDelayMs > 0.0f) {
            const LeadPredictionResult lead = TargetingDetail::ResolveLeadPrediction(
                entity,
                rawAimPoint,
                projectile.LeadSpec(),
                true,
                false);
            aimPoint = lead.finalAimPoint;
        }

        if (!IsUsablePosition(aimPoint))
            return false;

        const float aimedDistance = source.DistTo(aimPoint);
        if (!std::isfinite(aimedDistance) || aimedDistance > maxRange + projectile.projectileRadius)
            return false;

        outCandidate = {};
        outCandidate.valid = true;
        outCandidate.entity = entity;
        outCandidate.entityIndex = entityIndex;
        outCandidate.entityKey = EntityRuntimeKey(entity);
        outCandidate.boneId = selectedBoneId;
        outCandidate.distance = aimedDistance;
        outCandidate.vitalityPercent = VitalityPercent(entity);
        outCandidate.rawAimPoint = rawAimPoint;
        outCandidate.aimPoint = aimPoint;
        outCandidate.hitWindow = ResolveSkillHitWindow(
            entity,
            selectedBoneId,
            projectile,
            settings.tracking.hitbox);
        return true;
    }

    SkillAimCandidate FindGenjiFollowupCandidate(const Config::HeroSkillSettings& settings,
                                                 const SkillProjectileRuntime& projectile,
                                                 uint64_t targetKey)
    {
        SkillAimCandidate fallback{};
        const c_entity local = TargetingDetail::SnapshotLocalEntity();
        const float maxRange = settings.distance > 0.0f
            ? (std::min)(settings.distance, projectile.maxRange)
            : projectile.maxRange;
        if (!std::isfinite(maxRange) || maxRange <= 0.0f)
            return fallback;

        const float fallbackRange = (std::min)(maxRange, kGenjiComboFallbackFollowupRange);
        const std::vector<c_entity> snapshot = TargetingDetail::SnapshotEntities();
        const bool ignoreInvisible = ResolveHeroIgnoreInvisible(local.HeroID);
        const EmbreeWorld::CompiledScenePtr embreeSnap =
            (ignoreInvisible && UI::Preferences::ActiveUsesEmbree())
                ? RayRuntime::SnapshotEmbreeScene()
                : EmbreeWorld::CompiledScenePtr{};
        const bool checkEmbreeStaticWall = embreeSnap && embreeSnap->Valid();
        const Vector3 source = SourcePositionForAction(local);
        float bestFallbackDistance = (std::numeric_limits<float>::max)();

        for (size_t index = 0; index < snapshot.size(); ++index) {
            c_entity entity = snapshot[index];
            if (!TargetingDetail::IsSelectableCandidate(entity, 0, local))
                continue;
            if (ignoreInvisible && !checkEmbreeStaticWall &&
                !TargetingDetail::SelectionVisible(entity))
                continue;
            if (ignoreInvisible && entity.HeroID == eHero::HERO_SOMBRA &&
                entity.sombraStealthKnown && entity.sombraStealth)
                continue;
            const float vitality = VitalityPercent(entity);
            if (vitality > settings.enemyHealthThreshold)
                continue;

            SkillAimCandidate candidate{};
            if (!BuildSkillAimCandidateFromEntity(
                    settings,
                    projectile,
                    local,
                    entity,
                    static_cast<int>(index),
                    maxRange,
                    candidate)) {
                continue;
            }
            if (checkEmbreeStaticWall && IsUsablePosition(source) &&
                embreeSnap->IsSegmentOccluded(source, candidate.rawAimPoint)) {
                continue;
            }

            if (targetKey != 0 && candidate.entityKey == targetKey)
                return candidate;

            if (candidate.distance <= fallbackRange && candidate.distance < bestFallbackDistance) {
                fallback = candidate;
                bestFallbackDistance = candidate.distance;
            }
        }

        return fallback;
    }

    bool ProjectToScreen(const Vector3& position, Vector2& projected)
    {
        Matrix view{}, viewXor{};
        GetViewMatricesSnapshot(view, viewXor);
        (void)viewXor;
        return view.WorldToScreen(position, &projected, ScreenSizeSnapshot(), false);
    }

    GenjiDashPositionClass ClassifyGenjiDashPosition(const SkillAimCandidate& candidate,
                                                     const Config::HeroSkillSettings& settings)
    {
        (void)settings;
        if (!candidate.valid || !IsUsablePosition(candidate.aimPoint))
            return GenjiDashPositionClass::Behind;

        Vector3 localAngle{}, cameraPos{};
        Matrix viewMatrix{};
        Vector2 screenSize{};
        if (!TryReadSkillCameraPose(localAngle, cameraPos, viewMatrix, screenSize))
            return GenjiDashPositionClass::Behind;
        const Vector3 targetAngle = OW::Remake::UnifiedAimExecutor::ComputeWrappedTargetEuler(
            cameraPos, candidate.aimPoint, localAngle);
        if (!IsFiniteVector(targetAngle))
            return GenjiDashPositionClass::Behind;

        const float yawDeltaDeg = std::fabs(NormalizeAngle(
            targetAngle.Y - localAngle.Y)) * kRadToDeg;
        const float pitchDeltaDeg = (targetAngle.X - localAngle.X) * kRadToDeg;

        Vector2 projected{};
        const bool onScreen = viewMatrix.WorldToScreen(candidate.aimPoint, &projected, screenSize, false);
        const Vector2 crosshair = TargetingDetail::CrosshairCenter();
        const float screenHeight = ScreenHeight() > 0.0f
            ? ScreenHeight()
            : static_cast<float>(GetSystemMetrics(SM_CYSCREEN));
        const bool highOnScreen = onScreen &&
            projected.Y < crosshair.Y - (std::max)(120.0f, screenHeight * 0.12f);

        const Vector3 delta = candidate.aimPoint - cameraPos;
        const float horizontal = std::sqrt(delta.X * delta.X + delta.Z * delta.Z);
        const bool verticallyOverhead =
            std::isfinite(delta.Y) && std::isfinite(horizontal) &&
            delta.Y > 1.75f && horizontal < 6.0f;

        if (!onScreen || yawDeltaDeg >= 110.0f)
            return GenjiDashPositionClass::Behind;
        if (highOnScreen || verticallyOverhead || pitchDeltaDeg < -22.0f)
            return GenjiDashPositionClass::Overhead;
        return GenjiDashPositionClass::Front;
    }

    bool MoveGenjiAimToPoint(const std::string& runtimeKey,
                             const Config::HeroSkillSettings& settings,
                             const Vector3& aimPoint,
                             int moveMs,
                             float yawJitterDeg,
                             const char* phaseName)
    {
        const auto resolvedPreset = Config::ResolveBehaviorPreset(settings.tracking.behaviorRef);
        if (!IsUsablePosition(aimPoint) || resolvedPreset.speedScale <= 0.0f)
            return false;

        Vector3 localAngle{}, cameraPos{};
        Matrix viewMatrix{};
        Vector2 screenSize{};
        if (!TryReadSkillCameraPose(localAngle, cameraPos, viewMatrix, screenSize))
            return false;

        auto& comboRuntime = g_genjiCombos[runtimeKey];
        comboRuntime.executorState.Reset();
        OW::Remake::UnifiedAimStepInput stepIn{};
        PopulateCommonSkillStepInput(
            stepIn,
            localAngle,
            cameraPos,
            aimPoint,
            viewMatrix,
            screenSize,
            settings.tracking.behaviorRef,
            settings.tracking.fov,
            comboRuntime.targetKey ? comboRuntime.targetKey : 1ULL,
            0ULL);
        stepIn.directSnap = true;
        stepIn.yawOffsetRad = yawJitterDeg * kDegToRad;
        stepIn.moveTimeMs = std::clamp(moveMs, 1, 20);

        const auto stepRes = OW::Remake::UnifiedAimExecutor::ExecuteWithCallbacks(
            comboRuntime.executorState, stepIn, MakeHeroSkillExecutorCallbacks());
        if (!stepRes.valid)
            return false;

        Diagnostics::Aim("genji.combo flick skill=%s phase=%s moveMs=%d yawJitterDeg=%.2f deltaPitchDeg=%.2f deltaYawDeg=%.2f target=(%.3f,%.3f,%.3f)",
            runtimeKey.c_str(),
            phaseName ? phaseName : "unknown",
            moveMs,
            yawJitterDeg,
            (stepRes.targetAngle.X - stepRes.localAngle.X) * kRadToDeg,
            NormalizeAngle(stepRes.targetAngle.Y - stepRes.localAngle.Y) * kRadToDeg,
            aimPoint.X,
            aimPoint.Y,
            aimPoint.Z);
        return true;
    }

    void SetGenjiComboPhase(GenjiComboRuntime& runtime, int phase)
    {
        runtime.phase = phase;
        runtime.phaseStarted = Clock::now();
    }

    bool GenjiComboPhaseElapsed(const GenjiComboRuntime& runtime, int milliseconds)
    {
        return Clock::now() - runtime.phaseStarted >= std::chrono::milliseconds(milliseconds);
    }

    bool SetGenjiComboOutputs(const std::string& runtimeKey,
                              const GenjiComboRuntime& runtime)
    {
        std::vector<OutputControl> controls;
        controls.reserve(3);
        if (runtime.rightDown && !AddOutputControlForVk(controls, V2::HeroSettings::Key(TargetingDetail::SnapshotLocalEntity().HeroID,V2::HeroSettings::Action::Secondary)))
            return false;
        if (runtime.shiftDown && !AddOutputControlForVk(controls, V2::HeroSettings::Key(TargetingDetail::SnapshotLocalEntity().HeroID,V2::HeroSettings::Action::Ability1)))
            return false;
        if (runtime.meleeDown && !AddOutputControlForVk(controls, V2::HeroSettings::Key(TargetingDetail::SnapshotLocalEntity().HeroID,V2::HeroSettings::Action::Melee)))
            return false;
        return TimedOutputScheduler().SetManualControls(
            GenjiComboOwnerKey(runtimeKey),
            OutputOwnerSource::GenjiCombo,
            std::move(controls));
    }

    void FinishGenjiCombo(const std::string& runtimeKey,
                          GenjiComboRuntime& runtime,
                          const char* reason,
                          bool completed)
    {
        (void)TimedOutputScheduler().Cancel(GenjiComboOwnerKey(runtimeKey));

        const bool prevKeyDown = runtime.prevKeyDown;
        runtime = GenjiComboRuntime{};
        runtime.prevKeyDown = prevKeyDown;
        runtime.phase = completed ? GenjiComboPhase::Completed : GenjiComboPhase::Cancelled;
        Diagnostics::Aim("genji.combo %s skill=%s reason=%s",
            completed ? "completed" : "cancelled",
            runtimeKey.c_str(),
            reason ? reason : "");
        RefreshAnyInputSequenceActive();
    }

    bool BeginGenjiDashCombo(const std::string& runtimeKey,
                             GenjiComboRuntime& runtime,
                             const Config::HeroSkillSettings& settings,
                             const SkillAimCandidate& candidate)
    {
        runtime = GenjiComboRuntime{};
        runtime.active = true;
        runtime.prevKeyDown = true;
        runtime.targetKey = candidate.entityKey;
        runtime.initialDistance = candidate.distance;
        runtime.dashWaitMs = GenjiDashWaitMs(candidate.distance);
        g_anyInputSequenceActive.store(true, std::memory_order_release);
        SyncSkillGlobalAimPreemptLease(true);
        TimedOutputScheduler().CancelSource(OutputOwnerSource::GlobalAim);
        TimedOutputScheduler().CancelSource(OutputOwnerSource::Trigger);
        MarkActionExecuted(runtimeKey);

        if (!MoveGenjiAimToPoint(
                runtimeKey,
                settings,
                candidate.aimPoint,
                ScaledGenjiMoveMs(kGenjiComboOpeningFlickMs, settings),
                0.0f,
                "opening")) {
            FinishGenjiCombo(runtimeKey, runtime, "opening_flick_failed", false);
            return false;
        }

        runtime.rightDown = true;
        if (!SetGenjiComboOutputs(runtimeKey, runtime)) {
            runtime.rightDown = false;
            FinishGenjiCombo(runtimeKey, runtime, "opening_right_down_failed", false);
            return false;
        }

        SetGenjiComboPhase(runtime, GenjiComboPhase::OpeningFire);
        Diagnostics::Aim("genji.combo started skill=%s target=0x%llX distance=%.2f dashWaitMs=%d",
            runtimeKey.c_str(),
            static_cast<unsigned long long>(runtime.targetKey),
            runtime.initialDistance,
            runtime.dashWaitMs);
        return true;
    }

    bool AdvanceGenjiDashCombo(const std::string& runtimeKey,
                               GenjiComboRuntime& runtime,
                               const Config::HeroSkillSettings& settings,
                               const SkillProjectileRuntime& projectile)
    {
        if (!runtime.active)
            return false;

        switch (runtime.phase) {
        case GenjiComboPhase::OpeningFire:
            if (!GenjiComboPhaseElapsed(runtime, kGenjiComboRightHoldMs))
                return true;
            runtime.rightDown = false;
            if (!SetGenjiComboOutputs(runtimeKey, runtime)) {
                FinishGenjiCombo(runtimeKey, runtime, "opening_right_up_failed", false);
                return false;
            }
            SetGenjiComboPhase(runtime, GenjiComboPhase::AfterOpeningFire);
            return true;

        case GenjiComboPhase::AfterOpeningFire:
            if (!GenjiComboPhaseElapsed(runtime, kGenjiComboAfterOpeningFireMs))
                return true;
            runtime.shiftDown = true;
            if (!SetGenjiComboOutputs(runtimeKey, runtime)) {
                runtime.shiftDown = false;
                FinishGenjiCombo(runtimeKey, runtime, "shift_down_failed", false);
                return false;
            }
            SetGenjiComboPhase(runtime, GenjiComboPhase::Shift);
            return true;

        case GenjiComboPhase::Shift:
            if (!GenjiComboPhaseElapsed(runtime, kGenjiComboShiftHoldMs))
                return true;
            runtime.shiftDown = false;
            if (!SetGenjiComboOutputs(runtimeKey, runtime)) {
                FinishGenjiCombo(runtimeKey, runtime, "shift_up_failed", false);
                return false;
            }
            SetGenjiComboPhase(runtime, GenjiComboPhase::DashWait);
            return true;

        case GenjiComboPhase::DashWait: {
            if (!GenjiComboPhaseElapsed(runtime, runtime.dashWaitMs))
                return true;
            const SkillAimCandidate followup =
                FindGenjiFollowupCandidate(settings, projectile, runtime.targetKey);
            if (!followup.valid) {
                FinishGenjiCombo(runtimeKey, runtime, "followup_target_lost", false);
                return false;
            }

            runtime.dashClass = ClassifyGenjiDashPosition(followup, settings);
            const float yawJitter = PickSignedJitter(3.0f);
            const int moveMs = GenjiTurnMoveMs(runtime.dashClass, settings);
            if (!MoveGenjiAimToPoint(
                    runtimeKey,
                    settings,
                    followup.aimPoint,
                    moveMs,
                    yawJitter,
                    GenjiDashPositionClassName(runtime.dashClass))) {
                FinishGenjiCombo(runtimeKey, runtime, "turn_flick_failed", false);
                return false;
            }

            Diagnostics::Aim("genji.combo dash_class skill=%s class=%s moveMs=%d yawJitterDeg=%.2f distance=%.2f target=0x%llX",
                runtimeKey.c_str(),
                GenjiDashPositionClassName(runtime.dashClass),
                moveMs,
                yawJitter,
                followup.distance,
                static_cast<unsigned long long>(followup.entityKey));
            SetGenjiComboPhase(runtime, GenjiComboPhase::AfterTurn);
            return true;
        }

        case GenjiComboPhase::AfterTurn: {
            if (!GenjiComboPhaseElapsed(runtime, kGenjiComboAfterTurnMs))
                return true;
            const SkillAimCandidate followup =
                FindGenjiFollowupCandidate(settings, projectile, runtime.targetKey);
            if (!followup.valid) {
                FinishGenjiCombo(runtimeKey, runtime, "final_target_lost", false);
                return false;
            }

            if (!MoveGenjiAimToPoint(
                    runtimeKey,
                    settings,
                    followup.aimPoint,
                    ScaledGenjiMoveMs(kGenjiComboFinalFlickMs, settings),
                    0.0f,
                    "final")) {
                FinishGenjiCombo(runtimeKey, runtime, "final_flick_failed", false);
                return false;
            }

            runtime.rightDown = true;
            if (!SetGenjiComboOutputs(runtimeKey, runtime)) {
                runtime.rightDown = false;
                FinishGenjiCombo(runtimeKey, runtime, "final_right_down_failed", false);
                return false;
            }
            SetGenjiComboPhase(runtime, GenjiComboPhase::FinalFire);
            return true;
        }

        case GenjiComboPhase::FinalFire:
            if (!GenjiComboPhaseElapsed(runtime, kGenjiComboRightHoldMs))
                return true;
            runtime.rightDown = false;
            if (!SetGenjiComboOutputs(runtimeKey, runtime)) {
                FinishGenjiCombo(runtimeKey, runtime, "final_right_up_failed", false);
                return false;
            }
            SetGenjiComboPhase(runtime, GenjiComboPhase::AfterFinalFire);
            return true;

        case GenjiComboPhase::AfterFinalFire:
            if (!GenjiComboPhaseElapsed(runtime, kGenjiComboAfterFinalFireMs))
                return true;
            runtime.meleeDown = true;
            if (!SetGenjiComboOutputs(runtimeKey, runtime)) {
                runtime.meleeDown = false;
                FinishGenjiCombo(runtimeKey, runtime, "melee_down_failed", false);
                return false;
            }
            SetGenjiComboPhase(runtime, GenjiComboPhase::Melee);
            return true;

        case GenjiComboPhase::Melee:
            if (!GenjiComboPhaseElapsed(runtime, kGenjiComboMeleeHoldMs))
                return true;
            runtime.meleeDown = false;
            if (!SetGenjiComboOutputs(runtimeKey, runtime)) {
                FinishGenjiCombo(runtimeKey, runtime, "melee_up_failed", false);
                return false;
            }
            FinishGenjiCombo(runtimeKey, runtime, "done", true);
            return true;

        case GenjiComboPhase::Completed:
        case GenjiComboPhase::Cancelled:
        case GenjiComboPhase::Idle:
        default:
            FinishGenjiCombo(runtimeKey, runtime, GenjiComboPhaseName(runtime.phase), false);
            return false;
        }
    }

    bool EvaluateGenjiDashComboAction(const std::string& runtimeKey,
                                      const Config::HeroSkillSettings& settings)
    {
        GenjiComboRuntime& runtime = g_genjiCombos[runtimeKey];
        const bool held = IsActivationKeyHeld(settings.key);
        const SkillProjectileRuntime projectile = ResolveSkillProjectileRuntime(
            settings,
            { 75.0f, 40.0f, 0.0f, 0.125f, 0.0f },
            "skill:dash-combo");

        if (runtime.active) {
            runtime.prevKeyDown = held;
            return AdvanceGenjiDashCombo(runtimeKey, runtime, settings, projectile);
        }

        if (!held) {
            runtime.prevKeyDown = false;
            return false;
        }
        if (runtime.prevKeyDown || IsActionDebounced(runtimeKey))
            return false;

        Config::HeroSkillSettings candidateSettings = settings;
        candidateSettings.distance = settings.distance > 0.0f
            ? (std::min)(settings.distance, 20.0f)
            : 20.0f;
        const SkillAimCandidate candidate = FindBestSkillAimCandidate(
            candidateSettings,
            projectile,
            kGenjiComboMinDistance);
        if (!candidate.valid) {
            if (ShouldLogSkillGuard(runtimeKey)) {
                Diagnostics::Aim("genji.combo guard skill=%s reason=no_target minDistance=%.2f maxDistance=%.2f fov=%.2f",
                    runtimeKey.c_str(),
                    kGenjiComboMinDistance,
                    candidateSettings.distance,
                    settings.tracking.fov);
            }
            return false;
        }

        const bool started = BeginGenjiDashCombo(runtimeKey, runtime, candidateSettings, candidate);
        runtime.prevKeyDown = started;
        return started;
    }

    bool IsActionDebounced(const std::string& runtimeKey)
    {
        const auto item = g_lastActionExecutions.find(runtimeKey);
        if (item == g_lastActionExecutions.end())
            return false;

        return Clock::now() - item->second < kActionPulseDebounce;
    }

    void MarkActionExecuted(const std::string& runtimeKey)
    {
        g_lastActionExecutions[runtimeKey] = Clock::now();
        if (const auto output=g_skillOutputVks.find(runtimeKey); output!=g_skillOutputVks.end())
            g_confirmedOutputActions[output->second]=g_lastActionExecutions[runtimeKey];
    }

    bool ReadLocalReloadingFast(const c_entity& local, bool& reloading)
    {
        if (OW::TryReadCachedLocalReloading(local, reloading))
            return true;
        reloading = Config::reloading;
        return false;
    }

    void ResetZaryaAmmoProbeBudgetLog(ZaryaAmmoProbeRuntime& runtime)
    {
        runtime.lastBudgetLog = {};
        runtime.lastLoggedAmmo = -1000;
    }

    void LogZaryaAmmoProbeBudget(const std::string& runtimeKey,
                                 ZaryaAmmoProbeRuntime& runtime,
                                 const char* reason,
                                 bool leftDown,
                                 bool rightDown,
                                 Clock::time_point now)
    {
        const int ammoInt = runtime.budgetArmed
            ? static_cast<int>(std::floor(runtime.ammo + 0.001))
            : -1;
        const bool forced = reason && reason[0] != '\0';
        const bool changed = ammoInt != runtime.lastLoggedAmmo;
        const bool periodic = runtime.lastBudgetLog.time_since_epoch().count() == 0 ||
            now - runtime.lastBudgetLog >= kZaryaBudgetLogInterval;
        if (!forced && (!changed || !periodic))
            return;

        runtime.lastBudgetLog = now;
        runtime.lastLoggedAmmo = ammoInt;
        Diagnostics::Aim("zarya.ammo_probe budget skill=%s reason=%s ammo=%.1f threshold=%d left=%d right=%d autoRight=%d",
            runtimeKey.c_str(),
            forced ? reason : "tick",
            runtime.ammo,
            runtime.autoRightThreshold,
            leftDown ? 1 : 0,
            rightDown ? 1 : 0,
            runtime.autoRightSent ? 1 : 0);
    }

    // Observe only: output is submitted by the caller after all gates pass.
    // HUD readings and the time estimate never seed or repair one another.
    bool AdvanceZaryaAmmoProbe(ZaryaAmmoProbeRuntime& runtime,
                               const Config::HeroSkillSettings& settings,
                               Clock::time_point now, bool leftDown, bool rightDown,
                               bool reloading, const V2::Vision::ZaryaAmmoSnapshot& hud)
    {
        const int source = (settings.zaryaAmmoSource >= Config::kZaryaAmmoLeftHoldEstimate &&
                            settings.zaryaAmmoSource <= Config::kZaryaAmmoDmaMemory)
            ? settings.zaryaAmmoSource : Config::kZaryaAmmoLeftHoldEstimate;
        const double nowMs = std::chrono::duration<double, std::milli>(now.time_since_epoch()).count();
        if (runtime.source != source) {
            // Switching sources cancels the old observation, but must not issue
            // a second automatic secondary in the same already-fired magazine.
            const bool sent = runtime.autoRightSent;
            const int threshold = runtime.autoRightThreshold;
            const auto hudEpoch = runtime.hudEpoch;
            const auto hudSequence = runtime.hudSequence;
            const int lastHudAmmo = runtime.lastHudAmmo;
            runtime = {};
            runtime.source = source;
            runtime.autoRightSent = sent;
            runtime.autoRightThreshold = threshold;
            // Retain only actual HUD evidence across a source switch. This can
            // recognize a subsequent refill without importing estimated ammo.
            runtime.hudEpoch = hudEpoch;
            runtime.hudSequence = hudSequence;
            runtime.lastHudAmmo = lastHudAmmo;
            runtime.hudNotBeforeMs = nowMs;
        }
        const bool useHud = source == Config::kZaryaAmmoHudRecognition || source == Config::kZaryaAmmoDmaMemory;
        const auto previousObserved = runtime.lastObserved;
        const bool previousLeft = runtime.leftWasDown;
        const bool previousRight = runtime.rightWasDown;
        runtime.lastObserved = now;
        runtime.leftWasDown = leftDown;
        runtime.rightWasDown = rightDown;

        if (reloading) {
            if (!runtime.lastReloading) {
                runtime.reloadStarted = now;
                runtime.reloadQualified = false;
                runtime.budgetArmed = false;
                runtime.ammo = -1.0;
            }
            runtime.reloadQualified |= now - runtime.reloadStarted >= kZaryaReloadSuccessMinDuration;
            runtime.lastReloading = true;
            return false;
        }
        if (runtime.lastReloading) {
            const bool qualified = runtime.reloadQualified ||
                now - runtime.reloadStarted >= kZaryaReloadSuccessMinDuration;
            runtime.lastReloading = false;
            runtime.reloadStarted = {};
            runtime.reloadQualified = false;
            runtime.hudNotBeforeMs = nowMs;
            if (useHud) {
                // Even an observed reload cannot manufacture 100 HUD rounds.
                runtime.hudReloadPending = qualified;
            } else if (qualified) {
                runtime.ammo = kZaryaAmmoClipSize;
                runtime.budgetArmed = true;
                runtime.autoRightSent = false;
                runtime.autoRightThreshold = PickZaryaAutoRightThreshold(settings);
            }
            return false;
        }

        if (useHud) {
            runtime.budgetArmed = false;
            runtime.ammo = -1.0;
            if (!hud.known || hud.remaining < 0 || hud.remaining > kZaryaAmmoClipSize ||
                hud.sequence == 0 || hud.epoch == 0 || !std::isfinite(hud.arrivalMs) ||
                hud.arrivalMs < runtime.hudNotBeforeMs) return false;
            if (hud.epoch != runtime.hudEpoch) {
                runtime.hudEpoch = hud.epoch;
                runtime.hudSequence = 0;
                runtime.lastHudAmmo = -1;
            }
            if (hud.sequence <= runtime.hudSequence) return false;
            runtime.hudSequence = hud.sequence;
            const bool fullAfterUse = hud.remaining == kZaryaAmmoClipSize &&
                runtime.lastHudAmmo >= 0 && runtime.lastHudAmmo < kZaryaAmmoClipSize;
            const bool observedRefill = runtime.hudReloadPending && hud.remaining > 0 &&
                (hud.remaining == kZaryaAmmoClipSize ||
                    (runtime.lastHudAmmo >= 0 && hud.remaining > runtime.lastHudAmmo));
            if (fullAfterUse || observedRefill) {
                runtime.autoRightSent = false;
                runtime.autoRightThreshold = PickZaryaAutoRightThreshold(settings);
                runtime.hudReloadPending = false;
            } else if (runtime.autoRightThreshold == 0) {
                runtime.autoRightThreshold = PickZaryaAutoRightThreshold(settings);
            }
            runtime.lastHudAmmo = hud.remaining;
            runtime.ammo = hud.remaining;
            runtime.budgetArmed = true;
        } else {
            if (!runtime.budgetArmed) return false;
            const double elapsedSeconds = previousObserved.time_since_epoch().count() == 0
                ? 0.0 : std::chrono::duration<double>(now - previousObserved).count();
            // A missed interval has unknown physical input history. Wait for a
            // completed reload rather than silently losing held-fire duration.
            if (elapsedSeconds < 0.0 || elapsedSeconds > 0.25) {
                runtime.budgetArmed = false;
                runtime.ammo = -1.0;
                return false;
            }
            if (previousLeft)
                runtime.ammo -= kZaryaPrimaryAmmoPerSecond * elapsedSeconds;
            if (!previousRight && rightDown)
                runtime.ammo -= kZaryaSecondaryAmmoCost;
            runtime.ammo = std::clamp(runtime.ammo, 0.0, double(kZaryaAmmoClipSize));
        }
        // The selected threshold is the actual threshold: no hidden +3 lead.
        return leftDown && !rightDown && !runtime.autoRightSent && !runtime.hudReloadPending &&
            runtime.budgetArmed && runtime.autoRightThreshold > 0 &&
            runtime.ammo > 0.0 && runtime.ammo <= runtime.autoRightThreshold;
    }

    void UpdateZaryaAmmoProbe(const std::string& runtimeKey,
                              const Config::HeroSkillSettings& settings,
                              const c_entity& local)
    {
        auto& runtime = g_zaryaAmmoProbes[runtimeKey];
        const auto now = Clock::now();
        const int source = (settings.zaryaAmmoSource >= Config::kZaryaAmmoLeftHoldEstimate &&
                            settings.zaryaAmmoSource <= Config::kZaryaAmmoDmaMemory)
            ? settings.zaryaAmmoSource : Config::kZaryaAmmoLeftHoldEstimate;
        if (runtime.source != source)
            TimedOutputScheduler().Cancel(runtimeKey + ":auto_right");
        const bool leftDown = AimbotDetail::IsInputVkDown(
            V2::HeroSettings::Key(local.HeroID, V2::HeroSettings::Action::Primary));
        const bool rightDown = AimbotDetail::IsInputVkDown(
            V2::HeroSettings::Key(local.HeroID, V2::HeroSettings::Action::Secondary));
        bool reloading = false;
        (void)ReadLocalReloadingFast(local, reloading);
        V2::Vision::ZaryaAmmoSnapshot hud{};
        if (source == Config::kZaryaAmmoHudRecognition) {
            hud = V2::Vision::ReadZaryaAmmo(local.HeroID == eHero::HERO_ZARYA);
        } else if (source == Config::kZaryaAmmoDmaMemory && local.HeroID == eHero::HERO_ZARYA && local.SkillBase != 0) {
            int dmaAmmo = -1;
            if (OW::TryReadCachedLocalAmmo(local, dmaAmmo) &&
                dmaAmmo >= 0 && dmaAmmo <= kZaryaAmmoClipSize) {
                const uint32_t sampleTick = local.hero_skill_signals.localAmmoTick;
                const uint32_t nowTick = GetTickCount();
                const uint32_t ageMs = nowTick >= sampleTick ? (nowTick - sampleTick) : 0u;
                static uint64_t s_dmaAmmoSeq = 0;
                static uint32_t s_lastDmaAmmoTick = 0;
                static int s_lastDmaAmmoValue = -1;
                if (sampleTick != s_lastDmaAmmoTick || dmaAmmo != s_lastDmaAmmoValue || s_dmaAmmoSeq == 0) {
                    s_lastDmaAmmoTick = sampleTick;
                    s_lastDmaAmmoValue = dmaAmmo;
                    ++s_dmaAmmoSeq;
                }
                hud.known = true;
                hud.remaining = dmaAmmo;
                hud.confidence = 1.0;
                hud.epoch = ProcessConnection::ConnectionEpoch() + 1;
                hud.sequence = s_dmaAmmoSeq;
                hud.ageMs = static_cast<double>(ageMs);
                hud.arrivalMs = std::chrono::duration<double, std::milli>(now.time_since_epoch()).count() - hud.ageMs;
            }
        }
        const bool ready = AdvanceZaryaAmmoProbe(runtime, settings, now,
            leftDown, rightDown, reloading, hud);
        if (source == Config::kZaryaAmmoHudRecognition && !runtime.captureRequested) {
            runtime.captureRequested = true;
            (void)V2::Vision::RequestZaryaAmmoCapture();
        }
        LogZaryaAmmoProbeBudget(runtimeKey, runtime, "", leftDown, rightDown, now);
        if (!ready) return;
        const auto timing = PickZaryaAutoRightTiming();
        if (StartZaryaAutoRightPulse(runtimeKey + ":auto_right", true, timing)) {
            // A refused scheduler submission does not consume this magazine's
            // one automatic attempt. HUD/DMA ammo is never decremented by output.
            runtime.autoRightSent = true;
            if (source == Config::kZaryaAmmoLeftHoldEstimate)
                runtime.ammo = (std::max)(0.0, runtime.ammo - kZaryaSecondaryAmmoCost);
            MarkActionExecuted(runtimeKey);
            const char* sourceLabel = source == Config::kZaryaAmmoDmaMemory ? "dma"
                : (source == Config::kZaryaAmmoHudRecognition ? "hud" : "left_hold");
            Diagnostics::Aim("zarya.ammo_probe auto_right skill=%s source=%s threshold=%d base=%d jitter=%d xMs=%lld yMs=%lld ammo=%.1f frame=%llu epoch=%llu ageMs=%.2f",
                runtimeKey.c_str(), sourceLabel,
                runtime.autoRightThreshold, settings.zaryaAmmoThreshold, settings.zaryaAmmoJitter,
                static_cast<long long>(timing.rightHold.count()),
                static_cast<long long>(timing.leftReleaseDelay.count()), runtime.ammo,
                static_cast<unsigned long long>(hud.sequence),
                static_cast<unsigned long long>(hud.epoch), hud.ageMs);
        }
    }

    bool IsRuntimeActionDefinition(const HeroSkillDefinition& definition)
    {
        return SkillControls(definition, HeroSkillControls::TrajectoryAction) ||
            SkillControls(definition, HeroSkillControls::HealthAction) ||
            SkillControls(definition, HeroSkillControls::DefensiveAction);
    }

    bool IsAutoMeleeDefinition(const HeroSkillDefinition& definition)
    {
        return std::string(definition.skillId ? definition.skillId : "") == "auto-melee";
    }

    bool SkillCooldownReadySentinel(float cooldown)
    {
        return std::isfinite(cooldown) && std::fabs(cooldown - 1.0f) <= 0.001f;
    }

    bool SkillCooldownActive(bool active, float cooldown)
    {
        return !active && std::isfinite(cooldown) && cooldown > 0.05f &&
            !SkillCooldownReadySentinel(cooldown);
    }

    bool IsInRechargeInterval(const HeroSkillDefinition& definition,
                              const Config::HeroSkillSettings& settings,
                              const c_entity& local)
    {
        if (!settings.cooldownGuard)
            return false;

        // Secondary projectiles are not Ability 2. Their release latch and
        // explicit local interval work without pretending to know an active slot.
        if ((SkillControls(definition, HeroSkillControls::TrajectoryAction) ||
             definition.automation==SkillAutomation::ProjectileDefense ||
             definition.automation==SkillAutomation::TracerBlinkTurn) &&
            definition.inputAction == HeroSkillInputAction::SecondaryFire)
            return false;

        const auto rules = CooldownTimers::ForHero(local.HeroID);
        auto timerCooling = [&](size_t activeSlot) -> std::optional<bool> {
            for (size_t slot = 0; slot < rules.size(); ++slot) {
                const auto& cd = local.display_cooldowns[slot];
                if (rules[slot].activeSlot == activeSlot && cd.estimated)
                    return cd.Fresh(GetTickCount()) && cd.Remaining() > .05f;
            }
            return std::nullopt;
        };

        switch (definition.inputAction) {
        case HeroSkillInputAction::PrimaryFire: {
            bool reloading = false;
            (void)ReadLocalReloadingFast(local, reloading);
            return reloading;
        }
        case HeroSkillInputAction::Ability1:
            if (SkillControls(definition, HeroSkillControls::HealthAction) &&
                SkillConditions::FreshActive(local.skill1act, local.skill_active_tick_ms[0], GetTickCount())) return true;
            if (const auto cooling = timerCooling(0)) return *cooling;
            return SkillCooldownActive(local.skill1act, local.skillcd1);
        case HeroSkillInputAction::Ability2:
        case HeroSkillInputAction::SecondaryFire:
            if (SkillControls(definition, HeroSkillControls::HealthAction) &&
                SkillConditions::FreshActive(local.skill2act, local.skill_active_tick_ms[1], GetTickCount())) return true;
            if (const auto cooling = timerCooling(1)) return *cooling;
            return SkillCooldownActive(local.skill2act, local.skillcd2);
        case HeroSkillInputAction::Ultimate:
            return !std::isfinite(local.ultimate) || local.ultimate < 100.0f;
        default:
            return false;
        }
    }

    bool IsManualCooldownActive(const std::string& runtimeKey,
                                const Config::HeroSkillSettings& settings)
    {
        if (!std::isfinite(settings.cooldown) || settings.cooldown <= 0.001f)
            return false;

        const auto item = g_lastActionExecutions.find(runtimeKey);
        if (item == g_lastActionExecutions.end())
            return false;

        const auto cooldown = std::chrono::duration<float>(settings.cooldown);
        return Clock::now() - item->second < cooldown;
    }

    bool ShouldLogSkillGuard(const std::string& runtimeKey)
    {
        Clock::time_point& lastLog = g_lastSkillGuardLogs[runtimeKey];
        const Clock::time_point now = Clock::now();
        if (lastLog.time_since_epoch().count() != 0 &&
            now - lastLog < std::chrono::milliseconds(500)) {
            return false;
        }
        lastLog = now;
        return true;
    }

    bool IsSequenceActive(const std::string& runtimeKey)
    {
        const auto item = g_sequences.find(runtimeKey);
        return item != g_sequences.end() && item->second.active;
    }

    bool IsGenjiComboActive(const std::string& runtimeKey)
    {
        const auto item = g_genjiCombos.find(runtimeKey);
        return item != g_genjiCombos.end() && item->second.active;
    }

    void RefreshAnyInputSequenceActive()
    {
        bool active = false;
        for (const auto& item : g_sequences) {
            const SequenceRuntime& runtime = item.second;
            if (runtime.active || runtime.worker.joinable() || runtime.currentMask != 0) {
                active = true;
                break;
            }
        }
        if (!active) {
            for (const auto& item : g_genjiCombos) {
                const GenjiComboRuntime& runtime = item.second;
                if (runtime.active || runtime.rightDown || runtime.shiftDown || runtime.meleeDown) {
                    active = true;
                    break;
                }
            }
        }
        if (!active) {
            for (const auto& item : g_viewpoints) {
                const ViewpointRuntime& runtime = item.second;
                if (runtime.phase == ViewpointPhase::PitchDown ||
                    runtime.phase == ViewpointPhase::PitchUp ||
                    runtime.secondaryDown || runtime.jumpDown) {
                    active = true;
                    break;
                }
            }
        }
        g_anyInputSequenceActive.store(active, std::memory_order_release);
    }

    bool UsesAsheAmmoBudgetFallback(const std::string& runtimeKey)
    {
        static const std::string asheFirePatternKey =
            std::to_string(static_cast<uint64_t>(eHero::HERO_ASHE)) + ":fire-pattern";
        return runtimeKey == asheFirePatternKey;
    }

    int AsheAmmoClipSize()
    {
        return 12;
    }

    int ClampSequenceReserve(int reserveAmmo)
    {
        return std::clamp(reserveAmmo, 0, 50);
    }

    int CountSequenceShotEvents(int previousMask, int nextMask)
    {
        const bool previousLeft = (previousMask & 0x01) != 0;
        const bool previousRight = (previousMask & 0x02) != 0;
        const bool nextLeft = (nextMask & 0x01) != 0;
        const bool nextRight = (nextMask & 0x02) != 0;

        const bool hipShot = !previousLeft && nextLeft && !nextRight;
        const bool scopedReleaseShot = previousLeft && previousRight && !nextLeft && nextRight;
        return (hipShot ? 1 : 0) + (scopedReleaseShot ? 1 : 0);
    }

    void ResetSequenceAmmoBudget(const std::string& runtimeKey)
    {
        if (!UsesAsheAmmoBudgetFallback(runtimeKey))
            return;

        std::lock_guard<std::mutex> lock(g_sequenceAmmoBudgetMutex);
        SequenceAmmoBudgetState& budget = g_sequenceAmmoBudgets[runtimeKey];
        budget.remaining = AsheAmmoClipSize();
        budget.blocked = false;
    }

    void UpdateSequenceAmmoBudgetReloadState(const std::string& runtimeKey,
                                             const c_entity& local,
                                             int reserveAmmo)
    {
        if (!UsesAsheAmmoBudgetFallback(runtimeKey))
            return;

        bool reloading = Config::reloading;
        (void)ReadLocalReloadingFast(local, reloading);

        std::lock_guard<std::mutex> lock(g_sequenceAmmoBudgetMutex);
        SequenceAmmoBudgetState& budget = g_sequenceAmmoBudgets[runtimeKey];
        budget.reserve = ClampSequenceReserve(reserveAmmo);
        const bool wasReloading = budget.reloadObserved && budget.lastReloading;

        if (wasReloading && !reloading) {
            budget.remaining = AsheAmmoClipSize();
            budget.blocked = false;
            Diagnostics::Aim("sequence.ammo_budget reload_reset skill=%s remaining=%d reserve=%d",
                runtimeKey.c_str(),
                budget.remaining,
                budget.reserve);
        }

        budget.lastReloading = reloading;
        budget.reloadObserved = true;
    }

    void UpdateSequenceAmmoBudgetFromRead(const std::string& runtimeKey, int reserveAmmo, int ammo)
    {
        if (!UsesAsheAmmoBudgetFallback(runtimeKey))
            return;

        std::lock_guard<std::mutex> lock(g_sequenceAmmoBudgetMutex);
        SequenceAmmoBudgetState& budget = g_sequenceAmmoBudgets[runtimeKey];
        budget.reserve = ClampSequenceReserve(reserveAmmo);
        if (ammo >= 0) {
            budget.remaining = ammo;
            budget.blocked = ammo <= budget.reserve;
        } else if (budget.remaining < 0) {
            budget.remaining = AsheAmmoClipSize();
            budget.blocked = false;
        }
    }

    int SequenceAmmoBudgetRemaining(const std::string& runtimeKey)
    {
        if (!UsesAsheAmmoBudgetFallback(runtimeKey))
            return -1;

        std::lock_guard<std::mutex> lock(g_sequenceAmmoBudgetMutex);
        const auto item = g_sequenceAmmoBudgets.find(runtimeKey);
        if (item == g_sequenceAmmoBudgets.end())
            return -1;
        return item->second.remaining;
    }

    bool IsSequenceAmmoBudgetBlocking(const std::string& runtimeKey, int reserveAmmo)
    {
        if (!UsesAsheAmmoBudgetFallback(runtimeKey))
            return false;

        std::lock_guard<std::mutex> lock(g_sequenceAmmoBudgetMutex);
        SequenceAmmoBudgetState& budget = g_sequenceAmmoBudgets[runtimeKey];
        budget.reserve = ClampSequenceReserve(reserveAmmo);
        if (budget.remaining < 0)
            budget.remaining = AsheAmmoClipSize();
        budget.blocked = budget.remaining <= budget.reserve;
        return budget.blocked;
    }

    bool ConsumeSequenceAmmoBudgetForStep(const std::string& runtimeKey,
                                          int previousMask,
                                          int nextMask,
                                          bool ammoGuardEnabled,
                                          int reserveAmmo)
    {
        if (!UsesAsheAmmoBudgetFallback(runtimeKey))
            return false;

        const int shotEvents = CountSequenceShotEvents(previousMask, nextMask);
        if (shotEvents <= 0)
            return false;

        std::lock_guard<std::mutex> lock(g_sequenceAmmoBudgetMutex);
        SequenceAmmoBudgetState& budget = g_sequenceAmmoBudgets[runtimeKey];
        budget.reserve = ClampSequenceReserve(reserveAmmo);
        if (budget.remaining < 0)
            budget.remaining = AsheAmmoClipSize();

        if (ammoGuardEnabled && budget.remaining <= budget.reserve) {
            budget.blocked = true;
            Diagnostics::Aim("sequence.ammo_budget block skill=%s remaining=%d reserve=%d shotEvents=%d",
                runtimeKey.c_str(),
                budget.remaining,
                budget.reserve,
                shotEvents);
            return true;
        }

        budget.remaining = (std::max)(0, budget.remaining - shotEvents);
        budget.blocked = ammoGuardEnabled && budget.remaining <= budget.reserve;
        Diagnostics::Aim("sequence.ammo_budget consume skill=%s remaining=%d reserve=%d shotEvents=%d blocked=%d enabled=%d",
            runtimeKey.c_str(),
            budget.remaining,
            budget.reserve,
            shotEvents,
            budget.blocked ? 1 : 0,
            ammoGuardEnabled ? 1 : 0);
        return false;
    }

    AmmoGuardSample TryReadLocalAmmoRemaining(const c_entity& local)
    {
        AmmoGuardSample sample{};
        sample.skillBase = local.SkillBase;
        sample.heroId = local.HeroID;
        if (!local.SkillBase)
            return sample;

        int cachedAmmo = -1;
        if (OW::TryReadCachedLocalAmmo(local, cachedAmmo) && cachedAmmo >= 0) {
            sample.stateAmmo = cachedAmmo;
            sample.ammo = cachedAmmo;
            sample.source = 6;
        }
        return sample;
    }

    void LogAmmoGuardSample(const std::string& runtimeKey,
                            const AmmoGuardSample& sample,
                            int reserveAmmo,
                            bool blocking)
    {
        AmmoGuardLogState& state = g_lastAmmoGuardSamples[runtimeKey];
        const Clock::time_point now = Clock::now();
        const bool changed =
            state.ammo != sample.ammo ||
            state.stateAmmo != sample.stateAmmo ||
            state.reserveAmmoPath != sample.reserveAmmoPath ||
            state.reserveState != sample.reserveState ||
            state.rawStateAmmo != sample.rawStateAmmo ||
            state.rawReserveState != sample.rawReserveState ||
            state.budgetAmmo != sample.budgetAmmo ||
            state.source != sample.source;
        const bool periodic = state.lastLog.time_since_epoch().count() == 0 ||
            now - state.lastLog >= std::chrono::milliseconds(500);

        if (!changed && !blocking && !periodic)
            return;

        state.ammo = sample.ammo;
        state.stateAmmo = sample.stateAmmo;
        state.reserveAmmoPath = sample.reserveAmmoPath;
        state.reserveState = sample.reserveState;
        state.rawStateAmmo = sample.rawStateAmmo;
        state.rawReserveState = sample.rawReserveState;
        state.budgetAmmo = sample.budgetAmmo;
        state.source = sample.source;
        state.lastLog = now;

        Diagnostics::Aim("sequence.ammo_guard skill=%s ammo=%d reserve=%d blocking=%d source=%d stateAmmo=%d reserveAmmoPath=%d reserveState=%d rawStateAmmo=%d rawReserveState=%d budgetAmmo=%d hero=0x%llX skillBase=0x%llX",
            runtimeKey.c_str(),
            sample.ammo,
            reserveAmmo,
            blocking ? 1 : 0,
            sample.source,
            sample.stateAmmo,
            sample.reserveAmmoPath,
            sample.reserveState,
            sample.rawStateAmmo,
            sample.rawReserveState,
            sample.budgetAmmo,
            static_cast<unsigned long long>(sample.heroId),
            static_cast<unsigned long long>(sample.skillBase));
    }

    bool IsAmmoGuardBlocking(const std::string& runtimeKey,
                             const Config::HeroSkillSettings& settings,
                             const c_entity& local)
    {
        if (!settings.ammoGuard)
            return false;

        const int reserveAmmo = std::clamp(settings.ammoGuardReserve, 0, 50);
        if (UsesAsheAmmoBudgetFallback(runtimeKey)) {
            // The generic skill-list probes are not a confirmed Ashe ammo
            // field. The capture worker supplies bounded, fresh HUD evidence.
            const auto observed = V2::Vision::ReadAsheAmmo(local.HeroID == eHero::HERO_ASHE);
            AmmoGuardSample sample{};
            sample.skillBase = local.SkillBase;
            sample.heroId = local.HeroID;
            sample.ammo = observed.known ? observed.remaining : -1;
            sample.source = observed.known ? 7 : 0;
            const bool blocking = observed.known && observed.remaining <= reserveAmmo;
            LogAmmoGuardSample(runtimeKey, sample, reserveAmmo, blocking);
            // Unknown is handled as a cancellable wait by the click worker,
            // never as zero, a full clip or a cached software-shot estimate.
            return blocking;
        }
        AmmoGuardSample sample = TryReadLocalAmmoRemaining(local);
        UpdateSequenceAmmoBudgetFromRead(runtimeKey, reserveAmmo, sample.ammo);

        if (sample.ammo < 0 && UsesAsheAmmoBudgetFallback(runtimeKey)) {
            sample.budgetAmmo = SequenceAmmoBudgetRemaining(runtimeKey);
            sample.ammo = sample.budgetAmmo;
            sample.source = 6;
        }

        const bool blocking = sample.ammo >= 0 &&
            (sample.ammo <= reserveAmmo || IsSequenceAmmoBudgetBlocking(runtimeKey, reserveAmmo));
        LogAmmoGuardSample(runtimeKey, sample, reserveAmmo, blocking);

        if (sample.ammo < 0)
            return false;

        if (!blocking)
            return false;

        return true;
    }

    bool EvaluateTrajectoryAction(const std::string& runtimeKey,
                                   const HeroSkillDefinition& definition,
                                   const Config::HeroSkillSettings& settings,
                                   const TrajectoryParams& params)
    {
        auto& session = g_skillAimSessions[runtimeKey];
        const bool wasActive=session.active;
        const auto input = SampleActivationKeyPhysicalPreferred(settings.key);
        const bool ready=session.Advance(input.down, GetTickCount64(),
            settings.assistanceDelayMs, settings.maxAimTimeMs, input.available);
        if(!wasActive && session.active) {
            g_skillAimMotions.erase(runtimeKey);
            if (definition.inputAction == HeroSkillInputAction::SecondaryFire &&
                Labels::AimActivationKeyVk(settings.key) == settings.runtimeOutputVk &&
                ShouldLogSkillGuard(runtimeKey + ":rmb_overlap")) {
                Diagnostics::Warn(
                    "SecondaryFire trajectory skill shares its activation key with secondary output (physical press fires immediately). skill=%s",
                    runtimeKey.c_str());
            }
        }
        if(!ready || g_blinkTurnOwnsAim.load(std::memory_order_acquire)) return false;
        if(!g_projectileOwnsAim.exchange(true,std::memory_order_acq_rel)) {
            SyncSkillGlobalAimPreemptLease(true);
            TimedOutputScheduler().CancelSource(OutputOwnerSource::GlobalAim);
            TimedOutputScheduler().CancelSource(OutputOwnerSource::Trigger);
        }
        const auto projectile = ResolveSkillProjectileRuntime(
            settings,
            params,
            std::string("skill:") + definition.skillId);
        ScopedTrackingConfig trackingOverride(settings.tracking);
        const auto select=[&](bool pinned) {
            return FindBestSkillAimCandidate(settings,projectile,0,
                SkillControls(definition,HeroSkillControls::EnemyHealthAbsolute),
                [&](const c_entity& entity){return !pinned || SkillBodyIdentity(entity)==session.target;},
                false,pinned?session.boneId:-1);
        };
        const bool pinned=session.target!=SkillConditions::BodyIdentity{};
        auto candidate=select(pinned);
        if(candidate.valid) {
            session.target=SkillBodyIdentity(candidate.entity);session.boneId=candidate.boneId;
            if(!pinned)Diagnostics::Info("Hero skill aim acquired. skill=%s target=0x%llX bone=%d",
                definition.skillId,static_cast<unsigned long long>(candidate.entityKey),candidate.boneId);
        }
        if (!candidate.valid || !MoveSkillAimAndCheckReady(runtimeKey, settings, candidate, projectile) ||
            IsActionDebounced(runtimeKey)) return false;
        const auto local = TargetingDetail::SnapshotLocalEntity();
        const bool genjiDash = definition.heroId == eHero::HERO_GENJI && definition.inputAction == HeroSkillInputAction::Ability1;
        if (!(genjiDash ? TryStartGenjiDash(runtimeKey,SkillOutputVk(settings),local,
                                            MemoryMaskForInputAction(definition.inputAction))
                       : StartSkillOutput(runtimeKey,definition,settings,local,kBriefPulse))) return false;
        RecordTrajectoryCast(runtimeKey,definition,settings);
        session.Block();
        Diagnostics::Info("Hero skill aimed trajectory fired. skill=%s targetIndex=%d distance=%.2f projectileSpeed=%.1f",
            definition.skillId, candidate.entityIndex, candidate.distance, projectile.speed);
        return true;
    }

    bool UpdateMeleeMemoryPulse(bool keepHolding) {
        const auto update = V2::Output::GameActions::UpdateMelee(keepHolding);
        if (update.wasOwned && !update.owned)
            Diagnostics::Info("Auto melee memory pulse ended. cleared=%d", update.ok ? 1 : 0);
        if (!update.ok && update.owned && ShouldLogSkillGuard("melee_memory_release"))
            Diagnostics::Warn("Auto melee memory cleanup pending; retrying only on the same current body.");
        return update.ok;
    }

    uint32_t MemoryMaskForInputAction(HeroSkillInputAction action) {
        using V2::Output::GameActions::Action;
        using V2::Output::GameActions::ActionMask;
        switch (action) {
        case HeroSkillInputAction::Ability1: return ActionMask(Action::Ability1);
        case HeroSkillInputAction::Ability2: return ActionMask(Action::Ability2);
        case HeroSkillInputAction::Ability3: return ActionMask(Action::Ability3);
        case HeroSkillInputAction::Ultimate: return ActionMask(Action::Ultimate);
        case HeroSkillInputAction::QuickMelee: return ActionMask(Action::Melee);
        default: return 0;
        }
    }

    bool StartSkillMemoryPulse(const std::string& runtimeKey, const c_entity& local,
                               uint32_t actionMask, uint64_t holdMs) {
        if (!SkillLogicalOutputAllowed() || !g_skillMemoryOwnership.key.empty()) return false;
        using Action = V2::HeroSettings::Action;
        const auto action = actionMask == 0x8 ? Action::Ability1 : actionMask == 0x10 ? Action::Ability2 :
            actionMask == 0x40 ? Action::Ability3 : actionMask == 0x20 ? Action::Ultimate : Action::Melee;
        const int vk = V2::HeroSettings::Key(local.HeroID, action);
        if (!CanSubmitSkillAction(runtimeKey, vk)) return false;
        // Retain the owner even on a partial failed write until release cleanup succeeds.
        g_skillMemoryOwnership = {runtimeKey, GetTickCount64() + holdMs, false};
        if (!V2::Output::GameActions::StartSkill(local, actionMask, holdMs, Config::aimDryRun)) {
            UpdateOwnedSkillMemoryPulse(false);
            return false;
        }
        // An accepted request is a bounded attempt, not a confirmed cooldown.
        g_lastOutputActions[vk] = Clock::now();
        return true;
    }

    bool StartSkillOutput(const std::string& runtimeKey,
                          const HeroSkillDefinition& definition,
                          const Config::HeroSkillSettings& settings,
                          const c_entity& local,
                          std::chrono::milliseconds duration) {
        const uint32_t memoryMask = MemoryMaskForInputAction(definition.inputAction);
        if (memoryMask) {
#ifdef UNLEASHED_SELF_TESTS
            if (!mem.IsProcessInitialized())
                return StartTimedHotkey(runtimeKey, SkillOutputVk(settings), duration);
#endif
            return StartSkillMemoryPulse(runtimeKey, local, memoryMask, 55);
        }
        return StartTimedHotkey(runtimeKey, SkillOutputVk(settings), duration);
    }

    bool EvaluateAutoMeleeAction(const std::string& runtimeKey,
                                 const HeroSkillDefinition& definition,
                                 const Config::HeroSkillSettings& settings)
    {
        AutoMeleeScanStats stats{};
        const SkillAimCandidate candidate = FindBestAutoMeleeCandidate(settings, stats);
        if (!candidate.valid) {
            if (ShouldLogSkillGuard(runtimeKey + ":melee_scan")) {
                Diagnostics::Aim("melee.scan skill=%s selectable=%d healthReady=%d rangeReadyBones=%d healthMode=%d hpThreshold=%.1f percentThreshold=%.1f maxDistance=%.2f expansion=%.2f",
                    runtimeKey.c_str(), stats.selectable, stats.healthReady, stats.rangeReadyBones,
                    settings.meleeHealthMode, settings.enemyHealthThreshold, settings.meleeHealthPercent,
                    settings.distance, settings.meleeRadius);
            }
            return false;
        }
        if (IsActionDebounced(runtimeKey))
            return false;

        if (!V2::Output::GameActions::StartMelee(TargetingDetail::SnapshotLocalEntity(), Config::aimDryRun)) {
            if (ShouldLogSkillGuard(runtimeKey + ":melee_output"))
                Diagnostics::Warn("Auto melee memory press rejected. skill=%s", runtimeKey.c_str());
            return false;
        }

        MarkActionExecuted(runtimeKey);
        Diagnostics::Info("Auto melee memory press written. skill=%s targetIndex=%d distance=%.2f hp=%.1f fovScore=%.2f bone=%d hitWindow=%.3f offset=0x%llX mask=0x800 holdMs=50",
            definition.skillId ? definition.skillId : "",
            candidate.entityIndex,
            candidate.distance,
            candidate.vitalityPercent,
            candidate.fovScore,
            candidate.boneId,
            candidate.hitWindow,
            static_cast<unsigned long long>(OW::offset::Active().playerControllerActionOffset));
        return true;
    }


    void CancelRocketPunch()
    {
        if (g_rocketPunch.masked) {
            (void)ReleasePhysicalMouseMaskLease(g_rocketPunch.maskKey,
                OutputOwnerSource::HeroTimedAction, g_rocketPunch.generation);
        }
        g_rocketPunch = {};
        g_rocketPunchOwnsAim.store(false, std::memory_order_release);
    }

    bool ReleaseRocketPunchInput(const std::string& runtimeKey, uint64_t generation)
    {
        const int secondary=MappedMouseButton(V2::HeroSettings::Action::Secondary);
        if(secondary<0)return false;
        bool released = false;
        (void)TimedOutputScheduler().ReleaseManualControlOrExecuteIfUnownedForGeneration(
            runtimeKey, OutputOwnerSource::HeroTimedAction,
            { OutputControlKind::MouseButton, static_cast<uint16_t>(secondary) }, generation,
            [&released,secondary](uint64_t expectedGeneration) {
                released = V2::Output::DispatchForceReleaseMouseButtonForGeneration(expectedGeneration, secondary) == success;
                return released;
            });
        return released;
    }

    SkillAimCandidate FindRocketPunchCandidate(const Config::HeroSkillSettings& settings,
                                               const c_entity& local, float fraction, bool empowered)
    {
        SkillAimCandidate best{};
        const Vector3 source = SourcePositionForAction(local);
        if (!IsUsablePosition(source) || !IsUsablePosition(local.pos))
            return best;
        // shortcut: conservative reach ramp; calibrate against live charge data.
        const float scale = empowered ? DoomfistPunch::kEmpoweredMultiplier : 1.0f;
        const float reach = (std::min)(settings.distance, DoomfistPunch::kNormalMaxReach * fraction * scale);
        const float speed = DoomfistPunch::kNormalSpeed * scale;
        const auto fov = TargetingDetail::SnapshotFovRuntimeContext();
        const auto entities = TargetingDetail::SnapshotEntities();
        const EmbreeWorld::CompiledScenePtr embreeSnap = UI::Preferences::ActiveUsesEmbree()
            ? RayRuntime::SnapshotEmbreeScene()
            : EmbreeWorld::CompiledScenePtr{};
        const bool checkEmbreeStaticWall = embreeSnap && embreeSnap->Valid();
        float bestScore = (std::numeric_limits<float>::max)();
        for (size_t index = 0; index < entities.size(); ++index) {
            c_entity entity = entities[index];
            if (!TargetingDetail::IsSelectableCandidate(entity, 0, local) ||
                !entity.Vis || !IsUsablePosition(entity.pos) ||
                VitalityPercent(entity) > settings.enemyHealthThreshold)
                continue;
            Vector3 rawPoint = entity.pos;
            Vector3 point = rawPoint;
            float distance = DoomfistPunch::HorizontalDistance(point.X-local.pos.X, point.Z-local.pos.Z);
            if (!DoomfistPunch::InReach(distance, point.Y-local.pos.Y, reach,
                    settings.punchMaxHeightAbove, settings.punchMaxHeightBelow))
                continue;
            // Prediction is always part of the V2 skill target pipeline.
            // Predict travel on the ground plane. Vertical velocity never
            // tilts the punch.
            if (!IsFiniteVector(entity.velocity))
                continue;
            point = point + entity.velocity * (distance / speed);
            distance = DoomfistPunch::HorizontalDistance(point.X-local.pos.X, point.Z-local.pos.Z);
            if (!DoomfistPunch::InReach(distance, point.Y-local.pos.Y, reach,
                    settings.punchMaxHeightAbove, settings.punchMaxHeightBelow))
                continue;
            rawPoint.Y = source.Y;
            point.Y = source.Y;
            if (checkEmbreeStaticWall && embreeSnap->IsSegmentOccluded(source, point))
                continue;
            FovGeometry::CandidateFovEvaluation fovEvaluation{};
            if (!TargetingDetail::EvaluateCandidateFov(
                    fov,
                    rawPoint,
                    point,
                    settings.tracking.fov,
                    nullptr,
                    fovEvaluation) ||
                fovEvaluation.scoreDeg >= bestScore)
                continue;
            const float score = fovEvaluation.scoreDeg;
            best = {};
            best.valid = true;
            best.entity = entity;
            best.entityIndex = static_cast<int>(index);
            best.distance = distance;
            best.aimPoint = point;
            const SkillProjectileRuntime projectile{ speed, reach, false, 0.0f, 0.0f };
            best.hitWindow = ResolveSkillHitWindow(entity, BONE_CHEST, projectile, settings.tracking.hitbox);
            bestScore = score;
        }
        return best;
    }

    void ObserveRocketPunchEmpowerment(RocketPunchRuntime& runtime, const c_entity& local,
                                       uint64_t now, bool primaryAvailable, bool primaryDown)
    {
        const auto tick = static_cast<uint32_t>(now);
        const auto ultimateTick = local.display_ultimate_tick;
        if (SkillConditions::FreshSample(ultimateTick, tick) && std::isfinite(local.ultimate) &&
            ultimateTick != runtime.ultimateSampleTick) {
            if (runtime.ultimateSampleTick && uint32_t(ultimateTick - runtime.ultimateSampleTick) <= 1000 &&
                runtime.lastUltimate >= 100.0f && local.ultimate >= 0.0f && local.ultimate <= 10.0f) {
                runtime.empowerment.MeteorActivated(now - uint32_t(tick - ultimateTick));
            }
            runtime.ultimateSampleTick = ultimateTick;
            runtime.lastUltimate = local.ultimate;
        }
        if (primaryAvailable && primaryDown && runtime.primaryWasUp)
            runtime.empowerment.MeteorConfirmed(now);
        runtime.primaryWasUp = primaryAvailable && !primaryDown;
        runtime.empowerment.Advance(now);

        const auto blockTick = local.skill_active_tick_ms[1];
        if (!SkillConditions::FreshSample(blockTick, tick)) {
            runtime.blockSampleTick = 0;
        } else if (blockTick != runtime.blockSampleTick) {
            const auto at = now - uint32_t(tick - blockTick);
            if (!runtime.blockActive && local.skill2act)
                runtime.empowerment.PowerBlockStarted(at);
            if (!local.skill2act)
                runtime.empowerment.PowerBlockEnded(at);
            runtime.blockSampleTick = blockTick;
            runtime.blockActive = local.skill2act;
        }

        // A short movement window after release also covers a manually released punch.
        // The right-button cooldown itself is not currently published by the reader.
        if (runtime.punchMotionUntil && now <= runtime.punchMotionUntil &&
            local.last_hot_read_tick_ms && uint32_t(tick - local.last_hot_read_tick_ms) <= 50 &&
            !local.skill1act && !local.skill2act && IsFiniteVector(local.velocity) &&
            DoomfistPunch::HorizontalDistance(local.velocity.X, local.velocity.Z) >= 30.0f) {
            runtime.empowerment.PunchCooldownStarted(now);
            runtime.punchMotionUntil = 0;
            runtime.punchMotionObserved = true;
        }
    }

    void EvaluateRocketPunch(const std::string& runtimeKey,
                             const Config::HeroSkillSettings& settings,
                             const c_entity& local)
    {
        const int secondary=MappedMouseButton(V2::HeroSettings::Action::Secondary);
        if(secondary<0){CancelRocketPunch();return;} // Physical keyboard masking is not supported by the current transport.
        const uint32_t secondaryMask=1u<<secondary;

        auto& runtime = g_rocketPunch;
        const auto applied = V2::Output::ActiveRuntimeSnapshot();
        const auto connection = ProcessConnection::ConnectionEpoch();
        const auto scene = EntitySceneGeneration();
        if (runtime.generation != applied.generation || runtime.connection != connection ||
            runtime.scene != scene || runtime.stateSource != settings.punchStateSource) {
            CancelRocketPunch();
            runtime.generation = applied.generation;
            runtime.connection = connection;
            runtime.scene = scene;
            runtime.stateSource = settings.punchStateSource;
            runtime.maskKey = runtimeKey + ":physical_rmb_mask";
        }
        const uint64_t now = GetTickCount64();
        const auto physical = V2::Output::ActivePhysicalInput();
        const bool fresh = physical.available && physical.sampledAtMs != 0 &&
            now >= physical.sampledAtMs && now - physical.sampledAtMs <= 250;
        if (!V2::Output::SupportsMouseMask(applied.descriptor) ||
            !HasFreshViewMatrices() || local.PlayerHealth <= 0.0f || Config::aimDryRun) {
            CancelRocketPunch();
            if (IsActivationKeyHeld(settings.key) && ShouldLogSkillGuard(runtimeKey + ":punch_input"))
                Diagnostics::Info("doomfist.punch blocked reason=mask_or_scene_unavailable dryRun=%d", Config::aimDryRun);
            return;
        }
        const auto leftSample = KeyState::SampleVk(V2::HeroSettings::Key(local.HeroID, V2::HeroSettings::Action::Primary));
        const bool inferEmpowerment = runtime.stateSource == Config::kPunchStateInferred;
        if (inferEmpowerment)
            ObserveRocketPunchEmpowerment(runtime, local, now, leftSample.available, leftSample.down);
        if (runtime.masked) {
            // Never use DMA KeyState here: our own mask makes the game see RMB up.
            if (DoomfistPunch::RestoreMouseAfterRelease(now - runtime.releasedAtMs,
                    fresh, (physical.buttons & secondaryMask) != 0)) {
                const bool restored = ReleasePhysicalMouseMaskLease(runtime.maskKey,
                    OutputOwnerSource::HeroTimedAction, runtime.generation);
                if (restored) {
                    runtime.masked = false;
                    runtime.unmaskedAtMs = now;
                }
                if (restored || ShouldLogSkillGuard(runtimeKey + ":punch_restore"))
                    Diagnostics::Info("doomfist.punch restore accepted=%d elapsedMs=%llu monitorFresh=%d physicalRight=%d",
                        restored, now-runtime.releasedAtMs, fresh, (physical.buttons & secondaryMask) != 0);
            }
            return;
        }
        // Allow the mask restoration and the next DMA poll to settle before accepting an up sample.
        if (runtime.unmaskedAtMs != 0 && now - runtime.unmaskedAtMs < 100)
            return;
        if (inferEmpowerment && runtime.empowerment.MeteorLandingPending()) {
            runtime.charge = {};
            runtime.punchMotionUntil = 0;
            g_rocketPunchOwnsAim.store(false, std::memory_order_release);
            return;
        }
        const int secondaryVk = V2::HeroSettings::Key(local.HeroID, V2::HeroSettings::Action::Secondary);
        const int assistVk = Labels::AimActivationKeyVk(settings.key);
        if (assistVk <= 0 || assistVk == secondaryVk) {
            CancelRocketPunch();
            if (ShouldLogSkillGuard(runtimeKey + ":punch_key_conflict")) {
                Diagnostics::Warn(
                    "doomfist.punch blocked reason=activation_key_conflicts_with_secondary_charge vk=%d",
                    assistVk);
            }
            return;
        }
        const auto rightSample = KeyState::SampleVk(secondaryVk);
        const auto assistSample = SampleActivationKeyPhysicalPreferred(settings.key);
        if (!rightSample.available || !assistSample.available) {
            if (ShouldLogSkillGuard(runtimeKey + ":punch_keys"))
                Diagnostics::Info("doomfist.punch blocked reason=dma_key_sample_unavailable");
            return;
        }
        const bool rightDown = rightSample.down;
        if (rightDown && !runtime.charge.charging && runtime.charge.armed) {
            runtime.punchMotionObserved = false;
            runtime.punchMotionUntil = 0;
        }
        const unsigned cancelInputs = (leftSample.available && leftSample.down ? 1u : 0u) |
            (AimbotDetail::IsInputVkDown(V2::HeroSettings::Key(local.HeroID, V2::HeroSettings::Action::Ability1)) ? 2u : 0u) |
            (AimbotDetail::IsInputVkDown(V2::HeroSettings::Key(local.HeroID, V2::HeroSettings::Action::Ability2)) ? 4u : 0u) |
            (AimbotDetail::IsInputVkDown(V2::HeroSettings::Key(local.HeroID, V2::HeroSettings::Action::Ultimate)) ? 8u : 0u);
        if (rightDown && cancelInputs && !runtime.charge.blocked) {
            Diagnostics::Info("doomfist.punch blocked reason=cancel_input keys=0x%X elapsedMs=%llu",
                cancelInputs, runtime.charge.charging ? now-runtime.charge.startedMs : 0);
            runtime.charge.Block();
        }
        if (inferEmpowerment && runtime.charge.charging &&
            !cancelInputs && !runtime.charge.released &&
            !runtime.punchMotionObserved && runtime.charge.blockReason != DoomfistPunch::BlockReason::CancelInput) {
            if (!rightDown) {
                runtime.punchMotionUntil = now + 200;
            } else if (now - runtime.charge.startedMs >= 1'600 && !runtime.punchMotionUntil) {
                runtime.punchMotionUntil = runtime.charge.startedMs + 2'100;
            }
        }
        const bool assistHeld = assistSample.down;
        const bool wasBlocked = runtime.charge.blocked;
        const bool active = runtime.charge.Update(now, rightDown, assistHeld,
            settings.punchMaxHoldMs, settings.punchReleaseLeadMs);
        const bool ownsAim = (runtime.charge.released && assistHeld) ||
            (rightDown && (runtime.charge.requested || assistHeld));
        const bool previouslyOwned = g_rocketPunchOwnsAim.exchange(ownsAim, std::memory_order_acq_rel);
        if (ownsAim && !previouslyOwned) {
            runtime.executorState.Reset();
            SyncSkillGlobalAimPreemptLease(true);
            TimedOutputScheduler().CancelSource(OutputOwnerSource::GlobalAim);
            TimedOutputScheduler().CancelSource(OutputOwnerSource::Trigger);
        }
        if (!wasBlocked && runtime.charge.blocked && runtime.charge.requested)
            Diagnostics::Info("doomfist.punch blocked reason=%s elapsedMs=%llu",
                DoomfistPunch::BlockReasonName(runtime.charge.blockReason), now-runtime.charge.startedMs);
        if (!active) {
            if (runtime.executorState.contextInitialized)
                runtime.executorState.Reset();
            if (assistHeld && ShouldLogSkillGuard(runtimeKey + ":punch_inactive"))
                Diagnostics::Info("doomfist.punch inactive rightDown=%d armed=%d blocked=%d released=%d monitorFresh=%d reason=%s elapsedMs=%llu maxHoldMs=%.0f",
                    rightDown, runtime.charge.armed, runtime.charge.blocked, runtime.charge.released, fresh,
                    DoomfistPunch::BlockReasonName(runtime.charge.blockReason),
                    runtime.charge.charging ? now-runtime.charge.startedMs : 0, settings.punchMaxHoldMs);
            return;
        }
        const float elapsed = static_cast<float>(now - runtime.charge.startedMs);
        const float fraction = DoomfistPunch::ChargeFraction(elapsed, settings.punchFullChargeMs);
        ScopedTrackingConfig trackingOverride(settings.tracking);
        const auto resolvedPreset = Config::ResolveBehaviorPreset(settings.tracking.behaviorRef);
        const bool empowered = inferEmpowerment && runtime.empowerment.Empowered(now);
        const auto candidate = FindRocketPunchCandidate(settings, local, fraction, empowered);
        if (!candidate.valid || candidate.hitWindow <= 0.0f ||
            settings.tracking.fov <= 0.0f || resolvedPreset.speedScale <= 0.0f) {
            if (runtime.executorState.contextInitialized)
                runtime.executorState.Reset();
            if (ShouldLogSkillGuard(runtimeKey + ":punch_target"))
                Diagnostics::Info("doomfist.punch waiting reason=no_eligible_target_or_aim_disabled elapsedMs=%.1f fraction=%.3f", elapsed, fraction);
            return;
        }
        Vector3 localAngle{}, cameraPos{};
        Matrix viewMatrix{};
        Vector2 screenSize{};
        if (!TryReadSkillCameraPose(localAngle, cameraPos, viewMatrix, screenSize))
            return;
        const Vector3 targetAngle = OW::Remake::UnifiedAimExecutor::ComputeWrappedTargetEuler(
            cameraPos, candidate.aimPoint, localAngle);
        if (!IsFiniteVector(targetAngle))
            return;
        const float yawError = std::fabs(NormalizeAngle(targetAngle.Y - localAngle.Y));
        const float tolerance = std::atan2(candidate.hitWindow, candidate.distance);
        if (yawError > tolerance) {
            const auto body = SkillBodyIdentity(candidate.entity);
            const uint64_t sampleTimeUs = candidate.entity.sample_time_us
                ? candidate.entity.sample_time_us
                : static_cast<uint64_t>(candidate.entity.anchor_sample_tick_ms) * 1000ULL;
            OW::Remake::UnifiedAimStepInput stepIn{};
            PopulateCommonSkillStepInput(
                stepIn,
                localAngle,
                cameraPos,
                candidate.aimPoint,
                viewMatrix,
                screenSize,
                settings.tracking.behaviorRef,
                settings.tracking.fov,
                HashSkillBodyIdentity(body),
                sampleTimeUs);
            stepIn.targetAngle = targetAngle;
            stepIn.targetAngleValid = true;
            stepIn.externalSpeedScale = 1.0f;
            stepIn.yawScale = 1.0f;
            stepIn.pitchScale = 0.0f;
            stepIn.horizontalOnly = true;
            stepIn.deduplicateInFlightMove = true;
            stepIn.nowMs = now;

            (void)OW::Remake::UnifiedAimExecutor::ExecuteWithCallbacks(
                runtime.executorState, stepIn, MakeHeroSkillExecutorCallbacks());
            return;
        }
        // Release only from an observed aligned view; queued motion may run after button output.
        if (TimedOutputScheduler().IsControlHeld({ OutputControlKind::MouseButton, static_cast<uint16_t>(secondary) }))
            return;
        if (!AcquirePhysicalMouseMaskLease(runtime.maskKey, OutputOwnerSource::HeroTimedAction,
                secondaryMask, runtime.generation)) {
            runtime.charge.Block(DoomfistPunch::BlockReason::OutputFailure);
            Diagnostics::Warn("doomfist.punch blocked reason=physical_mask_failed");
            return;
        }
        runtime.masked = true;
        runtime.releasedAtMs = GetTickCount64();
        runtime.charge.Block(DoomfistPunch::BlockReason::OutputFailure);
        const bool beforeDeadline = static_cast<float>(runtime.releasedAtMs - runtime.charge.startedMs) <
            settings.punchMaxHoldMs - settings.punchReleaseLeadMs;
        const bool released = beforeDeadline && ReleaseRocketPunchInput(runtimeKey, runtime.generation);
        if (released) {
            runtime.charge.MarkReleased();
            if (inferEmpowerment)
                runtime.punchMotionUntil = runtime.releasedAtMs + 200;
        }
        Diagnostics::Info("doomfist.punch release accepted=%d targetIndex=%d distance=%.2f chargeMs=%llu yawErrorDeg=%.3f deadline=%d empoweredEstimate=%d",
            released, candidate.entityIndex, candidate.distance,
            runtime.releasedAtMs-runtime.charge.startedMs, yawError*kRadToDeg, beforeDeadline, empowered);
        if (!released) {
            const bool restored = ReleasePhysicalMouseMaskLease(runtime.maskKey,
                OutputOwnerSource::HeroTimedAction, runtime.generation);
            runtime.masked = !restored;
            if (restored)
                runtime.unmaskedAtMs = GetTickCount64();
        }
    }

    bool EvaluateHealthThresholdAction(const std::string& runtimeKey,
                                       const HeroSkillDefinition& definition,
                                       const Config::HeroSkillSettings& settings,
                                       const c_entity& local)
    {
        const bool absolute = SkillControls(definition, HeroSkillControls::HealthAbsolute);
        const float currentHealth = absolute ? local.PlayerHealth : VitalityPercent(local);
        if (!FreshHealthForSkill(local) || !FreshLocalActionReady(definition, local) ||
            !settings.healthTriggerEnabled || !SkillConditions::HealthAtOrBelow(
                local.PlayerHealth, local.PlayerHealthMax, settings.healthThreshold, absolute) ||
            IsActionDebounced(runtimeKey))
            return false;

        const int vk = SkillOutputVk(settings);
        if (!StartSkillOutput(runtimeKey, definition, settings, local, kBriefPulse))
            return false;

        MarkActionExecuted(runtimeKey);
        Diagnostics::Info("Hero skill health-threshold action fired. skill=%s health=%.1f threshold=%.1f absolute=%d vk=%d",
            definition.skillId ? definition.skillId : "",
            currentHealth,
            settings.healthThreshold,
            absolute ? 1 : 0,
            vk);
        return true;
    }

    bool IsThreatSkillActiveForDefensiveResponse(const std::string& skillId, const c_entity& entity)
    {
        if (skillId == "wraith-form" || skillId == "recall" || skillId == "dancing-blaze") {
            const uint32_t now = GetTickCount();
            const int index = SkillConditions::NormalThreatIndex(entity.HeroID);
            if (index < 0 || !SkillConditions::kNormalThreats[index].incoming) return false;
            const auto slot = SkillConditions::kNormalThreats[index].slot;
            return SkillConditions::FreshActive(slot == 0 ? entity.skill1act : entity.skill2act,
                entity.skill_active_tick_ms[slot], now);
        }

        if (skillId == "transcendence") {
            // EMP/Earthshatter activation is not present in the published snapshot.
            // Charge alone must not spend our ultimate; enable when that signal exists.
            return false;
        }

        return false;
    }

    bool IsEnemyFacingLocalHorizontal(const c_entity& enemy,
                                      const c_entity& local,
                                      float coneAngleDeg = 25.0f)
    {
        const Vector3 enemyPoint = CandidatePositionForAction(enemy);
        Vector3 localPoint = CandidatePositionForAction(local);
        if (!IsUsablePosition(localPoint))
            localPoint = SourcePositionForAction(local);
        if (!IsUsablePosition(enemyPoint) || !IsUsablePosition(localPoint))
            return false;

        Vector3 toLocal = localPoint - enemyPoint;
        toLocal.Y = 0.0f;
        const float toLocalLength = toLocal.Size();
        if (!std::isfinite(toLocalLength) || toLocalLength <= 0.0001f)
            return false;
        toLocal = toLocal / toLocalLength;

        Vector3 enemyForward(std::sin(enemy.Rot.X), 0.0f, std::cos(enemy.Rot.X));
        const float forwardLength = enemyForward.Size();
        if (!std::isfinite(forwardLength) || forwardLength <= 0.0001f)
            return false;
        enemyForward = enemyForward / forwardLength;

        const float dot = std::clamp(enemyForward | toLocal, -1.0f, 1.0f);
        const float threshold = std::cos(std::clamp(coneAngleDeg, 1.0f, 90.0f) * kDegToRad);
        return dot >= threshold;
    }

    bool FindDefensiveThreatCandidate(const std::string& skillId,
                                      const Config::HeroSkillSettings& settings,
                                      const c_entity& local,
                                      SkillAimCandidate& outCandidate)
    {
        const float effectiveRange = settings.distance;
        if (!std::isfinite(effectiveRange) || effectiveRange <= 0.0f)
            return false;

        const Vector3 source = SourcePositionForAction(local);
        if (!IsUsablePosition(source))
            return false;

        const std::vector<c_entity> snapshot = TargetingDetail::SnapshotEntities();
        float bestDistance = (std::numeric_limits<float>::max)();
        for (size_t index = 0; index < snapshot.size(); ++index) {
            c_entity entity = snapshot[index];
            if (!TargetingDetail::IsSelectableCandidate(entity, 0, local))
                continue;
            if (!entity.Vis)
                continue;
            if (!IsThreatSkillActiveForDefensiveResponse(skillId, entity))
                continue;
            const int threatIndex = SkillConditions::NormalThreatIndex(entity.HeroID);
            if (threatIndex < 0 || !(settings.normalThreatMask & (1 << threatIndex))) continue;
            const int activeSlot = SkillConditions::kNormalThreats[threatIndex].slot;
            const unsigned responder = skillId == "wraith-form" ? 1u : skillId == "recall" ? 2u : 4u;
            const auto event = g_defensiveThreats.find(entity.address);
            if (event == g_defensiveThreats.end() || event->second.body != SkillBodyIdentity(entity) ||
                !event->second.events[activeSlot].CanRespond(responder)) continue;
            if ((skillId == "wraith-form" || skillId == "recall" || skillId == "dancing-blaze") &&
                !IsEnemyFacingLocalHorizontal(entity, local)) {
                continue;
            }

            const Vector3 position = CandidatePositionForAction(entity);
            if (!IsUsablePosition(position))
                continue;

            const float distance = source.DistTo(position);
            if (!std::isfinite(distance) || distance > effectiveRange)
                continue;

            if (distance < bestDistance) {
                outCandidate = {};
                outCandidate.valid = true;
                outCandidate.threatSlot = activeSlot;
                outCandidate.entity = entity;
                outCandidate.entityIndex = static_cast<int>(index);
                outCandidate.entityKey = entity.address ? entity.address : entity.LinkBase;
                outCandidate.distance = distance;
                outCandidate.vitalityPercent = VitalityPercent(entity);
                outCandidate.rawAimPoint = position;
                outCandidate.aimPoint = position;
                bestDistance = distance;
            }
        }

        return outCandidate.valid;
    }

    bool EvaluateDefensiveResponseAction(const std::string& runtimeKey,
                                         const HeroSkillDefinition& definition,
                                         const Config::HeroSkillSettings& settings,
                                         const c_entity& local)
    {
        if (!FreshLocalActionReady(definition, local) || IsActionDebounced(runtimeKey))
            return false;

        const std::string skillId = definition.skillId ? definition.skillId : "";
        bool healthTrigger = false;
        if (settings.healthTriggerEnabled && (SkillControls(definition, HeroSkillControls::HealthAbsolute) ||
            SkillControls(definition, HeroSkillControls::HealthThreshold))) {
            healthTrigger = FreshHealthForSkill(local) && SkillConditions::HealthAtOrBelow(local.PlayerHealth, local.PlayerHealthMax,
                settings.healthThreshold, SkillControls(definition, HeroSkillControls::HealthAbsolute));
        }

        SkillAimCandidate threat{};
        const bool threatTrigger = settings.threatTriggerEnabled && FindDefensiveThreatCandidate(skillId, settings, local, threat);
        if (!healthTrigger && !threatTrigger)
            return false;

        const int vk = SkillOutputVk(settings);
        if (!StartSkillOutput(runtimeKey, definition, settings, local, kBriefPulse))
            return false;

        MarkActionExecuted(runtimeKey);
        if (threatTrigger && threat.threatSlot >= 0) {
            const auto event = g_defensiveThreats.find(threat.entity.address);
            if (event != g_defensiveThreats.end()) event->second.events[threat.threatSlot].Respond(
                skillId == "wraith-form" ? 1u : skillId == "recall" ? 2u : 4u);
        }
        Diagnostics::Info("Hero skill defensive response fired. skill=%s reason=%s targetIndex=%d hero=0x%llX distance=%.2f localHp=%.1f threshold=%.1f vk=%d",
            skillId.c_str(),
            healthTrigger ? "health" : "threat",
            threat.valid ? threat.entityIndex : -1,
            threat.valid ? static_cast<unsigned long long>(threat.entity.HeroID) : 0ull,
            threat.valid ? threat.distance : 0.0f,
            local.PlayerHealth,
            settings.healthThreshold,
            vk);
        return true;
    }

    bool EvaluateGroupConditionAction(const std::string& runtimeKey,
                                      const HeroSkillDefinition& definition,
                                      const Config::HeroSkillSettings& settings,
                                      const c_entity& local)
    {
        if (!FreshLocalActionReady(definition, local) || !local.team_known || !std::isfinite(settings.radius) || settings.radius <= 0 ||
            IsActionDebounced(runtimeKey)) return false;
        const Vector3 source = SourcePositionForAction(local);
        if (!IsUsablePosition(source)) return false;
        const bool allies = SkillControls(definition, HeroSkillControls::AllyHealthThreshold);
        int count = 0;
        for (const auto& target : TargetingDetail::SnapshotEntities()) {
            if (!target.team_known || !target.address || target.address == local.address ||
                !target.HasUsableBody(GetTickCount(), EntitySceneGeneration()) ||
                !std::isfinite(target.PlayerHealth) || target.PlayerHealth <= 0 ||
                target.Team == allies || (settings.requireVisible && !target.Vis)) continue;
            if (!allies && !TargetingDetail::ProtectionFilterPasses(target)) continue;
            if (allies && (!FreshHealthForSkill(target) || !SkillConditions::HealthAtOrBelow(target.PlayerHealth, target.PlayerHealthMax,
                    settings.allyHealthThreshold, false))) continue;
            const auto position = CandidatePositionForAction(target);
            if (!IsUsablePosition(position)) continue;
            const float distance = source.DistTo(position);
            if (std::isfinite(distance) && distance <= settings.radius) ++count;
        }
        if (count < settings.minTargets || !StartSkillOutput(runtimeKey, definition, settings, local, kBriefPulse))
            return false;
        MarkActionExecuted(runtimeKey);
        Diagnostics::Info("Hero skill group action fired. skill=%s allies=%d count=%d radius=%.1f",
            definition.skillId, allies, count, settings.radius);
        return true;
    }

    #include "HeroSkillAutomation.inl"
    #include "HeroSkillSignalActions.inl"


    void CancelSkill(const std::string& skillId, bool cancelTimedAction)
    {
        if (cancelTimedAction) CancelSignalSkill(skillId);
        g_automaticAimWindows.erase(skillId);
        if (cancelTimedAction) {
            CancelSkillMemoryPulse(skillId);
            g_pendingSkillCasts.erase(skillId);
            g_skillAimMotions.erase(skillId);
        }
        if (cancelTimedAction) CancelAutomation(skillId);
        if (g_rocketPunch.maskKey == skillId + ":physical_rmb_mask")
            CancelRocketPunch();
        if (cancelTimedAction) {
            (void)TimedOutputScheduler().Cancel(skillId);
            (void)TimedOutputScheduler().Cancel(skillId + ":auto_right");
        }

        auto sequence = g_sequences.find(skillId);
        if (sequence != g_sequences.end())
            CancelSequence(skillId, sequence->second, "disabled_or_inactive");

        auto genjiCombo = g_genjiCombos.find(skillId);
        if (genjiCombo != g_genjiCombos.end() &&
            (genjiCombo->second.active || genjiCombo->second.rightDown ||
             genjiCombo->second.shiftDown || genjiCombo->second.meleeDown)) {
            FinishGenjiCombo(skillId, genjiCombo->second, "disabled_or_inactive", false);
        }

        auto viewpoint = g_viewpoints.find(skillId);
        if (viewpoint != g_viewpoints.end())
            CancelViewpoint(skillId, viewpoint->second, "disabled_or_inactive");

        // Temporary guards and disable/re-enable must retain the cast interval.
        g_lastSkillGuardLogs.erase(skillId);
        g_lastAmmoGuardSamples.erase(skillId);
        g_zaryaAmmoProbes.erase(skillId);
        if (cancelTimedAction) g_skillAimSessions[skillId].Block();
    }

    std::string RuntimeSkillKey(uint64_t heroId, const char* skillId)
    {
        return std::to_string(heroId) + ":" + (skillId ? skillId : "");
    }

    void ProcessAutoMeleeMemory(const c_entity& local, unsigned pause) {
        const auto settings = Config::GetHeroSkillSettings(local.HeroID, "auto-melee", MakeAutoMeleeDefaults());
        const bool allowed = settings.enabled && !Config::aimDryRun && RuntimeOutputSessionEnabled() &&
            !V2::HostInteraction::paused.load(std::memory_order_acquire) &&
            !Config::calibrationInProgress.load(std::memory_order_acquire) && !Config::OutputSuppressedByMenu() &&
            HasFreshViewMatrices() && !(pause & SkillConditions::Skills) &&
            !g_specialOwnsAim.load(std::memory_order_acquire) && !g_genjiBladeOwnsAim.load(std::memory_order_acquire);
        UpdateMeleeMemoryPulse(allowed);
        if (!allowed || V2::Output::GameActions::MeleeOwned()) return;
        const auto definition = std::find_if(AllHeroSkillDefinitions().begin(), AllHeroSkillDefinitions().end(),
            [&](const auto& item) { return IsAutoMeleeDefinition(item) && IsHeroSkillDefinitionActiveForRuntime(item, local.HeroID); });
        const auto key = RuntimeSkillKey(local.HeroID, "auto-melee");
        if (definition != AllHeroSkillDefinitions().end() && !IsManualCooldownActive(key, settings))
            EvaluateAutoMeleeAction(key, *definition, settings);
    }



} // namespace

bool AnyInputSequenceActive()
{
    return g_anyInputSequenceActive.load(std::memory_order_acquire);
}

bool AnyInputSequenceActivationHeld()
{
    return g_anyInputSequenceActivationHeld.load(std::memory_order_acquire);
}

ExecutionToken ActiveInputSequenceToken()
{
    return MakeExecutionToken(ExecutionSource::SequenceInternal, AnyInputSequenceActive());
}

bool ShouldBlockForActiveSequence(ExecutionSource requester)
{
    if (g_beamOwnsOutputs.load(std::memory_order_acquire) &&
        (requester==ExecutionSource::GlobalAim || requester==ExecutionSource::Trigger)) return true;
    if (g_projectileOwnsAim.load(std::memory_order_acquire) &&
        (requester==ExecutionSource::GlobalAim || requester==ExecutionSource::Trigger)) return true;
    if (g_specialOwnsAim.load(std::memory_order_acquire)) return true;
    if (g_genjiBladeOwnsAim.load(std::memory_order_acquire) &&
        (requester==ExecutionSource::GlobalAim || requester==ExecutionSource::Trigger)) return true;
    if (g_blinkTurnOwnsAim.load(std::memory_order_acquire) &&
        (requester==ExecutionSource::GlobalAim || requester==ExecutionSource::Trigger)) return true;
    if (g_automaticOwnsAim.load(std::memory_order_acquire) &&
        (requester==ExecutionSource::GlobalAim || requester==ExecutionSource::Trigger)) return true;
    if (ShouldPauseHeroAssist(requester)) return true;
    if (requester == ExecutionSource::SequenceInternal)
        return false;
    if (g_rocketPunchOwnsAim.load(std::memory_order_acquire))
        return true;

    const bool sequenceClaimsExecution = HeroSkillDetail::SequenceClaimsExecution(
        AnyInputSequenceActive(),
        AnyInputSequenceActivationHeld(),
        requester);
    return ShouldYieldToExecution(
        MakeExecutionToken(requester),
        MakeExecutionToken(ExecutionSource::SequenceInternal, sequenceClaimsExecution));
}

bool ShouldPauseHeroAssist(ExecutionSource requester)
{
    const unsigned mask = HeroStatePauseMask(TargetingDetail::SnapshotLocalEntity());
    const unsigned bit = requester == ExecutionSource::GlobalAim ? SkillConditions::Aim
        : requester == ExecutionSource::Trigger ? SkillConditions::Trigger : SkillConditions::Skills;
    return (mask & bit) != 0;
}

bool HasEnabledDefensiveHeroSkill(uint64_t heroId)
{
    for (const auto& definition : AllHeroSkillDefinitions()) {
        if (!IsHeroSkillDefinitionActiveForRuntime(definition, heroId)) continue;
        const std::string id = definition.skillId;
        if (!SkillControls(definition, HeroSkillControls::HealthAction) && id != "wraith-form" && id != "recall" &&
            definition.automation!=SkillAutomation::RecastReturn) continue;
        if (Config::GetHeroSkillSettings(heroId, id, definition.defaultSettings).enabled) return true;
    }
    return false;
}

SkillConditions::ObservationNeeds HeroSkillObservationNeeds()
{
    SkillConditions::ObservationNeeds needs{};
    needs.localHero = TargetingDetail::SnapshotLocalEntity().HeroID;
    for (const auto& definition : AllHeroSkillDefinitions()) {
        if (!IsHeroSkillDefinitionActiveForRuntime(definition, needs.localHero)) continue;
        const auto settings = Config::GetHeroSkillSettings(needs.localHero, definition.skillId, definition.defaultSettings);
        if (!settings.enabled) continue;
        needs.heroSignals |= definition.automation==SkillAutomation::MercyBeam ||
            definition.automation==SkillAutomation::LucioSong ||
            (definition.automation==SkillAutomation::ProjectileDefense && definition.heroId==eHero::HERO_DVA);
        needs.localSkills |= SkillControls(definition, HeroSkillControls::TrajectoryAction) || settings.cooldownGuard || SkillControls(definition, HeroSkillControls::PausePolicy) ||
            (SkillControls(definition, HeroSkillControls::PunchAssist) && settings.punchStateSource == Config::kPunchStateInferred) ||
            definition.automation==SkillAutomation::RecastReturn || definition.automation==SkillAutomation::GenjiBlade ||
            definition.automation==SkillAutomation::RecentDamageDeflect || definition.automation==SkillAutomation::HealthSurvival;
        const std::string id = definition.skillId;
        needs.enemyThreats |= settings.threatTriggerEnabled && (id == "wraith-form" || id == "recall" || id == "dancing-blaze");
        needs.enemyThreats |= definition.automation==SkillAutomation::NormalInterrupt && settings.normalThreatMask!=0;
    }
    // Sojourn's secondary shot consumes the rail resource observed from the
    // local skill scalar list. It is a local read, independent of hero-skill
    // automation settings.
    if (needs.localHero == eHero::HERO_SOJOURN) needs.heroSignals = true;
    return needs;
}

bool HeroSkillNeedsProjectileObservations(uint64_t localHero)
{
    for (const auto& definition : AllHeroSkillDefinitions()) {
        if (definition.heroId!=localHero || definition.automation!=SkillAutomation::ProjectileDefense) continue;
        const auto settings=Config::GetHeroSkillSettings(localHero,definition.skillId,definition.defaultSettings);
        if (settings.enabled && settings.projectileThreatEnabled && settings.projectileThreatMask) return true;
    }
    return false;
}

namespace {

AimFirePhase::Phase ResolveAsheComboTrackingPhase(
    const SequenceTimeline& timeline, Clock::time_point now = Clock::now())
{
    AimFirePhase::Phase phase;
    // Horizontal motion is wholly owned by the selected behavior. Only the
    // explicitly retained vertical hold is layered over it; old recovery and
    // pre-shot boost fields cannot silently alter the KOI sequence.
    if (timeline.lastShotStarted != Clock::time_point{} &&
        now - timeline.lastShotStarted < std::chrono::milliseconds(AsheCombo::kPostShotPitchPauseMs)) {
        phase.paused = true;
        phase.pitchScale = 0.0f;
    }
    return phase;
}

void RunAsheInputSequence(const std::string& skillId, int key,
                         const Config::HeroSkillTrackingParams& trackingParams,
                         bool prediction, bool ammoGuardEnabled, int ammoGuardReserve)
{
    auto& runtime = g_sequences[skillId];
    const auto activation = SampleAsheActivation(key, true);
    const bool held = activation.down;
    if (runtime.workerCompletion)
        runtime.workerCompletion->activationHeld.store(held, std::memory_order_release);

    if ((runtime.active && runtime.activationKey != key) ||
        Config::Menu.load(std::memory_order_acquire) ||
        !SkillLogicalOutputAllowed() || !RuntimeWorkersRunning()) {
        if (runtime.active || !runtime.rearmBlockedUntilRelease)
            CancelSequenceAndBlockUntilRelease(skillId, runtime, "hard_runtime_pause");
        return;
    }
    if (!activation.available) {
        if (runtime.active || !runtime.rearmBlockedUntilRelease)
            CancelSequenceAndBlockUntilRelease(skillId, runtime, "activation_unavailable");
        return;
    }
    if (runtime.active && runtime.workerCompletion) {
        const auto reason = runtime.workerCompletion->reason.load(std::memory_order_acquire);
        if (reason != SequenceWorkerExitReason::Running) {
            if (HeroSkillDetail::SequenceWorkerExitRequiresRelease(reason))
                CancelSequenceAndBlockUntilRelease(skillId, runtime, SequenceWorkerExitReasonName(reason));
            else CancelSequence(skillId, runtime, SequenceWorkerExitReasonName(reason));
            return;
        }
    }
    if (!HeroSkillDetail::AdvanceSequenceRearmGate(runtime.rearmBlockedUntilRelease, held)) return;
    if (!runtime.active) {
        if (!held) return;
        const auto output = CurrentOutputRuntimeState();
        if (!HeroSkillDetail::SequenceWorkerRuntimeMatches(
                output.backendGeneration, output.backendGeneration, output.outputGateOpen)) {
            CancelSequenceAndBlockUntilRelease(skillId, runtime, "runtime_unavailable");
            return;
        }
        runtime.active = true;
        runtime.activationKey = key;
        g_anyInputSequenceActive.store(true, std::memory_order_release);
        SyncSkillGlobalAimPreemptLease(true);
        TimedOutputScheduler().CancelSource(OutputOwnerSource::GlobalAim);
        TimedOutputScheduler().CancelSource(OutputOwnerSource::Trigger);
        runtime.executorState.Reset();
        MarkActionExecuted(skillId);
        runtime.workerCompletion = std::make_shared<SequenceWorkerCompletion>();
        runtime.workerCompletion->activationHeld.store(held, std::memory_order_release);
        runtime.worker = std::jthread(RunAsheComboWorker, skillId, key, ammoGuardEnabled,
            ammoGuardReserve, output.backendGeneration, runtime.workerCompletion);
    }

    // A soft release keeps the committed action/wait alive, while aim follows
    // the physical activation key immediately. The worker decides reset only
    // at KOI's original checkpoints. All outer CancelSkill paths stay hard.
    if (!held) {
        if (runtime.aimTarget[0]) {
            runtime.executorState.Reset();
            runtime.aimTarget = {};
        }
        return;
    }
    const auto timeline = runtime.workerCompletion->Snapshot();
    if (timeline.stepStarted == Clock::time_point{}) return;
    RunTrackingOverlayTick(skillId, runtime, trackingParams, prediction,
        ResolveAsheComboTrackingPhase(timeline));
    UpdateSequenceHitTiming(skillId, runtime);
}

} // namespace

void RunInputSequence(const std::string& skillId,
                      const std::vector<Config::HeroSkillSequenceStep>& steps,
                      int key,
                      const Config::HeroSkillTrackingParams& trackingParams,
                      bool prediction,
                      const Config::HeroSkillSettings& phaseSettings,
                      bool ammoGuardEnabled,
                      int ammoGuardReserve)
{
    if (UsesAsheAmmoBudgetFallback(skillId)) {
        RunAsheInputSequence(skillId, key, trackingParams, prediction,
            ammoGuardEnabled, ammoGuardReserve);
        return;
    }
    SequenceRuntime& runtime = g_sequences[skillId];
    const bool held = IsActivationKeyHeld(key);
    const bool useWorker = UseSequenceWorker();

    if (useWorker && runtime.active && runtime.workerCompletion) {
        const SequenceWorkerExitReason exitReason =
            runtime.workerCompletion->reason.load(std::memory_order_acquire);
        if (exitReason != SequenceWorkerExitReason::Running) {
            const char* reason = SequenceWorkerExitReasonName(exitReason);
            if (HeroSkillDetail::SequenceWorkerExitRequiresRelease(exitReason)) {
                CancelSequenceAndBlockUntilRelease(skillId, runtime, reason);
            } else {
                CancelSequence(skillId, runtime, reason);
            }
            return;
        }
    }

    const bool wasRearmBlocked = runtime.rearmBlockedUntilRelease;
    if (!HeroSkillDetail::AdvanceSequenceRearmGate(
            runtime.rearmBlockedUntilRelease, held)) {
        if (wasRearmBlocked && !runtime.rearmBlockedUntilRelease) {
            Diagnostics::Info(
                "Hero skill sequence rearmed after activation release. skill=%s",
                skillId.c_str());
        }
        return;
    }

    if (!held || steps.empty()) {
        if (runtime.active)
            CancelSequence(skillId, runtime, held ? "empty_steps" : "activation_released");
        return;
    }

    if (!runtime.active) {
        runtime.active = true;
        runtime.stepIndex = 0;
        runtime.currentMask = 0;
        runtime.stepStarted = Clock::now();
        runtime.effectiveDurationMs = PickSequenceDurationMs(steps.front());
        g_anyInputSequenceActive.store(true, std::memory_order_release);
        SyncSkillGlobalAimPreemptLease(true);
        TimedOutputScheduler().CancelSource(OutputOwnerSource::GlobalAim);
        TimedOutputScheduler().CancelSource(OutputOwnerSource::Trigger);
        runtime.executorState.Reset();
        MarkActionExecuted(skillId);

        if (useWorker) {
            const OutputRuntimeState workerRuntime =
                CurrentOutputRuntimeState();
            if (!HeroSkillDetail::SequenceWorkerRuntimeMatches(
                    workerRuntime.backendGeneration,
                    workerRuntime.backendGeneration,
                    workerRuntime.outputGateOpen)) {
                CancelSequenceAndBlockUntilRelease(
                    skillId, runtime, "runtime_unavailable");
                return;
            }
            runtime.workerCompletion = std::make_shared<SequenceWorkerCompletion>();
            runtime.worker = std::jthread(RunSequenceWorker,
                skillId,
                std::vector<Config::HeroSkillSequenceStep>(steps.begin(), steps.end()),
                ammoGuardEnabled,
                ammoGuardReserve,
                workerRuntime.backendGeneration,
                runtime.workerCompletion);
        } else {
            if (ConsumeSequenceAmmoBudgetForStep(
                    skillId, runtime.currentMask, steps.front().buttonMask, ammoGuardEnabled, ammoGuardReserve)) {
                CancelSequenceAndBlockUntilRelease(
                    skillId, runtime, "ammo_guard_budget");
                return;
            }
            const int previousMask = runtime.currentMask;
            if (!EnterSequenceStep(skillId, runtime.currentMask, steps.front())) {
                CancelSequenceAndBlockUntilRelease(
                    skillId, runtime, "output_failed");
                return;
            }
            if (SequenceShotEdge(previousMask, steps.front().buttonMask))
                runtime.lastShotStarted = runtime.stepStarted;
        }

        Diagnostics::Info("Hero skill sequence started. skill=%s steps=%zu activationKey=%d",
            skillId.c_str(), steps.size(), key);

        if (SequenceDiagnosticsEnabled() && !useWorker) {
            const Config::HeroSkillSequenceStep& step = steps.front();
            Diagnostics::Aim("sequence.step skill=%s step=%zu mask=0x%02X durationMs=%d baseMs=%d scale=%.3f jitterMs=%d",
                skillId.c_str(),
                runtime.stepIndex + 1,
                step.buttonMask,
                runtime.effectiveDurationMs,
                step.durationMs,
                step.speedScale,
                step.jitterMs);
        }
    } else if (!useWorker) {
        if (runtime.stepIndex >= steps.size()) {
            runtime.stepIndex = 0;
            runtime.stepStarted = Clock::now();
            runtime.effectiveDurationMs = PickSequenceDurationMs(steps.front());
            if (ConsumeSequenceAmmoBudgetForStep(
                    skillId, runtime.currentMask, steps.front().buttonMask, ammoGuardEnabled, ammoGuardReserve)) {
                CancelSequenceAndBlockUntilRelease(
                    skillId, runtime, "ammo_guard_budget");
                return;
            }
            const int previousMask = runtime.currentMask;
            if (!EnterSequenceStep(skillId, runtime.currentMask, steps.front())) {
                CancelSequenceAndBlockUntilRelease(
                    skillId, runtime, "output_failed");
                return;
            }
            if (SequenceShotEdge(previousMask, steps.front().buttonMask))
                runtime.lastShotStarted = runtime.stepStarted;
        }

        const Clock::time_point now = Clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - runtime.stepStarted);
        if (elapsed.count() >= runtime.effectiveDurationMs) {
            runtime.stepIndex = (runtime.stepIndex + 1) % steps.size();
            const Config::HeroSkillSequenceStep& nextStep = steps[runtime.stepIndex];
            runtime.stepStarted = now;
            runtime.effectiveDurationMs = PickSequenceDurationMs(nextStep);
            if (ConsumeSequenceAmmoBudgetForStep(
                    skillId, runtime.currentMask, nextStep.buttonMask, ammoGuardEnabled, ammoGuardReserve)) {
                CancelSequenceAndBlockUntilRelease(
                    skillId, runtime, "ammo_guard_budget");
                return;
            }
            const int previousMask = runtime.currentMask;
            if (!EnterSequenceStep(skillId, runtime.currentMask, nextStep)) {
                CancelSequenceAndBlockUntilRelease(
                    skillId, runtime, "output_failed");
                return;
            }
            if (SequenceShotEdge(previousMask, nextStep.buttonMask))
                runtime.lastShotStarted = runtime.stepStarted;

            if (SequenceDiagnosticsEnabled()) {
                Diagnostics::Aim("sequence.step skill=%s step=%zu mask=0x%02X durationMs=%d baseMs=%d scale=%.3f jitterMs=%d",
                    skillId.c_str(),
                    runtime.stepIndex + 1,
                    nextStep.buttonMask,
                    runtime.effectiveDurationMs,
                    nextStep.durationMs,
                    nextStep.speedScale,
                    nextStep.jitterMs);
            }
        }
    }

    size_t phaseStepIndex = runtime.stepIndex;
    Clock::time_point phaseStepStarted = runtime.stepStarted;
    int phaseStepDurationMs = runtime.effectiveDurationMs;
    Clock::time_point phaseLastShotStarted = runtime.lastShotStarted;
    if (useWorker && runtime.workerCompletion) {
        const auto timeline = runtime.workerCompletion->Snapshot();
        phaseStepIndex = timeline.stepIndex;
        phaseStepStarted = timeline.stepStarted;
        phaseStepDurationMs = timeline.stepDurationMs;
        phaseLastShotStarted = timeline.lastShotStarted;
        // Output has not committed its first step yet; do not advance aim ahead of it.
        if (phaseStepStarted == Clock::time_point{})
            return;
    }
    if (phaseStepDurationMs <= 0 && !steps.empty())
        phaseStepDurationMs = NominalSequenceDurationMs(steps[phaseStepIndex % steps.size()]);

    const AimFirePhase::Phase trackingPhase = ResolveSequenceTrackingPhase(
        steps,
        phaseSettings,
        phaseStepIndex,
        phaseStepStarted,
        phaseStepDurationMs,
        phaseLastShotStarted);
    RunTrackingOverlayTick(skillId, runtime, trackingParams, prediction, trackingPhase);
    UpdateSequenceHitTiming(skillId, runtime);
}

HeroSkillRunState RunViewpointController(const std::string& skillId,
                                         const Config::HeroSkillSettings& params)
{
    ViewpointRuntime& runtime = g_viewpoints[skillId];
    const bool keyDown = IsActivationKeyHeld(params.key);

    if (!RuntimeWorkersRunning()) {
        CancelViewpoint(skillId, runtime, "runtime_stopped");
        runtime.prevKeyDown = keyDown;
        return HeroSkillRunState::Cancelled;
    }

    const bool active = runtime.phase == ViewpointPhase::PitchDown ||
        runtime.phase == ViewpointPhase::PitchUp;
    if (!active && keyDown && !runtime.prevKeyDown)
        BeginViewpoint(skillId, runtime, params);

    runtime.prevKeyDown = keyDown;

    const Clock::time_point now = Clock::now();
    UpdateViewpointPulses(skillId, runtime, now);

    switch (runtime.phase) {
    case ViewpointPhase::Idle:
    case ViewpointPhase::Completed:
        return HeroSkillRunState::Completed;
    case ViewpointPhase::Cancelled:
        return HeroSkillRunState::Cancelled;
    case ViewpointPhase::PitchDown: {
        const float dt = DeltaSeconds(runtime, now);
        const float targetPitch = ClampViewPitchTarget(
            std::clamp(params.pitchDownTargetAngle, 0.0f, 180.0f) * kDegToRad);
        LogViewpointTick(skillId, runtime, targetPitch, runtime.initialAngles.Y, runtime.pitchDownSpeedDeg, dt, now);
        const bool pitchDone = MovePitchToward(targetPitch, runtime.pitchDownSpeedDeg, dt);

        Vector3 current{};
        const bool haveCurrent = TryReadCurrentViewAngles(current);
        const bool nearFloor = haveCurrent && current.X >= kViewpointFloorReadyPitchRad;
        if (nearFloor) {
            if (runtime.floorReadyStarted.time_since_epoch().count() == 0)
                runtime.floorReadyStarted = now;
        } else {
            runtime.floorReadyStarted = {};
        }

        const bool floorSettled = nearFloor && now - runtime.floorReadyStarted >= kViewpointFloorSettle;
        if (pitchDone || floorSettled) {
            Diagnostics::Info("Hero skill viewpoint pitch down reached. skill=%s targetPitch=%.2f currentPitch=%.2f settled=%d",
                skillId.c_str(),
                targetPitch * kRadToDeg,
                haveCurrent ? current.X * kRadToDeg : 0.0f,
                floorSettled ? 1 : 0);
            if (!BeginSecondaryPulse(skillId, runtime, now)) {
                CancelViewpoint(skillId, runtime, "secondary_output_failed");
                return HeroSkillRunState::Cancelled;
            }
            runtime.phase = ViewpointPhase::PitchUp;
            runtime.phaseStarted = now;
            runtime.lastTick = runtime.phaseStarted;
            runtime.lastDebugLog = {};
            runtime.floorReadyStarted = {};
        }
        break;
    }
    case ViewpointPhase::PitchUp: {
        const float dt = DeltaSeconds(runtime, now);
        const float downTargetPitch = ClampViewPitchTarget(
            std::clamp(params.pitchDownTargetAngle, 0.0f, 180.0f) * kDegToRad);
        if (!runtime.fired) {
            LogViewpointTick(skillId, runtime, downTargetPitch, runtime.initialAngles.Y, runtime.pitchDownSpeedDeg, dt, now);
            MovePitchToward(downTargetPitch, runtime.pitchDownSpeedDeg, dt);
            break;
        }

        const int fireDelayMs = std::clamp(params.fireDelayMs, 0, 100);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - runtime.fireDelayStarted);
        if (!runtime.jumped && elapsed.count() < fireDelayMs) {
            LogViewpointTick(skillId, runtime, downTargetPitch, runtime.initialAngles.Y, runtime.pitchDownSpeedDeg, dt, now);
            MovePitchToward(downTargetPitch, runtime.pitchDownSpeedDeg, dt);
            break;
        }

        if (!runtime.jumped) {
            Vector3 verifiedAngles{};
            if (TryReadCurrentViewAngles(verifiedAngles)) {
                if (runtime.jumpVk > 0 && !BeginKeyboardPulse(skillId, runtime, runtime.jumpVk, now)) {
                    Diagnostics::Warn("Hero skill keyboard pulse failed. skill=%s vk=%d",
                        skillId.c_str(), runtime.jumpVk);
                    CancelViewpoint(skillId, runtime, "jump_output_failed");
                    return HeroSkillRunState::Cancelled;
                }
                runtime.jumped = true;
                Diagnostics::Info("Hero skill viewpoint jump gate passed. skill=%s pitch=%.2f yaw=%.2f elapsedMs=%lld",
                    skillId.c_str(),
                    verifiedAngles.X * kRadToDeg,
                    verifiedAngles.Y * kRadToDeg,
                    static_cast<long long>(elapsed.count()));
            }
            break;
        }

        LogViewpointTick(skillId, runtime, runtime.pitchUpTargetAngle, runtime.initialAngles.Y, runtime.pitchUpSpeedDeg, dt, now);
        const auto returnElapsed = now - runtime.phaseStarted;
        const bool returnTimedOut = returnElapsed >= kViewpointReturnTimeout;
        bool pitchDone = IsPitchWithin(runtime.pitchUpTargetAngle, kViewpointReturnDoneEpsilonRad);
        if (!pitchDone && !returnTimedOut)
            pitchDone = MovePitchToward(runtime.pitchUpTargetAngle, runtime.pitchUpSpeedDeg, dt);

        bool yawDone = IsYawWithin(runtime.initialAngles.Y, kViewpointYawReturnEpsilonRad);
        if (pitchDone && !yawDone && !returnTimedOut &&
            returnElapsed < kViewpointYawRestoreBudget) {
            yawDone = MoveYawToward(runtime.initialAngles.Y, runtime.pitchUpSpeedDeg, dt);
        }

        if (runtime.jumped && !runtime.jumpDown &&
            (returnTimedOut || (pitchDone && (yawDone || returnElapsed >= kViewpointYawRestoreBudget)))) {
            runtime.phase = ViewpointPhase::Completed;
            RefreshAnyInputSequenceActive();
            Diagnostics::Info("Hero skill viewpoint completed. skill=%s timeout=%d pitchDone=%d yawDone=%d",
                skillId.c_str(),
                returnTimedOut ? 1 : 0,
                pitchDone ? 1 : 0,
                yawDone ? 1 : 0);
            return HeroSkillRunState::Completed;
        }
        break;
    }
    default:
        break;
    }

    return HeroSkillRunState::InProgress;
}

namespace {

void CancelActiveSkillStateLocked()
{
    CancelSignalActions();
    UpdateMeleeMemoryPulse(false);
    UpdateOwnedSkillMemoryPulse(false);
    CancelGenjiBlade();
    CancelTracerBlinkTurn(true);
    g_lastGenjiDashTry = 0;
    for(auto& [key,state]:g_superJumps)CancelSuperJump(key,state);
    g_superJumps.clear();g_returnWindow={};
    g_automaticAimWindows.clear();g_automaticOwnsAim.store(false,std::memory_order_release);
    CancelRocketPunch();
    g_anyInputSequenceActivationHeld.store(false, std::memory_order_release);

    for (auto& item : g_sequences)
        CancelSequence(item.first, item.second, "cancel_all");

    for (auto& item : g_genjiCombos) {
        if (item.second.active || item.second.rightDown ||
            item.second.shiftDown || item.second.meleeDown) {
            FinishGenjiCombo(item.first, item.second, "cancel_all", false);
        }
    }

    for (auto& item : g_viewpoints)
        CancelViewpoint(item.first, item.second, "cancel_all");

    // Hero cancellation must not disturb independent global aim, trigger or
    // one-shot GameAction owners that share the scheduler.
    TimedOutputScheduler().CancelSource(OutputOwnerSource::HeroTimedAction);
    TimedOutputScheduler().CancelSource(OutputOwnerSource::ZaryaPulse);
    TimedOutputScheduler().CancelSource(OutputOwnerSource::Sequence);
    TimedOutputScheduler().CancelSource(OutputOwnerSource::Viewpoint);
    TimedOutputScheduler().CancelSource(OutputOwnerSource::GenjiCombo);
    g_lastActionExecutions.clear();
    g_lastOutputActions.clear();
    g_confirmedOutputActions.clear();
    g_skillOutputVks.clear();
    g_pendingSkillCasts.clear();
    g_projectileOwnsAim.store(false,std::memory_order_release);
    g_defensiveThreats.clear();
    g_recentDamage.Reset();
    g_zaryaAmmoProbes.clear();
    g_skillAimSessions.clear();
    g_skillAimMotions.clear();
    RefreshAnyInputSequenceActive();
    SyncSkillGlobalAimPreemptLease(false, /*clearTrailingHold=*/true);
}

} // namespace

void CancelActiveSkill()
{
    std::lock_guard<std::mutex> lock(g_heroSkillRuntimeMutex);
    CancelActiveSkillStateLocked();
}

void ProcessHeroSkills()
{
    OW::Config::ScopedConfigRead configRead;
    OW::ScopedConsumptionFrame consumptionFrame;
    // A backend transaction closes the controller gate, then waits here before
    // cancelling scheduler state. This keeps one hero tick from moving on the
    // old backend and scheduling its action on the replacement generation.
    std::lock_guard<std::mutex> producerTransitionLock(
        RuntimeOutputProducerTransitionMutex());
    std::lock_guard<std::mutex> lock(g_heroSkillRuntimeMutex);

    const OutputRuntimeState outputRuntime =
        CurrentOutputRuntimeState();
    // The game action word does not require a device connection. It still obeys
    // the same session, host interaction, menu, calibration and dry-run gates.
    const bool logicalOutputAllowed = SkillLogicalOutputAllowed();
    UpdateOwnedSkillMemoryPulse(logicalOutputAllowed && RuntimeWorkersRunning() &&
        ProcessConnection::IsConnected());
    const bool generationChanged =
        g_lastTimedOutputGeneration != 0 &&
        outputRuntime.backendGeneration != g_lastTimedOutputGeneration;
    const bool outputGateClosed =
        g_lastTimedOutputGateOpen && !outputRuntime.outputGateOpen;

    // Quiesce independent producers before SynchronizeRuntime is allowed to
    // resume a paused scheduler on a new generation. The worker also carries
    // its own expected-generation barrier; this ordering is not its only
    // protection.
    if (generationChanged || outputGateClosed)
        CancelActiveSkillStateLocked();

    const bool outputReady =
        TimedOutputScheduler().SynchronizeRuntime(outputRuntime);
    g_lastTimedOutputGeneration = outputRuntime.backendGeneration;
    g_lastTimedOutputGateOpen = outputRuntime.outputGateOpen;

    if (!RuntimeWorkersRunning() || !ProcessConnection::IsConnected() || !logicalOutputAllowed) {
        CancelActiveSkillStateLocked();
        (void)RetryPendingPhysicalMouseMaskLeases();
        return;
    }

    const c_entity localSnapshot = TargetingDetail::SnapshotLocalEntity();
    const uint64_t heroId = localSnapshot.HeroID;
    if(!localSnapshot.HasUsableBody(GetTickCount(),EntitySceneGeneration()) ||
       !std::isfinite(localSnapshot.PlayerHealth) || localSnapshot.PlayerHealth <= 0) {
        CancelActiveSkillStateLocked();
        (void)RetryPendingPhysicalMouseMaskLeases();
        return;
    }
    const auto bodyIdentity = SkillBodyIdentity(localSnapshot);
    if (bodyIdentity != g_lastSkillBody) {
        // A hero/body/scene switch is an ownership boundary for all producers.
        // Stop the old hero's independent sequence worker first; otherwise it
        // can reacquire output in the gap after a global CancelAll.
        CancelActiveSkillStateLocked();
        TimedOutputScheduler().CancelAllAndJoin(
            OutputActionCancelReason::RuntimeChanged);
        g_lastSkillBody = bodyIdentity;
    }

    // Retry only after invalid producers have been cancelled. This prevents a
    // pending positive mask from being rebuilt for a disconnected or old hero;
    // generation changes clear stale leases without touching the new backend.
    (void)RetryPendingPhysicalMouseMaskLeases();

    if (heroId == 0) {
        g_anyInputSequenceActivationHeld.store(false, std::memory_order_release);
        SyncSkillGlobalAimPreemptLease(false);
        return;
    }

    ObservePendingSkillCasts(localSnapshot);
    if (heroId == eHero::HERO_GENJI)
        g_recentDamage.Observe(localSnapshot.PlayerHealth, localSnapshot.PlayerHealthMax,
            localSnapshot.health_sample_tick_ms, GetTickCount());
    bool processedAnyForHero = false;
    bool anySequenceActivationHeld = false;
    g_automaticOwnsAim.store(SignalAimHeld(),std::memory_order_release);
    ObserveDefensiveThreats();
    ObserveProjectileThreats(localSnapshot);
    if(heroId==eHero::HERO_MIZUKI) {
        const auto tick=localSnapshot.skill_active_tick_ms[0];
        const auto age=uint32_t(GetTickCount()-tick);
        g_returnWindow.Observe(tick && age<=250,localSnapshot.skill1act,GetTickCount64()-age);
    }
    const unsigned pause = HeroStatePauseMask(localSnapshot);
    // Memory melee does not require a Box keyboard or a connected device backend.
    ProcessAutoMeleeMemory(localSnapshot, pause);
    if (!outputReady)
        g_anyInputSequenceActivationHeld.store(false, std::memory_order_release);
    if (pause & SkillConditions::Aim) {
        SyncSkillGlobalAimPreemptLease(true);
        TimedOutputScheduler().CancelSource(OutputOwnerSource::GlobalAim);
    }
    if (pause & SkillConditions::Trigger) TimedOutputScheduler().CancelSource(OutputOwnerSource::Trigger);
    for (const auto& definition : AllHeroSkillDefinitions()) {
        if (definition.automation != SkillAutomation::GenjiBlade || definition.heroId != heroId) continue;
        if (!outputReady) { CancelGenjiBlade(); continue; }
        const auto settings = Config::GetHeroSkillSettings(heroId,definition.skillId,definition.defaultSettings);
        if (!settings.enabled || (pause & SkillConditions::Skills) || !HasFreshViewMatrices() || Config::aimDryRun)
            CancelGenjiBlade();
        else EvaluateGenjiBlade(RuntimeSkillKey(heroId,definition.skillId),settings,localSnapshot);
    }
    for (const HeroSkillDefinition& definition : AllHeroSkillDefinitions()) {
        if (!IsHeroSkillDefinitionActiveForRuntime(definition, heroId))
            continue;

        // Keyboard actions can use the game action word without a Box backend.
        // Mouse aim/sequence producers still require the normal output gate.
        if (!outputReady && MemoryMaskForInputAction(definition.inputAction) == 0)
            continue;

        processedAnyForHero = true;
        if (IsAutoMeleeDefinition(definition)) continue; // Already processed by the memory route.
        if (definition.automation == SkillAutomation::GenjiBlade) continue;
        const std::string skillKey = RuntimeSkillKey(heroId, definition.skillId);
        Config::HeroSkillSettings settings = Config::GetHeroSkillSettings(
            heroId,
            definition.skillId ? definition.skillId : "",
            definition.defaultSettings);

        const bool aimedProjectile = SkillControls(definition, HeroSkillControls::TrackingOverlay) &&
            SkillControls(definition, HeroSkillControls::TrajectoryAction) &&
            !SkillControls(definition, HeroSkillControls::SequenceSteps) &&
            !SkillControls(definition, HeroSkillControls::ComboAction) && definition.automation==SkillAutomation::None;
        // Observe release even while a cooldown prevents execution.
        if (aimedProjectile) {
            const auto input = SampleActivationKeyPhysicalPreferred(settings.key);
            if (!input.available) g_skillAimSessions[skillKey].Block();
            else if (!input.down) g_skillAimSessions[skillKey].Advance(false, GetTickCount64(), 0, settings.maxAimTimeMs);
        }

        if (SkillControls(definition, HeroSkillControls::PausePolicy)) continue;
        if (g_genjiBladeOwnsAim.load(std::memory_order_acquire)) {
            CancelSkill(skillKey,true);
            continue;
        }

        if ((pause & SkillConditions::Skills) && !SkillControls(definition, HeroSkillControls::PunchAssist)) {
            CancelSkill(skillKey, true);
            continue;
        }

        if (!settings.enabled) {
            CancelSkill(skillKey, true);
            continue;
        }

        using MappedAction=V2::HeroSettings::Action;
        const auto mappedAction=[&] {
            switch(definition.inputAction) {
            case HeroSkillInputAction::PrimaryFire:return MappedAction::Primary;
            case HeroSkillInputAction::SecondaryFire:return MappedAction::Secondary;
            case HeroSkillInputAction::Ability1:return MappedAction::Ability1;
            case HeroSkillInputAction::Ability2:return MappedAction::Ability2;
            case HeroSkillInputAction::Ability3:return MappedAction::Ability3;
            case HeroSkillInputAction::Ultimate:return MappedAction::Ultimate;
            case HeroSkillInputAction::Jump:return MappedAction::Jump;
            case HeroSkillInputAction::Crouch:return MappedAction::Crouch;
            case HeroSkillInputAction::QuickMelee:return MappedAction::Melee;
            default:return MappedAction::Primary;
            }
        }();
        settings.runtimeOutputVk=V2::HeroSettings::Key(heroId,mappedAction);
        g_skillOutputVks[skillKey]=settings.runtimeOutputVk;
        settings.runtimeJumpVk=V2::HeroSettings::Key(heroId,MappedAction::Jump);

        if (definition.automation==SkillAutomation::MercyBeam) {
            EvaluateMercyBeam(skillKey,settings,localSnapshot);continue;
        }
        if (definition.automation==SkillAutomation::LucioSong) {
            EvaluateLucioSong(skillKey,definition,settings,localSnapshot);continue;
        }

        if(g_specialOwnsAim.load(std::memory_order_acquire) && definition.automation!=SkillAutomation::EmreJump) {
            CancelSkill(skillKey,true);continue;
        }
        if(definition.automation==SkillAutomation::RecastReturn) {
            EvaluateReturn(skillKey,settings,localSnapshot);continue;
        }
        if(definition.automation==SkillAutomation::EmreJump) {
            EvaluateSuperJump(skillKey,definition,settings,localSnapshot);continue;
        }
        if(definition.automation==SkillAutomation::TracerBlinkTurn) {
            EvaluateTracerBlinkTurn(skillKey,settings,localSnapshot);continue;
        }

        if (definition.inputAction == HeroSkillInputAction::Ultimate &&
            !FreshLocalActionReady(definition, localSnapshot)) {
            CancelSkill(skillKey, false);
            continue;
        }

        if (IsZaryaReloadAmmoProbeDefinition(definition)) {
            UpdateZaryaAmmoProbe(skillKey, settings, localSnapshot);
            continue;
        }

        if (SkillControls(definition, HeroSkillControls::PunchAssist)) {
            EvaluateRocketPunch(skillKey, settings, localSnapshot);
            continue;
        }

        const bool sequenceSkill = SkillControls(definition, HeroSkillControls::SequenceSteps);
        const bool genjiComboSkill = IsGenjiDashComboDefinition(definition);
        const bool sequenceActive = sequenceSkill && IsSequenceActive(skillKey);
        const bool genjiComboActive = genjiComboSkill && IsGenjiComboActive(skillKey);
        const bool asheSequence = sequenceSkill && UsesAsheAmmoBudgetFallback(skillKey);
        const bool sequenceActivationHeld = sequenceSkill &&
            (asheSequence ? SampleAsheActivation(settings.key).down : IsActivationKeyHeld(settings.key));
        if (sequenceActivationHeld) {
            anySequenceActivationHeld = true;
            // Publish immediately on the press edge; defer clearing until the
            // whole hero pass confirms that no enabled sequence hotkey is held.
            g_anyInputSequenceActivationHeld.store(true, std::memory_order_release);
        }
        if (sequenceSkill && !asheSequence)
            UpdateSequenceAmmoBudgetReloadState(skillKey, localSnapshot, settings.ammoGuardReserve);
        if (sequenceActive && asheSequence) {
            bool reloading = Config::reloading;
            (void)ReadLocalReloadingFast(localSnapshot, reloading);
            if (reloading || AimbotDetail::IsInputVkDown(
                    V2::HeroSettings::Key(heroId,V2::HeroSettings::Action::Reload))) {
                CancelSequenceAndBlockUntilRelease(skillKey, g_sequences[skillKey], "reload_interrupted");
                continue;
            }
        }
        if (sequenceSkill && !asheSequence && !sequenceActive &&
            AimbotDetail::IsInputVkDown(V2::HeroSettings::Key(heroId,V2::HeroSettings::Action::Reload)))
            ResetSequenceAmmoBudget(skillKey);

        if (!sequenceActive && !genjiComboActive &&
            IsInRechargeInterval(definition, settings, localSnapshot)) {
            CancelSkill(skillKey, false);
            if (aimedProjectile && IsActivationKeyHeld(settings.key)) g_skillAimSessions[skillKey].Block();
            if (ShouldLogSkillGuard(skillKey)) {
                bool logReloading = false;
                (void)ReadLocalReloadingFast(localSnapshot, logReloading);
                Diagnostics::Aim("skill.cooldown_guard block skill=%s input=%d reloading=%d skillcd1=%.3f skillcd2=%.3f ultimate=%.1f",
                    skillKey.c_str(),
                    static_cast<int>(definition.inputAction),
                    logReloading ? 1 : 0,
                    localSnapshot.skillcd1,
                    localSnapshot.skillcd2,
                    localSnapshot.ultimate);
            }
            continue;
        }

        if (!sequenceActive && !genjiComboActive &&
            IsManualCooldownActive(skillKey, settings)) {
            g_automaticAimWindows.erase(skillKey);
            if (aimedProjectile && IsActivationKeyHeld(settings.key)) g_skillAimSessions[skillKey].Block();
            if (ShouldLogSkillGuard(skillKey)) {
                Diagnostics::Aim("skill.manual_cooldown block skill=%s cooldown=%.3f",
                    skillKey.c_str(),
                    settings.cooldown);
            }
            continue;
        }

        const auto sharedCast = g_confirmedOutputActions.find(settings.runtimeOutputVk);
        if (!sequenceActive && !genjiComboActive && sharedCast != g_confirmedOutputActions.end() &&
            Clock::now() - sharedCast->second < std::chrono::duration<float>(settings.cooldown)) {
            g_automaticAimWindows.erase(skillKey);
            if (aimedProjectile && IsActivationKeyHeld(settings.key)) g_skillAimSessions[skillKey].Block();
            continue;
        }

        if (IsAmmoGuardBlocking(skillKey, settings, localSnapshot)) {
            CancelSkill(skillKey, false);
            if (aimedProjectile) g_skillAimSessions[skillKey].Block();
            continue;
        }

        if(definition.automation!=SkillAutomation::None) {
            if (definition.automation==SkillAutomation::ProjectileDefense) {
                EvaluateProjectileDefense(skillKey,definition,settings,localSnapshot);continue;
            }
            if (definition.automation == SkillAutomation::HealthSurvival) {
                EvaluateSurvivalAction(skillKey, definition, settings, localSnapshot);
                continue;
            }
            if (definition.automation == SkillAutomation::RecentDamageDeflect) {
                EvaluateRecentDamageDeflect(skillKey, definition, settings, localSnapshot);
                continue;
            }
            EvaluateAutomaticAim(skillKey,definition,settings);continue;
        }

        if (genjiComboSkill) {
            EvaluateGenjiDashComboAction(skillKey, settings);
            continue;
        }

        if (sequenceSkill) {
            RunInputSequence(skillKey,
                             settings.sequenceSteps,
                             settings.key,
                             settings.tracking,
                             true,
                             settings,
                             settings.ammoGuard,
                             settings.ammoGuardReserve);
        }

        if (SkillControls(definition, HeroSkillControls::PitchControl) ||
            SkillControls(definition, HeroSkillControls::PhaseTiming)) {
            RunViewpointController(skillKey, settings);
        }

        if (SkillControls(definition, HeroSkillControls::GroupCondition)) {
            EvaluateGroupConditionAction(skillKey, definition, settings, localSnapshot);
            continue;
        }

        if (!IsRuntimeActionDefinition(definition))
            continue;

        if (SkillControls(definition, HeroSkillControls::DefensiveAction)) {
            EvaluateDefensiveResponseAction(skillKey, definition, settings, localSnapshot);
        } else if (SkillControls(definition, HeroSkillControls::HealthThreshold) ||
                   SkillControls(definition, HeroSkillControls::HealthAbsolute)) {
            EvaluateHealthThresholdAction(skillKey, definition, settings, localSnapshot);
        } else {
            EvaluateTrajectoryAction(skillKey, definition, settings, GetTrajectoryParams(definition));
        }
    }

    g_projectileOwnsAim.store(!g_pendingSkillCasts.empty() ||
        std::any_of(g_skillAimSessions.begin(),g_skillAimSessions.end(),
            [](const auto& item){return item.second.active;}),std::memory_order_release);
    if (!processedAnyForHero)
        CancelActiveSkillStateLocked();

    g_anyInputSequenceActivationHeld.store(
        processedAnyForHero && anySequenceActivationHeld,
        std::memory_order_release);
    SyncSkillGlobalAimPreemptLease(
        ShouldBlockForActiveSequence(ExecutionSource::GlobalAim));
}

#ifdef UNLEASHED_SELF_TESTS
// Seeds real ownership and calls real cancellation consumers; the caller selects Mock.
#include "SkillModeScopeSelfTest.inl"

bool RunHeroSkillRuntimeStopSelfTest()
{
    const std::string key = "f01b-stop";
    auto seed = [&] {
        auto& runtime = g_viewpoints[key];
        runtime = ViewpointRuntime{};
        runtime.phase = ViewpointPhase::PitchDown;
        runtime.secondaryDown = true;
        runtime.jumpDown = true;
        runtime.jumpVk = VK_SPACE;
        return SetViewpointOutputs(key, runtime) &&
            V2::Output::SnapshotMock().outputMouseButtons != 0 &&
            V2::Output::SnapshotMock().outputKeyboardKeys != 0;
    };
    auto released = [&] {
        const auto& runtime = g_viewpoints[key];
        const auto output = V2::Output::SnapshotMock();
        return runtime.phase == ViewpointPhase::Cancelled &&
            !runtime.secondaryDown && !runtime.jumpDown &&
            output.outputMouseButtons == 0 && output.outputKeyboardKeys == 0;
    };
    // Establish the current scheduler generation before seeding active ownership.
    ProcessHeroSkills();
    auto& request = g_skillAimSessions[key];
    request.Advance(false, 10, 0, 650);
    const bool acquisitionStarted = request.Advance(true, 20, 0, 650);
    MarkActionExecuted(key);
    CancelSkill(key, false);
    bool guardsPreserveState = acquisitionStarted && request.active && g_lastActionExecutions.contains(key);
    CancelSkill(key, true);
    guardsPreserveState &= !request.Advance(true, 30, 0, 650);
    bool ok = !RuntimeWorkersRunning() && seed();
    ok &= guardsPreserveState;
    // Zarya propel-jump viewpoint lifecycle: RefreshAnyInputSequenceActive must track active viewpoint
    // and clear AnyInputSequenceActive / GlobalAim+Trigger blocking on cancel or completion (no permanent lock).
    RefreshAnyInputSequenceActive();
    ok &= AnyInputSequenceActive() &&
        ShouldBlockForActiveSequence(ExecutionSource::GlobalAim) &&
        ShouldBlockForActiveSequence(ExecutionSource::Trigger);
    Config::HeroSkillSettings settings{};
    settings.key = -1;
    ok &= RunViewpointController(key, settings) == HeroSkillRunState::Cancelled && released() &&
        !AnyInputSequenceActive() &&
        !ShouldBlockForActiveSequence(ExecutionSource::GlobalAim) &&
        !ShouldBlockForActiveSequence(ExecutionSource::Trigger);
    ok &= seed();
    RefreshAnyInputSequenceActive();
    ok &= AnyInputSequenceActive();
    // Simulate Completed transition directly (mirrors RunViewpointController PitchUp completion).
    {
        auto& rt = g_viewpoints[key];
        ReleaseViewpointOutputs(key, rt);
        rt.phase = ViewpointPhase::Completed;
        RefreshAnyInputSequenceActive();
        ok &= !AnyInputSequenceActive() &&
            !ShouldBlockForActiveSequence(ExecutionSource::GlobalAim) &&
            !ShouldBlockForActiveSequence(ExecutionSource::Trigger);
    }
    ok &= seed();
    ProcessHeroSkills();
    ok &= released() && !AnyInputSequenceActive();
    const uint64_t generation = V2::Output::ActiveRuntimeSnapshot().generation;
    g_rocketPunch.generation = generation;
    g_rocketPunch.maskKey = key + ":physical_rmb_mask";
    g_rocketPunch.masked = AcquirePhysicalMouseMaskLease(g_rocketPunch.maskKey,
        OutputOwnerSource::HeroTimedAction, 0x02u, generation);
    ok &= g_rocketPunch.masked && ReleaseRocketPunchInput(key, generation);
    ok &= V2::Output::SnapshotMock().maskedButtons == 0x02u &&
        V2::Output::SnapshotMock().outputMouseButtons == 0;
    g_rocketPunchOwnsAim.store(true, std::memory_order_release);
    ok &= ShouldBlockForActiveSequence(ExecutionSource::GlobalAim) &&
        ShouldBlockForActiveSequence(ExecutionSource::Trigger);
    ProcessHeroSkills();
    ok &= V2::Output::SnapshotMock().maskedButtons == 0 &&
        !g_rocketPunchOwnsAim.load(std::memory_order_acquire);
    #include "HeroSkillAutomationSelfTest.inl"
    #include "HeroSkillSignalActionsSelfTest.inl"
    CancelActiveSkill();
    g_viewpoints.erase(key);
    return ok;
}
#endif

} // namespace OW
