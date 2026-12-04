#pragma once
#include <cstdint>
#include "Game/EntityMaintenance/ColdWorkerBridge.hpp"

// Phase 3 dual-thread acquisition architecture:
// - entity_thread(): 300 Hz hard-real-time hot thread (Hot scatter + fused camera + lock-free RCU merge + publish).
// - OW::entity_cold_thread(): dedicated cold discovery & cold metadata maintenance thread (DmaReadClass::Cold).
// When dual-thread split is disabled, entity_thread() falls back seamlessly to inline single-thread mode.
inline void RequestDiscoveryLinkProbe(uint64_t linkParent) {
    OW::EntityMaintenance::ColdWorkerBridge::Global().EnqueueUrgentLinkProbe(linkParent);
}
void StepAcquisitionDiscovery();
void StepAcquisitionDiscoveryWithBudget(uint64_t deadlineUs);
bool LastAcquisitionDiscoveryDidWork() noexcept;
void SetAcquisitionDiscoveryOwnerThread(uint32_t threadId) noexcept;
uint32_t AcquisitionDiscoveryOwnerThread() noexcept;
uint64_t DiscoveryForeignOwnerDropCount() noexcept;
void ResetAcquisitionDiscoveryThreadState();
void entity_thread();

namespace OW {

struct ColdWorkerTelemetrySnapshot {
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

void SetDualThreadColdSplitEnabled(bool enabled) noexcept;
bool IsDualThreadColdSplitEnabled() noexcept;
bool IsDualThreadColdSplitActive() noexcept;
ColdWorkerTelemetrySnapshot GetColdWorkerTelemetrySnapshot();
inline void NotifyColdWorkerWake() noexcept {
    OW::EntityMaintenance::ColdWorkerBridge::Global().NotifyWake();
}
void entity_cold_thread();

} // namespace OW
