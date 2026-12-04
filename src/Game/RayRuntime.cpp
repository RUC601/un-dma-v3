#include "Game/RayRuntime.hpp"

#include "Game/Offsets.hpp"

#include <atomic>
#include <mutex>

namespace OW::RayRuntime {
namespace {
EngineTrace::RayQueryBroker broker;
std::atomic<uint64_t> barrierMaskOverrideForTest{0};
EmbreeWorld::EmbreeWorldScene embreeScene;
std::mutex embreeStateMutex;
uint32_t lastFailedMapIndex = 0;
std::atomic<uint64_t> externalUnloadGen{0};
}

void Start() {
    broker.SetScene(0);
    broker.Start();
}

void Stop() { broker.Stop(); }

void Attach(EngineTrace::Service* service) { broker.Attach(service); }

void Detach() { broker.Detach(); }

bool HasAttachedService() noexcept { return broker.HasService(); }

void SetScene(uint64_t sceneEpoch) { broker.SetScene(sceneEpoch); }

EngineTrace::RayQueryBroker& Broker() { return broker; }

uint64_t WorldRayMask() noexcept {
    const uint64_t mask = offset::Active().rayWorldMask;
    return mask != 0 ? mask : EngineTrace::kDefaultWorldMask;
}

uint64_t BarrierRayMask() noexcept {
    const uint64_t overrideMask = barrierMaskOverrideForTest.load(std::memory_order_acquire);
    if (overrideMask != 0)
        return overrideMask;
    return offset::Active().rayBarrierMask;
}

void SetBarrierRayMaskOverrideForTest(uint64_t mask) noexcept {
    barrierMaskOverrideForTest.store(mask, std::memory_order_release);
}

EmbreeWorld::EmbreeWorldScene& EmbreeScene() { return embreeScene; }

EmbreeWorld::CompiledScenePtr SnapshotEmbreeScene() noexcept {
    return embreeScene.Snapshot();
}

bool HasLoadedEmbreeMap() noexcept { return embreeScene.IsLoaded(); }

uint32_t LoadedEmbreeMapIndex() noexcept { return embreeScene.LoadedMapIndex(); }

bool EnsureEmbreeMapLoaded(uint64_t mapResourceId,
                           const std::string& mapGeometryRoot,
                           std::string* outError) {
    const uint32_t mapIndex = static_cast<uint32_t>(mapResourceId & 0xFFFFFFu);
    if (mapIndex == 0) {
        if (embreeScene.IsLoaded()) {
            embreeScene.Unload();
        }
        {
            std::lock_guard<std::mutex> lock(embreeStateMutex);
            lastFailedMapIndex = 0;
        }
        if (outError) *outError = "Map resource ID is 0";
        return false;
    }
    if (embreeScene.IsLoaded() && embreeScene.LoadedMapIndex() == mapIndex) {
        return true;
    }

    const uint64_t unloadGenBefore = externalUnloadGen.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(embreeStateMutex);
        if (embreeScene.IsLoaded() && embreeScene.LoadedMapIndex() == mapIndex) {
            return true;
        }
        if (mapGeometryRoot.empty() && lastFailedMapIndex == mapIndex) {
            // Never keep a stale previous map's BVH active across map transitions.
            if (embreeScene.IsLoaded() && embreeScene.LoadedMapIndex() != mapIndex) {
                embreeScene.Unload();
            }
            if (outError) *outError = "Previously failed to locate OWTR .tri for this map index";
            return false;
        }
    }

    // Drop any previous map's BVH immediately before loading the new map so Mode 3 falls back
    // cleanly to UniCore while compiling (or if the new map lacks an offline .tri).
    if (embreeScene.IsLoaded() && embreeScene.LoadedMapIndex() != mapIndex) {
        embreeScene.Unload();
    }

    if (externalUnloadGen.load(std::memory_order_acquire) != unloadGenBefore) {
        if (outError) *outError = "Embree map load cancelled by unload";
        return false;
    }

    std::string err;
    bool cancelled = false;
    const bool ok = embreeScene.LoadMapByIndex(mapIndex, mapGeometryRoot, &err, &cancelled);
    if (ok) {
        if (externalUnloadGen.load(std::memory_order_acquire) != unloadGenBefore) {
            embreeScene.Unload();
            if (outError) *outError = "Embree map load cancelled by concurrent unload";
            return false;
        }
        std::lock_guard<std::mutex> lock(embreeStateMutex);
        lastFailedMapIndex = 0;
        return true;
    }
    if (!cancelled && mapGeometryRoot.empty()) {
        std::lock_guard<std::mutex> lock(embreeStateMutex);
        lastFailedMapIndex = mapIndex;
    }
    if (outError) *outError = std::move(err);
    return false;
}

void UnloadEmbreeMap() {
    externalUnloadGen.fetch_add(1, std::memory_order_acq_rel);
    embreeScene.Unload();
    std::lock_guard<std::mutex> lock(embreeStateMutex);
    lastFailedMapIndex = 0;
}

EmbreeSyncAction SyncEmbreeMapState(bool connected,
                                    bool useEmbree,
                                    uint64_t mapResourceId,
                                    const std::string& mapGeometryRoot,
                                    std::string* outError) {
    if (!connected || !useEmbree) {
        if (HasLoadedEmbreeMap()) {
            UnloadEmbreeMap();
            return !connected
                ? EmbreeSyncAction::UnloadedDisconnected
                : EmbreeSyncAction::UnloadedModeOff;
        }
        {
            std::lock_guard<std::mutex> lock(embreeStateMutex);
            lastFailedMapIndex = 0;
        }
        return EmbreeSyncAction::NoOp;
    }

    const uint32_t mapIndex = static_cast<uint32_t>(mapResourceId & 0xFFFFFFu);
    if (mapIndex == 0) {
        if (HasLoadedEmbreeMap()) {
            UnloadEmbreeMap();
            return EmbreeSyncAction::UnloadedNoActiveMap;
        }
        return EmbreeSyncAction::NoOp;
    }

    if (HasLoadedEmbreeMap() && LoadedEmbreeMapIndex() == mapIndex) {
        return EmbreeSyncAction::NoOp;
    }

    const uint64_t unloadGenBefore = externalUnloadGen.load(std::memory_order_acquire);
    std::string err;
    if (EnsureEmbreeMapLoaded(mapResourceId, mapGeometryRoot, &err)) {
        return EmbreeSyncAction::Loaded;
    }
    if (outError) *outError = std::move(err);
    if (externalUnloadGen.load(std::memory_order_acquire) != unloadGenBefore) {
        return EmbreeSyncAction::LoadCancelled;
    }
    return EmbreeSyncAction::LoadFailed;
}

}  // namespace OW::RayRuntime
