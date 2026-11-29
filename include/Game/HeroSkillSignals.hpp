#pragma once
#include "Game/SkillRead.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace OW::HeroSkillSignals {
// Source-backed candidates, not a claim of current-client semantic validation.
// GOSU's scalar IDs/layout; the newer UC raw-list root is +0x1928.
// See Scenario reports/skills-audit-20261115/research-states.md.
inline constexpr uint64_t kScalarListOffset = 0x1928;
struct Sample {
    int lucioSong = -1; // 0 speed, 1 healing, -1 unknown
    uint32_t mercyTargetId = 0;
    bool mercyBeamConnected = false;
    bool mercyBeamKnown = false;
    float sojournRailCharge = -1.0f; // rail charge points / 100 (supports 0..1.5+ with Overclock 150 cap), -1 unknown
    float sojournRailMaxCharge = 100.0f; // 100 normal, 150 with Overclock minor perk active
    bool sojournRailChargeKnown = false;
    uint32_t sojournRailChargeTick = 0;
    // Unified local weapon charge (Hanzo 0xC9, Widowmaker 0xA1, Sojourn 0xF6/0xC9) + local ammo.
    float weaponCharge = -1.0f;       // fraction: 0..1 (Hanzo/Widow) or 0..1.5 (Sojourn Overclock), -1 unknown
    float weaponChargeMax = 100.0f;   // 100 normal, 150 Sojourn Overclock
    bool weaponChargeKnown = false;
    uint32_t weaponChargeTick = 0;
    int localAmmo = -1;               // -1 unknown or infinite-ammo hero
    bool localAmmoKnown = false;
    uint32_t localAmmoTick = 0;
    bool reloading = false;
    bool reloadingKnown = false;
    uint32_t reloadingTick = 0;
    uint32_t sampledTick = 0;
    bool dvaMechKnown = false;
    bool dvaInMech = false;
    uint32_t dvaMechTick = 0;
};

// Pure F1106 13A170 bounded incremental weapon charge cache for {0xC9 (Hanzo/Sojourn), 0xA1 (Widow), 0xF6 (Sojourn abs)}.
// Scans SkillBase+0x1928 and fallback *(SkillBase+0xC0)+{0x2238,0x1858} in small 4 KB chunks (<= 64 entries/tick)
// so hot acquisition never stalls, then polls only the resolved float node on every tick.
struct WeaponChargeCache {
    static constexpr size_t kChunkEntries = 32;      // 32 * 0x80 = 4 KB per DMA read
    static constexpr size_t kEntriesPerTick = 64;    // max 2 chunks (8 KB) per discovery tick
    static constexpr size_t kMaxScanEntries = 512;
    static constexpr uint32_t kExhaustedRetryMs = 5000u;
    static constexpr uint32_t kContainerVerifyIntervalMs = 250u;

    uint64_t skillBase = 0;
    uint64_t heroId = 0;
    struct BoundSlot {
        uint64_t containerPtrAddr = 0;
        uint64_t container = 0;
        SkillRead::Header header{};
        uint64_t nodeAddr = 0;
        uint16_t scalarId = 0;
        uint32_t lastVerifyTick = 0;
        bool bound = false;
    };
    std::array<BoundSlot, 3> slots{}; // 0: 0xC9, 1: 0xA1, 2: 0xF6
    std::array<uint64_t, 3> rootPtrAddrs{};
    std::array<uint64_t, 3> seenContainers{};
    size_t rootCount = 0;
    size_t seenCount = 0;
    size_t activeRootIndex = 0;
    uint64_t activeContainer = 0;
    SkillRead::Header activeHeader{};
    size_t activeScanOffset = 0;
    bool rootsPrepared = false;
    bool scanExhausted = false;
    uint32_t exhaustedTick = 0;
    void Reset() { *this = {}; }
};

// Roster-local discovery cache. A large table is discovered in bounded pieces;
// after discovery only the requested entries are sampled. No cached value is
// published after a failed read or a changed list identity.
struct ScalarCache {
    static constexpr size_t kCapacity = 4;
    static constexpr size_t kEntriesPerDiscovery = 128;
    uint64_t skillBase = 0, container = 0;
    SkillRead::Header header{};
    std::array<uint16_t,kCapacity> ids{};
    std::array<uint64_t,kCapacity> nodes{};
    size_t count = 0, scanned = 0;
    bool complete = false;
    void Reset() { *this = {}; }
};

template<size_t N, class Reader>
bool ReadCachedScalars(uint64_t skillBase,const std::array<uint16_t,N>& ids,
                       std::array<float,N>& values,Reader&& read,ScalarCache& cache) {
    static_assert(N <= ScalarCache::kCapacity);
    const auto fail = [&]() { cache.Reset(); return false; };
    if (!SkillRead::UserRange(skillBase,kScalarListOffset+sizeof(uint64_t))) return fail();
    for (size_t i=0;i<N;++i) {
        if (!ids[i]) return fail();
        for (size_t j=0;j<i;++j) if (ids[i]==ids[j]) return fail();
    }
    uint64_t container=0;
    SkillRead::Header header{};
    if (!read(skillBase+kScalarListOffset,&container,sizeof(container)) ||
        !SkillRead::UserRange(container,0x20) ||
        !read(container+0x10,&header,sizeof(header)) || !header.count || header.count>4096 ||
        !SkillRead::UserRange(header.entries,size_t(header.count)*0x80)) return fail();
    bool sameRequest=cache.skillBase==skillBase && cache.count==N;
    for (size_t i=0;i<N && sameRequest;++i) sameRequest=cache.ids[i]==ids[i];
    if (!sameRequest) {
        cache.Reset(); cache.skillBase=skillBase; cache.container=container;
        cache.header=header; cache.count=N;
        for (size_t i=0;i<N;++i) cache.ids[i]=ids[i];
    } else if (cache.container!=container || cache.header.entries!=header.entries ||
               cache.header.count!=header.count) return fail();
    const auto stable = [&]() {
        uint64_t currentContainer=0;
        SkillRead::Header current{};
        return read(skillBase+kScalarListOffset,&currentContainer,sizeof(currentContainer)) &&
            currentContainer==container && read(container+0x10,&current,sizeof(current)) &&
            current.entries==header.entries && current.count==header.count;
    };
    if (!cache.complete) {
        std::array<unsigned char,32*0x80> chunk{};
        const size_t limit=(std::min)(size_t(header.count),cache.scanned+ScalarCache::kEntriesPerDiscovery);
        while (cache.scanned<limit) {
            const size_t count=(std::min)(limit-cache.scanned,size_t(32));
            if (!read(header.entries+cache.scanned*0x80,chunk.data(),count*0x80)) return fail();
            for (size_t i=0;i<count;++i) {
                uint16_t id=0;
                std::memcpy(&id,chunk.data()+i*0x80,sizeof(id));
                for (size_t j=0;j<N;++j) if (id==ids[j]) {
                    if (cache.nodes[j]) return fail();
                    cache.nodes[j]=header.entries+(cache.scanned+i)*0x80;
                }
            }
            cache.scanned+=count;
        }
        if (!stable()) return fail();
        if (cache.scanned<header.count) return false;
        for (size_t i=0;i<N;++i) if (!cache.nodes[i]) return fail();
        cache.complete=true;
    }
    std::array<float,N> found{};
    for (size_t i=0;i<N;++i) {
        // ID and value are read together, so a recycled entry cannot inherit an ID.
        std::array<unsigned char,0x34> node{};
        if (!read(cache.nodes[i],node.data(),node.size())) return fail();
        uint16_t id=0;
        std::memcpy(&id,node.data(),sizeof(id));
        std::memcpy(&found[i],node.data()+0x30,sizeof(float));
        if (id!=ids[i] || !std::isfinite(found[i])) return fail();
    }
    if (!stable()) return fail();
    values=found;
    return true;
}

// A toggle is sent once and waits for an observed state change. Repeated old
// samples or a missing acknowledgement must not toggle back and forth.
struct SongSwitch {
    int desired = -1, requestedFrom = -1;
    uint32_t conditionSince = 0, requestedTick = 0;
    bool waiting = false;
    void Reset() { *this = {}; }
    bool Ready(int current, int target, uint32_t sample, uint32_t now, uint32_t returnDelay = 800) {
        if ((current != 0 && current != 1) || (target != 0 && target != 1) ||
            !sample || uint32_t(now-sample)>250) { desired=-1; conditionSince=0; return false; }
        if (waiting) {
            if (int32_t(sample-requestedTick)>0 && current != requestedFrom) waiting=false;
            else return false;
        }
        if (desired != target) { desired=target; conditionSince=now; }
        return current != target && (target==1 || uint32_t(now-conditionSince)>=returnDelay);
    }
    void Submitted(int current,uint32_t now) { requestedFrom=current; requestedTick=now; waiting=true; }
};

// This flat 0x80-stride scalar list is distinct from the StateScript bucket table.
// Read all requested values together and reject ambiguous, partial or changing lists.
template<size_t N, class Reader>
bool ReadScalars(uint64_t skillBase, const std::array<uint16_t, N>& ids,
                 std::array<float, N>& values, Reader&& read, ScalarCache* cache = nullptr) {
    if (cache) return ReadCachedScalars(skillBase,ids,values,read,*cache);
    if (!SkillRead::UserRange(skillBase, kScalarListOffset + sizeof(uint64_t))) return false;
    uint64_t container = 0;
    if (!read(skillBase + kScalarListOffset, &container, sizeof(container)) ||
        !SkillRead::UserRange(container, 0x20)) return false;
    SkillRead::Header header{};
    if (!read(container + 0x10, &header, sizeof(header)) || !header.count || header.count > 4096 ||
        !SkillRead::UserRange(header.entries, size_t(header.count) * 0x80)) return false;
    std::array<float, N> found{};
    std::array<bool, N> present{};
    std::array<unsigned char, 32 * 0x80> chunk{};
    for (size_t offset = 0; offset < header.count;) {
        const size_t count = (std::min)(size_t(header.count) - offset, size_t(32));
        if (!read(header.entries + offset * 0x80, chunk.data(), count * 0x80)) return false;
        for (size_t i = 0; i < count; ++i) {
            uint16_t id = 0;
            std::memcpy(&id, chunk.data() + i * 0x80, sizeof(id));
            for (size_t j = 0; j < N; ++j) {
                if (!ids[j] || id != ids[j]) continue;
                if (present[j]) return false;
                std::memcpy(&found[j], chunk.data() + i * 0x80 + 0x30, sizeof(float));
                if (!std::isfinite(found[j])) return false;
                present[j] = true;
            }
        }
        offset += count;
    }
    uint64_t currentContainer = 0;
    SkillRead::Header current{};
    if (!read(skillBase + kScalarListOffset, &currentContainer, sizeof(currentContainer)) ||
        currentContainer != container || !read(container + 0x10, &current, sizeof(current)) ||
        current.entries != header.entries || current.count != header.count) return false;
    for (const bool exists : present) if (!exists) return false;
    values = found;
    return true;
}

template<class Reader>
int ReadLucioSong(uint64_t skillBase, Reader&& read, ScalarCache* cache = nullptr) {
    std::array<float, 1> values{};
    if (!ReadScalars(skillBase, std::array<uint16_t, 1>{0x3D9}, values, read, cache)) return -1;
    if (values[0] == 0.0f) return 0;
    if (values[0] == 1.0f) return 1;
    if (cache) cache->Reset();
    return -1;
}

// Live-verified on CN 155284N (2026-11-29):
// - Scalar 0xC9 is normalized against current cap (0..1 normally, briefly up to ~1.5 when 150 cap decays to 100).
// - Scalar 0xF6 tracks absolute charge / 100 (0..1.5 directly during Overclock 150 cap).
template<class Reader>
bool ReadSojournRailCharge(uint64_t skillBase, float& fraction, Reader&& read,
                           ScalarCache* cache = nullptr) {
    fraction = -1.0f;
    std::array<float, 1> values{};
    if (!ReadScalars(skillBase, std::array<uint16_t, 1>{0xC9}, values, read, cache))
        return false;
    if (!std::isfinite(values[0]) || values[0] < 0.0f || values[0] > 2.0f)
        return false;
    fraction = values[0];
    return true;
}

template<class Reader>
inline bool TryReadBoundChargeSlot(WeaponChargeCache::BoundSlot& slot, float& outValue, Reader&& read,
                                   uint32_t nowTick = 0) {
    if (!slot.bound || !slot.nodeAddr || !slot.containerPtrAddr)
        return false;
    const bool needsContainerVerify =
        nowTick == 0 || slot.lastVerifyTick == 0 ||
        static_cast<uint32_t>(nowTick - slot.lastVerifyTick) >= WeaponChargeCache::kContainerVerifyIntervalMs;
    if (needsContainerVerify) {
        uint64_t currentContainer = 0;
        SkillRead::Header currentHeader{};
        if (!read(slot.containerPtrAddr, &currentContainer, sizeof(currentContainer)) ||
            currentContainer != slot.container ||
            !read(slot.container + 0x10, &currentHeader, sizeof(currentHeader)) ||
            currentHeader.entries != slot.header.entries ||
            currentHeader.count != slot.header.count) {
            return false;
        }
        slot.lastVerifyTick = nowTick;
    }
    std::array<uint8_t, 0x34> node{};
    if (!read(slot.nodeAddr, node.data(), node.size()))
        return false;
    uint16_t observedId = 0;
    float value = -1.0f;
    std::memcpy(&observedId, node.data(), sizeof(observedId));
    std::memcpy(&value, node.data() + 0x30, sizeof(value));
    if (observedId != slot.scalarId || !std::isfinite(value) || value < 0.0f || value > 2.0f)
        return false;
    outValue = value;
    return true;
}

inline bool WeaponChargeHeroNeedsSlot(uint64_t heroId, size_t slotIdx) {
    if (heroId == 0x02E00000000001ECULL) // Sojourn: 0xF6 (slot 2) or 0xC9 (slot 0)
        return slotIdx == 2 || slotIdx == 0;
    if (heroId == 0x02E000000000000AULL) // Widowmaker: 0xA1 (slot 1)
        return slotIdx == 1;
    if (heroId == 0x02E0000000000005ULL) // Hanzo: 0xC9 (slot 0)
        return slotIdx == 0;
    return false;
}

inline bool WeaponChargeHeroHasBoundSlot(uint64_t heroId, const WeaponChargeCache& cache) {
    if (heroId == 0x02E00000000001ECULL)
        return cache.slots[2].bound || cache.slots[0].bound;
    if (heroId == 0x02E000000000000AULL)
        return cache.slots[1].bound;
    if (heroId == 0x02E0000000000005ULL)
        return cache.slots[0].bound;
    return false;
}

template<class Reader>
inline void StepDiscoverWeaponChargeSlots(uint64_t heroId, uint64_t skillBase, uint32_t nowTick,
                                          WeaponChargeCache& cache, Reader&& read) {
    if (!SkillRead::UserRange(skillBase, kScalarListOffset + sizeof(uint64_t))) {
        cache.scanExhausted = true;
        cache.exhaustedTick = nowTick;
        return;
    }

    if (!cache.rootsPrepared) {
        cache.rootCount = 0;
        cache.seenCount = 0;
        cache.activeRootIndex = 0;
        cache.activeContainer = 0;
        cache.activeHeader = {};
        cache.activeScanOffset = 0;
        cache.rootPtrAddrs[cache.rootCount++] = skillBase + kScalarListOffset;

        uint64_t entityData = 0;
        if (SkillRead::UserRange(skillBase + 0xC0, sizeof(entityData)) &&
            read(skillBase + 0xC0, &entityData, sizeof(entityData)) &&
            SkillRead::UserRange(entityData, 0x2240)) {
            cache.rootPtrAddrs[cache.rootCount++] = entityData + 0x2238;
            cache.rootPtrAddrs[cache.rootCount++] = entityData + 0x1858;
        }
        cache.rootsPrepared = true;
    }

    constexpr std::array<uint16_t, 3> kWantedIds{ 0xC9, 0xA1, 0xF6 };
    std::array<uint8_t, WeaponChargeCache::kChunkEntries * 0x80> chunk{};
    size_t entriesBudget = WeaponChargeCache::kEntriesPerTick;

    while (cache.activeRootIndex < cache.rootCount && entriesBudget > 0) {
        const uint64_t ptrAddr = cache.rootPtrAddrs[cache.activeRootIndex];
        if (cache.activeContainer == 0) {
            uint64_t container = 0;
            if (!read(ptrAddr, &container, sizeof(container)) || !SkillRead::UserRange(container, 0x20)) {
                ++cache.activeRootIndex;
                continue;
            }
            bool duplicate = false;
            for (size_t s = 0; s < cache.seenCount; ++s) {
                if (cache.seenContainers[s] == container) { duplicate = true; break; }
            }
            if (duplicate) {
                ++cache.activeRootIndex;
                continue;
            }
            if (cache.seenCount < cache.seenContainers.size())
                cache.seenContainers[cache.seenCount++] = container;

            SkillRead::Header header{};
            if (!read(container + 0x10, &header, sizeof(header)) ||
                header.count == 0 || header.count > 4096) {
                ++cache.activeRootIndex;
                continue;
            }
            const size_t scanLimit = (std::min)(static_cast<size_t>(header.count), WeaponChargeCache::kMaxScanEntries);
            if (!SkillRead::UserRange(header.entries, scanLimit * 0x80)) {
                ++cache.activeRootIndex;
                continue;
            }
            cache.activeContainer = container;
            cache.activeHeader = header;
            cache.activeScanOffset = 0;
        }

        const size_t scanLimit = (std::min)(static_cast<size_t>(cache.activeHeader.count), WeaponChargeCache::kMaxScanEntries);
        while (cache.activeScanOffset < scanLimit && entriesBudget > 0) {
            const size_t remaining = scanLimit - cache.activeScanOffset;
            const size_t batch = (std::min)({ remaining, WeaponChargeCache::kChunkEntries, entriesBudget });
            if (!read(cache.activeHeader.entries + cache.activeScanOffset * 0x80, chunk.data(), batch * 0x80)) {
                // Skip unreadable remainder of this container without stalling.
                cache.activeScanOffset = scanLimit;
                break;
            }
            for (size_t i = 0; i < batch; ++i) {
                uint16_t id = 0;
                std::memcpy(&id, chunk.data() + i * 0x80, sizeof(id));
                for (size_t j = 0; j < kWantedIds.size(); ++j) {
                    if (!WeaponChargeHeroNeedsSlot(heroId, j) || cache.slots[j].bound || id != kWantedIds[j])
                        continue;
                    cache.slots[j].containerPtrAddr = ptrAddr;
                    cache.slots[j].container = cache.activeContainer;
                    cache.slots[j].header = cache.activeHeader;
                    cache.slots[j].nodeAddr = cache.activeHeader.entries + (cache.activeScanOffset + i) * 0x80;
                    cache.slots[j].scalarId = id;
                    cache.slots[j].lastVerifyTick = nowTick;
                    cache.slots[j].bound = true;
                }
            }
            cache.activeScanOffset += batch;
            entriesBudget -= batch;
            if (WeaponChargeHeroHasBoundSlot(heroId, cache)) {
                // For Sojourn, keep scanning only if we only bound 0xC9 and still want 0xF6;
                // for Hanzo/Widow, stop immediately once bound.
                if (heroId != 0x02E00000000001ECULL || cache.slots[2].bound)
                    return;
            }
        }

        if (cache.activeScanOffset >= scanLimit) {
            cache.activeContainer = 0;
            cache.activeHeader = {};
            cache.activeScanOffset = 0;
            ++cache.activeRootIndex;
        }
    }

    if (cache.activeRootIndex >= cache.rootCount && !WeaponChargeHeroHasBoundSlot(heroId, cache)) {
        cache.scanExhausted = true;
        cache.exhaustedTick = nowTick;
    }
}

// Fast bounded Pure-backed reader for local Hanzo (0xC9), Widowmaker (0xA1), Sojourn (0xF6 / 0xC9).
template<class Reader>
inline bool ReadLocalWeaponCharge(uint64_t heroId, uint64_t skillBase, uint32_t nowTick,
                                  WeaponChargeCache& cache, float& outFraction, Reader&& read) {
    outFraction = -1.0f;
    if (!SkillRead::UserRange(skillBase, kScalarListOffset + sizeof(uint64_t)))
        return false;

    const bool identityChanged = cache.skillBase != skillBase || cache.heroId != heroId;
    if (identityChanged) {
        cache.Reset();
        cache.skillBase = skillBase;
        cache.heroId = heroId;
    }

    auto tryHeroRead = [&]() -> bool {
        if (heroId == 0x02E00000000001ECULL) { // Sojourn: prefer 0xF6 (0..1.5), fallback 0xC9
            if (cache.slots[2].bound && TryReadBoundChargeSlot(cache.slots[2], outFraction, read, nowTick))
                return true;
            if (cache.slots[0].bound && TryReadBoundChargeSlot(cache.slots[0], outFraction, read, nowTick))
                return true;
            return false;
        }
        if (heroId == 0x02E000000000000AULL) { // Widowmaker: 0xA1
            return cache.slots[1].bound && TryReadBoundChargeSlot(cache.slots[1], outFraction, read, nowTick);
        }
        if (heroId == 0x02E0000000000005ULL) { // Hanzo: 0xC9
            return cache.slots[0].bound && TryReadBoundChargeSlot(cache.slots[0], outFraction, read, nowTick);
        }
        return false;
    };

    if (tryHeroRead())
        return true;

    // If a previously bound slot invalidated (container reallocated), reset and rediscover incrementally.
    if (WeaponChargeHeroHasBoundSlot(heroId, cache)) {
        cache.Reset();
        cache.skillBase = skillBase;
        cache.heroId = heroId;
    }

    if (cache.scanExhausted) {
        if (static_cast<uint32_t>(nowTick - cache.exhaustedTick) < WeaponChargeCache::kExhaustedRetryMs)
            return false;
        cache.Reset();
        cache.skillBase = skillBase;
        cache.heroId = heroId;
    }

    StepDiscoverWeaponChargeSlots(heroId, skillBase, nowTick, cache, read);
    return tryHeroRead();
}

// Existing V2 GetHeroEngNames reads these same two LinkBase halfwords. They
// distinguish D.Va from Hana; this is a candidate state, not a health heuristic.
template<class Reader>
bool ReadDvaMech(uint64_t linkBase,bool& inMech,Reader&& read) {
    inMech=false;
    std::array<uint16_t,4> state{};
    if (!SkillRead::UserRange(linkBase,0xDC) || !read(linkBase+0xD4,state.data(),sizeof(state))) return false;
    inMech=state[0]!=state[2];
    return true;
}

template<class Reader>
Sample ReadMercyBeam(uint64_t skillBase, uint64_t targetState, Reader&& read, ScalarCache* cache = nullptr) {
    Sample result;
    const auto fail = [&]() { if (cache) cache->Reset(); return Sample{}; };
    if (!SkillRead::UserRange(targetState, 0x70)) return fail();
    // CN154905N retained raw bytes identify 0x217's current-value tag as 10 (entity
    // handle); +0x48 can be zero while +0x60 refers to a real connected target.
    std::array<uint32_t, 4> target{};
    if (!read(targetState + 0x60, target.data(), sizeof(target)) || target[3] != 10) return fail();
    std::array<float, 2> values{};
    // An incomplete bounded discovery is retained for the next sampling pass.
    if (!ReadScalars(skillBase, std::array<uint16_t, 2>{0xC7, 0x5E2}, values, read, cache)) return result;
    if ((values[0] != 0.0f && values[0] != 1.0f) ||
        (values[1] != 1.0f && values[1] != 2.0f)) return fail();
    std::array<uint32_t, 4> current{};
    if (!read(targetState + 0x60, current.data(), sizeof(current)) ||
        current[0] != target[0] || current[3] != target[3]) return fail();
    result.mercyBeamKnown = true;
    result.mercyBeamConnected = values[0] == 1.0f && values[1] == 1.0f && target[0] != 0;
    if (result.mercyBeamConnected) result.mercyTargetId = target[0];
    return result;
}
}
