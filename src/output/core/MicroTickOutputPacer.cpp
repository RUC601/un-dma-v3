#include "output/MicroTickOutputPacer.hpp"

#include <mmsystem.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

namespace OW {

MicroTickOutputPacer::MicroTickOutputPacer(
    MouseMoveOwnershipArbiter* ownershipArbiter) noexcept
    : ownershipArbiter_(ownershipArbiter)
{
}

MicroTickOutputPacer::~MicroTickOutputPacer()
{
    Stop();
}

std::uint64_t MicroTickOutputPacer::SteadyNowUs() noexcept
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

bool MicroTickOutputPacer::Start()
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (running_.load(std::memory_order_acquire))
        return true;

    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&MicroTickOutputPacer::WorkerLoop, this);
    return true;
}

void MicroTickOutputPacer::Stop()
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    armState_.fetch_and(~1ULL, std::memory_order_acq_rel);
    running_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> wakeLock(wakeMutex_);
        wakeCv_.notify_all();
    }
    if (worker_.joinable()) {
        if (worker_.get_id() != std::this_thread::get_id()) {
            worker_.join();
        } else {
            worker_.detach();
        }
    }
    parked_.store(false, std::memory_order_release);
}

bool MicroTickOutputPacer::IsRunning() const noexcept
{
    return running_.load(std::memory_order_acquire);
}

void MicroTickOutputPacer::SetArmed(bool armed) noexcept
{
    if (armed) {
        std::uint64_t cur = armState_.load(std::memory_order_acquire);
        bool wasArmed = false;
        for (;;) {
            wasArmed = (cur & 1ULL) != 0ULL;
            const std::uint64_t next = ((cur & ~1ULL) + 2ULL) | 1ULL;
            if (armState_.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
                break;
            }
        }
        if (!wasArmed) {
            std::lock_guard<std::mutex> wakeLock(wakeMutex_);
            wakeCv_.notify_one();
        }
    } else {
        armState_.fetch_and(~1ULL, std::memory_order_acq_rel);
    }
}

bool MicroTickOutputPacer::IsArmed() const noexcept
{
    return (armState_.load(std::memory_order_acquire) & 1ULL) != 0ULL;
}

bool MicroTickOutputPacer::IsParked() const noexcept
{
    return parked_.load(std::memory_order_acquire);
}

void MicroTickOutputPacer::EmergencyStop() noexcept
{
    armState_.fetch_and(~1ULL, std::memory_order_acq_rel);
    expectedGeneration_.store(0, std::memory_order_release);
    expectedConnectionEpoch_.store(0, std::memory_order_release);
}

void MicroTickOutputPacer::SetExpectedSession(
    std::uint64_t backendGeneration,
    std::uint64_t connectionEpoch) noexcept
{
    expectedGeneration_.store(backendGeneration, std::memory_order_release);
    expectedConnectionEpoch_.store(connectionEpoch, std::memory_order_release);
}

std::uint64_t MicroTickOutputPacer::ExpectedGeneration() const noexcept
{
    return expectedGeneration_.load(std::memory_order_acquire);
}

std::uint64_t MicroTickOutputPacer::ExpectedConnectionEpoch() const noexcept
{
    return expectedConnectionEpoch_.load(std::memory_order_acquire);
}

void MicroTickOutputPacer::SetConversionCountsPerRadian(
    float yawCountsPerRad,
    float pitchCountsPerRad) noexcept
{
    if (std::isfinite(yawCountsPerRad) && yawCountsPerRad > 0.0f)
        yawCountsPerRad_.store(yawCountsPerRad, std::memory_order_release);
    if (std::isfinite(pitchCountsPerRad) && pitchCountsPerRad > 0.0f)
        pitchCountsPerRad_.store(pitchCountsPerRad, std::memory_order_release);
}

void MicroTickOutputPacer::SetIntentEngine(IntentEngine* engine) noexcept
{
    intentEngine_.store(engine, std::memory_order_release);
}

void MicroTickOutputPacer::SetOwnershipArbiter(MouseMoveOwnershipArbiter* arbiter) noexcept
{
    ownershipArbiter_.store(arbiter, std::memory_order_release);
}

void MicroTickOutputPacer::SetStepCallback(StepCallback callback)
{
    std::lock_guard<std::mutex> lock(callbackMutex_);
    auto next = std::make_shared<CallbackBundle>(*callbacks_);
    next->stepCallback = std::move(callback);
    callbacks_ = std::move(next);
}

void MicroTickOutputPacer::ClearStepCallback()
{
    std::lock_guard<std::mutex> lock(callbackMutex_);
    auto next = std::make_shared<CallbackBundle>(*callbacks_);
    next->stepCallback = {};
    callbacks_ = std::move(next);
}

void MicroTickOutputPacer::SetEmitObserver(EmitObserver observer)
{
    std::lock_guard<std::mutex> lock(callbackMutex_);
    auto next = std::make_shared<CallbackBundle>(*callbacks_);
    next->emitObserver = std::move(observer);
    callbacks_ = std::move(next);
}

void MicroTickOutputPacer::ClearEmitObserver()
{
    std::lock_guard<std::mutex> lock(callbackMutex_);
    auto next = std::make_shared<CallbackBundle>(*callbacks_);
    next->emitObserver = {};
    callbacks_ = std::move(next);
}

void MicroTickOutputPacer::SetAutoDisarmPredicate(AutoDisarmPredicate predicate)
{
    std::lock_guard<std::mutex> lock(callbackMutex_);
    auto next = std::make_shared<CallbackBundle>(*callbacks_);
    next->autoDisarmPredicate = std::move(predicate);
    callbacks_ = std::move(next);
}

void MicroTickOutputPacer::ClearAutoDisarmPredicate()
{
    std::lock_guard<std::mutex> lock(callbackMutex_);
    auto next = std::make_shared<CallbackBundle>(*callbacks_);
    next->autoDisarmPredicate = {};
    callbacks_ = std::move(next);
}

void MicroTickOutputPacer::SetDispatchSink(DispatchSink sink)
{
    std::lock_guard<std::mutex> lock(callbackMutex_);
    auto next = std::make_shared<CallbackBundle>(*callbacks_);
    next->dispatchSink = std::move(sink);
    callbacks_ = std::move(next);
}

void MicroTickOutputPacer::SetGatePredicate(GatePredicate predicate)
{
    std::lock_guard<std::mutex> lock(callbackMutex_);
    auto next = std::make_shared<CallbackBundle>(*callbacks_);
    next->gatePredicate = std::move(predicate);
    callbacks_ = std::move(next);
}

bool MicroTickOutputPacer::EvaluateGateWithHooks(
    const GatePredicate& gateOverride,
    const MicroTickProductionHooks& hooks,
    std::uint64_t expectedGeneration,
    std::uint64_t expectedConnectionEpoch)
{
    if (gateOverride)
        return gateOverride(expectedGeneration, expectedConnectionEpoch);
    if (hooks.gateOpen)
        return hooks.gateOpen(expectedGeneration, expectedConnectionEpoch);
    return false;
}

int MicroTickOutputPacer::DispatchRawWithHooks(
    const DispatchSink& dispatchOverride,
    const MicroTickProductionHooks& hooks,
    int dx,
    int dy,
    std::uint64_t expectedGeneration,
    std::uint64_t expectedConnectionEpoch)
{
    if (dispatchOverride)
        return dispatchOverride(dx, dy, expectedGeneration, expectedConnectionEpoch);
    if (hooks.dispatchRawCount) {
        return hooks.dispatchRawCount(
            dx,
            dy,
            expectedGeneration,
            expectedConnectionEpoch,
            MouseMoveOwner::AimPacer1kHz);
    }
    return err_queue_stopped;
}

void MicroTickOutputPacer::ExecuteTick(std::uint64_t nowUs)
{
    totalTicks_.fetch_add(1, std::memory_order_relaxed);

    const std::uint64_t tickArmState = armState_.load(std::memory_order_acquire);
    if ((tickArmState & 1ULL) == 0ULL) {
        skippedByDisarmed_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    MouseMoveOwnershipArbiter* arbiter = ownershipArbiter_.load(std::memory_order_acquire);
    if (arbiter && !arbiter->AllowsMove(MouseMoveOwner::AimPacer1kHz)) {
        skippedByOwnership_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    const std::uint64_t expectedGen = expectedGeneration_.load(std::memory_order_acquire);
    const std::uint64_t expectedEpoch = expectedConnectionEpoch_.load(std::memory_order_acquire);

    // Single immutable shared_ptr copy under lock (zero std::function copies / heap allocs at 1kHz).
    std::shared_ptr<const CallbackBundle> bundle;
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        bundle = callbacks_;
    }

    if (!bundle || !bundle->stepCallback) {
        skippedByCallback_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // Fetch production hooks at most once per 1ms tick instead of 3-4 mutex locks per tick.
    const bool needProdHooks = !bundle->gatePredicate || !bundle->dispatchSink;
    const MicroTickProductionHooks prodHooks = needProdHooks
        ? GetMicroTickProductionHooks()
        : MicroTickProductionHooks{};

    if (!EvaluateGateWithHooks(bundle->gatePredicate, prodHooks, expectedGen, expectedEpoch)) {
        skippedByGate_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    int dx = 0;
    int dy = 0;
    bool emit = false;
    const bool stepOk = bundle->stepCallback(dx, dy, emit);
    if (!stepOk || !emit || (dx == 0 && dy == 0)) {
        skippedByCallback_.fetch_add(1, std::memory_order_relaxed);
        if (bundle->autoDisarmPredicate && bundle->autoDisarmPredicate()) {
            // Race-free CAS auto-disarm: succeeds ONLY if no concurrent SetArmed(true)
            // advanced the arm epoch since the start of this tick.
            std::uint64_t expected = tickArmState;
            if (armState_.compare_exchange_strong(
                    expected, expected & ~1ULL,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                autoDisarms_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return;
    }

    // Re-check arming, ownership, and gate right before dispatch for <1ms emergency stop.
    if ((armState_.load(std::memory_order_acquire) & 1ULL) == 0ULL) {
        skippedByDisarmed_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (arbiter && !arbiter->AllowsMove(MouseMoveOwner::AimPacer1kHz)) {
        skippedByOwnership_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!EvaluateGateWithHooks(bundle->gatePredicate, prodHooks, expectedGen, expectedEpoch)) {
        skippedByGate_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    const int status = DispatchRawWithHooks(bundle->dispatchSink, prodHooks, dx, dy, expectedGen, expectedEpoch);
    if (status != success) {
        dispatchErrors_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    emittedPackets_.fetch_add(1, std::memory_order_relaxed);

    IntentEngine* engine = intentEngine_.load(std::memory_order_acquire);
    const bool hasEmitObserver = static_cast<bool>(bundle->emitObserver);
    if (engine != nullptr || hasEmitObserver) {
        float yawCpr = yawCountsPerRad_.load(std::memory_order_acquire);
        float pitchCpr = pitchCountsPerRad_.load(std::memory_order_acquire);
        if (!(std::isfinite(yawCpr) && yawCpr > 0.0f &&
              std::isfinite(pitchCpr) && pitchCpr > 0.0f)) {
            const MicroTickProductionHooks hooks = needProdHooks
                ? prodHooks
                : GetMicroTickProductionHooks();
            if (hooks.readCountsPerRadian) {
                (void)hooks.readCountsPerRadian(yawCpr, pitchCpr);
            }
        }
        if (std::isfinite(yawCpr) && yawCpr > 0.0f &&
            std::isfinite(pitchCpr) && pitchCpr > 0.0f) {
            const std::uint64_t tsUs = nowUs != 0 ? nowUs : SteadyNowUs();
            if (engine != nullptr) {
                if (engine->PushMicroTickSent(dx, dy, tsUs, yawCpr, pitchCpr)) {
                    intentPushed_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    intentDropped_.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (hasEmitObserver) {
                bundle->emitObserver(dx, dy, tsUs, yawCpr, pitchCpr);
            }
        }
    }
}

void MicroTickOutputPacer::RunSingleTickForTest(std::uint64_t nowUs)
{
    ExecuteTick(nowUs != 0 ? nowUs : SteadyNowUs());
}

void MicroTickOutputPacer::WorkerLoop()
{
    const bool raisedTimer = (timeBeginPeriod(1) == TIMERR_NOERROR);
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    QpcHybridWaiter waiter;
    const int64_t tickTicks = waiter.UsToTicks(kTickPeriodUs);
    const int64_t minSpacingTicks = tickTicks / 2;

    int64_t lastTickQpc = QpcHybridWaiter::NowTicks();
    int64_t nextTickQpc = lastTickQpc + tickTicks;

    while (running_.load(std::memory_order_acquire)) {
        if (!IsArmed()) {
            parked_.store(true, std::memory_order_release);
            {
                std::unique_lock<std::mutex> wakeLock(wakeMutex_);
                wakeCv_.wait(wakeLock, [this]() {
                    return !running_.load(std::memory_order_acquire) ||
                           IsArmed();
                });
            }
            parked_.store(false, std::memory_order_release);
            if (!running_.load(std::memory_order_acquire))
                break;
            // Re-anchor QPC baseline after waking from zero-CPU parked state.
            lastTickQpc = QpcHybridWaiter::NowTicks();
            ExecuteTick(SteadyNowUs());
            const int64_t afterWakeTickQpc = QpcHybridWaiter::NowTicks();
            nextTickQpc = (std::max)(lastTickQpc + tickTicks, afterWakeTickQpc + minSpacingTicks);
            continue;
        }

        waiter.WaitUntilTicks(nextTickQpc, &running_);
        if (!running_.load(std::memory_order_acquire))
            break;

        const int64_t nowQpc = QpcHybridWaiter::NowTicks();
        const int64_t intervalUs = waiter.TicksToUs(nowQpc - lastTickQpc);
        if (intervalUs > 0) {
            const auto uInterval = static_cast<std::uint64_t>(intervalUs);
            lastTickIntervalUs_.store(uInterval, std::memory_order_relaxed);
            std::uint64_t prevMax = maxTickIntervalUs_.load(std::memory_order_relaxed);
            while (uInterval > prevMax &&
                   !maxTickIntervalUs_.compare_exchange_weak(
                       prevMax, uInterval, std::memory_order_relaxed)) {
            }
        }
        lastTickQpc = nowQpc;

        ExecuteTick(SteadyNowUs());

        const int64_t afterTickQpc = QpcHybridWaiter::NowTicks();
        nextTickQpc += tickTicks;
        if (afterTickQpc >= nextTickQpc) {
            // Re-anchor cleanly whenever a wakeup or ExecuteTick overran the tick deadline
            // instead of firing back-to-back 0-us catch-up micro-bursts.
            nextTickQpc = afterTickQpc + tickTicks;
        } else if (nextTickQpc < afterTickQpc + minSpacingTicks) {
            // Guarantee >= 500us minimum inter-packet spacing even after late OS wakeups
            // while keeping normal (<500us jitter) ticks strictly phase-locked at 1kHz.
            nextTickQpc = afterTickQpc + minSpacingTicks;
        }
    }

    parked_.store(false, std::memory_order_release);
    if (raisedTimer) {
        (void)timeEndPeriod(1);
    }
}

MicroTickPacerStats MicroTickOutputPacer::Stats() const noexcept
{
    MicroTickPacerStats stats{};
    stats.totalTicks = totalTicks_.load(std::memory_order_relaxed);
    stats.emittedPackets = emittedPackets_.load(std::memory_order_relaxed);
    stats.skippedByDisarmed = skippedByDisarmed_.load(std::memory_order_relaxed);
    stats.skippedByGate = skippedByGate_.load(std::memory_order_relaxed);
    stats.skippedByOwnership = skippedByOwnership_.load(std::memory_order_relaxed);
    stats.skippedByCallback = skippedByCallback_.load(std::memory_order_relaxed);
    stats.dispatchErrors = dispatchErrors_.load(std::memory_order_relaxed);
    stats.intentPushed = intentPushed_.load(std::memory_order_relaxed);
    stats.intentDropped = intentDropped_.load(std::memory_order_relaxed);
    stats.autoDisarms = autoDisarms_.load(std::memory_order_relaxed);
    stats.lastTickIntervalUs = lastTickIntervalUs_.load(std::memory_order_relaxed);
    stats.maxTickIntervalUs = maxTickIntervalUs_.load(std::memory_order_relaxed);
    return stats;
}

void MicroTickOutputPacer::ResetStats() noexcept
{
    totalTicks_.store(0, std::memory_order_relaxed);
    emittedPackets_.store(0, std::memory_order_relaxed);
    skippedByDisarmed_.store(0, std::memory_order_relaxed);
    skippedByGate_.store(0, std::memory_order_relaxed);
    skippedByOwnership_.store(0, std::memory_order_relaxed);
    skippedByCallback_.store(0, std::memory_order_relaxed);
    dispatchErrors_.store(0, std::memory_order_relaxed);
    intentPushed_.store(0, std::memory_order_relaxed);
    intentDropped_.store(0, std::memory_order_relaxed);
    autoDisarms_.store(0, std::memory_order_relaxed);
    lastTickIntervalUs_.store(0, std::memory_order_relaxed);
    maxTickIntervalUs_.store(0, std::memory_order_relaxed);
}

MicroTickOutputPacer& RuntimeMicroTickPacer() noexcept
{
    static MicroTickOutputPacer pacer(&RuntimeMouseMoveOwnership());
    return pacer;
}

} // namespace OW
