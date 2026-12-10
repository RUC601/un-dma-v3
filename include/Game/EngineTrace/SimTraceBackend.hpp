#pragma once

#include "Game/EngineTrace.hpp"
#include "SimDmaProtocol.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_set>

namespace OW::EngineTrace {

struct SimTraceStatsSnapshot {
    uint64_t traces = 0;
    uint64_t coldPageReads = 0;
    uint64_t warmCacheHits = 0;
    uint64_t timeouts = 0;
    uint64_t occludedCount = 0;
    uint64_t clearCount = 0;
    uint32_t lastLatencyUs = 0;
    uint32_t maxLatencyUs = 0;
};

struct SimTraceStats {
    std::atomic<uint64_t> traces{0};
    std::atomic<uint64_t> coldPageReads{0};
    std::atomic<uint64_t> warmCacheHits{0};
    std::atomic<uint64_t> timeouts{0};
    std::atomic<uint64_t> occludedCount{0};
    std::atomic<uint64_t> clearCount{0};
    std::atomic<uint32_t> lastLatencyUs{0};
    std::atomic<uint32_t> maxLatencyUs{0};

    void UpdateLatencyUs(uint32_t latencyUs) noexcept {
        lastLatencyUs.store(latencyUs, std::memory_order_relaxed);
        uint32_t prev = maxLatencyUs.load(std::memory_order_relaxed);
        while (latencyUs > prev &&
               !maxLatencyUs.compare_exchange_weak(
                   prev, latencyUs, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }

    SimTraceStatsSnapshot Snapshot() const noexcept {
        SimTraceStatsSnapshot out{};
        out.traces = traces.load(std::memory_order_relaxed);
        out.coldPageReads = coldPageReads.load(std::memory_order_relaxed);
        out.warmCacheHits = warmCacheHits.load(std::memory_order_relaxed);
        out.timeouts = timeouts.load(std::memory_order_relaxed);
        out.occludedCount = occludedCount.load(std::memory_order_relaxed);
        out.clearCount = clearCount.load(std::memory_order_relaxed);
        out.lastLatencyUs = lastLatencyUs.load(std::memory_order_relaxed);
        out.maxLatencyUs = maxLatencyUs.load(std::memory_order_relaxed);
        return out;
    }

    void Reset() noexcept {
        traces.store(0, std::memory_order_relaxed);
        coldPageReads.store(0, std::memory_order_relaxed);
        warmCacheHits.store(0, std::memory_order_relaxed);
        timeouts.store(0, std::memory_order_relaxed);
        occludedCount.store(0, std::memory_order_relaxed);
        clearCount.store(0, std::memory_order_relaxed);
        lastLatencyUs.store(0, std::memory_order_relaxed);
        maxLatencyUs.store(0, std::memory_order_relaxed);
    }
};

// SimDMA world-occlusion backend implementing OW::EngineTrace::IBackend.
//
// Reads ecs_sim::SimColliderSceneHeader + SimColliderAabb[] from setup1e8 via the
// shared single-port SimDma bus (`mem.ReadForRay`), simulates Unicorn cold/warm
// demand-page reads against heapBase collision pages, enforces caller/default
// latency budgets explicitly via Status::Timeout, and computes exact finite
// ray-vs-AABB intersections.
class SimTraceBackend final : public IBackend {
public:
    using Reader = std::function<bool(uint64_t address, void* buffer, size_t size)>;

    struct Config {
        uint64_t context = 0;
        uint64_t setup1e8 = 0;
        uint64_t imageBase = 0;
        uint32_t imageSize = 0;
        uint32_t defaultBudgetMs = 80;
        std::function<bool(uint64_t&)> resolveContext;
        std::function<uint64_t()> filterItemResolver;
        Reader reader;
        // Optional external cumulative stats accumulator so counters remain
        // monotonic across map-switch backend rebuilds.
        SimTraceStats* sharedStats = nullptr;
        // Optional callback invoked on BindScene / ReleaseScene state changes.
        std::function<void(bool bound, uint64_t context, uint64_t mapId)> onBindChanged;
    };

    explicit SimTraceBackend(Config config);
    ~SimTraceBackend() override;

    SimTraceBackend(const SimTraceBackend&) = delete;
    SimTraceBackend& operator=(const SimTraceBackend&) = delete;

    const char* Name() const override { return "sim-trace"; }
    bool BindScene(uint64_t sceneEpoch) override;
    Status Trace(const Request& request, Result& result) override;
    void ReleaseScene() override;

    bool Started() const noexcept { return bound_.load(std::memory_order_acquire); }
    uint64_t Context() const noexcept { return boundContext_.load(std::memory_order_acquire); }
    uint64_t BoundMapId() const noexcept { return boundMapId_.load(std::memory_order_acquire); }
    uint64_t BoundSceneEpoch() const noexcept { return boundSceneEpoch_.load(std::memory_order_acquire); }
    bool Healthy() const;

    SimTraceStatsSnapshot StatsSnapshot() const noexcept { return StatsSink().Snapshot(); }

private:
    SimTraceStats& StatsSink() noexcept { return config_.sharedStats ? *config_.sharedStats : localStats_; }
    const SimTraceStats& StatsSink() const noexcept { return config_.sharedStats ? *config_.sharedStats : localStats_; }

    bool ReadColliderHeader(ecs_sim::SimColliderSceneHeader& out) const;
    static uint64_t FullMapIdFromHeader(uint32_t lowMapId) noexcept;

    Config config_;
    ecs_sim::SimColliderSceneHeader header_{};
    std::unordered_set<uint32_t> touchedPages_;
    std::atomic<bool> bound_{false};
    std::atomic<uint64_t> boundContext_{0};
    std::atomic<uint64_t> boundMapId_{0};
    std::atomic<uint64_t> boundSceneEpoch_{0};
    SimTraceStats localStats_{};
};

}  // namespace OW::EngineTrace
