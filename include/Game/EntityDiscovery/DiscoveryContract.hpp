#pragma once

#include "Game/EntityRosterPolicy.hpp"
#include "Game/HeroSkillSignals.hpp"
#include "Game/Offsets.hpp"
#include "Game/SkeletonSemantics.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace OW::EntityDiscovery {

enum class DiscoveredObjectKind : uint8_t {
    Unknown = 0,
    LinkedActor = 1,
    NoLinkActor = 2,
    WorldObject = 3,
};

inline const char* DiscoveredObjectKindName(DiscoveredObjectKind kind) noexcept {
    switch (kind) {
    case DiscoveredObjectKind::LinkedActor: return "linked_actor";
    case DiscoveredObjectKind::NoLinkActor: return "nolink_actor";
    case DiscoveredObjectKind::WorldObject: return "world_object";
    default: return "unknown";
    }
}

// Per-scan transaction token replacing global observed_topology_revision self-sabotage.
// An active scan tracks its own token; external/foreign mutations invalidate older
// tokens without letting the scan's own positive discoveries sabotage its completion.
struct ScanTransactionToken {
    uint64_t tokenId = 0;
    uint64_t startedForeignRevision = 0;
    uint64_t connectionEpoch = 0;
    uint64_t sceneGeneration = 0;
    uint64_t registryGeneration = 0;
    OW::offset::RuntimeProfile profile = OW::offset::RuntimeProfile::Cn;

    bool Valid() const noexcept { return tokenId != 0; }
    bool MatchesContext(uint64_t epoch, uint64_t scene, uint64_t regGen,
                        OW::offset::RuntimeProfile currentProfile) const noexcept {
        return tokenId != 0 &&
            connectionEpoch == epoch &&
            sceneGeneration == scene &&
            registryGeneration == regGen &&
            profile == currentProfile;
    }
};

// Immutable discovery delta handoff contract (RCU-published for lock-free hot reads).
struct DiscoveryDelta {
    uint64_t publishSeq = 0;
    ScanTransactionToken scanToken{};
    bool authoritativeComplete = false;
    bool bindingComplete = false;
    std::vector<std::pair<uint64_t, uint64_t>> pairs;
    std::vector<DiscoveredObjectKind> pairKinds;
    std::vector<OW::EntityRosterPolicy::Discovery> proofs;
    std::vector<uint64_t> worldObjectParents;
};

// Immutable per-actor component plan handoff contract.
// Carries per-actor monotonic commitSeq, ActiveProfile(), D.Va skeleton_form,
// and objectKind so stale or cross-profile/cross-form plans can never be reused.
struct ComponentPlan {
    uint64_t actorAddress = 0;
    uint64_t linkParent = 0;
    uint64_t commitSeq = 0;
    uint64_t connectionEpoch = 0;
    uint64_t sceneGeneration = 0;
    uint64_t registryGeneration = 0;
    OW::offset::RuntimeProfile profile = OW::offset::RuntimeProfile::Cn;
    OW::SkeletonSemantics::Form skeletonForm = OW::SkeletonSemantics::Form::Unknown;
    DiscoveredObjectKind objectKind = DiscoveredObjectKind::Unknown;
    uint32_t matchId = 0;
    uint64_t heroId = 0;
    uint64_t health = 0;
    uint64_t link = 0;
    uint64_t team = 0;
    uint64_t transform = 0;
    uint64_t velocity = 0;
    uint64_t hero = 0;
    uint64_t bone = 0;
    uint64_t rotation = 0;
    uint64_t skill = 0;
    uint64_t visibility = 0;
    uint64_t angle = 0;
    uint64_t enemyAngle = 0;
    uint64_t stat = 0;

    bool MatchesContext(uint64_t epoch,
                        uint64_t scene,
                        uint64_t regGen,
                        OW::offset::RuntimeProfile currentProfile,
                        OW::SkeletonSemantics::Form expectedForm,
                        DiscoveredObjectKind expectedKind) const noexcept {
        if (actorAddress == 0 || commitSeq == 0)
            return false;
        if (connectionEpoch != epoch || sceneGeneration != scene ||
            registryGeneration != regGen || profile != currentProfile)
            return false;
        if (expectedKind != DiscoveredObjectKind::Unknown && objectKind != expectedKind)
            return false;
        // D.Va mech/pilot isolation: once a form is established, a mismatched form cannot reuse the plan.
        if (expectedForm != OW::SkeletonSemantics::Form::Unknown &&
            skeletonForm != OW::SkeletonSemantics::Form::Unknown &&
            skeletonForm != expectedForm)
            return false;
        return true;
    }
};

// Immutable cold-maintenance actor metadata delta carrying full generational tickets
// so hot readers can merge cold metadata lock-free without races or cross-generation bleed.
struct ColdActorMetadataDelta {
    struct SampleTicks {
        uint32_t healthMs = 0;
        uint32_t skillMs = 0;
        uint32_t skeletonMs = 0;
        uint32_t identityMs = 0;
    };

    uint64_t actorAddress = 0;
    uint64_t linkParent = 0;
    uint64_t actor_generation = 0;
    uint64_t body_authority_revision = 0;
    uint64_t connection_epoch = 0;
    uint64_t scene_generation = 0;
    uint64_t registry_generation = 0;
    OW::offset::RuntimeProfile profile = OW::offset::RuntimeProfile::Cn;
    uint64_t commitSeq = 0;
    SampleTicks sampleTicks{};

    // Identity guard fields matching the actor generation at sample time.
    uint64_t heroId = 0;
    uint64_t skillBase = 0;
    uint32_t matchId = 0;
    uint64_t bodyAbsenceRevision = 0;

    // Monotonic per-field sample sequences (incremented only when that field was actually sampled).
    std::array<uint64_t, 2> skillSlotSeq{};
    bool skill1act = false;
    bool skill1Readable = false;
    uint32_t skill1TickMs = 0;
    bool skill2act = false;
    bool skill2Readable = false;
    uint32_t skill2TickMs = 0;

    uint64_t ultimateSeq = 0;
    float ultimate = 0.0f;
    bool ultimateValid = false;
    uint32_t ultimateTickMs = 0;

    uint64_t stealthSeq = 0;
    bool stealthKnown = false;
    bool stealthActive = false;
    uint32_t stealthSampleTickMs = 0;

    uint64_t identitySeq = 0;
    bool participantIdentityValid = false;
    uint64_t participantKey = 0;
    std::string participantLabel{};
    uint32_t identityTickMs = 0;

    uint64_t localSignalsSeq = 0;
    bool reloading = false;
    OW::HeroSkillSignals::Sample heroSkillSignals{};

    bool MatchesContext(uint64_t epoch,
                        uint64_t scene,
                        uint64_t regGen,
                        OW::offset::RuntimeProfile currentProfile,
                        uint64_t expectedActorGen = 0,
                        uint64_t expectedBodyAuthRev = 0) const noexcept {
        if (actorAddress == 0 || commitSeq == 0)
            return false;
        if (connection_epoch != epoch || scene_generation != scene ||
            registry_generation != regGen || profile != currentProfile)
            return false;
        if (expectedActorGen != 0 && actor_generation != expectedActorGen)
            return false;
        if (expectedBodyAuthRev != 0 && body_authority_revision != expectedBodyAuthRev)
            return false;
        return true;
    }
};

// Immutable RCU snapshot published atomically by SingleWriterHandoff.
// Uses structural sharing (shared_ptr<const Map>) so PublishDelta never deep-copies
// plans, metadata, or tombstone maps, and individual map updates only copy the mutated map.
struct HandoffSnapshot {
    using PlanMap = std::unordered_map<uint64_t, std::shared_ptr<const ComponentPlan>>;
    using MetadataMap = std::unordered_map<uint64_t, std::shared_ptr<const ColdActorMetadataDelta>>;
    using TombstoneMap = std::unordered_map<uint64_t, uint64_t>;

    uint64_t contextEpoch = 0;
    uint64_t contextScene = 0;
    uint64_t contextRegistry = 0;
    OW::offset::RuntimeProfile contextProfile = OW::offset::RuntimeProfile::Cn;
    std::shared_ptr<const DiscoveryDelta> latestDelta;
    std::shared_ptr<const PlanMap> plans = std::make_shared<const PlanMap>();
    std::shared_ptr<const MetadataMap> metadata = std::make_shared<const MetadataMap>();
    std::shared_ptr<const TombstoneMap> tombstoneSeqs = std::make_shared<const TombstoneMap>();
};

// Single-writer RCU immutable handoff store.
// Readers (`Snapshot`, `LatestDelta`, `FindPlan`, `FindMetadata`, `TombstoneSeq`,
// `PlanCount`, `MetadataCount`, `TombstoneCount`) execute lock-free via
// `std::atomic<std::shared_ptr>`. Writer mutations serialize on `writerMutex_`
// and swap a new immutable HandoffSnapshot with structural sharing.
class SingleWriterHandoff {
public:
    static constexpr size_t kMaxTombstones = 256;

    SingleWriterHandoff()
        : snapshot_(std::make_shared<const HandoffSnapshot>()) {}

    void ResetForContext(uint64_t epoch, uint64_t scene, uint64_t regGen,
                         OW::offset::RuntimeProfile profile) {
        std::lock_guard<std::mutex> lock(writerMutex_);
        if (contextEpoch_ == epoch && contextScene_ == scene &&
            contextRegistry_ == regGen && contextProfile_ == profile) {
            return;
        }
        contextEpoch_ = epoch;
        contextScene_ = scene;
        contextRegistry_ = regGen;
        contextProfile_ = profile;
        actorCommitSeq_.clear();
        actorCommitSeqGenerator_.clear();
        auto next = std::make_shared<HandoffSnapshot>();
        next->contextEpoch = epoch;
        next->contextScene = scene;
        next->contextRegistry = regGen;
        next->contextProfile = profile;
        snapshot_.store(std::move(next), std::memory_order_release);
    }

    bool PublishDelta(std::shared_ptr<const DiscoveryDelta> delta) {
        if (!delta || !delta->scanToken.Valid())
            return false;
        if (delta->pairKinds.size() != delta->pairs.size())
            return false;
        std::lock_guard<std::mutex> lock(writerMutex_);
        if (!delta->scanToken.MatchesContext(
                contextEpoch_, contextScene_, contextRegistry_, contextProfile_)) {
            return false;
        }
        const auto current = snapshot_.load(std::memory_order_relaxed);
        if (current && current->latestDelta && delta->publishSeq <= current->latestDelta->publishSeq)
            return false;
        // Structural sharing: copy only HandoffSnapshot header + shared_ptr handles (0 map copies).
        auto next = current
            ? std::make_shared<HandoffSnapshot>(*current)
            : std::make_shared<HandoffSnapshot>();
        next->contextEpoch = contextEpoch_;
        next->contextScene = contextScene_;
        next->contextRegistry = contextRegistry_;
        next->contextProfile = contextProfile_;
        next->latestDelta = std::move(delta);
        snapshot_.store(std::move(next), std::memory_order_release);
        return true;
    }

    std::shared_ptr<const HandoffSnapshot> Snapshot() const noexcept {
        return snapshot_.load(std::memory_order_acquire);
    }

    std::shared_ptr<const HandoffSnapshot> LoadSnapshot() const noexcept {
        return snapshot_.load(std::memory_order_acquire);
    }

    std::shared_ptr<const DiscoveryDelta> LatestDelta() const noexcept {
        const auto snap = snapshot_.load(std::memory_order_acquire);
        return snap ? snap->latestDelta : nullptr;
    }

    bool PublishPlan(std::shared_ptr<const ComponentPlan> plan) {
        if (!plan || plan->actorAddress == 0 || plan->commitSeq == 0)
            return false;
        std::lock_guard<std::mutex> lock(writerMutex_);
        if (plan->connectionEpoch != contextEpoch_ ||
            plan->sceneGeneration != contextScene_ ||
            plan->registryGeneration != contextRegistry_ ||
            plan->profile != contextProfile_) {
            return false;
        }
        const uint64_t previousSeq = actorCommitSeq_[plan->actorAddress];
        if (plan->commitSeq <= previousSeq)
            return false;
        actorCommitSeq_[plan->actorAddress] = plan->commitSeq;
        uint64_t& gen = actorCommitSeqGenerator_[plan->actorAddress];
        if (plan->commitSeq > gen)
            gen = plan->commitSeq;
        const auto current = snapshot_.load(std::memory_order_relaxed);
        auto next = current
            ? std::make_shared<HandoffSnapshot>(*current)
            : std::make_shared<HandoffSnapshot>();
        auto nextPlans = (current && current->plans)
            ? std::make_shared<HandoffSnapshot::PlanMap>(*current->plans)
            : std::make_shared<HandoffSnapshot::PlanMap>();
        (*nextPlans)[plan->actorAddress] = std::move(plan);
        next->plans = std::move(nextPlans);
        snapshot_.store(std::move(next), std::memory_order_release);
        return true;
    }

    bool PublishMetadata(std::shared_ptr<const ColdActorMetadataDelta> metadata) {
        if (!metadata || metadata->actorAddress == 0 || metadata->commitSeq == 0)
            return false;
        std::lock_guard<std::mutex> lock(writerMutex_);
        if (!metadata->MatchesContext(
                contextEpoch_, contextScene_, contextRegistry_, contextProfile_)) {
            return false;
        }
        const uint64_t previousSeq = actorCommitSeq_[metadata->actorAddress];
        if (metadata->commitSeq <= previousSeq)
            return false;
        actorCommitSeq_[metadata->actorAddress] = metadata->commitSeq;
        uint64_t& gen = actorCommitSeqGenerator_[metadata->actorAddress];
        if (metadata->commitSeq > gen)
            gen = metadata->commitSeq;
        const auto current = snapshot_.load(std::memory_order_relaxed);
        auto next = current
            ? std::make_shared<HandoffSnapshot>(*current)
            : std::make_shared<HandoffSnapshot>();
        auto nextMetadata = (current && current->metadata)
            ? std::make_shared<HandoffSnapshot::MetadataMap>(*current->metadata)
            : std::make_shared<HandoffSnapshot::MetadataMap>();
        (*nextMetadata)[metadata->actorAddress] = std::move(metadata);
        next->metadata = std::move(nextMetadata);
        snapshot_.store(std::move(next), std::memory_order_release);
        return true;
    }

    uint64_t NextActorCommitSeq(uint64_t actorAddress) {
        std::lock_guard<std::mutex> lock(writerMutex_);
        uint64_t& gen = actorCommitSeqGenerator_[actorAddress];
        const auto committedIt = actorCommitSeq_.find(actorAddress);
        const uint64_t committed = committedIt != actorCommitSeq_.end() ? committedIt->second : 0;
        gen = (std::max)(gen, committed) + 1;
        return gen;
    }

    std::shared_ptr<const ComponentPlan> FindPlan(
        uint64_t actorAddress,
        uint64_t epoch,
        uint64_t scene,
        uint64_t regGen,
        OW::offset::RuntimeProfile profile,
        OW::SkeletonSemantics::Form expectedForm = OW::SkeletonSemantics::Form::Unknown,
        DiscoveredObjectKind expectedKind = DiscoveredObjectKind::Unknown) const {
        const auto snap = snapshot_.load(std::memory_order_acquire);
        if (!snap || !snap->plans)
            return nullptr;
        const auto it = snap->plans->find(actorAddress);
        if (it == snap->plans->end() || !it->second)
            return nullptr;
        if (!it->second->MatchesContext(epoch, scene, regGen, profile, expectedForm, expectedKind))
            return nullptr;
        return it->second;
    }

    std::shared_ptr<const ColdActorMetadataDelta> FindMetadata(
        uint64_t actorAddress,
        uint64_t epoch,
        uint64_t scene,
        uint64_t regGen,
        OW::offset::RuntimeProfile profile,
        uint64_t expectedActorGen = 0,
        uint64_t expectedBodyAuthRev = 0) const {
        const auto snap = snapshot_.load(std::memory_order_acquire);
        if (!snap || !snap->metadata)
            return nullptr;
        const auto it = snap->metadata->find(actorAddress);
        if (it == snap->metadata->end() || !it->second)
            return nullptr;
        if (!it->second->MatchesContext(
                epoch, scene, regGen, profile, expectedActorGen, expectedBodyAuthRev))
            return nullptr;
        return it->second;
    }

    // Retracts actor plan & metadata with a monotonic tombstone sequence so late
    // commits with commitSeq <= tombstoneSeq cannot resurrect the retracted actor.
    // Tombstones are bounded to kMaxTombstones (pruning oldest by tombstone sequence).
    uint64_t RetractActor(uint64_t actorAddress, uint64_t tombstoneSeq = 0) {
        if (actorAddress == 0)
            return 0;
        std::lock_guard<std::mutex> lock(writerMutex_);
        uint64_t& gen = actorCommitSeqGenerator_[actorAddress];
        uint64_t& committed = actorCommitSeq_[actorAddress];
        const uint64_t floor = (std::max)(gen, committed);
        const uint64_t seq = tombstoneSeq != 0 ? tombstoneSeq : (floor + 1);
        if (seq > gen)
            gen = seq;
        if (seq > committed)
            committed = seq;
        const auto current = snapshot_.load(std::memory_order_relaxed);
        auto next = current
            ? std::make_shared<HandoffSnapshot>(*current)
            : std::make_shared<HandoffSnapshot>();
        if (current && current->plans && current->plans->contains(actorAddress)) {
            auto nextPlans = std::make_shared<HandoffSnapshot::PlanMap>(*current->plans);
            nextPlans->erase(actorAddress);
            next->plans = std::move(nextPlans);
        }
        if (current && current->metadata && current->metadata->contains(actorAddress)) {
            auto nextMetadata = std::make_shared<HandoffSnapshot::MetadataMap>(*current->metadata);
            nextMetadata->erase(actorAddress);
            next->metadata = std::move(nextMetadata);
        }
        auto nextTombstones = (current && current->tombstoneSeqs)
            ? std::make_shared<HandoffSnapshot::TombstoneMap>(*current->tombstoneSeqs)
            : std::make_shared<HandoffSnapshot::TombstoneMap>();
        (*nextTombstones)[actorAddress] = committed;
        while (nextTombstones->size() > kMaxTombstones) {
            auto oldest = nextTombstones->end();
            for (auto it = nextTombstones->begin(); it != nextTombstones->end(); ++it) {
                if (it->first == actorAddress)
                    continue;
                if (oldest == nextTombstones->end() || it->second < oldest->second)
                    oldest = it;
            }
            if (oldest == nextTombstones->end())
                break;
            nextTombstones->erase(oldest);
        }
        next->tombstoneSeqs = std::move(nextTombstones);
        snapshot_.store(std::move(next), std::memory_order_release);
        return committed;
    }

    uint64_t TombstoneSeq(uint64_t actorAddress) const {
        const auto snap = snapshot_.load(std::memory_order_acquire);
        if (!snap || !snap->tombstoneSeqs)
            return 0;
        const auto it = snap->tombstoneSeqs->find(actorAddress);
        return it != snap->tombstoneSeqs->end() ? it->second : 0;
    }

    size_t PlanCount() const noexcept {
        const auto snap = snapshot_.load(std::memory_order_acquire);
        return (snap && snap->plans) ? snap->plans->size() : 0;
    }

    size_t MetadataCount() const noexcept {
        const auto snap = snapshot_.load(std::memory_order_acquire);
        return (snap && snap->metadata) ? snap->metadata->size() : 0;
    }

    size_t TombstoneCount() const noexcept {
        const auto snap = snapshot_.load(std::memory_order_acquire);
        return (snap && snap->tombstoneSeqs) ? snap->tombstoneSeqs->size() : 0;
    }

private:
    mutable std::mutex writerMutex_;
    uint64_t contextEpoch_ = 0;
    uint64_t contextScene_ = 0;
    uint64_t contextRegistry_ = 0;
    OW::offset::RuntimeProfile contextProfile_ = OW::offset::RuntimeProfile::Cn;
    std::unordered_map<uint64_t, uint64_t> actorCommitSeq_;
    std::unordered_map<uint64_t, uint64_t> actorCommitSeqGenerator_;
    std::atomic<std::shared_ptr<const HandoffSnapshot>> snapshot_;
};

// Process-wide single-writer RCU handoff store shared between the dedicated
// cold discovery/maintenance writer (`entity_cold_thread`) and the 300 Hz hot reader.
inline SingleWriterHandoff& GlobalAcquisitionHandoff() {
    static SingleWriterHandoff instance;
    return instance;
}

} // namespace OW::EntityDiscovery
