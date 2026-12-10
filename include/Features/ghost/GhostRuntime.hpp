#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "Features/ghost/GhostController.hpp"

namespace OW::Ghost {

class GhostRuntime {
public:
    GhostRuntime() = default;
    ~GhostRuntime();

    GhostRuntime(const GhostRuntime&) = delete;
    GhostRuntime& operator=(const GhostRuntime&) = delete;

    void Start();
    void Stop();

    // Called from 300Hz perception/aimbot thread.
    // Performs synchronous 1-frame abort when preempted or scene changed; otherwise
    // publishes latest proximity snapshot and wakes the 1kHz worker when active.
    void UpdateFrom300Hz(const GhostConfig& cfg,
                         const GhostProximitySnapshot& prox,
                         bool preemptedByAimOrSkill,
                         bool sceneChanged = false) noexcept;

    // Synchronous 1-frame emergency hardware unlock (safe from any thread).
    void AbortImmediate(GhostReleaseReason reason) noexcept;

    bool IsLocked() const noexcept;
    float LastYawGain() const noexcept;
    float LastPitchGain() const noexcept;
    GhostStats SnapshotStats() const noexcept;

private:
    void EnsureHooksInstalledLocked() noexcept;
    void WorkerLoop();

    // publishMutex_ protects ONLY the lightweight 300Hz -> 1kHz mailbox + wakeCv_
    // and is NEVER held during hardware I/O so 300Hz and 1kHz never stall each other.
    // controllerMutex_ serializes GhostController + hardware I/O (Step1kHz / AbortImmediate / Stop).
    mutable std::mutex publishMutex_;
    mutable std::mutex controllerMutex_;
    std::condition_variable wakeCv_;
    std::thread worker_;
    std::atomic<bool> running_{ false };
    std::atomic<bool> lockedSnapshot_{ false };
    std::atomic<float> lastYawGain_{ 1.0f };
    std::atomic<float> lastPitchGain_{ 1.0f };

    bool hooksInstalled_ = false;
    bool workerActive_ = false;
    uint64_t publishSeq_ = 0;
    GhostConfig latestConfig_{};
    GhostProximitySnapshot latestProx_{};
    bool latestPreempted_ = false;
    bool latestSceneChanged_ = false;
    GhostController controller_{};
};

GhostRuntime& ActiveGhostRuntime() noexcept;

} // namespace OW::Ghost
