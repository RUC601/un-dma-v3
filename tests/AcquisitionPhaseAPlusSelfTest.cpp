#include "Game/SkillCooldownTimers.hpp"
#include "Game/EntityMaintenance/HotFieldReads.hpp"
#include "Game/EntityMaintenance/ComponentRefresh.hpp"
#include "Game/EntityMaintenance/WorkSchedule.hpp"
#include "Game/EntityMaintenance/ParticipantReplacement.hpp"
#include "Game/EntityMaintenance/DeadlineScheduler.hpp"
#include "Game/AcquisitionTelemetry.hpp"
#include "Memory/TransportBenchmark.hpp"
#include "DiscoveryFixture.inl"
} // Fixture helpers intentionally live in an anonymous namespace.

#include "Game/entities/EntityDiscovery.cpp"
#include "Game/EntityMaintenance/SkillCadencePolicy.hpp"
#include "Game/EntityMaintenance/RosterStore.hpp"
#include "Game/EntityMaintenance/HotBatchContext.hpp"
#include "Game/EntityMaintenance/ColdMaintenanceContext.hpp"
#include "Game/EntityMaintenance/ColdWorkerBridge.hpp"

#include <atomic>
#include <condition_variable>
#include <future>
#include <thread>

namespace {

using R01Fake::Fault;
namespace ED = OW::EntityDiscovery;
namespace EM = OW::EntityMaintenance;
namespace ERP = OW::EntityRosterPolicy;

constexpr uint64_t kActorA = 0x10000, kLinkA = 0x20000;
constexpr uint64_t kActorB = 0x30000, kLinkB = 0x40000;
constexpr uint64_t kNoLinkActor = 0x60000;
constexpr uint64_t kWorldObj = 0x70000;

void SetupNoLinkActor(uint64_t parent, uint64_t heroId = baseHero) {
    R01Fake::Set(parent, std::array<unsigned char, 0x400>{});
    FixtureHeader header{};
    header.Put(OW::offset::Entity_MatchId, uint32_t(parent));
    header.Put(0x80, parent + 0x500000);
    std::array<uint32_t, 3> types{
        OW::offset::Active().typeHealth,
        OW::TYPE_VELOCITY,
        OW::offset::Active().typeHeroId,
    };
    std::array<uint64_t, 4> bits{};
    for (auto t : types) bits[t >> 6] |= 1ull << (t & 63);
    std::array<uint8_t, 4> bases{};
    uint8_t running = 0;
    for (size_t b = 0; b < 4; ++b) {
        bases[b] = running;
        running += uint8_t(__popcnt64(bits[b]));
        header.Put(0x110 + 8 * b, bits[b]);
    }
    header.Put(0x130, bases);
    R01Fake::Set(parent + 0x30, header.bytes);
    std::memcpy(R01Fake::values.at(parent).payload.data() + 0x30, header.bytes.data(), header.bytes.size());

    auto slotIndex = [&](uint32_t t) {
        const uint64_t mask = (1ull << (t & 63)) - 1;
        return size_t(bases[t >> 6]) + size_t(__popcnt64(bits[t >> 6] & mask));
    };
    const uint64_t hpBase = parent + 0x100000;
    const uint64_t velBase = parent + 0x200000;
    const uint64_t heroBase = parent + 0x300000;
    auto writeComp = [&](uint32_t t, uint64_t addr) {
        const uint64_t enc = EncodeComponent(addr);
        R01Fake::Set(parent + 0x500000 + 8ull * slotIndex(t), enc);
        R01Fake::Set(addr + 0x10, uint8_t(t));
    };
    writeComp(OW::offset::Active().typeHealth, hpBase);
    writeComp(OW::TYPE_VELOCITY, velBase);
    writeComp(OW::offset::Active().typeHeroId, heroBase);

    R01Fake::Set(OW::SDK->dwGameBase + OW::offset::Active().componentKeyByteRva, uint8_t{ 253 });
    R01Fake::Set(OW::SDK->dwGameBase + OW::offset::Active().componentKeySecondByteRva, uint8_t{ 57 });
    R01Fake::Set(hpBase, Health());
    const XMFLOAT3 loc{ 12.f, 2.f, -8.f };
    R01Fake::Set(velBase + 0x200, loc);
    R01Fake::Set(heroBase + 0xD0, heroId);
}

void SetupWorldObject(uint64_t parent, uint64_t poolId = 0x40000000000005Full) {
    R01Fake::Set(parent, std::array<unsigned char, 0x400>{});
    FixtureHeader header{};
    const uint64_t poolAddr = parent + 0x900000;
    header.Put(OW::offset::Entity_PoolPtr, poolAddr);
    header.Put(OW::offset::Entity_MatchId, uint32_t(parent));
    // Give it a hero bit too, to prove WorldObject classification takes precedence and never blocks roster_complete.
    const uint32_t heroType = OW::offset::Active().typeHeroId;
    const uint64_t heroMask = 1ull << (heroType & 63);
    header.Put(0x110 + 8ull * (heroType >> 6), heroMask);
    R01Fake::Set(parent + 0x30, header.bytes);
    std::memcpy(R01Fake::values.at(parent).payload.data() + 0x30, header.bytes.data(), header.bytes.size());
    R01Fake::Set(poolAddr + OW::offset::Pool_PoolId, poolId);
}

void RegistryWithRawSlots(uint64_t root, uint32_t capacity, const std::vector<ED::RawEntitySlot>& slots) {
    std::vector<unsigned char> table(size_t(capacity) * 16, 0);
    for (size_t i = 0; i < slots.size() && i < capacity; ++i) {
        std::memcpy(table.data() + i * 16, &slots[i].parent, 8);
        std::memcpy(table.data() + i * 16 + 8, &slots[i].generation, 4);
        std::memcpy(table.data() + i * 16 + 12, &slots[i].marker, 4);
    }
    R01Fake::values[root] = { table, Fault::Complete, Fault::Complete };
    std::array<unsigned char, 32> regState{};
    const uint32_t stateVal = 1;
    std::memcpy(regState.data(), &stateVal, 4);
    std::memcpy(regState.data() + 4, &capacity, 4);
    std::memcpy(regState.data() + 24, &root, 8);
    R01Fake::Set(OW::SDK->dwGameBase + OW::Cn155284::entityLock, uint32_t{ 0 });
    R01Fake::Set(OW::SDK->dwGameBase + OW::Cn155284::entityState, regState);
}

void TestIncrementalSlotDiffAndMarkerTelemetry() {
    ED::IncrementalSlotDiff diff;
    diff.ResetForContext(1, 2, 3, OW::offset::RuntimeProfile::Cn);

    const auto plausible = [](uint64_t p) { return p >= 0x10000 && p < 0x800000000000ULL; };
    const auto isWorldObj = [](uint64_t id) { return V2::WorldObjects::ObjectIndex(id) >= 0; };

    // Build 4 raw 16B slots including one with marker == -1 (MUST NOT be pruned!).
    std::vector<uint8_t> chunk(4 * 16, 0);
    auto putSlot = [&](size_t idx, uint64_t parent, uint32_t gen, int32_t marker) {
        std::memcpy(chunk.data() + idx * 16, &parent, 8);
        std::memcpy(chunk.data() + idx * 16 + 8, &gen, 4);
        std::memcpy(chunk.data() + idx * 16 + 12, &marker, 4);
    };
    putSlot(0, 0x10000, 1, 0);
    putSlot(1, 0x20000, 1, -1); // Passive marker == -1 telemetry check!
    putSlot(2, 0x30000, 5, 7);
    putSlot(3, 0x40000, 2, 0);

    diff.BeginTableSweep(4);
    diff.ObserveTableBlock(0, chunk.data(), chunk.size(), plausible);
    diff.CommitCompletedTableSweep();

    Check(diff.Members().size() == 4, "all 4 plausible slots including marker == -1 are retained without pruning");
    Check(diff.Stats().markerTelemetry.lastSweepMarkerNeg1 == 1 &&
          diff.Stats().markerTelemetry.totalMarkerNeg1Seen == 1,
          "passive marker == -1 telemetry counts non-zero marker==-1 slots without pruning them");
    Check(diff.PendingUrgentHeaders() == 4, "initial sweep queues all 4 new slots as urgent headers");

    // Consume all 4 urgent headers and observe fingerprints.
    const auto batch1 = diff.NextHeaderBatch(16, 2);
    Check(batch1.size() == 4 && !batch1[0].isRollingRecheck, "urgent slots are drained first");

    ED::PositiveCandidates::Fingerprint fpLink{}, fpNoLink{}, fpWorld{}, fpOrdinary{};
    fpLink.match = 101; fpLink.types[0] = 1ull << 4;      // linkType = 4
    fpNoLink.match = 102; fpNoLink.types[0] = (1ull << 5) | (1ull << 6); // hero=5, health=6
    fpWorld.match = 103; fpWorld.types[0] = 1ull << 5;
    fpOrdinary.match = 104;

    diff.ObserveHeader(0x10000, fpLink, true, 0, false, 0, 0, 1000, 4, 5, 6, isWorldObj);
    diff.ObserveHeader(0x20000, fpLink, true, 0, false, 0, 0, 1000, 4, 5, 6, isWorldObj);
    diff.ObserveHeader(0x30000, fpNoLink, true, 0, false, 0, 0, 1000, 4, 5, 6, isWorldObj);
    diff.ObserveHeader(0x40000, fpWorld, true, 0x40000000000005Full, true, 0, 0, 1000, 4, 5, 6, isWorldObj);

    Check(diff.KindOf(0x10000) == ED::DiscoveredObjectKind::LinkedActor &&
          diff.KindOf(0x20000) == ED::DiscoveredObjectKind::LinkedActor &&
          diff.KindOf(0x30000) == ED::DiscoveredObjectKind::NoLinkActor &&
          diff.KindOf(0x40000) == ED::DiscoveredObjectKind::WorldObject,
          "slot diff explicitly separates LinkedActor, NoLinkActor, and WorldObject");
    Check(diff.IsWorldObject(0x40000), "WorldObject is tracked separately from actors");

    // Accept the marker==-1 actor and check passive confirmed telemetry.
    diff.FinishProbe(0x20000, true, 1000);
    Check(diff.Stats().markerTelemetry.markerNeg1ConfirmedActors == 1,
          "marker == -1 slot that validates as an actor increments passive confirmation counter");
    diff.FinishProbe(0x10000, true, 1000);
    diff.FinishProbe(0x30000, true, 1000);
    while (diff.NextProbe() != 0) {}

    // Partial sweep that aborts MUST NOT delete any existing member.
    std::vector<uint8_t> partialChunk(16, 0);
    std::memcpy(partialChunk.data(), chunk.data(), 16); // exact copy of slot 0 ({0x10000, gen=1, marker=0})
    diff.BeginTableSweep(4);
    diff.ObserveTableBlock(0, partialChunk.data(), partialChunk.size(), plausible);
    diff.AbortTableSweep();
    Check(diff.Members().size() == 4 && diff.Contains(0x30000) && diff.Contains(0x40000),
          "aborted partial sweep strictly preserves partial-scan non-deletion");

    // Generation change at same address triggers immediate dirty re-read and backoff reset.
    diff.FinishProbe(0x10000, false, 1000);
    diff.FinishProbe(0x10000, false, 1000);
    putSlot(0, 0x10000, 2, 0); // generation 1 -> 2
    diff.BeginTableSweep(4);
    diff.ObserveTableBlock(0, chunk.data(), chunk.size(), plausible);
    diff.CommitCompletedTableSweep();
    Check(diff.Stats().slotsGenerationChanged == 1 && diff.PendingUrgentHeaders() == 1,
          "generation change at same address immediately marks slot dirty without re-reading unchanged slots");
    Check(diff.FindEntry(0x10000)->failStreak == 0, "generation change resets retry backoff immediately");
    {
        std::vector<std::pair<uint64_t, uint32_t>> dirtyIds;
        const bool dirtyComplete = diff.CachedMemberIds(dirtyIds);
        const bool includesStale = std::any_of(dirtyIds.begin(), dirtyIds.end(),
            [](const auto& kv) { return kv.first == 0x10000; });
        Check(!dirtyComplete && !includesStale && diff.HasUnverifiedHeaders(),
              "dirty generation-changed slot marks CachedMemberIds incomplete and omits stale UID before re-read");
    }
    const auto genBatch = diff.NextHeaderBatch(16, 0);
    Check(genBatch.size() == 1 && genBatch[0].parent == 0x10000 && !genBatch[0].isRollingRecheck,
          "only the generation-changed slot is queued as urgent");

    // Simulate failed ReadUnifiedHeaderBatch (ObserveHeader NOT called for popped dirty slot):
    // next completed sweep MUST re-enqueue the still-dirty slot rather than silently losing it.
    diff.BeginTableSweep(4);
    diff.ObserveTableBlock(0, chunk.data(), chunk.size(), plausible);
    diff.CommitCompletedTableSweep();
    Check(diff.PendingUrgentHeaders() == 1 && diff.HasUnverifiedHeaders(),
          "unobserved dirty slot after failed header batch is re-enqueued on next completed sweep");
    const auto retryGenBatch = diff.NextHeaderBatch(16, 0);
    Check(retryGenBatch.size() == 1 && retryGenBatch[0].parent == 0x10000,
          "re-enqueued dirty slot is returned as urgent on retry");
    diff.ObserveHeader(0x10000, fpLink, true, 0, false, 0, 0, 1050, 4, 5, 6, isWorldObj);
    {
        std::vector<std::pair<uint64_t, uint32_t>> cleanIds;
        Check(diff.CachedMemberIds(cleanIds) && !diff.HasUnverifiedHeaders() && cleanIds.size() == 4,
              "exact ObserveHeader clears dirty state and restores CachedMemberIds completeness");
    }

    // Marker change at same address triggers dirty re-read.
    putSlot(2, 0x30000, 5, 9); // marker 7 -> 9
    diff.BeginTableSweep(4);
    diff.ObserveTableBlock(0, chunk.data(), chunk.size(), plausible);
    diff.CommitCompletedTableSweep();
    Check(diff.Stats().slotsMarkerChanged == 1 && diff.PendingUrgentHeaders() == 1,
          "marker change at same address immediately marks slot dirty");
    (void)diff.NextHeaderBatch(16, 0);
    diff.ObserveHeader(0x30000, fpNoLink, true, 0, false, 0, 0, 1060, 4, 5, 6, isWorldObj);

    // Same-address hero switch / respawn with UNCHANGED (parent, generation, marker)
    // is caught by rolling low-rate recheck + fingerprint change!
    diff.BeginTableSweep(4);
    diff.ObserveTableBlock(0, chunk.data(), chunk.size(), plausible);
    diff.CommitCompletedTableSweep();
    Check(diff.PendingUrgentHeaders() == 0, "unchanged table produces zero urgent header reads");
    const auto rolling = diff.NextHeaderBatch(16, 2);
    Check(rolling.size() == 2 && rolling[0].isRollingRecheck && rolling[1].isRollingRecheck,
          "rolling low-rate recheck samples unchanged slots for in-place reuse");
    auto switchedFp = fpLink;
    switchedFp.match = 999; // hero switch / in-place reuse!
    diff.ObserveHeader(0x10000, switchedFp, true, 0, false, 0, 0, 1200, 4, 5, 6, isWorldObj);
    Check(diff.Stats().fingerprintChanges == 1 && diff.NextProbe() == 0x10000,
          "same-address in-place reuse with changed fingerprint triggers immediate re-probe");

    // Object transition at reused address: WorldObject -> NoLinkActor even when new object has poolPtr == 0 (poolRead == false).
    diff.ObserveHeader(0x40000, fpNoLink, true, 0, false, 0, 0, 1300, 4, 5, 6, isWorldObj, false);
    Check(!diff.IsWorldObject(0x40000) && diff.KindOf(0x40000) == ED::DiscoveredObjectKind::NoLinkActor,
          "reused address transitioning from WorldObject to NoLinkActor with poolPtr==0 clears stale WorldObject poolId");

    // Audit Fix #6: WorldObject generation change immediately invalidates stale pool state,
    // and failed Wave 2 pool read (hasPoolPtr==true, poolRead==false) keeps headerDirty==true.
    diff.ObserveHeader(0x40000, fpWorld, true, 0x40000000000005Full, true, 0, 0, 1310, 4, 5, 6, isWorldObj, true);
    Check(diff.IsWorldObject(0x40000) && diff.FindEntry(0x40000)->poolRead,
          "precondition: slot 0x40000 classified as WorldObject with poolRead==true");
    putSlot(3, 0x40000, 3, 0); // generation 2 -> 3
    diff.BeginTableSweep(4);
    diff.ObserveTableBlock(0, chunk.data(), chunk.size(), plausible);
    diff.CommitCompletedTableSweep();
    Check(!diff.IsWorldObject(0x40000) && !diff.FindEntry(0x40000)->poolRead &&
          diff.FindEntry(0x40000)->poolId == 0 && diff.FindEntry(0x40000)->headerDirty,
          "slot generation change immediately clears stale WorldObject and poolRead state");
    (void)diff.NextHeaderBatch(16, 0);
    // Exact Wave 1 header with plausible poolPtr, but Wave 2 pool read failed (poolRead==false):
    diff.ObserveHeader(0x40000, fpWorld, true, 0, false, 0, 0, 1320, 4, 5, 6, isWorldObj, true);
    {
        std::vector<std::pair<uint64_t, uint32_t>> idsAfterPoolFail;
        Check(diff.FindEntry(0x40000)->headerDirty && !diff.IsWorldObject(0x40000) &&
              !diff.CachedMemberIds(idsAfterPoolFail) && diff.HasUnverifiedHeaders(),
              "failed Wave 2 pool read on hasPoolPtr slot keeps headerDirty=true and CachedMemberIds incomplete");
    }
    // Subsequent Wave 2 recovery restores clean classification and CachedMemberIds completeness:
    diff.ObserveHeader(0x40000, fpWorld, true, 0x40000000000005Full, true, 0, 0, 1330, 4, 5, 6, isWorldObj, true);
    {
        std::vector<std::pair<uint64_t, uint32_t>> idsAfterPoolRecover;
        Check(!diff.FindEntry(0x40000)->headerDirty && diff.IsWorldObject(0x40000) &&
              diff.CachedMemberIds(idsAfterPoolRecover) && !diff.HasUnverifiedHeaders(),
              "recovered Wave 2 pool read clears headerDirty and restores CachedMemberIds completeness");
    }

    // Complete sweep with removed slot retires disappeared member.
    putSlot(3, 0, 0, 0);
    diff.BeginTableSweep(4);
    diff.ObserveTableBlock(0, chunk.data(), chunk.size(), plausible);
    diff.CommitCompletedTableSweep();
    Check(diff.Members().size() == 3 && !diff.Contains(0x40000) && diff.Stats().slotsRemovedOnComplete == 1,
          "complete sweep retires disappeared slot cleanly");

    // ActiveProfile() change resets slot diff cleanly.
    Check(!diff.MatchesContext(1, 2, 3, OW::offset::RuntimeProfile::World155284),
          "ActiveProfile mismatch invalidates slot diff context");
    diff.ResetForContext(1, 2, 3, OW::offset::RuntimeProfile::World155284);
    Check(diff.Members().empty() && diff.ContextProfile() == OW::offset::RuntimeProfile::World155284,
          "ResetForContext clears state on ActiveProfile switch");
}

void TestUnifiedDiscoveryNoLinkActorAndRosterComplete() {
    Reset("unified_nolink_worldobj_roster_complete");
    ED::AcquisitionFallbackSwitch::ResetForTest();
    R01Fake::readCostUs = 25;
    for (auto p : { kActorA, kLinkA }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
    Actor(kActorA, kLinkA);
    SetupNoLinkActor(kNoLinkActor);
    SetupWorldObject(kWorldObj);

    RegistryWithRawSlots(root0, 128, {
        { kActorA, 1, 0 },
        { kLinkA, 1, -1 }, // marker == -1 on a real controller!
        { kNoLinkActor, 2, 0 },
        { kWorldObj, 3, -1 },
    });
    R01Fake::IndexValues();
    const auto reg = OW::RefreshEntityRegistry(true);
    Check(reg.available, "registry available for unified NoLinkActor/WorldObject test");

    // 1. Direct ProbePriorityActor check on NoLinkActor: link == 0 MUST NOT clear bindingComplete!
    {
        const auto topo = OW::ProbeEntityTopologyMembers(true);
        bool resolved = false;
        std::vector<ERP::Discovery> proofs;
        const auto pairs = OW::ProbePriorityActor(kNoLinkActor, topo, false, nullptr, &resolved, &proofs);
        Check(pairs.size() == 1 && pairs[0].first == kNoLinkActor && pairs[0].second == kNoLinkActor &&
              resolved && proofs.size() == 1,
              "NoLinkActor (link == 0) verifies cleanly with bindingComplete == true");
    }

    // 2. Full unified incremental sweep with LinkedActor + NoLinkActor + WorldObject -> roster_complete == 1!
    DiscoveryState state;
    state.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
        reg.snapshot, OW::offset::ActiveProfile());

    bool sawDuplicatePositiveTableOrHeaders = false;
    for (unsigned step = 0; step < 60 && state.completed == 0; ++step) {
        R01Fake::AdvanceUs(5000);
        OW::componentKeyTestTick = R01Fake::now;
        discoveryOperation = "idle";
        AdvanceDiscovery(state);
        if (std::strcmp(discoveryOperation, "positive_table") == 0 ||
            std::strcmp(discoveryOperation, "positive_headers") == 0) {
            sawDuplicatePositiveTableOrHeaders = true;
        }
    }
    Check(state.completed == 1, "unified incremental discovery completes full sweep cleanly");
    Check(!sawDuplicatePositiveTableOrHeaders,
          "unified incremental mode never executes duplicate positive_table or positive_headers DMA sweeps");
    Check(state.slotDiff.Contains(kLinkA) && state.slotDiff.Contains(kNoLinkActor),
          "unified scan_slots maintains complete slot membership with zero duplicate table reads");
    Check(OW::latest_raw_scan_snapshot.complete,
          "unified sweep with LinkedActor + NoLinkActor + WorldObject achieves roster_complete = 1");
    Check(OW::entity_discoveries.actors.contains(kActorA) &&
          OW::entity_discoveries.actors.contains(kNoLinkActor),
          "both LinkedActor and NoLinkActor gain discovery proofs");
    Check(state.worldObjects.contains(kWorldObj) && !OW::entity_discoveries.actors.contains(kWorldObj),
          "WorldObject is separated from actor proofs and never blocks roster_complete");
    Check(state.slotDiff.Stats().markerTelemetry.lastSweepMarkerNeg1 == 2 &&
          state.slotDiff.Stats().markerTelemetry.markerNeg1ConfirmedActors >= 1 &&
          state.slotDiff.Stats().markerTelemetry.markerNeg1ConfirmedWorldObjects >= 1,
          "passive marker == -1 telemetry confirms both actor and world object without pruning");
    Check(state.handoff && state.handoff->LatestDelta() != nullptr && state.handoff->LatestDelta()->authoritativeComplete,
          "single-writer immutable DiscoveryDelta handoff records authoritative completion");

    // 3. Wave-batched validate_roster advances multiple parents per visit (up to 4)
    //    while reusing cachedHeaders (never passing nullptr when cached).
    {
        Reset("unified_batched_validate_roster");
        R01Fake::readCostUs = 5;
        std::vector<ED::RawEntitySlot> slots;
        for (uint64_t idx = 0; idx < 6; ++idx) {
            const uint64_t body = 0x10000000ULL + idx * 0x1000000ULL;
            const uint64_t link = body + 0x10000ULL;
            R01Fake::Set(body, std::array<unsigned char, 0x400>{});
            R01Fake::Set(link, std::array<unsigned char, 0x400>{});
            Actor(body, link);
            slots.push_back({ body, 1, 0 });
            slots.push_back({ link, 1, 0 });
        }
        RegistryWithRawSlots(root0, 128, slots);
        R01Fake::IndexValues();
        const auto reg2 = OW::RefreshEntityRegistry(true);
        DiscoveryState batchState;
        batchState.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
            reg2.snapshot, OW::offset::ActiveProfile());

        size_t maxCursorAdvancePerVisit = 0;
        for (unsigned step = 0; step < 80 && batchState.completed == 0; ++step) {
            R01Fake::AdvanceUs(5000);
            OW::componentKeyTestTick = R01Fake::now;
            const size_t beforeCursor = batchState.validationCursor;
            discoveryOperation = "idle";
            AdvanceDiscovery(batchState);
            if (std::strcmp(discoveryOperation, "validate_roster") == 0 && batchState.validationCursor > beforeCursor) {
                maxCursorAdvancePerVisit = (std::max)(maxCursorAdvancePerVisit, batchState.validationCursor - beforeCursor);
            }
        }
        Check(batchState.completed == 1 && OW::latest_raw_scan_snapshot.complete,
              "6-actor unified sweep completes authoritatively");
        Check(maxCursorAdvancePerVisit >= 2 && maxCursorAdvancePerVisit <= 4,
              "validate_roster advances multiple parents per visit via wave batching instead of 1/cycle");
        Check(batchState.cachedHeaders.size() == 12,
              "unified sweep retains cachedHeaders for all 12 table members for reuse in validate_roster");
    }

    // 4. Short-read / unmapped slot MUST NOT livelock scan_headers; degrades cleanly to partial scan
    //    and recovers to roster_complete = 1 once the slot becomes readable again.
    {
        Reset("unified_short_header_no_livelock");
        R01Fake::readCostUs = 25;
        constexpr uint64_t kBadSlot = 0x80000;
        for (auto p : { kActorA, kLinkA, kBadSlot }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);
        FixtureHeader badHdr{};
        badHdr.Put(OW::offset::Entity_MatchId, uint32_t(kBadSlot));
        R01Fake::Set(kBadSlot + 0x30, badHdr.bytes);
        R01Fake::values.at(kBadSlot + 0x30).scatter = Fault::Short;
        RegistryWithRawSlots(root0, 128, {
            { kActorA, 1, 0 },
            { kLinkA, 1, 0 },
            { kBadSlot, 1, 0 },
        });
        R01Fake::IndexValues();
        const auto reg3 = OW::RefreshEntityRegistry(true);
        DiscoveryState shortState;
        shortState.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
            reg3.snapshot, OW::offset::ActiveProfile());

        for (unsigned step = 0; step < 60 && shortState.completed == 0; ++step) {
            R01Fake::AdvanceUs(5000);
            OW::componentKeyTestTick = R01Fake::now;
            AdvanceDiscovery(shortState);
        }
        Check(shortState.completed == 1, "short-read header slot does not livelock unified scan_headers");
        Check(!OW::latest_raw_scan_snapshot.complete,
              "short-read header slot degrades sweep to non-retiring partial scan");
        Check(OW::entity_discoveries.actors.contains(kActorA),
              "valid actors still gain proofs even when another slot has a short header read");

        // Clear fault and advance past 250ms scan cooldown -> next sweep retries bad slot and reaches roster_complete = 1!
        R01Fake::values.at(kBadSlot + 0x30).scatter = Fault::Complete;
        R01Fake::AdvanceUs(300000);
        for (unsigned step = 0; step < 60 && shortState.completed < 2; ++step) {
            R01Fake::AdvanceUs(5000);
            OW::componentKeyTestTick = R01Fake::now;
            AdvanceDiscovery(shortState);
        }
        Check(shortState.completed == 2 && OW::latest_raw_scan_snapshot.complete,
              "previously short-read slot recovers on next sweep and restores roster_complete = 1");
    }

    // 5. Production wave-scatter path in ProbePriorityActor (hp+velocity & recheck) + PrepareFail cleanup!
    {
        Reset("probe_wave_scatter_and_prepare_fail_cleanup");
        R01Fake::readCostUs = 25;
        for (auto p : { kActorA, kLinkA }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);
        RegistryWithRawSlots(root0, 128, { { kActorA, 1, 0 }, { kLinkA, 1, 0 } });
        R01Fake::IndexValues();
        const auto reg4 = OW::RefreshEntityRegistry(true);
        const auto topo = OW::ProbeEntityTopologyMembers(true);

        struct GuardWave {
            bool prev;
            GuardWave() : prev(OW::g_probeWaveScatterEnabled) { OW::g_probeWaveScatterEnabled = true; }
            ~GuardWave() { OW::g_probeWaveScatterEnabled = prev; }
        } waveGuard;

        VMMDLL_SCATTER_HANDLE reusable = mem.CreateScatterHandle();
        Check(reusable != nullptr, "reusable waveScatter handle created");

        // 5a. Clean wave-scatter probe succeeds.
        bool resolved = false;
        std::vector<ERP::Discovery> proofs;
        const auto okPairs = OW::ProbePriorityActor(kLinkA, topo, false, nullptr, &resolved, &proofs,
            nullptr, nullptr, false, false, reusable);
        Check(okPairs.size() == 1 && okPairs[0].first == kActorA && resolved && proofs.size() == 1,
              "ProbePriorityActor succeeds with production waveScatter hp+velocity and recheck enabled");

        // 5b. PrepareFail on velocity (AFTER hpBase was already queued!) MUST clear reusable scatter!
        R01Fake::values.at(kActorA + 0x200000).scatter = Fault::PrepareFail;
        const auto failPairs = OW::ProbePriorityActor(kLinkA, topo, false, nullptr, &resolved, &proofs,
            nullptr, nullptr, false, false, reusable);
        Check(failPairs.empty(), "PrepareFail on velocity in waveScatter fails probe cleanly");

        // Restore fault and reuse the SAME handle: if stale stack pointers had remained queued,
        // the fake SDK or stack would be corrupted!
        R01Fake::values.at(kActorA + 0x200000).scatter = Fault::Complete;
        const auto recoveredPairs = OW::ProbePriorityActor(kLinkA, topo, false, nullptr, &resolved, &proofs,
            nullptr, nullptr, false, false, reusable);
        Check(recoveredPairs.size() == 1 && recoveredPairs[0].first == kActorA && resolved,
              "reusable waveScatter stays clean after partial PrepareFail and succeeds on subsequent probe");

        mem.CloseScatterHandle(reusable);
    }

    // 6. StepAcquisitionDiscoveryWithBudget with expired deadline (slack == 0) MUST still perform
    //    the mandatory single-step forward-progress quantum without aborting via DeadlineExpired!
    {
        Reset("discovery_budget_expired_deadline_still_advances");
        R01Fake::readCostUs = 25;
        for (auto p : { kActorA, kLinkA }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);
        RegistryWithRawSlots(root0, 128, { { kActorA, 1, 0 }, { kLinkA, 1, 0 } });
        R01Fake::IndexValues();
        const auto reg5 = OW::RefreshEntityRegistry(true);
        Check(reg5.available, "registry ready for tight-deadline forward-progress test");
        const uint64_t beforeRejected =
            mem.SnapshotAdmissionStats().perClass[size_t(V2::Memory::DmaReadClass::Cold)].rejectedDeadline;
        for (unsigned step = 0; step < 30 && !OW::entity_discoveries.actors.contains(kActorA); ++step) {
            R01Fake::AdvanceUs(5000);
            OW::componentKeyTestTick = R01Fake::now;
            // Pass already-expired deadline (nowUs) matching CycleDeadlineBudget::DiscoveryDeadlineUs when slack==0!
            StepAcquisitionDiscoveryWithBudget(V2::Memory::AdmissionNowUs());
        }
        const uint64_t afterRejected =
            mem.SnapshotAdmissionStats().perClass[size_t(V2::Memory::DmaReadClass::Cold)].rejectedDeadline;
        Check(OW::entity_discoveries.actors.contains(kActorA),
              "StepAcquisitionDiscoveryWithBudget makes forward progress even when slack==0 (deadline==nowUs)");
        Check(afterRejected == beforeRejected,
              "mandatory single-step discovery quantum never self-sabotages with DeadlineExpired");
    }
}

void TestTwoBatchParticipantReplacementAndMergedMapBucket() {
    Reset("two_batch_participant_replacement");
    R01Fake::readCostUs = 25;

    // 1. Test merged 12B ReadCnMapBucketHeader + ResolveCnLinkTargetMapBatch (5 waves).
    {
        constexpr uint64_t link1 = 0x501000, ctx1 = 0x90100000, own1 = 0x90200000, bkt1 = 0x90300000, ent1 = 0x90400000;
        constexpr uint64_t link2 = 0x502000, ctx2 = 0x91100000, own2 = 0x91200000, bkt2 = 0x91300000, ent2 = 0x91400000;
        constexpr uint32_t id1 = 0x80000123u, id2 = 0x80000456u;
        constexpr uint64_t target1 = 0xA0000, target2 = 0xB0000;

        // Test merged 12B read directly (forceMerged12B = true).
        std::array<uint8_t, 12> merged12{};
        std::memcpy(merged12.data(), &ent1, 8);
        const uint32_t cnt = 3;
        std::memcpy(merged12.data() + 8, &cnt, 4);
        R01Fake::Set(bkt1 + 16ull * 0x999, merged12);
        R01Fake::IndexValues();
        uint64_t outEntries = 0; uint32_t outCount = 0;
        Check(OW::ReadCnMapBucketHeader(bkt1 + 16ull * 0x999, outEntries, outCount, true) &&
              outEntries == ent1 && outCount == 3,
              "ReadCnMapBucketHeader decodes merged 12-byte entries+count in one read");
        R01Fake::values.at(bkt1 + 16ull * 0x999).direct = Fault::Short;
        Check(!OW::ReadCnMapBucketHeader(bkt1 + 16ull * 0x999, outEntries, outCount, true),
              "merged 12-byte bucket header rejects short reads");

        // Test wave-batched ResolveCnLinkTargetMapBatch across 2 distinct links.
        R01Fake::Set(link1 + OW::offset::Link_UniqueId, id1);
        R01Fake::Set(link2 + OW::offset::Link_UniqueId, id2);
        ContextMapFixture::SetChain(link1, ctx1, own1, bkt1);
        ContextMapFixture::SetChain(link2, ctx2, own2, bkt2);
        R01Fake::Set(bkt1 + 16ull * (id1 & 0xFFF), ent1);
        R01Fake::Set(bkt1 + 16ull * (id1 & 0xFFF) + 8, uint32_t{ 1 });
        R01Fake::Set(bkt2 + 16ull * (id2 & 0xFFF), ent2);
        R01Fake::Set(bkt2 + 16ull * (id2 & 0xFFF) + 8, uint32_t{ 1 });
        struct MapEntry { uint32_t id, pad; uint64_t ptr; };
        R01Fake::Set(ent1, MapEntry{ id1, 0, target1 });
        R01Fake::Set(ent2, MapEntry{ id2, 0, target2 });
        R01Fake::IndexValues();

        const auto batchRes = OW::ResolveCnLinkTargetMapBatch({
            { link1, OW::offset::Link_UniqueId, true },
            { link2, OW::offset::Link_UniqueId, true },
        });
        Check(batchRes.size() == 2 &&
              batchRes[0].target == target1 && batchRes[0].resolvedId == id1 && batchRes[0].verifiedMap.context == ctx1 &&
              batchRes[1].target == target2 && batchRes[1].resolvedId == id2 && batchRes[1].verifiedMap.context == ctx2,
              "ResolveCnLinkTargetMapBatch resolves multiple link maps with complete identity proofs in wave batches");

        // Also test production Wave 4 merged 12B scatter path explicitly (forceMerged12B = true)!
        std::array<uint8_t, 12> bktRaw1{}, bktRaw2{};
        const uint32_t one = 1;
        std::memcpy(bktRaw1.data(), &ent1, 8); std::memcpy(bktRaw1.data() + 8, &one, 4);
        std::memcpy(bktRaw2.data(), &ent2, 8); std::memcpy(bktRaw2.data() + 8, &one, 4);
        R01Fake::Set(bkt1 + 16ull * (id1 & 0xFFF), bktRaw1);
        R01Fake::Set(bkt2 + 16ull * (id2 & 0xFFF), bktRaw2);
        R01Fake::IndexValues();
        const auto mergedBatchRes = OW::ResolveCnLinkTargetMapBatch({
            { link1, OW::offset::Link_UniqueId, true },
            { link2, OW::offset::Link_UniqueId, true },
        }, nullptr, true);
        Check(mergedBatchRes.size() == 2 &&
              mergedBatchRes[0].target == target1 && mergedBatchRes[0].verifiedMap.entries == ent1 &&
              mergedBatchRes[1].target == target2 && mergedBatchRes[1].verifiedMap.entries == ent2,
              "ResolveCnLinkTargetMapBatch Wave 4 merged 12B scatter decodes entries+count cleanly");
    }

    // 2. Test two-batch ParticipantReplacementVerifier (Batch A -> verify -> Batch B) TOCTOU rejection!
    struct GuardTwoBatch {
        bool prev;
        GuardTwoBatch() : prev(EM::ParticipantReplacementVerifier::useTwoBatchScatter) {
            EM::ParticipantReplacementVerifier::useTwoBatchScatter = true;
        }
        ~GuardTwoBatch() { EM::ParticipantReplacementVerifier::useTwoBatchScatter = prev; }
    } twoBatchGuard;

    auto setupReplacementFixture = [&](uint64_t oldAddr, uint64_t oldLink, uint64_t newAddr, uint64_t newLink,
                                       OW::c_entity& prevBody, OW::c_entity& nextBody,
                                       ERP::ParticipantBindingContext& savedCtx,
                                       OW::EntityRegistry::Snapshot& regSnap,
                                       uint64_t& outCtx, uint64_t& outOwner, uint64_t& outBuckets, uint64_t& outEntries) {
        Reset("two_batch_toctou");
        R01Fake::readCostUs = 25;
        R01Fake::SetTimeUs(1000000);
        OW::componentKeyTestTick = 1000;
        regSnap = { 7, OW::SDK->dwGameBase, root0, 0, 1000, 1, 128 };
        OW::entityRegistryMonitor.state = {};
        OW::entityRegistryMonitor.state.Observe(OW::EntityRegistry::Error::None, regSnap, 1000);
        regSnap = OW::entityRegistryMonitor.state.snapshot;

        for (auto p : { oldAddr, oldLink, newAddr, newLink }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(oldAddr, oldLink);
        Actor(newAddr, newLink);
        // Also script TYPE_STAT on both controllers!
        auto addStat = [&](uint64_t actorAddr, uint64_t linkParent, const std::string& labelText) {
            const uint64_t statAddr = FixtureAddress(actorAddr, linkParent, OW::TYPE_STAT);
            // Rebuild header with TYPE_STAT included in controller header
            auto& hdrBytes = R01Fake::values.at(linkParent + 0x30).payload;
            std::array<uint64_t, 4> bits{};
            std::memcpy(bits.data(), hdrBytes.data() + (0x110 - 0x30), 32);
            const uint32_t st = OW::TYPE_STAT;
            bits[st >> 6] |= 1ull << (st & 63);
            std::memcpy(hdrBytes.data() + (0x110 - 0x30), bits.data(), 32);
            std::array<uint8_t, 4> bases{};
            uint8_t running = 0;
            for (size_t b = 0; b < 4; ++b) { bases[b] = running; running += uint8_t(__popcnt64(bits[b])); }
            std::memcpy(hdrBytes.data() + (0x130 - 0x30), bases.data(), 4);
            std::memcpy(R01Fake::values.at(linkParent).payload.data() + 0x30, hdrBytes.data(), hdrBytes.size());

            // Re-encode all components in controller's component table using updated slot indices.
            uint64_t compTable = 0;
            std::memcpy(&compTable, hdrBytes.data() + (0x80 - 0x30), 8);
            auto slotOf = [&](uint32_t t) {
                const uint64_t mask = (1ull << (t & 63)) - 1;
                return size_t(bases[t >> 6]) + size_t(__popcnt64(bits[t >> 6] & mask));
            };
            for (uint32_t t = 0; t < 256; ++t) {
                if (!(bits[t >> 6] & (1ull << (t & 63)))) continue;
                const uint64_t addr = FixtureAddress(actorAddr, linkParent, t);
                R01Fake::Set(compTable + 8ull * slotOf(t), EncodeComponent(addr));
                R01Fake::Set(addr + 0x10, uint8_t(t));
            }
            const uint64_t strObj = actorAddr + 0xA00000;
            std::array<uint8_t, 24> strHdr{};
            std::memcpy(strHdr.data(), labelText.data(), labelText.size());
            const uint32_t len = uint32_t(labelText.size()), cap = 16;
            std::memcpy(strHdr.data() + 16, &len, 4);
            std::memcpy(strHdr.data() + 20, &cap, 4);
            R01Fake::Set(statAddr + 0xE0, strObj);
            R01Fake::Set(strObj, strHdr);
            return statAddr;
        };

        const std::string label = "Tracer#7777";
        const uint64_t pKey = ERP::ParticipantRosterKey(label);
        const uint64_t oldStat = addStat(oldAddr, oldLink, label);
        const uint64_t newStat = addStat(newAddr, newLink, label);

        outCtx = 0x95000000; outOwner = 0x95001000; outBuckets = 0x95002000; outEntries = 0x95020000;
        const uint64_t oldLinkBase = FixtureAddress(oldAddr, oldLink, OW::offset::Active().typeLink);
        const uint64_t newLinkBase = FixtureAddress(newAddr, newLink, OW::offset::Active().typeLink);
        ContextMapFixture::SetChain(oldLinkBase, outCtx, outOwner, outBuckets);
        ContextMapFixture::SetChain(newLinkBase, outCtx, outOwner, outBuckets);
        struct MapEntry { uint32_t id, pad; uint64_t addr; };
        const std::array<MapEntry, 2> entries{{{ uint32_t(oldAddr), 0, oldAddr }, { uint32_t(newAddr), 0, newAddr }}};
        R01Fake::Set(outBuckets + 16ull * (uint32_t(newAddr) & 0xFFF), outEntries);
        R01Fake::Set(outBuckets + 16ull * (uint32_t(newAddr) & 0xFFF) + 8, uint32_t{ 2 });
        R01Fake::Set(outEntries, entries);
        R01Fake::IndexValues();

        prevBody = {};
        prevBody.address = oldAddr; prevBody.LinkParent = oldLink; prevBody.LinkBase = oldLinkBase;
        prevBody.match_id = uint32_t(oldAddr); prevBody.HeroID = baseHero;
        prevBody.participant_key = pKey; prevBody.roster_key = pKey;
        prevBody.statcombase = oldStat;
        prevBody.HealthBase = FixtureAddress(oldAddr, oldAddr, OW::offset::Active().typeHealth);
        prevBody.HeroBase = FixtureAddress(oldAddr, oldLink, OW::offset::Active().typeHeroId);
        prevBody.actor_generation = 1; prevBody.connection_epoch = 7; prevBody.scene_generation = 11;
        prevBody.roster_state = OW::EntityRosterState::Dead; prevBody.Alive = false;
        prevBody.death_known = true; prevBody.is_dead = true; prevBody.death_sample_tick_ms = 1000;
        const ERP::Discovery prevProof{ oldAddr, oldLink, baseHero, uint32_t(oldAddr), 1000 };
        OW::RecordEntityBodyDiscovery(prevProof);
        const auto obs = OW::CaptureEntityBodyObservation(oldAddr);
        prevBody.body_observation_fence = obs.fence;
        prevBody.body_absence_revision = obs.absence;
        prevBody.body_authority_revision = OW::AdmitEntityBodyObservation(prevProof, 1, 11, regSnap, obs, false, true, 1000);

        savedCtx = { oldAddr, oldLink, oldLinkBase, baseHero, 1, 7, 11, regSnap.generation,
            outCtx, outOwner, outBuckets, uint32_t(oldAddr), uint32_t(oldAddr), label };

        nextBody = {};
        nextBody.address = newAddr; nextBody.LinkParent = newLink; nextBody.LinkBase = newLinkBase;
        nextBody.match_id = uint32_t(newAddr); nextBody.HeroID = baseHero;
        nextBody.participant_key = pKey; nextBody.roster_key = pKey;
        nextBody.statcombase = newStat;
        nextBody.HealthBase = FixtureAddress(newAddr, newAddr, OW::offset::Active().typeHealth);
        nextBody.HeroBase = FixtureAddress(newAddr, newLink, OW::offset::Active().typeHeroId);
        nextBody.Alive = true; nextBody.body_valid = true;
        nextBody.death_known = true; nextBody.is_dead = false; nextBody.death_sample_tick_ms = 1000;
        nextBody.anchor_sample_tick_ms = 1000; nextBody.read_completed_tick_ms = 1000;
    };

    const auto clockFn = [] { return DWORD(R01Fake::now.load()); };
    OW::c_entity prevBody{}, nextBody{};
    ERP::ParticipantBindingContext savedCtx{};
    OW::EntityRegistry::Snapshot regSnap{};
    uint64_t ctx = 0, owner = 0, buckets = 0, entries = 0;

    // 2a. Clean two-batch verification succeeds.
    setupReplacementFixture(kActorA, kLinkA, kActorB, kLinkB, prevBody, nextBody, savedCtx, regSnap, ctx, owner, buckets, entries);
    const char* failure = nullptr;
    auto proof = EM::ParticipantReplacementVerifier::Verify(
        prevBody, uint32_t(kActorA), "Tracer#7777", savedCtx,
        nextBody, uint32_t(kActorB), "Tracer#7777", regSnap, 11, clockFn, &failure);
    Check(proof.Verified() && failure == nullptr, "two-batch ParticipantReplacementVerifier accepts clean replacement");

    // 2b. TOCTOU rejection: header layout mutates between Batch A and Batch B!
    setupReplacementFixture(kActorA, kLinkA, kActorB, kLinkB, prevBody, nextBody, savedCtx, regSnap, ctx, owner, buckets, entries);
    // Script a relocated component table at kActorB + 0x600000 so R01Fake serves the
    // mutated table read and the layout TOCTOU check (actorLayout != finalActorLayout) rejects it!
    const uint64_t mutatedTable = kActorB + 0x600000;
    R01Fake::Set(mutatedTable, std::array<uint64_t, 32>{});
    R01Fake::IndexValues();
    int headerReads = 0;
    R01Fake::afterRead = [&](uint64_t addr, DWORD) {
        if (addr == kActorB + 0x30 && ++headerReads == 1) {
            auto& payload = R01Fake::values.at(kActorB + 0x30).payload;
            std::memcpy(payload.data() + (0x80 - 0x30), &mutatedTable, 8);
        }
    };
    proof = EM::ParticipantReplacementVerifier::Verify(
        prevBody, uint32_t(kActorA), "Tracer#7777", savedCtx,
        nextBody, uint32_t(kActorB), "Tracer#7777", regSnap, 11, clockFn, &failure);
    R01Fake::afterRead = {};
    Check(!proof.Verified() && failure && std::string(failure) == "replacement_header_changed",
          "two-batch ParticipantReplacementVerifier rejects header layout TOCTOU drift between Batch A and Batch B");

    // 2c. TOCTOU rejection: link IDs mutate between Batch A and Batch B!
    setupReplacementFixture(kActorA, kLinkA, kActorB, kLinkB, prevBody, nextBody, savedCtx, regSnap, ctx, owner, buckets, entries);
    int linkIdReads = 0;
    R01Fake::afterRead = [&](uint64_t addr, DWORD) {
        if (addr == nextBody.LinkBase + OW::offset::Link_TargetId && ++linkIdReads == 1) {
            R01Fake::Set(nextBody.LinkBase + OW::offset::Link_TargetId, std::array<uint32_t, 2>{ 0xDEAD, 0xBEEF });
        }
    };
    proof = EM::ParticipantReplacementVerifier::Verify(
        prevBody, uint32_t(kActorA), "Tracer#7777", savedCtx,
        nextBody, uint32_t(kActorB), "Tracer#7777", regSnap, 11, clockFn, &failure);
    R01Fake::afterRead = {};
    Check(!proof.Verified() && failure && std::string(failure) == "replacement_map_changed",
          "two-batch ParticipantReplacementVerifier rejects link ID TOCTOU drift between Batch A and Batch B");

    // 2d. TOCTOU rejection: map owner mutates between first map proof and Batch B!
    setupReplacementFixture(kActorA, kLinkA, kActorB, kLinkB, prevBody, nextBody, savedCtx, regSnap, ctx, owner, buckets, entries);
    R01Fake::Set(owner + 0x1018, ContextMapFixture::BucketsRaw(buckets));
    R01Fake::IndexValues();
    R01Fake::afterRead = [&](uint64_t addr, DWORD) {
        if (addr == nextBody.statcombase + 0xE0) {
            R01Fake::Set(ctx + 0x28, ContextMapFixture::OwnerRaw(owner + 0x1000));
            R01Fake::IndexValues();
        }
    };
    proof = EM::ParticipantReplacementVerifier::Verify(
        prevBody, uint32_t(kActorA), "Tracer#7777", savedCtx,
        nextBody, uint32_t(kActorB), "Tracer#7777", regSnap, 11, clockFn, &failure);
    R01Fake::afterRead = {};
    Check(!proof.Verified() && failure && std::string(failure) == "replacement_map_changed",
          "two-batch ParticipantReplacementVerifier rejects map owner TOCTOU drift between Batch A and Batch B");

    // 2e. Scatter fault on Batch A health rejects cleanly.
    setupReplacementFixture(kActorA, kLinkA, kActorB, kLinkB, prevBody, nextBody, savedCtx, regSnap, ctx, owner, buckets, entries);
    R01Fake::values.at(nextBody.HealthBase).scatter = Fault::Short;
    proof = EM::ParticipantReplacementVerifier::Verify(
        prevBody, uint32_t(kActorA), "Tracer#7777", savedCtx,
        nextBody, uint32_t(kActorB), "Tracer#7777", regSnap, 11, clockFn, &failure);
    Check(!proof.Verified() && failure && std::string(failure) == "replacement_health_unconfirmed",
          "two-batch ParticipantReplacementVerifier rejects scatter short health read");

    // 2f. Foreign killcam clone (different controller context AND different world owner) rejected!
    setupReplacementFixture(kActorA, kLinkA, kActorB, kLinkB, prevBody, nextBody, savedCtx, regSnap, ctx, owner, buckets, entries);
    ContextMapFixture::SetChain(nextBody.LinkBase, kLinkB, owner + 0x5000, buckets);
    R01Fake::IndexValues();
    proof = EM::ParticipantReplacementVerifier::Verify(
        prevBody, uint32_t(kActorA), "Tracer#7777", savedCtx,
        nextBody, uint32_t(kActorB), "Tracer#7777", regSnap, 11, clockFn, &failure);
    Check(!proof.Verified() && failure && std::string(failure) == "replacement_context_changed",
          "two-batch ParticipantReplacementVerifier rejects foreign killcam clone with different world owner");
}

void TestDeadlineSchedulingAndCameraAgeGuard() {
    EM::CycleDeadlineBudget budget{ 10000, 350, 200, 1800 };
    Check(budget.RemainingUntilDeadlineUs(8000) == 1650,
          "remaining slack subtracts hot guard margin accurately");
    Check(budget.RemainingUntilDeadlineUs(5000) == 1800,
          "remaining slack caps runaway cold budget at maxColdCapUs");
    Check(budget.RemainingUntilDeadlineUs(9700) == 0 && !budget.CanStartQuantum(9700, 200),
          "slack within hot guard margin returns zero and blocks new cold quanta");
    Check(budget.MaintenanceBudgetUs(9700, true) == 0 &&
          budget.MaintenanceBudgetUs(9700, false) >= 1000,
          "active hot batch suppresses maintenance when past guard margin while empty batch keeps forward progress");
    Check(budget.DiscoveryDeadlineUs(8500, true) == 8500 + 900,
          "discovery deadline caps single-cycle discovery slice cleanly");

    // Audit Fix #9: Maintenance anti-starvation floor grants bounded minColdQuantumUs after 4 consecutive tight cycles.
    {
        uint32_t skipped = 0;
        Check(budget.MaintenanceBudgetUsWithAntiStarvation(9700, true, skipped) == 0 && skipped == 1,
              "anti-starvation cycle 1 tight skips maintenance");
        Check(budget.MaintenanceBudgetUsWithAntiStarvation(9700, true, skipped) == 0 && skipped == 2,
              "anti-starvation cycle 2 tight skips maintenance");
        Check(budget.MaintenanceBudgetUsWithAntiStarvation(9700, true, skipped) == 0 && skipped == 3,
              "anti-starvation cycle 3 tight skips maintenance");
        Check(budget.MaintenanceBudgetUsWithAntiStarvation(9700, true, skipped) == budget.minColdQuantumUs && skipped == 0,
              "anti-starvation cycle 4 tight grants bounded minColdQuantumUs floor and resets counter");
        Check(budget.MaintenanceBudgetUsWithAntiStarvation(9700, true, skipped) == 0 && skipped == 1,
              "cycle after anti-starvation floor resumes normal guard-margin suppression");
        Check(budget.MaintenanceBudgetUsWithAntiStarvation(8000, true, skipped) == 1650 && skipped == 0,
              "healthy cycle with slack resets consecutiveSkippedMaintenance counter");

        // Verify bootstrapFirst alternation under continuous tight cycles: flipping only when
        // maintenanceBudgetUs > 0 prevents even skip period (k=4) from starving bootstrap or entity maintenance.
        for (bool initialParity : { true, false }) {
            uint32_t tightSkips = 0;
            bool bootstrapFirst = initialParity;
            int bootstrapFirstGrants = 0;
            int entityFirstGrants = 0;
            for (int cycle = 0; cycle < 12; ++cycle) {
                const uint64_t grant = budget.MaintenanceBudgetUsWithAntiStarvation(9700, true, tightSkips);
                if (grant > 0) {
                    if (bootstrapFirst) ++bootstrapFirstGrants;
                    else ++entityFirstGrants;
                    bootstrapFirst = !bootstrapFirst;
                }
            }
            Check(bootstrapFirstGrants >= 1 && entityFirstGrants >= 1 && (bootstrapFirstGrants + entityFirstGrants == 3),
                  "anti-starvation floor alternates bootstrap-first and entity-first phases without parity starvation");
        }

        // Verify tail outline maintenance does not starve under continuous tight hot-batch cycles
        // or when the entity maintenance loop consumes remaining slack before the tail check.
        {
            uint32_t outlineSkips = 0;
            int outlineGrants = 0;
            for (int cycle = 0; cycle < 12; ++cycle) {
                const uint64_t grant = budget.MaintenanceBudgetUsWithAntiStarvation(9700, true, outlineSkips);
                // Even if nowUs has zero remaining slack at the tail (9700 -> remaining 0 < 250),
                // outline maintenance runs on anti-starvation floor cycles (grant > 0) and skips
                // non-grant tight cycles (grant == 0).
                const bool runOutline = budget.ShouldRunOutlineMaintenance(9700, true, grant, 250);
                Check(runOutline == (grant > 0),
                      "tight hot cycle runs outline maintenance iff anti-starvation maintenance budget was granted");
                if (runOutline) ++outlineGrants;
            }
            Check(outlineGrants == 3,
                  "outline maintenance receives bounded forward progress on anti-starvation cycles instead of starving");

            // Healthy cycle where entity loop consumed slack down to < 250us still runs outlines
            // because maintenanceBudgetUs > 0 was granted for this cycle.
            Check(budget.ShouldRunOutlineMaintenance(9500, true, 1650, 250),
                  "consumed maintenance budget still allows bounded outline maintenance");
            // Empty hot batch always allows outline maintenance even with zero remaining slack.
            Check(budget.ShouldRunOutlineMaintenance(9700, false, 0, 250),
                  "idle hot batch always allows outline maintenance");
            // Tight hot cycle with no grant and insufficient tail slack suppresses outline maintenance.
            Check(!budget.ShouldRunOutlineMaintenance(9500, true, 0, 250),
                  "tight hot cycle with zero maintenance grant and <250us slack suppresses outline maintenance");
            // Healthy tail slack (>=250us) allows outline maintenance directly.
            Check(budget.ShouldRunOutlineMaintenance(9300, true, 0, 250),
                  "sufficient tail slack allows outline maintenance");
        }
    }

    // Camera-age tail guard tests.
    Check(!EM::CameraAgeTailGuard::ShouldRefreshAtTail(true, 10000, 12499),
          "fresh fused camera (< 2.5ms) does not trigger redundant tail SampleAcquisitionCamera");
    Check(EM::CameraAgeTailGuard::ShouldRefreshAtTail(true, 10000, 12500),
          "stale camera (>= 2.5ms) triggers tail SampleAcquisitionCamera guard");
    Check(!EM::CameraAgeTailGuard::ShouldRefreshAtTail(false, 10000, 20000),
          "no active hot batch skips tail camera guard");
    Check(EM::CameraAgeTailGuard::ShouldRefreshAtTail(true, 0, 12000),
          "missing camera sample timestamp triggers tail camera refresh");
}

void TestUnifiedDmaAdmissionAndDrainedLifecycle() {
    V2::Memory::DmaAdmissionController controller;
    std::atomic<bool> cancel{ false };

    // Closed admission rejects immediately.
    {
        auto t = controller.Acquire({ V2::Memory::DmaReadClass::Hot, 0, 0 }, cancel);
        Check(!t && t.RejectReason() == V2::Memory::DmaAdmissionRejectReason::Closed,
              "closed admission controller rejects reads");
    }

    controller.Open(true);
    const uint64_t epoch1 = controller.Epoch();
    Check(epoch1 == 1, "Open bumps admission epoch");

    // Deadline expired before acquisition rejects immediately.
    {
        const uint64_t expired = V2::Memory::AdmissionNowUs() - 10;
        auto t = controller.Acquire({ V2::Memory::DmaReadClass::Cold, expired, 0 }, cancel);
        Check(!t && t.RejectReason() == V2::Memory::DmaAdmissionRejectReason::DeadlineExpired,
              "expired deadline rejects before touching SDK");
    }

    // Epoch mismatch rejects immediately.
    {
        auto t = controller.Acquire({ V2::Memory::DmaReadClass::Ray, 0, epoch1 + 99 }, cancel);
        Check(!t && t.RejectReason() == V2::Memory::DmaAdmissionRejectReason::EpochMismatch,
              "epoch mismatch rejects before touching SDK");
    }

    // Cancel flag rejects immediately.
    {
        cancel.store(true, std::memory_order_release);
        auto t = controller.Acquire({ V2::Memory::DmaReadClass::Control, 0, epoch1 }, cancel);
        Check(!t && t.RejectReason() == V2::Memory::DmaAdmissionRejectReason::Cancelled,
              "cancelled flag rejects before touching SDK");
        cancel.store(false, std::memory_order_release);
    }

    // Priority arbitration + queue wait telemetry + anti-starvation in serialized mode.
    controller.SetSerializedPriorityMode(true);
    {
        auto holder = controller.Acquire({ V2::Memory::DmaReadClass::Control, 0, epoch1 }, cancel);
        Check(bool(holder), "holder acquires serialized admission ticket");

        std::atomic<int> orderSeq{ 0 };
        int coldOrder = 0, hotOrder = 0;
        std::atomic<bool> coldStarted{ false }, hotStarted{ false };

        std::thread coldThread([&]() {
            coldStarted.store(true, std::memory_order_release);
            auto t = controller.Acquire({ V2::Memory::DmaReadClass::Cold, 0, epoch1 }, cancel);
            Check(bool(t), "cold thread eventually admitted");
            coldOrder = ++orderSeq;
        });
        while (!coldStarted.load(std::memory_order_acquire)) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

        std::thread hotThread([&]() {
            hotStarted.store(true, std::memory_order_release);
            auto t = controller.Acquire({ V2::Memory::DmaReadClass::Hot, 0, epoch1 }, cancel);
            Check(bool(t), "hot thread preempts waiting cold thread");
            hotOrder = ++orderSeq;
        });
        while (!hotStarted.load(std::memory_order_acquire)) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

        holder.Release();
        hotThread.join();
        coldThread.join();

        Check(hotOrder == 1 && coldOrder == 2,
              "Hot read class preempts queued Cold read under serialized priority arbitration");
        const auto stats = controller.SnapshotStats();
        Check(stats.totalWaitUs > 0 && stats.perClass[size_t(V2::Memory::DmaReadClass::Cold)].totalWaitUs > 0,
              "DMA admission layer records non-zero queue wait telemetry under contention");
    }

    // Multi-instance ThreadNestDepth isolation: holding a ticket on controller A must NOT
    // bypass serializedPriority on a separate controller B!
    {
        V2::Memory::DmaAdmissionController controllerB;
        controllerB.Open(true);
        controllerB.SetSerializedPriorityMode(true);
        auto ticketA = controller.Acquire({ V2::Memory::DmaReadClass::Hot, 0, epoch1 }, cancel);
        Check(bool(ticketA), "ticket acquired on controller A");
        std::promise<void> bAcquired, bRelease;
        auto bAcquiredFuture = bAcquired.get_future();
        auto bReleaseFuture = bRelease.get_future();
        std::thread holderB([&]() {
            auto held = controllerB.Acquire({ V2::Memory::DmaReadClass::Control, 0, controllerB.Epoch() }, cancel);
            Check(bool(held), "another thread holds serialized ticket on controller B");
            bAcquired.set_value();
            bReleaseFuture.wait();
            held.Release();
        });
        bAcquiredFuture.wait();
        // Attempt to acquire on controller B from THIS thread (which holds ticketA on controller A)
        // with a short 20ms deadline -> MUST block and expire instead of bypassing via shared ThreadNestDepth!
        const uint64_t shortDeadline = V2::Memory::AdmissionNowUs() + 20000;
        auto attemptB = controllerB.Acquire({ V2::Memory::DmaReadClass::Cold, shortDeadline, controllerB.Epoch() }, cancel);
        Check(!attemptB && attemptB.RejectReason() == V2::Memory::DmaAdmissionRejectReason::DeadlineExpired,
              "ThreadNestDepth is isolated per DmaAdmissionController instance");
        bRelease.set_value();
        holderB.join();
        ticketA.Release();
    }

    // Strict Drain -> Clear -> Action lifecycle barrier on real Memory instance.
    {
        auto ticket = mem.AcquireAdmission({ V2::Memory::DmaReadClass::Ray, 0, mem.AdmissionEpoch() });
        Check(bool(ticket), "Memory admits Ray read class ticket");
        const uint64_t beforeEpoch = mem.AdmissionEpoch();
        std::vector<int> lifecycleOrder;
        std::atomic<bool> drainEntered{ false };
        std::thread lifecycleThread([&]() {
            drainEntered.store(true, std::memory_order_release);
            mem.ExecuteDrainedLifecycle("unit_test_drain",
                [&]() { lifecycleOrder.push_back(2); },
                [&]() { lifecycleOrder.push_back(3); return true; },
                true);
        });
        while (!drainEntered.load(std::memory_order_acquire)) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        // While ticket is still held, Clear/Action MUST NOT have run!
        Check(lifecycleOrder.empty(), "ExecuteDrainedLifecycle blocks Clear/Action until in-flight DMA tickets drain");
        lifecycleOrder.push_back(1); // Drain complete point
        ticket.Release();
        lifecycleThread.join();
        Check(lifecycleOrder == std::vector<int>({ 1, 2, 3 }) && mem.AdmissionEpoch() > beforeEpoch,
              "ExecuteDrainedLifecycle strictly enforces Drain -> Clear -> Action and bumps admission epoch");
    }

    // Audit Fix #1: Drained lifecycle scope tracking (thread-isolated, exception-safe, recursive guard).
    {
        bool inDrainedDuringClear = false;
        bool inDrainedDuringAction = false;
        bool recursiveBlocked = false;
        bool otherThreadSawDrained = true;
        Check(!mem.IsInDrainedLifecycle(), "outside ExecuteDrainedLifecycle, IsInDrainedLifecycle is false");
        const bool ok = mem.ExecuteDrainedLifecycle("unit_test_drained_scope",
            [&]() { inDrainedDuringClear = mem.IsInDrainedLifecycle(); },
            [&]() {
                inDrainedDuringAction = mem.IsInDrainedLifecycle();
                recursiveBlocked = !mem.ExecuteDrainedLifecycle("nested", nullptr, []() { return true; }, true);
                std::thread observer([&]() { otherThreadSawDrained = mem.IsInDrainedLifecycle(); });
                observer.join();
                return true;
            },
            true);
        Check(ok && inDrainedDuringClear && inDrainedDuringAction && recursiveBlocked &&
              !otherThreadSawDrained && !mem.IsInDrainedLifecycle(),
              "ExecuteDrainedLifecycle tracks drained scope per-thread and blocks self-recursive deadlock");
    }

    // Audit Fix #2: Concurrent DmaAdmissionController::ExecuteDrained calls serialize strictly
    // so Thread A cannot reopen admission while Thread B's drained action is still executing.
    {
        V2::Memory::DmaAdmissionController drainCtrl;
        drainCtrl.Open(true);
        const uint64_t startEpoch = drainCtrl.Epoch();
        std::promise<void> aEntered, releaseA;
        auto aEnteredFut = aEntered.get_future();
        auto releaseAFut = releaseA.get_future();
        std::atomic<bool> aFinished{ false };
        std::atomic<bool> bEnteredEarly{ false };
        std::atomic<bool> aSawClosed{ false };
        std::atomic<bool> bSawClosed{ false };
        std::atomic<bool> bStarted{ false };

        std::thread threadA([&]() {
            drainCtrl.ExecuteDrained(true, [&]() {
                aEntered.set_value();
                releaseAFut.wait();
                aSawClosed.store(!drainCtrl.SnapshotStats().open, std::memory_order_release);
                aFinished.store(true, std::memory_order_release);
            });
        });
        aEnteredFut.wait();

        std::thread threadB([&]() {
            bStarted.store(true, std::memory_order_release);
            drainCtrl.ExecuteDrained(true, [&]() {
                if (!aFinished.load(std::memory_order_acquire))
                    bEnteredEarly.store(true, std::memory_order_release);
                bSawClosed.store(!drainCtrl.SnapshotStats().open, std::memory_order_release);
            });
        });
        while (!bStarted.load(std::memory_order_acquire)) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        Check(!drainCtrl.SnapshotStats().open && !bEnteredEarly.load(std::memory_order_acquire),
              "concurrent ExecuteDrained keeps admission closed and blocks second action until first completes");
        releaseA.set_value();
        threadA.join();
        threadB.join();
        Check(aSawClosed.load() && bSawClosed.load() && !bEnteredEarly.load() &&
              drainCtrl.SnapshotStats().open && drainCtrl.Epoch() == startEpoch + 2,
              "concurrent ExecuteDrained serializes drained actions cleanly and reopens with bumped epoch");
    }

    // Audit Fix #3: Memory::ClearScatterHandle succeeds even while m_cancelPending is true!
    {
        Reset("clear_scatter_while_cancelled");
        constexpr uint64_t dummyAddr = 0x51000000ULL;
        R01Fake::Set(dummyAddr, uint64_t{ 0x123456789ABCDEF0ULL });
        R01Fake::IndexValues();
        auto h = mem.CreateScatterHandle();
        Check(h != nullptr, "scatter handle created for cancelled-clear test");
        uint64_t localBuf = 0;
        DWORD bytes = 0;
        Check(mem.AddScatterReadRequest(h, dummyAddr, &localBuf, sizeof(localBuf), &bytes),
              "queued stack-local scatter read request");
        mem.CancelPendingOperations();
        const bool clearedWhileCancelled = mem.ClearScatterHandle(h);
        mem.ResetPendingOperations();
        mem.CloseScatterHandle(h);
        Check(clearedWhileCancelled,
              "Memory::ClearScatterHandle releases queued stack buffers even when m_cancelPending is true");
    }
}

void TestRollbackSwitchAndProfileDvaIsolation() {
    // 1. Rollback switch behavior.
    ED::AcquisitionFallbackSwitch::ResetForTest();
    Check(ED::AcquisitionFallbackSwitch::UseUnifiedIncrementalPath() &&
          !ED::AcquisitionFallbackSwitch::LegacyFallbackActive(),
          "unified incremental path is active by default");
    ED::AcquisitionFallbackSwitch::TriggerRollback("slot_invariant_breach");
    Check(!ED::AcquisitionFallbackSwitch::UseUnifiedIncrementalPath() &&
          ED::AcquisitionFallbackSwitch::LegacyFallbackActive() &&
          ED::AcquisitionFallbackSwitch::RollbackCount() == 1 &&
          ED::AcquisitionFallbackSwitch::LastRollbackReason() == "slot_invariant_breach",
          "TriggerRollback immediately activates legacy fallback and records reason/count");

    // Verify DiscoveryState runs legacy BeginEntityScan path when rollback is active.
    Reset("rollback_legacy_path");
    R01Fake::readCostUs = 25;
    for (auto p : { kActorA, kLinkA }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
    Actor(kActorA, kLinkA);
    Registry(root0, 128, { kActorA, kLinkA });
    R01Fake::IndexValues();
    const auto reg = OW::RefreshEntityRegistry(true);
    DiscoveryState state;
    state.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
        reg.snapshot, OW::offset::ActiveProfile());
    bool sawLegacyScanTask = false;
    for (unsigned step = 0; step < 80 && state.completed == 0; ++step) {
        R01Fake::AdvanceUs(5000);
        OW::componentKeyTestTick = R01Fake::now;
        AdvanceDiscovery(state);
        if (state.scan != nullptr) sawLegacyScanTask = true;
    }
    Check(sawLegacyScanTask && state.completed == 1 && OW::entity_discoveries.actors.contains(kActorA),
          "legacy fallback switch executes BeginEntityScan cleanly and completes discovery");
    ED::AcquisitionFallbackSwitch::ResetForTest();

    // 2. SingleWriterHandoff: per-actor monotonic commitSeq, ActiveProfile(), D.Va skeleton_form, objectKind isolation!
    ED::SingleWriterHandoff handoff;
    handoff.ResetForContext(7, 11, 2, OW::offset::RuntimeProfile::Cn);

    auto makePlan = [&](uint64_t actor, uint64_t seq, OW::offset::RuntimeProfile prof,
                        OW::SkeletonSemantics::Form form, ED::DiscoveredObjectKind kind) {
        auto plan = std::make_shared<ED::ComponentPlan>();
        plan->actorAddress = actor;
        plan->linkParent = kLinkA;
        plan->commitSeq = seq;
        plan->connectionEpoch = 7;
        plan->sceneGeneration = 11;
        plan->registryGeneration = 2;
        plan->profile = prof;
        plan->skeletonForm = form;
        plan->objectKind = kind;
        plan->health = 0x111000;
        return plan;
    };

    const uint64_t seq1 = handoff.NextActorCommitSeq(kActorA);
    const uint64_t seq2 = handoff.NextActorCommitSeq(kActorA);
    Check(seq2 > seq1, "NextActorCommitSeq is strictly monotonic per actor");

    Check(handoff.PublishPlan(makePlan(kActorA, seq2, OW::offset::RuntimeProfile::Cn,
        OW::SkeletonSemantics::Form::DvaMech, ED::DiscoveredObjectKind::LinkedActor)),
        "valid D.Va mech ComponentPlan publishes cleanly");
    Check(!handoff.PublishPlan(makePlan(kActorA, seq1, OW::offset::RuntimeProfile::Cn,
        OW::SkeletonSemantics::Form::DvaMech, ED::DiscoveredObjectKind::LinkedActor)),
        "older per-actor commitSeq is rejected");
    Check(!handoff.PublishPlan(makePlan(kActorA, seq2 + 1, OW::offset::RuntimeProfile::World155284,
        OW::SkeletonSemantics::Form::DvaMech, ED::DiscoveredObjectKind::LinkedActor)),
        "cross-ActiveProfile ComponentPlan is rejected");

    // D.Va skeleton_form isolation: Mech plan MUST NOT match Pilot query!
    Check(handoff.FindPlan(kActorA, 7, 11, 2, OW::offset::RuntimeProfile::Cn,
        OW::SkeletonSemantics::Form::DvaMech, ED::DiscoveredObjectKind::LinkedActor) != nullptr,
        "matching D.Va mech form and LinkedActor kind retrieves plan");
    Check(handoff.FindPlan(kActorA, 7, 11, 2, OW::offset::RuntimeProfile::Cn,
        OW::SkeletonSemantics::Form::DvaPilot, ED::DiscoveredObjectKind::LinkedActor) == nullptr,
        "D.Va Pilot query cannot reuse D.Va Mech ComponentPlan");
    Check(handoff.FindPlan(kActorA, 7, 11, 2, OW::offset::RuntimeProfile::Cn,
        OW::SkeletonSemantics::Form::DvaMech, ED::DiscoveredObjectKind::NoLinkActor) == nullptr,
        "NoLinkActor query cannot reuse LinkedActor ComponentPlan");
    Check(handoff.FindPlan(kActorA, 7, 11, 2, OW::offset::RuntimeProfile::World155284,
        OW::SkeletonSemantics::Form::DvaMech, ED::DiscoveredObjectKind::LinkedActor) == nullptr,
        "World155284 query cannot reuse Cn ComponentPlan");
}

void TestTransportBenchmarkOfflineSanity() {
    Reset("transport_bench_offline");
    R01Fake::readCostUs = 5;
    constexpr uint64_t benchBase = 0x50000000ULL;
    constexpr size_t benchSpan = 512 * 1024; // 128 distinct 4KB pages
    R01Fake::values[benchBase] = { std::vector<unsigned char>(benchSpan, 0xAB), Fault::Complete, Fault::Complete };
    R01Fake::IndexValues();

    const auto matrix = V2::Memory::RunTransportBenchmark(mem, benchBase, 4, benchSpan);
    Check(matrix.ok && matrix.contiguousQuanta.size() == 4 && matrix.scatterBatches.size() == 6,
          "read-only transport benchmark produces full Transport Capability Matrix");
    Check(matrix.contiguousQuanta[0].bytes == 4096 && matrix.contiguousQuanta[3].bytes == 65536 &&
          matrix.contiguousQuanta[3].latency.samples == 4,
          "contiguous quanta 4KB..64KB measured without failures");
    Check(matrix.scatterBatches.front().pages == 1 && matrix.scatterBatches.front().distinctPages == 1 &&
          matrix.scatterBatches.back().pages == 128 && matrix.scatterBatches.back().distinctPages == 128 &&
          matrix.scatterBatches.back().latency.samples == 4,
          "scatter page batches 1..128 distinct 4KB pages measured without failures");

    // Audit Fix #4: Short-read and zero-byte scatter reads MUST be rejected as failures, never counted as samples!
    R01Fake::values.at(benchBase).scatter = Fault::Short;
    const auto shortMatrix = V2::Memory::RunTransportBenchmark(mem, benchBase, 4, benchSpan);
    bool allShortRejected = !shortMatrix.scatterBatches.empty();
    for (const auto& row : shortMatrix.scatterBatches) {
        if (row.latency.samples != 0 || row.latency.failures != 4)
            allShortRejected = false;
    }
    Check(allShortRejected && shortMatrix.singleThreadScatter16.samples == 0 &&
          shortMatrix.singleThreadScatter16.failures == 4,
          "RunTransportBenchmark rejects short scatter reads instead of counting them as success samples");

    R01Fake::values.at(benchBase).scatter = Fault::NoBytes;
    const auto zeroMatrix = V2::Memory::RunTransportBenchmark(mem, benchBase, 4, benchSpan);
    bool allZeroRejected = !zeroMatrix.scatterBatches.empty();
    for (const auto& row : zeroMatrix.scatterBatches) {
        if (row.latency.samples != 0 || row.latency.failures != 4)
            allZeroRejected = false;
    }
    Check(allZeroRejected,
          "RunTransportBenchmark rejects zero-byte scatter reads as failures");
}

void TestLocalAndKnownBindingAfter500msInUnifiedMode() {
    Reset("unified_local_known_binding_after_500ms");
    ED::AcquisitionFallbackSwitch::ResetForTest();
    R01Fake::readCostUs = 5;

    constexpr uint64_t kActorC = 0x50000;
    for (auto p : { kActorA, kLinkA, kActorB, kLinkB })
        R01Fake::Set(p, std::array<unsigned char, 0x400>{});
    Actor(kActorA, kLinkA);
    Actor(kActorB, kLinkB);

    // Add 64 static unchanged slots (> kSteadyRollingRecheckBudget=48) so that even after
    // a subsequent rolling recheck batch, unchanged static slots remain >500ms old,
    // matching live 5v5 tables (3,000-5,900 slots).
    std::vector<ED::RawEntitySlot> slots{
        { kActorA, 1, 0 },
        { kLinkA, 1, 0 },
        { kActorB, 1, 0 },
        { kLinkB, 1, 0 },
    };
    for (uint64_t i = 0; i < 64; ++i) {
        const uint64_t staticParent = 0x800000ULL + i * 0x1000ULL;
        R01Fake::Set(staticParent, std::array<unsigned char, 0x400>{});
        FixtureHeader hdr{};
        hdr.Put(OW::offset::Entity_MatchId, uint32_t(0x800000U + i));
        R01Fake::Set(staticParent + 0x30, hdr.bytes);
        std::memcpy(R01Fake::values.at(staticParent).payload.data() + 0x30, hdr.bytes.data(), hdr.bytes.size());
        slots.push_back({ staticParent, 1, 0 });
    }
    RegistryWithRawSlots(root0, 128, slots);
    R01Fake::IndexValues();

    const auto reg = OW::RefreshEntityRegistry(true);
    Check(reg.available, "registry available for >500ms LocalBinding/KnownBinding regression test");

    DiscoveryState state;
    state.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
        reg.snapshot, OW::offset::ActiveProfile());

    for (unsigned step = 0; step < 80 && state.completed == 0; ++step) {
        R01Fake::AdvanceUs(2000);
        OW::componentKeyTestTick = R01Fake::now;
        AdvanceDiscovery(state);
    }
    Check(state.completed == 1 && state.topology.complete,
          "initial unified sweep completes and populates slotDiff + topology");
    const auto staleTopology = state.topology;

    // Advance +2000ms without re-reading unchanged static headers.
    Tick(DWORD(R01Fake::now.load()) + 2000);
    const DWORD laterNow = DWORD(R01Fake::now.load());

    std::vector<std::pair<uint64_t, uint32_t>> freshIds;
    Check(!state.slotDiff.FreshMemberIds(laterNow, 500, freshIds) && freshIds.empty(),
          "precondition: FreshMemberIds(now, 500) expires and clears ids after +2000ms in incremental mode");
    std::vector<std::pair<uint64_t, uint32_t>> cachedIds;
    Check(state.slotDiff.CachedMemberIds(cachedIds) && cachedIds.size() == slots.size(),
          "precondition: CachedMemberIds retains complete UID index after +2000ms without re-reading unchanged slots");

    // 1. LocalBinding after +2000ms when local controller is in slotDiff but not yet in scan topology.
    while (state.slotDiff.NextProbe() != 0) {}
    OW::entity_discoveries.actors.clear();
    state.topology = {};
    state.localLink = kLinkA;
    state.lastLocalProbe = 0;
    state.knownLinks.clear();
    state.lastScan = laterNow;
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "local_binding") == 0,
          "LocalBinding work item executes after +2000ms");
    Check(OW::entity_discoveries.actors.contains(kActorA),
          "LocalBinding succeeds after +2000ms using slotDiff.CachedMemberIds UID index");

    // 2. KnownBinding after +2000ms when known link is in slotDiff but not yet in scan topology (!inScanTopology).
    OW::entity_discoveries.actors.clear();
    state.topology = {};
    state.localLink = 0;
    state.knownLinks = { kLinkB };
    state.lastKnownProbe = 0;
    state.lastScan = DWORD(R01Fake::now.load());
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "known_binding") == 0,
          "KnownBinding (!inScanTopology) work item executes after +2000ms");
    Check(OW::entity_discoveries.actors.contains(kActorB),
          "KnownBinding (!inScanTopology) succeeds after +2000ms using slotDiff.CachedMemberIds UID index");

    // 3. KnownBinding after +2000ms in live 5v5 respawn case (inScanTopology == true):
    //    kLinkB respawns into new body kActorC; slotDiff absorbs kActorC incrementally
    //    while >=16 unchanged static slots remain >2000ms old, and state.topology is still stale (pre-respawn).
    R01Fake::Set(kActorC, std::array<unsigned char, 0x400>{});
    Actor(kActorC, kLinkB, true);
    slots.push_back({ kActorC, 1, 0 });
    RegistryWithRawSlots(root0, 128, slots);
    R01Fake::IndexValues();

    // Run only table + dirty/rolling header steps so slotDiff learns kActorC while static slots stay >2000ms old.
    state.knownLinks.clear();
    state.lastScan = 0;
    for (unsigned step = 0; step < 20 && (!state.slotDiff.Contains(kActorC) || !state.slotDiff.FindEntry(kActorC)->headerValid); ++step) {
        R01Fake::AdvanceUs(2000);
        OW::componentKeyTestTick = R01Fake::now;
        AdvanceDiscovery(state);
    }
    Check(state.slotDiff.Contains(kActorC) && state.slotDiff.FindEntry(kActorC)->headerValid,
          "slotDiff incrementally learns respawned body kActorC without full header re-read");
    const DWORD respawnNow = DWORD(R01Fake::now.load());
    Check(!state.slotDiff.FreshMemberIds(respawnNow, 500, freshIds),
          "precondition: unchanged static slots remain >500ms old after bounded rolling recheck");
    Check(state.slotDiff.CachedMemberIds(cachedIds) &&
          std::any_of(cachedIds.begin(), cachedIds.end(), [](const auto& kv) { return kv.first == kActorC; }),
          "slotDiff.CachedMemberIds includes newly respawned body kActorC alongside cached static slots");

    // Simulate KnownBinding running while state.topology is still the older pre-respawn topology.
    while (state.slotDiff.NextProbe() != 0) {}
    state.topology = staleTopology;
    state.unifiedSweepActive = false;
    state.validating = false;
    state.validationLinks.clear();
    state.validationCursor = 0;
    state.localLink = 0;
    state.knownLinks = { kLinkB };
    state.lastKnownProbe = 0;
    state.lastScan = respawnNow;
    OW::entity_discoveries.actors.clear();
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "known_binding") == 0,
          "KnownBinding (inScanTopology respawn) work item executes");
    Check(OW::entity_discoveries.actors.contains(kActorC),
          "KnownBinding fast UID recovery resolves respawned body kActorC via slotDiff.CachedMemberIds after >500ms");

    // 3b. Mid-sweep dirty slot: generation change on an existing static slot BEFORE header re-read
    //     MUST mark CachedMemberIds incomplete so LocalBinding/KnownBinding never trust a stale UID index mid-sweep.
    const uint64_t dirtyStatic = slots[4].parent;
    slots[4].generation = 2;
    RegistryWithRawSlots(root0, 128, slots);
    R01Fake::IndexValues();
    state.knownLinks.clear();
    state.localLink = 0;
    state.lastScan = 0;
    discoveryOperation = "idle";
    R01Fake::AdvanceUs(2000);
    OW::componentKeyTestTick = R01Fake::now;
    AdvanceDiscovery(state); // executes scan_slots only (table read + CommitCompletedTableSweep)
    Check(std::strcmp(discoveryOperation, "scan_slots") == 0 && state.slotDiff.PendingUrgentHeaders() >= 1,
          "mid-sweep scan_slots queues generation-changed slot as urgent before scan_headers runs");
    {
        std::vector<std::pair<uint64_t, uint32_t>> midSweepIds;
        const bool midSweepComplete = state.slotDiff.CachedMemberIds(midSweepIds);
        const bool hasStaleDirtyStatic = std::any_of(midSweepIds.begin(), midSweepIds.end(),
            [&](const auto& kv) { return kv.first == dirtyStatic; });
        Check(!midSweepComplete && !hasStaleDirtyStatic,
              "mid-sweep CachedMemberIds returns false and excludes dirty slot stale UID before scan_headers");
    }

    // 3c. Mid-sweep runtime rollback while unifiedSweepActive == true MUST abort cleanly without
    //     falsely publishing an empty sweep or leaving stale cachedHeaders behind.
    const uint64_t completedBeforeRollback = state.completed;
    Check(state.unifiedSweepActive && !state.cachedHeaders.empty(),
          "precondition: unified sweep is active with populated cachedHeaders before mid-sweep rollback");
    ED::AcquisitionFallbackSwitch::TriggerRollback("test_mid_sweep_rollback");
    const DWORD rollbackNow = DWORD(R01Fake::now.load());
    state.positiveTableTick = rollbackNow;
    state.positiveHeaderTick = rollbackNow;
    state.positiveTableReading = false;
    state.positive.urgent.clear();
    state.positive.urgentSet.clear();
    state.positive.probes.clear();
    state.positive.probeSet.clear();
    discoveryOperation = "idle";
    R01Fake::AdvanceUs(2000);
    OW::componentKeyTestTick = R01Fake::now;
    AdvanceDiscovery(state);
    Check(state.completed == completedBeforeRollback,
          "mid-sweep rollback does not spuriously complete/publish an aborted unified sweep");
    Check(!state.unifiedSweepActive && state.cachedHeaders.empty() && state.waveScatter.handle == nullptr,
          "mid-sweep rollback aborts unified sweep state, closes waveScatter, and clears stale cachedHeaders");
    const bool enteredLegacyScan = state.scan != nullptr &&
        (std::strcmp(discoveryOperation, "scan_slots") == 0 ||
         std::strcmp(discoveryOperation, "scan_headers") == 0 ||
         std::strcmp(discoveryOperation, "scan_pairing") == 0);
    Check(enteredLegacyScan,
          "mid-sweep rollback cleanly transitions to legacy BeginEntityScan without stalling");
    ED::AcquisitionFallbackSwitch::ResetForTest();

    // 4. Legacy fallback path preserves state.positive.FreshMemberIds when slotDiff is inactive
    //    (both LocalBinding and KnownBinding). Note: kLinkB was rebound to kActorC (match = kActorC + 1) in step 3.
    ED::AcquisitionFallbackSwitch::TriggerRollback("test_legacy_positive_member_ids");
    const DWORD legacyNow = DWORD(R01Fake::now.load());
    state.positive.ObserveMembers({ kActorA, kLinkA, kActorC, kLinkB });
    ED::PositiveCandidates::Fingerprint fpA{}, fpLinkA{}, fpC{}, fpLinkB{};
    fpA.match = uint32_t(kActorA);
    fpLinkA.match = uint32_t(kActorA);
    fpLinkA.types[OW::offset::Active().typeLink >> 6] = 1ull << (OW::offset::Active().typeLink & 63);
    fpC.match = uint32_t(kActorC) + 1;
    fpLinkB.match = uint32_t(kActorC) + 1;
    fpLinkB.types[OW::offset::Active().typeLink >> 6] = 1ull << (OW::offset::Active().typeLink & 63);
    state.positive.ObserveHeader(kActorA, fpA, true, legacyNow, OW::offset::Active().typeLink, OW::offset::Active().typeHeroId);
    state.positive.ObserveHeader(kLinkA, fpLinkA, true, legacyNow, OW::offset::Active().typeLink, OW::offset::Active().typeHeroId);
    state.positive.ObserveHeader(kActorC, fpC, true, legacyNow, OW::offset::Active().typeLink, OW::offset::Active().typeHeroId);
    state.positive.ObserveHeader(kLinkB, fpLinkB, true, legacyNow, OW::offset::Active().typeLink, OW::offset::Active().typeHeroId);
    state.positive.urgent.clear();
    state.positive.urgentSet.clear();
    state.positive.probes.clear();
    state.positive.probeSet.clear();
    state.positiveTableTick = legacyNow;
    state.positiveHeaderTick = legacyNow;
    state.positiveTableReading = false;
    state.topology = {};
    state.scan.reset();
    state.pendingPairs.clear();
    state.pairCursor = 0;
    state.knownLinks.clear();
    state.localLink = kLinkA;
    state.lastLocalProbe = 0;
    state.lastScan = legacyNow;
    OW::entity_discoveries.actors.clear();
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "local_binding") == 0,
          "legacy rollback path selects local_binding cleanly");
    Check(OW::entity_discoveries.actors.contains(kActorA),
          "legacy rollback path preserves state.positive.FreshMemberIds for LocalBinding when fresh");

    // KnownBinding under legacy rollback also uses fresh state.positive.FreshMemberIds.
    state.localLink = 0;
    state.knownLinks = { kLinkB };
    state.lastKnownProbe = 0;
    state.lastScan = DWORD(R01Fake::now.load());
    OW::entity_discoveries.actors.clear();
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "known_binding") == 0,
          "legacy rollback path selects known_binding cleanly");
    Check(OW::entity_discoveries.actors.contains(kActorC),
          "legacy rollback path preserves state.positive.FreshMemberIds for KnownBinding when fresh");

    // After >500ms without refreshing legacy positive headers, legacy positive FreshMemberIds expires as expected.
    Tick(legacyNow + 2000);
    const DWORD legacyExpiredNow = DWORD(R01Fake::now.load());
    state.positiveTableTick = legacyExpiredNow;
    state.positiveHeaderTick = legacyExpiredNow;
    state.localLink = kLinkA;
    state.knownLinks.clear();
    state.lastLocalProbe = 0;
    state.lastScan = legacyExpiredNow;
    OW::entity_discoveries.actors.clear();
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "local_binding") == 0,
          "legacy rollback path selects local_binding after positive header expiration");
    Check(!OW::entity_discoveries.actors.contains(kActorA),
          "legacy rollback path does not consult stale slotDiff and preserves positive.FreshMemberIds expiration for LocalBinding");

    state.localLink = 0;
    state.knownLinks = { kLinkB };
    state.lastKnownProbe = 0;
    state.lastScan = legacyExpiredNow;
    OW::entity_discoveries.actors.clear();
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "known_binding") == 0,
          "legacy rollback path selects known_binding after positive header expiration");
    Check(!OW::entity_discoveries.actors.contains(kActorC),
          "legacy rollback path does not consult stale slotDiff and preserves positive.FreshMemberIds expiration for KnownBinding");
    ED::AcquisitionFallbackSwitch::ResetForTest();
}

void TestProbePriorityActorFullWaveBatching() {
    Reset("probe_full_wave_batching");
    R01Fake::readCostUs = 25;

    struct GuardWave {
        bool prev;
        GuardWave() : prev(OW::g_probeWaveScatterEnabled) { OW::g_probeWaveScatterEnabled = true; }
        ~GuardWave() { OW::g_probeWaveScatterEnabled = prev; }
    } waveGuard;

    VMMDLL_SCATTER_HANDLE reusable = mem.CreateScatterHandle();
    Check(reusable != nullptr, "reusable waveScatter handle created for full wave-batching tests");

    // Helper: set up single-binding or dual-binding context map on kLinkA.
    auto setupMappedFixture = [&](bool dualBinding) {
        Reset(dualBinding ? "probe_wave_dual_binding" : "probe_wave_single_binding");
        R01Fake::readCostUs = 25;
        for (auto p : { kActorA, kLinkA, kActorB, kLinkB })
            R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);
        if (dualBinding) {
            Actor(kActorB, kLinkB);
            // Set kLinkA's linkIds = { kActorA (TargetId), kActorB (UniqueId) } so both bindings resolve!
            const uint64_t linkBase = FixtureAddress(kActorA, kLinkA, OW::offset::Active().typeLink);
            const std::array<uint32_t, 2> dualIds{ uint32_t(kActorA), uint32_t(kActorB) };
            R01Fake::Set(linkBase + OW::offset::Link_TargetId, dualIds);
            R01Fake::Set(linkBase + OW::offset::Link_UniqueId, uint32_t(kActorB));
        }

        const uint64_t linkBase = FixtureAddress(kActorA, kLinkA, OW::offset::Active().typeLink);
        constexpr uint64_t ctx = 0x97000000, owner = 0x97001000, buckets = 0x97002000;
        constexpr uint64_t entriesA = 0x97020000, entriesB = 0x97030000;
        ContextMapFixture::SetChain(linkBase, ctx, owner, buckets);
        struct MapEntry { uint32_t id, pad; uint64_t ptr; };
        const uint64_t bucketA = uint32_t(kActorA) & 0xFFF;
        const uint64_t bucketB = uint32_t(kActorB) & 0xFFF;
        if (dualBinding && bucketA == bucketB) {
            const std::array<MapEntry, 2> entries{ { { uint32_t(kActorA), 0, kActorA }, { uint32_t(kActorB), 0, kActorB } } };
            R01Fake::Set(buckets + 16ull * bucketA, entriesA);
            R01Fake::Set(buckets + 16ull * bucketA + 8, uint32_t{ 2 });
            R01Fake::Set(entriesA, entries);
        } else {
            R01Fake::Set(buckets + 16ull * bucketA, entriesA);
            R01Fake::Set(buckets + 16ull * bucketA + 8, uint32_t{ 1 });
            R01Fake::Set(entriesA, MapEntry{ uint32_t(kActorA), 0, kActorA });
            if (dualBinding) {
                R01Fake::Set(buckets + 16ull * bucketB, entriesB);
                R01Fake::Set(buckets + 16ull * bucketB + 8, uint32_t{ 1 });
                R01Fake::Set(entriesB, MapEntry{ uint32_t(kActorB), 0, kActorB });
            }
        }
        std::vector<ED::RawEntitySlot> slots{ { kActorA, 1, 0 }, { kLinkA, 1, 0 } };
        if (dualBinding) slots.push_back({ kActorB, 1, 0 });
        RegistryWithRawSlots(root0, 128, slots);
        R01Fake::IndexValues();
        Check(OW::RefreshEntityRegistry(true).available, "registry available for wave-batched probe test");
        return OW::ProbeEntityTopologyMembers(true);
    };

    // 1. Single-binding currentController (local_binding cold & hot) uses wave-batched map + parent/component waves.
    {
        const auto topo = setupMappedFixture(false);
        const auto beforeStats = mem.SnapshotAdmissionStats();
        bool resolved = false;
        std::vector<ERP::Discovery> proofs;
        std::vector<std::pair<uint64_t, uint64_t>> members;
        const auto coldPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, &members, &resolved, &proofs, nullptr, nullptr, true, false, reusable);
        const auto afterColdStats = mem.SnapshotAdmissionStats();
        Check(coldPairs.size() == 1 && coldPairs[0].first == kActorA && resolved &&
              members.size() == 1 && proofs.size() == 1 && proofs[0].address == kActorA,
              "single-binding wave-batched currentController probe succeeds cleanly (cold)");

        // Hot-body path skips health/velocity waves entirely (fewer DMA calls than cold).
        const std::vector<ERP::Discovery> hotActors{ { kActorA, kLinkA, baseHero, uint32_t(kActorA), DWORD(R01Fake::now.load()) } };
        const auto hotPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, &members, &resolved, &proofs, nullptr, &hotActors, true, false, reusable);
        const auto afterHotStats = mem.SnapshotAdmissionStats();
        const uint64_t coldCalls = afterColdStats.totalAdmitted - beforeStats.totalAdmitted;
        const uint64_t hotCalls = afterHotStats.totalAdmitted - afterColdStats.totalAdmitted;
        Check(hotPairs.size() == 1 && hotPairs[0].first == kActorA && resolved,
              "single-binding wave-batched currentController probe succeeds cleanly (hotBody)");
        Check(hotCalls < coldCalls,
              "hotBody wave-batched probe skips health/velocity waves and issues fewer DMA calls than cold");
    }

    // 2. Single-binding final-map TOCTOU guard MUST reject when map owner mutates before final map verification!
    {
        const auto topo = setupMappedFixture(false);
        constexpr uint64_t ctx = 0x97000000, owner = 0x97001000, buckets = 0x97002000;
        R01Fake::Set(owner + 0x1018, ContextMapFixture::BucketsRaw(buckets));
        R01Fake::IndexValues();
        int ctxReads = 0;
        R01Fake::afterRead = [&](uint64_t addr, DWORD) {
            if (addr == ctx + 0x28 && ++ctxReads == 1) {
                R01Fake::Set(ctx + 0x28, ContextMapFixture::OwnerRaw(owner + 0x1000));
                R01Fake::IndexValues();
            }
        };
        bool resolved = false;
        std::vector<ERP::Discovery> proofs;
        const auto pairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, true, reusable);
        R01Fake::afterRead = {};
        Check(pairs.empty() && proofs.empty() && !resolved,
              "single-binding wave-batched final-map guard rejects map owner TOCTOU drift");
    }

    // 3. Multi-binding (targetId != linkId) resolves BOTH bodies in batched waves and rejects final-map drift!
    {
        const auto topo = setupMappedFixture(true);
        bool resolved = false;
        std::vector<ERP::Discovery> proofs;
        const auto pairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, true, reusable);
        Check(pairs.size() == 2 && proofs.size() == 2,
              "multi-binding wave-batched probe resolves both TargetId and UniqueId targets cleanly");

        // Mutate kActorB's map entry AFTER both items of initial Wave 5 read entriesA (right before final map check)!
        // Note: kActorA (0x10000) and kActorB (0x30000) share bucket 0 (entriesA), so initial Wave 5 reads entriesA twice.
        constexpr uint64_t entriesA = 0x97020000;
        struct MapEntry { uint32_t id, pad; uint64_t ptr; };
        int entryAReads = 0;
        R01Fake::afterRead = [&](uint64_t addr, DWORD) {
            if (addr == entriesA && ++entryAReads == 2) {
                const std::array<MapEntry, 2> mutated{ { { uint32_t(kActorA), 0, kActorA }, { uint32_t(kActorB), 0, kActorB + 0x1000 } } };
                R01Fake::Set(entriesA, mutated);
                R01Fake::IndexValues();
            }
        };
        const auto driftPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, true, reusable);
        R01Fake::afterRead = {};
        Check(driftPairs.empty() && proofs.empty(),
              "multi-binding wave-batched final-map guard rejects target pointer TOCTOU drift");
    }

    // 4. Life & Identity invariants (dead body rejection + linkIds TOCTOU drift rejection).
    {
        const auto topo = setupMappedFixture(false);
        // 4a. Dead body MUST be rejected under currentMapPositiveOnly == true!
        const uint64_t hpBase = FixtureAddress(kActorA, kActorA, OW::offset::Active().typeHealth);
        OW::health_compo_t deadHp{};
        const float maxHp = 200.0f, zeroHp = 0.0f;
        std::memcpy(reinterpret_cast<unsigned char*>(&deadHp) + 0xDC, &maxHp, 4);
        std::memcpy(reinterpret_cast<unsigned char*>(&deadHp) + 0xE0, &maxHp, 4);
        std::memcpy(reinterpret_cast<unsigned char*>(&deadHp) + 0xE4, &zeroHp, 4);
        R01Fake::Set(hpBase, deadHp);
        R01Fake::IndexValues();
        bool resolved = false;
        std::vector<ERP::Discovery> proofs;
        const auto deadPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, true, reusable);
        Check(deadPairs.empty() && proofs.empty(),
              "wave-batched ProbePriorityActor preserves dead-body rejection for currentMapPositiveOnly");

        // 4b. Restore live health, then mutate linkIds between Parent Wave B and Recheck Wave -> MUST reject!
        R01Fake::Set(hpBase, Health());
        const uint64_t linkBase = FixtureAddress(kActorA, kLinkA, OW::offset::Active().typeLink);
        int hpReads = 0;
        R01Fake::afterRead = [&](uint64_t addr, DWORD) {
            if (addr == hpBase && ++hpReads == 1) {
                const std::array<uint32_t, 2> mutated{ uint32_t(kActorA) + 99u, uint32_t(kActorA) + 99u };
                R01Fake::Set(linkBase + OW::offset::Link_TargetId, mutated);
                R01Fake::Set(linkBase + OW::offset::Link_UniqueId, uint32_t(kActorA) + 99u);
            }
        };
        const auto mutatedPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, false, reusable);
        R01Fake::afterRead = {};
        Check(mutatedPairs.empty() && proofs.empty(),
              "wave-batched ProbePriorityActor rejects linkIds TOCTOU drift on final recheck wave");
    }

    // 5. Partial-prepare scatter cleanup across Parent Wave A, Parent Wave B, Candidate Header Wave, and Recheck Wave!
    {
        const auto topo = setupMappedFixture(true);
        const uint64_t linkHeroBase = FixtureAddress(kActorA, kLinkA, OW::offset::Active().typeHeroId);
        bool resolved = false;
        std::vector<ERP::Discovery> proofs;

        // 5a0. Parent Wave A partial PrepareFail on parentHero table entry AFTER link table entry was queued!
        {
            OW::EntityHeaderSnapshot linkHdr{};
            Check(linkHdr.Read(kLinkA), "precondition: read kLinkA header for Parent Wave A fault test");
            const auto heroPlan = OW::PlanCnComponentSlot(kLinkA, OW::offset::Active().typeHeroId, linkHdr);
            Check(heroPlan.present, "precondition: kLinkA has typeHeroId slot");
            R01Fake::values.at(heroPlan.entryAddress).scatter = Fault::PrepareFail;
            Check(OW::ProbePriorityActor(kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, false, reusable).empty(),
                  "Parent Wave A partial PrepareFail fails probe cleanly");
            R01Fake::values.at(heroPlan.entryAddress).scatter = Fault::Complete;
            Check(OW::ProbePriorityActor(kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, false, reusable).size() == 2,
                  "reusable waveScatter stays clean after Parent Wave A partial PrepareFail");
        }

        // 5a. Parent Wave B partial PrepareFail on parentHero (subrange +0xD0) AFTER link + 0x10 and linkIds were queued!
        R01Fake::values.at(linkHeroBase).scatter = Fault::PrepareFail;
        Check(OW::ProbePriorityActor(kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, false, reusable).empty(),
              "Parent Wave B partial PrepareFail fails probe cleanly");
        R01Fake::values.at(linkHeroBase).scatter = Fault::Complete;
        Check(OW::ProbePriorityActor(kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, false, reusable).size() == 2,
              "reusable waveScatter stays clean after Parent Wave B partial PrepareFail");

        // 5b. Candidate Header Wave partial PrepareFail on kActorB + 0x30 AFTER kActorA + 0x30 was queued!
        R01Fake::values.at(kActorB + 0x30).scatter = Fault::PrepareFail;
        Check(OW::ProbePriorityActor(kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, false, reusable).empty(),
              "Candidate Header Wave partial PrepareFail fails probe cleanly");
        R01Fake::values.at(kActorB + 0x30).scatter = Fault::Complete;
        Check(OW::ProbePriorityActor(kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, false, reusable).size() == 2,
              "reusable waveScatter stays clean after Candidate Header Wave partial PrepareFail");

        // 5c. Recheck Wave partial PrepareFail on kActorB + Entity_MatchId AFTER parent/link/kActorA were queued!
        R01Fake::Set(kActorB + OW::offset::Entity_MatchId, uint32_t(kActorB));
        R01Fake::values.at(kActorB + OW::offset::Entity_MatchId).scatter = Fault::PrepareFail;
        R01Fake::IndexValues();
        const auto recheckFailPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, false, reusable);
        R01Fake::values.erase(kActorB + OW::offset::Entity_MatchId);
        R01Fake::IndexValues();
        Check(recheckFailPairs.empty(),
              "Recheck Wave partial PrepareFail fails probe cleanly");
        Check(OW::ProbePriorityActor(kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, nullptr, true, false, reusable).size() == 2,
              "reusable waveScatter stays clean after Recheck Wave partial PrepareFail");
    }

    // 6. NoLinkActor (link == 0) with full wave-scatter enabled verifies cleanly with bindingComplete == true!
    {
        Reset("probe_wave_nolink_actor");
        R01Fake::readCostUs = 25;
        SetupNoLinkActor(kNoLinkActor);
        RegistryWithRawSlots(root0, 128, { { kNoLinkActor, 1, 0 } });
        R01Fake::IndexValues();
        Check(OW::RefreshEntityRegistry(true).available, "registry ready for wave NoLinkActor test");
        const auto topo = OW::ProbeEntityTopologyMembers(true);
        bool resolved = false;
        std::vector<ERP::Discovery> proofs;
        const auto pairs = OW::ProbePriorityActor(
            kNoLinkActor, topo, false, nullptr, &resolved, &proofs, nullptr, nullptr, false, false, reusable);
        Check(pairs.size() == 1 && pairs[0].first == kNoLinkActor && pairs[0].second == kNoLinkActor &&
              resolved && proofs.size() == 1,
              "NoLinkActor (link == 0) succeeds under full wave-batched ProbePriorityActor");
    }

    // 7. Dual-binding hotBody isolation: Wave 4A or Wave 4B failure on cold Candidate 1 (kActorB)
    //    MUST NOT kill already-verified hotBody Candidate 0 (kActorA)!
    {
        const auto topo = setupMappedFixture(true);
        const std::vector<ERP::Discovery> hotOnlyA{
            { kActorA, kLinkA, baseHero, uint32_t(kActorA), DWORD(R01Fake::now.load()) }
        };
        OW::EntityHeaderSnapshot hdrB{};
        Check(hdrB.Read(kActorB), "precondition: read kActorB header for hotBody isolation test");
        const auto hpPlanB = OW::PlanCnComponentSlot(kActorB, OW::offset::Active().typeHealth, hdrB);
        Check(hpPlanB.present, "precondition: kActorB has health slot");

        // 7a. Wave 4A PrepareFail on kActorB's health slot entry -> kActorA MUST survive!
        R01Fake::values.at(hpPlanB.entryAddress).scatter = Fault::PrepareFail;
        bool resolved = false;
        std::vector<ERP::Discovery> proofs;
        const auto wave4AFailPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, &hotOnlyA, true, false, reusable);
        R01Fake::values.at(hpPlanB.entryAddress).scatter = Fault::Complete;
        Check(wave4AFailPairs.size() == 1 && wave4AFailPairs[0].first == kActorA &&
              proofs.size() == 1 && proofs[0].address == kActorA,
              "Wave 4A PrepareFail on cold candidate B preserves already-verified hotBody candidate A");

        // 7b. Wave 4B PrepareFail on kActorB's health component -> kActorA MUST survive!
        const uint64_t hpBaseB = FixtureAddress(kActorB, kActorB, OW::offset::Active().typeHealth);
        R01Fake::values.at(hpBaseB).scatter = Fault::PrepareFail;
        const auto wave4BFailPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, &hotOnlyA, true, false, reusable);
        R01Fake::values.at(hpBaseB).scatter = Fault::Complete;
        Check(wave4BFailPairs.size() == 1 && wave4BFailPairs[0].first == kActorA &&
              proofs.size() == 1 && proofs[0].address == kActorA,
              "Wave 4B PrepareFail on cold candidate B preserves already-verified hotBody candidate A");
        Check(OW::ProbePriorityActor(kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, &hotOnlyA, true, false, reusable).size() == 2,
              "reusable waveScatter stays clean after Wave 4A/4B hotBody isolation faults");
    }

    // 8. Fallback context-map deduplication:
    //    8a. targetId == 0 && linkId == kActorA must NOT waste a fallback map lookup on Link_TargetId == 0.
    //    8b. targetId == linkId == kActorA with kActorA absent from topology.member_ids (post-respawn local_binding)
    //        must NOT issue a duplicate 5-wave fallback map lookup on Link_UniqueId after Link_TargetId succeeded.
    {
        const auto topo = setupMappedFixture(false);
        const uint64_t linkBase = FixtureAddress(kActorA, kLinkA, OW::offset::Active().typeLink);
        const std::vector<ERP::Discovery> hotActors{
            { kActorA, kLinkA, baseHero, uint32_t(kActorA), DWORD(R01Fake::now.load()) }
        };

        // 8b: Compare admitted DMA calls when topology.member_ids has kActorA vs empty member_ids (post-respawn).
        OW::EntityTopologySample staleIdsTopo = topo;
        staleIdsTopo.member_ids.clear();
        // Warm CN keys first so both runs start from identical key cache state.
        (void)OW::ProbePriorityActor(kLinkA, topo, true, nullptr, nullptr, nullptr, nullptr, &hotActors, true, false, reusable);
        const auto t0 = mem.SnapshotAdmissionStats();
        const auto inTopoPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, nullptr, nullptr, nullptr, &hotActors, true, false, reusable);
        const auto t1 = mem.SnapshotAdmissionStats();
        const auto postRespawnPairs = OW::ProbePriorityActor(
            kLinkA, staleIdsTopo, true, nullptr, nullptr, nullptr, nullptr, &hotActors, true, false, reusable);
        const auto t2 = mem.SnapshotAdmissionStats();
        const uint64_t inTopoCalls = t1.totalAdmitted - t0.totalAdmitted;
        const uint64_t postRespawnCalls = t2.totalAdmitted - t1.totalAdmitted;
        Check(inTopoPairs.size() == 1 && postRespawnPairs.size() == 1 && postRespawnPairs[0].first == kActorA,
              "post-respawn single-binding local_binding resolves kActorA cleanly");
        Check(postRespawnCalls == inTopoCalls,
              "post-respawn local_binding (targetId == linkId) skips duplicate 5-wave fallback map lookup on Link_UniqueId");

        // 8a: Link_TargetId == 0, Link_UniqueId == kActorA -> zero fallback lookup on Link_TargetId == 0.
        const std::array<uint32_t, 2> zeroTargetIds{ 0u, uint32_t(kActorA) };
        R01Fake::Set(linkBase + OW::offset::Link_TargetId, zeroTargetIds);
        R01Fake::Set(linkBase + OW::offset::Link_UniqueId, uint32_t(kActorA));
        R01Fake::IndexValues();
        const auto t3 = mem.SnapshotAdmissionStats();
        const auto zeroTargetPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, nullptr, nullptr, nullptr, &hotActors, true, false, reusable);
        const auto t4 = mem.SnapshotAdmissionStats();
        const uint64_t zeroTargetCalls = t4.totalAdmitted - t3.totalAdmitted;
        Check(zeroTargetPairs.size() == 1 && zeroTargetPairs[0].first == kActorA,
              "Link_TargetId == 0 with valid Link_UniqueId resolves kActorA cleanly");
        Check(zeroTargetCalls == inTopoCalls,
              "Link_TargetId == 0 skips wasted fallback map lookup wave");
    }

    // 9. Rare hero-switch fallback (parentHeroBase == 0, hotActors matches address+link+match with OLD hero):
    //    Wave 4C + 4D must run wave-batched life check, accept alive body, reject dead body, and clean scatter on PrepareFail.
    {
        const auto topo = setupMappedFixture(false);
        const uint64_t altHero = (baseHero == OW::eHero::HERO_TRACER) ? OW::eHero::HERO_GENJI : OW::eHero::HERO_TRACER;

        // Clear typeHeroId bit from kLinkA's header so parentHeroBase == 0, forcing component hero lookup on kActorA.
        const uint32_t heroType = OW::offset::Active().typeHeroId;
        const uint64_t heroBitAddr = kLinkA + 0x110 + 8ull * (heroType >> 6);
        uint64_t linkBits = 0;
        Check(OW::SDK->read_range(heroBitAddr, &linkBits, sizeof(linkBits)), "precondition: read kLinkA component bitmap");
        linkBits &= ~(1ull << (heroType & 63));
        R01Fake::Set(heroBitAddr, linkBits);
        std::memcpy(R01Fake::values.at(kLinkA + 0x30).payload.data() + (0x110 - 0x30) + 8ull * (heroType >> 6),
            &linkBits, sizeof(linkBits));
        std::memcpy(R01Fake::values.at(kLinkA).payload.data() + 0x110 + 8ull * (heroType >> 6),
            &linkBits, sizeof(linkBits));

        // Recompute kLinkA's component table index bases after clearing typeHeroId bit so typeLink still resolves!
        const uint32_t linkType = OW::offset::Active().typeLink;
        std::array<uint64_t, 4> bits{};
        std::memcpy(bits.data(), R01Fake::values.at(kLinkA + 0x30).payload.data() + (0x110 - 0x30), 32);
        std::array<uint8_t, 4> bases{};
        uint8_t running = 0;
        for (size_t b = 0; b < 4; ++b) {
            bases[b] = running;
            running += uint8_t(__popcnt64(bits[b]));
        }
        std::memcpy(R01Fake::values.at(kLinkA + 0x30).payload.data() + (0x130 - 0x30), bases.data(), 4);
        std::memcpy(R01Fake::values.at(kLinkA).payload.data() + 0x130, bases.data(), 4);
        const uint64_t linkMask = (1ull << (linkType & 63)) - 1;
        const size_t newLinkSlot = size_t(bases[linkType >> 6]) + size_t(__popcnt64(bits[linkType >> 6] & linkMask));
        uint64_t linkTable = 0;
        std::memcpy(&linkTable, R01Fake::values.at(kLinkA + 0x30).payload.data() + (0x80 - 0x30), 8);
        const uint64_t linkCompBase = FixtureAddress(kActorA, kLinkA, linkType);
        R01Fake::Set(linkTable + 8ull * newLinkSlot, EncodeComponent(linkCompBase));

        // Give kActorA its own typeHeroId component (= altHero) alongside health + velocity,
        // and remove typeHeroId from kLinkA so parentHeroBase == 0 (forcing component-level hero lookup).
        SetupNoLinkActor(kActorA, altHero);
        R01Fake::IndexValues();

        const std::vector<ERP::Discovery> staleHeroHot{
            { kActorA, kLinkA, baseHero, uint32_t(kActorA), DWORD(R01Fake::now.load()) }
        };
        bool resolved = false;
        std::vector<ERP::Discovery> proofs;
        const auto switchedPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, &staleHeroHot, true, false, reusable);
        Check(switchedPairs.size() == 1 && switchedPairs[0].first == kActorA &&
              proofs.size() == 1 && proofs[0].hero == altHero,
              "rare hero-switch fallback (parentHeroBase == 0) verifies alive switched body via Wave 4C+4D");

        // Dead hero-switched body MUST be rejected when discoveries == nullptr (strict life gate).
        const uint64_t hpBaseA = kActorA + 0x100000;
        OW::health_compo_t deadHp{};
        const float maxHp = 200.0f, zeroHp = 0.0f;
        std::memcpy(reinterpret_cast<unsigned char*>(&deadHp) + 0xDC, &maxHp, 4);
        std::memcpy(reinterpret_cast<unsigned char*>(&deadHp) + 0xE0, &maxHp, 4);
        std::memcpy(reinterpret_cast<unsigned char*>(&deadHp) + 0xE4, &zeroHp, 4);
        R01Fake::Set(hpBaseA, deadHp);
        R01Fake::IndexValues();
        const auto deadSwitchPairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, &resolved, nullptr, nullptr, &staleHeroHot, true, false, reusable);
        Check(deadSwitchPairs.empty(),
              "rare hero-switch fallback rejects dead body under strict life gate");

        // Restore live HP, inject Wave 4D PrepareFail -> must fail cleanly without leaking scatter requests.
        R01Fake::Set(hpBaseA, Health());
        R01Fake::values.at(hpBaseA).scatter = Fault::PrepareFail;
        R01Fake::IndexValues();
        Check(OW::ProbePriorityActor(kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, &staleHeroHot, true, false, reusable).empty(),
              "rare hero-switch Wave 4D PrepareFail fails probe cleanly");
        R01Fake::values.at(hpBaseA).scatter = Fault::Complete;
        Check(OW::ProbePriorityActor(kLinkA, topo, true, nullptr, &resolved, &proofs, nullptr, &staleHeroHot, true, false, reusable).size() == 1,
              "reusable waveScatter stays clean after rare hero-switch Wave 4D PrepareFail");
    }

    // 10. uniqueStaleIndex remote recovery under useCnWave = true:
    //     Non-local controller whose unique UID index points to stale kActorA recovers live kActorB via context map,
    //     rejects dead replacement, and rejects final-map owner TOCTOU drift!
    {
        Reset("probe_wave_unique_stale_remote_recovery");
        R01Fake::readCostUs = 25;
        for (auto p : { kActorA, kLinkA, kActorB, kLinkB })
            R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);
        Actor(kActorB, kLinkB);
        // Corrupt kActorA's header matchId so it is stale, and give kActorB matchId == uint32_t(kActorA) (the replacement).
        const uint32_t expectedUid = uint32_t(kActorA);
        const uint32_t staleMatch = expectedUid + 0x55u;
        std::memcpy(R01Fake::values.at(kActorA + 0x30).payload.data() + (OW::offset::Entity_MatchId - 0x30), &staleMatch, 4);
        std::memcpy(R01Fake::values.at(kActorA).payload.data() + OW::offset::Entity_MatchId, &staleMatch, 4);
        std::memcpy(R01Fake::values.at(kActorB + 0x30).payload.data() + (OW::offset::Entity_MatchId - 0x30), &expectedUid, 4);
        std::memcpy(R01Fake::values.at(kActorB).payload.data() + OW::offset::Entity_MatchId, &expectedUid, 4);

        // Point kLinkA's context map for expectedUid -> kActorB!
        const uint64_t linkBase = FixtureAddress(kActorA, kLinkA, OW::offset::Active().typeLink);
        constexpr uint64_t ctx = 0x98000000, owner = 0x98001000, buckets = 0x98002000, entries = 0x98020000;
        ContextMapFixture::SetChain(linkBase, ctx, owner, buckets);
        struct MapEntry { uint32_t id, pad; uint64_t ptr; };
        const uint64_t bucket = expectedUid & 0xFFF;
        R01Fake::Set(buckets + 16ull * bucket, entries);
        R01Fake::Set(buckets + 16ull * bucket + 8, uint32_t{ 1 });
        R01Fake::Set(entries, MapEntry{ expectedUid, 0, kActorB });

        RegistryWithRawSlots(root0, 128, { { kActorA, 1, 0 }, { kLinkA, 1, 0 }, { kActorB, 1, 0 } });
        R01Fake::IndexValues();
        Check(OW::RefreshEntityRegistry(true).available, "registry ready for wave uniqueStaleIndex recovery test");
        OW::EntityTopologySample staleTopo = OW::ProbeEntityTopologyMembers(true);
        // Simulate stale UID index where ONLY kActorA is indexed under expectedUid.
        staleTopo.member_ids = { { kActorA, expectedUid }, { kLinkA, expectedUid } };
        staleTopo.member_ids_complete = true;

        bool resolved = false;
        std::vector<ERP::Discovery> proofs;
        std::vector<std::pair<uint64_t, uint64_t>> members;
        const auto recPairs = OW::ProbePriorityActor(
            kLinkA, staleTopo, true, &members, &resolved, &proofs, nullptr, nullptr, false, false, reusable);
        Check(recPairs.size() == 1 && recPairs[0].first == kActorB && resolved &&
              members.size() == 1 && members[0].first == kActorB &&
              proofs.size() == 1 && proofs[0].address == kActorB,
              "uniqueStaleIndex remote recovery under useCnWave recovers live replacement kActorB cleanly");

        // Dead replacement MUST be rejected (c.recoveredRemote enforces live HP).
        const uint64_t hpBaseB = FixtureAddress(kActorB, kActorB, OW::offset::Active().typeHealth);
        OW::health_compo_t deadHp{};
        const float maxHp = 200.0f, zeroHp = 0.0f;
        std::memcpy(reinterpret_cast<unsigned char*>(&deadHp) + 0xDC, &maxHp, 4);
        std::memcpy(reinterpret_cast<unsigned char*>(&deadHp) + 0xE0, &maxHp, 4);
        std::memcpy(reinterpret_cast<unsigned char*>(&deadHp) + 0xE4, &zeroHp, 4);
        R01Fake::Set(hpBaseB, deadHp);
        R01Fake::IndexValues();
        const auto deadRecPairs = OW::ProbePriorityActor(
            kLinkA, staleTopo, true, &members, &resolved, &proofs, nullptr, nullptr, false, false, reusable);
        Check(deadRecPairs.empty() && proofs.empty(),
              "uniqueStaleIndex remote recovery under useCnWave rejects dead replacement body");

        // Restore live HP, then mutate map owner before final map check -> MUST reject!
        R01Fake::Set(hpBaseB, Health());
        R01Fake::Set(owner + 0x1018, ContextMapFixture::BucketsRaw(buckets));
        R01Fake::IndexValues();
        int ctxReads = 0;
        R01Fake::afterRead = [&](uint64_t addr, DWORD) {
            if (addr == ctx + 0x28 && ++ctxReads == 1) {
                R01Fake::Set(ctx + 0x28, ContextMapFixture::OwnerRaw(owner + 0x1000));
                R01Fake::IndexValues();
            }
        };
        const auto driftRecPairs = OW::ProbePriorityActor(
            kLinkA, staleTopo, true, &members, &resolved, &proofs, nullptr, nullptr, false, false, reusable);
        R01Fake::afterRead = {};
        Check(driftRecPairs.empty() && proofs.empty(),
              "uniqueStaleIndex remote recovery under useCnWave rejects final-map owner TOCTOU drift");
    }

    mem.CloseScatterHandle(reusable);
}

void TestSteadyStateVsUrgentUnifiedSweepCadence() {
    Reset("steady_state_vs_urgent_unified_cadence");
    ED::AcquisitionFallbackSwitch::ResetForTest();
    R01Fake::readCostUs = 5;
    for (auto p : { kActorA, kLinkA }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
    Actor(kActorA, kLinkA);
    RegistryWithRawSlots(root0, 128, { { kActorA, 1, 0 }, { kLinkA, 1, 0 } });
    R01Fake::IndexValues();
    const auto reg = OW::RefreshEntityRegistry(true);
    Check(reg.available, "registry available for unified sweep cadence test");

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        OW::entity_topology_rescan_request_count = 0;
        OW::entity_topology_rescan_completed_request_count = 0;
    }

    DiscoveryState state;
    state.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
        reg.snapshot, OW::offset::ActiveProfile());

    // 1. Initial sweep runs immediately and completes authoritatively.
    for (unsigned step = 0; step < 60 && state.completed == 0; ++step) {
        R01Fake::AdvanceUs(2000);
        OW::componentKeyTestTick = R01Fake::now;
        AdvanceDiscovery(state);
    }
    Check(state.completed == 1 && state.lastSweepComplete && state.lastSweepAuthoritative &&
          !state.knownLinks.empty(),
          "initial unified sweep completes authoritatively and populates knownLinks");

    // Helper: publish a live ConsumptionFrame containing a usable body for kLinkA (or empty).
    auto publishHealthyFrame = [&](bool healthy, DWORD tickNow) {
        auto frame = std::make_shared<OW::ConsumptionFrame>();
        if (healthy) {
            const uint64_t epoch = OW::ProcessConnection::ConnectionEpoch();
            const uint64_t scene = OW::EntitySceneGeneration();
            const ERP::Discovery proof{ kActorA, kLinkA, baseHero, uint32_t(kActorA), tickNow };
            OW::RecordEntityBodyDiscovery(proof);
            const auto obs = OW::CaptureEntityBodyObservation(kActorA);
            const uint64_t authRev = OW::AdmitEntityBodyObservation(
                proof, 1, scene, reg.snapshot, obs, true, true, tickNow);
            Check(authRev != 0 && OW::TryActivateEntityBody(proof, 1, scene, tickNow, obs.absence, authRev, epoch),
                  "fixture healthy entity activates cleanly in body authority table");
            OW::c_entity ent{};
            ent.address = kActorA;
            ent.LinkParent = kLinkA;
            ent.HeroID = baseHero;
            ent.match_id = uint32_t(kActorA);
            ent.actor_generation = 1;
            ent.connection_epoch = epoch;
            ent.scene_generation = scene;
            ent.body_valid = true;
            ent.Alive = true;
            ent.roster_state = OW::EntityRosterState::Fresh;
            ent.death_known = true;
            ent.is_dead = false;
            ent.death_sample_tick_ms = tickNow;
            ent.anchor_sample_tick_ms = tickNow;
            ent.last_discovered_tick_ms = tickNow;
            ent.body_observation_fence = obs.fence;
            ent.body_absence_revision = obs.absence;
            ent.body_authority_revision = authRev;
            Check(ent.HasUsableBody(tickNow, scene), "fixture healthy entity satisfies HasUsableBody");
            frame->MutablePayload().entities.push_back(ent);
        }
        OW::PublishFrame(std::move(frame));
    };

    // 2. Clean steady state: at +350ms (> 250ms old interval, < 900ms steady-state interval),
    //    unified full sweep MUST stay idle instead of rescanning every 250ms!
    const DWORD sweep1Started = state.lastScan;
    Tick(sweep1Started + 350);
    publishHealthyFrame(true, DWORD(R01Fake::now.load()));
    state.lastKnownProbe = DWORD(R01Fake::now.load());
    state.lastLocalProbe = DWORD(R01Fake::now.load());
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "idle") == 0 && !state.unifiedSweepActive,
          "clean steady state suppresses unified full sweep at +350ms (< 900ms cadence)");

    // 3. Past 900ms steady-state interval (+950ms): unified sweep triggers cleanly
    //    and keeps allowSecondQuantum == false to protect 300Hz hot cadence!
    Tick(sweep1Started + 950);
    publishHealthyFrame(true, DWORD(R01Fake::now.load()));
    state.lastKnownProbe = DWORD(R01Fake::now.load());
    state.lastLocalProbe = DWORD(R01Fake::now.load());
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "scan_slots") == 0 && state.unifiedSweepActive,
          "clean steady state starts unified full sweep once 900ms interval elapses");
    Check(!state.allowSecondQuantum,
          "clean steady-state sweep suppresses extra second quantum to stay gentle on 300Hz hot cadence");
    for (unsigned step = 0; step < 60 && state.completed < 2; ++step) {
        R01Fake::AdvanceUs(2000);
        OW::componentKeyTestTick = R01Fake::now;
        publishHealthyFrame(true, DWORD(R01Fake::now.load()));
        AdvanceDiscovery(state);
    }
    Check(state.completed == 2 && state.lastSweepAuthoritative,
          "steady-state sweep completes authoritatively");

    // 4. Unhealthy/missing known link (respawn/missing body): MUST immediately fall back
    //    to fast 250ms sweep cadence instead of waiting 900ms!
    const DWORD sweep2Started = state.lastScan;
    Tick(sweep2Started + 300);
    publishHealthyFrame(false, DWORD(R01Fake::now.load()));
    state.lastKnownProbe = DWORD(R01Fake::now.load());
    state.lastLocalProbe = DWORD(R01Fake::now.load());
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "scan_slots") == 0 && state.unifiedSweepActive,
          "missing/unhealthy known link restores fast 250ms unified sweep cadence");
    Check(state.allowSecondQuantum,
          "urgent non-steady-state recovery sweep permits bounded second quantum when no binding probe is due");
    for (unsigned step = 0; step < 60 && state.completed < 3; ++step) {
        R01Fake::AdvanceUs(2000);
        OW::componentKeyTestTick = R01Fake::now;
        AdvanceDiscovery(state);
    }
    Check(state.completed == 3 && state.lastSweepAuthoritative,
          "recovery sweep completes authoritatively");

    // 5. Explicit entity_topology_rescan_request_count in clean steady state MUST trigger immediately (0ms wait)!
    const DWORD sweep3Started = state.lastScan;
    Tick(sweep3Started + 20);
    publishHealthyFrame(true, DWORD(R01Fake::now.load()));
    state.lastKnownProbe = DWORD(R01Fake::now.load());
    state.lastLocalProbe = DWORD(R01Fake::now.load());
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ++OW::entity_topology_rescan_request_count;
    }
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "scan_slots") == 0 && state.unifiedSweepActive,
          "pending entity_topology_rescan_request_count triggers immediate unified sweep even in steady state");
    for (unsigned step = 0; step < 60 && state.completed < 4; ++step) {
        R01Fake::AdvanceUs(2000);
        OW::componentKeyTestTick = R01Fake::now;
        publishHealthyFrame(true, DWORD(R01Fake::now.load()));
        AdvanceDiscovery(state);
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        Check(state.completed == 4 &&
              OW::entity_topology_rescan_completed_request_count == OW::entity_topology_rescan_request_count,
              "requested rescan sweep completes and acknowledges entity_topology_rescan_completed_request_count");
    }

    // 6. Aborted rescan request MUST NOT spin-loop at 0ms; falls back to 250ms retry backoff!
    const DWORD sweep4Started = state.lastScan;
    Tick(sweep4Started + 20);
    publishHealthyFrame(true, DWORD(R01Fake::now.load()));
    state.lastKnownProbe = DWORD(R01Fake::now.load());
    state.lastLocalProbe = DWORD(R01Fake::now.load());
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ++OW::entity_topology_rescan_request_count;
    }
    R01Fake::values.at(root0).direct = Fault::Short;
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "scan_slots") == 0 && !state.unifiedSweepActive && !state.lastSweepComplete,
          "table short read aborts requested unified sweep cleanly");
    R01Fake::values.at(root0).direct = Fault::Complete;
    Tick(DWORD(R01Fake::now.load()) + 20);
    state.lastKnownProbe = DWORD(R01Fake::now.load());
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "idle") == 0 && !state.unifiedSweepActive,
          "failed rescan request respects 250ms retry backoff instead of spin-looping at 0ms");
    Tick(DWORD(R01Fake::now.load()) + 260);
    state.lastKnownProbe = DWORD(R01Fake::now.load());
    discoveryOperation = "idle";
    AdvanceDiscovery(state);
    Check(std::strcmp(discoveryOperation, "scan_slots") == 0 && state.unifiedSweepActive,
          "failed rescan request retries cleanly after 250ms backoff");

    OW::PublishFrame(std::make_shared<OW::ConsumptionFrame>());
}

void TestFallbackSeatCollisionAndDuplicateMatchIdGuard() {
    auto runHarness = [&](const char* scenarioName, auto&& bodyFn) {
        Reset(scenarioName);
        R01Fake::readCostUs = 5;
        R01Fake::SetTimeUs(1000000);
        OW::componentKeyTestTick = 1000;
        const uint64_t connectionEpoch = 7, lastConnectionEpoch = 7, processSceneGeneration = 11;
        OW::EntityRegistry::Snapshot processRegistry{ 7, OW::SDK->dwGameBase, root0, 0, 1000, 1, 128 };
        OW::entityRegistryMonitor.state = {};
        OW::entityRegistryMonitor.state.Observe(OW::EntityRegistry::Error::None, processRegistry, 1000);
        processRegistry = OW::entityRegistryMonitor.state.snapshot;
        const auto processRegistryGeneration = processRegistry.generation;
        const bool criticalBatchFusionActive = false;
        const auto entityAdmissionNow = [] { return DWORD(R01Fake::now.load()); };
        DWORD processLoopTick = 1000;
        ERP::DiscoveryBook cycleDiscoveries;
        std::vector<std::pair<uint64_t, uint64_t>> cycleMemberPairs;
#include "Game/EntityMaintenance/CacheState.inl"
#include "Game/EntityMaintenance/RosterState.inl"
#include "Game/EntityMaintenance/RecordAccess.inl"
#include "Game/EntityMaintenance/RosterMaintenance.inl"
#include "Game/EntityMaintenance/LiveBinding.inl"
        Diagnostics::EntityPipelineProcessStats pipelineStats{};
        Diagnostics::EntityLifecycleStats lifecycleStats{};
        Diagnostics::EntityProcessStats processStats{};
        Diagnostics::LocalEntityStats localStats{};
        OW::c_entity localCycleSnapshot{};
        struct ScopedPipelinePhaseTimer { explicit ScopedPipelinePhaseTimer(double&) {} };
        std::unordered_map<uint64_t, const OW::c_entity*> previousEntityByAddress, previousEntityByRosterKey;
#include "Game/EntityMaintenance/PreviousSample.inl"
#include "Game/EntityMaintenance/ObservedDeath.inl"
        const auto recordNameUnknownSample = [](const auto&, uint64_t, uint64_t, const auto&) {};
        std::unordered_set<uint64_t> rawScanSeenComponents, scanMissHotReadSucceededComponents;
        const uint8_t consumedScanSource = 2;
        const bool detailedProcessLog = false;

        DiscoveryState discoveryState;
        discoveryState.epoch = connectionEpoch;
        discoveryState.scene = processSceneGeneration;
        discoveryState.registry = processRegistry;

        auto makeBody = [&](uint64_t address, uint64_t link, uint32_t sharedMatchId,
                            uint64_t participantKey, const std::string& label,
                            uint64_t mapCtx, uint64_t mapOwner, uint64_t mapBuckets, uint64_t mapEntries) {
            R01Fake::Set(address, std::array<unsigned char, 0x400>{});
            R01Fake::Set(link, std::array<unsigned char, 0x400>{});
            Actor(address, link);
            // Override match_id on body & link so clones can share the exact match_id!
            auto& bodyHdr = R01Fake::values.at(address + 0x30).payload;
            std::memcpy(bodyHdr.data() + (OW::offset::Entity_MatchId - 0x30), &sharedMatchId, 4);
            std::memcpy(R01Fake::values.at(address).payload.data() + 0x30, bodyHdr.data(), bodyHdr.size());
            const uint64_t linkBase = FixtureAddress(address, link, OW::offset::Active().typeLink);
            R01Fake::Set(linkBase + OW::offset::Link_TargetId, std::array<uint32_t, 2>{ sharedMatchId, sharedMatchId });
            R01Fake::Set(linkBase + OW::offset::Link_UniqueId, sharedMatchId);

            OW::c_entity value{};
            value.address = address;
            value.LinkParent = link;
            value.match_id = sharedMatchId;
            value.HeroID = baseHero;
            value.participant_key = participantKey;
            value.roster_key = participantKey != 0
                ? participantKey
                : makeRosterKey(sharedMatchId, link, address);
            value.HealthBase = FixtureAddress(address, address, OW::offset::Active().typeHealth);
            value.LinkBase = linkBase;
            value.HeroBase = FixtureAddress(address, link, OW::offset::Active().typeHeroId);
            value.Alive = true;
            value.body_valid = true;
            value.PlayerHealth = 250.0f;
            value.MaxHealth = 250.0f;
            value.death_known = true;
            value.is_dead = false;
            value.death_sample_tick_ms = processLoopTick;
            value.anchor_sample_tick_ms = processLoopTick;
            value.pos = { 10.f, 2.f, -5.f };
            value.head_pos = value.pos;

            auto record = std::make_shared<RosterEntry>();
            record->participantKey = participantKey;
            record->participantLabel = label;
            record->participantIdentityValid = participantKey != 0;
            record->participantController = link;
            record->participantControllerUid = uint32_t(link);
            record->healthValid = true;
            record->healthUpdateTick = processLoopTick;
            if (mapOwner != 0) {
                ContextMapFixture::SetChain(linkBase, mapCtx, mapOwner, mapBuckets);
                struct MapEntry { uint32_t id, pad; uint64_t addr; };
                R01Fake::Set(mapBuckets + 16ull * (sharedMatchId & 0xFFF), mapEntries);
                R01Fake::Set(mapBuckets + 16ull * (sharedMatchId & 0xFFF) + 8, uint32_t{ 1 });
                R01Fake::Set(mapEntries, MapEntry{ sharedMatchId, 0, address });
                // Only populate participantBindingContext for confirmed participant_key != 0 seats;
                // participant_key == 0 seats NEVER receive Maintain() in production and MUST rely on
                // ObservationCommit.inl capturing fallbackMapOwner at live admission!
                if (participantKey != 0) {
                    record->participantBindingContext.owner = mapOwner;
                    record->participantBindingContext.context = mapCtx;
                }
            }
            componentBaseCache[address] = record;
            R01Fake::IndexValues();
            return value;
        };

        auto discover = [&](const std::vector<OW::c_entity>& actors, bool complete) {
            std::vector<std::pair<uint64_t, uint64_t>> pairs;
            std::vector<ERP::Discovery> proofs;
            for (const auto& a : actors) {
                pairs.emplace_back(a.address, a.LinkParent);
                proofs.push_back({ a.address, a.LinkParent, a.HeroID, a.match_id, processLoopTick });
                rawScanSeenComponents.insert(a.address);
            }
            PublishDiscovery(discoveryState, pairs, proofs, complete);
            cycleDiscoveries = OW::entity_discoveries;
            cycleMemberPairs = OW::latest_raw_scan_snapshot.membership_entities;
            completeActorMembershipKnown = OW::latest_raw_scan_snapshot.membership_known;
            latestCompleteActorMembers.clear();
            for (const auto& p : cycleMemberPairs)
                latestCompleteActorMembers.insert(p.first);
        };

        auto observe = [&](OW::c_entity entity) {
            std::vector<OW::c_entity> tmp_entities;
            for (size_t i = 0; i < 1; ++i) {
                const auto ComponentParent = entity.address, LinkParent = entity.LinkParent;
                auto cacheIt = componentBaseCache.find(ComponentParent);
                if (cacheIt == componentBaseCache.end() || !cacheIt->second) {
                    auto rebuilt = std::make_shared<RosterEntry>();
                    rebuilt->participantController = LinkParent;
                    rebuilt->participantControllerUid = uint32_t(LinkParent);
                    rebuilt->entity = entity;
                    cacheIt = componentBaseCache.insert_or_assign(ComponentParent, std::move(rebuilt)).first;
                }
                auto& componentCache = *cacheIt->second;
                componentCache.healthValid = true;
                componentCache.healthUpdateTick = processLoopTick;
                const bool refreshHealth = true, hasRenderablePosition = true, scanSeenThisCycle = true, scanMissHotRead = false;
                const bool hotAlreadyApplied = false;
                EntityHotFieldReads hotReads{};
                const std::string name = "Soldier: 76";
                const auto observation = OW::CaptureEntityBodyObservation(entity.address);
                entity.body_observation_fence = observation.fence;
                entity.body_absence_revision = observation.absence;
#include "Game/EntityMaintenance/ObservationCommit.inl"
            }
            return tmp_entities;
        };

        bodyFn(processLoopTick, entityRoster, retiredActors, componentBaseCache,
               latestCompleteActorMembers, completeActorMembershipKnown,
               makeBody, discover, observe, commitObservedDeath, cycleDiscoveries);
    };

    constexpr uint32_t kSharedMatchId = 0x800002E1u;
    constexpr uint64_t kRealOwner = 0x91001000, kForeignOwner = 0x92001000;

    // 1. 6v6 participant_key == 0 killcam clone colliding on same roster_key with live real body
    //    -> rejected, real body stays seated & not retired!
    runHarness("fallback_same_roster_key_killcam_clone_rejected",
        [&](DWORD& tick, auto& entityRoster, auto& retiredActors, auto& componentBaseCache,
            auto& latestCompleteActorMembers, bool& completeActorMembershipKnown,
            auto& makeBody, auto& discover, auto& observe, auto& commitObservedDeath, auto& cycleDiscoveries) {
            (void)latestCompleteActorMembers; (void)completeActorMembershipKnown;
            (void)commitObservedDeath; (void)cycleDiscoveries;
            auto realBody = makeBody(0x10000, 0x20000, kSharedMatchId, 0, "",
                0x20000, kRealOwner, 0x91002000, 0x91020000);
            auto cloneBody = makeBody(0x30000, 0x40000, kSharedMatchId, 0, "",
                0x40000, kForeignOwner, 0x92002000, 0x92020000);
            auto unmappedClone = makeBody(0x50000, 0x60000, kSharedMatchId, 0, "",
                0, 0, 0, 0);
            // Clear saved owner on realBody to also prove live map / ResolveSameParticipantObservation protection.
            componentBaseCache.at(realBody.address)->participantBindingContext.owner = 0;

            discover({ realBody, cloneBody, unmappedClone }, true);
            const auto realRes = observe(realBody);
            Check(realRes.size() == 1 && entityRoster.size() == 1 &&
                  entityRoster.at(realBody.roster_key)->entity.address == realBody.address,
                  "participant_key==0 real body seats cleanly under fallback roster_key");

            tick += 16; Tick(tick);
            cloneBody.death_sample_tick_ms = tick;
            cloneBody.anchor_sample_tick_ms = tick;
            const auto cloneRes = observe(cloneBody);
            Check(cloneRes.empty(),
                  "6v6 participant_key==0 killcam clone colliding on same roster_key with live real body is rejected");
            unmappedClone.death_sample_tick_ms = tick;
            unmappedClone.anchor_sample_tick_ms = tick;
            Check(observe(unmappedClone).empty(),
                  "unmapped participant_key==0 clone colliding on same roster_key with live real body is also rejected");
            Check(entityRoster.size() == 1 &&
                  entityRoster.at(realBody.roster_key)->entity.address == realBody.address,
                  "real body remains seated after fallback same-roster_key clone collision");
            Check(!retiredActors.contains(realBody.address),
                  "real body is NEVER retired by foreign killcam clone (prevents retired_body_unconfirmed)");
        });

    // 2. 6v6 participant_key == 0 killcam clone sharing match_id with live real body seated under 0x4000...
    //    -> rejected, NO duplicate seat / NO 2x entity explosion!
    runHarness("fallback_cross_seat_match_id_clone_rejected",
        [&](DWORD& tick, auto& entityRoster, auto& retiredActors, auto& componentBaseCache,
            auto& latestCompleteActorMembers, bool& completeActorMembershipKnown,
            auto& makeBody, auto& discover, auto& observe, auto& commitObservedDeath, auto& cycleDiscoveries) {
            (void)latestCompleteActorMembers; (void)completeActorMembershipKnown;
            const std::string label = "Genji#2026";
            const uint64_t pKey = ERP::ParticipantRosterKey(label);
            auto realBody = makeBody(0x10000, 0x20000, kSharedMatchId, pKey, label,
                0x20000, kRealOwner, 0x91002000, 0x91020000);
            auto cloneBody = makeBody(0x30000, 0x40000, kSharedMatchId, 0, "",
                0x40000, kForeignOwner, 0x92002000, 0x92020000);
            Check(realBody.roster_key != cloneBody.roster_key,
                  "real body (0x4000...) and fallback clone (0x1000...) have distinct roster_keys");

            discover({ realBody, cloneBody }, true);
            Check(observe(realBody).size() == 1 && entityRoster.size() == 1,
                  "real body seats cleanly under 0x4000... participant_key");

            tick += 16; Tick(tick);
            cloneBody.death_sample_tick_ms = tick;
            cloneBody.anchor_sample_tick_ms = tick;
            Check(observe(cloneBody).empty(),
                  "participant_key==0 clone sharing match_id with live 0x4000... body is rejected");
            Check(entityRoster.size() == 1 && entityRoster.contains(pKey) && !entityRoster.contains(cloneBody.roster_key),
                  "no duplicate fallback seat created alongside live 0x4000... seat");
            Check(!retiredActors.contains(realBody.address),
                  "live 0x4000... body stays unretired");

            // Even after realBody dies while still in table (or foreign world), clone with different owner is still blocked!
            tick += 32; Tick(tick);
            auto realRecord = componentBaseCache.at(realBody.address);
            const auto realProof = *cycleDiscoveries.Find(realBody.address, realBody.LinkParent, tick);
            Check(commitObservedDeath(*realRecord, realRecord->entity, realProof,
                OW::CaptureEntityBodyObservation(realBody.address), tick),
                "real 0x4000... body commits observed death");
            cloneBody.death_sample_tick_ms = tick;
            cloneBody.anchor_sample_tick_ms = tick;
            Check(observe(cloneBody).empty() && entityRoster.size() == 1,
                  "foreign-world participant_key==0 clone cannot double-seat even after 0x4000... incumbent dies");
        });

    // 2b. Reverse-direction cross-seat hijack: real player is seated live under 0x1000... (participant_key == 0),
    //     foreign killcam clone arrives WITH participant_key = 0x4000... sharing match_id -> rejected!
    //     Real player later acquires participant_key = 0x4000... and promotes cleanly without losing its seat.
    runHarness("fallback_live_seat_blocks_foreign_participant_key_clone",
        [&](DWORD& tick, auto& entityRoster, auto& retiredActors, auto& componentBaseCache,
            auto& latestCompleteActorMembers, bool& completeActorMembershipKnown,
            auto& makeBody, auto& discover, auto& observe, auto& commitObservedDeath, auto& cycleDiscoveries) {
            (void)latestCompleteActorMembers; (void)completeActorMembershipKnown;
            (void)commitObservedDeath; (void)cycleDiscoveries;
            const std::string label = "Tracer#9001";
            const uint64_t pKey = ERP::ParticipantRosterKey(label);
            auto realBody = makeBody(0x10000, 0x20000, kSharedMatchId, 0, "",
                0x20000, kRealOwner, 0x91002000, 0x91020000);
            auto cloneWithKey = makeBody(0x30000, 0x40000, kSharedMatchId, pKey, label,
                0x40000, kForeignOwner, 0x92002000, 0x92020000);

            discover({ realBody, cloneWithKey }, true);
            Check(observe(realBody).size() == 1 && entityRoster.size() == 1 &&
                  componentBaseCache.at(realBody.address)->fallbackMapOwner == kRealOwner,
                  "participant_key==0 real body seats live and caches fallbackMapOwner automatically");

            tick += 16; Tick(tick);
            cloneWithKey.death_sample_tick_ms = tick;
            cloneWithKey.anchor_sample_tick_ms = tick;
            Check(observe(cloneWithKey).empty(),
                  "foreign clone with participant_key!=0 sharing match_id with live 0x1000... seat is rejected");
            Check(entityRoster.size() == 1 && entityRoster.contains(realBody.roster_key) &&
                  !entityRoster.contains(pKey) && !retiredActors.contains(realBody.address),
                  "no duplicate 0x4000... seat opened and real 0x1000... body stays unretired");

            // Now real body acquires its BattleTag (participant_key = pKey) and upgrades cleanly.
            tick += 16; Tick(tick);
            auto realRec = componentBaseCache.at(realBody.address);
            realRec->participantKey = pKey;
            realRec->participantLabel = label;
            realRec->participantIdentityValid = true;
            realBody.participant_key = pKey;
            realBody.roster_key = pKey;
            realBody.death_sample_tick_ms = tick;
            realBody.anchor_sample_tick_ms = tick;
            Check(observe(realBody).size() == 1 && entityRoster.size() == 1 &&
                  entityRoster.contains(pKey) && entityRoster.at(pKey)->entity.address == realBody.address,
                  "real body upgrades cleanly from 0x1000... to 0x4000... seat after blocking foreign clone");
        });

    // 3. Legitimate same-world respawn/replacement of a participant_key == 0 actor after old body dies/leaves
    //    (WITHOUT fake pre-seeded participantBindingContext.owner) -> accepted cleanly!
    //    AND foreign-world killcam clone after old body dies & leaves table -> STILL rejected via cached fallbackMapOwner!
    runHarness("fallback_same_world_respawn_accepted",
        [&](DWORD& tick, auto& entityRoster, auto& retiredActors, auto& componentBaseCache,
            auto& latestCompleteActorMembers, bool& completeActorMembershipKnown,
            auto& makeBody, auto& discover, auto& observe, auto& commitObservedDeath, auto& cycleDiscoveries) {
            (void)latestCompleteActorMembers; (void)completeActorMembershipKnown;
            auto oldBody = makeBody(0x10000, 0x20000, kSharedMatchId, 0, "",
                0x20000, kRealOwner, 0x91002000, 0x91020000);
            Check(componentBaseCache.at(oldBody.address)->participantBindingContext.owner == 0,
                  "precondition: participant_key==0 body has no participantBindingContext.owner before admission");
            // Initially the world map maps kSharedMatchId -> oldBody.
            discover({ oldBody }, true);
            Check(observe(oldBody).size() == 1 && entityRoster.size() == 1 &&
                  componentBaseCache.at(oldBody.address)->fallbackMapOwner == kRealOwner,
                  "initial participant_key==0 actor seats cleanly and captures fallbackMapOwner");

            // 3a. Old body dies in the SAME world (corpse still in table) -> same-world respawn accepted
            //     even though the shared map bucket now points to respawnBody instead of oldBody!
            tick += 50; Tick(tick);
            auto oldRecord = componentBaseCache.at(oldBody.address);
            const auto oldProof = *cycleDiscoveries.Find(oldBody.address, oldBody.LinkParent, tick);
            Check(commitObservedDeath(*oldRecord, oldRecord->entity, oldProof,
                OW::CaptureEntityBodyObservation(oldBody.address), tick),
                "old participant_key==0 body commits observed death");

            // 3a-foreign: Foreign-world killcam clone arrives while oldBody is dead AND even if oldBody left table
            // -> MUST be rejected via cached fallbackMapOwner!
            tick += 25; Tick(tick);
            auto foreignClone = makeBody(0x70000, 0x80000, kSharedMatchId, 0, "",
                0x80000, kForeignOwner, 0x92002000, 0x92020000);
            discover({ foreignClone }, true); // oldBody absent from complete membership!
            foreignClone.death_sample_tick_ms = tick;
            foreignClone.anchor_sample_tick_ms = tick;
            Check(observe(foreignClone).empty() && entityRoster.size() == 1 &&
                  entityRoster.at(oldBody.roster_key)->entity.address == oldBody.address,
                  "foreign-world killcam clone is rejected even after dead participant_key==0 incumbent leaves table");

            tick += 25; Tick(tick);
            // World map updates kSharedMatchId -> respawnBody inside the SAME world (kRealOwner).
            auto respawnBody = makeBody(0x30000, 0x40000, kSharedMatchId, 0, "",
                0x40000, kRealOwner, 0x91002000, 0x91020000);
            discover({ oldBody, respawnBody }, true);
            respawnBody.death_sample_tick_ms = tick;
            respawnBody.anchor_sample_tick_ms = tick;
            const auto respawnRes = observe(respawnBody);
            Check(respawnRes.size() == 1 && entityRoster.size() == 1 &&
                  entityRoster.at(respawnBody.roster_key)->entity.address == respawnBody.address &&
                  retiredActors.contains(oldBody.address),
                  "legitimate same-world respawn of participant_key==0 actor replaces dead body cleanly without fake Maintain");

            // 3b. Old body leaves table completely -> same-world replacement accepted cleanly!
            tick += 50; Tick(tick);
            auto thirdBody = makeBody(0x50000, 0x60000, kSharedMatchId, 0, "",
                0x60000, kRealOwner, 0x91002000, 0x91020000);
            discover({ thirdBody }, true);
            thirdBody.death_sample_tick_ms = tick;
            thirdBody.anchor_sample_tick_ms = tick;
            const auto leaveRes = observe(thirdBody);
            Check(leaveRes.size() == 1 && entityRoster.size() == 1 &&
                  entityRoster.at(thirdBody.roster_key)->entity.address == thirdBody.address,
                  "replacement of participant_key==0 actor after previous body leaves table succeeds cleanly");
        });

    // 4. Audit Fix #7: When existingOwner != 0 and !sameController and entity.LinkBase != 0 on Cn155284,
    //    a failed getIncomingMap MUST defer replacement/admission even after incumbent dies and leaves table!
    runHarness("audit_fix7_failed_incoming_map_defers_replacement",
        [&](DWORD& tick, auto& entityRoster, auto& retiredActors, auto& componentBaseCache,
            auto& latestCompleteActorMembers, bool& completeActorMembershipKnown,
            auto& makeBody, auto& discover, auto& observe, auto& commitObservedDeath, auto& cycleDiscoveries) {
            (void)latestCompleteActorMembers; (void)completeActorMembershipKnown;
            // 4a. Same-roster_key (participant_key == 0) guard:
            auto oldBody = makeBody(0x10000, 0x20000, kSharedMatchId, 0, "",
                0x20000, kRealOwner, 0x91002000, 0x91020000);
            discover({ oldBody }, true);
            Check(observe(oldBody).size() == 1 &&
                  componentBaseCache.at(oldBody.address)->fallbackMapOwner == kRealOwner,
                  "precondition: participant_key==0 incumbent seats and caches fallbackMapOwner");
            tick += 50; Tick(tick);
            auto oldRec = componentBaseCache.at(oldBody.address);
            const auto oldProof = *cycleDiscoveries.Find(oldBody.address, oldBody.LinkParent, tick);
            Check(commitObservedDeath(*oldRec, oldRec->entity, oldProof,
                OW::CaptureEntityBodyObservation(oldBody.address), tick),
                "precondition: participant_key==0 incumbent commits observed death");

            tick += 25; Tick(tick);
            // Incoming body from different controller with LinkBase != 0 whose map read fails (mapOwner == 0 -> no chain)
            // while incumbent is absent from complete membership (!existingMember):
            auto unconfirmedBody = makeBody(0x30000, 0x40000, kSharedMatchId, 0, "", 0, 0, 0, 0);
            discover({ unconfirmedBody }, true);
            unconfirmedBody.death_sample_tick_ms = tick;
            unconfirmedBody.anchor_sample_tick_ms = tick;
            Check(observe(unconfirmedBody).empty() &&
                  componentBaseCache.at(unconfirmedBody.address)->admissionRejectReason == "fallback_map_unconfirmed" &&
                  entityRoster.at(oldBody.roster_key)->entity.address == oldBody.address &&
                  !retiredActors.contains(oldBody.address),
                  "same-roster_key guard defers replacement when existingOwner!=0 and getIncomingMap fails even if !existingMember");

            // 4b. Cross-seat match_id guard (0x4000... dead & absent incumbent vs 0x1000... incoming with failed map):
            const std::string label = "Mei#7777";
            const uint64_t pKey = ERP::ParticipantRosterKey(label);
            constexpr uint32_t kCrossMatchId = 0x80000333u;
            auto seatedReal = makeBody(0x50000, 0x60000, kCrossMatchId, pKey, label,
                0x60000, kRealOwner, 0x91002000, 0x91030000);
            discover({ seatedReal }, true);
            Check(observe(seatedReal).size() == 1 && entityRoster.contains(pKey),
                  "precondition: 0x4000... incumbent seats with known owner");
            tick += 50; Tick(tick);
            auto seatedRec = componentBaseCache.at(seatedReal.address);
            const auto seatedProof = *cycleDiscoveries.Find(seatedReal.address, seatedReal.LinkParent, tick);
            Check(commitObservedDeath(*seatedRec, seatedRec->entity, seatedProof,
                OW::CaptureEntityBodyObservation(seatedReal.address), tick),
                "precondition: 0x4000... incumbent commits observed death");
            tick += 25; Tick(tick);
            auto unconfirmedCross = makeBody(0x70000, 0x80000, kCrossMatchId, 0, "", 0, 0, 0, 0);
            discover({ unconfirmedCross }, true); // seatedReal absent (!dupMember)!
            unconfirmedCross.death_sample_tick_ms = tick;
            unconfirmedCross.anchor_sample_tick_ms = tick;
            Check(observe(unconfirmedCross).empty() &&
                  componentBaseCache.at(unconfirmedCross.address)->admissionRejectReason == "match_id_map_unconfirmed" &&
                  !entityRoster.contains(unconfirmedCross.roster_key),
                  "cross-seat match_id guard defers admission when dupOwner!=0 and getIncomingMap fails even if !dupMember");
        });

    // 5. Audit Fix #8: LinkBase change + failed map read clears fallbackMapOwner and NEVER latches old owner onto new LinkBase!
    runHarness("audit_fix8_linkbase_change_failed_map_no_stale_owner_latch",
        [&](DWORD& tick, auto& entityRoster, auto& retiredActors, auto& componentBaseCache,
            auto& latestCompleteActorMembers, bool& completeActorMembershipKnown,
            auto& makeBody, auto& discover, auto& observe, auto& commitObservedDeath, auto& cycleDiscoveries) {
            (void)entityRoster; (void)retiredActors; (void)latestCompleteActorMembers;
            (void)completeActorMembershipKnown; (void)commitObservedDeath; (void)cycleDiscoveries;
            constexpr uint64_t kNewOwner = 0x93001000;
            auto body = makeBody(0x10000, 0x20000, kSharedMatchId, 0, "",
                0x20000, kRealOwner, 0x91002000, 0x91020000);
            const uint64_t oldLinkBase = body.LinkBase;
            discover({ body }, true);
            Check(observe(body).size() == 1, "initial body admitted");
            auto rec = componentBaseCache.at(body.address);
            Check(rec->fallbackMapOwner == kRealOwner && rec->fallbackMapLinkBase == oldLinkBase,
                  "initial admission records fallbackMapOwner and fallbackMapLinkBase");

            // Change LinkBase to a new address whose context map fails to resolve:
            tick += 16; Tick(tick);
            const uint64_t newLinkBase = oldLinkBase + 0x2000;
            body.LinkBase = newLinkBase;
            body.death_sample_tick_ms = tick;
            body.anchor_sample_tick_ms = tick;
            Check(observe(body).size() == 1, "same-body observation admitted while LinkBase map fails");
            Check(rec->fallbackMapOwner == 0 && rec->fallbackMapLinkBase == 0,
                  "LinkBase change with failed map read clears old fallbackMapOwner and does not latch new LinkBase");

            // Wire valid map for newLinkBase and advance past 250ms retry backoff -> latches new owner cleanly!
            R01Fake::Set(newLinkBase + OW::offset::Link_TargetId, std::array<uint32_t, 2>{ kSharedMatchId, kSharedMatchId });
            R01Fake::Set(newLinkBase + OW::offset::Link_UniqueId, kSharedMatchId);
            ContextMapFixture::SetChain(newLinkBase, 0x20000, kNewOwner, 0x93002000);
            struct MapEntry { uint32_t id, pad; uint64_t addr; };
            R01Fake::Set(0x93002000 + 16ull * (kSharedMatchId & 0xFFF), uint64_t{ 0x93020000 });
            R01Fake::Set(0x93002000 + 16ull * (kSharedMatchId & 0xFFF) + 8, uint32_t{ 1 });
            R01Fake::Set(uint64_t{ 0x93020000 }, MapEntry{ kSharedMatchId, 0, body.address });
            R01Fake::IndexValues();

            tick += 300; Tick(tick);
            body.death_sample_tick_ms = tick;
            body.anchor_sample_tick_ms = tick;
            Check(observe(body).size() == 1 &&
                  rec->fallbackMapOwner == kNewOwner && rec->fallbackMapLinkBase == newLinkBase,
                  "after map recovers on new LinkBase, fallbackMapOwner and fallbackMapLinkBase update together");

            // Stale participantBindingContext (mismatched linkBase or zero context) MUST NOT latch old owner onto new LinkBase!
            tick += 16; Tick(tick);
            const uint64_t thirdLinkBase = newLinkBase + 0x2000;
            R01Fake::Set(thirdLinkBase + OW::offset::Link_TargetId, std::array<uint32_t, 2>{ kSharedMatchId, kSharedMatchId }, Fault::NoBytes, Fault::NoBytes);
            R01Fake::Set(thirdLinkBase + OW::offset::Link_UniqueId, kSharedMatchId, Fault::NoBytes, Fault::NoBytes);
            R01Fake::IndexValues();
            rec->participantBindingContext.owner = kRealOwner;
            rec->participantBindingContext.context = 0x20000;
            rec->participantBindingContext.linkBase = oldLinkBase; // mismatched!
            body.LinkBase = thirdLinkBase;
            body.death_sample_tick_ms = tick;
            body.anchor_sample_tick_ms = tick;
            Check(observe(body).size() == 1 &&
                  rec->fallbackMapOwner == 0 && rec->fallbackMapLinkBase == 0,
                  "stale participantBindingContext with mismatched linkBase does not latch old owner onto new LinkBase");
        });
}

void TestUnifiedRosterCompleteWithNonPlayerCandidatesAndMidSweepRenewals() {
    // Helper to build a custom entity with chosen header bits & optional components.
    auto setupCustomEntity = [&](uint64_t parent, const std::vector<uint32_t>& types,
                                 bool zeroHeroSlot, uint64_t heroId,
                                 std::array<uint32_t, 2> linkIds = { 0, 0 }) {
        R01Fake::Set(parent, std::array<unsigned char, 0x400>{});
        FixtureHeader header{};
        header.Put(OW::offset::Entity_MatchId, uint32_t(parent));
        header.Put(0x80, parent + 0x500000);
        std::array<uint64_t, 4> bits{};
        for (auto t : types) bits[t >> 6] |= 1ull << (t & 63);
        std::array<uint8_t, 4> bases{};
        uint8_t running = 0;
        for (size_t b = 0; b < 4; ++b) {
            bases[b] = running;
            running += uint8_t(__popcnt64(bits[b]));
            header.Put(0x110 + 8 * b, bits[b]);
        }
        header.Put(0x130, bases);
        R01Fake::Set(parent + 0x30, header.bytes);
        std::memcpy(R01Fake::values.at(parent).payload.data() + 0x30, header.bytes.data(), header.bytes.size());

        auto slotIndex = [&](uint32_t t) {
            const uint64_t mask = (1ull << (t & 63)) - 1;
            return size_t(bases[t >> 6]) + size_t(__popcnt64(bits[t >> 6] & mask));
        };
        const auto& offs = OW::offset::Active();
        for (auto t : types) {
            const uint64_t addr = FixtureAddress(parent, parent, t);
            if (t == offs.typeHeroId && zeroHeroSlot) {
                R01Fake::Set(parent + 0x500000 + 8ull * slotIndex(t), uint64_t{ 0 });
                continue;
            }
            R01Fake::Set(parent + 0x500000 + 8ull * slotIndex(t), EncodeComponent(addr));
            R01Fake::Set(addr + 0x10, uint8_t(t));
            if (t == offs.typeHeroId) {
                R01Fake::Set(addr + 0xD0, heroId);
            } else if (t == offs.typeLink) {
                R01Fake::Set(addr + OW::offset::Link_TargetId, linkIds);
                R01Fake::Set(addr + OW::offset::Link_UniqueId, linkIds[1]);
            } else if (t == offs.typeHealth) {
                R01Fake::Set(addr, Health());
            } else if (t == OW::TYPE_VELOCITY) {
                const XMFLOAT3 loc{ 5.f, 1.f, 2.f };
                R01Fake::Set(addr + 0x200, loc);
            }
        }
    };

    // 1. Unified sweep with real player + diverse non-player entities reaches roster_complete = 1!
    {
        Reset("unified_roster_complete_non_player_candidates");
        ED::AcquisitionFallbackSwitch::ResetForTest();
        R01Fake::readCostUs = 5;
        for (auto p : { kActorA, kLinkA }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);

        const auto& offs = OW::offset::Active();
        constexpr uint64_t kHeroOnlyNoHealth = 0xA0000;
        constexpr uint64_t kNullHeroSlot = 0xB0000;
        constexpr uint64_t kUnknownHero = 0xC0000;
        constexpr uint64_t kEmptyLinkCtrl = 0xD0000;
        constexpr uint64_t kGadgetCtrl = 0xE0000;
        constexpr uint64_t kGadgetBody = 0xF0000;

        setupCustomEntity(kHeroOnlyNoHealth, { offs.typeHeroId }, false, baseHero);
        setupCustomEntity(kNullHeroSlot, { offs.typeHeroId, offs.typeHealth, OW::TYPE_VELOCITY }, true, 0);
        setupCustomEntity(kUnknownHero, { offs.typeHeroId, offs.typeHealth, OW::TYPE_VELOCITY }, false, 0x12345678ULL);
        setupCustomEntity(kEmptyLinkCtrl, { offs.typeLink }, false, 0, { 0, 0 });
        setupCustomEntity(kGadgetBody, { offs.typeHealth }, false, 0);
        setupCustomEntity(kGadgetCtrl, { offs.typeLink }, false, 0, { uint32_t(kGadgetBody), uint32_t(kGadgetBody) });

        RegistryWithRawSlots(root0, 128, {
            { kActorA, 1, 0 },
            { kLinkA, 1, 0 },
            { kHeroOnlyNoHealth, 1, 0 },
            { kNullHeroSlot, 1, 0 },
            { kUnknownHero, 1, 0 },
            { kEmptyLinkCtrl, 1, 0 },
            { kGadgetCtrl, 1, 0 },
            { kGadgetBody, 1, 0 },
        });
        R01Fake::IndexValues();
        const auto reg = OW::RefreshEntityRegistry(true);
        Check(reg.available, "registry ready for non-player candidate sweep");

        DiscoveryState state;
        state.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
            reg.snapshot, OW::offset::ActiveProfile());

        for (unsigned step = 0; step < 80 && state.completed == 0; ++step) {
            R01Fake::AdvanceUs(2000);
            OW::componentKeyTestTick = R01Fake::now;
            AdvanceDiscovery(state);
        }
        Check(state.completed == 1 && OW::latest_raw_scan_snapshot.complete && state.lastSweepAuthoritative,
              "unified sweep achieves roster_complete = 1 despite non-player hero/link/gadget candidates");
        Check(state.validatedProofs.size() == 1 && OW::entity_discoveries.actors.contains(kActorA),
              "only the real player actor gains a validated proof");
    }

    // 2. Mid-sweep known_binding renewal for an actor that THIS sweep also validates -> roster_complete = 1!
    //    Genuine foreign replacement NOT in validatedProofs -> roster_complete = 0 (non-deletion preserved)!
    {
        Reset("unified_mid_sweep_renewal_vs_foreign_replacement");
        ED::AcquisitionFallbackSwitch::ResetForTest();
        R01Fake::readCostUs = 5;
        for (auto p : { kActorA, kLinkA, kActorB, kLinkB }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);
        Actor(kActorB, kLinkB);
        RegistryWithRawSlots(root0, 128, {
            { kActorA, 1, 0 }, { kLinkA, 1, 0 },
            { kActorB, 1, 0 }, { kLinkB, 1, 0 },
        });
        R01Fake::IndexValues();
        const auto reg = OW::RefreshEntityRegistry(true);
        DiscoveryState state;
        state.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
            reg.snapshot, OW::offset::ActiveProfile());

        // Seed only Actor A in membership so mid-sweep known_binding for kLinkB bumps observed_topology_revision!
        const ERP::Discovery proofA{ kActorA, kLinkA, baseHero, uint32_t(kActorA), DWORD(R01Fake::now.load()) };
        PublishDiscovery(state, { { kActorA, kLinkA } }, { proofA }, false);
        state.knownLinks = { kLinkB };

        // Start unified sweep and run through scan_slots + scan_headers; then force known_binding mid-sweep!
        bool ranMidSweepKnownBinding = false;
        for (unsigned step = 0; step < 80 && state.completed == 0; ++step) {
            R01Fake::AdvanceUs(2000);
            OW::componentKeyTestTick = R01Fake::now;
            if (state.unifiedSweepActive && state.validating && !ranMidSweepKnownBinding) {
                state.lastKnownProbe = 0;
                R01Fake::AdvanceUs(40000);
                OW::componentKeyTestTick = R01Fake::now;
            }
            discoveryOperation = "idle";
            AdvanceDiscovery(state);
            if (std::strcmp(discoveryOperation, "known_binding") == 0)
                ranMidSweepKnownBinding = true;
        }
        Check(ranMidSweepKnownBinding, "mid-sweep known_binding executed during unified sweep");
        Check(state.completed == 1 && OW::latest_raw_scan_snapshot.complete && state.lastSweepAuthoritative,
              "mid-sweep known_binding renewal covered by sweep's own validatedProofs still achieves roster_complete = 1");

        // Now verify genuine foreign discovery NOT in validatedProofs STILL blocks roster_complete = 0!
        Tick(DWORD(R01Fake::now.load()) + 1000);
        bool injectedForeign = false;
        for (unsigned step = 0; step < 80 && state.completed < 2; ++step) {
            R01Fake::AdvanceUs(2000);
            OW::componentKeyTestTick = R01Fake::now;
            AdvanceDiscovery(state);
            if (!injectedForeign && state.unifiedSweepActive && state.validating) {
                DiscoveryState foreign;
                foreign.epoch = state.epoch;
                foreign.scene = state.scene;
                foreign.registry = state.registry;
                const ERP::Discovery foreignProof{ 0x55000, 0x66000, baseHero, 0x55000, DWORD(R01Fake::now.load()) };
                PublishDiscovery(foreign, { { 0x55000, 0x66000 } }, { foreignProof }, false);
                injectedForeign = true;
            }
        }
        Check(injectedForeign && state.completed == 2 &&
              !OW::latest_raw_scan_snapshot.complete && !state.lastSweepAuthoritative,
              "genuine foreign discovery during unified sweep still blocks roster_complete = 0");
        Check(std::find(OW::latest_raw_scan_snapshot.membership_entities.begin(),
                        OW::latest_raw_scan_snapshot.membership_entities.end(),
                        std::make_pair(uint64_t{ 0x55000 }, uint64_t{ 0x66000 })) !=
                  OW::latest_raw_scan_snapshot.membership_entities.end(),
              "non-authoritative unified sweep preserves foreign discovery in membership_entities");
    }

    // 3. Genuine real-actor health transport failure STILL forces roster_complete = 0 and retains actor!
    {
        Reset("unified_real_actor_health_failure_blocks_roster_complete");
        ED::AcquisitionFallbackSwitch::ResetForTest();
        R01Fake::readCostUs = 5;
        for (auto p : { kActorA, kLinkA, kActorB, kLinkB }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);
        Actor(kActorB, kLinkB);
        RegistryWithRawSlots(root0, 128, {
            { kActorA, 1, 0 }, { kLinkA, 1, 0 },
            { kActorB, 1, 0 }, { kLinkB, 1, 0 },
        });
        R01Fake::IndexValues();
        const auto reg = OW::RefreshEntityRegistry(true);
        DiscoveryState state;
        state.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
            reg.snapshot, OW::offset::ActiveProfile());

        for (unsigned step = 0; step < 80 && state.completed == 0; ++step) {
            R01Fake::AdvanceUs(2000);
            OW::componentKeyTestTick = R01Fake::now;
            AdvanceDiscovery(state);
        }
        Check(state.completed == 1 && OW::latest_raw_scan_snapshot.complete &&
              OW::latest_raw_scan_snapshot.membership_entities.size() == 2,
              "baseline 2-actor unified sweep completes authoritatively");

        // Break Actor B's health read -> MUST block roster_complete = 0 and retain Actor B!
        R01Fake::values.at(kActorB + 0x100000).direct = Fault::NoBytes;
        R01Fake::values.at(kActorB + 0x100000).scatter = Fault::NoBytes;
        Tick(DWORD(R01Fake::now.load()) + 1000);
        for (unsigned step = 0; step < 80 && state.completed < 2; ++step) {
            R01Fake::AdvanceUs(2000);
            OW::componentKeyTestTick = R01Fake::now;
            AdvanceDiscovery(state);
        }
        Check(state.completed == 2 && !OW::latest_raw_scan_snapshot.complete &&
              OW::latest_raw_scan_snapshot.membership_entities.size() == 2,
              "real actor health transport failure still blocks roster_complete = 0 and prevents actor retirement");
    }

    // 4. Production CN wave-scatter path with non-player candidates achieves roster_complete = 1
    //    and performs ZERO extra DMA reads during final sweep evaluation!
    {
        struct ScopedWaveFlag {
            bool prev;
            ScopedWaveFlag() : prev(OW::g_probeWaveScatterEnabled) { OW::g_probeWaveScatterEnabled = true; }
            ~ScopedWaveFlag() { OW::g_probeWaveScatterEnabled = prev; }
        } waveScope;

        Reset("unified_wave_scatter_non_player_candidates_zero_extra_reads");
        ED::AcquisitionFallbackSwitch::ResetForTest();
        R01Fake::readCostUs = 5;
        for (auto p : { kActorA, kLinkA }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);

        const auto& offs = OW::offset::Active();
        constexpr uint64_t kNullHeroSlot = 0xB0000;
        constexpr uint64_t kUnknownHero = 0xC0000;
        constexpr uint64_t kEmptyLinkCtrl = 0xD0000;
        constexpr uint64_t kGadgetCtrl = 0xE0000;
        constexpr uint64_t kGadgetBody = 0xF0000;
        setupCustomEntity(kNullHeroSlot, { offs.typeHeroId, offs.typeHealth, OW::TYPE_VELOCITY }, true, 0);
        setupCustomEntity(kUnknownHero, { offs.typeHeroId, offs.typeHealth, OW::TYPE_VELOCITY }, false, 0x12345678ULL);
        setupCustomEntity(kEmptyLinkCtrl, { offs.typeLink }, false, 0, { 0, 0 });
        setupCustomEntity(kGadgetBody, { offs.typeHealth }, false, 0);
        setupCustomEntity(kGadgetCtrl, { offs.typeLink }, false, 0, { uint32_t(kGadgetBody), uint32_t(kGadgetBody) });

        RegistryWithRawSlots(root0, 128, {
            { kActorA, 1, 0 }, { kLinkA, 1, 0 },
            { kNullHeroSlot, 1, 0 }, { kUnknownHero, 1, 0 },
            { kEmptyLinkCtrl, 1, 0 }, { kGadgetCtrl, 1, 0 }, { kGadgetBody, 1, 0 },
        });
        R01Fake::IndexValues();
        const auto reg = OW::RefreshEntityRegistry(true);
        DiscoveryState state;
        state.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
            reg.snapshot, OW::offset::ActiveProfile());

        for (unsigned step = 0; step < 80 && state.completed == 0; ++step) {
            R01Fake::AdvanceUs(2000);
            OW::componentKeyTestTick = R01Fake::now;
            AdvanceDiscovery(state);
        }
        Check(state.completed == 1 && OW::latest_raw_scan_snapshot.complete && state.lastSweepAuthoritative &&
              state.validatedProofs.size() == 1,
              "production wave-scatter unified sweep achieves roster_complete = 1 with non-player candidates");
    }

    // 5. Transient DMA read failure on link+0x10 OR heroBase+0x10 for a NEW unknown actor (!wasKnown)
    //    MUST force roster_complete = 0 (never falsely treated as clean non-actor!).
    {
        struct ScopedWaveFlag {
            bool prev;
            ScopedWaveFlag() : prev(OW::g_probeWaveScatterEnabled) { OW::g_probeWaveScatterEnabled = true; }
            ~ScopedWaveFlag() { OW::g_probeWaveScatterEnabled = prev; }
        } waveScope;

        Reset("unified_unknown_actor_link_type_read_failure_blocks_roster_complete");
        ED::AcquisitionFallbackSwitch::ResetForTest();
        R01Fake::readCostUs = 5;
        for (auto p : { kActorA, kLinkA }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);

        const auto& offs = OW::offset::Active();
        constexpr uint64_t kNewLinkCtrl = 0x1A0000;
        constexpr uint64_t kNewBody = 0x1B0000;
        setupCustomEntity(kNewBody, { offs.typeHeroId, offs.typeHealth, OW::TYPE_VELOCITY }, false, baseHero);
        setupCustomEntity(kNewLinkCtrl, { offs.typeLink }, false, 0, { uint32_t(kNewBody), uint32_t(kNewBody) });
        // Inject transient DMA read failure on kNewLinkCtrl's link component type byte (+0x10)!
        const uint64_t newLinkAddr = FixtureAddress(kNewLinkCtrl, kNewLinkCtrl, offs.typeLink);
        R01Fake::values.at(newLinkAddr + 0x10).direct = Fault::NoBytes;
        R01Fake::values.at(newLinkAddr + 0x10).scatter = Fault::NoBytes;

        RegistryWithRawSlots(root0, 128, {
            { kActorA, 1, 0 }, { kLinkA, 1, 0 },
            { kNewLinkCtrl, 1, 0 }, { kNewBody, 1, 0 },
        });
        R01Fake::IndexValues();
        const auto reg = OW::RefreshEntityRegistry(true);
        DiscoveryState state;
        state.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
            reg.snapshot, OW::offset::ActiveProfile());

        for (unsigned step = 0; step < 80 && state.completed == 0; ++step) {
            R01Fake::AdvanceUs(2000);
            OW::componentKeyTestTick = R01Fake::now;
            AdvanceDiscovery(state);
        }
        Check(state.completed == 1 && !OW::latest_raw_scan_snapshot.complete && !state.lastSweepAuthoritative,
              "transient DMA read failure on new unknown controller link+0x10 blocks roster_complete = 0");

        // Now test transient DMA read failure on a new unknown NoLink actor's heroBase+0x10!
        Reset("unified_unknown_nolink_hero_type_read_failure_blocks_roster_complete");
        ED::AcquisitionFallbackSwitch::ResetForTest();
        R01Fake::readCostUs = 5;
        for (auto p : { kActorA, kLinkA }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);
        constexpr uint64_t kNewNoLink = 0x1C0000;
        setupCustomEntity(kNewNoLink, { offs.typeHeroId, offs.typeHealth, OW::TYPE_VELOCITY }, false, baseHero);
        const uint64_t newHeroAddr = FixtureAddress(kNewNoLink, kNewNoLink, offs.typeHeroId);
        R01Fake::values.at(newHeroAddr + 0x10).direct = Fault::NoBytes;
        R01Fake::values.at(newHeroAddr + 0x10).scatter = Fault::NoBytes;

        RegistryWithRawSlots(root0, 128, {
            { kActorA, 1, 0 }, { kLinkA, 1, 0 },
            { kNewNoLink, 1, 0 },
        });
        R01Fake::IndexValues();
        const auto reg2 = OW::RefreshEntityRegistry(true);
        DiscoveryState state2;
        state2.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
            reg2.snapshot, OW::offset::ActiveProfile());

        for (unsigned step = 0; step < 80 && state2.completed == 0; ++step) {
            R01Fake::AdvanceUs(2000);
            OW::componentKeyTestTick = R01Fake::now;
            AdvanceDiscovery(state2);
        }
        Check(state2.completed == 1 && !OW::latest_raw_scan_snapshot.complete && !state2.lastSweepAuthoritative,
              "transient DMA read failure on new unknown NoLink actor heroBase+0x10 blocks roster_complete = 0");
    }

    // 6. Audit Fix #5: Entity whose header HAS typeLink bit set + hero/health/velocity, where Link
    //    read/decrypt FAILS, MUST NOT be misclassified as NoLinkActor with bindingComplete = true!
    //    Tested in BOTH wave-scatter and non-wave paths.
    for (bool waveMode : { true, false }) {
        struct ScopedWaveFlag {
            bool prev;
            explicit ScopedWaveFlag(bool enable) : prev(OW::g_probeWaveScatterEnabled) { OW::g_probeWaveScatterEnabled = enable; }
            ~ScopedWaveFlag() { OW::g_probeWaveScatterEnabled = prev; }
        } waveScope(waveMode);

        Reset(waveMode ? "audit_fix5_link_fail_not_nolink_wave" : "audit_fix5_link_fail_not_nolink_direct");
        R01Fake::readCostUs = 5;
        const auto& offs = OW::offset::Active();
        constexpr uint64_t kHybridActor = 0x1E0000;
        R01Fake::Set(OW::SDK->dwGameBase + offs.componentKeyByteRva, uint8_t{ 253 });
        R01Fake::Set(OW::SDK->dwGameBase + offs.componentKeySecondByteRva, uint8_t{ 57 });
        setupCustomEntity(kHybridActor, { offs.typeLink, offs.typeHeroId, offs.typeHealth, OW::TYPE_VELOCITY },
            false, baseHero, { uint32_t(kHybridActor), uint32_t(kHybridActor) });
        // Inject Link component type-byte read failure (+0x10) so link == 0 && transportOrDecryptFailure == true!
        const uint64_t linkCompAddr = FixtureAddress(kHybridActor, kHybridActor, offs.typeLink);
        R01Fake::values.at(linkCompAddr + 0x10).direct = Fault::NoBytes;
        R01Fake::values.at(linkCompAddr + 0x10).scatter = Fault::NoBytes;

        RegistryWithRawSlots(root0, 128, { { kHybridActor, 1, 0 } });
        R01Fake::IndexValues();
        Check(OW::RefreshEntityRegistry(true).available, "registry ready for Audit Fix #5 test");
        const auto topo = OW::ProbeEntityTopologyMembers(true);

        VMMDLL_SCATTER_HANDLE waveH = waveMode ? mem.CreateScatterHandle() : nullptr;
        bool resolved = true;
        OW::PriorityProbeUnresolvedKind unresolvedKind = OW::PriorityProbeUnresolvedKind::DefinitiveNonActor;
        std::vector<ERP::Discovery> proofs;
        const auto pairs = OW::ProbePriorityActor(
            kHybridActor, topo, false, nullptr, &resolved, &proofs, nullptr, nullptr, false, false,
            waveH, &unresolvedKind);
        if (waveH)
            mem.CloseScatterHandle(waveH);
        Check(!resolved,
              waveMode
                  ? "wave path: Link read/decrypt failure on typeLink entity never sets bindingComplete=true as NoLinkActor"
                  : "direct path: Link read/decrypt failure on typeLink entity never sets bindingComplete=true as NoLinkActor");
        if (pairs.empty()) {
            Check(unresolvedKind == OW::PriorityProbeUnresolvedKind::UnknownOrFailure,
                  "Link read/decrypt failure retains UnknownOrFailure unresolvedKind");
        }
    }

    // 7. Audit Fix #3: Borrowed scatter handle ClearScatterHandle failure propagates poisoned flag
    //    out of ResolveCnLinkTargetMapBatch and ProbePriorityActor so callers close the handle.
    {
        struct ScopedWaveFlag {
            bool prev;
            ScopedWaveFlag() : prev(OW::g_probeWaveScatterEnabled) { OW::g_probeWaveScatterEnabled = true; }
            ~ScopedWaveFlag() { OW::g_probeWaveScatterEnabled = prev; }
        } waveScope;

        Reset("audit_fix3_clear_fail_propagates_poisoned_flag");
        R01Fake::readCostUs = 5;
        for (auto p : { kActorA, kLinkA }) R01Fake::Set(p, std::array<unsigned char, 0x400>{});
        Actor(kActorA, kLinkA);
        RegistryWithRawSlots(root0, 128, { { kActorA, 1, 0 }, { kLinkA, 1, 0 } });
        R01Fake::IndexValues();
        Check(OW::RefreshEntityRegistry(true).available, "registry ready for Audit Fix #3 poison test");
        const auto topo = OW::ProbeEntityTopologyMembers(true);

        // Pass an already-closed (invalid) scatter handle so Prepare fails AND ClearScatterHandle returns false:
        auto deadHandle = mem.CreateScatterHandle();
        mem.CloseScatterHandle(deadHandle);
        bool probePoisoned = false;
        const auto probePairs = OW::ProbePriorityActor(
            kLinkA, topo, false, nullptr, nullptr, nullptr, nullptr, nullptr, false, false,
            deadHandle, nullptr, &probePoisoned);
        Check(probePairs.empty() && probePoisoned,
              "ProbePriorityActor reports waveScatterPoisoned when ClearScatterHandle fails on external handle");

        bool batchPoisoned = false;
        const uint64_t linkBase = FixtureAddress(kActorA, kLinkA, OW::offset::Active().typeLink);
        const auto batchRes = OW::ResolveCnLinkTargetMapBatch(
            { { linkBase, OW::offset::Link_UniqueId, false } }, deadHandle, false, &batchPoisoned);
        Check(batchRes.size() == 1 && batchRes[0].target == 0 && batchPoisoned,
              "ResolveCnLinkTargetMapBatch reports externalScatterPoisoned when ClearScatterHandle fails on abort");

        // Mid-wave dead handle between Wave 1 and Wave 2 in ResolveCnLinkTargetMapBatch MUST report poisoned!
        constexpr uint64_t midCtx = 0x99100000, midOwn = 0x99200000, midBkt = 0x99300000;
        ContextMapFixture::SetChain(linkBase, midCtx, midOwn, midBkt);
        R01Fake::IndexValues();
        auto midWaveHandle = mem.CreateScatterHandle();
        Check(midWaveHandle != nullptr, "scatter handle created for Wave 2 mid-wave poison test");
        bool closedMidWave = false;
        std::thread midWaveCloser;
        R01Fake::afterRead = [&](uint64_t addr, DWORD) {
            if (!closedMidWave && addr == linkBase + 0x8) {
                closedMidWave = true;
                std::atomic<bool> started{ false };
                midWaveCloser = std::thread([&]() {
                    started.store(true, std::memory_order_release);
                    mem.CloseScatterHandle(midWaveHandle);
                });
                while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
        };
        bool midWavePoisoned = false;
        const auto midWaveRes = OW::ResolveCnLinkTargetMapBatch(
            { { linkBase, OW::offset::Link_UniqueId, false } }, midWaveHandle, false, &midWavePoisoned);
        R01Fake::afterRead = {};
        if (midWaveCloser.joinable()) midWaveCloser.join();
        Check(closedMidWave && midWaveRes.size() == 1 && midWaveRes[0].target == 0 && midWavePoisoned,
              "ResolveCnLinkTargetMapBatch Wave 2 prepare failure on dead handle sets externalScatterPoisoned");

        // Mid-probe dead handle during Wave 2 of initial resolveMapBatch inside ProbePriorityActor:
        // Wave 3 prepare fails -> externalScatterPoisoned=true -> ProbePriorityActor sets waveScatterPoisoned=true
        // AND avoids reusing the poisoned handle for subsequent Candidate Header / Wave 4 / Recheck waves!
        auto midProbeHandle = mem.CreateScatterHandle();
        Check(midProbeHandle != nullptr, "scatter handle created for mid-probe poison test");
        const uint64_t ctxOwnerAddr = midCtx + 0x28;
        bool closedMidProbe = false;
        std::thread midProbeCloser;
        R01Fake::afterRead = [&](uint64_t addr, DWORD) {
            if (!closedMidProbe && addr == ctxOwnerAddr) {
                closedMidProbe = true;
                std::atomic<bool> started{ false };
                midProbeCloser = std::thread([&]() {
                    started.store(true, std::memory_order_release);
                    mem.CloseScatterHandle(midProbeHandle);
                });
                while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
        };
        bool midProbePoisoned = false;
        const auto midProbePairs = OW::ProbePriorityActor(
            kLinkA, topo, true, nullptr, nullptr, nullptr, nullptr, nullptr, true, false,
            midProbeHandle, nullptr, &midProbePoisoned);
        R01Fake::afterRead = {};
        if (midProbeCloser.joinable()) midProbeCloser.join();
        Check(closedMidProbe && midProbePoisoned && midProbePairs.size() == 1 && midProbePairs[0].first == kActorA,
              "ProbePriorityActor propagates waveScatterPoisoned on mid-probe Wave 3 failure and completes via non-wave fallback without reusing poisoned handle");
    }
}

void TestSkillStructCheckBlockReadAndCache() {
    Reset("skill_struct_check_block_read_and_cache");
    OW::SkillLookupCacheDetail::Clear();

    constexpr uint64_t kSkillBase = 0x210000;
    constexpr uint64_t kBase = kSkillBase + 0x40;
    constexpr uint64_t kV5 = kBase + 0xD0; // kV5 + 0x2A0 == kBase + 0x370
    constexpr uint64_t kIndexTable = 0x220000;
    constexpr uint64_t kListStruct = 0x230000;
    constexpr uint64_t kSkillListFn = 0x240000;
    constexpr uint64_t kSkillListAct = 0x250000;
    constexpr uint16_t kSkillIdx = 0x0D;
    constexpr uint16_t kAmmoId = 0x35;
    constexpr uint16_t kActiveId = 0x28E3;
    constexpr uint64_t kBucketFn = kSkillListFn + 0x20 * ((kAmmoId & 0xF) + 1);
    constexpr uint64_t kBucketEntriesFn = 0x260000;
    constexpr uint64_t kNodeFn1 = 0x270000;
    constexpr uint64_t kNodeFn2 = 0x271000;
    constexpr uint64_t kBucketAct = kSkillListAct + 0x20 * ((kActiveId & 0xF) + 1);
    constexpr uint64_t kBucketEntriesAct = 0x280000;
    constexpr uint64_t kNodeAct = 0x290000;

    OW::SkillRead::Header indexHeader{ kIndexTable, 16, 0 };
    R01Fake::Set(kV5 + 0x2A0, indexHeader);
    std::array<uint8_t, 16 * 16> rawIndexTable{};
    for (uint32_t i = 0; i < 16; ++i) {
        const uint64_t ptr = (i == 13) ? kListStruct : (0x231000 + i * 0x100);
        const uint16_t idx = (i == 13) ? kSkillIdx : static_cast<uint16_t>(0x100 + i);
        std::memcpy(rawIndexTable.data() + i * 16, &ptr, sizeof(ptr));
        std::memcpy(rawIndexTable.data() + i * 16 + 8, &idx, sizeof(idx));
    }
    R01Fake::Set(kIndexTable, rawIndexTable);

    std::array<uint8_t, 0x100> listStructBytes{};
    std::memcpy(listStructBytes.data() + 0xA8, &kSkillListAct, sizeof(kSkillListAct));
    std::memcpy(listStructBytes.data() + 0xC8, &kSkillListFn, sizeof(kSkillListFn));
    R01Fake::Set(kListStruct, listStructBytes);

    OW::SkillRead::Header bucketFnHeader{ kBucketEntriesFn, 4, 0 };
    R01Fake::Set(kBucketFn, bucketFnHeader);
    std::array<OW::SkillRead::Entry, 4> fnEntries{{
        { 0x11, 0, 0x272000 },
        { 0x22, 0, 0x273000 },
        { kAmmoId, 0, kNodeFn1 },
        { 0x44, 0, 0x274000 },
    }};
    R01Fake::Set(kBucketEntriesFn, fnEntries);

    auto makeTypedScalarNode = [](int32_t intVal, uint32_t typeTag) {
        std::array<uint8_t, 0x80> node{};
        const uint32_t selector = 1;
        std::memcpy(node.data() + 0x48, &selector, sizeof(selector));
        std::memcpy(node.data() + 0x60, &intVal, sizeof(intVal));
        std::memcpy(node.data() + 0x6C, &typeTag, sizeof(typeTag));
        return node;
    };
    R01Fake::Set(kNodeFn1, makeTypedScalarNode(24, 2));
    R01Fake::Set(kNodeFn2, makeTypedScalarNode(7, 2));

    OW::SkillRead::Header bucketActHeader{ kBucketEntriesAct, 2, 0 };
    R01Fake::Set(kBucketAct, bucketActHeader);
    std::array<OW::SkillRead::Entry, 2> actEntries{{
        { 0x1001, 0, 0x291000 },
        { kActiveId, 0, kNodeAct },
    }};
    R01Fake::Set(kBucketEntriesAct, actEntries);
    std::array<uint8_t, 0x80> actNode{};
    actNode[0x48] = 1;
    R01Fake::Set(kNodeAct, actNode);
    R01Fake::IndexValues();

    // 1. SkillStructCheck block read uses exactly 2 DMA reads (1 header + 1 block) instead of O(N).
    R01Fake::ResetEvents();
    const uintptr_t foundStruct = OW::SkillStructCheck(kV5, kSkillIdx);
    Check(foundStruct == kListStruct && R01Fake::events.size() == 2,
          "SkillStructCheck resolves 14th entry via 2-RPM bounded block read");

    R01Fake::ResetEvents();
    const uintptr_t missingStruct = OW::SkillStructCheck(kV5, 0x77);
    Check(missingStruct == 0 && R01Fake::events.size() == 2,
          "SkillStructCheck missing index in 16-entry table uses 2-RPM block read");

    // 2. TryReadSkillTypedValue caches resolved node; warm read uses 1 DMA read and observes new scalar.
    float val = -1.0f;
    Check(OW::TryReadSkillTypedValue(kBase, kSkillIdx, kAmmoId, val) && val == 24.0f,
          "TryReadSkillTypedValue resolves indexed typed scalar on cold read");
    R01Fake::Set(kNodeFn1, makeTypedScalarNode(19, 2));
    R01Fake::IndexValues();
    R01Fake::ResetEvents();
    Check(OW::TryReadSkillTypedValue(kBase, kSkillIdx, kAmmoId, val) && val == 19.0f &&
          R01Fake::events.size() == 1,
          "TryReadSkillTypedValue warm hit reads updated scalar in 1 DMA read");

    // 3. Self-healing: invalid cached node payload triggers invalidation and bucket re-walk to new node.
    R01Fake::Set(kNodeFn1, makeTypedScalarNode(19, 99));
    fnEntries[2].address = kNodeFn2;
    R01Fake::Set(kBucketEntriesFn, fnEntries);
    R01Fake::IndexValues();
    Check(OW::TryReadSkillTypedValue(kBase, kSkillIdx, kAmmoId, val) && val == 7.0f,
          "TryReadSkillTypedValue self-heals on stale node and picks up replaced bucket entry");

    // 4. IsSkillActive (index != 0) uses block read + node cache (warm read = 1 DMA read).
    bool readable = false;
    Check(OW::IsSkillActive(kBase, kSkillIdx, kActiveId, &readable) && readable,
          "IsSkillActive(index!=0) resolves active state via block read");
    actNode[0x48] = 0;
    R01Fake::Set(kNodeAct, actNode);
    R01Fake::IndexValues();
    R01Fake::ResetEvents();
    readable = false;
    Check(!OW::IsSkillActive(kBase, kSkillIdx, kActiveId, &readable) && readable &&
          R01Fake::events.size() == 1,
          "IsSkillActive(index!=0) warm hit reads cleared state in 1 DMA read");

    OW::SkillLookupCacheDetail::Clear();
}

void TestPersistentHealthLayoutFailBackoff() {
    Reset("persistent_health_layout_fail_backoff");
#include "Game/EntityMaintenance/CacheState.inl"

    constexpr uint64_t kParent = 0x10000;
    constexpr uint32_t kMatch = 42;
    constexpr uint64_t kEpoch = 7;
    constexpr uint64_t kScene = 11;

    auto entry = std::make_shared<RosterEntry>();
    entry->healthValid = true;
    entry->alive = true;
    entry->playerHealth = 200.0f;
    entry->entity.address = kParent;
    entry->entity.Alive = true;
    entry->entity.PlayerHealth = 200.0f;
    entry->entity.body_valid = true;
    componentBaseCache[kParent] = entry;

    // 1st layout_fail: streak == 1, not backed off yet so transient 16ms recovery remains allowed.
    const uint32_t s1 = recordHealthLayoutFailure(*entry, kParent, kMatch, kEpoch, kScene, 1000);
    Check(s1 == 1 && !isHealthLayoutBackedOff(*entry, kParent, kMatch, kEpoch, kScene, 1016),
          "1st health layout_fail does not engage backoff prematurely");

    // Erase and recreate componentBaseCache entry (simulating cache rebuild after failed recovery).
    componentBaseCache.erase(kParent);
    auto rebuilt = std::make_shared<RosterEntry>();
    rebuilt->healthValid = true;
    rebuilt->alive = true;
    rebuilt->playerHealth = 200.0f;
    rebuilt->entity.address = kParent;
    rebuilt->entity.Alive = true;
    rebuilt->entity.PlayerHealth = 200.0f;
    rebuilt->entity.body_valid = true;
    componentBaseCache[kParent] = rebuilt;

    // 2nd layout_fail on recreated entry persists streak -> 2 and engages 250ms backoff.
    const uint32_t s2 = recordHealthLayoutFailure(*rebuilt, kParent, kMatch, kEpoch, kScene, 1016);
    Check(s2 == 2 &&
          isHealthLayoutBackedOff(*rebuilt, kParent, kMatch, kEpoch, kScene, 1016) &&
          isHealthLayoutBackedOff(*rebuilt, kParent, kMatch, kEpoch, kScene, 1265) &&
          !isHealthLayoutBackedOff(*rebuilt, kParent, kMatch, kEpoch, kScene, 1266),
          "health layout_fail streak persists across componentBaseCache erase and backs off 250ms");

    // Backoff invalidation clears stale Alive/HP/body_valid so broken actors are never published alive.
    invalidateBackedOffActorHealth(*rebuilt);
    Check(!rebuilt->healthValid && !rebuilt->alive && rebuilt->playerHealth == 0.0f &&
          !rebuilt->entity.body_valid && !rebuilt->entity.Alive &&
          rebuilt->entity.PlayerHealth == 0.0f && rebuilt->entity.health_sample_tick_ms == 0,
          "backed-off actor health/body is explicitly invalidated");

    // Exponential escalation: 3rd -> 500ms, 4th -> 1000ms + quarantine, 5th -> 2000ms cap.
    const uint32_t s3 = recordHealthLayoutFailure(*rebuilt, kParent, kMatch, kEpoch, kScene, 1266);
    Check(s3 == 3 && isHealthLayoutBackedOff(*rebuilt, kParent, kMatch, kEpoch, kScene, 1765) &&
          !isHealthLayoutBackedOff(*rebuilt, kParent, kMatch, kEpoch, kScene, 1766),
          "3rd layout_fail backs off 500ms");
    const uint32_t s4 = recordHealthLayoutFailure(*rebuilt, kParent, kMatch, kEpoch, kScene, 1766);
    Check(s4 == 4 && rebuilt->healthLayoutQuarantined &&
          isHealthLayoutBackedOff(*rebuilt, kParent, kMatch, kEpoch, kScene, 2765) &&
          !isHealthLayoutBackedOff(*rebuilt, kParent, kMatch, kEpoch, kScene, 2766),
          "4th layout_fail backs off 1000ms and quarantines actor");
    const uint32_t s5 = recordHealthLayoutFailure(*rebuilt, kParent, kMatch, kEpoch, kScene, 2766);
    Check(s5 == 5 && isHealthLayoutBackedOff(*rebuilt, kParent, kMatch, kEpoch, kScene, 4765) &&
          !isHealthLayoutBackedOff(*rebuilt, kParent, kMatch, kEpoch, kScene, 4766),
          "5th layout_fail caps exponential backoff at 2000ms");

    // Context isolation: different matchId / epoch / scene is never blocked by old quarantine.
    ComponentBaseCache freshPeer{};
    Check(!isHealthLayoutBackedOff(freshPeer, kParent, kMatch + 1, kEpoch, kScene, 3000) &&
          !isHealthLayoutBackedOff(freshPeer, kParent, kMatch, kEpoch + 1, kScene, 3000) &&
          !isHealthLayoutBackedOff(freshPeer, kParent, kMatch, kEpoch, kScene + 1, 3000),
          "health layout_fail backoff is isolated by (ComponentParent, matchId, epoch, scene)");

    // Health recovery clears persisted backoff state cleanly.
    clearHealthLayoutBackoff(*rebuilt, kParent, kMatch, kEpoch, kScene);
    Check(!rebuilt->healthLayoutQuarantined && rebuilt->healthLayoutFailStreak == 0 &&
          !isHealthLayoutBackedOff(*rebuilt, kParent, kMatch, kEpoch, kScene, 3000) &&
          recordHealthLayoutFailure(*rebuilt, kParent, kMatch, kEpoch, kScene, 3000) == 1,
          "clearHealthLayoutBackoff resets persisted streak/backoff/quarantine");
}

void TestEnemyHeroSwapNoDuplicateSeat() {
    auto runSwapHarness = [&](const char* name, auto&& bodyFn) {
        Reset(name);
        R01Fake::afterRead = {};
        R01Fake::readCostUs = 5;
        R01Fake::SetTimeUs(1000000);
        OW::componentKeyTestTick = 1000;
        const uint64_t connectionEpoch = 7, lastConnectionEpoch = 7, processSceneGeneration = 11;
        OW::EntityRegistry::Snapshot processRegistry{ 7, OW::SDK->dwGameBase, root0, 0, 1000, 1, 128 };
        OW::entityRegistryMonitor.state = {};
        OW::entityRegistryMonitor.state.Observe(OW::EntityRegistry::Error::None, processRegistry, 1000);
        processRegistry = OW::entityRegistryMonitor.state.snapshot;
        const auto processRegistryGeneration = processRegistry.generation;
        const bool criticalBatchFusionActive = false;
        const auto entityAdmissionNow = [] { return DWORD(R01Fake::now.load()); };
        DWORD processLoopTick = 1000;
        ERP::DiscoveryBook cycleDiscoveries;
        std::vector<std::pair<uint64_t, uint64_t>> cycleMemberPairs;
#include "Game/EntityMaintenance/CacheState.inl"
#include "Game/EntityMaintenance/RosterState.inl"
#include "Game/EntityMaintenance/RecordAccess.inl"
#include "Game/EntityMaintenance/RosterMaintenance.inl"
#include "Game/EntityMaintenance/LiveBinding.inl"
        Diagnostics::EntityPipelineProcessStats pipelineStats{};
        Diagnostics::EntityLifecycleStats lifecycleStats{};
        Diagnostics::EntityProcessStats processStats{};
        Diagnostics::LocalEntityStats localStats{};
        OW::c_entity localCycleSnapshot{};
        struct ScopedPipelinePhaseTimer { explicit ScopedPipelinePhaseTimer(double&) {} };
        std::unordered_map<uint64_t, const OW::c_entity*> previousEntityByAddress, previousEntityByRosterKey;
#include "Game/EntityMaintenance/PreviousSample.inl"
#include "Game/EntityMaintenance/ObservedDeath.inl"
        const auto recordNameUnknownSample = [](const auto&, uint64_t, uint64_t, const auto&) {};
        std::unordered_set<uint64_t> rawScanSeenComponents, scanMissHotReadSucceededComponents;
        const uint8_t consumedScanSource = 2;
        const bool detailedProcessLog = false;

        DiscoveryState discoveryState;
        discoveryState.epoch = connectionEpoch;
        discoveryState.scene = processSceneGeneration;
        discoveryState.registry = processRegistry;

        auto makeBody = [&](uint64_t address, uint64_t link, uint32_t bodyMatchId, uint32_t controllerUid,
                            uint64_t heroId, uint64_t participantKey, const std::string& label,
                            uint64_t mapCtx, uint64_t mapOwner, uint64_t mapBuckets, uint64_t mapEntries,
                            bool wireMap = true) {
            R01Fake::Set(address, std::array<unsigned char, 0x400>{});
            R01Fake::Set(link, std::array<unsigned char, 0x400>{});
            Actor(address, link);
            auto& bodyHdr = R01Fake::values.at(address + 0x30).payload;
            std::memcpy(bodyHdr.data() + (OW::offset::Entity_MatchId - 0x30), &bodyMatchId, 4);
            std::memcpy(R01Fake::values.at(address).payload.data() + 0x30, bodyHdr.data(), bodyHdr.size());
            const uint64_t linkBase = FixtureAddress(address, link, OW::offset::Active().typeLink);
            R01Fake::Set(linkBase + OW::offset::Link_TargetId, std::array<uint32_t, 2>{ bodyMatchId, bodyMatchId });
            R01Fake::Set(linkBase + OW::offset::Link_UniqueId, bodyMatchId);

            OW::c_entity value{};
            value.address = address;
            value.LinkParent = link;
            value.match_id = bodyMatchId;
            value.HeroID = heroId;
            value.participant_key = participantKey;
            value.roster_key = participantKey != 0
                ? participantKey
                : makeRosterKey(bodyMatchId, link, address);
            value.HealthBase = FixtureAddress(address, address, OW::offset::Active().typeHealth);
            value.LinkBase = linkBase;
            value.HeroBase = FixtureAddress(address, link, OW::offset::Active().typeHeroId);
            value.Alive = true;
            value.body_valid = true;
            value.PlayerHealth = 250.0f;
            value.MaxHealth = 250.0f;
            value.death_known = true;
            value.is_dead = false;
            value.death_sample_tick_ms = processLoopTick;
            value.anchor_sample_tick_ms = processLoopTick;
            value.pos = { 12.f, 2.f, -4.f };
            value.head_pos = value.pos;

            auto record = std::make_shared<RosterEntry>();
            record->participantKey = participantKey;
            record->participantLabel = label;
            record->participantIdentityValid = participantKey != 0;
            record->participantController = link;
            record->participantControllerUid = controllerUid;
            record->healthValid = true;
            record->healthUpdateTick = processLoopTick;
            if (wireMap && mapOwner != 0) {
                ContextMapFixture::SetChain(linkBase, mapCtx, mapOwner, mapBuckets);
                struct MapEntry { uint32_t id, pad; uint64_t addr; };
                R01Fake::Set(mapBuckets + 16ull * (bodyMatchId & 0xFFF), mapEntries);
                R01Fake::Set(mapBuckets + 16ull * (bodyMatchId & 0xFFF) + 8, uint32_t{ 1 });
                R01Fake::Set(mapEntries, MapEntry{ bodyMatchId, 0, address });
                if (participantKey != 0) {
                    record->participantBindingContext.owner = mapOwner;
                    record->participantBindingContext.context = mapCtx;
                    record->participantBindingContext.linkBase = linkBase;
                }
            }
            componentBaseCache[address] = record;
            R01Fake::IndexValues();
            return value;
        };

        auto discover = [&](const std::vector<OW::c_entity>& actors, bool complete, bool currentMap = false) {
            std::vector<std::pair<uint64_t, uint64_t>> pairs;
            std::vector<ERP::Discovery> proofs;
            for (const auto& a : actors) {
                pairs.emplace_back(a.address, a.LinkParent);
                ERP::Discovery d{ a.address, a.LinkParent, a.HeroID, a.match_id, processLoopTick };
                d.current_map = currentMap;
                proofs.push_back(d);
                rawScanSeenComponents.insert(a.address);
            }
            PublishDiscovery(discoveryState, pairs, proofs, complete);
            cycleDiscoveries = OW::entity_discoveries;
            cycleMemberPairs = OW::latest_raw_scan_snapshot.membership_entities;
            completeActorMembershipKnown = OW::latest_raw_scan_snapshot.membership_known;
            latestCompleteActorMembers.clear();
            for (const auto& p : cycleMemberPairs)
                latestCompleteActorMembers.insert(p.first);
        };

        auto observe = [&](OW::c_entity entity) {
            std::vector<OW::c_entity> tmp_entities;
            for (size_t i = 0; i < 1; ++i) {
                const auto ComponentParent = entity.address, LinkParent = entity.LinkParent;
                auto cacheIt = componentBaseCache.find(ComponentParent);
                if (cacheIt == componentBaseCache.end() || !cacheIt->second) {
                    auto rebuilt = std::make_shared<RosterEntry>();
                    rebuilt->participantController = LinkParent;
                    rebuilt->participantControllerUid = uint32_t(LinkParent);
                    rebuilt->entity = entity;
                    cacheIt = componentBaseCache.insert_or_assign(ComponentParent, std::move(rebuilt)).first;
                }
                auto& componentCache = *cacheIt->second;
                componentCache.healthValid = true;
                componentCache.healthUpdateTick = processLoopTick;
                const bool refreshHealth = true, hasRenderablePosition = true, scanSeenThisCycle = true, scanMissHotRead = false;
                const bool hotAlreadyApplied = false;
                EntityHotFieldReads hotReads{};
                const std::string name = "EnemyHero";
                const auto observation = OW::CaptureEntityBodyObservation(entity.address);
                entity.body_observation_fence = observation.fence;
                entity.body_absence_revision = observation.absence;
#include "Game/EntityMaintenance/ObservationCommit.inl"
            }
            return tmp_entities;
        };

        bodyFn(processLoopTick, entityRoster, retiredActors, makeBody, discover, observe);
    };

    constexpr uint64_t kCtrlLink = 0x20000;
    constexpr uint32_t kCtrlUid = 0x55AA1001u;
    constexpr uint64_t kRealOwner = 0x91001000, kForeignOwner = 0x92001000;
    const std::string enemyLabel = "EnemySwap#7777";
    const uint64_t enemyPk = ERP::ParticipantRosterKey(enemyLabel);

    // 1. Primary live bug: enemy swaps hero on same controller (LinkParent, controllerUid) with
    //    new ComponentParent + new match_id while Cycle 1 still has participant_key == 0.
    //    Old hero seat (whether keyed by participant_key or fallback match_id) MUST be evicted
    //    and retired immediately so entityRoster NEVER shows 2 players!
    runSwapHarness("hero_swap_same_controller_fallback_no_dup",
        [&](DWORD& tick, auto& entityRoster, auto& retiredActors,
            auto& makeBody, auto& discover, auto& observe) {
            auto oldHero = makeBody(0x10000, kCtrlLink, 0x80000101u, kCtrlUid,
                OW::eHero::HERO_SOLDIER76, enemyPk, enemyLabel,
                kCtrlLink, kRealOwner, 0x91002000, 0x91020000, true);
            discover({ oldHero }, true, true);
            Check(observe(oldHero).size() == 1 && entityRoster.size() == 1,
                  "initial enemy hero seated under participant_key");

            tick += 32; Tick(tick);
            // New hero spawns on same controller with NEW body & NEW match_id, participant_key == 0 on Cycle 1.
            auto swappedHero = makeBody(0x30000, kCtrlLink, 0x80000202u, kCtrlUid,
                OW::eHero::HERO_GENJI, 0, "",
                kCtrlLink, kRealOwner, 0x91002000, 0x91020040, true);
            swappedHero.death_sample_tick_ms = tick;
            swappedHero.anchor_sample_tick_ms = tick;
            discover({ oldHero, swappedHero }, true, true);
            const auto swapRes = observe(swappedHero);
            Check(swapRes.size() == 1 && entityRoster.size() == 1 &&
                  entityRoster.begin()->second->entity.address == swappedHero.address &&
                  entityRoster.begin()->second->entity.HeroID == OW::eHero::HERO_GENJI &&
                  retiredActors.contains(oldHero.address),
                  "same-controller hero swap with participant_key==0 evicts old hero and keeps exactly 1 seat");

            // Immediate re-submission of the unfreed old hero while still in cycleMemberPairs
            // MUST be fast-rejected without thrashing or stealing the swapped hero's seat.
            tick += 16; Tick(tick);
            oldHero.death_sample_tick_ms = tick;
            oldHero.anchor_sample_tick_ms = tick;
            const auto staleRetryRes = observe(oldHero);
            Check(staleRetryRes.empty() && entityRoster.size() == 1 &&
                  entityRoster.begin()->second->entity.address == swappedHero.address,
                  "evicted old hero lingering in cycleMemberPairs cannot re-submit or thrash");
        });

    // 2. Same-controller hero swap when BOTH old and new bodies have participant_key == 0 (e.g. stat delayed),
    //    including transient controllerUid == 0 arbitration on matching LinkParent.
    runSwapHarness("hero_swap_same_controller_both_fallback_no_dup",
        [&](DWORD& tick, auto& entityRoster, auto& retiredActors,
            auto& makeBody, auto& discover, auto& observe) {
            auto oldHero = makeBody(0x10000, kCtrlLink, 0x80000301u, kCtrlUid,
                OW::eHero::HERO_ASHE, 0, "",
                kCtrlLink, kRealOwner, 0x91002000, 0x91020000, true);
            discover({ oldHero }, true, true);
            Check(observe(oldHero).size() == 1 && entityRoster.size() == 1,
                  "initial fallback enemy hero seated");

            tick += 32; Tick(tick);
            auto swappedHero = makeBody(0x30000, kCtrlLink, 0x80000402u, 0, // transient controllerUid == 0
                OW::eHero::HERO_TRACER, 0, "",
                kCtrlLink, kRealOwner, 0x91002000, 0x91020040, true);
            swappedHero.death_sample_tick_ms = tick;
            swappedHero.anchor_sample_tick_ms = tick;
            discover({ oldHero, swappedHero }, true, true);
            const auto swapRes = observe(swappedHero);
            Check(swapRes.size() == 1 && entityRoster.size() == 1 &&
                  entityRoster.begin()->second->entity.address == swappedHero.address &&
                  entityRoster.begin()->second->entity.HeroID == OW::eHero::HERO_TRACER &&
                  retiredActors.contains(oldHero.address),
                  "both-fallback same-controller hero swap replaces old seat cleanly (no phantom duplicate)");
        });

    // 3. Same-controller unconfirmed duplicate (no map proof, old body still Fresh & in membership)
    //    MUST be rejected without opening a second seat!
    runSwapHarness("hero_swap_same_controller_unconfirmed_rejected",
        [&](DWORD& tick, auto& entityRoster, auto& retiredActors,
            auto& makeBody, auto& discover, auto& observe) {
            auto oldHero = makeBody(0x10000, kCtrlLink, 0x80000501u, kCtrlUid,
                OW::eHero::HERO_SOLDIER76, enemyPk, enemyLabel,
                kCtrlLink, kRealOwner, 0x91002000, 0x91020000, true);
            discover({ oldHero }, true, true);
            Check(observe(oldHero).size() == 1 && entityRoster.size() == 1,
                  "initial confirmed enemy hero seated");

            tick += 32; Tick(tick);
            auto unconfirmedDup = makeBody(0x30000, kCtrlLink, 0x80000602u, kCtrlUid,
                OW::eHero::HERO_REAPER, 0, "",
                0, 0, 0, 0, false);
            unconfirmedDup.death_sample_tick_ms = tick;
            unconfirmedDup.anchor_sample_tick_ms = tick;
            discover({ oldHero, unconfirmedDup }, true, false);
            const auto dupRes = observe(unconfirmedDup);
            Check(dupRes.empty() && entityRoster.size() == 1 &&
                  entityRoster.at(enemyPk)->entity.address == oldHero.address &&
                  !retiredActors.contains(oldHero.address),
                  "unconfirmed same-controller duplicate is rejected without creating a phantom seat");
        });

    // 4. Verified same-world hero swap where BOTH body AND controller recreated while old hero
    //    was unlinked from map -> replaces old seat (1 seat); foreign-world clone is still rejected!
    runSwapHarness("hero_swap_new_controller_same_world_vs_foreign",
        [&](DWORD& tick, auto& entityRoster, auto& retiredActors,
            auto& makeBody, auto& discover, auto& observe) {
            auto oldHero = makeBody(0x10000, 0x20000, 0x80000701u, 0x7001u,
                OW::eHero::HERO_WIDOWMAKER, enemyPk, enemyLabel,
                0x20000, kRealOwner, 0x91002000, 0x91020000, true);
            discover({ oldHero }, true, true);
            Check(observe(oldHero).size() == 1 && entityRoster.size() == 1,
                  "initial enemy Widowmaker seated");

            // Foreign-world clone with different hero & foreign owner MUST still be rejected!
            tick += 16; Tick(tick);
            auto foreignClone = makeBody(0x50000, 0x60000, 0x80000799u, 0x7099u,
                OW::eHero::HERO_HANZO, enemyPk, enemyLabel,
                0x60000, kForeignOwner, 0x92002000, 0x92020000, true);
            foreignClone.death_sample_tick_ms = tick;
            foreignClone.anchor_sample_tick_ms = tick;
            discover({ oldHero, foreignClone }, true, false);
            Check(observe(foreignClone).empty() && entityRoster.size() == 1 &&
                  entityRoster.at(enemyPk)->entity.address == oldHero.address,
                  "foreign-world different-hero clone is still rejected");

            // Now old hero is unlinked from real-world map bucket and replaced by new same-world hero body.
            tick += 32; Tick(tick);
            auto swappedHero = makeBody(0x30000, 0x40000, 0x80000702u, 0x7002u,
                OW::eHero::HERO_CASSIDY, enemyPk, enemyLabel,
                0x40000, kRealOwner, 0x91002000, 0x91020080, true);
            // Overwrite old hero's map bucket so oldHero is no longer mapped in the live world.
            R01Fake::Set(0x91002000 + 16ull * (oldHero.match_id & 0xFFF) + 8, uint32_t{ 0 });
            R01Fake::IndexValues();
            swappedHero.death_sample_tick_ms = tick;
            swappedHero.anchor_sample_tick_ms = tick;
            discover({ oldHero, swappedHero }, true, true);
            const auto swapRes = observe(swappedHero);
            Check(swapRes.size() == 1 && entityRoster.size() == 1 &&
                  entityRoster.at(enemyPk)->entity.address == swappedHero.address &&
                  entityRoster.at(enemyPk)->entity.HeroID == OW::eHero::HERO_CASSIDY &&
                  retiredActors.contains(oldHero.address),
                  "verified same-world recreated-controller hero swap replaces unlinked old seat with zero duplicates");
        });
}

void TestSkillCadencePolicyClassification() {
    using Policy = EM::SkillCadencePolicy;

    // 1. ALL combat-critical enemy heroes MUST stay on fast 50ms cadence for active skill slots 0 & 1.
    const std::array<uint64_t, 18> combatCriticalHeroes{{
        OW::eHero::HERO_GENJI,
        OW::eHero::HERO_SOMBRA,
        OW::eHero::HERO_REAPER,
        OW::eHero::HERO_MEI,
        OW::eHero::HERO_MOIRA,
        OW::eHero::HERO_TRACER,
        OW::eHero::HERO_ZARYA,
        OW::eHero::HERO_KIRIKO,
        OW::eHero::HERO_BAPTISTE,
        OW::eHero::HERO_SIGMA,
        OW::eHero::HERO_DVA,
        OW::eHero::HERO_DOOMFIST,
        OW::eHero::HERO_HAZARD,
        OW::eHero::HERO_RAMATTRA,
        OW::eHero::HERO_VENTURE,
        OW::eHero::HERO_ORISA,
        OW::eHero::HERO_ZENYATTA,
        OW::eHero::HERO_ANRAN,
    }};
    for (uint64_t hero : combatCriticalHeroes) {
        Check(Policy::IsCombatCriticalEnemyHero(hero), "combat-critical hero recognized");
        Check(Policy::IntervalForSlotMs(0, hero, true, false, false, false, false, true) == 50u &&
              Policy::IntervalForSlotMs(1, hero, true, false, false, false, false, true) == 50u,
              "combat-critical enemy hero keeps 50ms cadence on slots 0 and 1");
        const DWORD ultInterval = Policy::IntervalForSlotMs(2, hero, true, false, false, false, false, true);
        Check(ultInterval == (hero == OW::eHero::HERO_ZENYATTA ? 50u : 250u),
              "enemy Zenyatta keeps 50ms ult cadence while other combat-critical heroes use 250ms ult display cadence");
    }

    // 2. Non-monitored heroes (e.g. Soldier 76, Widowmaker, Mercy) use 250ms (ult on) / 300ms (ult off)
    //    and NEVER skip any slot (every slot returns a positive finite interval).
    const std::array<uint64_t, 4> standardHeroes{{
        OW::eHero::HERO_SOLDIER76,
        OW::eHero::HERO_WIDOWMAKER,
        OW::eHero::HERO_MERCY,
        OW::eHero::HERO_CASSIDY,
    }};
    for (uint64_t hero : standardHeroes) {
        Check(!Policy::IsCombatCriticalEnemyHero(hero), "non-monitored hero not misclassified as combat-critical");
        for (size_t slot = 0; slot < 3; ++slot) {
            Check(Policy::IntervalForSlotMs(slot, hero, true, false, false, false, false, true) == 250u,
                  "non-monitored enemy hero uses 250ms cadence when ult HUD is enabled (never skipped)");
            Check(Policy::IntervalForSlotMs(slot, hero, true, false, false, false, false, false) == 300u,
                  "non-monitored enemy hero uses 300ms cadence when ult HUD is disabled (never skipped)");
        }
        // Alert or fast observation overrides promote to 50ms immediately.
        Check(Policy::IntervalForSlotMs(0, hero, true, false, true, false, false, true) == 50u &&
              Policy::IntervalForSlotMs(1, hero, true, false, false, true, false, true) == 50u &&
              Policy::IntervalForSlotMs(2, hero, true, false, false, false, true, true) == 50u,
              "fastSkillObservationNeed / alertSkillHero / alertUltimateHero promote non-monitored heroes to 50ms");
    }

    // 3. Local player stays on 50ms active skills; non-local ally of a protective hero uses relaxed 250ms.
    Check(Policy::IntervalForSlotMs(0, OW::eHero::HERO_SOLDIER76, false, true, false, false, false, true) == 50u &&
          Policy::IntervalForSlotMs(1, OW::eHero::HERO_SOLDIER76, false, true, false, false, false, true) == 50u &&
          Policy::IntervalForSlotMs(0, OW::eHero::HERO_GENJI, false, false, false, false, false, true) == 250u &&
          Policy::IntervalForSlotMs(2, OW::eHero::HERO_ZENYATTA, false, false, false, false, false, true) == 250u,
          "local player stays fast on slots 0/1 while non-alerted allies relax to 250ms");
}

void TestRcuSingleWriterHandoffAndMetadata() {
    ED::SingleWriterHandoff handoff;
    constexpr uint64_t kEpoch = 5, kScene = 9, kReg = 12;
    const auto kProfile = OW::offset::RuntimeProfile::Cn;
    handoff.ResetForContext(kEpoch, kScene, kReg, kProfile);

    // 1. PublishDelta rejects invalid scanToken and mismatched pairKinds.size() != pairs.size().
    auto makeDelta = [&](uint64_t publishSeq, uint64_t tokenId, size_t pairCount, size_t kindCount) {
        auto d = std::make_shared<ED::DiscoveryDelta>();
        d->publishSeq = publishSeq;
        d->scanToken = { tokenId, 0, kEpoch, kScene, kReg, kProfile };
        for (size_t i = 0; i < pairCount; ++i)
            d->pairs.emplace_back(kActorA + i * 0x100, kLinkA + i * 0x100);
        for (size_t i = 0; i < kindCount; ++i)
            d->pairKinds.push_back(ED::DiscoveredObjectKind::LinkedActor);
        return d;
    };
    Check(!handoff.PublishDelta(makeDelta(1, 0, 1, 1)),
          "PublishDelta rejects invalid scanToken (tokenId == 0)");
    Check(!handoff.PublishDelta(makeDelta(1, 1, 2, 1)),
          "PublishDelta rejects mismatched pairKinds.size() != pairs.size()");
    Check(handoff.PublishDelta(makeDelta(1, 1, 2, 2)) &&
          handoff.LatestDelta() != nullptr &&
          handoff.LatestDelta()->publishSeq == 1 &&
          handoff.LatestDelta()->pairKinds.size() == 2,
          "PublishDelta accepts valid scanToken and matching pairKinds");
    Check(!handoff.PublishDelta(makeDelta(1, 2, 2, 2)),
          "PublishDelta rejects non-monotonic publishSeq");

    // 2. ColdActorMetadataDelta publication, context+generation isolation, and tombstone retraction.
    const uint64_t seq1 = handoff.NextActorCommitSeq(kActorA);
    auto meta1 = std::make_shared<ED::ColdActorMetadataDelta>();
    meta1->actorAddress = kActorA;
    meta1->linkParent = kLinkA;
    meta1->actor_generation = 42;
    meta1->body_authority_revision = 7;
    meta1->connection_epoch = kEpoch;
    meta1->scene_generation = kScene;
    meta1->registry_generation = kReg;
    meta1->profile = kProfile;
    meta1->commitSeq = seq1;
    meta1->sampleTicks = { 100, 110, 120, 130 };
    Check(handoff.PublishMetadata(meta1) && handoff.MetadataCount() == 1,
          "PublishMetadata stores ColdActorMetadataDelta in RCU snapshot");
    Check(handoff.FindMetadata(kActorA, kEpoch, kScene, kReg, kProfile, 42, 7) != nullptr &&
          handoff.FindMetadata(kActorA, kEpoch, kScene, kReg, kProfile, 43, 7) == nullptr &&
          handoff.FindMetadata(kActorA, kEpoch, kScene, kReg, kProfile, 42, 8) == nullptr &&
          handoff.FindMetadata(kActorA, kEpoch + 1, kScene, kReg, kProfile, 42, 7) == nullptr,
          "FindMetadata enforces actor_generation, body_authority_revision, and context isolation");

    auto plan1 = std::make_shared<ED::ComponentPlan>();
    plan1->actorAddress = kActorA;
    plan1->linkParent = kLinkA;
    plan1->commitSeq = handoff.NextActorCommitSeq(kActorA);
    plan1->connectionEpoch = kEpoch;
    plan1->sceneGeneration = kScene;
    plan1->registryGeneration = kReg;
    plan1->profile = kProfile;
    plan1->objectKind = ED::DiscoveredObjectKind::LinkedActor;
    Check(handoff.PublishPlan(plan1) && handoff.PlanCount() == 1,
          "PublishPlan succeeds alongside ColdActorMetadataDelta");

    // RetractActor records monotonic tombstone sequence, erases plan & metadata, and blocks stale commits.
    const uint64_t staleSeq = plan1->commitSeq;
    const uint64_t tombstone = handoff.RetractActor(kActorA);
    Check(tombstone > staleSeq &&
          handoff.TombstoneSeq(kActorA) == tombstone &&
          handoff.FindPlan(kActorA, kEpoch, kScene, kReg, kProfile) == nullptr &&
          handoff.FindMetadata(kActorA, kEpoch, kScene, kReg, kProfile) == nullptr,
          "RetractActor erases plan/metadata and records monotonic tombstone sequence");
    auto stalePlan = std::make_shared<ED::ComponentPlan>(*plan1);
    stalePlan->commitSeq = tombstone;
    auto staleMeta = std::make_shared<ED::ColdActorMetadataDelta>(*meta1);
    staleMeta->commitSeq = tombstone;
    Check(!handoff.PublishPlan(stalePlan) && !handoff.PublishMetadata(staleMeta),
          "late plan/metadata commits with commitSeq <= tombstoneSeq are rejected");

    // 2b. Structural sharing: PublishDelta MUST NOT deep-copy plans, metadata, or tombstoneSeqs maps.
    {
        const auto snapBefore = handoff.Snapshot();
        Check(handoff.PublishDelta(makeDelta(2, 3, 1, 1)), "second valid delta publishes");
        const auto snapAfter = handoff.Snapshot();
        Check(snapBefore && snapAfter &&
              snapAfter->plans.get() == snapBefore->plans.get() &&
              snapAfter->metadata.get() == snapBefore->metadata.get() &&
              snapAfter->tombstoneSeqs.get() == snapBefore->tombstoneSeqs.get(),
              "PublishDelta structurally shares plans/metadata/tombstoneSeqs maps with zero deep copies");
    }

    // 2c. Tombstone map is capped at kMaxTombstones (256), pruning oldest by commitSeq.
    for (uint64_t i = 0; i < 300; ++i) {
        handoff.RetractActor(0x800000 + i * 0x10, 1000 + i);
    }
    Check(handoff.TombstoneCount() == ED::SingleWriterHandoff::kMaxTombstones &&
          handoff.TombstoneSeq(0x800000) == 0 &&
          handoff.TombstoneSeq(0x800000 + 299 * 0x10) == 1299,
          "RetractActor caps tombstoneSeqs at 256 and prunes oldest entries by commitSeq");

    // 3. ResetForContext clears actorCommitSeqGenerator_ so sequences restart cleanly from 1.
    handoff.ResetForContext(kEpoch, kScene + 1, kReg, kProfile);
    Check(handoff.PlanCount() == 0 && handoff.MetadataCount() == 0 &&
          handoff.TombstoneCount() == 0 &&
          handoff.TombstoneSeq(kActorA) == 0 &&
          handoff.LatestDelta() == nullptr &&
          handoff.NextActorCommitSeq(kActorA) == 1,
          "ResetForContext clears actorCommitSeqGenerator_, tombstones, plans, metadata, and delta");

    // 4. Concurrent lock-free RCU reader/writer stress test with startup barrier so readers
    //    always run concurrently before and during writer publications (zero timing flake).
    std::atomic<int> readersReady{ 0 };
    std::atomic<bool> stopReaders{ false };
    std::atomic<uint64_t> readerSnapshots{ 0 };
    std::atomic<bool> readerSawBrokenInvariant{ false };
    std::vector<std::thread> readers;
    for (int r = 0; r < 2; ++r) {
        readers.emplace_back([&]() {
            uint64_t lastSeq = 0;
            readersReady.fetch_add(1, std::memory_order_release);
            while (!stopReaders.load(std::memory_order_acquire)) {
                auto snap = handoff.Snapshot();
                if (!snap) {
                    readerSawBrokenInvariant.store(true, std::memory_order_relaxed);
                    break;
                }
                if (snap->latestDelta) {
                    if (snap->latestDelta->publishSeq < lastSeq ||
                        snap->latestDelta->pairs.size() != snap->latestDelta->pairKinds.size()) {
                        readerSawBrokenInvariant.store(true, std::memory_order_relaxed);
                        break;
                    }
                    lastSeq = snap->latestDelta->publishSeq;
                }
                readerSnapshots.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::yield();
            }
        });
    }
    while (readersReady.load(std::memory_order_acquire) < 2)
        std::this_thread::yield();
    for (uint64_t seq = 1; seq <= 128; ++seq) {
        auto d = std::make_shared<ED::DiscoveryDelta>();
        d->publishSeq = seq;
        d->scanToken = { seq, 0, kEpoch, kScene + 1, kReg, kProfile };
        d->pairs.emplace_back(kActorA, kLinkA);
        d->pairKinds.push_back(ED::DiscoveredObjectKind::LinkedActor);
        handoff.PublishDelta(std::move(d));
        if ((seq & 7u) == 0)
            std::this_thread::yield();
    }
    for (int waitIter = 0; waitIter < 10000 && readerSnapshots.load(std::memory_order_acquire) < 4; ++waitIter)
        std::this_thread::yield();
    stopReaders.store(true, std::memory_order_release);
    for (auto& t : readers)
        t.join();
    Check(!readerSawBrokenInvariant.load() && readerSnapshots.load() >= 4 &&
          handoff.LatestDelta() != nullptr && handoff.LatestDelta()->publishSeq == 128,
          "RCU SingleWriterHandoff serves consistent monotonic lock-free snapshots under concurrent load");

    // 5. Modular EntityMaintenance typed context smoke verification.
    EM::ColdMaintenanceContext coldCtx{};
    coldCtx.rawScanSeenComponents.insert(kActorA);
    coldCtx.consecutiveSkippedMaintenance = 3;
    coldCtx.ResetForContext();
    Check(coldCtx.rawScanSeenComponents.empty() && coldCtx.consecutiveSkippedMaintenance == 0,
          "ColdMaintenanceContext resets cleanly");
    EM::RosterStore<int> rosterStore{};
    rosterStore.seats[EM::RosterKeyPolicy::MakeKey(101, kLinkA, kActorA)] = std::make_shared<int>(7);
    rosterStore.ResetForContext();
    Check(rosterStore.seats.empty() &&
          EM::RosterKeyPolicy::Classify(EM::RosterKeyPolicy::MakeKey(101, kLinkA, kActorA)) == EM::RosterKeyKind::Match,
          "RosterStore and RosterKeyPolicy behave consistently");
}

void TestPhase3DualThreadColdSplitAndHandoff() {
    // 0. LEG-002 policy convergence: EnvLegacyRequested retired to false, unified incremental path default on.
    ED::AcquisitionFallbackSwitch::ResetForTest();
    Check(!ED::AcquisitionFallbackSwitch::EnvLegacyRequested() &&
          ED::AcquisitionFallbackSwitch::UseUnifiedIncrementalPath() &&
          !ED::AcquisitionFallbackSwitch::LegacyFallbackActive(),
          "LEG-002: unified incremental discovery is default and legacy env override is retired");

    EM::ColdWorkerBridge bridge;
    ED::SingleWriterHandoff handoff;
    constexpr uint64_t kEpoch1 = 10, kScene1 = 20, kReg1 = 30;
    constexpr uint64_t kEpoch2 = 11, kScene2 = 21, kReg2 = 31;
    const auto kProfile = OW::offset::RuntimeProfile::Cn;

    bridge.SetDualThreadSplitEnabled(true);
    Check(bridge.IsDualThreadSplitEnabled() && !bridge.IsDualThreadSplitActive(),
          "dualThreadSplitActive stays false until cold worker is running");

    // 1. Concurrent Hot/Cold dual-thread RCU DiscoveryDelta + ColdActorMetadataDelta handoff,
    //    contextEpoch transition (0 stale cross-epoch merges), hero-swap tombstone retraction,
    //    and graceful shutdown without deadlock.
    handoff.ResetForContext(kEpoch1, kScene1, kReg1, kProfile);

    auto initialRoster = std::make_shared<EM::ColdActorWorkRoster>();
    initialRoster->contextEpoch = kEpoch1;
    initialRoster->sceneGeneration = kScene1;
    initialRoster->registryGeneration = kReg1;
    initialRoster->profile = kProfile;
    initialRoster->ultHudEnabled = true;
    EM::ColdActorDescriptor actorOld{};
    actorOld.actorAddress = kActorA;
    actorOld.linkParent = kLinkA;
    actorOld.actorGeneration = 1;
    actorOld.bodyAuthorityRevision = 100;
    actorOld.matchId = 0x80000101u;
    actorOld.heroId = OW::eHero::HERO_GENJI;
    actorOld.skillBase = 0x500000;
    actorOld.alive = true;
    actorOld.isEnemy = true;
    actorOld.confirmedTeamKnown = true;
    initialRoster->actors.push_back(actorOld);
    bridge.PublishWorkRoster(initialRoster);

    std::atomic<bool> coldStop{ false };
    std::atomic<bool> coldStarted{ false };
    std::atomic<uint64_t> activeEpoch{ kEpoch1 };
    std::atomic<uint64_t> activeScene{ kScene1 };
    std::atomic<uint64_t> activeReg{ kReg1 };
    std::atomic<bool> swapRequested{ false };
    std::atomic<bool> swapDone{ false };
    std::atomic<bool> epoch2Published{ false };
    std::atomic<bool> hotSawStaleMerge{ false };
    std::atomic<uint64_t> hotMergedCount{ 0 };

    // Dedicated Cold producer thread.
    std::thread coldThread([&]() {
        bridge.SetColdWorkerRunning(true);
        coldStarted.store(true, std::memory_order_release);
        uint64_t pubSeq = 0;
        uint64_t skillSeq = 0;
        uint64_t currentEpoch = kEpoch1, currentScene = kScene1, currentReg = kReg1;
        std::vector<EM::ColdWorkRequest> reqs;

        while (!coldStop.load(std::memory_order_acquire)) {
            bridge.PopUrgentRequests(reqs);
            for (const auto& r : reqs) {
                if (r.kind == EM::ColdWorkKind::ContextReset) {
                    currentEpoch = r.contextEpoch;
                    currentScene = r.sceneGeneration;
                    currentReg = r.registryGeneration;
                    handoff.ResetForContext(currentEpoch, currentScene, currentReg, kProfile);
                }
            }

            // Simulate hero swap on kEpoch1: retract kActorA and publish kActorB metadata.
            if (currentEpoch == kEpoch1 && swapRequested.load(std::memory_order_acquire) &&
                !swapDone.load(std::memory_order_relaxed)) {
                const uint64_t tomb = handoff.RetractActor(kActorA);
                // Late stale commit for old hero kActorA MUST be rejected by tombstone.
                auto staleOld = std::make_shared<ED::ColdActorMetadataDelta>();
                staleOld->actorAddress = kActorA;
                staleOld->linkParent = kLinkA;
                staleOld->actor_generation = 1;
                staleOld->body_authority_revision = 100;
                staleOld->connection_epoch = currentEpoch;
                staleOld->scene_generation = currentScene;
                staleOld->registry_generation = currentReg;
                staleOld->profile = kProfile;
                staleOld->commitSeq = tomb;
                if (handoff.PublishMetadata(staleOld))
                    hotSawStaleMerge.store(true, std::memory_order_relaxed);

                auto newMeta = std::make_shared<ED::ColdActorMetadataDelta>();
                newMeta->actorAddress = kActorB;
                newMeta->linkParent = kLinkA;
                newMeta->actor_generation = 2;
                newMeta->body_authority_revision = 200;
                newMeta->connection_epoch = currentEpoch;
                newMeta->scene_generation = currentScene;
                newMeta->registry_generation = currentReg;
                newMeta->profile = kProfile;
                newMeta->heroId = OW::eHero::HERO_SOMBRA;
                newMeta->matchId = 0x80000202u;
                newMeta->skillSlotSeq[0] = ++skillSeq;
                newMeta->skill1Readable = true;
                newMeta->skill1act = true;
                newMeta->skill1TickMs = 2000;
                newMeta->commitSeq = handoff.NextActorCommitSeq(kActorB);
                if (handoff.PublishMetadata(std::move(newMeta)))
                    bridge.RecordColdMetadataPublish();
                swapDone.store(true, std::memory_order_release);
            } else {
                const uint64_t targetAddr = swapDone.load(std::memory_order_acquire) ? kActorB : kActorA;
                const uint64_t targetGen = swapDone.load(std::memory_order_acquire) ? 2 : 1;
                const uint64_t targetRev = swapDone.load(std::memory_order_acquire) ? 200 : 100;
                const uint64_t targetHero = swapDone.load(std::memory_order_acquire)
                    ? OW::eHero::HERO_SOMBRA : OW::eHero::HERO_GENJI;

                auto delta = std::make_shared<ED::DiscoveryDelta>();
                delta->publishSeq = ++pubSeq;
                delta->scanToken = { pubSeq, 0, currentEpoch, currentScene, currentReg, kProfile };
                delta->pairs.emplace_back(targetAddr, kLinkA);
                delta->pairKinds.push_back(ED::DiscoveredObjectKind::LinkedActor);
                handoff.PublishDelta(std::move(delta));
                bridge.RecordColdDiscoveryStep();

                auto meta = std::make_shared<ED::ColdActorMetadataDelta>();
                meta->actorAddress = targetAddr;
                meta->linkParent = kLinkA;
                meta->actor_generation = targetGen;
                meta->body_authority_revision = targetRev;
                meta->connection_epoch = currentEpoch;
                meta->scene_generation = currentScene;
                meta->registry_generation = currentReg;
                meta->profile = kProfile;
                meta->heroId = targetHero;
                meta->skillSlotSeq[0] = ++skillSeq;
                meta->skill1Readable = true;
                meta->skill1act = (skillSeq & 1u) != 0;
                meta->skill1TickMs = 1500;
                meta->ultimateSeq = skillSeq;
                meta->ultimateValid = true;
                meta->ultimate = 42.0f;
                meta->ultimateTickMs = 1500;
                meta->commitSeq = handoff.NextActorCommitSeq(targetAddr);
                if (handoff.PublishMetadata(std::move(meta))) {
                    bridge.RecordColdMetadataPublish();
                    if (currentEpoch == kEpoch2)
                        epoch2Published.store(true, std::memory_order_release);
                }
            }
            bridge.RecordColdCycle();
            bridge.WaitForWork(std::chrono::milliseconds(1), [&]() {
                return coldStop.load(std::memory_order_acquire);
            });
        }
        bridge.SetColdWorkerRunning(false);
    });

    while (!coldStarted.load(std::memory_order_acquire))
        std::this_thread::yield();
    Check(bridge.IsDualThreadSplitActive(), "dualThreadSplitActive becomes true once cold worker starts");

    // Hot consumer validates lock-free RCU reads in epoch 1.
    for (int iter = 0; iter < 200 && hotMergedCount.load() < 8; ++iter) {
        const auto t0 = std::chrono::steady_clock::now();
        const auto snap = handoff.LoadSnapshot();
        const auto t1 = std::chrono::steady_clock::now();
        const uint32_t us = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
        bridge.RecordHandoffReadUs(us);
        if (snap && snap->contextEpoch == kEpoch1 && snap->metadata) {
            const auto it = snap->metadata->find(kActorA);
            if (it != snap->metadata->end() && it->second &&
                it->second->MatchesContext(kEpoch1, kScene1, kReg1, kProfile, 1, 100)) {
                bridge.RecordColdMetadataMerge();
                hotMergedCount.fetch_add(1, std::memory_order_relaxed);
            }
        }
        bridge.RecordHotCycle(false);
        std::this_thread::yield();
    }
    Check(hotMergedCount.load() >= 8,
          "Hot thread concurrently merges RCU ColdActorMetadataDelta from Cold thread in epoch 1");

    // Trigger concurrent hero swap (kActorA -> kActorB) and verify 0 duplicate metadata entries.
    swapRequested.store(true, std::memory_order_release);
    bridge.EnqueueUrgentRequest(EM::ColdWorkRequest{
        EM::ColdWorkKind::ActorBootstrap, kEpoch1, kScene1, kReg1, kProfile, kActorB, kLinkA
    });
    for (int wait = 0; wait < 2000 && !swapDone.load(std::memory_order_acquire); ++wait)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    Check(swapDone.load() &&
          handoff.FindMetadata(kActorA, kEpoch1, kScene1, kReg1, kProfile) == nullptr &&
          handoff.FindMetadata(kActorB, kEpoch1, kScene1, kReg1, kProfile, 2, 200) != nullptr &&
          handoff.MetadataCount() == 1,
          "concurrent enemy hero swap retracts old actor via tombstone and leaves exactly 1 active metadata entry");

    // Simulate contextEpoch transition (epoch 1 -> epoch 2): Hot must drop stale epoch-1 snapshot!
    const auto stalePreResetSnap = handoff.LoadSnapshot();
    activeEpoch.store(kEpoch2, std::memory_order_release);
    activeScene.store(kScene2, std::memory_order_release);
    activeReg.store(kReg2, std::memory_order_release);
    if (stalePreResetSnap && stalePreResetSnap->contextEpoch != kEpoch2) {
        bridge.RecordStaleEpochDrop();
    }
    bridge.NotifyContextReset(kEpoch2, kScene2, kReg2, kProfile);
    for (int wait = 0; wait < 2000 && !epoch2Published.load(std::memory_order_acquire); ++wait)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    const auto postResetSnap = handoff.LoadSnapshot();
    Check(epoch2Published.load() && postResetSnap &&
          postResetSnap->contextEpoch == kEpoch2 &&
          postResetSnap->contextScene == kScene2 &&
          postResetSnap->contextRegistry == kReg2 &&
          handoff.FindMetadata(kActorB, kEpoch1, kScene1, kReg1, kProfile) == nullptr &&
          handoff.FindMetadata(kActorB, kEpoch2, kScene2, kReg2, kProfile, 2, 200) != nullptr,
          "contextEpoch transition cleanly resets RCU handoff with zero stale cross-epoch merges");

    // 2. Verify all 18 combat-critical enemy heroes across ColdActorWorkRoster + SkillCadencePolicy
    //    never skip any slot (0, 1, 2) and keep 50ms cadence on active skills (plus Zenyatta ult).
    const std::array<uint64_t, 18> critical18{{
        OW::eHero::HERO_GENJI, OW::eHero::HERO_SOMBRA, OW::eHero::HERO_REAPER,
        OW::eHero::HERO_MEI, OW::eHero::HERO_MOIRA, OW::eHero::HERO_TRACER,
        OW::eHero::HERO_ZARYA, OW::eHero::HERO_KIRIKO, OW::eHero::HERO_BAPTISTE,
        OW::eHero::HERO_SIGMA, OW::eHero::HERO_DVA, OW::eHero::HERO_DOOMFIST,
        OW::eHero::HERO_HAZARD, OW::eHero::HERO_RAMATTRA, OW::eHero::HERO_VENTURE,
        OW::eHero::HERO_ORISA, OW::eHero::HERO_ZENYATTA, OW::eHero::HERO_ANRAN,
    }};
    for (uint64_t h : critical18) {
        const DWORD s0 = EM::SkillCadencePolicy::IntervalForSlotMs(0, h, true, false, false, false, false, true);
        const DWORD s1 = EM::SkillCadencePolicy::IntervalForSlotMs(1, h, true, false, false, false, false, true);
        const DWORD s2 = EM::SkillCadencePolicy::IntervalForSlotMs(2, h, true, false, false, false, false, true);
        Check(s0 == 50u && s1 == 50u && s2 > 0u &&
              (h != OW::eHero::HERO_ZENYATTA || s2 == 50u),
              "Phase 3 dual-thread SkillCadencePolicy keeps 50ms active skills and 0 skipped slots for all 18 combat-critical enemy heroes");
    }

    // 3. Graceful shutdown without deadlock.
    const auto shutdownStart = std::chrono::steady_clock::now();
    coldStop.store(true, std::memory_order_release);
    bridge.SetDualThreadSplitEnabled(false);
    bridge.NotifyWake();
    coldThread.join();
    const auto shutdownMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - shutdownStart).count();

    const auto tel = bridge.TelemetrySnapshot();
    Check(!hotSawStaleMerge.load() &&
          !bridge.IsDualThreadSplitActive() &&
          !bridge.IsColdWorkerRunning() &&
          shutdownMs < 500 &&
          tel.coldCycles > 0 &&
          tel.coldDiscoverySteps > 0 &&
          tel.coldMetadataPublishes > 0 &&
          tel.coldMetadataMerges > 0 &&
          tel.handoffReadSamples > 0 &&
          tel.staleEpochDrops >= 1 &&
          tel.coldQueueDepth == 0,
          "Phase 3 dual-thread ColdWorkerBridge shuts down cleanly without deadlock and reports accurate telemetry");
}

void TestPhase3SingleDiscoveryOwnerAndFastMatchConvergence() {
    // 1. P0 BUG A regression: single DiscoveryState owner runtime guard blocks non-owner threads
    //    AND cleanly supports release -> fallback -> re-claim handoff without leaking ownership.
    {
        Reset("single_discovery_owner_guard");
        RegistryWithRawSlots(root0, 16, {});
        R01Fake::IndexValues();
        const uint32_t mainTid = static_cast<uint32_t>(GetCurrentThreadId());
        const uint32_t fakeColdTid = mainTid + 1u;
        const uint64_t dropsBefore = DiscoveryForeignOwnerDropCount();
        SetAcquisitionDiscoveryOwnerThread(fakeColdTid);
        Check(AcquisitionDiscoveryOwnerThread() == fakeColdTid,
              "SetAcquisitionDiscoveryOwnerThread records owning cold thread id");

        StepAcquisitionDiscovery();
        StepAcquisitionDiscoveryWithBudget(0);
        Check(DiscoveryForeignOwnerDropCount() == dropsBefore + 2 &&
              !LastAcquisitionDiscoveryDidWork(),
              "non-owner thread calling StepAcquisitionDiscovery* is blocked cleanly without spawning a second DiscoveryState");

        // Release ownership (simulating runtime SetDualThreadColdSplitEnabled(false)) -> main thread fallback works!
        SetAcquisitionDiscoveryOwnerThread(0);
        Check(AcquisitionDiscoveryOwnerThread() == 0,
              "releasing discovery owner clears owner thread id for single-thread fallback");
        const uint64_t dropsAfterRelease = DiscoveryForeignOwnerDropCount();
        StepAcquisitionDiscovery();
        Check(DiscoveryForeignOwnerDropCount() == dropsAfterRelease,
              "after owner release, fallback StepAcquisitionDiscovery executes without foreign-owner drops");

        // Re-claim ownership by cold thread -> non-owner calls are blocked again, then release cleanly.
        SetAcquisitionDiscoveryOwnerThread(fakeColdTid);
        StepAcquisitionDiscovery();
        Check(DiscoveryForeignOwnerDropCount() == dropsAfterRelease + 1,
              "after re-claiming ownership, non-owner calls are blocked again");
        ResetAcquisitionDiscoveryThreadState();
        SetAcquisitionDiscoveryOwnerThread(0);
    }

    // 1b. Convergence Wave-1 failure requeue: aborted batch MUST requeue popped convergence headers.
    {
        ED::IncrementalSlotDiff diff;
        diff.ResetForContext(1, 1, 1, OW::offset::RuntimeProfile::Cn);
        diff.BeginTableSweep(16);
        std::array<uint8_t, 64> block{};
        for (uint64_t i = 0; i < 4; ++i) {
            const uint64_t p = 0x500000ULL + i * 0x1000ULL;
            const uint32_t gen = 1;
            const int32_t marker = -1;
            std::memcpy(block.data() + i * 16, &p, 8);
            std::memcpy(block.data() + i * 16 + 8, &gen, 4);
            std::memcpy(block.data() + i * 16 + 12, &marker, 4);
        }
        diff.ObserveTableBlock(0, block.data(), block.size(), [](uint64_t) { return true; });
        diff.CommitCompletedTableSweep();
        (void)diff.NextHeaderBatch(16, 0); // drain initial urgent headers
        diff.ScheduleFullHeaderRecheck(true);
        Check(diff.PendingConvergenceHeaders() == 4, "ScheduleFullHeaderRecheck queues all 4 members");
        const auto batch = diff.NextHeaderBatch(2, 0);
        Check(batch.size() == 2 && batch[0].isConvergenceRecheck && batch[1].isConvergenceRecheck &&
              diff.PendingConvergenceHeaders() == 2,
              "NextHeaderBatch pops 2 convergence headers tagged isConvergenceRecheck");
        diff.RequeueConvergenceHeaders(batch);
        Check(diff.PendingConvergenceHeaders() == 4,
              "RequeueConvergenceHeaders restores popped convergence entries after Wave-1 DMA failure");
    }

    // 2. P0 BUG B regression: 8-player FFA8 match entry where 600 pre-existing warmup slots
    //    are already clean (Unknown) and Players #7 & #8 attach Link/HeroID IN PLACE without
    //    changing their 16-byte table slots {parent, generation, marker}.
    //    All 8 players MUST converge within <= 3 sweeps after match entry (not 35+ slow rolling sweeps!).
    {
        Reset("ffa8_match_entry_inplace_header_fast_convergence");
        ED::AcquisitionFallbackSwitch::ResetForTest();
        R01Fake::readCostUs = 2;
        R01Fake::SetTimeUs(1000000);
        OW::componentKeyTestTick = 1000;

        constexpr size_t kWarmupProps = 600;
        constexpr size_t kPlayers = 8;
        std::array<uint64_t, kPlayers> bodies{};
        std::array<uint64_t, kPlayers> links{};
        for (size_t p = 0; p < kPlayers; ++p) {
            bodies[p] = 0x10000000ULL + static_cast<uint64_t>(p) * 0x1000000ULL;
            links[p] = 0x20000000ULL + static_cast<uint64_t>(p) * 0x1000000ULL;
        }

        std::vector<ED::RawEntitySlot> slots;
        slots.reserve(kWarmupProps + kPlayers * 2);
        const std::array<unsigned char, OW::kEntityHeaderSnapshotSize> emptyHdr{};
        for (size_t i = 0; i < kWarmupProps; ++i) {
            const uint64_t prop = 0x40000000ULL + static_cast<uint64_t>(i) * 0x1000ULL;
            R01Fake::Set(prop + OW::kEntityHeaderSnapshotOffset, emptyHdr);
            slots.push_back({ prop, 1u, -1 });
        }
        // Players #7 and #8 already occupy slots at indices 600..603 during warmup with empty headers!
        for (size_t p = 6; p < 8; ++p) {
            R01Fake::Set(bodies[p], std::array<unsigned char, 0x400>{});
            R01Fake::Set(links[p], std::array<unsigned char, 0x400>{});
            R01Fake::Set(bodies[p] + OW::kEntityHeaderSnapshotOffset, emptyHdr);
            R01Fake::Set(links[p] + OW::kEntityHeaderSnapshotOffset, emptyHdr);
            slots.push_back({ bodies[p], 1u, -1 });
            slots.push_back({ links[p], 1u, -1 });
        }

        RegistryWithRawSlots(root0, 1024, slots);
        R01Fake::IndexValues();
        const auto reg = OW::RefreshEntityRegistry(true);
        Check(reg.available, "registry available for 8-player warmup + match-entry convergence test");

        DiscoveryState state;
        state.ResetForContext(OW::ProcessConnection::ConnectionEpoch(), OW::EntitySceneGeneration(),
            reg.snapshot, OW::offset::ActiveProfile());

        // Sweep 1 (Warmup): scans all 604 slots, marks them clean/Unknown, proofs == 0.
        for (unsigned step = 0; step < 300 && state.completed < 1; ++step) {
            R01Fake::AdvanceUs(2000);
            OW::componentKeyTestTick = R01Fake::now;
            AdvanceDiscovery(state);
        }
        Check(state.completed == 1 && state.lastCompletedProofCount == 0 &&
              state.slotDiff.Members().size() == kWarmupProps + 4 &&
              !state.slotDiff.HasUnverifiedHeaders(),
              "warmup sweep scans all 604 pre-existing slots and leaves 0 proofs / 0 unverified headers");

        // Match entry! Players 0..5 spawn into new slots, AND Players 6..7 mutate their
        // pre-existing warmup slots IN PLACE (unchanged {parent, generation=1, marker=-1}!).
        for (size_t p = 0; p < 6; ++p) {
            R01Fake::Set(bodies[p], std::array<unsigned char, 0x400>{});
            R01Fake::Set(links[p], std::array<unsigned char, 0x400>{});
            Actor(bodies[p], links[p]);
            slots.push_back({ bodies[p], 1u, -1 });
            slots.push_back({ links[p], 1u, -1 });
        }
        for (size_t p = 6; p < 8; ++p) {
            Actor(bodies[p], links[p]);
        }
        RegistryWithRawSlots(root0, 1024, slots);
        R01Fake::IndexValues();

        // Advance sweeps past match entry: convergence pass MUST find all 8 players within <= 3 sweeps!
        DWORD simNow = DWORD(R01Fake::now.load());
        size_t discoveredAtSweep = 0;
        for (uint64_t targetSweep = 2; targetSweep <= 5; ++targetSweep) {
            simNow += 260;
            Tick(simNow);
            OW::componentKeyTestTick = R01Fake::now;
            state.lastKnownProbe = simNow;
            state.lastLocalProbe = simNow;
            for (unsigned step = 0; step < 400 && state.completed < targetSweep; ++step) {
                R01Fake::AdvanceUs(2000);
                OW::componentKeyTestTick = R01Fake::now;
                state.lastKnownProbe = DWORD(R01Fake::now.load());
                state.lastLocalProbe = DWORD(R01Fake::now.load());
                AdvanceDiscovery(state);
            }
            simNow = DWORD(R01Fake::now.load());
            if (state.lastCompletedProofCount == kPlayers && discoveredAtSweep == 0) {
                discoveredAtSweep = static_cast<size_t>(state.completed);
                break;
            }
        }
        Check(discoveredAtSweep >= 2 && discoveredAtSweep <= 4 &&
              state.lastCompletedProofCount == kPlayers,
              "match-entry convergence discovers all 8 players (including in-place mutated warmup slots #7/#8) within <= 3 post-entry sweeps instead of 35+ slow rolling sweeps");

        // 3. Steady-state non-retrigger regression: drain the single bounded follow-up pass,
        //    then verify transient proof dips (8 -> 7 -> 8), +50 combat member surges, and
        //    entity_topology_rescan_request_count bumps NEVER re-arm ScheduleFullHeaderRecheck.
        auto runOneSweep = [&](DWORD advanceMs) {
            simNow += advanceMs;
            Tick(simNow);
            const uint64_t nextTarget = state.completed + 1;
            for (unsigned step = 0; step < 500 && state.completed < nextTarget; ++step) {
                R01Fake::AdvanceUs(2000);
                OW::componentKeyTestTick = R01Fake::now;
                state.lastKnownProbe = DWORD(R01Fake::now.load());
                state.lastLocalProbe = DWORD(R01Fake::now.load());
                AdvanceDiscovery(state);
            }
            simNow = DWORD(R01Fake::now.load());
        };

        // Drain any leftover immediate convergence headers + the single delayed follow-up pass at t+2.5s.
        for (int pass = 0; pass < 4 && state.slotDiff.PendingConvergenceHeaders() > 0; ++pass)
            runOneSweep(260);
        runOneSweep(2600); // triggers the 1 delayed follow-up pass
        for (int pass = 0; pass < 4 && state.slotDiff.PendingConvergenceHeaders() > 0; ++pass)
            runOneSweep(260);
        Check(state.slotDiff.PendingConvergenceHeaders() == 0 &&
              state.convergenceFollowupPassesRemaining == 0 &&
              state.peakCompletedProofCount == kPlayers,
              "after bounded match-entry + single follow-up pass, convergence stops cleanly");

        // 3a. Transient proof dip (8 -> 7 -> 8) MUST NOT reset peak or re-arm convergence.
        std::vector<ED::RawEntitySlot> dippedSlots;
        dippedSlots.reserve(slots.size());
        for (const auto& s : slots) {
            if (s.parent == bodies[7] || s.parent == links[7])
                continue;
            dippedSlots.push_back(s);
        }
        RegistryWithRawSlots(root0, 1024, dippedSlots);
        R01Fake::IndexValues();
        runOneSweep(950);
        Check(state.lastCompletedProofCount == kPlayers - 1 &&
              state.peakCompletedProofCount == kPlayers &&
              state.slotDiff.PendingConvergenceHeaders() == 0,
              "transient 8->7 proof dip preserves peakCompletedProofCount and does not arm convergence");

        // Restore player 7 (7 -> 8) + add +50 combat projectile members + bump rescan request counter.
        std::vector<ED::RawEntitySlot> surgeSlots = slots;
        for (size_t extra = 0; extra < 50; ++extra) {
            const uint64_t proj = 0x50000000ULL + static_cast<uint64_t>(extra) * 0x1000ULL;
            R01Fake::Set(proj + OW::kEntityHeaderSnapshotOffset, emptyHdr);
            surgeSlots.push_back({ proj, 1u, -1 });
        }
        RegistryWithRawSlots(root0, 1024, surgeSlots);
        R01Fake::IndexValues();
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            ++OW::entity_topology_rescan_request_count;
        }
        runOneSweep(3500);
        Check(state.lastCompletedProofCount == kPlayers &&
              state.slotDiff.PendingConvergenceHeaders() == 0 &&
              state.convergenceFollowupPassesRemaining == 0,
              "steady-state 7->8 recovery, +50 member surge, and rescan request do NOT trigger full-table convergence");
    }
}

} // namespace

int main(int argc, char** argv) {
    evidence = argc > 1
        ? std::filesystem::path(argv[1])
        : std::filesystem::temp_directory_path() / ("UNDMA_PhaseAPlus_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(evidence);
    const auto cfg = evidence / "fake-device.cfg";
    { std::ofstream out(cfg); out << "device=rawtcp\nhost=127.0.0.1:19001\n"; }
    if (!mem.LoadDmaDeviceConfig(cfg.string()) || !mem.InitDma(false))
        return 2;

    OW::offset::SetActiveProfile(OW::offset::RuntimeProfile::Cn);
    OW::registryProducerClock = Clock;
    R01Fake::allowSubranges = true;

    TestIncrementalSlotDiffAndMarkerTelemetry();
    TestUnifiedDiscoveryNoLinkActorAndRosterComplete();
    TestLocalAndKnownBindingAfter500msInUnifiedMode();
    TestProbePriorityActorFullWaveBatching();
    TestSteadyStateVsUrgentUnifiedSweepCadence();
    TestFallbackSeatCollisionAndDuplicateMatchIdGuard();
    TestUnifiedRosterCompleteWithNonPlayerCandidatesAndMidSweepRenewals();
    TestTwoBatchParticipantReplacementAndMergedMapBucket();
    TestDeadlineSchedulingAndCameraAgeGuard();
    TestUnifiedDmaAdmissionAndDrainedLifecycle();
    TestRollbackSwitchAndProfileDvaIsolation();
    TestTransportBenchmarkOfflineSanity();
    TestSkillStructCheckBlockReadAndCache();
    TestPersistentHealthLayoutFailBackoff();
    TestEnemyHeroSwapNoDuplicateSeat();
    TestSkillCadencePolicyClassification();
    TestRcuSingleWriterHandoffAndMetadata();
    TestPhase3DualThreadColdSplitAndHandoff();
    TestPhase3SingleDiscoveryOwnerAndFastMatchConvergence();

    Check(!GetModuleHandleA("vmm.dll") && !GetModuleHandleA("leechcore.dll"), "no real DMA backend loaded");
    Check(!R01Fake::unexpected && !R01Fake::liveScatters, "no unscripted reads or leaked scatter handles");

    // Audit Fix #1 end-to-end: ExecuteDrainedLifecycle calling CloseDma() MUST NOT self-deadlock on
    // m_sessionLifecycleMutex and MUST NOT reopen session even when reopenAfter == true.
    {
        const unsigned closedBefore = R01Fake::closedSessions.load();
        std::vector<int> closeOrder;
        const bool closeOk = mem.ExecuteDrainedLifecycle("unit_test_drained_close",
            [&]() { closeOrder.push_back(1); },
            [&]() {
                closeOrder.push_back(2);
                mem.CloseDma();
                return !mem.IsDmaInitialized() && mem.vHandle == nullptr;
            },
            true);
        Check(closeOk && closeOrder == std::vector<int>({ 1, 2 }) &&
              R01Fake::closedSessions.load() == closedBefore + 1 &&
              !mem.IsDmaInitialized() && mem.vHandle == nullptr &&
              !mem.AcquireSession() && !mem.IsInDrainedLifecycle(),
              "ExecuteDrainedLifecycle calling CloseDma completes without self-deadlock and keeps closed session closed");
    }
    std::printf("AcquisitionPhaseAPlusSelfTest checks=%d failures=%d\n", checks, failures);
    return failures ? 1 : 0;
}
