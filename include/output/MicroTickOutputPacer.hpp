#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <intrin.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "Game/IntentEngine.hpp"
#include "output/OutputOwnership.hpp"
#include "output/OutputTypes.hpp"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace OW {

// High-precision QPC hybrid waiter: uses a high-resolution waitable timer (or Sleep(0))
// for the coarse portion of a wait and _mm_pause() spin-waiting for the final ~150-300us.
// Shared across MicroTickOutputPacer, KmBoxNetBackend, and SerialTransport.
class QpcHybridWaiter {
public:
    static constexpr int64_t kDefaultSpinWindowUs = 220;

    QpcHybridWaiter() noexcept {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            frequency_ = freq.QuadPart;
        }
        timerHandle_ = CreateWaitableTimerExW(
            nullptr,
            nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
            TIMER_ALL_ACCESS);
        if (timerHandle_ != nullptr) {
            highResTimer_ = true;
        } else {
            timerHandle_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
            highResTimer_ = false;
        }
    }

    ~QpcHybridWaiter() noexcept {
        if (timerHandle_ != nullptr) {
            CloseHandle(timerHandle_);
            timerHandle_ = nullptr;
        }
    }

    QpcHybridWaiter(const QpcHybridWaiter&) = delete;
    QpcHybridWaiter& operator=(const QpcHybridWaiter&) = delete;

    static int64_t NowTicks() noexcept {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart;
    }

    int64_t Frequency() const noexcept { return frequency_; }
    bool HasHighResTimer() const noexcept { return highResTimer_; }

    int64_t UsToTicks(int64_t us) const noexcept {
        return (us * frequency_) / 1000000LL;
    }

    int64_t TicksToUs(int64_t ticks) const noexcept {
        return (ticks * 1000000LL) / frequency_;
    }

    // Waits until QPC reaches `targetTicks`, returning early if `*runningFlag` becomes false.
    void WaitUntilTicks(int64_t targetTicks,
                        const std::atomic<bool>* runningFlag = nullptr,
                        int64_t spinWindowUs = kDefaultSpinWindowUs) noexcept {
        const int64_t effectiveSpinUs = spinWindowUs < 50 ? 50 : (spinWindowUs > 500 ? 500 : spinWindowUs);
        const int64_t coarseThresholdUs = highResTimer_ ? (effectiveSpinUs + 150) : 1600;

        while (true) {
            if (runningFlag && !runningFlag->load(std::memory_order_acquire))
                return;
            const int64_t now = NowTicks();
            if (now >= targetTicks)
                return;

            const int64_t remUs = TicksToUs(targetTicks - now);
            if (remUs <= effectiveSpinUs)
                break;

            if (timerHandle_ != nullptr && remUs >= coarseThresholdUs) {
                const int64_t waitUs = remUs - effectiveSpinUs;
                LARGE_INTEGER dueTime{};
                // Negative value specifies relative time in 100-nanosecond intervals.
                dueTime.QuadPart = -(waitUs * 10LL);
                if (SetWaitableTimer(timerHandle_, &dueTime, 0, nullptr, nullptr, FALSE)) {
                    const DWORD maxWaitMs = static_cast<DWORD>((waitUs / 1000LL) + 2LL);
                    WaitForSingleObject(timerHandle_, maxWaitMs > 1 ? maxWaitMs : 1);
                    continue;
                }
            }

            if (remUs > 2000) {
                Sleep(1);
            } else {
                Sleep(0);
            }
        }

        while (NowTicks() < targetTicks) {
            if (runningFlag && !runningFlag->load(std::memory_order_acquire))
                return;
            _mm_pause();
        }
    }

    void WaitMicroseconds(int64_t delayUs,
                          const std::atomic<bool>* runningFlag = nullptr,
                          int64_t spinWindowUs = kDefaultSpinWindowUs) noexcept {
        if (delayUs <= 0)
            return;
        WaitUntilTicks(NowTicks() + UsToTicks(delayUs), runningFlag, spinWindowUs);
    }

private:
    int64_t frequency_ = 10000000LL;
    HANDLE timerHandle_ = nullptr;
    bool highResTimer_ = false;
};

struct MicroTickProductionHooks {
    bool (*gateOpen)(std::uint64_t expectedGeneration,
                     std::uint64_t expectedConnectionEpoch) = nullptr;
    int (*dispatchRawCount)(int countX,
                            int countY,
                            std::uint64_t expectedGeneration,
                            std::uint64_t expectedConnectionEpoch,
                            MouseMoveOwner owner) = nullptr;
    bool (*readCountsPerRadian)(float& outYawCountsPerRad,
                                float& outPitchCountsPerRad) = nullptr;
};

inline std::mutex& MicroTickProductionHooksMutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

inline MicroTickProductionHooks& MicroTickProductionHooksStorage() noexcept {
    static MicroTickProductionHooks hooks{};
    return hooks;
}

inline void SetMicroTickProductionHooks(const MicroTickProductionHooks& hooks) noexcept {
    std::lock_guard<std::mutex> lock(MicroTickProductionHooksMutex());
    MicroTickProductionHooksStorage() = hooks;
}

inline MicroTickProductionHooks GetMicroTickProductionHooks() noexcept {
    std::lock_guard<std::mutex> lock(MicroTickProductionHooksMutex());
    return MicroTickProductionHooksStorage();
}

// Inline lifecycle hooks invoked by OutputRuntimeController on gate close / generation change.
// Decouples OutputRuntime.cpp from MicroTickOutputPacer.cpp / HumanizerRuntime.cpp for isolated output selftests.
struct OutputRuntimeLifecycleHooks {
    void (*onEmergencyStop)() = nullptr;
    void (*onGateOrGenerationChanged)(bool gateOpen, std::uint64_t generation) = nullptr;
};

inline std::mutex& OutputRuntimeLifecycleHooksMutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

inline OutputRuntimeLifecycleHooks& OutputRuntimeLifecycleHooksStorage() noexcept {
    static OutputRuntimeLifecycleHooks hooks{};
    return hooks;
}

inline void SetOutputRuntimeLifecycleHooks(const OutputRuntimeLifecycleHooks& hooks) noexcept {
    std::lock_guard<std::mutex> lock(OutputRuntimeLifecycleHooksMutex());
    OutputRuntimeLifecycleHooksStorage() = hooks;
}

inline OutputRuntimeLifecycleHooks GetOutputRuntimeLifecycleHooks() noexcept {
    std::lock_guard<std::mutex> lock(OutputRuntimeLifecycleHooksMutex());
    return OutputRuntimeLifecycleHooksStorage();
}

struct MicroTickPacerStats {
    std::uint64_t totalTicks = 0;
    std::uint64_t emittedPackets = 0;
    std::uint64_t skippedByDisarmed = 0;
    std::uint64_t skippedByGate = 0;
    std::uint64_t skippedByOwnership = 0;
    std::uint64_t skippedByCallback = 0;
    std::uint64_t dispatchErrors = 0;
    std::uint64_t intentPushed = 0;
    std::uint64_t intentDropped = 0;
    std::uint64_t autoDisarms = 0;
    std::uint64_t lastTickIntervalUs = 0;
    std::uint64_t maxTickIntervalUs = 0;
};

// Dedicated 1000Hz (1ms) QPC-paced mouse output worker thread.
// Consumes a generic step callback `bool Step1kHz(int& outDx, int& outDy, bool& outEmit)`,
// enforces outputGateOpen / backendGeneration / connectionEpoch / ShouldSuppressOutput /
// MouseMoveOwnershipArbiter on every 1ms tick, dispatches via EnqueueRawHumanizedCountMove,
// and pushes emitted (dx, dy) into IntentEngine's lock-free SPSC queue.
class MicroTickOutputPacer {
public:
    static constexpr std::uint32_t kLockedPollingRateHz = 1000;
    static constexpr int64_t kTickPeriodUs = 1000;

    using StepCallback = std::function<bool(int& outDx, int& outDy, bool& outEmit)>;
    using EmitObserver = std::function<void(
        int dx,
        int dy,
        std::uint64_t timestampUs,
        float yawCountsPerRad,
        float pitchCountsPerRad)>;
    using AutoDisarmPredicate = std::function<bool()>;
    using DispatchSink = std::function<int(
        int countX,
        int countY,
        std::uint64_t expectedGeneration,
        std::uint64_t expectedConnectionEpoch)>;
    using GatePredicate = std::function<bool(
        std::uint64_t expectedGeneration,
        std::uint64_t expectedConnectionEpoch)>;

    explicit MicroTickOutputPacer(
        MouseMoveOwnershipArbiter* ownershipArbiter = &RuntimeMouseMoveOwnership()) noexcept;
    ~MicroTickOutputPacer();

    MicroTickOutputPacer(const MicroTickOutputPacer&) = delete;
    MicroTickOutputPacer& operator=(const MicroTickOutputPacer&) = delete;

    // Lifecycle
    bool Start();
    void Stop();
    bool IsRunning() const noexcept;

    // 1ms arming / emergency stop controls (lock-free, effective on the next 1ms tick).
    // When disarmed, the worker parks on a condition_variable with zero CPU burn.
    void SetArmed(bool armed) noexcept;
    bool IsArmed() const noexcept;
    bool IsParked() const noexcept;
    void EmergencyStop() noexcept;

    // Bind current session generation & process connection epoch so stale sessions stop within 1ms.
    void SetExpectedSession(std::uint64_t backendGeneration,
                            std::uint64_t connectionEpoch) noexcept;
    std::uint64_t ExpectedGeneration() const noexcept;
    std::uint64_t ExpectedConnectionEpoch() const noexcept;

    // Lock-free sensitivity conversion update for IntentEngine SPSC closed-loop accounting.
    void SetConversionCountsPerRadian(float yawCountsPerRad,
                                      float pitchCountsPerRad) noexcept;

    // Bind IntentEngine instance for lock-free 1kHz SPSC emitted-packet feedback.
    void SetIntentEngine(IntentEngine* engine) noexcept;

    // Bind custom ownership arbiter (defaults to RuntimeMouseMoveOwnership()).
    void SetOwnershipArbiter(MouseMoveOwnershipArbiter* arbiter) noexcept;

    // Configure the 1kHz step callback (e.g. HumanizerRuntime::Step1kHz).
    void SetStepCallback(StepCallback callback);
    void ClearStepCallback();

    // Optional lock-free observer notified on every actually dispatched 1kHz (dx, dy) packet
    // (used to feed KinematicTailController's true dispatched velocity EMA).
    void SetEmitObserver(EmitObserver observer);
    void ClearEmitObserver();

    // Optional predicate polled when a tick emits zero counts; when true, disarms the pacer
    // atomically without racing against concurrent SetArmed(true) calls (fixes SoftFade spin leak).
    void SetAutoDisarmPredicate(AutoDisarmPredicate predicate);
    void ClearAutoDisarmPredicate();

    // Optional test/offline overrides (when unset, uses production hooks installed by Actions.cpp).
    void SetDispatchSink(DispatchSink sink);
    void SetGatePredicate(GatePredicate predicate);

    // Executes one 1kHz tick synchronously (primarily for deterministic unit testing).
    void RunSingleTickForTest(std::uint64_t nowUs = 0);

    MicroTickPacerStats Stats() const noexcept;
    void ResetStats() noexcept;

private:
    struct CallbackBundle {
        StepCallback stepCallback{};
        EmitObserver emitObserver{};
        AutoDisarmPredicate autoDisarmPredicate{};
        DispatchSink dispatchSink{};
        GatePredicate gatePredicate{};
    };

    static std::uint64_t SteadyNowUs() noexcept;
    static bool EvaluateGateWithHooks(const GatePredicate& gateOverride,
                                      const MicroTickProductionHooks& hooks,
                                      std::uint64_t expectedGeneration,
                                      std::uint64_t expectedConnectionEpoch);
    static int DispatchRawWithHooks(const DispatchSink& dispatchOverride,
                                    const MicroTickProductionHooks& hooks,
                                    int dx,
                                    int dy,
                                    std::uint64_t expectedGeneration,
                                    std::uint64_t expectedConnectionEpoch);
    void ExecuteTick(std::uint64_t nowUs);
    void WorkerLoop();

    std::mutex lifecycleMutex_;
    std::thread worker_;
    std::mutex wakeMutex_;
    std::condition_variable wakeCv_;
    std::atomic<bool> running_{ false };
    // Packed (epoch << 1) | armedBit so AutoDisarm CAS never clobbers a concurrent SetArmed(true).
    std::atomic<std::uint64_t> armState_{ 0u };
    std::atomic<bool> parked_{ false };

    std::atomic<std::uint64_t> expectedGeneration_{ 0 };
    std::atomic<std::uint64_t> expectedConnectionEpoch_{ 0 };
    std::atomic<float> yawCountsPerRad_{ 0.0f };
    std::atomic<float> pitchCountsPerRad_{ 0.0f };
    std::atomic<IntentEngine*> intentEngine_{ nullptr };
    std::atomic<MouseMoveOwnershipArbiter*> ownershipArbiter_{ nullptr };

    mutable std::mutex callbackMutex_;
    std::shared_ptr<const CallbackBundle> callbacks_{ std::make_shared<CallbackBundle>() };

    std::atomic<std::uint64_t> totalTicks_{ 0 };
    std::atomic<std::uint64_t> emittedPackets_{ 0 };
    std::atomic<std::uint64_t> skippedByDisarmed_{ 0 };
    std::atomic<std::uint64_t> skippedByGate_{ 0 };
    std::atomic<std::uint64_t> skippedByOwnership_{ 0 };
    std::atomic<std::uint64_t> skippedByCallback_{ 0 };
    std::atomic<std::uint64_t> dispatchErrors_{ 0 };
    std::atomic<std::uint64_t> intentPushed_{ 0 };
    std::atomic<std::uint64_t> intentDropped_{ 0 };
    std::atomic<std::uint64_t> autoDisarms_{ 0 };
    std::atomic<std::uint64_t> lastTickIntervalUs_{ 0 };
    std::atomic<std::uint64_t> maxTickIntervalUs_{ 0 };
};

// Shared process-wide 1kHz micro-tick pacer instance.
MicroTickOutputPacer& RuntimeMicroTickPacer() noexcept;

} // namespace OW
