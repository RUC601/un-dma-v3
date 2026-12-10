#include "Game/EngineTrace/SimTraceBackend.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <limits>

namespace OW::EngineTrace {
namespace {

using SteadyClock = std::chrono::steady_clock;

bool IsFiniteVec3(const Vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool IsValidAabb(const ecs_sim::SimColliderAabb& box) noexcept {
    if ((box.flags & ecs_sim::kColliderFlagEnabled) == 0u) return false;
    if (!std::isfinite(box.minX) || !std::isfinite(box.minY) || !std::isfinite(box.minZ) ||
        !std::isfinite(box.maxX) || !std::isfinite(box.maxY) || !std::isfinite(box.maxZ)) {
        return false;
    }
    return box.minX <= box.maxX && box.minY <= box.maxY && box.minZ <= box.maxZ;
}

bool PointInsideAabb(const Vec3& p, const ecs_sim::SimColliderAabb& box) noexcept {
    return p.x >= box.minX && p.x <= box.maxX &&
           p.y >= box.minY && p.y <= box.maxY &&
           p.z >= box.minZ && p.z <= box.maxZ;
}

uint32_t ElapsedMicros(SteadyClock::time_point start) noexcept {
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
        SteadyClock::now() - start).count();
    if (us <= 0) return 0u;
    if (us >= static_cast<long long>((std::numeric_limits<uint32_t>::max)())) {
        return (std::numeric_limits<uint32_t>::max)();
    }
    return static_cast<uint32_t>(us);
}

uint32_t HashPointToPage(const Vec3& p, uint32_t pageCount) noexcept {
    if (pageCount == 0u) return 0u;
    // Quantize world coordinates into 4-meter spatial cells and hash deterministically.
    const int32_t cx = static_cast<int32_t>(std::floor(p.x * 0.25f));
    const int32_t cy = static_cast<int32_t>(std::floor(p.y * 0.25f));
    const int32_t cz = static_cast<int32_t>(std::floor(p.z * 0.25f));
    uint64_t h = static_cast<uint64_t>(static_cast<uint32_t>(cx)) * 0x9E3779B97F4A7C15ULL;
    h ^= static_cast<uint64_t>(static_cast<uint32_t>(cy)) * 0xBF58476D1CE4E5B9ULL;
    h ^= static_cast<uint64_t>(static_cast<uint32_t>(cz)) * 0x94D049BB133111EBULL;
    h ^= (h >> 30);
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= (h >> 27);
    return static_cast<uint32_t>(h % static_cast<uint64_t>(pageCount));
}

Vec3 ComputeFiniteHitNormal(const Vec3& hitPos,
                            const Vec3& dir,
                            float dirLenSq,
                            float t,
                            const ecs_sim::SimColliderAabb& box) noexcept {
    // Ray starts inside the AABB: point normal opposite the ray direction if defined.
    if (t <= 1e-6f && PointInsideAabb(hitPos, box)) {
        if (dirLenSq > 1e-12f) {
            const float invLen = 1.0f / std::sqrt(dirLenSq);
            const Vec3 n{-dir.x * invLen, -dir.y * invLen, -dir.z * invLen};
            if (IsFiniteVec3(n)) return n;
        }
        return Vec3{0.0f, 1.0f, 0.0f};
    }

    const float dists[6] = {
        std::fabs(hitPos.x - box.minX),
        std::fabs(hitPos.x - box.maxX),
        std::fabs(hitPos.y - box.minY),
        std::fabs(hitPos.y - box.maxY),
        std::fabs(hitPos.z - box.minZ),
        std::fabs(hitPos.z - box.maxZ),
    };
    static constexpr Vec3 kNormals[6] = {
        {-1.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {0.0f, -1.0f, 0.0f},
        {0.0f, 1.0f, 0.0f},
        {0.0f, 0.0f, -1.0f},
        {0.0f, 0.0f, 1.0f},
    };
    int bestFace = 3;  // +Y fallback
    float bestDist = (std::numeric_limits<float>::max)();
    for (int i = 0; i < 6; ++i) {
        if (std::isfinite(dists[i]) && dists[i] < bestDist) {
            bestDist = dists[i];
            bestFace = i;
        }
    }
    return kNormals[bestFace];
}

}  // namespace

SimTraceBackend::SimTraceBackend(Config config) : config_(std::move(config)) {}

SimTraceBackend::~SimTraceBackend() { ReleaseScene(); }

uint64_t SimTraceBackend::FullMapIdFromHeader(uint32_t lowMapId) noexcept {
    const uint64_t low24 = static_cast<uint64_t>(lowMapId) & 0xFFFFFFULL;
    return low24 != 0ULL ? (0x0800000000000000ULL | low24) : 0ULL;
}

bool SimTraceBackend::ReadColliderHeader(ecs_sim::SimColliderSceneHeader& out) const {
    if (!config_.reader || !config_.setup1e8) return false;
    ecs_sim::SimColliderSceneHeader candidate{};
    if (!config_.reader(config_.setup1e8, &candidate, sizeof(candidate))) return false;
    if (candidate.magic != ecs_sim::kColliderSceneMagic ||
        candidate.version != ecs_sim::kColliderSceneVersion) {
        return false;
    }
    if (candidate.obstacleCount > ecs_sim::kMaxSimColliderObstacles) {
        candidate.obstacleCount = ecs_sim::kMaxSimColliderObstacles;
    }
    out = candidate;
    return true;
}

bool SimTraceBackend::BindScene(uint64_t sceneEpoch) {
    ReleaseScene();
    if (sceneEpoch == 0 || !config_.reader || !config_.setup1e8) {
        return false;
    }

    uint64_t activeContext = config_.context;
    if (config_.resolveContext) {
        uint64_t resolved = 0;
        if (!config_.resolveContext(resolved) || !resolved) {
            return false;
        }
        // If our setup1e8 was resolved for a specific context and the live context
        // already changed before BindScene ran, refuse to bind stale geometry so
        // WatchThread detaches and re-resolves RayScene::Resolve for the new level.
        if (config_.context != 0 && resolved != config_.context) {
            return false;
        }
        activeContext = resolved;
    }
    if (!activeContext) {
        return false;
    }

    ecs_sim::SimColliderSceneHeader hdr{};
    if (!ReadColliderHeader(hdr)) {
        return false;
    }

    header_ = hdr;
    touchedPages_.clear();
    const uint64_t fullMapId = FullMapIdFromHeader(hdr.mapId);
    boundSceneEpoch_.store(sceneEpoch, std::memory_order_release);
    boundContext_.store(activeContext, std::memory_order_release);
    boundMapId_.store(fullMapId, std::memory_order_release);
    bound_.store(true, std::memory_order_release);
    if (config_.onBindChanged) {
        config_.onBindChanged(true, activeContext, fullMapId);
    }
    return true;
}

void SimTraceBackend::ReleaseScene() {
    const bool wasBound = bound_.exchange(false, std::memory_order_acq_rel);
    boundSceneEpoch_.store(0, std::memory_order_release);
    boundContext_.store(0, std::memory_order_release);
    boundMapId_.store(0, std::memory_order_release);
    touchedPages_.clear();
    header_ = ecs_sim::SimColliderSceneHeader{};
    if (wasBound && config_.onBindChanged) {
        config_.onBindChanged(false, 0, 0);
    }
}

bool SimTraceBackend::Healthy() const {
    const uint64_t ctx = boundContext_.load(std::memory_order_acquire);
    if (!bound_.load(std::memory_order_acquire) || !config_.reader || !ctx) {
        return false;
    }
    uint64_t vtable = 0;
    if (!config_.reader(ctx, &vtable, sizeof(vtable))) {
        return false;
    }
    if (config_.imageBase && config_.imageSize) {
        if (vtable < config_.imageBase || vtable >= config_.imageBase + config_.imageSize) {
            return false;
        }
    }
    return true;
}

Status SimTraceBackend::Trace(const Request& request, Result& result) {
    const auto startTime = SteadyClock::now();
    result = Result{};

    if (!bound_.load(std::memory_order_acquire) || !config_.reader) {
        result.status = Status::Unavailable;
        return Status::Unavailable;
    }
    const uint64_t boundEpoch = boundSceneEpoch_.load(std::memory_order_acquire);
    if (request.sceneEpoch != boundEpoch) {
        result.status = Status::InvalidScene;
        return Status::InvalidScene;
    }
    if (!IsFiniteVec3(request.start) || !IsFiniteVec3(request.end)) {
        result.status = Status::Error;
        return Status::Error;
    }

    const uint32_t effectiveBudgetMs =
        request.budgetMs != 0u ? request.budgetMs : config_.defaultBudgetMs;
    const uint64_t budgetUs = static_cast<uint64_t>(effectiveBudgetMs) * 1000ULL;

    auto& stats = StatsSink();
    auto finishTimeout = [&]() -> Status {
        const uint32_t elapsed = ElapsedMicros(startTime);
        result.status = Status::Timeout;
        result.overBudget = true;
        result.latencyUs = elapsed;
        stats.traces.fetch_add(1, std::memory_order_relaxed);
        stats.timeouts.fetch_add(1, std::memory_order_relaxed);
        stats.UpdateLatencyUs(elapsed);
        return Status::Timeout;
    };

    // 1. Live generation probe on setup1e8 through the single-port SimDma bus.
    //    Ensures continuous ray bus traffic even after collision pages are warm
    //    and refreshes obstacles if the simulator updates collider generation in-place.
    uint64_t liveGeneration = 0;
    const uint64_t genVa =
        config_.setup1e8 + offsetof(ecs_sim::SimColliderSceneHeader, generation);
    if (!config_.reader(genVa, &liveGeneration, sizeof(liveGeneration))) {
        const uint32_t elapsed = ElapsedMicros(startTime);
        result.status = Status::Error;
        result.latencyUs = elapsed;
        stats.traces.fetch_add(1, std::memory_order_relaxed);
        stats.UpdateLatencyUs(elapsed);
        return Status::Error;
    }
    if (budgetUs > 0ULL && ElapsedMicros(startTime) > budgetUs) {
        return finishTimeout();
    }
    if (liveGeneration != header_.generation) {
        ecs_sim::SimColliderSceneHeader refreshed{};
        if (!ReadColliderHeader(refreshed)) {
            const uint32_t elapsed = ElapsedMicros(startTime);
            result.status = Status::Error;
            result.latencyUs = elapsed;
            stats.traces.fetch_add(1, std::memory_order_relaxed);
            stats.UpdateLatencyUs(elapsed);
            return Status::Error;
        }
        header_ = refreshed;
        touchedPages_.clear();
        const uint64_t fullMapId = FullMapIdFromHeader(header_.mapId);
        boundMapId_.store(fullMapId, std::memory_order_release);
        if (config_.onBindChanged) {
            config_.onBindChanged(true, boundContext_.load(std::memory_order_acquire), fullMapId);
        }
        if (budgetUs > 0ULL && ElapsedMicros(startTime) > budgetUs) {
            return finishTimeout();
        }
    }

    // 2. Simulate Unicorn cold/warm demand-page reads against heapBase collision pages.
    bool hadColdRead = false;
    if (header_.collisionPagesVa != 0ULL && header_.collisionPageCount > 0u) {
        const Vec3 mid{
            0.5f * (request.start.x + request.end.x),
            0.5f * (request.start.y + request.end.y),
            0.5f * (request.start.z + request.end.z),
        };
        const std::array<uint32_t, 3> candidates{
            HashPointToPage(request.start, header_.collisionPageCount),
            HashPointToPage(mid, header_.collisionPageCount),
            HashPointToPage(request.end, header_.collisionPageCount),
        };
        std::array<uint8_t, 4096> pageScratch{};
        for (size_t i = 0; i < candidates.size(); ++i) {
            const uint32_t pageIdx = candidates[i];
            bool duplicate = false;
            for (size_t prev = 0; prev < i; ++prev) {
                if (candidates[prev] == pageIdx) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) continue;

            if (touchedPages_.find(pageIdx) == touchedPages_.end()) {
                const uint64_t pageVa =
                    header_.collisionPagesVa + static_cast<uint64_t>(pageIdx) * 4096ULL;
                if (!config_.reader(pageVa, pageScratch.data(), pageScratch.size())) {
                    const uint32_t elapsed = ElapsedMicros(startTime);
                    result.status = Status::Error;
                    result.latencyUs = elapsed;
                    stats.traces.fetch_add(1, std::memory_order_relaxed);
                    stats.UpdateLatencyUs(elapsed);
                    return Status::Error;
                }
                touchedPages_.insert(pageIdx);
                hadColdRead = true;
                stats.coldPageReads.fetch_add(1, std::memory_order_relaxed);
                if (budgetUs > 0ULL && ElapsedMicros(startTime) > budgetUs) {
                    return finishTimeout();
                }
            } else {
                stats.warmCacheHits.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    // 3. Resolve local-entity exclusion via filterItemResolver (same pattern as VisionProbe).
    const uint64_t excludedEntity =
        config_.filterItemResolver ? config_.filterItemResolver() : 0ULL;

    // 4. Exact ray-segment vs AABB intersection against active obstacles.
    const Vec3 dir{
        request.end.x - request.start.x,
        request.end.y - request.start.y,
        request.end.z - request.start.z,
    };
    const float dirLenSq = dir.x * dir.x + dir.y * dir.y + dir.z * dir.z;
    const uint32_t count =
        (std::min)(header_.obstacleCount, ecs_sim::kMaxSimColliderObstacles);

    bool hitAny = false;
    float bestT = 1.0f;
    uint32_t bestIdx = 0u;

    if (!std::isfinite(dirLenSq)) {
        const uint32_t elapsed = ElapsedMicros(startTime);
        result.status = Status::Error;
        result.latencyUs = elapsed;
        stats.traces.fetch_add(1, std::memory_order_relaxed);
        stats.UpdateLatencyUs(elapsed);
        return Status::Error;
    }

    if (dirLenSq <= 1e-12f) {
        // Zero-length segment: occluded iff the point is inside an enabled collider.
        for (uint32_t i = 0; i < count; ++i) {
            const auto& box = header_.obstacles[i];
            if (!IsValidAabb(box)) continue;
            if (excludedEntity != 0ULL && box.obstacleId != 0u &&
                static_cast<uint64_t>(box.obstacleId) == excludedEntity) {
                continue;
            }
            if (PointInsideAabb(request.start, box)) {
                hitAny = true;
                bestT = 0.0f;
                bestIdx = i;
                break;
            }
        }
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            const auto& box = header_.obstacles[i];
            if (!IsValidAabb(box)) continue;
            if (excludedEntity != 0ULL && box.obstacleId != 0u &&
                static_cast<uint64_t>(box.obstacleId) == excludedEntity) {
                continue;
            }
            float t = 1.0f;
            if (!ecs_sim::RaySegmentIntersectsAabb(
                    request.start.x, request.start.y, request.start.z,
                    request.end.x, request.end.y, request.end.z,
                    box, &t)) {
                continue;
            }
            if (!std::isfinite(t)) continue;
            t = std::clamp(t, 0.0f, 1.0f);
            if (!hitAny || t < bestT) {
                hitAny = true;
                bestT = t;
                bestIdx = i;
            }
        }
    }

    // 5. Populate result with strictly finite hitPosition and hitNormal.
    result.fromCache = !hadColdRead;
    if (hitAny && bestT < 1.0f) {
        const auto& hitBox = header_.obstacles[bestIdx];
        Vec3 hitPos{
            request.start.x + dir.x * bestT,
            request.start.y + dir.y * bestT,
            request.start.z + dir.z * bestT,
        };
        if (!IsFiniteVec3(hitPos)) {
            hitPos = request.start;
        }
        result.fraction = bestT;
        result.hitPosition = hitPos;
        result.hitNormal = ComputeFiniteHitNormal(hitPos, dir, dirLenSq, bestT, hitBox);
        result.entityId = hitBox.obstacleId;
        result.hitFlags = hitBox.flags;
    } else {
        result.fraction = 1.0f;
        result.hitPosition = request.end;
        result.hitNormal = Vec3{0.0f, 1.0f, 0.0f};
        result.entityId = 0xFFFFFFFFu;
        result.hitFlags = 0u;
    }

    // 6. Enforce caller/default latency budget explicitly before returning Ok.
    const uint32_t elapsed = ElapsedMicros(startTime);
    if (budgetUs > 0ULL && static_cast<uint64_t>(elapsed) > budgetUs) {
        return finishTimeout();
    }

    result.status = Status::Ok;
    result.latencyUs = elapsed;
    stats.traces.fetch_add(1, std::memory_order_relaxed);
    if (result.fraction < 1.0f) {
        stats.occludedCount.fetch_add(1, std::memory_order_relaxed);
    } else {
        stats.clearCount.fetch_add(1, std::memory_order_relaxed);
    }
    stats.UpdateLatencyUs(elapsed);
    return Status::Ok;
}

}  // namespace OW::EngineTrace
