#include <Windows.h>
#include <chrono>

#include "Features/ghost/GhostRuntime.hpp"

#include "Game/HostInteractionState.hpp"
#include "Utils/Config.hpp"
#include "Utils/ProcessConnection.hpp"
#include "output/OutputOwnership.hpp"
#include "output/OutputRuntime.hpp"
#include "output/PhysicalMask.hpp"

namespace OW::Ghost {

namespace {

uint64_t SteadyNowUs() noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

} // namespace

GhostRuntime::~GhostRuntime() {
    Stop();
}

void GhostRuntime::EnsureHooksInstalledLocked() noexcept {
    if (hooksInstalled_)
        return;
    GhostHooks hooks{};
    hooks.acquireAxisMask = [](std::uint32_t mask, std::uint64_t generation) -> bool {
        return OW::AcquirePhysicalMouseMaskLease(
            kGhostAxisMaskOwnerKey,
            OW::OutputOwnerSource::Ghost,
            mask,
            generation);
    };
    hooks.releaseAxisMask = [](std::uint64_t generation) -> bool {
        return OW::ReleasePhysicalMouseMaskLease(
            kGhostAxisMaskOwnerKey,
            OW::OutputOwnerSource::Ghost,
            generation);
    };
    hooks.setPhysicalMotionStream = [](bool enabled, std::uint64_t generation) -> bool {
        return V2::Output::SetActivePhysicalMotionStreamEnabledForGeneration(generation, enabled);
    };
    hooks.drainPhysicalMotion = [](int& outDx, int& outDy, std::uint64_t generation) -> bool {
        return V2::Output::DrainActivePhysicalMotionForGeneration(generation, outDx, outDy);
    };
    hooks.moveScaledPassthrough = [](int dx, int dy, std::uint64_t generation) -> int {
        return V2::Output::MoveScaledPhysicalPassthroughForGeneration(generation, dx, dy);
    };
    hooks.setHardwareAxisScale = [](float withGain, float againstGain,
                                    float dirX, float dirY, int durationMs,
                                    std::uint64_t generation) -> int {
        return V2::Output::DispatchPhysicalAxisScaleForGeneration(
            generation, withGain, againstGain, dirX, dirY, durationMs);
    };
    controller_.SetHooks(std::move(hooks));
    hooksInstalled_ = true;
}

void GhostRuntime::Start() {
    {
        std::lock_guard<std::mutex> ctrlLock(controllerMutex_);
        EnsureHooksInstalledLocked();
    }
    std::lock_guard<std::mutex> pubLock(publishMutex_);
    if (running_.load(std::memory_order_acquire))
        return;
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&GhostRuntime::WorkerLoop, this);
}

void GhostRuntime::Stop() {
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> pubLock(publishMutex_);
        running_.store(false, std::memory_order_release);
        workerActive_ = false;
        ++publishSeq_;
        if (worker_.joinable()) {
            toJoin = std::move(worker_);
        }
    }
    wakeCv_.notify_all();
    if (toJoin.joinable()) {
        if (toJoin.get_id() != std::this_thread::get_id())
            toJoin.join();
        else
            toJoin.detach();
    }
    {
        std::lock_guard<std::mutex> ctrlLock(controllerMutex_);
        controller_.Abort(GhostReleaseReason::Disconnected);
        lockedSnapshot_.store(false, std::memory_order_release);
        lastYawGain_.store(1.0f, std::memory_order_release);
        lastPitchGain_.store(1.0f, std::memory_order_release);
    }
}

void GhostRuntime::UpdateFrom300Hz(const GhostConfig& cfg,
                                   const GhostProximitySnapshot& prox,
                                   bool preemptedByAimOrSkill,
                                   bool sceneChanged) noexcept {
    bool shouldWake = false;
    bool needSyncAbort = false;
    bool needEnsureHooks = false;
    {
        std::lock_guard<std::mutex> pubLock(publishMutex_);
        latestConfig_ = SanitizeGhostConfig(cfg);
        latestProx_ = prox;
        latestPreempted_ = preemptedByAimOrSkill;
        if (sceneChanged)
            latestSceneChanged_ = true;
        ++publishSeq_;

        if (sceneChanged || preemptedByAimOrSkill) {
            workerActive_ = false;
            needSyncAbort = lockedSnapshot_.load(std::memory_order_acquire);
        } else {
            const bool currentlyLocked = lockedSnapshot_.load(std::memory_order_acquire);
            const bool wantWorker =
                (latestConfig_.enabled && latestProx_.armed &&
                 (latestConfig_.mode == 0 || latestProx_.inOuterEnvelope)) ||
                currentlyLocked;

            if (wantWorker) {
                if (!running_.load(std::memory_order_acquire)) {
                    needEnsureHooks = true;
                }
                if (!workerActive_) {
                    workerActive_ = true;
                    shouldWake = true;
                }
            } else if (!currentlyLocked) {
                workerActive_ = false;
            }
        }
    }

    if (needSyncAbort) {
        AbortImmediate(sceneChanged
            ? GhostReleaseReason::SceneChanged
            : GhostReleaseReason::PreemptedByAimOrSkill);
        return;
    }

    if (needEnsureHooks) {
        Start();
    }

    if (shouldWake) {
        wakeCv_.notify_one();
    }
}

void GhostRuntime::AbortImmediate(GhostReleaseReason reason) noexcept {
    {
        std::lock_guard<std::mutex> pubLock(publishMutex_);
        latestPreempted_ = true;
        workerActive_ = false;
        ++publishSeq_;
    }
    std::lock_guard<std::mutex> ctrlLock(controllerMutex_);
    controller_.Abort(reason);
    lockedSnapshot_.store(false, std::memory_order_release);
    lastYawGain_.store(1.0f, std::memory_order_release);
    lastPitchGain_.store(1.0f, std::memory_order_release);
}

bool GhostRuntime::IsLocked() const noexcept {
    return lockedSnapshot_.load(std::memory_order_acquire);
}

float GhostRuntime::LastYawGain() const noexcept {
    return lastYawGain_.load(std::memory_order_acquire);
}

float GhostRuntime::LastPitchGain() const noexcept {
    return lastPitchGain_.load(std::memory_order_acquire);
}

GhostStats GhostRuntime::SnapshotStats() const noexcept {
    std::lock_guard<std::mutex> ctrlLock(controllerMutex_);
    return controller_.Stats();
}

void GhostRuntime::WorkerLoop() {
    auto nextWake = std::chrono::steady_clock::now();
    while (running_.load(std::memory_order_acquire)) {
        GhostConfig cfgSnapshot{};
        GhostProximitySnapshot proxSnapshot{};
        bool preemptedSnapshot = false;
        bool sceneChangedSnapshot = false;
        uint64_t consumedSeq = 0;

        // 1. Copy published 300Hz mailbox under lightweight publishMutex_ (zero hardware I/O).
        {
            std::unique_lock<std::mutex> pubLock(publishMutex_);
            if (!workerActive_ && !lockedSnapshot_.load(std::memory_order_acquire)) {
                wakeCv_.wait(pubLock, [this]() {
                    return !running_.load(std::memory_order_acquire) ||
                           workerActive_ ||
                           lockedSnapshot_.load(std::memory_order_acquire);
                });
                if (!running_.load(std::memory_order_acquire))
                    break;
                nextWake = std::chrono::steady_clock::now();
            }
            cfgSnapshot = latestConfig_;
            proxSnapshot = latestProx_;
            preemptedSnapshot = latestPreempted_;
            sceneChangedSnapshot = latestSceneChanged_;
            latestSceneChanged_ = false;
            consumedSeq = publishSeq_;
        }

        // 2. Execute 1kHz controller & hardware I/O completely outside publishMutex_.
        GhostStepResult step{};
        bool menuSuppressed = false;
        bool connected = false;
        bool gateOpen = false;
        {
            std::lock_guard<std::mutex> ctrlLock(controllerMutex_);
            EnsureHooksInstalledLocked();
            const auto active = V2::Output::ActiveRuntimeSnapshot();
            const auto caps = V2::Output::CapabilitiesFor(active.descriptor);
            gateOpen = V2::Output::IsRuntimeOutputGateOpen();
            menuSuppressed =
                OW::Config::OutputSuppressedByMenu() ||
                V2::HostInteraction::paused.load(std::memory_order_acquire);
            connected = OW::ProcessConnection::IsConnected();
            const bool skillSoftMuted = OW::RuntimeMouseMoveOwnership().IsPacerSoftMuted();

            step = controller_.Step1kHz(
                SteadyNowUs(),
                active.generation,
                caps,
                cfgSnapshot,
                proxSnapshot,
                gateOpen,
                menuSuppressed,
                connected,
                preemptedSnapshot || skillSoftMuted,
                sceneChangedSnapshot);

            lockedSnapshot_.store(step.locked, std::memory_order_release);
            lastYawGain_.store(step.currentYawGain, std::memory_order_release);
            lastPitchGain_.store(step.currentPitchGain, std::memory_order_release);
        }

        // 3. Park worker cleanly when idle, guarding against concurrent 300Hz wakeup via publishSeq_.
        if (!step.locked &&
            (!cfgSnapshot.enabled || !proxSnapshot.armed ||
             step.tier == GhostHardwareTier::Unsupported ||
             preemptedSnapshot || menuSuppressed || !connected || !gateOpen)) {
            std::lock_guard<std::mutex> pubLock(publishMutex_);
            if (publishSeq_ == consumedSeq && !lockedSnapshot_.load(std::memory_order_acquire)) {
                workerActive_ = false;
                continue;
            }
        }

        // Exact 1ms QPC cadence (1kHz closed-loop passthrough).
        nextWake += std::chrono::microseconds(1000);
        const auto now = std::chrono::steady_clock::now();
        if (nextWake > now) {
            std::this_thread::sleep_until(nextWake);
        } else if (now - nextWake > std::chrono::milliseconds(8)) {
            nextWake = now;
        }
    }
}

GhostRuntime& ActiveGhostRuntime() noexcept {
    static GhostRuntime runtime{};
    return runtime;
}

} // namespace OW::Ghost
