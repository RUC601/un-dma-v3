#include "Game/HeroSettings.hpp"
#ifdef UNLEASHED_SELF_TESTS
#include "output/devices/mock/Backend.hpp"
#endif
#include "Game/WeaponCharge.hpp"
#include <optional>
#include "BehaviorController.hpp"
#include "Features/aim/TacticalHumanizerBridge.hpp"
#include "Features/aim/UnifiedAimExecutor.hpp"
#include "Features/aim/tactical/TacticalPolicyEngine.hpp"
#include "Features/ghost/GhostRuntime.hpp"
#include "Features/humanizer/HumanizerRuntime.hpp"
#include "Game/Overwatch.hpp"
#include "Game/entities/EntityWorkers.hpp"
#include "output/GameMemoryActions.hpp"
#include "output/MicroTickOutputPacer.hpp"

// =========================================================================
// Main aimbot thread
// =========================================================================

// ---- Aim diagnostic counters ----
static uint64_t g_trackingAttempts = 0;
static uint64_t g_trackingMoves = 0;
static uint64_t g_flickAttempts = 0;
static uint64_t g_flickFires = 0;

namespace OW {

namespace {
std::mutex g_urgentSensMutex;
std::atomic<uint64_t> g_urgentSensRequestSeq{0};
std::atomic<uint64_t> g_urgentSensCompletedSeq{0};
bool g_urgentSensManualRead = false;
bool g_urgentSensLastOk = false;
bool g_urgentSensLastManual = false;
float g_urgentSensLastValue = 0.0f;
}

uint64_t RequestUrgentGameMouseSensitivityRefresh(bool manualRead) noexcept {
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(g_urgentSensMutex);
        g_urgentSensManualRead = manualRead;
        seq = g_urgentSensRequestSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    OW::NotifyColdWorkerWake();
    return seq;
}

bool HasUrgentGameMouseSensitivityRequest() noexcept {
    return g_urgentSensRequestSeq.load(std::memory_order_acquire) >
        g_urgentSensCompletedSeq.load(std::memory_order_acquire);
}

GameSensitivityRequestStatus SnapshotGameSensitivityRequestStatus() noexcept {
    std::lock_guard<std::mutex> lock(g_urgentSensMutex);
    GameSensitivityRequestStatus out{};
    out.requestSeq = g_urgentSensRequestSeq.load(std::memory_order_acquire);
    out.completedSeq = g_urgentSensCompletedSeq.load(std::memory_order_acquire);
    out.ok = g_urgentSensLastOk;
    out.manualRead = g_urgentSensLastManual;
    out.value = g_urgentSensLastValue;
    return out;
}

bool RefreshAutoGameMouseSensitivity(bool force) {
    static std::atomic<DWORD> lastRefreshTick{0};

    const auto prev = OW::Config::ReadOutputConversionSnapshot();
    if (!prev.autoReadGameMouseSensitivity) {
        if (prev.gameMouseSensitivityAutoDetected || prev.detectedGameSensitivity != 0.0f) {
            OW::Config::SetAutoDetectedGameMouseSensitivity(0.0f, false);
        }
        return false;
    }

    const DWORD now = GetTickCount();
    const DWORD previousTick = lastRefreshTick.load(std::memory_order_acquire);
    if (!force && previousTick != 0 && static_cast<DWORD>(now - previousTick) < 1000u)
        return prev.gameMouseSensitivityAutoDetected;
    lastRefreshTick.store(now, std::memory_order_release);

    float sensitivity = 0.0f;
    uint64_t sourceObject = 0;
    if (!OW::TryReadGameMouseSensitivity(sensitivity, &sourceObject)) {
        if (prev.gameMouseSensitivityAutoDetected) {
            Diagnostics::Aim("game_sens.auto_read lost previous=%.6f manual=%.6f",
                prev.detectedGameSensitivity,
                prev.manualGameSensitivity);
        }
        OW::Config::SetAutoDetectedGameMouseSensitivity(0.0f, false);
        return false;
    }

    const bool changed =
        !prev.gameMouseSensitivityAutoDetected ||
        std::fabs(prev.detectedGameSensitivity - sensitivity) > 0.001f;
    OW::Config::SetAutoDetectedGameMouseSensitivity(sensitivity, true);
    if (changed) {
        Diagnostics::Aim("game_sens.auto_read value=%.6f object=0x%llX source=globaladmin_singleton_0x6",
            sensitivity,
            static_cast<unsigned long long>(sourceObject));
    }
    return true;
}

bool ServicePendingGameMouseSensitivityRequest() {
    uint64_t pendingSeq = 0;
    bool manualRead = false;
    {
        std::lock_guard<std::mutex> lock(g_urgentSensMutex);
        pendingSeq = g_urgentSensRequestSeq.load(std::memory_order_acquire);
        const uint64_t completedSeq = g_urgentSensCompletedSeq.load(std::memory_order_acquire);
        if (pendingSeq <= completedSeq) {
            pendingSeq = 0;
        } else {
            manualRead = g_urgentSensManualRead;
        }
    }
    if (pendingSeq == 0) {
        return RefreshAutoGameMouseSensitivity(false);
    }

    bool ok = false;
    float value = 0.0f;
    if (manualRead) {
        uint64_t sourceObject = 0;
        ok = OW::TryReadGameMouseSensitivity(value, &sourceObject);
        const auto snap = OW::Config::ReadOutputConversionSnapshot();
        if (ok) {
            if (snap.autoReadGameMouseSensitivity) {
                OW::Config::SetAutoDetectedGameMouseSensitivity(value, true);
            } else {
                OW::Config::SetManualGameMouseSensitivity(value);
                OW::Config::SetAutoDetectedGameMouseSensitivity(0.0f, false);
            }
            Diagnostics::Aim("game_sens.manual_read value=%.6f object=0x%llX autoRead=%d",
                value,
                static_cast<unsigned long long>(sourceObject),
                snap.autoReadGameMouseSensitivity ? 1 : 0);
        }
    } else {
        ok = RefreshAutoGameMouseSensitivity(true);
        value = OW::Config::ReadOutputConversionSnapshot().detectedGameSensitivity;
    }

    {
        std::lock_guard<std::mutex> lock(g_urgentSensMutex);
        g_urgentSensLastOk = ok;
        g_urgentSensLastManual = manualRead;
        g_urgentSensLastValue = value;
        g_urgentSensCompletedSeq.store(pendingSeq, std::memory_order_release);
    }
    return ok;
}

void ObserveRuntimeMicroTickEmittedPacket(int dx,
                                          int dy,
                                          std::uint64_t timestampUs,
                                          float yawCountsPerRad,
                                          float pitchCountsPerRad) noexcept {
    OW::AimBridge::OnMicroTickEmittedPacket(
        dx, dy, timestampUs, yawCountsPerRad, pitchCountsPerRad);
}

} // namespace OW

namespace AimbotDetail {
    inline thread_local RuntimeState* activeAimShotState=nullptr;
    inline bool ResetAimCharge(RuntimeState& state,bool requireSubmission=false);
    inline void CancelConfiguredAimShot(RuntimeState& state);

    inline OW::c_entity LocalEntity();
    inline bool IsAimActivationKeyDown();
    inline bool IsConfiguredActivationKeyPressedForSelection(int keySetting,
                                                             int* matchedKeySetting = nullptr);
    inline bool IsInputVkDownQuiet(int vk);
    inline bool IsSlotKeyDownQuiet(int vk);

    struct TrackingSessionIdentity {
        uint64_t slotId = 0;
        uint64_t heroId = 0;
        int slotIndex = -1;
        int aimKey = 0;
    };

    struct RuntimePresetSelection {
        OW::Config::HeroPreset preset{};
        int slotIndex = -1;
        bool matchedInput = false;
        int activationKeyOverride = -1;
        bool usedSideButtonAlias = false;
        OW::Config::AimScopeRequirement scopeRequirement =
            OW::Config::AimScopeRequirement::All;
        bool rmbHeld = false;
    };
    // The selection contains vectors; keep it outside the SEH worker's POD state.
    inline thread_local std::optional<RuntimePresetSelection> chargedAimPreset;

    inline bool UsesReleaseKeyUpExecution() {
        const auto* tuning=OW::Config::ActiveSlotBehaviorTuning();
        return tuning && tuning->releaseToFire && tuning->autoCharge &&
            tuning->releaseExecution==1 && OW::Config::UsesFlickFireControls(OW::Config::View_aimBehavior());
    }

    inline TrackingSessionIdentity CurrentTrackingSessionIdentity() {
        TrackingSessionIdentity identity{};
        identity.heroId = LocalEntity().HeroID;
        identity.aimKey = OW::Config::View_aim_key();

        const OW::Config::RuntimeDrawFovState drawFov = OW::Config::SnapshotRuntimeDrawFov();
        if (drawFov.active &&
            drawFov.slotKind == static_cast<int>(OW::Config::FovRingSlotKind::Aim)) {
            identity.slotIndex = drawFov.slotIndex;
            OW::Config::HeroSlotPreset slot;
            if (OW::Config::TryGetHeroAimSlot(identity.heroId, identity.slotIndex, slot))
                identity.slotId = slot.stableId;
        }

        return identity;
    }

    inline bool ProtectionFilterPasses(const c_entity& target) {
        return OW::TargetingDetail::ProtectionFilterPasses(target);
    }

    inline bool SameTrackingSessionIdentity(const RuntimeState& state,
                                            const TrackingSessionIdentity& identity) {
        return state.trackingSessionSlotId == identity.slotId &&
            state.trackingSessionHeroId == identity.heroId &&
            state.trackingSessionSlotIndex == identity.slotIndex &&
            state.trackingSessionAimKey == identity.aimKey;
    }

    inline bool FireCycleIdentityMatches(const RuntimeState& state,
                                         const TrackingSessionIdentity& identity,
                                         FirePolicyType policy,
                                         std::uint64_t connectionEpoch) {
        return state.fireCycleInitialized &&
            state.fireCycleHeroId == identity.heroId &&
            state.fireCycleSlotIndex == identity.slotIndex &&
            state.fireCycleSlotId == identity.slotId &&
            state.fireCyclePolicy == static_cast<int>(policy) &&
            state.fireCycleConnectionEpoch == connectionEpoch;
    }

    // Declared before the cycle observer so an identity transition can release
    // an output lease before the new Slot is applied.  This keeps a held
    // attack button owned by the old Slot from surviving a hero/Slot switch.
    inline void ReleaseKeepFiringOutput(RuntimeState& state, const char* reason);

    inline bool FireCycleShotIssued(const RuntimeState& state) {
        return state.fireCycleShotIssued;
    }

    inline void ProjectFireCycleShot(RuntimeState& state, bool issued) {
        state.fireCycleShotIssued = issued;
        state.singleShotIssued = issued &&
            ClampFirePolicy(state.fireCyclePolicy) == FirePolicyType::SingleShot;
        // Keep the old global bit synchronized for legacy status/log readers.
        // Runtime decisions use the Slot-owned field above.
        OW::Config::shooted = issued;
    }

    inline void ObserveFireCycle(RuntimeState& state) {
        const TrackingSessionIdentity identity = CurrentTrackingSessionIdentity();
        const FirePolicyType policy = ClampFirePolicy(
            OW::Config::View_aimbotFirePolicy());
        const std::uint64_t connectionEpoch =
            OW::ProcessConnection::ConnectionEpoch();
        if (!FireCycleIdentityMatches(state, identity, policy, connectionEpoch)) {
            ReleaseKeepFiringOutput(state, "fire_cycle_identity_changed");
            state.fireCycleInitialized = true;
            state.fireCycleHeroId = identity.heroId;
            state.fireCycleSlotIndex = identity.slotIndex;
            state.fireCycleSlotId = identity.slotId;
            state.fireCyclePolicy = static_cast<int>(policy);
            state.fireCycleConnectionEpoch = connectionEpoch;
            state.lastFlickFireTick = 0;
            state.trajectoryWaitEntityKey = 0;
            state.trajectoryWaitStartedTick = 0;
            ProjectFireCycleShot(state, false);
        }

        // A release starts the next cycle.  Keep the projection synchronized
        // even when the old configuration path is still present.
        if (!IsAimActivationKeyDown() && !state.releasePending)
            ProjectFireCycleShot(state, false);
    }





    inline void PrepareMagneticTriggerQuantization(
        RuntimeState& state,
        std::uint64_t sessionGeneration,
        std::uint64_t connectionEpoch,
        std::uint64_t targetKey) {
        const OW::MouseMoveQuantizationState previous =
            state.magneticMoveQuantization;
        if (!OW::PrepareMouseMoveQuantizationState(
                state.magneticMoveQuantization,
                sessionGeneration,
                connectionEpoch,
                targetKey)) {
            return;
        }

        const char* reason = "state_start";
        if (previous.initialized) {
            if (previous.sessionGeneration != sessionGeneration)
                reason = "session_generation_changed";
            else if (previous.connectionEpoch != connectionEpoch)
                reason = "connection_generation_changed";
            else if (previous.targetKey != targetKey)
                reason = "target_changed";
        }
        if (OW::HasMouseMoveQuantizationState(previous) ||
            OW::Config::aimVerboseLog) {
            LogMagneticTriggerQuantizationReset(
                reason,
                OW::HasMouseMoveQuantizationState(previous));
        }
    }



    inline void EnsureTrackingSession(RuntimeState& state,
                                      const TrackingSessionIdentity& identity) {
        if (state.trackingSessionActive && SameTrackingSessionIdentity(state, identity))
            return;

        state.trackingSessionActive = true;
        ++state.trackingSessionGeneration;
        if (state.trackingSessionGeneration == 0)
            ++state.trackingSessionGeneration;
        state.trackingSessionHeroId = identity.heroId;
        state.trackingSessionSlotIndex = identity.slotIndex;
        state.trackingSessionSlotId = identity.slotId;
        state.trackingSessionAimKey = identity.aimKey;
        OW::ResetAimStartLimiter(state.trackingStartLimiter);
        OW::ResetAimSmoothingState();
        Diagnostics::Aim("tracking.session start hero=0x%llX slot=%d key=%d",
            static_cast<unsigned long long>(identity.heroId),
            identity.slotIndex + 1,
            identity.aimKey);
    }

    inline bool DistancePassesAimPresetRange(float distance, const OW::Config::HeroPreset& preset) {
        if (!std::isfinite(distance))
            return false;

        const float minDistance = std::clamp(preset.minDistance, 0.0f, 500.0f);
        const float maxDistance = std::clamp(preset.maxDistance, 0.0f, 500.0f);
        if (minDistance > 0.0f && distance < minDistance)
            return false;
        if (maxDistance > 0.0f && distance > maxDistance)
            return false;
        return true;
    }

    inline bool IsGlobalVisionModeActive() noexcept {
        return UI::Preferences::ActiveVisibilityMode() ==
               static_cast<int>(UI::Preferences::VisibilityMode::Vision);
    }

    inline constexpr OW::AimPriority DeriveAimPriorityForBoneMaskOverride(
        OW::SkeletonBoneMask rawMask) noexcept {
        const OW::SkeletonBoneMask mask = OW::NormalizeSkeletonBoneMask(rawMask);
        if (mask == OW::kSkeletonBoneHead)
            return OW::AimPriority::HeadOnly;
        if ((mask & ~(OW::kSkeletonBoneChest | OW::kSkeletonBonePelvis)) == 0)
            return OW::AimPriority::BodyCenter;
        if (mask == OW::kSkeletonBoneNeck)
            return OW::AimPriority::NeckSpread;
        return OW::AimPriority::NearestHitbox;
    }

    inline OW::SkeletonBoneMask GuidanceLadderBoneMask(
        const OW::TargetPipeline::GuidanceBoneLadder& ladder) noexcept {
        if (ladder.nearestMode)
            return ladder.nearestMask;
        OW::SkeletonBoneMask mask = 0;
        for (std::size_t i = 0; i < ladder.count; ++i)
            mask |= ladder.groups[i];
        return mask;
    }

    inline OW::Config::SlotTargetRules BuildSlotTargetRulesForPreset(
        const OW::Config::HeroPreset& preset) noexcept {
        OW::Config::SlotTargetRules rules{};
        rules.active = true;
        rules.ignoreSombraStealth = preset.ignoreInvisible || preset.ignoreSombraStealth;
        rules.requireTargetable = preset.requireTargetable;
        rules.allyHealthMaxPercent = preset.allyHealthMaxPercent;
        rules.maxTargetSpeedMps = preset.maxTargetSpeedMps;
        rules.allyBoneMask = preset.allyBoneMask;
        rules.predictionAlgorithm = preset.predictionAlgorithm;
        rules.boneSelectionMode = preset.boneSelectionMode;
        rules.preferredBone = preset.preferredBone;
        rules.aimPriority = static_cast<int>(OW::ClampAimPriority(preset.aimPriority));
        rules.hitAcceptance = static_cast<int>(OW::ClampHitAcceptance(preset.hitAcceptance));
        rules.barrierPolicy = static_cast<int>(OW::ClampBarrierPolicy(preset.barrierPolicy));
        rules.roleUtilityMode = static_cast<int>(OW::ClampRoleUtilityMode(preset.roleUtilityMode));
        return rules;
    }

    inline bool AimPresetHasSelectableEntityInDistanceRange(const OW::Config::HeroPreset& preset) {
        const auto frame=OW::consumerFrame?OW::consumerFrame:OW::SnapshotFrame();
        const auto& entities=frame->entities;
        OW::TargetingDetail::ContourEvaluation contour(*frame, IsGlobalVisionModeActive());
        if (entities.empty())
            return false;

        const OW::c_entity local = OW::TargetingDetail::SnapshotLocalEntity();
        const Vector3 camera = OW::TargetingDetail::CameraPosition();
        if (!OW::TargetingDetail::IsFiniteVector(camera) ||
            OW::TargetingDetail::IsZeroVector(camera))
            return false;

        const OW::TargetingDetail::FovRuntimeContext fovContext =
            OW::TargetingDetail::SnapshotFovRuntimeContext();
        if (!fovContext.valid)
            return false;

        const bool globalRayMode = UI::Preferences::IsRayVisibilityMode(
            UI::Preferences::ActiveVisibilityMode());
        const OW::Config::SlotTargetRules candidateRules = BuildSlotTargetRulesForPreset(preset);
        for (std::size_t entityIndex=0;entityIndex<entities.size();++entityIndex) {
            const auto& entity=entities[entityIndex];
            const bool contourFallback = contour.enabled && !entity.Vis;
            const bool selectionVisible = globalRayMode || entity.Vis || (contourFallback && contour.Visible(entityIndex));
            const auto effective=OW::AimPlan::Resolve(preset.aimPlan,entity.HeroID);
            if(!OW::AimPlan::Eligible(preset.aimPlan.selection,effective,entity.HeroID,entity.PlayerHealth,entity.PlayerHealthMax,selectionVisible)) continue;
            auto inRange=[&](float d) { return effective.overrideLimits ? std::isfinite(d) && d>=effective.limits.minDistance &&
                (effective.limits.maxDistance<=0 || d<=effective.limits.maxDistance) : DistancePassesAimPresetRange(d,preset); };
            if (!OW::TargetingDetail::IsRuntimeTargetValid(entity, false))
                continue;
            if (!OW::TargetingDetail::TargetTeamMatches(
                    entity, preset.targetTeam, local, &candidateRules))
                continue;
            if ((contourFallback || preset.ignoreInvisible) && !selectionVisible)
                continue;

            const float chestDistance = camera.DistTo(entity.chest_pos);
            if (!inRange(chestDistance))
                continue;

            const OW::SkeletonBoneMask rawMask = !entity.Team ? preset.allyBoneMask :
                effective.overrideAimPoint ? effective.point.boneMask : preset.aimBoneMask;
            const OW::AimPriority aimPriority = (entity.Team && effective.overrideAimPoint)
                ? DeriveAimPriorityForBoneMaskOverride(rawMask)
                : OW::ClampAimPriority(preset.aimPriority);
            const bool allowLimbExecute = (aimPriority == OW::AimPriority::HeadThenBody) &&
                entity.Team && std::isfinite(entity.PlayerHealth) &&
                entity.PlayerHealth > 0.0f && entity.PlayerHealth <= 45.0f;
            const OW::TargetPipeline::GuidanceBoneLadder ladder =
                OW::TargetPipeline::BuildGuidanceBoneLadder(
                    aimPriority,
                    rawMask,
                    chestDistance,
                    preset.maxHeadDistance,
                    allowLimbExecute);
            if (ladder.Empty())
                continue;

            const bool preferExplicitCritical =
                aimPriority == OW::AimPriority::HeadOnly || aimPriority == OW::AimPriority::HeadThenBody;
            const std::size_t attemptCount = ladder.nearestMode ? 1u : ladder.count;
            for (std::size_t step = 0; step < attemptCount; ++step) {
                Vector3 aimPoint{};
                if (contourFallback) {
                    const OW::SkeletonBoneMask stepMask = ladder.nearestMode
                        ? ladder.nearestMask
                        : ladder.groups[step];
                    const auto observation = contour.ResolveMask(entityIndex, stepMask);
                    if (!observation.evidence.exposed || !observation.evidence.fresh)
                        continue;
                    aimPoint = observation.aimWorld;
                } else if (ladder.nearestMode) {
                    int boneId = 0;
                    if (!OW::TargetingDetail::TrySelectClosestSelectedSkeletonPoint(
                            entity,
                            ladder.nearestMask,
                            fovContext,
                            frame->view,
                            OW::TargetingDetail::CrosshairCenter(),
                            boneId,
                            aimPoint,
                            OW::AimBoneToSkeletonBoneId(preset.preferredBone),
                            2)) {
                        break;
                    }
                } else {
                    int boneId = 0;
                    if (!OW::TargetingDetail::TryResolveBoneGroupPoint(
                            entity,
                            ladder.groups[step],
                            preferExplicitCritical,
                            fovContext,
                            frame->view,
                            OW::TargetingDetail::CrosshairCenter(),
                            boneId,
                            aimPoint)) {
                        continue;
                    }
                }
                if (!OW::TargetingDetail::IsFiniteVector(aimPoint) ||
                    OW::TargetingDetail::IsZeroVector(aimPoint)) {
                    continue;
                }

                const float aimDistance = camera.DistTo(aimPoint);
                if (!inRange(aimDistance))
                    continue;

                const float effectiveFovDeg =
                    effective.overrideLimits ? effective.limits.fov : OW::Config::ResolveRuntimeHeroPresetFovForDistance(preset, aimDistance);
                const float aimAngleDeg = OW::TargetingDetail::FovScoreDeg(fovContext, aimPoint);
                if (!OW::TargetingDetail::IsWithinFovDeg(fovContext, aimPoint, effectiveFovDeg))
                    continue;
                const OW::AimPlan::RuleObservation postGeoObs{
                    entity.HeroID, entity.PlayerHealth, entity.PlayerHealthMax,
                    selectionVisible, aimDistance, aimAngleDeg};
                if (!OW::AimPlan::Eligible(preset.aimPlan.selection, effective, postGeoObs))
                    continue;
                return true;
            }
        }

        return false;
    }

    inline bool AimPresetHasEntityInDistanceRange(const OW::Config::HeroPreset& preset) {
        const auto frame=OW::consumerFrame?OW::consumerFrame:OW::SnapshotFrame();
        const auto& entities=frame->entities;
        OW::TargetingDetail::ContourEvaluation contour(*frame, IsGlobalVisionModeActive());
        if (entities.empty())
            return false;

        const OW::c_entity local = OW::TargetingDetail::SnapshotLocalEntity();
        const Vector3 camera = OW::TargetingDetail::CameraPosition();
        if (!OW::TargetingDetail::IsFiniteVector(camera) ||
            OW::TargetingDetail::IsZeroVector(camera))
            return false;

        const bool globalRayMode = UI::Preferences::IsRayVisibilityMode(
            UI::Preferences::ActiveVisibilityMode());
        const OW::Config::SlotTargetRules candidateRules = BuildSlotTargetRulesForPreset(preset);
        for (std::size_t entityIndex=0;entityIndex<entities.size();++entityIndex) {
            const auto& entity=entities[entityIndex];
            const bool contourFallback = contour.enabled && !entity.Vis;
            const bool selectionVisible = globalRayMode || entity.Vis || (contourFallback && contour.Visible(entityIndex));
            if(contourFallback&&!selectionVisible) continue;
            const auto effective=OW::AimPlan::Resolve(preset.aimPlan,entity.HeroID);
            if(!OW::AimPlan::Eligible(preset.aimPlan.selection,effective,entity.HeroID,entity.PlayerHealth,entity.PlayerHealthMax,selectionVisible)) continue;
            if (!OW::TargetingDetail::IsRuntimeTargetValid(entity, false))
                continue;
            if (!OW::TargetingDetail::TargetTeamMatches(
                    entity, preset.targetTeam, local, &candidateRules))
                continue;

            const float chestDistance = camera.DistTo(entity.chest_pos);
            if (effective.overrideLimits ? std::isfinite(chestDistance) && chestDistance>=effective.limits.minDistance && (effective.limits.maxDistance<=0 || chestDistance<=effective.limits.maxDistance) : DistancePassesAimPresetRange(chestDistance,preset))
                return true;
        }

        return false;
    }

    inline void LogRuntimePresetSelection(const char* kind,
                                          uint64_t heroId,
                                          const RuntimePresetSelection& selection) {
        struct LastState {
            bool initialized = false;
            uint64_t heroId = 0;
            int slotIndex = -2;
            bool matchedInput = false;
            int key = -1;
            int activationKeyOverride = -1;
            bool usedSideButtonAlias = false;
            int scopeRequirement = -1;
            bool rmbHeld = false;
            int weaponAction = -1;
            float fov = -1.0f;
            int aimBehavior = -1;
            int triggerMode = -1;
            int triggerKey = -1;
            bool triggerEnabled = false;
        };

        static LastState aimState{};
        static LastState triggerState{};
        const bool isTriggerKind = kind && std::strcmp(kind, "trigger") == 0;
        LastState& state = isTriggerKind ? triggerState : aimState;

        const OW::Config::HeroPreset& preset = selection.preset;
        const bool changed = !state.initialized ||
            state.heroId != heroId ||
            state.slotIndex != selection.slotIndex ||
            state.matchedInput != selection.matchedInput ||
            state.key != preset.key ||
            state.activationKeyOverride != selection.activationKeyOverride ||
            state.usedSideButtonAlias != selection.usedSideButtonAlias ||
            state.scopeRequirement != static_cast<int>(selection.scopeRequirement) ||
            state.rmbHeld != selection.rmbHeld ||
            state.weaponAction != preset.trigger.action ||
            (!isTriggerKind && std::fabs(state.fov - preset.fov) > 0.001f) ||
            state.aimBehavior != preset.aimBehavior ||
            state.triggerMode != preset.trigger.mode ||
            state.triggerKey != preset.trigger.key ||
            state.triggerEnabled != preset.trigger.enabled;

        if (!changed)
            return;

        const int behaviorMethod = OW::Config::AimBehaviorMethod(preset.aimBehavior);
        if (isTriggerKind) {
            Diagnostics::Aim("hero_preset.runtime kind=%s hero=0x%llX slot=%d matchedInput=%d key=%d activeKey=%d sideAlias=%d scopeRequirement=%s rmbHeld=%d weaponAction=%d aimMode=%d aimBehavior=%d behaviorMethod=%d triggerEnabled=%d triggerMode=%d triggerKey=%d",
                kind,
                static_cast<unsigned long long>(heroId),
                selection.slotIndex + 1,
                selection.matchedInput ? 1 : 0,
                preset.key,
                selection.activationKeyOverride,
                selection.usedSideButtonAlias ? 1 : 0,
                OW::Config::AimScopeRequirementName(selection.scopeRequirement),
                selection.rmbHeld ? 1 : 0,
                preset.trigger.action,
                preset.aimMode,
                preset.aimBehavior,
                behaviorMethod,
                preset.trigger.enabled ? 1 : 0,
                preset.trigger.mode,
                preset.trigger.key);
        } else {
            Diagnostics::Aim("hero_preset.runtime kind=%s hero=0x%llX slot=%d matchedInput=%d key=%d activeKey=%d sideAlias=%d scopeRequirement=%s rmbHeld=%d weaponAction=%d fovDeg=%.2f aimMode=%d aimBehavior=%d behaviorMethod=%d triggerEnabled=%d triggerMode=%d triggerKey=%d",
                kind ? kind : "unknown",
                static_cast<unsigned long long>(heroId),
                selection.slotIndex + 1,
                selection.matchedInput ? 1 : 0,
                preset.key,
                selection.activationKeyOverride,
                selection.usedSideButtonAlias ? 1 : 0,
                OW::Config::AimScopeRequirementName(selection.scopeRequirement),
                selection.rmbHeld ? 1 : 0,
                preset.trigger.action,
                preset.fov,
                preset.aimMode,
                preset.aimBehavior,
                behaviorMethod,
                preset.trigger.enabled ? 1 : 0,
                preset.trigger.mode,
                preset.trigger.key);
        }

        state.initialized = true;
        state.heroId = heroId;
        state.slotIndex = selection.slotIndex;
        state.matchedInput = selection.matchedInput;
        state.key = preset.key;
        state.activationKeyOverride = selection.activationKeyOverride;
        state.usedSideButtonAlias = selection.usedSideButtonAlias;
        state.scopeRequirement = static_cast<int>(selection.scopeRequirement);
        state.rmbHeld = selection.rmbHeld;
        state.weaponAction = preset.trigger.action;
        state.fov = preset.fov;
        state.aimBehavior = preset.aimBehavior;
        state.triggerMode = preset.trigger.mode;
        state.triggerKey = preset.trigger.key;
        state.triggerEnabled = preset.trigger.enabled;
    }

    inline bool TrySelectRuntimeAimPreset(uint64_t heroId, RuntimePresetSelection& selection) {
        OW::Config::ScopedConfigRead configRead;
        const bool rmbHeld = IsSlotKeyDownQuiet(V2::HeroSettings::Key(LocalEntity().HeroID,V2::HeroSettings::Action::Secondary));
        struct IndexedAimSlot {
            OW::Config::HeroSlotPreset slot{};
            int slotIndex = -1;
        };
        std::array<IndexedAimSlot, OW::Config::kMaxHeroPresetSlots> enabledSlots{};
        int enabledSlotCount = 0;
        for (int slotIndex = 0; slotIndex < OW::Config::kMaxHeroPresetSlots; ++slotIndex) {
            OW::Config::HeroSlotPreset slot{};
            if (!OW::Config::TryGetHeroAimSlot(heroId, slotIndex, slot) || !slot.enabled)
                continue;
            if (slot.preset.targetTeam != 0 &&
                slot.preset.allyKey != OW::Labels::kAimActivationKeyNoneIndex &&
                IsConfiguredActivationKeyPressedForSelection(slot.preset.allyKey) &&
               OW::Config::AimScopeFallbackSelectionPriority(slot.scopeRequirement,rmbHeld)>=0) {
                selection={};selection.preset=slot.preset;selection.preset.targetTeam=1;
                selection.activationKeyOverride=slot.preset.allyKey;
                selection.slotIndex=slotIndex;selection.matchedInput=true;selection.scopeRequirement=slot.scopeRequirement;
                selection.rmbHeld=rmbHeld;return true;
            }
            enabledSlots[static_cast<size_t>(enabledSlotCount++)] = { slot, slotIndex };
        }

        RuntimePresetSelection fallback{};
        int fallbackPriority = -1;

        for (int index = 0; index < enabledSlotCount; ++index) {
            const IndexedAimSlot& candidate = enabledSlots[static_cast<size_t>(index)];
            const OW::Config::HeroSlotPreset& slot = candidate.slot;

            const int priority = OW::Config::AimScopeFallbackSelectionPriority(
                slot.scopeRequirement,
                rmbHeld);
            if (priority <= fallbackPriority)
                continue;

            fallback.preset = slot.preset;
            fallback.slotIndex = candidate.slotIndex;
            fallback.matchedInput = false;
            fallback.activationKeyOverride = slot.preset.key;
            fallback.scopeRequirement = slot.scopeRequirement;
            fallback.rmbHeld = rmbHeld;
            fallbackPriority = priority;
        }

        auto tryKeyedSelection = [&](int requiredPriority,
                                     RuntimePresetSelection& outSelection) {
            RuntimePresetSelection inputFallback{};
            RuntimePresetSelection distanceFallback{};
            bool hasInputFallback = false;
            bool hasDistanceFallback = false;

            for (int index = 0; index < enabledSlotCount; ++index) {
                const IndexedAimSlot& candidate = enabledSlots[static_cast<size_t>(index)];
                const OW::Config::HeroSlotPreset& slot = candidate.slot;

                if (OW::Config::AimScopePressedSelectionPriority(
                        slot.scopeRequirement,
                        rmbHeld,
                        slot.preset.key) != requiredPriority) {
                    continue;
                }

                int matchedKeySetting = slot.preset.key;
                const bool keyPressed = slot.preset.key == 0
                    ? rmbHeld
                    : IsConfiguredActivationKeyPressedForSelection(
                        slot.preset.key,
                        &matchedKeySetting);
                if (!keyPressed)
                    continue;

                const bool usedAlias = matchedKeySetting != slot.preset.key;

                RuntimePresetSelection keyedSelection{};
                keyedSelection.preset = slot.preset;
                keyedSelection.slotIndex = candidate.slotIndex;
                keyedSelection.matchedInput = true;
                keyedSelection.activationKeyOverride = matchedKeySetting;
                keyedSelection.usedSideButtonAlias = usedAlias;
                keyedSelection.scopeRequirement = slot.scopeRequirement;
                keyedSelection.rmbHeld = rmbHeld;

                if (!hasInputFallback) {
                    inputFallback = keyedSelection;
                    hasInputFallback = true;
                }

                if (AimPresetHasSelectableEntityInDistanceRange(slot.preset)) {
                    outSelection = keyedSelection;
                    return true;
                }

                if (!hasDistanceFallback && AimPresetHasEntityInDistanceRange(slot.preset)) {
                    distanceFallback = keyedSelection;
                    hasDistanceFallback = true;
                }
            }

            if (hasDistanceFallback) {
                outSelection = distanceFallback;
                return true;
            }

            if (hasInputFallback) {
                outSelection = inputFallback;
                return true;
            }

            return false;
        };

        // Scoped explicit hotkeys outrank the RMB tracking baseline, and both
        // scoped forms outrank All while RMB is held.
        for (int priority = 3; priority >= 1; --priority) {
            if (tryKeyedSelection(priority, selection))
                return true;
        }

        if (fallbackPriority < 0)
            return false;

        selection = fallback;
        return true;
    }

    inline bool TrySelectRuntimeTriggerPreset(uint64_t heroId, RuntimePresetSelection& selection) {
        OW::Config::ScopedConfigRead configRead;
        const bool rmbHeld = IsSlotKeyDownQuiet(V2::HeroSettings::Key(LocalEntity().HeroID, V2::HeroSettings::Action::Secondary));
        static uint64_t stickyHeroId = 0;
        static int stickyToggleSlotIndex = -1;
        static uint64_t stickyToggleSlotId = 0;
        if (stickyHeroId != heroId) {
            stickyHeroId = heroId;
            stickyToggleSlotIndex = -1;
            stickyToggleSlotId = 0;
        }

        RuntimePresetSelection fallback{};
        RuntimePresetSelection presentFallback{};
        RuntimePresetSelection allyCandidate{};
        RuntimePresetSelection keyedCandidate{};
        RuntimePresetSelection alwaysCandidate{};
        int fallbackPriority = -1;
        int allyPriority = -1;
        int keyedPriority = -1;
        int keyedSlotIndex = -1;
        uint64_t keyedStableId = 0;
        int keyedMode = 0;
        int alwaysPriority = -1;
        bool hasPresentFallback = false;

        for (int slotIndex = 0; slotIndex < OW::Config::kMaxHeroPresetSlots; ++slotIndex) {
            OW::Config::HeroSlotPreset slot{};
            if (!OW::Config::TryGetHeroTriggerSlot(heroId, slotIndex, slot))
                continue;

            if (!hasPresentFallback) {
                presentFallback.preset = slot.preset;
                presentFallback.preset.trigger.enabled = false;
                presentFallback.slotIndex = slotIndex;
                presentFallback.matchedInput = false;
                presentFallback.scopeRequirement = slot.scopeRequirement;
                presentFallback.rmbHeld = rmbHeld;
                hasPresentFallback = true;
            }

            if (!slot.enabled)
                continue;

            const int scopePriority = OW::Config::AimScopeFallbackSelectionPriority(
                slot.scopeRequirement,
                rmbHeld);
            if (scopePriority < 0)
                continue;

            if (scopePriority > fallbackPriority) {
                fallback = {};
                fallback.preset = slot.preset;
                // For a Trigger Slot, the outer slot switch is the sole
                // runtime enable.  The nested field is legacy compatibility
                // data and may be stale in older hero JSON.
                fallback.preset.trigger.enabled = true;
                fallback.slotIndex = slotIndex;
                fallback.matchedInput = false;
                fallback.scopeRequirement = slot.scopeRequirement;
                fallback.rmbHeld = rmbHeld;
                fallbackPriority = scopePriority;
            }

            const OW::Config::TriggerPreset& trigger = slot.preset.trigger;
            if (slot.preset.targetTeam != 0 &&
                slot.preset.allyKey != OW::Labels::kAimActivationKeyNoneIndex &&
                IsConfiguredActivationKeyPressedForSelection(slot.preset.allyKey) &&
                scopePriority > allyPriority) {
                allyCandidate = {};
                allyCandidate.preset = slot.preset;
                allyCandidate.preset.trigger.enabled = true;
                allyCandidate.preset.targetTeam = 1;
                allyCandidate.preset.trigger.mode = 0;
                allyCandidate.preset.trigger.key = slot.preset.allyKey;
                allyCandidate.slotIndex = slotIndex;
                allyCandidate.matchedInput = true;
                allyCandidate.scopeRequirement = slot.scopeRequirement;
                allyCandidate.rmbHeld = rmbHeld;
                allyPriority = scopePriority;
            }

            if ((trigger.mode == 0 || trigger.mode == 1) &&
                IsConfiguredActivationKeyPressedForSelection(trigger.key) &&
                scopePriority > keyedPriority) {
                keyedCandidate = {};
                keyedCandidate.preset = slot.preset;
                keyedCandidate.preset.trigger.enabled = true;
                keyedCandidate.slotIndex = slotIndex;
                keyedCandidate.matchedInput = true;
                keyedCandidate.scopeRequirement = slot.scopeRequirement;
                keyedCandidate.rmbHeld = rmbHeld;
                keyedPriority = scopePriority;
                keyedSlotIndex = slotIndex;
                keyedStableId = slot.stableId;
                keyedMode = trigger.mode;
            }

            if (trigger.mode == 2 && scopePriority > alwaysPriority) {
                alwaysCandidate = {};
                alwaysCandidate.preset = slot.preset;
                alwaysCandidate.preset.trigger.enabled = true;
                alwaysCandidate.slotIndex = slotIndex;
                alwaysCandidate.matchedInput = true;
                alwaysCandidate.scopeRequirement = slot.scopeRequirement;
                alwaysCandidate.rmbHeld = rmbHeld;
                alwaysPriority = scopePriority;
            }
        }

        if (allyPriority >= 0) {
            selection = allyCandidate;
            return true;
        }

        if (keyedPriority >= 0) {
            stickyToggleSlotIndex = keyedMode == 1 ? keyedSlotIndex : -1;
            stickyToggleSlotId = keyedMode == 1 ? keyedStableId : 0;
            selection = keyedCandidate;
            return true;
        }

        if (stickyToggleSlotIndex >= 0 && OW::Config::triggerbotToggleActive) {
            OW::Config::HeroSlotPreset stickySlot{};
            if (OW::Config::TryGetHeroTriggerSlot(heroId, stickyToggleSlotIndex, stickySlot) &&
                stickySlot.stableId == stickyToggleSlotId &&
                stickySlot.enabled &&
                stickySlot.preset.trigger.mode == 1) {
                if (OW::Config::AimScopeFallbackSelectionPriority(
                        stickySlot.scopeRequirement,
                        rmbHeld) >= 0) {
                    selection = {};
                    selection.preset = stickySlot.preset;
                    selection.preset.trigger.enabled = true;
                    selection.slotIndex = stickyToggleSlotIndex;
                    selection.matchedInput = true;
                    selection.scopeRequirement = stickySlot.scopeRequirement;
                    selection.rmbHeld = rmbHeld;
                    return true;
                }
            } else {
                stickyToggleSlotIndex = -1;
                stickyToggleSlotId = 0;
            }
        }

        if (alwaysPriority >= 0) {
            stickyToggleSlotIndex = -1;
            stickyToggleSlotId = 0;
            selection = alwaysCandidate;
            return true;
        }

        const bool hasFallback = fallbackPriority >= 0;
        if (!hasFallback) {
            if (!OW::ShouldApplyDisabledHeroTriggerFallback(
                    hasPresentFallback,
                    hasFallback))
                return false;
            selection = presentFallback;
            return true;
        }

        selection = fallback;
        return true;
    }

    inline bool SelectAimPresetForActivation(RuntimeState& state,uint64_t heroId,RuntimePresetSelection& selection) {
        if(chargedAimPreset) {
            OW::Config::HeroSlotPreset current;
            bool valid=heroId==state.releaseSession.heroId &&
                OW::Config::TryGetHeroAimSlot(heroId,chargedAimPreset->slotIndex,current) &&
                current.enabled && current.stableId==state.releaseSession.slotId;
            if(valid) {
                OW::Config::ProjectBehaviorPresetToHeroPreset(current.preset);
                const auto& captured=chargedAimPreset->preset;
                valid=current.preset.aimBehavior==captured.aimBehavior &&
                    current.preset.behaviorRef==captured.behaviorRef &&
                    current.preset.key==captured.key && current.preset.trigger.action==captured.trigger.action &&
                    current.preset.releaseToFire && current.preset.autoCharge && current.preset.releaseExecution==1;
            }
            if(valid) selection=*chargedAimPreset;
            else {
                CancelConfiguredAimShot(state);
                if(chargedAimPreset) selection=*chargedAimPreset;
            }
        }
        if(!chargedAimPreset && (!heroId || !TrySelectRuntimeAimPreset(heroId, selection))) {
            return false;
        }
        if(!chargedAimPreset) {
            OW::Config::ProjectBehaviorPresetToHeroPreset(selection.preset);
        }
        if(!chargedAimPreset && selection.matchedInput && selection.preset.releaseToFire &&
            selection.preset.autoCharge && selection.preset.releaseExecution==1 &&
            OW::Config::UsesFlickFireControls(selection.preset.aimBehavior)) chargedAimPreset=selection;
        return true;
    }

    struct ScopedHeroPresetOverride {
        bool previousPlanEnabled=OW::Config::targetAimPlanEnabled;
        struct PlanGuard { bool previous; OW::Config::SlotTargetRules rules=OW::Config::slotTargetRules; ~PlanGuard() { OW::Config::slotTargetRules=rules; OW::Config::targetAimPlanEnabled=previous; OW::Config::selectedAimPlan={}; } } planGuard{previousPlanEnabled};
        OW::Config::ScopedLocalConfigOverride configOverride;
        OW::Config::RuntimeDrawFovState originalDraw = OW::Config::SnapshotRuntimeDrawFov();
        ScopedHeroPresetOverride(RuntimeState& state) {
            OW::Config::targetAimPlanEnabled=false; OW::Config::selectedAimPlan={}; OW::Config::selectedAimHero=0;
            const auto local = LocalEntity();
            RuntimePresetSelection selection{};
            if(!SelectAimPresetForActivation(state,local.HeroID,selection)) {
                bool hasConfiguredAimSlot = false;
                for (int slotIndex = 0;
                     slotIndex < OW::Config::kMaxHeroPresetSlots;
                     ++slotIndex) {
                    OW::Config::HeroSlotPreset slot{};
                    if (OW::Config::TryGetHeroAimSlot(local.HeroID, slotIndex, slot)) {
                        hasConfiguredAimSlot = true;
                        break;
                    }
                }
                if (!hasConfiguredAimSlot) {
                    // A missing sidecar still uses the legacy global path.
                    // An existing sidecar with only disabled Slots is the
                    // explicit no-op configuration handled below.
                    OW::Config::targetAimPlanEnabled=true;
                    return;
                }
                // Keep Trigger and other independent consumers alive, but make
                // the Aim consumer observe an explicit no-op Slot instead of
                // falling through to the legacy global Aim configuration.
                OW::Config::HeroPreset disabled{};
                disabled.key = OW::Labels::kAimActivationKeyNoneIndex;
                disabled.aimBehavior = OW::Config::kAimBehaviorTracking;
                disabled.aimMode = 0;
                disabled.behaviorRef = {};
                disabled.firePolicy = static_cast<int>(OW::FirePolicyType::ManualOnly);
                disabled.keepFiring = false;
                disabled.autoshot = false;
                OW::Config::ApplyLocalHeroAimPreset(disabled);
                originalDraw.active = false;
                OW::Config::targetAimPlanEnabled=true;return;
            }
            OW::Config::ApplyLocalHeroAimPreset(selection.preset);
            {
                const auto& rtSync = OW::AimBridge::RuntimeTactical();
                const bool preserveActive1kHzTail = !selection.matchedInput &&
                    ((rtSync.engine.KinematicTail().Active() && rtSync.tailUsesHumanizer) ||
                     rtSync.softFadeIssued);
                if (!preserveActive1kHzTail) {
                    OW::Config::SyncHumanizerFromBehaviorPreset(OW::Config::View_activeResolvedBehaviorPreset());
                }
            }
            OW::Config::targetAimPlanEnabled=true;
            if (selection.activationKeyOverride >= 0) OW::Config::View_aim_key() = selection.activationKeyOverride;
            OW::Config::SetRuntimeDrawFov(OW::Config::ResolveRuntimeHeroPresetFovForDistance(selection.preset, 0.0f),
                static_cast<int>(OW::Config::FovRingSlotKind::Aim), selection.slotIndex);
            LogRuntimePresetSelection("aim", local.HeroID, selection);
        }
        ~ScopedHeroPresetOverride() {
            OW::Config::RestoreRuntimeDrawFov(originalDraw);
        }
    };
    struct ScopedHeroTriggerPresetOverride {
        bool previousPlanEnabled=OW::Config::targetAimPlanEnabled;
        struct PlanGuard { bool previous; OW::Config::SlotTargetRules rules=OW::Config::slotTargetRules; ~PlanGuard() { OW::Config::slotTargetRules=rules; OW::Config::targetAimPlanEnabled=previous; OW::Config::selectedAimPlan={}; } } planGuard{previousPlanEnabled};
        OW::Config::ScopedLocalConfigOverride configOverride;
        ScopedHeroTriggerPresetOverride() {
            OW::Config::targetAimPlanEnabled=false; OW::Config::selectedAimPlan={}; OW::Config::selectedAimHero=0;
            // Trigger owns preference/HP filtering, never Aim-only hero exceptions or Aim-slot gates.
            OW::Config::View_aimPlan().groups.clear();
            OW::Config::View_aimPlan().overrideMotion=false;
            OW::Config::View_aimBehavior() = OW::Config::kAimBehaviorTracking;
            OW::Config::View_aimbotFlick2ndTriggerGate() = false;
            OW::Config::View_aimbotMinDist() = 0.0f;
            OW::Config::View_aimbotMaxDist() = 0.0f;
            OW::Config::View_aimbotPredictionMode() = 0;
            const auto local = LocalEntity();
            RuntimePresetSelection selection{};
            if (!local.HeroID || !TrySelectRuntimeTriggerPreset(local.HeroID, selection)) { OW::Config::targetAimPlanEnabled=true; return; }
            OW::Config::ApplyLocalHeroTriggerPreset(selection.preset);
            OW::Config::targetAimPlanEnabled=true;
            LogRuntimePresetSelection("trigger", local.HeroID, selection);
        }

    };



    bool IsZeroVector(const Vector3& value) {
        return value == Vector3(0, 0, 0);
    }

    inline Vector3 CameraPosition() {
        return OW::SnapshotCameraPosition();
    }

    inline OW::c_entity LocalEntity() {
        return OW::TargetingDetail::SnapshotLocalEntity();
    }

    inline bool IsLocalReloading(const OW::c_entity& local) {
        bool reloading = false;
        if (OW::TryReadCachedLocalReloading(local, reloading))
            return reloading;
        // Fall back read-only to OW::Config::reloading when snapshot signal is unavailable
        // or expired (>500ms); consumers never write back to OW::Config::reloading.
        return OW::Config::reloading;
    }

    inline bool IsLocalReloading() {
        return IsLocalReloading(LocalEntity());
    }

    inline void LogAimKeyState(
        int keySetting,
        int vk,
        KeyState::HotkeyInputSource source,
        bool pressed) {
        struct LastLogState {
            bool initialized = false;
            int keySetting = -1;
            int vk = -1;
            KeyState::HotkeyInputSource source = KeyState::HotkeyInputSource::DmaKeyState;
            bool pressed = false;
            bool sampleAvailable = false;
            size_t sampleByteIndex = 0;
            uint8_t sampleRawByte = 0;
            uint8_t sampleDownMask = 0;
            DWORD lastLogTick = 0;
        };

        static LastLogState state{};
        const KeyState::KeyStateVkSample sample =
            source == KeyState::HotkeyInputSource::DmaKeyState
                ? KeyState::SampleVk(vk)
                : KeyState::KeyStateVkSample{};

        const DWORD now = GetTickCount();
        const bool changed = !state.initialized ||
            state.keySetting != keySetting ||
            state.vk != vk ||
            state.source != source ||
            state.pressed != pressed ||
            state.sampleAvailable != sample.available ||
            state.sampleByteIndex != sample.byteIndex ||
            state.sampleRawByte != sample.rawByte ||
            state.sampleDownMask != sample.downMask;

        if (changed || (pressed && (state.lastLogTick == 0 || now - state.lastLogTick >= 1000))) {
            Diagnostics::Aim("hotkey state keySetting=%d vk=0x%X source=%s ready=%d addr=0x%llX pressed=%d sampleAvailable=%d byte[%zu]=0x%02X mask=0x%02X sampleDown=%d",
                keySetting,
                vk,
                KeyState::HotkeyInputSourceLabel(source),
                KeyState::IsDmaKeyStateReady() ? 1 : 0,
                static_cast<unsigned long long>(KeyState::gafAsyncKeyStateAddr.load(std::memory_order_acquire)),
                pressed ? 1 : 0,
                sample.available ? 1 : 0,
                sample.byteIndex,
                static_cast<unsigned>(sample.rawByte),
                static_cast<unsigned>(sample.downMask),
                sample.down ? 1 : 0);
            state.initialized = true;
            state.keySetting = keySetting;
            state.vk = vk;
            state.source = source;
            state.pressed = pressed;
            state.sampleAvailable = sample.available;
            state.sampleByteIndex = sample.byteIndex;
            state.sampleRawByte = sample.rawByte;
            state.sampleDownMask = sample.downMask;
            state.lastLogTick = now;
        }
    }

    inline bool ReadDmaKeyStateVk(int vk, int keySetting) {
        if (!KeyState::IsDmaKeyStateReady()) {
            const bool pressed = (GetAsyncKeyState(vk) & 0x8000) != 0;
            LogAimKeyState(keySetting, vk, KeyState::HotkeyInputSource::LocalAsyncFallback, pressed);
            return pressed;
        }

        const bool pressed = KeyState::IsKeyDown(static_cast<uint32_t>(vk));
        LogAimKeyState(keySetting, vk, KeyState::HotkeyInputSource::DmaKeyState, pressed);
        return pressed;
    }

    bool IsInputVkDown(int vk, int keySetting) {
        if (vk <= 0) {
            LogAimKeyState(
                keySetting,
                vk,
                KeyState::SelectHotkeyInputSource(KeyState::IsDmaKeyStateReady()),
                false);
            return false;
        }

        return ReadDmaKeyStateVk(vk, keySetting);
    }

    inline bool ReadDmaKeyStateVkQuiet(int vk) {
        if (!KeyState::IsDmaKeyStateReady())
            return (GetAsyncKeyState(vk) & 0x8000) != 0;
        return KeyState::IsKeyDown(static_cast<uint32_t>(vk));
    }

    inline bool IsInputVkDownQuiet(int vk) {
        if (vk <= 0)
            return false;

        return ReadDmaKeyStateVkQuiet(vk);
    }

    inline std::optional<bool> ResolveSlotKeyDown(int vk, bool reportedDown) {
        if (!reportedDown) return false;
        unsigned button;
        switch (vk) {
        case VK_LBUTTON: button = 0; break;
        case VK_RBUTTON: button = 1; break;
        case VK_MBUTTON: button = 2; break;
        case VK_XBUTTON1: button = 3; break;
        case VK_XBUTTON2: button = 4; break;
        default: return true;
        }
        if (!OW::MouseOutputMayAppearInSample(button, KeyState::kSampleMaxAgeMs))
            return true;
        const auto physical = V2::Output::ActivePhysicalInput();
        if (!physical.available) return std::nullopt;
        return (physical.buttons & (1u << button)) != 0;
    }

    inline bool IsSlotKeyDownQuiet(int vk) {
        return ResolveSlotKeyDown(vk, IsInputVkDownQuiet(vk)).value_or(false);
    }

    inline KeyState::KeyStateVkSample SampleSlotKey(int vk) {
        auto sample = KeyState::SampleVk(vk);
        if (sample.available) {
            const auto down = ResolveSlotKeyDown(vk, sample.down);
            sample.available = down.has_value();
            sample.down = down.value_or(false);
        }
        return sample;
    }

    inline bool IsConfiguredActivationKeyPressedForSelection(int keySetting,
                                                             int* matchedKeySetting) {
        return OW::Labels::TryMatchAimActivationKey(
            keySetting,
            [](int vk) {
                return IsSlotKeyDownQuiet(vk);
            },
            matchedKeySetting);
    }

    inline bool IsConfiguredAimKeyPressed(int keySetting) {
        const int vk = OW::get_bind_id(keySetting);
        if (vk <= 0) {
            LogAimKeyState(
                keySetting,
                vk,
                KeyState::SelectHotkeyInputSource(KeyState::IsDmaKeyStateReady()),
                false);
            static DWORD lastInvalidBindingLogTick = 0;
            const DWORD now = GetTickCount();
            if (lastInvalidBindingLogTick == 0 || now - lastInvalidBindingLogTick >= 1000) {
                Diagnostics::Aim("hotkey early_return reason=invalid_binding keySetting=%d", keySetting);
                lastInvalidBindingLogTick = now;
            }
            return false;
        }

        return ResolveSlotKeyDown(vk, IsInputVkDown(vk, keySetting)).value_or(false);
    }

    inline bool IsAimActivationKeyDown() {
        if (!OW::RuntimeWorkersRunning() || !OW::HasFreshViewMatrices())
            return false;
        // `requireActionHeld` was a legacy physical-action gate.  V2 Fire
        // Policy owns attack-button output, so the activation key alone
        // establishes the slot cycle.  The old field remains loadable and is
        // normalized to false for persistence compatibility.
        const int keySetting = OW::Config::View_aim_key();
        return IsConfiguredAimKeyPressed(keySetting);
    }

    inline bool IsAimKeyPressed() {
        if(UsesReleaseKeyUpExecution())
            return activeAimShotState && activeAimShotState->releasePending &&
                !activeAimShotState->releaseShotLatched && OW::RuntimeWorkersRunning() && OW::HasFreshViewMatrices();
        return IsAimActivationKeyDown();
    }

    inline bool HasEntitySnapshot() {
        return OW::TargetingDetail::HasPublishedEntities();
    }

    inline void TryPopulateLivePixelConversion(OW::MouseMoveQuantizationOptions& options,
                                               const Vector3& currentAngle,
                                               const Vector3& stepDeltaRad,
                                               float yawCountsPerRad,
                                               float pitchCountsPerRad,
                                               float effectiveGameSensitivity) {
        if (options.conversionModel != OW::MouseMoveConversionModel::PurePixels &&
            options.conversionModel != OW::MouseMoveConversionModel::AngleThenPixels) {
            return;
        }
        OW::Matrix viewMat{}, viewMatXor{};
        OW::GetViewMatricesSnapshot(viewMat, viewMatXor);
        const XMFLOAT3 cam = viewMatXor.get_location();
        const float camLen = sqrtf(cam.x * cam.x + cam.y * cam.y + cam.z * cam.z);
        if (std::isfinite(camLen) && camLen >= 1.0f) {
            (void)OW::Remake::UnifiedAimExecutor::PopulateCalibratedPixelConversion(
                options,
                viewMat,
                OW::ScreenSizeSnapshot(),
                Vector3(cam.x, cam.y, cam.z),
                currentAngle,
                stepDeltaRad,
                yawCountsPerRad,
                pitchCountsPerRad,
                effectiveGameSensitivity);
        }
    }

    inline bool ShouldYieldToActivePostFireTail() noexcept {
        const auto& rt = OW::AimBridge::RuntimeTactical();
        return rt.engine.KinematicTail().ShouldYieldBehaviorToPostFireTail(rt.tailSawKeyUp);
    }

    void MoveAimDelta(const Vector3& current_angle,
                      const Vector3& target_angle,
                      int move_time_ms,
                      bool fromTail,
                      const Vector3* full_target_angle) {
        if (!OW::RuntimeWorkersRunning() || !OW::HasFreshViewMatrices())
            return;
        if (OW::RuntimeMouseMoveOwnership().IsPacerSoftMuted())
            return;
        const Vector3 delta = target_angle - current_angle;
        Vector3 fullRemainingDelta{};
        const Vector3* remainingPtr = nullptr;
        if (!fromTail && full_target_angle != nullptr &&
            std::isfinite(full_target_angle->X) && std::isfinite(full_target_angle->Y)) {
            fullRemainingDelta = Vector3(
                full_target_angle->X - current_angle.X,
                OW::Remake::UnifiedAimExecutor::WrapAngleRad(full_target_angle->Y - current_angle.Y),
                0.0f);
            remainingPtr = &fullRemainingDelta;
        }
        const int effective_move_time_ms = move_time_ms < 0
            ? OW::Config::outputInputDelayMs
            : move_time_ms;
        Diagnostics::Aim("move.delta current=(%.9f,%.9f,%.9f) target=(%.9f,%.9f,%.9f) delta=(%.9f,%.9f,%.9f) delta_len=%.9f moveTimeMs=%d",
            current_angle.X,
            current_angle.Y,
            current_angle.Z,
            target_angle.X,
            target_angle.Y,
            target_angle.Z,
            delta.X,
            delta.Y,
            delta.Z,
            delta.Size(),
            effective_move_time_ms);
        const auto conversion = OW::Config::ReadOutputConversionSnapshot();
        float yaw = 0.0f;
        float pitch = 0.0f;
        OW::ResolveEffectiveOutputCountsPerRadian(
            conversion,
            LocalEntity().HeroID,
            OW::SnapshotViewMatrix(),
            yaw,
            pitch);
        const float pitchScale = fromTail
            ? 1.0f
            : std::clamp(OW::Config::View_aimbotPitchScale(), 0.1f, 3.0f);
        // Prepare thread-local quantization state per (generation, connectionEpoch, targetKey/tail)
        // so Q16 residuals never bleed across target switches, reconnects, or tail handoffs (C54).
        const uint64_t activeTargetKey = fromTail
            ? 0x7A11ULL
            : static_cast<uint64_t>(OW::Config::selectedAimActor);
        OW::PrepareMouseMoveQuantizationState(
            OW::DefaultMouseMoveQuantizationState(),
            OW::CurrentOutputRuntimeState().backendGeneration,
            OW::ProcessConnection::ConnectionEpoch(),
            activeTargetKey);
        OW::MouseMoveQuantizationOptions options{};
        options.state = &OW::DefaultMouseMoveQuantizationState();
        OW::PopulateQuantizationOptionsFromPreset(
            options,
            OW::Config::View_activeResolvedBehaviorPreset(),
            current_angle.X,
            remainingPtr,
            yaw,
            pitch,
            pitchScale);
        if (fromTail) {
            // Tail deltas are already derived from observed post-pitchScale camera velocity;
            // override pitchScale to 1.0 so SendMouseMove never applies View_aimbotPitchScale() twice.
            options.pitchScaleOverride = 1.0f;
            options.conversionModel = OW::MouseMoveConversionModel::AngleRadians;
        } else {
            TryPopulateLivePixelConversion(
                options, current_angle, delta, yaw, pitch, conversion.effectiveGameSensitivity);
        }
        if (remainingPtr == nullptr) {
            options.errorAngleDeg = RAD2DEG(delta.Size());
        }
        const uint64_t sendStartUs = OW::TargetingDetail::MonotonicNowUs();
        const auto sent=OW::SendMouseMove(delta,effective_move_time_ms,options);
        const uint64_t sendEndUs = OW::TargetingDetail::MonotonicNowUs();
        const uint64_t sendMidUs = sendEndUs >= sendStartUs
            ? (sendStartUs + (sendEndUs - sendStartUs) / 2ULL)
            : sendStartUs;
        const bool accepted=sent.dispatched && sent.status==0 && yaw>0 && pitch>0;
        const Vector3 acceptedAngular = accepted ? Vector3(sent.countY/pitch,-sent.countX/yaw,0) : Vector3{};
        OW::CommitAimMotionCommand(acceptedAngular);
        if (accepted) {
            OW::TargetingDetail::RecordIntentProgramSent(acceptedAngular, sendMidUs);
            if (!fromTail) {
                OW::AimBridge::RuntimeTactical().engine.KinematicTail().ObserveDispatchedAngularDelta(
                    acceptedAngular, sendMidUs);
            }
        }
    }

    inline OW::MouseMoveQuantizationResult MoveMagneticTriggerAimDelta(
        RuntimeState& state,
        const Vector3& currentAngle,
        const Vector3& outputAngle,
        const Vector3& rawTargetAngle,
        int moveTimeMs = -1,
        bool forceNonZero = true) {
        if (!OW::RuntimeWorkersRunning() || !OW::HasFreshViewMatrices())
            return {};
        if (OW::RuntimeMouseMoveOwnership().IsPacerSoftMuted())
            return {};
        const Vector3 delta = outputAngle - currentAngle;
        const Vector3 rawDelta = rawTargetAngle - currentAngle;
        const int effectiveMoveTimeMs = moveTimeMs < 0
            ? OW::Config::outputInputDelayMs
            : moveTimeMs;
        if (OW::Config::aimVerboseLog) {
            Diagnostics::Aim("magnetic_trigger.move delta=(%.9f,%.9f,%.9f) raw_delta=(%.9f,%.9f,%.9f) moveTimeMs=%d",
                delta.X,
                delta.Y,
                delta.Z,
                rawDelta.X,
                rawDelta.Y,
                rawDelta.Z,
                effectiveMoveTimeMs);
        }

        const auto conversion = OW::Config::ReadOutputConversionSnapshot();
        float yaw = 0.0f;
        float pitch = 0.0f;
        OW::ResolveEffectiveOutputCountsPerRadian(
            conversion,
            LocalEntity().HeroID,
            OW::SnapshotViewMatrix(),
            yaw,
            pitch);
        // Do not inject forced +-1 count pulses for sub-count (<0.75 count) errors;
        // fractional residual accumulation avoids fighting physical mouse & FE pacing.
        const float requestedCounts = std::hypot(rawDelta.Y * yaw, rawDelta.X * pitch);

        OW::MouseMoveQuantizationOptions quantization{};
        quantization.state = &state.magneticMoveQuantization;
        quantization.fallbackDirectionDelta = rawDelta;
        OW::PopulateQuantizationOptionsFromPreset(
            quantization,
            OW::Config::View_activeResolvedBehaviorPreset(),
            currentAngle.X,
            &rawDelta,
            yaw,
            pitch,
            std::clamp(OW::Config::View_aimbotPitchScale(), 0.1f, 3.0f));
        TryPopulateLivePixelConversion(
            quantization, currentAngle, delta, yaw, pitch, conversion.effectiveGameSensitivity);
        quantization.forceNonZero = forceNonZero &&
            std::isfinite(requestedCounts) && requestedCounts >= 0.75f;
        const uint64_t sendStartUs = OW::TargetingDetail::MonotonicNowUs();
        const auto sent=OW::SendMouseMove(delta,effectiveMoveTimeMs,quantization);
        const uint64_t sendEndUs = OW::TargetingDetail::MonotonicNowUs();
        const uint64_t sendMidUs = sendEndUs >= sendStartUs
            ? (sendStartUs + (sendEndUs - sendStartUs) / 2ULL)
            : sendStartUs;
        const bool accepted=sent.dispatched && sent.status==0 && yaw>0 && pitch>0;
        const Vector3 acceptedAngular = accepted ? Vector3(sent.countY/pitch,-sent.countX/yaw,0) : Vector3{};
        OW::CommitAimMotionCommand(acceptedAngular);
        if (accepted) {
            OW::TargetingDetail::RecordIntentProgramSent(acceptedAngular, sendMidUs);
            OW::AimBridge::RuntimeTactical().engine.KinematicTail().ObserveDispatchedAngularDelta(
                acceptedAngular, sendMidUs);
        }
        return sent;
    }

    inline constexpr const char* kGlobalAimClickOwnerKey =
        "overwatch.global_aim.click";
    inline constexpr const char* kGlobalAimTrackingFireOwnerKey =
        "overwatch.global_aim.tracking_fire";
    inline constexpr const char* kGlobalAimKeepFiringOwnerKey =
        "overwatch.global_aim.keep_firing";
    inline constexpr const char* kGlobalAimGeneratedFireOwnerKey =
        "overwatch.global_aim.generated_fire";
    inline constexpr const char* kTriggerGeneratedFireOwnerKey =
        "overwatch.trigger.generated_fire";

    inline const char* ContourUnsupportedReason() {
        // Global Vision mode applies uniformly across all Aim behaviors (Tracking, Flick,
        // Flick2nd, Reacquire, MagneticTrigger) and Trigger.
        return nullptr;
    }
    inline bool ContourModeSupported() { return ContourUnsupportedReason()==nullptr; }

    inline void ReportContourStatus(const RuntimeState& state,const OW::TargetCandidate& candidate) {
        static DWORD lastReport=0;
        const DWORD now=GetTickCount();if(lastReport && now-lastReport<500) return;lastReport=now;
        const auto& e=candidate.contour.evidence;
        const auto selection=CurrentTrackingSessionIdentity();
        V2::Vision::Settings captureSettings;
        const auto captureFrame=V2::Vision::GetService().Snapshot(captureSettings);
        const auto captureStatus=V2::Vision::GetService().Status();
        const char* captureState=captureStatus.state==V2::Vision::ServiceState::Running?"running":
            captureStatus.state==V2::Vision::ServiceState::Starting?"starting":
            captureStatus.state==V2::Vision::ServiceState::Faulted?"faulted":"stopped";
        // Keep acquisition evidence distinct from the selected candidate. A zero
        // candidate sequence can mean either missing capture or rejected targets.
        Diagnostics::Info("[V3 leak-shot] target=0x%llX body=%llu frame=%llu epoch=%llu ageMs=%.1f exposed=%d retained=%d edge=%d inside=%d contact=%d ready=%d hero=0x%llX slot=%d key=%d captureEnabled=%d captureState=%s captureFrame=%llu captureAgeMs=%.1f received=%llu processed=%llu pieces=%zu",
            static_cast<unsigned long long>(e.identity.entity),static_cast<unsigned long long>(e.identity.body),
            static_cast<unsigned long long>(e.sequence),static_cast<unsigned long long>(e.epoch),
            e.sequence?V2::Vision::MonotonicMs()-e.capturedMs:-1.0,e.exposed?1:0,candidate.contour.retained?1:0,
            e.touching?1:0,e.inside?1:0,state.contourContact.touched?1:0,state.contourContact.ready?1:0,
            static_cast<unsigned long long>(selection.heroId),selection.slotIndex+1,selection.aimKey,
            captureSettings.enabled?1:0,captureState,
            static_cast<unsigned long long>(captureFrame?captureFrame->sequence:0),
            captureStatus.receivedFrames?captureStatus.frameAgeMs:-1.0,
            static_cast<unsigned long long>(captureStatus.receivedFrames),
            static_cast<unsigned long long>(captureStatus.processedFrames),
            captureFrame?captureFrame->components.size():std::size_t{0});
    }

    inline bool ContourSubmissionAllowed() {
        if(!IsGlobalVisionModeActive()) return true;
        if(!activeAimShotState) return false;
        const auto candidate=OW::TargetingDetail::SnapshotLastTargetCandidate();
        // Contour/Vision data supplies candidate identity and aim direction. Once
        // AcquireTarget has published that candidate, firing follows the same
        // state machine as a native-visible target. Contact confirmation is
        // diagnostic evidence, not a second fire policy.
        if (!candidate.valid ||
            !OW::TargetingDetail::IsRuntimeTargetValid(candidate.entitySnapshot,false))
            return false;
        if (!candidate.entitySnapshot.Vis &&
            (!candidate.contour.evidence.exposed || !candidate.contour.evidence.fresh))
            return false;
        return true;
    }

    struct ScopedIndependentAimSelection {
        bool preserve = IsGlobalVisionModeActive();
        OW::TargetCandidate selected{};
        OW::TargetingDetail::TargetLockRuntime lock{};
        int index=-1;
        ScopedIndependentAimSelection() {
            if(!preserve) return;
            selected=OW::TargetingDetail::SnapshotLastTargetCandidate();
            lock=OW::TargetingDetail::SnapshotTargetLockRuntime();
            index=OW::Config::Targetenemyi;
        }
        ~ScopedIndependentAimSelection() {
            if(!preserve) return;
            if(selected.valid && !OW::TargetingDetail::IsRuntimeTargetValid(selected.entitySnapshot,false)) {
                selected={};lock={};index=-1;
            }
            OW::TargetingDetail::StoreLastTargetCandidate(selected);
            OW::PublishSelectedAimPlan(selected);
            OW::Config::Targetenemyi=index;
            std::lock_guard<std::mutex> guard(OW::TargetingDetail::target_lock_mutex);
            OW::TargetingDetail::target_lock_runtime=lock;
        }
    };

    inline bool ClickMouseButton(
        int button,
        DWORD sleep_ms = 10,
        OW::OutputOwnerSource ownerSource = OW::OutputOwnerSource::GlobalAim,
        const char* ownerKey = kGlobalAimClickOwnerKey,
        bool requireNewPress = false, DWORD* submittedAt = nullptr) {
        if (!OW::RuntimeWorkersRunning() || !OW::HasFreshViewMatrices())
            return false;
        if(ownerSource==OW::OutputOwnerSource::GlobalAim && !ContourSubmissionAllowed()) return false;
        const std::uint64_t operationGeneration =
            V2::Output::ActiveRuntimeSnapshot().generation;
        const OW::ActionOutputStatus pressStatus =
            OW::SendMouseButtonActionState(
                button,
                true,
                ownerSource,
                ownerKey,
                operationGeneration,
                requireNewPress);
        if (!OW::ActionOutputSucceeded(pressStatus))
            return false;
        if (submittedAt) *submittedAt = GetTickCount();
        OW::RuntimeWorkerSleep(sleep_ms);
        const OW::ActionOutputStatus releaseStatus = OW::SendMouseButtonActionState(
            button,
            false,
            ownerSource,
            ownerKey,
            operationGeneration);
        return OW::ActionOutputSucceeded(releaseStatus);
    }

    inline uint32_t PhysicalMouseMaskForButton(int button) {
        if(button<0||button>2)return 0;
        const auto action=button==0?V2::HeroSettings::Action::Primary:button==1?V2::HeroSettings::Action::Secondary:V2::HeroSettings::Action::Middle;
        const int vk=V2::HeroSettings::Key(LocalEntity().HeroID,action);
        return vk==VK_LBUTTON?1u:vk==VK_RBUTTON?2u:vk==VK_MBUTTON?4u:0u;
    }

    inline int VkForMouseButton(int button) {
        if(button<0||button>2)return 0;
        return V2::HeroSettings::Key(LocalEntity().HeroID,button==0?V2::HeroSettings::Action::Primary:button==1?V2::HeroSettings::Action::Secondary:V2::HeroSettings::Action::Middle);
    }

    inline bool AimActivationAlreadyHoldsAction(int outputButton) {
        const int activationVk = OW::get_bind_id(OW::Config::View_aim_key());
        return activationVk > 0 && activationVk == VkForMouseButton(outputButton);
    }

    inline bool ShouldHoldFireWhileTracking(int outputButton) {
        const FirePolicyType policy =
            ClampFirePolicy(OW::Config::View_aimbotFirePolicy());
        // Keep Firing is owned by the slot-wide lease. Tracking owns the
        // button only for the Tracking With Hold policy.
        return IsTrackingWithHoldPolicy(policy) && !AimActivationAlreadyHoldsAction(outputButton);
    }

    inline bool GlobalAimFirePolicyAllowsGeneratedFire() {
        const FirePolicyType policy =
            ClampFirePolicy(OW::Config::View_aimbotFirePolicy());
        return policy != FirePolicyType::ManualOnly &&
            !IsKeepFiringPolicy(policy);
    }

    inline bool IsSingleShotFirePolicy() {
        return IsSingleShotPolicy(ClampFirePolicy(
            OW::Config::View_aimbotFirePolicy()));
    }

    inline void MarkAimShot(RuntimeState& state) {
        ProjectFireCycleShot(state, true);
    }

    inline bool IsKeepFiringFirePolicy() {
        return IsKeepFiringPolicy(ClampFirePolicy(
            OW::Config::View_aimbotFirePolicy()));
    }

    inline void ReleaseKeepFiringOutput(RuntimeState& state, const char* reason) {
        if (!state.keepFiringHeld || state.keepFiringButton < 0)
            return;
        const auto status = OW::SendMouseButtonActionState(
            state.keepFiringButton,
            false,
            OW::OutputOwnerSource::GlobalAim,
            kGlobalAimKeepFiringOwnerKey,
            state.keepFiringOutputGeneration);
        Diagnostics::Aim("fire.keep_firing release reason=%s button=%d status=%d",
            reason ? reason : "unknown",
            state.keepFiringButton,
            static_cast<int>(status));
        if (!OW::ActionOutputSucceeded(status) &&
            OW::RuntimeOutputScheduler().IsActive(kGlobalAimKeepFiringOwnerKey)) {
            OW::RuntimeOutputScheduler().Cancel(kGlobalAimKeepFiringOwnerKey);
        }
        if (OW::ActionOutputSucceeded(status) ||
            !OW::RuntimeOutputScheduler().IsActive(kGlobalAimKeepFiringOwnerKey)) {
            state.keepFiringHeld = false;
            state.keepFiringButton = -1;
            state.keepFiringOutputGeneration = 0;
        }
    }

    inline void MaintainKeepFiringOutput(RuntimeState& state) {
        const bool shouldHold = IsKeepFiringFirePolicy() &&
            IsAimActivationKeyDown() &&
            OW::RuntimeWorkersRunning() &&
            OW::HasFreshViewMatrices() &&
            OW::ProcessConnection::IsConnected() &&
            !OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim);
        const auto runtime = V2::Output::ActiveRuntimeSnapshot();
        int button = -1;
        if (shouldHold) {
            const auto local = LocalEntity();
            const auto* weapon = OW::ResolveWeaponSpec(
                local.HeroID,
                OW::Config::View_aimbotAttack());
            button = OW::ResolveTrackingHoldMouseButton(
                weapon,
                OW::Config::View_aimbotAttack());
        }

        if (!shouldHold || button < 0 || runtime.generation == 0 || AimActivationAlreadyHoldsAction(button)) {
            ReleaseKeepFiringOutput(state, !shouldHold ? "activation_or_runtime" : "invalid_output");
            return;
        }

        if (state.keepFiringHeld &&
            !OW::RuntimeOutputScheduler().IsActive(kGlobalAimKeepFiringOwnerKey)) {
            state.keepFiringHeld = false;
            state.keepFiringButton = -1;
            state.keepFiringOutputGeneration = 0;
        }

        if (state.keepFiringHeld &&
            (state.keepFiringButton != button ||
             state.keepFiringOutputGeneration != runtime.generation)) {
            ReleaseKeepFiringOutput(state, "output_generation_changed");
        }

        if (!state.keepFiringHeld) {
            const auto status = OW::SendMouseButtonActionState(
                button,
                true,
                OW::OutputOwnerSource::GlobalAim,
                kGlobalAimKeepFiringOwnerKey,
                runtime.generation);
            if (OW::ActionOutputSucceeded(status)) {
                state.keepFiringHeld = true;
                state.keepFiringButton = button;
                state.keepFiringOutputGeneration = runtime.generation;
                Diagnostics::Aim("fire.keep_firing acquire button=%d generation=%llu",
                    button,
                    static_cast<unsigned long long>(runtime.generation));
            }
        }
    }

    inline bool GeneratedFireAllowedForSource(OW::OutputOwnerSource ownerSource) {
        return ownerSource != OW::OutputOwnerSource::GlobalAim ||
            GlobalAimFirePolicyAllowsGeneratedFire();
    }

    inline void LogInvalidGeneratedFireKey(const char* operation, uint32_t key) {
        static std::atomic<DWORD> lastLogTick{ 0 };
        const DWORD now = GetTickCount();
        DWORD observed = lastLogTick.load(std::memory_order_relaxed);
        if (observed != 0 && now - observed < 1000)
            return;
        if (!lastLogTick.compare_exchange_strong(observed, now, std::memory_order_relaxed))
            return;
        Diagnostics::Warn("Generated fire key is not a mouse mask. operation=%s keyMask=0x%X",
            operation ? operation : "unknown",
            key);
    }

    inline bool ClickDmaMouseKey(
        uint32_t key,
        DWORD sleep_ms = 10,
        OW::OutputOwnerSource ownerSource = OW::OutputOwnerSource::GlobalAim,
        const char* ownerKey = kGlobalAimGeneratedFireOwnerKey,
        bool requireNewPress = false, DWORD* submittedAt = nullptr) {
        int button = -1;
        if (OW::DmaKeyToMouseButton(key, button)) {
            return ClickMouseButton(
                button,
                sleep_ms,
                ownerSource,
                ownerKey,
                requireNewPress, submittedAt);
        } else {
            LogInvalidGeneratedFireKey("click", key);
            return false;
        }
    }

    inline std::string PhysicalMouseMaskLeaseKey(
        OW::OutputOwnerSource ownerSource,
        const char* ownerKey,
        int button) {
        const std::string resolvedOwnerKey = ownerKey && *ownerKey
            ? std::string(ownerKey)
            : OW::DefaultMouseButtonOwnerKey(ownerSource, button);
        return resolvedOwnerKey + ".physical_mask." +
            std::to_string(button);
    }

    struct MouseOwnerReleaseResult {
        OW::ActionOutputStatus ownerReleaseStatus =
            OW::ActionOutputStatus::TransportError;
        bool physicalFallbackReleased = false;
    };

    inline MouseOwnerReleaseResult ReleaseMouseOwnerWithPhysicalFallback(
        int button,
        OW::OutputOwnerSource ownerSource,
        const char* ownerKey,
        std::uint64_t expectedGeneration) {
        MouseOwnerReleaseResult result{};
        result.ownerReleaseStatus =
            OW::ReleaseMouseButtonActionStateOrPhysicalFallback(
            button,
            ownerSource,
            ownerKey,
            expectedGeneration,
            &result.physicalFallbackReleased);
        return result;
    }

    inline MouseOwnerReleaseResult ReleaseMouseOwnerAfterPhysicalMask(
        int button,
        OW::OutputOwnerSource ownerSource,
        const char* ownerKey,
        std::uint64_t expectedGeneration,
        bool physicalDown,
        bool physicalMaskConfirmed) {
        if (!physicalDown || physicalMaskConfirmed) {
            return ReleaseMouseOwnerWithPhysicalFallback(
                button,
                ownerSource,
                ownerKey,
                expectedGeneration);
        }

        MouseOwnerReleaseResult result{};
        result.ownerReleaseStatus =
            OW::ReleaseMouseButtonActionStateForGeneration(
                button,
                ownerSource,
                ownerKey,
                expectedGeneration);
        return result;
    }

    inline void RecoverMouseAfterMaskedRelease(
        const char* reason,
        int button = 0,
        OW::OutputOwnerSource ownerSource = OW::OutputOwnerSource::GlobalAim,
        const char* ownerKey = kGlobalAimGeneratedFireOwnerKey,
        std::uint64_t expectedGeneration = 0) {
        const V2::Output::OutputRuntimeAppliedState applied =
            V2::Output::ActiveRuntimeSnapshot();
        const std::uint64_t operationGeneration = expectedGeneration != 0
            ? expectedGeneration
            : applied.generation;
        if (operationGeneration == 0 ||
            applied.generation != operationGeneration ||
            !V2::Output::SupportsMouseMask(applied.descriptor)) {
            return;
        }

        const std::string maskLeaseKey = PhysicalMouseMaskLeaseKey(
            ownerSource,
            ownerKey,
            button);
        const int vk = VkForMouseButton(button);
        const bool physicalDown = vk != 0 && IsInputVkDownQuiet(vk);
        const bool physicalMaskConfirmed =
            OW::IsPhysicalMouseMaskLeaseConfirmed(
                maskLeaseKey,
                ownerSource);
        Diagnostics::Aim("fire.recover_mouse reason=%s button=%d stage=owner_release physicalDown=%d maskConfirmed=%d",
            reason ? reason : "unknown",
            button,
            physicalDown ? 1 : 0,
            physicalMaskConfirmed ? 1 : 0);
        const MouseOwnerReleaseResult release =
            ReleaseMouseOwnerAfterPhysicalMask(
            button,
            ownerSource,
            ownerKey,
            operationGeneration,
            physicalDown,
            physicalMaskConfirmed);
        Diagnostics::Aim(
            "fire.recover_mouse ownerReleaseStatus=%d physicalFallbackReleased=%d",
            static_cast<int>(release.ownerReleaseStatus),
            release.physicalFallbackReleased ? 1 : 0);
        OW::RuntimeWorkerSleep(1);
        const bool maskReleased = OW::ReleasePhysicalMouseMaskLease(
            maskLeaseKey,
            ownerSource,
            operationGeneration);
        Diagnostics::Aim(
            "fire.recover_mouse mask_owner_release reason=%s ok=%d",
            reason ? reason : "unknown",
            maskReleased ? 1 : 0);
    }

    inline void RecoverHanzoPostFireMouseState(
        OW::OutputOwnerSource ownerSource = OW::OutputOwnerSource::GlobalAim,
        const char* ownerKey = kGlobalAimGeneratedFireOwnerKey,
        std::uint64_t expectedGeneration = 0) {
        const V2::Output::OutputRuntimeAppliedState applied =
            V2::Output::ActiveRuntimeSnapshot();
        const std::uint64_t operationGeneration = expectedGeneration != 0
            ? expectedGeneration
            : applied.generation;
        if (operationGeneration == 0 ||
            applied.generation != operationGeneration ||
            !V2::Output::SupportsMouseMask(applied.descriptor)) {
            return;
        }

        RecoverMouseAfterMaskedRelease(
            "hanzo_post_fire", 0, ownerSource, ownerKey, operationGeneration);
        OW::RuntimeWorkerSleep(8);
        RecoverMouseAfterMaskedRelease(
            "hanzo_post_fire_delayed", 0, ownerSource, ownerKey, operationGeneration);
    }

    inline bool ReleaseDmaMouseKey(
        uint32_t key,
        DWORD sleep_ms = 10,
        bool allowPhysicalMask = true,
        OW::OutputOwnerSource ownerSource = OW::OutputOwnerSource::GlobalAim,
        const char* ownerKey = kGlobalAimGeneratedFireOwnerKey,
        std::uint64_t expectedGeneration = 0, DWORD* submittedAt = nullptr) {
        const std::uint64_t operationGeneration = expectedGeneration != 0
            ? expectedGeneration
            : V2::Output::ActiveRuntimeSnapshot().generation;
        int button = -1;
        if (OW::DmaKeyToMouseButton(key, button)) {
            const uint32_t physicalMask = PhysicalMouseMaskForButton(button);
            const std::string maskLeaseKey = PhysicalMouseMaskLeaseKey(
                ownerSource,
                ownerKey,
                button);
            const int vk = VkForMouseButton(button);
            const bool physicalDown = vk != 0 && IsInputVkDownQuiet(vk);
            const bool masked = allowPhysicalMask &&
                physicalDown &&
                physicalMask != 0 &&
                OW::AcquirePhysicalMouseMaskLease(
                    maskLeaseKey,
                    ownerSource,
                    physicalMask,
                    operationGeneration);
            Diagnostics::Aim("fire.release_mouse keyMask=0x%X button=%d physicalMask=0x%02X physicalDown=%d masked=%d allowMask=%d",
                key,
                button,
                physicalMask,
                physicalDown ? 1 : 0,
                masked ? 1 : 0,
                allowPhysicalMask ? 1 : 0);
            if (masked)
                OW::RuntimeWorkerSleep(1);
            const MouseOwnerReleaseResult release =
                ReleaseMouseOwnerAfterPhysicalMask(
                    button,
                    ownerSource,
                    ownerKey,
                    operationGeneration,
                    physicalDown,
                    masked);
            Diagnostics::Aim(
                "fire.release_mouse ownerReleaseStatus=%d physicalFallbackReleased=%d",
                static_cast<int>(release.ownerReleaseStatus),
                release.physicalFallbackReleased ? 1 : 0);
            const bool accepted = OW::ActionOutputSucceeded(release.ownerReleaseStatus) ||
                release.physicalFallbackReleased;
            if (accepted && submittedAt) *submittedAt = GetTickCount();
            OW::RuntimeWorkerSleep(sleep_ms);
            if (masked) {
                const bool maskReleased =
                    OW::ReleasePhysicalMouseMaskLease(
                        maskLeaseKey,
                        ownerSource,
                        operationGeneration);
                Diagnostics::Aim(
                    "fire.release_mouse mask_owner_release ok=%d",
                    maskReleased ? 1 : 0);
            }
            return accepted;
        } else {
            LogInvalidGeneratedFireKey("charge_release", key);
            return false;
        }
    }

    inline FlickRepeat::SessionIdentity CurrentOrdinaryFlickIdentity();
    inline const char* ReleaseMaskOwner(int button) {
        static const char* keys[]={"aim.release.physical.left","aim.release.physical.right","aim.release.physical.middle"};
        return keys[(std::clamp)(button,0,2)];
    }
    inline bool ResetAimCharge(RuntimeState& state,bool requireSubmission) {
        if(!state.releaseOwnedDown) return true;
        const auto status=OW::ReleaseMouseButtonActionStateOrPhysicalFallback(state.releaseOwnedButton,
            OW::OutputOwnerSource::GlobalAim,kGlobalAimGeneratedFireOwnerKey,state.releaseOutputGeneration);
        if(!OW::ActionOutputSucceeded(status) &&
            V2::Output::ActiveRuntimeSnapshot().generation==state.releaseOutputGeneration) return false;
        state.releaseOwnedDown=false;state.releaseOwnedButton=-1;state.releaseChargeStarted=0;return !requireSubmission||OW::ActionOutputSucceeded(status);
    }
    inline void CancelConfiguredAimShot(RuntimeState& state) {
        state.releasePending=false;state.releaseNeedsActivationUp=true;
        if(ResetAimCharge(state)) chargedAimPreset.reset();
    }
    inline void ObserveReleaseFireInput(RuntimeState& state,bool cleanup=false) {
        const auto generation=V2::Output::ActiveRuntimeSnapshot().generation;
        const auto physical=V2::Output::ActivePhysicalInput();
        for(int button=0;button<3;++button) {
            auto& press=state.releasePresses[button];
            const bool down=physical.available ? (physical.buttons&PhysicalMouseMaskForButton(button))!=0 : press.down;
            if(press.masked && (!down||!press.consumed||cleanup||press.generation!=generation)) {
                if(OW::ReleasePhysicalMouseMaskLease(ReleaseMaskOwner(button),OW::OutputOwnerSource::GlobalAim,press.generation)
                    || press.generation!=generation) press.masked=false;
            }
            if(physical.available) press.Observe(down,GetTickCount());
        }
        if(cleanup) CancelConfiguredAimShot(state);
    }
    inline bool AimModeStructureCurrent() {
        const int id = OW::Config::View_activeBehaviorRef().presetId;
        if (id < 0) return true;
        const auto latest = OW::Config::SnapshotConfigValues();
        for (const auto& mode : latest->behaviorPresets.Read()) {
            if (mode.id == id) {
                const auto& active = OW::Config::View_activeResolvedBehaviorPreset();
                return OW::Remake::LegacyBehaviorIndexFromKind(mode.behavior) == OW::Config::View_aimBehavior() &&
                       mode.engagementGate == active.engagementGate &&
                       mode.planner == active.planner &&
                       mode.renderer == active.renderer;
            }
        }
        return false;
    }
    inline void MaintainConfiguredAimShot(RuntimeState& state) {
        ObserveReleaseFireInput(state);
        const auto session=CurrentOrdinaryFlickIdentity();
        const auto* tuning=OW::Config::ActiveSlotBehaviorTuning();
        const int mode=OW::Config::View_activeBehaviorRef().presetId,behavior=OW::Config::View_aimBehavior();
        const int method=OW::Config::ActiveRuleMotionMethod();
        const bool release=tuning&&tuning->releaseToFire,automatic=tuning&&tuning->autoCharge;
        const bool afterKeyUp=UsesReleaseKeyUpExecution();
        const bool rawDown=IsAimActivationKeyDown();
        const bool changed=state.releaseIdentified && (state.releaseSession!=session||state.releaseMode!=mode||
            state.releaseBehavior!=behavior||state.releaseMethod!=method||state.releaseConfigured!=release||
            state.releaseAutomatic!=automatic||state.releaseAfterKeyUp!=afterKeyUp||
            (state.releaseOwnedDown&&state.releaseOutputGeneration!=V2::Output::ActiveRuntimeSnapshot().generation));
        if(changed) {
            // Ordinary Slot selection must not acquire the release-shot rearm latch.
            if(state.releaseConfigured || release || state.releaseOwnedDown || state.releasePending || chargedAimPreset)
                CancelConfiguredAimShot(state);
            state.releaseShotLatched=false;
        }
        const bool keySampleAvailable = !KeyState::IsDmaKeyStateReady() ||
            KeyState::SampleVk(OW::get_bind_id(OW::Config::View_aim_key())).available;
        if(!keySampleAvailable) {
            CancelConfiguredAimShot(state);
        } else if(!rawDown && !state.releasePending) {
            if(afterKeyUp && state.releaseActivationDown && state.releaseOwnedDown &&
                !changed && !state.releaseNeedsActivationUp) {
                state.releasePending=true;state.releaseActionStarted=GetTickCount();
                state.releaseAimReportTick=0;state.releaseChargeWaitLogged=false;
                state.releaseShotLatched=false;ProjectFireCycleShot(state, false);
                OW::ResetAimSmoothingState();
                Diagnostics::Info("[V3 shot] release.execute mode=%d slot=%d charge=%.2f chargeMs=%lu",mode,session.slotIndex,
                    OW::ReadWeaponChargePercent(LocalEntity(),OW::Config::View_aimbotAttack()),
                    static_cast<unsigned long>(GetTickCount()-state.releaseChargeStarted));
            } else {
                if(ResetAimCharge(state)) chargedAimPreset.reset();
                state.releaseShotLatched=false;state.releaseNeedsActivationUp=false;
            }
        } else if(rawDown && !state.releaseActivationDown && !state.releasePending) {
            state.releaseShotLatched=false;
        }
        if(keySampleAvailable) state.releaseActivationDown=rawDown;
        state.releaseIdentified=true;state.releaseSession=session;state.releaseMode=mode;
        state.releaseBehavior=behavior;state.releaseMethod=method;state.releaseConfigured=release;
        state.releaseAutomatic=automatic;state.releaseAfterKeyUp=afterKeyUp;
    }
    inline bool PrepareAimCharge(RuntimeState& state) {
        ObserveReleaseFireInput(state);
        const auto* tuning=OW::Config::ActiveSlotBehaviorTuning();
        if(!tuning||!tuning->releaseToFire||!tuning->autoCharge) return true;
        const auto runtime=V2::Output::ActiveRuntimeSnapshot();
        if(OW::Config::aimDryRun||!OW::CurrentOutputRuntimeState().outputGateOpen||!OW::RuntimeWorkersRunning()||!OW::HasFreshViewMatrices()||
           (!IsAimActivationKeyDown()&&!state.releasePending)||!GlobalAimFirePolicyAllowsGeneratedFire()||IsLocalReloading()||
           state.releaseNeedsActivationUp||!AimModeStructureCurrent()||
           OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim)) {ResetAimCharge(state);return false;}
        if(state.releaseShotLatched&&(UsesReleaseKeyUpExecution()||!IsKeepFiringFirePolicy())) return false;
        if(state.releasePending&&!state.releaseOwnedDown) return false;
        const auto local=LocalEntity();const auto* weapon=OW::ResolveWeaponSpec(local.HeroID,OW::Config::View_aimbotAttack());
        const int button=OW::ResolveGeneratedFireMouseButton(weapon,OW::Config::View_aimbotAttack());
        const auto physical=V2::Output::ActivePhysicalInput();
        const bool physicallyHeld=physical.available ? (physical.buttons&PhysicalMouseMaskForButton(button))!=0 :
            (!state.releaseOwnedDown && IsInputVkDownQuiet(VkForMouseButton(button)));
        if(button<0||button>2||OW::get_bind_id(OW::Config::View_aim_key())==VkForMouseButton(button)) return false;
        if(physicallyHeld) {ResetAimCharge(state);state.releaseNeedsActivationUp=true;return false;}
        if(state.releaseOwnedDown) return state.releaseOwnedButton==button&&state.releaseOutputGeneration==runtime.generation;
        const auto status=OW::SendMouseButtonActionState(button,true,OW::OutputOwnerSource::GlobalAim,
            kGlobalAimGeneratedFireOwnerKey,runtime.generation);
        if(!OW::ActionOutputSucceeded(status)) return false;
        state.releaseOwnedDown=true;state.releaseOwnedButton=button;
        state.releaseChargeStarted=GetTickCount();state.releaseOutputGeneration=runtime.generation;
        Diagnostics::Info("[V3 shot] charge.begin button=%d mode=%d",button,state.releaseMode);return true;
    }
    inline bool SubmitConfiguredAimShot(OW::OutputOwnerSource source,const char* owner,bool requireNewPress,DWORD* submittedAt,
                                        bool releaseAtCrosshair=false) {
        if(!activeAimShotState||!OW::RuntimeWorkersRunning()||!OW::HasFreshViewMatrices()||
           OW::Config::aimDryRun||!GeneratedFireAllowedForSource(source)||!AimModeStructureCurrent()) return false;
        if(source==OW::OutputOwnerSource::GlobalAim && !ContourSubmissionAllowed()) {
            if (OW::Config::aimVerboseLog) {
                static DWORD lastContourRejectLogTick = 0;
                const DWORD now = GetTickCount();
                if (lastContourRejectLogTick == 0 || now - lastContourRejectLogTick >= 100) {
                    lastContourRejectLogTick = now;
                    Diagnostics::Aim("fire.submit rejected reason=leak_shot_not_fresh_or_consumable");
                }
            }
            return false;
        }
        // Finding #3 fix: enforce unified Phase 2 auto-fire gate (Engageable, reactionRemainingMs==0,
        // and Fresh Clear under Hybrid) at final GlobalAim submission; manual/physical shots bypass this.
        if (source == OW::OutputOwnerSource::GlobalAim) {
            const auto lastCandidate = OW::TargetingDetail::SnapshotLastTargetCandidate();
            if (!OW::CandidateAutoFireGateAllowed(lastCandidate)) {
                return false;
            }
        }
        auto& state=*activeAimShotState;ObserveReleaseFireInput(state);
        if(state.releaseNeedsActivationUp) return false;
        const auto local=LocalEntity();const auto* weapon=OW::ResolveWeaponSpec(local.HeroID,OW::Config::View_aimbotAttack());
        const auto* tuning=OW::Config::ActiveSlotBehaviorTuning();
        const auto key=OW::ResolveGeneratedFireKeyMask(weapon,OW::Config::View_aimbotAttack());
        const int behavior=OW::Config::View_aimBehavior();
        if(!tuning||!tuning->releaseToFire || (behavior!=1&&behavior!=2&&behavior!=4))
            return ClickDmaMouseKey(key,10,source,owner,requireNewPress,submittedAt);
        const int button=OW::ResolveGeneratedFireMouseButton(weapon,OW::Config::View_aimbotAttack());
        if(button<0||button>2) return false;
        const auto runtime=V2::Output::ActiveRuntimeSnapshot();bool accepted=false;
        if(tuning->autoCharge) {
            if(UsesReleaseKeyUpExecution()&&!state.releasePending) return false;
            if(!PrepareAimCharge(state)) return false;
            const float charge=OW::ReadWeaponChargePercent(local,OW::Config::View_aimbotAttack());
            if(!releaseAtCrosshair && !OW::AimReleaseFire::ChargeReady(charge,
                tuning->minCharge,GetTickCount()-state.releaseChargeStarted,tuning->chargeFallbackMs)) {
                if(state.releasePending&&!state.releaseChargeWaitLogged) {
                    state.releaseChargeWaitLogged=true;
                    Diagnostics::Info("[V3 shot] release.wait_charge value=%.2f minimum=%.2f chargeMs=%lu fallbackMs=%.0f",
                        charge,tuning->minCharge,static_cast<unsigned long>(GetTickCount()-state.releaseChargeStarted),tuning->chargeFallbackMs);
                }
                return false;
            }
            accepted=ResetAimCharge(state,true);
        } else {
            auto& press=state.releasePresses[button];
            if(!press.Ready()||!V2::Output::ActivePhysicalInput().available||!V2::Output::SupportsMouseMask(runtime.descriptor)||
               !OW::AimReleaseFire::ChargeReady(OW::ReadWeaponChargePercent(local,OW::Config::View_aimbotAttack()),
                  tuning->minCharge,GetTickCount()-press.started,tuning->chargeFallbackMs)) return false;
            if(!OW::AcquirePhysicalMouseMaskLease(ReleaseMaskOwner(button),source,PhysicalMouseMaskForButton(button),runtime.generation)) return false;
            press.masked=true;press.generation=runtime.generation;
            OW::RuntimeWorkerSleep(1);
            const auto result=ReleaseMouseOwnerAfterPhysicalMask(button,source,owner,runtime.generation,true,true);
            accepted=OW::ActionOutputSucceeded(result.ownerReleaseStatus)||result.physicalFallbackReleased;
            press.Submitted(accepted);
            if(!accepted && OW::ReleasePhysicalMouseMaskLease(ReleaseMaskOwner(button),source,runtime.generation)) press.masked=false;
        }
        if(accepted) {
            state.releaseShotLatched=true;if(submittedAt) *submittedAt=GetTickCount();
            if(state.releasePending) {
                state.releasePending=false;chargedAimPreset.reset();
                state.releaseNeedsActivationUp=IsAimActivationKeyDown();
            }
            Diagnostics::Info("[V3 shot] submitted action=release automatic=%d button=%d mode=%d",tuning->autoCharge?1:0,button,state.releaseMode);
        }
        return accepted;
    }

    inline bool ShouldReleaseChargedFire(const OW::c_entity& local, const OW::WeaponSpec* weapon) {
        if (!weapon || weapon->firePolicy.type != OW::FirePolicyType::ChargeRelease)
            return false;

        return !(local.HeroID == OW::eHero::HERO_HANJO && local.skill2act);
    }

    inline bool ShouldSkipChargeReleaseForHeldActivation(const OW::c_entity& local,
                                                         const OW::WeaponSpec* weapon,
                                                         uint32_t fireKey,
                                                         const char* source) {
        if (!ShouldReleaseChargedFire(local, weapon))
            return false;

        int fireButton = -1;
        if (!OW::DmaKeyToMouseButton(fireKey, fireButton))
            return false;

        const int fireVk = VkForMouseButton(fireButton);
        const int activationVk = OW::get_bind_id(OW::Config::View_aim_key());
        if (fireVk <= 0 || activationVk != fireVk)
            return false;

        if (!IsInputVkDownQuiet(fireVk))
            return false;

        Diagnostics::Aim("fire.charge_release skip reason=held_activation_passthrough source=%s hero=0x%llX action=%d weapon=%s keyMask=0x%X button=%d aimKey=%d vk=0x%X",
            source ? source : "unknown",
            static_cast<unsigned long long>(local.HeroID),
            OW::Config::View_aimbotAttack(),
            weapon ? weapon->weaponId.data() : "none",
            fireKey,
            fireButton,
            OW::Config::View_aim_key(),
            fireVk);
        return true;
    }

    inline bool FireConfiguredAction(
        const OW::c_entity& local,
        DWORD sleep_ms = 10,
        OW::OutputOwnerSource ownerSource = OW::OutputOwnerSource::GlobalAim,
        const char* ownerKey = kGlobalAimGeneratedFireOwnerKey) {
        if (!OW::RuntimeWorkersRunning() || !OW::HasFreshViewMatrices())
            return false;
        if (!GeneratedFireAllowedForSource(ownerSource))
            return false;
        const OW::WeaponSpec* weapon = OW::ResolveWeaponSpec(local.HeroID, OW::Config::View_aimbotAttack());
        const uint32_t fireKey = OW::ResolveGeneratedFireKeyMask(weapon, OW::Config::View_aimbotAttack());
        if (fireKey == 0)
            return false;

        DWORD actionDuration = sleep_ms;
        if (weapon) {
            switch (weapon->firePolicy.type) {
            case OW::FirePolicyType::ReleaseAfterDelay:
                if (weapon->firePolicy.releaseDelayMs > 0.0f)
                    actionDuration = static_cast<DWORD>(std::clamp(weapon->firePolicy.releaseDelayMs, 0.0f, 5000.0f));
                break;
            case OW::FirePolicyType::TimedBurst:
                if (weapon->firePolicy.burstDurationMs > 0.0f)
                    actionDuration = static_cast<DWORD>(std::clamp(weapon->firePolicy.burstDurationMs, 0.0f, 5000.0f));
                break;
            default:
                break;
            }
        }

        if (ShouldReleaseChargedFire(local, weapon)) {
            if (ShouldSkipChargeReleaseForHeldActivation(local, weapon, fireKey, "configured"))
                return false;
            Diagnostics::Aim("fire.configured mode=charge_release hero=0x%llX action=%d weapon=%s keyMask=0x%X",
                static_cast<unsigned long long>(local.HeroID),
                OW::Config::View_aimbotAttack(),
                weapon ? weapon->weaponId.data() : "none",
                fireKey);
            return ReleaseDmaMouseKey(
                fireKey, actionDuration, true, ownerSource, ownerKey);
        }

        return ClickDmaMouseKey(fireKey, actionDuration, ownerSource, ownerKey);
    }

    inline bool CurrentTarget(c_entity& target, bool requireVisible = false) {
        // R3 fix: when requireVisible is false, validate hard Stage 0 entity health/freshness
        // without re-evaluating visibility-dependent AimPlan rules that would veto valid Hybrid solutions.
        if (!requireVisible)
            return OW::TryGetTargetEntityStage0(OW::Config::Targetenemyi, target);
        return OW::TryGetTargetEntity(OW::Config::Targetenemyi, target, true);
    }

    bool IsPrimaryTargetSnapshotActionable(const c_entity& target) {
        if (!OW::TargetingDetail::IsRuntimeTargetValidStage0(target)) return false;
        if (target.skill2act && target.HeroID == OW::eHero::HERO_GENJI) return false;
        if (target.skill1act && target.HeroID == OW::eHero::HERO_VENTURE) return false;
        if (!ProtectionFilterPasses(target)) return false;
        return true;
    }

    bool IsPrimaryTargetActionable(c_entity& target) {
        if (!CurrentTarget(target)) return false;
        return IsPrimaryTargetSnapshotActionable(target);
    }

    using OW::AimBridge::TacticalRuntimeStorage;
    using OW::AimBridge::RuntimeTactical;
    using OW::AimBridge::ReadActiveTacticalConfig;
    using OW::AimBridge::SyncTacticalRuntimeConfig;
    using OW::AimBridge::ObserveCandidateTelemetryEvents;
    using OW::AimBridge::RecordTacticalShotTelemetry;
    using OW::AimBridge::RecordTacticalTelemetryDecision;
    using OW::AimBridge::DisarmHumanizerPacer;
    using OW::AimBridge::DispatchHumanizerTailVelocity;
    using OW::AimBridge::PollSoftFadeAutoDisarm;
    using OW::AimBridge::AbortActiveTailAndDisarm;
    using OW::AimBridge::ReadActivePureTriggerConfig;
    using OW::AimBridge::ResetActivePureTriggerState;
    using OW::AimBridge::ResolveBehaviorBoneTick;
    using OW::AimBridge::EvaluateBehaviorTacticalTick;
    using OW::AimBridge::TryDispatchHumanizerMotion;
    using OW::AimBridge::EvaluateTrueCandidateHitWindow;

    inline void ResetTrackingTargetContinuity(RuntimeState& state,
                                              const char* reason,
                                              bool preserveActiveTail = false) {
        const uint64_t previousTargetKey = state.trackingTargetKey;
        const uint64_t previousActorKey = state.trackingTargetActorKey;
        state.trackingTargetKey = 0;
        state.trackingTargetActorKey = 0;
        state.trackingTargetMissingSinceTick = 0;
        state.trackingInDeadzone = false;
        state.hitboxMotionAssist.Reset();
        RuntimeTactical().engine.InitiationGate().Reset();
        RuntimeTactical().engine.MicroOffset().Reset();
        RuntimeTactical().boneResolver.ContinuousAnchor().Reset();
        RuntimeTactical().acquireRamp.Reset();
        if (!preserveActiveTail) {
            RuntimeTactical().engine.KinematicTail().Reset();
            RuntimeTactical().lastTailStepUs = 0;
            RuntimeTactical().tailSawKeyUp = false;
            RuntimeTactical().tailUsesHumanizer = false;
            RuntimeTactical().firedTargetMissingFrames = 0;
            DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
        }
        OW::ResetAimSmoothingState();
        OW::ResetMouseMoveQuantizationState(
            OW::DefaultMouseMoveQuantizationState());
        if (previousTargetKey != 0 || previousActorKey != 0) {
            Diagnostics::Aim(
                "tracking.target reset reason=%s previousKey=0x%llX previousActor=0x%llX preserveTail=%d",
                reason ? reason : "unknown",
                static_cast<unsigned long long>(previousTargetKey),
                static_cast<unsigned long long>(previousActorKey),
                preserveActiveTail ? 1 : 0);
        }
    }

    inline void PrepareTrackingTargetContinuity(RuntimeState& state,
                                                uint64_t targetKey,
                                                uint64_t actorKey) {
        if (targetKey == 0 && actorKey == 0)
            return;
        if (targetKey == 0)
            targetKey = actorKey;
        if (state.trackingTargetKey == targetKey &&
            state.trackingTargetActorKey == actorKey)
            return;

        const uint64_t previousTargetKey = state.trackingTargetKey;
        const uint64_t previousActorKey = state.trackingTargetActorKey;
        OW::HoldAimSmoothingState();
        OW::ResetMouseMoveQuantizationState(
            OW::DefaultMouseMoveQuantizationState());
        state.trackingTargetKey = targetKey;
        state.trackingTargetActorKey = actorKey;
        state.trackingTargetMissingSinceTick = 0;
        state.trackingInDeadzone = false;
        Diagnostics::Aim(
            "tracking.target change previousKey=0x%llX targetKey=0x%llX previousActor=0x%llX actor=0x%llX",
            static_cast<unsigned long long>(previousTargetKey),
            static_cast<unsigned long long>(targetKey),
            static_cast<unsigned long long>(previousActorKey),
            static_cast<unsigned long long>(actorKey));
    }

    inline bool HoldTrackingTargetDropout(RuntimeState& state,
                                          DWORD nowTick) {
        if (state.trackingTargetKey == 0)
            return false;
        auto& rt = RuntimeTactical();
        const auto tCfg = ReadActiveTacticalConfig();
        const uint64_t nowUs = OW::TargetingDetail::MonotonicNowUs();
        const uint64_t now64 = nowUs / 1000ULL;
        const std::uint64_t connectionEpoch = OW::ProcessConnection::ConnectionEpoch();
        if (state.trackingTargetMissingSinceTick == 0) {
            state.trackingTargetMissingSinceTick = nowTick;
            rt.lastTailStepUs = nowUs;
            OW::HoldAimSmoothingState();
            OW::ResetMouseMoveQuantizationState(
                OW::DefaultMouseMoveQuantizationState());
            bool postKillStarted = false;
            if (tCfg.masterEnabled && tCfg.tailMotion.postKillEnabled) {
                postKillStarted = rt.engine.KinematicTail().BeginDropout(
                    now64, nowUs, tCfg.tailMotion);
                if (postKillStarted) {
                    rt.activeTailConfig = tCfg.tailMotion;
                    rt.tailSawKeyUp = false;
                    rt.tailUsesHumanizer = OW::Config::IsHumanizerMotionActive();
                }
            }
            if (OW::Config::IsHumanizerMotionActive() && !postKillStarted) {
                DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
            }
        } else {
            OW::PrimeAimSmoothingClock();
        }

        // Smooth human post-kill inertia glide (90-160ms perception lag, exponential tau=45-70ms),
        // yielding in 1 frame on raw human residual (NEVER target-scoped reverseBreakTriggered).
        if (OW::RuntimeMouseMoveOwnership().IsPacerSoftMuted()) {
            AbortActiveTailAndDisarm();
            return false;
        }
        if (tCfg.masterEnabled && tCfg.tailMotion.postKillEnabled &&
            rt.engine.KinematicTail().Active() &&
            rt.engine.KinematicTail().ActiveProfile() == OW::Tactical::TailProfile::PostKillDropout) {
            const OW::IntentFrameSnapshot intentSnap = OW::TargetingDetail::SnapshotIntentState();
            const float dtSec = (rt.lastTailStepUs != 0 && nowUs > rt.lastTailStepUs)
                ? std::clamp(static_cast<float>(nowUs - rt.lastTailStepUs) / 1'000'000.0f, 0.0005f, 0.050f)
                : 0.0033f;
            rt.lastTailStepUs = nowUs;
            const auto tailStep = rt.engine.KinematicTail().Step(now64, dtSec, intentSnap);
            if (tailStep.yieldedToHumanResidual) {
                AbortActiveTailAndDisarm();
                ResetTrackingTargetContinuity(state, "post_kill_human_residual_yield");
                return false;
            }
            if (tailStep.active) {
                const bool useHumanizer = rt.tailUsesHumanizer && OW::Config::IsHumanizerMotionActive();
                if (useHumanizer) {
                    if (DispatchHumanizerTailVelocity(tailStep.angularVelRadPerSec, connectionEpoch)) {
                        g_trackingMoves++;
                    }
                } else if (tailStep.angularDeltaRad.Size() > 1e-6f) {
                    const Vector3 localAngle = OW::DirectionToAimEuler(
                        OW::ReadPlayerControllerViewDirection(SDK->g_player_controller));
                    if (!IsZeroVector(localAngle)) {
                        MoveAimDelta(localAngle, localAngle + tailStep.angularDeltaRad, -1, /*fromTail=*/true);
                        g_trackingMoves++;
                    }
                }
            } else {
                rt.tailUsesHumanizer = false;
                if (rt.humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed()) {
                    DisarmHumanizerPacer(OW::Config::IsHumanizerMotionActive()
                        ? OW::Humanizer::HumanizerTransition::SoftFade
                        : OW::Humanizer::HumanizerTransition::HardReset);
                }
            }
        }
        PollSoftFadeAutoDisarm();

        const DWORD holdLimitMs = (tCfg.masterEnabled && tCfg.tailMotion.postKillEnabled)
            ? (std::max)(
                static_cast<DWORD>(OW::TrackingContinuityPolicy::kTargetDropoutGraceMs),
                static_cast<DWORD>(rt.engine.KinematicTail().SampledLagMs()))
            : static_cast<DWORD>(OW::TrackingContinuityPolicy::kTargetDropoutGraceMs);
        if (nowTick - state.trackingTargetMissingSinceTick <= holdLimitMs) {
            return true;
        }
        // Preserve an in-flight 20-30ms SoftFade decay window so it finishes settling and
        // auto-disarms cleanly instead of getting clobbered by HardReset 1ms after tail end.
        ResetTrackingTargetContinuity(state, "target_dropout_timeout", rt.softFadeIssued);
        return false;
    }

    inline uint64_t TwoStageEntityKey(const c_entity& target);

    inline bool IsFiredTargetDeadOrMissing(uint64_t targetKey, uint64_t targetGen) {
        if (targetKey == 0)
            return false;
        const auto frame = OW::consumerFrame ? OW::consumerFrame : OW::SnapshotFrame();
        if (!frame || frame->entities.empty())
            return false;
        auto& rt = RuntimeTactical();
        for (const auto& entity : frame->entities) {
            const uint64_t stableKey = OW::TargetingDetail::StableTargetKey(entity);
            const uint64_t twoStageKey = TwoStageEntityKey(entity);
            if (stableKey != targetKey && twoStageKey != targetKey)
                continue;
            rt.firedTargetMissingFrames = 0;
            if (targetGen != 0 && entity.actor_generation != 0 &&
                entity.actor_generation != targetGen) {
                return true;
            }
            // Genuine elimination only (never treat Genji deflect / Zarya bubble as death).
            if (!entity.Alive || entity.PlayerHealth <= 0.0f) {
                return true;
            }
            return false;
        }
        // Require 2 consecutive missing scans from a non-empty roster to ignore 1-frame DMA glitches.
        return ++rt.firedTargetMissingFrames >= 2u;
    }

    inline void StartPostFireFollowThroughTail(uint64_t firedTargetKey,
                                               uint64_t firedTargetGen,
                                               uint64_t connectionEpoch) {
        auto& rt = RuntimeTactical();
        const auto& activePreset = OW::Config::View_activeResolvedBehaviorPreset();
        const uint64_t nowUs = OW::TargetingDetail::MonotonicNowUs();
        const uint64_t nowMs = nowUs / 1000ULL;
        if (rt.engine.KinematicTail().BeginPostFireFollowThrough(
                nowMs, nowUs, activePreset.tailMotion, firedTargetKey, firedTargetGen)) {
            OW::ResetMouseMoveQuantizationState(OW::DefaultMouseMoveQuantizationState());
            rt.activeTailConfig = activePreset.tailMotion;
            rt.lastTailStepUs = nowUs;
            rt.firedTargetMissingFrames = 0;
            rt.tailUsesHumanizer = OW::Config::IsHumanizerMotionActive();
            const bool keyCurrentlyDown = IsAimKeyPressed() ||
                (UsesReleaseKeyUpExecution() && IsAimActivationKeyDown());
            rt.tailSawKeyUp = !keyCurrentlyDown;
            // Hold 0 velocity during the mandatory 4-8ms submit fence so persistent 1kHz GRU
            // stays warm without pulling the crosshair off the hit window on the firing frame.
            if (rt.tailUsesHumanizer) {
                DispatchHumanizerTailVelocity(Vector3{}, connectionEpoch);
            }
        }
    }

    inline void StepActiveKinematicTail(RuntimeState& state, uint64_t connectionEpoch) {
        (void)state;
        auto& rt = RuntimeTactical();
        auto& tail = rt.engine.KinematicTail();
        const uint64_t nowUs = OW::TargetingDetail::MonotonicNowUs();
        tail.DrainDispatchedMicroTicks(nowUs);

        if (!tail.Active()) {
            PollSoftFadeAutoDisarm();
            return;
        }

        // Hard immediate abort on menu open, reload, skill/sequence preempt, HeroSkill lease/soft-mute, or key re-press.
        if (OW::Config::Menu || OW::Config::OutputSuppressedByMenu() ||
            IsLocalReloading() ||
            OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim) ||
            OW::RuntimeMouseMoveOwnership().IsPacerSoftMuted()) {
            AbortActiveTailAndDisarm();
            return;
        }

        const bool aimKeyDown = IsAimKeyPressed() ||
            (UsesReleaseKeyUpExecution() && IsAimActivationKeyDown());
        if (!aimKeyDown) {
            rt.tailSawKeyUp = true;
        } else if (tail.ActiveProfile() == OW::Tactical::TailProfile::TrackingRelease ||
                   rt.tailSawKeyUp) {
            AbortActiveTailAndDisarm();
            return;
        }

        const uint64_t nowMs = nowUs / 1000ULL;
        // Seamless 15-50ms kill upgrade: PostFireFollowThrough -> PostKillDropout using
        // exact instantaneous remaining velocity.
        if (tail.ActiveProfile() == OW::Tactical::TailProfile::PostFireFollowThrough &&
            tail.FiredTargetKey() != 0 &&
            IsFiredTargetDeadOrMissing(tail.FiredTargetKey(), tail.FiredTargetGen())) {
            (void)tail.TryUpgradePostFireToPostKill(nowMs, rt.activeTailConfig);
        }

        const OW::IntentFrameSnapshot intentSnap = OW::TargetingDetail::SnapshotIntentState();
        const float dtSec = (rt.lastTailStepUs != 0 && nowUs > rt.lastTailStepUs)
            ? std::clamp(static_cast<float>(nowUs - rt.lastTailStepUs) / 1'000'000.0f, 0.0005f, 0.050f)
            : 0.0033f;
        rt.lastTailStepUs = nowUs;

        const auto step = tail.Step(nowMs, dtSec, intentSnap);
        if (step.yieldedToHumanResidual) {
            AbortActiveTailAndDisarm();
            return;
        }

        if (step.active) {
            const bool useHumanizer = rt.tailUsesHumanizer && OW::Config::IsHumanizerMotionActive();
            if (step.inSubmitFence) {
                if (useHumanizer) {
                    DispatchHumanizerTailVelocity(Vector3{}, connectionEpoch);
                }
            } else if (useHumanizer) {
                if (DispatchHumanizerTailVelocity(step.angularVelRadPerSec, connectionEpoch)) {
                    g_trackingMoves++;
                }
            } else if (step.angularDeltaRad.Size() > 1e-6f) {
                const Vector3 localAngle = OW::DirectionToAimEuler(
                    OW::ReadPlayerControllerViewDirection(SDK->g_player_controller));
                if (!IsZeroVector(localAngle)) {
                    MoveAimDelta(localAngle, localAngle + step.angularDeltaRad, -1, /*fromTail=*/true);
                    g_trackingMoves++;
                }
            }
        } else {
            rt.lastTailStepUs = 0;
            rt.tailSawKeyUp = false;
            rt.tailUsesHumanizer = false;
            rt.firedTargetMissingFrames = 0;
            if (rt.humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed()) {
                DisarmHumanizerPacer(OW::Config::IsHumanizerMotionActive()
                    ? OW::Humanizer::HumanizerTransition::SoftFade
                    : OW::Humanizer::HumanizerTransition::HardReset);
            }
        }
        PollSoftFadeAutoDisarm();
    }

    inline Vector3 TrackingSampleAgeCompensatedAimPoint(
        const OW::TargetCandidate& candidate,
        DWORD nowTick) {
        Vector3 target = candidate.aimPoint;
        // Deconfliction: when the unified read-only Extrapolation engine already compensated
        // sample age + local pipeline latency coherently with NativeHitWindowInput, bypass
        // the legacy 0.03m / GetTickCount() ad-hoc offset to prevent double-extrapolation.
        if (candidate.extrapolation.active) {
            return target;
        }
        if (!candidate.valid || IsZeroVector(target) ||
            candidate.motion.kind == OW::EntityMotionState::Kind::TeleportOrInvalid) {
            return target;
        }

        const Vector3 velocity = candidate.motion.worldVelocity;
        if (!std::isfinite(velocity.X) || !std::isfinite(velocity.Y) ||
            !std::isfinite(velocity.Z)) {
            return target;
        }
        const float speed = velocity.Size();
        if (!std::isfinite(speed) || speed <= 0.01f || speed > 75.0f)
            return target;

        const DWORD sampleTick = candidate.entitySnapshot.position_sample_tick_ms != 0
            ? candidate.entitySnapshot.position_sample_tick_ms
            : candidate.entitySnapshot.render_sample_tick_ms;
        const float leadSeconds =
            OW::TrackingContinuityPolicy::FreshPositionSampleLeadSeconds(
                nowTick,
                sampleTick);
        Vector3 offset = velocity * leadSeconds;
        constexpr float kMaxTrackingPresentationOffsetMeters = 0.25f;
        const float offsetLength = offset.Size();
        if (!std::isfinite(offsetLength) || offsetLength <= 0.0f)
            return target;
        if (offsetLength > kMaxTrackingPresentationOffsetMeters) {
            offset = offset *
                (kMaxTrackingPresentationOffsetMeters / offsetLength);
        }
        return target + offset;
    }

    struct TwoStageAimPlan {
        Vector3 target{};
        bool active = false;
        bool triggerOpen = true;
        bool innerStage = false;
        int methodOverride = -1;
        float smoothScale = 1.0f;
    };

    inline uint64_t TwoStageEntityKey(const c_entity& target) {
        if (target.address)
            return OW::PresentationTiming::ActorControlKey(target.address,target.actor_generation);
        if (target.LinkBase)
            return target.LinkBase;
        return target.roster_key;
    }

    inline bool ProjectAimPoint(const Vector3& world, Vector2& screen) {
        if (IsZeroVector(world))
            return false;
        const OW::Matrix view = OW::SnapshotViewMatrix();
        return view.WorldToScreen(world, &screen, OW::ScreenSizeSnapshot(), false);
    }

    inline bool ShouldSkipRuleSmoothingForNeuralPlanner() noexcept {
        const auto& preset = OW::Config::View_activeResolvedBehaviorPreset();
        return preset.UsesAbCurvesNeuralPlanner() &&
               OW::Config::IsHumanizerMotionActive() &&
               OW::Humanizer::ActiveHumanizerRuntime().Backend().IsReadyForNeuralPlanner();
    }

    inline void PauseOrdinaryFlickAndDisarm(
        RuntimeState& state,
        OW::Humanizer::HumanizerTransition transition = OW::Humanizer::HumanizerTransition::SoftFade) noexcept {
        PauseOrdinaryFlickMovement(state);
        if (OW::AimBridge::RuntimeTactical().humanizerArmedByBehavior ||
            OW::RuntimeMicroTickPacer().IsArmed()) {
            DisarmHumanizerPacer(transition);
        }
    }

    AimData BuildAimData(const Vector3& world_target,
                                bool accelerated,
                                float smooth,
                                float acceleration,
                                int methodOverride,
                                float bezierSpeedOverride,
                                bool commitSmoothingOutput,
                                bool calculateSmoothing,
                                bool inheritTargetMotion) {
        AimData data{};
        const uint64_t playerControllerBase = SDK->g_player_controller;
        if (!playerControllerBase) {
            Diagnostics::Aim("angle.missing playerControllerBase");
            return data;
        }

        OW::Matrix aimViewMatrix{}, aimViewMatrixXor{};
        OW::GetViewMatricesSnapshot(aimViewMatrix, aimViewMatrixXor);
        const XMFLOAT3 cameraPos = aimViewMatrixXor.get_location();
        const XMFLOAT3 cameraForward = aimViewMatrixXor.get_rotation();

        // PlayerController + playerControllerViewDirectionOffset stores a normalized camera forward direction vector (fx, fy, fz).
        const uint64_t viewDirOffset = OW::PlayerControllerViewDirectionOffset();
        const uint64_t viewDirAddress = playerControllerBase + viewDirOffset;
        Vector3 viewDir = OW::ReadPlayerControllerViewDirection(playerControllerBase);
        float dirLen = sqrtf(viewDir.X * viewDir.X + viewDir.Y * viewDir.Y + viewDir.Z * viewDir.Z);
        const float matrixForwardLen = sqrtf(cameraForward.x * cameraForward.x +
                                             cameraForward.y * cameraForward.y +
                                             cameraForward.z * cameraForward.z);
        const bool memoryViewDirValid =
            std::isfinite(viewDir.X) &&
            std::isfinite(viewDir.Y) &&
            std::isfinite(viewDir.Z) &&
            dirLen > 0.5f &&
            dirLen < 1.5f;
        const bool matrixForwardValid =
            std::isfinite(cameraForward.x) &&
            std::isfinite(cameraForward.y) &&
            std::isfinite(cameraForward.z) &&
            matrixForwardLen > 0.5f &&
            matrixForwardLen < 1.5f;
        char viewDirSourceBuf[48]{};
        std::snprintf(viewDirSourceBuf, sizeof(viewDirSourceBuf), "player_controller+0x%llX",
            static_cast<unsigned long long>(viewDirOffset));
        const char* viewDirSource = viewDirSourceBuf;
        if (!memoryViewDirValid && matrixForwardValid) {
            viewDir = Vector3(cameraForward.x, cameraForward.y, cameraForward.z);
            dirLen = matrixForwardLen;
            viewDirSource = "view_matrix_forward_fallback";
        }
        if (!memoryViewDirValid && !matrixForwardValid) {
            Diagnostics::Aim("angle.missing_valid_viewdir playerControllerBase=0x%llX viewDirAddress=0x%llX mem=(%.6f,%.6f,%.6f) mem_len=%.4f matrix=(%.6f,%.6f,%.6f) matrix_len=%.4f",
                static_cast<unsigned long long>(playerControllerBase),
                static_cast<unsigned long long>(viewDirAddress),
                viewDir.X,
                viewDir.Y,
                viewDir.Z,
                dirLen,
                cameraForward.x,
                cameraForward.y,
                cameraForward.z,
                matrixForwardLen);
            return data;
        }

        // Convert direction vector to pitch/yaw Euler angles (radians).
        // forward=(fx, fy, fz), same yaw convention as GetViewMatricesSnapshot().get_rotation().
        const Vector3 localEuler = OW::DirectionToAimEuler(viewDir);
        const float localPitch = localEuler.X;
        const float localYaw = localEuler.Y;
        data.local_angle = Vector3(localPitch, localYaw, 0.0f);

        if (OW::Config::aimVerboseLog) {
            uint8_t snapBytes[sizeof(Vector3)]{};
            std::memcpy(snapBytes, &viewDir, sizeof(snapBytes));
            char hexBuf[48]{};
            int off = 0;
            for (size_t i = 0; i < sizeof(snapBytes) && off < static_cast<int>(sizeof(hexBuf)) - 4; ++i) {
                off += std::snprintf(hexBuf + off, sizeof(hexBuf) - off, "%02X ", snapBytes[i]);
            }
            Diagnostics::Aim("angle.raw playerControllerBase=0x%llX viewDirAddress=0x%llX source=%s hex_12=%s",
                static_cast<unsigned long long>(playerControllerBase),
                static_cast<unsigned long long>(viewDirAddress),
                viewDirSource,
                hexBuf);
        }

        Diagnostics::Aim("angle.viewdir source=%s playerControllerBase=0x%llX viewDirAddress=0x%llX fx=%.6f fy=%.6f fz=%.6f len=%.4f mem_valid=%d matrix_forward=(%.6f,%.6f,%.6f) matrix_len=%.4f",
            viewDirSource,
            static_cast<unsigned long long>(playerControllerBase),
            static_cast<unsigned long long>(viewDirAddress),
            viewDir.X,
            viewDir.Y,
            viewDir.Z,
            dirLen,
            memoryViewDirValid ? 1 : 0,
            cameraForward.x,
            cameraForward.y,
            cameraForward.z,
            matrixForwardLen);
        Diagnostics::Aim("angle.local_converted pitch_rad=%.6f yaw_rad=%.6f pitch_deg=%.2f yaw_deg=%.2f dir_len=%.4f",
            localPitch,
            localYaw,
            RAD2DEG(localPitch),
            RAD2DEG(localYaw),
            dirLen);

        // Guard: camera not yet resolved (identity or zero translation).
        // Computing angles from a zero camera produces bogus aim direction.
        {
            const float camLen = sqrtf(cameraPos.x * cameraPos.x +
                                       cameraPos.y * cameraPos.y +
                                       cameraPos.z * cameraPos.z);
            if (camLen < 1.0f) {
                Diagnostics::Aim("angle.early_return reason=camera_position_zero_or_near_origin cam=(%.3f,%.3f,%.3f) len=%.3f",
                    cameraPos.x, cameraPos.y, cameraPos.z, camLen);
                return data;
            }
        }
        float dx = world_target.X - cameraPos.x;
        float dy = world_target.Y - cameraPos.y;
        float dz = world_target.Z - cameraPos.z;
        float horizontalDist = sqrtf(dx*dx + dz*dz);
        float distance = sqrtf(dx*dx + dy*dy + dz*dz);
        float pitch = -atan2f(dy, horizontalDist);
        float yaw = atan2f(dx, dz);
        data.target_angle = Vector3(pitch, yaw, 0.0f);

        // Yaw wrapping: crosshair delta must take the shortest arc across  PI.
        {
            float yawDelta = data.target_angle.Y - data.local_angle.Y;
            const float rawYawDelta = yawDelta;
            while (yawDelta >  M_PI_F) yawDelta -= 2.0f * M_PI_F;
            while (yawDelta < -M_PI_F) yawDelta += 2.0f * M_PI_F;
            data.target_angle.Y = data.local_angle.Y + yawDelta;
            Diagnostics::Aim("angle.wrap raw_yaw_delta=%.9f wrapped_yaw_delta=%.9f local_yaw=%.9f raw_target_yaw=%.9f wrapped_target_yaw=%.9f",
                rawYawDelta,
                yawDelta,
                data.local_angle.Y,
                yaw,
                data.target_angle.Y);
        }

        Diagnostics::Aim("angle.compute world_target=(%.9f,%.9f,%.9f) camera=(%.9f,%.9f,%.9f) direction=(%.9f,%.9f,%.9f) distance=%.9f horizontal=%.9f camera_forward=(%.9f,%.9f,%.9f) local_angle=(%.9f,%.9f,%.9f) target_angle_rad=(%.9f,%.9f,%.9f) local_angle_deg=(%.6f,%.6f,%.6f) target_angle_deg=(%.6f,%.6f,%.6f)",
            world_target.X,
            world_target.Y,
            world_target.Z,
            cameraPos.x,
            cameraPos.y,
            cameraPos.z,
            dx,
            dy,
            dz,
            distance,
            horizontalDist,
            cameraForward.x,
            cameraForward.y,
            cameraForward.z,
            data.local_angle.X,
            data.local_angle.Y,
            data.local_angle.Z,
            data.target_angle.X,
            data.target_angle.Y,
            data.target_angle.Z,
            RAD2DEG(data.local_angle.X),
            RAD2DEG(data.local_angle.Y),
            RAD2DEG(data.local_angle.Z),
            RAD2DEG(data.target_angle.X),
            RAD2DEG(data.target_angle.Y),
            RAD2DEG(data.target_angle.Z));
        Diagnostics::Aim("angle.coordinate_check localAngleLen=%.9f targetAngleLen=%.9f cameraForwardLen=%.9f expected=local_and_target_are_euler_radians camera_forward_is_direction_vector",
            data.local_angle.Size(),
            data.target_angle.Size(),
            sqrtf(cameraForward.x * cameraForward.x + cameraForward.y * cameraForward.y + cameraForward.z * cameraForward.z));
        if (!std::isfinite(distance) || distance <= 0.0001f ||
            !std::isfinite(data.local_angle.X) ||
            !std::isfinite(data.local_angle.Y) ||
            !std::isfinite(data.target_angle.X) ||
            !std::isfinite(data.target_angle.Y)) {
            Diagnostics::Aim("angle.compute warning possible_coordinate_or_read_issue distance=%.9f local_angle=(%.9f,%.9f,%.9f) target_angle=(%.9f,%.9f,%.9f)",
                distance,
                data.local_angle.X,
                data.local_angle.Y,
                data.local_angle.Z,
                data.target_angle.X,
                data.target_angle.Y,
                data.target_angle.Z);
        }
        const int behavior = OW::Config::ClampAimBehaviorIndex(OW::Config::View_aimBehavior());
        if (!calculateSmoothing) {
            data.local_pos = CameraPosition();
            data.valid = std::isfinite(distance) && distance > 0.0001f &&
                std::isfinite(data.local_angle.X) && std::isfinite(data.local_angle.Y) &&
                std::isfinite(data.target_angle.X) && std::isfinite(data.target_angle.Y);
            return data;
        }
        const int dispatchMethod = methodOverride >= 0
            ? OW::Config::ClampAimMethodIndex(methodOverride)
            : OW::Config::AimBehaviorMethod(behavior);
        const float dispatchAcceleration = accelerated ? acceleration : 0.0f;
        data.smoothed_angle = OW::SmoothDispatchWithMethod(
            data.local_angle,
            data.target_angle,
            smooth,
            dispatchAcceleration,
            dispatchMethod,
            bezierSpeedOverride,
            commitSmoothingOutput,
            -1.0f,
            inheritTargetMotion
        );
        const Vector3 rawDelta = data.target_angle - data.local_angle;
        const Vector3 smoothDelta = data.smoothed_angle - data.local_angle;
        Diagnostics::Aim("angle.smooth raw_delta=(%.9f,%.9f,%.9f) raw_delta_len=%.9f smoothed_angle=(%.9f,%.9f,%.9f) smooth_delta=(%.9f,%.9f,%.9f) smooth_delta_len=%.9f smooth_input=%.9f accelerated=%d acceleration=%.9f",
            rawDelta.X,
            rawDelta.Y,
            rawDelta.Z,
            rawDelta.Size(),
            data.smoothed_angle.X,
            data.smoothed_angle.Y,
            data.smoothed_angle.Z,
            smoothDelta.X,
            smoothDelta.Y,
            smoothDelta.Z,
            smoothDelta.Size(),
            smooth,
            accelerated ? 1 : 0,
            dispatchAcceleration);
        data.local_pos = CameraPosition();
        data.valid = std::isfinite(distance) && distance > 0.0001f &&
            std::isfinite(data.smoothed_angle.X) && std::isfinite(data.smoothed_angle.Y);
        return data;
    }

    inline void ArmDelayedShot(RuntimeState& state) {
        if (!OW::Config::hitboxdelayshoot) return;
        if (FireCycleShotIssued(state) || !IsAimKeyPressed()) {
            state.dodelay = true;
            state.hitbotdelaytime = 0;
        }
    }

    inline void PrimeDelayedShot(RuntimeState& state) {
        if (state.dodelay && !OW::Config::doingdelay) {
            state.hitbotdelaytime = GetTickCount();
            state.dodelay = false;
        }
    }

    inline bool DelayedShotTimedOut(RuntimeState& state) {
        if (IsSingleShotFirePolicy() || !OW::Config::hitboxdelayshoot || state.hitbotdelaytime == 0)
            return false;
        state.afterdelaytime = GetTickCount();
        return state.afterdelaytime - state.hitbotdelaytime > OW::Config::hiboxdelaytime &&
               !OW::Config::doingdelay;
    }

    inline DWORD ResolveCurrentWeaponCadenceIntervalMs(int attackAction = OW::Config::View_aimbotAttack()) {
        const WeaponCadenceTable& cadenceTable = RuntimeWeaponCadenceTable();
        static std::once_flag cadenceStatusLog;
        std::call_once(cadenceStatusLog, [&cadenceTable] {
            Diagnostics::Info("Weapon cadence compiled catalog. runtimeRows=%zu discreteIntervals=%zu",
                cadenceTable.Size(), cadenceTable.DiscreteIntervalCount());
        });

        const c_entity local = LocalEntity();
        const WeaponSpec* weapon = ResolveWeaponSpec(local.HeroID, attackAction);
        if (!weapon)
            return 0;

        const WeaponCadenceEntry* cadence = cadenceTable.Find(weapon->weaponId);
        if (!cadence || !cadence->triggerCycleIntervalMs)
            return 0;

        return static_cast<DWORD>(std::lround(std::clamp(
            *cadence->triggerCycleIntervalMs,
            1.0f,
            60000.0f)));
    }

    inline DWORD DefaultMagneticShotIntervalMs() {
        const DWORD weaponCadenceMs = ResolveCurrentWeaponCadenceIntervalMs();
        if (weaponCadenceMs > 0)
            return weaponCadenceMs;

        const c_entity local = LocalEntity();
        const WeaponSpec* weapon = ResolveWeaponSpec(local.HeroID, OW::Config::View_aimbotAttack());
        if (!weapon)
            return 250;

        switch (weapon->aimClass) {
        case AimClass::HitscanAuto:
        case AimClass::ProjectileAuto:
        case AimClass::Beam:
            return 100;
        case AimClass::HitscanBurst:
            return 450;
        case AimClass::ProjectileSingle:
            return 350;
        case AimClass::ProjectileExplosive:
            return 500;
        case AimClass::Shotgun:
            return 650;
        case AimClass::HitscanSingle:
        default:
            return 250;
        }
    }

    inline DWORD ResolveFlickRestartDelayMs() {
        const DWORD shotClampMs = static_cast<DWORD>(OW::Config::ClampFlickShotClampMs(
            OW::Config::View_aimbotFlickShotClampMs()));
        const DWORD postFireDelayMs = static_cast<DWORD>(OW::Config::ClampFlickPostFireDelayMs(
            OW::Config::View_aimbotFlickPostFireDelayMs()));
        DWORD restartDelayMs = (std::max)(shotClampMs, postFireDelayMs);
        if (OW::Config::IsMagneticTriggerBehavior(OW::Config::View_aimBehavior())) {
            const float configured = OW::Config::ClampMagneticShotIntervalMs(
                OW::Config::View_aimbotMagneticShotIntervalMs());
            const DWORD magneticIntervalMs = configured > 0.0f
                ? static_cast<DWORD>(configured)
                : DefaultMagneticShotIntervalMs();
            restartDelayMs = (std::max)(restartDelayMs, magneticIntervalMs);
        }
        return restartDelayMs;
    }

    inline AimFirePhase::Tuning MagneticFirePhaseTuning() {
        AimFirePhase::Tuning tuning{};
        tuning.shotIntervalMs = static_cast<float>(ResolveFlickRestartDelayMs());
        tuning.pauseMs = (std::max)(
            OW::Config::ClampMagneticTimingMs(OW::Config::View_aimbotMagneticPostFirePauseMs(), 35.0f),
            OW::Config::ClampFlickPostFireDelayMs(OW::Config::View_aimbotFlickPostFireDelayMs()));
        tuning.recoveryMs = OW::Config::ClampMagneticTimingMs(
            OW::Config::View_aimbotMagneticRecoveryMs(), 90.0f);
        tuning.pauseYawScale = OW::Config::ClampMagneticAxisScale(
            OW::Config::View_aimbotMagneticPostFireYawScale(), 0.35f);
        tuning.pausePitchScale = OW::Config::ClampMagneticAxisScale(
            OW::Config::View_aimbotMagneticPostFirePitchScale(), 0.0f);
        tuning.preFireBoostWindowMs = OW::Config::ClampMagneticTimingMs(
            OW::Config::View_aimbotMagneticPreFireBoostWindowMs(), 45.0f);
        tuning.preFireBoostScale = OW::Config::ClampMagneticBoostScale(
            OW::Config::View_aimbotMagneticPreFireBoostScale());
        return tuning;
    }

    inline AimFirePhase::Phase ResolveMagneticFirePhase(const RuntimeState& state) {
        const bool shotLatched = FireCycleShotIssued(state) && state.lastFlickFireTick != 0;
        const float elapsedMs = shotLatched
            ? static_cast<float>(GetTickCount() - state.lastFlickFireTick)
            : 0.0f;
        return AimFirePhase::Resolve(elapsedMs, shotLatched, MagneticFirePhaseTuning());
    }

    inline void StampFlickFire(RuntimeState& state, DWORD submittedAt = GetTickCount()) {
        state.lastFlickFireTick = submittedAt;
        state.trajectoryWaitEntityKey = 0;
        state.trajectoryWaitStartedTick = 0;
    }

    inline void UpdateFlickShotCooldown(RuntimeState& state) {
        if (!FireCycleShotIssued(state) || !IsKeepFiringFirePolicy())
            return;
        if (state.lastFlickFireTick == 0) {
            ProjectFireCycleShot(state, false);
            return;
        }

        const DWORD elapsed = GetTickCount() - state.lastFlickFireTick;
        if (elapsed >= ResolveFlickRestartDelayMs()) {
            ProjectFireCycleShot(state, false);
        }
    }

    inline bool FlickPostFireLockoutActive(const RuntimeState& state) {
        const DWORD delayMs = static_cast<DWORD>(OW::Config::ClampFlickPostFireDelayMs(
            OW::Config::View_aimbotFlickPostFireDelayMs()));
        if (delayMs == 0 || state.lastFlickFireTick == 0)
            return false;
        return GetTickCount() - state.lastFlickFireTick < delayMs;
    }

    inline float TrackingDeadzoneDampingScale(const Vector3& aimTarget, float* outDistancePixels = nullptr) {
        const float radius = OW::Config::ClampTrackingDeadzonePixels(OW::Config::View_aimbotTrackingDeadzone());
        if (radius <= 0.0f) {
            if (outDistancePixels)
                *outDistancePixels = 0.0f;
            return 1.0f;
        }

        Vector2 screen{};
        if (!ProjectAimPoint(aimTarget, screen)) {
            if (outDistancePixels)
                *outDistancePixels = 0.0f;
            return 1.0f;
        }

        const float distance = OW::TargetingDetail::CrosshairCenter().Distance(screen);
        if (outDistancePixels)
            *outDistancePixels = distance;
        return OW::Config::TrackingDeadzoneDampingScale(distance, radius);
    }

    inline OW::HitboxMotionAssist::Params ResolveHitboxMotionAssistParams() {
        OW::HitboxMotionAssist::Params params{};
        const OW::AimPlan::Motion motion = OW::Config::ActiveBehaviorMotion(0, true);
        params.motionGain = motion.hybridTargetMotionGain;
        params.suddenBoost = motion.hybridSuddenMotionBoost;
        return params;
    }

    inline OW::SkeletonBoneMask ResolveAllowedBoneMaskForCandidate(const c_entity& target, float distance) {
        const bool useExceptionAimPoint = OW::Config::targetAimPlanEnabled &&
            target.Team &&
            OW::Config::selectedAimPlan.overrideAimPoint &&
            (OW::Config::selectedAimHero == 0 || OW::Config::selectedAimHero == target.HeroID);
        const OW::SkeletonBoneMask rawMask =
            OW::Config::slotTargetRules.active && !target.Team
                ? OW::Config::slotTargetRules.allyBoneMask
                : (useExceptionAimPoint
                    ? OW::Config::selectedAimPlan.point.boneMask
                    : OW::Config::View_aimbotBoneMask());
        const OW::AimPriority aimPriority = useExceptionAimPoint
            ? DeriveAimPriorityForBoneMaskOverride(rawMask)
            : OW::ClampAimPriority(
                OW::Config::slotTargetRules.active
                    ? OW::Config::slotTargetRules.aimPriority
                    : OW::Config::aimPriority);
        const bool allowLimbExecute = (aimPriority == OW::AimPriority::HeadThenBody) &&
            target.Team && std::isfinite(target.PlayerHealth) &&
            target.PlayerHealth > 0.0f && target.PlayerHealth <= 45.0f;
        const OW::TargetPipeline::GuidanceBoneLadder ladder =
            OW::TargetPipeline::BuildGuidanceBoneLadder(
                aimPriority,
                rawMask,
                distance,
                OW::Config::View_aimbotMaxHead(),
                allowLimbExecute);
        return GuidanceLadderBoneMask(ladder);
    }

    inline OW::HitboxMotionAssist::Response AdvanceHitboxMotionAssist(
        RuntimeState& state,
        const OW::TargetCandidate& candidate,
        const c_entity& target) {
        OW::HitboxMotionAssist::Sample sample{};
        sample.actorKey = TwoStageEntityKey(target);
        sample.actorGeneration = target.actor_generation;
        sample.sampleTimeUs = target.sample_time_us
            ? target.sample_time_us
            : static_cast<uint64_t>(target.anchor_sample_tick_ms) * 1000ULL;
        sample.bodyPosition = !IsZeroVector(target.pos) ? target.pos : target.chest_pos;
        const bool candidateVelFinite =
            std::isfinite(candidate.motion.worldVelocity.X) &&
            std::isfinite(candidate.motion.worldVelocity.Y) &&
            std::isfinite(candidate.motion.worldVelocity.Z);
        sample.bodyVelocity = candidateVelFinite ? candidate.motion.worldVelocity : target.velocity;
        OW::HitboxMotionAssist::Params params = ResolveHitboxMotionAssistParams();
        if (candidate.extrapolation.active) {
            const auto scale = OW::Extrapolation::ComputeDeconflictedHitboxAssistScale(
                candidate.extrapolation.active,
                candidate.extrapolation.confidence,
                candidate.targetReversalActive || candidate.extrapolation.reversalDetected);
            params.motionGain *= scale.motionGainScale;
            params.suddenBoost = 1.0f + (params.suddenBoost - 1.0f) * scale.suddenBoostScale;
        }
        return OW::HitboxMotionAssist::Advance(
            state.hitboxMotionAssist, sample, params);
    }

    inline bool SlotChargeAndAmmoAllowsFire(const c_entity& local,
                                            int attackAction,
                                            const OW::Config::AimBehaviorTuning* slotTuning,
                                            bool checkEmptyAmmo = true) {
        if (slotTuning && !slotTuning->releaseToFire &&
            OW::HeroSupportsWeaponCharge(local.HeroID, attackAction)) {
            const float heroCap = OW::WeaponChargeSliderMax(local.HeroID);
            const bool chargeGateActive = slotTuning->minCharge > 0.0f ||
                (slotTuning->maxCharge > 0.0f && slotTuning->maxCharge < heroCap - 0.01f);
            if (chargeGateActive) {
                const float curCharge = OW::ReadWeaponChargePercent(local, attackAction);
                if (!OW::WeaponChargeWithinRange(curCharge, slotTuning->minCharge, slotTuning->maxCharge, heroCap))
                    return false;
            }
        }
        if (checkEmptyAmmo) {
            int remainingAmmo = -1;
            if (OW::TryReadCachedLocalAmmo(local, remainingAmmo) && remainingAmmo == 0)
                return false;
        }
        return true;
    }

    inline bool FireHanzo(
        OW::OutputOwnerSource ownerSource = OW::OutputOwnerSource::GlobalAim,
        const char* ownerKey = kGlobalAimGeneratedFireOwnerKey,
        bool requireNewPress = false, DWORD* submittedAt = nullptr);

    inline FlickRepeat::SessionIdentity CurrentOrdinaryFlickIdentity();

    inline bool FirePrimaryNormal(
        OW::OutputOwnerSource ownerSource = OW::OutputOwnerSource::GlobalAim,
        const char* ownerKey = kGlobalAimGeneratedFireOwnerKey,
        bool requireNewPress = false, DWORD* submittedAt = nullptr,
        const FlickRepeat::SessionIdentity* expectedSession = nullptr) {
        if(expectedSession && CurrentOrdinaryFlickIdentity()!=*expectedSession) return false;
        return SubmitConfiguredAimShot(ownerSource,ownerKey,requireNewPress,submittedAt);
    }

    inline bool CompleteReleasedAimAtCrosshair(RuntimeState& state, bool noTarget,
                                               const OW::TargetCandidate* candidate = nullptr,
                                               bool* outFired = nullptr) {
        if (outFired) *outFired = false;
        if(!state.releasePending) return false;
        // Finding #3 fix: never release a program-owned auto-charge shot during PreAim,
        // PeekEmerge ReactionDelayGate, or Hybrid ray observation vacuum.
        if (noTarget || !candidate || !candidate->valid ||
            !OW::CandidateAutoFireGateAllowed(*candidate)) {
            return false;
        }
        // In global Vision mode, Vis=false targets remain eligible for release when
        // fresh contour exposure evidence is active (aligned with ContourSubmissionAllowed).
        if (IsGlobalVisionModeActive() &&
            !candidate->entitySnapshot.Vis &&
            (!candidate->contour.evidence.exposed || !candidate->contour.evidence.fresh)) {
            return false;
        }
        const auto* tuning=OW::Config::ActiveSlotBehaviorTuning();
        if(!tuning || (!noTarget && GetTickCount()-state.releaseActionStarted<
            static_cast<DWORD>(tuning->releaseAimTimeoutMs))) return false;
        DWORD submittedAt=0;
        if(SubmitConfiguredAimShot(OW::OutputOwnerSource::GlobalAim,kGlobalAimGeneratedFireOwnerKey,
                                   false,&submittedAt,true)) {
            StampFlickFire(state,submittedAt);MarkAimShot(state);++g_flickFires;
            if (outFired) *outFired = true;
            Diagnostics::Info("[V3 shot] release.crosshair reason=%s",noTarget?"no_target":"aim_limit");
        }
        // A rejected submission retains the owned press for cleanup/retry and records no shot.
        return true;
    }

    inline void ReportReleasedAimProgress(RuntimeState& state,const AimData& aim,
                                          const Vector3& target,float radius,bool hit) {
        const DWORD now=GetTickCount();
        if(!state.releasePending || (state.releaseAimReportTick && now-state.releaseAimReportTick<100)) return;
        state.releaseAimReportTick=now;
        const float distance=aim.local_pos.DistTo(target);
        Diagnostics::Info("[V3 shot] release.aim elapsedMs=%lu hit=%d errorDeg=%.4f windowDeg=%.4f charge=%.2f",
            static_cast<unsigned long>(now-state.releaseActionStarted),hit?1:0,
            RAD2DEG((aim.target_angle-aim.local_angle).Size()),distance>0?RAD2DEG(radius/distance):0,
            OW::ReadWeaponChargePercent(LocalEntity(),OW::Config::View_aimbotAttack()));
    }

    inline bool FireHanzo(
        OW::OutputOwnerSource ownerSource,
        const char* ownerKey,
        bool requireNewPress, DWORD* submittedAt) {
        if (!OW::RuntimeWorkersRunning() || !OW::HasFreshViewMatrices())
            return false;
        if (!GeneratedFireAllowedForSource(ownerSource))
            return false;
        const std::uint64_t operationGeneration =
            V2::Output::ActiveRuntimeSnapshot().generation;
        const c_entity local = LocalEntity();
        if (local.skill2act) {
            Diagnostics::Aim("hanzo.fire mode=storm_arrow_tap");
            return ClickMouseButton(
                0,
                10,
                ownerSource,
                ownerKey,
                requireNewPress, submittedAt);
        }

        Diagnostics::Aim("hanzo.fire mode=charge_release_no_physical_mask keyMask=0x1");
        const bool accepted = ReleaseDmaMouseKey(
            0x1, 10, false, ownerSource, ownerKey, operationGeneration, submittedAt);
        RecoverHanzoPostFireMouseState(
            ownerSource,
            ownerKey,
            operationGeneration);
        return accepted;
    }

    inline bool IsTriggerKeyPressed(int keySetting) {
        return IsConfiguredAimKeyPressed(keySetting);
    }

    inline bool ResolveCurrentAimSlotPredictionEnabled() {
        const c_entity local = OW::TargetingDetail::SnapshotLocalEntity();
        const WeaponSpec* weapon = OW::ResolveWeaponSpec(local.HeroID, OW::Config::View_aimbotAttack());
        return OW::ResolvePredictionEnabled(
            OW::ClampPredictionOverride(OW::Config::View_aimbotPredictionMode()),
            weapon,
            OW::Config::View_Prediction());
    }

    inline bool InputSequenceBlocksAim(const char* caller,
                                       ExecutionSource requester = ExecutionSource::GlobalAim) {
        if (!OW::ShouldBlockForActiveSequence(requester))
            return false;

        if (requester == ExecutionSource::GlobalAim) {
            DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
        }

        static DWORD lastLogTick = 0;
        const DWORD now = GetTickCount();
        if (lastLogTick == 0 || now - lastLogTick >= 500) {
            const bool heldTriggerReservation =
                requester == ExecutionSource::Trigger &&
                OW::AnyInputSequenceActivationHeld() &&
                !OW::AnyInputSequenceActive();
            Diagnostics::Aim("aim_trigger blocked reason=%s caller=%s",
                heldTriggerReservation ? "sequence_hotkey_held" : "input_sequence_active",
                caller ? caller : "unknown");
            lastLogTick = now;
        }
        return true;
    }

    inline bool RefreshTriggerReloadingState() {
        return IsLocalReloading();
    }

    inline thread_local bool g_triggerNestedInTracking = false;

    struct ScopedNestedTrackingTriggerGuard {
        bool previous = false;
        ScopedNestedTrackingTriggerGuard() noexcept
            : previous(g_triggerNestedInTracking) {
            g_triggerNestedInTracking = true;
        }
        ~ScopedNestedTrackingTriggerGuard() noexcept {
            g_triggerNestedInTracking = previous;
        }
    };

    inline void PollTriggerConfirmedShotRelease(bool forceRelease = false) noexcept {
        auto& rt = RuntimeTactical();
        if (!rt.triggerConfirmedShot.active)
            return;
        if (forceRelease || OW::Config::OutputSuppressedByMenu() ||
            !OW::ProcessConnection::IsConnected() || !OW::RuntimeWorkersRunning()) {
            (void)OW::RuntimeOutputScheduler().Cancel(kTriggerGeneratedFireOwnerKey);
            rt.triggerConfirmedShot.Reset();
            return;
        }
        const bool holdActive = OW::RuntimeOutputScheduler().IsActive(kTriggerGeneratedFireOwnerKey);
        int currentAmmo = -1;
        const bool ammoKnown = OW::TryReadCachedLocalAmmo(LocalEntity(), currentAmmo);
        bool confirmedByAmmo = false;
        if (rt.triggerConfirmedShot.PollShouldReleaseEarly(
                OW::TargetingDetail::MonotonicNowUs(),
                holdActive,
                ammoKnown,
                currentAmmo,
                &confirmedByAmmo)) {
            (void)OW::RuntimeOutputScheduler().Cancel(kTriggerGeneratedFireOwnerKey);
        }
    }

    inline void RunTriggerbot(bool secondary = false, float origin_sens = 0.0f) {
        (void)origin_sens;
        if (secondary)
            return;
        PollTriggerConfirmedShotRelease();
        if (!OW::RuntimeWorkersRunning() || !OW::HasFreshViewMatrices()) {
            ResetActivePureTriggerState();
            return;
        }
        if (InputSequenceBlocksAim("triggerbot", ExecutionSource::Trigger)) {
            PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
            ResetActivePureTriggerState();
            return;
        }

        const int mode = OW::Config::View_triggerbotMode();
        const int keySetting = OW::Config::View_triggerbotKey();
        const float shotInterval = OW::Config::View_triggerbotShotInterval();
        const bool chargeAware = OW::Config::View_triggerbotChargeAware();
        const float minCharge = OW::Config::View_triggerbotMinCharge();
        const float maxCharge = OW::Config::View_triggerbotMaxCharge();
        const bool disableWhileReloading = OW::Config::View_triggerbotDisableWhileReloading();
        const bool ignoreInvisible = OW::Config::View_triggerbotIgnoreInvisible();
        const OW::TriggerBoneMask boneMask = OW::Config::View_triggerbotBoneMask();
        const OW::Tactical::PureTriggerConfig pureCfg = ReadActivePureTriggerConfig();
        bool& toggleActive = OW::Config::triggerbotToggleActive;
        DWORD& lastFireTick = OW::Config::triggerbotLastFireTick;

        // 1. Determine armed state
        bool armed = false;
        switch (mode) {
        case 0: // Hold
            armed = IsTriggerKeyPressed(keySetting);
            break;
        case 1: { // Toggle
            const int bindingVk = OW::get_bind_id(keySetting);
            const KeyState::KeyStateVkSample sample =
                SampleSlotKey(bindingVk);
            static OW::SampledToggleState primaryToggleState{};
            armed = OW::UpdateSampledToggle(
                primaryToggleState, sample.available, sample.down, toggleActive,
                OW::ProcessConnection::ConnectionEpoch(), bindingVk);
            break;
        }
        case 2: // Always
            armed = true;
            break;
        default:
            break;
        }

        if (!armed) {
            PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
            RuntimeTactical().triggerDelayFsm.Reset();
            RuntimeTactical().triggerHeadIntentDefer.Reset();
            return;
        }

        // 2. Optional reload gate (reads cached local snapshot; 0 direct DMA).
        if (disableWhileReloading &&
            OW::Config::ShouldBlockTriggerForReload(
                disableWhileReloading,
                RefreshTriggerReloadingState())) {
            RuntimeTactical().triggerDelayFsm.Reset();
            RuntimeTactical().triggerHeadIntentDefer.Reset();
            static DWORD lastReloadBlockLogTick = 0;
            const DWORD now = GetTickCount();
            if (lastReloadBlockLogTick == 0 || now - lastReloadBlockLogTick >= 500) {
                Diagnostics::Aim("triggerbot blocked reason=reloading lane=primary");
                lastReloadBlockLogTick = now;
            }
            return;
        }

        const int attackAction = OW::AimControl::ResolveTriggerAttackAction(
            secondary, OW::Config::View_aimbotAttack());

        // 3. Shot interval cooldown. A zero slot value means that the
        // weapon cadence table owns the interval; an explicit user value
        // remains the highest-priority override.
        {
            const DWORD now = GetTickCount();
            const float safeShotInterval = std::isfinite(shotInterval)
                ? std::clamp(shotInterval, 0.0f, 100.0f)
                : 0.0f;
            const DWORD intervalMs = safeShotInterval > 0.0f
                ? static_cast<DWORD>(safeShotInterval * 5.0f) // 0-100 -> 0-500 ms
                : ResolveCurrentWeaponCadenceIntervalMs(attackAction);
            if (intervalMs > 0 && lastFireTick != 0 && (now - lastFireTick) < intervalMs)
                return;
        }

        // 4. Find a target whose selected skeleton hitbox is under the crosshair (0 hidden ReactionDelay).
        const bool predit = ResolveCurrentAimSlotPredictionEnabled();
        const auto frame = OW::consumerFrame ? OW::consumerFrame : OW::SnapshotFrame();
        const TargetCandidate triggerTarget = OW::AcquireTriggerTarget(
            *frame, boneMask,
            predit,
            ignoreInvisible,
            false);
        if (!triggerTarget.valid) {
            RuntimeTactical().triggerDelayFsm.Reset();
            RuntimeTactical().triggerHeadIntentDefer.Reset();
            return;
        }

        if (InputSequenceBlocksAim("triggerbot_fire", ExecutionSource::Trigger)) {
            RuntimeTactical().triggerDelayFsm.Reset();
            RuntimeTactical().triggerHeadIntentDefer.Reset();
            return;
        }

        // 5. Charge awareness (Hanzo / Widow / Sojourn / Illari) & empty-magazine guard (0 DMA).
        const c_entity local = LocalEntity();
        int ammoBeforeShot = -1;
        const bool ammoKnownBefore = OW::TryReadCachedLocalAmmo(local, ammoBeforeShot);
        if (disableWhileReloading && ammoKnownBefore && ammoBeforeShot == 0) {
            RuntimeTactical().triggerDelayFsm.Reset();
            RuntimeTactical().triggerHeadIntentDefer.Reset();
            return;
        }
        if (chargeAware && OW::HeroSupportsWeaponCharge(local.HeroID, attackAction)) {
            const float heroCap = OW::WeaponChargeSliderMax(local.HeroID);
            const float charge = OW::ReadWeaponChargePercent(local, attackAction);
            if (!OW::WeaponChargeWithinRange(charge, minCharge, maxCharge, heroCap)) {
                RuntimeTactical().triggerDelayFsm.Reset();
                return;
            }
        }

        // 6. IntentEngine gates (<1us, 0 DMA): Max Sweep Speed Gate + Head-Intent Defer.
        const uint64_t triggerNowUs = OW::TargetingDetail::MonotonicNowUs();
        const OW::IntentFrameSnapshot intentSnap = OW::TargetingDetail::SnapshotIntentState();
        if (pureCfg.maxSweepSpeedGateEnabled) {
            float yawCpr = OW::Config::OutputYawCountsPerRadian();
            float pitchCpr = OW::Config::OutputPitchCountsPerRadian();
            const OW::Config::OutputConversionSnapshot outSnap =
                OW::Config::ReadOutputConversionSnapshot();
            OW::ResolveEffectiveOutputCountsPerRadian(
                outSnap, local.HeroID, frame->view, yawCpr, pitchCpr);
            OW::Tactical::MaxSweepSpeedDecision sweepDec{};
            {
                std::lock_guard<std::mutex> intentLock(OW::TargetingDetail::RuntimeIntentEngineMutex());
                sweepDec = OW::Tactical::EvaluateMaxSweepSpeedGate(
                    OW::TargetingDetail::RuntimeIntentEngineStorage(),
                    triggerNowUs,
                    yawCpr,
                    pitchCpr,
                    intentSnap,
                    pureCfg);
            }
            if (sweepDec.blocked) {
                RuntimeTactical().triggerDelayFsm.Reset();
                RuntimeTactical().triggerHeadIntentDefer.Reset();
                return;
            }
        }

        if (pureCfg.headIntentDeferEnabled) {
            const bool hitIsHead = (triggerTarget.boneId == OW::BONE_HEAD);
            float deltaYawToHeadDeg = 0.0f;
            float deltaPitchToHeadDeg = 0.0f;
            if (!hitIsHead && triggerTarget.triggerHeadVisible) {
                const auto fovSnap = OW::TargetingDetail::SnapshotFovRuntimeContext();
                if (fovSnap.valid) {
                    const Vector3 localEuler = OW::DirectionToAimEuler(fovSnap.forward);
                    const Vector3 headEuler = OW::Remake::UnifiedAimExecutor::ComputeWrappedTargetEuler(
                        fovSnap.camera, triggerTarget.triggerHeadPoint, localEuler);
                    deltaYawToHeadDeg = RAD2DEG(headEuler.Y - localEuler.Y);
                    deltaPitchToHeadDeg = RAD2DEG(headEuler.X - localEuler.X);
                }
            }
            const auto headDec = OW::Tactical::EvaluateHeadIntentDefer(
                RuntimeTactical().triggerHeadIntentDefer,
                triggerNowUs,
                triggerTarget.entityKey,
                boneMask,
                hitIsHead,
                triggerTarget.triggerHeadVisible,
                g_triggerNestedInTracking,
                deltaYawToHeadDeg,
                deltaPitchToHeadDeg,
                intentSnap,
                pureCfg);
            if (headDec.defer) {
                return;
            }
        } else {
            RuntimeTactical().triggerHeadIntentDefer.Reset();
        }

        // 7. Independent Trigger Delay FSM (0ms bypass; non-zero re-verifies fresh crosshair on expiry).
        if (RuntimeTactical().triggerDelayFsm.Evaluate(
                triggerNowUs,
                triggerTarget.entityKey,
                triggerTarget.valid,
                pureCfg) != OW::Tactical::TriggerDelayDecision::FireNow) {
            return;
        }

        // 8. Pure Fire (zero aim motion, zero post-fire axis lock).
        bool accepted = false;
        const DWORD fallbackHoldMs = static_cast<DWORD>(std::lround(pureCfg.clickHoldMaxMs));
        if (local.HeroID == OW::eHero::HERO_HANJO) {
            accepted = FireHanzo(
                OW::OutputOwnerSource::Trigger,
                kTriggerGeneratedFireOwnerKey,
                true);
        } else {
            const OW::WeaponSpec* weapon = OW::ResolveWeaponSpec(local.HeroID, attackAction);
            const uint32_t fireKey = OW::ResolveGeneratedFireKeyMask(
                weapon,
                attackAction);
            accepted = fireKey != 0 && ClickDmaMouseKey(
                fireKey,
                fallbackHoldMs,
                OW::OutputOwnerSource::Trigger,
                kTriggerGeneratedFireOwnerKey,
                true);
            if (accepted) {
                RuntimeTactical().triggerConfirmedShot.BeginShot(
                    triggerNowUs,
                    ammoKnownBefore ? ammoBeforeShot : -1,
                    pureCfg.clickHoldMaxMs,
                    pureCfg.releaseOnShotConfirmed);
            }
        }
        if (!accepted) {
            static DWORD lastRejectedTick = 0;
            const DWORD now = GetTickCount();
            if (lastRejectedTick == 0 || now - lastRejectedTick >= 500) {
                const auto runtime = V2::Output::ActiveRuntimeSnapshot();
                const bool lmbHeld = OW::RuntimeOutputScheduler().IsControlHeld(
                    { OW::OutputControlKind::MouseButton, 0 });
                Diagnostics::Warn(
                    "[V3 trigger.no_fire] reason=output lane=primary target=0x%llX lmbHeld=%d paused=%d menu=%d canDisp=%d gen=%llu",
                    static_cast<unsigned long long>(triggerTarget.entityKey),
                    lmbHeld ? 1 : 0,
                    V2::HostInteraction::paused.load(std::memory_order_acquire) ? 1 : 0,
                    OW::Config::OutputSuppressedByMenu() ? 1 : 0,
                    V2::Output::RuntimeController().CanDispatch(runtime.generation) ? 1 : 0,
                    static_cast<unsigned long long>(runtime.generation));
                lastRejectedTick = now;
            }
            return;
        }
        lastFireTick = GetTickCount();
        RuntimeTactical().triggerHeadIntentDefer.Reset();
        RecordTacticalShotTelemetry(triggerTarget, GetTickCount64());
    }

    inline OW::Ghost::GhostConfig BuildGhostConfigFromPreset(const OW::Config::GhostPreset& preset) noexcept {
        OW::Ghost::GhostConfig cfg{};
        cfg.enabled = preset.enabled;
        cfg.mode = preset.mode;
        cfg.minYawGain = preset.minYawGain;
        cfg.minPitchGain = preset.minPitchGain;
        cfg.innerRadiusScale = preset.innerRadiusScale;
        cfg.outerRadiusScale = preset.outerRadiusScale;
        cfg.gainSmoothEnterMs = preset.gainSmoothEnterMs;
        cfg.gainSmoothExitMs = preset.gainSmoothExitMs;
        cfg.escapeSpeedStartDeg = preset.escapeSpeedStartDeg;
        cfg.escapeSpeedFullDeg = preset.escapeSpeedFullDeg;
        cfg.lowSpeedReleaseGain = preset.lowSpeedReleaseGain;
        cfg.lowSpeedCutoffDeg = preset.lowSpeedCutoffDeg;
        cfg.exitDirectionGain = preset.exitDirectionGain;
        return OW::Ghost::SanitizeGhostConfig(cfg);
    }

    inline void EvaluateAndPublishGhostProximity(bool aimOrSkillPreempted) noexcept {
        if (aimOrSkillPreempted) {
            OW::Ghost::ActiveGhostRuntime().AbortImmediate(
                OW::Ghost::GhostReleaseReason::PreemptedByAimOrSkill);
            return;
        }
        if (!OW::RuntimeWorkersRunning() || !OW::HasFreshViewMatrices()) {
            OW::Ghost::ActiveGhostRuntime().AbortImmediate(
                OW::Ghost::GhostReleaseReason::Disconnected);
            return;
        }

        const auto frame = OW::consumerFrame ? OW::consumerFrame : OW::SnapshotFrame();
        const c_entity& localEntity = frame->local;
        const OW::Config::GhostPreset preset = OW::Config::ResolveEffectiveGhostPreset(localEntity.HeroID);
        const OW::Ghost::GhostConfig ghostCfg = BuildGhostConfigFromPreset(preset);

        OW::Ghost::GhostProximitySnapshot prox{};
        prox.publishedAtUs = OW::TargetingDetail::MonotonicNowUs();

        if (!ghostCfg.enabled) {
            OW::Ghost::ActiveGhostRuntime().UpdateFrom300Hz(ghostCfg, prox, false, false);
            return;
        }

        // 1. Hotkey activation (Hold / Toggle / Always — matches Trigger semantics).
        bool armed = false;
        switch (preset.mode) {
        case 0: // Hold
            armed = IsConfiguredAimKeyPressed(preset.key);
            break;
        case 1: { // Toggle
            const int bindingVk = OW::get_bind_id(preset.key);
            const KeyState::KeyStateVkSample sample = SampleSlotKey(bindingVk);
            static OW::SampledToggleState ghostToggleState{};
            armed = OW::UpdateSampledToggle(
                ghostToggleState, sample.available, sample.down, OW::Config::ghostToggleActive,
                OW::ProcessConnection::ConnectionEpoch(), bindingVk);
            break;
        }
        case 2: // Always
            armed = true;
            break;
        default:
            break;
        }
        prox.armed = armed;

        // Resolve scoped-zoom-compensated counts/rad for 1kHz velocity escape estimation.
        float yawCpr = OW::Config::OutputYawCountsPerRadian();
        float pitchCpr = OW::Config::OutputPitchCountsPerRadian();
        const OW::Config::OutputConversionSnapshot outSnap =
            OW::Config::ReadOutputConversionSnapshot();
        OW::ResolveEffectiveOutputCountsPerRadian(
            outSnap, localEntity.HeroID, frame->view, yawCpr, pitchCpr);
        prox.yawCountsPerRad = yawCpr;
        prox.pitchCountsPerRad = pitchCpr;

        if (!armed) {
            OW::Ghost::ActiveGhostRuntime().UpdateFrom300Hz(ghostCfg, prox, false, false);
            return;
        }

        const OW::TargetingDetail::FovRuntimeContext fovContext =
            OW::TargetingDetail::SnapshotFovRuntimeContext();
        if (!fovContext.valid) {
            OW::Ghost::ActiveGhostRuntime().UpdateFrom300Hz(ghostCfg, prox, false, false);
            return;
        }

        const DWORD now = GetTickCount();
        const float detScale = std::clamp(preset.detectionScale / 100.0f, 0.50f, 2.00f);
        const OW::TriggerBoneMask boneMask = OW::NormalizeTriggerBoneMask(preset.boneMask);
        const bool globalHybridEmbreeMode = UI::Preferences::ActiveUsesEmbree();
        const OW::EmbreeWorld::CompiledScenePtr embreeSnap = globalHybridEmbreeMode
            ? OW::RayRuntime::SnapshotEmbreeScene()
            : OW::EmbreeWorld::CompiledScenePtr{};
        const bool embreeStaticReady = embreeSnap && embreeSnap->Valid();
        const OW::Vector2 screenSize = OW::ScreenSizeSnapshot();
        const OW::Vector2 crosshair = OW::TargetingDetail::CrosshairCenter();

        float bestBlend = 1.0f;
        bool foundInOuter = false;
        OW::Vector3 bestTargetWorld{};

        for (std::size_t entityIndex = 0; entityIndex < frame->entities.size(); ++entityIndex) {
            const c_entity& entity = frame->entities[entityIndex];
            if (!OW::TargetingDetail::IsRuntimeTargetValidStage0(entity))
                continue;
            if (!OW::TargetingDetail::TargetTeamMatches(entity, preset.targetTeam, localEntity))
                continue;
            if (preset.requireTargetable && (entity.imort || entity.barrprot))
                continue;
            if (preset.ignoreInvisible && !embreeStaticReady && !entity.Vis)
                continue;
            if (entity.body_authority_revision == 0)
                continue;

            const OW::Vector3 anchor = !OW::TargetingDetail::IsZeroVector(entity.chest_pos)
                ? entity.chest_pos : entity.pos;
            const bool hasAnchor = !OW::TargetingDetail::IsZeroVector(anchor) &&
                OW::TargetingDetail::IsFiniteVector(anchor);
            if (!hasAnchor)
                continue;
            const float entityDist = fovContext.camera.DistTo(anchor);
            if (!std::isfinite(entityDist) || entityDist <= 0.1f || entityDist > preset.maxDistance)
                continue;

            const bool nativeUsable = OW::NativeHitboxSampleUsable(entity, now);

            for (std::size_t renderSlot = 0;
                 renderSlot < OW::kTriggerBoneGroupForRenderSlot.size();
                 ++renderSlot) {
                if (!OW::TriggerBoneMaskIncludesRenderSlot(boneMask, renderSlot))
                    continue;
                int boneId = OW::Plexies20260609::kUnusedRenderSkeletonBone;
                OW::Vector3 bonePos{};
                if (!OW::TargetingDetail::TryResolveSkeletonBonePoint(entity, renderSlot, boneId, bonePos))
                    continue;
                if (!OW::TargetingDetail::IsFiniteVector(bonePos) ||
                    OW::TargetingDetail::IsZeroVector(bonePos) ||
                    bonePos.DistTo(anchor) > 3.5f) {
                    continue;
                }

                float slotBlend = 1.0f;
                bool slotInOuter = false;
                OW::Vector3 slotCenter = bonePos;

                if (nativeUsable) {
                    const OW::BoneWorldShapeBuffer shapes = OW::BuildBoneWorldShapes(
                        entity, boneId, OW::Vector3{}, 1.0f, false);
                    for (const auto& shape : shapes.Span()) {
                        const float effRadius = shape.radius * detScale;
                        const float rayDist = OW::Ghost::RayToSegmentDistance3D(
                            fovContext.camera, fovContext.forward, shape.a, shape.b);
                        bool inOuter = false;
                        const float b = OW::Ghost::EvaluateCapsuleSmoothstepBlend(
                            rayDist, effRadius, preset.innerRadiusScale, preset.outerRadiusScale, &inOuter);
                        if (inOuter && b < slotBlend) {
                            slotBlend = b;
                            slotInOuter = true;
                            slotCenter = (shape.a + shape.b) * 0.5f;
                        }
                    }
                } else {
                    const float fallbackRadius =
                        ((boneId == OW::BONE_HEAD) ? 0.14f : 0.22f) * detScale;
                    const float rayDist = OW::Ghost::RayToSegmentDistance3D(
                        fovContext.camera, fovContext.forward, bonePos, bonePos);
                    slotBlend = OW::Ghost::EvaluateCapsuleSmoothstepBlend(
                        rayDist, fallbackRadius, preset.innerRadiusScale, preset.outerRadiusScale, &slotInOuter);
                }

                if (!slotInOuter || slotBlend >= bestBlend)
                    continue;

                if (preset.ignoreInvisible && embreeStaticReady &&
                    embreeSnap->IsSegmentOccluded(fovContext.camera, slotCenter)) {
                    continue;
                }

                bestBlend = slotBlend;
                foundInOuter = true;
                bestTargetWorld = slotCenter;
            }
        }

        prox.inOuterEnvelope = foundInOuter;
        prox.smoothstepBlend = foundInOuter ? bestBlend : 1.0f;
        if (foundInOuter) {
            OW::Vector2 targetScreen{};
            if (frame->view.WorldToScreen(bestTargetWorld, &targetScreen, screenSize)) {
                const float dx = targetScreen.X - crosshair.X;
                const float dy = targetScreen.Y - crosshair.Y;
                const float norm = std::hypot(dx, dy);
                if (std::isfinite(norm) && norm > 1.0f) {
                    prox.targetDirX = dx / norm;
                    prox.targetDirY = dy / norm;
                    prox.hasTargetDir = true;
                }
            }
        }

        OW::Ghost::ActiveGhostRuntime().UpdateFrom300Hz(ghostCfg, prox, false, false);
    }

    inline thread_local uint64_t g_lastAimbotFrameSeq = 0;

    inline uint64_t RefreshAimbotConsumerFrame() {
        uint64_t seq = 0;
        OW::consumerFrame = OW::SnapshotFrameWithSeq(seq);
        g_lastAimbotFrameSeq = seq;
        return seq;
    }

    inline bool WaitForAimbotFrameOrTimeout(uint64_t& lastObservedSeq, DWORD fallbackMs) {
        const bool running = OW::WaitForPublishedFrame(
            lastObservedSeq,
            static_cast<uint32_t>(fallbackMs));
        g_lastAimbotFrameSeq = lastObservedSeq;
        return running;
    }

    inline bool WaitForAimbotFrameOrTimeout(DWORD fallbackMs) {
        return WaitForAimbotFrameOrTimeout(g_lastAimbotFrameSeq, fallbackMs);
    }

    inline void RunConfiguredTriggerbots() {
        ScopedNestedTrackingTriggerGuard nestedTrackingGuard;
        ScopedIndependentAimSelection independentSelection;
        ScopedHeroTriggerPresetOverride triggerPresetOverride;
        if (!OW::Config::View_triggerbot())
            return;
        RunTriggerbot();
    }

    inline bool AimSessionTimedOut(DWORD sessionStartedTick, const char* caller) {
        const DWORD timeoutMs = OW::TargetingDetail::ResolveAimSessionTimeoutMs();
        if (timeoutMs == 0)
            return false;
        const DWORD elapsed = GetTickCount() - sessionStartedTick;
        if (elapsed < timeoutMs)
            return false;

        Diagnostics::Aim("aim_session timeout caller=%s elapsedMs=%lu timeoutMs=%lu",
            caller ? caller : "unknown",
            static_cast<unsigned long>(elapsed),
            static_cast<unsigned long>(timeoutMs));
        OW::TargetingDetail::ResetTargetLockRuntime();
        return true;
    }

    inline void ObserveAimHoldWindows(RuntimeState& state) {
        const int selectedKey = OW::Config::View_aim_key();
        const bool timedBehavior = OW::Config::View_Tracking() ||
            (OW::Config::View_Flick() &&
             OW::Config::IsMagneticTriggerBehavior(OW::Config::View_aimBehavior()));
        const DWORD now = GetTickCount();
        const DWORD timeoutMs = OW::TargetingDetail::ResolveAimSessionTimeoutMs();
        for (size_t key = 0; key < state.aimHoldWindows.size(); ++key) {
            if (!state.aimHoldWindows[key].active &&
                !(timedBehavior && selectedKey == static_cast<int>(key)))
                continue;
            const auto sample = SampleSlotKey(OW::get_bind_id(static_cast<int>(key)));
            OW::AimHoldWindow::Observe(state.aimHoldWindows[key], sample.available,
                sample.down, now, timeoutMs, timedBehavior && selectedKey == static_cast<int>(key));
        }
    }

    inline bool TrackingHoldTimedOut(RuntimeState& state) {
        if(UsesReleaseKeyUpExecution()) return false; // this action has its own bounded release window
        const int key = OW::Config::View_aim_key();
        if (key < 0 || key >= static_cast<int>(state.aimHoldWindows.size()))
            return true;
        auto& hold = state.aimHoldWindows[static_cast<size_t>(key)];
        if (!hold.active)
            return true;
        const bool wasTimedOut = hold.timedOut;
        if (!OW::AimHoldWindow::Expired(hold, GetTickCount()))
            return false;
        if (!wasTimedOut) {
            Diagnostics::Aim("aim_hold timeout key=%d elapsedMs=%lu timeoutMs=%lu blockedUntilRelease=1",
                key, static_cast<unsigned long>(GetTickCount() - hold.startedAt),
                static_cast<unsigned long>(hold.timeoutMs));
        }
        OW::TargetingDetail::ResetTargetLockRuntime();
        return true;
    }

    inline void RunTracking(RuntimeState& state) {
        const std::uint64_t connectionEpoch =
            OW::ProcessConnection::ConnectionEpoch();
        const std::uint64_t outputTransitionEpoch =
            OW::RuntimeOutputTransitionEpoch();
        if (connectionEpoch == 0 || !OW::ProcessConnection::IsConnected()) {
            if (state.trackingTargetKey != 0)
                ResetTrackingTargetContinuity(state, "connection_unavailable");
            return;
        }
        if (InputSequenceBlocksAim("tracking")) {
            if (state.trackingTargetKey != 0)
                ResetTrackingTargetContinuity(state, "sequence_preempted");
            return;
        }
        if (!IsAimKeyPressed()) {
            if (!RuntimeTactical().engine.KinematicTail().Active() &&
                !RuntimeTactical().softFadeIssued) {
                DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
            }
            RuntimeTactical().trackingChargeGate.Reset();
            RuntimeTactical().pendingChargeRamp = false;
            RuntimeTactical().acquireRamp.Reset();
            RuntimeTactical().boneResolver.ContinuousAnchor().Reset();
            ResetTrackingSession(state);
            return;
        }
        if (IsLocalReloading()) {
            if (state.trackingTargetKey != 0)
                ResetTrackingTargetContinuity(state, "reloading");
            return;
        }
        if (ShouldYieldToActivePostFireTail()) {
            return;
        }
        if (IsSingleShotFirePolicy() && FireCycleShotIssued(state)) {
            // Single Shot owns one complete activation cycle.  A held key
            // cannot keep Magnetic Trigger tracking after its accepted shot.
            ResetMagneticTriggerQuantization(state, "single_shot_cycle_complete");
            ResetTrackingSession(state);
            return;
        }
        const TrackingSessionIdentity sessionIdentity = CurrentTrackingSessionIdentity();
        EnsureTrackingSession(state, sessionIdentity);
        if (TrackingHoldTimedOut(state)) {
            static DWORD lastHeldTimeoutLogTick = 0;
            const DWORD now = GetTickCount();
            if (lastHeldTimeoutLogTick == 0 || now - lastHeldTimeoutLogTick >= 250) {
                Diagnostics::Aim("tracking skipped reason=session_timeout_held hero=0x%llX slot=%d key=%d",
                    static_cast<unsigned long long>(sessionIdentity.heroId),
                    sessionIdentity.slotIndex + 1,
                    sessionIdentity.aimKey);
                lastHeldTimeoutLogTick = now;
            }
            OW::TargetingDetail::ResetTargetLockRuntime();
            if (state.trackingTargetKey != 0)
                ResetTrackingTargetContinuity(state, "session_timeout_held");
            return;
        }
        g_trackingAttempts++;
        const int behavior = OW::Config::ClampAimBehaviorIndex(OW::Config::View_aimBehavior());
        const OW::AimStartLimiterProfile entryStartLimiter =
            OW::Config::ResolveAimStartLimiterProfile(behavior);

        Diagnostics::Aim("tracking.enter reloading=%d scale=%.6f speedScale=%.3f method=%d prediction=%d startLimiter=%d initialCapDegPerSec=%.3f capRiseDegPerSec2=%.3f restartOnTargetChange=%d",
            IsLocalReloading() ? 1 : 0,
            OW::Config::View_Tracking_smooth(),
            OW::Config::View_activeResolvedBehaviorPreset().speedScale,
            OW::Config::AimBehaviorMethod(behavior),
            OW::Config::View_Prediction() ? 1 : 0,
            entryStartLimiter.enabled ? 1 : 0,
            entryStartLimiter.initialCapDegPerSec,
            entryStartLimiter.capRiseDegPerSec2,
            entryStartLimiter.restartOnTargetChange ? 1 : 0);

        // ---- Dry-run mode: log diagnostic info, don't move cursor ----
        if (OW::Config::aimDryRun) {
            static DWORD lastDryRunLog = 0;
            DWORD now = GetTickCount();
            if (now - lastDryRunLog >= (DWORD)OW::Config::aimDryRunLogIntervalMs) {
                lastDryRunLog = now;
                const Vector3 vec = OW::GetVector3(OW::Config::View_Prediction());
            OW::AimCandidateConfig selectedSettings1(OW::Config::selectedAimHero);
                if (!IsZeroVector(vec)) {
                    AimData aim = BuildAimData(
                        vec,
                        false,
                        OW::Config::AimBehaviorSmoothInput(behavior, OW::Config::View_Tracking_smooth()),
                        0.0f,
                        -1,
                        -1.0f,
                        false);
                    c_entity dryRunTarget{};
                    const std::uint64_t targetKey = IsPrimaryTargetActionable(dryRunTarget)
                        ? TwoStageEntityKey(dryRunTarget)
                        : 0;
                    OW::AimStartLimiterState previewState = state.trackingStartLimiter;
                    const OW::AimStartLimiterResult limiterPreview = OW::ApplyAimStartLimiter(
                        entryStartLimiter,
                        previewState,
                        state.trackingSessionGeneration,
                        connectionEpoch,
                        targetKey,
                        aim.local_angle,
                        aim.smoothed_angle,
                        OW::kAimStartLimiterDefaultDeltaTimeSeconds);
                    const float yawCountsPerRadian = OW::Config::OutputYawCountsPerRadian();
                    const float pitchCountsPerRadian = OW::Config::OutputPitchCountsPerRadian();
                    Diagnostics::Aim("dryrun.tracking local_angle_deg=(%.4f,%.4f) target_angle_deg=(%.4f,%.4f) delta_deg=(%.4f,%.4f) "
                        "delta_counts_est=(x_from_yaw=%.1f,y_from_pitch=%.1f) yawCountsPerRad=%.1f pitchCountsPerRad=%.1f would_move=%d target_pos=(%.1f,%.1f,%.1f)",
                        RAD2DEG(aim.local_angle.X), RAD2DEG(aim.local_angle.Y),
                        RAD2DEG(aim.target_angle.X), RAD2DEG(aim.target_angle.Y),
                        RAD2DEG(aim.target_angle.X - aim.local_angle.X), RAD2DEG(aim.target_angle.Y - aim.local_angle.Y),
                        -(aim.target_angle.Y - aim.local_angle.Y) * yawCountsPerRadian,
                        (aim.target_angle.X - aim.local_angle.X) * pitchCountsPerRadian,
                        yawCountsPerRadian,
                        pitchCountsPerRadian,
                        1, vec.X, vec.Y, vec.Z);
                    Diagnostics::Aim("dryrun.tracking start_limiter enabled=%d requestedDegPerSec=%.3f capDegPerSec=%.3f appliedDegPerSec=%.3f limited=%d reset=%s wouldMove=%d",
                        entryStartLimiter.enabled ? 1 : 0,
                        limiterPreview.requestedSpeedDegPerSec,
                        limiterPreview.capDegPerSec,
                        limiterPreview.appliedSpeedDegPerSec,
                        limiterPreview.limited ? 1 : 0,
                        OW::AimStartLimiterResetReasonName(limiterPreview.resetReason),
                        (limiterPreview.outputAngle - aim.local_angle).Size() > 0.000001f ? 1 : 0);
                } else {
                    Diagnostics::Aim("dryrun.tracking no_target_vector targetIndex=%d entities=%zu",
                        OW::Config::Targetenemyi,
                        OW::TargetingDetail::SnapshotEntities().size());
                }
            }
            WaitForAimbotFrameOrTimeout(1);
            return; // Don't actually move cursor
        }

        bool fireHeld = false;
        const OW::c_entity localForWeapon = LocalEntity();
        const OW::WeaponSpec* trackingWeapon = OW::ResolveWeaponSpec(localForWeapon.HeroID, OW::Config::View_aimbotAttack());
        const int holdFireButton = OW::ResolveTrackingHoldMouseButton(trackingWeapon, OW::Config::View_aimbotAttack());
        auto synchronizeHeldFireState = [&]() {
            if (fireHeld &&
                !OW::RuntimeOutputScheduler().IsActive(
                    kGlobalAimTrackingFireOwnerKey)) {
                fireHeld = false;
            }
        };
        auto releaseHeldFire = [&]() {
            synchronizeHeldFireState();
            if (fireHeld && holdFireButton >= 0) {
                const OW::ActionOutputStatus releaseStatus =
                    OW::SendMouseButtonActionState(
                    holdFireButton,
                    false,
                    OW::OutputOwnerSource::GlobalAim,
                    kGlobalAimTrackingFireOwnerKey);
                if (OW::ActionOutputSucceeded(releaseStatus) ||
                    !OW::RuntimeOutputScheduler().IsActive(
                        kGlobalAimTrackingFireOwnerKey)) {
                    fireHeld = false;
                }
            }
        };
        uint64_t trackingFrameSeq = OW::CurrentPublishedFrameSequence();
        uint64_t lastTrackResolveUs = 0;
        bool trackingSingleShotFired = false;
        uint64_t singleShotTargetKey = 0;
        uint64_t singleShotTargetGen = 0;
        {
            auto& rtEntry = RuntimeTactical();
            if (rtEntry.engine.KinematicTail().Active()) {
                rtEntry.engine.KinematicTail().Abort();
                rtEntry.tailSawKeyUp = false;
            }
            OW::Ghost::ActiveGhostRuntime().AbortImmediate(
                OW::Ghost::GhostReleaseReason::PreemptedByAimOrSkill);
            rtEntry.lastTrackingWasPreAim = false;
            rtEntry.lastTrackingWasInDeadzone = false;
            rtEntry.lastTrackingWasInsideHitboxStop = false;
            rtEntry.lastTrackingMoved = false;
        }
        while (AimModeStructureCurrent() && OW::RuntimeWorkersRunning() && IsAimKeyPressed() &&
               OW::ProcessConnection::IsConnected() &&
               OW::ProcessConnection::ConnectionEpoch() == connectionEpoch &&
               OW::RuntimeOutputTransitionMatches(outputTransitionEpoch) &&
               !IsLocalReloading() &&
               !OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim)) {
            trackingFrameSeq = RefreshAimbotConsumerFrame();
            if (LocalEntity().HeroID != localForWeapon.HeroID)
                break;
            if (OW::RuntimeMouseMoveOwnership().IsPacerSoftMuted()) {
                // HeroSkill trailing soft-mute window (e.g. immediately after Tracer RMB blink-turn):
                // hold rule smoothing & clear Q16 residual without winding up PID/Bezier or touching
                // the player's physical LMB hold so Tracking resumes cleanly on the very next frame.
                OW::HoldAimSmoothingState();
                OW::ResetMouseMoveQuantizationState(OW::DefaultMouseMoveQuantizationState());
                if (RuntimeTactical().humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed()) {
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
                }
                if (!WaitForAimbotFrameOrTimeout(trackingFrameSeq, 1)) break;
                continue;
            }
            synchronizeHeldFireState();
            if (!fireHeld)
                RunConfiguredTriggerbots();
            const OW::AimStartLimiterProfile startLimiterProfile =
                OW::Config::ResolveAimStartLimiterProfile(behavior);
            if (!startLimiterProfile.enabled && state.trackingStartLimiter.started)
                OW::ResetAimStartLimiter(state.trackingStartLimiter);
            if (startLimiterProfile.enabled &&
                state.trackingStartLimiter.started &&
                state.trackingStartLimiter.connectionEpoch != 0 &&
                state.trackingStartLimiter.connectionEpoch != connectionEpoch) {
                state.trackingStartLimiter.lastLoopAt = {};
            }
            const float startLimiterDeltaTime = startLimiterProfile.enabled
                ? OW::ObserveAimStartLimiterLoop(state.trackingStartLimiter)
                : OW::kAimStartLimiterDefaultDeltaTimeSeconds;
            if (TrackingHoldTimedOut(state)) {
                break;
            }
            const uint64_t trackGateNowMs = GetTickCount64();
            const c_entity localForGate = LocalEntity();
            const int gateAttackAction = OW::Config::View_aimbotAttack();
            const float liveChargeForGate = OW::ReadWeaponChargePercent(localForGate, gateAttackAction);
            const auto trackingChargeGateDec = OW::EvaluateTrackingChargeGate(
                RuntimeTactical().trackingChargeGate,
                localForGate.HeroID,
                gateAttackAction,
                liveChargeForGate,
                OW::Config::View_aimbotTrackingMinCharge(),
                OW::Config::View_aimbotTrackingChargeFallbackMs(),
                trackGateNowMs);
            if (trackingChargeGateDec.justUnlocked) {
                RuntimeTactical().pendingChargeRamp = true;
            }
            if (!trackingChargeGateDec.allowed) {
                // Tracking activation charge gate: 0 mouse output before threshold,
                // release only program-owned hold fire (never release/cancel user physical keys).
                RuntimeTactical().lastTrackingMoved = false;
                releaseHeldFire();
                DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                OW::HoldAimSmoothingState();
                if (!WaitForAimbotFrameOrTimeout(trackingFrameSeq, 1)) break;
                continue;
            }
            bool holdThisTick = false;
            OW::TargetingDetail::ObserveIntentCamera(
                OW::TargetingDetail::SnapshotFovRuntimeContext(),
                connectionEpoch,
                state.trackingTargetKey != 0);
            OW::TargetingDetail::SetActiveFirePhase(
                ResolveMagneticFirePhase(state),
                FireCycleShotIssued(state) && state.lastFlickFireTick != 0);
            const OW::TargetCandidate candidate =
                OW::AcquireTarget(
                    *OW::consumerFrame,
                    OW::Config::View_Prediction(),
                    OW::Config::View_aimbotIgnoreInvisible(),
                    OW::TrackingContinuityPolicy::kTargetDropoutGraceMs);
            OW::AimCandidateConfig selectedSettings(candidate.valid?candidate.entitySnapshot.HeroID:0);
            const c_entity target = candidate.entitySnapshot;
            const Vector3 vec = candidate.valid
                ? (candidate.tier == OW::VisibilityTier::PreAim
                    ? candidate.aimPoint
                    : TrackingSampleAgeCompensatedAimPoint(candidate, GetTickCount()))
                : Vector3{};
            const OW::Tactical::TacticalPolicyConfig activeTacticalCfg = ReadActiveTacticalConfig();
            const uint64_t trackNowMs = GetTickCount64();
            const uint64_t trackNowUs = OW::TargetingDetail::MonotonicNowUs();
            RuntimeTactical().engine.KinematicTail().DrainDispatchedMicroTicks(trackNowUs);
            SyncTacticalRuntimeConfig(activeTacticalCfg, trackNowMs, LocalEntity().HeroID);
            ObserveCandidateTelemetryEvents(candidate, trackNowMs);
            if (!candidate.valid || IsZeroVector(vec)) {
                HoldTrackingTargetDropout(state, GetTickCount());
                Diagnostics::Aim("tracking no_move reason=no_target_vector targetIndex=%d entities=%zu",
                    OW::Config::Targetenemyi,
                    OW::TargetingDetail::PublishedEntityCount());
                releaseHeldFire();
            } else if (!IsPrimaryTargetSnapshotActionable(target)) {
                HoldTrackingTargetDropout(state, GetTickCount());
                Diagnostics::Aim("tracking no_move reason=target_not_actionable targetIndex=%d vec=(%.9f,%.9f,%.9f)",
                    OW::Config::Targetenemyi,
                    vec.X,
                    vec.Y,
                    vec.Z);
                releaseHeldFire();
            } else if (candidate.tier == OW::VisibilityTier::PreAim) {
                RuntimeTactical().lastTrackingWasPreAim = true;
                RuntimeTactical().lastTrackingWasInDeadzone = false;
                RuntimeTactical().lastTrackingWasInsideHitboxStop = false;
                RuntimeTactical().lastTrackingMoved = false;
                // §5.4 & §8.2: PreAim two-stage wall-edge hold. Hard-forbids all firing;
                // Positioning executes a one-shot smooth park to P_park ONLY when valid;
                // pending EdgeFan and Parked emit zero movement.
                releaseHeldFire();
                const uint64_t trackingTargetKey = candidate.entityKey != 0
                    ? candidate.entityKey
                    : OW::TargetingDetail::StableTargetKey(target);
                const uint64_t trackingTargetActorKey = TwoStageEntityKey(target);
                PrepareTrackingTargetContinuity(state, trackingTargetKey, trackingTargetActorKey);
                state.trackingTargetMissingSinceTick = 0;
                if (candidate.preAimPhase == OW::PreAimPhase::Parked) {
                    std::lock_guard<std::mutex> preAimLock(OW::TargetingDetail::RuntimePreAimMutex());
                    const auto& tracker = OW::TargetingDetail::RuntimePreAimTrackerStorage();
                    OW::TargetingDetail::RuntimeReactionDelayGateStorage().ObserveOccludedOrPreAim(
                        candidate.entityKey, candidate.actorGeneration, trackNowMs,
                        true, /*wasParkedPreAim=*/true, tracker.LateralDir());
                }
                const bool localSupportsCharge = OW::HeroSupportsWeaponCharge(
                    LocalEntity().HeroID, OW::Config::View_aimbotAttack());
                const auto preTactical = EvaluateBehaviorTacticalTick(
                    candidate, CameraPosition(), vec, trackNowMs, trackNowUs,
                    localSupportsCharge, 0.0f, 0.0f, activeTacticalCfg);
                if (preTactical.preChargeHint) {
                    PrepareAimCharge(state);
                }
                const OW::TrackingStageDecision stageDecision =
                    OW::EvaluateTrackingStageDecision(candidate);
                const bool allowParkOrDynMove =
                    (stageDecision == OW::TrackingStageDecision::PreAimParkMove) ||
                    (preTactical.peekHold.classification == OW::Tactical::PeekBehaviorClass::DynamicCoverFollow &&
                     candidate.preAimParkPointValid);
                if (allowParkOrDynMove && !preTactical.suppressPull) {
                    const Vector3 parkAimTarget = preTactical.effectiveAimPoint;
                    const float smoothInput = OW::Config::AimBehaviorSmoothInput(
                        behavior, OW::Config::View_Tracking_smooth(), 1.0f);
                    const bool parkSkipRuleSmooth = ShouldSkipRuleSmoothingForNeuralPlanner();
                    AimData parkAim = BuildAimData(
                        parkAimTarget, false, smoothInput, 0.0f,
                        -1, -1.0f, false, !parkSkipRuleSmooth);
                    const float intentGain = std::clamp(candidate.intentGain * preTactical.gainScale, 0.0f, 1.0f);
                    if (parkAim.valid && (parkSkipRuleSmooth || !IsZeroVector(parkAim.smoothed_angle)) && intentGain > 0.001f) {
                        const Vector3 parkRuleDelta = parkSkipRuleSmooth
                            ? Vector3{}
                            : (parkAim.smoothed_angle - parkAim.local_angle);
                        if (!TryDispatchHumanizerMotion(
                                connectionEpoch, trackingTargetKey, parkAim, candidate,
                                false, parkAim.local_angle, false, intentGain, 1.0f,
                                nullptr, &parkRuleDelta, startLimiterDeltaTime * 1000.0f,
                                preTactical.initiation.engaged)) {
                            if (!parkSkipRuleSmooth) {
                                Vector3 parkDelta = parkRuleDelta * intentGain;
                                if (parkDelta.Size() > 0.000001f) {
                                    MoveAimDelta(parkAim.local_angle, parkAim.local_angle + parkDelta,
                                                 -1, false, &parkAim.target_angle);
                                    g_trackingMoves++;
                                }
                            }
                        }
                    } else {
                        DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                        OW::HoldAimSmoothingState();
                    }
                } else {
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                    OW::HoldAimSmoothingState();
                }
            } else if (OW::EvaluateTrackingStageDecision(candidate) ==
                       OW::TrackingStageDecision::NoOutput) {
                // §5.5 & §8.2: Unified PeekEmerge ReactionDelayGate / Ignored defers pull & fire.
                RuntimeTactical().lastTrackingMoved = false;
                releaseHeldFire();
                DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                OW::HoldAimSmoothingState();
            } else {
                const uint64_t trackingTargetKey = candidate.entityKey != 0
                    ? candidate.entityKey
                    : OW::TargetingDetail::StableTargetKey(target);
                const uint64_t trackingTargetActorKey = TwoStageEntityKey(target);
                const uint64_t trackingControlTargetKey =
                    OW::TrackingContinuityPolicy::ControlTargetKey(
                        trackingTargetKey,
                        trackingTargetActorKey);
                PrepareTrackingTargetContinuity(
                    state,
                    trackingTargetKey,
                    trackingTargetActorKey);
                state.trackingTargetMissingSinceTick = 0;

                OW::Humanizer::HumanizerMacroCommand preTakeoverCmd{};
                const auto fovSnap = OW::TargetingDetail::SnapshotFovRuntimeContext();
                const Vector3 trackCamPos = fovSnap.valid ? fovSnap.camera : CameraPosition();
                const auto& activeTrackPreset = OW::Config::View_activeResolvedBehaviorPreset();
                const float trackResolveDtSec = (lastTrackResolveUs != 0 && trackNowUs > lastTrackResolveUs)
                    ? std::clamp(static_cast<float>(trackNowUs - lastTrackResolveUs) / 1'000'000.0f, 0.0005f, 0.050f)
                    : startLimiterDeltaTime;
                lastTrackResolveUs = trackNowUs;
                const OW::SkeletonBoneMask trackUserMask =
                    ResolveAllowedBoneMaskForCandidate(target, trackCamPos.DistTo(vec));
                const auto trackBoneOut = ResolveBehaviorBoneTick(
                    OW::Remake::BehaviorKind::Tracking,
                    candidate,
                    vec,
                    trackResolveDtSec,
                    trackUserMask);
                const Vector3 resolvedTrackAimPoint =
                    (trackBoneOut.valid && !IsZeroVector(trackBoneOut.guidanceAimPoint))
                        ? trackBoneOut.guidanceAimPoint
                        : vec;
                float errYawDeg = 0.0f, errPitchDeg = 0.0f;
                if (fovSnap.valid) {
                    OW::TargetingDetail::ComputeAngularErrorDeg(
                        fovSnap, resolvedTrackAimPoint, errYawDeg, errPitchDeg);
                }
                const bool localSupportsCharge = OW::HeroSupportsWeaponCharge(
                    LocalEntity().HeroID, OW::Config::View_aimbotAttack());
                const auto tacticalDec = EvaluateBehaviorTacticalTick(
                    candidate, trackCamPos,
                    resolvedTrackAimPoint, trackNowMs, trackNowUs, localSupportsCharge,
                    errYawDeg, errPitchDeg, activeTacticalCfg, &preTakeoverCmd,
                    /*skipMicroOffset=*/trackBoneOut.continuousAnchorUsed);
                if (tacticalDec.suppressPull) {
                    RuntimeTactical().lastTrackingMoved = false;
                    releaseHeldFire();
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                    OW::HoldAimSmoothingState();
                    if (!WaitForAimbotFrameOrTimeout(trackingFrameSeq, 1)) break;
                    continue;
                }
                const bool consumeChargeRamp = RuntimeTactical().pendingChargeRamp;
                RuntimeTactical().pendingChargeRamp = false;
                const OW::TransitionKind effectiveTrackTransition = consumeChargeRamp
                    ? OW::TransitionKind::TargetSwitch
                    : candidate.transition;
                const bool effectiveTrackManual = candidate.humanLedSwitch || consumeChargeRamp;
                const float trackAcquireGain = RuntimeTactical().acquireRamp.Step(
                    trackingTargetKey,
                    target.actor_generation,
                    effectiveTrackTransition,
                    effectiveTrackManual,
                    trackResolveDtSec,
                    activeTrackPreset.switchingFeel);

                const Vector3 aimTarget = tacticalDec.effectiveAimPoint;
                const OW::HitboxMotionAssist::Response motionAssist =
                    AdvanceHitboxMotionAssist(state, candidate, target);
                float deadzoneDistance = 0.0f;
                const float deadzoneDampingScale = TrackingDeadzoneDampingScale(aimTarget, &deadzoneDistance);
                const bool autoFireRayAllowed = !tacticalDec.suppressFire &&
                    OW::CandidateAutoFireGateAllowed(candidate);
                // Snapshot fresh LocalEntity() each tick (never the stale pre-loop localForWeapon)
                // so live weapon charge & ammo transitions update while the Aim key stays held.
                const c_entity localTick = LocalEntity();
                const int trackingAttackAction = OW::Config::View_aimbotAttack();
                const auto* trackingSlotTuning = OW::Config::ActiveSlotBehaviorTuning();
                const bool trackingChargeAllows = SlotChargeAndAmmoAllowsFire(
                    localTick,
                    trackingAttackAction,
                    trackingSlotTuning,
                    /*checkEmptyAmmo=*/false);
                const bool trackingChargeAndAmmoAllows = SlotChargeAndAmmoAllowsFire(
                    localTick,
                    trackingAttackAction,
                    trackingSlotTuning,
                    /*checkEmptyAmmo=*/true);
                if (deadzoneDampingScale <= 0.0f && !motionAssist.HasFollowDisplacement()) {
                    RuntimeTactical().lastTrackingWasPreAim = false;
                    RuntimeTactical().lastTrackingWasInDeadzone = true;
                    RuntimeTactical().lastTrackingWasInsideHitboxStop = false;
                    RuntimeTactical().lastTrackingMoved = false;
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                    OW::HoldAimSmoothingState();
                    state.trackingInDeadzone = true;
                    holdThisTick = OW::RuntimeWorkersRunning() && OW::HasFreshViewMatrices() &&
                        autoFireRayAllowed && trackingChargeAllows && ShouldHoldFireWhileTracking(holdFireButton);
                    if (holdThisTick && !fireHeld && holdFireButton >= 0) {
                        synchronizeHeldFireState();
                        fireHeld = OW::ActionOutputSucceeded(
                            OW::SendMouseButtonActionState(
                                holdFireButton,
                                true,
                                OW::OutputOwnerSource::GlobalAim,
                                kGlobalAimTrackingFireOwnerKey));
                    } else if (!holdThisTick) {
                        releaseHeldFire();
                    }
                    if (IsSingleShotFirePolicy() && autoFireRayAllowed && trackingChargeAndAmmoAllows) {
                        const Vector3 deadzoneLocalPos = CameraPosition();
                        const Vector3 deadzoneLocalAngle = OW::DirectionToAimEuler(
                            OW::ReadPlayerControllerViewDirection(SDK->g_player_controller));
                        const float deadzoneContactDist = deadzoneLocalPos.DistTo(vec);
                        const OW::SkeletonBoneMask deadzoneAllowedMask =
                            (trackBoneOut.valid && trackBoneOut.fireAcceptanceMask != 0u)
                                ? trackBoneOut.fireAcceptanceMask
                                : ResolveAllowedBoneMaskForCandidate(target, deadzoneContactDist);
                        const bool deadzoneInsideHitbox = !IsZeroVector(deadzoneLocalAngle) &&
                            EvaluateTrueCandidateHitWindow(
                                candidate, deadzoneLocalAngle, deadzoneLocalPos, vec, deadzoneAllowedMask,
                                trackBoneOut.valid && trackBoneOut.fireAcceptanceMask != 0u,
                                trackBoneOut.valid ? trackBoneOut.resolvedBoneId : -1);
                        if (OW::AimControl::ShouldFireTrackingSingleShot(
                                true,
                                deadzoneInsideHitbox,
                                autoFireRayAllowed,
                                trackingChargeAndAmmoAllows)) {
                            const bool submitted = FirePrimaryNormal(
                                OW::OutputOwnerSource::GlobalAim,
                                kGlobalAimGeneratedFireOwnerKey);
                            if (submitted) {
                                trackingSingleShotFired = true;
                                singleShotTargetKey = trackingTargetKey;
                                singleShotTargetGen = target.actor_generation;
                                RecordTacticalShotTelemetry(candidate, trackNowMs);
                                MarkAimShot(state);
                                ++g_flickFires;
                                Diagnostics::Aim("tracking.single_shot fired deadzone=1 hitbox_check=passed");
                                break;
                            }
                        }
                    }
                    if (!WaitForAimbotFrameOrTimeout(trackingFrameSeq, 1)) break;
                    continue;
                }
                if (state.trackingInDeadzone) {
                    OW::HoldAimSmoothingState();
                    state.trackingInDeadzone = false;
                }
                const float effectiveDeadzoneScale = deadzoneDampingScale > 0.0f
                    ? deadzoneDampingScale
                    : (std::max)(motionAssist.assistScale, 0.001f);
                const float smoothInput = OW::Config::AimBehaviorSmoothInput(
                    behavior,
                    OW::Config::View_Tracking_smooth(),
                    effectiveDeadzoneScale);
                if (OW::Config::aimVerboseLog && deadzoneDampingScale < 1.0f) {
                    Diagnostics::Aim("tracking.deadzone_damping distancePx=%.3f radiusPx=%.3f scale=%.6f smoothInput=%.6f",
                        deadzoneDistance,
                        OW::Config::ClampTrackingDeadzonePixels(OW::Config::View_aimbotTrackingDeadzone()),
                        deadzoneDampingScale,
                        smoothInput);
                }
                // Defer smoothing feedback commit until after startLimiter, reversal easing,
                // and intentGain attenuation; skip rule smoothing altogether when ABCurves
                // Neural Planner owns trajectory generation.
                const bool trackSkipRuleSmooth = ShouldSkipRuleSmoothingForNeuralPlanner();
                AimData aim = BuildAimData(
                    aimTarget,
                    false,
                    smoothInput,
                    0.0f,
                    -1,
                    -1.0f,
                    false,
                    !trackSkipRuleSmooth);
                const float contactDistance = aim.valid ? aim.local_pos.DistTo(vec) : 0.0f;
                const OW::SkeletonBoneMask allowedMask =
                    (trackBoneOut.valid && trackBoneOut.fireAcceptanceMask != 0u)
                        ? trackBoneOut.fireAcceptanceMask
                        : ResolveAllowedBoneMaskForCandidate(target, contactDistance);
                const bool insideEffectiveHitbox = aim.valid && EvaluateTrueCandidateHitWindow(
                    candidate, aim.local_angle, aim.local_pos, vec, allowedMask,
                    trackBoneOut.valid && trackBoneOut.fireAcceptanceMask != 0u,
                    trackBoneOut.valid ? trackBoneOut.resolvedBoneId : -1);
                const bool stopAssistInsideHitbox = OW::Config::AimBehaviorStopAssistInsideHitbox(behavior);
                const bool applyInHitboxStop = insideEffectiveHitbox && stopAssistInsideHitbox;
                const Vector3 inHitboxTargetAngle = applyInHitboxStop
                    ? OW::HitboxMotionAssist::ComputeInHitboxTargetAngle(
                        aim.local_angle, contactDistance, motionAssist)
                    : aim.smoothed_angle;
                const bool zeroAssistInsideHitbox = applyInHitboxStop &&
                    !motionAssist.HasFollowDisplacement();
                if (applyInHitboxStop) {
                    OW::HoldAimSmoothingState();
                    aim.smoothed_angle = inHitboxTargetAngle;
                    if (OW::Config::aimVerboseLog) {
                        Diagnostics::Aim("tracking.hitbox_motion regime=%s accel=%.3f speed=%.3f assistScale=%.3f",
                            OW::HitboxMotionAssist::RegimeName(motionAssist.regime),
                            motionAssist.accelerationMps2,
                            motionAssist.speedMps,
                            motionAssist.assistScale);
                    }
                }
                holdThisTick = OW::AimControl::ShouldHoldTrackingFire(
                    OW::RuntimeWorkersRunning() && OW::HasFreshViewMatrices(),
                    true,
                    autoFireRayAllowed,
                    trackingChargeAllows,
                    ShouldHoldFireWhileTracking(holdFireButton));
                if (holdThisTick && !fireHeld && holdFireButton >= 0) {
                    synchronizeHeldFireState();
                    fireHeld = OW::ActionOutputSucceeded(
                        OW::SendMouseButtonActionState(
                            holdFireButton,
                            true,
                            OW::OutputOwnerSource::GlobalAim,
                            kGlobalAimTrackingFireOwnerKey));
                }

                if (applyInHitboxStop || (trackSkipRuleSmooth && aim.valid) || !IsZeroVector(aim.smoothed_angle)) {
                    Vector3 outputAngle = (zeroAssistInsideHitbox || trackSkipRuleSmooth)
                        ? aim.local_angle
                        : aim.smoothed_angle;
                    OW::AimStartLimiterResult limiterResult{};
                    if (startLimiterProfile.enabled && !insideEffectiveHitbox && !trackSkipRuleSmooth) {
                        limiterResult = OW::ApplyAimStartLimiter(
                            startLimiterProfile,
                            state.trackingStartLimiter,
                            state.trackingSessionGeneration,
                            connectionEpoch,
                            trackingControlTargetKey,
                            aim.local_angle,
                            aim.smoothed_angle,
                            startLimiterDeltaTime);
                        outputAngle = limiterResult.outputAngle;
                        if (OW::Config::aimVerboseLog) {
                            Diagnostics::Aim("tracking.start_limiter requestedDegPerSec=%.3f capDegPerSec=%.3f appliedDegPerSec=%.3f limited=%d reset=%s targetKey=0x%llX session=%llu connectionEpoch=%llu dt=%.6f",
                                limiterResult.requestedSpeedDegPerSec,
                                limiterResult.capDegPerSec,
                                limiterResult.appliedSpeedDegPerSec,
                                limiterResult.limited ? 1 : 0,
                                OW::AimStartLimiterResetReasonName(limiterResult.resetReason),
                                static_cast<unsigned long long>(trackingControlTargetKey),
                                static_cast<unsigned long long>(state.trackingSessionGeneration),
                                static_cast<unsigned long long>(connectionEpoch),
                                startLimiterDeltaTime);
                        }
                    }

                    Vector3 outputDelta = outputAngle - aim.local_angle;
                    // Decision #1 (R6 fix): short reaction delay followed by smooth cubic ease-in
                    // on target sudden-stop/reversal latch (avoids instant spike & abrupt step-back).
                    const float reversalEaseScale = OW::TargetPipeline::ComputeReversalEaseScale(
                        candidate.targetReversalActive,
                        candidate.targetReversalElapsedMs);
                    const float intentGain = std::clamp(
                        candidate.intentGain * tacticalDec.gainScale * trackAcquireGain, 0.0f, 1.0f);
                    const float combinedGain = intentGain * reversalEaseScale;
                    const bool willFireTrackingSingleShot = OW::AimControl::ShouldFireTrackingSingleShot(
                        IsSingleShotFirePolicy(),
                        insideEffectiveHitbox,
                        autoFireRayAllowed,
                        trackingChargeAndAmmoAllows);
                    const bool dispatchedViaHumanizer = TryDispatchHumanizerMotion(
                        connectionEpoch,
                        trackingControlTargetKey,
                        aim,
                        candidate,
                        applyInHitboxStop || willFireTrackingSingleShot,
                        inHitboxTargetAngle,
                        !willFireTrackingSingleShot && motionAssist.HasFollowDisplacement(),
                        intentGain,
                        reversalEaseScale,
                        &preTakeoverCmd,
                        &outputDelta,
                        trackResolveDtSec * 1000.0f,
                        tacticalDec.initiation.engaged);
                    bool moved = false;
                    if (dispatchedViaHumanizer) {
                        // True dispatched 1kHz (dx, dy) packets feed KinematicTailController's
                        // velocity EMA directly from MicroTickOutputPacer (fixing Bug #3).
                        moved = !zeroAssistInsideHitbox && combinedGain > 0.001f;
                        if (moved) {
                            g_trackingMoves++;
                        }
                    } else if (!trackSkipRuleSmooth) {
                        if (combinedGain < 0.999f) {
                            outputDelta = outputDelta * combinedGain;
                            outputAngle = aim.local_angle + outputDelta;
                        }
                        moved = !zeroAssistInsideHitbox &&
                            combinedGain > 0.001f &&
                            ((!startLimiterProfile.enabled && !applyInHitboxStop) ||
                             outputDelta.Size() > 0.000001f);
                        if (moved) {
                            MoveAimDelta(aim.local_angle, outputAngle, -1, false, &aim.target_angle);
                            g_trackingMoves++;
                        }
                    }
                    RuntimeTactical().lastTrackingWasPreAim = false;
                    RuntimeTactical().lastTrackingWasInDeadzone = false;
                    RuntimeTactical().lastTrackingWasInsideHitboxStop = applyInHitboxStop;
                    RuntimeTactical().lastTrackingMoved = moved;
                    if (OW::Config::aimVerboseLog) {
                        Diagnostics::Aim("tracking.tick moved=%d delta_counts_est=(x_from_yaw=%.1f,y_from_pitch=%.1f) target_dist=%.1f",
                            moved ? 1 : 0,
                            -outputDelta.Y * OW::Config::OutputYawCountsPerRadian(),
                            outputDelta.X * OW::Config::OutputPitchCountsPerRadian(),
                            CameraPosition().DistTo(aimTarget));
                    }

                    // Single Shot is a complete fire cycle even when the
                    // selected motion behavior is Tracking.  Wait for a
                    // fresh sample that is already inside the effective
                    // native hit window, submit once, then leave the held
                    // activation cycle through the guard at function entry.
                    if (OW::AimControl::ShouldFireTrackingSingleShot(
                            IsSingleShotFirePolicy(),
                            insideEffectiveHitbox,
                            autoFireRayAllowed,
                            trackingChargeAndAmmoAllows)) {
                        const bool submitted = FirePrimaryNormal(
                            OW::OutputOwnerSource::GlobalAim,
                            kGlobalAimGeneratedFireOwnerKey);
                        if (submitted) {
                            trackingSingleShotFired = true;
                            singleShotTargetKey = trackingTargetKey;
                            singleShotTargetGen = target.actor_generation;
                            RecordTacticalShotTelemetry(candidate, trackNowMs);
                            MarkAimShot(state);
                            ++g_flickFires;
                            Diagnostics::Aim("tracking.single_shot fired hitbox_check=passed");
                            break;
                        }
                    }
                } else {
                    Diagnostics::Aim("tracking no_move reason=smoothed_angle_zero local=(%.9f,%.9f,%.9f) target=(%.9f,%.9f,%.9f)",
                        aim.local_angle.X,
                        aim.local_angle.Y,
                        aim.local_angle.Z,
                        aim.target_angle.X,
                        aim.target_angle.Y,
                        aim.target_angle.Z);
                }
            }

            if (!holdThisTick)
                releaseHeldFire();

            if (!WaitForAimbotFrameOrTimeout(trackingFrameSeq, 1)) break;
        }
        releaseHeldFire();
        {
            auto& rtExit = RuntimeTactical();
            const bool abnormalExit =
                !AimModeStructureCurrent() ||
                !OW::RuntimeWorkersRunning() ||
                !OW::ProcessConnection::IsConnected() ||
                OW::ProcessConnection::ConnectionEpoch() != connectionEpoch ||
                !OW::RuntimeOutputTransitionMatches(outputTransitionEpoch) ||
                IsLocalReloading() ||
                OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim) ||
                LocalEntity().HeroID != localForWeapon.HeroID ||
                TrackingHoldTimedOut(state);
            bool preserveTail = false;
            if (trackingSingleShotFired && !abnormalExit) {
                StartPostFireFollowThroughTail(singleShotTargetKey, singleShotTargetGen, connectionEpoch);
                preserveTail = rtExit.engine.KinematicTail().Active();
                if (!preserveTail && OW::Config::IsHumanizerMotionActive() &&
                    (rtExit.humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed())) {
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                    preserveTail = rtExit.softFadeIssued;
                }
            } else if (!abnormalExit && !IsAimKeyPressed()) {
                // If already gliding in PostKillDropout when player releases key, let outer loop finish.
                if (rtExit.engine.KinematicTail().Active()) {
                    rtExit.tailSawKeyUp = true;
                    preserveTail = true;
                } else {
                    OW::Tactical::TailExitEligibility elig{};
                    elig.normalKeyRelease = true;
                    elig.fromPreAimParked = rtExit.lastTrackingWasPreAim;
                    elig.fromStationaryOrDeadzone =
                        rtExit.lastTrackingWasInDeadzone || !rtExit.lastTrackingMoved;
                    elig.fromInsideHitboxStop = rtExit.lastTrackingWasInsideHitboxStop;
                    elig.abnormalExit = false;
                    const auto& activePreset = OW::Config::View_activeResolvedBehaviorPreset();
                    const uint64_t relNowUs = OW::TargetingDetail::MonotonicNowUs();
                    const uint64_t relNowMs = relNowUs / 1000ULL;
                    if (rtExit.engine.KinematicTail().BeginTrackingRelease(
                            relNowMs, relNowUs, activePreset.tailMotion, elig)) {
                        OW::ResetMouseMoveQuantizationState(OW::DefaultMouseMoveQuantizationState());
                        rtExit.activeTailConfig = activePreset.tailMotion;
                        rtExit.lastTailStepUs = relNowUs;
                        rtExit.tailSawKeyUp = true;
                        rtExit.tailUsesHumanizer = OW::Config::IsHumanizerMotionActive();
                        preserveTail = true;
                    } else if (OW::Config::IsHumanizerMotionActive() &&
                               (rtExit.humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed())) {
                        DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                        preserveTail = rtExit.softFadeIssued;
                    }
                }
            }
            if (!preserveTail) {
                AbortActiveTailAndDisarm();
            }
            if (state.trackingTargetKey != 0 ||
                OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim)) {
                ResetTrackingTargetContinuity(
                    state,
                    preserveTail ? "tracking_loop_exit_handoff_tail" : "tracking_loop_exit",
                    preserveTail);
                if (OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim)) {
                    ResetTrackingSession(state);
                }
            }
        }
    }

    inline void RunMagneticTrigger(RuntimeState& state) {
        const std::uint64_t connectionEpoch =
            OW::ProcessConnection::ConnectionEpoch();
        const std::uint64_t outputTransitionEpoch =
            OW::RuntimeOutputTransitionEpoch();
        if (connectionEpoch == 0 || !OW::ProcessConnection::IsConnected()) {
            ResetMagneticTriggerQuantization(state, "connection_unavailable");
            return;
        }
        if (InputSequenceBlocksAim("magnetic_trigger")) {
            ResetMagneticTriggerQuantization(state, "sequence_preempted");
            return;
        }
        ObserveReleaseFireInput(state);
        UpdateFlickShotCooldown(state);
        if (!IsAimKeyPressed()) {
            if (!RuntimeTactical().engine.KinematicTail().Active() &&
                !RuntimeTactical().softFadeIssued) {
                DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
            }
            RuntimeTactical().trackingChargeGate.Reset();
            RuntimeTactical().pendingChargeRamp = false;
            RuntimeTactical().acquireRamp.Reset();
            RuntimeTactical().boneResolver.ContinuousAnchor().Reset();
            ResetTrackingSession(state);
            return;
        }
        if (IsLocalReloading()) {
            ResetMagneticTriggerQuantization(state, "reloading");
            return;
        }
        if (ShouldYieldToActivePostFireTail()) {
            // Let outer StepActiveKinematicTail complete the post-fire fence + follow-through
            // glide (and any 15-50ms kill upgrade) before resuming next-shot magnetic pull.
            return;
        }

        const TrackingSessionIdentity sessionIdentity = CurrentTrackingSessionIdentity();
        EnsureTrackingSession(state, sessionIdentity);
        if (TrackingHoldTimedOut(state)) {
            ResetMagneticTriggerQuantization(state, "session_timeout_held");
            static DWORD lastAssistTimeoutLogTick = 0;
            const DWORD now = GetTickCount();
            if (lastAssistTimeoutLogTick == 0 || now - lastAssistTimeoutLogTick >= 250) {
                Diagnostics::Aim("magnetic_trigger skipped reason=session_timeout_held hero=0x%llX slot=%d key=%d",
                    static_cast<unsigned long long>(sessionIdentity.heroId),
                    sessionIdentity.slotIndex + 1,
                    sessionIdentity.aimKey);
                lastAssistTimeoutLogTick = now;
            }
            OW::TargetingDetail::ResetTargetLockRuntime();
            return;
        }

        g_flickAttempts++;
        const int behavior = OW::Config::ClampAimBehaviorIndex(OW::Config::View_aimBehavior());
        const c_entity localAtEntry = LocalEntity();
        Diagnostics::Aim("magnetic_trigger.enter shooted=%d reloading=%d trackingScale=%.6f speedScale=%.3f method=%d acceleration=%.6f prediction=%d",
            FireCycleShotIssued(state) ? 1 : 0,
            IsLocalReloading(localAtEntry) ? 1 : 0,
            OW::Config::View_Tracking_smooth(),
            OW::Config::View_activeResolvedBehaviorPreset().speedScale,
            OW::Config::AimBehaviorMethod(behavior),
            0.0f,
            OW::Config::View_Prediction() ? 1 : 0);



        if (OW::Config::aimDryRun) {
            ResetMagneticTriggerQuantization(state, "dry_run");
            static DWORD lastDryRunLog = 0;
            const DWORD now = GetTickCount();
            if (now - lastDryRunLog >= static_cast<DWORD>(OW::Config::aimDryRunLogIntervalMs)) {
                lastDryRunLog = now;
                const auto candidate = OW::AcquireCurrentAimTarget(OW::Config::View_Prediction());
                const Vector3 vec = candidate.valid ? candidate.aimPoint : Vector3{};
                OW::AimCandidateConfig selectedSettings3(OW::Config::selectedAimHero);
                if (!IsZeroVector(vec)) {
                    float deadzoneDistance = 0.0f;
                    const float deadzoneDampingScale = TrackingDeadzoneDampingScale(vec, &deadzoneDistance);
                    PrepareAimCharge(state);
            AimData aim = BuildAimData(
                        vec,
                        false,
                        OW::Config::AimBehaviorSmoothInput(behavior, OW::Config::View_Tracking_smooth(), deadzoneDampingScale),
                        0.0f);
                    const float hitWindow = OW::Config::aimbotEffectiveHitWindow;
                    const bool hitBeforeMove = OW::InCandidateHitWindow(candidate, aim.local_angle, aim.target_angle, aim.local_pos, vec);
                    const bool hitAfterMove = !hitBeforeMove &&
                        deadzoneDampingScale > 0.0f &&
                        OW::InCandidateHitWindow(candidate, aim.smoothed_angle, aim.target_angle, aim.local_pos, vec);
                    const Vector3 rawDelta = aim.target_angle - aim.local_angle;
                    Vector3 previewDelta{};
                    if (!hitBeforeMove &&
                        deadzoneDampingScale > 0.0f &&
                        !IsZeroVector(aim.smoothed_angle)) {
                        previewDelta = aim.smoothed_angle - aim.local_angle;
                    }
                    const float pitchScale = std::clamp(
                        OW::Config::View_aimbotPitchScale(),
                        0.1f,
                        3.0f);
                    OW::MouseMoveQuantizationState previewState{};
                    const OW::MouseMoveQuantizationResult preview =
                        OW::QuantizeMouseMoveCounts(
                            -previewDelta.Y * OW::Config::OutputYawCountsPerRadian(),
                            previewDelta.X * OW::Config::OutputPitchCountsPerRadian() * pitchScale,
                            -rawDelta.Y * OW::Config::OutputYawCountsPerRadian(),
                            rawDelta.X * OW::Config::OutputPitchCountsPerRadian() * pitchScale,
                            previewState,
                            !hitBeforeMove);
                    Diagnostics::Aim("dryrun.magnetic_trigger local_angle_deg=(%.4f,%.4f) target_angle_deg=(%.4f,%.4f) delta_deg=(%.4f,%.4f) hitbox=%.4f would_fire=%d inside_hit_window=%d would_enqueue=%d preview_counts=(%d,%d) forced_min_step=%d post_move_hit=%d deadzoneDistance=%.3f deadzoneScale=%.3f target_pos=(%.1f,%.1f,%.1f)",
                        RAD2DEG(aim.local_angle.X), RAD2DEG(aim.local_angle.Y),
                        RAD2DEG(aim.target_angle.X), RAD2DEG(aim.target_angle.Y),
                        RAD2DEG(aim.target_angle.X - aim.local_angle.X), RAD2DEG(aim.target_angle.Y - aim.local_angle.Y),
                        hitWindow,
                        hitBeforeMove ? 1 : 0,
                        hitBeforeMove ? 1 : 0,
                        (!hitBeforeMove &&
                            (preview.countX != 0 || preview.countY != 0)) ? 1 : 0,
                        preview.countX,
                        preview.countY,
                        preview.forcedMinimumStep ? 1 : 0,
                        hitAfterMove ? 1 : 0,
                        deadzoneDistance,
                        deadzoneDampingScale,
                        vec.X, vec.Y, vec.Z);
                } else {
                    Diagnostics::Aim("dryrun.magnetic_trigger no_target_vector targetIndex=%d entities=%zu",
                        OW::Config::Targetenemyi,
                        OW::TargetingDetail::SnapshotEntities().size());
                }
            }
            WaitForAimbotFrameOrTimeout(1);
            return;
        }

        if (!FireCycleShotIssued(state) && GlobalAimFirePolicyAllowsGeneratedFire())
            ArmDelayedShot(state);

        uint64_t magneticFrameSeq = OW::CurrentPublishedFrameSequence();
        uint64_t lastMagResolveUs = 0;
        const uint64_t entryHeroId = LocalEntity().HeroID;
        bool magneticFiredThisLoop = false;
        uint64_t magneticFiredKey = 0;
        uint64_t magneticFiredGen = 0;
        {
            auto& rtMagEntry = RuntimeTactical();
            auto& tail = rtMagEntry.engine.KinematicTail();
            if (tail.Active() && !(IsSingleShotFirePolicy() && FireCycleShotIssued(state))) {
                tail.Abort();
                rtMagEntry.tailSawKeyUp = false;
                rtMagEntry.tailUsesHumanizer = false;
            }
        }
        while (AimModeStructureCurrent() && OW::RuntimeWorkersRunning() && IsAimKeyPressed() &&
               OW::ProcessConnection::IsConnected() &&
               OW::ProcessConnection::ConnectionEpoch() == connectionEpoch &&
               OW::RuntimeOutputTransitionMatches(outputTransitionEpoch) &&
               !IsLocalReloading() &&
               !OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim)) {
            if (IsSingleShotFirePolicy() && FireCycleShotIssued(state))
                break;
            magneticFrameSeq = RefreshAimbotConsumerFrame();
            if (LocalEntity().HeroID != entryHeroId)
                break;
            if (OW::RuntimeMouseMoveOwnership().IsPacerSoftMuted()) {
                OW::HoldAimSmoothingState();
                ResetMagneticTriggerQuantization(state, "skill_soft_mute");
                if (RuntimeTactical().humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed()) {
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
                }
                if (!WaitForAimbotFrameOrTimeout(magneticFrameSeq, 1)) break;
                continue;
            }
            UpdateFlickShotCooldown(state);
            const AimFirePhase::Phase firePhase = ResolveMagneticFirePhase(state);
            if (TrackingHoldTimedOut(state)) {
                ResetMagneticTriggerQuantization(state, "session_timeout");
                break;
            }

            OW::TargetingDetail::ObserveIntentCamera(
                OW::TargetingDetail::SnapshotFovRuntimeContext(),
                connectionEpoch,
                OW::TargetingDetail::SnapshotTargetLockRuntime().active);
            OW::TargetingDetail::SetActiveFirePhase(firePhase, true);
            const auto candidate = OW::AcquireCurrentAimTarget(OW::Config::View_Prediction());
            bool magReleaseFired = false;
            if (CompleteReleasedAimAtCrosshair(state, false, &candidate, &magReleaseFired)) {
                if (magReleaseFired && candidate.valid) {
                    magneticFiredThisLoop = true;
                    magneticFiredKey = candidate.entityKey != 0
                        ? candidate.entityKey
                        : TwoStageEntityKey(candidate.entitySnapshot);
                    magneticFiredGen = candidate.entitySnapshot.actor_generation;
                }
                break;
            }
            const Vector3 vec = candidate.valid ? candidate.aimPoint : Vector3{};
            OW::AimCandidateConfig selectedSettings4(OW::Config::selectedAimHero);
            const bool contourEnabled = IsGlobalVisionModeActive();
            const auto& contourCandidate = candidate;
            const bool contourActive = contourEnabled && contourCandidate.valid &&
                !contourCandidate.entitySnapshot.Vis;
            if (contourActive) {
                if (!ContourModeSupported()) {
                    state.contourContact.Reset();
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                    if (!WaitForAimbotFrameOrTimeout(magneticFrameSeq, 1)) break;
                    continue;
                }
                state.contourContact.Observe(
                    contourCandidate.contour.evidence,
                    V2::Vision::MonotonicMs(),
                    contourCandidate.contour.touchDelayMs,
                    contourCandidate.contour.lostGraceMs);
                ReportContourStatus(state, contourCandidate);
            } else if (contourEnabled) {
                state.contourContact.Reset();
            }
            if (IsZeroVector(vec)) {
                if(CompleteReleasedAimAtCrosshair(state,true)) break;
                ResetMagneticTriggerQuantization(state, "no_target");
                DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                Diagnostics::Aim("magnetic_trigger no_move reason=no_target_vector targetIndex=%d entities=%zu",
                    OW::Config::Targetenemyi,
                    OW::TargetingDetail::SnapshotEntities().size());
                if (!WaitForAimbotFrameOrTimeout(magneticFrameSeq, 1)) break;
                continue;
            }

            // §5.4, §5.5, §8.2: Hard-forbid through-wall magnetic pull & fire during PreAim or
            // PeekEmerge ReactionDelayGate while preserving fire-phase cooldown timing.
            if (candidate.tier != OW::VisibilityTier::Engageable ||
                candidate.reactionRemainingMs > 0.0f) {
                ResetMagneticTriggerQuantization(
                    state, candidate.tier == OW::VisibilityTier::PreAim ? "preaim_hold" : "reaction_gate");
                DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                OW::HoldAimSmoothingState();
                if (!WaitForAimbotFrameOrTimeout(magneticFrameSeq, 1)) break;
                continue;
            }

            const c_entity& target = candidate.entitySnapshot;
            if (!IsPrimaryTargetSnapshotActionable(target)) {
                if(CompleteReleasedAimAtCrosshair(state,true)) break;
                ResetMagneticTriggerQuantization(state, "target_not_actionable");
                DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                Diagnostics::Aim("magnetic_trigger no_move reason=target_not_actionable targetIndex=%d vec=(%.9f,%.9f,%.9f)",
                    OW::Config::Targetenemyi,
                    vec.X,
                    vec.Y,
                    vec.Z);
                if (!WaitForAimbotFrameOrTimeout(magneticFrameSeq, 1)) break;
                continue;
            }

            PrepareMagneticTriggerQuantization(
                state,
                state.trackingSessionGeneration,
                connectionEpoch,
                TwoStageEntityKey(target));

            const OW::Tactical::TacticalPolicyConfig magTacticalCfg = ReadActiveTacticalConfig();
            const uint64_t magNowMs = GetTickCount64();
            const uint64_t magNowUs = OW::TargetingDetail::MonotonicNowUs();
            RuntimeTactical().engine.KinematicTail().DrainDispatchedMicroTicks(magNowUs);
            SyncTacticalRuntimeConfig(magTacticalCfg, magNowMs, LocalEntity().HeroID);
            ObserveCandidateTelemetryEvents(candidate, magNowMs);

            if (!FireCycleShotIssued(state) && GlobalAimFirePolicyAllowsGeneratedFire())
                PrimeDelayedShot(state);

            OW::Humanizer::HumanizerMacroCommand magTakeoverCmd{};
            const auto magFovSnap = OW::TargetingDetail::SnapshotFovRuntimeContext();
            const Vector3 magCamPos = magFovSnap.valid ? magFovSnap.camera : CameraPosition();
            const auto& activeMagPreset = OW::Config::View_activeResolvedBehaviorPreset();
            const float magResolveDtSec = (lastMagResolveUs != 0 && magNowUs > lastMagResolveUs)
                ? std::clamp(static_cast<float>(magNowUs - lastMagResolveUs) / 1'000'000.0f, 0.0005f, 0.050f)
                : OW::kAimStartLimiterDefaultDeltaTimeSeconds;
            lastMagResolveUs = magNowUs;
            const OW::SkeletonBoneMask magUserMask =
                ResolveAllowedBoneMaskForCandidate(target, magCamPos.DistTo(vec));
            const auto magBoneOut = ResolveBehaviorBoneTick(
                OW::Remake::BehaviorKind::MagneticTrigger,
                candidate,
                vec,
                magResolveDtSec,
                magUserMask);
            const Vector3 resolvedMagAimPoint =
                (magBoneOut.valid && !IsZeroVector(magBoneOut.guidanceAimPoint))
                    ? magBoneOut.guidanceAimPoint
                    : vec;
            float magErrYawDeg = 0.0f, magErrPitchDeg = 0.0f;
            if (magFovSnap.valid) {
                OW::TargetingDetail::ComputeAngularErrorDeg(
                    magFovSnap, resolvedMagAimPoint, magErrYawDeg, magErrPitchDeg);
            }
            const bool magSupportsCharge = OW::HeroSupportsWeaponCharge(
                LocalEntity().HeroID, OW::Config::View_aimbotAttack());
            const auto magTactical = EvaluateBehaviorTacticalTick(
                candidate, magCamPos,
                resolvedMagAimPoint, magNowMs, magNowUs, magSupportsCharge,
                magErrYawDeg, magErrPitchDeg, magTacticalCfg, &magTakeoverCmd);
            if (magTactical.suppressPull || magTactical.deferFlickUntilReady) {
                ResetMagneticTriggerQuantization(state, "tactical_hold");
                DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                OW::HoldAimSmoothingState();
                if (!WaitForAimbotFrameOrTimeout(magneticFrameSeq, 1)) break;
                continue;
            }
            const float magAcquireGain = RuntimeTactical().acquireRamp.Step(
                candidate.entityKey != 0 ? candidate.entityKey : TwoStageEntityKey(target),
                target.actor_generation,
                candidate.transition,
                candidate.humanLedSwitch,
                magResolveDtSec,
                activeMagPreset.switchingFeel);

            const Vector3 aimTarget = magTactical.effectiveAimPoint;
            const OW::HitboxMotionAssist::Response motionAssist =
                AdvanceHitboxMotionAssist(state, candidate, target);
            float deadzoneDistance = 0.0f;
            const float deadzoneDampingScale = TrackingDeadzoneDampingScale(aimTarget, &deadzoneDistance);
            const float smoothInput = OW::Config::AimBehaviorSmoothInput(
                behavior,
                OW::Config::View_Tracking_smooth() * firePhase.trackingScale,
                deadzoneDampingScale);
            PrepareAimCharge(state);
            const bool magSkipRuleSmooth = ShouldSkipRuleSmoothingForNeuralPlanner();
            AimData aim = BuildAimData(
                aimTarget,
                false,
                smoothInput,
                0.0f,
                -1,
                -1.0f,
                false,
                !magSkipRuleSmooth);
            if (!magSkipRuleSmooth && !IsZeroVector(aim.smoothed_angle)) {
                Vector3 phasedDelta = aim.smoothed_angle - aim.local_angle;
                phasedDelta.X *= firePhase.pitchScale; // pitch drives screen Y
                phasedDelta.Y *= firePhase.yawScale;   // yaw drives screen X
                aim.smoothed_angle = aim.local_angle + phasedDelta;
            }
            const float hitWindow = OW::Config::aimbotEffectiveHitWindow;
            const float contactDistance = aim.valid ? aim.local_pos.DistTo(vec) : 0.0f;
            const OW::SkeletonBoneMask allowedMask =
                (magBoneOut.valid && magBoneOut.fireAcceptanceMask != 0u)
                    ? magBoneOut.fireAcceptanceMask
                    : ResolveAllowedBoneMaskForCandidate(target, contactDistance);
            const bool magOverrideAcceptMask = magBoneOut.valid && magBoneOut.fireAcceptanceMask != 0u;
            const int magResolvedBoneOverride = magBoneOut.valid ? magBoneOut.resolvedBoneId : -1;
            const bool hitBeforeMove = aim.valid && EvaluateTrueCandidateHitWindow(
                candidate, aim.local_angle, aim.local_pos, vec, allowedMask,
                magOverrideAcceptMask, magResolvedBoneOverride);
            ReportReleasedAimProgress(state,aim,aimTarget,hitWindow,hitBeforeMove);
            bool hitAfterMove = hitBeforeMove;

            const bool magneticAutoFireRayAllowed = !magTactical.suppressFire &&
                OW::CandidateAutoFireGateAllowed(candidate);
            const bool magChargeAndAmmoAllows = SlotChargeAndAmmoAllowsFire(
                LocalEntity(),
                OW::Config::View_aimbotAttack(),
                OW::Config::ActiveSlotBehaviorTuning(),
                /*checkEmptyAmmo=*/true);

            if (OW::AimControl::ShouldFireDelayedTimeout(
                    FireCycleShotIssued(state),
                    GlobalAimFirePolicyAllowsGeneratedFire(),
                    magneticAutoFireRayAllowed,
                    hitBeforeMove,
                    /*stageAllows=*/true,
                    magChargeAndAmmoAllows,
                    DelayedShotTimedOut(state))) {
                const c_entity local = LocalEntity();
                ResetMagneticTriggerQuantization(state, "delayed_shot_timeout");
                Diagnostics::Aim("magnetic_trigger delayed_shot timeout target=%d localHero=0x%llX",
                    OW::Config::Targetenemyi,
                    static_cast<unsigned long long>(local.HeroID));
                if(!FirePrimaryNormal()) { if (!WaitForAimbotFrameOrTimeout(magneticFrameSeq, 1)) break; continue; }
                magneticFiredThisLoop = true;
                magneticFiredKey = candidate.entityKey != 0 ? candidate.entityKey : TwoStageEntityKey(target);
                magneticFiredGen = target.actor_generation;
                RecordTacticalShotTelemetry(candidate, magNowMs);
                ++g_flickFires;
                StampFlickFire(state);
                MarkAimShot(state);
                break;
            }

            const float magneticReversalEase = OW::TargetPipeline::ComputeReversalEaseScale(
                candidate.targetReversalActive,
                candidate.targetReversalElapsedMs);
            const float magneticIntentGain = std::clamp(
                candidate.intentGain * magTactical.gainScale * magAcquireGain, 0.0f, 1.0f);
            const float magneticMoveGain = magneticIntentGain * (hitBeforeMove ? 1.0f : magneticReversalEase);
            const bool stopAssistInsideHitbox = OW::Config::AimBehaviorStopAssistInsideHitbox(
                OW::Config::kAimBehaviorMagneticTrigger);
            const bool willFireNow = hitBeforeMove &&
                magneticAutoFireRayAllowed &&
                magChargeAndAmmoAllows &&
                !FireCycleShotIssued(state) &&
                GlobalAimFirePolicyAllowsGeneratedFire() &&
                firePhase.readyToFire;
            const Vector3 magInHitboxAngle = (hitBeforeMove && motionAssist.HasFollowDisplacement())
                ? OW::HitboxMotionAssist::ComputeInHitboxTargetAngle(
                    aim.local_angle, contactDistance, motionAssist)
                : aim.local_angle;
            Vector3 magDirectRuleDelta{};
            const bool magInsideStop = hitBeforeMove && (stopAssistInsideHitbox || willFireNow);
            const bool magHasFollow = !willFireNow && !firePhase.paused && motionAssist.HasFollowDisplacement();
            if (magInsideStop) {
                if (magHasFollow) {
                    magDirectRuleDelta = magInHitboxAngle - aim.local_angle;
                    magDirectRuleDelta.X *= firePhase.pitchScale;
                    magDirectRuleDelta.Y *= firePhase.yawScale;
                }
            } else if (!magSkipRuleSmooth && !IsZeroVector(aim.smoothed_angle) && deadzoneDampingScale > 0.0f) {
                magDirectRuleDelta = aim.smoothed_angle - aim.local_angle;
            }
            const bool magUsedHumanizer = TryDispatchHumanizerMotion(
                connectionEpoch,
                TwoStageEntityKey(target),
                aim,
                candidate,
                magInsideStop,
                magInHitboxAngle,
                magHasFollow,
                magneticIntentGain,
                hitBeforeMove ? 1.0f : magneticReversalEase,
                &magTakeoverCmd,
                &magDirectRuleDelta,
                magResolveDtSec * 1000.0f,
                magTactical.initiation.engaged);
            if (magUsedHumanizer) {
                if (magInsideStop) {
                    ResetMagneticTriggerQuantization(state, "inside_hit_window_humanizer");
                } else if (magneticMoveGain > 0.001f) {
                    // True 1kHz dispatched packets feed KinematicTailController directly via MicroTickOutputPacer.
                    g_trackingMoves++;
                }
            } else if (magSkipRuleSmooth) {
                // Rare mid-frame DLL fallback: next tick computes rule planner cleanly.
            } else if (magInsideStop) {
                ResetMagneticTriggerQuantization(state, "inside_hit_window");
                if (!willFireNow && !firePhase.paused && motionAssist.HasFollowDisplacement() &&
                    magneticIntentGain > 0.001f) {
                    const Vector3 inHitboxAngle =
                        OW::HitboxMotionAssist::ComputeInHitboxTargetAngle(
                            aim.local_angle, contactDistance, motionAssist);
                    Vector3 followDelta = inHitboxAngle - aim.local_angle;
                    followDelta.X *= firePhase.pitchScale * magneticIntentGain;
                    followDelta.Y *= firePhase.yawScale * magneticIntentGain;
                    if (std::isfinite(followDelta.X) && std::isfinite(followDelta.Y) &&
                        followDelta.Size() > 0.000001f) {
                        OW::HoldAimSmoothingState();
                        MoveAimDelta(aim.local_angle, aim.local_angle + followDelta, -1, false, &aim.target_angle);
                        g_trackingMoves++;
                    }
                }
                Diagnostics::Aim("magnetic_trigger.tick inside_hit_window=1 forced_min_step=0 regime=%s hitbox=%.4f",
                    OW::HitboxMotionAssist::RegimeName(motionAssist.regime),
                    hitWindow);
            } else {
                Vector3 outputAngle = aim.smoothed_angle;
                if (deadzoneDampingScale <= 0.0f ||
                    IsZeroVector(outputAngle) ||
                    !std::isfinite(outputAngle.X) ||
                    !std::isfinite(outputAngle.Y) ||
                    !std::isfinite(outputAngle.Z)) {
                    outputAngle = aim.local_angle;
                }
                if (deadzoneDampingScale <= 0.0f) {
                    OW::HoldAimSmoothingState();
                    if (OW::Config::aimVerboseLog) {
                        Diagnostics::Aim("magnetic_trigger.deadzone_fallback distancePx=%.3f radiusPx=%.3f inside_hit_window=0 fallback=raw_target_delta",
                            deadzoneDistance,
                            OW::Config::ClampTrackingDeadzonePixels(
                                OW::Config::View_aimbotTrackingDeadzone()));
                    }
                }

                const Vector3 rawDelta = aim.target_angle - aim.local_angle;
                const bool rawDeltaValid =
                    std::isfinite(rawDelta.X) &&
                    std::isfinite(rawDelta.Y) &&
                    std::isfinite(rawDelta.Z) &&
                    (std::fabs(rawDelta.X) > 0.0000001f ||
                        std::fabs(rawDelta.Y) > 0.0000001f);
                if (rawDeltaValid && magneticMoveGain > 0.001f) {
                    Vector3 phaseFallbackDelta = rawDelta;
                    phaseFallbackDelta.X *= firePhase.pitchScale * magneticMoveGain;
                    phaseFallbackDelta.Y *= firePhase.yawScale * magneticMoveGain;
                    const bool phaseFallbackValid =
                        std::isfinite(phaseFallbackDelta.X) &&
                        std::isfinite(phaseFallbackDelta.Y) &&
                        (std::fabs(phaseFallbackDelta.X) > 0.0000001f ||
                            std::fabs(phaseFallbackDelta.Y) > 0.0000001f);
                    const Vector3 phaseFallbackTarget =
                        aim.local_angle + phaseFallbackDelta;
                    const Vector3 outputDelta = (outputAngle - aim.local_angle) * magneticMoveGain;
                    outputAngle = aim.local_angle + outputDelta;
                    const bool hasSmoothedDelta =
                        std::isfinite(outputDelta.X) &&
                        std::isfinite(outputDelta.Y) &&
                        std::isfinite(outputDelta.Z) &&
                        (std::fabs(outputDelta.X) > 0.0000001f ||
                            std::fabs(outputDelta.Y) > 0.0000001f);
                    const OW::MouseMoveQuantizationResult moveResult =
                        MoveMagneticTriggerAimDelta(
                            state,
                            aim.local_angle,
                            outputAngle,
                            phaseFallbackTarget,
                            -1,
                            magneticMoveGain > 0.05f);
                    if (!hasSmoothedDelta && deadzoneDampingScale <= 0.0f) {
                        OW::HoldAimSmoothingState();
                    }
                    if (moveResult.dispatched) {
                        g_trackingMoves++;
                    }
                    if (moveResult.dispatched && hasSmoothedDelta) {
                        hitAfterMove = EvaluateTrueCandidateHitWindow(
                            candidate,
                            outputAngle,
                            aim.local_pos,
                            vec,
                            allowedMask,
                            magOverrideAcceptMask,
                            magResolvedBoneOverride);
                    }
                    static DWORD lastQuantizationTickLog = 0;
                    const DWORD quantizationLogNow = GetTickCount();
                    if (OW::Config::aimVerboseLog ||
                        lastQuantizationTickLog == 0 ||
                        quantizationLogNow - lastQuantizationTickLog >= 250) {
                        Diagnostics::Aim("magnetic_trigger.tick inside_hit_window=0 forced_min_step=%d mouse_enqueue=%d counts=(%d,%d) hitbox=%.4f deadzoneDistance=%.3f deadzoneScale=%.3f phaseScale=(track=%.3f yaw=%.3f pitch=%.3f) phase=(pause=%d recovery=%d prefire=%d ready=%d) hitAfter=%d",
                            moveResult.forcedMinimumStep ? 1 : 0,
                            moveResult.dispatched ? 1 : 0,
                            moveResult.countX,
                            moveResult.countY,
                            hitWindow,
                            deadzoneDistance,
                            deadzoneDampingScale,
                            firePhase.trackingScale,
                            firePhase.yawScale,
                            firePhase.pitchScale,
                            firePhase.paused ? 1 : 0,
                            firePhase.recovering ? 1 : 0,
                            firePhase.preFireBoost ? 1 : 0,
                            firePhase.readyToFire ? 1 : 0,
                            hitAfterMove ? 1 : 0);
                        lastQuantizationTickLog = quantizationLogNow;
                    }
                    if (phaseFallbackValid &&
                        moveResult.countX == 0 &&
                        moveResult.countY == 0) {
                        Diagnostics::Aim("magnetic_trigger invariant_warning outside_hit_window_zero_counts=1 raw_delta=(%.9f,%.9f,%.9f)",
                            rawDelta.X,
                            rawDelta.Y,
                            rawDelta.Z);
                    }
                } else {
                    ResetMagneticTriggerQuantization(state, "invalid_raw_target_delta");
                    Diagnostics::Aim("magnetic_trigger no_move reason=invalid_raw_target_delta inside_hit_window=0 raw_delta=(%.9f,%.9f,%.9f)",
                        rawDelta.X,
                        rawDelta.Y,
                        rawDelta.Z);
                }
            }

            if (!FireCycleShotIssued(state) &&
                magneticAutoFireRayAllowed &&
                magChargeAndAmmoAllows &&
                GlobalAimFirePolicyAllowsGeneratedFire() &&
                firePhase.readyToFire && hitBeforeMove) {
                ResetMagneticTriggerQuantization(state, "inside_hit_window_fire");
                if (OW::Config::aimVerboseLog) {
                    Diagnostics::Aim("magnetic_trigger.fire hitbox_check=passed before=%d after=%d",
                        hitBeforeMove ? 1 : 0,
                        hitAfterMove ? 1 : 0);
                }
                const bool submitted=FirePrimaryNormal();
                if(!submitted) { if (!WaitForAimbotFrameOrTimeout(magneticFrameSeq, 1)) break; continue; }
                magneticFiredThisLoop = true;
                magneticFiredKey = candidate.entityKey != 0 ? candidate.entityKey : TwoStageEntityKey(target);
                magneticFiredGen = target.actor_generation;
                RecordTacticalShotTelemetry(candidate, magNowMs);
                StampFlickFire(state);
                ++g_flickFires;
                MarkAimShot(state);
                break;
            }

            if (!WaitForAimbotFrameOrTimeout(magneticFrameSeq, 1)) break;
        }

        {
            auto& rtMagExit = RuntimeTactical();
            const bool magAbnormalExit =
                !AimModeStructureCurrent() ||
                !OW::RuntimeWorkersRunning() ||
                !OW::ProcessConnection::IsConnected() ||
                OW::ProcessConnection::ConnectionEpoch() != connectionEpoch ||
                !OW::RuntimeOutputTransitionMatches(outputTransitionEpoch) ||
                IsLocalReloading() ||
                OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim) ||
                TrackingHoldTimedOut(state) ||
                LocalEntity().HeroID != entryHeroId;
            if (magneticFiredThisLoop && !magAbnormalExit) {
                StartPostFireFollowThroughTail(magneticFiredKey, magneticFiredGen, connectionEpoch);
            }
            if (!rtMagExit.engine.KinematicTail().Active()) {
                if (magAbnormalExit) {
                    AbortActiveTailAndDisarm();
                } else if (OW::Config::IsHumanizerMotionActive() &&
                           (rtMagExit.humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed())) {
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                } else if (!rtMagExit.softFadeIssued) {
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
                }
            }
        }
        if (!IsAimKeyPressed()) {
            ResetTrackingSession(state);
        } else {
            const char* exitReason = "loop_exit";
            if (!OW::ProcessConnection::IsConnected() ||
                OW::ProcessConnection::ConnectionEpoch() != connectionEpoch) {
                exitReason = "connection_generation_changed";
            } else if (!OW::RuntimeOutputTransitionMatches(outputTransitionEpoch)) {
                exitReason = "output_transition_changed";
            } else if (IsLocalReloading()) {
                exitReason = "reloading";
            } else if (FireCycleShotIssued(state)) {
                exitReason = "fire_finished";
            } else if (OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim)) {
                exitReason = "sequence_preempted";
            } else if (TrackingHoldTimedOut(state)) {
                exitReason = "session_timeout";
            }
            ResetMagneticTriggerQuantization(state, exitReason);
        }
    }





    inline FlickRepeat::SessionIdentity CurrentOrdinaryFlickIdentity() {
        const auto selected = CurrentTrackingSessionIdentity();
        return { selected.heroId, OW::Config::View_aimbotAttack(), selected.slotIndex, selected.aimKey,
            OW::Config::configLoadGeneration.load(std::memory_order_acquire),
            OW::ProcessConnection::ConnectionEpoch(), OW::RuntimeOutputTransitionEpoch(), selected.slotId };
    }

    inline bool PrepareOrdinaryFlickSession(RuntimeState& state) {
        const auto identity = CurrentOrdinaryFlickIdentity();
        if (identity.configGeneration & 1u) {
            EndOrdinaryFlickActivation(state);
            return false;
        }
        if (FlickRepeat::PrepareSession(state.ordinaryFlick, identity)) {
            state.contourContact.Reset();
            OW::TargetingDetail::ResetContourSelection();
            OW::ResetAimSmoothingState();
        }
        return true;
    }



    inline void RunFlick(RuntimeState& state) {
        const std::uint64_t connectionEpoch =
            OW::ProcessConnection::ConnectionEpoch();
        const std::uint64_t outputTransitionEpoch =
            OW::RuntimeOutputTransitionEpoch();
        if (connectionEpoch == 0 || !OW::ProcessConnection::IsConnected())
            return;
        if (InputSequenceBlocksAim("flick"))
            return;
        const int behavior = OW::Config::ClampAimBehaviorIndex(OW::Config::View_aimBehavior());
        const c_entity localAtEntry = LocalEntity();
        const bool ordinaryFlick = behavior == OW::Config::kAimBehaviorFlick;
        const auto ordinaryIdentityAtEntry = ordinaryFlick
            ? CurrentOrdinaryFlickIdentity() : FlickRepeat::SessionIdentity{};
        const DWORD cadence = ordinaryFlick ? ResolveCurrentWeaponCadenceIntervalMs() : 0;
        const DWORD ordinaryInterval = cadence == 0 ? 0
            : (std::max)(cadence, ResolveFlickRestartDelayMs());
        if (IsAimKeyPressed() && !IsLocalReloading() && ShouldYieldToActivePostFireTail()) {
            // Preserve active post-fire fence + follow-through glide (and 15-50ms kill upgrade)
            // across the same key hold before OrdinaryFlick/Flick2nd mutates cycle state or aborts tail.
            return;
        }
        if (ordinaryFlick) {
            if (!PrepareOrdinaryFlickSession(state) || state.ordinaryFlick.identity != ordinaryIdentityAtEntry)
                return;
            const auto entryPhase = OrdinaryFlickPhase(state);
            const bool reloadingAtEntry = IsLocalReloading();
            if (!IsAimKeyPressed() || reloadingAtEntry ||
                !entryPhase.movementAllowed) {
                if (IsAimKeyPressed()) {
                    static DWORD lastFlickEntryGateLogTick = 0;
                    const DWORD now = GetTickCount();
                    if (lastFlickEntryGateLogTick == 0 || now - lastFlickEntryGateLogTick >= 1000) {
                        lastFlickEntryGateLogTick = now;
                        Diagnostics::Info(
                            "[V3 flick.gated] reloading=%d move=%d shotLatched=%d remMs=%.1f policyId=%d",
                            reloadingAtEntry ? 1 : 0,
                            entryPhase.movementAllowed ? 1 : 0,
                            state.ordinaryFlick.shotLatched ? 1 : 0,
                            entryPhase.remainingMs,
                            static_cast<int>(OW::ClampFirePolicy(OW::Config::View_aimbotFirePolicy())));
                    }
                }
                PauseOrdinaryFlickAndDisarm(state);
                return;
            }
            if (!IsSingleShotFirePolicy() || !state.singleShotIssued)
                ProjectFireCycleShot(state, false);
        }
        ObserveReleaseFireInput(state);
        if (!ordinaryFlick) UpdateFlickShotCooldown(state);
        if (!ordinaryFlick && FlickPostFireLockoutActive(state))
            return;
        if (!IsAimKeyPressed() || FireCycleShotIssued(state) ||
            (IsSingleShotFirePolicy() && state.singleShotIssued) ||
            IsLocalReloading())
            return;
        g_flickAttempts++;

        Diagnostics::Aim("flick.enter shooted=%d reloading=%d scale=%.6f speedScale=%.3f method=%d acceleration=%.6f prediction=%d",
            FireCycleShotIssued(state) ? 1 : 0,
            IsLocalReloading() ? 1 : 0,
            OW::Config::View_Flick_smooth(),
            OW::Config::View_activeResolvedBehaviorPreset().speedScale,
            OW::Config::AimBehaviorMethod(behavior),
            0.0f,
            OW::Config::View_Prediction() ? 1 : 0);



        // ---- Dry-run mode: log diagnostic info, don't move cursor ----
        if (OW::Config::aimDryRun) {
            static DWORD lastDryRunLog = 0;
            DWORD now = GetTickCount();
            if (now - lastDryRunLog >= (DWORD)OW::Config::aimDryRunLogIntervalMs) {
                lastDryRunLog = now;
                const auto candidate = OW::AcquireCurrentAimTarget(OW::Config::View_Prediction());
                const Vector3 vec = candidate.valid ? candidate.aimPoint : Vector3{};
                OW::AimCandidateConfig selectedSettings5(OW::Config::selectedAimHero);
                if (!IsZeroVector(vec)) {
                    PrepareAimCharge(state);
            AimData aim = BuildAimData(
                        vec,
                        true,
                        OW::Config::AimBehaviorSmoothInput(behavior, OW::Config::View_Flick_smooth()),
                        0.0f);
                    const float hitWindow = OW::Config::aimbotEffectiveHitWindow;
                    const bool wouldHit = OW::InCandidateHitWindow(candidate, aim.local_angle, aim.target_angle, aim.local_pos, vec);
                    Diagnostics::Aim("dryrun.flick local_angle_deg=(%.4f,%.4f) target_angle_deg=(%.4f,%.4f) "
                        "delta_deg=(%.4f,%.4f) hitbox=%.4f would_hit=%d target_pos=(%.1f,%.1f,%.1f)",
                        RAD2DEG(aim.local_angle.X), RAD2DEG(aim.local_angle.Y),
                        RAD2DEG(aim.target_angle.X), RAD2DEG(aim.target_angle.Y),
                        RAD2DEG(aim.target_angle.X - aim.local_angle.X), RAD2DEG(aim.target_angle.Y - aim.local_angle.Y),
                        hitWindow, wouldHit ? 1 : 0,
                        vec.X, vec.Y, vec.Z);
                } else {
                    Diagnostics::Aim("dryrun.flick no_target_vector targetIndex=%d entities=%zu",
                        OW::Config::Targetenemyi,
                        OW::TargetingDetail::SnapshotEntities().size());
                }
            }
            WaitForAimbotFrameOrTimeout(1);
            return; // Don't actually move cursor
        }

        if (GlobalAimFirePolicyAllowsGeneratedFire())
            ArmDelayedShot(state);
        const DWORD sessionStartedTick = GetTickCount();

        uint64_t flickFrameSeq = OW::CurrentPublishedFrameSequence();
        uint64_t lastFlickStepUs = 0;
        bool flickSeenTargetInLoop = false;
        bool flickFiredThisLoop = false;
        uint64_t flickFiredKey = 0;
        uint64_t flickFiredGen = 0;
        const uint64_t entryHeroId = LocalEntity().HeroID;
        if (RuntimeTactical().engine.KinematicTail().Active()) {
            RuntimeTactical().engine.KinematicTail().Abort();
            RuntimeTactical().tailSawKeyUp = false;
        }
        while (AimModeStructureCurrent() && OW::RuntimeWorkersRunning() && IsAimKeyPressed() &&
               OW::ProcessConnection::IsConnected() &&
               OW::ProcessConnection::ConnectionEpoch() == connectionEpoch &&
               OW::RuntimeOutputTransitionMatches(outputTransitionEpoch) &&
               (!IsSingleShotFirePolicy() || !FireCycleShotIssued(state)) &&
               (ordinaryFlick || !FireCycleShotIssued(state)) &&
               !IsLocalReloading() &&
               !OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim)) {
            flickFrameSeq = RefreshAimbotConsumerFrame();
            if (LocalEntity().HeroID != entryHeroId)
                break;
            if (OW::RuntimeMouseMoveOwnership().IsPacerSoftMuted()) {
                if (ordinaryFlick) PauseOrdinaryFlickAndDisarm(state, OW::Humanizer::HumanizerTransition::HardReset);
                else {
                    OW::HoldAimSmoothingState();
                    if (RuntimeTactical().humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed()) {
                        DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
                    }
                }
                OW::ResetMouseMoveQuantizationState(OW::DefaultMouseMoveQuantizationState());
                if (!WaitForAimbotFrameOrTimeout(flickFrameSeq, 1)) break;
                continue;
            }
            const FlickRepeat::Phase repeatPhase = ordinaryFlick
                ? OrdinaryFlickPhase(state) : FlickRepeat::Phase{};
            if (ordinaryFlick && !repeatPhase.movementAllowed) {
                PauseOrdinaryFlickAndDisarm(state);
                break;
            }
            if (ordinaryFlick && CurrentOrdinaryFlickIdentity() != state.ordinaryFlick.identity)
                break;
            if (ordinaryFlick && !FlickRepeat::ConsumeMovementSample(
                    state.ordinaryFlick, OW::consumerFrame->sequence)) {
                if (!WaitForAimbotFrameOrTimeout(flickFrameSeq, 1)) break;
                continue;
            }
            if (AimSessionTimedOut(sessionStartedTick, "flick"))
                break;
            if (LocalEntity().HeroID == OW::eHero::HERO_WIDOWMAKER &&
                !IsInputVkDown(V2::HeroSettings::Key(LocalEntity().HeroID, V2::HeroSettings::Action::Secondary))) {
                Diagnostics::Aim("flick no_move reason=widow_scope_not_held");
                if (ordinaryFlick) PauseOrdinaryFlickAndDisarm(state);
                if (!WaitForAimbotFrameOrTimeout(flickFrameSeq, 1)) break;
                continue;
            }

            OW::TargetingDetail::ObserveIntentCamera(
                OW::TargetingDetail::SnapshotFovRuntimeContext(),
                connectionEpoch,
                OW::TargetingDetail::SnapshotTargetLockRuntime().active);
            OW::TargetingDetail::SetActiveFirePhase(
                ResolveMagneticFirePhase(state),
                FireCycleShotIssued(state) && state.lastFlickFireTick != 0);
            const auto candidate = OW::AcquireCurrentAimTarget(OW::Config::View_Prediction());
            bool flickReleaseFired = false;
            if (CompleteReleasedAimAtCrosshair(state, false, &candidate, &flickReleaseFired)) {
                if (flickReleaseFired && candidate.valid) {
                    flickFiredThisLoop = true;
                    flickFiredKey = candidate.entityKey != 0
                        ? candidate.entityKey
                        : TwoStageEntityKey(candidate.entitySnapshot);
                    flickFiredGen = candidate.entitySnapshot.actor_generation;
                }
                break;
            }
            const Vector3 vec = candidate.valid ? candidate.aimPoint : Vector3{};
            OW::AimCandidateConfig selectedSettings6(OW::Config::selectedAimHero);
            const bool contourEnabled=IsGlobalVisionModeActive();
            const auto& contourCandidate = candidate;
            const bool contourActive = contourEnabled && contourCandidate.valid &&
                !contourCandidate.entitySnapshot.Vis;
            if(contourActive) {
                if(!ContourModeSupported()) {state.contourContact.Reset();break;}
                if(contourCandidate.valid) {
                    state.contourContact.Observe(contourCandidate.contour.evidence,
                        V2::Vision::MonotonicMs(),contourCandidate.contour.touchDelayMs,contourCandidate.contour.lostGraceMs);
                    ReportContourStatus(state,contourCandidate);
                } else {state.contourContact.Reset();ReportContourStatus(state,contourCandidate);}
            } else if (contourEnabled) {
                state.contourContact.Reset();
            }
            if (IsZeroVector(vec)) {
                CompleteReleasedAimAtCrosshair(state,true);
                Diagnostics::Aim("flick break reason=no_target_vector targetIndex=%d entities=%zu",
                    OW::Config::Targetenemyi,
                    OW::TargetingDetail::SnapshotEntities().size());
                break;
            }

            auto logFlickStall = [&](const char* reason, float gain = -1.0f, bool hitPre = false, float deltaLen = -1.0f) {
                static DWORD lastStallLog = 0;
                const DWORD now = GetTickCount();
                if (lastStallLog != 0 && now - lastStallLog < 500)
                    return;
                lastStallLog = now;
                Diagnostics::Info(
                    "[V3 flick.stall] reason=%s behavior=%d visMode=%d target=%d tier=%s reactionMs=%.1f vis=%d bone=%d rayWorld=%s rayActor=%s frac=%.3f stale=%s ageMs=%u latUs=%u hitFlags=0x%X hitEnt=0x%X gain=%.3f hitPre=%d repeat=%d delta=%.6f",
                    reason ? reason : "unknown",
                    behavior,
                    UI::Preferences::ActiveVisibilityMode(),
                    OW::Config::Targetenemyi,
                    OW::VisibilityTierName(candidate.tier),
                    candidate.reactionRemainingMs,
                    candidate.entitySnapshot.Vis ? 1 : 0,
                    candidate.boneId,
                    OW::RayDecisionStatusName(candidate.ray.world),
                    OW::RayDecisionStatusName(candidate.ray.actor),
                    candidate.ray.fraction,
                    OW::RayStaleReasonName(candidate.ray.staleReason),
                    candidate.ray.ageMs,
                    candidate.ray.latencyUs,
                    candidate.ray.hitFlags,
                    candidate.ray.hitEntityId,
                    gain,
                    hitPre ? 1 : 0,
                    repeatPhase.repeat ? 1 : 0,
                    deltaLen);
            };

            // §5.4, §5.5 & §8.2: Flick / Flick2nd / Reacquire hard-forbid flick movement and fire
            // while occluded in PreAim or while PeekEmerge ReactionDelayGate is active.
            if (candidate.tier != OW::VisibilityTier::Engageable ||
                candidate.reactionRemainingMs > 0.0f) {
                logFlickStall(candidate.tier != OW::VisibilityTier::Engageable
                    ? "not_engageable" : "reaction_delay_gate");
                if (ordinaryFlick) PauseOrdinaryFlickMovement(state);
                DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                OW::HoldAimSmoothingState();
                if (!WaitForAimbotFrameOrTimeout(flickFrameSeq, 1)) break;
                continue;
            }

            const c_entity& target = candidate.entitySnapshot;
            if (IsPrimaryTargetSnapshotActionable(target)) {
                const OW::Tactical::TacticalPolicyConfig flickTacticalCfg = ReadActiveTacticalConfig();
                const uint64_t flickNowMs = GetTickCount64();
                const uint64_t flickNowUs = OW::TargetingDetail::MonotonicNowUs();
                RuntimeTactical().engine.KinematicTail().DrainDispatchedMicroTicks(flickNowUs);
                SyncTacticalRuntimeConfig(flickTacticalCfg, flickNowMs, LocalEntity().HeroID);
                ObserveCandidateTelemetryEvents(candidate, flickNowMs);

                if (GlobalAimFirePolicyAllowsGeneratedFire())
                    PrimeDelayedShot(state);

                OW::Humanizer::HumanizerMacroCommand flickTakeoverCmd{};
                const auto flickFovSnap = OW::TargetingDetail::SnapshotFovRuntimeContext();
                const Vector3 flickCamPos = flickFovSnap.valid ? flickFovSnap.camera : CameraPosition();
                const auto& activeFlickPreset = OW::Config::View_activeResolvedBehaviorPreset();
                const float flickResolveDtSec = (lastFlickStepUs != 0 && flickNowUs > lastFlickStepUs)
                    ? std::clamp(static_cast<float>(flickNowUs - lastFlickStepUs) / 1'000'000.0f, 0.0005f, 0.050f)
                    : OW::kAimStartLimiterDefaultDeltaTimeSeconds;
                lastFlickStepUs = flickNowUs;
                const OW::SkeletonBoneMask flickUserMask =
                    ResolveAllowedBoneMaskForCandidate(target, flickCamPos.DistTo(vec));
                const auto flickBoneOut = ResolveBehaviorBoneTick(
                    ordinaryFlick ? OW::Remake::BehaviorKind::Flick : OW::Remake::BehaviorKind::Flick2nd,
                    candidate,
                    vec,
                    flickResolveDtSec,
                    flickUserMask);
                const Vector3 resolvedFlickBaseAim =
                    (flickBoneOut.valid && !IsZeroVector(flickBoneOut.guidanceAimPoint))
                        ? flickBoneOut.guidanceAimPoint
                        : vec;
                float flickErrYawDeg = 0.0f, flickErrPitchDeg = 0.0f;
                if (flickFovSnap.valid) {
                    OW::TargetingDetail::ComputeAngularErrorDeg(
                        flickFovSnap, resolvedFlickBaseAim, flickErrYawDeg, flickErrPitchDeg);
                }
                const bool flickSupportsCharge = OW::HeroSupportsWeaponCharge(
                    LocalEntity().HeroID, OW::Config::View_aimbotAttack());
                const auto flickTactical = EvaluateBehaviorTacticalTick(
                    candidate, flickCamPos,
                    resolvedFlickBaseAim, flickNowMs, flickNowUs, flickSupportsCharge,
                    flickErrYawDeg, flickErrPitchDeg, flickTacticalCfg, &flickTakeoverCmd);
                if (flickTactical.suppressPull || flickTactical.deferFlickUntilReady) {
                    if (ordinaryFlick) PauseOrdinaryFlickMovement(state);
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                    OW::HoldAimSmoothingState();
                    if (!WaitForAimbotFrameOrTimeout(flickFrameSeq, 1)) break;
                    continue;
                }

                TwoStageAimPlan twoStagePlan{};
                if (flickBoneOut.twoStageActive) {
                    twoStagePlan.active = true;
                    twoStagePlan.target = flickTactical.effectiveAimPoint;
                    twoStagePlan.triggerOpen = flickBoneOut.twoStageTriggerOpen;
                    twoStagePlan.innerStage = flickBoneOut.twoStageInnerStage;
                    twoStagePlan.methodOverride = flickBoneOut.innerMethodOverride;
                    twoStagePlan.smoothScale = flickBoneOut.innerSmoothScale;
                }
                const Vector3 aimTarget = twoStagePlan.active ? twoStagePlan.target : flickTactical.effectiveAimPoint;
                const float flickAcquireGain = RuntimeTactical().acquireRamp.Step(
                    candidate.entityKey != 0 ? candidate.entityKey : TwoStageEntityKey(target),
                    target.actor_generation,
                    candidate.transition,
                    candidate.humanLedSwitch || !flickSeenTargetInLoop,
                    flickResolveDtSec,
                    activeFlickPreset.switchingFeel);
                flickSeenTargetInLoop = true;
                const OW::HitboxMotionAssist::Response motionAssist =
                    AdvanceHitboxMotionAssist(state, candidate, target);
                const float smoothInput = OW::Config::AimBehaviorSmoothInput(
                    behavior,
                    OW::Config::View_Flick_smooth(),
                    twoStagePlan.smoothScale);
                if (ordinaryFlick && FlickRepeat::PrepareTarget(state.ordinaryFlick,
                    TwoStageEntityKey(target)))
                    OW::ResetAimSmoothingState();
                PrepareAimCharge(state);
                const bool flickSkipRuleSmooth = !repeatPhase.repeat && ShouldSkipRuleSmoothingForNeuralPlanner();
                AimData aim = BuildAimData(
                    aimTarget,
                    true,
                    smoothInput,
                    0.0f,
                    twoStagePlan.methodOverride,
                    -1.0f,
                    false,
                    !repeatPhase.repeat && !flickSkipRuleSmooth,
                    twoStagePlan.methodOverride < 0); // An explicit stage uses its Slot motion, above hero overrides.
                if (ordinaryFlick && !aim.valid) {
                    PauseOrdinaryFlickAndDisarm(state);
                    break;
                }
                const float contactDistance = aim.valid ? aim.local_pos.DistTo(vec) : 0.0f;
                const OW::SkeletonBoneMask allowedMask =
                    (flickBoneOut.valid && flickBoneOut.fireAcceptanceMask != 0u)
                        ? flickBoneOut.fireAcceptanceMask
                        : ResolveAllowedBoneMaskForCandidate(target, contactDistance);
                const bool flickOverrideAcceptMask = flickBoneOut.valid && flickBoneOut.fireAcceptanceMask != 0u;
                const int flickResolvedBoneOverride = flickBoneOut.valid ? flickBoneOut.resolvedBoneId : -1;
                const bool hitBeforeMove = aim.valid && EvaluateTrueCandidateHitWindow(
                    candidate, aim.local_angle, aim.local_pos, vec, allowedMask,
                    flickOverrideAcceptMask, flickResolvedBoneOverride);
                const bool contactBeforeMove = hitBeforeMove;
                const bool flickAutoFireRayAllowed = !flickTactical.suppressFire &&
                    OW::CandidateAutoFireGateAllowed(candidate);
                const bool flickStageAllows = !twoStagePlan.active || twoStagePlan.triggerOpen;
                const bool flickChargeAndAmmoAllows = SlotChargeAndAmmoAllowsFire(
                    LocalEntity(),
                    OW::Config::View_aimbotAttack(),
                    OW::Config::ActiveSlotBehaviorTuning(),
                    /*checkEmptyAmmo=*/true);
                const auto flickFireEvidencePreview = IsLocalReloading()
                    ? FlickRepeat::FireStateEvidence::KnownProhibited
                    : FlickRepeat::FireStateEvidence::Missing;
                const bool willFireFromContact = contactBeforeMove &&
                    flickAutoFireRayAllowed &&
                    flickChargeAndAmmoAllows &&
                    GlobalAimFirePolicyAllowsGeneratedFire() &&
                    flickStageAllows &&
                    (!ordinaryFlick || FlickRepeat::AllowsFire(
                        OrdinaryFlickPhase(state), flickFireEvidencePreview, true, true));
                const bool stopAssistInsideHitbox = OW::Config::AimBehaviorStopAssistInsideHitbox(
                    ordinaryFlick ? OW::Config::kAimBehaviorFlick : OW::Config::kAimBehaviorFlick2nd) &&
                    (!flickBoneOut.twoStageActive || flickBoneOut.allowStopAssistInsideHitbox);
                const bool applyInHitboxStop = OW::AimControl::ShouldApplyFlickInHitboxStop(
                    twoStagePlan.active,
                    twoStagePlan.triggerOpen,
                    contactBeforeMove,
                    willFireFromContact,
                    stopAssistInsideHitbox,
                    ordinaryFlick,
                    !ordinaryFlick || OrdinaryFlickPhase(state).movementAllowed);
                if (applyInHitboxStop) {
                    // Once the measured crosshair is inside an allowed hitbox:
                    // - If firing immediately, or movement is gated by repeat cadence, hold steady.
                    // - If Stop Assist Inside Hitbox is enabled, apply motion-segmented follow
                    //   (stationary=0, steady=light follow, sudden=boosted follow).
                    if (willFireFromContact || !motionAssist.HasFollowDisplacement() ||
                        (ordinaryFlick && !OrdinaryFlickPhase(state).movementAllowed)) {
                        aim.smoothed_angle = aim.local_angle;
                    } else {
                        aim.smoothed_angle = OW::HitboxMotionAssist::ComputeInHitboxTargetAngle(
                            aim.local_angle, contactDistance, motionAssist);
                    }
                } else if (repeatPhase.repeat) {
                    if (RuntimeTactical().humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed()) {
                        DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                    }
                    const float flickRepeatSpeedScale = std::clamp(
                        activeFlickPreset.speedScale / 100.0f, 0.05f, 3.0f);
                    aim.smoothed_angle = FlickRepeat::Step(aim.local_angle, aim.target_angle,
                        OrdinaryFlickPhase(state).remainingMs,
                        OW::AimSmoothingDetail::ComputeDeltaTime(),
                        OW::Config::flickRepeatMaxSpeedDegPerSec * flickRepeatSpeedScale,
                        contactBeforeMove && stopAssistInsideHitbox);
                }
                const float hitWindow = OW::Config::aimbotEffectiveHitWindow;

                if (ordinaryFlick || (flickSkipRuleSmooth && aim.valid) || !IsZeroVector(aim.smoothed_angle)) {
                    if (FlickRepeat::AllowsFirePath(ordinaryFlick, FlickRepeat::FirePath::DelayedTimeout) &&
                        OW::AimControl::ShouldFireDelayedTimeout(
                            /*fireCycleShotIssued=*/false,
                            GlobalAimFirePolicyAllowsGeneratedFire(),
                            flickAutoFireRayAllowed,
                            hitBeforeMove,
                            flickStageAllows,
                            flickChargeAndAmmoAllows,
                            DelayedShotTimedOut(state))) {
                        const c_entity local = LocalEntity();
                        Diagnostics::Aim("flick delayed_shot timeout target=%d localHero=0x%llX",
                            OW::Config::Targetenemyi,
                            static_cast<unsigned long long>(local.HeroID));
                        if(!FirePrimaryNormal()) { if (!WaitForAimbotFrameOrTimeout(flickFrameSeq, 1)) break; continue; }
                        flickFiredThisLoop = true;
                        flickFiredKey = candidate.entityKey != 0 ? candidate.entityKey : TwoStageEntityKey(target);
                        flickFiredGen = target.actor_generation;
                        RecordTacticalShotTelemetry(candidate, flickNowMs);
                        ++g_flickFires;
                        StampFlickFire(state);
                        MarkAimShot(state);
                        break;
                    }

                    if (ordinaryFlick && CurrentOrdinaryFlickIdentity() != state.ordinaryFlick.identity)
                        break;
                    // Traditional & Neural Flick are brief ballistic snaps: do not attenuate pull
                    // by IntentEngine's co-driving residual gain, while honoring tactical gainScale
                    // and targetAcquireGain ramp-in on switches.
                    const float flickIntentGain = std::clamp(
                        flickTactical.gainScale * flickAcquireGain, 0.0f, 1.0f);
                    const Vector3 flickDirectRuleDelta =
                        (!flickSkipRuleSmooth && !IsZeroVector(aim.smoothed_angle))
                            ? (aim.smoothed_angle - aim.local_angle)
                            : Vector3{};
                    Vector3 flickOutputAngle = flickSkipRuleSmooth ? aim.local_angle : aim.smoothed_angle;
                    if (!flickSkipRuleSmooth && flickIntentGain < 0.999f) {
                        flickOutputAngle = aim.local_angle + flickDirectRuleDelta * flickIntentGain;
                    }
                    static int consecutiveFlickZeroSteps = 0;
                    const bool flickUsedHumanizer = !repeatPhase.repeat &&
                        flickIntentGain > 0.001f &&
                        TryDispatchHumanizerMotion(
                            connectionEpoch,
                            TwoStageEntityKey(target),
                            aim,
                            candidate,
                            applyInHitboxStop,
                            aim.smoothed_angle,
                            applyInHitboxStop && !willFireFromContact && motionAssist.HasFollowDisplacement(),
                            flickIntentGain,
                            1.0f,
                            &flickTakeoverCmd,
                            &flickDirectRuleDelta,
                            flickResolveDtSec * 1000.0f,
                            flickTactical.initiation.engaged);
                    if (flickUsedHumanizer) {
                        consecutiveFlickZeroSteps = 0;
                    } else if (flickSkipRuleSmooth) {
                        consecutiveFlickZeroSteps = 0;
                    } else if (flickIntentGain <= 0.001f) {
                        consecutiveFlickZeroSteps = 0;
                        logFlickStall("intent_gain_zero", flickIntentGain, hitBeforeMove,
                                      (aim.target_angle - aim.local_angle).Size());
                        DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                        OW::HoldAimSmoothingState();
                    } else if (ordinaryFlick && flickOutputAngle == aim.local_angle) {
                        // Only reset smoothing when intentionally parked inside hitbox or repeat phase.
                        if (applyInHitboxStop || repeatPhase.repeat) {
                            consecutiveFlickZeroSteps = 0;
                            OW::HoldAimSmoothingState();
                        } else if (++consecutiveFlickZeroSteps >= 4) {
                            logFlickStall("zero_step", flickIntentGain, hitBeforeMove,
                                          (aim.target_angle - aim.local_angle).Size());
                        }
                    } else {
                        consecutiveFlickZeroSteps = 0;
                        MoveAimDelta(aim.local_angle, flickOutputAngle, -1, false, &aim.target_angle);
                    }
                    if (OW::Config::aimVerboseLog) {
                        const float deltaDegX = RAD2DEG(aim.target_angle.X - aim.local_angle.X);
                        const float deltaDegY = RAD2DEG(aim.target_angle.Y - aim.local_angle.Y);
                        Diagnostics::Aim("flick.tick delta_deg=(%.4f,%.4f) hitbox=%.4f",
                            deltaDegX, deltaDegY, hitWindow);
                    }
                    const bool hitAfterMove = EvaluateTrueCandidateHitWindow(
                        candidate, flickOutputAngle, aim.local_pos, vec, allowedMask,
                        flickOverrideAcceptMask, flickResolvedBoneOverride);
                    ReportReleasedAimProgress(state,aim,aimTarget,hitWindow,hitBeforeMove);
                    if (!hitBeforeMove && hitAfterMove) {
                        Diagnostics::Aim("flick.fire predicted_post_move_hit target=%d hitbox=%.6f",
                            OW::Config::Targetenemyi,
                            hitWindow);
                    }
                    const auto flickFireEvidence = IsLocalReloading()
                        ? FlickRepeat::FireStateEvidence::KnownProhibited
                        : FlickRepeat::FireStateEvidence::Missing;
                    const bool firePolicyAllows = GlobalAimFirePolicyAllowsGeneratedFire();
                    const bool stageAllows = flickStageAllows;
                    const bool fireSafetyAllows = OW::RuntimeWorkersRunning() &&
                        OW::HasFreshViewMatrices() && IsAimKeyPressed() &&
                        LocalEntity().SkillBase != 0 &&
                        CurrentOrdinaryFlickIdentity() == state.ordinaryFlick.identity &&
                        !OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim);
                    const bool cadenceAllows = !ordinaryFlick || FlickRepeat::AllowsFire(
                        OrdinaryFlickPhase(state), flickFireEvidence, fireSafetyAllows, hitBeforeMove);
                    const bool chargeAndAmmoAllows = flickChargeAndAmmoAllows;
                    const bool fireEligible = firePolicyAllows && flickAutoFireRayAllowed &&
                        hitBeforeMove && stageAllows && cadenceAllows && chargeAndAmmoAllows;
                    if (!hitBeforeMove) {
                        const float errDeg = RAD2DEG((aim.target_angle - aim.local_angle).Size());
                        if (std::isfinite(errDeg) && errDeg <= 0.8f) {
                            static DWORD lastMissWindowLogTick = 0;
                            const DWORD now = GetTickCount();
                            if (lastMissWindowLogTick == 0 || now - lastMissWindowLogTick >= 1000) {
                                lastMissWindowLogTick = now;
                                Diagnostics::Info(
                                    "[V3 flick.miss_window] errDeg=%.3f bone=%d accept=%d nativeUsable=%d rayWorld=%d policyId=%d projSpeed=%.1f projRad=%.3f",
                                    errDeg,
                                    candidate.boneId,
                                    static_cast<int>(candidate.hitAcceptance),
                                    OW::NativeHitboxSampleUsable(candidate.entitySnapshot, now) ? 1 : 0,
                                    static_cast<int>(candidate.ray.world),
                                    static_cast<int>(OW::ClampFirePolicy(OW::Config::View_aimbotFirePolicy())),
                                    candidate.nativeHitWindow.projectileSpeed,
                                    candidate.nativeHitWindow.projectileRadius);
                            }
                        }
                    }
                    if (hitBeforeMove && !fireEligible) {
                        static DWORD lastNoFireVerboseTick = 0;
                        static DWORD lastNoFireInfoTick = 0;
                        const DWORD now = GetTickCount();
                        const auto phase = OrdinaryFlickPhase(state);
                        const int activeFirePolicy = static_cast<int>(
                            OW::ClampFirePolicy(OW::Config::View_aimbotFirePolicy()));
                        if (OW::Config::aimVerboseLog &&
                            (lastNoFireVerboseTick == 0 || now - lastNoFireVerboseTick >= 100)) {
                            lastNoFireVerboseTick = now;
                            Diagnostics::Aim(
                                "flick.no_fire policy=%d policyId=%d hitBefore=%d stage=%d cadence=%d movement=%d time=%d remainingMs=%.1f evidence=%d safety=%d target=0x%llX body=%llu",
                                firePolicyAllows ? 1 : 0,
                                activeFirePolicy,
                                hitBeforeMove ? 1 : 0,
                                stageAllows ? 1 : 0,
                                cadenceAllows ? 1 : 0,
                                phase.movementAllowed ? 1 : 0,
                                phase.timeAllowsFire ? 1 : 0,
                                phase.remainingMs,
                                static_cast<int>(flickFireEvidence),
                                fireSafetyAllows ? 1 : 0,
                                static_cast<unsigned long long>(TwoStageEntityKey(target)),
                                static_cast<unsigned long long>(target.actor_generation));
                        }
                        if (lastNoFireInfoTick == 0 || now - lastNoFireInfoTick >= 500) {
                            lastNoFireInfoTick = now;
                            Diagnostics::Info(
                                "[V3 flick.no_fire] policy=%d policyId=%d hitBefore=%d stage=%d cadence=%d move=%d time=%d remMs=%.1f safety=%d rayWorld=%d stopInBox=%d",
                                firePolicyAllows ? 1 : 0,
                                activeFirePolicy,
                                hitBeforeMove ? 1 : 0,
                                stageAllows ? 1 : 0,
                                cadenceAllows ? 1 : 0,
                                phase.movementAllowed ? 1 : 0,
                                phase.timeAllowsFire ? 1 : 0,
                                phase.remainingMs,
                                fireSafetyAllows ? 1 : 0,
                                static_cast<int>(candidate.ray.world),
                                stopAssistInsideHitbox ? 1 : 0);
                        }
                    }
                    if (fireEligible) {
                        if (OW::Config::aimVerboseLog) {
                            Diagnostics::Aim("flick.fire hitbox_check=passed before=%d after=%d",
                                hitBeforeMove ? 1 : 0,
                                hitAfterMove ? 1 : 0);
                        }
                        DWORD submittedAt = GetTickCount();
                        const bool submitted = FirePrimaryNormal(OW::OutputOwnerSource::GlobalAim,
                            kGlobalAimGeneratedFireOwnerKey, ordinaryFlick, &submittedAt,
                            ordinaryFlick ? &state.ordinaryFlick.identity : nullptr);
                        if (!submitted) {
                            static DWORD lastSubmitFailLogTick = 0;
                            const DWORD now = GetTickCount();
                            if (lastSubmitFailLogTick == 0 || now - lastSubmitFailLogTick >= 500) {
                                lastSubmitFailLogTick = now;
                                const auto runtime = V2::Output::ActiveRuntimeSnapshot();
                                const bool lmbHeld = OW::RuntimeOutputScheduler().IsControlHeld(
                                    { OW::OutputControlKind::MouseButton, 0 });
                                Diagnostics::Warn(
                                    "[V3 flick.submit_fail] lmbHeld=%d paused=%d menu=%d reloading=%d rayWorld=%d policyId=%d canDisp=%d gen=%llu",
                                    lmbHeld ? 1 : 0,
                                    V2::HostInteraction::paused.load(std::memory_order_acquire) ? 1 : 0,
                                    OW::Config::OutputSuppressedByMenu() ? 1 : 0,
                                    IsLocalReloading() ? 1 : 0,
                                    static_cast<int>(candidate.ray.world),
                                    static_cast<int>(OW::ClampFirePolicy(OW::Config::View_aimbotFirePolicy())),
                                    V2::Output::RuntimeController().CanDispatch(runtime.generation) ? 1 : 0,
                                    static_cast<unsigned long long>(runtime.generation));
                            }
                            if(ordinaryFlick) PauseOrdinaryFlickAndDisarm(state);
                            break;
                        }
                        if (ordinaryFlick) {
                            if(contourActive) state.contourContact.Submitted();
                            if (!FlickRepeat::RecordSubmission(state.ordinaryFlick, submitted,
                                submittedAt, ordinaryInterval)) break;
                            StampFlickFire(state, submittedAt);
                            // RecordSubmission already cleared movement; clear the just-used controller once.
                            OW::ResetAimSmoothingState();
                        } else {
                            StampFlickFire(state);
                        }
                        flickFiredThisLoop = true;
                        flickFiredKey = candidate.entityKey != 0 ? candidate.entityKey : TwoStageEntityKey(target);
                        flickFiredGen = target.actor_generation;
                        RecordTacticalShotTelemetry(candidate, flickNowMs);
                        g_flickFires++;
                        MarkAimShot(state);
                        break;
                    }
                } else {
                    Diagnostics::Aim("flick no_move reason=smoothed_angle_zero local=(%.9f,%.9f,%.9f) target=(%.9f,%.9f,%.9f)",
                        aim.local_angle.X,
                        aim.local_angle.Y,
                        aim.local_angle.Z,
                        aim.target_angle.X,
                        aim.target_angle.Y,
                        aim.target_angle.Z);
                }
            } else {
                logFlickStall("target_not_actionable");
                if(CompleteReleasedAimAtCrosshair(state,true)) break;
                if (ordinaryFlick) PauseOrdinaryFlickMovement(state);
                DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                Diagnostics::Aim("flick no_move reason=target_not_actionable targetIndex=%d vec=(%.9f,%.9f,%.9f)",
                    OW::Config::Targetenemyi,
                    vec.X,
                    vec.Y,
                    vec.Z);
            }

            if (!WaitForAimbotFrameOrTimeout(flickFrameSeq, 1)) break;
        }
        {
            auto& rtFlickExit = RuntimeTactical();
            const bool flickAbnormalExit =
                !AimModeStructureCurrent() ||
                !OW::RuntimeWorkersRunning() ||
                !OW::ProcessConnection::IsConnected() ||
                OW::ProcessConnection::ConnectionEpoch() != connectionEpoch ||
                !OW::RuntimeOutputTransitionMatches(outputTransitionEpoch) ||
                IsLocalReloading() ||
                OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim) ||
                LocalEntity().HeroID != entryHeroId;
            if (flickFiredThisLoop && !flickAbnormalExit) {
                StartPostFireFollowThroughTail(flickFiredKey, flickFiredGen, connectionEpoch);
            }
            if (!rtFlickExit.engine.KinematicTail().Active()) {
                if (flickAbnormalExit) {
                    AbortActiveTailAndDisarm();
                } else if (OW::Config::IsHumanizerMotionActive() &&
                           (rtFlickExit.humanizerArmedByBehavior || OW::RuntimeMicroTickPacer().IsArmed())) {
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::SoftFade);
                } else if (!rtFlickExit.softFadeIssued) {
                    DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
                }
            }
        }
        if (ordinaryFlick) PauseOrdinaryFlickMovement(state);
    }

    inline void ResetShootStateOnRelease(RuntimeState& state) {
        if (IsAimKeyPressed()) return;
        EndOrdinaryFlickActivation(state);

        ProjectFireCycleShot(state, false);
        OW::Config::Targetenemyi = -1;
        OW::TargetingDetail::ResetTargetLockRuntime();
        if (!RuntimeTactical().engine.KinematicTail().Active() &&
            !RuntimeTactical().softFadeIssued) {
            DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
        }
        RuntimeTactical().boneResolver.Reset();
        RuntimeTactical().acquireRamp.Reset();
        RuntimeTactical().trackingChargeGate.Reset();
        RuntimeTactical().pendingChargeRamp = false;
        ResetTrackingSession(state);
    }

    inline bool RefreshAimScene(RuntimeState& state) {
        const auto scene=OW::EntitySceneGeneration();
        if(state.entityScene!=scene) {
            ReleaseKeepFiringOutput(state, "scene_generation_changed");
            PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
            ResetActivePureTriggerState();
            OW::Ghost::ActiveGhostRuntime().AbortImmediate(
                OW::Ghost::GhostReleaseReason::SceneChanged);
            AbortActiveTailAndDisarm();
            RuntimeTactical().engine.Reset();
            RuntimeTactical().boneResolver.Reset();
            RuntimeTactical().acquireRamp.Reset();
            RuntimeTactical().trackingChargeGate.Reset();
            RuntimeTactical().pendingChargeRamp = false;
            OW::TargetingDetail::ResetPhase2RuntimeState();
            const bool requireNewActivation=state.releaseActivationDown||state.releaseOwnedDown||state.releasePending;
            ResetTrackingSession(state);EndOrdinaryFlickActivation(state);
            if(!ResetAimCharge(state)) return false;
            chargedAimPreset.reset();
            // Scene/motion state can restart while the physical key is still held.
            const auto heldKeys = state.aimHoldWindows;
            const auto physicalPresses=state.releasePresses;
            state=RuntimeState{};state.entityScene=scene;
            state.aimHoldWindows = heldKeys;
            state.releasePresses=physicalPresses;
            state.releaseNeedsActivationUp=requireNewActivation;
            state.releaseActivationDown=requireNewActivation;
        }
        return true;
    }

    inline void RunConfiguredAimBehavior(RuntimeState& state) {
        if(state.releaseNeedsActivationUp) return;
        const auto* tuning=OW::Config::ActiveSlotBehaviorTuning();
        if(tuning && tuning->releaseToFire && tuning->autoCharge &&
            OW::Config::View_Flick() && OW::Config::UsesFlickFireControls(OW::Config::View_aimBehavior())) {
            if(IsLocalReloading() || !AimModeStructureCurrent()) {
                CancelConfiguredAimShot(state);return;
            }
            if(!IsAimActivationKeyDown()&&!state.releasePending) {
                ResetShootStateOnRelease(state);return;
            }
            if(!PrepareAimCharge(state) && (UsesReleaseKeyUpExecution()||!state.releaseShotLatched)) return;
            if(UsesReleaseKeyUpExecution()) {
                if(!state.releasePending) return; // Holding charges anywhere without moving the view.
                const auto candidate = OW::AcquireCurrentAimTarget(OW::Config::View_Prediction());
                bool releaseFired = false;
                if (CompleteReleasedAimAtCrosshair(state, !candidate.valid, &candidate, &releaseFired)) {
                    if (releaseFired && candidate.valid) {
                        const uint64_t relKey = candidate.entityKey != 0
                            ? candidate.entityKey
                            : TwoStageEntityKey(candidate.entitySnapshot);
                        StartPostFireFollowThroughTail(
                            relKey,
                            candidate.entitySnapshot.actor_generation,
                            OW::ProcessConnection::ConnectionEpoch());
                    }
                    return;
                }
            }
        }
        if(!HasEntitySnapshot()) return;
        if (OW::Config::View_Tracking()) RunTracking(state);
        else if (OW::Config::View_Flick()) {
            if (OW::Config::IsMagneticTriggerBehavior(OW::Config::View_aimBehavior()))
                RunMagneticTrigger(state);
            else
                RunFlick(state);
        }
    }

    inline void PauseAimForSequencePreempt(RuntimeState& state,
                                           bool cancelConfiguredShot) {
        PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
        ResetActivePureTriggerState();
        OW::Ghost::ActiveGhostRuntime().AbortImmediate(
            OW::Ghost::GhostReleaseReason::PreemptedByAimOrSkill);
        AbortActiveTailAndDisarm();
        // Release only virtual GlobalAim KeepFiring ownership; never forces physical LMB up.
        ReleaseKeepFiringOutput(state, "sequence_preempted");
        ResetTrackingTargetContinuity(state, "sequence_preempted");
        ResetTrackingSession(state);
        if (cancelConfiguredShot &&
            (state.releaseConfigured || state.releaseOwnedDown ||
             state.releasePending || chargedAimPreset.has_value())) {
            CancelConfiguredAimShot(state);
        }
        EndOrdinaryFlickActivation(state);
    }

    inline void StepReaperReloadCancelForTick(RuntimeState& state,
                                              std::uint64_t connectionEpoch) {
        const OW::c_entity local = LocalEntity();
        const bool isReaper = local.HeroID == OW::eHero::HERO_REAPER;
        if (!isReaper &&
            !state.reaperReloadCancel.pending &&
            !state.reaperReloadCancel.firedForReload) {
            return;
        }
        OW::Config::HeroSkillSettings reloadCancelDefaults{};
        reloadCancelDefaults.enabled = false;
        const auto reloadCancelSettings = isReaper
            ? OW::Config::GetHeroSkillSettings(
                  OW::eHero::HERO_REAPER, "reload-cancel", reloadCancelDefaults)
            : reloadCancelDefaults;

        const bool menuOrSequenceBlocked =
            OW::Config::Menu ||
            OW::Config::OutputSuppressedByMenu() ||
            V2::HostInteraction::paused.load(std::memory_order_acquire) ||
            OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim);
        const bool localBodyReady =
            local.HasUsableBody(GetTickCount(), OW::EntitySceneGeneration());
        const bool workersReady =
            OW::RuntimeWorkersRunning() &&
            OW::HasFreshViewMatrices() &&
            localBodyReady &&
            !menuOrSequenceBlocked;
        const bool connected =
            connectionEpoch != 0 && OW::ProcessConnection::IsConnected();

        int remainingAmmo = -1;
        const bool ammoKnown = isReaper && OW::TryReadCachedLocalAmmo(local, remainingAmmo);

        OW::AimControl::ReaperReloadCancelInput in{};
        in.enabled = reloadCancelSettings.enabled;
        in.workersAndCameraReady = workersReady;
        in.connected = connected;
        in.isReaper = isReaper;
        in.isReloading = isReaper && IsLocalReloading(local);
        in.ammoKnown = ammoKnown;
        in.currentAmmo = remainingAmmo;
        in.connectionEpoch = connectionEpoch;
        in.outputTransitionEpoch = OW::RuntimeOutputTransitionEpoch();
        in.outputTransitionMatchesPending =
            state.reaperReloadCancel.outputTransitionEpoch == 0 ||
            OW::RuntimeOutputTransitionMatches(state.reaperReloadCancel.outputTransitionEpoch);
        in.nowMs = GetTickCount64();
        in.delayMs = 550ULL;

        if (!OW::AimControl::StepReaperReloadCancel(state.reaperReloadCancel, in)) {
            return;
        }

        if (OW::Config::aimDryRun) {
            Diagnostics::Aim("reaper.reload_cancel dry_run=1 ammo=%d ammoKnown=%d",
                remainingAmmo, ammoKnown ? 1 : 0);
            return;
        }

        // Prefer non-blocking timed hardware/HID action pulse (zero Sleep(), zero memory write).
        // Fall back to memory melee action only when transport cannot emit Melee and allowMemoryWrite is on.
        const OW::ActionOutputStatus pulseStatus =
            OW::ScheduleActionPulse(OW::GameAction::Melee, 25);
        if (OW::ActionOutputSucceeded(pulseStatus)) {
            Diagnostics::Aim("reaper.reload_cancel dispatched=timed_action ammo=%d ammoKnown=%d",
                remainingAmmo, ammoKnown ? 1 : 0);
            return;
        }
        if ((pulseStatus == OW::ActionOutputStatus::UnsupportedTransport ||
             pulseStatus == OW::ActionOutputStatus::InvalidAction) &&
            UI::Preferences::ActiveAllowMemoryWrite()) {
            const bool memOk = V2::Output::GameActions::StartMelee(local, false);
            Diagnostics::Aim("reaper.reload_cancel dispatched=memory_melee ok=%d ammo=%d ammoKnown=%d",
                memOk ? 1 : 0, remainingAmmo, ammoKnown ? 1 : 0);
            return;
        }
        Diagnostics::Aim("reaper.reload_cancel skipped status=%d allowMemoryWrite=%d ammo=%d",
            static_cast<int>(pulseStatus),
            UI::Preferences::ActiveAllowMemoryWrite() ? 1 : 0,
            remainingAmmo);
    }

    inline void RunAimbotTick(RuntimeState& state) {
        OW::ScopedConsumptionFrame frame;
        g_lastAimbotFrameSeq = frame.publishSequence;
        if(!RefreshAimScene(state)) return;
        MaintainKeepFiringOutput(state);
        if(!OW::SnapshotLocalEntity().HasUsableBody(GetTickCount(),OW::EntitySceneGeneration())) {
            state.reaperReloadCancel = {};
            ResetTrackingTargetContinuity(state,"local_body_unavailable");
            EndOrdinaryFlickActivation(state);CancelConfiguredAimShot(state);
            PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
            ResetActivePureTriggerState();
            OW::Ghost::ActiveGhostRuntime().AbortImmediate(
                OW::Ghost::GhostReleaseReason::SceneChanged);
            AbortActiveTailAndDisarm();
            OW::RuntimeOutputScheduler().CancelSource(OW::OutputOwnerSource::GlobalAim);
            OW::RuntimeOutputScheduler().CancelSource(OW::OutputOwnerSource::Trigger);
            ReleaseKeepFiringOutput(state, "local_body_unavailable");
            return;
        }
        if (!OW::RuntimeWorkersRunning() || !OW::HasFreshViewMatrices()) {
            state.reaperReloadCancel = {};
            ObserveReleaseFireInput(state);
            PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
            ResetActivePureTriggerState();
            OW::Ghost::ActiveGhostRuntime().AbortImmediate(
                OW::Ghost::GhostReleaseReason::Disconnected);
            AbortActiveTailAndDisarm();
            ResetShootStateOnRelease(state);
            ReleaseKeepFiringOutput(state, "runtime_unavailable");
            return;
        }
        const std::uint64_t connectionEpoch =
            OW::ProcessConnection::ConnectionEpoch();
        if (connectionEpoch == 0 || !OW::ProcessConnection::IsConnected()) {
            state.reaperReloadCancel = {};
            PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
            ResetActivePureTriggerState();
            OW::Ghost::ActiveGhostRuntime().AbortImmediate(
                OW::Ghost::GhostReleaseReason::Disconnected);
            AbortActiveTailAndDisarm();
            ReleaseKeepFiringOutput(state, "connection_unavailable");
            return;
        }
        if (InputSequenceBlocksAim("aimbot_tick")) {
            state.reaperReloadCancel = {};
            PauseAimForSequencePreempt(state, /*cancelConfiguredShot=*/false);
            return;
        }

        StepReaperReloadCancelForTick(state, connectionEpoch);

        if (!HasEntitySnapshot()) {
            if (IsAimKeyPressed()) {
                static DWORD lastNoSnapshotLogTick = 0;
                const DWORD now = GetTickCount();
                if (lastNoSnapshotLogTick == 0 || now - lastNoSnapshotLogTick >= 1000) {
                    Diagnostics::Aim("aimbot_tick target_search_skipped reason=no_entity_snapshot");
                    lastNoSnapshotLogTick = now;
                }
            }
            // Trigger still samples its own hotkey; release Aim can charge without targets.
        }

        OW::TargetingDetail::ObserveIntentCamera(
            OW::TargetingDetail::SnapshotFovRuntimeContext(),
            connectionEpoch,
            state.trackingSessionActive && state.trackingTargetKey != 0);
        OW::TargetingDetail::ClearActiveFirePhase();

        const bool skillLeaseMuted = OW::RuntimeMouseMoveOwnership().IsPacerSoftMuted();
        const bool aimOrSkillPreemptingGhost =
            skillLeaseMuted ||
            IsAimKeyPressed() ||
            IsAimActivationKeyDown() ||
            state.releasePending ||
            OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim);
        if (skillLeaseMuted) {
            AbortActiveTailAndDisarm();
        }
        // Peer Ghost 300Hz proximity producer (yields in 1 frame to Aim / Skill / Sequence;
        // runs in parallel with pure Trigger).
        EvaluateAndPublishGhostProximity(aimOrSkillPreemptingGhost);

        {
            ScopedIndependentAimSelection independentSelection;
            ScopedHeroTriggerPresetOverride triggerPresetOverride;
            if (OW::Config::View_triggerbot()) RunTriggerbot();
            else PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
        }

        RunConfiguredAimBehavior(state);
        MaintainKeepFiringOutput(state);
        if(!HasEntitySnapshot()) {
            StepActiveKinematicTail(state, connectionEpoch);
            return;
        }

        if (!OW::RuntimeWorkersRunning() || !OW::HasFreshViewMatrices()) {
            ObserveReleaseFireInput(state);
            PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
            ResetActivePureTriggerState();
            AbortActiveTailAndDisarm();
            ResetShootStateOnRelease(state);
            ReleaseKeepFiringOutput(state, "runtime_unavailable_after_behavior");
            return;
        }
        ResetShootStateOnRelease(state);
        StepActiveKinematicTail(state, connectionEpoch);
        MaintainKeepFiringOutput(state);
    }

    inline void RunAimbotTickWithHeroPreset(RuntimeState& state) {
        if (OW::Config::configLoadGeneration.load(std::memory_order_acquire) & 1u) {
            state.reaperReloadCancel = {};
            EndOrdinaryFlickActivation(state);CancelConfiguredAimShot(state);
            PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
            ResetActivePureTriggerState();
            OW::Ghost::ActiveGhostRuntime().AbortImmediate(
                OW::Ghost::GhostReleaseReason::ManualReset);
            AbortActiveTailAndDisarm();
            ReleaseKeepFiringOutput(state, "config_load");
            return;
        }
        if(!RefreshAimScene(state)) return;
        ScopedHeroPresetOverride heroPresetOverride(state);
        activeAimShotState=&state;
        ObserveFireCycle(state);
        const bool visionModeActive = IsGlobalVisionModeActive();
        if(state.contourWasEnabled!=visionModeActive) {
            state.contourContact.Reset();OW::TargetingDetail::ResetContourSelection();
            state.contourWasEnabled=visionModeActive;
        }
        if(visionModeActive && !ContourModeSupported()) {
            static DWORD lastUnsupportedReport=0;
            const DWORD now=GetTickCount();
            if(IsAimActivationKeyDown() && (!lastUnsupportedReport || now-lastUnsupportedReport>=1000)) {
                lastUnsupportedReport=now;
                Diagnostics::Info("[V3 leak-shot] fallback_unavailable reason=%s; native_visibility_path_remains_active",ContourUnsupportedReason());
            }
        }
        MaintainConfiguredAimShot(state);
        ObserveAimHoldWindows(state);
        if (InputSequenceBlocksAim("aimbot_preset")) {
            state.reaperReloadCancel = {};
            PauseAimForSequencePreempt(state, /*cancelConfiguredShot=*/true);
            return;
        }

        // Observe the effective per-hero configuration here, after the override.
        static DWORD lastGateReport = 0;
        const DWORD gateNow = GetTickCount();
        if (lastGateReport == 0 || gateNow - lastGateReport >= 5000) {
            lastGateReport = gateNow;
            const auto observedLocal = LocalEntity();
            Diagnostics::Info("[V3 behavior gates] hero=0x%llX menu=%d tracking=%d flick=%d behavior=%d key=%d input=%d localBody=%d matrix=%d entities=%d dryRun=%d",
                static_cast<unsigned long long>(observedLocal.HeroID), OW::Config::Menu ? 1 : 0,
                OW::Config::View_Tracking() ? 1 : 0, OW::Config::View_Flick() ? 1 : 0,
                OW::Config::View_aimBehavior(), OW::Config::View_aim_key(), IsAimKeyPressed() ? 1 : 0,
                observedLocal.HasUsableBody(gateNow, OW::EntitySceneGeneration()) ? 1 : 0,
                OW::HasFreshViewMatrices() ? 1 : 0, HasEntitySnapshot() ? 1 : 0,
                OW::Config::aimDryRun ? 1 : 0);
        }
        const bool localReloading = IsLocalReloading();
        if (OW::Config::View_aimBehavior() != OW::Config::kAimBehaviorFlick || !IsAimKeyPressed() ||
            localReloading)
            EndOrdinaryFlickActivation(state);
        RunAimbotTick(state);
        const bool activationOngoing=UsesReleaseKeyUpExecution()
            ? IsAimActivationKeyDown()||state.releasePending : IsAimKeyPressed();
        const bool unfinishedCharge=state.releaseOwnedDown||state.releasePending||chargedAimPreset.has_value();
        // Reload pauses ordinary held fire without acquiring the release-shot rearm latch.
        const bool reloadCancelsCharge=IsLocalReloading()&&(state.releaseConfigured||unfinishedCharge);
        if((!activationOngoing&&unfinishedCharge)||reloadCancelsCharge||!OW::RuntimeWorkersRunning()||!OW::HasFreshViewMatrices()||
           !AimModeStructureCurrent()||
           (OW::Config::IsMagneticTriggerBehavior(OW::Config::View_aimBehavior())&&IsAimKeyPressed()&&TrackingHoldTimedOut(state))||
           (OW::ShouldBlockForActiveSequence(ExecutionSource::GlobalAim) &&
            (state.releaseConfigured || unfinishedCharge))) CancelConfiguredAimShot(state);
    }

    // Compatibility overload for offline self-test harnesses.
    inline void RunAimbotTickWithHeroPreset(RuntimeState& state, float& origin_sens) {
        (void)origin_sens;
        RunAimbotTickWithHeroPreset(state);
    }
#ifdef UNLEASHED_SELF_TESTS
#include "AimReleaseOutputSelfTest.inl"
#endif

}

void aimbot_thread() {
    Diagnostics::ScopedDmaCallsite::Push(Diagnostics::DmaCallsite::Aimbot);
    __try {
        AimbotDetail::RuntimeState state{};
        static uint64_t totalTicks = 0;
        static DWORD lastSummaryTick = 0;

        while (OW::RuntimeWorkersRunning()) {
            if (!OW::ProcessConnection::IsConnected()) {
                AimbotDetail::PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
                OW::AimBridge::ResetActivePureTriggerState();
                OW::Ghost::ActiveGhostRuntime().AbortImmediate(
                    OW::Ghost::GhostReleaseReason::Disconnected);
                OW::TargetingDetail::ResetIntentEngine();
                OW::TargetingDetail::ResetPhase2RuntimeState();
                OW::TargetingDetail::ClearActiveFirePhase();
                OW::AimBridge::DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
                OW::AimBridge::RuntimeTactical().engine.Reset();
                AimbotDetail::EndOrdinaryFlickActivation(state);
                AimbotDetail::ObserveReleaseFireInput(state,true);
                AimbotDetail::ReleaseKeepFiringOutput(state, "connection_unavailable");
                OW::RuntimeWorkerSleep(100);
                continue;
            }

            totalTicks++;

            // Periodic diagnostic summary every 5 seconds
            DWORD now = GetTickCount();
            if (lastSummaryTick == 0 || now - lastSummaryTick >= 5000) {
                Diagnostics::Aim("aimbot.summary totalTicks=%llu trackingAttempts=%llu trackingMoves=%llu "
                    "flickAttempts=%llu flickFires=%llu dryRun=%d",
                    (unsigned long long)totalTicks,
                    (unsigned long long)g_trackingAttempts,
                    (unsigned long long)g_trackingMoves,
                    (unsigned long long)g_flickAttempts,
                    (unsigned long long)g_flickFires,
                    OW::Config::aimDryRun ? 1 : 0);
                lastSummaryTick = now;
            }

            AimbotDetail::g_lastAimbotFrameSeq = OW::CurrentPublishedFrameSequence();
            AimbotDetail::RunAimbotTickWithHeroPreset(state);
            if (!AimbotDetail::WaitForAimbotFrameOrTimeout(2)) {
                break;
            }
        }
        AimbotDetail::PollTriggerConfirmedShotRelease(/*forceRelease=*/true);
        OW::AimBridge::ResetActivePureTriggerState();
        OW::Ghost::ActiveGhostRuntime().AbortImmediate(
            OW::Ghost::GhostReleaseReason::Disconnected);
        OW::AimBridge::DisarmHumanizerPacer(OW::Humanizer::HumanizerTransition::HardReset);
        OW::AimBridge::RuntimeTactical().engine.Reset();
        AimbotDetail::ObserveReleaseFireInput(state,true);
        AimbotDetail::ReleaseKeepFiringOutput(state, "worker_stopped");
    } __except (1) {
        OW::Ghost::ActiveGhostRuntime().AbortImmediate(
            OW::Ghost::GhostReleaseReason::Disconnected);
        OW::SetRuntimeOutputSessionEnabled(false);
        OW::RuntimeMicroTickPacer().EmergencyStop();
        OW::SetRuntimeWorkersRunning(false);
        Diagnostics::Error("UN behavior worker stopped after a structured exception; reconnect required.");
    }
    Diagnostics::ScopedDmaCallsite::Pop();
}
