// V3 System-Level Invariants & Complete Historical Bug-Fix Property Test Suite
// Covers system-level invariants (I11-I18), Round-2 counterexamples (C18-C25, C31-C32),
// and offline-testable historical bug-fix commits across the full V2/V3 git history.

#include "output/OutputScheduler.hpp"
#include "output/Quantization.hpp"
#include "Game/Extrapolation.hpp"
#include "Game/Entity.hpp"
#include "Game/EntityRosterPolicy.hpp"
#include "Game/RayDecision.hpp"
#include "Game/TargetVisibility.hpp"
#include "Game/TargetHitWindow.hpp"
#include "Game/TargetMathHelpers.hpp"
#include "Game/BarrierGeometry.hpp"
#include "Game/HeroProfileSwitch.hpp"
#include "Game/EntityDiscovery/IncrementalSlotDiff.hpp"
#include "Memory/DeviceRecovery.hpp"
#include "Memory/DmaAdmission.hpp"
#include "Features/aim/ReaperReloadCancel.hpp"
#include "Features/aim/tactical/AirborneTacticalPolicy.hpp"
#include "Features/aim/tactical/EmbreePeekHoldEngine.hpp"
#include "Features/aim/tactical/InitiationTakeoverGate.hpp"
#include "Features/aim/tactical/SessionTelemetryGuard.hpp"
#include "Game/profiles/LayoutProbe.hpp"
#include "output/devices/makcu/Protocol.hpp"
#include "Utils/Diagnostics.hpp"

Memory::~Memory() = default;

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Rng {
    uint64_t state;
    explicit Rng(uint64_t seed) noexcept : state(seed ? seed : 0x9E3779B97F4A7C15ULL) {}
    uint64_t NextU64() noexcept {
        uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    uint32_t NextU32(uint32_t bound) noexcept {
        return bound ? static_cast<uint32_t>(NextU64() % bound) : 0u;
    }
    bool NextBool() noexcept { return (NextU64() & 1ULL) != 0ULL; }
    float NextFloat(float lo, float hi) noexcept {
        const double u = static_cast<double>(NextU64() >> 11) * (1.0 / 9007199254740992.0);
        return static_cast<float>(lo + (hi - lo) * u);
    }
};

int g_failures = 0;
uint64_t g_trials = 0;

void Check(bool cond, const char* prop, const char* detail) {
    ++g_trials;
    if (!cond) {
        ++g_failures;
        std::fprintf(stderr, "[FAIL] %s: %s\n", prop, detail);
    }
}

// ============================================================================
// Property 1 (Commits 44d8023, c6c399d; C18, C19, C20; Invariant I11):
// OutputScheduler:
//   - C18: Zero lost-wakeup deadlock under concurrent Schedule/Cancel vs
//          PrepareForRuntimeTransition/SynchronizeRuntime
//   - C19: Failed manual release on Cancel starts retry worker and releases
//          once transport recovers (never leaves a button permanently stuck)
//   - C20: Duplicate controls in Schedule acquire/step lists are canonicalized
//          so aggregate sink never double-presses or leaks ownership
//   - I11: Multi-owner exclusivity & backend generation gating
// ============================================================================
void Prop_OutputScheduler_ConcurrencyAndOwnership() {
    using namespace OW;

    // --- C19: Failed manual Cancel auto-starts retry worker ---
    {
        std::atomic<int> failReleaseCount{ 2 };
        std::atomic<int> pressCount{ 0 };
        std::atomic<int> releaseCount{ 0 };
        OutputRuntimeState rt{ 1, true };

        OutputScheduler sched(
            [&](const OutputAggregateUpdate& u) -> int {
                for (const auto& c : u.changes) {
                    if (c.transition == OutputTransition::Press) {
                        pressCount.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        if (failReleaseCount.fetch_sub(1, std::memory_order_acq_rel) > 0)
                            return -1; // simulate transient transport failure
                        releaseCount.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                return 0;
            },
            [&]() -> OutputRuntimeState { return rt; });

        const OutputControl lmb{ OutputControlKind::MouseButton, 0 };
        Check(sched.SetManualControl("manual_fire", OutputOwnerSource::GlobalAim, lmb, true),
              "OutputScheduler/C19", "manual press must succeed");
        Check(sched.WorkerCount() == 0, "OutputScheduler/C19", "manual press should not spawn worker");
        Check(sched.IsControlHeld(lmb), "OutputScheduler/C19", "control must be held after manual press");

        // Cancel encounters transient transport failure -> must auto-start worker & retry!
        sched.Cancel("manual_fire");
        Check(sched.WorkerCount() == 1, "OutputScheduler/C19",
              "failed manual Cancel release must start retry worker");

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (releaseCount.load(std::memory_order_acquire) == 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        Check(releaseCount.load(std::memory_order_acquire) == 1,
              "OutputScheduler/C19", "retry worker must complete deferred safety release");
        Check(!sched.IsControlHeld(lmb), "OutputScheduler/C19",
              "control must not remain stuck after retry completes");
        sched.CancelAllAndJoin();
    }

    // --- C20: Duplicate controls in Schedule plan/steps canonicalized ---
    {
        Rng rng(0xC20C20ULL);
        for (int trial = 0; trial < 50; ++trial) {
            std::atomic<int> pressedMask{ 0 };
            std::atomic<bool> doubleEdge{ false };
            OutputRuntimeState rt{ 7, true };
            OutputScheduler sched(
                [&](const OutputAggregateUpdate& u) -> int {
                    for (const auto& c : u.changes) {
                        const int bit = 1 << (c.control.code & 7);
                        if (c.transition == OutputTransition::Press) {
                            if ((pressedMask.fetch_or(bit) & bit) != 0) doubleEdge.store(true);
                        } else {
                            if ((pressedMask.fetch_and(~bit) & bit) == 0) doubleEdge.store(true);
                        }
                    }
                    return 0;
                },
                [&]() { return rt; });

            OutputActionPlan plan{};
            plan.key = "dup_plan_" + std::to_string(trial);
            plan.ownerSource = OutputOwnerSource::HeroTimedAction;
            const OutputControl c0{ OutputControlKind::MouseButton, static_cast<std::uint16_t>(rng.NextU32(3)) };
            const OutputControl c1{ OutputControlKind::MouseButton, static_cast<std::uint16_t>(rng.NextU32(3)) };
            // Deliberately inject duplicate controls in acquire & step release
            plan.acquire = { c0, c0, c1, c0 };
            OutputActionStep s{};
            s.afterStart = std::chrono::milliseconds(1);
            s.release = { c0, c1, c0, c1 };
            s.complete = true;
            plan.steps.push_back(s);

            Check(sched.Schedule(std::move(plan)), "OutputScheduler/C20", "schedule with duplicates succeeds");
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
            while (sched.ActiveActionCount() > 0 && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            Check(!doubleEdge.load(), "OutputScheduler/C20", "no duplicate press/release edges emitted");
            Check(pressedMask.load() == 0, "OutputScheduler/C20", "all controls released cleanly");
            sched.CancelAllAndJoin();
        }
    }

    // --- C18: Concurrent Schedule/Manual vs PrepareForRuntimeTransition stress ---
    {
        std::atomic<uint64_t> gen{ 1 };
        std::atomic<bool> open{ true };
        OutputScheduler sched(
            [](const OutputAggregateUpdate&) -> int { return 0; },
            [&]() -> OutputRuntimeState {
                return OutputRuntimeState{ gen.load(std::memory_order_acquire),
                                           open.load(std::memory_order_acquire) };
            });

        std::atomic<bool> stopProducer{ false };
        std::thread producer([&]() {
            Rng rng(0xC18C18ULL);
            while (!stopProducer.load(std::memory_order_acquire)) {
                const OutputControl ctrl{ OutputControlKind::MouseButton, static_cast<std::uint16_t>(rng.NextU32(2)) };
                sched.SetManualControl("p1", OutputOwnerSource::GlobalAim, ctrl, rng.NextBool());
                sched.ScheduleTimedHold("t1", OutputOwnerSource::HeroTimedAction, { ctrl },
                                        std::chrono::milliseconds(2));
                if (rng.NextU32(4) == 0) sched.Cancel("p1");
            }
        });

        for (int i = 0; i < 150; ++i) {
            sched.PrepareForRuntimeTransition();
            open.store(false, std::memory_order_release);
            sched.SynchronizeRuntime();
            gen.fetch_add(1, std::memory_order_acq_rel);
            open.store(true, std::memory_order_release);
            sched.SynchronizeRuntime();
        }
        stopProducer.store(true, std::memory_order_release);
        producer.join();
        sched.CancelAllAndJoin();
        Check(sched.ActiveActionCount() == 0, "OutputScheduler/C18",
              "concurrent transition stress finished without deadlock and drained cleanly");
    }

    // --- I11: Multi-owner overlap exclusivity & generation gating ---
    {
        Rng rng(0x111111ULL);
        std::atomic<int> lmbState{ 0 };
        std::atomic<bool> edgeViolation{ false };
        OutputRuntimeState rt{ 5, true };
        OutputScheduler sched(
            [&](const OutputAggregateUpdate& u) -> int {
                for (const auto& c : u.changes) {
                    if (c.control == OutputControl{ OutputControlKind::MouseButton, 0 }) {
                        const int prev = lmbState.exchange(c.transition == OutputTransition::Press ? 1 : 0);
                        if ((c.transition == OutputTransition::Press && prev != 0) ||
                            (c.transition == OutputTransition::Release && prev != 1)) {
                            edgeViolation.store(true);
                        }
                    }
                }
                return 0;
            },
            [&]() { return rt; });

        const OutputControl lmb{ OutputControlKind::MouseButton, 0 };
        // Stale generation rejected
        Check(!sched.SetManualControlsForGeneration("g_bad", OutputOwnerSource::GlobalAim, { lmb }, 4, true),
              "OutputScheduler/I11", "stale backend generation must be rejected");
        bool owned[4] = {};
        for (int i = 0; i < 400; ++i) {
            const int idx = static_cast<int>(rng.NextU32(4));
            const bool want = rng.NextBool();
            const std::string key = "owner_" + std::to_string(idx);
            if (want) {
                if (sched.SetManualControl(key, OutputOwnerSource::GlobalAim, lmb, true))
                    owned[idx] = true;
            } else {
                sched.Cancel(key);
                owned[idx] = false;
            }
            const bool anyOwned = owned[0] || owned[1] || owned[2] || owned[3];
            Check(sched.IsControlHeld(lmb) == anyOwned, "OutputScheduler/I11",
                  "held state matches union of active owners");
            Check(lmbState.load() == (anyOwned ? 1 : 0), "OutputScheduler/I11",
                  "aggregate sink matches union of active owners");
        }
        Check(!edgeViolation.load(), "OutputScheduler/I11", "no invalid press/release edge transitions");
        sched.CancelAllAndJoin();
    }
}

// ============================================================================
// Property 2 (Commit 6e51f2c; C21, C22; Invariant I12):
// Quantization: exact subpixel residual conservation, |residual| < 1.0f,
// zero UB on extreme/non-finite inputs, bounded int16 range [-32767, 32767].
// ============================================================================
void Prop_Quantization_ResidualConservationAndFiniteBounds() {
    Rng rng(0xC21C22ULL);
    OW::MouseMoveQuantizationState state{};
    double totalExpectedX = 0.0, totalExpectedY = 0.0;
    int64_t totalEmittedX = 0, totalEmittedY = 0;

    for (int i = 0; i < 10000; ++i) {
        const float dx = rng.NextFloat(-50.0f, 50.0f);
        const float dy = rng.NextFloat(-50.0f, 50.0f);
        const auto step = OW::QuantizeMouseMoveCounts(dx, dy, dx, dy, state, false);
        totalExpectedX += static_cast<double>(dx);
        totalExpectedY += static_cast<double>(dy);
        totalEmittedX += step.countX;
        totalEmittedY += step.countY;

        Check(std::isfinite(state.residualX) && std::fabs(state.residualX) < 1.0f,
              "Quantization/I12", "residualX strictly finite and |residualX| < 1");
        Check(std::isfinite(state.residualY) && std::fabs(state.residualY) < 1.0f,
              "Quantization/I12", "residualY strictly finite and |residualY| < 1");
        Check(step.countX >= -32767 && step.countX <= 32767 && step.countY >= -32767 && step.countY <= 32767,
              "Quantization/C21", "emitted counts within [-32767, 32767]");
    }
    const double errX = std::fabs((static_cast<double>(totalEmittedX) + state.residualX) - totalExpectedX);
    const double errY = std::fabs((static_cast<double>(totalEmittedY) + state.residualY) - totalExpectedY);
    Check(errX < 1e-2 && errY < 1e-2, "Quantization/I12",
          "exact subpixel residual conservation across 10,000 steps");

    // Adversarial non-finite and extreme overflow sweep (C21, C22)
    const float badVals[] = {
        std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        1e30f, -1e30f, 3.4e38f, -3.4e38f, 32767.9f, -32767.9f, 0.0f, -0.0f
    };
    for (float bx : badVals) {
        for (float by : badVals) {
            OW::MouseMoveQuantizationState r{};
            r.residualX = 0.5f; r.residualY = -0.5f;
            const auto q = OW::QuantizeMouseMoveCounts(bx, by, bx, by, r, false);
            Check(q.countX >= -32767 && q.countX <= 32767 && q.countY >= -32767 && q.countY <= 32767,
                  "Quantization/C21", "adversarial input produces clamped int16 range");
            Check(std::isfinite(r.residualX) && std::fabs(r.residualX) < 1.0f &&
                  std::isfinite(r.residualY) && std::fabs(r.residualY) < 1.0f,
                  "Quantization/C21", "adversarial input preserves finite |residual| < 1");

            OW::Vector2 px{};
            (void)OW::ConvertPurePixelErrorToCounts({ bx, by }, { 1.0f, 1.0f }, 5.0f, px);
            Check(std::isfinite(px.X) && std::isfinite(px.Y),
                  "Quantization/C22", "ConvertPurePixelErrorToCounts always finite");
        }
    }
}

// ============================================================================
// Property 3 (Commit 6fa1c27; C23; Invariant I14):
// Extrapolation: sub-4ms teleport detection (300Hz polling), displacement cap,
// tick deduplication, and finite output guarantee under adversarial inputs.
// ============================================================================
void Prop_Extrapolation_Sub4msTeleportAndDisplacementBounds() {
    Rng rng(0x6FA1C27ULL);
    OW::Extrapolation::Config cfg{};
    cfg.enabled = true;
    cfg.mode = OW::Extrapolation::Mode::AdaptiveKinematic;
    cfg.pipelineLatencyMs = 8.0f;
    cfg.maxHorizonMs = 45.0f;
    cfg.maxDisplacementMeters = 0.65f;

    // C23: Sub-4ms teleport MUST trigger TeleportReset and zero displacement
    for (uint64_t dtUs : { 500ULL, 1000ULL, 2000ULL, 3333ULL, 3900ULL }) {
        OW::Extrapolation::KinematicEngine eng;
        OW::Extrapolation::Input in{};
        in.actorKey = 0x1001;
        in.actorGeneration = 1;
        in.bodyAuthorityRevision = 1;
        in.nowUs = 100000ULL;
        in.sampleTimeUs = 98000ULL;
        in.positionChangedTimeUs = 98000ULL;
        in.rootPos = { 0.0f, 0.0f, 0.0f };
        in.aimBonePos = { 0.0f, 1.5f, 0.0f };
        in.reportedVelocity = { 5.0f, 0.0f, 0.0f };
        eng.Evaluate(in, cfg);

        // Next sample only dtUs (< 4000 us) later, but entity blinked 12 meters away!
        in.nowUs += dtUs;
        in.sampleTimeUs += dtUs;
        in.positionChangedTimeUs += dtUs;
        in.rootPos = { 12.0f, 0.0f, 0.0f };
        in.aimBonePos = { 12.0f, 1.5f, 0.0f };
        const auto res = eng.Evaluate(in, cfg);
        Check(res.regime == OW::Extrapolation::Regime::TeleportReset,
              "Extrapolation/C23", "sub-4ms blink must trigger TeleportReset");
        Check(res.displacement.Size() == 0.0f,
              "Extrapolation/C23", "TeleportReset must emit zero displacement");
    }

    // Randomized kinematic sweep across all 4 modes
    OW::Extrapolation::KinematicEngine eng;
    uint64_t tUs = 1000000ULL;
    OW::Vector3 pos{ 0.0f, 0.0f, 0.0f };
    for (int i = 0; i < 2000; ++i) {
        const uint64_t dtUs = 1000ULL + rng.NextU32(30000);
        tUs += dtUs;
        const float vx = rng.NextFloat(-15.0f, 15.0f);
        const float vy = rng.NextFloat(-12.0f, 12.0f);
        const float vz = rng.NextFloat(-15.0f, 15.0f);
        if (rng.NextU32(40) == 0) {
            pos = { rng.NextFloat(-100.0f, 100.0f), rng.NextFloat(-20.0f, 20.0f), rng.NextFloat(-100.0f, 100.0f) };
        } else {
            const float dtSec = static_cast<float>(dtUs) * 1e-6f;
            pos.X += vx * dtSec; pos.Y += vy * dtSec; pos.Z += vz * dtSec;
        }
        OW::Extrapolation::Config trialCfg = cfg;
        trialCfg.mode = static_cast<OW::Extrapolation::Mode>(rng.NextU32(4));
        trialCfg.maxDisplacementMeters = rng.NextFloat(0.05f, 1.5f);

        OW::Extrapolation::Input in{};
        in.actorKey = 0x2000 + rng.NextU32(4);
        in.actorGeneration = 1;
        in.bodyAuthorityRevision = 1;
        in.nowUs = tUs;
        in.sampleTimeUs = tUs - rng.NextU32(15000);
        in.positionChangedTimeUs = in.sampleTimeUs;
        in.rootPos = pos;
        in.aimBonePos = { pos.X, pos.Y + 1.5f, pos.Z };
        in.reportedVelocity = { vx, vy, vz };
        const auto res = eng.Evaluate(in, trialCfg);
        Check(std::isfinite(res.extrapolatedPoint.X) &&
              std::isfinite(res.extrapolatedPoint.Y) &&
              std::isfinite(res.extrapolatedPoint.Z),
              "Extrapolation/I14", "extrapolatedPoint always finite");
        Check(res.displacement.Size() <= trialCfg.maxDisplacementMeters + 1e-3f,
              "Extrapolation/I14", "displacement never exceeds maxDisplacementMeters");
    }
}

// ============================================================================
// Property 4 (Commits 5c30b5e, 6e51f2c, 476dfd7, 476efa0; C32; Invariant I15):
// AimControl fire gates, ReaperReloadCancel, AntiAfk, CloseRangeMelee
// ============================================================================
void Prop_AimControl_FireGates_Reaper_AntiAfk_Melee() {
    using namespace OW::AimControl;
    Rng rng(0x476DFD7ULL);

    // Exhaustive + randomized fire gates
    for (int i = 0; i < 2000; ++i) {
        const bool twoStage = rng.NextBool();
        const bool trigOpen = rng.NextBool();
        const bool contact = rng.NextBool();
        const bool willFire = rng.NextBool();
        const bool stopIn = rng.NextBool();
        const bool ordFlick = rng.NextBool();
        const bool ordMove = rng.NextBool();
        const bool stop = ShouldApplyFlickInHitboxStop(twoStage, trigOpen, contact, willFire, stopIn, ordFlick, ordMove);
        if (twoStage && !trigOpen) {
            Check(!stop, "AimControl/476efa0", "Flick2nd Stage-1 must never halt inside hitbox");
        }
        if (!contact) {
            Check(!stop, "AimControl/476dfd7", "in-hitbox stop requires contactBeforeMove");
        }

        const bool issued = rng.NextBool(), pol = rng.NextBool(), ray = rng.NextBool();
        const bool hit = rng.NextBool(), stg = rng.NextBool(), chg = rng.NextBool(), tout = rng.NextBool();
        const bool delayed = ShouldFireDelayedTimeout(issued, pol, ray, hit, stg, chg, tout);
        if (!hit || !stg || !ray || !chg || issued || !pol || !tout) {
            Check(!delayed, "AimControl/476dfd7", "delayed timeout never blind-fires without all gates");
        }

        const bool single = rng.NextBool(), inside = rng.NextBool();
        Check(ShouldFireTrackingSingleShot(single, inside, ray, chg) == (single && inside && ray && chg),
              "AimControl/476dfd7", "tracking single-shot requires all 4 gates");

        const bool ready = rng.NextBool(), delayReady = rng.NextBool(), holdW = rng.NextBool();
        Check(ShouldHoldTrackingFire(ready, delayReady, ray, chg, holdW) == (ready && delayReady && ray && chg && holdW),
              "AimControl/5c30b5e", "tracking hold-fire requires TargetDelayReady + all gates");

        const int primaryAct = static_cast<int>(rng.NextU32(8));
        Check(ResolveTriggerAttackAction(true, primaryAct) == 1,
              "AimControl/6e51f2c", "secondary trigger always uses secondary attack action");
        Check(ResolveTriggerAttackAction(false, primaryAct) == primaryAct,
              "AimControl/6e51f2c", "primary trigger preserves configured primary action");
    }

    // ReaperReloadCancel state machine (476efa0, 5c30b5e)
    {
        ReaperReloadCancelState st{};
        ReaperReloadCancelInput in{};
        in.enabled = true; in.workersAndCameraReady = true; in.connected = true;
        in.isReaper = true; in.isReloading = true; in.ammoKnown = true;
        in.currentAmmo = 0; in.connectionEpoch = 1; in.outputTransitionEpoch = 1;
        in.nowMs = 1000; in.delayMs = 550;
        Check(!StepReaperReloadCancel(st, in), "ReaperReloadCancel", "arming tick does not fire");
        in.nowMs = 1600;
        Check(!StepReaperReloadCancel(st, in), "ReaperReloadCancel", "0 ammo must block reload cancel");
        in.currentAmmo = 8;
        Check(StepReaperReloadCancel(st, in), "ReaperReloadCancel", "fires once ammo refilled after delay");
        in.nowMs = 1700;
        Check(!StepReaperReloadCancel(st, in), "ReaperReloadCancel", "fires at most once per reload");
    }

    // CloseRangeMelee safety + C32 backward timestamp guard
    {
        CloseRangeMeleeState st{};
        for (int i = 0; i < 1000; ++i) {
            CloseRangeMeleeInput in{};
            in.autoMeleeEnabled = rng.NextBool();
            in.workersAndCameraReady = rng.NextBool();
            in.connected = rng.NextBool();
            in.connectionEpoch = 1;
            in.candidateValid = rng.NextBool();
            in.targetAlive = rng.NextBool();
            in.targetIsEnemy = rng.NextBool();
            in.targetIsVentureBurrowed = rng.NextBool();
            in.candidateEngageable = rng.NextBool();
            in.reactionRemainingMs = rng.NextFloat(-10.0f, 100.0f);
            in.autoFireGateAllowed = rng.NextBool();
            in.targetHealth = rng.NextFloat(-5.0f, 200.0f);
            in.meleeHealthThreshold = 40.0f;
            in.trueEnemyDistance = rng.NextFloat(-1.0f, 8.0f);
            in.meleeDistanceThreshold = 2.8f;
            in.nowMs = 1000ULL + i * 100ULL;
            in.cooldownMs = 500ULL;
            const bool fired = StepCloseRangeMelee(st, in);
            if (fired) {
                Check(in.autoMeleeEnabled && in.targetIsEnemy && !in.targetIsVentureBurrowed &&
                      in.candidateEngageable && in.reactionRemainingMs <= 0.0f &&
                      in.autoFireGateAllowed && in.targetHealth > 0.0f &&
                      in.targetHealth <= in.meleeHealthThreshold &&
                      in.trueEnemyDistance >= 0.0f && in.trueEnemyDistance <= in.meleeDistanceThreshold,
                      "CloseRangeMelee/5c30b5e", "never melees ally/burrowed/out-of-range/blocked target");
            }
        }
        // C32: backward clock jitter during cooldown must NOT double-melee
        CloseRangeMeleeState c32{};
        CloseRangeMeleeInput m{};
        m.autoMeleeEnabled = m.workersAndCameraReady = m.connected = m.candidateValid =
            m.targetAlive = m.targetIsEnemy = m.candidateEngageable = m.autoFireGateAllowed = true;
        m.connectionEpoch = 2; m.targetHealth = 20.0f; m.meleeHealthThreshold = 40.0f;
        m.trueEnemyDistance = 1.5f; m.meleeDistanceThreshold = 2.8f;
        m.nowMs = 5000; m.cooldownMs = 500;
        Check(StepCloseRangeMelee(c32, m), "CloseRangeMelee/C32", "initial pulse fires");
        m.nowMs = 4990; // backward clock jitter
        Check(!StepCloseRangeMelee(c32, m), "CloseRangeMelee/C32", "backward timestamp must not bypass cooldown");
    }

    // AntiAfk non-blocking interval
    {
        AntiAfkState af{};
        Check(StepAntiAfk(af, true, true, true, 1, 1000, 1000), "AntiAfk/5c30b5e", "initial session pulse");
        Check(!StepAntiAfk(af, true, true, true, 1, 1500, 1000), "AntiAfk/5c30b5e", "suppressed within interval");
        Check(!StepAntiAfk(af, true, true, true, 1, 900, 1000), "AntiAfk/5c30b5e", "backward clock rejected");
        Check(StepAntiAfk(af, true, true, true, 1, 2000, 1000), "AntiAfk/5c30b5e", "fires after interval");
    }
}

// ============================================================================
// Property 5 (Commit 8af1219):
// LayoutProbe: ValidateCameraAndProjectionPair accepts ALL orthonormal view
// matrices including axis-aligned +-X yaw and +-90 deg pitch, rejects garbage.
// ============================================================================
void Prop_LayoutProbe_AxisAlignedCameraAcceptance() {
    Rng rng(0x8AF1219ULL);
    auto makeView = [](float yaw, float pitch, float tx, float ty, float tz) {
        const float cy = std::cos(yaw), sy = std::sin(yaw);
        const float cp = std::cos(pitch), sp = std::sin(pitch);
        // Orthonormal basis rows: right, up, forward
        return std::array<float, 16>{
            cy,        0.0f,  -sy,       0.0f,
            sy * sp,   cp,     cy * sp,  0.0f,
            sy * cp,  -sp,     cy * cp,  0.0f,
            tx,        ty,     tz,       1.0f
        };
    };
    const std::array<float, 16> proj{
        1.2f, 0.0f, 0.0f, 0.0f,
        0.0f, 2.1f, 0.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 0.1f, 0.0f
    };

    // Exact axis-aligned cardinal directions that used to fail combined[0]/combined[5] diagonal check
    constexpr float kHalfPi = 1.57079632679f;
    for (float yaw : { 0.0f, kHalfPi, -kHalfPi, 2.0f * kHalfPi, 3.14159265f }) {
        for (float pitch : { 0.0f, kHalfPi, -kHalfPi, 0.5f, -0.5f }) {
            std::array<float, 16> comb{};
            uint8_t step = 255;
            Check(V2::Profiles::ValidateCameraAndProjectionPair(makeView(yaw, pitch, 10.f, -5.f, 30.f), proj, comb, step) && step == 0,
                  "LayoutProbe/8af1219", "axis-aligned orthonormal camera must be accepted");
        }
    }
    // 1000 randomized valid rotations
    for (int i = 0; i < 1000; ++i) {
        std::array<float, 16> comb{};
        uint8_t step = 255;
        const auto v = makeView(rng.NextFloat(-3.14159f, 3.14159f), rng.NextFloat(-1.57f, 1.57f),
                                rng.NextFloat(-500.f, 500.f), rng.NextFloat(-500.f, 500.f), rng.NextFloat(-500.f, 500.f));
        Check(V2::Profiles::ValidateCameraAndProjectionPair(v, proj, comb, step) && step == 0,
              "LayoutProbe/8af1219", "random valid orthonormal view+proj accepted");
    }
    // Corrupted / non-finite / zero projection rejected
    {
        std::array<float, 16> comb{}; uint8_t step = 0;
        auto badView = makeView(0.f, 0.f, 0.f, 0.f, 0.f);
        badView[3] = 1.0f; // AlternateProjection signature
        Check(!V2::Profiles::ValidateCameraAndProjectionPair(badView, proj, comb, step) && step == 10,
              "LayoutProbe/8af1219", "corrupt column-3 rejected at step 10");
        auto nanProj = proj; nanProj[0] = std::numeric_limits<float>::quiet_NaN();
        Check(!V2::Profiles::ValidateCameraAndProjectionPair(makeView(0.f, 0.f, 0.f, 0.f, 0.f), nanProj, comb, step) && step == 6,
              "LayoutProbe/8af1219", "NaN projection rejected at step 6");
    }
}

// ============================================================================
// Property 6 (Commits 2e21871, 63cb10a, 30d1fd2, 0ccf1a0; Invariant I18):
// EntityRosterPolicy & FFA8 Deathmatch SameTeamAs symmetry/irreflexivity.
// ============================================================================
void Prop_EntityRosterPolicy_And_FFA8_SameTeamAs() {
    Rng rng(0x63CB10AULL);
    const uint32_t teamKeys[] = {
        0u, 0x00800000u, 0x01000000u, 0x02000000u, 0x04000000u, 0x08000000u /* DEATHMATCH */
    };
    for (int i = 0; i < 1000; ++i) {
        OW::c_entity a{}, b{};
        a.team_known = rng.NextBool();
        b.team_known = rng.NextBool();
        a.team_key = teamKeys[rng.NextU32(6)];
        b.team_key = teamKeys[rng.NextU32(6)];
        Check(a.SameTeamAs(b) == b.SameTeamAs(a), "SameTeamAs/I18", "symmetry");
        if (a.team_key == 0x08000000u || b.team_key == 0x08000000u) {
            Check(!a.SameTeamAs(b), "SameTeamAs/63cb10a", "FFA8 deathmatch players are never teammates");
        }
        if (!a.team_known || !b.team_known || a.team_key == 0 || b.team_key == 0) {
            Check(!a.SameTeamAs(b), "SameTeamAs/I18", "unknown or zero team is never teammate");
        }
    }

    // 2e21871: DiscoveryBook must never let self-link overwrite a fresh real link
    {
        OW::EntityRosterPolicy::DiscoveryBook book{};
        book.SetContext(1, 1, 1);
        OW::EntityRosterPolicy::Discovery realObs{ 0x1000, 0x2000, 0x123, 42, 1000, true };
        book.Observe(realObs);
        OW::EntityRosterPolicy::Discovery selfObs{ 0x1000, 0x1000, 0x123, 42, 1500, false };
        book.Observe(selfObs);
        const auto* found = book.Find(0x1000, 0x2000, 1600);
        Check(found != nullptr && found->link == 0x2000, "EntityRosterPolicy/2e21871",
              "fresh real link must not be clobbered by self-link");
    }

    // 30d1fd2: ParticipantRosterKey & ReliableParticipantId
    Check(OW::EntityRosterPolicy::ReliableParticipantId("Player#1234"), "EntityRosterPolicy/30d1fd2", "valid battletag");
    Check(!OW::EntityRosterPolicy::ReliableParticipantId("Player#"), "EntityRosterPolicy/30d1fd2", "missing digits rejected");
    Check(!OW::EntityRosterPolicy::ReliableParticipantId("#1234"), "EntityRosterPolicy/30d1fd2", "empty name rejected");
    Check(OW::EntityRosterPolicy::ParticipantRosterKey("A") == 0, "EntityRosterPolicy/30d1fd2", "too short rejected");
    Check(!OW::EntityRosterPolicy::CanReturnRetiredActor(true, false, true), "EntityRosterPolicy/0ccf1a0",
          "same-signature retired actor cannot return without observed absence");
}

// ============================================================================
// Property 7 (Commits cddb70a, 2c815b6, 40a6a15):
// RayDecision fail-closed vacuum/barrier truth tables & TargetVisibility involution.
// ============================================================================
void Prop_RayDecision_And_TargetVisibility_Invariants() {
    using namespace OW;
    Rng rng(0xCDDB70AULL);
    const RayDecisionStatus statuses[] = {
        RayDecisionStatus::Unknown, RayDecisionStatus::Hit, RayDecisionStatus::Miss,
        RayDecisionStatus::Clear, RayDecisionStatus::Occluded, RayDecisionStatus::Stale,
        RayDecisionStatus::Unavailable, RayDecisionStatus::Timeout, RayDecisionStatus::Invalid
    };
    for (int i = 0; i < 2000; ++i) {
        RayDecision d{};
        d.actor = statuses[rng.NextU32(9)];
        d.world = statuses[rng.NextU32(9)];
        d.barrier = statuses[rng.NextU32(9)];
        d.ageMs = rng.NextU32(250);
        d.barrierAgeMs = rng.NextU32(250);
        d.barrierCheckRequired = rng.NextBool();
        const bool contour = rng.NextBool();
        const int backend = rng.NextBool() ? static_cast<int>(RayDecisionPolicy::Hybrid)
                                           : static_cast<int>(RayDecisionPolicy::NativeOnly);
        const bool autoFire = RayDecisionAllowsAutoFire(d, contour, backend);
        if (!contour && backend == static_cast<int>(RayDecisionPolicy::Hybrid)) {
            if (d.IsObservationVacuum()) {
                Check(!autoFire, "RayDecision/cddb70a", "Hybrid observation vacuum NEVER authorizes auto-fire");
            }
            if (d.barrierCheckRequired && (d.BarrierOccluded() || d.IsBarrierObservationVacuum() || d.barrierAgeMs > RayDecision::kDefaultMaxAgeMs)) {
                Check(!autoFire, "RayDecision/cddb70a", "Hybrid barrier block/vacuum/stale NEVER authorizes auto-fire");
            }
        }
        // Tracking grace requires entityVis && vacuumElapsedMs <= 60 when not directly selectable
        const bool vis = rng.NextBool();
        const uint32_t vacMs = rng.NextU32(150);
        const bool grace = RayDecisionAllowsTrackingGrace(d, vis, false, static_cast<int>(RayDecisionPolicy::Hybrid), vacMs);
        if (!RayDecisionAllowsSelection(d, false, static_cast<int>(RayDecisionPolicy::Hybrid)) && (!vis || vacMs > 60)) {
            Check(!grace, "RayDecision/cddb70a", "tracking grace requires entityVis && <= 60ms");
        }
    }
    // 2c815b6: Hybrid notice truth table
    Check(RayPolicyNeedsServiceNotice(static_cast<int>(RayDecisionPolicy::Hybrid), false, 1, false),
          "RayDecision/2c815b6", "Hybrid without service needs notice");
    Check(!RayPolicyNeedsServiceNotice(static_cast<int>(RayDecisionPolicy::Hybrid), false, 0, true),
          "RayDecision/2c815b6", "Hybrid with Embree map loaded does not need service notice");

    // 40a6a15: TargetVisibility involution & clamp
    for (int raw = -5; raw <= 5; ++raw) {
        const auto m = ClampTargetVisibilityMode(raw);
        Check(m == TargetVisibilityMode::VisibleOnly || m == TargetVisibilityMode::All,
              "TargetVisibility/40a6a15", "clamped to valid enum");
    }
    Check(LegacyIgnoreInvisible(TargetVisibilityFromLegacyIgnoreInvisible(true)) == true,
          "TargetVisibility/40a6a15", "true round-trip involution");
    Check(LegacyIgnoreInvisible(TargetVisibilityFromLegacyIgnoreInvisible(false)) == false,
          "TargetVisibility/40a6a15", "false round-trip involution");
}

// ============================================================================
// Property 8 (Commits 7254899, 6e51f2c, 476dfd7):
// TargetHitWindow angle wrap, non-finite rejection, and parabolic over-wall bypass.
// ============================================================================
static bool AlwaysOccludedHook(const OW::Vector3&, const OW::Vector3&) noexcept { return true; }

void Prop_TargetHitWindow_AngleAndStaticRayGuard() {
    using namespace OW;
    Rng rng(0x7254899ULL);
    for (int i = 0; i < 1000; ++i) {
        const Vector3 cam{ 0.0f, 1.5f, 0.0f };
        const Vector3 aim{ 0.0f, 1.5f, rng.NextFloat(2.0f, 50.0f) };
        const Vector3 targetAng{ 0.0f, 3.14159265f, 0.0f };
        // Wrapped yaw across +-pi should agree with exact angle
        const Vector3 wrappedView{ 0.0f, -3.14159265f, 0.0f };
        Check(HitWindowAngleInside(wrappedView, targetAng, cam, aim, 0.3f),
              "TargetHitWindow/7254899", "yaw wrap across +-pi must match");
        Check(!HitWindowAngleInside({ std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f }, targetAng, cam, aim, 0.5f),
              "TargetHitWindow/7254899", "NaN viewAngle rejected");
        Check(!HitWindowAngleInside(targetAng, targetAng, cam, cam, 0.5f),
              "TargetHitWindow/7254899", "zero distance rejected");
        Check(!HitWindowAngleInside(targetAng, targetAng, cam, aim, -0.1f),
              "TargetHitWindow/7254899", "negative radius rejected");
    }
    // 476dfd7: Parabolic over-wall guard (gravity or trajectorySegments > 1 bypasses straight-line clip)
    RegisterHitWindowStaticOccludedHook(&AlwaysOccludedHook);
    TargetCandidate c{};
    c.nativeHitWindow.gravity = false;
    c.trajectorySegments = 1;
    Check(HitWindowStaticRayBlocked(c, { 0, 0, 0 }, { 0, 0, 0 }, 15.0f),
          "TargetHitWindow/476dfd7", "straight-line hitscan blocked by static wall hook");
    c.nativeHitWindow.gravity = true;
    Check(!HitWindowStaticRayBlocked(c, { 0, 0, 0 }, { 0, 0, 0 }, 15.0f),
          "TargetHitWindow/476dfd7", "gravity parabolic arc must not be false-blocked by straight-line ray");
    c.nativeHitWindow.gravity = false;
    c.trajectorySegments = 4;
    Check(!HitWindowStaticRayBlocked(c, { 0, 0, 0 }, { 0, 0, 0 }, 15.0f),
          "TargetHitWindow/476dfd7", "multi-segment chord arc must not be false-blocked");
    RegisterHitWindowStaticOccludedHook(nullptr);
}

// ============================================================================
// Property 9 (Commits 476efa0, ca697ba):
// Tactical Engines: AirborneTacticalPolicy, EmbreePeekHoldEngine,
// InitiationTakeoverGate, SessionTelemetryGuard.
// ============================================================================
void Prop_TacticalEngines_Airborne_PeekHold_Takeover_Telemetry() {
    using namespace OW::Tactical;
    Rng rng(0xCA697BAULL);

    // EmbreePeekHoldEngine::ComputeDynamicParkOffset bounds & NaN safety
    for (int i = 0; i < 1000; ++i) {
        EmbreePeekHoldConfig cfg{};
        cfg.dynamicParkMarginMinM = rng.NextFloat(0.05f, 0.5f);
        cfg.dynamicParkMarginMaxM = cfg.dynamicParkMarginMinM + rng.NextFloat(0.0f, 1.0f);
        const float speed = (i % 10 == 0) ? std::numeric_limits<float>::quiet_NaN() : rng.NextFloat(-5.0f, 25.0f);
        const float door = (i % 13 == 0) ? std::numeric_limits<float>::quiet_NaN() : rng.NextFloat(0.1f, 2.0f);
        const float off = EmbreePeekHoldEngine::ComputeDynamicParkOffset(speed, door, cfg);
        Check(std::isfinite(off) && off >= 0.0f && off <= cfg.dynamicParkMarginMaxM + 1e-5f,
              "EmbreePeekHold/476efa0", "dynamic park offset finite and bounded");
        if (std::isfinite(door) && door >= 0.0f) {
            Check(off <= door + 1e-5f, "EmbreePeekHold/476efa0", "dynamic park offset respects doorway cap");
        }
    }

    // AirborneTacticalPolicy: non-ballistic fallback & episode latching
    {
        AirborneTacticalPolicy policy(0x12345ULL);
        OW::TargetCandidate cand{};
        cand.valid = true;
        cand.tier = OW::VisibilityTier::Engageable;
        cand.entityKey = 0x555;
        cand.actorGeneration = 1;
        cand.motion.kind = OW::EntityMotionState::Kind::AirborneRising;
        cand.motion.isBallistic = false;
        const auto dec = policy.Evaluate(cand, 1000, nullptr);
        Check(dec.active && dec.mode == AirborneTacticalMode::NormalTrackFallback,
              "AirbornePolicy/476efa0", "non-ballistic fliers fall back cleanly");
    }

    // SessionTelemetryGuard: hero swap re-anchors without false jump; >5% same-hero jump flagged
    {
        SessionTelemetryGuard g;
        g.ObserveTuning(SessionTuningSnapshot{ 20.0f, 10.0f, 100.0f, 155.0f, 1 });
        Check(!g.ObserveTuning(SessionTuningSnapshot{ 20.5f, 10.2f, 100.0f, 155.0f, 1 }),
              "TelemetryGuard/ca697ba", "small <=5% tuning adjustment not flagged");
        Check(!g.ObserveTuning(SessionTuningSnapshot{ 5.0f, 25.0f, 120.0f, 180.0f, 2 }),
              "TelemetryGuard/ca697ba", "hero swap re-anchors cleanly without false positive");
        Check(g.ObserveTuning(SessionTuningSnapshot{ 15.0f, 25.0f, 120.0f, 180.0f, 2 }),
              "TelemetryGuard/ca697ba", ">5% same-hero jump flagged");
    }

    // InitiationTakeoverGate: disabled always resets latch
    {
        InitiationTakeoverGate gate;
        OW::IntentEngine intent;
        InitiationTakeoverConfig cfg{};
        cfg.enabled = false;
        const auto d = gate.Evaluate(intent, 2.0f, 0.0f, 2.0f, 100000ULL, 800.f, 800.f, cfg, nullptr, 1, 1);
        Check(!d.evaluated && !d.engaged && !gate.IsLatchedFor(1, 1),
              "InitiationTakeoverGate/476efa0", "disabled gate stays unlatched");
    }
}

// ============================================================================
// Property 10 (Commit 42a5b71; C31):
// HeroProfileSwitchDebouncer: stability window, RejectSwitch rollback, and C31
// backward-timestamp immunity.
// ============================================================================
void Prop_HeroProfileSwitch_Debouncer() {
    Rng rng(0x42A5B71ULL);
    OW::HeroProfileSwitchDebouncer deb(100);
    // C31: Backward timestamp must NEVER bypass 100ms debounce window
    Check(!deb.Observe(0x10, 0xAAA, 1000, true).has_value(), "HeroProfileSwitch/C31", "first sample arms candidate");
    Check(!deb.Observe(0x10, 0xAAA, 999, true).has_value(), "HeroProfileSwitch/C31", "backward timestamp must not confirm");
    Check(!deb.Observe(0x10, 0xAAA, 1099, true).has_value(), "HeroProfileSwitch/42a5b71", "99ms elapsed must not confirm");
    const auto sw = deb.Observe(0x10, 0xAAA, 1100, true);
    Check(sw.has_value() && sw->nextHeroId == 0x10 && deb.ConfirmedHeroId() == 0x10,
          "HeroProfileSwitch/42a5b71", "100ms elapsed confirms hero switch");
    deb.RejectSwitch(*sw);
    Check(deb.ConfirmedHeroId() == 0, "HeroProfileSwitch/42a5b71", "RejectSwitch rolls back confirmed hero");

    // Randomized noise spikes (< 100ms) never spuriously switch
    uint64_t now = 2000;
    deb.Reset();
    for (int i = 0; i < 500; ++i) {
        now += 10 + rng.NextU32(40);
        const uint64_t hero = 0x100 + (i % 3); // flips every step -> never stable 100ms
        Check(!deb.Observe(hero, 0xBBB, now, true).has_value(),
              "HeroProfileSwitch/42a5b71", "flickering hero IDs never trigger switch");
    }
}

// ============================================================================
// Property 11 (Commits ea7625c, cddb70a):
// MakcuProtocol parsing + DmaDeviceRecovery state machines.
// ============================================================================
void Prop_MakcuProtocol_And_DeviceRecovery() {
    using namespace V2::Output::MakcuProtocol;
    Rng rng(0xEA7625CULL);

    for (size_t btn = 0; btn < 5; ++btn) {
        for (auto dialect : { ButtonDialect::Side, ButtonDialect::Ms }) {
            const std::string cmdDown = Button(static_cast<int>(btn), true, dialect);
            const std::string cmdUp = Button(static_cast<int>(btn), false, dialect);
            Check(cmdDown.ends_with("1)\r\n") && cmdUp.ends_with("0)\r\n"),
                  "MakcuProtocol/ea7625c", "Button command formatting");
            for (int v = 0; v <= 3; ++v) {
                const std::string plain = "  " + std::to_string(v) + "\r\n";
                const std::string echoed = std::string(Queries(dialect)[btn]) + "\r\n" + std::to_string(v) + "\r\n";
                const auto r1 = PhysicalButton(plain, btn, dialect);
                const auto r2 = PhysicalButton(echoed, btn, dialect);
                Check(r1.has_value() && *r1 == ((v & 1) != 0), "MakcuProtocol/ea7625c", "plain digit bit0 parsed");
                Check(r2.has_value() && *r2 == ((v & 1) != 0), "MakcuProtocol/ea7625c", "echoed query + digit parsed");
            }
        }
    }
    // Random garbage strings never crash or misparse out-of-range buttons
    for (int i = 0; i < 500; ++i) {
        std::string fuzz;
        const size_t len = rng.NextU32(24);
        for (size_t j = 0; j < len; ++j) fuzz.push_back(static_cast<char>(32 + rng.NextU32(95)));
        Check(!PhysicalButton(fuzz, 5 + rng.NextU32(5)).has_value(),
              "MakcuProtocol/ea7625c", "out-of-range button index always nullopt");
    }
    Check(Identity("km.MAKCU") && Identity("km.MAKCU_v2") && !Identity("km.OTHER"),
          "MakcuProtocol/ea7625c", "identity check");

    // DeviceRecovery: unconditional CloseDevice on stop + exact thresholds
    {
        struct FakeOps {
            int closes = 0, inits = 0;
            bool stop = false;
            bool initOk = true;
            void Quarantine() {}
            void DrainWorkers() {}
            void ClearSnapshots() {}
            void CloseDevice() { ++closes; }
            bool Stopping() const { return stop; }
            bool InitializeDevice() { ++inits; return initOk; }
        };
        FakeOps ops{}; ops.stop = true;
        Check(DmaDeviceRecovery::Rebuild(ops) == DmaDeviceRecovery::Result::Stopping && ops.closes == 1 && ops.inits == 0,
              "DeviceRecovery/cddb70a", "stop during rebuild closes old device and skips init");

        DmaDeviceRecovery::TargetImageRecovery rec{};
        Check(!rec.ObserveAttachedImageReadable(false), "DeviceRecovery/cddb70a", "1st failure no trigger");
        Check(!rec.ObserveAttachedImageReadable(false), "DeviceRecovery/cddb70a", "2nd failure no trigger");
        Check(rec.ObserveAttachedImageReadable(false), "DeviceRecovery/cddb70a", "3rd failure triggers reconnect");
        Check(!rec.ObserveReconnectResult(false), "DeviceRecovery/cddb70a", "1st failed reconnect no rebuild");
        Check(rec.ObserveReconnectResult(false), "DeviceRecovery/cddb70a", "2nd failed reconnect escalates to rebuild");
    }
}

// ============================================================================
// Property 12 (Commits 63cb10a, f7c4fbc, 677f3b9):
// IncrementalSlotDiff, DmaAdmissionController, BarrierGeometry, Offsets profiles.
// ============================================================================
void Prop_IncrementalSlotDiff_DmaAdmission_Barriers_Offsets() {
    // DmaAdmissionController: closed/epoch rejection + RAII ticket cleanup
    {
        V2::Memory::DmaAdmissionController adm;
        std::atomic<bool> cancelFlag{ false };
        adm.CloseAndDrain();
        {
            V2::Memory::DmaReadContext ctx{ V2::Memory::DmaReadClass::Hot, 0, 1 };
            auto t = adm.Acquire(ctx, cancelFlag);
            Check(!t && t.RejectReason() == V2::Memory::DmaAdmissionRejectReason::Closed,
                  "DmaAdmission/63cb10a", "closed controller rejects reads");
        }
        adm.Open(true);
        const uint64_t curEpoch = adm.Epoch();
        adm.SetSerializedPriorityMode(true);
        {
            V2::Memory::DmaReadContext ctx{ V2::Memory::DmaReadClass::Cold, 0, curEpoch + 99 };
            auto t = adm.Acquire(ctx, cancelFlag);
            Check(!t && t.RejectReason() == V2::Memory::DmaAdmissionRejectReason::EpochMismatch,
                  "DmaAdmission/63cb10a", "mismatched epoch rejected");
        }
        {
            V2::Memory::DmaReadContext ctx{ V2::Memory::DmaReadClass::Hot, 0, curEpoch };
            auto t = adm.Acquire(ctx, cancelFlag);
            Check(static_cast<bool>(t), "DmaAdmission/63cb10a", "matching epoch admitted");
        }
        Check(adm.SnapshotStats().activeReads == 0, "DmaAdmission/63cb10a", "RAII ticket releases activeReads to 0");
    }

    // IncrementalSlotDiff: context reset & retry backoff monotonicity
    {
        OW::EntityDiscovery::IncrementalSlotDiff diff;
        diff.ResetForContext(1, 2, 3, OW::offset::RuntimeProfile::Cn);
        Check(diff.MatchesContext(1, 2, 3, OW::offset::RuntimeProfile::Cn), "IncrementalSlotDiff/63cb10a", "context match");
        Check(!diff.MatchesContext(2, 2, 3, OW::offset::RuntimeProfile::Cn), "IncrementalSlotDiff/63cb10a", "epoch mismatch");
        uint32_t prev = 0;
        for (uint8_t s = 0; s < 8; ++s) {
            const uint32_t b = OW::EntityDiscovery::IncrementalSlotDiff::RetryBackoffMs(s);
            Check(b >= prev, "IncrementalSlotDiff/63cb10a", "retry backoff monotonic non-decreasing");
            prev = b;
        }
    }

    // BarrierGeometry: NormalizeWorldObjectId idempotence & valid specs (f7c4fbc)
    {
        const uint64_t ids[] = { 0x1C3ULL, 0x3DAULL, 0x13F4ULL, 0x11AULL, 0x2284ULL, 0x2D25ULL, 0x343FULL };
        for (uint64_t raw : ids) {
            const uint64_t n1 = OW::BarrierGeometry::NormalizeWorldObjectId(raw);
            const uint64_t n2 = OW::BarrierGeometry::NormalizeWorldObjectId(n1);
            Check(n1 == n2, "BarrierGeometry/f7c4fbc", "NormalizeWorldObjectId idempotent");
            OW::BarrierGeometry::Spec sp{};
            Check(OW::BarrierGeometry::LookupBarrierSpec(raw, sp), "BarrierGeometry/f7c4fbc", "known barrier found");
            Check(sp.radius > 0.0f || (sp.halfExtents.X > 0.0f && sp.halfExtents.Y > 0.0f && sp.halfExtents.Z > 0.0f),
                  "BarrierGeometry/f7c4fbc", "barrier geometry has positive extent/radius");
        }
    }

    // Offsets profiles (677f3b9): CN/World/Nexon valid metadata & camera offsets
    for (auto prof : { OW::offset::RuntimeProfile::Cn, OW::offset::RuntimeProfile::World155284, OW::offset::RuntimeProfile::Nexon155284 }) {
        const auto& off = OW::offset::ForProfile(prof);
        Check(off.name != nullptr && off.name[0] != '\0', "Offsets/677f3b9", "profile has name");
        Check(off.Address_viewmatrix_base != 0, "Offsets/677f3b9", "profile has viewmatrix base");
        const auto dx11 = OW::offset::CameraOffsetsForBackend(off, OW::offset::RenderBackend::DirectX11);
        const auto dx12 = OW::offset::CameraOffsetsForBackend(off, OW::offset::RenderBackend::DirectX12);
        Check(dx11.valid && dx12.valid, "Offsets/677f3b9", "DX11 and DX12 camera offsets valid");
    }
}

// ============================================================================
// Property 13 (C33 — 120ms..250ms Stall-Gap Teleport Blind Spot):
// Between validDt (120ms) and kStaleResetUs (250ms), implausible position jumps
// MUST trigger TeleportReset instead of silently extrapolating stale velocity.
// ============================================================================
void Prop_Extrapolation_120To250msTeleportAndBounds() {
    using namespace OW::Extrapolation;
    Rng rng(0xC33C33ULL);
    KinematicEngine eng;
    Config cfg = NormalizeConfig(Config{});
    cfg.enabled = true;
    cfg.mode = Mode::AdaptiveKinematic;

    for (int trial = 0; trial < 200; ++trial) {
        eng.Reset();
        const uint64_t t0 = 5'000'000ULL + static_cast<uint64_t>(trial) * 500'000ULL;
        const uint64_t dtUs = 125'000ULL + rng.NextU64() % 120'000ULL; // strictly in (120ms, 245ms]
        const float dtSec = static_cast<float>(dtUs) * 1e-6f;
        const float jumpMeters = 85.0f * dtSec + 3.0f + rng.NextFloat(0.0f, 40.0f);

        Input in{};
        in.actorKey = 0x5500ULL + static_cast<uint64_t>(trial);
        in.actorGeneration = 1;
        in.bodyAuthorityRevision = 1;
        in.rootPos = { 0.0f, 0.0f, 0.0f };
        in.aimBonePos = { 0.0f, 1.5f, 0.0f };
        in.reportedVelocity = { 5.5f, 0.0f, 0.0f };
        in.sampleTimeUs = t0;
        in.positionChangedTimeUs = t0;
        in.nowUs = t0 + 4000ULL;
        eng.Evaluate(in, cfg);

        in.rootPos = { jumpMeters, 0.0f, 0.0f };
        in.aimBonePos = { jumpMeters, 1.5f, 0.0f };
        in.sampleTimeUs = t0 + dtUs;
        in.positionChangedTimeUs = t0 + dtUs;
        in.nowUs = t0 + dtUs + 4000ULL;
        const auto r = eng.Evaluate(in, cfg);
        Check(r.regime == Regime::TeleportReset, "Extrapolation/C33",
              "120ms..250ms implausible jump must trigger TeleportReset");
        Check(!r.active, "Extrapolation/C33",
              "120ms..250ms TeleportReset must suppress extrapolation");
        Check(std::isfinite(r.extrapolatedPoint.X) && std::isfinite(r.extrapolatedPoint.Y) &&
                  std::isfinite(r.extrapolatedPoint.Z),
              "Extrapolation/C33", "extrapolated point always finite");
    }
}

// ============================================================================
// Property 14 (C36 — Residual Manual Release Retry Worker Auto-Start):
// When a failed manual release leaves residual release-only state and a follow-up
// FlushResidualReleases fails while workerRunning==false, the retry worker MUST
// start automatically so the control is released once transport recovers.
// ============================================================================
void Prop_OutputScheduler_ResidualManualRetry() {
    using namespace OW;
    std::atomic<int> failReleaseRemaining{ 3 };
    std::atomic<int> releaseSucceeded{ 0 };
    OutputRuntimeState rt{ 11, true };

    OutputScheduler sched(
        [&](const OutputAggregateUpdate& u) -> int {
            for (const auto& c : u.changes) {
                if (c.transition == OutputTransition::Release) {
                    if (failReleaseRemaining.fetch_sub(1, std::memory_order_acq_rel) > 0)
                        return -1;
                    releaseSucceeded.fetch_add(1, std::memory_order_relaxed);
                }
            }
            return 0;
        },
        [&]() -> OutputRuntimeState { return rt; });

    const OutputControl lmb{ OutputControlKind::MouseButton, 0 };
    Check(sched.SetManualControl("keep_fire", OutputOwnerSource::GlobalAim, lmb, true),
          "OutputScheduler/C36", "manual acquire succeeds");
    // CancelSource fails synchronously on release and stops worker (residual release-only left)
    sched.CancelSource(OutputOwnerSource::GlobalAim);
    Check(sched.WorkerCount() == 0, "OutputScheduler/C36",
          "CancelSource leaves worker stopped on synchronous boundary");
    Check(sched.IsControlHeld(lmb), "OutputScheduler/C36",
          "control remains held in ownership while release failed");

    // Next manual operation triggers FlushResidualReleasesWhileOperationLocked -> fails once more ->
    // MUST auto-start worker to retry and finish releasing lmb once transport recovers!
    const OutputControl rmb{ OutputControlKind::MouseButton, 1 };
    (void)sched.SetManualControl("next_action", OutputOwnerSource::GlobalAim, rmb, true);
    Check(sched.WorkerCount() == 1, "OutputScheduler/C36",
          "failed residual flush must auto-start retry worker");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    while (releaseSucceeded.load(std::memory_order_acquire) == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    Check(releaseSucceeded.load(std::memory_order_acquire) == 1, "OutputScheduler/C36",
          "residual release retry must complete once transport recovers");
    Check(!sched.IsControlHeld(lmb), "OutputScheduler/C36",
          "lmb must not stay stuck after residual retry completes");
    sched.CancelAllAndJoin();
}

// ============================================================================
// Property 15 (C37 — Diagnostics::Snapshot Concurrent Age Underflow Freedom):
// Concurrent RecordViewMatrixStability / RecordProjectionGlobalJump /
// RecordOverlayCanvasBounds / RecordOverlayCanvasFrame vs Diagnostics::Snapshot
// must NEVER underflow uint64_t age fields (must always stay < 60,000 ms).
// ============================================================================
void Prop_Diagnostics_ConcurrentSnapshotNoUnderflow() {
    std::atomic<bool> stop{ false };
    std::thread writer([&]() {
        for (int i = 0; !stop.load(std::memory_order_acquire) && i < 40000; ++i) {
            Diagnostics::RecordViewMatrixStability(false, (i & 1) != 0, 1.5f);
            Diagnostics::RecordProjectionGlobalJump(4, 12.0f, -8.0f, 14.4f);
            Diagnostics::RecordOverlayCanvasBounds(0, 0, 1920, 1080, 1920, 1080, true, true);
            Diagnostics::RecordOverlayCanvasFrame(1920, 1080, 1920.0f, 1080.0f, true);
        }
    });

    constexpr uint64_t kMaxSaneAgeMs = 60'000ULL;
    for (int i = 0; i < 4000; ++i) {
        const auto snap = Diagnostics::Snapshot();
        Check(snap.viewMatrixStability.lastRejectAgeMs < kMaxSaneAgeMs,
              "Diagnostics/C37", "lastRejectAgeMs never underflows");
        Check(snap.projectionStability.lastGlobalJumpAgeMs < kMaxSaneAgeMs,
              "Diagnostics/C37", "lastGlobalJumpAgeMs never underflows");
        Check(snap.overlayCanvas.lastBoundsChangeAgeMs < kMaxSaneAgeMs,
              "Diagnostics/C37", "lastBoundsChangeAgeMs never underflows");
        Check(snap.overlayCanvas.lastSwapchainResizeAgeMs < kMaxSaneAgeMs,
              "Diagnostics/C37", "lastSwapchainResizeAgeMs never underflows");
    }
    stop.store(true, std::memory_order_release);
    writer.join();
}

// ============================================================================
// Property 16 (C24, C25, C35 — TargetMathHelpers: DirectionToAimEuler, in_range,
// TargetLockExpired, CandidateBlockedByMinLock, ApplyRetargetHysteresis):
//   - C24: DirectionToAimEuler handles 1e20f without float-squared overflow and
//          NaN/Inf without NaN emission; in_range handles radius>=dist and NaN.
//   - C25: ResolvePolicySliderMs / ApplyRetargetHysteresis / TargetLock* reject NaN.
//   - C35: TargetLockExpired & CandidateBlockedByMinLock resist backward clock
//          jitter and 32-bit DWORD wraparound.
// ============================================================================
void Prop_TargetMath_LockPolicy_And_Hysteresis() {
    using namespace OW;
    using namespace OW::TargetingDetail;
    Rng rng(0xC24C35ULL);
    const float kNan = std::numeric_limits<float>::quiet_NaN();
    const float kInf = std::numeric_limits<float>::infinity();

    // C24: Huge magnitude vector (1e20f) must NOT overflow to NaN
    {
        const Vector3 e = DirectionToAimEuler(Vector3(1e20f, 0.0f, 0.0f));
        Check(std::isfinite(e.X) && std::isfinite(e.Y) && std::isfinite(e.Z),
              "TargetMath/C24", "DirectionToAimEuler(1e20,0,0) finite");
        Check(std::fabs(e.Y - 1.5707963f) < 1e-4f, "TargetMath/C24", "yaw = +pi/2");

        const Vector3 eNan = DirectionToAimEuler(Vector3(kNan, 1.0f, 0.0f));
        Check(eNan.X == 0.0f && eNan.Y == 0.0f && eNan.Z == 0.0f, "TargetMath/C24", "NaN dir returns zero");

        const Vector3 eInf = DirectionToAimEuler(Vector3(kInf, 0.0f, 1.0f));
        Check(eInf.X == 0.0f && eInf.Y == 0.0f && eInf.Z == 0.0f, "TargetMath/C24", "Inf dir returns zero");
    }

    // Randomized DirectionToAimEuler + in_range
    for (int i = 0; i < 400; ++i) {
        const float scale = std::pow(10.0f, rng.NextFloat(-4.0f, 25.0f));
        const Vector3 d(rng.NextFloat(-1.0f, 1.0f) * scale,
                        rng.NextFloat(-1.0f, 1.0f) * scale,
                        rng.NextFloat(-1.0f, 1.0f) * scale);
        const Vector3 e = DirectionToAimEuler(d);
        Check(std::isfinite(e.X) && std::isfinite(e.Y) && std::isfinite(e.Z),
              "TargetMath/C24", "random huge/tiny DirectionToAimEuler always finite");
        Check(std::fabs(e.X) <= 1.5708f + 1e-3f, "TargetMath/C24", "pitch in [-pi/2, pi/2]");

        // in_range: radius >= dist -> true; NaN/Inf/<=0 radius -> false
        const float dist = rng.NextFloat(0.05f, 50.0f);
        const Vector3 p0(0.0f, 0.0f, 0.0f);
        const Vector3 p1(0.0f, 0.0f, dist);
        Check(!in_range(Vector3{}, Vector3{}, p0, p1, kNan), "TargetMath/C24", "NaN radius rejected");
        Check(!in_range(Vector3{}, Vector3{}, p0, p1, kInf), "TargetMath/C24", "Inf radius rejected");
        Check(!in_range(Vector3{}, Vector3{}, p0, p1, -1.0f), "TargetMath/C24", "negative radius rejected");
        Check(in_range(Vector3{}, Vector3{}, p0, p1, dist + 0.05f), "TargetMath/C24", "radius >= dist inside");
    }

    // C25 & C35: Lock policy NaN safety, backward clock jitter, and 32-bit DWORD wraparound
    Check(ResolvePolicySliderMs(kNan) == 0, "TargetMath/C25", "NaN slider returns 0");
    Check(ResolvePolicySliderMs(kInf) == 0, "TargetMath/C25", "Inf slider returns 0");

    TargetLockRuntime st{};
    st.active = true;
    st.entityKey = 1001;
    st.lockStartedTick = 1000;

    TargetLockPolicy pol{};
    pol.minLockMs = 200.0f;
    pol.maxLockMs = 500.0f;
    pol.retargetHysteresis = 25.0f;

    // Backward clock jitter (now = 995 < lockStartedTick = 1000) MUST NOT spuriously expire lock!
    Check(!TargetLockExpired(st, pol, 995), "TargetMath/C35",
          "backward clock jitter must not falsely expire lock");
    Check(CandidateBlockedByMinLock(pol, st, 2002, 995), "TargetMath/C35",
          "backward clock jitter still holds min-lock");

    // 32-bit DWORD wraparound: lockStartedTick = 0xFFFFFF00, now = 0x00000050 (elapsed = 0x150 = 336ms)
    st.lockStartedTick = 0xFFFFFF00u;
    Check(!TargetLockExpired(st, pol, 0x00000050u), "TargetMath/C35",
          "wraparound 336ms < 500ms not expired");
    Check(TargetLockExpired(st, pol, 0x00000100u), "TargetMath/C35",
          "wraparound 512ms >= 500ms expired");
    Check(CandidateBlockedByMinLock(pol, st, 2002, 0xFFFFFF64u), "TargetMath/C35",
          "wraparound 100ms < 200ms holds min-lock");
    Check(!CandidateBlockedByMinLock(pol, st, 2002, 0x00000010u), "TargetMath/C35",
          "wraparound 272ms >= 200ms releases min-lock");

    // NaN policies & hysteresis monotonicity
    TargetLockPolicy nanPol{};
    nanPol.minLockMs = kNan;
    nanPol.maxLockMs = kNan;
    nanPol.retargetHysteresis = kNan;
    Check(!TargetLockExpired(st, nanPol, 0x00001000u), "TargetMath/C25", "NaN maxLockMs never expires");
    Check(!CandidateBlockedByMinLock(nanPol, st, 2002, 0xFFFFFF01u), "TargetMath/C25", "NaN minLockMs never blocks");
    const float hNan = ApplyRetargetHysteresis(10.0f, nanPol, st, 2002);
    Check(std::isfinite(hNan) && std::fabs(hNan - 10.0f) < 1e-5f,
          "TargetMath/C25", "NaN hysteresis falls back to 1.0x");
    const float hSelf = ApplyRetargetHysteresis(10.0f, pol, st, st.entityKey);
    const float hOther = ApplyRetargetHysteresis(10.0f, pol, st, 2002);
    Check(hSelf == 10.0f && hOther > hSelf, "TargetMath/C25",
          "retarget hysteresis penalizes other candidates strictly");
}

} // namespace

int main() {
    Prop_OutputScheduler_ConcurrencyAndOwnership();
    Prop_Quantization_ResidualConservationAndFiniteBounds();
    Prop_Extrapolation_Sub4msTeleportAndDisplacementBounds();
    Prop_AimControl_FireGates_Reaper_AntiAfk_Melee();
    Prop_LayoutProbe_AxisAlignedCameraAcceptance();
    Prop_EntityRosterPolicy_And_FFA8_SameTeamAs();
    Prop_RayDecision_And_TargetVisibility_Invariants();
    Prop_TargetHitWindow_AngleAndStaticRayGuard();
    Prop_TacticalEngines_Airborne_PeekHold_Takeover_Telemetry();
    Prop_HeroProfileSwitch_Debouncer();
    Prop_MakcuProtocol_And_DeviceRecovery();
    Prop_IncrementalSlotDiff_DmaAdmission_Barriers_Offsets();
    Prop_Extrapolation_120To250msTeleportAndBounds();
    Prop_OutputScheduler_ResidualManualRetry();
    Prop_Diagnostics_ConcurrentSnapshotNoUnderflow();
    Prop_TargetMath_LockPolicy_And_Hysteresis();

    std::printf("V3SystemInvariantsPropertySelfTest: trials=%llu failures=%d\n",
                static_cast<unsigned long long>(g_trials), g_failures);
    return g_failures == 0 ? 0 : 1;
}
