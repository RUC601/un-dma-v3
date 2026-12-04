#pragma once

#include "Game/EngineTrace.hpp"
#include "Utils/Types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace OW::EmbreeWorld {

struct StaticRayHit {
    bool valid = false;         // false if scene missing or degenerate/non-finite ray
    bool hit = false;           // true if blocked by static world geometry
    float fraction = 1.0f;      // [0, 1] along start -> end (1.0 when clear)
    Vector3 hitPosition{};
    Vector3 hitNormal{};        // unit normal oriented toward ray origin when hasHitNormal == true
    bool hasHitNormal = false;
    uint32_t primId = 0xFFFFFFFFu;
    uint32_t latencyUs = 0;
};

struct MapMetadata {
    uint32_t mapIndex = 0;      // lower 24 bits of OW::MapData::Snapshot::id (e.g. 0x0688)
    std::string mapName;
    std::string triPath;
    uint32_t vertexCount = 0;
    uint32_t triangleCount = 0;
    Vector3 aabbMin{};
    Vector3 aabbMax{};
    uint32_t buildTimeMs = 0;
    uint64_t sceneGeneration = 0;
};

// Immutable, thread-safe compiled Embree 4 CPU BVH for one static Overwatch map.
// Multiple consumer threads may invoke TraceSegment / IsSegmentOccluded / OccludedBatch8
// concurrently with zero locking once obtained via EmbreeWorldScene::Snapshot().
class CompiledScene final {
public:
    CompiledScene();
    ~CompiledScene();

    CompiledScene(const CompiledScene&) = delete;
    CompiledScene& operator=(const CompiledScene&) = delete;

    bool Valid() const noexcept;
    const MapMetadata& Metadata() const noexcept { return metadata_; }

    // Closest-hit segment query (uses Embree rtcIntersect1; returns fraction, hitPos, hitNormal).
    StaticRayHit TraceSegment(const Vector3& start,
                              const Vector3& end,
                              float tNearEps = 1e-4f) const noexcept;

    // Fast any-hit occlusion query (uses Embree rtcOccluded1; early-exits on first triangle hit).
    // Returns true if blocked by static geometry, false if clear or degenerate segment.
    bool IsSegmentOccluded(const Vector3& start,
                           const Vector3& end,
                           float tNearEps = 1e-4f) const noexcept;

    // SIMD 8-wide packet occlusion batch (uses Embree rtcOccluded8 for coherent bundles like
    // hitbox multipoints and bilateral corner sweeps). Writes 1 if occluded, 0 if clear.
    void OccludedBatch(std::span<const std::pair<Vector3, Vector3>> segments,
                       std::span<uint8_t> outOccluded,
                       float tNearEps = 1e-4f,
                       bool coherent = true) const noexcept;

    // SIMD 8-wide packet closest-hit batch query (uses Embree rtcIntersect8 with scalar tail).
    void TraceBatch(std::span<const std::pair<Vector3, Vector3>> segments,
                    std::span<StaticRayHit> outHits,
                    float tNearEps = 1e-4f,
                    bool coherent = true) const noexcept;

    // Convenience converter to EngineTrace::Result for seamless broker/pipeline interop.
    EngineTrace::Result TraceEngineResult(const EngineTrace::Request& request,
                                          float tNearEps = 1e-4f) const noexcept;

private:
    friend class EmbreeWorldScene;

    struct Impl;
    std::unique_ptr<Impl> impl_;
    MapMetadata metadata_{};
};

using CompiledScenePtr = std::shared_ptr<const CompiledScene>;

// Owns the Embree 4 CPU RTCDevice and atomically publishes immutable CompiledScene snapshots.
// Pure CPU (AVX2/AVX-512 + TBB), zero GPU / DX11 / DMA usage.
class EmbreeWorldScene final {
public:
    EmbreeWorldScene();
    ~EmbreeWorldScene();

    EmbreeWorldScene(const EmbreeWorldScene&) = delete;
    EmbreeWorldScene& operator=(const EmbreeWorldScene&) = delete;

    // Validates and compiles an OWTR v1 binary `.tri` collision file into an Embree BVH.
    // Disk I/O and BVH compilation run lock-free; publication is atomically skipped if
    // Unload() or a newer load supersedes this request before compilation finishes.
    bool LoadOwtrFile(const std::string& triPath,
                      uint32_t mapIndex = 0,
                      std::string mapName = {},
                      std::string* outError = nullptr,
                      bool* outCancelled = nullptr);

    // Compiles raw triangles (3 indices per triangle, native OW right-handed +Y up meters).
    // Ideal for deterministic synthetic unit tests and local simulation harnesses.
    bool LoadFromTriangles(std::span<const Vector3> vertices,
                           std::span<const uint32_t> indices,
                           uint32_t mapIndex = 0,
                           std::string mapName = {},
                           std::string* outError = nullptr,
                           bool* outCancelled = nullptr);

    // Locates and loads `<HEX4>_*.tri` matching `mapIndex & 0xFFFFFFu` under `mapGeometryRoot`
    // (or default search roots when empty: UN_DMA_MAP_GEOMETRY_DIR, <exeDir>/assets/maps
    // with dev parent-directory fallbacks, and ./assets/maps).
    bool LoadMapByIndex(uint32_t mapIndex,
                        const std::string& mapGeometryRoot = {},
                        std::string* outError = nullptr,
                        bool* outCancelled = nullptr);

    // Resolves the `.tri` file path for a given 24-bit map index without compiling.
    static std::string ResolveTriPathForMapIndex(uint32_t mapIndex,
                                                 const std::string& mapGeometryRoot = {});

    // Non-blocking unload: immediately clears the active scene snapshot and cancels any
    // in-flight load without stalling on disk I/O or BVH compilation.
    void Unload();

    CompiledScenePtr Snapshot() const noexcept;
    bool IsLoaded() const noexcept;
    bool HasDevice() const noexcept;
    uint32_t LoadedMapIndex() const noexcept;
    uint64_t SceneGeneration() const noexcept;
    uint64_t UnloadGeneration() const noexcept;
    MapMetadata Metadata() const;

    struct DeviceImpl;

private:
    std::shared_ptr<DeviceImpl> EnsureDevice();
    bool PublishCompiledScene(std::shared_ptr<CompiledScene> compiled,
                              uint64_t requestEpoch,
                              uint32_t mapIndex,
                              std::string* outError,
                              bool* outCancelled);

    mutable std::mutex mutex_;
    std::shared_ptr<DeviceImpl> device_;
    CompiledScenePtr activeScene_;
    std::atomic<bool> hasDevice_{false};
    std::atomic<bool> loaded_{false};
    std::atomic<uint32_t> loadedMapIndex_{0};
    std::atomic<uint64_t> sceneGeneration_{0};
    std::atomic<uint64_t> requestEpoch_{0};
    std::atomic<uint64_t> unloadGeneration_{0};
};

}  // namespace OW::EmbreeWorld
