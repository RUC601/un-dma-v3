#include "Game/RayRuntime.hpp"

#include "Game/Decrypt.hpp"
#include "Game/EngineTrace/SimTraceBackend.hpp"
#include "Game/EngineTrace/VisionProbe.hpp"
#include "Game/Offsets.hpp"
#include "Game/RaySceneChain.hpp"
#include "Game/map/MapReader.hpp"
#include "Game/snapshots/SnapshotAccess.hpp"
#include "config/UiPreferences.hpp"
#include "Memory/Memory.h"
#include "Utils/Diagnostics.hpp"
#include "Utils/ProcessConnection.hpp"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace OW::RayRuntime {
namespace {

constexpr DWORD kWatchIntervalMs = 250;
constexpr DWORD kBindRetryMs = 1000;

// Phase 2 (§6.1, §6.3): default to 6 concurrent Unicorn engines sharing one PageStore so
// a 6-slot batch (Top-1/Top-2/parabolic chords/ground-clip/EdgeFan) finishes in one ~5-7 ms wave.
// Overridable via UN_DMA_RAY_ENGINES in [1, 8].
constexpr int kDefaultProbeEngines = 6;
constexpr int kMinProbeEngines = 1;
constexpr int kMaxProbeEngines = 8;

int ResolveConfiguredProbeEngines() noexcept {
    char buffer[32]{};
    const DWORD len = GetEnvironmentVariableA("UN_DMA_RAY_ENGINES", buffer,
        static_cast<DWORD>(sizeof(buffer)));
    if (len == 0 || len >= sizeof(buffer)) return kDefaultProbeEngines;
    char* end = nullptr;
    const long parsed = std::strtol(buffer, &end, 10);
    if (end == buffer || parsed <= 0) return kDefaultProbeEngines;
    return std::clamp(static_cast<int>(parsed), kMinProbeEngines, kMaxProbeEngines);
}

class VisionProbeBackend final : public EngineTrace::IBackend {
public:
    explicit VisionProbeBackend(EngineTrace::VisionProbe& probe) : probe_(probe) {}

    const char* Name() const override { return "unicorn-vision"; }

    bool BindScene(uint64_t sceneEpoch) override { return probe_.Start(sceneEpoch); }

    EngineTrace::Status Trace(const EngineTrace::Request& request,
                              EngineTrace::Result& result) override {
        result = probe_.ProbeOne(request);
        return result.status;
    }

    void TraceBatch(std::span<const EngineTrace::Request> requests,
                    std::span<EngineTrace::Result> results) override {
        const size_t count = (std::min)(requests.size(), results.size());
        if (count == 0) return;
        if (count == 1) {
            results[0] = probe_.ProbeOne(requests[0]);
            return;
        }
        std::vector<EngineTrace::Request> batch(requests.begin(), requests.begin() + count);
        const auto batchResults = probe_.Probe(batch);
        for (size_t i = 0; i < count && i < batchResults.size(); ++i) {
            results[i] = batchResults[i];
        }
    }

    void ReleaseScene() override { probe_.Stop(); }

private:
    EngineTrace::VisionProbe& probe_;
};

class IRayProbeOwner {
public:
    virtual ~IRayProbeOwner() = default;
    virtual bool Started() const = 0;
    virtual uint64_t Context() const = 0;
    virtual bool Healthy() const = 0;
    virtual EngineTrace::IBackend* Backend() = 0;
    virtual uint64_t MapId() const { return 0; }
    virtual const char* ModeName() const = 0;
};

class VisionProbeOwner final : public IRayProbeOwner {
public:
    VisionProbeOwner(EngineTrace::VisionProbe::Config config,
                     EngineTrace::UnicornBackend::Reader reader,
                     uint64_t base,
                     uint32_t imageSize,
                     uint64_t teb)
        : probe_(std::make_unique<EngineTrace::VisionProbe>(
              std::move(config), std::move(reader), base, imageSize, teb)),
          backend_(std::make_unique<VisionProbeBackend>(*probe_)) {}

    bool Started() const override { return probe_ && probe_->Started(); }
    uint64_t Context() const override { return probe_ ? probe_->Context() : 0; }
    bool Healthy() const override { return probe_ && probe_->Healthy(); }
    EngineTrace::IBackend* Backend() override { return backend_.get(); }
    const char* ModeName() const override { return "unicorn-vision"; }

private:
    std::unique_ptr<EngineTrace::VisionProbe> probe_;
    std::unique_ptr<VisionProbeBackend> backend_;
};

class SimTraceOwner final : public IRayProbeOwner {
public:
    explicit SimTraceOwner(EngineTrace::SimTraceBackend::Config config)
        : backend_(std::make_unique<EngineTrace::SimTraceBackend>(std::move(config))) {}

    bool Started() const override { return backend_ && backend_->Started(); }
    uint64_t Context() const override { return backend_ ? backend_->Context() : 0; }
    bool Healthy() const override { return backend_ && backend_->Healthy(); }
    EngineTrace::IBackend* Backend() override { return backend_.get(); }
    uint64_t MapId() const override { return backend_ ? backend_->BoundMapId() : 0; }
    const char* ModeName() const override { return "sim-trace"; }

private:
    std::unique_ptr<EngineTrace::SimTraceBackend> backend_;
};

struct ProbeRuntime {
    ~ProbeRuntime() {
        stopping.store(true, std::memory_order_release);
        if (worker.joinable()) worker.join();
    }

    std::thread worker;
    std::mutex probeMutex;
    std::atomic<bool> running{false};
    std::atomic<bool> stopping{false};

    std::unique_ptr<IRayProbeOwner> owner;
    EngineTrace::Service service;
    EngineTrace::SimTraceStats simTraceStats{};
    bool attached = false;
    bool attachedSimDma = false;
    uint64_t attachedBase = 0;
    uint64_t attachedEntryRva = 0;
    offset::RuntimeProfile attachedProfile = offset::RuntimeProfile::Cn;
    uint64_t sceneEpoch = 0;
    uint64_t lastBindAttemptMs = 0;

    std::atomic<bool> publishedBound{false};
    std::atomic<uint64_t> publishedEpoch{0};
    std::atomic<uint64_t> publishedContext{0};
    std::atomic<uint64_t> publishedMapId{0};
    std::atomic<uint64_t> publishedSetup1e8{0};
    std::atomic<uint64_t> rebinds{0};
    std::atomic<int> configuredEngines{kDefaultProbeEngines};
    std::atomic<uint64_t> embreeUnloadGen{0};

    bool syntheticEmbreeLoaded = false;
    uint32_t syntheticEmbreeMapIndex = 0;
    uint64_t syntheticEmbreeGeneration = 0;
};

ProbeRuntime& Runtime() {
    static ProbeRuntime runtime;
    return runtime;
}

uint64_t NowMs() { return GetTickCount64(); }

void AdvanceScene(const char* reason) {
    ProbeRuntime& runtime = Runtime();
    const uint64_t epoch = ++runtime.sceneEpoch;
    runtime.lastBindAttemptMs = NowMs();
    const uint64_t context = runtime.owner ? runtime.owner->Context() : 0;
    const char* modeName = runtime.owner ? runtime.owner->ModeName() : "none";
    runtime.publishedBound.store(false, std::memory_order_release);
    runtime.publishedEpoch.store(epoch, std::memory_order_release);
    runtime.publishedContext.store(context, std::memory_order_release);
    ++runtime.rebinds;
    Diagnostics::Info(
        "[RAY-PROBE] scene_epoch=%llu reason=%s mode=%s previous_context=0x%llX entry_rva=0x%llX engines=%d",
        static_cast<unsigned long long>(epoch), reason, modeName,
        static_cast<unsigned long long>(context),
        static_cast<unsigned long long>(offset::Active().rayEntryRva),
        runtime.configuredEngines.load(std::memory_order_acquire));
    Broker().SetScene(epoch);
}

void DetachProbe(const char* reason = nullptr) {
    ProbeRuntime& runtime = Runtime();
    if (!runtime.attached) {
        runtime.publishedBound.store(false, std::memory_order_release);
        runtime.publishedEpoch.store(0, std::memory_order_release);
        runtime.publishedContext.store(0, std::memory_order_release);
        runtime.publishedMapId.store(0, std::memory_order_release);
        runtime.publishedSetup1e8.store(0, std::memory_order_release);
        return;
    }
    runtime.publishedBound.store(false, std::memory_order_release);
    runtime.publishedEpoch.store(0, std::memory_order_release);
    runtime.publishedContext.store(0, std::memory_order_release);
    runtime.publishedMapId.store(0, std::memory_order_release);
    runtime.publishedSetup1e8.store(0, std::memory_order_release);
    // Broker first: it stops accepting requests and drains the one in flight, so the
    // probe cannot be destroyed under a running Trace.
    RayRuntime::Detach();
    runtime.service.SetBackend(nullptr);  // ReleaseScene -> owner stop
    runtime.attached = false;
    runtime.attachedSimDma = false;
    runtime.owner.reset();
    runtime.attachedBase = 0;
    runtime.attachedEntryRva = 0;
    Broker().SetScene(0);
    if (reason && *reason) {
        Diagnostics::Info("[RAY-PROBE] detached (reason=%s)", reason);
    } else {
        Diagnostics::Warn("[RAY-PROBE] detached; live world occlusion is unavailable");
    }
}

bool AttachProbe() {
    ProbeRuntime& runtime = Runtime();
    const auto& offsets = offset::Active();
    if (!offsets.rayEntryRva) return false;

    uint64_t context = 0;
    if (!TryGetRayContext(context)) return false;

    const bool simDma = mem.IsSimDma();

    // Static scene chain: context + 0x220 -> sub60 -> setup + 0x1E8. This replaces the
    // one-time stack seed; +0x1E8 is the only game object the synthetic setup needs.
    RayScene::Chain chain;
    const auto decode = offsets.raySceneDecode == offset::RaySceneDecode::World155284
        ? RayScene::Decode::World155284
        : RayScene::Decode::CnNexon;
    const auto read = [simDma](uint64_t address, void* buffer, size_t size) {
        V2::Memory::DmaAdmissionController::ScopedContext rayScope(V2::Memory::DmaReadClass::Ray);
        return simDma ? mem.ReadForRay(address, buffer, size)
                      : mem.Read(address, buffer, size);
    };
    if (!RayScene::Resolve(context, SDK->dwGameBase, decode,
            offsets.raySceneSub60VtableRva, read, chain))
        return false;

    std::unique_ptr<IRayProbeOwner> owner;
    bool skipCodeHook = true;
    if (simDma) {
        EngineTrace::SimTraceBackend::Config simConfig{};
        simConfig.context = context;
        simConfig.setup1e8 = chain.setup1e8;
        simConfig.imageBase = SDK->dwGameBase;
        simConfig.imageSize = offsets.imageSize;
        simConfig.defaultBudgetMs = 80;
        simConfig.resolveContext = [](uint64_t& resolved) { return TryGetRayContext(resolved); };
        simConfig.filterItemResolver = [] {
            const auto current = OW::SnapshotLocalEntity();
            return current.address;
        };
        simConfig.reader = [](uint64_t address, void* buffer, size_t size) {
            return mem.ReadForRay(address, buffer, size);
        };
        simConfig.sharedStats = &runtime.simTraceStats;
        simConfig.onBindChanged = [&runtime](bool bound, uint64_t ctx, uint64_t mapId) {
            if (bound) {
                runtime.publishedContext.store(ctx, std::memory_order_release);
                runtime.publishedMapId.store(mapId, std::memory_order_release);
                runtime.publishedBound.store(true, std::memory_order_release);
            } else {
                runtime.publishedBound.store(false, std::memory_order_release);
                runtime.publishedMapId.store(0, std::memory_order_release);
            }
        };
        owner = std::make_unique<SimTraceOwner>(std::move(simConfig));
    } else {
        EngineTrace::VisionProbe::Config config;
        config.processName = "Overwatch.exe";
        config.entryRva = offsets.rayEntryRva;
        config.mask = offsets.rayMask;
        config.context = context;  // re-resolved by Start() if this copy goes stale
        config.filterObject = chain.setup1e8;
        // One filter entry excludes the local player's own body; without it a camera-origin
        // ray can hit self at fraction 0. Refresh the parent per trace so a hero swap does not
        // leave a stale entity pointer behind.
        const auto local = OW::SnapshotLocalEntity();
        config.filterCount = local.address ? 1 : 0;
        config.filterItems[0] = local.address;
        config.filterItemResolver = [] {
            const auto current = OW::SnapshotLocalEntity();
            return current.address;
        };
        // +0x1F8 is a writable scratch pointer, not a game object; the backend substitutes a
        // zeroed workspace page. +0x40 stays zero.
        config.sceneObject2 = 0;
        config.localObject = 0;
        config.auxCallback = 0;
        const int engines = ResolveConfiguredProbeEngines();
        runtime.configuredEngines.store(engines, std::memory_order_release);
        config.engines = engines;
        // Normal Overwatch world raycasts finish in ~2k-20k instructions (~1-3 ms). Cap at 250k
        // so a degenerate ray or stale cached heap page aborts in ~15-25 ms instead of stalling
        // all 6 engines for ~5 seconds and turning every Aim/Trigger ray Stale.
        config.instructionLimit = 250'000;
        config.timeoutUs = 0;  // instructionLimit is the only bound; no 15 ms timer floor
        config.refreshTouchedPages = false;  // static world pages stay cached for the scene
        config.skipCodeHook = true;  // native instructionLimit + unmapped-fetch hook remain active
        skipCodeHook = config.skipCodeHook;
        config.resolveContext = [](uint64_t& resolved) { return TryGetRayContext(resolved); };

        owner = std::make_unique<VisionProbeOwner>(
            std::move(config),
            [](uint64_t address, void* buffer, size_t size) {
                V2::Memory::DmaAdmissionController::ScopedContext rayScope(V2::Memory::DmaReadClass::Ray);
                return mem.Read(address, buffer, size);
            },
            SDK->dwGameBase, offsets.imageSize, 0);
    }

    runtime.owner = std::move(owner);
    runtime.service.SetBackend(runtime.owner->Backend());
    RayRuntime::Attach(&runtime.service);
    runtime.attached = true;
    runtime.attachedSimDma = simDma;
    runtime.attachedBase = SDK->dwGameBase;
    runtime.attachedEntryRva = offsets.rayEntryRva;
    runtime.attachedProfile = offset::ActiveProfile();
    runtime.publishedContext.store(context, std::memory_order_release);
    runtime.publishedSetup1e8.store(chain.setup1e8, std::memory_order_release);
    Diagnostics::Info(
        "[RAY-PROBE] attached mode=%s pid=%d base=0x%llX image=0x%X profile=%s entry_rva=0x%llX mask=0x%llX world_mask=0x%llX skip_code_hook=%d context=0x%llX chain_raw220=0x%llX chain_sub60=0x%llX chain_1e8=0x%llX setup_1f8=scratch setup_1a0=0",
        runtime.owner->ModeName(),
        static_cast<int>(ProcessConnection::ConnectedPid()),
        static_cast<unsigned long long>(SDK->dwGameBase),
        static_cast<unsigned int>(offsets.imageSize), offsets.name,
        static_cast<unsigned long long>(offsets.rayEntryRva),
        static_cast<unsigned long long>(offsets.rayMask),
        static_cast<unsigned long long>(RayRuntime::WorldRayMask()),
        skipCodeHook ? 1 : 0,
        static_cast<unsigned long long>(context),
        static_cast<unsigned long long>(chain.raw220),
        static_cast<unsigned long long>(chain.sub60),
        static_cast<unsigned long long>(chain.setup1e8));
    AdvanceScene("attach");
    return true;
}

void BuildTrianglesFromSimAabbs(const ecs_sim::SimColliderSceneHeader& hdr,
                                std::vector<Vector3>& outVertices,
                                std::vector<uint32_t>& outIndices) {
    outVertices.clear();
    outIndices.clear();
    const uint32_t count = (std::min)(hdr.obstacleCount, ecs_sim::kMaxSimColliderObstacles);
    outVertices.reserve(static_cast<size_t>(count) * 8u);
    outIndices.reserve(static_cast<size_t>(count) * 36u);
    static constexpr uint32_t kBoxTris[36] = {
        0, 1, 2, 0, 2, 3,  // -Z
        4, 6, 5, 4, 7, 6,  // +Z
        0, 4, 5, 0, 5, 1,  // -Y
        3, 2, 6, 3, 6, 7,  // +Y
        0, 3, 7, 0, 7, 4,  // -X
        1, 5, 6, 1, 6, 2,  // +X
    };
    for (uint32_t i = 0; i < count; ++i) {
        const auto& b = hdr.obstacles[i];
        if ((b.flags & ecs_sim::kColliderFlagEnabled) == 0u) continue;
        if (b.maxX <= b.minX || b.maxY <= b.minY || b.maxZ <= b.minZ) continue;
        const uint32_t base = static_cast<uint32_t>(outVertices.size());
        outVertices.push_back(Vector3(b.minX, b.minY, b.minZ));
        outVertices.push_back(Vector3(b.maxX, b.minY, b.minZ));
        outVertices.push_back(Vector3(b.maxX, b.maxY, b.minZ));
        outVertices.push_back(Vector3(b.minX, b.maxY, b.minZ));
        outVertices.push_back(Vector3(b.minX, b.minY, b.maxZ));
        outVertices.push_back(Vector3(b.maxX, b.minY, b.maxZ));
        outVertices.push_back(Vector3(b.maxX, b.maxY, b.maxZ));
        outVertices.push_back(Vector3(b.minX, b.maxY, b.maxZ));
        for (uint32_t idx : kBoxTris) {
            outIndices.push_back(base + idx);
        }
    }
}

void SyncEmbreeMapForWatchTick(ProbeRuntime& runtime) {
    const bool connected =
        ProcessConnection::IsConnected() && SDK->dwGameBase != 0 && SDK->IsInitialized();
    const bool useEmbree = UI::Preferences::ActiveUsesEmbree();
    uint64_t mapId = 0;
    if (connected && useEmbree) {
        const auto mapSnap = V2::Maps::Snapshot();
        if (OW::MapData::ValidId(mapSnap.id)) {
            mapId = mapSnap.id;
        }
    }

    if (!connected || !useEmbree) {
        runtime.syntheticEmbreeLoaded = false;
        runtime.syntheticEmbreeMapIndex = 0;
        runtime.syntheticEmbreeGeneration = 0;
    } else if (mem.IsSimDma()) {
        const uint64_t setup1e8 = runtime.publishedSetup1e8.load(std::memory_order_acquire);
        ecs_sim::SimColliderSceneHeader hdr{};
        if (setup1e8 != 0 &&
            mem.ReadForRay(static_cast<uintptr_t>(setup1e8), &hdr, sizeof(hdr)) &&
            hdr.magic == ecs_sim::kColliderSceneMagic &&
            hdr.version == ecs_sim::kColliderSceneVersion &&
            hdr.obstacleCount > 0) {
            const uint32_t mapIndex = static_cast<uint32_t>((mapId ? mapId : hdr.mapId) & 0xFFFFFFu);
            if (runtime.syntheticEmbreeLoaded &&
                runtime.syntheticEmbreeMapIndex == mapIndex &&
                runtime.syntheticEmbreeGeneration == hdr.generation &&
                EmbreeScene().IsLoaded()) {
                return;
            }
            std::vector<Vector3> verts;
            std::vector<uint32_t> indices;
            BuildTrianglesFromSimAabbs(hdr, verts, indices);
            if (!indices.empty()) {
                const uint64_t unloadGenBefore = runtime.embreeUnloadGen.load(std::memory_order_acquire);
                std::string synthErr;
                bool cancelled = false;
                if (EmbreeScene().LoadFromTriangles(verts, indices, mapIndex, "sim_synthetic_arena", &synthErr, &cancelled)) {
                    const bool stillConnected =
                        ProcessConnection::IsConnected() && SDK->dwGameBase != 0 && SDK->IsInitialized();
                    if (runtime.stopping.load(std::memory_order_acquire) ||
                        runtime.embreeUnloadGen.load(std::memory_order_acquire) != unloadGenBefore ||
                        !stillConnected || !UI::Preferences::ActiveUsesEmbree()) {
                        UnloadEmbreeMap();
                        runtime.syntheticEmbreeLoaded = false;
                        return;
                    }
                    runtime.syntheticEmbreeLoaded = true;
                    runtime.syntheticEmbreeMapIndex = mapIndex;
                    runtime.syntheticEmbreeGeneration = hdr.generation;
                    Diagnostics::Info(
                        "[EMBREE-MAP] loaded synthetic SimDMA arena map=0x%04X gen=%llu obstacles=%u tris=%zu",
                        mapIndex,
                        static_cast<unsigned long long>(hdr.generation),
                        hdr.obstacleCount,
                        indices.size() / 3u);
                } else if (!cancelled) {
                    Diagnostics::Warn("[EMBREE-MAP] synthetic SimDMA arena load failed: %s", synthErr.c_str());
                }
                return;
            }
        } else if (runtime.syntheticEmbreeLoaded) {
            // Transitioned from synthetic AABB arena to a real .tri-backed map (obstacleCount == 0).
            runtime.syntheticEmbreeLoaded = false;
            runtime.syntheticEmbreeMapIndex = 0;
            runtime.syntheticEmbreeGeneration = 0;
            UnloadEmbreeMap();
        }
    }

    const uint64_t unloadGenBefore = runtime.embreeUnloadGen.load(std::memory_order_acquire);
    std::string err;
    const EmbreeSyncAction action = SyncEmbreeMapState(connected, useEmbree, mapId, {}, &err);
    switch (action) {
    case EmbreeSyncAction::UnloadedDisconnected:
        Diagnostics::Info("[EMBREE-MAP] unloaded (reason=disconnected)");
        break;
    case EmbreeSyncAction::UnloadedModeOff:
        Diagnostics::Info("[EMBREE-MAP] unloaded (reason=mode_switched_off)");
        break;
    case EmbreeSyncAction::UnloadedNoActiveMap:
        Diagnostics::Info("[EMBREE-MAP] unloaded (reason=no_active_map)");
        break;
    case EmbreeSyncAction::Loaded: {
        const bool stillConnected =
            ProcessConnection::IsConnected() && SDK->dwGameBase != 0 && SDK->IsInitialized();
        if (runtime.stopping.load(std::memory_order_acquire) ||
            runtime.embreeUnloadGen.load(std::memory_order_acquire) != unloadGenBefore ||
            !stillConnected ||
            !UI::Preferences::ActiveUsesEmbree()) {
            UnloadEmbreeMap();
            Diagnostics::Info(
                "[EMBREE-MAP] unloaded newly built map=0x%04X (state changed during build)",
                static_cast<uint32_t>(mapId & 0xFFFFFFu));
            return;
        }
        const auto meta = EmbreeScene().Metadata();
        Diagnostics::Info(
            "[EMBREE-MAP] loaded map=0x%04X (%s) verts=%u tris=%u buildMs=%u path=%s",
            meta.mapIndex, meta.mapName.c_str(),
            meta.vertexCount, meta.triangleCount, meta.buildTimeMs,
            meta.triPath.c_str());
        break;
    }
    default:
        break;
    }
}

void WatchThread() {
    ProbeRuntime& runtime = Runtime();
    bool attachFailureLogged = false;
    while (!runtime.stopping.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lock(runtime.probeMutex);
            const bool connected =
                ProcessConnection::IsConnected() && SDK->dwGameBase != 0 && SDK->IsInitialized();
            const bool useRayBackend = UI::Preferences::ActiveRayBackend() != 0;
            const auto& offsets = offset::Active();
            if (!connected || !offsets.rayEntryRva) {
                if (runtime.attached) DetachProbe("disconnected");
                attachFailureLogged = false;
            } else if (!useRayBackend) {
                // Zero-ray modes (Lite / Vision) never allocate Unicorn engines or poll DMA ray context.
                if (runtime.attached) DetachProbe("mode_switched_off");
                attachFailureLogged = false;
            } else if (runtime.attached &&
                       (runtime.attachedBase != SDK->dwGameBase ||
                        runtime.attachedEntryRva != offsets.rayEntryRva ||
                        runtime.attachedProfile != offset::ActiveProfile() ||
                        runtime.attachedSimDma != mem.IsSimDma())) {
                Diagnostics::Info("[RAY-PROBE] process image/profile/transport changed; rebuilding probe");
                DetachProbe();
            } else if (!runtime.attached) {
                if (!AttachProbe() && !attachFailureLogged) {
                    Diagnostics::Warn(
                        "[RAY-PROBE] context or live setup seed not available yet (profile=%s); retrying",
                        offsets.name);
                    attachFailureLogged = true;
                }
            } else {
                attachFailureLogged = false;
                const bool started = runtime.owner && runtime.owner->Started();
                const uint64_t boundContext = runtime.owner ? runtime.owner->Context() : 0;
                const bool healthy = started && runtime.owner->Healthy();
                if (!started) {
                    runtime.publishedBound.store(false, std::memory_order_release);
                    if (NowMs() - runtime.lastBindAttemptMs >= kBindRetryMs)
                        AdvanceScene("bind_retry");
                } else {
                    runtime.publishedContext.store(boundContext, std::memory_order_release);
                    runtime.publishedMapId.store(runtime.owner->MapId(), std::memory_order_release);
                    runtime.publishedBound.store(true, std::memory_order_release);
                    uint64_t resolved = 0;
                    const bool resolvedOk = TryGetRayContext(resolved);
                    const uint32_t errWaves = Broker().ConsecutiveErrorWaves();
                    const uint32_t lastWaveUs = Broker().LastWaveLatencyUs();
                    const bool probeDegraded = errWaves >= 8;
                    if (lastWaveUs >= 150'000) {
                        static uint64_t lastSlowLogMs = 0;
                        const uint64_t nowMs = NowMs();
                        if (lastSlowLogMs == 0 || nowMs - lastSlowLogMs >= 2000) {
                            lastSlowLogMs = nowMs;
                            Diagnostics::Warn(
                                "[RAY-PROBE] slow wave detected lastWaveMs=%.1f errWaves=%u",
                                static_cast<double>(lastWaveUs) / 1000.0, errWaves);
                        }
                    }
                    if (!resolvedOk || !healthy || resolved != boundContext || probeDegraded) {
                        // The level instance changed, died, or cached dynamic heap pages went
                        // stale causing repeated trace errors. Drop the engines and page cache
                        // so the next tick re-resolves fresh memory cleanly.
                        Diagnostics::Info(
                            "[RAY-PROBE] scene change detected (%s, errWaves=%u, lastWaveMs=%.1f); releasing engines and page cache",
                            !resolvedOk ? "context_unresolved"
                                        : (!healthy ? "context_dead"
                                                    : (probeDegraded ? "stale_page_errors" : "context_changed")),
                            errWaves, static_cast<double>(lastWaveUs) / 1000.0);
                        DetachProbe();
                    }
                }
            }
        }
        // Mode 3 (HybridEmbree): synchronize static OWTR .tri BVH OFF probeMutex so disk I/O
        // and BVH compilation never stall StopProbe() or DetachProbeForDisconnect().
        SyncEmbreeMapForWatchTick(runtime);
        std::this_thread::sleep_for(std::chrono::milliseconds(kWatchIntervalMs));
    }
    {
        std::lock_guard<std::mutex> lock(runtime.probeMutex);
        DetachProbe();
    }
    UnloadEmbreeMap();
}

}  // namespace

void StartProbe() {
    ProbeRuntime& runtime = Runtime();
    if (runtime.running.exchange(true, std::memory_order_acq_rel)) return;
    runtime.stopping.store(false, std::memory_order_release);
    runtime.sceneEpoch = 0;
    runtime.lastBindAttemptMs = 0;
    runtime.simTraceStats.Reset();
    runtime.publishedBound.store(false, std::memory_order_release);
    runtime.publishedEpoch.store(0, std::memory_order_release);
    runtime.publishedContext.store(0, std::memory_order_release);
    runtime.publishedMapId.store(0, std::memory_order_release);
    runtime.publishedSetup1e8.store(0, std::memory_order_release);
    const int engines = ResolveConfiguredProbeEngines();
    runtime.configuredEngines.store(engines, std::memory_order_release);
    runtime.worker = std::thread(WatchThread);
    Diagnostics::Info("[RAY-PROBE] owner started (interval_ms=%lu engines=%d)",
        static_cast<unsigned long>(kWatchIntervalMs), engines);
}

void StopProbe() {
    ProbeRuntime& runtime = Runtime();
    if (!runtime.running.exchange(false, std::memory_order_acq_rel)) return;
    runtime.stopping.store(true, std::memory_order_release);
    runtime.embreeUnloadGen.fetch_add(1, std::memory_order_acq_rel);
    if (runtime.worker.joinable()) runtime.worker.join();
    {
        std::lock_guard<std::mutex> lock(runtime.probeMutex);
        DetachProbe();
        runtime.sceneEpoch = 0;
    }
    UnloadEmbreeMap();
    Diagnostics::Info("[RAY-PROBE] owner stopped");
}

void DetachProbeForDisconnect() {
    ProbeRuntime& runtime = Runtime();
    runtime.embreeUnloadGen.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(runtime.probeMutex);
        if (runtime.attached) {
            Diagnostics::Info("[RAY-PROBE] synchronous detach requested by process disconnect/drain");
            DetachProbe();
        }
    }
    UnloadEmbreeMap();
}

bool ProbeRunning() noexcept { return Runtime().running.load(std::memory_order_acquire); }

uint64_t SceneEpoch() noexcept {
    return Runtime().publishedEpoch.load(std::memory_order_acquire);
}

int ProbeEngineCount() noexcept {
    return Runtime().configuredEngines.load(std::memory_order_acquire);
}

SimTraceStats SimTraceStatsSnapshot() noexcept {
    const auto snap = Runtime().simTraceStats.Snapshot();
    SimTraceStats out{};
    out.traces = snap.traces;
    out.coldPageReads = snap.coldPageReads;
    out.warmCacheHits = snap.warmCacheHits;
    out.timeouts = snap.timeouts;
    out.occludedCount = snap.occludedCount;
    out.clearCount = snap.clearCount;
    out.lastLatencyUs = snap.lastLatencyUs;
    out.maxLatencyUs = snap.maxLatencyUs;
    return out;
}

ProbeStatus ProbeStatusSnapshot() noexcept {
    const auto& runtime = Runtime();
    ProbeStatus status{};
    status.active = HasAttachedService();
    status.bound = runtime.publishedBound.load(std::memory_order_acquire);
    status.sceneEpoch = runtime.publishedEpoch.load(std::memory_order_acquire);
    status.levelContext = runtime.publishedContext.load(std::memory_order_acquire);
    status.mapId = runtime.publishedMapId.load(std::memory_order_acquire);
    return status;
}

}  // namespace OW::RayRuntime

