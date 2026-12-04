#pragma once

#include "Game/EntityDiscovery/DiscoveryContract.hpp"
#include "Game/Offsets.hpp"
#include "Game/SkillConditions.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace OW::EntityMaintenance {

enum class ColdWorkKind : uint8_t {
    ContextReset = 0,
    ActorBootstrap = 1,
    ForceRescan = 2,
    CacheRebuild = 3,
};

struct ColdWorkRequest {
    ColdWorkKind kind = ColdWorkKind::ActorBootstrap;
    uint64_t contextEpoch = 0;
    uint64_t sceneGeneration = 0;
    uint64_t registryGeneration = 0;
    OW::offset::RuntimeProfile profile = OW::offset::RuntimeProfile::Cn;
    uint64_t actorAddress = 0;
    uint64_t linkParent = 0;
};

struct ColdActorDescriptor {
    uint64_t actorAddress = 0;
    uint64_t linkParent = 0;
    uint64_t actorGeneration = 0;
    uint64_t bodyAuthorityRevision = 0;
    uint64_t bodyAbsenceRevision = 0;
    uint32_t matchId = 0;
    uint64_t heroId = 0;
    uint64_t skillBase = 0;
    uint64_t statBase = 0;
    uint64_t linkBase = 0;
    uint64_t angleBase = 0;
    bool alive = false;
    bool isEnemy = false;
    bool isLocal = false;
    bool confirmedTeamKnown = false;
    bool needsIdentity = false;
};

struct ColdActorWorkRoster {
    uint64_t contextEpoch = 0;
    uint64_t sceneGeneration = 0;
    uint64_t registryGeneration = 0;
    OW::offset::RuntimeProfile profile = OW::offset::RuntimeProfile::Cn;
    OW::SkillConditions::ObservationNeeds skillNeeds{};
    bool ultHudEnabled = false;
    std::vector<ColdActorDescriptor> actors{};
};

struct ColdBridgeTelemetry {
    bool dualThreadSplitEnabled = false;
    bool dualThreadSplitActive = false;
    uint64_t coldCycles = 0;
    uint64_t coldDiscoverySteps = 0;
    uint64_t coldMetadataPublishes = 0;
    uint64_t coldMetadataMerges = 0;
    uint32_t coldQueueDepth = 0;
    uint32_t coldQueuePeak = 0;
    double handoffReadUsP99 = 0.0;
    double handoffReadUsMax = 0.0;
    uint64_t handoffReadSamples = 0;
    double hotDeadlineMissPct = 0.0;
    uint64_t hotCyclesTotal = 0;
    uint64_t hotDeadlineMissCount = 0;
    uint64_t staleEpochDrops = 0;
};

// Phase 3 Hot <-> Cold coordination bridge.
// - Hot -> Cold roster snapshots are lock-free (`atomic<shared_ptr<const ColdActorWorkRoster>>`).
// - Hot -> Cold urgent triggers use a tiny deduplicated queue (`<= 64` entries) + CV wakeup.
// - Cold -> Hot data flows strictly through lock-free RCU `SingleWriterHandoff`.
// - Telemetry ring (`handoffReadUs`) is lock-free on Hot thread.
class ColdWorkerBridge {
public:
    static constexpr size_t kMaxUrgentQueue = 64;
    static constexpr size_t kHandoffLatencyRingSize = 256;

    static ColdWorkerBridge& Global() {
        static ColdWorkerBridge instance;
        return instance;
    }

    ColdWorkerBridge() {
        for (auto& slot : handoffReadUsRing_)
            slot.store(0, std::memory_order_relaxed);
    }

    void SetDualThreadSplitEnabled(bool enabled) noexcept {
        dualThreadSplitEnabled_.store(enabled, std::memory_order_release);
        NotifyWake();
    }

    bool IsDualThreadSplitEnabled() const noexcept {
        return dualThreadSplitEnabled_.load(std::memory_order_acquire);
    }

    void SetColdWorkerRunning(bool running) noexcept {
        coldWorkerRunning_.store(running, std::memory_order_release);
        if (!running)
            NotifyWake();
    }

    bool IsColdWorkerRunning() const noexcept {
        return coldWorkerRunning_.load(std::memory_order_acquire);
    }

    bool IsDualThreadSplitActive() const noexcept {
        return dualThreadSplitEnabled_.load(std::memory_order_acquire) &&
            coldWorkerRunning_.load(std::memory_order_acquire);
    }

    // Lock-free publication of active actor roster from Hot thread to Cold thread.
    void PublishWorkRoster(std::shared_ptr<const ColdActorWorkRoster> roster) noexcept {
        workRoster_.store(std::move(roster), std::memory_order_release);
    }

    std::shared_ptr<const ColdActorWorkRoster> LoadWorkRoster() const noexcept {
        return workRoster_.load(std::memory_order_acquire);
    }

    // Hot notifies Cold of context/scene/registry/profile jump so Cold immediately
    // resets its local state and RCU handoff store without cross-epoch bleed.
    void NotifyContextReset(uint64_t epoch,
                            uint64_t scene,
                            uint64_t regGen,
                            OW::offset::RuntimeProfile profile) {
        auto emptyRoster = std::make_shared<ColdActorWorkRoster>();
        emptyRoster->contextEpoch = epoch;
        emptyRoster->sceneGeneration = scene;
        emptyRoster->registryGeneration = regGen;
        emptyRoster->profile = profile;
        workRoster_.store(std::move(emptyRoster), std::memory_order_release);

        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            urgentQueue_.clear();
            urgentQueue_.push_back(ColdWorkRequest{
                ColdWorkKind::ContextReset, epoch, scene, regGen, profile, 0, 0
            });
            UpdateQueueDepthLocked();
            ++wakeSeq_;
        }
        cv_.notify_one();
    }

    void EnqueueUrgentRequest(const ColdWorkRequest& req) {
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            const bool duplicate = std::any_of(
                urgentQueue_.begin(), urgentQueue_.end(),
                [&](const ColdWorkRequest& existing) {
                    return existing.kind == req.kind &&
                        existing.actorAddress == req.actorAddress &&
                        existing.contextEpoch == req.contextEpoch &&
                        existing.sceneGeneration == req.sceneGeneration;
                });
            if (!duplicate) {
                if (urgentQueue_.size() >= kMaxUrgentQueue)
                    urgentQueue_.pop_front();
                urgentQueue_.push_back(req);
                UpdateQueueDepthLocked();
            }
            ++wakeSeq_;
        }
        cv_.notify_one();
    }

    void PopUrgentRequests(std::vector<ColdWorkRequest>& out) {
        out.clear();
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (urgentQueue_.empty()) {
            coldQueueDepth_.store(0, std::memory_order_relaxed);
            return;
        }
        out.reserve(urgentQueue_.size());
        while (!urgentQueue_.empty()) {
            out.push_back(urgentQueue_.front());
            urgentQueue_.pop_front();
        }
        coldQueueDepth_.store(0, std::memory_order_relaxed);
    }

    void NotifyWake() {
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            ++wakeSeq_;
        }
        cv_.notify_all();
    }

    // Deduplicated urgent LinkParent probe queue shared cleanly between EntityReader (producer)
    // and EntityDiscovery (consumer) without creating a circular link dependency between TUs.
    void EnqueueUrgentLinkProbe(uint64_t linkParent) {
        if (!linkParent)
            return;
        bool added = false;
        {
            std::lock_guard<std::mutex> lock(urgentLinkProbesMutex_);
            if (urgentLinkProbes_.size() < kMaxUrgentQueue &&
                std::find(urgentLinkProbes_.begin(), urgentLinkProbes_.end(), linkParent) == urgentLinkProbes_.end()) {
                urgentLinkProbes_.push_back(linkParent);
                added = true;
            }
        }
        if (added) {
            NotifyWake();
        }
    }

    bool HasUrgentLinkProbes() const {
        std::lock_guard<std::mutex> lock(urgentLinkProbesMutex_);
        return !urgentLinkProbes_.empty();
    }

    uint64_t PopUrgentLinkProbe() {
        std::lock_guard<std::mutex> lock(urgentLinkProbesMutex_);
        if (urgentLinkProbes_.empty())
            return 0;
        const uint64_t parent = urgentLinkProbes_.front();
        urgentLinkProbes_.pop_front();
        return parent;
    }

    void ClearUrgentLinkProbes() {
        std::lock_guard<std::mutex> lock(urgentLinkProbesMutex_);
        urgentLinkProbes_.clear();
    }

    // Bounded wait for Cold thread; wakes immediately on urgent request, context reset, or shutdown.
    template <typename Pred>
    void WaitForWork(std::chrono::milliseconds timeout, Pred&& wakePred) {
        std::unique_lock<std::mutex> lock(queueMutex_);
        const uint64_t observedSeq = wakeSeq_;
        cv_.wait_for(lock, timeout, [&]() {
            return wakeSeq_ != observedSeq || !urgentQueue_.empty() || wakePred();
        });
    }

    // Lock-free telemetry recorders.
    void RecordHandoffReadUs(uint32_t readUs) noexcept {
        const uint64_t idx = handoffReadSamples_.fetch_add(1, std::memory_order_relaxed);
        handoffReadUsRing_[idx & (kHandoffLatencyRingSize - 1)].store(readUs, std::memory_order_relaxed);
        uint32_t prevMax = handoffReadUsMax_.load(std::memory_order_relaxed);
        while (readUs > prevMax &&
               !handoffReadUsMax_.compare_exchange_weak(prevMax, readUs, std::memory_order_relaxed)) {
        }
    }

    void RecordHotCycle(bool deadlineMissed) noexcept {
        hotCyclesTotal_.fetch_add(1, std::memory_order_relaxed);
        if (deadlineMissed)
            hotDeadlineMissCount_.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordColdCycle() noexcept {
        coldCycles_.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordColdDiscoveryStep() noexcept {
        coldDiscoverySteps_.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordColdMetadataPublish() noexcept {
        coldMetadataPublishes_.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordColdMetadataMerge() noexcept {
        coldMetadataMerges_.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordStaleEpochDrop() noexcept {
        staleEpochDrops_.fetch_add(1, std::memory_order_relaxed);
    }

    void ResetTelemetry() {
        coldCycles_.store(0, std::memory_order_relaxed);
        coldDiscoverySteps_.store(0, std::memory_order_relaxed);
        coldMetadataPublishes_.store(0, std::memory_order_relaxed);
        coldMetadataMerges_.store(0, std::memory_order_relaxed);
        coldQueuePeak_.store(0, std::memory_order_relaxed);
        handoffReadSamples_.store(0, std::memory_order_relaxed);
        handoffReadUsMax_.store(0, std::memory_order_relaxed);
        for (auto& slot : handoffReadUsRing_)
            slot.store(0, std::memory_order_relaxed);
        hotCyclesTotal_.store(0, std::memory_order_relaxed);
        hotDeadlineMissCount_.store(0, std::memory_order_relaxed);
        staleEpochDrops_.store(0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            urgentQueue_.clear();
            coldQueueDepth_.store(0, std::memory_order_relaxed);
        }
        workRoster_.store(nullptr, std::memory_order_release);
    }

    ColdBridgeTelemetry TelemetrySnapshot() const {
        ColdBridgeTelemetry out{};
        out.dualThreadSplitEnabled = IsDualThreadSplitEnabled();
        out.dualThreadSplitActive = IsDualThreadSplitActive();
        out.coldCycles = coldCycles_.load(std::memory_order_relaxed);
        out.coldDiscoverySteps = coldDiscoverySteps_.load(std::memory_order_relaxed);
        out.coldMetadataPublishes = coldMetadataPublishes_.load(std::memory_order_relaxed);
        out.coldMetadataMerges = coldMetadataMerges_.load(std::memory_order_relaxed);
        out.coldQueueDepth = coldQueueDepth_.load(std::memory_order_relaxed);
        out.coldQueuePeak = coldQueuePeak_.load(std::memory_order_relaxed);
        out.handoffReadSamples = handoffReadSamples_.load(std::memory_order_relaxed);
        out.handoffReadUsMax = static_cast<double>(handoffReadUsMax_.load(std::memory_order_relaxed));
        out.hotCyclesTotal = hotCyclesTotal_.load(std::memory_order_relaxed);
        out.hotDeadlineMissCount = hotDeadlineMissCount_.load(std::memory_order_relaxed);
        out.hotDeadlineMissPct = out.hotCyclesTotal > 0
            ? (100.0 * static_cast<double>(out.hotDeadlineMissCount) /
               static_cast<double>(out.hotCyclesTotal))
            : 0.0;
        out.staleEpochDrops = staleEpochDrops_.load(std::memory_order_relaxed);

        const size_t sampleCount = static_cast<size_t>(
            (std::min<uint64_t>)(out.handoffReadSamples, kHandoffLatencyRingSize));
        if (sampleCount > 0) {
            std::array<uint32_t, kHandoffLatencyRingSize> copy{};
            for (size_t i = 0; i < sampleCount; ++i)
                copy[i] = handoffReadUsRing_[i].load(std::memory_order_relaxed);
            std::sort(copy.begin(), copy.begin() + sampleCount);
            const size_t p99Idx = (sampleCount * 99u) / 100u;
            out.handoffReadUsP99 = static_cast<double>(
                copy[(std::min)(p99Idx, sampleCount - 1)]);
        }
        return out;
    }

private:
    void UpdateQueueDepthLocked() noexcept {
        const uint32_t depth = static_cast<uint32_t>(urgentQueue_.size());
        coldQueueDepth_.store(depth, std::memory_order_relaxed);
        uint32_t prevPeak = coldQueuePeak_.load(std::memory_order_relaxed);
        while (depth > prevPeak &&
               !coldQueuePeak_.compare_exchange_weak(prevPeak, depth, std::memory_order_relaxed)) {
        }
    }

    std::atomic<bool> dualThreadSplitEnabled_{ false };
    std::atomic<bool> coldWorkerRunning_{ false };
    std::atomic<std::shared_ptr<const ColdActorWorkRoster>> workRoster_{ nullptr };

    mutable std::mutex queueMutex_{};
    std::condition_variable cv_{};
    std::deque<ColdWorkRequest> urgentQueue_{};
    uint64_t wakeSeq_ = 0;

    mutable std::mutex urgentLinkProbesMutex_{};
    std::deque<uint64_t> urgentLinkProbes_{};

    std::atomic<uint64_t> coldCycles_{ 0 };
    std::atomic<uint64_t> coldDiscoverySteps_{ 0 };
    std::atomic<uint64_t> coldMetadataPublishes_{ 0 };
    std::atomic<uint64_t> coldMetadataMerges_{ 0 };
    std::atomic<uint32_t> coldQueueDepth_{ 0 };
    std::atomic<uint32_t> coldQueuePeak_{ 0 };
    std::atomic<uint64_t> handoffReadSamples_{ 0 };
    std::atomic<uint32_t> handoffReadUsMax_{ 0 };
    std::array<std::atomic<uint32_t>, kHandoffLatencyRingSize> handoffReadUsRing_{};
    std::atomic<uint64_t> hotCyclesTotal_{ 0 };
    std::atomic<uint64_t> hotDeadlineMissCount_{ 0 };
    std::atomic<uint64_t> staleEpochDrops_{ 0 };
};

} // namespace OW::EntityMaintenance
