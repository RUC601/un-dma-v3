#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace V2::Memory {

enum class DmaReadClass : uint8_t {
    Hot = 0,
    Control = 1,
    Cold = 2,
    Ray = 3,
    Count = 4
};

inline const char* DmaReadClassName(DmaReadClass readClass) noexcept {
    switch (readClass) {
    case DmaReadClass::Hot: return "hot";
    case DmaReadClass::Control: return "control";
    case DmaReadClass::Cold: return "cold";
    case DmaReadClass::Ray: return "ray";
    default: return "unknown";
    }
}

inline uint64_t AdmissionNowUs() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct DmaReadContext {
    DmaReadClass readClass = DmaReadClass::Cold;
    uint64_t deadlineUs = 0; // 0 = unbounded
    uint64_t epoch = 0;      // 0 = any open epoch
};

enum class DmaAdmissionRejectReason : uint8_t {
    None = 0,
    Cancelled,
    Closed,
    EpochMismatch,
    DeadlineExpired,
};

struct DmaClassTelemetry {
    uint64_t admitted = 0;
    uint64_t rejectedCancelled = 0;
    uint64_t rejectedClosed = 0;
    uint64_t rejectedEpoch = 0;
    uint64_t rejectedDeadline = 0;
    uint64_t totalWaitUs = 0;
    uint64_t maxWaitUs = 0;
};

struct DmaAdmissionStats {
    std::array<DmaClassTelemetry, static_cast<size_t>(DmaReadClass::Count)> perClass{};
    uint64_t totalAdmitted = 0;
    uint64_t totalWaitUs = 0;
    uint64_t maxWaitUs = 0;
    uint64_t rejectedSelfDrain = 0;
    uint64_t currentEpoch = 0;
    size_t activeReads = 0;
    bool open = false;
    bool serializedPriority = false;
};

struct DmaPhase3LatencyStats {
    bool serializedPriorityEnabled = false;
    uint64_t hotWaitSamples = 0;
    double hotWaitUsMean = 0.0;
    uint64_t hotWaitUsP95 = 0;
    uint64_t hotWaitUsP99 = 0;
    uint64_t hotWaitUsMax = 0;
    uint64_t coldQuantumSamples = 0;
    double coldQuantumUsMean = 0.0;
    uint64_t coldQuantumUsP95 = 0;
    uint64_t coldQuantumUsP99 = 0;
    uint64_t coldQuantumUsMax = 0;
    double coldMaxWaitMs = 0.0;
    double rayMaxWaitMs = 0.0;
};

// Pre-locked Phase B boundary: unified DMA admission, priority arbitration,
// deadline/cancel/epoch rejection, queue-wait telemetry, and drain barrier.
// In single-threaded Phase A+, serializedPriority defaults to false so normal
// calls incur minimal overhead while still recording wait/class/epoch stats.
class DmaAdmissionController {
public:
    class Ticket {
        friend class DmaAdmissionController;
        DmaAdmissionController* owner_ = nullptr;
        DmaReadClass class_ = DmaReadClass::Cold;
        DmaAdmissionRejectReason rejectReason_ = DmaAdmissionRejectReason::None;
        uint64_t waitUs_ = 0;
        uint64_t acquiredUs_ = 0;
        bool outerTicket_ = false;

        Ticket(DmaAdmissionController* owner, DmaReadClass readClass, uint64_t waitUs,
               uint64_t acquiredUs = 0, bool outerTicket = false)
            : owner_(owner),
              class_(readClass),
              waitUs_(waitUs),
              acquiredUs_(acquiredUs),
              outerTicket_(outerTicket) {}
        explicit Ticket(DmaAdmissionRejectReason reason)
            : rejectReason_(reason) {}

    public:
        Ticket() = default;
        Ticket(const Ticket&) = delete;
        Ticket& operator=(const Ticket&) = delete;
        Ticket(Ticket&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)),
              class_(other.class_),
              rejectReason_(other.rejectReason_),
              waitUs_(other.waitUs_),
              acquiredUs_(std::exchange(other.acquiredUs_, 0)),
              outerTicket_(std::exchange(other.outerTicket_, false)) {}
        Ticket& operator=(Ticket&& other) noexcept {
            if (this != &other) {
                Release();
                owner_ = std::exchange(other.owner_, nullptr);
                class_ = other.class_;
                rejectReason_ = other.rejectReason_;
                waitUs_ = other.waitUs_;
                acquiredUs_ = std::exchange(other.acquiredUs_, 0);
                outerTicket_ = std::exchange(other.outerTicket_, false);
            }
            return *this;
        }
        ~Ticket() { Release(); }

        void Release() {
            if (owner_) {
                auto* owner = std::exchange(owner_, nullptr);
                const uint64_t acquiredUs = std::exchange(acquiredUs_, 0);
                const bool outerTicket = std::exchange(outerTicket_, false);
                owner->ReleaseTicket(class_, acquiredUs, outerTicket);
            }
        }

        explicit operator bool() const noexcept { return owner_ != nullptr; }
        DmaAdmissionRejectReason RejectReason() const noexcept { return rejectReason_; }
        uint64_t WaitUs() const noexcept { return waitUs_; }
    };

    struct ScopedContext {
        DmaReadContext previous;
        explicit ScopedContext(DmaReadClass readClass, uint64_t deadlineUs = 0, uint64_t epoch = 0)
            : previous(CurrentThreadContext()) {
            CurrentThreadContext() = DmaReadContext{readClass, deadlineUs, epoch};
        }
        explicit ScopedContext(const DmaReadContext& next)
            : previous(CurrentThreadContext()) {
            CurrentThreadContext() = next;
        }
        ~ScopedContext() { CurrentThreadContext() = previous; }
        ScopedContext(const ScopedContext&) = delete;
        ScopedContext& operator=(const ScopedContext&) = delete;
    };

    static DmaReadContext& CurrentThreadContext() noexcept {
        thread_local DmaReadContext context{};
        return context;
    }

    uint64_t InstanceId() const noexcept {
        return instanceId_;
    }

    size_t CurrentThreadNestDepth() const noexcept {
        return ThreadNestDepthFor(instanceId_);
    }

    void Open(bool bumpEpoch = true) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (bumpEpoch)
            ++epoch_;
        open_ = true;
        NotifyAllClassesLocked();
    }

    void NotifyWaiters() {
        std::lock_guard<std::mutex> lock(mutex_);
        NotifyAllClassesLocked();
    }

    void CloseAdmission() {
        std::lock_guard<std::mutex> lock(mutex_);
        open_ = false;
        NotifyAllClassesLocked();
    }

    uint64_t WaitDrained() {
        if (ThreadNestDepthFor(instanceId_) > 0) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++rejectedSelfDrain_;
            return 0;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        drainedCv_.wait(lock, [this] { return activeTotal_ == 0; });
        return epoch_;
    }

    uint64_t CloseAndDrain() {
        if (ThreadNestDepthFor(instanceId_) > 0) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++rejectedSelfDrain_;
            return 0;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        open_ = false;
        NotifyAllClassesLocked();
        drainedCv_.wait(lock, [this] { return activeTotal_ == 0; });
        return epoch_;
    }

    uint64_t BumpEpochLockedOrDrained() {
        std::lock_guard<std::mutex> lock(mutex_);
        return ++epoch_;
    }

    void SetSerializedPriorityMode(bool enabled) {
        std::lock_guard<std::mutex> lock(mutex_);
        serializedPriority_ = enabled;
        NotifyAllClassesLocked();
    }

    bool SerializedPriorityMode() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return serializedPriority_;
    }

    uint64_t Epoch() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return epoch_;
    }

    // Executes an exclusive lifecycle action with strict Drain -> Action -> (optional Reopen).
    // Returns false without closing or deadlocking if the calling thread currently holds a ticket.
    template <class Action>
    bool ExecuteDrained(bool reopenAfter, Action&& action) {
        if (ThreadNestDepthFor(instanceId_) > 0) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++rejectedSelfDrain_;
            return false;
        }
        std::lock_guard<std::mutex> drainLock(drainActionMutex_);
        {
            std::unique_lock<std::mutex> lock(mutex_);
            open_ = false;
            NotifyAllClassesLocked();
            drainedCv_.wait(lock, [this] { return activeTotal_ == 0; });
            ++epoch_;
        }
        try {
            action();
        } catch (...) {
            if (reopenAfter) {
                std::lock_guard<std::mutex> lock(mutex_);
                open_ = true;
                NotifyAllClassesLocked();
            }
            throw;
        }
        if (reopenAfter) {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = true;
            NotifyAllClassesLocked();
        }
        return true;
    }

    Ticket Acquire(const DmaReadContext& context, const std::atomic<bool>& cancelFlag) {
        const size_t idx = ClassIndex(context.readClass);
        const uint64_t enterUs = AdmissionNowUs();

        if (cancelFlag.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++telemetry_[idx].rejectedCancelled;
            return Ticket(DmaAdmissionRejectReason::Cancelled);
        }
        if (context.deadlineUs != 0 && enterUs >= context.deadlineUs) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++telemetry_[idx].rejectedDeadline;
            return Ticket(DmaAdmissionRejectReason::DeadlineExpired);
        }

        // Allow nested admission on the same thread for THIS controller instance
        // (e.g. helper calling Memory::Read inside a scatter/probe) without self-deadlocking
        // in serialized priority mode, while isolating distinct controller instances.
        if (ThreadNestDepthFor(instanceId_) > 0) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (cancelFlag.load(std::memory_order_acquire)) {
                ++telemetry_[idx].rejectedCancelled;
                return Ticket(DmaAdmissionRejectReason::Cancelled);
            }
            if (!open_) {
                ++telemetry_[idx].rejectedClosed;
                return Ticket(DmaAdmissionRejectReason::Closed);
            }
            if (context.epoch != 0 && context.epoch != epoch_) {
                ++telemetry_[idx].rejectedEpoch;
                return Ticket(DmaAdmissionRejectReason::EpochMismatch);
            }
            IncrementThreadNestDepth(instanceId_);
            ++activeTotal_;
            ++telemetry_[idx].admitted;
            ++totalAdmitted_;
            return Ticket(this, context.readClass, 0);
        }

        std::unique_lock<std::mutex> lock(mutex_);
        auto reject = [&](DmaAdmissionRejectReason reason) {
            switch (reason) {
            case DmaAdmissionRejectReason::Cancelled: ++telemetry_[idx].rejectedCancelled; break;
            case DmaAdmissionRejectReason::Closed: ++telemetry_[idx].rejectedClosed; break;
            case DmaAdmissionRejectReason::EpochMismatch: ++telemetry_[idx].rejectedEpoch; break;
            case DmaAdmissionRejectReason::DeadlineExpired: ++telemetry_[idx].rejectedDeadline; break;
            default: break;
            }
            return Ticket(reason);
        };

        if (!open_) return reject(DmaAdmissionRejectReason::Closed);
        if (context.epoch != 0 && context.epoch != epoch_)
            return reject(DmaAdmissionRejectReason::EpochMismatch);

        if (serializedPriority_) {
            ++waitingPerClass_[idx];
            auto decrementWaiter = [&]() {
                if (waitingPerClass_[idx] > 0) --waitingPerClass_[idx];
            };
            while (true) {
                if (cancelFlag.load(std::memory_order_acquire)) {
                    decrementWaiter();
                    NotifyNextWaiterLocked();
                    return reject(DmaAdmissionRejectReason::Cancelled);
                }
                if (!open_) {
                    decrementWaiter();
                    NotifyAllClassesLocked();
                    return reject(DmaAdmissionRejectReason::Closed);
                }
                if (context.epoch != 0 && context.epoch != epoch_) {
                    decrementWaiter();
                    NotifyNextWaiterLocked();
                    return reject(DmaAdmissionRejectReason::EpochMismatch);
                }
                const uint64_t nowUs = AdmissionNowUs();
                if (context.deadlineUs != 0 && nowUs >= context.deadlineUs) {
                    decrementWaiter();
                    NotifyNextWaiterLocked();
                    return reject(DmaAdmissionRejectReason::DeadlineExpired);
                }

                if (!serializedPriority_ || CanAdmitSerializedLocked(context.readClass)) {
                    decrementWaiter();
                    break;
                }

                if (activeTotal_ == 0)
                    NotifyNextWaiterLocked();

                if (context.deadlineUs != 0) {
                    const uint64_t remainUs = context.deadlineUs > nowUs ? (context.deadlineUs - nowUs) : 0;
                    classCvs_[idx].wait_for(lock, std::chrono::microseconds(remainUs));
                } else {
                    classCvs_[idx].wait(lock);
                }
            }
        }

        const uint64_t grantedUs = AdmissionNowUs();
        const uint64_t waitUs = grantedUs >= enterUs ? (grantedUs - enterUs) : 0;

        IncrementThreadNestDepth(instanceId_);
        ++activeTotal_;
        if (serializedPriority_) {
            if (context.readClass == DmaReadClass::Hot) {
                ++consecutiveHotGrants_;
            } else if (context.readClass == DmaReadClass::Control) {
                consecutiveHotGrants_ = 0;
                ++consecutiveControlGrants_;
            } else {
                consecutiveHotGrants_ = 0;
                consecutiveControlGrants_ = 0;
                lastLowClass_ = context.readClass;
            }
        }
        ++telemetry_[idx].admitted;
        telemetry_[idx].totalWaitUs += waitUs;
        telemetry_[idx].maxWaitUs = (std::max)(telemetry_[idx].maxWaitUs, waitUs);
        ++totalAdmitted_;
        totalWaitUs_ += waitUs;
        maxWaitUs_ = (std::max)(maxWaitUs_, waitUs);
        if (context.readClass == DmaReadClass::Hot) {
            hotWaitUsRing_[hotWaitCursor_ & (kLatencyRingCapacity - 1)] = waitUs;
            ++hotWaitCursor_;
            ++hotWaitSamples_;
            hotWaitTotalUs_ += waitUs;
            hotWaitMaxUs_ = (std::max)(hotWaitMaxUs_, waitUs);
        }
        return Ticket(this, context.readClass, waitUs, grantedUs, true);
    }

    DmaAdmissionStats SnapshotStats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        DmaAdmissionStats stats{};
        stats.perClass = telemetry_;
        stats.totalAdmitted = totalAdmitted_;
        stats.totalWaitUs = totalWaitUs_;
        stats.maxWaitUs = maxWaitUs_;
        stats.rejectedSelfDrain = rejectedSelfDrain_;
        stats.currentEpoch = epoch_;
        stats.activeReads = activeTotal_;
        stats.open = open_;
        stats.serializedPriority = serializedPriority_;
        return stats;
    }

    DmaPhase3LatencyStats GetPhase3LatencyStats() const {
        DmaPhase3LatencyStats stats{};
        std::vector<uint64_t> hotWindow;
        std::vector<uint64_t> coldWindow;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stats.serializedPriorityEnabled = serializedPriority_;
            stats.hotWaitSamples = hotWaitSamples_;
            stats.hotWaitUsMean = hotWaitSamples_ > 0
                ? static_cast<double>(hotWaitTotalUs_) / static_cast<double>(hotWaitSamples_)
                : 0.0;
            stats.hotWaitUsMax = hotWaitMaxUs_;

            stats.coldQuantumSamples = coldQuantumSamples_;
            stats.coldQuantumUsMean = coldQuantumSamples_ > 0
                ? static_cast<double>(coldQuantumTotalUs_) / static_cast<double>(coldQuantumSamples_)
                : 0.0;
            stats.coldQuantumUsMax = coldQuantumMaxUs_;

            stats.coldMaxWaitMs = static_cast<double>(
                telemetry_[ClassIndex(DmaReadClass::Cold)].maxWaitUs) / 1000.0;
            stats.rayMaxWaitMs = static_cast<double>(
                telemetry_[ClassIndex(DmaReadClass::Ray)].maxWaitUs) / 1000.0;

            const size_t hotCount = static_cast<size_t>((std::min)(
                hotWaitSamples_, static_cast<uint64_t>(kLatencyRingCapacity)));
            if (hotCount > 0) {
                hotWindow.resize(hotCount);
                std::copy_n(hotWaitUsRing_.begin(), hotCount, hotWindow.begin());
            }
            const size_t coldCount = static_cast<size_t>((std::min)(
                coldQuantumSamples_, static_cast<uint64_t>(kLatencyRingCapacity)));
            if (coldCount > 0) {
                coldWindow.resize(coldCount);
                std::copy_n(coldQuantumUsRing_.begin(), coldCount, coldWindow.begin());
            }
        }
        if (!hotWindow.empty()) {
            std::sort(hotWindow.begin(), hotWindow.end());
            stats.hotWaitUsP95 = PercentileFromSorted(hotWindow, 0.95);
            stats.hotWaitUsP99 = PercentileFromSorted(hotWindow, 0.99);
        }
        if (!coldWindow.empty()) {
            std::sort(coldWindow.begin(), coldWindow.end());
            stats.coldQuantumUsP95 = PercentileFromSorted(coldWindow, 0.95);
            stats.coldQuantumUsP99 = PercentileFromSorted(coldWindow, 0.99);
        }
        return stats;
    }

    void ResetStats() {
        std::lock_guard<std::mutex> lock(mutex_);
        telemetry_ = {};
        totalAdmitted_ = 0;
        totalWaitUs_ = 0;
        maxWaitUs_ = 0;
        rejectedSelfDrain_ = 0;
        hotWaitUsRing_ = {};
        hotWaitCursor_ = 0;
        hotWaitSamples_ = 0;
        hotWaitTotalUs_ = 0;
        hotWaitMaxUs_ = 0;
        coldQuantumUsRing_ = {};
        coldQuantumCursor_ = 0;
        coldQuantumSamples_ = 0;
        coldQuantumTotalUs_ = 0;
        coldQuantumMaxUs_ = 0;
    }

private:
    static constexpr size_t ClassIndex(DmaReadClass readClass) noexcept {
        const auto value = static_cast<size_t>(readClass);
        return value < static_cast<size_t>(DmaReadClass::Count)
            ? value
            : static_cast<size_t>(DmaReadClass::Cold);
    }

    static uint64_t NextInstanceId() noexcept {
        static std::atomic<uint64_t> nextId{ 1 };
        return nextId.fetch_add(1, std::memory_order_relaxed);
    }

    struct ThreadNestEntry {
        uint64_t instanceId = 0;
        size_t depth = 0;
    };

    struct ThreadNestStore {
        std::array<ThreadNestEntry, 8> inlineEntries{};
        std::vector<ThreadNestEntry> overflowEntries;
    };

    static ThreadNestStore& ThreadNestState() noexcept {
        thread_local ThreadNestStore store{};
        return store;
    }

    static size_t ThreadNestDepthFor(uint64_t instanceId) noexcept {
        if (instanceId == 0)
            return 0;
        const auto& store = ThreadNestState();
        for (const auto& entry : store.inlineEntries) {
            if (entry.instanceId == instanceId)
                return entry.depth;
        }
        for (const auto& entry : store.overflowEntries) {
            if (entry.instanceId == instanceId)
                return entry.depth;
        }
        return 0;
    }

    static void IncrementThreadNestDepth(uint64_t instanceId) {
        if (instanceId == 0)
            return;
        auto& store = ThreadNestState();
        for (auto& entry : store.inlineEntries) {
            if (entry.instanceId == instanceId) {
                ++entry.depth;
                return;
            }
        }
        for (auto& entry : store.overflowEntries) {
            if (entry.instanceId == instanceId) {
                ++entry.depth;
                return;
            }
        }
        for (auto& entry : store.inlineEntries) {
            if (entry.depth == 0) {
                entry.instanceId = instanceId;
                entry.depth = 1;
                return;
            }
        }
        store.overflowEntries.push_back(ThreadNestEntry{ instanceId, 1 });
    }

    static void DecrementThreadNestDepth(uint64_t instanceId) noexcept {
        if (instanceId == 0)
            return;
        auto& store = ThreadNestState();
        for (auto& entry : store.inlineEntries) {
            if (entry.instanceId == instanceId && entry.depth > 0) {
                --entry.depth;
                if (entry.depth == 0)
                    entry.instanceId = 0;
                return;
            }
        }
        for (size_t i = 0; i < store.overflowEntries.size(); ++i) {
            if (store.overflowEntries[i].instanceId == instanceId && store.overflowEntries[i].depth > 0) {
                --store.overflowEntries[i].depth;
                if (store.overflowEntries[i].depth == 0) {
                    store.overflowEntries[i] = store.overflowEntries.back();
                    store.overflowEntries.pop_back();
                }
                return;
            }
        }
    }

    bool CanAdmitSerializedLocked(DmaReadClass readClass) const noexcept {
        if (activeTotal_ > 0)
            return false;
        const bool hotWaiting = waitingPerClass_[ClassIndex(DmaReadClass::Hot)] > 0;
        const bool controlWaiting = waitingPerClass_[ClassIndex(DmaReadClass::Control)] > 0;
        const bool coldWaiting = waitingPerClass_[ClassIndex(DmaReadClass::Cold)] > 0;
        const bool rayWaiting = waitingPerClass_[ClassIndex(DmaReadClass::Ray)] > 0;
        const bool lowWaiting = coldWaiting || rayWaiting;
        const bool nonHotWaiting = controlWaiting || lowWaiting;

        // Anti-starvation caps:
        // - Hot yields after kMaxConsecutiveHotBeforeYield grants when any lower class waits.
        // - Control yields after kMaxConsecutiveControlBeforeYield grants when Cold/Ray waits,
        //   preventing Hot<->Control bursts from starving Cold/Ray indefinitely.
        const bool hotMustYield =
            nonHotWaiting && consecutiveHotGrants_ >= kMaxConsecutiveHotBeforeYield;
        const bool controlMustYield =
            lowWaiting && consecutiveControlGrants_ >= kMaxConsecutiveControlBeforeYield;

        if (readClass == DmaReadClass::Hot)
            return !hotMustYield;

        if (hotWaiting && !hotMustYield)
            return false;

        if (readClass == DmaReadClass::Control)
            return !controlMustYield;

        // Cold / Ray
        if (controlWaiting && !controlMustYield)
            return false;
        if (coldWaiting && rayWaiting && lastLowClass_ == readClass)
            return false;
        return true;
    }

    void NotifyAllClassesLocked() noexcept {
        for (auto& cv : classCvs_)
            cv.notify_all();
    }

    void NotifyNextWaiterLocked() noexcept {
        if (!open_ || !serializedPriority_) {
            NotifyAllClassesLocked();
            return;
        }
        if (activeTotal_ > 0)
            return;
        constexpr std::array<DmaReadClass, 4> kOrder = {
            DmaReadClass::Hot,
            DmaReadClass::Control,
            DmaReadClass::Cold,
            DmaReadClass::Ray,
        };
        for (DmaReadClass cls : kOrder) {
            const size_t idx = ClassIndex(cls);
            if (waitingPerClass_[idx] > 0 && CanAdmitSerializedLocked(cls)) {
                classCvs_[idx].notify_one();
                return;
            }
        }
    }

    static uint64_t PercentileFromSorted(const std::vector<uint64_t>& sorted, double fraction) noexcept {
        if (sorted.empty())
            return 0;
        const double pos = fraction * static_cast<double>(sorted.size() - 1);
        const size_t idx = (std::min)(sorted.size() - 1, static_cast<size_t>(pos + 0.5));
        return sorted[idx];
    }

    void ReleaseTicket(DmaReadClass readClass, uint64_t acquiredUs, bool outerTicket) {
        const bool recordColdQuantum = outerTicket && readClass == DmaReadClass::Cold && acquiredUs != 0;
        uint64_t holdUs = 0;
        if (recordColdQuantum) {
            const uint64_t releasedUs = AdmissionNowUs();
            holdUs = releasedUs >= acquiredUs ? (releasedUs - acquiredUs) : 0;
        }
        DecrementThreadNestDepth(instanceId_);
        std::lock_guard<std::mutex> lock(mutex_);
        if (recordColdQuantum) {
            coldQuantumUsRing_[coldQuantumCursor_ & (kLatencyRingCapacity - 1)] = holdUs;
            ++coldQuantumCursor_;
            ++coldQuantumSamples_;
            coldQuantumTotalUs_ += holdUs;
            coldQuantumMaxUs_ = (std::max)(coldQuantumMaxUs_, holdUs);
        }
        if (activeTotal_ > 0)
            --activeTotal_;
        if (activeTotal_ == 0) {
            drainedCv_.notify_all();
            NotifyNextWaiterLocked();
        }
    }

    static constexpr uint32_t kMaxConsecutiveHotBeforeYield = 4;
    static constexpr uint32_t kMaxConsecutiveControlBeforeYield = 2;
    static constexpr size_t kLatencyRingCapacity = 1024;

    const uint64_t instanceId_ = NextInstanceId();
    mutable std::mutex drainActionMutex_;
    mutable std::mutex mutex_;
    std::array<std::condition_variable, static_cast<size_t>(DmaReadClass::Count)> classCvs_;
    std::condition_variable drainedCv_;
    bool open_ = false;
    bool serializedPriority_ = false;
    uint64_t epoch_ = 0;
    size_t activeTotal_ = 0;
    uint32_t consecutiveHotGrants_ = 0;
    uint32_t consecutiveControlGrants_ = 0;
    DmaReadClass lastLowClass_ = DmaReadClass::Ray;
    std::array<size_t, static_cast<size_t>(DmaReadClass::Count)> waitingPerClass_{};
    std::array<DmaClassTelemetry, static_cast<size_t>(DmaReadClass::Count)> telemetry_{};
    uint64_t totalAdmitted_ = 0;
    uint64_t totalWaitUs_ = 0;
    uint64_t maxWaitUs_ = 0;
    uint64_t rejectedSelfDrain_ = 0;
    std::array<uint64_t, kLatencyRingCapacity> hotWaitUsRing_{};
    size_t hotWaitCursor_ = 0;
    uint64_t hotWaitSamples_ = 0;
    uint64_t hotWaitTotalUs_ = 0;
    uint64_t hotWaitMaxUs_ = 0;
    std::array<uint64_t, kLatencyRingCapacity> coldQuantumUsRing_{};
    size_t coldQuantumCursor_ = 0;
    uint64_t coldQuantumSamples_ = 0;
    uint64_t coldQuantumTotalUs_ = 0;
    uint64_t coldQuantumMaxUs_ = 0;
};

} // namespace V2::Memory
