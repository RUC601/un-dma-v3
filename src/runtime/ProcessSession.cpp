#include "ProcessSession.hpp"
#include "Game/HostInteractionState.hpp"
#include "Game/HeroSettings.hpp"
#include "WorkerGroup.hpp"
#include "Alerts/Service.hpp"
#include "output/DeviceConnection.hpp"
#include "output/FerrumLab.hpp"
#include "output/MicroTickOutputPacer.hpp"
#include "output/OutputRuntime.hpp"
#include "Features/aim/BehaviorController.hpp"
#include "Features/humanizer/HumanizerRuntime.hpp"
#include "Memory/Memory.h"
#include "Memory/KeyState.hpp"
#include "Memory/RemoteMenuCursor.hpp"
#include "Memory/DeviceRecovery.hpp"
#include "Game/Overwatch.hpp"
#include "Game/entities/EntityWorkers.hpp"
#include "Game/RayRuntime.hpp"
#include "Game/map/MapReader.hpp"
#include "Game/ProductImageIdentity.hpp"
#include "Game/profiles/ProfileState.hpp"
#include "config/UiPreferences.hpp"
#include "Utils/Diagnostics.hpp"
#include "Utils/ProcessConnection.hpp"
#include <chrono>
#include <thread>
namespace V2::Runtime {
using V2::Output::InitializeOutputFromConfig;
using V2::Output::ReleaseOutputMouseStateForShutdown;
namespace {
constexpr const char* kTargetProcessName = "Overwatch.exe";
constexpr DWORD kProcessScanIntervalMs = 1000;
constexpr DWORD kHeroSkillRuntimeIntervalMs = 4;
std::atomic<bool> g_ProcessConnectionThreadRunning{false};
WorkerGroup g_Workers;
std::thread g_ProcessConnectionThread;
std::mutex g_ProcessConnectionMutex;
std::mutex g_DmaConfigPathMutex;
std::string g_DmaConfigPath;

    static std::string GetDmaConfigPath()
    {
        std::lock_guard<std::mutex> lock(g_DmaConfigPathMutex);
        return g_DmaConfigPath;
    }

    static void SyncSimHostInteraction(DWORD tick)
    {
        if (!mem.IsSimDma() || !OW::ProcessConnection::IsConnected())
            return;
        const SimDmaClient* client = mem.SimClient();
        if (!client)
            return;
        ecs_sim::HostInteractionShm shm{};
        if (!client->ReadHostInteraction(shm))
            return;
        V2::HostInteraction::Sample sample{};
        sample.source =
            (shm.source == static_cast<uint32_t>(ecs_sim::HostInteractionSource::VerifiedHost))
                ? V2::HostInteraction::Source::VerifiedHost
                : V2::HostInteraction::Source::Unavailable;
        sample.connectionEpoch = OW::ProcessConnection::ConnectionEpoch();
        sample.tick = tick ? tick : 1u;
        sample.chatKnown = shm.chatKnown != 0;
        sample.chatOpen = shm.chatOpen != 0;
        sample.focusKnown = shm.focusKnown != 0;
        sample.gameFocused = shm.gameFocused != 0;
        V2::HostInteraction::Publish(sample);
    }

    void EmergencyStopMicroTickPacerAndHumanizer() noexcept
    {
        OW::RuntimeMicroTickPacer().EmergencyStop();
        OW::Humanizer::ActiveHumanizerRuntime().OnTransition(
            OW::Humanizer::HumanizerTransition::HardReset);
    }

    void SyncMicroTickPacerSession() noexcept
    {
        const auto active = V2::Output::ActiveRuntimeSnapshot();
        const bool gateOpen = V2::Output::IsRuntimeOutputGateOpen();
        const std::uint64_t epoch = OW::ProcessConnection::IsConnected()
            ? OW::ProcessConnection::ConnectionEpoch()
            : 0;
        OW::RuntimeMicroTickPacer().SetExpectedSession(
            gateOpen ? active.generation : 0,
            epoch);
    }

    void OnOutputRuntimeEmergencyStop() noexcept
    {
        EmergencyStopMicroTickPacerAndHumanizer();
    }

    void OnOutputRuntimeGateOrGenerationChanged(bool gateOpen, std::uint64_t generation) noexcept
    {
        const std::uint64_t epoch = OW::ProcessConnection::IsConnected()
            ? OW::ProcessConnection::ConnectionEpoch()
            : 0;
        OW::RuntimeMicroTickPacer().SetExpectedSession(
            gateOpen ? generation : 0,
            epoch);
    }

    void InstallMicroTickPacerRuntimeBindings()
    {
        OW::SetOutputRuntimeLifecycleHooks({
            &OnOutputRuntimeEmergencyStop,
            &OnOutputRuntimeGateOrGenerationChanged
        });
        auto& pacer = OW::RuntimeMicroTickPacer();
        pacer.SetIntentEngine(&OW::TargetingDetail::RuntimeIntentEngineStorage());
        pacer.SetStepCallback(&OW::Humanizer::StepActiveHumanizer1kHz);
        pacer.SetEmitObserver(&OW::ObserveRuntimeMicroTickEmittedPacket);
        pacer.SetAutoDisarmPredicate(&OW::Humanizer::ShouldAutoDisarmActiveHumanizer);
        // Starts disarmed/parked (0% CPU burn when Humanizer is disabled or idle).
        (void)pacer.Start();
        SyncMicroTickPacerSession();
    }
    static void RunDmaPeHeaderProbe()
    {
        if (!OW::Config::outputDebugLog) {
            Diagnostics::SetDmaProbeResult(false, false);
            return;
        }

        const uint64_t baseAddress = OW::SDK->dwGameBase;
        IMAGE_DOS_HEADER dosHeader{};
        bool readOk = false;
        if (baseAddress)
            readOk = mem.Read(static_cast<uintptr_t>(baseAddress), &dosHeader, sizeof(dosHeader));

        const uint16_t magic = readOk ? static_cast<uint16_t>(dosHeader.e_magic) : 0;
        const bool mzOk = readOk && dosHeader.e_magic == IMAGE_DOS_SIGNATURE;
        Diagnostics::SetDmaProbeResult(true, mzOk, baseAddress, magic);

        if (mzOk) {
            Diagnostics::Info("[PIPELINE] Stage 1 DMA PE header read OK: base=0x%llX magic=0x%04X.",
                static_cast<unsigned long long>(baseAddress),
                static_cast<unsigned int>(magic));
        } else {
            Diagnostics::Error("[PIPELINE] Stage 1 DMA PE header read failed: base=0x%llX read=%d magic=0x%04X.",
                static_cast<unsigned long long>(baseAddress),
                readOk ? 1 : 0,
                static_cast<unsigned int>(magic));
        }
    }

    static void HeroSkillRuntimeThread()
    {
        bool disconnectHandled = false;
        DWORD lastSimHostSyncTick = 0;
        uint64_t lastSimHostSyncEpoch = 0;

        while (OW::RuntimeWorkersRunning()) {
            const DWORD tick = GetTickCount();
            if (mem.IsSimDma() && OW::ProcessConnection::IsConnected()) {
                const uint64_t epoch = OW::ProcessConnection::ConnectionEpoch();
                if (lastSimHostSyncTick == 0 || epoch != lastSimHostSyncEpoch ||
                    static_cast<DWORD>(tick - lastSimHostSyncTick) >= 50) {
                    SyncSimHostInteraction(tick);
                    lastSimHostSyncTick = tick ? tick : 1u;
                    lastSimHostSyncEpoch = epoch;
                }
            } else {
                lastSimHostSyncTick = 0;
                lastSimHostSyncEpoch = 0;
            }
            const auto policy=V2::HeroSettings::Snapshot();
            const auto host=V2::HostInteraction::published.load(std::memory_order_acquire);
            const bool paused=V2::HostInteraction::ShouldPause(*host,policy->display.pauseOnChat,policy->display.pauseOnFocusLoss,OW::ProcessConnection::ConnectionEpoch(),tick);
            if(paused!=V2::HostInteraction::paused.load(std::memory_order_acquire)) {
                Diagnostics::Info("[HOST-PAUSE] paused=%d pauseOnChat=%d pauseOnFocusLoss=%d",
                    paused ? 1 : 0, policy->display.pauseOnChat ? 1 : 0,
                    policy->display.pauseOnFocusLoss ? 1 : 0);
                std::lock_guard transition(OW::RuntimeOutputProducerTransitionMutex());
                V2::HostInteraction::paused.store(paused,std::memory_order_release);
                if (paused) {
                    EmergencyStopMicroTickPacerAndHumanizer();
                }
                OW::InvalidateRuntimeOutputContinuity();
                OW::RuntimeOutputScheduler().CancelAllAndJoin(OW::OutputActionCancelReason::RuntimeChanged);
                OW::CancelActiveSkill();
            }

            if (OW::ProcessConnection::IsConnected()) {
                disconnectHandled = false;
                const OW::c_entity localSnapshot = OW::TargetingDetail::SnapshotLocalEntity();
                OW::HeroPerkRuntime::UpdateContext(localSnapshot.HeroID, true, localSnapshot.Team);
                OW::ProcessHeroSkills();
            } else if (!disconnectHandled) {
                OW::HeroPerkRuntime::ResetForDisconnect();
                OW::CancelActiveSkill();
                disconnectHandled = true;
            }

            const DWORD elapsed = GetTickCount() - tick;
            if (elapsed < kHeroSkillRuntimeIntervalMs)
                Sleep(kHeroSkillRuntimeIntervalMs - elapsed);
            else
                Sleep(1);
        }

        OW::HeroPerkRuntime::ResetForDisconnect();
        OW::CancelActiveSkill();
    }


}
// =============================================================================
// Background thread launcher
// =============================================================================

bool StartBackgroundThreads()
{
    try {
        const bool committed = OW::TryCommitRuntimeOperation([] {
            if(g_Workers.Running())return;
            if (!V2::Output::FerrumLabMotionEnabled()) {
                InstallMicroTickPacerRuntimeBindings();
            }
            OW::SetRuntimeWorkersRunning(true);
            // Enable Phase 3 dual-thread hot/cold acquisition split and serialized
            // priority DMA admission only for the active process session.
            OW::SetDualThreadColdSplitEnabled(true);
            mem.SetAdmissionSerializedPriority(true);
            std::vector<V2::Runtime::Worker> entries{
                {"acquisition",entity_thread},
                {"acquisition_cold",OW::entity_cold_thread},
            };
            if (!V2::Output::FerrumLabMotionEnabled()) {
                entries.push_back({"UN behaviors",aimbot_thread});
                entries.push_back({"configuration",configsavenloadthread});
                entries.push_back({"hero skills",HeroSkillRuntimeThread});
                entries.push_back({"alerts",V2::Alerts::SkillWorker});
            }
            g_Workers.Start(entries, [] {
                OW::SetRuntimeOutputSessionEnabled(false);
                EmergencyStopMicroTickPacerAndHumanizer();
                OW::SetRuntimeWorkersRunning(false);
                OW::NotifyFrameWaiters();
                OW::NotifyColdWorkerWake();
            });
            KeyState::Start();
        });
        if (!committed || !g_Workers.Running() || g_Workers.Failed()) {
            if (!g_Workers.Running()) {
                OW::SetDualThreadColdSplitEnabled(false);
                mem.SetAdmissionSerializedPriority(false);
                OW::NotifyColdWorkerWake();
            }
            return false;
        }
        return true;
    } catch(const std::exception& error) {
        Diagnostics::Error("Runtime worker startup failed: %s",error.what());
        OW::SetRuntimeOutputSessionEnabled(false);
        EmergencyStopMicroTickPacerAndHumanizer();
        // TryCommit lock has unwound: stopping here cannot deadlock its gate.
        OW::SetRuntimeWorkersRunning(false);
        OW::NotifyFrameWaiters();
        OW::NotifyColdWorkerWake();
        g_Workers.Join();
        OW::SetDualThreadColdSplitEnabled(false);
        mem.SetAdmissionSerializedPriority(false);
        KeyState::Stop();
        return false;
    }
}

static void StopBackgroundThreads()
{
    OW::SetRuntimeWorkersRunning(false);
    OW::NotifyFrameWaiters();
    OW::NotifyColdWorkerWake();
    g_Workers.Join();
    // Restore admission & split flags only after both hot and cold workers have joined,
    // preventing residual serialized-priority state across disconnect/reconnect.
    OW::SetDualThreadColdSplitEnabled(false);
    mem.SetAdmissionSerializedPriority(false);
}

static void ClearProcessRuntimeSnapshots(bool clearManualRenderBackend = true)
{
    V2::Maps::Clear();
    V2::HostInteraction::Publish({});
    V2::Profiles::Publish({});
    V2::Profiles::ResetRenderBackendForDisconnect(clearManualRenderBackend);
    OW::entitySceneGeneration.fetch_add(1,std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(OW::entityBodyValidityMutex);
        OW::ClearEntityBodyAuthoritiesLocked();OW::entityBodyDiscoveries.clear();OW::blockedEntityBodies.clear();
        OW::entityBodyAbsenceRevisions.clear();
    }
    OW::SDK->Reset();
    OW::ClearCriticalMatrixReadPlan();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        OW::ow_entities.clear();
        OW::ow_entities_scan.clear();
        OW::local_entity = OW::c_entity{};
        OW::abletotread = 0;
        OW::entity_fast_scan_until_tick = 0;
        OW::entity_topology_rescan_completed_request_count =
            OW::entity_topology_rescan_request_count;
    }
    {
        std::lock_guard<std::mutex> lock(OW::raw_scan_mutex);
        OW::latest_raw_scan_snapshot = OW::RawEntityScanSnapshot{};
        OW::last_consumed_raw_scan_generation = 0;
        OW::entity_discoveries={};OW::empty_scene_watch={};OW::raw_discovery_stamps.clear();
    }

    OW::TargetingDetail::PublishEntitySnapshots({}, {});
    OW::SetViewMatrices(OW::Matrix{}, OW::Matrix{});
    Diagnostics::SetEntityCount(0);
    Diagnostics::SetEntityProcessStats(Diagnostics::EntityProcessStats{});
    Diagnostics::SetPlayerInfoStats(Diagnostics::PlayerInfoStats{});
    Diagnostics::SetLocalEntityStats(Diagnostics::LocalEntityStats{});
    Diagnostics::SetRosterStats(Diagnostics::RosterStats{});
    Diagnostics::SetViewMatrixStatus(false, false);
    Diagnostics::SetDmaProbeResult(false, false);
}

void DrainProcessRuntimeWorkers(const char* reason)
{
    OW::SetRuntimeOutputSessionEnabled(false);
    EmergencyStopMicroTickPacerAndHumanizer();
    // Signal every producer before joining any one of them. The device remains
    // alive until all workers have returned and closed their scatter handles.
    {
        // StartBackgroundThreads owns the same lock throughout construction;
        // every newly created worker must see this stop before we join it.
        std::lock_guard<std::mutex> lifecycleLock(OW::runtimeLifecycleMutex);
        OW::SetRuntimeWorkersRunning(false);
        mem.CancelPendingOperations();
    }
    OW::NotifyFrameWaiters();
    OW::NotifyColdWorkerWake();
    OW::RuntimeOutputScheduler().CancelAllAndJoin(
        OW::OutputActionCancelReason::RuntimeChanged);
    ReleaseOutputMouseStateForShutdown(reason);
    RemoteMenuCursor::CancelCalibration();
    KeyState::Stop();
    StopBackgroundThreads();
    OW::RayRuntime::DetachProbeForDisconnect();
    OW::CancelActiveSkill();
}

void RestoreNativeOutlineBeforeShutdown()
{
#ifndef UNLEASHED_OBSERVATION_ONLY
    namespace Brightness = OW::OutlineBrightness;
    OW::SetRuntimeOutputSessionEnabled(false);
    Brightness::Disable();
    if (!UI::Preferences::ActiveAllowMemoryWrite()) return;
    if (!OW::RuntimeWorkersRunning() || !OW::ProcessConnection::IsConnected()) return;
    const auto connection = OW::ProcessConnection::ConnectionEpoch();
    const auto request = Brightness::ShutdownRestoreRequest.fetch_add(1, std::memory_order_acq_rel) + 1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
    while (Brightness::ShutdownRestoreAcknowledged.load(std::memory_order_acquire) != request &&
           OW::RuntimeWorkersRunning() && OW::ProcessConnection::IsConnected() &&
           OW::ProcessConnection::ConnectionEpoch() == connection && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (Brightness::ShutdownRestoreAcknowledged.load(std::memory_order_acquire) != request)
        Diagnostics::Warn("Native outline brightness: pre-shutdown restore did not complete; continuing bounded shutdown.");
#endif
}

void ResumeConnectionOperations()
{
    // Shutdown and reset of the cancellation flag must be indivisible. A late
    // recovery may not undo the exit request while StopProcessConnection joins.
    OW::TryCommitRuntimeOperation([] { mem.ResetPendingOperations(); });
}

static DmaDeviceRecovery::Result RebuildDmaDeviceSession(bool manualRequest)
{
    struct Operations {
        bool Stopping() const {
            return OW::RuntimeShutdownRequested() ||
                !g_ProcessConnectionThreadRunning.load(std::memory_order_acquire);
        }
        void Quarantine() {
            OW::SetRuntimeOutputSessionEnabled(false);
            EmergencyStopMicroTickPacerAndHumanizer();
            OW::ProcessConnection::SetStatus(false, true, 0, 0,
                "Rebuilding DMA device; waiting for old calls to finish...");
            Diagnostics::SetDmaReady(false);
            Diagnostics::SetProcessAttached(false);
        }
        void DrainWorkers() { DrainProcessRuntimeWorkers("dma_device_rebuild"); }
        void ClearSnapshots() {
            ClearProcessRuntimeSnapshots();
            RemoteMenuCursor::OnDmaReset();
            KeyState::ResetForDmaRecovery();
        }
        void CloseDevice() { mem.CloseDma(); }
        bool InitializeDevice() {
            ResumeConnectionOperations();
            if (Stopping() || !mem.LoadDmaDeviceConfig(GetDmaConfigPath()))
                return false;
            // A replacement host/device must not inherit the physical map
            // cached against the local computer's boot time.
            return mem.InitDma(false);
        }
    } operations;
    Diagnostics::Info("%s DMA device rebuild requested.", manualRequest ? "Manual" : "Automatic");
    const auto result = DmaDeviceRecovery::Rebuild(operations);
    if (result != DmaDeviceRecovery::Result::Stopping) {
        const bool ready = result == DmaDeviceRecovery::Result::Ready;
        Diagnostics::SetDmaReady(ready);
        OW::ProcessConnection::SetStatus(false, false, 0, 0, ready
            ? "DMA rebuilt; waiting for Overwatch.exe"
            : "DMA rebuild failed; check device/configuration; retrying");
        if (ready && !OW::RuntimeShutdownRequested())
            KeyState::Start();
    }
    return result;
}

static void MarkProcessDisconnected(const char* statusText, bool clearManualRenderBackend = true)
{
    // Close the process-scoped output session before stopping producers. This
    // prevents a late scheduler call from self-synchronizing while disconnect
    // cleanup is still draining the old hardware generation.
    OW::SetRuntimeOutputSessionEnabled(false);
    EmergencyStopMicroTickPacerAndHumanizer();
    const bool wasConnected = OW::ProcessConnection::IsConnected();
    OW::ProcessConnection::SetStatus(false, false, 0, 0,
        statusText ? statusText : "Waiting for Overwatch.exe");

    if (wasConnected) {
        Diagnostics::Warn("Target process disconnected.");
        std::printf("[MAIN] Target process disconnected; waiting for %s...\n", kTargetProcessName);
    }

    if (wasConnected || g_Workers.Running())
        DrainProcessRuntimeWorkers("target_disconnect");
    else {
        OW::SetDualThreadColdSplitEnabled(false);
        mem.SetAdmissionSerializedPriority(false);
        OW::NotifyColdWorkerWake();
    }

    ClearProcessRuntimeSnapshots(clearManualRenderBackend);
    mem.DetachProcess();
    ResumeConnectionOperations();
    Diagnostics::SetProcessAttached(false);
    // Keep host DMA KeyState online while waiting for the game so host menu/reconnect hotkeys work before attach.
    if (mem.IsDmaInitialized() && !OW::RuntimeShutdownRequested() &&
        g_ProcessConnectionThreadRunning.load(std::memory_order_acquire))
        KeyState::Start();
}

static bool TryConnectTargetProcess(bool forceReconnect, bool manualRequest)
{
    std::lock_guard<std::mutex> lock(g_ProcessConnectionMutex);
    if (OW::RuntimeShutdownRequested())
        return false;

    const bool wasConnected = OW::ProcessConnection::IsConnected();
    // A manual/PID-change reconnect is the same output ownership boundary as
    // a detected disconnect. Close normal output before publishing the
    // reconnecting state, then drain the old process generation completely.
    OW::SetRuntimeOutputSessionEnabled(false);
    EmergencyStopMicroTickPacerAndHumanizer();
    OW::ProcessConnection::SetStatus(false, true, 0, 0,
        manualRequest ? "Reconnecting UN..." : "Connecting UN...");
    if (forceReconnect || wasConnected || g_Workers.Running())
        DrainProcessRuntimeWorkers("target_reconnect");
    ResumeConnectionOperations();
    // Global process discovery is permitted only after old readers/output have
    // drained. The active session uses uncached lifetime checks instead.
    if (!mem.RefreshProcessMetadata(manualRequest ? "manual_reconnect" : "process_discovery")) {
        MarkProcessDisconnected("Process metadata unavailable; retrying");
        return false;
    }
    const DWORD livePid = mem.GetPidFromName(kTargetProcessName);
    if (livePid == 0) {
        MarkProcessDisconnected("Waiting for Overwatch.exe");
        return false;
    }
    Diagnostics::SetProcessAttached(false);
    Diagnostics::Info("%s process connect attempt. target=%s pid=%lu",
        manualRequest ? "Manual" : "Automatic",
        kTargetProcessName,
        static_cast<unsigned long>(livePid));

    // Preserve a user's manual render backend selection only when retrying an
    // automatic connect on the same process (e.g. after auto-detect returned Unknown).
    // Explicit manual reconnects / forceReconnect always re-detect from scratch.
    ClearProcessRuntimeSnapshots(forceReconnect || manualRequest);
    if (forceReconnect)
        mem.DetachProcess();

    if (!OW::SDK->Initialize()) {
        mem.DetachProcess();
        V2::Profiles::CompleteRenderBackendNotConnected();
        Diagnostics::SetProcessAttached(false);
        OW::ProcessConnection::SetStatus(false, false, 0, 0,
            "Connect failed; waiting for Overwatch.exe");
        if (mem.IsDmaInitialized() && !OW::RuntimeShutdownRequested() &&
            g_ProcessConnectionThreadRunning.load(std::memory_order_acquire))
            KeyState::Start();
        return false;
    }

    V2::Profiles::State profileState;
    profileState.module = OW::SDK->dwGameBase;
    profileState.pid = mem.GetCurrentProcessId();
    const int requested = V2::Profiles::requestedProfile.load();
    const auto read = [](uint64_t at, void* dst, size_t size) { return mem.ReadFreshExact(at, dst, size); };
    uint32_t timestamp = 0, imageSize = 0;
    const auto identity = OW::ProductImageIdentity::ReadHeaders(profileState.module, read, timestamp, imageSize);
    const int imageProfile = V2::Profiles::FindImageProfile(timestamp, imageSize);
    if (identity != OW::ProductImageIdentity::Result::Accepted || imageProfile < 0 ||
        (requested >= 0 && requested != imageProfile)) {
        MarkProcessDisconnected(imageProfile >= 0 ? "Selected region does not match Overwatch.exe"
            : identity == OW::ProductImageIdentity::Result::Unreadable ? "Waiting for Overwatch.exe image headers"
            : "Unsupported Overwatch.exe build", true);
        Diagnostics::Info("Profile identity: request=%d status=%d timestamp=0x%X size=0x%X.",
            requested, int(identity), timestamp, imageSize);
        return false;
    }
    const auto forcedBackend = (forceReconnect || manualRequest)
        ? OW::offset::RenderBackend::Unknown
        : V2::Profiles::ManualRenderBackendForProcess(profileState.pid, profileState.module);
    profileState.detection = V2::Profiles::Detect(profileState.module, read,
        [&] { return !OW::RuntimeShutdownRequested() && mem.GetCurrentProcessId() == profileState.pid &&
            OW::SDK->dwGameBase == profileState.module; }, imageProfile, forcedBackend);
    const auto* matched = V2::Profiles::MatchedProfile(profileState.detection);
    if (!matched) {
        const auto& prof = V2::Profiles::profiles[static_cast<size_t>(imageProfile)];
        const auto& ev = profileState.detection.evidence[static_cast<size_t>(imageProfile)];
        const bool ambiguous = profileState.detection.status == V2::Profiles::DetectionStatus::Ambiguous;
        const bool invalidBackend = ev.status == V2::Profiles::ProbeStatus::InvalidBackend;
        MarkProcessDisconnected(ambiguous ? "Multiple region layouts matched; select a region"
            : invalidBackend ? "Render device type unrecognized; select manually or re-read"
            : "Waiting for a matching region layout", false);
        V2::Profiles::Publish(profileState);
        V2::Profiles::PublishRenderBackendProbe(
            ev, profileState.pid, profileState.module, 0,
            forcedBackend != OW::offset::RenderBackend::Unknown, false);
        if (ev.failedStep >= 6) {
            const float col0Norm = std::abs(ev.combined[0]) + std::abs(ev.combined[4]) + std::abs(ev.combined[8]);
            const float col1Norm = std::abs(ev.combined[1]) + std::abs(ev.combined[5]) + std::abs(ev.combined[9]);
            const float col3Norm = std::abs(ev.combined[3]) + std::abs(ev.combined[7]) + std::abs(ev.combined[11]);
            Diagnostics::Info(
                "Region probe: request=%d imageProfile=%d(%s) ts=0x%X size=0x%X base=0x%llX state=%d matches=%d "
                "probe=%s(%d) step=%s backend=%s raw=%u(read=%d) backendStatus=%s encoded=0x%llX p1=0x%llX p2=0x%llX p3=0x%llX "
                "colNorm[0/1/3]=%.4f/%.4f/%.4f diag[0/5]=%.4f/%.4f.",
                requested, imageProfile, prof.region, timestamp, imageSize,
                static_cast<unsigned long long>(profileState.module),
                int(profileState.detection.status), profileState.detection.matches,
                V2::Profiles::ProbeStatusName(ev.status), int(ev.status),
                V2::Profiles::ProbeStepName(ev.failedStep),
                OW::offset::RenderBackendName(ev.backend),
                ev.rawBackendValue, ev.rawBackendRead ? 1 : 0,
                V2::Profiles::RenderBackendProbeStatusName(ev.backendStatus),
                static_cast<unsigned long long>(ev.encoded),
                static_cast<unsigned long long>(ev.p1),
                static_cast<unsigned long long>(ev.p2),
                static_cast<unsigned long long>(ev.p3),
                col0Norm, col1Norm, col3Norm, ev.combined[0], ev.combined[5]);
        } else {
            Diagnostics::Info(
                "Region probe: request=%d imageProfile=%d(%s) ts=0x%X size=0x%X base=0x%llX state=%d matches=%d "
                "probe=%s(%d) step=%s backend=%s raw=%u(read=%d) backendStatus=%s encoded=0x%llX p1=0x%llX p2=0x%llX p3=0x%llX.",
                requested, imageProfile, prof.region, timestamp, imageSize,
                static_cast<unsigned long long>(profileState.module),
                int(profileState.detection.status), profileState.detection.matches,
                V2::Profiles::ProbeStatusName(ev.status), int(ev.status),
                V2::Profiles::ProbeStepName(ev.failedStep),
                OW::offset::RenderBackendName(ev.backend),
                ev.rawBackendValue, ev.rawBackendRead ? 1 : 0,
                V2::Profiles::RenderBackendProbeStatusName(ev.backendStatus),
                static_cast<unsigned long long>(ev.encoded),
                static_cast<unsigned long long>(ev.p1),
                static_cast<unsigned long long>(ev.p2),
                static_cast<unsigned long long>(ev.p3));
        }
        return false;
    }
    const auto& matchedEvidence = profileState.detection.evidence[static_cast<size_t>(profileState.detection.selected)];
    const int attachedPid = mem.GetCurrentProcessId();
    // Shutdown and attach commit share a short lock; DMA resolution stays outside it.
    if (!OW::TryCommitRuntimeOperation([&] {
        OW::offset::SetActiveProfile(matched->runtime);
        V2::Profiles::Publish(profileState);
        Diagnostics::SetProcessAttached(true);
        OW::ProcessConnection::SetStatus(true, false, attachedPid, OW::SDK->dwGameBase,
            std::string("Connected to Overwatch.exe (") + matched->Offsets().name + ")");
        V2::Profiles::PublishRenderBackendProbe(
            matchedEvidence, static_cast<uint32_t>(attachedPid), profileState.module,
            OW::ProcessConnection::ConnectionEpoch(),
            forcedBackend != OW::offset::RenderBackend::Unknown, true);
        OW::SetRuntimeOutputSessionEnabled(!mem.IsStaticSource());
    }))
        return false;
    SyncMicroTickPacerSession();
    Diagnostics::Info("Process attached: %s pid=%d base=0x%llX. Region %s %s (request=%d) renderBackend=%s(raw=%u,manual=%d).",
        kTargetProcessName,
        attachedPid,
        static_cast<unsigned long long>(OW::SDK->dwGameBase), matched->region, matched->build, requested,
        OW::offset::RenderBackendName(matchedEvidence.backend),
        matchedEvidence.rawBackendValue,
        forcedBackend != OW::offset::RenderBackend::Unknown ? 1 : 0);
    std::printf("[MAIN] %s attached. PID=%d base=0x%llX\n",
        kTargetProcessName,
        attachedPid,
        static_cast<unsigned long long>(OW::SDK->dwGameBase));

    RunDmaPeHeaderProbe();
    SyncSimHostInteraction(GetTickCount());

    if(!StartBackgroundThreads()) {
        MarkProcessDisconnected("Worker startup failed; retrying");
        return false;
    }
    return true;
}

void SetDmaConfigPath(const std::string& path)
{
    std::lock_guard<std::mutex> lock(g_DmaConfigPathMutex);
    g_DmaConfigPath = path;
}
static void HandlePendingRenderBackendAction()
{
    V2::Profiles::RenderBackendAction action{};
    if (!V2::Profiles::ConsumeRenderBackendAction(action))
        return;

    std::lock_guard<std::mutex> lock(g_ProcessConnectionMutex);
    if (OW::RuntimeShutdownRequested())
        return;

    const bool isManual = action.kind == V2::Profiles::RenderBackendActionKind::ApplyManual;
    if (!OW::ProcessConnection::IsConnected()) {
        if (!mem.IsDmaInitialized()) {
            V2::Profiles::CompleteRenderBackendNotConnected();
            return;
        }
        // Release g_ProcessConnectionMutex? No, TryConnectTargetProcess acquires it;
        // instead handle disconnected reprobe outside the lock (below).
        V2::Profiles::CompleteRenderBackendNotConnected();
        return;
    }

    const auto layout = V2::Profiles::Snapshot();
    const auto* matched = V2::Profiles::MatchedProfile(layout.detection);
    const uint64_t epoch = OW::ProcessConnection::ConnectionEpoch();
    const uint32_t pid = static_cast<uint32_t>(OW::ProcessConnection::ConnectedPid());
    const uint64_t base = OW::ProcessConnection::ConnectedBaseAddress();
    if (!matched || pid == 0 || base == 0 || epoch == 0) {
        V2::Profiles::CompleteRenderBackendNotConnected();
        return;
    }

    // Invalidate cached camera read plan & published view matrices before switching/re-probing
    // so old-layout frames can never be published during or after a failed switch.
    OW::ClearCriticalMatrixReadPlan();
    OW::SetViewMatrices(OW::Matrix{}, OW::Matrix{});
    Diagnostics::SetViewMatrixStatus(false, false);

    const auto read = [](uint64_t at, void* dst, size_t size) { return mem.ReadFreshExact(at, dst, size); };
    const auto isCurrent = [&]() {
        return !OW::RuntimeShutdownRequested() &&
            OW::ProcessConnection::IsConnected() &&
            OW::ProcessConnection::ConnectionEpoch() == epoch &&
            static_cast<uint32_t>(mem.GetCurrentProcessId()) == pid &&
            OW::SDK->dwGameBase == base;
    };
    const auto forced = isManual ? action.manualBackend : OW::offset::RenderBackend::Unknown;
    const auto probe = V2::Profiles::ProbeCamera(*matched, base, read, isCurrent, forced);
    if (!isCurrent()) {
        V2::Profiles::Probe staleProbe = probe;
        staleProbe.status = V2::Profiles::ProbeStatus::Stale;
        staleProbe.backend = OW::offset::RenderBackend::Unknown;
        staleProbe.backendStatus = OW::ProcessConnection::IsConnected()
            ? V2::Profiles::RenderBackendProbeStatus::IdentityChanged
            : V2::Profiles::RenderBackendProbeStatus::NotConnected;
        V2::Profiles::PublishRenderBackendProbe(staleProbe, pid, base, epoch, isManual, !isManual);
        Diagnostics::Warn("Render backend %s aborted: session identity changed mid-probe.",
                          isManual ? "manual switch" : "re-read");
        return;
    }

    V2::Profiles::PublishRenderBackendProbe(probe, pid, base, epoch, isManual, !isManual);
    if (probe.status == V2::Profiles::ProbeStatus::Match) {
        Diagnostics::Info("Render backend %s succeeded: backend=%s raw=%u(read=%d) device=0x%llX view=0x%llX.",
                          isManual ? "manual switch" : "re-read",
                          OW::offset::RenderBackendName(probe.backend),
                          probe.rawBackendValue, probe.rawBackendRead ? 1 : 0,
                          static_cast<unsigned long long>(probe.p2),
                          static_cast<unsigned long long>(probe.p3));
    } else {
        Diagnostics::Warn("Render backend %s failed: probe=%s step=%s backendStatus=%s raw=%u(read=%d) device=0x%llX view=0x%llX.",
                          isManual ? "manual switch" : "re-read",
                          V2::Profiles::ProbeStatusName(probe.status),
                          V2::Profiles::ProbeStepName(probe.failedStep),
                          V2::Profiles::RenderBackendProbeStatusName(probe.backendStatus),
                          probe.rawBackendValue, probe.rawBackendRead ? 1 : 0,
                          static_cast<unsigned long long>(probe.p2),
                          static_cast<unsigned long long>(probe.p3));
    }
}

void StartProcessConnectionThread()
{
    std::lock_guard<std::mutex> lifecycleLock(OW::runtimeLifecycleMutex);
    if (OW::RuntimeShutdownRequested() || g_ProcessConnectionThread.joinable())
        return;
    mem.ResetPendingOperations();
    g_ProcessConnectionThreadRunning.store(true, std::memory_order_release);
    OW::SetRuntimeOutputSessionEnabled(false);
    OW::ProcessConnection::SetStatus(false, false, 0, 0, "Waiting for DMA device");
    g_ProcessConnectionThread = std::thread([]() {
        Diagnostics::Info("Process connection thread started. target=%s interval_ms=%lu.",
            kTargetProcessName,
            static_cast<unsigned long>(kProcessScanIntervalMs));
        if (!OW::TryCommitRuntimeOperation([]() {
                if (!V2::Output::FerrumLabMotionEnabled()) {
                    InstallMicroTickPacerRuntimeBindings();
                }
                InitializeOutputFromConfig();
            })) {
            g_ProcessConnectionThreadRunning.store(false, std::memory_order_release);
            Diagnostics::Info("Process connection thread aborted before startup because shutdown was requested.");
            return;
        }

        DWORD lastAttemptTick = 0;
        DmaDeviceRecovery::HealthFailures healthFailures;
        DmaDeviceRecovery::TargetImageRecovery imageRecovery;
        while (g_ProcessConnectionThreadRunning.load(std::memory_order_acquire)) {
            const bool cacheRefreshRequest = OW::ProcessConnection::ConsumeCacheRefreshRequest();
            const bool manualRequest = OW::ProcessConnection::ConsumeReconnectRequest() || cacheRefreshRequest;
            const bool rebuildRequest = OW::ProcessConnection::ConsumeDmaRecoveryRequest();
            if (cacheRefreshRequest)
                Diagnostics::Info("Manual cache refresh requested; drain, clear snapshots, refresh VMM caches and reconnect.");
            const DWORD now = GetTickCount();
            const bool scanDue = lastAttemptTick == 0 || now - lastAttemptTick >= kProcessScanIntervalMs;

            if (rebuildRequest || (mem.IsDmaInitialized() && scanDue &&
                    healthFailures.Observe(mem.CheckSessionHealth()))) {
                const auto result = RebuildDmaDeviceSession(rebuildRequest);
                healthFailures.Reset();
                imageRecovery.Reset();
                lastAttemptTick = GetTickCount();
                if (result == DmaDeviceRecovery::Result::Stopping)
                    break;
                continue;
            }

            if (!mem.IsDmaInitialized()) {
                imageRecovery.Reset();
                if (V2::Profiles::HasPendingRenderBackendAction()) {
                    V2::Profiles::RenderBackendAction discarded{};
                    (void)V2::Profiles::ConsumeRenderBackendAction(discarded);
                    V2::Profiles::CompleteRenderBackendNotConnected();
                }
                if (manualRequest || scanDue) {
                    OW::ProcessConnection::SetStatus(false, true, 0, 0, "Connecting DMA device...");
                    const bool configReady = mem.LoadDmaDeviceConfig(GetDmaConfigPath());
                    const bool ready = configReady && !OW::RuntimeShutdownRequested() &&
                        mem.InitDma(false);
                    Diagnostics::SetDmaReady(ready);
                    OW::ProcessConnection::SetStatus(false, false, 0, 0, ready
                        ? "DMA ready; waiting for Overwatch.exe"
                        : "DMA unavailable; check device settings or retry connection");
                    if (ready && !OW::RuntimeShutdownRequested())
                        KeyState::Start();
                    lastAttemptTick = GetTickCount();
                }
                for (int step = 0; step < 5 && g_ProcessConnectionThreadRunning.load(std::memory_order_acquire); ++step) {
                if (OW::ProcessConnection::IsReconnectRequested() ||
                    OW::ProcessConnection::IsDmaRecoveryRequested() ||
                    V2::Profiles::HasPendingRenderBackendAction()) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
                continue;
            }

            if (OW::ProcessConnection::IsConnected() && mem.IsSimDma()) {
                SyncSimHostInteraction(now);
            }

            if (manualRequest) {
                imageRecovery.Reset();
                TryConnectTargetProcess(true, true);
                lastAttemptTick = now;
            } else if (V2::Profiles::HasPendingRenderBackendAction()) {
                if (OW::ProcessConnection::IsConnected()) {
                    HandlePendingRenderBackendAction();
                } else {
                    V2::Profiles::RenderBackendAction pendingAction{};
                    if (V2::Profiles::ConsumeRenderBackendAction(pendingAction)) {
                        const bool isAutoReprobe = pendingAction.kind == V2::Profiles::RenderBackendActionKind::AutoReprobe;
                        TryConnectTargetProcess(false, isAutoReprobe);
                        lastAttemptTick = GetTickCount();
                    }
                }
            } else if (!OW::ProcessConnection::IsConnected()) {
                if (scanDue) {
                    const bool connected = TryConnectTargetProcess(false, false);
                    if (imageRecovery.ObserveReconnectResult(connected)) {
                        Diagnostics::Warn("Target image remained unreadable after cache refresh/CR3 reconnect; rebuilding DMA session.");
                        const auto result = RebuildDmaDeviceSession(false);
                        healthFailures.Reset();
                        lastAttemptTick = GetTickCount();
                        if (result == DmaDeviceRecovery::Result::Stopping)
                            break;
                        continue;
                    }
                    lastAttemptTick = now;
                }
            } else if (scanDue) {
                if(g_Workers.Failed() || !OW::RuntimeWorkersRunning()) {
                    imageRecovery.Reset();
                    MarkProcessDisconnected("Runtime worker failed; reconnecting");
                } else if (!mem.CheckAttachedProcessAlive()) {
                    imageRecovery.Reset();
                    MarkProcessDisconnected("Target lifetime changed or unreadable; reconnecting");
                } else if (imageRecovery.ObserveAttachedImageReadable(mem.CheckAttachedImageReadable())) {
                    Diagnostics::Warn(
                        "Target user-mode image unreadable for %u consecutive checks (pid=%d base=0x%llX); refreshing VMM cache and reconnecting.",
                        DmaDeviceRecovery::TargetImageRecovery::kUnreadableThreshold,
                        OW::ProcessConnection::ConnectedPid(),
                        static_cast<unsigned long long>(OW::SDK->dwGameBase));
                    MarkProcessDisconnected("Target memory unreadable (DTB/CR3 stale); reconnecting");
                }
                lastAttemptTick = now;
            }

            for (int step = 0; step < 5 && g_ProcessConnectionThreadRunning.load(std::memory_order_acquire); ++step) {
                if (OW::ProcessConnection::IsReconnectRequested() ||
                    OW::ProcessConnection::IsDmaRecoveryRequested() ||
                    V2::Profiles::HasPendingRenderBackendAction()) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }

        Diagnostics::Info("Process connection thread stopping.");
    });
}

void StopProcessConnectionThread()
{
    g_ProcessConnectionThreadRunning.store(false, std::memory_order_release);
    mem.CancelPendingOperations();
    if (g_ProcessConnectionThread.joinable())
        g_ProcessConnectionThread.join();
}


bool ThreadsStopped() {
    return !g_Workers.Running() &&
           !g_ProcessConnectionThread.joinable() &&
           !OW::RuntimeMicroTickPacer().IsRunning();
}
}
