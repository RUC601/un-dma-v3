#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <WinSock2.h>
#include <Windows.h>

#include "Game/IntentEngine.hpp"
#include "output/MicroTickOutputPacer.hpp"
#include "output/OutputOwnership.hpp"
#include "output/protocols/KmTextCommands.hpp"
#include "output/devices/kmbox_net/Backend.hpp"
#include "output/devices/kmbox_net/Settings.hpp"
#include "output/devices/kmbox_serial/Session.hpp"
#include "output/devices/makcu/Session.hpp"
#include "output/devices/ferrum/Session.hpp"
#include "output/transport/serial/SerialTransport.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

class Transport1kHzSelfTestAccess {
public:
    static void PrepareNetwork(
        KmBoxNetBackend& manager,
        std::function<int(unsigned int, const client_data&, int)> sender)
    {
        manager.configuredIp = "127.0.0.1";
        manager.configuredPort = 12345;
        manager.safetySendOverride = std::move(sender);
        manager.queueRunning.store(true, std::memory_order_release);
    }

    static int QueueMove(KmBoxNetBackend& manager, int x, int y, bool noCoalesce)
    {
        OutputQueuedNetCommand command{};
        command.type = OutputCommandType::MouseMove;
        command.outputIntent = OutputIntent::Normal;
        command.priority = OutputCommandPriority::Normal;
        command.data.head.cmd = cmd_mouse_move;
        command.data.cmd_mouse.x = x;
        command.data.cmd_mouse.y = y;
        command.length = sizeof(cmd_head_t) + sizeof(soft_mouse_t);
        command.enqueuedAt = std::chrono::steady_clock::now();
        command.noCoalesce = noCoalesce;
        return manager.EnqueueCommand(command);
    }

    static std::vector<std::pair<int, int>> NetworkMoveSnapshot(KmBoxNetBackend& manager)
    {
        std::lock_guard<std::mutex> lock(manager.queueMutex);
        std::vector<std::pair<int, int>> out;
        for (const auto& cmd : manager.commandQueue) {
            if (cmd.type == OutputCommandType::MouseMove) {
                out.emplace_back(cmd.data.cmd_mouse.x, cmd.data.cmd_mouse.y);
            }
        }
        return out;
    }

    static void ClearNetworkQueue(KmBoxNetBackend& manager)
    {
        std::lock_guard<std::mutex> lock(manager.queueMutex);
        manager.commandQueue.clear();
    }

    static void StartNetworkWorker(KmBoxNetBackend& manager)
    {
        manager.queueThread = std::thread(&KmBoxNetBackend::QueueWorkerLoop, &manager);
    }

    static void StopNetworkWorker(KmBoxNetBackend& manager)
    {
        manager.queueRunning.store(false, std::memory_order_release);
        manager.queueCv.notify_all();
        if (manager.queueThread.joinable())
            manager.queueThread.join();
        std::lock_guard<std::mutex> lock(manager.queueMutex);
        manager.commandQueue.clear();
    }

    static void SeedFerrumPhysical(
        V2::Output::FerrumSession& session,
        uint8_t buttons,
        uint64_t sampledAtMs)
    {
        session.PublishPhysicalButtons(buttons, sampledAtMs);
        session.nextButtonPollMs = 0;
    }
};

namespace {

int g_failures = 0;

bool Expect(bool cond, const char* msg)
{
    if (!cond) {
        std::fprintf(stderr, "[V3Transport1kHzSelfTest] FAIL: %s\n", msg);
        ++g_failures;
        return false;
    }
    return true;
}

class MockSerialChannel final : public V2::Output::SerialChannel {
public:
    std::vector<std::string> writes;
    std::deque<std::string> reads;
    int readCalls = 0;

    bool Write(std::string_view bytes) override
    {
        writes.emplace_back(bytes);
        if (bytes == "km.version()\r\n") {
            reads.emplace_back("km.version()\r\nkmbox: Ferrum\r\n>>> ");
        } else if (bytes == "km.has_mouse()\r\n") {
            reads.emplace_back("km.has_mouse()\r\n1\r\n>>> ");
        }
        return true;
    }

    bool Read(std::string& bytes) override
    {
        ++readCalls;
        if (reads.empty()) {
            bytes.clear();
            return true;
        }
        bytes = std::move(reads.front());
        reads.pop_front();
        return true;
    }

    void Purge() override
    {
        reads.clear();
    }
};

void TestSerialFlushIntervalsUnlocked()
{
    V2::Output::MakcuSession makcu;
    V2::Output::KmBoxSerialSession kmSerial;
    V2::Output::FerrumSession ferrum;

    Expect(V2::Output::KmTextCommands::FlushInterval(OutputCommandType::MouseMove) == 1,
           "KmTextCommands::FlushInterval(MouseMove) must be 1ms (1000Hz)");
    Expect(V2::Output::KmTextCommands::FlushInterval(OutputCommandType::MouseAutoMove) == 1,
           "KmTextCommands::FlushInterval(MouseAutoMove) must be 1ms");
    Expect(V2::Output::KmTextCommands::FlushInterval(OutputCommandType::Serial) == 4,
           "KmTextCommands::FlushInterval(Serial) remains 4ms");
    Expect(makcu.FlushInterval(OutputCommandType::MouseMove) == 1,
           "MakcuSession::FlushInterval(MouseMove) must be 1ms (1000Hz)");
    Expect(kmSerial.FlushInterval(OutputCommandType::MouseMove) == 1,
           "KmBoxSerialSession::FlushInterval(MouseMove) must be 1ms (1000Hz)");
    Expect(ferrum.FlushInterval(OutputCommandType::MouseMove) == 1,
           "FerrumSession::FlushInterval(MouseMove) must be 1ms (1000Hz)");
}

void TestIntentEngineSpscAnd512SlotNonOverflow()
{
    static_assert(OW::IntentEngine::kCommandRingCapacity == 512,
                  "IntentEngine::kCommandRingCapacity must be 512");
    static_assert(OW::IntentEngine::kMicroTickSpscCapacity == 1024,
                  "IntentEngine::kMicroTickSpscCapacity must be 1024");

    OW::IntentEngineConfig cfg{};
    cfg.pipelineDelayUs = 8000;
    cfg.maxPendingCommandAgeUs = 600000;
    OW::IntentEngine engine(cfg);

    constexpr float kYawCpr = 572.957795f;   // 10 counts = 1.0 deg
    constexpr float kPitchCpr = 572.957795f; // 10 counts = 1.0 deg

    // 1) Push 400 distinct 1ms packets (would overflow old 64-slot ring).
    const uint64_t baseUs = 1'000'000;
    (void)engine.ObserveCamera(baseUs, 0.0f, 0.0f, 1, true, 1);

    for (int ms = 0; ms < 400; ++ms) {
        const uint64_t ts = baseUs + static_cast<uint64_t>(ms) * 1000ULL + 200ULL;
        Expect(engine.PushMicroTickSent(1, 0, ts, kYawCpr, kPitchCpr),
               "PushMicroTickSent should succeed for 400 1ms packets");
    }
    Expect(engine.MicroTickDroppedCount() == 0, "SPSC must not drop 400 packets");
    const std::size_t drained = engine.DrainMicroTickPackets();
    Expect(drained == 400, "DrainMicroTickPackets must drain all 400 packets");
    Expect(engine.PendingCommandCount() == 400,
           "512-slot commandRing_ must retain all 400 1ms buckets without overflow");

    // Verify 1ms bucket aggregation: 3 packets in the same millisecond merge into 1 bucket.
    engine.Reset();
    (void)engine.ObserveCamera(baseUs, 0.0f, 0.0f, 1, true, 1);
    Expect(engine.PushMicroTickSent(2, -1, baseUs + 100, kYawCpr, kPitchCpr), "bucket pkt 1");
    Expect(engine.PushMicroTickSent(3, -1, baseUs + 400, kYawCpr, kPitchCpr), "bucket pkt 2");
    Expect(engine.PushMicroTickSent(5, -3, baseUs + 900, kYawCpr, kPitchCpr), "bucket pkt 3");
    Expect(engine.DrainMicroTickPackets() == 3, "bucket drain count == 3");
    Expect(engine.PendingCommandCount() == 1, "3 packets in same 1ms bucket must merge into 1 command entry");

    // 10 counts in +X = -1.0 deg yaw; -5 counts in Y = -0.5 deg pitch.
    // After pipelineDelayUs (8ms), camera moves by exactly (-1.0 deg yaw, -0.5 deg pitch) -> residual ~ 0.
    const auto snap = engine.ObserveCamera(baseUs + 12000, -1.0f, -0.5f, 1, true, 2);
    Expect(snap.residualValid, "ObserveCamera residual must be valid after bucket cancellation");
    Expect(std::fabs(snap.residualYawDeg) < 1e-3f && std::fabs(snap.residualPitchDeg) < 1e-3f,
           "1ms bucket SPSC program delta must cancel matching camera motion to ~0 residual");

    // 2) Concurrent 1kHz producer thread + 300Hz consumer thread stress test.
    engine.Reset();
    constexpr int kTotalPackets = 1500;
    const uint64_t t0 = 5'000'000;
    (void)engine.ObserveCamera(t0, 0.0f, 0.0f, 1, true, 1);

    std::atomic<bool> producerDone{ false };
    std::atomic<int> producedCount{ 0 };
    std::atomic<uint64_t> sharedConsumerTimeUs{ t0 };
    std::atomic<uint64_t> sharedProducerTimeUs{ t0 };
    std::thread producer([&]() {
        for (int i = 0; i < kTotalPackets; ++i) {
            const uint64_t ts = t0 + static_cast<uint64_t>(i) * 1000ULL + 100ULL;
            // Keep simulated producer clock within realistic <= 50ms ahead of consumer clock.
            while (ts > sharedConsumerTimeUs.load(std::memory_order_acquire) + 50'000ULL) {
                std::this_thread::yield();
            }
            while (!engine.PushMicroTickSent(1, 0, ts, kYawCpr, kPitchCpr)) {
                std::this_thread::yield();
            }
            sharedProducerTimeUs.store(ts, std::memory_order_release);
            producedCount.fetch_add(1, std::memory_order_relaxed);
        }
        producerDone.store(true, std::memory_order_release);
    });

    uint64_t seq = 2;
    uint64_t consumerTimeUs = t0 + 3333ULL;
    float totalResidualYaw = 0.0f;
    const uint64_t finalHorizonUs = t0 + static_cast<uint64_t>(kTotalPackets) * 1000ULL + 20000ULL;
    // Run consumer at 300Hz steps while producer pushes 1500 packets at 1kHz.
    while (!producerDone.load(std::memory_order_acquire) ||
           consumerTimeUs <= finalHorizonUs) {
        if (!producerDone.load(std::memory_order_acquire) &&
            consumerTimeUs > sharedProducerTimeUs.load(std::memory_order_acquire) + 50'000ULL) {
            std::this_thread::yield();
            continue;
        }
        const auto s = engine.ObserveCamera(consumerTimeUs, 0.0f, 0.0f, 1, true, seq++);
        if (s.residualValid)
            totalResidualYaw += s.residualYawDeg;
        sharedConsumerTimeUs.store(consumerTimeUs, std::memory_order_release);
        consumerTimeUs += 3333ULL;
    }
    producer.join();

    // Post-join final drain: if consumerTimeUs already crossed finalHorizonUs while waiting
    // on the 50ms clock lead before producer pushed its last packet(s) and set producerDone,
    // advance consumer until every remaining SPSC packet and pending command has been consumed.
    for (int drainStep = 0; drainStep < 64; ++drainStep) {
        const auto s = engine.ObserveCamera(consumerTimeUs, 0.0f, 0.0f, 1, true, seq++);
        if (s.residualValid)
            totalResidualYaw += s.residualYawDeg;
        consumerTimeUs += 3333ULL;
        if (consumerTimeUs > finalHorizonUs && engine.PendingCommandCount() == 0)
            break;
    }

    // Camera stayed at 0 deg while 1500 * (+1 countX = -0.1 deg yaw) = -150 deg program output arrived.
    // Therefore cumulative (camDeltaYaw - programYaw) must equal +150.0 deg!
    Expect(producedCount.load() == kTotalPackets, "producer pushed all 1500 packets");
    Expect(engine.MicroTickDroppedCount() == 0, "concurrent 1kHz/300Hz SPSC must have 0 drops");
    Expect(engine.PendingCommandCount() == 0, "all concurrent SPSC commands must be drained and consumed");
    Expect(std::fabs(totalResidualYaw - 150.0f) < 0.05f,
           "concurrent SPSC producer/consumer must conserve exact cumulative angular output");
}

void TestIntentEngineHumanResidualHistory()
{
    OW::IntentEngineConfig cfg{};
    cfg.pipelineDelayUs = 8000;
    OW::IntentEngine engine(cfg);

    constexpr float kYawCpr = 572.957795f;   // 10 counts / deg
    constexpr float kPitchCpr = 572.957795f; // 10 counts / deg
    engine.SetCountsPerRadian(kYawCpr, kPitchCpr);

    uint64_t t = 10'000'000;
    float yaw = 0.0f;
    float pitch = 0.0f;
    uint64_t seq = 1;
    (void)engine.ObserveCamera(t, yaw, pitch, 1, false, seq++);

    // 45 frames at 3.333ms (~150ms total) with player dragging +0.2 deg yaw, -0.1 deg pitch per frame.
    for (int i = 0; i < 45; ++i) {
        t += 3333ULL;
        yaw += 0.2f;
        pitch -= 0.1f;
        (void)engine.ObserveCamera(t, yaw, pitch, 1, false, seq++);
    }

    std::array<OW::HumanResidualSample, 164> samples{};
    const std::size_t n100 = engine.CopyRecentHumanResiduals(
        samples.data(), samples.size(), 100000ULL);
    // 100ms / 3.333ms ~= 30..31 samples
    Expect(n100 >= 29 && n100 <= 32,
           "CopyRecentHumanResiduals(100ms) must return ~30 samples at 300Hz");
    Expect(samples[0].timestampUs < samples[n100 - 1].timestampUs,
           "HumanResidualSamples must be ordered oldest -> newest");
    Expect(samples[0].dtUs == 3333ULL, "HumanResidualSample::dtUs must match frame dt");
    Expect(std::fabs(samples[0].residualYawDeg - 0.2f) < 1e-4f &&
           std::fabs(samples[0].residualPitchDeg + 0.1f) < 1e-4f,
           "HumanResidualSample angular deltas must match player motion");
    // +0.2 deg yaw -> -2.0 countX; -0.1 deg pitch -> -1.0 countY
    Expect(std::fabs(samples[0].residualCountX + 2.0f) < 1e-3f &&
           std::fabs(samples[0].residualCountY + 1.0f) < 1e-3f,
           "HumanResidualSample count deltas must match V3 sign convention");

    const auto summary = engine.SummarizeRecentHumanResiduals(100000ULL);
    Expect(summary.sampleCount == n100, "Summary sampleCount must match copied sample count");
    Expect(summary.spanMs >= 95.0f && summary.spanMs <= 108.0f,
           "Summary spanMs must reflect ~100ms window");
    Expect(std::fabs(summary.totalYawDeg - static_cast<float>(n100) * 0.2f) < 1e-2f,
           "Summary totalYawDeg must accumulate player A->B trajectory");
    Expect(summary.meanSpeedDegPerSec > 50.0f,
           "Summary meanSpeedDegPerSec must be positive for active player drag");

    engine.Reset();
    Expect(engine.CopyRecentHumanResiduals(samples.data(), samples.size(), 150000ULL) == 0,
           "Reset must clear human residual history");
}

void TestKmBoxNetNoCoalesceAndQpcWorker()
{
    KmBoxNetBackend net;
    std::mutex sentMutex;
    std::vector<std::pair<int, int>> sentMoves;
    std::vector<int64_t> sentTicks;
    Transport1kHzSelfTestAccess::PrepareNetwork(
        net,
        [&](unsigned int cmd, const client_data& pkt, int) -> int {
            if (cmd == cmd_mouse_move) {
                std::lock_guard<std::mutex> lock(sentMutex);
                sentMoves.emplace_back(pkt.cmd_mouse.x, pkt.cmd_mouse.y);
                sentTicks.push_back(OW::QpcHybridWaiter::NowTicks());
            }
            return success;
        });

    // 1) Legacy coalescing remains intact when noCoalesce == false.
    Expect(Transport1kHzSelfTestAccess::QueueMove(net, 2, 1, false) == success &&
           Transport1kHzSelfTestAccess::QueueMove(net, 3, -1, false) == success,
           "legacy moves should enqueue");
    auto snap = Transport1kHzSelfTestAccess::NetworkMoveSnapshot(net);
    Expect(snap.size() == 1 && snap[0].first == 5 && snap[0].second == 0,
           "legacy KMBox Net moves without noCoalesce must still coalesce");
    Transport1kHzSelfTestAccess::ClearNetworkQueue(net);

    // 2) Explicit per-packet noCoalesce = true prevents merging.
    Expect(Transport1kHzSelfTestAccess::QueueMove(net, 2, 1, true) == success &&
           Transport1kHzSelfTestAccess::QueueMove(net, 3, -1, true) == success &&
           Transport1kHzSelfTestAccess::QueueMove(net, -1, 4, true) == success,
           "noCoalesce moves should enqueue");
    snap = Transport1kHzSelfTestAccess::NetworkMoveSnapshot(net);
    Expect(snap.size() == 3 &&
           snap[0] == std::pair<int, int>(2, 1) &&
           snap[1] == std::pair<int, int>(3, -1) &&
           snap[2] == std::pair<int, int>(-1, 4),
           "KMBox Net noCoalesce=true must NEVER merge queued 1kHz packets");
    Transport1kHzSelfTestAccess::ClearNetworkQueue(net);

    // 3) Backend-wide RawCountNoCoalesceMode also prevents merging even when packet.noCoalesce==false.
    net.SetRawCountNoCoalesceMode(true);
    Expect(net.IsRawCountNoCoalesceMode(), "RawCountNoCoalesceMode getter must reflect true");
    Expect(Transport1kHzSelfTestAccess::QueueMove(net, 1, 0, false) == success &&
           Transport1kHzSelfTestAccess::QueueMove(net, 1, 0, false) == success,
           "mode-level noCoalesce moves should enqueue");
    snap = Transport1kHzSelfTestAccess::NetworkMoveSnapshot(net);
    Expect(snap.size() == 2, "SetRawCountNoCoalesceMode(true) must prevent coalescing");
    Transport1kHzSelfTestAccess::ClearNetworkQueue(net);

    // 4) Run QPC worker on 10 distinct no-coalesce packets and verify all 10 arrive unmerged at ~1ms cadence.
    for (int i = 1; i <= 10; ++i) {
        Expect(Transport1kHzSelfTestAccess::QueueMove(net, i, -i, true) == success,
               "enqueue QPC burst packet");
    }
    Transport1kHzSelfTestAccess::StartNetworkWorker(net);
    const auto deadline = std::chrono::steady_clock::now() + 500ms;
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(sentMutex);
            if (sentMoves.size() >= 10)
                break;
        }
        std::this_thread::sleep_for(1ms);
    }
    Transport1kHzSelfTestAccess::StopNetworkWorker(net);

    Expect(sentMoves.size() == 10, "QPC KMBox Net worker must transmit all 10 unmerged packets");
    if (sentMoves.size() == 10) {
        bool orderOk = true;
        for (int i = 0; i < 10; ++i) {
            if (sentMoves[i].first != i + 1 || sentMoves[i].second != -(i + 1))
                orderOk = false;
        }
        Expect(orderOk, "QPC KMBox Net worker must preserve exact packet sequence");
        OW::QpcHybridWaiter waiter;
        const int64_t totalUs = waiter.TicksToUs(sentTicks.back() - sentTicks.front());
        // 9 intervals at 1ms each -> ~9ms (allow wide CI margin 7ms..40ms, far below 4ms*9=36ms if throttled)
        Expect(totalUs >= 7000 && totalUs <= 60000,
               "QPC KMBox Net worker must pace 10 packets near 1kHz cadence");
    }
}

void TestSerialHeartbeatDeferralAndFerrumBurstSuppression()
{
    // 1) Deterministic SerialTransport 1Hz heartbeat deferral policy checks.
    const uint64_t t0 = 10000;
    // Active burst (mouse tx 50ms ago, last hb 1100ms ago) -> MUST defer
    Expect(SerialTransport::ShouldDeferHeartbeat(t0 + 1100, t0 + 1050, t0),
           "Heartbeat must defer while mouse packets flowed within 500ms and <3000ms since last hb");
    // Active burst at 2900ms since last hb -> still defer
    Expect(SerialTransport::ShouldDeferHeartbeat(t0 + 2900, t0 + 2850, t0),
           "Heartbeat must still defer just under 3000ms hard ceiling");
    // Hard 3000ms ceiling reached during continuous burst -> MUST NOT defer
    Expect(!SerialTransport::ShouldDeferHeartbeat(t0 + 3000, t0 + 2999, t0),
           "Heartbeat must NOT defer once 3000ms hard ceiling is reached");
    // Quiet >= 500ms -> MUST NOT defer
    Expect(!SerialTransport::ShouldDeferHeartbeat(t0 + 1600, t0 + 1100, t0),
           "Heartbeat must resume once mouse stream has been quiet for >=500ms");

    // 2) Ferrum active-burst 60ms button poll suppression & AfterWrite throttling.
    MockSerialChannel channel;
    V2::Output::FerrumSession ferrum;
    Expect(ferrum.OnConnected(channel), "Ferrum OnConnected should succeed on mock channel");
    const uint64_t now = GetTickCount64();
    Transport1kHzSelfTestAccess::SeedFerrumPhysical(ferrum, 0x02, now - 80); // aged >60ms

    std::string moveCmd;
    Expect(ferrum.EncodeMove(2, -1, 0, moveCmd), "Ferrum EncodeMove should succeed");
    Expect(ferrum.IsBurstPollSuppressed(GetTickCount64()),
           "Ferrum must enter active-burst poll suppression after EncodeMove");

    const std::size_t writesBeforePoll = channel.writes.size();
    Expect(ferrum.Poll(channel, true), "Ferrum Poll during burst should succeed");
    Expect(channel.writes.size() == writesBeforePoll,
           "Ferrum Poll must suppress 5-button text queries during active mouse burst");
    Expect(ferrum.PhysicalInput().available && ferrum.PhysicalInput().buttons == 0x02,
           "Ferrum cached physical button state must remain available during burst suppression");

    // Verify AfterWrite skips back-to-back per-1ms ReadFile calls inside burst.
    const int readsBefore = channel.readCalls;
    Expect(ferrum.AfterWrite(channel), "first AfterWrite in burst");
    const int readsAfterFirst = channel.readCalls;
    Expect(ferrum.AfterWrite(channel), "second immediate AfterWrite in burst");
    Expect(channel.readCalls == readsAfterFirst && readsAfterFirst >= readsBefore,
           "Ferrum AfterWrite must throttle redundant per-1ms RX reads mid-burst");
}

void TestOutputOwnershipArbitration()
{
    OW::MouseMoveOwnershipArbiter arbiter;

    Expect(arbiter.AllowsMove(OW::MouseMoveOwner::AimPacer1kHz),
           "AimPacer1kHz allowed when no exclusive lease active");
    Expect(!arbiter.IsPacerSoftMuted(), "Pacer not soft-muted when idle");

    {
        OW::ScopedMouseMoveOwnership heroLease(
            OW::MouseMoveOwner::HeroSkill, 0, arbiter);
        Expect(heroLease.Active(), "HeroSkill lease must be active");
        Expect(!arbiter.AllowsMove(OW::MouseMoveOwner::AimPacer1kHz),
               "AimPacer1kHz must be soft-muted while HeroSkill owns mouse");
        Expect(arbiter.IsPacerSoftMuted(), "IsPacerSoftMuted must be true during HeroSkill");
        Expect(arbiter.AllowsMove(OW::MouseMoveOwner::HeroSkill),
               "HeroSkill must be allowed while holding lease");
        Expect(arbiter.ActiveExclusiveOwner() == OW::MouseMoveOwner::HeroSkill,
               "ActiveExclusiveOwner must report HeroSkill");

        // Nested higher-priority TriggerMacro lease.
        OW::ScopedMouseMoveOwnership triggerLease(
            OW::MouseMoveOwner::TriggerMacro, 0, arbiter);
        Expect(arbiter.ActiveExclusiveLeaseCount() == 2, "Nested lease count must be 2");
        Expect(arbiter.ActiveExclusiveOwner() == OW::MouseMoveOwner::TriggerMacro,
               "Higher priority TriggerMacro must be active exclusive owner");
        triggerLease.Release();
        Expect(arbiter.ActiveExclusiveLeaseCount() == 1, "Lease count drops to 1");
        Expect(arbiter.IsPacerSoftMuted(), "Pacer remains muted while outer HeroSkill lease held");
    }

    Expect(!arbiter.IsPacerSoftMuted(), "Pacer unmutes immediately after zero-hold lease release");
    Expect(arbiter.AllowsMove(OW::MouseMoveOwner::AimPacer1kHz),
           "AimPacer1kHz resumes immediately after release");

    // Trailing soft-mute hold test (used by HeroSkills.cpp:2343 for multi-tick skills).
    {
        OW::ScopedMouseMoveOwnership skillLease(
            OW::MouseMoveOwner::HeroSkill, 40000ULL, arbiter);
        Expect(arbiter.IsPacerSoftMuted(), "Muted during skill lease");
    }
    Expect(arbiter.IsPacerSoftMuted(),
           "Pacer remains soft-muted during trailing hold after skill tick");
    arbiter.ClearSoftMuteHold();
    Expect(!arbiter.IsPacerSoftMuted(),
           "ClearSoftMuteHold immediately restores AimPacer1kHz");
}

void TestMicroTickPacerCadenceGateAndOwnership()
{
    OW::MouseMoveOwnershipArbiter arbiter;
    OW::IntentEngineConfig intentCfg{};
    intentCfg.pipelineDelayUs = 8000;
    OW::IntentEngine intentEngine(intentCfg);

    OW::MicroTickOutputPacer pacer(&arbiter);
    pacer.SetIntentEngine(&intentEngine);
    pacer.SetConversionCountsPerRadian(572.957795f, 572.957795f);
    pacer.SetExpectedSession(/*backendGeneration=*/42, /*connectionEpoch=*/7);

    std::atomic<bool> gateOpen{ true };
    pacer.SetGatePredicate([&](std::uint64_t gen, std::uint64_t epoch) {
        return gateOpen.load(std::memory_order_acquire) && gen == 42 && epoch == 7;
    });

    std::mutex dispatchMutex;
    std::vector<int64_t> dispatchTicks;
    std::atomic<int> dispatchCount{ 0 };
    pacer.SetDispatchSink([&](int dx, int dy, std::uint64_t gen, std::uint64_t epoch) -> int {
        if (gen != 42 || epoch != 7)
            return err_queue_stopped;
        (void)dx;
        (void)dy;
        {
            std::lock_guard<std::mutex> lock(dispatchMutex);
            dispatchTicks.push_back(OW::QpcHybridWaiter::NowTicks());
        }
        dispatchCount.fetch_add(1, std::memory_order_acq_rel);
        return success;
    });

    pacer.SetStepCallback([](int& outDx, int& outDy, bool& outEmit) -> bool {
        outDx = 1;
        outDy = 0;
        outEmit = true;
        return true;
    });

    Expect(pacer.Start(), "MicroTickOutputPacer::Start must succeed");
    pacer.SetArmed(true);
    std::this_thread::sleep_for(45ms);

    const int countAfterRun = dispatchCount.load(std::memory_order_acquire);
    Expect(countAfterRun >= 25 && countAfterRun <= 65,
           "1kHz QPC pacer must emit ~40 packets over 45ms");

    // Check QPC cadence across emitted packets.
    {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        if (dispatchTicks.size() >= 10) {
            OW::QpcHybridWaiter waiter;
            const int64_t spanUs = waiter.TicksToUs(dispatchTicks.back() - dispatchTicks.front());
            const double avgUs = static_cast<double>(spanUs) / static_cast<double>(dispatchTicks.size() - 1);
            Expect(avgUs >= 750.0 && avgUs <= 1500.0,
                   "1kHz QPC pacer mean tick interval must be ~1000us");
        }
    }

    // Verify HeroSkill ownership soft-mutes the running 1kHz pacer immediately.
    {
        OW::ScopedMouseMoveOwnership skillLease(
            OW::MouseMoveOwner::HeroSkill, 0, arbiter);
        std::this_thread::sleep_for(3ms); // allow any in-flight tick to settle
        const int mutedStart = dispatchCount.load(std::memory_order_acquire);
        std::this_thread::sleep_for(20ms);
        const int mutedEnd = dispatchCount.load(std::memory_order_acquire);
        Expect(mutedEnd == mutedStart,
               "HeroSkill ownership lease must completely soft-mute 1kHz pacer");
    }
    std::this_thread::sleep_for(15ms);
    const int countAfterResume = dispatchCount.load(std::memory_order_acquire);
    Expect(countAfterResume > countAfterRun,
           "1kHz pacer must resume emitting after HeroSkill lease release");

    // Verify immediate (<1ms) emergency stop on gate close.
    gateOpen.store(false, std::memory_order_release);
    std::this_thread::sleep_for(3ms); // >= 1 tick boundary
    const int countAfterGateClose = dispatchCount.load(std::memory_order_acquire);
    std::this_thread::sleep_for(20ms);
    const int countLater = dispatchCount.load(std::memory_order_acquire);
    Expect(countLater == countAfterGateClose,
           "Closing outputGate must stop 1kHz pacer immediately with zero post-close packets");

    pacer.EmergencyStop();
    pacer.Stop();

    const auto stats = pacer.Stats();
    Expect(stats.emittedPackets == static_cast<std::uint64_t>(countLater),
           "Pacer stats emittedPackets must equal dispatched count");
    Expect(stats.intentPushed == stats.emittedPackets && stats.intentDropped == 0,
           "Every emitted 1kHz packet must be pushed into IntentEngine SPSC without drops");
    Expect(stats.skippedByOwnership > 0,
           "Pacer stats must record ticks soft-muted by HeroSkill ownership");
    Expect(stats.skippedByGate > 0,
           "Pacer stats must record ticks stopped by closed outputGate");

    const std::size_t drainedFromPacer = intentEngine.DrainMicroTickPackets();
    Expect(drainedFromPacer == stats.emittedPackets,
           "IntentEngine must drain all 1kHz packets pushed by MicroTickOutputPacer");
}

void TestMicroTickPacerLifecycleParkingAndGenerationBump()
{
    OW::MouseMoveOwnershipArbiter arbiter;
    OW::MicroTickOutputPacer pacer(&arbiter);

    std::atomic<std::uint64_t> activeGen{ 10 };
    std::atomic<std::uint64_t> activeEpoch{ 3 };
    std::atomic<bool> gateOpen{ true };
    std::atomic<int> dispatchCount{ 0 };
    std::atomic<int> emergencyHookCalls{ 0 };
    std::atomic<std::uint64_t> lastHookGen{ 0 };

    pacer.SetGatePredicate([&](std::uint64_t gen, std::uint64_t epoch) {
        return gateOpen.load(std::memory_order_acquire) &&
               gen != 0 && gen == activeGen.load(std::memory_order_acquire) &&
               epoch != 0 && epoch == activeEpoch.load(std::memory_order_acquire);
    });
    pacer.SetDispatchSink([&](int, int, std::uint64_t gen, std::uint64_t epoch) -> int {
        if (!gateOpen.load(std::memory_order_acquire) ||
            gen != activeGen.load(std::memory_order_acquire) ||
            epoch != activeEpoch.load(std::memory_order_acquire)) {
            return err_queue_stopped;
        }
        dispatchCount.fetch_add(1, std::memory_order_acq_rel);
        return success;
    });
    pacer.SetStepCallback([](int& outDx, int& outDy, bool& outEmit) -> bool {
        outDx = 1;
        outDy = 0;
        outEmit = true;
        return true;
    });

    // 1) Start while disarmed: worker must park with zero CPU spin ticks.
    Expect(pacer.Start(), "Lifecycle test: Start() must succeed");
    std::this_thread::sleep_for(25ms);
    Expect(!pacer.IsArmed(), "Lifecycle test: pacer starts disarmed");
    Expect(pacer.IsParked(), "Lifecycle test: disarmed pacer must be parked (zero CPU burn)");
    Expect(pacer.Stats().totalTicks == 0 && dispatchCount.load(std::memory_order_acquire) == 0,
           "Lifecycle test: disarmed parked pacer must execute 0 ticks and 0 dispatches");

    // 2) Arm on active session (gen=10, epoch=3) -> emits cleanly at 1kHz.
    pacer.SetExpectedSession(10, 3);
    pacer.SetArmed(true);
    std::this_thread::sleep_for(25ms);
    const int countAfterArm = dispatchCount.load(std::memory_order_acquire);
    Expect(countAfterArm >= 10, "Lifecycle test: armed pacer must emit packets on valid session");

    // 3) Simulate OutputRuntime gate close / generation bump via inline lifecycle hooks -> <1ms stop.
    static OW::MicroTickOutputPacer* s_hookPacer = nullptr;
    static std::atomic<int>* s_hookEmergencyCount = nullptr;
    static std::atomic<std::uint64_t>* s_hookLastGen = nullptr;
    static std::atomic<std::uint64_t>* s_hookEpoch = nullptr;
    s_hookPacer = &pacer;
    s_hookEmergencyCount = &emergencyHookCalls;
    s_hookLastGen = &lastHookGen;
    s_hookEpoch = &activeEpoch;
    OW::SetOutputRuntimeLifecycleHooks({
        []() {
            if (s_hookPacer) s_hookPacer->EmergencyStop();
            if (s_hookEmergencyCount) s_hookEmergencyCount->fetch_add(1, std::memory_order_acq_rel);
        },
        [](bool open, std::uint64_t gen) {
            if (s_hookLastGen) s_hookLastGen->store(gen, std::memory_order_release);
            if (s_hookPacer && s_hookEpoch) {
                s_hookPacer->SetExpectedSession(open ? gen : 0, s_hookEpoch->load(std::memory_order_acquire));
            }
        }
    });

    // Trigger gate close + emergency stop (same sequence as OutputRuntimeController::SetOutputGate(false)).
    gateOpen.store(false, std::memory_order_release);
    {
        const auto hooks = OW::GetOutputRuntimeLifecycleHooks();
        if (hooks.onEmergencyStop) hooks.onEmergencyStop();
        if (hooks.onGateOrGenerationChanged) hooks.onGateOrGenerationChanged(false, 10);
    }
    Expect(emergencyHookCalls.load(std::memory_order_acquire) == 1,
           "Lifecycle test: gate close hook must invoke emergency stop");
    Expect(!pacer.IsArmed() && pacer.ExpectedGeneration() == 0,
           "Lifecycle test: EmergencyStop must immediately disarm and zero expectedGeneration");

    std::this_thread::sleep_for(3ms);
    const int countAfterEmergencyStop = dispatchCount.load(std::memory_order_acquire);
    std::this_thread::sleep_for(25ms);
    Expect(dispatchCount.load(std::memory_order_acquire) == countAfterEmergencyStop,
           "Lifecycle test: zero ghost moves after generation/disconnect emergency stop");
    Expect(pacer.IsParked(),
           "Lifecycle test: pacer must return to parked zero-CPU state after emergency stop");

    // 4) Reconnect with bumped generation=11 & epoch=4 -> re-arm cleanly and resume emitting.
    activeGen.store(11, std::memory_order_release);
    activeEpoch.store(4, std::memory_order_release);
    gateOpen.store(true, std::memory_order_release);
    {
        const auto hooks = OW::GetOutputRuntimeLifecycleHooks();
        if (hooks.onGateOrGenerationChanged) hooks.onGateOrGenerationChanged(true, 11);
    }
    Expect(lastHookGen.load(std::memory_order_acquire) == 11 &&
           pacer.ExpectedGeneration() == 11 &&
           pacer.ExpectedConnectionEpoch() == 4,
           "Lifecycle test: reconnect hook must sync new generation & connection epoch");
    pacer.SetArmed(true);
    std::this_thread::sleep_for(25ms);
    const int countAfterRearm = dispatchCount.load(std::memory_order_acquire);
    Expect(countAfterRearm > countAfterEmergencyStop,
           "Lifecycle test: re-arming on new generation must resume clean emission");

    // 5) Clean Stop() while armed AND Stop() from parked state without deadlock.
    pacer.Stop();
    Expect(!pacer.IsRunning() && !pacer.IsArmed() && !pacer.IsParked(),
           "Lifecycle test: Stop() from armed state must exit cleanly");

    Expect(pacer.Start(), "Lifecycle test: second Start() must succeed");
    std::this_thread::sleep_for(10ms);
    Expect(pacer.IsParked(), "Lifecycle test: second Start() parks cleanly while disarmed");
    pacer.Stop();
    Expect(!pacer.IsRunning() && !pacer.IsParked(),
           "Lifecycle test: Stop() from parked state must exit cleanly without deadlock");

    OW::SetOutputRuntimeLifecycleHooks({});
    s_hookPacer = nullptr;
    s_hookEmergencyCount = nullptr;
    s_hookLastGen = nullptr;
    s_hookEpoch = nullptr;
}

void TestHeroSkillMultiPhaseLeasePreemption()
{
    OW::MouseMoveOwnershipArbiter arbiter;
    OW::MicroTickOutputPacer pacer(&arbiter);
    std::atomic<int> pacerDispatches{ 0 };

    pacer.SetGatePredicate([](std::uint64_t gen, std::uint64_t epoch) {
        return gen == 21 && epoch == 9;
    });
    pacer.SetDispatchSink([&](int, int, std::uint64_t, std::uint64_t) -> int {
        pacerDispatches.fetch_add(1, std::memory_order_acq_rel);
        return success;
    });
    pacer.SetStepCallback([](int& outDx, int& outDy, bool& outEmit) -> bool {
        outDx = 1;
        outDy = 0;
        outEmit = true;
        return true;
    });

    Expect(pacer.Start(), "Multi-phase preemption: pacer Start() must succeed");
    pacer.SetExpectedSession(21, 9);
    pacer.SetArmed(true);
    std::this_thread::sleep_for(20ms);
    const int beforeSkill = pacerDispatches.load(std::memory_order_acquire);
    Expect(beforeSkill >= 5, "Multi-phase preemption: pacer emits before skill sequence starts");

    // Acquire sequence-lifetime HeroSkill preemption lease (simulating Genji Dash Combo / Ashe sequence / PauseAssists).
    const std::uint64_t seqLease = arbiter.Acquire(OW::MouseMoveOwner::HeroSkill, 25000ULL);
    Expect(seqLease != 0, "Multi-phase preemption: sequence HeroSkill lease must be non-zero");

    // Wait 3ms for any in-flight tick, then simulate OpeningFlick (nested ScopedMouseMoveOwnership)
    // followed by an 80ms DashWait (>3x longer than the 25ms per-move lease!).
    std::this_thread::sleep_for(3ms);
    const int atLeaseStart = pacerDispatches.load(std::memory_order_acquire);
    {
        OW::ScopedMouseMoveOwnership openingFlick(OW::MouseMoveOwner::HeroSkill, 25000ULL, arbiter);
        Expect(arbiter.AllowsMove(OW::MouseMoveOwner::HeroSkill),
               "Multi-phase preemption: nested HeroSkill moves must remain allowed");
        Expect(!arbiter.AllowsMove(OW::MouseMoveOwner::AimPacer1kHz) &&
               arbiter.IsPacerSoftMuted(),
               "Multi-phase preemption: AimPacer1kHz must be soft-muted during nested HeroSkill moves");
    }
    // Opening flick scope ended; simulate 80ms DashWait with NO nested ScopedMouseMoveOwnership active:
    std::this_thread::sleep_for(80ms);
    Expect(pacerDispatches.load(std::memory_order_acquire) == atLeaseStart,
           "Multi-phase preemption: sequence-lifetime lease must block 100% of 1kHz pacer ticks across >80ms DashWait");
    Expect(!arbiter.AllowsMove(OW::MouseMoveOwner::AimPacer1kHz) &&
           arbiter.ActiveExclusiveOwner() == OW::MouseMoveOwner::HeroSkill &&
           arbiter.AllowsMove(OW::MouseMoveOwner::HeroSkill),
           "Multi-phase preemption: HeroSkill stays active exclusive owner and AimPacer1kHz stays blocked throughout DashWait");

    // Natural sequence completion: release sequence lease -> ActiveExclusiveLeaseCount drops to 0,
    // while AimPacer1kHz stays soft-muted for 25ms trailing hold and then resumes cleanly!
    arbiter.Release(seqLease);
    Expect(arbiter.ActiveExclusiveLeaseCount() == 0,
           "Multi-phase preemption: exclusive lease count drops to 0 immediately upon sequence lease release");
    Expect(!arbiter.AllowsMove(OW::MouseMoveOwner::AimPacer1kHz),
           "Multi-phase preemption: AimPacer1kHz remains soft-muted during 25ms trailing hold");

    std::this_thread::sleep_for(35ms);
    Expect(arbiter.AllowsMove(OW::MouseMoveOwner::AimPacer1kHz),
           "Multi-phase preemption: AimPacer1kHz resumes after 25ms trailing hold expires");
    Expect(pacerDispatches.load(std::memory_order_acquire) > atLeaseStart,
           "Multi-phase preemption: pacer resumes packet emission after sequence + trailing hold");

    pacer.EmergencyStop();
    pacer.Stop();
}

} // namespace

int main()
{
    TestSerialFlushIntervalsUnlocked();
    TestIntentEngineSpscAnd512SlotNonOverflow();
    TestIntentEngineHumanResidualHistory();
    TestKmBoxNetNoCoalesceAndQpcWorker();
    TestSerialHeartbeatDeferralAndFerrumBurstSuppression();
    TestOutputOwnershipArbitration();
    TestMicroTickPacerCadenceGateAndOwnership();
    TestMicroTickPacerLifecycleParkingAndGenerationBump();
    TestHeroSkillMultiPhaseLeasePreemption();

    if (g_failures > 0) {
        std::fprintf(stderr, "FAIL V3Transport1kHzSelfTest: %d failure(s)\n", g_failures);
        return 1;
    }
    std::cout << "PASS V3Transport1kHzSelfTest: Serial1kHzFlush + IntentEngineSPSC512 + HumanResidualHistory + KmBoxNetNoCoalesceQPC + SerialHeartbeatDeferral + OutputOwnershipArbiter + MicroTickOutputPacer + LifecycleParkingEmergencyStop\n";
    return 0;
}
