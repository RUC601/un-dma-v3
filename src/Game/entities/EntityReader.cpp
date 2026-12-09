#include "Game/EntityMaintenance/HotFieldReads.hpp"
#include "Game/EntityMaintenance/HotLifeTransition.hpp"
#include "Game/EntityMaintenance/HotBatchContext.hpp"
#include "Game/EntityMaintenance/ColdMaintenanceContext.hpp"
#include "Game/EntityMaintenance/ColdWorkerBridge.hpp"
#include "Game/EntityMaintenance/RosterStore.hpp"
#include "Game/EntityMaintenance/SkillCadencePolicy.hpp"
#include "Game/EntityMaintenance/ComponentRefresh.hpp"
#include "Game/EntityDiscovery/DiscoveryContract.hpp"
#include "Game/EntityMaintenance/RefreshBatch.hpp"
#include "Game/EntityMaintenance/WorkSchedule.hpp"
#include "Game/EntityMaintenance/DeadlineScheduler.hpp"
#include "Game/AcquisitionTelemetry.hpp"
#include "Game/ParticipantIdentity.hpp"
#include "Game/camera/CameraWorker.hpp"
#include "../../runtime/Acquisition.hpp"
#include "EntityWorkers.hpp"
#include "Game/Overwatch.hpp"
#include "Game/EntityMaintenance/ParticipantReplacement.hpp"
#include "Game/map/MapReader.hpp"
#include "Game/SkillCooldownTimers.hpp"
#include "Game/HeroSkills.hpp"
#include "Alerts/Settings.hpp"
#include "Renderer/VisualSettings.hpp"
#include "Game/OutlineBrightness.hpp"
#include "config/UiPreferences.hpp"
#include "Game/WorldObjectRead.hpp"
#include "Game/ProjectileThreat.hpp"
#include "Game/HeroSettings.hpp"
#include "Game/SimulationClock.hpp"
#include "Game/ExtrapolationRuntime.hpp"
#include "vision/ContourService.hpp"

namespace {
// Native shapes are a runtime geometry source for Aim, Trigger and Hero
// Skills.  Display toggles only control rendering and must not decide whether
// the target-selection pipeline receives the native sample.
bool NativeHitboxRuntimeEnabled() {
    return true;
}
bool ModelHitboxRuntimeEnabled() {
    const auto settings = V2::HeroSettings::Snapshot();
    return OW::Config::draw_hitbox || settings->display.hitboxContour || settings->display.hitboxFill;
}
bool BattleTagRuntimeEnabled() {
    if (OW::Config::drawbattletag)
        return true;
    if (!OW::Config::name)
        return false;
    const auto settings = V2::HeroSettings::Snapshot();
    return settings && (settings->display.nameType == 1 || settings->display.nameType == 2);
}

uint64_t SnapshotCurrentRegistryGeneration() {
    std::lock_guard<std::mutex> lock(OW::entityRegistryMonitor.mutex);
    return OW::entityRegistryMonitor.state.snapshot.generation;
}

void SampleGameResolutionCold(DWORD& lastSampleTick) {
    const DWORD now = GetTickCount();
    if (lastSampleTick != 0 && now - lastSampleTick < 2000)
        return;
    lastSampleTick = now;

    const uint64_t epoch = OW::ProcessConnection::ConnectionEpoch();
    if (!epoch || !OW::ProcessConnection::IsConnected() ||
        !OW::SDK || !OW::SDK->IsInitialized() || OW::SDK->dwGameBase == 0) {
        OW::ClearDetectedScreenSize();
        return;
    }

    const auto& activeOffsets = OW::offset::Active();
    if (!activeOffsets.GameResolutionWidth_RVA ||
        !activeOffsets.GameResolutionHeight_RVA) {
        OW::ClearDetectedScreenSize();
        return;
    }

    const uint64_t base = OW::SDK->dwGameBase;
    const uint32_t width = OW::SDK->RPM<uint32_t>(
        base + activeOffsets.GameResolutionWidth_RVA +
        OW::offset::GameResolutionCurrentValue_Offset);
    const uint32_t height = OW::SDK->RPM<uint32_t>(
        base + activeOffsets.GameResolutionHeight_RVA +
        OW::offset::GameResolutionCurrentValue_Offset);
    if (width < 800 || width > 7680 || height < 600 || height > 4320) {
        OW::ClearDetectedScreenSize();
        return;
    }

    const float aspectRatio = static_cast<float>(width) /
        static_cast<float>(height);
    if (aspectRatio < 1.0f || aspectRatio > 3.0f) {
        OW::ClearDetectedScreenSize();
        return;
    }

    if (!OW::ProcessConnection::IsConnected() ||
        OW::ProcessConnection::ConnectionEpoch() != epoch) {
        OW::ClearDetectedScreenSize();
        return;
    }

    OW::SetDetectedScreenSize(static_cast<int>(width), static_cast<int>(height));
}

struct SimClockAcqState {
    uint64_t epoch = 0;
    uint64_t scene = 0;
    uint64_t levelContext = 0;
    uint64_t serverSysMgr = 0;
    uint64_t interpContext = 0;
    DWORD resolvedAt = 0;
    DWORD nextResolveAllowedAt = 0;
    uint32_t failStreak = 0;
    bool loggedFirstSample = false;
    OW::SimulationClock::Tracker tracker{};
};

SimClockAcqState& ThreadSimClockState() {
    thread_local SimClockAcqState state;
    return state;
}

DWORD SimClockResolveBackoffMs(uint32_t failStreak) {
    if (failStreak == 0) return 0;
    const uint32_t shift = failStreak > 4 ? 4u : (failStreak - 1u);
    const DWORD ms = 250u << shift;
    return ms > 2000u ? 2000u : ms;
}

bool PrepareSimulationClockPointer(uint64_t epoch, uint64_t scene, uint64_t& outInterpAddr) {
    outInterpAddr = 0;
    auto& st = ThreadSimClockState();
    const DWORD now = GetTickCount();
    const bool contextChanged = (epoch != st.epoch || scene != st.scene);
    if (contextChanged) {
        st.epoch = epoch;
        st.scene = scene;
        st.levelContext = 0;
        st.serverSysMgr = 0;
        st.interpContext = 0;
        st.resolvedAt = 0;
        st.nextResolveAllowedAt = 0;
        st.failStreak = 0;
        st.loggedFirstSample = false;
        st.tracker.Reset(epoch, scene);
        OW::SimulationClock::Global().Publish(st.tracker.Current());
    }

    const bool simClockActive =
        OW::Config::extrapolationEnabled &&
        OW::Config::extrapolationMode != OW::Config::kExtrapolationModeOff &&
        OW::Config::extrapolationSimClockSync;
    if (!simClockActive) {
        if (st.interpContext != 0 ||
            st.tracker.Current().valid ||
            st.tracker.Current().status != OW::SimulationClock::Status::Inactive) {
            st.levelContext = 0;
            st.serverSysMgr = 0;
            st.interpContext = 0;
            st.resolvedAt = 0;
            st.nextResolveAllowedAt = 0;
            st.failStreak = 0;
            st.loggedFirstSample = false;
            st.tracker.Reset(epoch, scene);
            OW::SimulationClock::Global().Publish(st.tracker.Current());
        }
        return false;
    }

    const bool unresolved = (st.interpContext == 0);
    if (unresolved && st.nextResolveAllowedAt != 0 &&
        static_cast<int32_t>(now - st.nextResolveAllowedAt) < 0) {
        return false;
    }

    if (contextChanged || unresolved || (now - st.resolvedAt) >= 1000u) {
        st.resolvedAt = now;
        uint64_t levelCtx = 0;
        if (!OW::TryGetRayContext(levelCtx)) {
            st.levelContext = 0;
            st.serverSysMgr = 0;
            st.interpContext = 0;
            if (st.failStreak < 16) ++st.failStreak;
            st.nextResolveAllowedAt = now + SimClockResolveBackoffMs(st.failStreak);
            st.tracker.SetPointerResolution(
                OW::SimulationClock::Status::PointerUnresolved, epoch, scene, 0, 0, 0);
            OW::SimulationClock::Global().Publish(st.tracker.Current());
            return false;
        }

        const uint64_t rawSysMgr = OW::SDK->RPM<uint64_t>(
            levelCtx + OW::SimulationClock::kLevelContextServerSystemManagerOffset);
        uint64_t sysMgr = rawSysMgr;
        const auto& activeOffsets = OW::offset::Active();
        if (activeOffsets.gameAdminMode == OW::offset::GameAdminMode::Cn155284) {
            sysMgr = OW::RegionalLayout::Cn155284::DecodeServerSystemManager(rawSysMgr);
        } else if (!OW::IsPlausibleUserPointer(sysMgr)) {
            // World 155284 +0x2E0 transform is not yet live-verified; fail closed to QPC fallback.
            sysMgr = 0;
        }
        if (!OW::IsPlausibleUserPointer(sysMgr)) {
            st.levelContext = levelCtx;
            st.serverSysMgr = sysMgr;
            st.interpContext = 0;
            if (st.failStreak < 16) ++st.failStreak;
            st.nextResolveAllowedAt = now + SimClockResolveBackoffMs(st.failStreak);
            st.tracker.SetPointerResolution(
                OW::SimulationClock::Status::PointerUnresolved, epoch, scene, levelCtx, rawSysMgr, 0);
            OW::SimulationClock::Global().Publish(st.tracker.Current());
            return false;
        }

        // interp_context is an inline embedded struct at serverSysMgr + 0x50
        // (verified live on CN 155284N: *(uint32_t*)(sysMgr + 0x50) = subtick_us in [0..16000]).
        const uint64_t interpCtx =
            sysMgr + OW::SimulationClock::kServerSystemManagerInterpContextOffset;

        const bool changed = (interpCtx != st.interpContext);
        st.levelContext = levelCtx;
        st.serverSysMgr = sysMgr;
        st.interpContext = interpCtx;
        st.failStreak = 0;
        st.nextResolveAllowedAt = 0;
        if (changed) {
            st.loggedFirstSample = false;
            st.tracker.SetPointerResolution(
                OW::SimulationClock::Status::Inactive, epoch, scene, levelCtx, sysMgr, interpCtx);
        }
    }

    outInterpAddr = st.interpContext;
    return outInterpAddr != 0;
}

void CommitSimulationClockSample(const OW::SimulationClock::RawBlock& block,
                                 bool readOk,
                                 uint64_t sampleQpcUs) {
    auto& st = ThreadSimClockState();
    const auto& snap = st.tracker.IngestSample(block, readOk, sampleQpcUs);
    OW::SimulationClock::Global().Publish(snap);
    if (readOk && !st.loggedFirstSample) {
        st.loggedFirstSample = true;
        const uint32_t u00 = OW::SimulationClock::ReadU32(block, 0x00);
        const float    f00 = OW::SimulationClock::ReadF32(block, 0x00);
        const uint32_t u10 = OW::SimulationClock::ReadU32(block, 0x10);
        const float    f78 = OW::SimulationClock::ReadF32(block, 0x78);
        const float    f7C = OW::SimulationClock::ReadF32(block, 0x7C);
        Diagnostics::Info(
            "[SIMCLOCK] chain levelCtx=0x%llX sysMgr=0x%llX interpCtx=0x%llX "
            "raw00=0x%08X(%.6f) raw10=%u(0x%08X) raw78=%.5f raw7C=%.5f status=%s",
            static_cast<unsigned long long>(st.levelContext),
            static_cast<unsigned long long>(st.serverSysMgr),
            static_cast<unsigned long long>(st.interpContext),
            u00, f00, u10, u10, f78, f7C,
            OW::SimulationClock::StatusName(snap.status));
    }
}
} // namespace

namespace OW {

void SetDualThreadColdSplitEnabled(bool enabled) noexcept {
    OW::EntityMaintenance::ColdWorkerBridge::Global().SetDualThreadSplitEnabled(enabled);
}

bool IsDualThreadColdSplitEnabled() noexcept {
    return OW::EntityMaintenance::ColdWorkerBridge::Global().IsDualThreadSplitEnabled();
}

bool IsDualThreadColdSplitActive() noexcept {
    return OW::EntityMaintenance::ColdWorkerBridge::Global().IsDualThreadSplitActive();
}

ColdWorkerTelemetrySnapshot GetColdWorkerTelemetrySnapshot() {
    const auto raw = OW::EntityMaintenance::ColdWorkerBridge::Global().TelemetrySnapshot();
    ColdWorkerTelemetrySnapshot out{};
    out.dualThreadSplitEnabled = raw.dualThreadSplitEnabled;
    out.dualThreadSplitActive = raw.dualThreadSplitActive;
    out.coldCycles = raw.coldCycles;
    out.coldDiscoverySteps = raw.coldDiscoverySteps;
    out.coldMetadataPublishes = raw.coldMetadataPublishes;
    out.coldMetadataMerges = raw.coldMetadataMerges;
    out.coldQueueDepth = raw.coldQueueDepth;
    out.coldQueuePeak = raw.coldQueuePeak;
    out.handoffReadUsP99 = raw.handoffReadUsP99;
    out.handoffReadUsMax = raw.handoffReadUsMax;
    out.handoffReadSamples = raw.handoffReadSamples;
    out.hotDeadlineMissPct = raw.hotDeadlineMissPct;
    out.hotCyclesTotal = raw.hotCyclesTotal;
    out.hotDeadlineMissCount = raw.hotDeadlineMissCount;
    out.staleEpochDrops = raw.staleEpochDrops;
    return out;
}

void entity_cold_thread() {
    Diagnostics::ScopedDmaCallsite tag(Diagnostics::DmaCallsite::EntityDecrypt);
    auto& bridge = OW::EntityMaintenance::ColdWorkerBridge::Global();
    auto& handoff = OW::EntityDiscovery::GlobalAcquisitionHandoff();

    const uint32_t coldThreadId = static_cast<uint32_t>(GetCurrentThreadId());
    bool ownsDiscovery = false;
    struct RunningGuard {
        OW::EntityMaintenance::ColdWorkerBridge& b;
        uint32_t tid;
        bool& owns;
        RunningGuard(OW::EntityMaintenance::ColdWorkerBridge& ref, uint32_t threadId, bool& ownsRef)
            : b(ref), tid(threadId), owns(ownsRef) {
            b.SetColdWorkerRunning(true);
        }
        ~RunningGuard() {
            if (owns || AcquisitionDiscoveryOwnerThread() == tid) {
                ResetAcquisitionDiscoveryThreadState();
                SetAcquisitionDiscoveryOwnerThread(0);
                owns = false;
            }
            b.SetColdWorkerRunning(false);
        }
    } runningGuard(bridge, coldThreadId, ownsDiscovery);

    struct ColdActorState {
        uint64_t actorGeneration = 0;
        uint64_t bodyAuthorityRevision = 0;
        uint64_t bodyAbsenceRevision = 0;
        uint64_t heroId = 0;
        uint64_t skillBase = 0;
        uint64_t linkBase = 0;
        uint32_t matchId = 0;

        std::array<OW::FieldDeadline, 3> skillDeadlines{};
        uint8_t skillRefreshCursor = 0;
        DWORD localSkillUpdateTick = 0;
        bool localSkillValid = false;
        uint8_t localSkillRefreshCursor = 0;
        DWORD stealthAttemptTick = 0;
        DWORD identityAttemptTick = 0;
        uint32_t heroSkillSignalAttemptTick = 0;
        uint32_t localChargeAttemptTick = 0;
        uint32_t localChargeCapAttemptTick = 0;
        uint32_t localAmmoAttemptTick = 0;
        uint32_t localReloadAttemptTick = 0;
        OW::HeroSkillSignals::ScalarCache heroSkillScalarCache{};
        OW::HeroSkillSignals::WeaponChargeCache localChargeCache{};
        bool urgentPriority = false;

        OW::EntityDiscovery::ColdActorMetadataDelta cumulative{};

        void ResetForDescriptor(const OW::EntityMaintenance::ColdActorDescriptor& desc) {
            *this = ColdActorState{};
            actorGeneration = desc.actorGeneration;
            bodyAuthorityRevision = desc.bodyAuthorityRevision;
            bodyAbsenceRevision = desc.bodyAbsenceRevision;
            heroId = desc.heroId;
            skillBase = desc.skillBase;
            linkBase = desc.linkBase;
            matchId = desc.matchId;
            cumulative.actorAddress = desc.actorAddress;
            cumulative.linkParent = desc.linkParent;
            cumulative.actor_generation = desc.actorGeneration;
            cumulative.body_authority_revision = desc.bodyAuthorityRevision;
            cumulative.bodyAbsenceRevision = desc.bodyAbsenceRevision;
            cumulative.heroId = desc.heroId;
            cumulative.skillBase = desc.skillBase;
            cumulative.matchId = desc.matchId;
        }
    };

    std::unordered_map<uint64_t, ColdActorState> actorStates;
    actorStates.reserve(64);
    std::vector<OW::EntityMaintenance::ColdWorkRequest> urgentBatch;
    std::unordered_set<uint64_t> activeRosterAddresses;
    activeRosterAddresses.reserve(64);

    uint64_t coldEpoch = 0;
    uint64_t coldScene = 0;
    uint64_t coldRegGen = 0;
    auto coldProfile = OW::offset::ActiveProfile();
    bool coldContextInitialized = false;
    DWORD lastMapSampleTick = 0;
    DWORD lastResolutionSampleTick = 0;
    DWORD lastAutoSensTick = 0;
    size_t actorCursor = 0;

    Diagnostics::Info("UNDMA V3 Phase 3: dedicated entity_cold_thread started.");

    while (OW::RuntimeWorkersRunning()) {
        if (!OW::ProcessConnection::IsConnected() || !OW::IsDualThreadColdSplitEnabled() ||
            !OW::SDK || !OW::SDK->IsInitialized()) {
            if (ownsDiscovery) {
                ResetAcquisitionDiscoveryThreadState();
                SetAcquisitionDiscoveryOwnerThread(0);
                ownsDiscovery = false;
            }
            if (coldContextInitialized) {
                actorStates.clear();
                coldContextInitialized = false;
                lastMapSampleTick = 0;
                lastResolutionSampleTick = 0;
                lastAutoSensTick = 0;
            }
            bridge.WaitForWork(std::chrono::milliseconds(50), [&]() {
                return !OW::RuntimeWorkersRunning() ||
                    (OW::ProcessConnection::IsConnected() && OW::IsDualThreadColdSplitEnabled());
            });
            continue;
        }
        if (!ownsDiscovery) {
            SetAcquisitionDiscoveryOwnerThread(coldThreadId);
            ownsDiscovery = true;
        }

        const uint64_t epoch = OW::ProcessConnection::ConnectionEpoch();
        const uint64_t scene = OW::EntitySceneGeneration();
        const auto profile = OW::offset::ActiveProfile();
        const uint64_t regGen = SnapshotCurrentRegistryGeneration();

        if (!coldContextInitialized ||
            coldEpoch != epoch || coldScene != scene ||
            coldRegGen != regGen || coldProfile != profile) {
            actorStates.clear();
            handoff.ResetForContext(epoch, scene, regGen, profile);
            coldEpoch = epoch;
            coldScene = scene;
            coldRegGen = regGen;
            coldProfile = profile;
            coldContextInitialized = true;
            lastMapSampleTick = 0;
            lastResolutionSampleTick = 0;
            lastAutoSensTick = 0;
            actorCursor = 0;
        }

        // Drain urgent requests from Hot thread (context resets, actor bootstrap, force rescans).
        bridge.PopUrgentRequests(urgentBatch);
        for (const auto& req : urgentBatch) {
            if (req.kind == OW::EntityMaintenance::ColdWorkKind::ContextReset) {
                if (req.contextEpoch != epoch || req.sceneGeneration != scene) {
                    bridge.RecordStaleEpochDrop();
                    continue;
                }
                actorStates.clear();
                handoff.ResetForContext(epoch, scene, regGen, profile);
                continue;
            }
            if ((req.contextEpoch != 0 && req.contextEpoch != epoch) ||
                (req.sceneGeneration != 0 && req.sceneGeneration != scene)) {
                bridge.RecordStaleEpochDrop();
                continue;
            }
            if ((req.kind == OW::EntityMaintenance::ColdWorkKind::ActorBootstrap ||
                 req.kind == OW::EntityMaintenance::ColdWorkKind::CacheRebuild) &&
                req.actorAddress != 0) {
                auto& st = actorStates[req.actorAddress];
                st.urgentPriority = true;
                st.identityAttemptTick = 0;
                st.stealthAttemptTick = 0;
                for (auto& d : st.skillDeadlines) d = {};
            }
        }

        // 1. Bounded discovery quantum strictly under DmaReadClass::Cold.
        StepAcquisitionDiscoveryWithBudget(0);
        const bool discDidWork = LastAcquisitionDiscoveryDidWork();
        if (discDidWork)
            bridge.RecordColdDiscoveryStep();

        if (!OW::RuntimeWorkersRunning() || !OW::ProcessConnection::IsConnected())
            continue;

        // Refresh context check after discovery (discovery may have updated registry generation).
        const uint64_t postDiscRegGen = SnapshotCurrentRegistryGeneration();
        if (OW::ProcessConnection::ConnectionEpoch() != epoch ||
            OW::EntitySceneGeneration() != scene ||
            OW::offset::ActiveProfile() != profile ||
            postDiscRegGen != regGen) {
            continue;
        }

        // 2. Throttled global cold system probes (each inside its own tiny Cold quantum).
        const DWORD coldNow = GetTickCount();
        if (lastMapSampleTick == 0 || static_cast<DWORD>(coldNow - lastMapSampleTick) >= 250u) {
            lastMapSampleTick = coldNow;
            V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
            V2::Maps::Sample();
        }
        if (lastResolutionSampleTick == 0 || static_cast<DWORD>(coldNow - lastResolutionSampleTick) >= 2000u) {
            V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
            SampleGameResolutionCold(lastResolutionSampleTick);
        }
        if (OW::HasUrgentGameMouseSensitivityRequest() ||
            lastAutoSensTick == 0 || static_cast<DWORD>(coldNow - lastAutoSensTick) >= 1000u) {
            lastAutoSensTick = coldNow;
            V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
            OW::ServicePendingGameMouseSensitivityRequest();
        }

        // 3. Per-actor cold metadata probes using lock-free Hot->Cold work roster.
        const auto roster = bridge.LoadWorkRoster();
        const bool hasActiveRoster = roster && !roster->actors.empty();
        size_t probesExecuted = 0;
        if (hasActiveRoster) {
            if (roster->contextEpoch != epoch ||
                roster->sceneGeneration != scene ||
                roster->registryGeneration != regGen ||
                roster->profile != profile) {
                bridge.RecordStaleEpochDrop();
            } else {
                activeRosterAddresses.clear();
                for (const auto& desc : roster->actors)
                    activeRosterAddresses.insert(desc.actorAddress);

                for (auto it = actorStates.begin(); it != actorStates.end();) {
                    if (!activeRosterAddresses.contains(it->first)) {
                        handoff.RetractActor(it->first);
                        it = actorStates.erase(it);
                    } else {
                        ++it;
                    }
                }

                // Order: urgent actors & local player first, then round-robin over remaining actors.
                std::vector<size_t> order;
                order.reserve(roster->actors.size());
                for (size_t idx = 0; idx < roster->actors.size(); ++idx) {
                    const auto& desc = roster->actors[idx];
                    const auto stIt = actorStates.find(desc.actorAddress);
                    if (desc.isLocal || (stIt != actorStates.end() && stIt->second.urgentPriority))
                        order.push_back(idx);
                }
                const size_t n = roster->actors.size();
                const size_t start = n ? (actorCursor % n) : 0;
                for (size_t offset = 0; offset < n; ++offset) {
                    const size_t idx = (start + offset) % n;
                    const auto& desc = roster->actors[idx];
                    const auto stIt = actorStates.find(desc.actorAddress);
                    if (desc.isLocal || (stIt != actorStates.end() && stIt->second.urgentPriority))
                        continue;
                    order.push_back(idx);
                }
                if (n > 0)
                    actorCursor = (start + 1) % n;

                constexpr size_t kMaxProbesPerColdCycle = 4;
                const auto readLocalRange = [](uint64_t address, void* bytes, size_t size) {
                    return OW::SDK->read_range(address, bytes, size);
                };

                for (const size_t idx : order) {
                    if (probesExecuted >= kMaxProbesPerColdCycle)
                        break;
                    if (!OW::RuntimeWorkersRunning() || !OW::ProcessConnection::IsConnected())
                        break;
                    if (OW::ProcessConnection::ConnectionEpoch() != epoch ||
                        OW::EntitySceneGeneration() != scene ||
                        OW::offset::ActiveProfile() != profile ||
                        SnapshotCurrentRegistryGeneration() != regGen) {
                        bridge.RecordStaleEpochDrop();
                        break;
                    }

                    const auto& desc = roster->actors[idx];
                    if (desc.actorAddress == 0)
                        continue;

                    auto& st = actorStates[desc.actorAddress];
                    if (st.actorGeneration != desc.actorGeneration ||
                        st.bodyAbsenceRevision != desc.bodyAbsenceRevision ||
                        st.heroId != desc.heroId ||
                        st.skillBase != desc.skillBase ||
                        st.matchId != desc.matchId) {
                        st.ResetForDescriptor(desc);
                    } else {
                        st.bodyAuthorityRevision = desc.bodyAuthorityRevision;
                        st.linkBase = desc.linkBase;
                        st.cumulative.body_authority_revision = desc.bodyAuthorityRevision;
                        st.cumulative.linkParent = desc.linkParent;
                    }
                    st.urgentPriority = false;

                    bool mutated = false;
                    const DWORD probeNow = GetTickCount();

                    // Probe A: Skill / Ultimate slot using Phase 2 SkillCadencePolicy (0 slots skipped!).
                    if (desc.skillBase != 0 && probesExecuted < kMaxProbesPerColdCycle) {
                        const bool skillIsEnemy = desc.confirmedTeamKnown ? desc.isEnemy : !desc.isLocal;
                        const auto intervalForSlot = [&](size_t slot) {
                            return OW::EntityMaintenance::SkillCadencePolicy::IntervalForSlotMs(
                                slot, desc.heroId, skillIsEnemy, desc.isLocal,
                                roster->skillNeeds.Fast(desc.heroId),
                                V2::Alerts::ObserveSkillHero(desc.heroId),
                                V2::Alerts::ObserveUltimateHero(desc.heroId),
                                roster->ultHudEnabled);
                        };
                        size_t dueSlot = 3;
                        for (size_t offset = 0; offset < 3; ++offset) {
                            const size_t cand = (st.skillRefreshCursor + offset) % 3;
                            if (st.skillDeadlines[cand].Due(probeNow, intervalForSlot(cand))) {
                                dueSlot = cand;
                                break;
                            }
                        }
                        if (dueSlot < 3) {
                            V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
                            const DWORD sampleTick = GetTickCount();
                            if (dueSlot == 0) {
                                bool readable = false;
                                const bool active = OW::IsSkillActive(desc.skillBase + 0x40, 0, 0x28E3, &readable);
                                st.cumulative.skill1Readable = readable;
                                if (readable) st.cumulative.skill1act = active;
                                st.cumulative.skill1TickMs = readable ? sampleTick : 0;
                                ++st.cumulative.skillSlotSeq[0];
                                st.cumulative.sampleTicks.skillMs = sampleTick;
                                mutated = true;
                            } else if (dueSlot == 1) {
                                bool readable = false;
                                const bool active = OW::IsSkillActive(desc.skillBase + 0x40, 0, 0x28E9, &readable);
                                st.cumulative.skill2Readable = readable;
                                if (readable) st.cumulative.skill2act = active;
                                st.cumulative.skill2TickMs = readable ? sampleTick : 0;
                                ++st.cumulative.skillSlotSeq[1];
                                st.cumulative.sampleTicks.skillMs = sampleTick;
                                mutated = true;
                            } else {
                                float ultimate = 0.0f;
                                if (desc.alive && OW::TryReadUlt(desc.skillBase + 0x40, 0, 0x1e32, ultimate) &&
                                    std::isfinite(ultimate)) {
                                    st.cumulative.ultimate = ultimate;
                                    st.cumulative.ultimateValid = true;
                                    st.cumulative.ultimateTickMs = sampleTick;
                                    ++st.cumulative.ultimateSeq;
                                    st.cumulative.sampleTicks.skillMs = sampleTick;
                                    mutated = true;
                                }
                            }
                            st.skillDeadlines[dueSlot].Schedule(GetTickCount(), intervalForSlot(dueSlot));
                            st.skillRefreshCursor = static_cast<uint8_t>((dueSlot + 1) % 3);
                            ++probesExecuted;
                        }
                    }

                    // Probe B: Enemy Sombra stealth (50ms).
                    if (probesExecuted < kMaxProbesPerColdCycle &&
                        OW::EntityMaintenance::CanObserveStealth(
                            desc.heroId == OW::eHero::HERO_SOMBRA, desc.isEnemy, desc.skillBase != 0) &&
                        (!st.stealthAttemptTick || static_cast<DWORD>(probeNow - st.stealthAttemptTick) >= 50u)) {
                        st.stealthAttemptTick = probeNow;
                        V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
                        __m128 query{};
                        uint16_t ids[15] = { 0, 0x7C5 };
                        query.m128_u64[1] = desc.skillBase + 0x40 + 0xD0;
                        const auto skill = OW::FnSkillStruct(&query, ids);
                        uint8_t active = 0;
                        const bool known = skill && SDK->read_range(skill + 0x48, &active, sizeof(active)) && active <= 1;
                        st.cumulative.stealthKnown = known;
                        st.cumulative.stealthActive = known && active == 1;
                        st.cumulative.stealthSampleTickMs = known ? GetTickCount() : 0;
                        ++st.cumulative.stealthSeq;
                        mutated = true;
                        ++probesExecuted;
                    }

                    // Probe C: Local fast signals (16ms weapon charge, 30ms ammo, 40ms reload, 50ms Lucio/Mercy/D.Va).
                    if (desc.isLocal && desc.skillBase != 0) {
                        bool localSigUpdated = false;
                        const bool isChargeHero =
                            desc.heroId == OW::eHero::HERO_HANJO ||
                            desc.heroId == OW::eHero::HERO_WIDOWMAKER ||
                            desc.heroId == OW::eHero::HERO_SOJOURN;
                        if (desc.alive && isChargeHero &&
                            (!st.localChargeAttemptTick ||
                             static_cast<uint32_t>(probeNow - st.localChargeAttemptTick) >= 16u)) {
                            st.localChargeAttemptTick = probeNow;
                            V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
                            float fraction = -1.0f;
                            bool ok = OW::HeroSkillSignals::ReadLocalWeaponCharge(
                                desc.heroId, desc.skillBase, probeNow,
                                st.localChargeCache, fraction, readLocalRange);
                            if (!ok && desc.heroId == OW::eHero::HERO_WIDOWMAKER) {
                                float legacy = -1.0f;
                                if ((OW::TryReadSkillTypedValue(desc.skillBase + 0x40, 0xB, 0x2567, legacy) ||
                                     OW::TryReadUlt(desc.skillBase + 0x40, 0xB, 0x2567, legacy)) &&
                                    std::isfinite(legacy) && legacy >= 0.0f && legacy <= 1.05f) {
                                    fraction = legacy;
                                    ok = true;
                                }
                            } else if (!ok && desc.heroId == OW::eHero::HERO_HANJO) {
                                float legacy = -1.0f;
                                if ((OW::TryReadSkillTypedValue(desc.skillBase + 0x40, 0xB, 0x2A5, legacy) ||
                                     OW::TryReadUlt(desc.skillBase + 0x40, 0xB, 0x2A5, legacy)) &&
                                    std::isfinite(legacy) && legacy >= 0.0f && legacy <= 1.05f) {
                                    fraction = legacy;
                                    ok = true;
                                }
                            }
                            if (desc.heroId == OW::eHero::HERO_SOJOURN &&
                                (!st.localChargeCapAttemptTick ||
                                 static_cast<uint32_t>(probeNow - st.localChargeCapAttemptTick) >= 200u)) {
                                st.localChargeCapAttemptTick = probeNow;
                                float maxCap = 100.0f;
                                if (OW::TryReadSkillTypedValue(desc.skillBase + 0x40, 0xD, 0x3CB, maxCap) &&
                                    std::isfinite(maxCap) && maxCap >= 100.0f && maxCap <= 200.0f) {
                                    st.cumulative.heroSkillSignals.weaponChargeMax = maxCap;
                                    st.cumulative.heroSkillSignals.sojournRailMaxCharge = maxCap;
                                }
                            } else if (desc.heroId != OW::eHero::HERO_SOJOURN) {
                                st.cumulative.heroSkillSignals.weaponChargeMax = 100.0f;
                            }
                            if (ok) {
                                st.cumulative.heroSkillSignals.weaponCharge = fraction;
                                st.cumulative.heroSkillSignals.weaponChargeKnown = true;
                                st.cumulative.heroSkillSignals.weaponChargeTick = probeNow;
                                st.cumulative.heroSkillSignals.sampledTick = probeNow;
                                if (desc.heroId == OW::eHero::HERO_SOJOURN) {
                                    st.cumulative.heroSkillSignals.sojournRailCharge = fraction;
                                    st.cumulative.heroSkillSignals.sojournRailChargeKnown = true;
                                    st.cumulative.heroSkillSignals.sojournRailChargeTick = probeNow;
                                }
                            } else if (st.cumulative.heroSkillSignals.weaponChargeTick &&
                                       static_cast<uint32_t>(probeNow - st.cumulative.heroSkillSignals.weaponChargeTick) > 250u) {
                                st.cumulative.heroSkillSignals.weaponCharge = -1.0f;
                                st.cumulative.heroSkillSignals.weaponChargeKnown = false;
                                if (desc.heroId == OW::eHero::HERO_SOJOURN) {
                                    st.cumulative.heroSkillSignals.sojournRailCharge = -1.0f;
                                    st.cumulative.heroSkillSignals.sojournRailChargeKnown = false;
                                }
                            }
                            localSigUpdated = true;
                            ++probesExecuted;
                        }

                        const bool hasFiniteAmmo =
                            desc.heroId != OW::eHero::HERO_HANJO &&
                            desc.heroId != OW::eHero::HERO_REINHARDT &&
                            desc.heroId != OW::eHero::HERO_DVA &&
                            desc.heroId != OW::eHero::HERO_SIGMA &&
                            desc.heroId != OW::eHero::HERO_BRIGITTE &&
                            desc.heroId != OW::eHero::HERO_MOIRA;
                        if (desc.alive && hasFiniteAmmo &&
                            (!st.localAmmoAttemptTick ||
                             static_cast<uint32_t>(probeNow - st.localAmmoAttemptTick) >= 30u)) {
                            st.localAmmoAttemptTick = probeNow;
                            V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
                            int ammo = -1;
                            if (OW::TryReadAutoIndexedAmmo(desc.skillBase, ammo)) {
                                st.cumulative.heroSkillSignals.localAmmo = ammo;
                                st.cumulative.heroSkillSignals.localAmmoKnown = true;
                                st.cumulative.heroSkillSignals.localAmmoTick = probeNow;
                            } else if (st.cumulative.heroSkillSignals.localAmmoTick &&
                                       static_cast<uint32_t>(probeNow - st.cumulative.heroSkillSignals.localAmmoTick) > 300u) {
                                st.cumulative.heroSkillSignals.localAmmo = -1;
                                st.cumulative.heroSkillSignals.localAmmoKnown = false;
                            }
                            localSigUpdated = true;
                            ++probesExecuted;
                        }

                        if (desc.alive &&
                            (!st.localReloadAttemptTick ||
                             static_cast<uint32_t>(probeNow - st.localReloadAttemptTick) >= 40u)) {
                            st.localReloadAttemptTick = probeNow;
                            V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
                            bool reloadReadable = false;
                            const bool reloadingNow = OW::IsSkillActivate1(
                                desc.skillBase + 0x40, 0, 0x4BF, &reloadReadable);
                            if (reloadReadable) {
                                st.cumulative.reloading = reloadingNow;
                                st.cumulative.heroSkillSignals.reloading = reloadingNow;
                                st.cumulative.heroSkillSignals.reloadingKnown = true;
                                st.cumulative.heroSkillSignals.reloadingTick = probeNow;
                            } else if (st.cumulative.heroSkillSignals.reloadingTick &&
                                       static_cast<uint32_t>(probeNow - st.cumulative.heroSkillSignals.reloadingTick) > 300u) {
                                st.cumulative.reloading = false;
                                st.cumulative.heroSkillSignals.reloading = false;
                                st.cumulative.heroSkillSignals.reloadingKnown = false;
                            }
                            localSigUpdated = true;
                            ++probesExecuted;
                        } else if (!desc.alive && st.cumulative.reloading) {
                            st.cumulative.reloading = false;
                            st.cumulative.heroSkillSignals.reloading = false;
                            st.cumulative.heroSkillSignals.reloadingKnown = false;
                            localSigUpdated = true;
                        }

                        const bool needsHeroSignals = OW::EntityMaintenance::CanObserveHeroSignals(
                            desc.angleBase != 0,
                            roster->skillNeeds.heroSignals,
                            roster->skillNeeds.localHero,
                            desc.heroId,
                            desc.alive,
                            desc.heroId == OW::eHero::HERO_DVA,
                            desc.linkBase != 0,
                            desc.skillBase != 0);
                        if (needsHeroSignals &&
                            (!st.heroSkillSignalAttemptTick ||
                             static_cast<uint32_t>(probeNow - st.heroSkillSignalAttemptTick) >= 50u)) {
                            st.heroSkillSignalAttemptTick = probeNow;
                            V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
                            if (desc.heroId == OW::eHero::HERO_LUCIO) {
                                st.cumulative.heroSkillSignals.lucioSong = OW::HeroSkillSignals::ReadLucioSong(
                                    desc.skillBase, readLocalRange, &st.heroSkillScalarCache);
                                if (st.cumulative.heroSkillSignals.lucioSong >= 0)
                                    st.cumulative.heroSkillSignals.sampledTick = probeNow;
                            } else if (desc.heroId == OW::eHero::HERO_MERCY) {
                                __m128 context{};
                                context.m128_u64[1] = desc.skillBase + 0x110;
                                uint16_t ids[2]{ 0, 0x217 };
                                const auto targetState = OW::FnSkillStruct(&context, ids);
                                auto mercy = OW::HeroSkillSignals::ReadMercyBeam(
                                    desc.skillBase, targetState, readLocalRange, &st.heroSkillScalarCache);
                                if (mercy.mercyBeamKnown && OW::FnSkillStruct(&context, ids) == targetState) {
                                    st.cumulative.heroSkillSignals.mercyBeamKnown = true;
                                    st.cumulative.heroSkillSignals.mercyBeamConnected = mercy.mercyBeamConnected;
                                    st.cumulative.heroSkillSignals.mercyTargetId = mercy.mercyTargetId;
                                    st.cumulative.heroSkillSignals.sampledTick = probeNow;
                                } else {
                                    if (mercy.mercyBeamKnown) st.heroSkillScalarCache.Reset();
                                    st.cumulative.heroSkillSignals.mercyBeamKnown = false;
                                    st.cumulative.heroSkillSignals.mercyBeamConnected = false;
                                    st.cumulative.heroSkillSignals.mercyTargetId = 0;
                                }
                            } else if (desc.heroId == OW::eHero::HERO_DVA) {
                                st.cumulative.heroSkillSignals.dvaMechKnown = OW::HeroSkillSignals::ReadDvaMech(
                                    desc.linkBase, st.cumulative.heroSkillSignals.dvaInMech, readLocalRange);
                                if (st.cumulative.heroSkillSignals.dvaMechKnown)
                                    st.cumulative.heroSkillSignals.dvaMechTick = probeNow;
                            }
                            localSigUpdated = true;
                            ++probesExecuted;
                        }

                        if (localSigUpdated) {
                            ++st.cumulative.localSignalsSeq;
                            mutated = true;
                        }
                    }

                    // Probe D: Deferred participant identity read if statBase present and not yet resolved.
                    if (probesExecuted < kMaxProbesPerColdCycle &&
                        desc.needsIdentity && desc.statBase != 0 &&
                        (!st.identityAttemptTick || static_cast<DWORD>(probeNow - st.identityAttemptTick) >= 1000u)) {
                        st.identityAttemptTick = probeNow;
                        V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
                        std::string participantId;
                        if (OW::ReadParticipantLabel(desc.statBase, readLocalRange, participantId)) {
                            st.cumulative.participantKey = OW::EntityRosterPolicy::ParticipantRosterKey(participantId);
                            st.cumulative.participantLabel = std::move(participantId);
                            st.cumulative.participantIdentityValid = true;
                            st.cumulative.identityTickMs = GetTickCount();
                            st.cumulative.sampleTicks.identityMs = st.cumulative.identityTickMs;
                            ++st.cumulative.identitySeq;
                            mutated = true;
                        }
                        ++probesExecuted;
                    }

                    // INV-000 post-read context verification before RCU publication.
                    if (mutated) {
                        if (!OW::RuntimeWorkersRunning() || !OW::ProcessConnection::IsConnected() ||
                            OW::ProcessConnection::ConnectionEpoch() != epoch ||
                            OW::EntitySceneGeneration() != scene ||
                            OW::offset::ActiveProfile() != profile ||
                            SnapshotCurrentRegistryGeneration() != regGen) {
                            bridge.RecordStaleEpochDrop();
                            break;
                        }
                        auto delta = std::make_shared<OW::EntityDiscovery::ColdActorMetadataDelta>(st.cumulative);
                        delta->connection_epoch = epoch;
                        delta->scene_generation = scene;
                        delta->registry_generation = regGen;
                        delta->profile = profile;
                        delta->commitSeq = handoff.NextActorCommitSeq(desc.actorAddress);
                        if (handoff.PublishMetadata(std::move(delta))) {
                            bridge.RecordColdMetadataPublish();
                        }
                    }
                }
            }
        }

        bridge.RecordColdCycle();
        const bool didWork = discDidWork || !urgentBatch.empty() || probesExecuted > 0;
        const auto idleWait = didWork
            ? std::chrono::milliseconds(1)
            : (hasActiveRoster ? std::chrono::milliseconds(3) : std::chrono::milliseconds(10));
        bridge.WaitForWork(idleWait, [&]() {
            return !OW::RuntimeWorkersRunning() || !OW::ProcessConnection::IsConnected() ||
                OW::HasUrgentGameMouseSensitivityRequest();
        });
    }

    Diagnostics::Info("UNDMA V3 Phase 3: dedicated entity_cold_thread stopped cleanly.");
}

} // namespace OW

void entity_thread() {
    const auto entityAdmissionNow = [] { return GetTickCount(); };
    Diagnostics::ScopedDmaCallsite tag(Diagnostics::DmaCallsite::EntityDecrypt);
    const bool scanLatestWinsEnabled=V2::Acquisition::kLatestWins;
    const bool coldTopologyScanEnabled=V2::Acquisition::kColdTopology;
    Diagnostics::Info("UNDMA V3: unified acquisition, compact hot fields, resumable discovery, UN feature settings retained.");
    const auto entityProcessPeriod = V2::Acquisition::Period();
    const DWORD nativeHitboxShapeCacheMs = OW::NativeHitboxes::ShapeCacheMs();
    const bool hotVisibilityEveryCycle = OW::HotVisibilityEveryCycleEnabled();
    auto nextProcessTick = std::chrono::steady_clock::now();
    Diagnostics::Info("UNDMA V3 acquisition target=%d Hz period_ms=%.7f native_hitbox_shape_cache_ms=%lu hot_visibility_every_cycle=%d.",
        V2::Acquisition::kTargetHz, std::chrono::duration<double,std::milli>(entityProcessPeriod).count(),
        static_cast<unsigned long>(nativeHitboxShapeCacheMs), hotVisibilityEveryCycle ? 1 : 0);
    bool lastCriticalBatchFusionActive = OW::CriticalBatchFusionActive();
    uint64_t lastConnectionEpoch = OW::ProcessConnection::ConnectionEpoch();
    uint64_t processRegistryGeneration=0;
    uint64_t processSceneGeneration=OW::EntitySceneGeneration();
    OW::EntityRosterPolicy::DiscoveryBook cycleDiscoveries;
    std::vector<std::pair<uint64_t,uint64_t>> cycleMemberPairs;
    auto lastRuntimeProfile = OW::offset::ActiveProfile();
#ifndef UNLEASHED_OBSERVATION_ONLY
    // The native HUD setting belongs to the process, not an actor or scene.
    OW::OutlineBrightness::State nativeBrightnessState{};
#endif
    Vector3 lastpos{};
    size_t lastLoggedRawCount = static_cast<size_t>(-1);
    size_t lastLoggedValidatedCount = static_cast<size_t>(-1);
    size_t previousProcessedValidCount = 0;
    DWORD lastProcessLogTick = 0;
    uint64_t entityCycleCount = 0;
    auto entityCycleRateTick = std::chrono::steady_clock::now();
    double entityCycleHz = 0.0;

#include "Game/EntityMaintenance/CacheState.inl"

    auto worldObjectSnapshot = [&](uint64_t parent, const DynamicEntityCache& cached) {
        OW::hpanddy value{};
        value.entityid=cached.entityId;value.MeshBase=cached.meshBase;value.POS=cached.pos;
        value.object_parent=parent;value.position_tick_ms=cached.updateTick;
        value.scene_generation=processSceneGeneration;
        value.status_tick_ms=cached.statusTick;value.team_key=cached.teamKey;
        value.team_known=cached.teamKnown;value.health_known=cached.healthKnown;
        value.health=cached.health;value.health_max=cached.healthMax;
        return value;
    };

    auto readDwordEnv = [](const char* name, DWORD fallback, DWORD minValue, DWORD maxValue) {
        char buffer[32] = {};
        const DWORD length = GetEnvironmentVariableA(name, buffer, static_cast<DWORD>(sizeof(buffer)));
        if (length == 0 || length >= sizeof(buffer))
            return fallback;

        char* end = nullptr;
        const unsigned long parsed = std::strtoul(buffer, &end, 10);
        if (end == buffer || (end && *end != '\0'))
            return fallback;

        const DWORD value = static_cast<DWORD>(parsed);
        return std::clamp(value, minValue, maxValue);
    };

    auto readBoolEnv = [](const char* name) {
        char buffer[16] = {};
        const DWORD length = GetEnvironmentVariableA(name, buffer, static_cast<DWORD>(sizeof(buffer)));
        if (length == 0 || length >= sizeof(buffer))
            return false;
        return buffer[0] != '0' &&
            buffer[0] != 'n' &&
            buffer[0] != 'N' &&
            buffer[0] != 'f' &&
            buffer[0] != 'F';
    };

    const bool entityHotPagePrefetchEnabled =
        readBoolEnv("UNLEASHED_DMA_PREFETCH_HOT_PAGES");
    const DWORD entityHotPagePrefetchMaxPages =
        readDwordEnv("UNLEASHED_DMA_PREFETCH_MAX_PAGES", 128, 8, 512);
    const DWORD teamNameRefreshBudgetPerCycle =
        readDwordEnv("UN_DMA_TEAM_NAME_REFRESH_BUDGET", 2, 1, 64);
    const DWORD skillRefreshBudgetPerCycle =
        readDwordEnv("UN_DMA_SKILL_REFRESH_BUDGET", 2, 1, 64);
    const DWORD skeletonRefreshBudgetPerCycle =
        readDwordEnv("UN_DMA_SKELETON_REFRESH_BUDGET", 8, 1, 64);
    DWORD lastPrefetchLogTick = 0;

    auto prefetchKnownEntityHotPages =
        [&](const std::vector<std::pair<uint64_t, uint64_t>>& rawEntities,
            DWORD now) {
            if (!entityHotPagePrefetchEnabled)
                return;

            constexpr uint64_t kPageMask = ~0xFFFull;
            std::vector<uint64_t> pages{};
            pages.reserve(entityHotPagePrefetchMaxPages);

            auto addPage = [&](uint64_t address) {
                if (!address || pages.size() >= entityHotPagePrefetchMaxPages)
                    return;

                const uint64_t page = address & kPageMask;
                if (!page)
                    return;
                if (std::find(pages.begin(), pages.end(), page) == pages.end())
                    pages.push_back(page);
            };

            auto addRangePages = [&](uint64_t address, size_t size) {
                if (!address || size == 0)
                    return;
                addPage(address);
                addPage(address + size - 1);
            };

            const auto& activeOffsets = offset::Active();
            for (const auto& [componentParent, linkParent] : rawEntities) {
                addRangePages(componentParent + OW::kEntityHeaderSnapshotOffset,
                    OW::kEntityHeaderSnapshotSize);
                if (linkParent != componentParent) {
                    addRangePages(linkParent + OW::kEntityHeaderSnapshotOffset,
                        OW::kEntityHeaderSnapshotSize);
                }

                const auto cacheIt = componentBaseCache.find(componentParent);
                if (cacheIt == componentBaseCache.end() ||
                    cacheIt->second->linkParent != linkParent) {
                    continue;
                }

                const ComponentBaseCache& cache = *cacheIt->second;
                addRangePages(cache.velocity, sizeof(OW::velocity_compo_t));
                addRangePages(cache.health, sizeof(OW::health_compo_t));
                addRangePages(cache.hero, sizeof(OW::hero_compo_t));
                addPage(cache.visibility + activeOffsets.VisibilityValueOffset);
                addPage(cache.team + OW::offset::Team_FlagsOffset);
                addPage(cache.rotation + OW::offset::RotationBase_Sub1);
                addPage(cache.transform + 0x3D0);
                addPage(cache.angle);
                addPage(cache.enemyAngle);
                addPage(cache.skill + 0x40);

                const OW::c_entity::SkeletonBoneCache& skeleton = cache.skeletonCache;
                if (skeleton.valid && skeleton.bonesBase && skeleton.maxMappedIndex >= 0) {
                    constexpr uint64_t kBoneValueOffset = 0x20;
                    constexpr uint64_t kBoneStride = 0x30;
                    const size_t boneBlockBytes =
                        static_cast<size_t>(kBoneStride) *
                            static_cast<size_t>(skeleton.maxMappedIndex) +
                        sizeof(XMFLOAT3);
                    addRangePages(skeleton.bonesBase + kBoneValueOffset, boneBlockBytes);
                }

                if (pages.size() >= entityHotPagePrefetchMaxPages)
                    break;
            }

            if (pages.empty())
                return;

            Diagnostics::ScopedDmaCallsite::Push(Diagnostics::DmaCallsite::EntityPrefetch);
            const bool ok = mem.PrefetchPages(pages);
            Diagnostics::ScopedDmaCallsite::Pop();

            if (lastPrefetchLogTick == 0 || now - lastPrefetchLogTick >= 5000) {
                Diagnostics::Info("[DMA-PREFETCH] hot_pages=%zu ok=%d max_pages=%lu note=direct_reads_use_nocache.",
                    pages.size(),
                    ok ? 1 : 0,
                    static_cast<unsigned long>(entityHotPagePrefetchMaxPages));
                lastPrefetchLogTick = now;
            }
        };

#include "Game/EntityMaintenance/RosterState.inl"

    auto resetRosterCycleFlags = [&]() {
        for (auto& rosterPair : entityRoster) {
            rosterPair.second->seenThisCycle = false;
            rosterPair.second->scanSeenThisCycle = false;
            rosterPair.second->hotReadRetainedThisCycle = false;
        }
    };

    auto applyCachedUltimateToEntity =
        [&](OW::c_entity& entity, const RosterEntry& cache) {
            const bool valid = cache.ultimateValid && std::isfinite(cache.ultimate);
            entity.display_ultimate_tick = valid ? cache.displayUltimateTick : 0;
            entity.ultimate = valid ? cache.ultimate : 0;
        };

#include "Game/EntityMaintenance/RecordAccess.inl"

#include "Game/EntityMaintenance/RosterMaintenance.inl"

    auto recordEntityCycle = [&]() {
        ++entityCycleCount;
        if ((entityCycleCount % 60ull) == 0ull) {
            const auto now = std::chrono::steady_clock::now();
            const std::chrono::duration<double> elapsed = now - entityCycleRateTick;
            entityCycleHz = elapsed.count() > 0.0 ? (60.0 / elapsed.count()) : 0.0;
            entityCycleRateTick = now;
            if (OW::PipelineDebugEnabled()) {
                Diagnostics::Info("[PIPELINE] entity_thread cycle %llu at ~%.1f Hz.",
                    static_cast<unsigned long long>(entityCycleCount),
                    entityCycleHz);
            }
        }
        Diagnostics::RecordEntityProcessCycle(entityCycleHz);
    };

#include "Game/EntityMaintenance/DmaFieldState.inl"

    auto resetDmaFieldWindow = [&](DWORD now) {
        dmaFieldWindow = EntityDmaFieldWindow{};
        dmaFieldWindow.startTick = now;
    };
    auto maybeLogDmaFieldWindow = [&](DWORD now) {
        if (dmaFieldWindow.startTick == 0) {
            dmaFieldWindow.startTick = now;
            return;
        }

        const DWORD elapsed = now - dmaFieldWindow.startTick;
        if (elapsed < 5000 || dmaFieldWindow.cycles == 0)
            return;

        Diagnostics::Info("[DMA-FIELD] window_ms=%lu cycles=%zu raw=%zu validated=%zu published=%zu hot_scatter=%zu fail=%zu.",
            static_cast<unsigned long>(elapsed),
            dmaFieldWindow.cycles,
            dmaFieldWindow.raw,
            dmaFieldWindow.validated,
            dmaFieldWindow.published,
            dmaFieldWindow.hotScatterExecute,
            dmaFieldWindow.hotScatterExecuteFail);
        Diagnostics::Info("[DMA-FIELD] component cache_hit=%zu cache_miss=%zu header=%zu fail=%zu link_header=%zu fail=%zu.",
            dmaFieldWindow.componentCacheHit,
            dmaFieldWindow.componentCacheMiss,
            dmaFieldWindow.componentHeaderRead,
            dmaFieldWindow.componentHeaderReadFail,
            dmaFieldWindow.linkHeaderRead,
            dmaFieldWindow.linkHeaderReadFail);
        Diagnostics::Info("[DMA-FIELD] velocity req=%zu scatter_hit=%zu partial=%zu fallback=%zu fail=%zu health req=%zu scatter_hit=%zu partial=%zu fallback=%zu read_fail=%zu layout_fail=%zu missing=%zu.",
            dmaFieldWindow.velocityRequested,
            dmaFieldWindow.velocityScatterHit,
            dmaFieldWindow.velocityScatterPartial,
            dmaFieldWindow.velocityFallback,
            dmaFieldWindow.velocityReadFail,
            dmaFieldWindow.healthRequested,
            dmaFieldWindow.healthScatterHit,
            dmaFieldWindow.healthScatterPartial,
            dmaFieldWindow.healthFallback,
            dmaFieldWindow.healthReadFail,
            dmaFieldWindow.healthLayoutFail,
            dmaFieldWindow.healthBaseMissing);
        Diagnostics::Info("[DMA-FIELD] hero req=%zu scatter_hit=%zu partial=%zu fallback=%zu read_fail=%zu missing=%zu fallback_fail=%zu visibility req=%zu scatter_hit=%zu partial=%zu fallback=%zu read_fail=%zu missing=%zu anomaly=%zu.",
            dmaFieldWindow.heroRequested,
            dmaFieldWindow.heroScatterHit,
            dmaFieldWindow.heroScatterPartial,
            dmaFieldWindow.heroFallback,
            dmaFieldWindow.heroReadFail,
            dmaFieldWindow.heroBaseMissing,
            dmaFieldWindow.heroFallbackFail,
            dmaFieldWindow.visibilityRequested,
            dmaFieldWindow.visibilityScatterHit,
            dmaFieldWindow.visibilityScatterPartial,
            dmaFieldWindow.visibilityFallback,
            dmaFieldWindow.visibilityReadFail,
            dmaFieldWindow.visibilityBaseMissing,
            dmaFieldWindow.visibilityAnomaly);
        Diagnostics::Info("[DMA-FIELD] entity_fail link_base=%zu name_unknown=%zu team_refresh=%zu skill_refresh=%zu bones candidates=%zu any=%zu head=%zu core_fallback=%zu.",
            dmaFieldWindow.linkBaseFail,
            dmaFieldWindow.nameUnknown,
            dmaFieldWindow.teamRefresh,
            dmaFieldWindow.skillRefresh,
            dmaFieldWindow.boneCandidates,
            dmaFieldWindow.skeletonAnyValid,
            dmaFieldWindow.skeletonHeadValid,
            dmaFieldWindow.coreAnchorFallback);
        resetDmaFieldWindow(now);
    };

    struct ScopedPipelinePhaseTimer {
        double& targetMs;
        std::chrono::steady_clock::time_point startedAt;

        explicit ScopedPipelinePhaseTimer(double& target)
            : targetMs(target),
              startedAt(std::chrono::steady_clock::now())
        {
        }

        ~ScopedPipelinePhaseTimer()
        {
            const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - startedAt).count();
            targetMs += static_cast<double>(elapsedUs) / 1000.0;
        }
    };

    auto finalizePipelineProcessStats = [](
        Diagnostics::EntityPipelineProcessStats& stats,
        const Diagnostics::DmaReadStats& dmaStart,
        const std::chrono::steady_clock::time_point& cycleStartedAt) {
        const Diagnostics::DmaReadStats dmaEnd = Diagnostics::SnapshotDmaReadStats();
        stats.entityCycleMs = static_cast<double>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - cycleStartedAt).count()) / 1000.0;
        const double entityLoopKnownMs =
            stats.phase.entityLoopSetupMs +
            stats.phase.entityHeaderSpecialMs +
            stats.phase.entityCacheApplyMs +
            stats.phase.entityHotFieldsMs +
            stats.phase.entityRotationPositionMs +
            stats.phase.baseCacheMs +
            stats.phase.baseDecryptMs +
            stats.phase.healthMs +
            stats.phase.heroMs +
            stats.phase.visibilityMs +
            stats.phase.skeletonMs +
            stats.phase.skillMs +
            stats.phase.teamNameMs +
            stats.phase.localSelectMs;
        stats.phase.entityLoopGapMs =
            stats.phase.entityLoopWallMs > entityLoopKnownMs
                ? stats.phase.entityLoopWallMs - entityLoopKnownMs
                : 0.0;
        const double measuredPhaseMs =
            stats.phase.beginFrameMs +
            stats.phase.consumeScanMs +
            stats.phase.previousSnapshotCopyMs +
            stats.phase.prefetchMs +
            stats.phase.previousIndexMs +
            stats.phase.hotScatterPrepareMs +
            stats.phase.hotScatterExecuteMs +
            stats.phase.baseCacheMs +
            stats.phase.baseDecryptMs +
            stats.phase.healthMs +
            stats.phase.heroMs +
            stats.phase.visibilityMs +
            stats.phase.skeletonMs +
            stats.phase.skillMs +
            stats.phase.teamNameMs +
            stats.phase.localSelectMs +
            stats.phase.publishMs +
            stats.phase.recordSyncMs +
            stats.phase.entityLoopSetupMs +
            stats.phase.entityHeaderSpecialMs +
            stats.phase.entityCacheApplyMs +
            stats.phase.entityHotFieldsMs +
            stats.phase.entityRotationPositionMs +
            stats.phase.entityLoopGapMs;
        stats.phase.cycleGapMs =
            stats.entityCycleMs > measuredPhaseMs
                ? stats.entityCycleMs - measuredPhaseMs
                : 0.0;
        stats.dmaReadsDelta = dmaEnd.total >= dmaStart.total
            ? dmaEnd.total - dmaStart.total
            : 0;
        stats.dmaFailDelta = dmaEnd.failed >= dmaStart.failed
            ? dmaEnd.failed - dmaStart.failed
            : 0;
        Diagnostics::SetEntityPipelineProcessStats(stats);
    };

#include "Game/EntityMaintenance/RescanRequest.inl"

    using HotFieldBatchItem = OW::EntityMaintenance::HotFieldBatchItem;
    using NativeHitboxLogSignature = OW::EntityMaintenance::NativeHitboxLogSignature;
    OW::EntityMaintenance::HotBatchContext<RosterEntry> hotBatch{};
    OW::EntityMaintenance::ColdMaintenanceContext coldMaint{};
    const auto hotFieldScatter = hotBatch.HotScatter();
    struct DynamicScatterOwner {
        VMMDLL_SCATTER_HANDLE value = mem.CreateScatterHandle();
        ~DynamicScatterOwner() { if (value) mem.CloseScatterHandle(value); }
    } dynamicScatterOwner;
    const auto dynamicScatter = dynamicScatterOwner.value;
    DWORD lastDynamicScatterTick = 0;
    auto& hotFieldBatchStorage = hotBatch.storage;
    auto& hotFieldBatchIndex = hotBatch.index;
    auto& successfulSamples = hotBatch.successfulSamples;
    auto& nativeHitboxLogSignatures = hotBatch.nativeHitboxLogSignatures;
    auto& hotScatterPages = hotBatch.hotScatterPages;
    auto& rosterByAddress = hotBatch.rosterByAddress;
    auto& rawScanSeenComponents = coldMaint.rawScanSeenComponents;
    auto& scheduledRawComponents = coldMaint.scheduledRawComponents;
    auto& scanMissHotReadComponents = coldMaint.scanMissHotReadComponents;
    auto& scanMissHotReadSucceededComponents = coldMaint.scanMissHotReadSucceededComponents;
    auto& previousEntityByAddress = coldMaint.previousEntityByAddress;
    auto& previousEntityByRosterKey = coldMaint.previousEntityByRosterKey;
    auto& needsReconciliation = coldMaint.needsReconciliation;
    auto& consecutiveSkippedMaintenance = coldMaint.consecutiveSkippedMaintenance;
    auto& lastAutoSensRefreshTick = coldMaint.lastAutoSensRefreshTick;
    auto measurementStart=std::chrono::steady_clock::now();
    size_t measuredCycles=0; double hotTotalMs=0, hotMaxMs=0;
    OW::AcquisitionTelemetry::PhaseWindow phaseWindow{};
    int lastHotRateHz = OW::Config::NormalizeEntityHotRateHz(
        OW::Config::entityHotRateHz.load(std::memory_order_acquire));
    int hotRatePhaseAccum = V2::Acquisition::kTargetHz - lastHotRateHz;
    auto refreshAutoSensitivityCold = [&](DWORD nowTick) {
        if (!OW::ProcessConnection::IsConnected()) return;
        const bool urgent = OW::HasUrgentGameMouseSensitivityRequest();
        if (!urgent && lastAutoSensRefreshTick != 0 && static_cast<DWORD>(nowTick - lastAutoSensRefreshTick) < 1000u)
            return;
        lastAutoSensRefreshTick = nowTick;
        V2::Memory::DmaAdmissionController::ScopedContext coldSensScope(V2::Memory::DmaReadClass::Cold);
        OW::ServicePendingGameMouseSensitivityRequest();
    };
    DWORD lastColdWorkRosterPublishTick = 0;
    uint64_t lastColdWorkRosterSig = 0;
    DWORD lastFallbackResolutionSampleTick = 0;
    auto& coldBridge = OW::EntityMaintenance::ColdWorkerBridge::Global();
    auto& globalHandoff = OW::EntityDiscovery::GlobalAcquisitionHandoff();

    while (OW::RuntimeWorkersRunning()) {
        if (!OW::ProcessConnection::IsConnected()) {
#ifndef UNLEASHED_OBSERVATION_ONLY
            nativeBrightnessState.Abandon();
            OW::OutlineBrightness::Disable();
            OW::OutlineBrightness::AppliedCount = 0;
            OW::OutlineBrightness::FailureCount = 0;
            OW::OutlineBrightness::RestoreCount = 0;
            OW::OutlineBrightness::LastResult = OW::OutlineBrightness::Result::Idle;
#endif
            nextProcessTick = std::chrono::steady_clock::now();
            OW::RuntimeWorkerSleep(100);
            continue;
        }

        const bool criticalBatchFusionActive = OW::CriticalBatchFusionActive();
        const uint64_t connectionEpoch = OW::ProcessConnection::ConnectionEpoch();
        const uint64_t currentSceneGeneration=OW::EntitySceneGeneration();
        const auto runtimeProfile = OW::offset::ActiveProfile();
        if (processSceneGeneration!=currentSceneGeneration || criticalBatchFusionActive != lastCriticalBatchFusionActive ||
            connectionEpoch != lastConnectionEpoch ||
            runtimeProfile != lastRuntimeProfile) {
            if (connectionEpoch != lastConnectionEpoch || runtimeProfile != lastRuntimeProfile) {
#ifndef UNLEASHED_OBSERVATION_ONLY
                nativeBrightnessState.Abandon();
                OW::OutlineBrightness::Disable();
                OW::OutlineBrightness::AppliedCount = 0;
                OW::OutlineBrightness::FailureCount = 0;
                OW::OutlineBrightness::RestoreCount = 0;
                OW::OutlineBrightness::LastResult = OW::OutlineBrightness::Result::Idle;
#endif
            }
            componentBaseCache.clear();
            healthLayoutBackoffMap.clear();
            hotBatch.ResetForContext();
            coldMaint.ResetForContext();
            dynamicEntityCache.clear();
            entityRoster.clear();
            retiredActors.clear();
            latestCompleteActorMembers.clear();completeActorMembershipKnown=false;
            discoveryAttemptTicks.clear();
            cycleDiscoveries={};cycleMemberPairs.clear();processSceneGeneration=currentSceneGeneration;
            lastpos = {};
            previousProcessedValidCount = 0;
            lastTopologyRescanRequestTick = 0;
            lastRespawnTopologyRescanRequestTick = 0;
            lastLoggedRawCount = static_cast<size_t>(-1);
            lastLoggedValidatedCount = static_cast<size_t>(-1);
            lastColdWorkRosterPublishTick = 0;
            lastColdWorkRosterSig = 0;
            coldBridge.NotifyContextReset(connectionEpoch, processSceneGeneration, processRegistryGeneration, runtimeProfile);
            Diagnostics::Info(
                "Entity owner reset: cbf_active_cn_ne=%d profile=%s connection_epoch=%llu.",
                criticalBatchFusionActive ? 1 : 0,
                OW::offset::ActiveProfileName(),
                static_cast<unsigned long long>(connectionEpoch));
            lastCriticalBatchFusionActive = criticalBatchFusionActive;
            lastConnectionEpoch = connectionEpoch;
            lastRuntimeProfile = runtimeProfile;
        }

        V2::Acquisition::Wait(nextProcessTick, entityProcessPeriod);
        const bool dualThreadActive = OW::IsDualThreadColdSplitActive();
        const int targetHotHz = OW::Config::NormalizeEntityHotRateHz(
            OW::Config::entityHotRateHz.load(std::memory_order_acquire));
        if (targetHotHz != lastHotRateHz) {
            lastHotRateHz = targetHotHz;
            hotRatePhaseAccum = V2::Acquisition::kTargetHz - targetHotHz;
        }
        bool runEntityHotThisTick = true;
        if (targetHotHz < V2::Acquisition::kTargetHz && !entityRoster.empty()) {
            hotRatePhaseAccum += targetHotHz;
            if (hotRatePhaseAccum >= V2::Acquisition::kTargetHz) {
                hotRatePhaseAccum -= V2::Acquisition::kTargetHz;
                runEntityHotThisTick = true;
            } else {
                runEntityHotThisTick = false;
            }
        }
        if (!runEntityHotThisTick) {
            bool cameraSampled = false;
            {
                V2::Memory::DmaAdmissionController::ScopedContext hotDmaScope(V2::Memory::DmaReadClass::Hot);
                cameraSampled = SampleAcquisitionCamera();
            }
            if (cameraSampled) {
                OW::TargetingDetail::TryPublishCameraOnlyFrame(connectionEpoch, processSceneGeneration);
            }
            continue;
        }

    auto sampleGameResolution = [&]() {
        SampleGameResolutionCold(lastFallbackResolutionSampleTick);
    };

#include "Game/EntityMaintenance/NativeOutlineBrightness.inl"

        const auto pipelineCycleStartedAt = std::chrono::steady_clock::now();
        const Diagnostics::DmaReadStats pipelineDmaStart = Diagnostics::SnapshotDmaReadStats();
        Diagnostics::EntityPipelineProcessStats pipelineStats{};
        Diagnostics::EntityLifecycleStats& lifecycleStats = pipelineStats.lifecycle;

        {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.beginFrameMs);
            SDK->BeginFrame(Diagnostics::SdkFrameSource::Process);
        }

        std::vector<std::pair<uint64_t, uint64_t>> consumedLatestRawEntities;
        std::vector<uint64_t> consumedActualMembers;
        uint8_t consumedScanSource=0;
        bool consumedLatestRawScan = false;
        bool consumedRawScanThisCycle = false;
        bool consumedCompleteScan = false;
        const auto processRegistryState=OW::RefreshEntityRegistry(false);
        auto processRegistry=processRegistryState.snapshot;
        const uint64_t prevRegistryGeneration = processRegistryGeneration;
#include "Game/EntityMaintenance/RegistryGeneration.inl"
        if (prevRegistryGeneration != processRegistryGeneration) {
            lastColdWorkRosterPublishTick = 0;
            lastColdWorkRosterSig = 0;
            coldBridge.NotifyContextReset(connectionEpoch, processSceneGeneration, processRegistryGeneration, runtimeProfile);
        }
        bool clearScene=false;
        {
            std::lock_guard<std::mutex> lock(OW::raw_scan_mutex);
            if(OW::entity_discoveries.connection==connectionEpoch && OW::entity_discoveries.registry==processRegistry.generation &&
                OW::entity_discoveries.scene==processSceneGeneration) cycleDiscoveries=OW::entity_discoveries;
            else cycleDiscoveries={};
            clearScene=OW::empty_scene_watch.ready && OW::empty_scene_watch.connection==connectionEpoch &&
                OW::empty_scene_watch.registry==processRegistry.generation && OW::empty_scene_watch.scene==processSceneGeneration;
            lifecycleStats.sceneGeneration=processSceneGeneration;
            lifecycleStats.sceneClearCount=OW::entity_scene_clear_count;
            lifecycleStats.seatExpiredCount=OW::entity_seat_expired_count;
            lifecycleStats.emptyScenePending=OW::empty_scene_watch.pending;
            lifecycleStats.emptySceneAgeMs=OW::empty_scene_watch.pending ? DWORD(GetTickCount()-OW::empty_scene_watch.since) : 0;
            lifecycleStats.staleSceneRejectedCount=OW::rejectedEntitySceneResults.load();
        }
        if(clearScene && ClearEntityScene(processSceneGeneration,connectionEpoch)) continue;
        {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.consumeScanMs);
#include "Game/EntityMaintenance/ConsumeRawScan.inl"
        }

        std::vector<std::pair<uint64_t, uint64_t>> raw_entities;
        const auto previousFrame = OW::SnapshotFrame();
        const auto& previous_entities = previousFrame->entities;
        {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.previousSnapshotCopyMs);
            std::lock_guard<std::mutex> lock(g_mutex);
            if (scanLatestWinsEnabled && consumedLatestRawScan) {
                // Producers already merge recent partial discoveries. Merging
                // again here would resurrect expired historical pairs forever.
                OW::ow_entities = std::move(consumedLatestRawEntities);
                OW::ow_entities_registry=processRegistry;
            }
            if(OW::AcceptEntityRegistry(OW::ow_entities_registry))raw_entities = OW::ow_entities;
        }
        const DWORD processLoopTick = GetTickCount();
        if(!scanLatestWinsEnabled && consumedCompleteScan) {
            latestCompleteActorMembers.clear();completeActorMembershipKnown=true;
            cycleMemberPairs=raw_entities;
            for(const auto& pair:raw_entities)if(pair.first)latestCompleteActorMembers.insert(pair.first);
        }
        rawScanSeenComponents.clear();
        scheduledRawComponents.clear();
        if (rawScanSeenComponents.bucket_count() < raw_entities.size() * 2 + 16)
            rawScanSeenComponents.reserve(raw_entities.size() * 2 + 16);
        rawScanSeenComponents.insert(consumedActualMembers.begin(),consumedActualMembers.end());
        if (scheduledRawComponents.bucket_count() < raw_entities.size() * 2 + 16)
            scheduledRawComponents.reserve(raw_entities.size() * 2 + 16);
        for (const auto& rawPair : raw_entities) {
            if (rawPair.first != 0) {
                scheduledRawComponents.insert(rawPair.first);
            }
        }
        auto refreshDynamicScatter = [&]() {
            const DWORD dynNow = GetTickCount();
            if (!dynamicScatter || dynamicEntityCache.empty() ||
                (lastDynamicScatterTick && DWORD(dynNow - lastDynamicScatterTick) < 50))
                return;
            struct DynamicScatterItem {
                uint64_t address = 0;
                uint64_t poolPtr = 0;
                XMFLOAT3 pos{};
                DWORD poolPtrBytes = 0;
                DWORD posBytes = 0;
            };
            std::vector<DynamicScatterItem> dynItems;
            dynItems.reserve(dynamicEntityCache.size());
            for (const auto& [address, dynamic] : dynamicEntityCache) {
                if (!dynamic.valid || !dynamic.meshBase ||
                    (completeActorMembershipKnown && !scheduledRawComponents.contains(address)))
                    continue;
                dynItems.push_back(DynamicScatterItem{ address });
            }
            if (dynItems.empty())
                return;
            lastDynamicScatterTick = dynNow;
            size_t preparedCount = 0;
            for (auto& item : dynItems) {
                const auto& dynamic = dynamicEntityCache.at(item.address);
                if (mem.AddScatterReadRequest(dynamicScatter, item.address + offset::Entity_PoolPtr,
                        &item.poolPtr, sizeof(item.poolPtr), &item.poolPtrBytes) &&
                    mem.AddScatterReadRequest(dynamicScatter, dynamic.meshBase + dynamic.positionOffset,
                        &item.pos, sizeof(item.pos), &item.posBytes)) {
                    ++preparedCount;
                }
            }
            if (preparedCount > 0) {
                V2::Memory::DmaAdmissionController::ScopedContext dynScope(V2::Memory::DmaReadClass::Cold);
                if (mem.ExecuteReadScatter(dynamicScatter)) {
                    const DWORD completedTick = GetTickCount();
                    for (const auto& item : dynItems) {
                        auto it = dynamicEntityCache.find(item.address);
                        if (it == dynamicEntityCache.end())
                            continue;
                        auto& dynamic = it->second;
                        if (item.poolPtrBytes == sizeof(item.poolPtr) && (item.poolPtr & ~0x3Full) == 0) {
                            dynamic.valid = false;
                            dynamic.updateTick = 0;
                            continue;
                        }
                        if (item.poolPtrBytes == sizeof(item.poolPtr) &&
                            item.posBytes == sizeof(item.pos) &&
                            V2::WorldObjects::ValidPosition(item.pos)) {
                            dynamic.pos = item.pos;
                            dynamic.updateTick = completedTick;
                            dynamic.lastAttemptTick = completedTick;
                        }
                    }
                }
            }
        };
        auto buildDynamicSnapshot = [&]() {
            std::vector<OW::hpanddy> snapshot;
            const DWORD nowTick = GetTickCount();
            for (const auto& [address, dynamic] : dynamicEntityCache) {
                if (!dynamic.valid || nowTick - dynamic.updateTick > 200 ||
                    (completeActorMembershipKnown && !scheduledRawComponents.contains(address)))
                    continue;
                snapshot.push_back(worldObjectSnapshot(address, dynamic));
            }
            return snapshot;
        };
        scanMissHotReadComponents.clear();
        scanMissHotReadSucceededComponents.clear();
        resetRosterCycleFlags();
        // Maintain deadlines before any potentially slow read, including empty/unavailable scans.
        std::vector<OW::c_entity> maintainedEntities;
        publishRosterSnapshot(processLoopTick,0,maintainedEntities,&lifecycleStats);
#include "Game/EntityMaintenance/RegistryUnavailable.inl"
        const bool maintenanceChanged=maintainedEntities.size()!=previous_entities.size() ||
            std::any_of(maintainedEntities.begin(),maintainedEntities.end(),[&](const auto& value) {
                const auto old=std::find_if(previous_entities.begin(),previous_entities.end(),[&](const auto& previous){return previous.address==value.address;});
                return old!=previous_entities.end() && old->body_valid && !value.body_valid;
            });
        if(maintenanceChanged) {
            refreshDynamicScatter();
            size_t count=0;
            OW::TargetingDetail::TryPublishEntitySnapshots(std::move(maintainedEntities),buildDynamicSnapshot(),connectionEpoch,count,&processRegistry,processSceneGeneration);
            Diagnostics::SetEntityPipelineProcessStats(pipelineStats);
        }
        std::erase_if(raw_entities,[&](const auto& pair) {
            if(cycleDiscoveries.Find(pair.first,pair.second,processLoopTick))return false;
            return componentBaseCache.contains(pair.first) ||
                std::any_of(previous_entities.begin(),previous_entities.end(),[&](const auto& value){return value.address==pair.first;});
        });
        if(completeActorMembershipKnown)for(auto& [address,retired]:retiredActors)
            if(!latestCompleteActorMembers.contains(address))retired.absent=true;


        const DWORD softRefreshGapMs = OW::EntitySoftRefreshGapMs();
        const DWORD hardRescanGapMs = OW::EntityHardRescanGapMs();
        const DWORD scanMissGraceCount = OW::EntityScanMissGraceCount();
        if (consumedRawScanThisCycle &&
            hardRescanGapMs > 0 &&
            scanMissGraceCount > 0 &&
            !entityRoster.empty()) {
            scanMissHotReadComponents.reserve(entityRoster.size());
            scanMissHotReadSucceededComponents.reserve(entityRoster.size());
            for (auto& rosterPair : entityRoster) {
                RosterEntry& rosterEntry = *rosterPair.second;
                const OW::c_entity& rosterEntity = rosterEntry.entity;
                if (!rosterEntity.address || !rosterEntity.LinkParent)
                    continue;
                if (scheduledRawComponents.find(rosterEntity.address) != scheduledRawComponents.end())
                    continue;
                if (rosterEntry.lastScanSeenTick == 0) {
                    rosterEntry.lastScanSeenTick = rosterEntity.last_scan_seen_tick_ms != 0
                        ? rosterEntity.last_scan_seen_tick_ms
                        : rosterEntity.last_seen_tick_ms;
                }
                if (rosterEntry.lastHotReadTick == 0) {
                    rosterEntry.lastHotReadTick = rosterEntity.last_hot_read_tick_ms != 0
                        ? rosterEntity.last_hot_read_tick_ms
                        : rosterEntity.last_seen_tick_ms;
                }

                const DWORD scanGapMs = rosterEntry.lastScanSeenTick != 0
                    ? processLoopTick - rosterEntry.lastScanSeenTick
                    : hardRescanGapMs + 1;
                const DWORD estimatedScanMissCount = scanGapMs == 0
                    ? 1
                    : (scanGapMs + OW::kEntityScanIntervalMs - 1) / OW::kEntityScanIntervalMs;
                const bool aliveHotReadable =
                    rosterEntity.roster_state == OW::EntityRosterState::Fresh &&
                    rosterEntity.Alive &&
                    rosterEntity.PlayerHealth > 0.0f &&
                    hasRenderableAnchor(rosterEntity);
                if (!aliveHotReadable)
                    continue;

                if (scanGapMs <= hardRescanGapMs &&
                    estimatedScanMissCount <= scanMissGraceCount) {
                    if (scanGapMs >= softRefreshGapMs)
                        ++lifecycleStats.entityRecordScanMissSoftGapCount;
                    rosterEntry.consecutiveScanMissCount = estimatedScanMissCount;
                    rosterEntry.hotReadRetainedThisCycle = true;
                    raw_entities.emplace_back(rosterEntity.address, rosterEntity.LinkParent);
                    scheduledRawComponents.insert(rosterEntity.address);
                    scanMissHotReadComponents.insert(rosterEntity.address);
                    ++lifecycleStats.entityRecordScanMissGraceAppendCount;
                } else {
                    if (scanGapMs > hardRescanGapMs)
                        ++lifecycleStats.entityRecordScanMissHardGapCount;
                    ++lifecycleStats.entityRecordScanMissGraceDropCount;
                }
            }
        }

        // No entities available
        if (raw_entities.empty()) {
            SampleAcquisitionCamera();
            if (!dualThreadActive) {
                V2::Maps::Sample();
                sampleGameResolution();
                refreshAutoSensitivityCold(processLoopTick);
            } else if (lastColdWorkRosterSig != 0) {
                lastColdWorkRosterSig = 0;
                auto emptyRoster = std::make_shared<OW::EntityMaintenance::ColdActorWorkRoster>();
                emptyRoster->contextEpoch = connectionEpoch;
                emptyRoster->sceneGeneration = processSceneGeneration;
                emptyRoster->registryGeneration = processRegistry.generation;
                emptyRoster->profile = runtimeProfile;
                coldBridge.PublishWorkRoster(std::move(emptyRoster));
            }
            Diagnostics::EntityProcessStats stats{};
            Diagnostics::LocalEntityStats localStats{};
            std::vector<OW::c_entity> published_entities{};
            Diagnostics::RosterStats rosterStats =
                publishRosterSnapshot(GetTickCount(), 0, published_entities, &lifecycleStats);
            previousProcessedValidCount = 0;
            if (componentBaseCache.size() > 512)
            {

                componentBaseCache.clear();
                healthLayoutBackoffMap.clear();
                nativeHitboxLogSignatures.clear();
            }
            if (dynamicEntityCache.size() > 512) {
                lifecycleStats.dynamicCacheExpiredCount += dynamicEntityCache.size();

                dynamicEntityCache.clear();
            }
            const bool requestFastRescan =
                rosterStats.fresh > 0 || rosterStats.missing > 0 || rosterStats.dead > 0;
            if (!OW::ProcessConnection::IsConnected() ||
                OW::ProcessConnection::ConnectionEpoch() != connectionEpoch ||
                OW::offset::ActiveProfile() != runtimeProfile) {
                continue;
            }
            refreshDynamicScatter();
            size_t published_count = 0;
            {
                ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.publishMs);
                if (!OW::TargetingDetail::TryPublishEntitySnapshots(
                        std::move(published_entities),
                        buildDynamicSnapshot(),
                        connectionEpoch,
                        published_count,&processRegistry,processSceneGeneration)) {
                    continue;
                }
            }
            pipelineStats.rawCount = 0;
            pipelineStats.validatedCount = 0;
            pipelineStats.publishedCount = published_count;
            if (requestFastRescan) {
                const DWORD requestTick = GetTickCount();
                if (coldTopologyScanEnabled) {
                    requestTopologyRescan(requestTick);
                } else {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    OW::entity_fast_scan_until_tick =
                        requestTick + OW::kEntityFastRescanWindowMs;
                }
            }

            Diagnostics::SetEntityProcessStats(stats);
            Diagnostics::SetLocalEntityStats(localStats);
            Diagnostics::SetRosterStats(rosterStats);
            if (OW::PipelineDebugEnabled()) {
                const DWORD now = GetTickCount();
                const bool changed = lastLoggedRawCount != 0 || lastLoggedValidatedCount != 0;
                if (changed || now - lastProcessLogTick >= 1000) {
                    Diagnostics::Info("[PIPELINE] Stage 4 entity processing raw=0 validated=0.");
                    Diagnostics::Info("[PIPELINE] Stage 4 roster fresh=%zu dead=%zu missing=%zu expired=%zu hero_change=%zu.",
                        rosterStats.fresh,
                        rosterStats.dead,
                        rosterStats.missing,
                        rosterStats.expired,
                        rosterStats.heroChanged);
                    lastLoggedRawCount = 0;
                    lastLoggedValidatedCount = 0;
                    lastProcessLogTick = now;
                }
            }
            recordEntityCycle();
            finalizePipelineProcessStats(pipelineStats, pipelineDmaStart, pipelineCycleStartedAt);
            if (!dualThreadActive && !OW::IsDualThreadColdSplitEnabled()) {
                StepAcquisitionDiscovery();
            } else {
                coldBridge.NotifyWake();
            }
            continue;
        }
        if (componentBaseCache.size() > 512) {

            componentBaseCache.clear();
            healthLayoutBackoffMap.clear();
            nativeHitboxLogSignatures.clear();
        }
        if (dynamicEntityCache.size() > 512) {

            dynamicEntityCache.clear();
        }

        {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.prefetchMs);
            prefetchKnownEntityHotPages(raw_entities, processLoopTick);
        }

        std::vector<OW::c_entity> tmp_entities{};
        std::vector<OW::hpanddy> hpdy_entities{};
        OW::c_entity lastentity{};
        Diagnostics::EntityProcessStats processStats{};
        processStats.raw = raw_entities.size();
        pipelineStats.rawCount = raw_entities.size();
        Diagnostics::LocalEntityStats localStats{};
        size_t teamNameRefreshBudget =
            static_cast<size_t>(teamNameRefreshBudgetPerCycle);
        size_t skillRefreshBudget =
            static_cast<size_t>(skillRefreshBudgetPerCycle);
        const auto skillObservationNeeds = OW::HeroSkillObservationNeeds();
        size_t skeletonRefreshBudget =
            static_cast<size_t>(skeletonRefreshBudgetPerCycle);
        size_t entityLoopStart = raw_entities.empty() ? 0 : maintenanceCursor % raw_entities.size();
        for(size_t offset=0;offset<raw_entities.size();++offset) {
            const size_t index=(entityLoopStart+offset)%raw_entities.size();
            const auto [address,link]=raw_entities[index];
            const auto cache=componentBaseCache.find(address);
            const bool newActor=(cache==componentBaseCache.end() || cache->second->linkParent!=link) &&
                !dynamicEntityCache.contains(address);
            const auto retry=discoveryAttemptTicks.find(address);
            if(newActor && (retry==discoveryAttemptTicks.end() || processLoopTick-retry->second>=250)) {
                entityLoopStart=index;discoveryAttemptTicks[address]=processLoopTick;break;
            }
        }
        std::unordered_map<BaseDecryptCycleKey, size_t, BaseDecryptCycleKeyHash>
            baseDecryptCycleKeyCounts{};
        baseDecryptCycleKeyCounts.reserve(raw_entities.size() * 16 + 16);
        auto consumeCycleBudget = [](size_t& budget) {
            if (budget == 0)
                return false;
            --budget;
            return true;
        };
        size_t heroChangedThisCycle = 0;
        bool sampledBoneCandidateHasAngle = false;
        const bool detailedProcessLog = OW::PipelineDebugEnabled() &&
            (lastProcessLogTick == 0 || processLoopTick - lastProcessLogTick >= 1000);
        const OW::Vector3 cameraLocation = OW::SnapshotCameraPosition();
        OW::c_entity localCycleSnapshot = OW::SnapshotLocalEntity();
        const auto toCentimeters = [](float value) -> int {
            return std::isfinite(value) ? static_cast<int>(value * 100.0f) : 0;
        };
        localStats.cameraXCm = std::isfinite(cameraLocation.X) ? static_cast<int>(cameraLocation.X * 100.0f) : 0;
        localStats.cameraYCm = std::isfinite(cameraLocation.Y) ? static_cast<int>(cameraLocation.Y * 100.0f) : 0;
        localStats.cameraZCm = std::isfinite(cameraLocation.Z) ? static_cast<int>(cameraLocation.Z * 100.0f) : 0;

        constexpr uint64_t kScatterPageMask = ~0xFFFull;
        hotScatterPages.clear();
        if (hotScatterPages.bucket_count() < raw_entities.size() * 4)
            hotScatterPages.reserve(raw_entities.size() * 4);
#include "Game/EntityMaintenance/HotRead.inl"

        const auto objectSettings=V2::HeroSettings::Snapshot();
        const auto& worldSettings=objectSettings->display.world;
        const bool skillProjectileObservations=OW::HeroSkillNeedsProjectileObservations(localCycleSnapshot.HeroID);
        auto readObjectRange=[&](uint64_t address,void* destination,size_t bytes) {
            return SDK->read_range(address,destination,bytes);
        };
        auto refreshWorldObject=[&](uint64_t parent,DynamicEntityCache& cached,
                                    const OW::EntityHeaderSnapshot* header) {
            const auto now=GetTickCount();
            if(!cached.lastAttemptTick || DWORD(now-cached.lastAttemptTick)>=OW::kEntityProcessIntervalMs) {
                cached.lastAttemptTick=now;
                XMFLOAT3 position{};
                uint64_t component=0;uint32_t positionOffset=0;
                const auto& profile=offset::Active();
                const bool positionRead=V2::WorldObjects::ResolvePosition(
                    V2::WorldObjects::PositionPaths(profile.typeItemTransform,profile.typeItemTransformAlt),
                    [&](uint32_t type){return OW::DecryptComponent(parent,type,header,true);},
                    readObjectRange,position,component,positionOffset);
                if(component!=cached.meshBase || positionOffset!=cached.positionOffset) {
                    cached.updateTick=0;cached.statusTick=0;cached.statusAttemptTick=0;
                    cached.teamKnown=false;cached.healthKnown=false;
                }
                cached.meshBase=component;
                cached.positionOffset=positionOffset;
                if(positionRead){cached.pos=position;cached.updateTick=GetTickCount();}
            }
            const bool skillProjectile=skillProjectileObservations && OW::ProjectileThreat::Supported(cached.entityId);
            const DWORD statusInterval=skillProjectile ? 25 : 100;
            if(cached.statusAttemptTick && DWORD(now-cached.statusAttemptTick)<statusInterval)return;
            cached.statusAttemptTick=now;
            cached.teamKnown=false;cached.healthKnown=false;cached.statusTick=0;
            const int index=V2::WorldObjects::ObjectIndex(cached.entityId);
            if(index<0 || V2::WorldObjects::kObjects[index].group==V2::WorldObjects::Group::Health)return;
            const auto& profile=offset::Active();
            if(worldSettings.hideTeam || skillProjectile) {
                const auto base=OW::DecryptComponent(parent,profile.typeTeam,header,true);
                uint32_t flags=0;
                if(base && readObjectRange(base+offset::Team_FlagsOffset,&flags,sizeof(flags))) {
                    cached.teamKey=offset::TeamComparisonKeyFromFlags(flags);
                    cached.teamKnown=OW::EntityRosterPolicy::ValidTeamKey(cached.teamKey);
                }
            }
            if(worldSettings.health || worldSettings.healthText) {
                const auto base=OW::DecryptComponent(parent,profile.typeHealth,header,true);
                OW::health_fields_t raw{};OW::HealthPayloadSummary health{};
                if(base && readHealthFields(base,raw) && OW::TryParseHealthPayload(raw,health) && health.total_max>0) {
                    cached.health=health.total;cached.healthMax=health.total_max;cached.healthKnown=true;
                }
            }
            if(cached.teamKnown || cached.healthKnown)cached.statusTick=GetTickCount();
        };

#include "Game/EntityMaintenance/FailureSample.inl"
#include "Game/EntityMaintenance/HealthCacheRecovery.inl"

        auto recordNameUnknownSample = [&](const OW::c_entity& unknownEntity,
                                           uint64_t componentParent,
                                           uint64_t linkParent,
                                           const std::string& resolvedName) {
            if (processStats.sampleNameUnknownComponentParent)
                return;
            const auto scanHeroIdCandidate = [](uint64_t heroBase, uint64_t& candidate, int& offset) {
                candidate = 0;
                offset = -1;
                if (!heroBase)
                    return;
                std::array<uint64_t, 0x100> qwords{};
                if (!SDK->read_range(heroBase, qwords.data(), qwords.size() * sizeof(uint64_t)))
                    return;
                for (size_t qwordIndex = 0; qwordIndex < qwords.size(); ++qwordIndex) {
                    const uint64_t value = qwords[qwordIndex];
                    if (OW::GameData::HasHeroIdPrefix(value)) {
                        candidate = value;
                        offset = static_cast<int>(qwordIndex * sizeof(uint64_t));
                        return;
                    }
                }
            };
            auto readHeroId = [](uint64_t heroBase) -> uint64_t {
                if (!heroBase)
                    return 0;
                OW::hero_compo_t heroCompo{};
                if (!SDK->read_range(heroBase, &heroCompo, sizeof(heroCompo)))
                    return 0;
                return heroCompo.heroid;
            };
            uint64_t linkHeroCandidate = 0;
            int linkHeroCandidateOffset = -1;
            scanHeroIdCandidate(unknownEntity.HeroBase, linkHeroCandidate, linkHeroCandidateOffset);
            const uint64_t componentHeroBase =
                OW::DecryptComponent(componentParent, OW::offset::Active().typeHeroId);
            const uint64_t componentHeroId = readHeroId(componentHeroBase);
            uint64_t componentHeroCandidate = 0;
            int componentHeroCandidateOffset = -1;
            scanHeroIdCandidate(componentHeroBase, componentHeroCandidate, componentHeroCandidateOffset);

            processStats.sampleNameUnknownComponentParent = componentParent;
            processStats.sampleNameUnknownLinkParent = linkParent;
            processStats.sampleNameUnknownComponentMatchId = unknownEntity.match_id;
            processStats.sampleNameUnknownLinkMatchId = linkParent
                ? SDK->RPM<uint32_t>(linkParent + offset::Entity_MatchId)
                : 0;
            processStats.sampleNameUnknownHeroBase = unknownEntity.HeroBase;
            processStats.sampleNameUnknownHeroId = unknownEntity.HeroID;
            processStats.sampleNameUnknownHeroIdCandidate = linkHeroCandidate;
            processStats.sampleNameUnknownHeroIdCandidateOffset = linkHeroCandidateOffset;
            processStats.sampleNameUnknownComponentHeroBase = componentHeroBase;
            processStats.sampleNameUnknownComponentHeroId = componentHeroId;
            processStats.sampleNameUnknownComponentHeroIdCandidate = componentHeroCandidate;
            processStats.sampleNameUnknownComponentHeroIdCandidateOffset = componentHeroCandidateOffset;
            processStats.sampleNameUnknownLinkBase = unknownEntity.LinkBase;
            processStats.sampleNameUnknownSkillBase = unknownEntity.SkillBase;
            processStats.sampleNameUnknownTeamBase = unknownEntity.TeamBase;
            processStats.sampleNameUnknownBoneBase = unknownEntity.BoneBase;
            processStats.sampleNameUnknownKind = resolvedName.rfind("Hero_", 0) == 0 ? 2 : 1;
        };

        // Also log entity MatchIds for cross-reference on first detailed cycle
        static bool matchIdLogEnabled = true;

        previousEntityByAddress.clear();
        previousEntityByRosterKey.clear();
        {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.previousIndexMs);
            if (previousEntityByAddress.bucket_count() < previous_entities.size())
                previousEntityByAddress.reserve(previous_entities.size());
            if (previousEntityByRosterKey.bucket_count() < previous_entities.size())
                previousEntityByRosterKey.reserve(previous_entities.size());
            for (const OW::c_entity& previous : previous_entities) {
                if (previous.address)
                    previousEntityByAddress.emplace(previous.address, &previous);
                if (previous.roster_key)
                    previousEntityByRosterKey.emplace(previous.roster_key, &previous);
            }
        }

        hotFieldBatchIndex.clear();
        // Grow before submitting any pointers to scatter. Unused slots retain
        // their buffers, while the active span excludes all previous samples.
        if(hotFieldBatchStorage.size()<raw_entities.size())hotFieldBatchStorage.resize(raw_entities.size());
        size_t hotFieldBatchCount=0;
        hotFieldBatchIndex.reserve(raw_entities.size());
        bool hotFramePublished=false;
        OW::Config::ScopedConfigRead configRead;
        OW::SkeletonBoneMask neededBones=OW::kSkeletonBoneHead|OW::kSkeletonBoneNeck|OW::kSkeletonBoneChest;
        if(OW::Config::View_autobone())neededBones|=OW::Config::View_aimbotBoneMask();
        if(OW::Config::View_triggerbot())neededBones|=OW::Config::View_triggerbotBoneMask();
        OW::Config::HeroSkillSettings meleeSettings;
        if (OW::Config::TryGetHeroSkillSettings(localCycleSnapshot.HeroID, "auto-melee", meleeSettings) &&
            meleeSettings.enabled)
            neededBones |= OW::kSkeletonBoneAllMask;
        if(OW::Config::IsFlick2ndBehavior(OW::Config::View_aimBehavior()))
            neededBones|=OW::kSkeletonBoneShoulders|OW::kSkeletonBonePelvis;
        const auto& heroSlots=OW::Config::Read_heroAimPresets();
        if(const auto slots=heroSlots.find(localCycleSnapshot.HeroID);slots!=heroSlots.end())
            for(const auto& slot:slots->second)if(slot.present && slot.enabled) {
                if(slot.preset.autoBone)neededBones|=slot.preset.aimBoneMask;
                if(OW::Config::IsFlick2ndBehavior(slot.preset.aimBehavior))neededBones|=OW::kSkeletonBoneShoulders|OW::kSkeletonBonePelvis;
            }
        const auto& heroTriggerSlots=OW::Config::Read_heroTriggerPresets();
        if(const auto slots=heroTriggerSlots.find(localCycleSnapshot.HeroID);slots!=heroTriggerSlots.end())
            for(const auto& slot:slots->second)if(slot.present && slot.enabled)
                neededBones|=slot.preset.trigger.boneMask;

        // Dynamically determine whether any active feature requires ally skeleton/hitbox geometry.
        bool needAllyGeometry = false;
        {
            const auto visualSettings = V2::HeroSettings::Snapshot();
            if (visualSettings && visualSettings->display.allies &&
                (OW::Config::draw_skel || OW::Config::draw_hitbox ||
                 visualSettings->display.hitboxContour || visualSettings->display.hitboxFill)) {
                needAllyGeometry = true;
            }
            if (!needAllyGeometry) {
                const int globalTeam = OW::Config::View_aimbotTeam();
                const auto globalRoleMode = OW::ClampRoleUtilityMode(OW::Config::aimRoleUtilityMode);
                if (globalTeam == 1 || globalTeam == 2 ||
                    globalRoleMode == OW::RoleUtilityMode::SmartAna) {
                    needAllyGeometry = true;
                }
            }
            const auto slotNeedsAllies = [](const OW::Config::HeroSlotPreset& slot) -> bool {
                if (!slot.present || !slot.enabled)
                    return false;
                if (slot.preset.targetTeam == 1 || slot.preset.targetTeam == 2)
                    return true;
                if (slot.preset.allyKey != OW::Labels::kAimActivationKeyNoneIndex)
                    return true;
                if (OW::ClampRoleUtilityMode(slot.preset.roleUtilityMode) == OW::RoleUtilityMode::SmartAna)
                    return true;
                return false;
            };
            auto checkHeroStoreNeedsAllies = [&](const auto& store, uint64_t heroKey) -> bool {
                const auto slots = store.find(heroKey);
                if (slots == store.end())
                    return false;
                for (const auto& slot : slots->second) {
                    if (slotNeedsAllies(slot))
                        return true;
                }
                return false;
            };
            if (!needAllyGeometry) {
                needAllyGeometry =
                    checkHeroStoreNeedsAllies(heroSlots, localCycleSnapshot.HeroID) ||
                    (localCycleSnapshot.HeroID != 0 && checkHeroStoreNeedsAllies(heroSlots, 0)) ||
                    checkHeroStoreNeedsAllies(heroTriggerSlots, localCycleSnapshot.HeroID) ||
                    (localCycleSnapshot.HeroID != 0 && checkHeroStoreNeedsAllies(heroTriggerSlots, 0));
            }
            if (!needAllyGeometry && localCycleSnapshot.HeroID != 0) {
                for (const auto& def : OW::AllHeroSkillDefinitions()) {
                    if (!OW::IsHeroSkillDefinitionActiveForRuntime(def, localCycleSnapshot.HeroID))
                        continue;
                    const bool allySkill =
                        OW::HasHeroSkillControl(def, OW::HeroSkillControls::AllyHealthThreshold) ||
                        def.automation == OW::SkillAutomation::MercyBeam ||
                        def.automation == OW::SkillAutomation::LucioSong;
                    if (!allySkill)
                        continue;
                    if (OW::Config::GetHeroSkillSettings(
                            localCycleSnapshot.HeroID, def.skillId, def.defaultSettings).enabled) {
                        needAllyGeometry = true;
                        break;
                    }
                }
            }
        }
        const bool localTeamConfirmedForSkip =
            localCycleSnapshot.address != 0 &&
            localCycleSnapshot.team_known &&
            !OW::c_entity::IsDeathmatchTeamKey(localCycleSnapshot.team_key);

        const auto& activeOffsetsForHotBatch = offset::Active();
        const auto prepareSkeletonScatter=[&](VMMDLL_SCATTER_HANDLE scatter,uint64_t at,void* dst,size_t bytes,DWORD* actual) {
            ++pipelineStats.hotScatterRequestedCount;
            ++pipelineStats.hotScatterBatchRequests;
            const bool prepared=mem.AddScatterReadRequest(scatter,at,dst,bytes,actual);
            recordHotScatterPrepare(at,bytes,prepared);
            return prepared;
        };
        const auto extraRequest=[&](HotFieldBatchItem& item,uint64_t at,void* data,size_t size,DWORD& bytes) {
            if(!size)return true;
            ++pipelineStats.hotScatterRequestedCount;
            const bool ok=mem.AddScatterReadRequest(hotFieldScatter,at,data,size,&bytes);
            recordHotScatterPrepare(at,size,ok);
            item.extraReads.push_back({&bytes,size,ok});
            return ok;
        };

        // Skip hot scatter and unbatched reads for non-seated foreign-world clones (e.g. 6v6
        // killcam/replay) that collide on participant_key or match_id with a live in-table seat.
        auto isBlockedLiveDuplicateClone = [&](uint64_t componentParent, uint64_t linkParent,
                                               uint64_t participantKey, std::string_view participantLabel,
                                               uint32_t matchId) -> bool {
            if (!componentParent)
                return false;
            bool duplicateLiveFound = false;
            for (const auto& [rKey, rEntry] : entityRoster) {
                (void)rKey;
                if (!rEntry)
                    continue;
                const auto& seated = rEntry->entity;
                if (seated.address == componentParent)
                    return false;
                if (!seated.address || seated.roster_state != OW::EntityRosterState::Fresh || !seated.Alive)
                    continue;
                if (seated.LinkParent == linkParent)
                    continue;
                const bool sameParticipant = participantKey != 0 && seated.participant_key == participantKey &&
                    (participantLabel.empty() || rEntry->participantLabel.empty() ||
                     rEntry->participantLabel == participantLabel);
                const bool sameMatch = matchId != 0 && seated.match_id == matchId &&
                    (participantKey == 0 || seated.participant_key == 0 ||
                     seated.participant_key == participantKey);
                if ((sameParticipant || sameMatch) &&
                    (!completeActorMembershipKnown || latestCompleteActorMembers.contains(seated.address))) {
                    duplicateLiveFound = true;
                }
            }
            return duplicateLiveFound;
        };

        const uint64_t dmaWaitBeforeUs = mem.SnapshotAdmissionStats().totalWaitUs;
        {
            V2::Memory::DmaAdmissionController::ScopedContext hotPrepDmaScope(V2::Memory::DmaReadClass::Hot);
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.hotScatterPrepareMs);
            for (const auto& [componentParent, linkParent] : raw_entities) {
                if (!OW::RuntimeWorkersRunning() || !OW::ProcessConnection::IsConnected())
                    break;
                if (!hotFieldScatter || !componentParent || !linkParent)
                    continue;
                if (hotFieldBatchIndex.find(componentParent) != hotFieldBatchIndex.end())
                    continue;

                const auto dynamicCacheIt = dynamicEntityCache.find(componentParent);
                if (dynamicCacheIt != dynamicEntityCache.end() &&
                    dynamicCacheIt->second.valid &&
                    dynamicCacheIt->second.linkParent == linkParent) {
                    continue;
                }

                const auto cacheIt = componentBaseCache.find(componentParent);
                if (cacheIt == componentBaseCache.end())
                    continue;
                ComponentBaseCache& cached = *cacheIt->second;
                if (cached.linkParent != linkParent ||
                    cached.baseUpdateTick == 0 ||
                    !cached.health) {
                    continue;
                }
                if (isHealthLayoutBackedOff(cached, componentParent,
                        cached.matchIdValid ? cached.matchId : 0,
                        connectionEpoch, processSceneGeneration, processLoopTick)) {
                    invalidateBackedOffActorHealth(*cacheIt->second);
                    continue;
                }
                if (isBlockedLiveDuplicateClone(
                        componentParent,
                        linkParent,
                        cacheIt->second->participantKey,
                        cacheIt->second->participantLabel,
                        cached.matchIdValid ? cached.matchId : 0)) {
                    continue;
                }

                // Recovery needs a complete current life sample, even if the old cache is not due yet.
                const bool recoveringBody = OW::HotLifeTransition::NeedsCurrentLifeRead(cacheIt->second->entity);
                // Scheduled component renewal must not stop identity-checked hot samples while it waits for its turn.
                const bool refreshHealth =
                    recoveringBody || !cached.healthValid ||
                    processLoopTick - cached.healthUpdateTick >= OW::kEntityHealthIntervalMs;
                const bool refreshHero =
                    cached.hero &&
                    (recoveringBody || !cached.heroValid ||
                     cached.heroUpdateTick == 0 ||
                     processLoopTick - cached.heroUpdateTick >= OW::kEntityHeroIntervalMs);
                const bool scatterVisibility =
                    activeOffsetsForHotBatch.VisibilityValueOffset != 0 &&
                    cached.visibility != 0 &&
                    (hotVisibilityEveryCycle || cached.visibilitySample.Due(processLoopTick));
                const uint64_t visibilityValueAddress = scatterVisibility
                    ? cached.visibility + activeOffsetsForHotBatch.VisibilityValueOffset
                    : 0;

                const size_t itemIndex = hotFieldBatchCount++;
                HotFieldBatchItem& item = hotFieldBatchStorage[itemIndex];
                item.Reset();
                item.componentParent = componentParent;
                item.linkParent = linkParent;
                if(!extraRequest(item,componentParent+offset::Entity_MatchId,
                    &item.observedMatchId,sizeof(item.observedMatchId),item.matchIdBytes)) {
                    continue;
                }
                if (!prepareHotFields(
                        hotFieldScatter,
                        item.reads,
                        cached.velocity,
                        cached.velocity != 0,
                        cached.health,
                        refreshHealth,
                        cached.hero,
                        refreshHero,
                        visibilityValueAddress,
                        scatterVisibility)) {
                    continue;
                }
                item.rotationLeaf = cached.rotationLeaf;
                if(cached.rotation) {
                    item.rotationGuard.beforePrepared=prepareSkeletonScatter(hotFieldScatter,
                        OW::Skeleton::AddressOffset(cached.rotation,offset::RotationBase_Sub1),
                        &item.rotationGuard.before,sizeof(item.rotationGuard.before),&item.rotationGuard.beforeBytes);
                }
                if (cached.rotationLeaf) {
                    item.rotationRequested = extraRequest(item,
                        cached.rotationLeaf + offset::RotationBase_Sub2,
                        &item.rotation,
                        sizeof(item.rotation),
                        item.rotationBytes);
                }
                if(cached.angle)extraRequest(item,cached.angle+OW::PlayerControllerViewDirectionOffset(),
                    &item.viewDirection,sizeof(item.viewDirection),item.viewDirectionBytes);
                const bool isLocalActor = (cached.angle != 0) ||
                    (localCycleSnapshot.address != 0 && componentParent == localCycleSnapshot.address);
                const bool isConfirmedAlly = !isLocalActor &&
                    localTeamConfirmedForSkip &&
                    cached.matchIdValid &&
                    cached.confirmedTeam.ConfirmIdentity(linkParent, cached.matchId) &&
                    !OW::c_entity::IsDeathmatchTeamKey(cached.confirmedTeam.key) &&
                    cached.confirmedTeam.key == localCycleSnapshot.team_key;
                item.geometrySkipped = isLocalActor || (isConfirmedAlly && !needAllyGeometry);

                if (!item.geometrySkipped) {
                    const auto expectedSkeletonIdentity = cached.ExpectedSkeletonIdentity(
                        cacheIt->second->entity, connectionEpoch, processSceneGeneration);
                    item.skeletonPrepared = cached.skeletonCache.valid &&
                        cached.skeletonCache.identity == expectedSkeletonIdentity;
                    item.skeletonRevision = cached.skeletonCache.revision;
                    if (!item.skeletonPrepared) {
                        cached.cachedSkeletonValid = false;
                        cached.skeletonCache.valid=false;
                    }
                    const auto& skeleton=cached.skeletonCache;
                    const bool nativeGeometry=NativeHitboxRuntimeEnabled() && offset::UsesNativeModelGeometry() && item.skeletonPrepared;
                    if(nativeGeometry && !cached.nativeHitboxLayout.Matches(cached.velocity,skeleton.revision)) {
                        ++pipelineStats.hotGeometryLayoutLoads;
                        OW::NativeHitboxes::LoadLayout(cached.nativeHitboxLayout,cached.velocity,skeleton.revision,skeleton.boneCount,
                            [&](uint64_t at,void* data,size_t size) {
                                ++pipelineStats.hotGeometryLayoutReads;pipelineStats.hotGeometryLayoutBytes+=size;
                                const bool ok=mem.ReadFreshExact(at,data,size);
                                if(!ok)++pipelineStats.hotGeometryLayoutFailures;
                                return ok;
                            }, processLoopTick);
                    }
                    if(item.skeletonPrepared && skeleton.bonesBase) {
                        std::array<int,19> indices{}; size_t count=0;
                        for(size_t slot=0;slot<18;++slot) {
                            if(skeleton.mappedIndices[slot]<0 || (!OW::Config::draw_skel && slot>=3 &&
                                !OW::SkeletonBoneMaskIncludesRenderSlot(neededBones,slot)))continue;
                            item.boneRequested[slot]=true;indices[count++]=skeleton.mappedIndices[slot];
                            item.guardedBoneIndices.push_back(skeleton.mappedIndices[slot]);
                        }
                        if(skeleton.hasBotChest && skeleton.botChestMappedIndex>=0) {
                            item.botChestRequested=true;indices[count++]=skeleton.botChestMappedIndex;
                            item.guardedBoneIndices.push_back(skeleton.botChestMappedIndex);
                        }
                        std::sort(indices.begin(),indices.begin()+count);
                        if(nativeGeometry && cached.nativeHitboxLayout.Matches(cached.velocity,skeleton.revision)) {
                            item.sharedGeometryPoses=item.geometryPoses.Build(std::span(indices.data(),count),
                                cached.nativeHitboxLayout.boneIndices,skeleton.boneCount,skeleton.bonesBase);
                        }
                        if(item.sharedGeometryPoses) {
                            for(auto& range:item.geometryPoses.ranges)
                                range.prepared=extraRequest(item,skeleton.bonesBase+uint64_t(range.first)*48,
                                    item.geometryPoses.data.data()+range.offset,range.size,range.bytes);
                            for(const auto index:cached.nativeHitboxLayout.boneIndices)
                                item.guardedBoneIndices.push_back(index);
                            // Translation views are completed only after ExecuteReadScatter.
                            for(size_t n=0;n<count;++n)item.boneRanges[item.boneRangeCount++]={indices[n],indices[n],0,12,0,false};
                            pipelineStats.hotGeometryPoseBytes+=item.geometryPoses.data.size();
                            pipelineStats.hotGeometryPoseRanges+=item.geometryPoses.ranges.size();
                            pipelineStats.hotGeometryFullPoseBytes+=size_t(skeleton.boneCount)*48;
                        } else {
                        size_t packedOffset=0;
                        for(size_t begin=0;begin<count;) {
                            size_t end=begin+1;
                            while(end<count && indices[end]<=indices[end-1]+2)++end;
                            auto& range=item.boneRanges[item.boneRangeCount++];
                            range.first=indices[begin];range.last=indices[end-1];range.offset=packedOffset;
                            range.size=size_t(range.last-range.first)*0x30+sizeof(XMFLOAT3);
                            range.prepared=extraRequest(item,skeleton.bonesBase+0x20+uint64_t(range.first)*0x30,
                                item.boneData.data()+packedOffset,range.size,range.bytes);
                            packedOffset+=range.size;begin=end;
                        }
                        }
                    }
                    if(nativeGeometry) {
                        auto& capture=item.nativeHitboxes;
                        const bool rereadShapes = !cached.nativeHitboxLayout.ShapesCacheFresh(
                            processLoopTick, nativeHitboxShapeCacheMs);
                        capture.Reset(cached.nativeHitboxLayout, rereadShapes);
                        if(capture.prepared) {
                            const auto request=[&](uint64_t at,void* data,size_t size,DWORD& bytes) {
                                if(!extraRequest(item,at,data,size,bytes))capture.prepared=false;
                            };
                            request(cached.velocity+0xC8,&capture.observedRoot,8,capture.rootBytes);
                            request(capture.layout.root,capture.observedHeader.data(),48,capture.headerBytes);
                            if (!capture.usedCachedShapes) {
                                request(capture.layout.spheres,capture.spheres.data(),capture.spheres.size(),capture.sphereBytes);
                                request(capture.layout.capsules,capture.capsules.data(),capture.capsules.size(),capture.capsuleBytes);
                                pipelineStats.hotGeometryShapeBytes+=capture.spheres.size()+capture.capsules.size();
                            }
                        }
                    } else if(item.skeletonPrepared && ModelHitboxRuntimeEnabled() && OW::ModelShapes::Supported(cached.heroId) &&
                       skeleton.valid && skeleton.shapeModelIndex>=0 && skeleton.shapeMaxIndex>=0 && skeleton.shapeMaxIndex<skeleton.boneCount) {
                        item.shapeBoneData.resize(size_t(skeleton.shapeMaxIndex+1)*0x30);
                        if(!extraRequest(item,skeleton.bonesBase,item.shapeBoneData.data(),
                            item.shapeBoneData.size(),item.shapeBoneBytes))item.shapeBoneData.clear();
                        else for(const auto mapped:skeleton.shapeMapped)if(mapped>=0)item.guardedBoneIndices.push_back(mapped);
                    }
                    if(item.skeletonPrepared) {
                        item.skeletonBefore.Queue(skeleton.layout,skeleton.identity,
                            skeleton.heroId==OW::eHero::HERO_DVA,item.guardedBoneIndices,
                            [&](uint64_t at,void* dst,size_t bytes,DWORD* actual) {
                                return prepareSkeletonScatter(hotFieldScatter,at,dst,bytes,actual);
                            });
                    }
                }
                item.prepared=true;
                hotFieldBatchIndex.emplace(componentParent, itemIndex);
            }
            pipelineStats.hotScatterBatchItems = hotFieldBatchCount;
            for (const HotFieldBatchItem& item : std::span(hotFieldBatchStorage.data(),hotFieldBatchCount))
                pipelineStats.hotScatterBatchRequests +=
                    countHotFieldRequests(item.reads) + item.extraReads.size();
        }
        const auto hotFieldBatchItems=std::span(hotFieldBatchStorage.data(),hotFieldBatchCount);

#include "Game/EntityMaintenance/PreviousSample.inl"
#include "Game/EntityMaintenance/ObservedDeath.inl"

        auto publishHotActors=[&]() {
        rosterByAddress.clear();
        if (rosterByAddress.bucket_count() < entityRoster.size() * 2 + 16)
            rosterByAddress.reserve(entityRoster.size() * 2 + 16);
        for (const auto& [rosterKey, rosterPtr] : entityRoster) {
            if (rosterPtr && rosterPtr->entity.address)
                rosterByAddress[rosterPtr->entity.address] = rosterPtr.get();
        }
        const bool wantBattleTag = BattleTagRuntimeEnabled();
        size_t hotUpdated=0;
        for(auto& item:hotFieldBatchItems) {
            const auto rejectHot=[&](uint64_t reason) {
                RuntimeTrace::Emit(RuntimeTrace::EntityReject,item.componentParent,item.readStartedTick,item.readCompletedTick,reason);
            };
            if(!item.prepared || !item.reads.scatterOk){rejectHot(3);continue;}
            if(!OW::PresentationTiming::ObservationWindowFresh32(item.readStartedTick,item.readCompletedTick,GetTickCount())) {
                RuntimeTrace::Emit(RuntimeTrace::EntityReject,item.componentParent,item.readStartedTick,item.readCompletedTick,1);continue;
            }
            auto cachedIt=componentBaseCache.find(item.componentParent);
            if(cachedIt==componentBaseCache.end() || cachedIt->second->linkParent!=item.linkParent){rejectHot(5);continue;}
            auto& cached=*cachedIt->second;
            if(item.matchIdBytes!=sizeof(item.observedMatchId)){rejectHot(6);continue;}
            if(cached.matchIdValid && cached.matchId!=item.observedMatchId) {
                OW::RevokeEntityBodyObservation(cached.entity.address,cached.entity.actor_generation,cached.entity.body_authority_revision);
                cached.entity.body_valid=false;
                cached.entity.team_known=false;
                componentBaseCache.erase(cachedIt);rejectHot(7);continue;
            }
            auto rosterLookup = rosterByAddress.find(item.componentParent);
            if (rosterLookup == rosterByAddress.end() ||
                rosterLookup->second->entity.LinkParent != item.linkParent) {
                rejectHot(8);
                continue;
            }
            auto& entry = *rosterLookup->second;
            const auto* discovery=cycleDiscoveries.Find(entry.entity.address,entry.entity.LinkParent,GetTickCount());
            if(!discovery || item.observedMatchId!=entry.entity.match_id ||
                discovery->match!=entry.entity.match_id || discovery->hero!=entry.entity.HeroID ||
                entry.entity.body_absence_revision!=OW::EntityBodyAbsenceRevision(entry.entity.address) ||
                (completeActorMembershipKnown && std::find(cycleMemberPairs.begin(),cycleMemberPairs.end(),
                    std::make_pair(entry.entity.address,entry.entity.LinkParent))==cycleMemberPairs.end())) {
                entry.entity.body_valid=false;rejectHot(14);continue;
            }
            OW::c_entity next=entry.entity;
            const bool isLocalHotEntry = (entry.angle != 0 || entry.entity.AngleBase != 0 ||
                (localCycleSnapshot.address != 0 && entry.entity.address == localCycleSnapshot.address));
            if (entry.participantIdentityValid && !isLocalHotEntry) {
                if (wantBattleTag) {
                    if (next.battletag != entry.participantLabel) {
                        next.battletag = entry.participantLabel;
                        entry.entity.battletag = entry.participantLabel;
                    }
                } else if (!next.battletag.empty()) {
                    next.battletag.clear();
                    entry.entity.battletag.clear();
                }
            }
            cached.ApplyBases(next);
            if(item.reads.DeathRead() && item.reads.health.death==1) {
                item.applied=commitObservedDeath(entry,next,*discovery,item.bodyObservation,item.readStartedTick);
                if(item.applied)++hotUpdated;
                continue;
            }
#include "Game/EntityMaintenance/HotHealthApply.inl"
            if (item.reads.healthRequested) {
                clearHealthLayoutBackoff(cached, item.componentParent, next.match_id,
                    connectionEpoch, processSceneGeneration);
            }
            if(!item.reads.VelocityRead()){rejectHot(4);continue;}
            // A current same-lifetime Missing recovery stays hot; deaths and identity changes do not.
            if(OW::HotLifeTransition::RequiresFullReconciliation(entry.entity,next,
                item.reads.healthRequested && item.reads.HealthRead(),item.bodyObservation,
                connectionEpoch,processSceneGeneration,GetTickCount(),
                item.reads.HeroRead(),item.reads.hero.heroid,item.reads.heroRequested)) {
                if (item.reads.HeroRead() && item.reads.hero.heroid != 0 &&
                    item.reads.hero.heroid != next.HeroID) {
                    RequestDiscoveryLinkProbe(next.LinkParent);
                }
                const float identityChange[] = {float(item.reads.hero.heroid & 0xFFFFFF),
                    float(next.HeroID & 0xFFFFFF), float(next.Alive), float(entry.entity.Alive)};
                RuntimeTrace::Emit(RuntimeTrace::EntityReject,item.componentParent,item.readStartedTick,
                    item.readCompletedTick,11,identityChange,4);
                continue;
            }
            if(item.reads.HeroRead()) {
                cached.heroId=next.HeroID;cached.heroValid=true;cached.heroUpdateTick=processLoopTick;
            }
            const auto& velocity=item.reads.velocity;
            const OW::Vector3 position(velocity.location.x,velocity.location.y-1.f,velocity.location.z);
            if(!OW::c_entity::IsPlausibleSpatialAnchor(position)){rejectHot(12);continue;}
            next.pos=position;next.velocity={velocity.velocity.x,velocity.velocity.y,velocity.velocity.z};
            next.rotation_valid = item.RotationRead() && item.RotationGuarded();
            if (next.rotation_valid) next.Rot = item.rotation;
            auto previousNativeHitboxes = std::move(next.native_hitboxes);
            const auto previousModelWorld = next.model_world;
            next.ClearSkeletonObservation();
            if(item.reads.scatterOk && item.reads.modelWorldRequested && item.reads.modelWorldBytes==sizeof(item.reads.modelWorld))
                next.SetModelWorldTransform(next.VelocityBase,item.reads.modelWorld);
            if(item.sharedGeometryPoses)
                for(size_t n=0;n<item.boneRangeCount;++n)
                    item.boneRanges[n]=item.geometryPoses.TranslationView(item.boneRanges[n].first);
            bool skeletonConfirmed = !item.geometrySkipped && item.skeletonPrepared &&
                item.skeletonRevision == cached.skeletonCache.revision &&
                (!next.VelocityBase || cached.skeletonCache.layout.sourceAddress != next.VelocityBase + 0x8B0 ||
                 item.reads.velocity.bonedata == cached.skeletonCache.boneData) &&
                next.CommitSkeletonPosesSingleGuard(cached.skeletonCache,item.skeletonBefore,item.skeletonRevision,
                    std::span(item.boneRanges.data(), item.boneRangeCount),
                    item.sharedGeometryPoses ? std::span<const uint8_t>(item.geometryPoses.data) : std::span<const uint8_t>(item.boneData),
                    item.boneRequested, item.botChestRequested,item.readCompletedTick);
            bool rejectedByJump = false;
            if (skeletonConfirmed &&
                next.skeleton_bone_valid[0] &&
                cached.cachedSkeletonValid &&
                cached.cachedSkeletonBoneValid[0] &&
                cached.skeletonCache.revision == next.skeleton_revision &&
                DWORD(item.readStartedTick - cached.skeletonUpdateTick) <= 80u) {
                const OW::Vector3 prevRelHead = cached.cachedSkeletonBones[0] - cached.cachedSkeletonPos;
                const OW::Vector3 nextRelHead = next.skeleton_bones[0] - next.pos;
                const float relHeadJump = nextRelHead.DistTo(prevRelHead);
                if (std::isfinite(relHeadJump) && relHeadJump > 2.5f && cached.skeletonJumpRejectCount < 2) {
                    ++cached.skeletonJumpRejectCount;
                    next.ClearSkeletonObservation(true);
                    next.skeleton_status = OW::Skeleton::ReadStatus::PoseReadFailed;
                    skeletonConfirmed = false;
                    rejectedByJump = true;
                } else {
                    cached.skeletonJumpRejectCount = 0;
                }
            } else if (skeletonConfirmed) {
                cached.skeletonJumpRejectCount = 0;
            }
            if (!skeletonConfirmed) {
                if (item.geometrySkipped) {
                    // Preserve the warm skeletonCache layout mapping so re-enabling ally
                    // targeting/visuals resumes immediately, while clearing stale bone sample
                    // validity so skipped frames never leak old bones or trip jump checks.
                    cached.cachedSkeletonValid = false;
                    cached.skeletonJumpRejectCount = 0;
                    cached.cachedModelShapes = {};
                } else if (rejectedByJump) {
                    // Keep cached.cachedSkeletonValid intact as the reference pose so a 2nd
                    // consecutive corrupt frame is still caught up to the 2-frame cap, and
                    // preserve PoseReadFailed status instead of overwriting with cache.status.
                    cached.cachedModelShapes = {};
                } else {
                    // A failed pose/rotation sample does not discard an otherwise
                    // verified mapping. Only guard/identity drift schedules a rebuild.
                    cached.cachedSkeletonValid = false;
                    cached.skeletonJumpRejectCount = 0;
                    cached.cachedModelShapes = {};
                    next.skeleton_status = cached.skeletonCache.status;
                }
            }
            const DWORD skeletonCompleted = GetTickCount();
            if (!OW::PresentationTiming::ObservationWindowFresh32(item.readStartedTick, skeletonCompleted, skeletonCompleted)) {
                rejectHot(16);
                continue;
            }
            item.readCompletedTick = skeletonCompleted;
            std::fill(next.model_shapes.valid.begin(),next.model_shapes.valid.end(),false);
            if(offset::UsesNativeModelGeometry()) {
                bool bindingsChanged = false;
                if(item.nativeHitboxes.Complete()) {
                    const auto previousBoneIndices = cached.nativeHitboxLayout.boneIndices;
                    if(!item.nativeHitboxes.RefreshBindings(cached.nativeHitboxLayout,cached.skeletonCache.boneCount,processLoopTick)) {
                        cached.nativeHitboxLayout={};
                    } else if(!item.nativeHitboxes.usedCachedShapes && previousBoneIndices!=cached.nativeHitboxLayout.boneIndices) {
                        bindingsChanged = true;
                        ++pipelineStats.hotGeometryBindingChanges;
                    }
                } else if(item.nativeHitboxes.prepared) {
                    cached.nativeHitboxLayout={};
                }
                bool committedNativeValid = false;
                if(!bindingsChanged && skeletonConfirmed && next.HasCurrentModelWorldTransform() && NativeHitboxRuntimeEnabled()) {
                    const auto* nativeModel = cached.skeletonCache.shapeModelIndex >= 0
                        ? &OW::ModelShapes::kModels[cached.skeletonCache.shapeModelIndex] : nullptr;
                    auto candidateNative = item.nativeHitboxes.Commit(
                        cached.skeletonCache.revision,item.readStartedTick,next.model_world,
                        item.geometryPoses,nativeModel,cached.skeletonCache.shapeMapped);
                    committedNativeValid = candidateNative.Matches(next.VelocityBase,next.skeleton_revision) &&
                        OW::c_entity::ValidateNativeHitboxesGeometry(candidateNative, next.pos);
                    if (!committedNativeValid) {
                        if (item.nativeHitboxes.Complete())
                            ++pipelineStats.hotGeometryRejectedSamples;
                        static std::unordered_map<uint64_t, DWORD> lastNativeRejectLog;
                        if (lastNativeRejectLog.size() > 512) lastNativeRejectLog.clear();
                        const DWORD now = GetTickCount();
                        auto& last = lastNativeRejectLog[next.address];
                        if (now - last >= 1000) {
                            last = now;
                            const char* reason = !skeletonConfirmed ? "pose-not-confirmed"
                                : !next.HasCurrentModelWorldTransform() ? "model-world-invalid"
                                : !item.nativeHitboxes.Complete() ? "native-capture-incomplete"
                                : "pose-or-shape-invalid";
                            Diagnostics::Trace(
                                "[RAY-SHAPE-REJECT] entity=0x%llX model=0x%llX hitbox=0x%llX "
                                "reason=%s critical=unknown prepared=%d complete=%d bytes[root/header/sphere/capsule]=%lu/%lu/%lu/%lu "
                                "expected=%zu/%zu pose_tick_ms=%u",
                                static_cast<unsigned long long>(next.address),
                                static_cast<unsigned long long>(cached.nativeHitboxLayout.modelBase),
                                static_cast<unsigned long long>(cached.nativeHitboxLayout.root),reason,
                                int(item.nativeHitboxes.prepared),int(item.nativeHitboxes.Complete()),
                                static_cast<unsigned long>(item.nativeHitboxes.rootBytes),
                                static_cast<unsigned long>(item.nativeHitboxes.headerBytes),
                                static_cast<unsigned long>(item.nativeHitboxes.sphereBytes),
                                static_cast<unsigned long>(item.nativeHitboxes.capsuleBytes),
                                item.nativeHitboxes.spheres.size(),item.nativeHitboxes.capsules.size(),
                                item.readStartedTick);
                        }
                    } else {
                        next.native_hitboxes = std::move(candidateNative);
                        if (nativeHitboxLogSignatures.size() > 512) nativeHitboxLogSignatures.clear();
                        const NativeHitboxLogSignature sig{
                            next.native_hitboxes.modelBase,
                            next.native_hitboxes.hitboxSet,
                            next.native_hitboxes.sphereCount,
                            next.native_hitboxes.capsuleCount,
                            next.native_hitboxes.shapes.size()
                        };
                        auto [sigIt, inserted] = nativeHitboxLogSignatures.try_emplace(next.address, sig);
                        if (inserted || !(sigIt->second == sig)) {
                            sigIt->second = sig;
                            Diagnostics::Trace(
                                "[RAY-HITBOX] entity=0x%llX model=0x%llX hitbox=0x%llX spheres=%u capsules=%u "
                                "shape_count=%zu pose_tick_ms=%u profile=%s",
                                static_cast<unsigned long long>(next.address),
                                static_cast<unsigned long long>(next.native_hitboxes.modelBase),
                                static_cast<unsigned long long>(next.native_hitboxes.hitboxSet),
                                next.native_hitboxes.sphereCount,next.native_hitboxes.capsuleCount,
                                next.native_hitboxes.shapes.size(),next.native_hitboxes.tick,
                                OW::offset::ActiveProfileName());
                            for (size_t shapeIndex = 0; shapeIndex < next.native_hitboxes.shapes.size(); ++shapeIndex) {
                                const auto& shape = next.native_hitboxes.shapes[shapeIndex];
                                const int mapped = shapeIndex < next.native_hitboxes.shapeMapped.size()
                                    ? next.native_hitboxes.shapeMapped[shapeIndex] : -1;
                                Diagnostics::Trace(
                                    "[RAY-SHAPE] entity=0x%llX model=0x%llX hitbox=0x%llX index=%zu "
                                    "shapeMapped=%d bone=%d criticalRaw=0x%llX critical=%s pose_tick_ms=%u",
                                    static_cast<unsigned long long>(next.address),
                                    static_cast<unsigned long long>(next.native_hitboxes.modelBase),
                                    static_cast<unsigned long long>(next.native_hitboxes.hitboxSet),shapeIndex,
                                    mapped,shape.boneId,
                                    static_cast<unsigned long long>(shape.criticalRaw),
                                    OW::ModelShapes::CriticalStateName(shape.critical),
                                    next.native_hitboxes.tick);
                            }
                        }
                    }
                }
                if (!committedNativeValid && !item.geometrySkipped) {
                    const bool retainFreshNative =
                        cached.skeletonCache.valid &&
                        cached.nativeHitboxLayout.Matches(next.VelocityBase,cached.skeletonCache.revision) &&
                        previousNativeHitboxes.Matches(next.VelocityBase,cached.skeletonCache.revision) &&
                        previousNativeHitboxes.root == cached.nativeHitboxLayout.root &&
                        (!item.nativeHitboxes.prepared ||
                         (item.nativeHitboxes.rootBytes == 8 &&
                          item.nativeHitboxes.observedRoot == cached.nativeHitboxLayout.root &&
                          item.nativeHitboxes.headerBytes == 48 &&
                          item.nativeHitboxes.observedHeader == cached.nativeHitboxLayout.header)) &&
                        DWORD(item.readStartedTick - previousNativeHitboxes.tick) <= 100;
                    if (retainFreshNative) {
                        next.native_hitboxes = std::move(previousNativeHitboxes);
                        if (!next.HasCurrentModelWorldTransform() &&
                            previousModelWorld.valid &&
                            previousModelWorld.modelBase == next.VelocityBase) {
                            next.model_world = previousModelWorld;
                        }
                        if (next.skeleton_revision == 0)
                            next.skeleton_revision = cached.skeletonCache.revision;
                    }
                }
                cached.cachedNativeHitboxes=next.native_hitboxes;
            }
            if(skeletonConfirmed && ModelHitboxRuntimeEnabled() && OW::ModelShapes::Supported(next.HeroID) &&
               !item.shapeBoneData.empty() && item.shapeBoneBytes==item.shapeBoneData.size() &&
               item.reads.velocity.bonedata==cached.skeletonCache.velocityBoneData &&
               cached.skeletonCache.heroId==next.HeroID) {
                next.model_shapes.modelIndex=cached.skeletonCache.shapeModelIndex;
                next.model_shapes.poses.resize(cached.skeletonCache.shapeMapped.size());
                next.model_shapes.valid.resize(cached.skeletonCache.shapeMapped.size());
                next.model_shapes.shapeMapped = cached.skeletonCache.shapeMapped;
                // The model-template path has no native shape record. Keep that
                // absence explicit so the renderer cannot infer it from a bound
                // head or from a later conditional damage event.
                next.model_shapes.critical.assign(next.model_shapes.shapeMapped.size(),
                    OW::ModelShapes::CriticalState::Unknown);
                for(size_t s=0;s<next.model_shapes.poses.size();++s) {
                    int mapped=cached.skeletonCache.shapeMapped[s];
                    if(mapped<0 || size_t(mapped+1)*0x30>item.shapeBoneData.size())continue;
                    auto& pose=next.model_shapes.poses[s];
                    std::memcpy(&pose,item.shapeBoneData.data()+size_t(mapped)*0x30,sizeof(pose));
                    next.model_shapes.valid[s]=pose.Valid();
                }
                next.model_shapes.tick=item.readStartedTick;
                next.model_shapes.boneData=cached.skeletonCache.boneData;
                next.model_shapes.skeletonRevision=cached.skeletonCache.revision;
                static DWORD lastShapeLog=0;
                if(GetTickCount()-lastShapeLog>1000) {
                    lastShapeLog=GetTickCount();
                    const auto& pose=next.model_shapes.poses[0];
                    Diagnostics::Trace("Model shapes candidate hero=%llX valid=%d/%zu bone0=%d q=(%.4f,%.4f,%.4f,%.4f) scale=(%.4f,%.4f,%.4f) t=(%.4f,%.4f,%.4f)",
                        next.HeroID,int(std::count(next.model_shapes.valid.begin(),next.model_shapes.valid.end(),uint8_t{1})),
                        next.model_shapes.poses.size(),cached.skeletonCache.shapeMapped[0],pose.q[0],pose.q[1],pose.q[2],pose.q[3],
                        pose.scale[0],pose.scale[1],pose.scale[2],pose.translation[0],pose.translation[1],pose.translation[2]);
                }
            }
            cached.cachedModelShapes=next.model_shapes;
            if(item.viewDirectionBytes==sizeof(item.viewDirection))next.view_direction=item.viewDirection;
            if (skeletonConfirmed) {
                const bool any = next.cached_bot_chest_bone_valid ||
                    std::any_of(next.skeleton_bone_valid.begin(), next.skeleton_bone_valid.end(),
                        [](bool valid) { return valid; });
                if (any) next.skeleton_sample_tick_ms = item.readStartedTick;
                cached.cachedSkeletonBones = next.skeleton_bones;
                cached.cachedSkeletonBoneValid = next.skeleton_bone_valid;
                cached.cachedSkeletonPos = next.pos;
                cached.cachedSkeletonValid = any;
                cached.cachedBotChestBone = next.cached_bot_chest_bone;
                cached.cachedBotChestBoneValid = next.cached_bot_chest_bone_valid;
                cached.skeletonUpdateTick = next.skeleton_sample_tick_ms;
            }
            next.ApplySkeletonCoreAnchors();
            if (item.reads.visibilityRequested)
                cached.visibilitySample.Commit(OW::DecodeVisibilityRaw(item.reads.visibilityRaw),
                    item.reads.VisibilityRead(), item.hotFieldsReadStartedTick, item.hotFieldsReadCompletedTick);
            next.Vis = cached.visibility ? cached.visibilitySample.Visible(GetTickCount()) :
                (offset::UsesProtectedEntityLayout() && !next.HeroBase && OW::GameData::IsTrainingBotHeroId(next.HeroID));
            if (next.HeroID == OW::eHero::HERO_SOMBRA && next.Team && next.sombraStealth)
                next.Vis = false;
            cached.vis = next.Vis;
            next.read_started_tick_ms=item.readStartedTick;next.read_completed_tick_ms=item.readCompletedTick;
            next.sample_time_us=item.sampleTimeUs;
            {
                const auto& simSnap = ThreadSimClockState().tracker.Current();
                next.sim_clock_valid = simSnap.valid;
                next.sim_tick = simSnap.valid ? simSnap.currentTick : 0u;
                next.sim_subtick_us = simSnap.valid ? simSnap.subtickUs : 0u;
            }
            next.anchor_sample_tick_ms=item.readStartedTick;next.last_seen_tick_ms=item.readStartedTick;
            next.connection_epoch=connectionEpoch;
            next.body_observation_fence=item.bodyObservation.fence;
            next.body_absence_revision=item.bodyObservation.absence;
            next.scene_generation=processSceneGeneration;
            next.last_discovered_tick_ms=discovery->tick;
            next.body_valid=next.Alive;
            next.roster_state=next.Alive?OW::EntityRosterState::Fresh:OW::EntityRosterState::Dead;
            next.missing_since_tick_ms=0;
            if(!next.Alive && entry.entity.Alive) {
                entry.respawnWatchStartedTick=item.readCompletedTick;entry.respawnFirstScanRequested=false;
                entry.respawnLastScanRequestTick=0;sanitizeStaleRosterEntity(next);
            }
            if(next.actor_generation==0)next.actor_generation=++actorGenerationSequence;
            next.body_authority_revision=OW::AdmitEntityBodyObservation(*discovery,next.actor_generation,processSceneGeneration,
                processRegistry,item.bodyObservation,next.Alive,item.reads.healthRequested && item.reads.HealthRead(),GetTickCount());
            if(!next.body_authority_revision){rejectHot(15);continue;}
            bool resetHotHistory=false;
            if(next.roster_state==OW::EntityRosterState::Fresh && shouldSkipTeleportObservation(next,entry,item.readCompletedTick)) {
                if(entry.skippedJumpObservations++<kObservationMaxSkippedJumpFrames){rejectHot(13);continue;}
                resetHotHistory=true;
            } else entry.skippedJumpObservations=0;
            attachPreviousRenderSample(next);
            if(resetHotHistory){resetRenderHistory(next,item.readCompletedTick);entry.skippedJumpObservations=0;}
            next.team_known=cached.confirmedTeam.ConfirmIdentity(next.LinkParent,next.match_id);
            next.team_key=next.team_known?cached.confirmedTeam.key:0;
            if(next.address==localCycleSnapshot.address) {
                if(OW::TryCommitLocalEntity(next,item.readCompletedTick))localCycleSnapshot=next;
            }
            entry.entity=std::move(next);entry.seenThisCycle=true;entry.lastHotReadTick=item.readCompletedTick;
            if(rawScanSeenComponents.contains(entry.entity.address)) {
                entry.lastScanSeenTick=discovery->tick;entry.entity.actual_scan_generation=OW::last_consumed_raw_scan_generation;
                entry.entity.actual_scan_source=consumedScanSource;
            }
            item.applied=true;
            ++hotUpdated;
        }
        if(hotUpdated) {
            std::vector<OW::c_entity> hotSnapshot;
            ++entityPublishSequence;publishRosterSnapshot(GetTickCount(),0,hotSnapshot,&lifecycleStats);
            // No source read is permitted while copying the dynamic snapshot.
            std::vector<OW::hpanddy> dynamicSnapshot = buildDynamicSnapshot();
            size_t hotPublishedCount=0;
            hotFramePublished=OW::TargetingDetail::TryPublishEntitySnapshots(std::move(hotSnapshot),std::move(dynamicSnapshot),connectionEpoch,hotPublishedCount,&processRegistry,processSceneGeneration);
        }
        };
        refreshDynamicScatter();
        const bool hasActiveHotBatch = !hotFieldBatchItems.empty();
        OW::AcquisitionTelemetry::CycleSample cycleTelemetry{};
        cycleTelemetry.hotPrepareMs = pipelineStats.phase.hotScatterPrepareMs;
        cycleTelemetry.fieldDistinctPages = hotScatterPages.size();
        cycleTelemetry.fieldScatterReqs = pipelineStats.hotScatterBatchRequests;
        cycleTelemetry.registryCapacity = processRegistry.capacity;
        if (hasActiveHotBatch) {
            V2::Memory::DmaAdmissionController::ScopedContext hotDmaScope(V2::Memory::DmaReadClass::Hot);
            for(auto& item:hotFieldBatchItems)
                item.bodyObservation=OW::CaptureEntityBodyObservation(item.componentParent);
            uint64_t fusedCameraAddr = 0, fusedProjectionAddr = 0;
            OW::Matrix fusedCamera{}, fusedProjection{};
            DWORD fusedCameraBytes = 0, fusedProjectionBytes = 0;
            bool fusedCameraPrepared = false, fusedProjectionPrepared = false;
            uint64_t fusedSimClockAddr = 0;
            OW::SimulationClock::RawBlock fusedSimClockBlock{};
            DWORD fusedSimClockBytes = 0;
            bool fusedSimClockPrepared = false;
            const auto camPrepStarted = std::chrono::steady_clock::now();
            if (hotFieldScatter && PrepareAcquisitionCameraPointers(fusedCameraAddr, fusedProjectionAddr)) {
                fusedCameraPrepared = mem.AddScatterReadRequest(
                    hotFieldScatter, fusedCameraAddr, &fusedCamera, sizeof(fusedCamera), &fusedCameraBytes);
                fusedProjectionPrepared = mem.AddScatterReadRequest(
                    hotFieldScatter, fusedProjectionAddr, &fusedProjection, sizeof(fusedProjection), &fusedProjectionBytes);
                recordHotScatterPrepare(fusedCameraAddr, sizeof(fusedCamera), fusedCameraPrepared);
                recordHotScatterPrepare(fusedProjectionAddr, sizeof(fusedProjection), fusedProjectionPrepared);
                cycleTelemetry.fieldScatterReqs += (fusedCameraPrepared ? 1 : 0) + (fusedProjectionPrepared ? 1 : 0);
                cycleTelemetry.fieldDistinctPages = hotScatterPages.size();
            }
            if (hotFieldScatter && PrepareSimulationClockPointer(connectionEpoch, processSceneGeneration, fusedSimClockAddr)) {
                fusedSimClockPrepared = mem.AddScatterReadRequest(
                    hotFieldScatter, fusedSimClockAddr, fusedSimClockBlock.bytes.data(),
                    static_cast<DWORD>(fusedSimClockBlock.bytes.size()), &fusedSimClockBytes);
                recordHotScatterPrepare(fusedSimClockAddr, fusedSimClockBlock.bytes.size(), fusedSimClockPrepared);
                cycleTelemetry.fieldScatterReqs += (fusedSimClockPrepared ? 1 : 0);
                cycleTelemetry.fieldDistinctPages = hotScatterPages.size();
            }
            cycleTelemetry.cameraPrepareMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - camPrepStarted).count();
            cycleTelemetry.hotPrepareMs += cycleTelemetry.cameraPrepareMs;
            const auto hotStarted=std::chrono::steady_clock::now();
            const DWORD started=GetTickCount();
            const uint64_t hotCameraStartedMs = GetTickCount64();
            bool ok=false;
            const auto fieldExecStarted = std::chrono::steady_clock::now();
            {
                ScopedPipelinePhaseTimer timer(pipelineStats.phase.hotScatterExecuteMs);
                Diagnostics::ScopedDmaCallsite tag(Diagnostics::DmaCallsite::EntityHotScatter);
                ok=mem.ExecuteReadScatter(hotFieldScatter);
            }
            cycleTelemetry.fieldExecClearMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - fieldExecStarted).count();
            const uint64_t hotCameraCompletedMs = GetTickCount64();
            const DWORD hotFieldsCompleted=GetTickCount();
            if (fusedSimClockPrepared) {
                CommitSimulationClockSample(
                    fusedSimClockBlock,
                    ok && fusedSimClockBytes == static_cast<DWORD>(fusedSimClockBlock.bytes.size()),
                    RuntimeTrace::NowUs());
            }
            const bool fusedCameraOk =
                fusedCameraPrepared && fusedProjectionPrepared &&
                CommitAcquisitionCameraSample(
                    fusedCamera,
                    fusedProjection,
                    hotCameraStartedMs,
                    hotCameraCompletedMs,
                    ok && fusedCameraBytes == sizeof(fusedCamera) && fusedProjectionBytes == sizeof(fusedProjection));
            // Single-pass lightweight metadata guards + zero-DMA CPU geometric sanity checks
            // replace the second-pass hotGuardScatter round-trip.
            cycleTelemetry.guardPrepareMs = 0.0;
            cycleTelemetry.guardExecClearMs = 0.0;
            cycleTelemetry.guardDistinctPages = 0;
            cycleTelemetry.guardScatterReqs = 0;
            if (!fusedCameraOk)
                SampleAcquisitionCamera();
            const DWORD completed=GetTickCount();
            ++pipelineStats.hotScatterExecuteCount; ++dmaFieldWindow.hotScatterExecute;
            if(!ok){++pipelineStats.hotScatterExecuteFailCount; ++dmaFieldWindow.hotScatterExecuteFail;}
            for(auto& item:hotFieldBatchItems) {
                item.skeletonReadStartedTick=started;
                item.readStartedTick=started;
                item.hotFieldsReadStartedTick=started;
                item.hotFieldsReadCompletedTick=hotFieldsCompleted;
                item.readCompletedTick=completed;
                item.rotationGuard.executed=ok;
                item.skeletonBefore.executed=ok;
                const auto found=componentBaseCache.find(item.componentParent);
                if(item.rotationGuard.beforePrepared &&
                   found!=componentBaseCache.end() && found->second->linkParent==item.linkParent) {
                    // New/moved rotation leaves become eligible on the next hot
                    // batch; never follow the new pointer synchronously here.
                    const bool leafKnown=item.rotationGuard.BeforeValid() && OW::IsPlausibleUserPointer(item.rotationGuard.before);
                    found->second->rotationLeaf=leafKnown?item.rotationGuard.before:0;
                }
                item.sampleTimeUs=RuntimeTrace::NowUs();
                item.reads.scatterExecuted=false; item.reads.scatterOk=ok && item.prepared;
                recordHotScatterReadResults(item.reads);
                for(const auto& read:item.extraReads) {
                    if(!read.prepared)*read.bytes=0;
                    pipelineStats.hotScatterBytesRead+=*read.bytes;
                    if(*read.bytes!=read.expected)++pipelineStats.hotScatterShortReadCount;
                }
                if(item.reads.VelocityRead()) ++successfulSamples[item.componentParent];
            }
            const auto mergeColdHandoffMetadata = [&]() {
                if (!dualThreadActive)
                    return;
                const uint64_t readStartUs = RuntimeTrace::NowUs();
                const auto snap = globalHandoff.LoadSnapshot();
                if (snap) {
                    const bool contextMatch =
                        snap->contextEpoch == connectionEpoch &&
                        snap->contextScene == processSceneGeneration &&
                        snap->contextRegistry == processRegistry.generation &&
                        snap->contextProfile == runtimeProfile;
                    if (!contextMatch) {
                        if (snap->metadata && !snap->metadata->empty())
                            coldBridge.RecordStaleEpochDrop();
                    } else if (snap->metadata && !snap->metadata->empty()) {
                        const double nowSec = OW::OverlayStatus::MonotonicSeconds();
                        const DWORD mergeNow = GetTickCount();
                        const bool wantBattleTag = BattleTagRuntimeEnabled();
                        for (const auto& [actorAddr, delta] : *snap->metadata) {
                            if (!delta)
                                continue;
                            const auto cacheIt = componentBaseCache.find(actorAddr);
                            if (cacheIt == componentBaseCache.end() || !cacheIt->second)
                                continue;
                            auto& entry = *cacheIt->second;
                            const uint64_t expectedSkillBase = entry.skill ? entry.skill : entry.entity.SkillBase;
                            if (entry.entity.actor_generation == 0 ||
                                entry.entity.body_authority_revision == 0 ||
                                entry.entity.HeroID == 0 ||
                                entry.entity.match_id == 0 ||
                                !delta->MatchesContext(
                                    connectionEpoch,
                                    processSceneGeneration,
                                    processRegistry.generation,
                                    runtimeProfile,
                                    entry.entity.actor_generation,
                                    entry.entity.body_authority_revision) ||
                                delta->actor_generation != entry.entity.actor_generation ||
                                delta->body_authority_revision != entry.entity.body_authority_revision ||
                                delta->heroId != entry.entity.HeroID ||
                                delta->matchId != entry.entity.match_id ||
                                delta->bodyAbsenceRevision != entry.entity.body_absence_revision ||
                                delta->linkParent != entry.entity.LinkParent ||
                                delta->skillBase != expectedSkillBase) {
                                coldBridge.RecordStaleEpochDrop();
                                continue;
                            }
                            if (entry.lastMergedHandoffEpoch != connectionEpoch ||
                                entry.lastMergedHandoffScene != processSceneGeneration ||
                                entry.lastMergedHandoffRegGen != processRegistry.generation) {
                                entry.lastMergedHandoffEpoch = connectionEpoch;
                                entry.lastMergedHandoffScene = processSceneGeneration;
                                entry.lastMergedHandoffRegGen = processRegistry.generation;
                                entry.lastMergedColdCommitSeq = 0;
                                entry.lastMergedSkillSlotSeq = {};
                                entry.lastMergedUltimateSeq = 0;
                                entry.lastMergedStealthSeq = 0;
                                entry.lastMergedLocalSignalsSeq = 0;
                            }
                            if (delta->commitSeq <= entry.lastMergedColdCommitSeq)
                                continue;

                            const auto cooldownRules = OW::CooldownTimers::ForHero(entry.entity.HeroID);
                            const std::array<uint64_t, 4> cooldownIdentity{
                                entry.entity.HeroID, entry.entity.actor_generation,
                                connectionEpoch, processSceneGeneration
                            };
                            if (entry.cooldownIdentity != cooldownIdentity ||
                                entry.entity.roster_state == OW::EntityRosterState::Dead) {
                                entry.cooldownIdentity = cooldownIdentity;
                                entry.cooldownTimers = {};
                                entry.displayCooldowns = {};
                                entry.skillActiveTick = {};
                                entry.lastMergedSkillSlotSeq = {};
                            }

                            bool cooldownUpdated = false;
                            if (delta->skillSlotSeq[0] > entry.lastMergedSkillSlotSeq[0]) {
                                entry.lastMergedSkillSlotSeq[0] = delta->skillSlotSeq[0];
                                if (delta->skill1Readable)
                                    entry.skill1act = delta->skill1act;
                                entry.skillActiveTick[0] = delta->skill1Readable ? delta->skill1TickMs : 0;
                                for (size_t slot = 0; slot < cooldownRules.size(); ++slot) {
                                    if (cooldownRules[slot].activeSlot == 0) {
                                        entry.cooldownTimers[slot].Observe(
                                            delta->skill1act, delta->skill1Readable,
                                            cooldownRules[slot], nowSec, delta->skill1TickMs);
                                    }
                                }
                                entry.entity.skill1act = entry.skill1act;
                                entry.entity.skill_active_tick_ms[0] = entry.skillActiveTick[0];
                                cooldownUpdated = true;
                            }
                            if (delta->skillSlotSeq[1] > entry.lastMergedSkillSlotSeq[1]) {
                                entry.lastMergedSkillSlotSeq[1] = delta->skillSlotSeq[1];
                                if (delta->skill2Readable)
                                    entry.skill2act = delta->skill2act;
                                entry.skillActiveTick[1] = delta->skill2Readable ? delta->skill2TickMs : 0;
                                for (size_t slot = 0; slot < cooldownRules.size(); ++slot) {
                                    if (cooldownRules[slot].activeSlot == 1) {
                                        entry.cooldownTimers[slot].Observe(
                                            delta->skill2act, delta->skill2Readable,
                                            cooldownRules[slot], nowSec, delta->skill2TickMs);
                                    }
                                }
                                entry.entity.skill2act = entry.skill2act;
                                entry.entity.skill_active_tick_ms[1] = entry.skillActiveTick[1];
                                cooldownUpdated = true;
                            }
                            if (cooldownUpdated) {
                                for (size_t slot = 0; slot < cooldownRules.size(); ++slot) {
                                    entry.displayCooldowns[slot] = entry.entity.SkillBase
                                        ? entry.cooldownTimers[slot].Sample(nowSec, mergeNow, cooldownRules[slot])
                                        : OW::OverlayStatus::CooldownSample{};
                                }
                                entry.entity.display_cooldowns = entry.displayCooldowns;
                                entry.skillcd1 = entry.skillcd2 = 0.0f;
                                for (size_t slot = 0; slot < cooldownRules.size(); ++slot) {
                                    if (entry.entity.display_cooldowns[slot].valid) {
                                        (cooldownRules[slot].activeSlot == 0 ? entry.skillcd1 : entry.skillcd2) =
                                            entry.entity.display_cooldowns[slot].Remaining(nowSec);
                                    }
                                }
                                entry.entity.skillcd1 = entry.skillcd1;
                                entry.entity.skillcd2 = entry.skillcd2;
                            }

                            if (delta->ultimateSeq > entry.lastMergedUltimateSeq &&
                                delta->ultimateValid && std::isfinite(delta->ultimate)) {
                                entry.lastMergedUltimateSeq = delta->ultimateSeq;
                                entry.ultimate = delta->ultimate;
                                entry.ultimateValid = true;
                                entry.displayUltimateTick = delta->ultimateTickMs;
                                entry.entity.ultimate = delta->ultimate;
                                entry.entity.display_ultimate_tick = delta->ultimateTickMs;
                            }

                            if (delta->stealthSeq > entry.lastMergedStealthSeq) {
                                entry.lastMergedStealthSeq = delta->stealthSeq;
                                entry.stealthKnown = delta->stealthKnown;
                                entry.stealthActive = delta->stealthActive;
                                entry.stealthSampleTick = delta->stealthSampleTickMs;
                                if (entry.entity.HeroID == OW::eHero::HERO_SOMBRA && entry.entity.Team) {
                                    const bool directKnown = entry.stealthKnown && entry.stealthSampleTick &&
                                        DWORD(mergeNow - entry.stealthSampleTick) <= 100;
                                    const bool directActive = directKnown && entry.stealthActive;
                                    const bool translocatorActKnown = entry.skillActiveTick[1] != 0 &&
                                        DWORD(mergeNow - entry.skillActiveTick[1]) <= 1000;
                                    const bool translocatorActive = translocatorActKnown && entry.skill2act;
                                    const float translocatorDuration = cooldownRules[1].seconds;
                                    const bool translocatorCdKnown = entry.entity.display_cooldowns[1].valid;
                                    const float translocatorCurrent = translocatorCdKnown
                                        ? entry.entity.display_cooldowns[1].Remaining(nowSec)
                                        : -1.0f;
                                    const bool translocatorStealthWindow =
                                        translocatorCdKnown && translocatorCurrent >= 0.0f &&
                                        translocatorDuration >= 5.0f &&
                                        (translocatorDuration - translocatorCurrent) < 5.0f;
                                    entry.entity.sombraStealthKnown = directKnown || translocatorActKnown || translocatorCdKnown;
                                    entry.entity.sombraStealth = directActive || translocatorActive || translocatorStealthWindow;
                                }
                            }

                            if (delta->participantIdentityValid && delta->participantKey != 0 &&
                                !entry.participantIdentityValid) {
                                entry.participantKey = delta->participantKey;
                                entry.participantLabel = delta->participantLabel;
                                entry.participantIdentityValid = true;
                                entry.participantIdentityUpdateTick = delta->identityTickMs;
                                entry.entity.participant_key = delta->participantKey;
                                const bool isLocalEntry = (entry.angle != 0 || entry.entity.AngleBase != 0 ||
                                    (localCycleSnapshot.address != 0 && entry.entity.address == localCycleSnapshot.address));
                                if (!isLocalEntry && wantBattleTag)
                                    entry.entity.battletag = entry.participantLabel;
                            }

                            if (delta->localSignalsSeq > entry.lastMergedLocalSignalsSeq) {
                                entry.lastMergedLocalSignalsSeq = delta->localSignalsSeq;
                                entry.heroSkillSignals = delta->heroSkillSignals;
                                entry.reloading = delta->reloading;
                                entry.entity.hero_skill_signals = delta->heroSkillSignals;
                                if (entry.angle != 0)
                                    OW::Config::reloading = entry.reloading;
                            }

                            entry.lastMergedColdCommitSeq = delta->commitSeq;
                            coldBridge.RecordColdMetadataMerge();
                        }
                    }
                }
                const uint64_t readEndUs = RuntimeTrace::NowUs();
                const uint32_t readElapsedUs = readEndUs >= readStartUs
                    ? static_cast<uint32_t>((std::min<uint64_t>)(readEndUs - readStartUs, UINT32_MAX))
                    : 0u;
                coldBridge.RecordHandoffReadUs(readElapsedUs);
            };
            mergeColdHandoffMetadata();
            if(ok) publishHotActors();
            const double hotMs=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-hotStarted).count();
            hotTotalMs+=hotMs; hotMaxMs=(std::max)(hotMaxMs,hotMs); ++measuredCycles;
        } else {
            V2::Memory::DmaAdmissionController::ScopedContext hotDmaScope(V2::Memory::DmaReadClass::Hot);
            SampleAcquisitionCamera();
        }
        const uint64_t nextTickUs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                nextProcessTick.time_since_epoch()).count());
        const OW::EntityMaintenance::CycleDeadlineBudget cycleDeadline{ nextTickUs };
        const uint64_t coldStartedUs=RuntimeTrace::NowUs();
        const uint64_t discoveryDeadlineUs = cycleDeadline.DiscoveryDeadlineUs(coldStartedUs, hasActiveHotBatch);
        if (!dualThreadActive && !OW::IsDualThreadColdSplitEnabled()) {
            V2::Memory::DmaAdmissionController::ScopedContext coldDmaScope(V2::Memory::DmaReadClass::Cold);
            StepAcquisitionDiscoveryWithBudget(discoveryDeadlineUs);
        }
#include "Game/EntityMaintenance/LiveBinding.inl"
        const uint64_t maintenanceStartedUs=RuntimeTrace::NowUs();
        const uint64_t discoverySpentUs=maintenanceStartedUs>=coldStartedUs?(maintenanceStartedUs-coldStartedUs):0;
        cycleTelemetry.coldDiscoveryMs = static_cast<double>(discoverySpentUs) / 1000.0;
        const uint64_t maintenanceBudgetUs = cycleDeadline.MaintenanceBudgetUsWithAntiStarvation(
            maintenanceStartedUs, hasActiveHotBatch, consecutiveSkippedMaintenance);
        if (!dualThreadActive && (!hasActiveHotBatch || cycleDeadline.CanStartQuantum(maintenanceStartedUs, 300))) {
            V2::Memory::DmaAdmissionController::ScopedContext coldDmaScope(V2::Memory::DmaReadClass::Cold);
            V2::Maps::Sample();
            sampleGameResolution();
        }
        const OW::EntityMaintenance::Budget maintenanceBudget{maintenanceStartedUs,maintenanceBudgetUs};
        size_t maintenanceVisited=0;
#include "Game/EntityMaintenance/Bootstrap.inl"
        if(bootstrapFirst && (!hasActiveHotBatch || maintenanceBudgetUs > 0))runBootstrapBatch();
        needsReconciliation.assign(raw_entities.size(),0);
        for(size_t n=0;n<raw_entities.size();++n) {
            const auto [address,link]=raw_entities[n];
            const auto* proof=cycleDiscoveries.Find(address,link,GetTickCount());
            if(!proof || dynamicEntityCache.contains(address))continue;
            const auto cache=componentBaseCache.find(address);
            needsReconciliation[n]=cache==componentBaseCache.end() || cache->second->linkParent!=link ||
                !cache->second->baseUpdateTick || !cache->second->entity.body_valid ||
                cache->second->entity.HeroID!=proof->hero ||
                (cache->second->stat && !cache->second->participantIdentityValid) ||
                (!cache->second->angle && cache->second->alive && cache->second->velocity && !cache->second->skeletonCache.valid &&
                 (cache->second->skeletonCache.status==OW::Skeleton::ReadStatus::Empty ||
                  cache->second->skeletonCache.status==OW::Skeleton::ReadStatus::LayoutChanged));
        }
        const auto maintenanceOrder=OW::EntityMaintenance::MaintenanceOrder(
            needsReconciliation,recoveryMaintenanceCursor,maintenanceCursor,preferRecoveryMaintenance);

        {
        ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.entityLoopWallMs);
        // Rotate budget priority while publishing by stable roster key. A fixed
        // first-four traversal leaves every later cached skeleton frozen.
        for (size_t order = 0; OW::RuntimeWorkersRunning() &&
                           OW::ProcessConnection::IsConnected() && order < raw_entities.size(); ++order) {
            if(!maintenanceBudget.CanStart(RuntimeTrace::NowUs()))break;
            const size_t i = maintenanceOrder[order];
            ++maintenanceVisited;
            if(needsReconciliation[i])recoveryMaintenanceCursor=(i+1)%raw_entities.size();
            else maintenanceCursor=(i+1)%raw_entities.size();
            preferRecoveryMaintenance=needsReconciliation[i]==0;
            OW::c_entity entity{};
            const bool progressLog = detailedProcessLog && (i < 3 || (i % 16) == 0);
            uint64_t ComponentParent = 0;
            uint64_t LinkParent = 0;
            bool dynamicCacheExpiredByLinkChange = false;
            {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.entityLoopSetupMs);
            if (progressLog) {
                Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu/%zu start component=0x%llX link=0x%llX.",
                    i,
                    raw_entities.size(),
                    static_cast<unsigned long long>(raw_entities[i].first),
                    static_cast<unsigned long long>(raw_entities[i].second));
            }
            if (!raw_entities[i].first || !raw_entities[i].second) {
                processStats.nullPair++;
                Diagnostics::RecordInvalidEntity();
                continue;
            }

            ComponentParent = raw_entities[i].first;
            LinkParent = raw_entities[i].second;
            entity.address = ComponentParent;
            entity.LinkParent = LinkParent;
            auto dynamicCacheIt = dynamicEntityCache.find(ComponentParent);
            if (dynamicCacheIt != dynamicEntityCache.end() &&
                dynamicCacheIt->second.linkParent != LinkParent) {
                ++lifecycleStats.dynamicCacheExpiredCount;
                dynamicCacheExpiredByLinkChange = true;

                dynamicEntityCache.erase(dynamicCacheIt);
                dynamicCacheIt = dynamicEntityCache.end();
            }
            if (dynamicCacheIt != dynamicEntityCache.end() && dynamicCacheIt->second.valid) {
                // Eliminate redundant serial WorldObjects::ReadId on cache hit:
                // re-verify only on registry generation change or periodic 500ms rolling recheck.
                constexpr DWORD kWorldObjectIdRecheckMs = 500;
                const DWORD cacheNow = GetTickCount();
                const bool needIdRecheck =
                    dynamicCacheIt->second.registryGeneration != processRegistry.generation ||
                    dynamicCacheIt->second.idVerifiedTick == 0 ||
                    cycleDiscoveries.actors.contains(ComponentParent) ||
                    DWORD(cacheNow - dynamicCacheIt->second.idVerifiedTick) >= kWorldObjectIdRecheckMs;
                if (needIdRecheck) {
                    uint64_t currentId=0;
                    const bool identityRead = V2::WorldObjects::ReadId(ComponentParent,readObjectRange,currentId);
                    if (!identityRead || currentId != dynamicCacheIt->second.entityId) {
                        dynamicEntityCache.erase(dynamicCacheIt);
                        dynamicCacheIt = dynamicEntityCache.end();
                    } else {
                        dynamicCacheIt->second.idVerifiedTick = cacheNow;
                        dynamicCacheIt->second.registryGeneration = processRegistry.generation;
                    }
                }
            }
            if (dynamicCacheIt != dynamicEntityCache.end() && dynamicCacheIt->second.valid) {
                ++lifecycleStats.dynamicCacheReusedCount;
                DynamicEntityCache& cachedDynamic = dynamicCacheIt->second;
                const bool freshFromScatter =
                    cachedDynamic.meshBase != 0 &&
                    cachedDynamic.updateTick != 0 &&
                    DWORD(processLoopTick - cachedDynamic.updateTick) < 150;
                if (!freshFromScatter) {
                    const DWORD prevUpdateTick = cachedDynamic.updateTick;
                    refreshWorldObject(ComponentParent,cachedDynamic,nullptr);
                    if (cachedDynamic.updateTick == prevUpdateTick &&
                        cachedDynamic.lastAttemptTick &&
                        DWORD(GetTickCount() - cachedDynamic.updateTick) > 200) {
                        // Position refresh failed; force immediate ReadId recheck next visit.
                        cachedDynamic.idVerifiedTick = 0;
                    }
                }
                OW::hpanddy hpdyentity=worldObjectSnapshot(ComponentParent,cachedDynamic);
                if(!hpdyentity.position_tick_ms||DWORD(GetTickCount()-hpdyentity.position_tick_ms)>200)continue;
                hpdy_entities.push_back(hpdyentity);

                processStats.dynamic++;
                continue;
            }
            }

            OW::EntityHeaderSnapshot componentHeader{}, linkHeader{};
            const OW::EntityHeaderSnapshot* componentSnapshot = nullptr;
            const OW::EntityHeaderSnapshot* linkSnapshot = nullptr;
#include "Game/EntityMaintenance/CacheAdmission.inl"
            const bool componentCommitIsMemoryOnly=cacheIt->second->componentRefresh.stage==
                OW::EntityMaintenance::ComponentRefresh::Stage::Ready;

            if (componentCacheHit) {
                dmaFieldWindow.componentCacheHit++;
                pipelineStats.baseCacheHitCount++;
                lifecycleStats.componentCacheHitCount++;
            } else {
                dmaFieldWindow.componentCacheMiss++;
                pipelineStats.baseCacheMissCount++;
                lifecycleStats.componentCacheMissCount++;
            }

            {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.entityHeaderSpecialMs);
            Diagnostics::ScopedDmaCallsite dmaTag(
                Diagnostics::DmaCallsite::EntityHeaderSpecial);
            if (!componentCacheHit) {
                if (cacheIt->second->componentRefresh.Active() ||
                    cacheIt->second->componentRefresh.stage==OW::EntityMaintenance::ComponentRefresh::Stage::Ready) {
                    // Resume from the transaction's original headers. Its final
                    // scatter rechecks allocation and match IDs before commit.
                    const auto& pending=cacheIt->second->componentRefresh;
                    componentHeader.parent=ComponentParent;componentHeader.valid=true;
                    componentHeader.range.Assign(ComponentParent+OW::kEntityHeaderSnapshotOffset,
                        pending.component.bytes.data(),pending.component.bytes.size());
                    linkHeader.parent=LinkParent;linkHeader.valid=true;
                    linkHeader.range.Assign(LinkParent+OW::kEntityHeaderSnapshotOffset,
                        pending.link.bytes.data(),pending.link.bytes.size());
                }
                if(!componentHeader.valid)dmaFieldWindow.componentHeaderRead++;
                {
                    ScopedPipelinePhaseTimer headerTimer(pipelineStats.phase.entityHeaderComponentMs);
                    if (!componentHeader.valid && !componentHeader.Read(ComponentParent))
                        dmaFieldWindow.componentHeaderReadFail++;
                }
                componentSnapshot = componentHeader.valid ? &componentHeader : nullptr;
                linkSnapshot = componentSnapshot;
                if (LinkParent != ComponentParent) {
                    if(!linkHeader.valid)dmaFieldWindow.linkHeaderRead++;
                    {
                        ScopedPipelinePhaseTimer headerTimer(pipelineStats.phase.entityHeaderLinkMs);
                        if (!linkHeader.valid && !linkHeader.Read(LinkParent))
                            dmaFieldWindow.linkHeaderReadFail++;
                    }
                    linkSnapshot = linkHeader.valid ? &linkHeader : nullptr;
                }
                if (progressLog) {
                    Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu headers component_valid=%d link_valid=%d cache_hit=0.",
                        i,
                        componentHeader.valid ? 1 : 0,
                        linkSnapshot ? 1 : 0);
                }
            } else if (progressLog) {
                Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu headers cache_hit=1.", i);
            }

            // Check for special entity IDs (HP packs, Bob, etc.)
            if (!componentCacheHit && !cacheIt->second->componentRefresh.Active() && !componentCommitIsMemoryOnly) {
                ScopedPipelinePhaseTimer specialTimer(pipelineStats.phase.entitySpecialProbeMs);
                // Object classification is optional; a short read must still reach player rebuild.
                {
                    uint64_t EntityID=0;
                    if(V2::WorldObjects::ReadId(ComponentParent,readObjectRange,EntityID)) {
                        DynamicEntityCache dynamicCache{};
                        dynamicCache.linkParent = LinkParent;
                        dynamicCache.valid = true;
                        dynamicCache.entityId = EntityID;
                        dynamicCache.idVerifiedTick = GetTickCount();
                        dynamicCache.registryGeneration = processRegistry.generation;
                        refreshWorldObject(ComponentParent,dynamicCache,componentSnapshot);
                        const bool dynamicCacheReplacing =
                            dynamicCacheExpiredByLinkChange ||
                            dynamicEntityCache.find(ComponentParent) != dynamicEntityCache.end();
                        if (dynamicCacheReplacing)
                            ++lifecycleStats.dynamicCacheReplacedCount;
                        else
                            ++lifecycleStats.dynamicCacheCreatedCount;
                        dynamicEntityCache.insert_or_assign(ComponentParent, dynamicCache);

                        if(dynamicCache.updateTick)hpdy_entities.push_back(worldObjectSnapshot(ComponentParent,dynamicCache));
                        processStats.dynamic++;
                        continue;
                    }
                }
            }
            }

            // Renew the whole set together; never combine two component allocations.
            if (!componentCacheHit) {
                ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.baseDecryptMs);
                Diagnostics::ScopedDmaCallsite dmaTag(
                    Diagnostics::DmaCallsite::EntityBaseDecrypt);
#include "Game/EntityMaintenance/ComponentRefreshStep.inl"
                constexpr double kBaseDecryptSlowCallThresholdMs = 50.0;
                auto decryptBase = [&](uint64_t parent,
                                       uint32_t type,
                                       const OW::EntityHeaderSnapshot* snapshot,
                                       bool fallback = false) {
                    ++pipelineStats.baseDecryptAttemptCount;
                    BaseDecryptCycleKey decryptKey{ parent, type };
                    auto keyIt = baseDecryptCycleKeyCounts.find(decryptKey);
                    if (keyIt == baseDecryptCycleKeyCounts.end()) {
                        keyIt = baseDecryptCycleKeyCounts.emplace(decryptKey, 0).first;
                        ++pipelineStats.baseDecryptUniqueKeyCount;
                    } else {
                        ++pipelineStats.baseDecryptDuplicateKeyCount;
                    }
                    const size_t keyCount = ++keyIt->second;
                    if (keyCount > pipelineStats.baseDecryptMaxDuplicateKeyCount) {
                        pipelineStats.baseDecryptMaxDuplicateKeyCount = keyCount;
                        pipelineStats.baseDecryptMaxDuplicateKeyType = type;
                        pipelineStats.baseDecryptMaxDuplicateKeyParent = parent;
                    }
                    if (fallback)
                        ++pipelineStats.baseDecryptFallbackAttemptCount;
                    const auto decryptStartedAt = std::chrono::steady_clock::now();
                    const uint64_t value = OW::DecryptComponent(parent, type, snapshot, true);
                    const double decryptElapsedMs = static_cast<double>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - decryptStartedAt).count()) / 1000.0;
                    if (decryptElapsedMs >= kBaseDecryptSlowCallThresholdMs)
                        ++pipelineStats.baseDecryptSlowCallCount;
                    if (decryptElapsedMs > pipelineStats.baseDecryptMaxCallMs) {
                        pipelineStats.baseDecryptMaxCallMs = decryptElapsedMs;
                        pipelineStats.baseDecryptMaxCallType = type;
                        pipelineStats.baseDecryptMaxCallParent = parent;
                        pipelineStats.baseDecryptMaxCallSuccess = value != 0;
                    }
                    if (value) {
                        ++pipelineStats.baseDecryptSuccessCount;
                        if (fallback)
                            ++pipelineStats.baseDecryptFallbackSuccessCount;
                    } else {
                        ++pipelineStats.baseDecryptFailCount;
                        if (fallback)
                            ++pipelineStats.baseDecryptFallbackFailCount;
                    }
                    return value;
                };
#include "Game/EntityMaintenance/CacheRebuild.inl"
                // A completed component transaction never appends cold fields
                // to its final verification visit. The next hot cycle uses it.
                if(resumableCn && !componentCommitIsMemoryOnly)continue;
            }

            using ColdStage=OW::EntityMaintenance::ColdStage;
            auto& coldRecord=*cacheIt->second;
            const DWORD coldNow=GetTickCount();
            uint32_t coldDue=0;
            const auto markCold=[&](ColdStage stage,bool due){if(due)coldDue|=OW::EntityMaintenance::StageBit(stage);};
            auto skeletonIdentityOwner=coldRecord.entity;
            coldRecord.ApplyBases(skeletonIdentityOwner);
            const auto coldHero=coldRecord.heroValid?coldRecord.heroId:coldRecord.entity.HeroID;
            const bool coldIsLocal = coldRecord.angle != 0;
            const bool coldIsEnemy = coldRecord.confirmedTeam.known ? coldRecord.isEnemy : !coldIsLocal;
            const auto coldSkillIntervalForSlot=[&](size_t slot){
                return OW::EntityMaintenance::SkillCadencePolicy::IntervalForSlotMs(
                    slot, coldHero, coldIsEnemy, coldIsLocal,
                    skillObservationNeeds.Fast(coldHero),
                    V2::Alerts::ObserveSkillHero(coldHero),
                    V2::Alerts::ObserveUltimateHero(coldHero),
                    OW::Config::ult);
            };
            // When Phase 3 dual-thread split is active, steady-state Identity, Skill, LocalSkill,
            // HeroSignal, and Stealth probes are owned by entity_cold_thread via RCU handoff.
            // Cycle-1 initializingBody still resolves essentialIdentity + essentialTeam immediately
            // so hero-swap deduplication and admission stay zero-latency.
            markCold(ColdStage::Identity,!dualThreadActive && coldRecord.stat && !coldRecord.participantIdentityValid &&
                (!coldRecord.participantIdentityUpdateTick || coldNow-coldRecord.participantIdentityUpdateTick>=1000));
            markCold(ColdStage::Skeleton,!coldRecord.angle && coldRecord.velocity && (!coldRecord.skeletonCache.valid ||
                coldRecord.skeletonCache.identity!=skeletonIdentityOwner.SkeletonIdentity()));
            markCold(ColdStage::TeamName,!coldRecord.teamUpdateTick ||
                coldNow-coldRecord.teamUpdateTick>=OW::kEntityDeadComponentRefreshMs);
            bool coldSkillDue = false;
            if (!dualThreadActive && coldRecord.skill) {
                for (size_t slot = 0; slot < coldRecord.skillDeadlines.size(); ++slot) {
                    if (coldRecord.skillDeadlines[slot].Due(coldNow, coldSkillIntervalForSlot(slot))) {
                        coldSkillDue = true;
                        break;
                    }
                }
            }
            markCold(ColdStage::Skill, coldSkillDue);
            markCold(ColdStage::LocalSkill,!dualThreadActive && coldRecord.angle && coldRecord.skill &&
                (!coldRecord.localSkillValid || coldNow-coldRecord.localSkillUpdateTick>=
                    (skillObservationNeeds.localSkills?25u:OW::kEntityLocalSkillIntervalMs)));
            markCold(ColdStage::HeroSignal,!dualThreadActive && OW::EntityMaintenance::CanObserveHeroSignals(coldRecord.angle!=0,
                skillObservationNeeds.heroSignals,skillObservationNeeds.localHero,coldHero,coldRecord.alive,
                coldHero==OW::eHero::HERO_DVA,coldRecord.link!=0,coldRecord.skill!=0) &&
                (!coldRecord.heroSkillSignalAttemptTick || coldNow-coldRecord.heroSkillSignalAttemptTick>=50));
            markCold(ColdStage::Stealth,!dualThreadActive && OW::EntityMaintenance::CanObserveStealth(coldHero==OW::eHero::HERO_SOMBRA,
                coldRecord.isEnemy,coldRecord.skill!=0) &&
                (!coldRecord.stealthAttemptTick || coldNow-coldRecord.stealthAttemptTick>=50));
            // Admission needs a current team and participant identity (when stat is present)
            // before optional names, skills and skeleton mapping, so swapped-hero bodies
            // resolve their participant_key on Cycle 1 and replace the old seat immediately.
            const bool initializingBody=needsReconciliation[i]!=0;
            const bool essentialIdentity=initializingBody && coldRecord.stat && !coldRecord.participantIdentityValid &&
                (!coldRecord.participantIdentityUpdateTick || coldNow-coldRecord.participantIdentityUpdateTick>=250);
            const bool essentialTeam=initializingBody && coldRecord.team && !coldRecord.confirmedTeam.known;
            const bool essentialSkeleton=initializingBody && OW::offset::UsesNativeModelGeometry() &&
                !coldRecord.angle && coldRecord.velocity && !coldRecord.skeletonCache.valid &&
                (coldRecord.skeletonCache.status==OW::Skeleton::ReadStatus::Empty ||
                 coldRecord.skeletonCache.status==OW::Skeleton::ReadStatus::LayoutChanged);
            const auto selectedCold=initializingBody
                ? (essentialTeam?ColdStage::TeamName:(essentialSkeleton?ColdStage::Skeleton:ColdStage::None))
                : coldRecord.coldSchedule.Select(coldDue);
            bool coldStarted=false;
            const auto startCold=[&](ColdStage stage) {
                if(essentialIdentity && stage==ColdStage::Identity) return true;
                if(essentialSkeleton && stage==ColdStage::Skeleton) return true;
                if(essentialTeam && stage==ColdStage::TeamName && !coldStarted) {coldStarted=true;return true;}
                if(coldStarted || !coldRecord.coldSchedule.Start(selectedCold,stage,maintenanceBudget,RuntimeTrace::NowUs()))return false;
                coldStarted=true;return true;
            };

            {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.entityCacheApplyMs);
            if (cacheIt->second->matchIdValid) {
                entity.match_id = cacheIt->second->matchId;
            } else {
                {
                    ScopedPipelinePhaseTimer matchIdTimer(pipelineStats.phase.entityCacheMatchIdMs);
                    const bool matchRead=componentSnapshot ? componentSnapshot->ReadParentOffset(offset::Entity_MatchId,entity.match_id) :
                        SDK->read_range(entity.address+offset::Entity_MatchId,&entity.match_id,sizeof(entity.match_id));
                    if(!matchRead || !entity.match_id) {
                        cacheIt->second->baseUpdateTick=0;
                        requestTopologyRescan(processLoopTick);
                        continue;
                    }
                }
                cacheIt->second->matchId = entity.match_id;
                cacheIt->second->matchIdValid = true;
            }
            RosterEntry& identityCache = *cacheIt->second;
            uint32_t controllerUid = 0;
            bool controllerRead = false;
            if (linkSnapshot) {
                controllerRead = linkSnapshot->ReadParentOffset(offset::Entity_MatchId, controllerUid);
            } else if (identityCache.participantControllerUidCached &&
                       identityCache.participantController == LinkParent &&
                       identityCache.participantControllerUid != 0 &&
                       identityCache.participantControllerCacheComponentParent == ComponentParent &&
                       identityCache.participantControllerCacheMatchId == entity.match_id &&
                       identityCache.participantControllerCacheActorGen == identityCache.entity.actor_generation &&
                       identityCache.participantControllerCacheBodyAuthRev == identityCache.entity.body_authority_revision &&
                       identityCache.participantControllerCacheEpoch == connectionEpoch &&
                       identityCache.participantControllerCacheScene == processSceneGeneration &&
                       identityCache.participantControllerCacheRegistryGen == processRegistry.generation) {
                controllerUid = identityCache.participantControllerUid;
                controllerRead = true;
            } else {
                controllerRead = SDK->read_range(LinkParent + offset::Entity_MatchId, &controllerUid, sizeof(controllerUid));
            }
            if (!controllerRead || !controllerUid) {
                identityCache.participantControllerUidCached = false;
                continue;
            }
            if (identityCache.participantController != LinkParent || identityCache.participantControllerUid != controllerUid) {
                if (identityCache.participantController && identityCache.entity.address) {
                    OW::RevokeEntityBodyObservation(identityCache.entity.address, identityCache.entity.actor_generation,
                        identityCache.entity.body_authority_revision);
                    identityCache.entity.body_valid = false;
                    identityCache.healthValid = false;
                }
                identityCache.participantKey = 0;
                identityCache.participantLabel.clear();
                identityCache.entity.battletag.clear();
                identityCache.participantIdentityValid = false;
                identityCache.participantIdentityUpdateTick = 0;
                identityCache.participantController = LinkParent;
                identityCache.participantControllerUid = controllerUid;
            }
            identityCache.participantControllerCacheComponentParent = ComponentParent;
            identityCache.participantControllerCacheMatchId = entity.match_id;
            identityCache.participantControllerCacheActorGen = identityCache.entity.actor_generation;
            identityCache.participantControllerCacheBodyAuthRev = identityCache.entity.body_authority_revision;
            identityCache.participantControllerCacheEpoch = connectionEpoch;
            identityCache.participantControllerCacheScene = processSceneGeneration;
            identityCache.participantControllerCacheRegistryGen = processRegistry.generation;
            identityCache.participantControllerUidCached = true;
            if (!identityCache.participantIdentityValid && identityCache.stat &&
                (identityCache.participantIdentityUpdateTick == 0 ||
                 processLoopTick - identityCache.participantIdentityUpdateTick >= (essentialIdentity ? 250u : 1000u)) &&
                (essentialIdentity || startCold(ColdStage::Identity))) {
                identityCache.participantIdentityUpdateTick = processLoopTick;
                std::string participantId;
                if(OW::ReadParticipantLabel(identityCache.stat,
                    [&](uint64_t at,void* out,size_t size){return SDK->read_range(at,out,size);},participantId)) {
                    identityCache.participantKey=OW::EntityRosterPolicy::ParticipantRosterKey(participantId);
                    identityCache.participantLabel=std::move(participantId);
                    identityCache.participantIdentityValid=true;
                }
            }
            entity.statcombase = identityCache.stat;
            entity.participant_key = identityCache.participantKey;
            entity.roster_key = entity.participant_key != 0
                ? entity.participant_key
                : makeRosterKey(entity.match_id, LinkParent, ComponentParent);
            // Participant collisions are resolved after the hot reads below; defer
            // their record write so a late dead actor cannot overwrite the winner.
            if (entity.participant_key == 0) {
                ScopedPipelinePhaseTimer recordTimer(pipelineStats.phase.entityCacheRecordUpdateMs);

            }

            cacheIt->second->ApplyBases(entity);
            if (progressLog) {
                Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu decrypt health=0x%llX link=0x%llX velocity=0x%llX hero=0x%llX bone=0x%llX angle=0x%llX.",
                    i,
                    static_cast<unsigned long long>(entity.HealthBase),
                    static_cast<unsigned long long>(entity.LinkBase),
                    static_cast<unsigned long long>(entity.VelocityBase),
                    static_cast<unsigned long long>(entity.HeroBase),
                    static_cast<unsigned long long>(entity.BoneBase),
                    static_cast<unsigned long long>(entity.AngleBase));
            }
            if (!entity.LinkBase) {
                cacheIt->second->baseUpdateTick = 0;
                processStats.linkBaseFail++;
                requestTopologyRescan(processLoopTick);
            }

            // Skip duplicates
            if (entity == lastentity) {
                processStats.duplicate++;
                continue;
            }
            lastentity = entity;
            }

            if (isBlockedLiveDuplicateClone(
                    ComponentParent,
                    LinkParent,
                    entity.participant_key,
                    cacheIt->second->participantLabel,
                    entity.match_id)) {
                continue;
            }

            RosterEntry& componentCache = *cacheIt->second;
            const auto hotAppliedItem=hotFieldBatchIndex.find(ComponentParent);
            const bool hotAlreadyApplied=componentCacheHit && hotAppliedItem!=hotFieldBatchIndex.end() && hotFieldBatchItems[hotAppliedItem->second].applied &&
                entity.roster_key==cacheIt->second->entity.roster_key && entity.participant_key==cacheIt->second->entity.participant_key;
            if(hotAlreadyApplied)entity=cacheIt->second->entity;
            bool refreshHealth = false;
            bool refreshHero = false;
            bool scatterVisibility = false;
            uint64_t visibilityValueAddress = 0;
            EntityHotFieldReads hotReads{};
            OW::velocity_fields_t velo_compo{};
            bool velocityRead = false;
            if(hotAlreadyApplied) {
                velo_compo=hotFieldBatchItems[hotAppliedItem->second].reads.velocity;
                velocityRead=true;
            }
            if(!hotAlreadyApplied) {
                if (isHealthLayoutBackedOff(componentCache, ComponentParent, entity.match_id,
                                            connectionEpoch, processSceneGeneration, processLoopTick)) {
                    invalidateBackedOffActorHealth(*cacheIt->second);
                    continue;
                }
            {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.entityHotFieldsMs);
            Diagnostics::ScopedDmaCallsite dmaTag(
                Diagnostics::DmaCallsite::EntityHotFields);
#include "Game/EntityMaintenance/HealthDue.inl"
            refreshHero =
                entity.HeroBase &&
                (!componentCache.heroValid ||
                 componentCache.heroUpdateTick == 0 ||
                 processLoopTick - componentCache.heroUpdateTick >= OW::kEntityHeroIntervalMs);
            const auto& activeOffsets = offset::Active();
            scatterVisibility =
                activeOffsets.VisibilityValueOffset != 0 &&
                entity.VisBase != 0 && componentCache.visibilitySample.Due(processLoopTick);
            visibilityValueAddress = scatterVisibility
                ? entity.VisBase + activeOffsets.VisibilityValueOffset
                : 0;
                bool hotReadsFromBatch = false;
                if (componentCacheHit) {
                    const auto hotBatchIt = hotFieldBatchIndex.find(ComponentParent);
                    if (hotBatchIt != hotFieldBatchIndex.end()) {
                        HotFieldBatchItem& item = hotFieldBatchItems[hotBatchIt->second];
                        if (item.linkParent == LinkParent) {
                            hotReads = item.reads;
                            hotReadsFromBatch = true;
                            if (item.viewDirectionBytes == sizeof(item.viewDirection))
                                entity.view_direction = item.viewDirection;
                            else if (entity.AngleBase && entity.AngleBase == cacheIt->second->entity.AngleBase)
                                entity.view_direction = cacheIt->second->entity.view_direction;
                            entity.body_observation_fence=item.bodyObservation.fence;
                            entity.body_absence_revision=item.bodyObservation.absence;
                            entity.read_started_tick_ms = item.readStartedTick;
                            entity.read_completed_tick_ms = item.readCompletedTick;
                        }
                    }
                }
                if (!hotReadsFromBatch && entity.AngleBase && entity.AngleBase == cacheIt->second->entity.AngleBase) {
                    entity.view_direction = cacheIt->second->entity.view_direction;
                }
                if (!hotReadsFromBatch) {
                    const auto observation=OW::CaptureEntityBodyObservation(ComponentParent);
                    entity.body_observation_fence=observation.fence;entity.body_absence_revision=observation.absence;
                    entity.read_started_tick_ms = GetTickCount();
                    hotReads = readHotFields(
                        hotFieldScatter,
                        entity.VelocityBase,
                        entity.VelocityBase != 0,
                        entity.HealthBase,
                        refreshHealth,
                        entity.HeroBase,
                        refreshHero,
                        visibilityValueAddress,
                        scatterVisibility);
                    entity.read_completed_tick_ms = GetTickCount();
                    entity.sample_time_us=RuntimeTrace::NowUs();
                }

#include "Game/EntityMaintenance/HotResults.inl"
            }

#include "Game/EntityMaintenance/HealthStep.inl"

            {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.entityRotationPositionMs);
            Diagnostics::ScopedDmaCallsite dmaTag(
                Diagnostics::DmaCallsite::EntityRotationPosition);
            entity.last_seen_tick_ms = processLoopTick;
            entity.missing_since_tick_ms = 0;
            entity.roster_state = entity.Alive
                ? OW::EntityRosterState::Fresh
                : OW::EntityRosterState::Dead;
            if (entity.roster_state == OW::EntityRosterState::Dead)
                sanitizeStaleRosterEntity(entity);

            // ---- Rotation ----
            bool rotationReadFromBatch = false;
            bool rotationAttemptedInBatch = false;
            entity.rotation_valid = false;
            {
                const auto hotBatchIt = hotFieldBatchIndex.find(ComponentParent);
                if (componentCacheHit && hotBatchIt != hotFieldBatchIndex.end()) {
                    HotFieldBatchItem& item = hotFieldBatchItems[hotBatchIt->second];
                    rotationAttemptedInBatch=item.linkParent==LinkParent;
                    if (item.reads.scatterOk && item.linkParent == LinkParent && item.RotationRead() && item.RotationGuarded()) {
                        entity.Rot = item.rotation;
                        rotationReadFromBatch = true;
                        entity.rotation_valid = true;
                    }
                }
            }
            if (!rotationReadFromBatch && !rotationAttemptedInBatch && entity.RotationBase) {
                entity.ReadSkeletonRotation(cacheIt->second->rotationLeaf);
            }

            // ---- Velocity / position / bones ----
            if (offset::UsesProtectedEntityLayout() && !velocityRead) {
                // A failed read cannot refresh coordinates from zero-padded
                // typed reads. The roster keeps the preceding sample's age.
                Diagnostics::RecordInvalidEntity();
                continue;
            }
            if (velocityRead) {
                entity.pos      = Vector3(velo_compo.location.x, velo_compo.location.y - 1.f, velo_compo.location.z);
                entity.velocity = Vector3(velo_compo.velocity.x, velo_compo.velocity.y, velo_compo.velocity.z);
                if(offset::UsesProtectedEntityLayout() && !OW::c_entity::IsPlausibleSpatialAnchor(entity.pos)) {
                    requestTopologyRescan(processLoopTick);
                    Diagnostics::RecordInvalidEntity();
                    continue;
                }
                entity.anchor_sample_tick_ms = entity.read_started_tick_ms;
                if(!OW::PresentationTiming::ObservationWindowFresh32(
                    entity.read_started_tick_ms,entity.read_completed_tick_ms,GetTickCount())) {
                    RuntimeTrace::Emit(RuntimeTrace::EntityReject,entity.address,entity.read_started_tick_ms,entity.read_completed_tick_ms,2);continue;
                }
            }
            if (!offset::UsesProtectedEntityLayout()) {
                XMFLOAT3 transformPosition{};
                if (cacheIt->second->transform &&
                    SDK->read_range(cacheIt->second->transform + 0x3D0, &transformPosition, sizeof(transformPosition))) {
                    const OW::Vector3 candidate(
                        transformPosition.x,
                        transformPosition.y,
                        transformPosition.z);
                    if (OW::c_entity::IsPlausibleSpatialAnchor(candidate))
                        entity.pos = candidate;
                }
                if (!OW::c_entity::IsPlausibleSpatialAnchor(entity.pos)) {
                    Diagnostics::RecordInvalidEntity();
                    continue;
                }
            }
            }

            // ---- Hero ID ----
            {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.heroMs);
            if (entity.HeroBase) {
                if (refreshHero) {
                    dmaFieldWindow.heroRequested++;
                    uint64_t heroId = hotReads.hero.heroid;
                    bool heroRead = hotReads.HeroRead();
                    if (heroRead) {
                        dmaFieldWindow.heroScatterHit++;
                        pipelineStats.hotScatterSuccessCount++;
                    } else if (hotReads.heroRequested && hotReads.scatterOk) {
                        dmaFieldWindow.heroScatterPartial++;
                        pipelineStats.hotScatterPartialCount++;
                    }
                    if (!heroRead) {
                        dmaFieldWindow.heroFallback++;
                        pipelineStats.hotScatterFallbackReadCount++;
                        heroRead =
                            SDK->read_range(entity.HeroBase + 0xD0, &heroId, sizeof(heroId));
                    }
                    if (heroRead) {
                        const uint64_t newHeroId = heroId;
                        if (offset::Active().componentTransform == offset::ComponentTransformMode::Cn155284 &&
                            !Cn155284::HeroId(newHeroId)) {
                            requestTopologyRescan(processLoopTick);

                            OW::RevokeEntityBodyObservation(cacheIt->second->entity.address,
                                cacheIt->second->entity.actor_generation,cacheIt->second->entity.body_authority_revision);
                            cacheIt->second->entity.body_valid=false;
                            componentCache.baseUpdateTick=0;
                            Diagnostics::RecordInvalidEntity();
                            continue;
                        }
                        if (newHeroId != 0) {
                            uint64_t previousHeroId = componentCache.heroValid
                                ? componentCache.heroId
                                : 0;
                            // A fresh component set already discarded the old rig and skills.
                            const bool heroChanged =
                                previousHeroId != 0 &&
                                previousHeroId != newHeroId;
                            if (heroChanged) {
                                ++lifecycleStats.componentCacheInvalidateHeroChangeCount;
                                requestTopologyRescan(processLoopTick);
                                RequestDiscoveryLinkProbe(LinkParent);
                                componentCache.heroValid = false;
                                componentCache.heroId = 0;
                                componentCache.heroUpdateTick = 0;
                                componentCache.visibilitySample = {};
                                componentCache.nameTeamValid = false;
                                componentCache.nameTeamUpdateTick = 0;
                                componentCache.skillDeadlines = {};
                                componentCache.skillValid = false;
                                componentCache.skillUpdateTick = 0;
                                componentCache.localSkillValid = false;
                                componentCache.localSkillUpdateTick = 0;
                                componentCache.heroName = "Unknown";
                                componentCache.skill1act = false;
                                componentCache.skillActiveTick = {};
                                componentCache.skill2act = false;
                                componentCache.ultimate = 0.0f;
                                componentCache.ultimateValid = false;
                                componentCache.displayUltimateTick = 0;
                                componentCache.displayCooldowns = {};
                                componentCache.cooldownTimers = {};
                                componentCache.skillRefreshCursor = 0;
                                componentCache.skillcd1 = 0.0f;
                                componentCache.skillcd2 = 0.0f;
                                componentCache.skeletonCache = OW::c_entity::SkeletonBoneCache{};
                                ++heroChangedThisCycle;
                                // Reconcile the complete component set before using the new hero's body.
                                componentCache.baseUpdateTick = 0;
                                OW::RevokeEntityBodyObservation(entity.address, cacheIt->second->entity.actor_generation,
                                    cacheIt->second->entity.body_authority_revision);
                                cacheIt->second->entity.body_valid=false;
                                if (OW::PipelineDebugEnabled()) {
                                    Diagnostics::Info("[PIPELINE] Stage 4 hero_change roster=0x%llX component=0x%llX old=0x%llX new=0x%llX.",
                                        static_cast<unsigned long long>(entity.roster_key),
                                        static_cast<unsigned long long>(ComponentParent),
                                        static_cast<unsigned long long>(previousHeroId),
                                        static_cast<unsigned long long>(newHeroId));
                                }
                                continue;
                            }
                            componentCache.heroId = newHeroId;
                            componentCache.heroValid = true;
                            entity.HeroID = newHeroId;
                        } else if (componentCache.heroValid) {
                            entity.HeroID = componentCache.heroId;
                        }
                        componentCache.heroUpdateTick = processLoopTick;
                    } else if (componentCache.heroValid) {
                        dmaFieldWindow.heroReadFail++;
                        entity.HeroID = componentCache.heroId;
                    } else {
                        dmaFieldWindow.heroReadFail++;
                        requestTopologyRescan(processLoopTick);
                    }
                } else {
                    entity.HeroID = componentCache.heroId;
                }
            } else {
                dmaFieldWindow.heroBaseMissing++;
                processStats.heroBaseMissing++;
                // Fallback: identify by MaxHealth
                if (entity.MaxHealth == 225) {
                    XMFLOAT3 temppos = velocityRead
                        ? velo_compo.location
                        : SDK->RPM<XMFLOAT3>(entity.VelocityBase + 0x380 + 0x50);
                    entity.head_pos = Vector3(temppos.x, temppos.y + 1.f, temppos.z);
                    entity.HeroID = 0x16dd; // TOBTERT
                    entity.neck_pos = entity.head_pos;
                    entity.chest_pos = entity.head_pos;
                    entity.pos = entity.neck_pos;
                } else if (entity.MaxHealth == 30) {
                    XMFLOAT3 temppos = velocityRead
                        ? velo_compo.location
                        : SDK->RPM<XMFLOAT3>(entity.VelocityBase + 0x380 + 0x50);
                    entity.head_pos = Vector3(temppos.x, temppos.y, temppos.z);
                    entity.HeroID = 0x16ee; // SYMTERT
                    entity.neck_pos = entity.head_pos;
                    entity.chest_pos = entity.head_pos;
                    entity.pos = entity.neck_pos;
                } else if (entity.MaxHealth == 1000) {
                    entity.HeroID = 0x16bb; // Bob
                } else if (offset::UsesProtectedEntityLayout() &&
                           std::fabs(entity.PlayerHealthMax - 200.0f) <= 5.0f) {
                    XMFLOAT3 temppos = velocityRead
                        ? velo_compo.location
                        : SDK->RPM<XMFLOAT3>(entity.VelocityBase + 0x380 + 0x50);
                    entity.HeroID = OW::eHero::HERO_TRAININGBOT4;
                    const float baseY = temppos.y - OW::offset::Velocity_LocationYBias;
                    entity.pos = Vector3(temppos.x, baseY, temppos.z);
                } else if (offset::UsesProtectedEntityLayout() &&
                           std::fabs(entity.PlayerHealthMax - 500.0f) <= 10.0f) {
                    XMFLOAT3 temppos = velocityRead
                        ? velo_compo.location
                        : SDK->RPM<XMFLOAT3>(entity.VelocityBase + 0x380 + 0x50);
                    entity.HeroID = OW::eHero::HERO_TRAININGBOT5;
                    const float baseY = temppos.y - OW::offset::Velocity_LocationYBias;
                    entity.pos = Vector3(temppos.x, baseY, temppos.z);
                } else {
                    dmaFieldWindow.heroFallbackFail++;
                    processStats.heroFallbackFail++;
                    requestTopologyRescan(processLoopTick);
                    Diagnostics::RecordInvalidEntity();
                    continue;
                }
            }
            }
            if (progressLog) {
                Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu hero=0x%llX health=%.1f pos=(%.2f,%.2f,%.2f).",
                    i,
                    static_cast<unsigned long long>(entity.HeroID),
                    entity.PlayerHealth,
                    entity.pos.X,
                    entity.pos.Y,
                    entity.pos.Z);
            }

            }
            const bool syntheticCnTrainingBot =
                offset::UsesProtectedEntityLayout() &&
                !entity.HeroBase &&
                OW::GameData::IsTrainingBotHeroId(entity.HeroID);

            if(startCold(ColdStage::Skeleton)) {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.skeletonMs);
            if (entity.VelocityBase &&
                entity.HeroID != 0x16dd &&
                entity.HeroID != 0x16ee &&
                !syntheticCnTrainingBot) {
                processStats.boneCandidates++;
                if (entity.BoneBase)
                    processStats.boneBaseNonZero++;

                ComponentBaseCache& skeletonSlowCache = *cacheIt->second;
                entity.connection_epoch = connectionEpoch;
                entity.scene_generation = processSceneGeneration;
                const auto& previousBody = cacheIt->second->entity;
                if (previousBody.address == entity.address && previousBody.LinkParent == entity.LinkParent &&
                    previousBody.HeroID == entity.HeroID && previousBody.match_id == entity.match_id &&
                    previousBody.body_absence_revision == entity.body_absence_revision && previousBody.Alive && entity.Alive)
                    entity.actor_generation = previousBody.actor_generation;
                constexpr double kSkeletonSlowCallThresholdMs = 50.0;
                auto recordSkeletonCall = [&](double elapsedMs,
                                              uint32_t op,
                                              uint64_t observedVelocityBoneData,
                                              bool cacheHit,
                                              bool success) {
                    if (elapsedMs >= kSkeletonSlowCallThresholdMs)
                        ++pipelineStats.skeletonSlowCallCount;
                    if (elapsedMs > pipelineStats.skeletonMaxCallMs) {
                        pipelineStats.skeletonMaxCallMs = elapsedMs;
                        pipelineStats.skeletonMaxCallOp = op;
                        pipelineStats.skeletonMaxCallHeroId = entity.HeroID;
                        pipelineStats.skeletonMaxCallEntity = entity.address;
                        pipelineStats.skeletonMaxCallBoneBase = entity.BoneBase;
                        pipelineStats.skeletonMaxCallVelocityBase = entity.VelocityBase;
                        pipelineStats.skeletonMaxCallVelocityBoneData = observedVelocityBoneData;
                        pipelineStats.skeletonMaxCallCacheHit = cacheHit;
                        pipelineStats.skeletonMaxCallCacheValid =
                            skeletonSlowCache.skeletonCache.valid;
                        pipelineStats.skeletonMaxCallFallback =
                            !skeletonSlowCache.skeletonCache.valid ||
                            skeletonSlowCache.skeletonCache.maxMappedIndex < 0;
                        pipelineStats.skeletonMaxCallMaxMappedIndex =
                            skeletonSlowCache.skeletonCache.maxMappedIndex;
                        pipelineStats.skeletonMaxCallSuccess = success;
                    }
                };

                uint64_t velocityBoneData = 0;
                if (velocityRead) {
                    velocityBoneData = velo_compo.bonedata;
                } else {
                    const auto velocityReadStartedAt = std::chrono::steady_clock::now();
                    velocityBoneData = SDK->RPM<uint64_t>(entity.VelocityBase + 0x8B0);
                    const double velocityReadMs = static_cast<double>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - velocityReadStartedAt).count()) /
                        1000.0;
                    pipelineStats.phase.skeletonVelocityReadMs += velocityReadMs;
                    recordSkeletonCall(velocityReadMs, 1, velocityBoneData, false, velocityBoneData != 0);
                }

                if (detailedProcessLog) {
                    Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu bone_start hero=0x%llX velocity=0x%llX bone=0x%llX vbd=0x%llX bones_base=0x%llX.",
                        i,
                        static_cast<unsigned long long>(entity.HeroID),
                        static_cast<unsigned long long>(entity.VelocityBase),
                        static_cast<unsigned long long>(entity.BoneBase),
                        static_cast<unsigned long long>(velocityBoneData),
                        0ull);
                }
                // Local actor skips skeleton/hitbox geometry in the hot batch; do not spend
                // maintenance DMA reads rebuilding a local bone-ID layout that is never consumed.
                const bool skipLocalSkeleton = entity.AngleBase != 0;
                const auto hotSkeletonItem=hotFieldBatchIndex.find(ComponentParent);
                const bool hotSkeletonCurrent=hotSkeletonItem!=hotFieldBatchIndex.end() && skeletonSlowCache.cachedSkeletonValid &&
                    skeletonSlowCache.skeletonUpdateTick==hotFieldBatchItems[hotSkeletonItem->second].readStartedTick;
                const bool rebuildSkeleton = !skipLocalSkeleton &&
                    (!skeletonSlowCache.skeletonCache.valid ||
                     skeletonSlowCache.skeletonCache.identity!=entity.SkeletonIdentity());
                const bool refreshSkeleton = rebuildSkeleton && consumeCycleBudget(skeletonRefreshBudget);
                if (offset::UsesNativeModelGeometry() && refreshSkeleton) {
                    // Rebuild only the binding here. The next hot batch supplies
                    // the model transform and joint poses from one observation.
                    entity.ClearSkeletonObservation();
                    skeletonSlowCache.cachedSkeletonValid = false;
                    skeletonSlowCache.cachedBotChestBoneValid = false;
                    skeletonSlowCache.skeletonUpdateTick = 0;
                    skeletonSlowCache.cachedModelShapes = {};
                    skeletonSlowCache.cachedNativeHitboxes = {};
                    skeletonSlowCache.nativeHitboxLayout = {};
                    if (entity.ConfirmSkeletonLayout(skeletonSlowCache.skeletonCache, velocityBoneData)) {
                        entity.ApplySkeletonMapping(skeletonSlowCache.skeletonCache);
                        entity.skeleton_status = OW::Skeleton::ReadStatus::AwaitingBatch;
                    } else {
                        entity.skeleton_status = skeletonSlowCache.skeletonCache.status;
                    }
                } else if (!refreshSkeleton) {
                    if(hotSkeletonCurrent && entity.HasBoneWorldTransform() && skeletonSlowCache.cachedSkeletonValid &&
                        OW::PresentationTiming::Fresh(skeletonSlowCache.skeletonUpdateTick,GetTickCount()) &&
                        skeletonSlowCache.skeletonCache.valid &&
                        skeletonSlowCache.skeletonCache.identity==entity.SkeletonIdentity()) {
                    entity.ApplySkeletonMapping(skeletonSlowCache.skeletonCache);
                    entity.skeleton_sample_tick_ms=skeletonSlowCache.skeletonUpdateTick;
                    entity.model_shapes = skeletonSlowCache.cachedModelShapes;
                    entity.native_hitboxes=skeletonSlowCache.cachedNativeHitboxes;
                    if(!entity.native_hitboxes.Matches(entity.VelocityBase,skeletonSlowCache.skeletonCache.revision))entity.native_hitboxes={};
                    if(!skeletonSlowCache.skeletonCache.valid ||
                        !entity.model_shapes.MatchesSkeleton(skeletonSlowCache.skeletonCache.revision) ||
                        entity.model_shapes.boneData != skeletonSlowCache.skeletonCache.boneData)entity.model_shapes={};
                    entity.skeleton_bones = skeletonSlowCache.cachedSkeletonBones;
                    entity.skeleton_bone_valid = skeletonSlowCache.cachedSkeletonBoneValid;
                    entity.cached_bot_chest_bone = skeletonSlowCache.cachedBotChestBone;
                    entity.cached_bot_chest_bone_valid =
                        skeletonSlowCache.cachedBotChestBoneValid;
                    if (entity.pos != OW::Vector3(0, 0, 0) &&
                        skeletonSlowCache.cachedSkeletonPos != OW::Vector3(0, 0, 0)) {
                        const OW::Vector3 skeletonDelta =
                            entity.pos - skeletonSlowCache.cachedSkeletonPos;
                        for (size_t boneIndex = 0;
                             boneIndex < entity.skeleton_bones.size();
                             ++boneIndex) {
                            if (entity.skeleton_bone_valid[boneIndex])
                                entity.skeleton_bones[boneIndex] += skeletonDelta;
                        }
                        if (entity.cached_bot_chest_bone_valid)
                            entity.cached_bot_chest_bone += skeletonDelta;
                    }
                    } else {
                        entity.ClearSkeletonObservation();
                        skeletonSlowCache.cachedSkeletonValid = false;
                    }
                } else {
                    const uint64_t previousCacheHits = skeletonSlowCache.skeletonCache.hits;
                    const DWORD skeletonReadStartedTick=GetTickCount();
                    const auto cacheSkeletonStartedAt = std::chrono::steady_clock::now();
                    entity.CacheSkeletonBones(
                        skeletonSlowCache.skeletonCache,
                        velocityBoneData,
                        !OW::offset::UsesProtectedEntityLayout());
                    const bool skeletonCacheHit = skeletonSlowCache.skeletonCache.hits > previousCacheHits;
                    if (skeletonCacheHit) ++pipelineStats.skeletonCacheHitCount;
                    else ++pipelineStats.skeletonCacheMissCount;
                    const double cacheSkeletonMs = static_cast<double>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - cacheSkeletonStartedAt).count()) /
                        1000.0;
                    pipelineStats.phase.skeletonCacheCallMs += cacheSkeletonMs;
                    const bool refreshedAnyBoneValid = entity.cached_bot_chest_bone_valid || std::any_of(
                        entity.skeleton_bone_valid.begin(),
                        entity.skeleton_bone_valid.end(),
                        [](bool valid) { return valid; });
                    recordSkeletonCall(
                        cacheSkeletonMs,
                        2,
                        velocityBoneData,
                        skeletonCacheHit,
                        refreshedAnyBoneValid);
                    if (skeletonSlowCache.skeletonCache.valid &&
                        skeletonSlowCache.skeletonCache.maxMappedIndex >= 0) {
                        constexpr size_t kObservedBoneStride = 0x30;
                        pipelineStats.skeletonBlockReadBytes +=
                            kObservedBoneStride *
                            static_cast<size_t>(
                                skeletonSlowCache.skeletonCache.maxMappedIndex) +
                            sizeof(XMFLOAT3);
                    }

                    entity.model_shapes = skeletonSlowCache.cachedModelShapes;
                    if(!skeletonSlowCache.skeletonCache.valid ||
                        !entity.model_shapes.MatchesSkeleton(skeletonSlowCache.skeletonCache.revision) ||
                        entity.model_shapes.boneData != skeletonSlowCache.skeletonCache.boneData)entity.model_shapes={};
                    skeletonSlowCache.cachedSkeletonBones = entity.skeleton_bones;
                    skeletonSlowCache.cachedSkeletonBoneValid =
                        entity.skeleton_bone_valid;
                    skeletonSlowCache.cachedSkeletonPos = entity.pos;
                    skeletonSlowCache.cachedBotChestBone =
                        entity.cached_bot_chest_bone;
                    skeletonSlowCache.cachedBotChestBoneValid =
                        entity.cached_bot_chest_bone_valid;
                    skeletonSlowCache.cachedSkeletonValid = refreshedAnyBoneValid;
                    entity.skeleton_sample_tick_ms=refreshedAnyBoneValid ? skeletonReadStartedTick : 0;
                    skeletonSlowCache.skeletonUpdateTick = entity.skeleton_sample_tick_ms;
                }

                if (entity.debugHeadBoneData)
                    processStats.velocityBoneDataNonZero++;
                if (entity.debugHeadBonePtr)
                    processStats.boneDataPtrNonZero++;
                if (entity.debugHeadBonesBase)
                    processStats.bonesBaseNonZero++;
                if (entity.debugHeadBoneIdTable)
                    processStats.velocityBoneIdTableNonZero++;
                const bool boneCountValid =
                    entity.debugHeadBoneCount > 0 &&
                    entity.debugHeadBoneCount <= OW::c_entity::kMaxBoneIdCount;
                if (boneCountValid)
                    processStats.velocityBoneCountValid++;
                if (entity.debugHeadLookupResolved)
                    processStats.velocityBoneIdTableReadable++;
                if (entity.debugHeadIdFound)
                    processStats.velocityBoneHeadIdFound++;

                if (processStats.sampleBoneAddress == 0 ||
                    (entity.AngleBase && !sampledBoneCandidateHasAngle)) {
                    processStats.sampleBoneAddress = entity.address;
                    processStats.sampleVelocityBase = entity.VelocityBase;
                    processStats.sampleBoneBase = entity.BoneBase;
                    processStats.sampleVelocityBoneData = entity.debugHeadBoneData;
                    processStats.sampleBoneDataPtr = entity.debugHeadBonePtr;
                    processStats.sampleBonesBase = entity.debugHeadBonesBase;
                    processStats.sampleBoneIdTable = entity.debugHeadBoneIdTable;
                    processStats.sampleBoneCount = static_cast<int>(entity.debugHeadBoneCount);
                    processStats.sampleBoneIdTableReadable = entity.debugHeadLookupResolved ? 1 : 0;
                    processStats.sampleBoneHeadIndex = entity.debugHeadMappedIndex;
                    sampledBoneCandidateHasAngle = entity.AngleBase != 0;
                }
                if (detailedProcessLog) {
                    Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu bone_done head_res=%d id=%d local=%d world=%d idx=%d head=(%.2f,%.2f,%.2f).",
                        i,
                        entity.debugHeadLookupResolved ? 1 : 0,
                        entity.debugHeadIdFound ? 1 : 0,
                        entity.debugHeadLocalNonZero ? 1 : 0,
                        entity.debugHeadWorldNonZero ? 1 : 0,
                        entity.debugHeadMappedIndex,
                        entity.debugHeadWorld.X,
                        entity.debugHeadWorld.Y,
                        entity.debugHeadWorld.Z);
                }
                if (detailedProcessLog) {
                    processStats.headProbeCandidates++;
                    if (entity.debugHeadLookupResolved)
                        processStats.headProbeResolved++;
                    if (entity.debugHeadIdFound)
                        processStats.headProbeIdFound++;
                    if (entity.debugHeadLocalFinite)
                        processStats.headProbeLocalFinite++;
                    if (entity.debugHeadLocalNonZero)
                        processStats.headProbeLocalNonZero++;
                    if (entity.debugHeadWorldNonZero)
                        processStats.headProbeWorldNonZero++;
                    if (entity.debugHeadLookupException)
                        processStats.headProbeExceptions++;

                    const float posDist = cameraLocation.DistTo(entity.pos);
                    const bool nearCameraByPosition = std::isfinite(posDist) && posDist <= 3.0f;
                    if (nearCameraByPosition) {
                        processStats.headProbeNearCandidates++;
                        if (entity.debugHeadWorldNonZero)
                            processStats.headProbeNearWorldNonZero++;
                    } else {
                        processStats.headProbeFarCandidates++;
                        if (entity.debugHeadWorldNonZero)
                            processStats.headProbeFarWorldNonZero++;
                    }

                    if (entity.debugHeadWorldNonZero && processStats.sampleHeadGoodAddress == 0) {
                        const float headDist = cameraLocation.DistTo(entity.debugHeadWorld);
                        processStats.sampleHeadGoodAddress = entity.address;
                        processStats.sampleHeadGoodHeroId = entity.HeroID;
                        processStats.sampleHeadGoodMappedIndex = entity.debugHeadMappedIndex;
                        processStats.sampleHeadGoodLocalXCm = toCentimeters(entity.debugHeadLocal.x);
                        processStats.sampleHeadGoodLocalYCm = toCentimeters(entity.debugHeadLocal.y);
                        processStats.sampleHeadGoodLocalZCm = toCentimeters(entity.debugHeadLocal.z);
                        processStats.sampleHeadGoodWorldXCm = toCentimeters(entity.debugHeadWorld.X);
                        processStats.sampleHeadGoodWorldYCm = toCentimeters(entity.debugHeadWorld.Y);
                        processStats.sampleHeadGoodWorldZCm = toCentimeters(entity.debugHeadWorld.Z);
                        processStats.sampleHeadGoodDistanceCm = std::isfinite(headDist)
                            ? static_cast<int>(headDist * 100.0f)
                            : -1;
                    }

                    if ((!entity.debugHeadWorldNonZero || !entity.debugHeadIdFound ||
                         !entity.debugHeadLocalFinite || !entity.debugHeadLocalNonZero) &&
                        processStats.sampleHeadBadAddress == 0) {
                        processStats.sampleHeadBadAddress = entity.address;
                        processStats.sampleHeadBadHeroId = entity.HeroID;
                        processStats.sampleHeadBadBoneData = entity.debugHeadBoneData;
                        processStats.sampleHeadBadBonesBase = entity.debugHeadBonesBase;
                        processStats.sampleHeadBadBonePtr = entity.debugHeadBonePtr;
                        processStats.sampleHeadBadBoneIdTable = entity.debugHeadBoneIdTable;
                        processStats.sampleHeadBadMappedIndex = entity.debugHeadMappedIndex;
                        processStats.sampleHeadBadBoneCount = static_cast<int>(entity.debugHeadBoneCount);
                        processStats.sampleHeadBadLocalXCm = toCentimeters(entity.debugHeadLocal.x);
                        processStats.sampleHeadBadLocalYCm = toCentimeters(entity.debugHeadLocal.y);
                        processStats.sampleHeadBadLocalZCm = toCentimeters(entity.debugHeadLocal.z);
                    }
                }
                const bool anyBoneValid = std::any_of(
                    entity.skeleton_bone_valid.begin(),
                    entity.skeleton_bone_valid.end(),
                    [](bool valid) { return valid; });
                if (anyBoneValid)
                    processStats.skeletonAnyValid++;
                if (entity.skeleton_bone_valid[0]) entity.head_pos = entity.skeleton_bones[0];
                if (entity.skeleton_bone_valid[1]) entity.neck_pos = entity.skeleton_bones[1];
                if (entity.skeleton_bone_valid[2]) entity.chest_pos = entity.skeleton_bones[2];
                if (entity.skeleton_bone_valid[0])
                    processStats.skeletonHeadValid++;
            }
            }
            // Skipping a cold stage never copies an unverified old skeleton into
            // a new observation. An already-applied hot skeleton stays intact.
            entity.ApplySkeletonCoreAnchors();

            RosterEntry& slowCache = *cacheIt->second;
            const auto teamNamePhaseStartedAt = std::chrono::steady_clock::now();
            constexpr double kTeamNameSlowCallThresholdMs = 50.0;
            auto recordTeamNameCall = [&](double elapsedMs, uint32_t op, bool success) {
                if (elapsedMs >= kTeamNameSlowCallThresholdMs)
                    ++pipelineStats.teamNameSlowCallCount;
                if (elapsedMs > pipelineStats.teamNameMaxCallMs) {
                    pipelineStats.teamNameMaxCallMs = elapsedMs;
                    pipelineStats.teamNameMaxCallOp = op;
                    pipelineStats.teamNameMaxCallHeroId = entity.HeroID;
                    pipelineStats.teamNameMaxCallLinkBase = entity.LinkBase;
                    pipelineStats.teamNameMaxCallTeamBase = entity.TeamBase;
                    pipelineStats.teamNameMaxCallSuccess = success;
                }
            };
            const DWORD slowNow = GetTickCount();
            const bool runTeamName=startCold(ColdStage::TeamName);
            bool refreshNameTeam =
                !slowCache.nameTeamValid ||
                slowNow - slowCache.nameTeamUpdateTick >= OW::kEntityTeamNameIntervalMs;
            // Hero names (including the skeleton-form D.Va branch below) are
            // local lookup work. New admission must not wait behind a DMA budget.
            // Every skill slot (0, 1, 2) is always read; cadence classification only
            // adjusts polling interval for non-monitored heroes (never skips slots).
            const bool skillIsLocal = entity.AngleBase != 0 || slowCache.angle != 0;
            const bool skillIsEnemy = slowCache.confirmedTeam.known
                ? (entity.Team || slowCache.isEnemy)
                : !skillIsLocal;
            const auto skillIntervalForSlot = [&](size_t slot) {
                return OW::EntityMaintenance::SkillCadencePolicy::IntervalForSlotMs(
                    slot, entity.HeroID, skillIsEnemy, skillIsLocal,
                    skillObservationNeeds.Fast(entity.HeroID),
                    V2::Alerts::ObserveSkillHero(entity.HeroID),
                    V2::Alerts::ObserveUltimateHero(entity.HeroID),
                    OW::Config::ult);
            };
            size_t skillField = slowCache.skillRefreshCursor % 3;
            bool refreshSkillStatus = false;
            for (size_t offset = 0; offset < 3; ++offset) {
                const size_t candidate = (slowCache.skillRefreshCursor + offset) % 3;
                if (slowCache.skillDeadlines[candidate].Due(slowNow, skillIntervalForSlot(candidate))) {
                    skillField = candidate;
                    refreshSkillStatus = true;
                    break;
                }
            }
            if(refreshSkillStatus && !startCold(ColdStage::Skill))refreshSkillStatus=false;
            if (refreshSkillStatus && !consumeCycleBudget(skillRefreshBudget))
                refreshSkillStatus = false;
            const bool refreshLocalSkillStatus =
                (!slowCache.localSkillValid ||
                slowNow - slowCache.localSkillUpdateTick >=
                    ((skillObservationNeeds.localSkills || entity.HeroID == OW::eHero::HERO_HANJO)
                        ? 25u : OW::kEntityLocalSkillIntervalMs));
            std::string name;
            if (refreshNameTeam) {
                const auto heroLookupStartedAt = std::chrono::steady_clock::now();
                name = entity.HeroID == OW::eHero::HERO_DVA
                    ? (entity.skeleton_form == OW::SkeletonSemantics::Form::DvaPilot ? "Hana" : "D.Va")
                    : OW::GetHeroEngNames(entity.HeroID, entity.LinkBase);
                const double heroLookupMs = static_cast<double>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - heroLookupStartedAt).count()) / 1000.0;
                pipelineStats.phase.teamNameHeroLookupMs += heroLookupMs;
                recordTeamNameCall(heroLookupMs, 1, !name.empty());
            } else {
                name = slowCache.heroName;
            }
            if (name.empty())
                name = "Unknown";

            if (entity.skeleton_form == OW::SkeletonSemantics::Form::DvaMech)
                entity.imort = false;

            if (detailedProcessLog && processStats.boneCandidates > 0) {
                Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu post_bone_adjust.", i);
            }

            // ---- BattleTag (optional) ----
            if (BattleTagRuntimeEnabled()) {
                const auto battleTagStartedAt = std::chrono::steady_clock::now();
                if (slowCache.participantIdentityValid && entity != localCycleSnapshot)
                    entity.battletag = slowCache.participantLabel;
                const double battleTagMs = static_cast<double>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - battleTagStartedAt).count()) / 1000.0;
                pipelineStats.phase.teamNameBattleTagMs += battleTagMs;
                recordTeamNameCall(battleTagMs, 3, entity.statcombase != 0);
            }
            if (detailedProcessLog && processStats.boneCandidates > 0) {
                Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu post_battletag.", i);
            }

            // ---- Team ----
            if (runTeamName && (!componentCache.teamUpdateTick ||
                slowNow-componentCache.teamUpdateTick>=OW::kEntityDeadComponentRefreshMs)) {
                dmaFieldWindow.teamRefresh++;
                const auto teamReadStartedAt = std::chrono::steady_clock::now();
                const auto key=entity.GetTeamComparisonKey();
                const auto* teamIdentity=cycleDiscoveries.Find(entity.address,entity.LinkParent,slowNow);
                const bool paired=teamIdentity && teamIdentity->match==entity.match_id && teamIdentity->hero==entity.HeroID;
                const bool confirmed=componentCache.confirmedTeam.Observe(key,
                    paired?entity.LinkParent:0,paired?entity.match_id:0);
                componentCache.teamUpdateTick=slowNow;
                if(!confirmed)requestTopologyRescan(slowNow);
                const double teamReadMs = static_cast<double>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - teamReadStartedAt).count()) / 1000.0;
                pipelineStats.phase.teamNameTeamReadMs += teamReadMs;
                recordTeamNameCall(teamReadMs, 4, confirmed);
            }
            entity.team_known=componentCache.confirmedTeam.known;
            entity.team_key=entity.team_known?componentCache.confirmedTeam.key:0;
            entity.Team=entity.team_known && localCycleSnapshot.team_known &&
                (entity.team_key==(1u<<0x1B) || entity.team_key!=localCycleSnapshot.team_key);
            if(OW::GameData::IsFriendlyTrainingBotHeroId(entity.HeroID))entity.Team=false;
            slowCache.isEnemy=entity.Team;
            pipelineStats.phase.teamNameMs += static_cast<double>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - teamNamePhaseStartedAt).count()) / 1000.0;

            // ---- Visibility: independent deadline, exact reads, bounded sample age ----
            // Both read paths use the active profile's visibility decoder.
            if(!hotAlreadyApplied) {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.visibilityMs);
            if (entity.VisBase && componentCache.visibilitySample.Due(processLoopTick)) {
                DWORD visibilityStarted = scatterVisibility && hotReads.visibilityRequested
                    ? entity.read_started_tick_ms : GetTickCount();
                uint64_t rawVis = 0;
                bool rawVisRead = false;
                if (scatterVisibility) {
                    dmaFieldWindow.visibilityRequested++;
                    rawVis = hotReads.visibilityRaw;
                    rawVisRead = hotReads.VisibilityRead();
                    if (rawVisRead) {
                        dmaFieldWindow.visibilityScatterHit++;
                        pipelineStats.hotScatterSuccessCount++;
                        pipelineStats.visibilityScatterHitCount++;
                    } else {
                        if (hotReads.visibilityRequested && hotReads.scatterOk) {
                            dmaFieldWindow.visibilityScatterPartial++;
                            pipelineStats.hotScatterPartialCount++;
                        }
                        dmaFieldWindow.visibilityFallback++;
                        pipelineStats.hotScatterFallbackReadCount++;
                        pipelineStats.visibilityFallbackCount++;
                        visibilityStarted = GetTickCount();
                        rawVisRead = SDK->read_range(
                            visibilityValueAddress,
                            &rawVis,
                            sizeof(rawVis));
                        if (!rawVisRead)
                            dmaFieldWindow.visibilityReadFail++;
                    }
                } else {
                    rawVis = OW::DecryptVis(entity.VisBase, &rawVisRead);
                }

                if (!rawVisRead)
                    rawVis = 0;
                else if (scatterVisibility)
                    rawVis = OW::DecodeVisibilityRaw(rawVis);
                componentCache.visibilitySample.Commit(rawVis, rawVisRead, visibilityStarted, GetTickCount());
                entity.Vis = componentCache.visibilitySample.Visible(GetTickCount());
                slowCache.vis = entity.Vis;
                if (rawVis != 0 && rawVis != 1) {
                    dmaFieldWindow.visibilityAnomaly++;
                    Diagnostics::Aim("visibility.anomaly raw=%llu addr=0x%llX hero=0x%llX visbase=0x%llX",
                        static_cast<unsigned long long>(rawVis),
                        static_cast<unsigned long long>(entity.address),
                        static_cast<unsigned long long>(entity.HeroID),
                        static_cast<unsigned long long>(entity.VisBase));
                }
            } else if (syntheticCnTrainingBot) {
                entity.Vis = true;
                slowCache.vis = true;
            } else if (entity.VisBase) {
                entity.Vis = componentCache.visibilitySample.Visible(GetTickCount());
                slowCache.vis = entity.Vis;
            } else {
                entity.Vis = slowCache.vis = false;
                componentCache.visibilitySample = {};
                dmaFieldWindow.visibilityBaseMissing++;
            }
            }

            const auto cooldownRules = OW::CooldownTimers::ForHero(entity.HeroID);
            const std::array<uint64_t,3> ultimateIdentity{entity.HeroID,connectionEpoch,processSceneGeneration};
            if (slowCache.ultimateIdentity != ultimateIdentity) {
                slowCache.ultimateIdentity = ultimateIdentity;
                slowCache.ultimateValid = false;
                slowCache.displayUltimateTick = 0;
                slowCache.ultimate = 0;
            }
            // A rebuilt temporary entity has not yet inherited the admitted body generation.
            const std::array<uint64_t,4> cooldownIdentity{entity.HeroID, slowCache.entity.actor_generation,
                connectionEpoch, processSceneGeneration};
            if (slowCache.cooldownIdentity != cooldownIdentity ||
                entity.roster_state == OW::EntityRosterState::Dead) {
                slowCache.cooldownIdentity = cooldownIdentity;
                slowCache.cooldownTimers = {};
                slowCache.displayCooldowns = {};
                slowCache.skillActiveTick = {};
            }
            auto observeSkill = [&](size_t activeSlot) {
                bool readable = false;
                const bool active = OW::IsSkillActive(entity.SkillBase + 0x40, 0,
                    activeSlot == 0 ? 0x28E3 : 0x28E9, &readable);
                if (readable) (activeSlot == 0 ? slowCache.skill1act : slowCache.skill2act) = active;
                slowCache.skillActiveTick[activeSlot] = readable ? slowNow : 0;
                const double now = OW::OverlayStatus::MonotonicSeconds();
                for (size_t slot = 0; slot < cooldownRules.size(); ++slot)
                    if (cooldownRules[slot].activeSlot == activeSlot)
                        slowCache.cooldownTimers[slot].Observe(active, readable, cooldownRules[slot], now, slowNow);
            };
            auto publishCooldowns = [&] {
                const double now = OW::OverlayStatus::MonotonicSeconds();
                for (size_t slot = 0; slot < cooldownRules.size(); ++slot)
                    slowCache.displayCooldowns[slot] = entity.SkillBase
                        ? slowCache.cooldownTimers[slot].Sample(now, slowNow, cooldownRules[slot])
                        : OW::OverlayStatus::CooldownSample{};
                entity.display_cooldowns = slowCache.displayCooldowns;
                slowCache.skillcd1 = slowCache.skillcd2 = 0;
                for (size_t slot = 0; slot < cooldownRules.size(); ++slot)
                    if (entity.display_cooldowns[slot].valid)
                        (cooldownRules[slot].activeSlot == 0 ? slowCache.skillcd1 : slowCache.skillcd2) =
                            entity.display_cooldowns[slot].Remaining(now);
            };
            // ---- Skills ----
            {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.skillMs);
            if (!refreshSkillStatus) {
                pipelineStats.skillSkippedNotDueCount++;
            } else if (entity.SkillBase) {
                pipelineStats.skillDueCount++;
                dmaFieldWindow.skillRefresh++;
                if (detailedProcessLog && processStats.boneCandidates > 0) {
                    Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu skill_start skill_base=0x%llX.",
                        i,
                        static_cast<unsigned long long>(entity.SkillBase));
                }
                switch (skillField) {
                case 0:
                    observeSkill(0);
                    break;
                case 1:
                    observeSkill(1);
                    break;
                case 2:
                {
                    float ultimate = 0.0f;
                    if (entity.Alive && OW::TryReadUlt(entity.SkillBase + 0x40, 0, 0x1e32, ultimate) &&
                        std::isfinite(ultimate)) {
                        slowCache.ultimate = ultimate;
                        slowCache.ultimateValid = true;
                        slowCache.displayUltimateTick = slowNow;
                    } else {
                        // Keep the last successful sample within its freshness window.
                    }
                    break;
                }
                }
                slowCache.skillDeadlines[skillField].Schedule(GetTickCount(), skillIntervalForSlot(skillField));
                slowCache.skillRefreshCursor = (skillField + 1) % 3;
                pipelineStats.skillReadCount++;
                if (slowCache.skillRefreshCursor == 0) {
                    slowCache.skillUpdateTick = slowNow;
                    slowCache.skillValid = true;
                }
                if (detailedProcessLog && processStats.boneCandidates > 0) {
                    Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu skill_done.", i);
                }
            }
            entity.skill1act = slowCache.skill1act;
            entity.skill2act = slowCache.skill2act;
            entity.skill_active_tick_ms = entity.SkillBase ? slowCache.skillActiveTick : std::array<uint32_t, 2>{};
            applyCachedUltimateToEntity(entity, slowCache);
            publishCooldowns();
            entity.skillcd1 = slowCache.skillcd1;
            entity.skillcd2 = slowCache.skillcd2;
            entity.display_cooldowns = entity.SkillBase ? slowCache.displayCooldowns
                : std::array<OW::OverlayStatus::CooldownSample, 2>{};
            }

            // The scalar observation has its own identity and age. Skipping its
            // turn cannot renew a previous body's stealth or observation time.
            const std::array<uint64_t,10> stealthIdentity{entity.address,entity.LinkParent,entity.match_id,
                entity.SkillBase,entity.HeroID,slowCache.entity.actor_generation,connectionEpoch,
                processSceneGeneration,entity.body_absence_revision,slowCache.entity.body_authority_revision};
            if(slowCache.stealthIdentity!=stealthIdentity) {
                slowCache.stealthIdentity=stealthIdentity;slowCache.stealthSampleTick=0;
                slowCache.stealthAttemptTick=0;slowCache.stealthKnown=false;slowCache.stealthActive=false;
            }
            entity.sombraStealthKnown=false;entity.sombraStealth=false;
            if (OW::EntityMaintenance::CanObserveStealth(entity.HeroID==OW::eHero::HERO_SOMBRA,
                entity.Team,entity.SkillBase!=0) && startCold(ColdStage::Stealth)) {
                slowCache.stealthAttemptTick=GetTickCount();
                __m128 query{};uint16_t ids[15]={0,0x7C5};query.m128_u64[1]=entity.SkillBase+0x40+0xD0;
                const auto skill=OW::FnSkillStruct(&query,ids);uint8_t active=0;
                slowCache.stealthKnown=skill&&SDK->read_range(skill+0x48,&active,sizeof(active))&&active<=1;
                slowCache.stealthActive=slowCache.stealthKnown&&active==1;
                slowCache.stealthSampleTick=slowCache.stealthKnown?GetTickCount():0;
            }
            if(entity.HeroID==OW::eHero::HERO_SOMBRA && entity.Team && entity.SkillBase) {
                const DWORD stealthNow = GetTickCount();
                const bool directKnown = slowCache.stealthKnown && slowCache.stealthSampleTick &&
                    DWORD(stealthNow - slowCache.stealthSampleTick) <= 100;
                const bool directActive = directKnown && slowCache.stealthActive;

                // Pure 1106 11B14E..11B23A rule: Translocator (slot 1 / 0x28E9) active
                // or within the 5-second post-Translocator stealth window (duration >= 5 && duration - current < 5).
                const bool translocatorActKnown = slowCache.skillActiveTick[1] != 0 &&
                    DWORD(stealthNow - slowCache.skillActiveTick[1]) <= 1000;
                const bool translocatorActive = translocatorActKnown && slowCache.skill2act;
                const float translocatorDuration = cooldownRules[1].seconds;
                const bool translocatorCdKnown = entity.display_cooldowns[1].valid;
                const float translocatorCurrent = translocatorCdKnown
                    ? entity.display_cooldowns[1].Remaining(OW::OverlayStatus::MonotonicSeconds())
                    : -1.0f;
                const bool translocatorStealthWindow =
                    translocatorCdKnown &&
                    translocatorCurrent >= 0.0f &&
                    translocatorDuration >= 5.0f &&
                    (translocatorDuration - translocatorCurrent) < 5.0f;
                const bool pureKnown = translocatorActKnown || translocatorCdKnown;
                const bool pureActive = translocatorActive || translocatorStealthWindow;

                entity.sombraStealthKnown = directKnown || pureKnown;
                entity.sombraStealth = directActive || pureActive;
                entity.Vis = entity.Vis && !entity.sombraStealth;
                slowCache.vis = entity.Vis;
            }

            // ---- Player controller / local entity detection ----
            // AngleBase is produced from the PlayerController component and is
            // the primary local-player anchor. Camera proximity remains a
            // secondary diagnostic fallback.
            {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.localSelectMs);
            if (entity.AngleBase && hasRenderableAnchor(entity)) {
                if (detailedProcessLog && processStats.boneCandidates > 0) {
                    Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu local_start angle=0x%llX.",
                        i,
                        static_cast<unsigned long long>(entity.AngleBase));
                }
                localStats.angleCandidates++;
                const bool headIsZero = entity.head_pos == Vector3(0, 0, 0);
                const bool positionIsNonZero = entity.pos != Vector3(0, 0, 0);
                if (headIsZero)
                    localStats.zeroHeadCandidates++;
                if (positionIsNonZero)
                    localStats.nonZeroPositionCandidates++;

                float dist = cameraLocation.DistTo(entity.head_pos);
                const int distanceCm = std::isfinite(dist)
                    ? static_cast<int>(dist * 100.0f + 0.5f)
                    : -1;

                const std::string& localHeroName = name;
                if (localHeroName != "Unknown")
                    localStats.namedCandidates++;

                // Log MatchId cross-reference on first cycle (diagnostic only)
                if (matchIdLogEnabled) {
                    const uint32_t eMatchId = entity.match_id;
                    if (eMatchId != 0) {
                        Diagnostics::Info("[MATCHID] entity=0x%llX MatchId=0x%08X(%u) hero=%s angle=0x%llX dist=%.1fm.",
                            static_cast<unsigned long long>(entity.address),
                            static_cast<unsigned int>(eMatchId),
                            static_cast<unsigned int>(eMatchId),
                            localHeroName.c_str(),
                            static_cast<unsigned long long>(entity.AngleBase),
                            static_cast<double>(dist));
                    }
                }
                // Track proximity stats
                if (dist <= 1.f)
                    localStats.nearCameraCandidates++;
                if (distanceCm >= 0 &&
                    (localStats.bestDistanceCm < 0 || distanceCm < localStats.bestDistanceCm)) {
                    localStats.bestDistanceCm = distanceCm;
                    localStats.bestAddress = entity.address;
                    localStats.bestHeroId = entity.HeroID;
                    localStats.bestAngleBase = entity.AngleBase;
                    localStats.bestHealth = static_cast<int>(entity.PlayerHealth + 0.5f);
                    localStats.bestHeadXCm = std::isfinite(entity.head_pos.X) ? static_cast<int>(entity.head_pos.X * 100.0f) : 0;
                    localStats.bestHeadYCm = std::isfinite(entity.head_pos.Y) ? static_cast<int>(entity.head_pos.Y * 100.0f) : 0;
                    localStats.bestHeadZCm = std::isfinite(entity.head_pos.Z) ? static_cast<int>(entity.head_pos.Z * 100.0f) : 0;
                    localStats.bestPosXCm = std::isfinite(entity.pos.X) ? static_cast<int>(entity.pos.X * 100.0f) : 0;
                    localStats.bestPosYCm = std::isfinite(entity.pos.Y) ? static_cast<int>(entity.pos.Y * 100.0f) : 0;
                    localStats.bestPosZCm = std::isfinite(entity.pos.Z) ? static_cast<int>(entity.pos.Z * 100.0f) : 0;
                }

                // Selection priority:
                // 1. First AngleBase candidate (only local has PlayerController)
                // 2. Proximity fallback (within 1m + known name)
                const bool isNearCamera = dist <= 1.f;
                const bool hasKnownName = localHeroName != "Unknown";
                const bool shouldSelectLocal =
                    localStats.selected == 0 ||
                    (isNearCamera && hasKnownName);

                if (shouldSelectLocal) {
                    const bool needsHeroSignals = OW::EntityMaintenance::CanObserveHeroSignals(entity.AngleBase!=0,
                        skillObservationNeeds.heroSignals,skillObservationNeeds.localHero,entity.HeroID,entity.Alive,
                        entity.HeroID==OW::eHero::HERO_DVA,entity.LinkBase!=0,entity.SkillBase!=0);
                    const std::array<uint64_t,10> signalIdentity{entity.HeroID,entity.SkillBase,
                        slowCache.entity.actor_generation,connectionEpoch,processSceneGeneration,
                        entity.address,entity.LinkParent,entity.match_id,entity.body_absence_revision,entity.LinkBase};
                    if (slowCache.heroSkillSignalIdentity != signalIdentity) {
                        slowCache.heroSkillSignals = {};
                        slowCache.heroSkillScalarCache.Reset();
                        slowCache.localChargeCache.Reset();
                        slowCache.heroSkillSignalAttemptTick = 0;
                        slowCache.localChargeAttemptTick = 0;
                        slowCache.localChargeCapAttemptTick = 0;
                        slowCache.localAmmoAttemptTick = 0;
                        slowCache.localReloadAttemptTick = 0;
                        slowCache.reloading = false;
                        slowCache.heroSkillSignalIdentity = signalIdentity;
                    }
                    const auto readLocalRange = [](uint64_t address, void* bytes, size_t size) {
                        return OW::SDK->read_range(address, bytes, size);
                    };
                    if (!needsHeroSignals) {
                        slowCache.heroSkillSignals.lucioSong = -1;
                        slowCache.heroSkillSignals.mercyBeamKnown = false;
                        slowCache.heroSkillSignals.mercyBeamConnected = false;
                        slowCache.heroSkillSignals.mercyTargetId = 0;
                        slowCache.heroSkillSignals.dvaMechKnown = false;
                        slowCache.heroSkillSignals.dvaInMech = false;
                        slowCache.heroSkillSignals.dvaMechTick = 0;
                        slowCache.heroSkillScalarCache.Reset();
                        slowCache.heroSkillSignalAttemptTick = 0;
                    } else if ((!slowCache.heroSkillSignalAttemptTick ||
                        uint32_t(slowNow-slowCache.heroSkillSignalAttemptTick) >= 50) && startCold(ColdStage::HeroSignal)) {
                        slowCache.heroSkillSignalAttemptTick = slowNow;
                        if (entity.HeroID == OW::eHero::HERO_LUCIO) {
                            slowCache.heroSkillSignals.lucioSong = OW::HeroSkillSignals::ReadLucioSong(entity.SkillBase,readLocalRange,&slowCache.heroSkillScalarCache);
                            if (slowCache.heroSkillSignals.lucioSong >= 0) slowCache.heroSkillSignals.sampledTick = slowNow;
                        } else if (entity.HeroID == OW::eHero::HERO_MERCY) {
                            __m128 context{}; context.m128_u64[1] = entity.SkillBase + 0x110;
                            uint16_t ids[2]{0,0x217};
                            const auto targetState = OW::FnSkillStruct(&context,ids);
                            auto mercy = OW::HeroSkillSignals::ReadMercyBeam(entity.SkillBase,targetState,readLocalRange,&slowCache.heroSkillScalarCache);
                            if (mercy.mercyBeamKnown && OW::FnSkillStruct(&context,ids) == targetState) {
                                slowCache.heroSkillSignals.mercyBeamKnown = true;
                                slowCache.heroSkillSignals.mercyBeamConnected = mercy.mercyBeamConnected;
                                slowCache.heroSkillSignals.mercyTargetId = mercy.mercyTargetId;
                                slowCache.heroSkillSignals.sampledTick = slowNow;
                            } else {
                                if (mercy.mercyBeamKnown) slowCache.heroSkillScalarCache.Reset();
                                slowCache.heroSkillSignals.mercyBeamKnown = false;
                                slowCache.heroSkillSignals.mercyBeamConnected = false;
                                slowCache.heroSkillSignals.mercyTargetId = 0;
                            }
                        } else if (entity.HeroID == OW::eHero::HERO_DVA) {
                            slowCache.heroSkillSignals.dvaMechKnown = OW::HeroSkillSignals::ReadDvaMech(
                                entity.LinkBase, slowCache.heroSkillSignals.dvaInMech, readLocalRange);
                            if (slowCache.heroSkillSignals.dvaMechKnown) slowCache.heroSkillSignals.dvaMechTick = slowNow;
                        }
                    }

                    // Dedicated fast 16ms local weapon charge / 30ms ammo / 40ms reload paths.
                    // In Phase 3 dual-thread mode these execute on entity_cold_thread via RCU handoff.
                    if (!dualThreadActive) {
                    const bool isChargeHero =
                        entity.HeroID == OW::eHero::HERO_HANJO ||
                        entity.HeroID == OW::eHero::HERO_WIDOWMAKER ||
                        entity.HeroID == OW::eHero::HERO_SOJOURN;
                    if (isChargeHero && entity.Alive && entity.SkillBase != 0 &&
                        (!slowCache.localChargeAttemptTick ||
                         static_cast<uint32_t>(slowNow - slowCache.localChargeAttemptTick) >= 16u)) {
                        slowCache.localChargeAttemptTick = slowNow;
                        float fraction = -1.0f;
                        bool ok = OW::HeroSkillSignals::ReadLocalWeaponCharge(
                            entity.HeroID, entity.SkillBase, slowNow,
                            slowCache.localChargeCache, fraction, readLocalRange);
                        if (!ok && entity.HeroID == OW::eHero::HERO_WIDOWMAKER) {
                            float legacy = -1.0f;
                            if ((OW::TryReadSkillTypedValue(entity.SkillBase + 0x40, 0xB, 0x2567, legacy) ||
                                 OW::TryReadUlt(entity.SkillBase + 0x40, 0xB, 0x2567, legacy)) &&
                                std::isfinite(legacy) && legacy >= 0.0f && legacy <= 1.05f) {
                                fraction = legacy;
                                ok = true;
                            }
                        } else if (!ok && entity.HeroID == OW::eHero::HERO_HANJO) {
                            float legacy = -1.0f;
                            if ((OW::TryReadSkillTypedValue(entity.SkillBase + 0x40, 0xB, 0x2A5, legacy) ||
                                 OW::TryReadUlt(entity.SkillBase + 0x40, 0xB, 0x2A5, legacy)) &&
                                std::isfinite(legacy) && legacy >= 0.0f && legacy <= 1.05f) {
                                fraction = legacy;
                                ok = true;
                            }
                        }
                        if (entity.HeroID == OW::eHero::HERO_SOJOURN &&
                            (!slowCache.localChargeCapAttemptTick ||
                             static_cast<uint32_t>(slowNow - slowCache.localChargeCapAttemptTick) >= 200u)) {
                            slowCache.localChargeCapAttemptTick = slowNow;
                            float maxCap = 100.0f;
                            if (OW::TryReadSkillTypedValue(entity.SkillBase + 0x40, 0xD, 0x3CB, maxCap) &&
                                std::isfinite(maxCap) && maxCap >= 100.0f && maxCap <= 200.0f) {
                                slowCache.heroSkillSignals.weaponChargeMax = maxCap;
                                slowCache.heroSkillSignals.sojournRailMaxCharge = maxCap;
                            }
                        } else if (entity.HeroID != OW::eHero::HERO_SOJOURN) {
                            slowCache.heroSkillSignals.weaponChargeMax = 100.0f;
                        }
                        if (ok) {
                            slowCache.heroSkillSignals.weaponCharge = fraction;
                            slowCache.heroSkillSignals.weaponChargeKnown = true;
                            slowCache.heroSkillSignals.weaponChargeTick = slowNow;
                            slowCache.heroSkillSignals.sampledTick = slowNow;
                            if (entity.HeroID == OW::eHero::HERO_SOJOURN) {
                                slowCache.heroSkillSignals.sojournRailCharge = fraction;
                                slowCache.heroSkillSignals.sojournRailChargeKnown = true;
                                slowCache.heroSkillSignals.sojournRailChargeTick = slowNow;
                            }
                        } else if (slowCache.heroSkillSignals.weaponChargeTick &&
                                   static_cast<uint32_t>(slowNow - slowCache.heroSkillSignals.weaponChargeTick) > 250u) {
                            slowCache.heroSkillSignals.weaponCharge = -1.0f;
                            slowCache.heroSkillSignals.weaponChargeKnown = false;
                            if (entity.HeroID == OW::eHero::HERO_SOJOURN) {
                                slowCache.heroSkillSignals.sojournRailCharge = -1.0f;
                                slowCache.heroSkillSignals.sojournRailChargeKnown = false;
                            }
                        }
                    }

                    // Cached 30ms local ammo telemetry (skip infinite-ammo heroes like Hanzo/Rein/D.Va/Sigma/Brig/Moira).
                    const bool hasFiniteAmmo =
                        entity.HeroID != OW::eHero::HERO_HANJO &&
                        entity.HeroID != OW::eHero::HERO_REINHARDT &&
                        entity.HeroID != OW::eHero::HERO_DVA &&
                        entity.HeroID != OW::eHero::HERO_SIGMA &&
                        entity.HeroID != OW::eHero::HERO_BRIGITTE &&
                        entity.HeroID != OW::eHero::HERO_MOIRA;
                    if (hasFiniteAmmo && entity.Alive && entity.SkillBase != 0 &&
                        (!slowCache.localAmmoAttemptTick ||
                         static_cast<uint32_t>(slowNow - slowCache.localAmmoAttemptTick) >= 30u)) {
                        slowCache.localAmmoAttemptTick = slowNow;
                        int ammo = -1;
                        if (OW::TryReadAutoIndexedAmmo(entity.SkillBase, ammo)) {
                            slowCache.heroSkillSignals.localAmmo = ammo;
                            slowCache.heroSkillSignals.localAmmoKnown = true;
                            slowCache.heroSkillSignals.localAmmoTick = slowNow;
                        } else if (slowCache.heroSkillSignals.localAmmoTick &&
                                   static_cast<uint32_t>(slowNow - slowCache.heroSkillSignals.localAmmoTick) > 300u) {
                            slowCache.heroSkillSignals.localAmmo = -1;
                            slowCache.heroSkillSignals.localAmmoKnown = false;
                        }
                    }
                    // Dedicated <=40ms cached local reloading telemetry (eliminates direct DMA from Aimbot/HeroSkills).
                    if (entity.Alive && entity.SkillBase != 0 &&
                        (!slowCache.localReloadAttemptTick ||
                         static_cast<uint32_t>(slowNow - slowCache.localReloadAttemptTick) >= 40u)) {
                        slowCache.localReloadAttemptTick = slowNow;
                        bool reloadReadable = false;
                        const bool reloadingNow = OW::IsSkillActivate1(
                            entity.SkillBase + 0x40, 0, 0x4BF, &reloadReadable);
                        if (reloadReadable) {
                            slowCache.reloading = reloadingNow;
                            slowCache.heroSkillSignals.reloading = reloadingNow;
                            slowCache.heroSkillSignals.reloadingKnown = true;
                            slowCache.heroSkillSignals.reloadingTick = slowNow;
                        } else if (slowCache.heroSkillSignals.reloadingTick &&
                                   static_cast<uint32_t>(slowNow - slowCache.heroSkillSignals.reloadingTick) > 300u) {
                            slowCache.reloading = false;
                            slowCache.heroSkillSignals.reloading = false;
                            slowCache.heroSkillSignals.reloadingKnown = false;
                        }
                    } else if (!entity.Alive) {
                        slowCache.reloading = false;
                        slowCache.heroSkillSignals.reloading = false;
                        slowCache.heroSkillSignals.reloadingKnown = false;
                    }
                    } // if (!dualThreadActive)
                    entity.hero_skill_signals = slowCache.heroSkillSignals;
                    if (refreshLocalSkillStatus && entity.SkillBase && startCold(ColdStage::LocalSkill)) {
                        pipelineStats.skillDueCount++;
                        dmaFieldWindow.skillRefresh++;
                        switch (slowCache.localSkillRefreshCursor % 3) {
                        case 0: observeSkill(0); break;
                        case 1: observeSkill(1); break;
                        default:
                        {
                            float ultimate = 0.0f;
                            if (entity.Alive && OW::TryReadUlt(entity.SkillBase + 0x40, 0, 0x1e32, ultimate) &&
                                std::isfinite(ultimate)) {
                                slowCache.ultimate = ultimate;
                                slowCache.ultimateValid = true;
                                slowCache.displayUltimateTick = slowNow;
                            } else {
                                // Keep the last successful sample within its freshness window.
                            }
                            slowCache.skillValid = true;
                            slowCache.skillUpdateTick = slowNow;
                            break;
                        }
                        }
                        ++slowCache.localSkillRefreshCursor;
                        pipelineStats.skillReadCount++;
                        slowCache.localSkillUpdateTick = slowNow;
                        slowCache.localSkillValid = true;
                    }
                    entity.skill1act = slowCache.skill1act;
                    entity.skill2act = slowCache.skill2act;
                    entity.skill_active_tick_ms = slowCache.skillActiveTick;
                    publishCooldowns();
                    applyCachedUltimateToEntity(entity, slowCache);
                    if (detailedProcessLog) {
                        Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu local_select skillcd1_start skill_base=0x%llX hero=%s.",
                            i,
                            static_cast<unsigned long long>(entity.SkillBase),
                            localHeroName.c_str());
                    }
                    entity.skillcd1 = slowCache.skillcd1;
                    if (detailedProcessLog) {
                        Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu local_select skillcd1_done value=%.3f.",
                            i,
                            entity.skillcd1);
                    }
                    if (detailedProcessLog) {
                        Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu local_select skillcd2_start.", i);
                    }
                    entity.skillcd2 = slowCache.skillcd2;
                    if (detailedProcessLog) {
                        Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu local_select skillcd2_done value=%.3f.",
                            i,
                            entity.skillcd2);
                    }
                    localStats.selected++;
                    localStats.selectedAddress = entity.address;
                    localStats.selectedHeroId = entity.HeroID;
                    localStats.selectedAngleBase = entity.AngleBase;
                    localStats.selectedHealth = static_cast<int>(entity.PlayerHealth + 0.5f);
                    if (detailedProcessLog) {
                        Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu local_select reload_start.", i);
                    }
                    OW::Config::reloading = slowCache.reloading;
                    if (detailedProcessLog) {
                        Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu local_select reload_done.", i);
                    }
                    entity.Team = false;
                    slowCache.isEnemy = false;
                }
                if (detailedProcessLog && processStats.boneCandidates > 0) {
                    Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu local_done selected=%zu.",
                        i, localStats.selected);
                }
            }
            }

            // Add to list if valid
            if (refreshNameTeam) {
                slowCache.heroName = name;
                slowCache.nameTeamUpdateTick = slowNow;
                slowCache.nameTeamValid = true;
            }
            if (detailedProcessLog && processStats.boneCandidates > 0) {
                Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu name_start.", i);
            }
            if (detailedProcessLog && processStats.boneCandidates > 0) {
                Diagnostics::Info("[PIPELINE] Stage 4 progress idx=%zu name_done name=%s.", i, name.c_str());
            }
            if (name.rfind("Hero_", 0) == 0) {
                processStats.nameUnknown++;
                recordNameUnknownSample(entity, ComponentParent, LinkParent, name);
            }
            const bool hasRenderablePosition =
                !OW::offset::UsesProtectedEntityLayout() || hasRenderableAnchor(entity);
            const bool scanSeenThisCycle =
                rawScanSeenComponents.find(ComponentParent) != rawScanSeenComponents.end();
            const bool scanMissHotRead =
                scanMissHotReadComponents.find(ComponentParent) != scanMissHotReadComponents.end();
            if(OW::ProcessConnection::ConnectionEpoch()!=connectionEpoch ||
                OW::EntitySceneGeneration()!=processSceneGeneration || OW::offset::ActiveProfile()!=runtimeProfile ||
                !OW::AcceptEntityRegistry(processRegistry) ||
                OW::EntityBodyAbsenceRevision(entity.address)!=entity.body_absence_revision)continue;
            if(hotAlreadyApplied && entity.body_valid && !OW::EntityBodyCurrent(
                {entity.address,entity.LinkParent,entity.HeroID,entity.match_id,GetTickCount()},
                entity.actor_generation,entity.body_authority_revision,connectionEpoch,processSceneGeneration,
                entity.body_absence_revision))continue;
#include "Game/EntityMaintenance/ObservationCommit.inl"

        }

        }

        for (const uint64_t componentParent : scanMissHotReadComponents) {
            if (scanMissHotReadSucceededComponents.find(componentParent) ==
                scanMissHotReadSucceededComponents.end()) {
                ++lifecycleStats.entityRecordScanMissHotReadFailCount;
            }
        }

        bool firstRespawnScanDue = false;
        bool retryRespawnScanDue = false;
        for (const auto& rosterPair : entityRoster) {
            const RosterEntry& entry = *rosterPair.second;
            const auto due = OW::EntityRosterPolicy::ResolveRespawnRescanDue(
                entry.entity.roster_state != OW::EntityRosterState::Fresh,
                entry.respawnWatchStartedTick,
                entry.respawnFirstScanRequested,
                entry.respawnLastScanRequestTick,
                processLoopTick,
                OW::kEntityRespawnRescanDelayMs,
                OW::kEntityRespawnRescanRetryMs,
                OW::kEntityRespawnWatchMs);
            if (due == OW::EntityRosterPolicy::RespawnRescanDue::First) {
                firstRespawnScanDue = true;
            } else if (due == OW::EntityRosterPolicy::RespawnRescanDue::Retry) {
                retryRespawnScanDue = true;
            }
        }
        const bool respawnRequestIntervalReady =
            lastRespawnTopologyRescanRequestTick == 0 ||
            processLoopTick - lastRespawnTopologyRescanRequestTick >=
                OW::kEntityRespawnRescanRetryMs;
        if ((firstRespawnScanDue || retryRespawnScanDue) &&
            respawnRequestIntervalReady) {
            const bool requested = requestTopologyRescan(
                processLoopTick,
                true);
            if (requested) {
                lastRespawnTopologyRescanRequestTick = processLoopTick;
                for (auto& rosterPair : entityRoster) {
                    RosterEntry& entry = *rosterPair.second;
                    if (entry.entity.roster_state == OW::EntityRosterState::Fresh ||
                        entry.respawnWatchStartedTick == 0) {
                        continue;
                    }
                    const DWORD deadAge =
                        processLoopTick - entry.respawnWatchStartedTick;
                    if (deadAge < OW::kEntityRespawnRescanDelayMs) {
                        continue;
                    }
                    entry.respawnFirstScanRequested = true;
                    entry.respawnLastScanRequestTick = processLoopTick;
                }
            }
        }


        if (!OW::RuntimeWorkersRunning() || !OW::ProcessConnection::IsConnected() ||
            OW::ProcessConnection::ConnectionEpoch() != connectionEpoch ||
            OW::offset::ActiveProfile() != runtimeProfile) {
            continue;
        }

        const uint64_t tailNowUs = RuntimeTrace::NowUs();
        const bool hasTailSlack = !hasActiveHotBatch || cycleDeadline.CanStartQuantum(tailNowUs, 250);
        if (hasTailSlack) {
            if (!dualThreadActive)
                refreshAutoSensitivityCold(processLoopTick);
        }
        if (cycleDeadline.ShouldRunOutlineMaintenance(tailNowUs, hasActiveHotBatch, maintenanceBudgetUs, 250)) {
#include "Game/EntityMaintenance/Outlines.inl"
        }

        if (hasTailSlack) {
            // Swap processed entities
            if (!bootstrapFirst) runBootstrapBatch();
            bootstrapFirst = !bootstrapFirst;
        } else if (maintenanceBudgetUs > 0) {
            // Only alternate bootstrapFirst on cycles that actually received a maintenance
            // budget (e.g. anti-starvation floor), so even skip periods (k=4) cannot lock
            // bootstrapFirst to a single parity and starve bootstrap or entity maintenance.
            if (!bootstrapFirst && maintenanceBudget.CanStart(RuntimeTrace::NowUs()))
                runBootstrapBatch();
            bootstrapFirst = !bootstrapFirst;
        }

        // Publish lock-free Hot -> Cold actor work roster (every 8ms or immediately on topology/hero change).
        if (dualThreadActive) {
            uint64_t rosterSig = 14695981039346656037ull;
            auto mixSig = [&](uint64_t v) {
                rosterSig ^= v;
                rosterSig *= 1099511628211ull;
            };
            mixSig(connectionEpoch);
            mixSig(processSceneGeneration);
            mixSig(processRegistry.generation);
            mixSig(static_cast<uint64_t>(entityRoster.size()));
            for (const auto& [rKey, rPtr] : entityRoster) {
                if (!rPtr) continue;
                mixSig(rPtr->entity.address);
                mixSig(rPtr->entity.actor_generation);
                mixSig(rPtr->entity.HeroID);
                mixSig(rPtr->skill);
                mixSig(rPtr->entity.Alive ? 1ull : 0ull);
                mixSig(rPtr->isEnemy ? 1ull : 0ull);
                mixSig(rPtr->participantIdentityValid ? 1ull : 0ull);
            }
            const DWORD rosterNow = GetTickCount();
            const bool rosterChanged = rosterSig != lastColdWorkRosterSig;
            if (rosterChanged || lastColdWorkRosterPublishTick == 0 ||
                static_cast<DWORD>(rosterNow - lastColdWorkRosterPublishTick) >= 8u) {
                auto workRoster = std::make_shared<OW::EntityMaintenance::ColdActorWorkRoster>();
                workRoster->contextEpoch = connectionEpoch;
                workRoster->sceneGeneration = processSceneGeneration;
                workRoster->registryGeneration = processRegistry.generation;
                workRoster->profile = runtimeProfile;
                workRoster->skillNeeds = skillObservationNeeds;
                workRoster->ultHudEnabled = OW::Config::ult;
                workRoster->actors.reserve(entityRoster.size());
                for (const auto& [rKey, rPtr] : entityRoster) {
                    if (!rPtr || rPtr->entity.address == 0) continue;
                    const auto& e = rPtr->entity;
                    OW::EntityMaintenance::ColdActorDescriptor desc{};
                    desc.actorAddress = e.address;
                    desc.linkParent = e.LinkParent;
                    desc.actorGeneration = e.actor_generation;
                    desc.bodyAuthorityRevision = e.body_authority_revision;
                    desc.bodyAbsenceRevision = e.body_absence_revision;
                    desc.matchId = e.match_id;
                    desc.heroId = e.HeroID;
                    desc.skillBase = rPtr->skill ? rPtr->skill : e.SkillBase;
                    desc.statBase = rPtr->stat ? rPtr->stat : e.statcombase;
                    desc.linkBase = rPtr->link ? rPtr->link : e.LinkBase;
                    desc.angleBase = rPtr->angle ? rPtr->angle : e.AngleBase;
                    desc.alive = e.Alive;
                    desc.isLocal = (desc.angleBase != 0) || (localCycleSnapshot.address != 0 && e.address == localCycleSnapshot.address);
                    desc.confirmedTeamKnown = rPtr->confirmedTeam.known;
                    desc.isEnemy = desc.isLocal ? false : (desc.confirmedTeamKnown ? (e.Team || rPtr->isEnemy) : true);
                    desc.needsIdentity = (desc.statBase != 0 && !rPtr->participantIdentityValid);
                    workRoster->actors.push_back(desc);
                }
                coldBridge.PublishWorkRoster(std::move(workRoster));
                lastColdWorkRosterSig = rosterSig;
                lastColdWorkRosterPublishTick = rosterNow;
                if (rosterChanged) {
                    coldBridge.EnqueueUrgentRequest(OW::EntityMaintenance::ColdWorkRequest{
                        OW::EntityMaintenance::ColdWorkKind::ActorBootstrap,
                        connectionEpoch, processSceneGeneration, processRegistry.generation, runtimeProfile, 0, 0
                    });
                }
            }
        }

        const uint64_t coldTailNowUs = RuntimeTrace::NowUs();
        const uint64_t cameraAgeUs = OW::EntityMaintenance::CameraAgeTailGuard::SampleAgeUs(
            LastAcquisitionCameraSampleUs(), coldTailNowUs);
        cycleTelemetry.cameraAgeMs = static_cast<double>(cameraAgeUs) / 1000.0;
        if (OW::EntityMaintenance::CameraAgeTailGuard::ShouldRefreshAtTail(
                hasActiveHotBatch, LastAcquisitionCameraSampleUs(), coldTailNowUs)) {
            V2::Memory::DmaAdmissionController::ScopedContext hotDmaScope(V2::Memory::DmaReadClass::Hot);
            SampleAcquisitionCamera();
            cycleTelemetry.tailCameraRefreshed = true;
        }
        if (hasActiveHotBatch) {
            coldBridge.RecordHotCycle(std::chrono::steady_clock::now() > nextProcessTick);
        }
        const uint64_t coldFinishedUs = RuntimeTrace::NowUs();
        cycleTelemetry.coldMaintenanceMs =
            coldFinishedUs >= maintenanceStartedUs
                ? static_cast<double>(coldFinishedUs - maintenanceStartedUs) / 1000.0
                : 0.0;
        cycleTelemetry.coldTotalMs =
            coldFinishedUs >= coldStartedUs
                ? static_cast<double>(coldFinishedUs - coldStartedUs) / 1000.0
                : 0.0;
        const uint64_t dmaWaitAfterUs = mem.SnapshotAdmissionStats().totalWaitUs;
        cycleTelemetry.dmaWaitMs = dmaWaitAfterUs >= dmaWaitBeforeUs
            ? static_cast<double>(dmaWaitAfterUs - dmaWaitBeforeUs) / 1000.0
            : 0.0;
        if (hasActiveHotBatch) {
            phaseWindow.Record(cycleTelemetry);
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - measurementStart).count();
            if (elapsed >= 5.0 && measuredCycles > 0) {
                Diagnostics::Info("[UNDMA-V3] target_hz=%d hot_target_hz=%d cycles=%zu actual_cycle_hz=%.2f entities=%zu hot_mean_ms=%.3f hot_max_ms=%.3f",
                    V2::Acquisition::kTargetHz, targetHotHz, measuredCycles, measuredCycles / elapsed, hotFieldBatchItems.size(),
                    hotTotalMs / measuredCycles, hotMaxMs);
                Diagnostics::Info(
                    "[UNDMA-V3-PHASE-TIMING] cycles=%zu hot_prepare_ms=%.3f/%.3f cam_prepare_ms=%.3f/%.3f "
                    "field_exec_ms=%.3f/%.3f guard_prepare_ms=%.3f/%.3f guard_exec_ms=%.3f/%.3f "
                    "dma_wait_ms=%.3f/%.3f cold_total_ms=%.3f/%.3f cold_disc_ms=%.3f/%.3f cold_maint_ms=%.3f/%.3f "
                    "field_pages=%.1f/%zu guard_pages=%.1f/%zu field_reqs=%.1f/%zu guard_reqs=%.1f/%zu "
                    "reg_cap=%u cam_age_ms=%.2f/%.2f tail_cam=%llu",
                    phaseWindow.cycles,
                    phaseWindow.Mean(phaseWindow.hotPrepareSumMs), phaseWindow.hotPrepareMaxMs,
                    phaseWindow.Mean(phaseWindow.cameraPrepareSumMs), phaseWindow.cameraPrepareMaxMs,
                    phaseWindow.Mean(phaseWindow.fieldExecClearSumMs), phaseWindow.fieldExecClearMaxMs,
                    phaseWindow.Mean(phaseWindow.guardPrepareSumMs), phaseWindow.guardPrepareMaxMs,
                    phaseWindow.Mean(phaseWindow.guardExecClearSumMs), phaseWindow.guardExecClearMaxMs,
                    phaseWindow.Mean(phaseWindow.dmaWaitSumMs), phaseWindow.dmaWaitMaxMs,
                    phaseWindow.Mean(phaseWindow.coldTotalSumMs), phaseWindow.coldTotalMaxMs,
                    phaseWindow.Mean(phaseWindow.coldDiscoverySumMs), phaseWindow.coldDiscoveryMaxMs,
                    phaseWindow.Mean(phaseWindow.coldMaintenanceSumMs), phaseWindow.coldMaintenanceMaxMs,
                    phaseWindow.MeanCount(phaseWindow.fieldPagesSum), phaseWindow.fieldPagesMax,
                    phaseWindow.MeanCount(phaseWindow.guardPagesSum), phaseWindow.guardPagesMax,
                    phaseWindow.MeanCount(phaseWindow.fieldReqsSum), phaseWindow.fieldReqsMax,
                    phaseWindow.MeanCount(phaseWindow.guardReqsSum), phaseWindow.guardReqsMax,
                    phaseWindow.registryCapacityMax,
                    phaseWindow.Mean(phaseWindow.cameraAgeSumMs), phaseWindow.cameraAgeMaxMs,
                    static_cast<unsigned long long>(phaseWindow.tailCameraRefreshes));
                for (const auto& [address, count] : successfulSamples)
                    Diagnostics::Info("[UNDMA-V3-SAMPLE] entity=0x%llX samples=%llu hz=%.2f", address, count, count / elapsed);
                successfulSamples.clear();
                measuredCycles = 0;
                hotTotalMs = 0;
                hotMaxMs = 0;
                phaseWindow.Reset();
                measurementStart = std::chrono::steady_clock::now();
            }
        }
        RuntimeTrace::Emit(RuntimeTrace::SlowWork,RuntimeTrace::NowUs()-maintenanceStartedUs,tmp_entities.size());
        if(missingTransitionNeedsScan) {
            if (requestTopologyRescan(GetTickCount()) && dualThreadActive) {
                coldBridge.EnqueueUrgentRequest(OW::EntityMaintenance::ColdWorkRequest{
                    OW::EntityMaintenance::ColdWorkKind::ForceRescan,
                    connectionEpoch, processSceneGeneration, processRegistry.generation, runtimeProfile, 0, 0
                });
            }
            missingTransitionNeedsScan=false;
        }
        const size_t valid_count = std::count_if(entityRoster.begin(),entityRoster.end(),[&](const auto& item) {
            return item.second->seenThisCycle && item.second->entity.roster_state==OW::EntityRosterState::Fresh;
        });
        hpdy_entities = buildDynamicSnapshot();
        const size_t dynamic_count = hpdy_entities.size();
        processStats.validated = valid_count;
        processStats.dynamic = dynamic_count;
        std::vector<OW::c_entity> published_entities{};
        Diagnostics::RosterStats rosterStats{};
        size_t published_count = 0;
        {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.publishMs);
            if (!hotFramePublished)
                ++entityPublishSequence;
            rosterStats =
                publishRosterSnapshot(
                    GetTickCount(),
                    heroChangedThisCycle,
                    published_entities,
                    &lifecycleStats,
                    !hotFramePublished);
            published_count = hotFramePublished
                ? (rosterStats.fresh + rosterStats.dead + rosterStats.missing)
                : published_entities.size();
            if (!hotFramePublished && !OW::TargetingDetail::TryPublishEntitySnapshots(
                    std::move(published_entities),
                    std::move(hpdy_entities),
                    connectionEpoch,
                    published_count,&processRegistry,processSceneGeneration)) {
                continue;
            }
        }

        pipelineStats.rawCount = raw_entities.size();
        pipelineStats.validatedCount = valid_count;
        pipelineStats.publishedCount = published_count;
        dmaFieldWindow.cycles++;
        dmaFieldWindow.raw += raw_entities.size();
        dmaFieldWindow.validated += valid_count;
        dmaFieldWindow.published += published_count;
        dmaFieldWindow.linkBaseFail += processStats.linkBaseFail;
        dmaFieldWindow.nameUnknown += processStats.nameUnknown;
        dmaFieldWindow.boneCandidates += processStats.boneCandidates;
        dmaFieldWindow.skeletonAnyValid += processStats.skeletonAnyValid;
        dmaFieldWindow.skeletonHeadValid += processStats.skeletonHeadValid;
        const bool suspectStaleScan =
            (valid_count == 0 && !raw_entities.empty()) ||
            (previousProcessedValidCount > 0 && valid_count < previousProcessedValidCount);
        if (suspectStaleScan) {
            if (coldTopologyScanEnabled) {
                requestTopologyRescan(processLoopTick);
            } else {
                std::lock_guard<std::mutex> lock(g_mutex);
                OW::entity_fast_scan_until_tick = GetTickCount() + OW::kEntityFastRescanWindowMs;
            }
        }
        previousProcessedValidCount = valid_count;
        Diagnostics::SetEntityProcessStats(processStats);
        if(localStats.selected==0 && localCycleSnapshot.address && localCycleSnapshot.AngleBase &&
            OW::PresentationTiming::Fresh(localCycleSnapshot.anchor_sample_tick_ms,GetTickCount())) {
            localStats.selected=1;localStats.selectedAddress=localCycleSnapshot.address;
            localStats.selectedHeroId=localCycleSnapshot.HeroID;
            localStats.selectedAngleBase=localCycleSnapshot.AngleBase;
            localStats.selectedHealth=static_cast<int>(localCycleSnapshot.PlayerHealth+0.5f);
        }
        Diagnostics::SetLocalEntityStats(localStats);
        Diagnostics::SetRosterStats(rosterStats);
        maybeLogDmaFieldWindow(processLoopTick);
        if (matchIdLogEnabled)
            matchIdLogEnabled = false;
        finalizePipelineProcessStats(pipelineStats, pipelineDmaStart, pipelineCycleStartedAt);
        Diagnostics::Trace("Entity process cycle: valid=%zu hp_dynamic=%zu raw=%zu.",
            valid_count, dynamic_count, raw_entities.size());
        if (OW::PipelineDebugEnabled()) {
            const DWORD now = GetTickCount();
            const bool changed =
                lastLoggedRawCount != raw_entities.size() ||
                lastLoggedValidatedCount != valid_count;
            if (changed || now - lastProcessLogTick >= 1000) {
                Diagnostics::Info("[PIPELINE] Stage 4 entity processing raw=%zu validated=%zu hp_dynamic=%zu.",
                    raw_entities.size(), valid_count, dynamic_count);
                Diagnostics::Info("[PIPELINE] Stage 4 timing scan_ms=%lu process_ms=%lu health_ms=%lu team_name_ms=%lu skill_status_ms=%lu local_skill_ms=%lu visibility=scatter_cn_ne_with_fallback.",
                    static_cast<unsigned long>(OW::kEntityScanIntervalMs),
                    static_cast<unsigned long>(1000.0 / V2::Acquisition::kTargetHz),
                    static_cast<unsigned long>(OW::kEntityHealthIntervalMs),
                    static_cast<unsigned long>(OW::kEntityTeamNameIntervalMs),
                    static_cast<unsigned long>(OW::kEntitySkillStatusIntervalMs),
                    static_cast<unsigned long>(OW::kEntityLocalSkillIntervalMs));
                Diagnostics::Info("[PIPELINE] Stage 4 roster fresh=%zu dead=%zu missing=%zu expired=%zu hero_change=%zu published=%zu.",
                    rosterStats.fresh,
                    rosterStats.dead,
                    rosterStats.missing,
                    rosterStats.expired,
                    rosterStats.heroChanged,
                    published_count);
                if (suspectStaleScan) {
                    Diagnostics::Info("[PIPELINE] Stage 4 suspected stale scan/cache; fast rescan for %lu ms.",
                        static_cast<unsigned long>(OW::kEntityFastRescanWindowMs));
                }
                Diagnostics::Info("[PIPELINE] Stage 4 detail null=%zu duplicate=%zu health_base_fail=%zu link_base_fail=%zu hero_missing=%zu hero_fallback_fail=%zu name_unknown=%zu.",
                    processStats.nullPair,
                    processStats.duplicate,
                    processStats.healthBaseFail,
                    processStats.linkBaseFail,
                    processStats.heroBaseMissing,
                    processStats.heroFallbackFail,
                    processStats.nameUnknown);
                Diagnostics::Info("[PIPELINE] Stage 4 bone chain candidates=%zu bone_base=%zu vel_bonedata=%zu bone_ptr=%zu bones_base=%zu id_table=%zu count_ok=%zu table_read=%zu head_id=%zu skel_any=%zu skel_head=%zu sample addr=0x%llX velocity=0x%llX bone=0x%llX vel_bonedata=0x%llX bone_ptr=0x%llX bones_base=0x%llX id_table=0x%llX count=%d read=%d head_idx=%d.",
                    processStats.boneCandidates,
                    processStats.boneBaseNonZero,
                    processStats.velocityBoneDataNonZero,
                    processStats.boneDataPtrNonZero,
                    processStats.bonesBaseNonZero,
                    processStats.velocityBoneIdTableNonZero,
                    processStats.velocityBoneCountValid,
                    processStats.velocityBoneIdTableReadable,
                    processStats.velocityBoneHeadIdFound,
                    processStats.skeletonAnyValid,
                    processStats.skeletonHeadValid,
                    static_cast<unsigned long long>(processStats.sampleBoneAddress),
                    static_cast<unsigned long long>(processStats.sampleVelocityBase),
                    static_cast<unsigned long long>(processStats.sampleBoneBase),
                    static_cast<unsigned long long>(processStats.sampleVelocityBoneData),
                    static_cast<unsigned long long>(processStats.sampleBoneDataPtr),
                    static_cast<unsigned long long>(processStats.sampleBonesBase),
                    static_cast<unsigned long long>(processStats.sampleBoneIdTable),
                    processStats.sampleBoneCount,
                    processStats.sampleBoneIdTableReadable,
                    processStats.sampleBoneHeadIndex);
                Diagnostics::Info("[PIPELINE] Stage 4 head probe candidates=%zu resolved=%zu id_found=%zu local_finite=%zu local_nz=%zu world_nz=%zu exceptions=%zu near_pos=%zu/%zu far_pos=%zu/%zu.",
                    processStats.headProbeCandidates,
                    processStats.headProbeResolved,
                    processStats.headProbeIdFound,
                    processStats.headProbeLocalFinite,
                    processStats.headProbeLocalNonZero,
                    processStats.headProbeWorldNonZero,
                    processStats.headProbeExceptions,
                    processStats.headProbeNearWorldNonZero,
                    processStats.headProbeNearCandidates,
                    processStats.headProbeFarWorldNonZero,
                    processStats.headProbeFarCandidates);
                Diagnostics::Info("[PIPELINE] Stage 4 head sample good addr=0x%llX hero=0x%llX idx=%d local_cm=(%d,%d,%d) world_cm=(%d,%d,%d) dist_cm=%d.",
                    static_cast<unsigned long long>(processStats.sampleHeadGoodAddress),
                    static_cast<unsigned long long>(processStats.sampleHeadGoodHeroId),
                    processStats.sampleHeadGoodMappedIndex,
                    processStats.sampleHeadGoodLocalXCm,
                    processStats.sampleHeadGoodLocalYCm,
                    processStats.sampleHeadGoodLocalZCm,
                    processStats.sampleHeadGoodWorldXCm,
                    processStats.sampleHeadGoodWorldYCm,
                    processStats.sampleHeadGoodWorldZCm,
                    processStats.sampleHeadGoodDistanceCm);
                Diagnostics::Info("[PIPELINE] Stage 4 head sample bad addr=0x%llX hero=0x%llX idx=%d count=%d bonedata=0x%llX bones_base=0x%llX bone_ptr=0x%llX id_table=0x%llX local_cm=(%d,%d,%d).",
                    static_cast<unsigned long long>(processStats.sampleHeadBadAddress),
                    static_cast<unsigned long long>(processStats.sampleHeadBadHeroId),
                    processStats.sampleHeadBadMappedIndex,
                    processStats.sampleHeadBadBoneCount,
                    static_cast<unsigned long long>(processStats.sampleHeadBadBoneData),
                    static_cast<unsigned long long>(processStats.sampleHeadBadBonesBase),
                    static_cast<unsigned long long>(processStats.sampleHeadBadBonePtr),
                    static_cast<unsigned long long>(processStats.sampleHeadBadBoneIdTable),
                    processStats.sampleHeadBadLocalXCm,
                    processStats.sampleHeadBadLocalYCm,
                    processStats.sampleHeadBadLocalZCm);
                Diagnostics::Info("[PIPELINE] Stage 4 local angle_candidates=%zu near_camera=%zu named=%zu selected=%zu best_dist_cm=%d health=%d hero=0x%llX angle=0x%llX.",
                    localStats.angleCandidates,
                    localStats.nearCameraCandidates,
                    localStats.namedCandidates,
                    localStats.selected,
                    localStats.bestDistanceCm,
                    localStats.selectedHealth,
                    static_cast<unsigned long long>(localStats.selectedHeroId),
                    static_cast<unsigned long long>(localStats.selectedAngleBase));
                Diagnostics::Info("[PIPELINE] Stage 4 local coords zero_head=%zu nonzero_pos=%zu best addr=0x%llX hero=0x%llX angle=0x%llX health=%d head_cm=(%d,%d,%d) pos_cm=(%d,%d,%d) camera_cm=(%d,%d,%d).",
                    localStats.zeroHeadCandidates,
                    localStats.nonZeroPositionCandidates,
                    static_cast<unsigned long long>(localStats.bestAddress),
                    static_cast<unsigned long long>(localStats.bestHeroId),
                    static_cast<unsigned long long>(localStats.bestAngleBase),
                    localStats.bestHealth,
                    localStats.bestHeadXCm,
                    localStats.bestHeadYCm,
                    localStats.bestHeadZCm,
                    localStats.bestPosXCm,
                    localStats.bestPosYCm,
                    localStats.bestPosZCm,
                    localStats.cameraXCm,
                    localStats.cameraYCm,
                    localStats.cameraZCm);
                lastLoggedRawCount = raw_entities.size();
                lastLoggedValidatedCount = valid_count;
                lastProcessLogTick = now;
            }
        }
        recordEntityCycle();
    }
    coldBridge.NotifyWake();
#ifndef UNLEASHED_OBSERVATION_ONLY
    OW::OutlineBrightness::Disable();
    if (nativeBrightnessState.owned && UI::Preferences::ActiveAllowMemoryWrite()) {
        auto read = [](uint64_t at, void* data, size_t size) { return mem.ReadFreshExact(at, data, size); };
        auto write = [](uint64_t at, const void* data, size_t size) { return mem.Write(at, data, size); };
        auto current = [&] {
            OW::OutlineBrightness::Target checked{};
            return OW::ProcessConnection::IsConnected() &&
                OW::ProcessConnection::ConnectionEpoch() == lastConnectionEpoch &&
                OW::offset::ActiveProfile() == lastRuntimeProfile &&
                OW::OutlineBrightness::Resolve(SDK->dwGameBase,
                    lastRuntimeProfile, read, checked) && checked == nativeBrightnessState.target;
        };
        nativeBrightnessState.Restore(read, write, current);
    }
    OW::OutlineBrightness::AppliedCount = 0;
    OW::OutlineBrightness::RestoreCount = nativeBrightnessState.owned ? 1 : 0;
    OW::OutlineBrightness::LastResult = nativeBrightnessState.result;
    if (nativeBrightnessState.owned) Diagnostics::Info("Native outline brightness: shutdown restore pending.");
#endif
}
