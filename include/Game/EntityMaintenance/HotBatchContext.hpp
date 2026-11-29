#pragma once

#include "Game/Entity.hpp"
#include "Game/EntityMaintenance/HotFieldReads.hpp"
#include "Memory/Memory.h"

#include <Windows.h>
#include <array>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace OW::EntityMaintenance {

struct HotFieldBatchItem {
    uint64_t componentParent = 0;
    uint64_t linkParent = 0;
    EntityHotFieldReads reads{};
    OW::Vector3 rotation{};
    OW::Vector3 viewDirection{};
    DWORD viewDirectionBytes = 0;
    DWORD rotationBytes = 0;
    bool rotationRequested = false;
    uint32_t observedMatchId = 0;
    DWORD matchIdBytes = 0;
    DWORD readStartedTick = 0;
    DWORD readCompletedTick = 0;
    DWORD skeletonReadStartedTick = 0;
    DWORD hotFieldsReadStartedTick = 0;
    DWORD hotFieldsReadCompletedTick = 0;
    std::array<OW::Skeleton::PoseRange, 19> boneRanges{};
    std::array<uint8_t, 19 * 0x60> boneData{};
    std::array<bool, 18> boneRequested{};
    size_t boneRangeCount = 0;
    bool botChestRequested = false;
    bool skeletonPrepared = false;
    uint64_t skeletonRevision = 0;
    uint64_t rotationLeaf = 0;
    OW::Skeleton::LayoutGuard skeletonBefore{};
    OW::Skeleton::LayoutGuard skeletonAfter{};
    std::vector<int> guardedBoneIndices;
    OW::Skeleton::PointerGuard rotationGuard{};
    std::vector<uint8_t> shapeBoneData;
    DWORD shapeBoneBytes = 0;
    OW::NativeHitboxes::Capture nativeHitboxes{};
    OW::NativeHitboxes::PosePlan geometryPoses{};
    bool sharedGeometryPoses = false;
    struct ExtraRead {
        DWORD* bytes;
        size_t expected;
        bool prepared;
    };
    std::vector<ExtraRead> extraReads;
    OW::EntityBodyObservation bodyObservation{};
    bool prepared = false;
    bool applied = false;
    uint64_t sampleTimeUs = 0;

    void Reset() {
        // All scatter handles were executed before reuse. Keep allocation
        // capacity; every completion counter and authority field resets.
        auto shapeBuffer = std::move(shapeBoneData);
        auto capture = std::move(nativeHitboxes);
        auto plan = std::move(geometryPoses);
        auto metrics = std::move(extraReads);
        auto guardedIndices = std::move(guardedBoneIndices);
        *this = {};
        shapeBoneData = std::move(shapeBuffer);
        shapeBoneData.clear();
        nativeHitboxes = std::move(capture);
        nativeHitboxes.Reset({});
        geometryPoses = std::move(plan);
        geometryPoses.Clear();
        extraReads = std::move(metrics);
        extraReads.clear();
        guardedBoneIndices = std::move(guardedIndices);
        guardedBoneIndices.clear();
    }

    bool RotationRead() const {
        return rotationRequested &&
            rotationBytes == sizeof(OW::Vector3) &&
            std::isfinite(rotation.X) &&
            std::isfinite(rotation.Y) &&
            std::isfinite(rotation.Z);
    }

    bool RotationGuarded() const {
        return rotationGuard.Matches(rotationLeaf);
    }
};

struct ScatterOwner {
    VMMDLL_SCATTER_HANDLE value = mem.CreateScatterHandle();
    ScatterOwner() = default;
    ScatterOwner(const ScatterOwner&) = delete;
    ScatterOwner& operator=(const ScatterOwner&) = delete;
    ~ScatterOwner() {
        if (value)
            mem.CloseScatterHandle(value);
    }
};

struct NativeHitboxLogSignature {
    uint64_t modelBase = 0;
    uint64_t hitboxSet = 0;
    uint32_t sphereCount = 0;
    uint32_t capsuleCount = 0;
    size_t shapeCount = 0;
    bool operator==(const NativeHitboxLogSignature&) const = default;
};

// Explicit typed hot-batch acquisition context owning reusable scatter handles,
// per-cycle batch storage, page accounting, sample counters, and log dedup state.
template <typename RosterEntryT>
struct HotBatchContext {
    ScatterOwner hotScatterOwner{};
    ScatterOwner hotGuardScatterOwner{};
    std::vector<HotFieldBatchItem> storage{};
    std::unordered_map<uint64_t, size_t> index{};
    std::unordered_map<uint64_t, uint64_t> successfulSamples{};
    std::unordered_map<uint64_t, NativeHitboxLogSignature> nativeHitboxLogSignatures{};
    std::unordered_set<uint64_t> hotScatterPages{};
    std::unordered_set<uint64_t> guardScatterPages{};
    std::unordered_map<uint64_t, RosterEntryT*> rosterByAddress{};

    VMMDLL_SCATTER_HANDLE HotScatter() const noexcept { return hotScatterOwner.value; }
    VMMDLL_SCATTER_HANDLE GuardScatter() const noexcept { return hotGuardScatterOwner.value; }

    void ClearLogSignatures() { nativeHitboxLogSignatures.clear(); }

    void ResetForContext() {
        index.clear();
        successfulSamples.clear();
        nativeHitboxLogSignatures.clear();
        hotScatterPages.clear();
        guardScatterPages.clear();
        rosterByAddress.clear();
    }
};

} // namespace OW::EntityMaintenance
