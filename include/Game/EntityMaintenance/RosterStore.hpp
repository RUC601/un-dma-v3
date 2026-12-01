#pragma once

#include "Game/Entity.hpp"
#include "Game/EntityRosterPolicy.hpp"

#include <Windows.h>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace OW::EntityMaintenance {

struct HealthLayoutBackoffKey {
    uint64_t componentParent = 0;
    uint32_t matchId = 0;
    uint64_t connectionEpoch = 0;
    uint64_t sceneGeneration = 0;
    bool operator==(const HealthLayoutBackoffKey&) const = default;
};

struct HealthLayoutBackoffKeyHash {
    size_t operator()(const HealthLayoutBackoffKey& key) const noexcept {
        uint64_t h = key.componentParent;
        h ^= static_cast<uint64_t>(key.matchId) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h ^= key.connectionEpoch + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h ^= key.sceneGeneration + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        return static_cast<size_t>(h ^ (h >> 32));
    }
};

struct HealthLayoutBackoffState {
    uint32_t streak = 0;
    DWORD backoffUntilTick = 0;
    bool quarantined = false;
};

// Persists health layout_fail streak/backoff/quarantine across componentBaseCache erasures
// and rebuilds, isolated by (ComponentParent, matchId, connectionEpoch, sceneGeneration).
class HealthLayoutBackoffStore {
public:
    static constexpr size_t kMaxEntries = 512;

    HealthLayoutBackoffStore() { map_.reserve(64); }

    void Clear() { map_.clear(); }
    size_t Size() const noexcept { return map_.size(); }

    template <typename CacheT>
    bool IsBackedOff(const CacheT& cache,
                     uint64_t parent,
                     uint32_t matchId,
                     uint64_t epoch,
                     uint64_t scene,
                     DWORD nowTick) const {
        if (cache.healthLayoutFailStreak >= 2 &&
            cache.healthLayoutBackoffUntilTick != 0 &&
            static_cast<int32_t>(nowTick - cache.healthLayoutBackoffUntilTick) < 0) {
            return true;
        }
        const auto it = map_.find({ parent, matchId, epoch, scene });
        return it != map_.end() &&
            it->second.streak >= 2 &&
            it->second.backoffUntilTick != 0 &&
            static_cast<int32_t>(nowTick - it->second.backoffUntilTick) < 0;
    }

    template <typename CacheT>
    void ClearForActor(CacheT& cache,
                       uint64_t parent,
                       uint32_t matchId,
                       uint64_t epoch,
                       uint64_t scene) {
        cache.healthLayoutFailStreak = 0;
        cache.healthLayoutBackoffUntilTick = 0;
        cache.healthLayoutQuarantined = false;
        map_.erase({ parent, matchId, epoch, scene });
    }

    template <typename CacheT>
    uint32_t RecordFailure(CacheT& cache,
                           uint64_t parent,
                           uint32_t matchId,
                           uint64_t epoch,
                           uint64_t scene,
                           DWORD nowTick) {
        if (map_.size() > kMaxEntries)
            map_.clear();
        auto& state = map_[{ parent, matchId, epoch, scene }];
        state.streak = (std::max)(state.streak, cache.healthLayoutFailStreak) + 1;
        if (state.streak >= 2) {
            const uint32_t shift = (std::min<uint32_t>)(state.streak - 2, 3u);
            const DWORD backoffMs = 250u << shift; // 250ms, 500ms, 1000ms, 2000ms
            state.backoffUntilTick = nowTick + backoffMs;
            if (state.streak >= 4)
                state.quarantined = true;
        }
        cache.healthLayoutFailStreak = state.streak;
        cache.healthLayoutBackoffUntilTick = state.backoffUntilTick;
        cache.healthLayoutQuarantined = state.quarantined;
        return state.streak;
    }

    template <typename EntryT>
    static void InvalidateBackedOffActorHealth(EntryT& entry) {
        entry.healthValid = false;
        entry.alive = false;
        entry.playerHealth = 0.0f;
        if (entry.entity.address) {
            if (entry.entity.body_valid) {
                OW::RevokeEntityBodyObservation(
                    entry.entity.address,
                    entry.entity.actor_generation,
                    entry.entity.body_authority_revision);
            }
            entry.entity.body_valid = false;
            entry.entity.Alive = false;
            entry.entity.PlayerHealth = 0.0f;
            entry.entity.health_sample_tick_ms = 0;
        }
    }

private:
    std::unordered_map<HealthLayoutBackoffKey, HealthLayoutBackoffState, HealthLayoutBackoffKeyHash> map_{};
};

struct RetiredActorRecord {
    uint32_t matchId = 0;
    uint64_t link = 0;
    bool absent = false;
    uint64_t absenceRevision = 0;
    uint64_t replacedByAddress = 0;
    uint64_t rosterKey = 0;
};

enum class RosterKeyKind : uint8_t {
    Unknown = 0,
    Match,
    Link,
    Component,
    Participant,
};

struct RosterKeyPolicy {
    static constexpr uint64_t kMatchPrefix = 0x1000000000000000ull;
    static constexpr uint64_t kLinkPrefix = 0x2000000000000000ull;
    static constexpr uint64_t kComponentPrefix = 0x3000000000000000ull;
    static constexpr uint64_t kParticipantPrefix = OW::EntityRosterPolicy::kParticipantRosterPrefix;

    static constexpr uint64_t MakeKey(uint32_t matchId, uint64_t linkParent, uint64_t componentParent) noexcept {
        if (matchId != 0)
            return kMatchPrefix | static_cast<uint64_t>(matchId);
        if (linkParent != 0)
            return kLinkPrefix ^ linkParent;
        return kComponentPrefix ^ componentParent;
    }

    static constexpr RosterKeyKind Classify(uint64_t rosterKey) noexcept {
        constexpr uint64_t kPrefixMask = 0xF000000000000000ull;
        switch (rosterKey & kPrefixMask) {
        case kMatchPrefix: return RosterKeyKind::Match;
        case kLinkPrefix: return RosterKeyKind::Link;
        case kComponentPrefix: return RosterKeyKind::Component;
        case kParticipantPrefix: return RosterKeyKind::Participant;
        default: return RosterKeyKind::Unknown;
        }
    }
};

// Explicit typed roster store owning retired actors, membership sets, and monotonic sequences.
// Parameterized by EntryT so both EntityReader and offline self-test harnesses share one contract.
template <typename EntryT>
struct RosterStore {
    std::unordered_map<uint64_t, std::shared_ptr<EntryT>> seats{};
    std::unordered_map<uint64_t, RetiredActorRecord> retiredActors{};
    std::unordered_set<uint64_t> latestCompleteActorMembers{};
    bool completeActorMembershipKnown = false;
    bool missingTransitionNeedsScan = false;
    uint64_t actorGenerationSequence = 0;
    uint64_t entityPublishSequence = 0;

    RosterStore() { seats.reserve(128); }

    void ResetForContext() {
        seats.clear();
        retiredActors.clear();
        latestCompleteActorMembers.clear();
        completeActorMembershipKnown = false;
        missingTransitionNeedsScan = false;
    }
};

} // namespace OW::EntityMaintenance
