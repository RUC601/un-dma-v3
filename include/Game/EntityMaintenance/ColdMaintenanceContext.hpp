#pragma once

#include "Game/Entity.hpp"

#include <Windows.h>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace OW::EntityMaintenance {

// Explicit typed cold-maintenance context owning per-cycle scan membership scratch sets,
// cooperative round-robin cursors, reconciliation flags, and periodic cold refresh timers.
struct ColdMaintenanceContext {
    std::unordered_set<uint64_t> rawScanSeenComponents{};
    std::unordered_set<uint64_t> scheduledRawComponents{};
    std::unordered_set<uint64_t> scanMissHotReadComponents{};
    std::unordered_set<uint64_t> scanMissHotReadSucceededComponents{};
    std::unordered_map<uint64_t, const OW::c_entity*> previousEntityByAddress{};
    std::unordered_map<uint64_t, const OW::c_entity*> previousEntityByRosterKey{};
    std::vector<uint8_t> needsReconciliation{};
    std::unordered_map<uint64_t, DWORD> discoveryAttemptTicks{};

    size_t maintenanceCursor = 0;
    size_t bootstrapCursor = 0;
    size_t recoveryMaintenanceCursor = 0;
    bool bootstrapFirst = true;
    bool preferRecoveryMaintenance = true;
    uint32_t consecutiveSkippedMaintenance = 0;
    DWORD lastAutoSensRefreshTick = 0;

    void BeginCycle() {
        rawScanSeenComponents.clear();
        scheduledRawComponents.clear();
        scanMissHotReadComponents.clear();
        scanMissHotReadSucceededComponents.clear();
        previousEntityByAddress.clear();
        previousEntityByRosterKey.clear();
        needsReconciliation.clear();
    }

    void ResetForContext() {
        BeginCycle();
        discoveryAttemptTicks.clear();
        consecutiveSkippedMaintenance = 0;
        lastAutoSensRefreshTick = 0;
    }
};

} // namespace OW::EntityMaintenance
