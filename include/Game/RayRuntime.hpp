#pragma once

#include "Game/EmbreeWorldScene.hpp"
#include "Game/RayQueryBroker.hpp"

#include <cstdint>
#include <string>

namespace OW::RayRuntime {

void Start();
void Stop();
void Attach(EngineTrace::Service* service);
void Detach();
bool HasAttachedService() noexcept;
void SetScene(uint64_t sceneEpoch);
EngineTrace::RayQueryBroker& Broker();

// ---------------------------------------------------------------------------
// Live UniCore probe (V3 product integration)
//
// The probe owner resolves the level context through the product's own
// TryGetRayContext() (Game/Decrypt.hpp), builds the VisionProbe engines from the active
// profile (entry RVA, mask, image size), and watches the scene:
//
//   * the context vtable must stay inside the module image (one DMA qword), and
//   * the freshly resolved context must equal the one the engines were bound to.
//
// Either check failing means a new level instance (map/match change) or a dead one. The
// owner then advances the ray scene epoch and calls RayQueryBroker::SetScene(); the
// broker releases the old engines and their page cache on its own thread and binds the
// new context. No stack capture and no setup template file are involved.
// ---------------------------------------------------------------------------

void StartProbe();
void StopProbe();
// Synchronously detaches the live probe and drains any in-flight Unicorn Trace
// before the process session detaches target memory or closes the DMA handle.
void DetachProbeForDisconnect();
bool ProbeRunning() noexcept;

// Scene epoch owned by the probe owner. 0 means no live ray scene: consumers must treat
// world occlusion as unavailable instead of reusing an older scene's answers.
uint64_t SceneEpoch() noexcept;

// Configured concurrent Unicorn engine count for live VisionProbe batches (default 6).
int ProbeEngineCount() noexcept;

// Active profile's verified static world-occlusion mask (setup + 0x58).
uint64_t WorldRayMask() noexcept;

// Active profile's verified dynamic barrier-layer mask for Slot 3 WaitBarrierDrop queries.
// Returns 0 when the active build has no live-verified barrier mask yet.
uint64_t BarrierRayMask() noexcept;

// Explicit test-only seam to exercise the full Slot 3 barrier pipeline offline without
// fabricating unverified profile offsets. Passing 0 restores the active profile value.
void SetBarrierRayMaskOverrideForTest(uint64_t mask) noexcept;

// ---------------------------------------------------------------------------
// Embree 4 CPU static map geometry (Mode 3: HybridEmbree)
// ---------------------------------------------------------------------------

enum class EmbreeSyncAction : uint8_t {
    NoOp = 0,
    Loaded,
    UnloadedDisconnected,
    UnloadedModeOff,
    UnloadedNoActiveMap,
    LoadFailed,
    LoadCancelled,
};

EmbreeWorld::EmbreeWorldScene& EmbreeScene();
EmbreeWorld::CompiledScenePtr SnapshotEmbreeScene() noexcept;
bool HasLoadedEmbreeMap() noexcept;
uint32_t LoadedEmbreeMapIndex() noexcept;
// Ensures the OWTR v1 `.tri` map corresponding to `mapResourceId & 0xFFFFFF` is compiled
// into EmbreeScene(). No-op if already loaded for that map index. Never blocks UnloadEmbreeMap().
bool EnsureEmbreeMapLoaded(uint64_t mapResourceId,
                           const std::string& mapGeometryRoot = {},
                           std::string* outError = nullptr);
// Non-blocking unload: immediately clears the active Embree BVH and cancels any in-flight load.
void UnloadEmbreeMap();
// Testable lifecycle sync helper used by RayProbeRuntime::WatchThread (runs off probeMutex).
EmbreeSyncAction SyncEmbreeMapState(bool connected,
                                    bool useEmbree,
                                    uint64_t mapResourceId,
                                    const std::string& mapGeometryRoot = {},
                                    std::string* outError = nullptr);

struct SimTraceStats {
    uint64_t traces = 0;
    uint64_t coldPageReads = 0;
    uint64_t warmCacheHits = 0;
    uint64_t timeouts = 0;
    uint64_t occludedCount = 0;
    uint64_t clearCount = 0;
    uint32_t lastLatencyUs = 0;
    uint32_t maxLatencyUs = 0;
};

struct ProbeStatus {
    bool active = false;
    bool bound = false;
    uint64_t sceneEpoch = 0;
    uint64_t levelContext = 0;
    uint64_t mapId = 0;
};

SimTraceStats SimTraceStatsSnapshot() noexcept;
ProbeStatus ProbeStatusSnapshot() noexcept;

}  // namespace OW::RayRuntime
