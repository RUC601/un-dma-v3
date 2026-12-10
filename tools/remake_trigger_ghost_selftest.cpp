#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <WinSock2.h>
#include <Windows.h>

#include "Features/aim/tactical/PureTriggerController.hpp"
#include "Features/ghost/GhostController.hpp"
#include "Game/IntentEngine.hpp"
#include "Game/WeaponCharge.hpp"
#include "Utils/Config.hpp"
#include "output/DeviceRegistry.hpp"
#include "output/MockDiagnostics.hpp"
#include "output/OutputDevice.hpp"
#include "output/OutputRuntime.hpp"
#include "output/PhysicalMask.hpp"
#include "output/devices/ferrum/Protocol.hpp"
#include "output/devices/ferrum/Session.hpp"
#include "output/devices/kmbox_net/Backend.hpp"
#include "output/devices/kmbox_net/Device.hpp"
#include "output/devices/kmbox_serial/Session.hpp"
#include "output/devices/makcu/Protocol.hpp"
#include "output/devices/makcu/Session.hpp"
#include "output/transport/serial/SerialTransport.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace OW::Config {
void ResetToDefaults();
}

Memory::~Memory() {}
bool Memory::Read(uint64_t, void*, size_t) const { return false; }

class OutputProtocolSelfTestAccess {
public:
    static void SetSerialWriteOverride(
        SerialTransport& transport,
        std::function<bool(const std::string&)> writer)
    {
        transport.writeOverride = std::move(writer);
    }

    static void SetSerialConnected(SerialTransport& transport)
    {
        transport.lifecycleState.store(SerialTransport::LifecycleState::Running, std::memory_order_release);
        transport.connectionState.store(OutputConnectionState::Connected, std::memory_order_release);
        transport.workerRunning.store(true, std::memory_order_release);
    }

    static std::string PopQueuedSerialCommand(SerialTransport& transport)
    {
        std::lock_guard<std::mutex> lock(transport.queueMutex);
        if (transport.commandQueue.empty())
            return {};
        std::string cmd = transport.commandQueue.front().command;
        transport.commandQueue.pop_front();
        return cmd;
    }

    static size_t QueuedSerialCommandCount(SerialTransport& transport)
    {
        std::lock_guard<std::mutex> lock(transport.queueMutex);
        return transport.commandQueue.size();
    }

    static int EnqueueSafetyReleaseAll(SerialTransport& transport)
    {
        return transport.EnqueueCommand(
            {},
            OutputCommandType::SafetyReleaseAll,
            OutputIntent::SafetyRelease,
            OutputCommandPriority::Safety);
    }

    static void StopSerialFlags(SerialTransport& transport)
    {
        transport.workerRunning.store(false, std::memory_order_release);
        transport.lifecycleState.store(SerialTransport::LifecycleState::Stopped, std::memory_order_release);
        transport.connectionState.store(OutputConnectionState::Disconnected, std::memory_order_release);
    }
};

namespace {

int g_failures = 0;

bool Expect(bool cond, const char* msg)
{
    if (!cond) {
        std::fprintf(stderr, "[RemakeTriggerGhostSelfTest] FAIL: %s\n", msg);
        ++g_failures;
        return false;
    }
    return true;
}

class MockSerialChannel final : public V2::Output::SerialChannel {
public:
    std::string versionReply = "kmbox: Ferrum";
    std::string deviceRouteReply = "R:KM;";
    std::string firmwareBinaryPayload; // 4-byte little-endian payload for MAKCU binary version
    bool sendPhysicalButtonsReply = true;
    std::vector<std::string> writes;
    std::deque<std::string> reads;
    int readCalls = 0;

    bool Write(std::string_view bytes) override
    {
        writes.emplace_back(bytes);
        if (bytes == "km.version()\r\n") {
            reads.emplace_back("km.version()\r\n" + versionReply + "\r\n>>> ");
        } else if (bytes == "km.has_mouse()\r\n") {
            reads.emplace_back("km.has_mouse()\r\n1\r\n>>> ");
        } else if (bytes == "km.device()\r\n") {
            reads.emplace_back("km.device()\r\n" + deviceRouteReply + "\r\n>>> ");
        } else if (bytes == V2::Output::MakcuProtocol::FirmwareVersionRequest &&
                   firmwareBinaryPayload.size() == 4) {
            std::string frame("\xDE\xAD\x04\x00\x04", 5);
            frame += firmwareBinaryPayload;
            reads.emplace_back(std::move(frame));
        } else if (bytes == V2::Output::MakcuProtocol::PhysicalButtonsRequest &&
                   sendPhysicalButtonsReply) {
            std::string frame("\xDE\xAD\x01\x00\x55\x00", 6);
            reads.emplace_back(std::move(frame));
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

OW::PhysicalMouseMaskLeaseCoordinator MakeRuntimeLeaseCoordinator()
{
    return OW::PhysicalMouseMaskLeaseCoordinator(
        [](std::uint64_t generation, std::uint32_t mask) {
            return V2::Output::DispatchMouseMaskAndWaitForGeneration(generation, mask);
        },
        [](std::uint64_t generation) {
            return V2::Output::DispatchMouseUnmaskAndWaitForGeneration(generation);
        },
        []() -> OW::OutputRuntimeState {
            const auto snap = V2::Output::ActiveRuntimeSnapshot();
            return { snap.generation, V2::Output::IsRuntimeOutputGateOpen() };
        });
}

OW::Ghost::GhostHooks MakeMockGhostHooks(
    OW::PhysicalMouseMaskLeaseCoordinator& leases)
{
    OW::Ghost::GhostHooks hooks{};
    hooks.acquireAxisMask = [&leases](std::uint32_t mask, std::uint64_t gen) {
        return leases.Acquire(
            OW::Ghost::kGhostAxisMaskOwnerKey,
            OW::OutputOwnerSource::Ghost,
            mask,
            gen);
    };
    hooks.releaseAxisMask = [&leases](std::uint64_t gen) {
        return leases.Release(
            OW::Ghost::kGhostAxisMaskOwnerKey,
            OW::OutputOwnerSource::Ghost,
            gen);
    };
    hooks.setPhysicalMotionStream = [](bool enabled, std::uint64_t gen) {
        return V2::Output::SetActivePhysicalMotionStreamEnabledForGeneration(gen, enabled);
    };
    hooks.drainPhysicalMotion = [](int& outDx, int& outDy, std::uint64_t gen) {
        return V2::Output::DrainActivePhysicalMotionForGeneration(gen, outDx, outDy);
    };
    hooks.moveScaledPassthrough = [](int dx, int dy, std::uint64_t gen) {
        return V2::Output::MoveScaledPhysicalPassthroughForGeneration(gen, dx, dy);
    };
    hooks.setHardwareAxisScale = [](float withGain, float againstGain,
                                    float dirX, float dirY, int durationMs,
                                    std::uint64_t gen) {
        return V2::Output::DispatchPhysicalAxisScaleForGeneration(
            gen, withGain, againstGain, dirX, dirY, durationMs);
    };
    return hooks;
}

uint64_t ReconcileMockWithProfile(const V2::Output::MockCapabilityProfile& profile)
{
    V2::Output::SetMockCapabilities(profile);
    const int st = V2::Output::RuntimeController().Reconcile(
        V2::Output::OutputRuntimeDescriptor::Mock());
    Expect(st == success, "Reconcile(Mock) must succeed");
    V2::Output::ResetMock();
    return V2::Output::ActiveRuntimeSnapshot().generation;
}

// ============================================================================
// 1. Pure Trigger Core: Confirmed-Shot Early Release, Delay FSM,
//    Head-Intent Defer, Max Sweep Speed Gate, Illari Charge, Bone Sanity
// ============================================================================
void TestPureTriggerCore()
{
    using namespace OW::Tactical;

    // 1a) Confirmed-shot early release via ammo drop + 36ms fallback
    {
        TriggerConfirmedShotTracker tracker{};
        const uint64_t t0 = 1'000'000ULL;
        tracker.BeginShot(t0, /*ammoBefore=*/6, 36.0f, /*enableEarlyRelease=*/true);
        bool byAmmo = false;
        Expect(!tracker.PollShouldReleaseEarly(t0 + 8'000ULL, true, true, 6, &byAmmo),
               "Must hold button before ammo drop and before fallback timeout");
        Expect(tracker.PollShouldReleaseEarly(t0 + 12'000ULL, true, true, 5, &byAmmo) && byAmmo,
               "Must release early immediately when cached ammo drops (6 -> 5)");
        Expect(!tracker.active, "Tracker resets after confirmed-shot release");

        // Fallback when ammo is unknown or unlimited (e.g., Hanzo/D.Va)
        tracker.BeginShot(t0, /*ammoBefore=*/-1, 36.0f, true);
        Expect(!tracker.PollShouldReleaseEarly(t0 + 30'000ULL, true, false, -1, &byAmmo),
               "Must keep holding before 36ms fallback");
        Expect(tracker.PollShouldReleaseEarly(t0 + 36'000ULL, true, false, -1, &byAmmo) && !byAmmo,
               "Must release at 36ms fallback when ammo is unknown");
    }

    // 1b) Independent Trigger Delay FSM: 0ms bypass, bounded sampling, target-switch cancel
    {
        TriggerDelayFsm fsm{};
        PureTriggerConfig zeroCfg{};
        zeroCfg.delayMinMs = 0.0f;
        zeroCfg.delayMaxMs = 0.0f;
        Expect(fsm.Evaluate(2'000'000ULL, 0x101, true, zeroCfg) == TriggerDelayDecision::FireNow,
               "Delay FSM with 0/0ms must bypass immediately (FireNow)");

        PureTriggerConfig delayCfg{};
        delayCfg.delayMinMs = 20.0f;
        delayCfg.delayMaxMs = 40.0f;
        float remMs = 0.0f;
        const uint64_t t0 = 3'000'000ULL;
        Expect(fsm.Evaluate(t0, 0x101, true, delayCfg, &remMs) == TriggerDelayDecision::WaitPending,
               "Non-zero delay must enter WaitPending on first lock");
        Expect(fsm.sampledDelayMs >= 20.0f && fsm.sampledDelayMs <= 40.0f,
               "Sampled delay must stay within [min, max]");
        Expect(fsm.Evaluate(t0 + 10'000ULL, 0x101, true, delayCfg) == TriggerDelayDecision::WaitPending,
               "Must still wait before sampled fireAtUs");

        // Switching to a different target cancels the old timer and restarts fresh
        const uint64_t tSwitch = t0 + 18'000ULL;
        Expect(fsm.Evaluate(tSwitch, 0x202, true, delayCfg) == TriggerDelayDecision::WaitPending,
               "Target switch must cancel prior delay and restart");
        Expect(fsm.scheduledTargetKey == 0x202 && fsm.scheduledAtUs == tSwitch,
               "Delay FSM must track newly switched target");

        // After delay expires on same confirmed target -> FireNow
        Expect(fsm.Evaluate(fsm.fireAtUs, 0x202, true, delayCfg) == TriggerDelayDecision::FireNow,
               "Delay FSM must fire once sampled timer expires on fresh verified target");
        Expect(!fsm.pending, "Delay FSM resets after FireNow");

        // Target lost -> NoTarget & reset
        Expect(fsm.Evaluate(tSwitch + 50'000ULL, 0, false, delayCfg) == TriggerDelayDecision::NoTarget,
               "NoTarget resets delay FSM");
    }

    // 1c) IntentEngine Head-Intent Defer (default ON, <= 40ms, <1us, 0 DMA)
    {
        PureTriggerConfig cfg{};
        Expect(cfg.headIntentDeferEnabled && std::fabs(cfg.headIntentMaxWaitMs - 40.0f) < 1e-4f,
               "Head-Intent Defer must default to ON with 40ms max wait");

        const OW::TriggerBoneMask headAndBody = OW::kTriggerBoneHead | OW::kTriggerBoneChest;
        HeadIntentDeferState state{};
        OW::IntentFrameSnapshot snap{};
        snap.residualValid = true;
        snap.dtSec = 0.004f;          // 4ms frame
        snap.residualYawDeg = 0.0f;
        snap.residualPitchDeg = 0.40f; // moving upward at 100 deg/s toward head (+1.5 deg pitch -> TTI = 15ms <= 40ms)
        snap.residualNormDeg = 0.40f;

        const uint64_t t0 = 5'000'000ULL;
        const auto d1 = EvaluateHeadIntentDefer(
            state, t0, 0xABC, headAndBody,
            /*currentHitIsHead=*/false, /*sameTargetHeadVisible=*/true, /*nestedInTracking=*/false,
            /*deltaYawToHeadDeg=*/0.0f, /*deltaPitchToHeadDeg=*/1.5f, snap, cfg);
        Expect(d1.defer && d1.alignmentCos > 0.95f && d1.ttiHeadMs < 20.0f,
               "Must defer body shot when hand is actively moving toward visible head within 40ms");

        // At 40ms elapsed -> defer budget exhausted -> fire body immediately!
        const auto dTimeout = EvaluateHeadIntentDefer(
            state, t0 + 40'000ULL, 0xABC, headAndBody,
            false, true, false, 0.0f, 1.5f, snap, cfg);
        Expect(!dTimeout.defer && dTimeout.waitedMs >= 40.0f,
               "Must fire immediately when 40ms Head-Intent Defer budget expires");

        // Moving away from head -> fire immediately
        OW::IntentFrameSnapshot awaySnap = snap;
        awaySnap.residualPitchDeg = -0.40f;
        const auto dAway = EvaluateHeadIntentDefer(
            state, t0 + 5'000ULL, 0xABC, headAndBody,
            false, true, false, 0.0f, 1.5f, awaySnap, cfg);
        Expect(!dAway.defer, "Moving away from head must NOT defer");

        // Head hit itself, head-only mask, or nested in tracking -> never defer
        Expect(!EvaluateHeadIntentDefer(
                   state, t0, 0xABC, headAndBody, true, true, false, 0.0f, 1.5f, snap, cfg).defer,
               "Current hit already on head must fire immediately");
        Expect(!EvaluateHeadIntentDefer(
                   state, t0, 0xABC, OW::kTriggerBoneHead, false, true, false, 0.0f, 1.5f, snap, cfg).defer,
               "Head-only mask must not defer");
        Expect(!EvaluateHeadIntentDefer(
                   state, t0, 0xABC, headAndBody, false, true, true, 0.0f, 1.5f, snap, cfg).defer,
               "Nested inside Tracking must not defer");
    }

    // 1d) Max Sweep Speed Gate (default ON, 450 deg/s, dt-clamped)
    {
        PureTriggerConfig cfg{};
        Expect(cfg.maxSweepSpeedGateEnabled && std::fabs(cfg.maxSweepSpeedDegPerSec - 450.0f) < 1e-4f,
               "Max Sweep Speed Gate must default to ON at 450 deg/s");

        OW::IntentEngine engine;
        const uint64_t t0 = 6'000'000ULL;
        (void)engine.ObserveCamera(t0, 0.0f, 0.0f, 1, false, 1);
        // 10 deg in 10ms = 1000 deg/s -> MUST block (> 450 deg/s)
        const auto fastSnap = engine.ObserveCamera(t0 + 10'000ULL, 10.0f, 0.0f, 1, false, 2);
        const auto fastDec = EvaluateMaxSweepSpeedGate(engine, t0 + 10'000ULL, 1000.0f, 1000.0f, fastSnap, cfg);
        Expect(fastDec.blocked && fastDec.sweepSpeedDegPerSec > 450.0f,
               "1000 deg/s 180-turn sweep must be blocked by Max Sweep Speed Gate");

        // Normal 120 deg/s sweep (1.2 deg in 10ms) -> MUST allow
        OW::IntentEngine slowEngine;
        (void)slowEngine.ObserveCamera(t0, 0.0f, 0.0f, 1, false, 1);
        const auto slowSnap = slowEngine.ObserveCamera(t0 + 10'000ULL, 1.2f, 0.0f, 1, false, 2);
        const auto slowDec = EvaluateMaxSweepSpeedGate(slowEngine, t0 + 10'000ULL, 1000.0f, 1000.0f, slowSnap, cfg);
        Expect(!slowDec.blocked && slowDec.sweepSpeedDegPerSec < 200.0f,
               "Normal 120 deg/s sweep must pass Max Sweep Speed Gate");

        // ClampSafePhysicsDtSec protects against 0 / NaN / sub-125us USB coalescing spikes
        Expect(ClampSafePhysicsDtSec(1e-6f) >= 0.000125f - 1e-7f &&
                   ClampSafePhysicsDtSec(10.0f) <= 0.050f + 1e-7f &&
                   std::isfinite(ClampSafePhysicsDtSec(std::numeric_limits<float>::quiet_NaN())),
               "ClampSafePhysicsDtSec must clamp to [0.125ms, 50ms]");
    }

    // 1e) Illari weapon charge support + O(1) flying-bone sanity check
    {
        Expect(OW::HeroSupportsWeaponCharge(OW::eHero::HERO_ILLARI, 0),
               "HERO_ILLARI primary fire (action 0) must be registered in HeroSupportsWeaponCharge");
        Expect(!OW::HeroSupportsWeaponCharge(OW::eHero::HERO_ILLARI, 1),
               "HERO_ILLARI secondary heal beam (action 1) must not be treated as sniper charge");
        Expect(OW::HeroSupportsWeaponCharge(OW::eHero::HERO_WIDOWMAKER, 2) &&
                   OW::HeroSupportsWeaponCharge(OW::eHero::HERO_HANJO, 0) &&
                   OW::HeroSupportsWeaponCharge(OW::eHero::HERO_SOJOURN, 1),
               "Existing charge heroes must remain intact");

        const OW::Vector3 anchor(10.0f, 2.0f, 5.0f);
        const OW::Vector3 validHead(10.1f, 3.4f, 5.1f);
        const OW::Vector3 flyingBone(25.0f, 3.4f, 5.1f);
        Expect(IsTriggerBoneOffsetSanityValid(42, validHead, anchor, true),
               "Valid bone within 3.5m of entity anchor with rev!=0 must pass");
        Expect(!IsTriggerBoneOffsetSanityValid(0, validHead, anchor, true),
               "Bone with body_authority_revision == 0 must be rejected");
        Expect(!IsTriggerBoneOffsetSanityValid(42, flyingBone, anchor, true),
               "Flying bone > 3.5m from entity anchor must be rejected");
        Expect(!IsTriggerBoneOffsetSanityValid(42, OW::Vector3(0.0f, 0.0f, 0.0f), anchor, true),
               "Zero origin bone must be rejected");
        Expect(!IsTriggerBoneOffsetSanityValid(
                   42, OW::Vector3(std::numeric_limits<float>::quiet_NaN(), 1.0f, 1.0f), anchor, true),
               "Non-finite bone must be rejected");
    }
}

// ============================================================================
// 2. Peer Ghost: Geometry, Tier 1 HardwareAxisScale, Tier 2 1kHz Compression,
//    Carry Conservation, Velocity Escape, Exit Direction, Lifecycle & Aborts
// ============================================================================
void TestGhostGeometryAndTier1HardwareAxisScale()
{
    using namespace OW::Ghost;

    // 2a) 3D ray-to-segment distance & Smoothstep dual-zone continuity
    {
        const OW::Vector3 origin(0.0f, 0.0f, 0.0f);
        const OW::Vector3 dir(0.0f, 0.0f, 1.0f);
        const OW::Vector3 segA(0.5f, 0.0f, 10.0f);
        const OW::Vector3 segB(0.5f, 1.5f, 10.0f);
        float rayT = 0.0f;
        const float dist = RayToSegmentDistance3D(origin, dir, segA, segB, &rayT);
        Expect(std::fabs(dist - 0.5f) < 1e-4f && std::fabs(rayT - 10.0f) < 1e-4f,
               "RayToSegmentDistance3D must compute exact perpendicular distance 0.5m at t=10m");

        // Behind camera -> +inf
        const float behind = RayToSegmentDistance3D(
            origin, dir, OW::Vector3(0.0f, 0.0f, -5.0f), OW::Vector3(0.0f, 1.0f, -5.0f));
        Expect(!std::isfinite(behind), "Target strictly behind camera must return infinity");

        bool inOuter = false;
        Expect(EvaluateCapsuleSmoothstepBlend(0.20f, 0.30f, 1.0f, 2.2f, &inOuter) == 0.0f && inOuter,
               "Inside inner radius -> smoothstep blend == 0.0 (full compression)");
        Expect(EvaluateCapsuleSmoothstepBlend(0.90f, 0.30f, 1.0f, 2.2f, &inOuter) == 1.0f && !inOuter,
               "Outside outer radius -> smoothstep blend == 1.0 (no compression)");
        const float bMid1 = EvaluateCapsuleSmoothstepBlend(0.40f, 0.30f, 1.0f, 2.2f, &inOuter);
        const float bMid2 = EvaluateCapsuleSmoothstepBlend(0.55f, 0.30f, 1.0f, 2.2f, &inOuter);
        Expect(inOuter && bMid1 > 0.0f && bMid2 > bMid1 && bMid2 < 1.0f,
               "Smoothstep blend must be strictly monotonic between inner and outer envelopes");
    }

    // 2b) Tier 1 HardwareAxisScale routing & 1-frame Aim preemption cancel
    {
        V2::Output::MockCapabilityProfile tier1{};
        tier1.mouseMask = true;
        tier1.axisMask = false;
        tier1.physicalMotionStream = false;
        tier1.hardwareAxisScale = true;
        const uint64_t gen = ReconcileMockWithProfile(tier1);
        const auto caps = V2::Output::ActiveCapabilities();
        Expect(ResolveGhostHardwareTier(caps) == GhostHardwareTier::HardwareAxisScale,
               "Tier 1 capability must route to GhostHardwareTier::HardwareAxisScale");

        auto leases = MakeRuntimeLeaseCoordinator();
        GhostController ctrl(MakeMockGhostHooks(leases));
        GhostConfig cfg{};
        cfg.enabled = true;
        cfg.mode = 0; // Hold
        cfg.minYawGain = 0.50f;
        cfg.minPitchGain = 0.60f;

        const uint64_t t0 = 10'000'000ULL;
        GhostProximitySnapshot prox{};
        prox.armed = true;
        prox.inOuterEnvelope = true;
        prox.smoothstepBlend = 0.0f;
        prox.publishedAtUs = t0;

        const auto s1 = ctrl.Step1kHz(t0, gen, caps, cfg, prox, true, false, true, false);
        Expect(s1.locked && ctrl.HardwareScaleHeld() && !ctrl.AxisMaskHeld(),
               "Tier 1 Ghost must engage HardwareAxisScale without PC axis lock");

        const auto preempt = ctrl.Step1kHz(t0 + 10'000ULL, gen, caps, cfg, prox, true, false, true, /*preempted=*/true);
        Expect(!preempt.locked && preempt.releasedThisStep &&
                   preempt.releaseReason == GhostReleaseReason::PreemptedByAimOrSkill,
               "Tier 1 Ghost must abort in 1 frame on Aim/Skill preemption");
        const auto events = V2::Output::RecentMockEvents();
        Expect(!events.empty() && events.back().type == V2::Output::MockEventType::PhysicalAxisScale &&
                   events.back().runtimeMs == 0 && std::fabs(events.back().withGain - 1.0f) < 1e-4f,
               "Tier 1 abort must cancel MCU scaling with durationMs=0 and gain=1.0");
    }
}

void TestGhost1kHzCompressionCarryVelocityEscapeAndIntentIsolation()
{
    using namespace OW::Ghost;

    V2::Output::MockCapabilityProfile tier2{};
    tier2.mouseMask = true;
    tier2.axisMask = true;
    tier2.physicalMotionStream = true;
    tier2.hardwareAxisScale = false;
    const uint64_t gen = ReconcileMockWithProfile(tier2);
    const auto caps = V2::Output::ActiveCapabilities();
    Expect(ResolveGhostHardwareTier(caps) == GhostHardwareTier::Passthrough1kHz,
           "Ferrum/KMBoxNet capability profile must route to Passthrough1kHz");

    auto leases = MakeRuntimeLeaseCoordinator();
    GhostController ctrl(MakeMockGhostHooks(leases));
    GhostConfig cfg{};
    cfg.enabled = true;
    cfg.mode = 0; // Hold
    cfg.minYawGain = 0.50f;
    cfg.minPitchGain = 0.70f;
    cfg.gainSmoothEnterMs = 6.0f;
    cfg.gainSmoothExitMs = 18.0f;
    cfg.escapeSpeedStartDeg = 260.0f;
    cfg.escapeSpeedFullDeg = 460.0f;
    cfg.exitDirectionGain = 0.0f;

    OW::IntentEngine intentEngine;
    constexpr float kCpr = 1000.0f;
    uint64_t tUs = 20'000'000ULL;
    (void)intentEngine.ObserveCamera(tUs - 1000ULL, 0.0f, 0.0f, 1, false, 1);

    GhostProximitySnapshot prox{};
    prox.armed = true;
    prox.inOuterEnvelope = true;
    prox.smoothstepBlend = 0.0f; // full inner zone
    prox.yawCountsPerRad = kCpr;
    prox.pitchCountsPerRad = kCpr;
    prox.publishedAtUs = tUs;

    // 1) Slow tracking inside inner bubble (+1 count/ms => ~57 deg/s << 260 deg/s):
    //    - Gain settles toward 0.50x
    //    - Sub-pixel RawAccel carry conserves fractional counts (totalEmitted ~ 0.50 * totalRaw)
    //    - Zero IntentEngine::RecordProgramSent pollution
    int totalRawX = 0;
    int totalEmitX = 0;
    float camYawDeg = 0.0f;
    uint64_t camSeq = 2;

    for (int i = 0; i < 60; ++i) {
        tUs += 1000ULL;
        prox.publishedAtUs = tUs;
        V2::Output::InjectMockPhysicalMotion(1, 0);
        const auto st = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
        Expect(st.locked, "Ghost must remain locked while armed");
        Expect(st.emittedDx >= 0 && st.emittedDx <= 1 && st.emittedDy == 0,
               "Slow 1-count/ms compression must never flip sign or amplify");
        totalRawX += 1;
        totalEmitX += st.emittedDx;

        const float dYawDeg = (-static_cast<float>(st.emittedDx) / kCpr) * OW::IntentEngine::kRadToDeg;
        camYawDeg += dYawDeg;
        const auto snap = intentEngine.ObserveCamera(tUs, camYawDeg, 0.0f, 1, false, camSeq++);
        Expect(intentEngine.PendingCommandCount() == 0,
               "Ghost passthrough must NEVER call IntentEngine::RecordProgramSent");
        Expect(std::fabs(snap.residualYawDeg - dYawDeg) < 1e-3f,
               "IntentEngine must see 100% of Ghost output as pure human residual");
    }
    Expect(ctrl.CurrentYawGain() < 0.54f && ctrl.CurrentYawGain() >= 0.499f,
           "Scalar yaw gain must converge smoothly to minYawGain (0.50)");
    Expect(totalEmitX >= 25 && totalEmitX <= 40,
           "RawAccel sub-pixel carry must conserve fractional counts on 1-count/ms input (no deadzone swallow)");

    // 2) Zero physical input -> strictly zero output (never invents motion)
    tUs += 1000ULL;
    prox.publishedAtUs = tUs;
    const auto zeroStep = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
    Expect(zeroStep.emittedDx == 0 && zeroStep.emittedDy == 0,
           "raw == 0 MUST always yield out == 0");

    // 3) Velocity escape: sustained fast flick (+12 counts/ms => ~687 deg/s > 460 deg/s)
    //    must smoothly release gain back toward 1.0x
    float gainAfterFlick = ctrl.CurrentYawGain();
    for (int i = 0; i < 80; ++i) {
        tUs += 1000ULL;
        prox.publishedAtUs = tUs;
        V2::Output::InjectMockPhysicalMotion(12, 0);
        const auto st = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
        Expect(st.emittedDx >= 0 && st.emittedDx <= 12, "Zero sign flip during velocity escape");
        gainAfterFlick = st.currentYawGain;
    }
    Expect(gainAfterFlick > 0.85f, "Fast flick > 460 deg/s must escape compression back toward 1.0x");

    // 4) Optional exitDirectionGain (pre-smoothed to avoid 1-tick step jumps on capsule switch):
    //    pulling away from target center smoothly ramps gain up toward exitDirectionGain floor
    cfg.escapeSpeedStartDeg = 0.0f; // isolate exit direction test
    cfg.lowSpeedReleaseGain = 0.0f; // isolate exit direction test
    cfg.exitDirectionGain = 0.875f; // exact 7/8 in IEEE-754 binary float
    prox.hasTargetDir = true;
    prox.targetDirX = 1.0f; // target is to the right (+X)
    prox.targetDirY = 0.0f;
    for (int i = 0; i < 40; ++i) {
        tUs += 1000ULL;
        prox.publishedAtUs = tUs;
        V2::Output::InjectMockPhysicalMotion(1, 0); // toward target -> settle to 0.50x
        (void)ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
    }
    const float gainBeforeAway = ctrl.CurrentYawGain();
    tUs += 1000ULL;
    prox.publishedAtUs = tUs;
    V2::Output::InjectMockPhysicalMotion(-8, 0); // first away tick: smoothly rises (no single-tick step jump)
    const auto awayFirst = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
    Expect(awayFirst.currentYawGain > gainBeforeAway && awayFirst.currentYawGain < 0.70f,
           "exitDirectionGain must ramp smoothly through scalar smoother without 1-tick step discontinuity");
    float gainAfterAway = awayFirst.currentYawGain;
    for (int i = 0; i < 45; ++i) {
        tUs += 1000ULL;
        prox.publishedAtUs = tUs;
        V2::Output::InjectMockPhysicalMotion(-8, 0);
        const auto st = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
        Expect(st.emittedDx <= 0 && st.emittedDx >= -8, "Zero sign flip during away pull");
        gainAfterAway = st.currentYawGain;
    }
    Expect(gainAfterAway >= 0.84f,
           "Sustained away pull must converge smoothly toward exitDirectionGain (0.875)");

    // 5) Sub-pixel carry retention across sparse 1ms empty ticks (bug regression: slow drag inside hitbox)
    //    Send +1 every 4 ms (3 empty 0-count ticks between every +1) at 0.55x fixed gain (low-speed release off)
    {
        cfg.minYawGain = 0.55f;
        cfg.minPitchGain = 0.55f;
        cfg.lowSpeedReleaseGain = 0.0f;
        cfg.exitDirectionGain = 0.0f;
        // Settle gain to 0.55x with brief medium movement
        for (int i = 0; i < 40; ++i) {
            tUs += 1000ULL;
            prox.publishedAtUs = tUs;
            V2::Output::InjectMockPhysicalMotion(1, 0);
            (void)ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
        }
        // Clear any leftover carry via 70ms idle pause (also verifies >=65ms idle carry expiry)
        for (int i = 0; i < 70; ++i) {
            tUs += 1000ULL;
            prox.publishedAtUs = tUs;
            const auto z = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
            Expect(z.emittedDx == 0 && z.emittedDy == 0, "Idle ticks must strictly emit (0, 0)");
        }
        // Sparse slow drag: 20 pulses of +1 separated by 3 empty ms each (total raw = 20, expected emit ~ 11)
        int sparseEmitX = 0;
        for (int pulse = 0; pulse < 20; ++pulse) {
            tUs += 1000ULL;
            prox.publishedAtUs = tUs;
            V2::Output::InjectMockPhysicalMotion(1, 0);
            const auto s = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
            sparseEmitX += s.emittedDx;
            for (int gap = 0; gap < 3; ++gap) {
                tUs += 1000ULL;
                prox.publishedAtUs = tUs;
                const auto z = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
                Expect(z.emittedDx == 0 && z.emittedDy == 0, "Gap ticks must strictly emit (0, 0)");
            }
        }
        Expect(sparseEmitX >= 10 && sparseEmitX <= 12,
               "Sparse slow drag (+1 every 4ms) must retain carry across empty ms and conserve ~0.55x counts (11/20)");

        // Diagonal slow drag: alternating (+1, 0) and (0, +1) -> Y ticks must NEVER wipe X carry and vice-versa
        int diagEmitX = 0;
        int diagEmitY = 0;
        for (int stepIdx = 0; stepIdx < 40; ++stepIdx) {
            tUs += 1000ULL;
            prox.publishedAtUs = tUs;
            if ((stepIdx & 1) == 0)
                V2::Output::InjectMockPhysicalMotion(1, 0);
            else
                V2::Output::InjectMockPhysicalMotion(0, 1);
            const auto s = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
            diagEmitX += s.emittedDx;
            diagEmitY += s.emittedDy;
        }
        Expect(diagEmitX >= 10 && diagEmitX <= 12 && diagEmitY >= 10 && diagEmitY <= 12,
               "Diagonal alternating slow drag must preserve independent X/Y sub-pixel carry without cross-axis wipe");
    }

    // 6) Bandpass damping: low-speed micro-adjust release inside hitbox (< 22 deg/s -> rises toward 0.85x)
    //    while medium sweep (~57 deg/s) keeps full minYawGain (0.55x)
    {
        cfg.minYawGain = 0.55f;
        cfg.minPitchGain = 0.65f;
        cfg.lowSpeedReleaseGain = 0.85f;
        cfg.lowSpeedCutoffDeg = 22.0f;
        cfg.escapeSpeedStartDeg = 260.0f;
        cfg.escapeSpeedFullDeg = 460.0f;

        // Medium sweep (+1 count/ms = 57.3 deg/s >> 22 deg/s) -> full braking at ~0.55x
        for (int i = 0; i < 60; ++i) {
            tUs += 1000ULL;
            prox.publishedAtUs = tUs;
            V2::Output::InjectMockPhysicalMotion(1, 0);
            (void)ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
        }
        Expect(ctrl.CurrentYawGain() < 0.58f,
               "Medium sweep (57 deg/s) must stay compressed near minYawGain (0.55x)");

        // Very slow micro-adjust (+1 count every 8 ms = ~7.1 deg/s < 22 deg/s) -> relaxes toward 0.85x
        int microRaw = 0;
        int microEmit = 0;
        for (int ms = 0; ms < 160; ++ms) {
            tUs += 1000ULL;
            prox.publishedAtUs = tUs;
            if ((ms % 8) == 0) {
                V2::Output::InjectMockPhysicalMotion(1, 0);
                ++microRaw;
            }
            const auto s = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
            microEmit += s.emittedDx;
        }
        Expect(ctrl.CurrentYawGain() > 0.78f,
               "Low-speed micro-adjust inside hitbox (~7 deg/s) must relax gain toward lowSpeedReleaseGain (0.85x)");
        Expect(microEmit >= static_cast<int>(microRaw * 0.70f),
               "Low-speed micro-adjust with carry + bandpass release must output crisp, smooth counts without sticking");
    }

    // Disarm releases lock cleanly
    prox.armed = false;
    tUs += 1000ULL;
    const auto disarm = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
    Expect(!disarm.locked && disarm.releasedThisStep && disarm.releaseReason == GhostReleaseReason::Disarmed,
           "Disarming Ghost must release hardware lock");
    Expect(ctrl.Stats().signFlipCount == 0, "Ghost Sign-Flip Rate must be strictly 0");
    Expect(V2::Output::SnapshotMock().maskedButtons == 0 && !V2::Output::IsMockPhysicalMotionStreamEnabled(),
           "Disarmed Ghost must leave hardware mask 0 and stream disabled");
}

void TestGhostLifecycleHysteresisAndSafetyAborts()
{
    using namespace OW::Ghost;

    V2::Output::MockCapabilityProfile tier2{};
    tier2.mouseMask = true;
    tier2.axisMask = true;
    tier2.physicalMotionStream = true;
    const uint64_t gen = ReconcileMockWithProfile(tier2);
    const auto caps = V2::Output::ActiveCapabilities();

    auto leases = MakeRuntimeLeaseCoordinator();
    GhostController ctrl(MakeMockGhostHooks(leases));
    GhostConfig cfg{};
    cfg.enabled = true;
    cfg.mode = 2; // Always (on-demand lock + 180ms hysteresis)
    cfg.toggleUnlockHysteresisMs = 180.0f;

    uint64_t tUs = 30'000'000ULL;
    GhostProximitySnapshot prox{};
    prox.armed = true;
    prox.inOuterEnvelope = false;
    prox.smoothstepBlend = 1.0f;
    prox.publishedAtUs = tUs;

    // 1) Toggle/Always outside outer envelope -> hardware MUST stay unlocked (native 0-overhead)
    const auto idle = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
    Expect(!idle.locked && V2::Output::SnapshotMock().maskedButtons == 0 &&
               !V2::Output::IsMockPhysicalMotionStreamEnabled(),
           "Toggle/Always mode outside target envelope must stay completely unlocked");

    // 2) Enter outer envelope -> locks hardware
    tUs += 1000ULL;
    prox.inOuterEnvelope = true;
    prox.smoothstepBlend = 0.25f;
    prox.publishedAtUs = tUs;
    const auto entered = ctrl.Step1kHz(tUs, gen, caps, cfg, prox, true, false, true, false);
    Expect(entered.locked && V2::Output::SnapshotMock().maskedButtons == V2::Output::kMouseMaskAxesXY,
           "Entering outer envelope in Toggle/Always must lock XY axes");

    // 3) Exit outer envelope: stays locked for < 180ms (anti-chatter hysteresis), unlocks at >= 180ms
    prox.inOuterEnvelope = false;
    prox.smoothstepBlend = 1.0f;
    prox.publishedAtUs = tUs + 100'000ULL;
    const auto hystHold = ctrl.Step1kHz(tUs + 100'000ULL, gen, caps, cfg, prox, true, false, true, false);
    Expect(hystHold.locked, "Must hold lock during 180ms hysteresis window to avoid USB chatter");

    prox.publishedAtUs = tUs + 185'000ULL;
    V2::Output::InjectMockPhysicalMotion(6, -2);
    const auto hystRelease = ctrl.Step1kHz(tUs + 185'000ULL, gen, caps, cfg, prox, true, false, true, false);
    Expect(!hystRelease.locked && hystRelease.releasedThisStep &&
               hystRelease.releaseReason == GhostReleaseReason::HysteresisTimeout,
           "Must flush and unlock after 180ms hysteresis expires");
    Expect(hystRelease.emittedDx == 6 && hystRelease.emittedDy == -2,
           "Final unlock step must flush pending physical counts 100% passthrough");
    Expect(V2::Output::SnapshotMock().maskedButtons == 0 && !V2::Output::IsMockPhysicalMotionStreamEnabled(),
           "Hysteresis release must clear hardware mask and motion stream");

    // 4) All mandatory 1-frame immediate aborts + concurrent button lease preservation
    struct AbortCase {
        const char* name;
        uint64_t stepGen;
        bool gateOpen;
        bool menuOpen;
        bool connected;
        bool preempt;
        bool sceneChanged;
        GhostReleaseReason expected;
    };
    const AbortCase cases[] = {
        {"aim_preempt", gen,     true,  false, true,  true,  false, GhostReleaseReason::PreemptedByAimOrSkill},
        {"menu",        gen,     true,  true,  true,  false, false, GhostReleaseReason::MenuSuppressed},
        {"disconnect",  gen,     true,  false, false, false, false, GhostReleaseReason::Disconnected},
        {"gen_change",  gen + 1, true,  false, true,  false, false, GhostReleaseReason::DeviceOrGenerationChanged},
        {"gate_close",  gen,     false, false, true,  false, false, GhostReleaseReason::DeviceOrGenerationChanged},
        {"scene",       gen,     true,  false, true,  false, true,  GhostReleaseReason::SceneChanged},
    };
    cfg.mode = 0; // Hold
    uint64_t baseUs = 40'000'000ULL;
    for (const auto& c : cases) {
        prox.armed = true;
        prox.inOuterEnvelope = true;
        prox.publishedAtUs = baseUs;
        Expect(ctrl.Step1kHz(baseUs, gen, caps, cfg, prox, true, false, true, false).locked, c.name);
        const auto r = ctrl.Step1kHz(
            baseUs + 2000ULL, c.stepGen, caps, cfg, prox,
            c.gateOpen, c.menuOpen, c.connected, c.preempt, c.sceneChanged);
        Expect(!r.locked && r.releasedThisStep && r.releaseReason == c.expected, c.name);
        Expect(V2::Output::SnapshotMock().maskedButtons == 0 && !V2::Output::IsMockPhysicalMotionStreamEnabled(),
               "Ghost abort must always clear axis mask and disable motion stream");
        baseUs += 20'000ULL;
    }

    // Concurrent button lease (0x01) + Ghost axis lease (0x60) coexistence
    {
        Expect(leases.Acquire("skill.button_guard", OW::OutputOwnerSource::HeroTimedAction, 0x01u, gen),
               "Acquire concurrent button mask lease");
        prox.armed = true;
        prox.inOuterEnvelope = true;
        prox.publishedAtUs = baseUs;
        Expect(ctrl.Step1kHz(baseUs, gen, caps, cfg, prox, true, false, true, false).locked,
               "Ghost locks alongside existing button lease");
        Expect(leases.AggregateMask() == (0x01u | V2::Output::kMouseMaskAxesXY),
               "Aggregate mask must hold button (0x01) + Ghost axes (0x60)");
        ctrl.Abort(GhostReleaseReason::PreemptedByAimOrSkill);
        Expect(leases.AggregateMask() == 0x01u && V2::Output::SnapshotMock().maskedButtons == 0x01u,
               "Releasing Ghost must preserve concurrent button lease (0x01)");
        Expect(leases.Release("skill.button_guard", OW::OutputOwnerSource::HeroTimedAction, gen),
               "Release concurrent button lease");
    }

    // Unsupported hardware tier -> fail-safe disabled (never acquires mask or injects moves)
    {
        V2::Output::MockCapabilityProfile unsupported{};
        unsupported.mouseMask = true;
        unsupported.axisMask = false;
        unsupported.physicalMotionStream = false;
        unsupported.hardwareAxisScale = false;
        const uint64_t genUnsup = ReconcileMockWithProfile(unsupported);
        const auto capsUnsup = V2::Output::ActiveCapabilities();
        Expect(ResolveGhostHardwareTier(capsUnsup) == GhostHardwareTier::Unsupported,
               "Device without axisMask+stream or hardwareAxisScale must resolve to Unsupported");
        const auto r = ctrl.Step1kHz(baseUs + 50'000ULL, genUnsup, capsUnsup, cfg, prox, true, false, true, false);
        Expect(!r.locked && V2::Output::SnapshotMock().maskedButtons == 0 &&
                   V2::Output::SnapshotMock().moveEvents == 0,
               "Unsupported hardware must leave device untouched");
    }
}

// ============================================================================
// 3. Hardware Protocol Regressions (Ferrum + KMBox Net + MAKCU V4.024+)
// ============================================================================
void TestFerrumProtocolAndSession()
{
    using namespace V2::Output::FerrumProtocol;

    Expect(LockAxisX(true) == "km.lock_mx(1)\r\n", "Ferrum LockAxisX(1)");
    Expect(LockAxisX(false) == "km.lock_mx(0)\r\n", "Ferrum LockAxisX(0)");
    Expect(LockAxisY(true) == "km.lock_my(1)\r\n", "Ferrum LockAxisY(1)");
    Expect(LockAxisY(false) == "km.lock_my(0)\r\n", "Ferrum LockAxisY(0)");
    Expect(AxesStream(true) == "km.axes(1)\r\n", "Ferrum AxesStream(1)");
    Expect(AxesStream(false) == "km.axes(0)\r\n", "Ferrum AxesStream(0)");
    Expect(AxisMask(0, true) == "km.lock_mx(1)\r\n" && AxisMask(1, false) == "km.lock_my(0)\r\n" &&
               AxisMask(2, true).empty(),
           "Ferrum AxisMask dispatch");

    int dx = 0, dy = 0, scroll = 0;
    Expect(ParseAxes("Axes(12,-5,0)", dx, dy, scroll) && dx == 12 && dy == -5 && scroll == 0,
           "ParseAxes compact");
    Expect(ParseAxes("  Axes( -42 , 17 , -1 )\r\n", dx, dy, scroll) && dx == -42 && dy == 17 && scroll == -1,
           "ParseAxes spaced + CRLF");
    Expect(!ParseAxes("Axes(12,-5)", dx, dy, scroll), "ParseAxes rejects 2 args");
    Expect(!ParseAxes("Axes(12,-5,0,1)", dx, dy, scroll), "ParseAxes rejects 4 args");
    Expect(!ParseAxes("Axes(abc,0,0)", dx, dy, scroll), "ParseAxes rejects non-numeric");
    Expect(!ParseAxes("km.axes(1)", dx, dy, scroll), "ParseAxes rejects wrong prefix");
    Expect(!ParseAxes("", dx, dy, scroll), "ParseAxes rejects empty");

    MockSerialChannel channel;
    V2::Output::FerrumSession ferrum;
    Expect(ferrum.OnConnected(channel), "FerrumSession OnConnected");
    Expect(ferrum.SupportsAxisMask() && ferrum.SupportsPhysicalMotionStream(),
           "FerrumSession must advertise axisMask and physicalMotionStream after OnConnected");

    channel.reads.emplace_back(std::string("km.\x02\r\n", 6));
    Expect(ferrum.Poll(channel, true), "Ferrum poll seeds physical button callback");
    Expect(ferrum.PhysicalInput().available && ferrum.PhysicalInput().buttons == 0x02,
           "Ferrum physical button callback parsed cleanly");

    channel.reads.emplace_back("Axes(50,50,0)\r\n");
    Expect(ferrum.Poll(channel, true), "Ferrum poll with stream disabled");
    Expect(!ferrum.DrainPhysicalMotion(dx, dy) && dx == 0 && dy == 0,
           "Ferrum must ignore Axes lines while physical motion stream is disabled");

    std::string moveCmd;
    Expect(ferrum.EncodeMove(2, 0, 0, moveCmd), "Ferrum EncodeMove enters burst window");
    const int readsIdleBefore = channel.readCalls;
    Expect(ferrum.AfterWrite(channel), "First AfterWrite while stream OFF");
    const int readsIdleAfter1 = channel.readCalls;
    Expect(ferrum.AfterWrite(channel), "Second immediate AfterWrite while stream OFF");
    Expect(readsIdleAfter1 == readsIdleBefore + 1 && channel.readCalls == readsIdleAfter1,
           "Ferrum AfterWrite must throttle redundant reads mid-burst while motion stream is OFF");

    ferrum.OnPhysicalMotionStreamChanged(true);
    channel.reads.emplace_back("Axes(12,-5,0)\r\nAxes(3,");
    Expect(ferrum.Poll(channel, true), "Ferrum poll chunk 1");
    channel.reads.emplace_back("-2,1)\r\n>>> Axes(5,1,0)\r\n");
    Expect(ferrum.Poll(channel, true), "Ferrum poll chunk 2");
    Expect(ferrum.DrainPhysicalMotion(dx, dy) && dx == 20 && dy == -6,
           "Ferrum DrainPhysicalMotion must accumulate split & multiple Axes lines accurately");
    Expect(ferrum.DrainPhysicalMotion(dx, dy) && dx == 0 && dy == 0,
           "Second DrainPhysicalMotion must return (0, 0)");

    Expect(ferrum.EncodeMove(2, 0, 0, moveCmd), "Ferrum EncodeMove refreshes burst window");
    const int readsBefore = channel.readCalls;
    Expect(ferrum.AfterWrite(channel), "First AfterWrite with motion stream active");
    const int readsAfter1 = channel.readCalls;
    Expect(ferrum.AfterWrite(channel), "Second immediate AfterWrite with motion stream active");
    Expect(readsAfter1 == readsBefore + 1 && channel.readCalls == readsAfter1 + 1,
           "Ferrum AfterWrite MUST bypass 8ms burst throttle while physicalMotionStreamActive_ is true");

    ferrum.OnPhysicalMotionStreamChanged(false);
    const int readsOffBefore = channel.readCalls;
    Expect(ferrum.AfterWrite(channel), "Immediate AfterWrite after stream off is throttled");
    Expect(channel.readCalls == readsOffBefore,
           "Ferrum AfterWrite throttling must resume once motion stream is disabled");

    {
        V2::Output::KmTextStreamParser parser({}, /*parseAxesLines=*/true);
        const auto ev1 = parser.Feed("km.version()\r\nkmbox: Ferrum\r\n>>> Axes(12");
        Expect(ev1.size() == 1 && ev1[0].kind == V2::Output::SerialEvent::Kind::Response &&
                   ev1[0].body.find("kmbox: Ferrum") != std::string::npos,
               "KmTextStreamParser must emit completed response before trailing partial Axes(");
        const auto ev2 = parser.Feed(",-3,0)\r\n");
        Expect(ev2.size() == 1 && ev2[0].kind == V2::Output::SerialEvent::Kind::Axes &&
                   ev2[0].body == "Axes(12,-3,0)",
               "KmTextStreamParser must emit Axes event once trailing split chunk completes");
    }

    SerialTransport ferrumTransport(ferrum);
    OutputProtocolSelfTestAccess::SetSerialConnected(ferrumTransport);
    Expect(ferrumTransport.MaskMouse(V2::Output::kMouseMaskAxesXY) == success,
           "SerialTransport::MaskMouse must accept 0x60 when protocol SupportsAxisMask");
    const std::string encodedMask = OutputProtocolSelfTestAccess::PopQueuedSerialCommand(ferrumTransport);
    Expect(encodedMask.find("km.lock_mx(1)\r\n") != std::string::npos &&
               encodedMask.find("km.lock_my(1)\r\n") != std::string::npos,
           "SerialTransport::MaskMouse(0x60) must emit Ferrum lock_mx(1) + lock_my(1)");

    Expect(ferrumTransport.SetPhysicalMotionStreamEnabled(true),
           "SerialTransport::SetPhysicalMotionStreamEnabled(true) must succeed on Ferrum");
    Expect(ferrum.IsPhysicalMotionStreamActive(),
           "Ferrum motion stream active flag must be true after enable");
    Expect(OutputProtocolSelfTestAccess::PopQueuedSerialCommand(ferrumTransport) == "km.axes(1)\r\n",
           "SetPhysicalMotionStreamEnabled(true) must queue km.axes(1)");

    Expect(ferrumTransport.SetPhysicalMotionStreamEnabled(false),
           "SerialTransport::SetPhysicalMotionStreamEnabled(false) MUST succeed");
    Expect(!ferrum.IsPhysicalMotionStreamActive(),
           "Ferrum motion stream active flag must be false after disable");
    Expect(OutputProtocolSelfTestAccess::PopQueuedSerialCommand(ferrumTransport) == "km.axes(0)\r\n",
           "SetPhysicalMotionStreamEnabled(false) must queue km.axes(0)");

    Expect(ferrumTransport.SetPhysicalMotionStreamEnabled(true),
           "Re-enable motion stream before SafetyReleaseAll barrier check");
    Expect(OutputProtocolSelfTestAccess::EnqueueSafetyReleaseAll(ferrumTransport) == success,
           "Enqueue SafetyReleaseAll barrier");
    Expect(OutputProtocolSelfTestAccess::QueuedSerialCommandCount(ferrumTransport) == 1,
           "SafetyReleaseAll must cancel stale queued km.axes(1)");
    (void)OutputProtocolSelfTestAccess::PopQueuedSerialCommand(ferrumTransport);
    ferrum.OnPhysicalMotionStreamChanged(false);
    OutputProtocolSelfTestAccess::StopSerialFlags(ferrumTransport);

    V2::Output::KmBoxSerialSession kmSerial;
    SerialTransport kmSerialTransport(kmSerial);
    OutputProtocolSelfTestAccess::SetSerialConnected(kmSerialTransport);
    Expect(kmSerialTransport.MaskMouse(V2::Output::kMouseMaskAxesXY) == err_net_cmd,
           "SerialTransport::MaskMouse must reject axis bits on device without SupportsAxisMask");
    OutputProtocolSelfTestAccess::StopSerialFlags(kmSerialTransport);
}

void TestKmBoxNetAndMakcuV4Backends()
{
    const auto netCaps = V2::Output::KmBoxNetDevice().Capabilities();
    Expect(netCaps.axisMask && netCaps.physicalMotionStream && !netCaps.hardwareAxisScale,
           "KMBox Net must advertise 1kHz Passthrough capabilities (axisMask + physicalMotionStream)");
    Expect(OW::Ghost::ResolveGhostHardwareTier(netCaps) ==
               OW::Ghost::GhostHardwareTier::Passthrough1kHz,
           "KMBox Net must route to GhostHardwareTier::Passthrough1kHz");

    KmBoxNetKeyboard kb;
    int dx = 0, dy = 0;
    kb.AccumulatePhysicalMotionDelta(10, -4);
    Expect(!kb.DrainPhysicalMotion(dx, dy) && dx == 0 && dy == 0,
           "KMBox Net must not accumulate motion while stream is disabled");
    Expect(!kb.SetPhysicalMotionStreamEnabled(true),
           "KMBox Net must refuse enabling motion stream while UDP monitor listener is not running");
    kb.AccumulatePhysicalMotionDelta(10, -4);
    Expect(!kb.DrainPhysicalMotion(dx, dy) && dx == 0 && dy == 0,
           "Failed SetPhysicalMotionStreamEnabled(true) must NOT leave motion stream stuck enabled");

    kb.ListenerRuned.store(true, std::memory_order_release);
    Expect(kb.SetPhysicalMotionStreamEnabled(true),
           "KMBox Net SetPhysicalMotionStreamEnabled(true) must succeed when listener is running");
    kb.AccumulatePhysicalMotionDelta(7, -3);
    kb.AccumulatePhysicalMotionDelta(5, 2);
    Expect(kb.DrainPhysicalMotion(dx, dy) && dx == 12 && dy == -1,
           "KMBox Net DrainPhysicalMotion must return accumulated hw_Mouse deltas");
    Expect(kb.DrainPhysicalMotion(dx, dy) && dx == 0 && dy == 0,
           "KMBox Net second DrainPhysicalMotion returns zero");

    kb.AccumulatePhysicalMotionDelta(99999999, -99999999);
    Expect(kb.DrainPhysicalMotion(dx, dy) && dx == 32767 && dy == -32767,
           "KMBox Net single extreme motion delta must clamp to [-32767, 32767]");
    for (int i = 0; i < 1000; ++i) {
        kb.AccumulatePhysicalMotionDelta(32767, -32767);
    }
    Expect(kb.DrainPhysicalMotion(dx, dy) && dx == 32767 && dy == -32767,
           "KMBox Net repeated burst motion deltas must saturate cleanly in [-32767, 32767]");

    Expect(kb.SetPhysicalMotionStreamEnabled(false),
           "KMBox Net SetPhysicalMotionStreamEnabled(false) must succeed");
    kb.ListenerRuned.store(false, std::memory_order_release);

    using namespace V2::Output::MakcuProtocol;
    Expect(ParseFirmwareVersionText("km.MAKCU_V4.024") == 4024u, "Parse MAKCU V4.024");
    Expect(ParseFirmwareVersionText("km.MAKCU_V4.023") == 4023u, "Parse MAKCU V4.023");
    Expect(ParseFirmwareVersionText("km.MAKCU_4.035") == 4035u, "Parse MAKCU 4.035");
    Expect(!ParseFirmwareVersionText("km.MAKCU").has_value(), "Unversioned MAKCU returns nullopt");
    Expect(!SupportsAxisMaskVersion(4023u) && SupportsAxisMaskVersion(4024u) &&
               SupportsAxisMaskVersion(4033u),
           "MAKCU axisMask version gate must be >= 4024");
    Expect(MoveMask(true) == "km.move_mask(1)\r\n" && MoveMask(false) == "km.move_mask(0)\r\n",
           "MAKCU MoveMask encoder");

    {
        MockSerialChannel ch;
        ch.versionReply = "km.MAKCU";
        ch.deviceRouteReply = "R:KM;";
        const uint32_t ver4024 = 4024u;
        ch.firmwareBinaryPayload.assign(reinterpret_cast<const char*>(&ver4024), 4);
        V2::Output::MakcuSession makcu;
        Expect(makcu.OnConnected(ch), "MAKCU 4024 OnConnected");
        Expect(makcu.SupportsAxisMask() && !makcu.SupportsPhysicalMotionStream(),
               "MAKCU 4024 advertises axisMask=true, physicalMotionStream=false");
        V2::Output::OutputDeviceCapabilities makcuCaps{};
        makcuCaps.axisMask = makcu.SupportsAxisMask();
        makcuCaps.physicalMotionStream = makcu.SupportsPhysicalMotionStream();
        Expect(OW::Ghost::ResolveGhostHardwareTier(makcuCaps) == OW::Ghost::GhostHardwareTier::Unsupported,
               "MAKCU without physicalMotionStream must fail-safe to Unsupported for Ghost");
    }
}

// ============================================================================
// 4. Config Persistence Round-Trip + Legacy postBrake* Key Compatibility
// ============================================================================
void TestTriggerAndGhostConfigPersistenceRoundTrip()
{
    namespace fs = std::filesystem;
    const fs::path tempDir = fs::temp_directory_path() / "remake_trigger_ghost_cfg_test";
    std::error_code ec;
    fs::remove_all(tempDir, ec);
    fs::create_directories(tempDir, ec);
    const std::string iniPath = (tempDir / "settings.ini").string();

    OW::Config::ResetToDefaults();

    // Verify Pure Trigger defaults
    {
        std::lock_guard<std::mutex> lock(OW::Config::mutex);
        Expect(OW::Config::triggerbotHeadIntentDeferEnabled == true, "Default Head-Intent Defer must be ON");
        Expect(OW::Config::triggerbotMaxSweepSpeedGateEnabled == true, "Default Max Sweep Speed Gate must be ON");
        Expect(std::fabs(OW::Config::triggerbotClickHoldMaxMs - 36.0f) < 1e-4f, "Default clickHoldMaxMs == 36");
        Expect(OW::Config::triggerbotReleaseOnShotConfirmed == true, "Default releaseOnShotConfirmed == true");
    }

    // Mutate globals, per-hero TriggerPreset, system GhostPreset, and per-hero GhostPreset
    {
        std::lock_guard<std::mutex> lock(OW::Config::mutex);
        OW::Config::triggerbotDelayMinMs = 15.0f;
        OW::Config::triggerbotDelayMaxMs = 35.0f;
        OW::Config::triggerbotClickHoldMaxMs = 42.0f;
        OW::Config::triggerbotReleaseOnShotConfirmed = false;
        OW::Config::triggerbotHeadIntentDeferEnabled = true;
        OW::Config::triggerbotHeadIntentMaxWaitMs = 50.0f;
        OW::Config::triggerbotMaxSweepSpeedGateEnabled = true;
        OW::Config::triggerbotMaxSweepSpeedDegPerSec = 520.0f;
    }

    const uint64_t widow = static_cast<uint64_t>(OW::eHero::HERO_WIDOWMAKER);
    const uint64_t cassidy = static_cast<uint64_t>(OW::eHero::HERO_MCCREE);

    OW::Config::HeroPreset heroTrigger = OW::Config::GetHeroTriggerPresetOrDefault(widow, 0);
    heroTrigger.trigger.enabled = true;
    heroTrigger.trigger.delayMinMs = 10.0f;
    heroTrigger.trigger.delayMaxMs = 25.0f;
    heroTrigger.trigger.clickHoldMaxMs = 32.0f;
    heroTrigger.trigger.releaseOnShotConfirmed = true;
    heroTrigger.trigger.headIntentDeferEnabled = true;
    heroTrigger.trigger.headIntentMaxWaitMs = 45.0f;
    heroTrigger.trigger.maxSweepSpeedGateEnabled = false;
    heroTrigger.trigger.maxSweepSpeedDegPerSec = 600.0f;
    OW::Config::SetHeroTriggerPreset(widow, 0, heroTrigger);

    OW::Config::GhostPreset sysGhost{};
    sysGhost.enabled = true;
    sysGhost.mode = 2; // Always
    sysGhost.key = 3;
    sysGhost.minYawGain = 0.62f;
    sysGhost.minPitchGain = 0.74f;
    sysGhost.innerRadiusScale = 1.10f;
    sysGhost.outerRadiusScale = 2.50f;
    sysGhost.gainSmoothEnterMs = 14.0f;
    sysGhost.gainSmoothExitMs = 30.0f;
    sysGhost.escapeSpeedStartDeg = 280.0f;
    sysGhost.escapeSpeedFullDeg = 500.0f;
    sysGhost.lowSpeedReleaseGain = 0.88f;
    sysGhost.lowSpeedCutoffDeg = 26.0f;
    sysGhost.exitDirectionGain = 0.85f;
    sysGhost.boneMask = OW::kTriggerBoneHead | OW::kTriggerBoneNeck;
    sysGhost.targetTeam = 0;
    sysGhost.ignoreInvisible = true;
    sysGhost.requireTargetable = true;
    sysGhost.maxDistance = 85.0f;
    sysGhost.detectionScale = 115.0f;
    OW::Config::SetSystemGhostPreset(sysGhost);

    OW::Config::GhostPreset widowGhost = sysGhost;
    widowGhost.mode = 0; // Hold
    widowGhost.minYawGain = 0.48f;
    widowGhost.minPitchGain = 0.58f;
    widowGhost.maxDistance = 140.0f;
    OW::Config::SetHeroGhostPreset(widow, widowGhost);

    Expect(OW::Config::SaveAllConfig(iniPath), "Config::SaveAllConfig must succeed");

    // Reset and reload
    OW::Config::ResetToDefaults();
    Expect(OW::Config::LoadConfig(iniPath) == OW::Config::ConfigLoadResult::Loaded,
           "Config::LoadConfig must succeed");

    {
        std::lock_guard<std::mutex> lock(OW::Config::mutex);
        Expect(std::fabs(OW::Config::triggerbotDelayMinMs - 15.0f) < 0.05f &&
                   std::fabs(OW::Config::triggerbotDelayMaxMs - 35.0f) < 0.05f &&
                   std::fabs(OW::Config::triggerbotClickHoldMaxMs - 42.0f) < 0.05f &&
                   OW::Config::triggerbotReleaseOnShotConfirmed == false &&
                   OW::Config::triggerbotHeadIntentDeferEnabled == true &&
                   std::fabs(OW::Config::triggerbotHeadIntentMaxWaitMs - 50.0f) < 0.05f &&
                   OW::Config::triggerbotMaxSweepSpeedGateEnabled == true &&
                   std::fabs(OW::Config::triggerbotMaxSweepSpeedDegPerSec - 520.0f) < 0.05f,
               "Reloaded global Pure Trigger parameters must match");
    }

    OW::Config::HeroPreset reloadedTrigger{};
    Expect(OW::Config::TryGetHeroTriggerPreset(widow, reloadedTrigger), "Reloaded Widow trigger preset");
    Expect(std::fabs(reloadedTrigger.trigger.delayMinMs - 10.0f) < 0.05f &&
               std::fabs(reloadedTrigger.trigger.delayMaxMs - 25.0f) < 0.05f &&
               std::fabs(reloadedTrigger.trigger.clickHoldMaxMs - 32.0f) < 0.05f &&
               reloadedTrigger.trigger.releaseOnShotConfirmed == true &&
               reloadedTrigger.trigger.headIntentDeferEnabled == true &&
               std::fabs(reloadedTrigger.trigger.headIntentMaxWaitMs - 45.0f) < 0.05f &&
               reloadedTrigger.trigger.maxSweepSpeedGateEnabled == false &&
               std::fabs(reloadedTrigger.trigger.maxSweepSpeedDegPerSec - 600.0f) < 0.05f,
           "Reloaded hero TriggerPreset must preserve all Pure Trigger fields");

    const OW::Config::GhostPreset reloadedSys = OW::Config::GetSystemGhostPreset();
    Expect(reloadedSys.enabled == true && reloadedSys.mode == 2 &&
               std::fabs(reloadedSys.minYawGain - 0.62f) < 0.01f &&
               std::fabs(reloadedSys.minPitchGain - 0.74f) < 0.01f &&
               std::fabs(reloadedSys.lowSpeedReleaseGain - 0.88f) < 0.01f &&
               std::fabs(reloadedSys.lowSpeedCutoffDeg - 26.0f) < 0.05f &&
               std::fabs(reloadedSys.exitDirectionGain - 0.85f) < 0.01f &&
               reloadedSys.requireTargetable == true &&
               std::fabs(reloadedSys.maxDistance - 85.0f) < 0.05f,
           "Reloaded system GhostPreset must match");

    Expect(OW::Config::HasHeroGhostPreset(widow) && !OW::Config::HasHeroGhostPreset(cassidy),
           "Only Widowmaker should have a per-hero Ghost override");
    const OW::Config::GhostPreset effWidow = OW::Config::ResolveEffectiveGhostPreset(widow);
    const OW::Config::GhostPreset effCassidy = OW::Config::ResolveEffectiveGhostPreset(cassidy);
    Expect(effWidow.mode == 0 && std::fabs(effWidow.minYawGain - 0.48f) < 0.01f,
           "ResolveEffectiveGhostPreset(Widow) must return per-hero override");
    Expect(effCassidy.mode == 2 && std::fabs(effCassidy.minYawGain - 0.62f) < 0.01f,
           "ResolveEffectiveGhostPreset(Cassidy) must fall back to global systemGhostPreset");

    OW::Config::ClearHeroGhostPreset(widow);
    Expect(!OW::Config::HasHeroGhostPreset(widow) &&
               OW::Config::ResolveEffectiveGhostPreset(widow).mode == 2,
           "ClearHeroGhostPreset must revert hero cleanly to global fallback");

    // Verify legacy INI containing removed postBrake* / tier4* keys loads cleanly without failure
    {
        std::ofstream legacyIni(iniPath, std::ios::app);
        legacyIni << "\ntriggerbotPostBrakeEnabled=1\n"
                  << "triggerbotPostBrakeDurationMs=80.0\n"
                  << "triggerbotTier4PreFireGate=1\n";
    }
    OW::Config::ResetToDefaults();
    Expect(OW::Config::LoadConfig(iniPath) == OW::Config::ConfigLoadResult::Loaded,
           "Legacy INI containing removed postBrake*/tier4* keys must load cleanly without error");

    fs::remove_all(tempDir, ec);
}

} // namespace

int main()
{
    TestPureTriggerCore();
    TestGhostGeometryAndTier1HardwareAxisScale();
    TestGhost1kHzCompressionCarryVelocityEscapeAndIntentIsolation();
    TestGhostLifecycleHysteresisAndSafetyAborts();
    TestFerrumProtocolAndSession();
    TestKmBoxNetAndMakcuV4Backends();
    TestTriggerAndGhostConfigPersistenceRoundTrip();

    (void)V2::Output::ShutdownActiveRuntime();

    if (g_failures != 0) {
        std::fprintf(stderr, "FAIL RemakeTriggerGhostSelfTest (%d failures)\n", g_failures);
        return 1;
    }
    std::cout << "PASS RemakeTriggerGhostSelfTest\n";
    return 0;
}
