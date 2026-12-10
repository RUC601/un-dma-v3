#include "Game/EntityDiscovery/AcquisitionPolicy.hpp"
#include "Game/EntityDiscovery/DiscoveryContract.hpp"
#include "Game/EntityDiscovery/IncrementalSlotDiff.hpp"
#include "Game/EntityMaintenance/DeadlineScheduler.hpp"
#include "Game/EngineTrace/UnicornBackend.hpp"
#include "Memory/DmaAdmission.hpp"
#include "Memory/KeyState.hpp"
#include "Memory/Memory.h"
#include "Memory/RemoteMenuCursor.hpp"
#include "Game/Entity.hpp"
#include "Game/Overwatch.hpp"
#include "Game/profiles/LayoutProbe.hpp"
#include "Game/profiles/ProfileState.hpp"
#include "Renderer/MonitorSelection.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <thread>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool cond, const char* msg) {
    ++g_checks;
    if (!cond) {
        ++g_failures;
        std::fprintf(stderr, "[FAIL] %s\n", msg);
    }
}

void TestDmaAdmissionHotVsRayAndDrainedMutex() {
    V2::Memory::DmaAdmissionController ctrl;
    ctrl.Open(true);
    ctrl.SetSerializedPriorityMode(true);
    std::atomic<bool> cancel{false};

    // Acquire Hot ticket and verify Ray waits until Hot releases.
    auto hotTicket = ctrl.Acquire({V2::Memory::DmaReadClass::Hot, 0, 0}, cancel);
    Check(static_cast<bool>(hotTicket), "Hot ticket acquired");

    std::atomic<bool> rayEntered{false};
    std::atomic<bool> rayAcquired{false};
    std::thread rayThread([&] {
        rayEntered.store(true, std::memory_order_release);
        auto rayTicket = ctrl.Acquire({V2::Memory::DmaReadClass::Ray, 0, 0}, cancel);
        rayAcquired.store(static_cast<bool>(rayTicket), std::memory_order_release);
    });
    while (!rayEntered.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    Check(!rayAcquired.load(std::memory_order_acquire), "Ray blocked while Hot holds serialized lane");
    hotTicket.Release();
    rayThread.join();
    Check(rayAcquired.load(std::memory_order_acquire), "Ray acquired after Hot released");

    // Concurrent ExecuteDrained mutual exclusion (Audit Fix #2):
    // Thread B must not overlap or reopen admission while Thread A's drained action runs.
    std::atomic<bool> inA{false};
    std::atomic<bool> releaseA{false};
    std::atomic<bool> bStartedWhileAIn{false};
    std::thread tA([&] {
        ctrl.ExecuteDrained(true, [&] {
            inA.store(true, std::memory_order_release);
            while (!releaseA.load(std::memory_order_acquire))
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            inA.store(false, std::memory_order_release);
        });
    });
    while (!inA.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    std::thread tB([&] {
        ctrl.ExecuteDrained(false, [&] {
            if (inA.load(std::memory_order_acquire))
                bStartedWhileAIn.store(true, std::memory_order_release);
        });
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    releaseA.store(true, std::memory_order_release);
    tA.join();
    tB.join();
    Check(!bStartedWhileAIn.load(std::memory_order_acquire), "ExecuteDrained actions serialized strictly");
    // Thread B executed with reopenAfter=false after A finished, so admission stays closed.
    auto closedTicket = ctrl.Acquire({V2::Memory::DmaReadClass::Hot, 0, 0}, cancel);
    Check(!closedTicket && closedTicket.RejectReason() == V2::Memory::DmaAdmissionRejectReason::Closed,
        "Final ExecuteDrained(false) keeps admission closed");
}

void TestPageStoreNonBlockingCacheAndInFlightDedup() {
    auto store = std::make_shared<OW::EngineTrace::PageStore>();
    constexpr uint64_t kPageHit = 0x10000ull;
    constexpr uint64_t kPageMiss = 0x20000ull;
    store->pages.emplace(kPageHit, std::vector<uint8_t>(4096, 0x5Au));

    std::atomic<bool> fetchStarted{false};
    std::atomic<bool> releaseFetch{false};
    std::atomic<int> dmaFetches{0};

    // Simulate UnicornBackend::EnsurePage's PageStore protocol directly across 3 concurrent engines:
    // Engine A fetches kPageMiss (slow DMA); Engine B hits kPageHit immediately;
    // Engine C faults kPageMiss and deduplicates onto A's single DMA fetch.
    auto fetchFromStore = [&](uint64_t page, std::vector<uint8_t>& outBytes) -> bool {
        outBytes.assign(4096, 0);
        bool served = false;
        {
            std::unique_lock<std::mutex> lock(store->mutex);
            for (;;) {
                auto it = store->pages.find(page);
                if (it != store->pages.end()) {
                    std::memcpy(outBytes.data(), it->second.data(), 4096);
                    ++store->stats.hits;
                    served = true;
                    break;
                }
                if (store->inFlightPages.insert(page).second)
                    break;
                store->cv.wait(lock, [&] {
                    return store->inFlightPages.count(page) == 0 ||
                           store->pages.count(page) != 0;
                });
            }
        }
        if (!served) {
            ++dmaFetches;
            fetchStarted.store(true, std::memory_order_release);
            while (!releaseFetch.load(std::memory_order_acquire))
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            std::fill(outBytes.begin(), outBytes.end(), 0xA5u);
            std::lock_guard<std::mutex> lock(store->mutex);
            store->inFlightPages.erase(page);
            store->pages.emplace(page, outBytes);
            ++store->stats.fetches;
            store->cv.notify_all();
        }
        return true;
    };

    std::vector<uint8_t> bytesA, bytesB, bytesC;
    std::thread engA([&] { fetchFromStore(kPageMiss, bytesA); });
    while (!fetchStarted.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    // Engine B MUST hit cached kPageHit immediately while Engine A is blocked in slow DMA!
    const auto t0 = std::chrono::steady_clock::now();
    const bool hitOk = fetchFromStore(kPageHit, bytesB);
    const auto hitElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    Check(hitOk && bytesB[0] == 0x5Au && hitElapsedMs < 50,
        "Cached PageStore hit is not blocked by another engine's in-flight DMA fetch");

    // Engine C faults same kPageMiss -> waits on cv and deduplicates onto A's fetch.
    std::thread engC([&] { fetchFromStore(kPageMiss, bytesC); });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    releaseFetch.store(true, std::memory_order_release);
    engA.join();
    engC.join();

    Check(dmaFetches.load() == 1, "Duplicate concurrent fault on same page triggers only 1 DMA fetch");
    Check(bytesA[0] == 0xA5u && bytesC[0] == 0xA5u, "Both A and C receive fetched page bytes");
    Check(store->stats.fetches == 1 && store->stats.hits == 2, "PageStore stats track 1 fetch + 2 hits");
}

void TestCaptureRaySetupSeedCancelAndDeadline() {
    // V3 Gate #1: CaptureRaySetupSeedWithProbes aborts immediately when cancel/epoch predicate fires.
    std::atomic<bool> cancelled{true};
    std::atomic<int> enumCalls{0};
    std::atomic<int> readCalls{0};
    Memory::RaySetupSeed seed{};
    const bool okCancelled = Memory::CaptureRaySetupSeedWithProbes(
        0x100000ull, 0x7FF600000000ull, 0x5A98000u, 500, seed,
        [&](std::vector<Memory::ThreadSnapshot>&) { ++enumCalls; return true; },
        [&](uintptr_t, void*, size_t) { ++readCalls; return true; },
        [&]() { return cancelled.load(std::memory_order_acquire); });
    Check(!okCancelled && enumCalls.load() == 0 && readCalls.load() == 0,
        "CaptureRaySetupSeedWithProbes aborts before touching SDK when already cancelled");

    // Mid-scan cancellation inside inner thread/page loop stops immediately.
    cancelled.store(false, std::memory_order_release);
    enumCalls.store(0);
    readCalls.store(0);
    const bool okMidCancel = Memory::CaptureRaySetupSeedWithProbes(
        0x100000ull, 0x7FF600000000ull, 0x5A98000u, 2000, seed,
        [&](std::vector<Memory::ThreadSnapshot>& threads) {
            ++enumCalls;
            threads.clear();
            Memory::ThreadSnapshot t{};
            t.tid = 1;
            t.stackLimit = 0x200000ull;
            t.stackBase = 0x220000ull; // 32 pages
            threads.push_back(t);
            return true;
        },
        [&](uintptr_t, void* buf, size_t sz) {
            std::memset(buf, 0, sz);
            if (++readCalls >= 2)
                cancelled.store(true, std::memory_order_release);
            return true;
        },
        [&]() { return cancelled.load(std::memory_order_acquire); });
    Check(!okMidCancel && enumCalls.load() == 1 && readCalls.load() == 2,
        "CaptureRaySetupSeedWithProbes aborts inside inner page loop on cancel");
}

void TestIncrementalSlotDiffAndDeadlineAntiStarvation() {
    OW::EntityDiscovery::IncrementalSlotDiff diff;
    diff.ResetForContext(1, 1, 1, OW::offset::RuntimeProfile::Cn);
    diff.BeginTableSweep(2);
    std::array<uint8_t, 32> block{};
    const uint64_t parent1 = 0x100000ull;
    const uint32_t gen1 = 1;
    const int32_t markerNeg1 = -1;
    std::memcpy(block.data(), &parent1, 8);
    std::memcpy(block.data() + 8, &gen1, 4);
    std::memcpy(block.data() + 12, &markerNeg1, 4);
    diff.ObserveTableBlock(0, block.data(), block.size(), [](uint64_t p) { return p >= 0x10000ull; });
    diff.CommitCompletedTableSweep();

    // Passive marker == -1 telemetry keeps slot (never prunes).
    Check(diff.Contains(parent1) && diff.Stats().markerTelemetry.lastSweepMarkerNeg1 == 1,
        "IncrementalSlotDiff retains marker==-1 slot and records passive telemetry");

    OW::EntityDiscovery::PositiveCandidates::Fingerprint fp{};
    fp.match = 42;
    diff.ObserveHeader(parent1, fp, true, 0x999ull, true, 0, 0, 100, 1, 2, 3,
        [](uint64_t id) { return id == 0x999ull; }, true);
    Check(diff.IsWorldObject(parent1), "WorldObject classified on exact poolId");

    // Audit Fix #6: generation change invalidates stale WorldObject immediately, and failed pool read keeps headerDirty.
    diff.BeginTableSweep(2);
    const uint32_t gen2 = 2;
    std::memcpy(block.data() + 8, &gen2, 4);
    diff.ObserveTableBlock(0, block.data(), block.size(), [](uint64_t p) { return p >= 0x10000ull; });
    diff.CommitCompletedTableSweep();
    Check(!diff.IsWorldObject(parent1), "Generation change invalidates stale WorldObject classification");
    diff.ObserveHeader(parent1, fp, true, 0, false, 0, 0, 200, 1, 2, 3,
        [](uint64_t id) { return id == 0x999ull; }, /*hasPoolPtr=*/true);
    std::vector<std::pair<uint64_t, uint32_t>> ids;
    Check(!diff.CachedMemberIds(ids) && diff.HasUnverifiedHeaders(),
        "Failed Wave 2 pool read keeps entry dirty and CachedMemberIds incomplete");

    // Audit Fix #9: CycleDeadlineBudget anti-starvation floor.
    OW::EntityMaintenance::CycleDeadlineBudget tightBudget{1000};
    uint32_t skipped = 0;
    uint32_t grantedCount = 0;
    uint32_t outlineGrantedCount = 0;
    for (int i = 0; i < 8; ++i) {
        const uint64_t b = tightBudget.MaintenanceBudgetUsWithAntiStarvation(900, true, skipped);
        if (b > 0) ++grantedCount;
        const bool runOutline = tightBudget.ShouldRunOutlineMaintenance(900, true, b, 250);
        Check(runOutline == (b > 0),
            "ShouldRunOutlineMaintenance runs on tight hot cycles iff anti-starvation budget was granted");
        if (runOutline) ++outlineGrantedCount;
    }
    Check(grantedCount == 2, "CycleDeadlineBudget anti-starvation grants bounded quantum every 4 tight cycles");
    Check(outlineGrantedCount == 2, "Outline maintenance receives anti-starvation forward progress instead of starving");
    Check(tightBudget.ShouldRunOutlineMaintenance(900, true, 500, 250),
        "Consumed maintenance budget still allows bounded outline maintenance");
    Check(tightBudget.ShouldRunOutlineMaintenance(900, false, 0, 250),
        "Idle hot batch always allows outline maintenance");
    Check(!tightBudget.ShouldRunOutlineMaintenance(900, true, 0, 250),
        "Tight hot cycle without budget or tail slack suppresses outline maintenance");
    Check(tightBudget.ShouldRunOutlineMaintenance(300, true, 0, 250),
        "Sufficient tail slack allows outline maintenance");

    // Phase B SingleWriterHandoff contract: D.Va skeleton_form & ActiveProfile isolation.
    OW::EntityDiscovery::SingleWriterHandoff handoff;
    handoff.ResetForContext(1, 2, 3, OW::offset::RuntimeProfile::Cn);
    auto plan = std::make_shared<OW::EntityDiscovery::ComponentPlan>();
    plan->actorAddress = 0x50000ull;
    plan->commitSeq = handoff.NextActorCommitSeq(0x50000ull);
    plan->connectionEpoch = 1;
    plan->sceneGeneration = 2;
    plan->registryGeneration = 3;
    plan->profile = OW::offset::RuntimeProfile::Cn;
    plan->skeletonForm = OW::SkeletonSemantics::Form::DvaMech;
    plan->objectKind = OW::EntityDiscovery::DiscoveredObjectKind::LinkedActor;
    Check(handoff.PublishPlan(plan), "SingleWriterHandoff publishes plan");
    Check(handoff.FindPlan(0x50000ull, 1, 2, 3, OW::offset::RuntimeProfile::Cn,
            OW::SkeletonSemantics::Form::DvaPilot, OW::EntityDiscovery::DiscoveredObjectKind::LinkedActor) == nullptr,
        "SingleWriterHandoff rejects D.Va pilot lookup against mech plan");
    Check(handoff.FindPlan(0x50000ull, 1, 2, 3, OW::offset::RuntimeProfile::World155284,
            OW::SkeletonSemantics::Form::DvaMech, OW::EntityDiscovery::DiscoveredObjectKind::LinkedActor) == nullptr,
        "SingleWriterHandoff rejects cross-profile lookup");
}

void TestHostInputLaneAndChunking() {
    // Scheme B adaptive polling policy checks.
    const auto detached = KeyState::SelectAdaptivePollInterval(false, true, true, true, true, true, 1000, 1000);
    Check(detached.mode == KeyState::PollMode::Detached && detached.intervalMs >= 10,
        "KeyState detached poll interval stays >= 10 ms");

    const auto attachedIdle = KeyState::SelectAdaptivePollInterval(true, true, true, false, false, false, 0, 5000);
    Check(attachedIdle.mode == KeyState::PollMode::AttachedIdle && attachedIdle.intervalMs == 10,
        "KeyState attached idle poll interval is 10 ms");

    const auto attachedKeyDown = KeyState::SelectAdaptivePollInterval(true, true, true, true, false, false, 0, 5000);
    Check(attachedKeyDown.mode == KeyState::PollMode::AttachedActive && attachedKeyDown.intervalMs == 3,
        "KeyState attached key-down switches to 3 ms active poll");

    const auto attachedHoldover = KeyState::SelectAdaptivePollInterval(
        true, true, true, false, false, false, 5000, 5000 + KeyState::kActiveHoldoverMs);
    Check(attachedHoldover.mode == KeyState::PollMode::AttachedActive && attachedHoldover.intervalMs == 3,
        "KeyState holds 3 ms active poll within holdover window");

    const auto attachedHoldoverExpired = KeyState::SelectAdaptivePollInterval(
        true, true, true, false, false, false, 5000, 5000 + KeyState::kActiveHoldoverMs + 1);
    Check(attachedHoldoverExpired.mode == KeyState::PollMode::AttachedIdle && attachedHoldoverExpired.intervalMs == 10,
        "KeyState drops back to 10 ms idle poll after holdover expires");

    const auto attachedCursorActive = KeyState::SelectAdaptivePollInterval(true, true, false, false, true, false, 0, 9000);
    Check(attachedCursorActive.mode == KeyState::PollMode::AttachedActive && attachedCursorActive.intervalMs == 3,
        "KeyState remote-cursor active keeps 3 ms active poll");

    KeyState::KeyStateBitmap bitmap{};
    bitmap[0] = 0x01; // VK 0 bit only (unused)
    Check(!KeyState::HasAnyKeyDownInBitmap(bitmap), "HasAnyKeyDownInBitmap ignores VK 0");
    bitmap[VK_LBUTTON / 4] = static_cast<uint8_t>(1u << ((VK_LBUTTON % 4) * 2));
    Check(KeyState::HasAnyKeyDownInBitmap(bitmap), "HasAnyKeyDownInBitmap detects mouse button press");

    // KeyState module image chunking <= 32 KB and sparse RVA preservation.
    std::vector<uint8_t> modImage;
    size_t maxObservedChunk = 0;
    size_t chunkCalls = 0;
    const bool chunkOk = KeyState::ReadChunkedModuleImage(
        0xFFFFF80000000000ull,
        100 * 1024, // 100 KB -> 4 chunks (32, 32, 32, 4)
        modImage,
        [&](uint64_t addr, uint8_t* dst, size_t len, DWORD& bytesRead, bool& aborted) {
            (void)aborted;
            ++chunkCalls;
            maxObservedChunk = (std::max)(maxObservedChunk, len);
            if (addr == 0xFFFFF80000000000ull + 32 * 1024) {
                bytesRead = 0; // simulate paged-out middle chunk
                return false;
            }
            std::memset(dst, 0xAB, len);
            bytesRead = static_cast<DWORD>(len);
            return true;
        },
        []() { return false; });
    Check(chunkOk && chunkCalls == 4 && maxObservedChunk <= 32 * 1024 &&
          modImage.size() == 100 * 1024 && modImage[0] == 0xAB &&
          modImage[32 * 1024] == 0x00 && modImage[64 * 1024] == 0xAB,
        "KeyState::ReadChunkedModuleImage enforces <= 32 KB chunks and preserves sparse RVA layout");

    // RemoteMenuCursor <= 32 KB chunking + lock-free cursor cache.
    std::vector<uint8_t> winBuf, winValid;
    size_t maxWinChunk = 0;
    size_t winCalls = 0;
    const size_t okWinChunks = RemoteMenuCursor::Detail::ReadKernelWindowChunked(
        0xFFFFF90000000000ull,
        0x80000, // 512 KB -> 16 x 32 KB chunks
        winBuf,
        winValid,
        [&](uint64_t, uint8_t* dst, size_t len, bool& aborted) {
            (void)aborted;
            ++winCalls;
            maxWinChunk = (std::max)(maxWinChunk, len);
            std::memset(dst, 0x33, len);
            return true;
        },
        []() { return false; });
    Check(okWinChunks == 16 && winCalls == 16 && maxWinChunk <= 32 * 1024 && winValid.size() == 16,
        "RemoteMenuCursor::ReadKernelWindowChunked enforces <= 32 KB per-chunk Cold reads");

    RemoteMenuCursor::Detail::LockFreeCursorCache cache;
    RemoteMenuCursor::CachedCursorSample sample{};
    cache.Store(true, 640, 360, 1920, 1080, 10000, 0x1234000ull);
    Check(cache.Load(sample, 0x1234000ull, 10050) && sample.x == 640 && sample.y == 360 &&
          sample.hostWidth == 1920 && sample.hostHeight == 1080,
        "RemoteMenuCursor lock-free cache returns fresh cursor sample");
    Check(!cache.Load(sample, 0x9999000ull, 10050),
        "RemoteMenuCursor lock-free cache rejects mismatched gafAsyncKeyState address");
    Check(!cache.Load(sample, 0x1234000ull, 10000 + RemoteMenuCursor::Detail::kCursorCacheMaxAgeMs + 1),
        "RemoteMenuCursor lock-free cache rejects stale sample");
    cache.Invalidate();
    Check(!cache.Load(sample, 0x1234000ull, 10050),
        "RemoteMenuCursor lock-free cache clears on Invalidate");
}

void TestDmaAdmissionHardening() {
    std::atomic<bool> cancel{false};

    // 1. Self-deadlock guard: calling ExecuteDrained/CloseAndDrain/WaitDrained while holding a ticket.
    {
        V2::Memory::DmaAdmissionController ctrl;
        ctrl.Open(true);
        ctrl.SetSerializedPriorityMode(true);
        auto ticket = ctrl.Acquire({V2::Memory::DmaReadClass::Hot, 0, 0}, cancel);
        Check(static_cast<bool>(ticket) && ctrl.CurrentThreadNestDepth() == 1,
            "DmaAdmission tracks nest depth 1 for held ticket");

        bool actionRan = false;
        const bool drainedOk = ctrl.ExecuteDrained(true, [&] { actionRan = true; });
        const uint64_t closeRes = ctrl.CloseAndDrain();
        const uint64_t waitRes = ctrl.WaitDrained();
        const auto stats = ctrl.SnapshotStats();
        Check(!drainedOk && !actionRan && closeRes == 0 && waitRes == 0 &&
              stats.open && stats.rejectedSelfDrain == 3,
            "DmaAdmission self-deadlock guard rejects drain calls from ticket holder without closing");

        ticket.Release();
        Check(ctrl.CurrentThreadNestDepth() == 0, "DmaAdmission nest depth returns to 0 on release");
        const bool afterReleaseOk = ctrl.ExecuteDrained(true, [&] { actionRan = true; });
        Check(afterReleaseOk && actionRan,
            "DmaAdmission ExecuteDrained succeeds once ticket is released");
    }

    // 2. ThreadNestStore overflow (> 8 controllers simultaneously nested on one thread).
    {
        constexpr size_t kControllers = 12;
        std::vector<std::unique_ptr<V2::Memory::DmaAdmissionController>> ctrls;
        std::vector<V2::Memory::DmaAdmissionController::Ticket> outerTickets;
        std::vector<V2::Memory::DmaAdmissionController::Ticket> innerTickets;
        for (size_t i = 0; i < kControllers; ++i) {
            auto c = std::make_unique<V2::Memory::DmaAdmissionController>();
            c->Open(true);
            c->SetSerializedPriorityMode(true);
            outerTickets.push_back(c->Acquire({V2::Memory::DmaReadClass::Hot, 0, 0}, cancel));
            ctrls.push_back(std::move(c));
        }
        bool allNestedOk = true;
        for (size_t i = 0; i < kControllers; ++i) {
            auto nested = ctrls[i]->Acquire({V2::Memory::DmaReadClass::Cold, 0, 0}, cancel);
            if (!nested || ctrls[i]->CurrentThreadNestDepth() != 2)
                allNestedOk = false;
            innerTickets.push_back(std::move(nested));
        }
        innerTickets.clear();
        outerTickets.clear();
        bool allZero = true;
        for (size_t i = 0; i < kControllers; ++i) {
            if (ctrls[i]->CurrentThreadNestDepth() != 0)
                allZero = false;
        }
        Check(allNestedOk && allZero,
            "DmaAdmission ThreadNestStore handles >8 nested controllers without dropping nest state");
    }

    // 3. Control anti-starvation fairness & Cold/Ray progress under continuous Control + Hot load.
    {
        V2::Memory::DmaAdmissionController ctrl;
        ctrl.Open(true);
        ctrl.SetSerializedPriorityMode(true);
        std::atomic<bool> stopLoad{false};
        std::atomic<uint64_t> controlGrants{0};
        std::atomic<uint64_t> hotGrants{0};
        std::atomic<uint64_t> coldGrants{0};
        std::atomic<uint64_t> rayGrants{0};

        auto hold = ctrl.Acquire({V2::Memory::DmaReadClass::Hot, 0, 0}, cancel);

        std::thread controlWorker([&] {
            while (!stopLoad.load(std::memory_order_acquire)) {
                auto t = ctrl.Acquire({V2::Memory::DmaReadClass::Control, 0, 0}, cancel);
                if (t) {
                    controlGrants.fetch_add(1, std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::microseconds(150));
                }
            }
        });
        std::thread hotWorker([&] {
            while (!stopLoad.load(std::memory_order_acquire)) {
                auto t = ctrl.Acquire({V2::Memory::DmaReadClass::Hot, 0, 0}, cancel);
                if (t) {
                    hotGrants.fetch_add(1, std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::microseconds(150));
                }
            }
        });
        std::thread coldWorker([&] {
            for (int i = 0; i < 6; ++i) {
                auto t = ctrl.Acquire({V2::Memory::DmaReadClass::Cold, 0, 0}, cancel);
                if (t) coldGrants.fetch_add(1, std::memory_order_relaxed);
            }
        });
        std::thread rayWorker([&] {
            for (int i = 0; i < 6; ++i) {
                auto t = ctrl.Acquire({V2::Memory::DmaReadClass::Ray, 0, 0}, cancel);
                if (t) rayGrants.fetch_add(1, std::memory_order_relaxed);
            }
        });

        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        hold.Release();
        coldWorker.join();
        rayWorker.join();
        stopLoad.store(true, std::memory_order_release);
        controlWorker.join();
        hotWorker.join();
        Check(coldGrants.load() == 6 && rayGrants.load() == 6 &&
              controlGrants.load() > 0 && hotGrants.load() > 0,
            "DmaAdmission bounds Control/Hot fairness so Cold and Ray never starve under contention");
    }

    // 4. Targeted wakeup handoff when a higher-priority waiter expires on deadline.
    {
        V2::Memory::DmaAdmissionController ctrl;
        ctrl.Open(true);
        ctrl.SetSerializedPriorityMode(true);
        auto hold = ctrl.Acquire({V2::Memory::DmaReadClass::Hot, 0, 0}, cancel);

        std::atomic<bool> expiredRejected{false};
        std::atomic<bool> coldAcquired{false};
        std::thread expiringControl([&] {
            const uint64_t shortDeadline = V2::Memory::AdmissionNowUs() + 8000;
            auto t = ctrl.Acquire({V2::Memory::DmaReadClass::Control, shortDeadline, 0}, cancel);
            if (!t && t.RejectReason() == V2::Memory::DmaAdmissionRejectReason::DeadlineExpired)
                expiredRejected.store(true, std::memory_order_release);
        });
        std::thread waitingCold([&] {
            auto t = ctrl.Acquire({V2::Memory::DmaReadClass::Cold, 0, 0}, cancel);
            if (t) coldAcquired.store(true, std::memory_order_release);
        });

        expiringControl.join();
        hold.Release();
        waitingCold.join();
        Check(expiredRejected.load(std::memory_order_acquire) &&
              coldAcquired.load(std::memory_order_acquire),
            "DmaAdmission targeted wakeup hands off cleanly after higher-priority waiter expires");
    }

    // 5. Monotonic instanceId_ prevents address-reuse aliasing in ThreadNestStore.
    {
        alignas(V2::Memory::DmaAdmissionController) unsigned char storage[sizeof(V2::Memory::DmaAdmissionController)];
        auto* first = new (storage) V2::Memory::DmaAdmissionController();
        const uint64_t firstId = first->InstanceId();
        first->~DmaAdmissionController();
        auto* second = new (storage) V2::Memory::DmaAdmissionController();
        const uint64_t secondId = second->InstanceId();
        Check(firstId != 0 && secondId > firstId && second->CurrentThreadNestDepth() == 0,
            "DmaAdmission assigns monotonic instanceId_ so recreated controllers at same address never alias");
        second->~DmaAdmissionController();
    }
}

void TestDeathmatchSameTeamAs() {
    constexpr uint32_t kRed = 1u << 0x17;
    constexpr uint32_t kBlue = 1u << 0x18;
    constexpr uint32_t kDeathmatch = 1u << 0x1B; // 0x08000000

    OW::c_entity ffaA{};
    ffaA.team_known = true;
    ffaA.team_key = kDeathmatch;

    OW::c_entity ffaB{};
    ffaB.team_known = true;
    ffaB.team_key = kDeathmatch;

    Check(!ffaA.SameTeamAs(ffaB) && !ffaB.SameTeamAs(ffaA),
        "FFA8 deathmatch players with shared 0x08000000 team_key are never SameTeamAs");

    OW::c_entity red1{}, red2{}, blue1{}, unknown{}, zeroKey{};
    red1.team_known = true; red1.team_key = kRed;
    red2.team_known = true; red2.team_key = kRed;
    blue1.team_known = true; blue1.team_key = kBlue;
    unknown.team_known = false; unknown.team_key = kRed;
    zeroKey.team_known = true; zeroKey.team_key = 0;

    Check(red1.SameTeamAs(red2) && red2.SameTeamAs(red1),
        "Regular same-team Red players return SameTeamAs == true");
    Check(blue1.SameTeamAs(blue1),
        "Regular same-team Blue players return SameTeamAs == true");
    Check(!red1.SameTeamAs(blue1) && !blue1.SameTeamAs(red1),
        "Opposing Red/Blue players return SameTeamAs == false");
    Check(!red1.SameTeamAs(unknown) && !unknown.SameTeamAs(red1) && !unknown.SameTeamAs(unknown),
        "Unknown team_known entities return SameTeamAs == false");
    Check(!zeroKey.SameTeamAs(zeroKey),
        "Zero team_key returns SameTeamAs == false");
    Check(!ffaA.SameTeamAs(red1) && !red1.SameTeamAs(ffaA),
        "Deathmatch entity vs regular team entity returns SameTeamAs == false");
}

void TestPhase3SerializedAdmissionTelemetryAndStress() {
    V2::Memory::DmaAdmissionController ctrl;
    ctrl.Open(true);
    ctrl.SetSerializedPriorityMode(true);
    std::atomic<bool> cancel{false};
    std::atomic<bool> stopWorkers{false};
    std::atomic<uint64_t> hotGrants{0};
    std::atomic<uint64_t> coldGrants{0};
    std::atomic<uint64_t> controlGrants{0};
    std::atomic<uint64_t> rayGrants{0};
    std::atomic<bool> drainObservedZeroActive{false};
    std::atomic<bool> selfDrainGuardTriggered{false};

    // 300 Hz Hot thread + high-frequency Cold/Control/Ray contention.
    std::thread hotThread([&] {
        while (hotGrants.load(std::memory_order_acquire) < 35 &&
               !stopWorkers.load(std::memory_order_acquire)) {
            auto t = ctrl.Acquire({V2::Memory::DmaReadClass::Hot, 0, 0}, cancel);
            if (t) {
                if (hotGrants.load(std::memory_order_relaxed) == 10) {
                    bool ran = false;
                    if (!ctrl.ExecuteDrained(true, [&] { ran = true; }) && !ran)
                        selfDrainGuardTriggered.store(true, std::memory_order_release);
                }
                hotGrants.fetch_add(1, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::microseconds(120));
                t.Release();
                std::this_thread::sleep_for(std::chrono::milliseconds(3));
            } else {
                std::this_thread::yield();
            }
        }
    });

    std::thread coldThread([&] {
        while (!stopWorkers.load(std::memory_order_acquire)) {
            auto t = ctrl.Acquire({V2::Memory::DmaReadClass::Cold, 0, 0}, cancel);
            if (t) {
                coldGrants.fetch_add(1, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::microseconds(180));
                t.Release();
            } else {
                std::this_thread::yield();
            }
        }
    });

    std::thread controlThread([&] {
        while (!stopWorkers.load(std::memory_order_acquire)) {
            auto t = ctrl.Acquire({V2::Memory::DmaReadClass::Control, 0, 0}, cancel);
            if (t) {
                controlGrants.fetch_add(1, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::microseconds(100));
                t.Release();
                std::this_thread::sleep_for(std::chrono::milliseconds(3));
            } else {
                std::this_thread::yield();
            }
        }
    });

    std::thread rayThread([&] {
        while (!stopWorkers.load(std::memory_order_acquire)) {
            auto t = ctrl.Acquire({V2::Memory::DmaReadClass::Ray, 0, 0}, cancel);
            if (t) {
                rayGrants.fetch_add(1, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::microseconds(150));
                t.Release();
            } else {
                std::this_thread::yield();
            }
        }
    });

    // Mid-run ExecuteDrained barrier while all 4 classes contend.
    while (hotGrants.load(std::memory_order_acquire) < 15)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const uint64_t epochBefore = ctrl.Epoch();
    const bool midDrainOk = ctrl.ExecuteDrained(true, [&] {
        const auto s = ctrl.SnapshotStats();
        drainObservedZeroActive.store(s.activeReads == 0 && !s.open, std::memory_order_release);
    });
    const uint64_t epochAfter = ctrl.Epoch();

    hotThread.join();
    stopWorkers.store(true, std::memory_order_release);
    coldThread.join();
    controlThread.join();
    rayThread.join();

    const auto p3 = ctrl.GetPhase3LatencyStats();
    const auto full = ctrl.SnapshotStats();
    Check(midDrainOk && drainObservedZeroActive.load(std::memory_order_acquire) &&
          epochAfter == epochBefore + 1 && full.activeReads == 0 && full.open,
        "Phase 3 mid-stress ExecuteDrained drains to 0 active reads, bumps epoch, and reopens cleanly");
    Check(selfDrainGuardTriggered.load(std::memory_order_acquire) && full.rejectedSelfDrain >= 1,
        "Phase 3 stress verifies self-deadlock guard from Hot ticket holder");
    Check(hotGrants.load() >= 35 && coldGrants.load() > 0 && controlGrants.load() > 0 && rayGrants.load() > 0,
        "Phase 3 serialized priority grants all 4 classes (Hot/Control/Cold/Ray) without starvation");
    Check(p3.serializedPriorityEnabled &&
          p3.hotWaitSamples >= 35 &&
          p3.hotWaitUsP95 <= p3.hotWaitUsP99 && p3.hotWaitUsP99 <= p3.hotWaitUsMax &&
          p3.coldQuantumSamples == coldGrants.load() &&
          p3.coldQuantumUsP95 <= p3.coldQuantumUsP99 && p3.coldQuantumUsP99 <= p3.coldQuantumUsMax &&
          p3.coldQuantumUsMax > 0 &&
          p3.coldMaxWaitMs >= 0.0 && p3.rayMaxWaitMs >= 0.0,
        "Phase 3 GetPhase3LatencyStats records ordered Hot wait and Cold quantum percentiles");

    ctrl.ResetStats();
    const auto afterReset = ctrl.GetPhase3LatencyStats();
    Check(afterReset.hotWaitSamples == 0 && afterReset.coldQuantumSamples == 0 &&
          afterReset.hotWaitUsMax == 0 && afterReset.coldQuantumUsMax == 0,
        "DmaAdmissionController::ResetStats resets Phase 3 latency rings and counters");
}

void TestLayoutProbeAndKeyStateCrossBuild() {
    // 1. LayoutProbe::ProbeCamera: axis-aligned camera orientations must NOT be rejected.
    {
        static constexpr uint64_t kBase = 0x7FF600000000ULL;
        static constexpr uint64_t kP1 = 0x18AA04D6940ULL;
        static constexpr uint64_t kP2 = 0x18AA3500000ULL;
        static constexpr uint64_t kP3 = 0x18AA06A0040ULL;
        const auto& worldProfile = V2::Profiles::profiles[1]; // World 155284
        const auto& off = worldProfile.Offsets();
        // World155284 DecodeCameraRoot: (encoded + key1) ^ key2 == kP1
        const uint64_t kEncoded = (kP1 ^ off.offset_viewmatrix_xor_key2) - off.offset_viewmatrix_xor_key;

        // Standard OW projection matrix (m11=-0.795, m22=1.414, m14=1.0, m34=1.0, m43=0.1)
        const std::array<float, 16> proj{
            -0.79536f, 0.0f, 0.0f, 1.0f,
             0.0f, 1.41411f, 0.0f, 0.0f,
             0.0f, 0.0f, -0.00001f, 1.0f,
             0.0f, 0.0f, 0.1f, 0.0f
        };

        // Case A: Facing +X axis (yaw=+90 deg): Right=(0,0,-1), Up=(0,1,0), Forward=(1,0,0)
        // => combined[0] = Right.x * proj.m11 == 0.0f! Must still Match.
        const std::array<float, 16> viewFacingX{
             0.0f, 0.0f,  1.0f, 0.0f,
             0.0f, 1.0f,  0.0f, 0.0f,
            -1.0f, 0.0f,  0.0f, 0.0f,
             10.0f, -2.0f, 5.0f, 1.0f
        };
        auto runWithView = [&](const std::array<float, 16>& view, uint64_t encodedVal) {
            const uint32_t dx11Backend = 1u;
            auto reader = [&](uint64_t at, void* dst, size_t n) -> bool {
                if (at == kBase + off.Address_viewmatrix_base && n == 8) {
                    std::memcpy(dst, &encodedVal, 8); return true;
                }
                if (at == kP1 + off.VM_P1 && n == 8) {
                    std::memcpy(dst, &kP2, 8); return true;
                }
                if (at == kP2 + off.VM_P2 && n == 8) {
                    std::memcpy(dst, &kP3, 8); return true;
                }
                if (at == kP2 + off.VM_BackendTypeOffset && n == 4) {
                    std::memcpy(dst, &dx11Backend, 4); return true;
                }
                if (at == kP3 + off.VM_ViewMatrix && n == 64) {
                    std::memcpy(dst, view.data(), 64); return true;
                }
                if (at == kP3 + off.VM_ProjMatrix && n == 64) {
                    std::memcpy(dst, proj.data(), 64); return true;
                }
                return false;
            };
            return V2::Profiles::ProbeCamera(worldProfile, kBase, reader, [] { return true; });
        };

        const auto probeX = runWithView(viewFacingX, kEncoded);
        Check(probeX.status == V2::Profiles::ProbeStatus::Match &&
              std::abs(probeX.combined[0]) <= 1e-6f &&
              probeX.p1 == kP1 && probeX.p2 == kP2 && probeX.p3 == kP3,
            "LayoutProbe::ProbeCamera accepts valid +X axis camera where combined[0]==0");

        // Case B: Looking straight up (pitch=+90 deg): Right=(1,0,0), Up=(0,0,1), Forward=(0,1,0)
        // => combined[5] = Up.y * proj.m22 == 0.0f! Must still Match.
        const std::array<float, 16> viewLookUp{
            1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            1.0f, 2.0f, 3.0f, 1.0f
        };
        const auto probeUp = runWithView(viewLookUp, kEncoded);
        Check(probeUp.status == V2::Profiles::ProbeStatus::Match &&
              std::abs(probeUp.combined[5]) <= 1e-6f,
            "LayoutProbe::ProbeCamera accepts valid vertical-pitch camera where combined[5]==0");

        // Case C: Zero matrix still rejected as InvalidMatrix (failedStep=10 camera_basis_invalid).
        const std::array<float, 16> viewZero{};
        const auto probeZero = runWithView(viewZero, kEncoded);
        Check(probeZero.status == V2::Profiles::ProbeStatus::InvalidMatrix &&
              (probeZero.failedStep == 7 || probeZero.failedStep == 10),
            "LayoutProbe::ProbeCamera rejects zero matrix as InvalidMatrix");

        // Case D: Bad encoded pointer records diagnostics (encoded, p1, failedStep=2).
        const auto probeBadPtr = runWithView(viewFacingX, 0xFFFFFFFFFFFFFFFFULL);
        Check(probeBadPtr.status == V2::Profiles::ProbeStatus::InvalidPointer &&
              probeBadPtr.failedStep == 2 &&
              probeBadPtr.encoded == 0xFFFFFFFFFFFFFFFFULL &&
              probeBadPtr.p1 != 0,
            "LayoutProbe::ProbeCamera captures encoded/p1/failedStep on InvalidPointer");
    }

    // 2. KeyState export-stub & cross-build resolver helpers.
    {
        // Real Win11 win32k.sys W32GetSessionState (@ 0x16080) -> callee (@ 0x16104) -> gSessionGlobalSlots (@ 0x866A8).
        const uint8_t w32GetSessionStateStub[] = {
            0x48, 0x83, 0xEC, 0x28,             // sub rsp, 28h
            0xE8, 0x13, 0x00, 0x00, 0x00,       // call 0x1609C
            0x8B, 0xC8,                         // mov ecx, eax
            0xE8, 0x74, 0x00, 0x00, 0x00,       // call 0x16104
            0x48, 0x83, 0xC4, 0x28,             // add rsp, 28h
            0xC3, 0xCC, 0xCC, 0xCC, 0xCC
        };
        std::vector<uint64_t> slotsRvas, calleeRvas;
        KeyState::ExtractSessionSlotsRvasFromCodeStub(
            0x100000, 0x16080, w32GetSessionStateStub, sizeof(w32GetSessionStateStub), slotsRvas, calleeRvas);
        Check(slotsRvas.empty() && calleeRvas.size() == 2 && calleeRvas[1] == 0x16104,
            "KeyState::ExtractSessionSlotsRvasFromCodeStub follows W32GetSessionState call target 0x16104");

        const uint8_t getSessionSlotsStub[] = {
            0x83, 0xF9, 0x01,                   // cmp ecx, 1
            0x73, 0x0F,                         // jae +0xF
            0x8B, 0xC1,                         // mov eax, ecx
            0x48, 0x8D, 0x0D, 0xCE, 0x05, 0x07, 0x00, // lea rcx, [rip+0x705CE] (session 0 static)
            0x48, 0x8B, 0x04, 0xC1,             // mov rax, [rcx+rax*8]
            0xC3, 0xCC,                         // ret; single int3 pad
            0x48, 0x8B, 0x05, 0x89, 0x05, 0x07, 0x00, // mov rax, [rip+0x70589] -> 0x866A8
            0xFF, 0xC9,                         // dec ecx
            0x48, 0x8B, 0x04, 0xC8,             // mov rax, [rax+rcx*8]
            0xC3, 0xCC, 0xCC, 0xCC, 0xCC
        };
        slotsRvas.clear();
        calleeRvas.clear();
        KeyState::ExtractSessionSlotsRvasFromCodeStub(
            0x100000, 0x16104, getSessionSlotsStub, sizeof(getSessionSlotsStub), slotsRvas, calleeRvas);
        Check(slotsRvas.size() == 1 && slotsRvas[0] == 0x866A8,
            "KeyState::ExtractSessionSlotsRvasFromCodeStub extracts gSessionGlobalSlots 0x866A8 and skips lea");

        // W32GetUserSessionState dereference offset extraction: [rax] -> 0, [rax+0x18] -> 0x18.
        const uint8_t userSessionZero[] = { 0x48, 0x83, 0xEC, 0x28, 0xE8, 0x97, 0xC8, 0xFF, 0xFF, 0x48, 0x8B, 0x00, 0x48, 0x83, 0xC4, 0x28, 0xC3 };
        const uint8_t userSession18[]   = { 0x48, 0x83, 0xEC, 0x28, 0xE8, 0x37, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x40, 0x18, 0x48, 0x83, 0xC4, 0x28, 0xC3 };
        uint64_t derefOff = 0xDEAD;
        Check(KeyState::ExtractUserSessionDereferenceOffset(userSessionZero, sizeof(userSessionZero), derefOff) && derefOff == 0,
            "KeyState::ExtractUserSessionDereferenceOffset extracts offset 0 from mov rax,[rax]");
        Check(KeyState::ExtractUserSessionDereferenceOffset(userSession18, sizeof(userSession18), derefOff) && derefOff == 0x18,
            "KeyState::ExtractUserSessionDereferenceOffset extracts offset 0x18 from mov rax,[rax+0x18]");

        // Generalized image scanner survives Win11 26300+ register & decrement shifts:
        // `mov r8, [rip + rel32]; lea eax, [rcx - 1]; mov rax, [r8 + rax*8]`
        std::vector<uint8_t> synthImage(0x90000, 0x90);
        const size_t codePos = 0x12000;
        const uint64_t targetRva = 0x88400;
        const int32_t rel32 = static_cast<int32_t>(targetRva - (codePos + 7));
        synthImage[codePos + 0] = 0x4C; // REX.WR
        synthImage[codePos + 1] = 0x8B; // mov r8, [rip+rel32]
        synthImage[codePos + 2] = 0x05;
        std::memcpy(synthImage.data() + codePos + 3, &rel32, 4);
        synthImage[codePos + 7] = 0x8D; // lea eax, [rcx - 1]
        synthImage[codePos + 8] = 0x41;
        synthImage[codePos + 9] = 0xFF;
        synthImage[codePos + 10] = 0x49; // mov rax, [r8 + rax*8]
        synthImage[codePos + 11] = 0x8B;
        synthImage[codePos + 12] = 0x04;
        synthImage[codePos + 13] = 0xC0;
        std::vector<KeyState::ResolverValueCandidate> genericCands;
        KeyState::AddGenericSessionSlotsCandidatesInImage(genericCands, synthImage);
        Check(!genericCands.empty() && genericCands[0].value == targetRva &&
              std::strcmp(genericCands[0].method, "signature_generic_slot_index") == 0,
            "KeyState::AddGenericSessionSlotsCandidatesInImage detects register/lea-1 variant");

        // Real win32kbase.sys!UpdateAsyncKeyState snippet: shr r8,3 -> 0x3878; shr rbx,2 -> 0x37F8.
        const uint8_t updateAsyncSnippet[] = {
            0x49, 0xC1, 0xE8, 0x03,                         // shr r8, 3 (recentDown)
            0x83, 0xE1, 0x07,                               // and ecx, 7
            0x42, 0x0F, 0xB6, 0x94, 0x00, 0x78, 0x38, 0x00, 0x00, // movzx edx, byte ptr [rax+r8+0x3878]
            0x41, 0x83, 0xE6, 0x03,                         // and r14d, 3
            0x48, 0xC1, 0xEB, 0x02,                         // shr rbx, 2 (gafAsyncKeyState!)
            0x8A, 0x94, 0x03, 0xF8, 0x37, 0x00, 0x00,       // mov dl, byte ptr [rbx+rax+0x37F8]
            0x0F, 0xB6, 0x8C, 0x18, 0xF8, 0x37, 0x00, 0x00, // movzx ecx, byte ptr [rax+rbx+0x37F8]
            0x88, 0x8C, 0x18, 0xF8, 0x37, 0x00, 0x00        // mov byte ptr [rax+rbx+0x37F8], cl
        };
        const auto keyOffCands = KeyState::ExtractKeyStateOffsetsFromUpdateAsyncKeyState(
            updateAsyncSnippet, sizeof(updateAsyncSnippet));
        Check(!keyOffCands.empty() && keyOffCands[0].value == 0x37F8 &&
              std::strcmp(keyOffCands[0].method, "export_update_shr2") == 0,
            "KeyState::ExtractKeyStateOffsetsFromUpdateAsyncKeyState prefers shr-2 offset 0x37F8 over 0x3878");

        // Dynamic scanned offset for future build (e.g. 0x3818) is no longer dropped by static profile filter.
        std::vector<KeyState::ResolverValueCandidate> dynOffsets;
        const KeyState::SessionSlotsProfile prof25h2{ 26200, "Win11 25H2+", "win32k.sys", 0x86678, 0x3800 };
        KeyState::AddTrustedScannedKeyOffsetCandidate(dynOffsets, 26300, prof25h2, 0x3818, "signature_lea");
        Check(dynOffsets.size() == 1 && dynOffsets[0].value == 0x3818,
            "KeyState::AddTrustedScannedKeyOffsetCandidate retains plausible dynamic offset for future builds");
    }
}

void TestRenderBackendAndOverlayMonitor() {
    using OW::offset::RenderBackend;
    using V2::Profiles::ProbeCamera;
    using V2::Profiles::ProbeStatus;
    using V2::Profiles::RenderBackendProbeStatus;

    // 1. Real World 155284 DX12 sample values from 03_DOWNP/vertifytool/camera-dx-20261206/layout-live-30s.json
    const std::array<float, 16> liveDx12Camera{
        -0.638460636f,  0.162290633f, -0.752350152f, 0.0f,
        -1.11758816e-7f, 0.977515936f, 0.210861683f, 0.0f,
         0.769655108f,  0.134626940f, -0.624105453f, 0.0f,
         9.63754272f, -15.3964062f,   59.7795029f,   1.0f
    };
    const std::array<float, 16> liveDx12Proj{
        -0.795435786f, 0.0f, 0.0f, 1.0f,
         0.0f, 1.41410804f,  0.0f, 0.0f,
         0.0f, 0.0f, -6.10355301e-6f, 1.0f,
         0.0f, 0.0f,  0.100000612f, 0.0f
    };
    // On DX12, view+0x140 holds AlternateProjection (not CameraView).
    const std::array<float, 16> liveDx12AltProj = liveDx12Proj;

    static constexpr uint64_t kBase = 0x7FF600000000ULL;
    static constexpr uint64_t kP1 = 0x24C89796940ULL;
    static constexpr uint64_t kP2 = 0x24C8D400000ULL;
    static constexpr uint64_t kP3 = 0x24CA3470000ULL;

    // Check CN, World, Nexon 155284 profiles for both backend=1 (DX11) and backend=5 (DX12).
    for (size_t idx = 0; idx < V2::Profiles::profiles.size(); ++idx) {
        const auto& prof = V2::Profiles::profiles[idx];
        const auto& off = prof.Offsets();
        const uint64_t encoded = (off.viewMatrixMode == OW::offset::ViewMatrixMode::EncryptedChainXorAdd)
            ? ((kP1 - off.offset_viewmatrix_xor_key2) ^ off.offset_viewmatrix_xor_key)
            : ((kP1 ^ off.offset_viewmatrix_xor_key2) - off.offset_viewmatrix_xor_key);

        auto makeReader = [&](uint32_t backendVal, bool shortReadBackend, bool putDx12Matrices,
                              bool putDx11Matrices, bool mutateP2OnSecondRead = false,
                              bool mutateBackendOnSecondRead = false,
                              uint64_t overrideP2 = kP2, uint64_t overrideP3 = kP3) {
            int p2Reads = 0;
            int backendReads = 0;
            return [=, &off](uint64_t at, void* dst, size_t n) mutable -> bool {
                if (at == kBase + off.Address_viewmatrix_base && n == 8) {
                    std::memcpy(dst, &encoded, 8); return true;
                }
                if (at == kP1 + off.VM_P1 && n == 8) {
                    ++p2Reads;
                    uint64_t v = (mutateP2OnSecondRead && p2Reads >= 2) ? (overrideP2 + 0x1000) : overrideP2;
                    std::memcpy(dst, &v, 8); return true;
                }
                if (at == overrideP2 + off.VM_P2 && n == 8) {
                    std::memcpy(dst, &overrideP3, 8); return true;
                }
                if (at == overrideP2 + off.VM_BackendTypeOffset && n == 4) {
                    if (shortReadBackend) return false;
                    ++backendReads;
                    uint32_t v = (mutateBackendOnSecondRead && backendReads >= 2) ? (backendVal == 5u ? 1u : 5u) : backendVal;
                    std::memcpy(dst, &v, 4); return true;
                }
                if (putDx12Matrices) {
                    if (at == overrideP3 + off.VM_Dx12ViewMatrix && n == 64) {
                        std::memcpy(dst, liveDx12Camera.data(), 64); return true;
                    }
                    if (at == overrideP3 + off.VM_Dx12ProjMatrix && n == 64) {
                        std::memcpy(dst, liveDx12Proj.data(), 64); return true;
                    }
                    if (at == overrideP3 + off.VM_ViewMatrix && n == 64) {
                        std::memcpy(dst, liveDx12AltProj.data(), 64); return true;
                    }
                    if (at == overrideP3 + off.VM_ProjMatrix && n == 64) {
                        std::memcpy(dst, liveDx12Proj.data(), 64); return true;
                    }
                }
                if (putDx11Matrices) {
                    if (at == overrideP3 + off.VM_ViewMatrix && n == 64) {
                        std::memcpy(dst, liveDx12Camera.data(), 64); return true;
                    }
                    if (at == overrideP3 + off.VM_ProjMatrix && n == 64) {
                        std::memcpy(dst, liveDx12Proj.data(), 64); return true;
                    }
                }
                return false;
            };
        };

        // Case 1: backend=1 (DX11) auto-detect
        {
            auto r = makeReader(1u, false, false, true);
            const auto p = ProbeCamera(prof, kBase, r, [] { return true; });
            Check(p.status == ProbeStatus::Match && p.backend == RenderBackend::DirectX11 &&
                  p.backendStatus == RenderBackendProbeStatus::Detected && p.rawBackendRead && p.rawBackendValue == 1u,
                  "RenderBackend auto-detects DX11 (backend=1) on 155284 profile");
        }
        // Case 2: backend=5 (DX12) auto-detect with real World DX12 matrices
        {
            auto r = makeReader(5u, false, true, false);
            const auto p = ProbeCamera(prof, kBase, r, [] { return true; });
            Check(p.status == ProbeStatus::Match && p.backend == RenderBackend::DirectX12 &&
                  p.backendStatus == RenderBackendProbeStatus::Detected && p.rawBackendRead && p.rawBackendValue == 5u,
                  "RenderBackend auto-detects DX12 (backend=5) with +0x190/+0x100 on 155284 profile");
        }
        // Case 3: Manual DX11 forced on DX12 target (+0x140 is AlternateProjection) MUST fail MatrixMismatch
        {
            auto r = makeReader(5u, false, true, false);
            const auto p = ProbeCamera(prof, kBase, r, [] { return true; }, RenderBackend::DirectX11);
            Check(p.status == ProbeStatus::InvalidMatrix &&
                  p.backend == RenderBackend::Unknown &&
                  p.backendStatus == RenderBackendProbeStatus::MatrixMismatch &&
                  p.failedStep == 10,
                  "Manual DX11 override on DX12 target rejects AlternateProjection at +0x140");
        }
        // Case 4: Unknown backend values (0, 2, 99) MUST fail InvalidBackend/UnknownValue (never default DX11)
        for (uint32_t badVal : { 0u, 2u, 99u }) {
            auto r = makeReader(badVal, false, false, true);
            const auto p = ProbeCamera(prof, kBase, r, [] { return true; });
            Check(p.status == ProbeStatus::InvalidBackend &&
                  p.backend == RenderBackend::Unknown &&
                  p.backendStatus == RenderBackendProbeStatus::UnknownValue &&
                  p.rawBackendRead && p.rawBackendValue == badVal,
                  "Unknown device+0x2C value returns UnknownValue and does not default to DX11");
        }
        // Case 5: Short read on device+0x2C MUST fail ReadFailed (never default DX11)
        {
            auto r = makeReader(1u, true, false, true);
            const auto p = ProbeCamera(prof, kBase, r, [] { return true; });
            Check(p.status == ProbeStatus::ReadFailed &&
                  p.backend == RenderBackend::Unknown &&
                  p.backendStatus == RenderBackendProbeStatus::ReadFailed &&
                  p.failedStep == 8,
                  "Short read on device+0x2C returns ReadFailed and does not default to DX11");
        }
        // Case 6: Device/view not ready (p2 == 0 or p3 == 0)
        {
            auto rNullDev = makeReader(1u, false, false, true, false, false, 0ULL, kP3);
            const auto pNullDev = ProbeCamera(prof, kBase, rNullDev, [] { return true; });
            Check(pNullDev.status == ProbeStatus::NotReady &&
                  pNullDev.backendStatus == RenderBackendProbeStatus::DeviceNotReady,
                  "Null device pointer reports DeviceNotReady");

            auto rNullView = makeReader(1u, false, false, true, false, false, kP2, 0ULL);
            const auto pNullView = ProbeCamera(prof, kBase, rNullView, [] { return true; });
            Check(pNullView.status == ProbeStatus::NotReady &&
                  pNullView.backendStatus == RenderBackendProbeStatus::DeviceNotReady,
                  "Null view pointer reports DeviceNotReady");
        }
        // Case 7: Manual override when device+0x2C is unknown (0) succeeds ONLY when matrices are valid
        {
            auto r = makeReader(0u, false, true, false);
            const auto p = ProbeCamera(prof, kBase, r, [] { return true; }, RenderBackend::DirectX12);
            Check(p.status == ProbeStatus::Match &&
                  p.backend == RenderBackend::DirectX12 &&
                  p.backendStatus == RenderBackendProbeStatus::ManualApplied &&
                  p.manualOverride,
                  "Manual DX12 selection succeeds when DX12 matrices pass validation");
        }
        // Case 8: Mid-probe identity change (device pointer or backend value changes before verification)
        {
            auto rDevMut = makeReader(5u, false, true, false, true, false);
            const auto pDevMut = ProbeCamera(prof, kBase, rDevMut, [] { return true; });
            Check(pDevMut.status == ProbeStatus::Stale &&
                  pDevMut.backendStatus == RenderBackendProbeStatus::IdentityChanged &&
                  pDevMut.failedStep == 12,
                  "Mid-probe device pointer change aborts with IdentityChanged");

            auto rBackendMut = makeReader(5u, false, true, false, false, true);
            const auto pBackendMut = ProbeCamera(prof, kBase, rBackendMut, [] { return true; });
            Check(pBackendMut.status == ProbeStatus::Stale &&
                  pBackendMut.backendStatus == RenderBackendProbeStatus::IdentityChanged &&
                  pBackendMut.failedStep == 12,
                  "Mid-probe backend value change aborts with IdentityChanged");
        }
    }

    // 2. RenderBackendState machine: auto-select, manual override, re-read dedup & overwrite,
    //    reconnect reset, UI preview/status bilingual text, and stale-generation frame rejection.
    {
        V2::Profiles::ResetRenderBackendForDisconnect(true);
        auto st = V2::Profiles::SnapshotRenderBackend();
        Check(st.effective == RenderBackend::Unknown &&
              st.status == RenderBackendProbeStatus::NotConnected &&
              std::strcmp(V2::Profiles::RenderBackendComboPreview(st, false, false), "Not connected") == 0 &&
              std::strcmp(V2::Profiles::RenderBackendComboPreview(st, false, true), "未连接") == 0,
              "Disconnected RenderBackend state never pretends DX11 is selected");

        V2::Profiles::Probe dx12Probe{};
        dx12Probe.status = ProbeStatus::Match;
        dx12Probe.backend = RenderBackend::DirectX12;
        dx12Probe.backendStatus = RenderBackendProbeStatus::Detected;
        dx12Probe.rawBackendRead = true;
        dx12Probe.rawBackendValue = 5u;
        dx12Probe.p2 = kP2;
        dx12Probe.p3 = kP3;
        V2::Profiles::PublishRenderBackendProbe(dx12Probe, 1234u, kBase, 10u, false, true);
        st = V2::Profiles::SnapshotRenderBackend();
        const uint64_t genDx12 = OW::offset::ActiveRenderBackendGeneration();
        Check(st.effective == RenderBackend::DirectX12 &&
              OW::offset::ActiveRenderBackend() == RenderBackend::DirectX12 &&
              std::strcmp(V2::Profiles::RenderBackendComboPreview(st, true, true), "DirectX 12") == 0,
              "Auto-detected DX12 updates active backend and UI preview directly to DirectX 12");

        // Manual override immediately invalidates active backend & bumps generation.
        V2::Profiles::RequestManualRenderBackend(RenderBackend::DirectX11);
        const uint64_t genAfterManualReq = OW::offset::ActiveRenderBackendGeneration();
        Check(OW::offset::ActiveRenderBackend() == RenderBackend::Unknown &&
              genAfterManualReq > genDx12 &&
              V2::Profiles::HasPendingRenderBackendAction(),
              "Manual override immediately invalidates active backend and bumps generation");

        V2::Profiles::RenderBackendAction act{};
        Check(V2::Profiles::ConsumeRenderBackendAction(act) &&
              act.kind == V2::Profiles::RenderBackendActionKind::ApplyManual &&
              act.manualBackend == RenderBackend::DirectX11,
              "ConsumeRenderBackendAction returns ApplyManual DirectX11");

        V2::Profiles::Probe dx11ManualProbe = dx12Probe;
        dx11ManualProbe.backend = RenderBackend::DirectX11;
        dx11ManualProbe.backendStatus = RenderBackendProbeStatus::ManualApplied;
        dx11ManualProbe.manualOverride = true;
        V2::Profiles::PublishRenderBackendProbe(dx11ManualProbe, 1234u, kBase, 10u, true, false);
        st = V2::Profiles::SnapshotRenderBackend();
        Check(st.effective == RenderBackend::DirectX11 &&
              st.manualOverride == RenderBackend::DirectX11 &&
              st.status == RenderBackendProbeStatus::ManualApplied,
              "Applied manual override sets effective and manualOverride to DirectX 11");

        // Re-read deduplication while pending/in-progress, immediately invalidates active backend,
        // then overwrites manual override on success.
        const uint64_t genBeforeReprobe = OW::offset::ActiveRenderBackendGeneration();
        Check(V2::Profiles::RequestRenderBackendReprobe(), "First Re-read request accepted");
        Check(!V2::Profiles::RequestRenderBackendReprobe(), "Duplicate concurrent Re-read request rejected");
        const auto snapAfterReprobe = OW::offset::ActiveRenderBackendSnapshot();
        Check(snapAfterReprobe.backend == RenderBackend::Unknown &&
              snapAfterReprobe.generation > genBeforeReprobe,
              "RequestRenderBackendReprobe immediately invalidates active backend and bumps generation");
        st = V2::Profiles::SnapshotRenderBackend();
        Check(st.reprobeInProgress &&
              st.effective == RenderBackend::Unknown &&
              std::strcmp(V2::Profiles::RenderBackendComboPreview(st, true, true), "读取中...") == 0 &&
              std::strcmp(V2::Profiles::RenderBackendComboPreview(st, true, false), "Reading...") == 0,
              "Reading state shown cleanly in ZH and EN while Re-read is pending");

        Check(V2::Profiles::ConsumeRenderBackendAction(act) &&
              act.kind == V2::Profiles::RenderBackendActionKind::AutoReprobe,
              "ConsumeRenderBackendAction returns AutoReprobe");
        Check(!V2::Profiles::RequestRenderBackendReprobe(), "Duplicate Re-read rejected while worker probe is running");
        V2::Profiles::PublishRenderBackendProbe(dx12Probe, 1234u, kBase, 10u, false, true);
        st = V2::Profiles::SnapshotRenderBackend();
        Check(st.effective == RenderBackend::DirectX12 &&
              st.manualOverride == RenderBackend::Unknown &&
              st.status == RenderBackendProbeStatus::Detected &&
              !st.reprobeInProgress,
              "Successful Re-read updates effective backend and clears prior manual override");

        // Stale backendGeneration frame MUST be rejected by OW::TryPublishViewMatrices.
        OW::SetRuntimeWorkersRunning(true);
        OW::ProcessConnection::SetStatus(true, false, 1234, kBase, "Connected");
        const uint64_t liveEpoch = OW::ProcessConnection::ConnectionEpoch();
        const auto currentSnap = OW::offset::ActiveRenderBackendSnapshot();
        const uint64_t currentGen = currentSnap.generation;
        Check(currentSnap.backend == RenderBackend::DirectX12 &&
              currentSnap.generation == OW::offset::ActiveRenderBackendGeneration(),
              "ActiveRenderBackendSnapshot returns atomic (backend, generation) pair");
        OW::Matrix cam{}, proj{};
        std::memcpy(&cam.m11, liveDx12Camera.data(), sizeof(cam));
        std::memcpy(&proj.m11, liveDx12Proj.data(), sizeof(proj));
        const OW::Matrix combined = OW::ComposeCameraProjection(cam, proj);
        OW::ViewMatrixPublishState pubState{};
        OW::Matrix outCam{};
        const char* reason = nullptr;
        Check(!OW::TryPublishViewMatrices(combined, cam, true, true, liveEpoch, pubState, outCam, reason, 0, 0, genDx12),
              "TryPublishViewMatrices rejects stale frame carrying pre-switch backendGeneration");
        Check(OW::TryPublishViewMatrices(combined, cam, true, true, liveEpoch, pubState, outCam, reason, 0, 0, currentGen),
              "TryPublishViewMatrices accepts fresh frame carrying current backendGeneration");
        Check(!OW::SetCriticalMatrixReadPlan(kP3 + 0x190, kP3 + 0x100, liveEpoch, genDx12),
              "SetCriticalMatrixReadPlan rejects stale backendGeneration");
        Check(OW::SetCriticalMatrixReadPlan(kP3 + 0x190, kP3 + 0x100, liveEpoch, currentGen),
              "SetCriticalMatrixReadPlan accepts current backendGeneration");
        // SetCriticalMatrixReadPlan must also reject when backend is Unknown even if generation matches.
        OW::offset::SetActiveRenderBackend(RenderBackend::Unknown);
        const uint64_t unknownGen = OW::offset::ActiveRenderBackendGeneration();
        Check(!OW::SetCriticalMatrixReadPlan(kP3 + 0x190, kP3 + 0x100, liveEpoch, unknownGen),
              "SetCriticalMatrixReadPlan rejects Unknown backend even on matching generation");
        OW::ClearCriticalMatrixReadPlan();
        OW::ProcessConnection::SetStatus(false, false, 0, 0, "Disconnected");
        OW::SetRuntimeWorkersRunning(false);

        // Pre-connection manual click must NOT poison first real process auto-detection.
        V2::Profiles::ResetRenderBackendForDisconnect(true);
        V2::Profiles::RequestManualRenderBackend(RenderBackend::DirectX12);
        V2::Profiles::CompleteRenderBackendNotConnected();
        Check(V2::Profiles::SnapshotRenderBackend().manualOverride == RenderBackend::Unknown &&
              V2::Profiles::ManualRenderBackendForProcess(1234u, kBase) == RenderBackend::Unknown,
              "CompleteRenderBackendNotConnected clears manual override so disconnected clicks cannot poison first attach");

        // Unbound (pid==0) manual override must not apply to an arbitrary new process,
        // while same-PID manual override after a failed probe on that process IS preserved.
        V2::Profiles::ResetRenderBackendForDisconnect(true);
        V2::Profiles::RequestManualRenderBackend(RenderBackend::DirectX12);
        Check(V2::Profiles::ManualRenderBackendForProcess(1234u, kBase) == RenderBackend::Unknown,
              "Unbound (pid==0) manual override does not apply to a new process");
        V2::Profiles::Probe failedUnknownProbe{};
        failedUnknownProbe.status = ProbeStatus::InvalidBackend;
        failedUnknownProbe.backendStatus = RenderBackendProbeStatus::UnknownValue;
        V2::Profiles::PublishRenderBackendProbe(failedUnknownProbe, 1234u, kBase, 0u, false, false);
        V2::Profiles::RequestManualRenderBackend(RenderBackend::DirectX11);
        Check(V2::Profiles::ManualRenderBackendForProcess(1234u, kBase) == RenderBackend::DirectX11,
              "Same-PID manual override after failed probe IS preserved for automatic retry");
        Check(V2::Profiles::ManualRenderBackendForProcess(9999u, kBase) == RenderBackend::Unknown,
              "ManualRenderBackendForProcess clears override when PID changes");

        V2::Profiles::ResetRenderBackendForDisconnect(true);
        Check(OW::offset::ActiveRenderBackend() == RenderBackend::Unknown &&
              V2::Profiles::SnapshotRenderBackend().manualOverride == RenderBackend::Unknown,
              "Disconnect reset clears active backend and manual override");
    }

    // 3. Overlay multi-monitor selection helper tests (MonitorSelection.hpp).
    {
        using OW::OverlayMonitor::MonitorInfo;
        std::vector<MonitorInfo> unsorted{
            { R"(\\.\DISPLAY3)", "Right 1080p", 2560, 0, 1920, 1080, false },
            { R"(\\.\DISPLAY2)", "Left Fuser", -1920, 0, 1920, 1080, false },
            { R"(\\.\DISPLAY1)", "Main 2K", 0, 0, 2560, 1440, true },
        };
        const auto sorted = OW::OverlayMonitor::SortMonitors(unsorted);
        Check(sorted.size() == 3 &&
              sorted[0].deviceName == R"(\\.\DISPLAY1)" &&
              sorted[1].deviceName == R"(\\.\DISPLAY2)" &&
              sorted[2].deviceName == R"(\\.\DISPLAY3)",
              "SortMonitors orders primary first, then left-to-right");

        const auto autoPrimary = OW::OverlayMonitor::ResolveTargetMonitorBounds(sorted, "", 1920, 1080);
        Check(autoPrimary.x == 0 && autoPrimary.y == 0 && autoPrimary.width == 2560 && autoPrimary.height == 1440 &&
              autoPrimary.matchedRequested && !autoPrimary.usedFallbackPrimary,
              "Empty requested monitor resolves to primary monitor");

        const auto leftMon = OW::OverlayMonitor::ResolveTargetMonitorBounds(sorted, R"(\\.\DISPLAY2)", 1920, 1080);
        Check(leftMon.x == -1920 && leftMon.y == 0 && leftMon.width == 1920 && leftMon.height == 1080 &&
              leftMon.activeDeviceName == R"(\\.\DISPLAY2)" && leftMon.matchedRequested,
              "Explicit secondary monitor with negative X resolves exact bounds");

        const auto missingMon = OW::OverlayMonitor::ResolveTargetMonitorBounds(sorted, R"(\\.\DISPLAY9)", 1920, 1080);
        Check(missingMon.x == 0 && missingMon.width == 2560 && missingMon.height == 1440 &&
              !missingMon.matchedRequested && missingMon.usedFallbackPrimary,
              "Disconnected saved monitor falls back safely to primary and flags fallback");

        const auto emptyList = OW::OverlayMonitor::ResolveTargetMonitorBounds({}, "", 1920, 1080);
        Check(emptyList.width == 1920 && emptyList.height == 1080 && emptyList.matchedRequested,
              "Empty monitor list falls back to system dimensions");

        const std::string labelZh = OW::OverlayMonitor::FormatMonitorLabel(sorted[0], 1, true);
        const std::string labelEn = OW::OverlayMonitor::FormatMonitorLabel(sorted[0], 1, false);
        Check(labelZh.find("主屏") != std::string::npos && labelZh.find("2560x1440") != std::string::npos &&
              labelEn.find("Primary") != std::string::npos && labelEn.find("Main 2K") != std::string::npos,
              "FormatMonitorLabel produces bilingual monitor labels");
    }
}

void TestDmaConfigPathUnificationAndMigration() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec) /
        ("un_dma_v3_dmacfg_unify_" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(base, ec);
    fs::create_directories(base, ec);

    struct Cleanup {
        fs::path dir;
        ~Cleanup() {
            std::error_code cleanupEc;
            fs::remove_all(dir, cleanupEc);
        }
    } cleanup{base};

    auto writeFile = [](const fs::path& path, const std::string& content) {
        std::error_code mkEc;
        fs::create_directories(path.parent_path(), mkEc);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << content;
    };

    // 1. Fresh directory resolves to config_remake/dma_device.cfg.
    {
        const fs::path fresh = base / "fresh";
        fs::create_directories(fresh, ec);
        const auto resolved = DmaDeviceConfig::ResolveDefaultPath(fresh);
        Check(resolved.path == fresh / "config_remake" / "dma_device.cfg" &&
              !resolved.migratedFromLegacy && !resolved.usedLegacyFallback,
              "Fresh directory resolves default DMA config to config_remake/dma_device.cfg");
    }

    // 2. Valid legacy config/dma_device.cfg migrates once into config_remake/dma_device.cfg
    //    and subsequent resolves read config_remake/ directly.
    {
        const fs::path mig = base / "migrate";
        const std::string legacyText = "device=rawtcp\nhost=192.168.10.25:28473\n";
        writeFile(mig / "config" / "dma_device.cfg", legacyText);

        const auto first = DmaDeviceConfig::ResolveDefaultPath(mig);
        Check(first.path == mig / "config_remake" / "dma_device.cfg" &&
              first.migratedFromLegacy && !first.usedLegacyFallback &&
              fs::is_regular_file(first.path, ec),
              "Legacy valid config/dma_device.cfg performs one-time migration to config_remake/");

        std::ifstream migratedIn(first.path, std::ios::binary);
        DmaDeviceConfig parsed{};
        std::string parseErr;
        Check(migratedIn && DmaDeviceConfig::Parse(migratedIn, first.path.parent_path(), parsed, parseErr) &&
              parsed.type == DmaDeviceType::RAWTCP && parsed.device == "rawtcp://192.168.10.25:28473",
              "Migrated config_remake/dma_device.cfg preserves exact legacy device settings");

        const auto second = DmaDeviceConfig::ResolveDefaultPath(mig);
        Check(second.path == mig / "config_remake" / "dma_device.cfg" &&
              !second.migratedFromLegacy && !second.usedLegacyFallback,
              "Subsequent resolves use config_remake/dma_device.cfg without re-migrating");
    }

    // 3. When both exist, config_remake/dma_device.cfg takes strict precedence over legacy config/.
    {
        const fs::path both = base / "both";
        writeFile(both / "config" / "dma_device.cfg", "device=rawtcp\nhost=10.0.0.1\n");
        writeFile(both / "config_remake" / "dma_device.cfg", "device=fpga\nalgo=2\n");
        const auto resolved = DmaDeviceConfig::ResolveDefaultPath(both);
        Check(resolved.path == both / "config_remake" / "dma_device.cfg" &&
              !resolved.migratedFromLegacy && !resolved.usedLegacyFallback,
              "Primary config_remake/dma_device.cfg takes precedence over legacy config/");
    }

    // 4. Malformed legacy config/dma_device.cfg is NOT copied into config_remake/.
    {
        const fs::path broken = base / "broken";
        writeFile(broken / "config" / "dma_device.cfg", "device=invalid_device_xyz\n");
        const auto resolved = DmaDeviceConfig::ResolveDefaultPath(broken);
        Check(resolved.path == broken / "config" / "dma_device.cfg" &&
              !resolved.migratedFromLegacy && resolved.usedLegacyFallback &&
              !fs::exists(broken / "config_remake" / "dma_device.cfg", ec),
              "Malformed legacy dma_device.cfg falls back in-place without creating broken config_remake copy");
    }

    // 5. Legacy static dump config referencing a file inside config/ stays on legacy fallback
    //    so its relative file= path remains valid.
    {
        const fs::path staticDir = base / "static_rel";
        writeFile(staticDir / "config" / "local_dump.raw", "dummy");
        writeFile(staticDir / "config" / "dma_device.cfg", "device=file\nfile=local_dump.raw\n");
        const auto resolved = DmaDeviceConfig::ResolveDefaultPath(staticDir);
        Check(resolved.path == staticDir / "config" / "dma_device.cfg" &&
              !resolved.migratedFromLegacy && resolved.usedLegacyFallback &&
              !fs::exists(staticDir / "config_remake" / "dma_device.cfg", ec),
              "Legacy static config with config/-relative dump file falls back safely without breaking path");
    }
}

} // namespace

int main() {
    TestDmaAdmissionHotVsRayAndDrainedMutex();
    TestPageStoreNonBlockingCacheAndInFlightDedup();
    TestCaptureRaySetupSeedCancelAndDeadline();
    TestIncrementalSlotDiffAndDeadlineAntiStarvation();
    TestHostInputLaneAndChunking();
    TestDmaAdmissionHardening();
    TestDeathmatchSameTeamAs();
    TestPhase3SerializedAdmissionTelemetryAndStress();
    TestLayoutProbeAndKeyStateCrossBuild();
    TestRenderBackendAndOverlayMonitor();
    TestDmaConfigPathUnificationAndMigration();
    std::printf("V3AcquisitionPhaseAPlusSelfTest checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
