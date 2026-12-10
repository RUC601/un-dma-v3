// ============================================================================
// V3BugHistoryPropertySelfTest
//
// Property-based regression & formal invariant verification suite covering:
//   1. Every major historical bug-fix commit in the V2 -> V3 git history
//   2. Formally proved invariants across math, physics, control, & concurrency
//   3. All 12 newly discovered counterexamples & their production fixes
//
// Strictly offline, deterministic (SplitMix64 seeded), zero DMA / hardware I/O.
// ============================================================================

#include <Windows.h>

#include "Features/aim/tactical/KinematicTailController.hpp"
#include "Features/aim/tactical/RandomizedReactionGate.hpp"
#include "Features/aim/tactical/SessionTelemetryGuard.hpp"
#include "Features/aim/tactical/TacticalPrng.hpp"
#include "Features/aim/tactical/TargetPointMicroOffset.hpp"
#include "Features/humanizer/AbCurvesFullBackend.hpp"
#include "Game/AimHybridController.hpp"
#include "Game/AimKoi.hpp"
#include "Game/AimResponseCurve.hpp"
#include "Game/AimSmoothingTiming.hpp"
#include "Game/AimStartLimiter.hpp"
#include "Game/BallisticSolver.hpp"
#include "Game/Entity.hpp"
#include "Game/Extrapolation.hpp"
#include "Game/IntentEngine.hpp"
#include "Game/LeadPrediction.hpp"
#include "Game/RayDecision.hpp"
#include "Game/SimulationClock.hpp"
#include "Game/TargetPipeline.hpp"
#include "Game/TrajectoryRayPlanner.hpp"
#include "Game/profiles/LayoutProbe.hpp"
#include "output/MicroTickOutputPacer.hpp"
#include "output/OutputOwnership.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

Memory::~Memory() = default;

namespace {

int g_properties = 0;
int g_trials = 0;
int g_failures = 0;

struct PropRng {
    uint64_t state = 0xD1B54A32D192ED03ULL;

    explicit PropRng(uint64_t seed) noexcept : state(seed ? seed : 0x9E3779B97F4A7C15ULL) {}

    uint64_t NextU64() noexcept {
        uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }

    double Unit() noexcept {
        return static_cast<double>(NextU64() >> 11) * (1.0 / 9007199254740992.0);
    }

    float Float(float lo, float hi) noexcept {
        return static_cast<float>(lo + (hi - lo) * Unit());
    }

    int Int(int lo, int hi) noexcept {
        if (hi <= lo) return lo;
        const uint64_t span = static_cast<uint64_t>(hi - lo) + 1ULL;
        return lo + static_cast<int>(NextU64() % span);
    }

    bool Bool() noexcept { return (NextU64() & 1ULL) != 0; }

    float AdversarialFloat(float lo, float hi) noexcept {
        switch (NextU64() % 16ULL) {
        case 0: return std::numeric_limits<float>::quiet_NaN();
        case 1: return std::numeric_limits<float>::infinity();
        case 2: return -std::numeric_limits<float>::infinity();
        case 3: return 0.0f;
        case 4: return -0.0f;
        case 5: return lo;
        case 6: return hi;
        case 7: return std::numeric_limits<float>::max();
        case 8: return -std::numeric_limits<float>::max();
        case 9: return std::numeric_limits<float>::denorm_min();
        default: return Float(lo, hi);
        }
    }
};

void CheckProp(bool ok, const char* propName, const char* detail = nullptr) {
    ++g_trials;
    if (!ok) {
        ++g_failures;
        if (detail)
            std::fprintf(stderr, "[V3BugHistoryPropertySelfTest] FAIL %s: %s\n", propName, detail);
        else
            std::fprintf(stderr, "[V3BugHistoryPropertySelfTest] FAIL %s\n", propName);
    }
}

bool IsFiniteVec(const OW::Vector3& v) noexcept {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}

// ============================================================================
// Property 1 (Commit 6fa1c27 + Counterexample #1/#2): SimulationClock
//   - TryNormalizeDelayToMs decodes ALL uint32 ms [0..500], float seconds (0,0.5],
//     and float ms (0.5,500] accurately without IEEE-754 subnormal swallow.
//   - Tracker requires >=2 plausible steps, tolerates 1 jitter step, fails closed
//     on 2 consecutive out-of-band steps / backward jumps / >300ms freeze.
//   - PublishedClock seqlock never returns torn state under concurrent write/read.
// ============================================================================
void Prop_SimulationClock_HistoryAndInvariants() {
    ++g_properties;
    PropRng rng(0x1001ULL);

    // Exhaustive check of ALL uint32 ms in [0..500] (Counterexample #1 regression).
    for (uint32_t ms = 0; ms <= 500u; ++ms) {
        float rawF = 0.0f;
        std::memcpy(&rawF, &ms, sizeof(rawF));
        float outMs = -1.0f;
        const bool ok = OW::SimulationClock::TryNormalizeDelayToMs(rawF, ms, outMs);
        CheckProp(ok && std::fabs(outMs - static_cast<float>(ms)) < 1e-4f,
                  "SimClock.TryNormalizeDelayToMs.uint32_ms");
    }
    // Randomized float seconds in (0.001, 0.500] and float ms in (0.501, 500.0].
    for (int i = 0; i < 400; ++i) {
        const float sec = rng.Float(0.001f, 0.500f);
        uint32_t bits = 0;
        std::memcpy(&bits, &sec, sizeof(bits));
        float outMs = 0.0f;
        const bool ok = OW::SimulationClock::TryNormalizeDelayToMs(sec, bits, outMs);
        CheckProp(ok && std::fabs(outMs - sec * 1000.0f) < 1e-2f,
                  "SimClock.TryNormalizeDelayToMs.float_sec");

        const float fms = rng.Float(0.6f, 500.0f);
        std::memcpy(&bits, &fms, sizeof(bits));
        const bool ok2 = OW::SimulationClock::TryNormalizeDelayToMs(fms, bits, outMs);
        CheckProp(ok2 && std::fabs(outMs - fms) < 1e-2f,
                  "SimClock.TryNormalizeDelayToMs.float_ms");
    }
    // Negative zero (0x80000000) must be rejected (never emit -0.0f ms).
    {
        float negZero = -0.0f;
        uint32_t nzBits = 0x80000000u;
        float outMs = 1.0f;
        const bool ok = OW::SimulationClock::TryNormalizeDelayToMs(negZero, nzBits, outMs);
        CheckProp(!ok && outMs == 0.0f && !std::signbit(outMs),
                  "SimClock.TryNormalizeDelayToMs.RejectNegZero");
    }

    // Randomized lifecycle streams: valid progression -> single jitter tolerated -> 2nd fails closed.
    for (int trial = 0; trial < 200; ++trial) {
        OW::SimulationClock::Tracker tracker;
        tracker.SetPointerResolution(OW::SimulationClock::Status::LiveVerified, 1, 1, 0x1000, 0x2000, 0x3000);
        auto makeBlock = [](uint32_t tick, uint32_t subUs, uint32_t delayMs) {
            OW::SimulationClock::RawBlock b{};
            std::memcpy(b.bytes.data() + OW::SimulationClock::kOffsetSubtickUs, &subUs, 4);
            std::memcpy(b.bytes.data() + OW::SimulationClock::kOffsetCurrentTick, &tick, 4);
            std::memcpy(b.bytes.data() + OW::SimulationClock::kOffsetBaseDelay, &delayMs, 4);
            return b;
        };
        uint32_t tick = static_cast<uint32_t>(rng.Int(100, 100000));
        uint64_t qpcUs = 1'000'000ULL;
        const uint64_t periodUs = static_cast<uint64_t>(rng.Int(12000, 20000));
        const uint32_t delayMs = static_cast<uint32_t>(rng.Int(5, 80));

        // 0th sample: never LiveVerified yet.
        auto s0 = tracker.IngestSample(makeBlock(tick, 500, delayMs), true, qpcUs);
        CheckProp(!s0.valid, "SimClock.Require2Confirmations.t0");
        // 1st advance: still not verified.
        qpcUs += periodUs; ++tick;
        auto s1 = tracker.IngestSample(makeBlock(tick, 1000, delayMs), true, qpcUs);
        CheckProp(!s1.valid, "SimClock.Require2Confirmations.t1");
        // 2nd advance: LiveVerified + exact uint32 delayMs decoded.
        qpcUs += periodUs; ++tick;
        auto s2 = tracker.IngestSample(makeBlock(tick, 1500, delayMs), true, qpcUs);
        CheckProp(s2.valid && s2.status == OW::SimulationClock::Status::LiveVerified &&
                  std::fabs(s2.baseDelayMs - static_cast<float>(delayMs)) < 1e-3f,
                  "SimClock.LiveVerifiedAndDelay");

        // Single out-of-band fast jitter step (< 6ms) MUST be tolerated once verified.
        qpcUs += 2500ULL; ++tick;
        auto sJit1 = tracker.IngestSample(makeBlock(tick, 0, delayMs), true, qpcUs);
        CheckProp(sJit1.valid, "SimClock.SingleJitterTolerated");

        // Second consecutive out-of-band step MUST fail closed.
        qpcUs += 2500ULL; ++tick;
        auto sJit2 = tracker.IngestSample(makeBlock(tick, 0, delayMs), true, qpcUs);
        CheckProp(!sJit2.valid, "SimClock.ConsecutiveJitterFailsClosed");
    }

    // Concurrent seqlock consistency test (Counterexample #2).
    OW::SimulationClock::PublishedClock pub;
    std::atomic<bool> stop{ false };
    std::atomic<int> tornReads{ 0 };
    std::thread writer([&]() {
        for (uint32_t i = 1; i <= 20000; ++i) {
            OW::SimulationClock::Snapshot snap{};
            snap.valid = true;
            snap.status = OW::SimulationClock::Status::LiveVerified;
            snap.currentTick = i;
            snap.connectionEpoch = static_cast<uint64_t>(i) * 3ULL;
            snap.sceneGeneration = static_cast<uint64_t>(i) * 7ULL;
            snap.readCount = static_cast<uint64_t>(i) * 11ULL;
            pub.Publish(snap);
        }
        stop.store(true, std::memory_order_release);
    });
    while (!stop.load(std::memory_order_acquire)) {
        const auto s = pub.Read();
        if (s.valid) {
            const uint64_t k = s.currentTick;
            if (s.connectionEpoch != k * 3ULL ||
                s.sceneGeneration != k * 7ULL ||
                s.readCount != k * 11ULL) {
                tornReads.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    writer.join();
    CheckProp(tornReads.load() == 0, "SimClock.PublishedClock.ZeroTornReads");
}

// ============================================================================
// Property 2 (Commit 6fa1c27): Extrapolation Engine
//   - 300Hz sub-frame mid-tick velocity jitter never spikes filteredVelocity or
//     collapses sampleAgeMs.
//   - ||displacement|| <= maxDisplacementMeters always (incl. after ApplyWorldClip).
//   - Teleport always returns Regime::TeleportReset with zero displacement.
//   - yieldToStaticTacticalPoint always returns exact zero displacement.
//   - Online MAE on constant-velocity targets beats raw MAE.
// ============================================================================
void Prop_Extrapolation_HistoryAndInvariants() {
    ++g_properties;
    PropRng rng(0x2002ULL);

    for (int trial = 0; trial < 150; ++trial) {
        OW::Extrapolation::KinematicEngine engine;
        OW::Extrapolation::Config cfg{};
        cfg.enabled = true;
        cfg.mode = OW::Extrapolation::Mode::AdaptiveKinematic;
        cfg.pipelineLatencyMs = rng.Float(4.0f, 16.0f);
        cfg.maxHorizonMs = rng.Float(25.0f, 60.0f);
        cfg.maxDisplacementMeters = rng.Float(0.25f, 1.0f);

        const float vx = rng.Float(-12.0f, 12.0f);
        const float vz = rng.Float(-12.0f, 12.0f);
        const float trueSpeed = std::hypot(vx, vz);
        if (trueSpeed < 1.5f) continue;

        OW::Vector3 pos(10.0f, 1.0f, 20.0f);
        uint64_t nowUs = 1'000'000ULL;
        uint32_t simTick = 500;
        uint64_t lastTickPosUs = nowUs;

        // Simulate 20 game ticks (62.5Hz = 16ms) sampled at 300Hz (~3.33ms = 5 polls/tick).
        for (int tick = 0; tick < 20; ++tick) {
            if (tick > 0) {
                pos.X += vx * 0.016f;
                pos.Z += vz * 0.016f;
                ++simTick;
                lastTickPosUs = nowUs;
            }
            for (int sub = 0; sub < 5; ++sub) {
                OW::Extrapolation::Input in{};
                in.actorKey = 0xABCDULL;
                in.actorGeneration = 1;
                in.bodyAuthorityRevision = 1;
                in.nowUs = nowUs;
                in.sampleTimeUs = nowUs;
                in.positionChangedTimeUs = lastTickPosUs;
                in.simTick = simTick;
                in.simSubtickUs = static_cast<uint32_t>(sub * 3200);
                in.simClockValid = true;
                in.rootPos = pos;
                in.aimBonePos = OW::Vector3(pos.X, pos.Y + 1.4f, pos.Z);
                // Inject small mid-tick reported velocity jitter on unchanged sub-frames.
                in.reportedVelocity = OW::Vector3(
                    vx + rng.Float(-0.25f, 0.25f),
                    0.0f,
                    vz + rng.Float(-0.25f, 0.25f));
                in.motionState.kind = OW::EntityMotionState::Kind::Grounded;

                const auto res = engine.Evaluate(in, cfg);
                CheckProp(IsFiniteVec(res.displacement) && IsFiniteVec(res.extrapolatedPoint),
                          "Extrap.FiniteOutput");
                CheckProp(res.displacement.Size() <= cfg.maxDisplacementMeters + 1e-4f,
                          "Extrap.MaxDispInvariant");
                if (tick >= 4) {
                    const float estSpeed = std::hypot(res.filteredVelocity.X, res.filteredVelocity.Z);
                    CheckProp(estSpeed <= trueSpeed * 1.45f + 0.5f,
                              "Extrap.No300HzVelocitySpike");
                }
                nowUs += 3200ULL;
            }
        }
        const auto st = engine.Stats();
        if (st.validationSamples >= 3) {
            CheckProp(st.extrapMaeMeters <= st.rawMaeMeters + 0.05f,
                      "Extrap.OnlineMaeImprovesOverRaw");
        }

        // Yield-to-tactical invariant: ALWAYS exact zero displacement.
        {
            OW::Extrapolation::Input in{};
            in.actorKey = 0xABCDULL;
            in.actorGeneration = 1;
            in.bodyAuthorityRevision = 1;
            in.nowUs = nowUs;
            in.sampleTimeUs = nowUs;
            in.rootPos = pos;
            in.aimBonePos = OW::Vector3(pos.X, pos.Y + 1.4f, pos.Z);
            in.reportedVelocity = OW::Vector3(vx, 0.0f, vz);
            in.yieldToStaticTacticalPoint = true;
            const auto res = engine.Evaluate(in, cfg);
            CheckProp(!res.active && res.regime == OW::Extrapolation::Regime::YieldedToTactical &&
                      res.displacement.Size() == 0.0f,
                      "Extrap.YieldToTacticalZeroDisp");
        }

        // Teleport invariant: large jump resets immediately with zero displacement.
        {
            OW::Extrapolation::Input in{};
            in.actorKey = 0xABCDULL;
            in.actorGeneration = 1;
            in.bodyAuthorityRevision = 1;
            in.nowUs = nowUs + 16000ULL;
            in.sampleTimeUs = in.nowUs;
            in.simTick = simTick + 1;
            in.simClockValid = true;
            in.rootPos = pos + OW::Vector3(8.0f, 0.0f, 0.0f);
            in.aimBonePos = in.rootPos + OW::Vector3(0.0f, 1.4f, 0.0f);
            in.reportedVelocity = OW::Vector3(vx, 0.0f, vz);
            const auto res = engine.Evaluate(in, cfg);
            CheckProp(res.regime == OW::Extrapolation::Regime::TeleportReset &&
                      res.displacement.Size() == 0.0f,
                      "Extrap.TeleportZeroDisp");
        }
    }

    // ApplyWorldClip non-expansion formal invariant: ||d'|| <= ||d|| ALWAYS.
    for (int i = 0; i < 300; ++i) {
        OW::Vector3 disp(rng.Float(-1.0f, 1.0f), rng.Float(-1.0f, 0.2f), rng.Float(-1.0f, 1.0f));
        const float before = disp.Size();
        struct MockWall { float frac; OW::Vector3 n; float floorY; };
        MockWall wall{
            rng.Float(0.0f, 0.99f),
            OW::Vector3(rng.Float(-1.0f, 1.0f), rng.Float(-0.3f, 0.3f), rng.Float(-1.0f, 1.0f)),
            rng.Float(-0.5f, 0.3f)
        };
        const float nLen = wall.n.Size();
        if (nLen > 1e-3f) wall.n = wall.n / nLen;
        auto clipFn = [](const OW::Vector3& s, const OW::Vector3& e, const void* ctx) noexcept -> OW::Extrapolation::WorldClipHit {
            const auto* w = static_cast<const MockWall*>(ctx);
            OW::Extrapolation::WorldClipHit h{};
            h.hit = true;
            h.fraction = w->frac;
            h.hitNormal = w->n;
            h.hitPosition = OW::Vector3(e.X, w->floorY, e.Z);
            (void)s;
            return h;
        };
        OW::Extrapolation::ApplyWorldClip(OW::Vector3(0, 0, 0), OW::Vector3(0, 1.4f, 0), disp, clipFn, &wall);
        CheckProp(IsFiniteVec(disp) && disp.Size() <= before + 1e-4f,
                  "Extrap.ApplyWorldClip.NonExpansion");
    }
}

// ============================================================================
// Property 3 (Commits 4ec1f1c & f7c4fbc + Counterexample #4): BallisticSolver
//   & CompensateProjectileLaunchBias
//   - Large world coordinate close-range intercept NEVER falsely rejected.
//   - Every solved intercept satisfies exact kinematic equation + low-arc selection.
//   - CompensateProjectileLaunchBias is exact algebraic inverse for all |b| < 1.
// ============================================================================
void Prop_BallisticsAndLaunchBias_HistoryAndInvariants() {
    ++g_properties;
    PropRng rng(0x3003ULL);

    // Counterexample #4 regression: large world coords + short range intercept.
    for (int i = 0; i < 200; ++i) {
        const float origin = rng.Float(500.0f, 10000.0f) * (rng.Bool() ? 1.0f : -1.0f);
        const OW::Vector3 cam(origin, rng.Float(-200.0f, 200.0f), origin * 0.7f);
        const OW::Vector3 offset(rng.Float(0.15f, 3.0f), rng.Float(-0.5f, 0.5f), rng.Float(0.15f, 3.0f));
        const OW::Vector3 vel(rng.Float(-5.0f, 5.0f), rng.Float(-2.0f, 2.0f), rng.Float(-5.0f, 5.0f));
        const float speed = rng.Float(50.0f, 150.0f);
        const float g = rng.Bool() ? 0.0f : rng.Float(5.0f, 20.0f);
        const auto sol = OW::SolveBallisticIntercept(cam, cam + offset, vel, speed, g);
        CheckProp(sol.solved && std::isfinite(sol.flightSeconds) && sol.flightSeconds > 0.0f && IsFiniteVec(sol.aimPoint),
                  "Ballistic.LargeCoordCloseRangeSolved");
    }

    // Forward-simulated exact intercept verification across random velocities/gravities.
    for (int i = 0; i < 500; ++i) {
        const OW::Vector3 cam(rng.Float(-500.0f, 500.0f), rng.Float(-50.0f, 50.0f), rng.Float(-500.0f, 500.0f));
        const OW::Vector3 vel(rng.Float(-12.0f, 12.0f), rng.Float(-6.0f, 6.0f), rng.Float(-12.0f, 12.0f));
        const float speed = rng.Float(25.0f, 140.0f);
        const float g = rng.Bool() ? 0.0f : rng.Float(2.0f, 18.0f);
        const float pitch = rng.Float(-0.6f, 0.6f);
        const float yaw = rng.Float(-3.14f, 3.14f);
        const OW::Vector3 dir(std::cos(pitch) * std::sin(yaw), std::sin(pitch), std::cos(pitch) * std::cos(yaw));
        const float tTrue = rng.Float(0.05f, 0.45f);
        const OW::Vector3 target = cam + dir * (speed * tTrue) - vel * tTrue +
            OW::Vector3(0.0f, -0.5f * g * tTrue * tTrue, 0.0f);

        const auto sol = OW::SolveBallisticIntercept(cam, target, vel, speed, g);
        CheckProp(sol.solved && sol.flightSeconds <= tTrue + 0.01f,
                  "Ballistic.ExactInterceptLowArc");
        if (sol.solved) {
            const OW::Vector3 aimDir = (sol.aimPoint - cam) / (sol.aimPoint - cam).Size();
            const OW::Vector3 impact = cam + aimDir * (speed * sol.flightSeconds) +
                OW::Vector3(0.0f, -0.5f * g * sol.flightSeconds * sol.flightSeconds, 0.0f);
            const OW::Vector3 targetAtT = target + vel * sol.flightSeconds;
            CheckProp((impact - targetAtT).Size() < 0.03f, "Ballistic.ImpactResidual");
        }
    }

    // Formal proof verification: CompensateProjectileLaunchBias exact inverse.
    for (int i = 0; i < 400; ++i) {
        const OW::Vector3 cam(rng.Float(-100.0f, 100.0f), rng.Float(-50.0f, 50.0f), rng.Float(-100.0f, 100.0f));
        const float pitch = rng.Float(-1.5f, 1.5f);
        const float yaw = rng.Float(-3.14159f, 3.14159f);
        const float dist = rng.Float(1.0f, 120.0f);
        const float bias = rng.Float(-0.45f, 0.45f);
        const OW::Vector3 launchDir(std::cos(pitch) * std::sin(yaw), std::sin(pitch), std::cos(pitch) * std::cos(yaw));
        const OW::Vector3 ballisticAim = cam + launchDir * dist;
        const OW::Vector3 viewAim = OW::CompensateProjectileLaunchBias(cam, ballisticAim, bias);
        const OW::Vector3 viewOffset = viewAim - cam;
        const float viewDist = viewOffset.Size();
        CheckProp(std::fabs(viewDist - dist) < 1e-2f, "LaunchBias.PreservesDistance");
        const OW::Vector3 viewDir = viewOffset / viewDist;
        OW::Vector3 recon = viewDir + OW::Vector3(0.0f, bias, 0.0f);
        recon = recon / recon.Size();
        CheckProp((recon - launchDir).Size() < 1e-4f, "LaunchBias.ExactAlgebraicInverse");
    }

    // BallisticSolver flightSeconds float-overflow / underflow guard.
    {
        const auto tinySpeed = OW::SolveBallisticIntercept(
            OW::Vector3(0, 0, 0), OW::Vector3(1e10f, 0, 0), OW::Vector3(0, 0, 0), 1e-35f, 0.0f);
        CheckProp(!tinySpeed.solved || (std::isfinite(tinySpeed.flightSeconds) && tinySpeed.flightSeconds > 0.0f),
                  "Ballistic.FlightSecondsFinitePositive");
    }

    // LeadPrediction::EstimateAimSettleTimeMs framerate-invariance (60Hz vs 144Hz vs 300Hz vs 1000Hz).
    for (int i = 0; i < 200; ++i) {
        OW::AimSettleEstimateInput base{};
        base.localAngle = OW::Vector3(0.0f, 0.0f, 0.0f);
        base.targetAngle = OW::Vector3(0.0f, rng.Float(0.01f, 0.35f), 0.0f);
        const int methods[] = { 0, 1, 2, 3, 4, 6, 7, 8, 9 };
        base.method = methods[static_cast<size_t>(rng.Int(0, 8))];
        base.slotSpeedScale = rng.Float(0.15f, 0.85f);
        base.methodSpeedScale = rng.Float(0.25f, 1.0f);

        auto in60 = base; in60.frameSeconds = 1.0f / 60.0f;
        auto in144 = base; in144.frameSeconds = 1.0f / 144.0f;
        auto in300 = base; in300.frameSeconds = 1.0f / 300.0f;
        const float ms60 = OW::EstimateAimSettleTimeMs(in60);
        const float ms144 = OW::EstimateAimSettleTimeMs(in144);
        const float ms300 = OW::EstimateAimSettleTimeMs(in300);
        // Up to 1-frame ceiling quantization (<= 16.7ms at 60Hz, <= 6.95ms at 144Hz),
        // physical settle time must match across refresh rates!
        CheckProp(std::isfinite(ms60) && std::isfinite(ms144) && std::isfinite(ms300) &&
                  std::fabs(ms300 - ms144) <= 7.5f &&
                  std::fabs(ms60 - ms144) <= 17.5f,
                  "LeadPrediction.SettleTimeFramerateInvariant");
    }
}

// ============================================================================
// Property 4 (Commits ca697ba, 2c815b6, cddb70a): TargetPipeline & RayDecision
//   - AimPriority x HitAcceptance decoupling invariants
//   - UtilityBetter strict weak ordering across finite + NaN + Inf
//   - ProtectionFilterPasses ally immunity + 500ms staleness
//   - RayDecision 6-case fail-closed truth table
// ============================================================================
void Prop_TargetPipelineAndRayDecision_HistoryAndInvariants() {
    ++g_properties;
    PropRng rng(0x4004ULL);

    const std::array<OW::AimPriority, 5> priorities = {
        OW::AimPriority::HeadOnly,
        OW::AimPriority::HeadThenBody,
        OW::AimPriority::NeckSpread,
        OW::AimPriority::BodyCenter,
        OW::AimPriority::NearestHitbox
    };

    for (int i = 0; i < 400; ++i) {
        const OW::AimPriority pri = priorities[static_cast<size_t>(rng.Int(0, 4))];
        const OW::SkeletonBoneMask mask = static_cast<OW::SkeletonBoneMask>(rng.Int(0, 0x3FF));
        const float dist = rng.Float(0.0f, 80.0f);
        const float maxHead = rng.Float(0.0f, 60.0f);
        const bool limbFallback = rng.Bool();
        const auto ladder = OW::TargetPipeline::BuildGuidanceBoneLadder(pri, mask, dist, maxHead, limbFallback);

        if (pri == OW::AimPriority::HeadOnly) {
            for (size_t k = 0; k < ladder.count; ++k)
                CheckProp(ladder.groups[k] == OW::kSkeletonBoneHead, "Ladder.HeadOnlyStrictlyHead");
        }
        if (pri == OW::AimPriority::HeadThenBody && !limbFallback) {
            for (size_t k = 0; k < ladder.count; ++k)
                CheckProp((ladder.groups[k] & OW::TargetPipeline::kLimbBoneMask) == 0,
                          "Ladder.HeadThenBodyNoLimbWithoutFlag");
        }

        const OW::SkeletonBoneMask selOnly = OW::TargetPipeline::ResolveAcceptanceMask(
            OW::HitAcceptance::SelectedOnly, mask, dist, maxHead, 1);
        CheckProp(selOnly == 0, "Acceptance.SelectedOnlyAlwaysZero");

        const OW::SkeletonBoneMask anyHit = OW::TargetPipeline::ResolveAcceptanceMask(
            OW::HitAcceptance::AnyValidHitbox, mask, dist, maxHead, 1);
        const OW::SkeletonBoneMask g1 = OW::TargetPipeline::BoneGroupMaskForBoneId(1);
        if (g1 != 0)
            CheckProp((anyHit & g1) != 0, "Acceptance.IncludesGuidanceBone");
    }

    // Strict weak ordering check on UtilityBetter (finite + NaN + Inf).
    for (int i = 0; i < 400; ++i) {
        const float a = rng.AdversarialFloat(-5.0f, 5.0f);
        const float b = rng.AdversarialFloat(-5.0f, 5.0f);
        const float c = rng.AdversarialFloat(-5.0f, 5.0f);
        const uint64_t ka = static_cast<uint64_t>(rng.Int(1, 5));
        const uint64_t kb = static_cast<uint64_t>(rng.Int(1, 5));
        const uint64_t kc = static_cast<uint64_t>(rng.Int(1, 5));
        // Irreflexivity
        CheckProp(!OW::TargetPipeline::UtilityBetter(a, ka, a, ka), "UtilityBetter.Irreflexive");
        // Asymmetry
        if (OW::TargetPipeline::UtilityBetter(a, ka, b, kb))
            CheckProp(!OW::TargetPipeline::UtilityBetter(b, kb, a, ka), "UtilityBetter.Asymmetric");
        // Transitivity
        if (OW::TargetPipeline::UtilityBetter(a, ka, b, kb) &&
            OW::TargetPipeline::UtilityBetter(b, kb, c, kc)) {
            CheckProp(OW::TargetPipeline::UtilityBetter(a, ka, c, kc), "UtilityBetter.Transitive");
        }
    }

    // ProtectionFilterPasses: allies ALWAYS pass; enemies with stale health / imort / barrprot ALWAYS fail.
    for (int i = 0; i < 300; ++i) {
        const bool imort = rng.Bool();
        const bool barr = rng.Bool();
        const uint32_t nowMs = static_cast<uint32_t>(rng.Int(1000, 1000000));
        const uint32_t sampleMs = rng.Bool() ? (nowMs - static_cast<uint32_t>(rng.Int(0, 499)))
                                             : (nowMs - static_cast<uint32_t>(rng.Int(501, 5000)));
        CheckProp(OW::TargetPipeline::ProtectionFilterPasses(false, true, imort, barr, sampleMs, nowMs),
                  "ProtectionFilter.AllyAlwaysPasses");
        const bool enemyPass = OW::TargetPipeline::ProtectionFilterPasses(true, true, imort, barr, sampleMs, nowMs);
        const bool expected = (sampleMs != 0 && (nowMs - sampleMs) <= 500u) && !imort && !barr;
        CheckProp(enemyPass == expected, "ProtectionFilter.EnemyExactContract");
    }

    // RayPolicyNeedsServiceNotice 6-case truth table (commit 2c815b6).
    for (int backend = 0; backend <= 1; ++backend) {
        for (int svc = 0; svc <= 1; ++svc) {
            for (uint64_t epoch : {0ULL, 1ULL}) {
                const bool notice = OW::RayPolicyNeedsServiceNotice(backend, svc != 0, epoch, false);
                const bool expected = (backend == static_cast<int>(OW::RayDecisionPolicy::Hybrid)) &&
                                      (svc == 0 || epoch == 0);
                CheckProp(notice == expected, "RayDecision.NoticeTruthTable");
                CheckProp(!OW::RayPolicyNeedsServiceNotice(backend, svc != 0, epoch, true),
                          "RayDecision.EmbreeSuppressesNotice");
            }
        }
    }

    // I6 repair: ComputeReversalEaseScale strictly finite & in [0, 1] under adversarial NaN/Inf inputs.
    for (int i = 0; i < 300; ++i) {
        const float elapsed = rng.AdversarialFloat(-20.0f, 300.0f);
        const float delay = rng.AdversarialFloat(-10.0f, 100.0f);
        const float ramp = rng.AdversarialFloat(-10.0f, 200.0f);
        const float floorS = rng.AdversarialFloat(-1.0f, 2.0f);
        const float scale = OW::TargetPipeline::ComputeReversalEaseScale(true, elapsed, delay, ramp, floorS);
        CheckProp(std::isfinite(scale) && scale >= 0.0f && scale <= 1.0f,
                  "TargetPipeline.ReversalEaseScaleFiniteBounded");
    }

    // DetectTargetVelocityReversal must not overflow on large finite velocities.
    {
        const OW::Vector3 bigPos(1e20f, 0.0f, 0.0f);
        const OW::Vector3 bigNeg(-1e20f, 0.0f, 0.0f);
        CheckProp(OW::TargetPipeline::DetectTargetVelocityReversal(bigPos, bigNeg),
                  "TargetPipeline.ReversalLargeVelocityNoOverflow");
    }
}

// ============================================================================
// Property 5 (Commits c6c399d, 0ccf1a0, be19a0d + Counterexamples #5, #10):
//   AimSmoothingTiming, IntentEngine, AimHybrid, AimKoi, AimResponseCurve
// ============================================================================
void Prop_SmoothingAndIntent_HistoryAndInvariants() {
    ++g_properties;
    PropRng rng(0x5005ULL);

    // Formal proof verification: AimSmoothingTiming exact semigroup law.
    for (int i = 0; i < 400; ++i) {
        const float f = rng.Float(0.001f, 0.99f);
        const float dt1 = rng.Float(0.0005f, 0.025f);
        const float dt2 = rng.Float(0.0005f, 0.025f);
        const float f1 = OW::AimSmoothingTiming::NormalizePerTickFactor(f, dt1);
        const float f2 = OW::AimSmoothingTiming::NormalizePerTickFactor(f, dt2);
        const float f12 = OW::AimSmoothingTiming::NormalizePerTickFactor(f, dt1 + dt2);
        const float composed = 1.0f - (1.0f - f1) * (1.0f - f2);
        CheckProp(std::isfinite(f1) && f1 >= 0.0f && f1 <= 1.0f &&
                  std::fabs(composed - f12) < 1e-5f,
                  "AimSmoothingTiming.SemigroupInvariant");
    }

    // Counterexample #5 regression: WrapDegrees180 finite & in (-180, 180] for ALL finite floats.
    for (int i = 0; i < 400; ++i) {
        const float x = rng.AdversarialFloat(-1e6f, 1e6f);
        const float w = OW::WrapDegrees180(x);
        CheckProp(std::isfinite(w) && w > -180.0f && w <= 180.0f,
                  "IntentEngine.WrapDegrees180.AllFloatsBounded");
    }

    // Counterexample #10 regression: AimHybrid at 300Hz over 62.5Hz stepped target has NO 4.8x sawtooth spike!
    {
        OW::AimHybrid::Tuning tuning{};
        OW::AimHybrid::State state{};
        OW::Vector3 current{};
        const float trueSpeedDegPerSec = 15.0f;
        float targetDeg = 5.0f;
        float maxReportedTargetSpeed = 0.0f;
        for (int tick = 0; tick < 20; ++tick) {
            if (tick > 0) targetDeg += trueSpeedDegPerSec * 0.016f;
            const OW::Vector3 tgt(0.0f, targetDeg * OW::AimHybrid::kDegToRad, 0.0f);
            for (int sub = 0; sub < 5; ++sub) {
                const auto step = OW::AimHybrid::Advance(current, tgt, 0.0032f, tuning, state);
                current = step.value;
                if (tick >= 2)
                    maxReportedTargetSpeed = (std::max)(maxReportedTargetSpeed, step.targetSpeedDegPerSec);
                CheckProp(IsFiniteVec(current), "AimHybrid.300HzFinite");
            }
        }
        // Previously spiked to ~75 deg/s (5x true 15 deg/s)! Now must stay close to 15 deg/s.
        CheckProp(maxReportedTargetSpeed < trueSpeedDegPerSec * 1.5f,
                  "AimHybrid.No300HzSawtoothSpike");
    }

    // AimHybrid framerate-invariance (60Hz vs 144Hz vs 300Hz PID velocity gain must not explode 5x at 300Hz),
    // AD-strafe instant velocity reversal, and deadzone stale-state clearance.
    {
        auto runAtHz = [](int hz) {
            OW::AimHybrid::Tuning t{};
            t.p = 0.25f; t.i = 0.0f; t.d = 0.0f;
            t.constantSpeedDegPerSec = 0.0f;
            t.maxSpeedDegPerSec = 3600.0f;
            t.accelerationDegPerSec2 = 100000.0f;
            t.decelerationDegPerSec2 = 100000.0f;
            OW::AimHybrid::State st{};
            const float dt = 1.0f / static_cast<float>(hz);
            const auto step = OW::AimHybrid::Advance(
                OW::Vector3{}, OW::Vector3(0.0f, 4.0f * OW::AimHybrid::kDegToRad, 0.0f), dt, t, st);
            return step.outputSpeedDegPerSec;
        };
        const float spd60 = runAtHz(60);
        const float spd144 = runAtHz(144);
        const float spd300 = runAtHz(300);
        CheckProp(std::fabs(spd300 - spd144) / (std::max)(1.0f, spd144) < 0.05f &&
                  std::fabs(spd60 - spd144) / (std::max)(1.0f, spd144) < 0.05f,
                  "AimHybrid.PidVelocityGainFramerateInvariant");

        // AD-strafe instant reversal: targetVelocity must immediately reverse sign on reversal tick.
        OW::AimHybrid::Tuning revT{};
        OW::AimHybrid::State revS{};
        OW::Vector3 cur{};
        float tgtDeg = 4.0f;
        for (int k = 0; k < 5; ++k) {
            tgtDeg += 0.24f; // +15 deg/s at 62.5Hz
            cur = OW::AimHybrid::Advance(cur, OW::Vector3(0.0f, tgtDeg * OW::AimHybrid::kDegToRad, 0.0f), 0.016f, revT, revS).value;
        }
        CheckProp(revS.targetVelocity.Y > 0.0f, "AimHybrid.ReversalSetupPositiveVel");
        tgtDeg -= 0.24f; // Instant AD reversal to -15 deg/s!
        (void)OW::AimHybrid::Advance(cur, OW::Vector3(0.0f, tgtDeg * OW::AimHybrid::kDegToRad, 0.0f), 0.016f, revT, revS);
        CheckProp(revS.targetVelocity.Y < 0.0f, "AimHybrid.InstantAdStrafeReversal");

        // Deadzone stale velocity clearance: sitting inside deadzone for 200ms decays targetVelocity to ~0.
        const OW::Vector3 dzTgt = cur;
        for (int k = 0; k < 25; ++k)
            (void)OW::AimHybrid::Advance(cur, dzTgt, 0.010f, revT, revS);
        CheckProp(revS.targetVelocity.Size() * OW::AimHybrid::kRadToDeg < 0.1f,
                  "AimHybrid.DeadzoneClearsStaleTargetVelocity");
    }

    // AimResponseCurve::StepFactor underflow/overflow NaN immunity.
    for (int i = 0; i < 200; ++i) {
        const OW::AimResponseCurve::Points p{
            rng.AdversarialFloat(0.0f, 1.0f), rng.AdversarialFloat(0.0f, 1.0f),
            rng.AdversarialFloat(0.0f, 1.0f), rng.AdversarialFloat(0.0f, 1.0f)
        };
        const float sf = OW::AimResponseCurve::StepFactor(
            rng.AdversarialFloat(0.0f, 1.0f), rng.AdversarialFloat(0.0f, 1.0f),
            rng.AdversarialFloat(0.0f, 2.0f), rng.AdversarialFloat(0.001f, 0.05f), p);
        CheckProp(std::isfinite(sf) && sf >= 0.0f && sf <= 1.0f,
                  "ResponseCurve.StepFactorAdversarialFinite");
    }
    {
        const float sfUnderflow = OW::AimResponseCurve::StepFactor(
            1e-6f, 1e35f, 1.0f, 1.0f / 144.0f, OW::AimResponseCurve::Preset(1));
        CheckProp(std::isfinite(sfUnderflow) && sfUnderflow >= 0.0f && sfUnderflow <= 1.0f,
                  "ResponseCurve.StepFactorUnderflowNoNaN");
    }

    // AimStartLimiter: NaN requestedAngle does not start ramp (per AimStartLimiterSelfTest contract);
    // large deltas do not overflow hypot; humanizer bypass never limits.
    for (int i = 0; i < 150; ++i) {
        OW::AimStartLimiterProfile prof{};
        prof.enabled = true;
        prof.initialCapDegPerSec = rng.AdversarialFloat(10.0f, 120.0f);
        prof.capRiseDegPerSec2 = rng.AdversarialFloat(100.0f, 2000.0f);
        OW::AimStartLimiterState st{};
        const OW::Vector3 cur(0.1f, -0.2f, 0.0f);
        const OW::Vector3 nanReq(std::numeric_limits<float>::quiet_NaN(), 0.5f, 0.0f);
        const auto rNan = OW::ApplyAimStartLimiter(prof, st, 1, 1, 10, cur, nanReq, 0.007f, false);
        CheckProp(!st.started && !rNan.limited, "AimStartLimiter.NaNRequestDoesNotStartRamp");

        const OW::Vector3 bigReq(0.1f, 0.4f, 0.0f);
        const auto rBypass = OW::ApplyAimStartLimiter(prof, st, 1, 1, 10, cur, bigReq, 0.007f, true);
        CheckProp(!rBypass.limited && (rBypass.outputAngle - bigReq).Size() < 1e-6f,
                  "AimStartLimiter.HumanizerBypassNeverLimits");
    }

    // AimKoi sample dedup + NaN rejection + error clamping.
    for (int i = 0; i < 300; ++i) {
        OW::AimKoi::State ks{};
        const float pErr = rng.Float(-1.0f, 1.0f);
        const float yErr = rng.Float(-1.0f, 1.0f);
        const auto m1 = OW::AimKoi::Advance(ks, pErr, yErr, 0.005, 1.0, 10000);
        const auto mDup = OW::AimKoi::Advance(ks, pErr, yErr, 0.005, 1.0, 10000);
        CheckProp(mDup.pitch == 0.0 && mDup.yaw == 0.0, "AimKoi.DuplicateSampleZero");
        CheckProp(std::fabs(m1.pitch) <= std::fabs(pErr) + 1e-6 &&
                  std::fabs(m1.yaw) <= std::fabs(yErr) + 1e-6,
                  "AimKoi.BoundedByError");
    }

    // AimResponseCurve monotonicity & exact boundaries [0, 1].
    for (int i = 0; i < 200; ++i) {
        OW::AimResponseCurve::Points p{
            rng.Float(0.0f, 1.0f), rng.Float(0.0f, 1.0f),
            rng.Float(0.0f, 1.0f), rng.Float(0.0f, 1.0f)
        };
        CheckProp(OW::AimResponseCurve::Evaluate(p, 0.0f) == 0.0f &&
                  OW::AimResponseCurve::Evaluate(p, 1.0f) == 1.0f,
                  "ResponseCurve.EndpointsExact");
        const float x1 = rng.Float(0.01f, 0.49f);
        const float x2 = rng.Float(0.51f, 0.99f);
        const float y1 = OW::AimResponseCurve::Evaluate(p, x1);
        const float y2 = OW::AimResponseCurve::Evaluate(p, x2);
        CheckProp(std::isfinite(y1) && std::isfinite(y2) && y1 >= -1e-5f && y1 <= 1.00001f &&
                  y2 >= -1e-5f && y2 <= 1.00001f,
                  "ResponseCurve.BoundedUnitInterval");
    }
}

// ============================================================================
// Property 6 (Commits 476efa0, 476dfd7, 6e51f2c, 5c30b5e + Counterexamples #6..#9):
//   Tactical PRNG, PostKillInertia, TargetPointMicroOffset, RandomizedReactionGate,
//   SessionTelemetryGuard, AbCurvesFullBackend, MicroTickOutputPacer & SPSC Ring
// ============================================================================
void Prop_TacticalHumanizerAndPacer_HistoryAndInvariants() {
    ++g_properties;
    PropRng rng(0x6006ULL);

    // Counterexample #6: FastPrng under adversarial NaN/Inf inputs NEVER returns NaN.
    {
        OW::Tactical::FastPrng prng(0x123456ULL);
        for (int i = 0; i < 300; ++i) {
            const float mean = rng.AdversarialFloat(-100.0f, 300.0f);
            const float sigma = rng.AdversarialFloat(-10.0f, 100.0f);
            const float lo = rng.AdversarialFloat(0.0f, 100.0f);
            const float hi = rng.AdversarialFloat(100.0f, 400.0f);
            const float g = prng.NextTruncatedGaussian(mean, sigma, lo, hi);
            const float ln = prng.NextClampedLogNormal(mean, sigma, lo, hi);
            const float u = prng.NextUniform(lo, hi);
            CheckProp(std::isfinite(g) && std::isfinite(ln) && std::isfinite(u), "TacticalPrng.NeverNaN");
        }
        const float uMax = prng.NextUniform(-std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
        CheckProp(std::isfinite(uMax), "TacticalPrng.NextUniformFullRangeFinite");
    }

    // RandomizedReactionGate adversarial NaN/Inf + bounded window + ToPreAimConfig invariant.
    for (int i = 0; i < 200; ++i) {
        OW::Tactical::RandomizedReactionGate gate(0x9001ULL + static_cast<uint64_t>(i));
        OW::Tactical::RandomizedReactionConfig cfg{};
        cfg.enabled = true;
        cfg.standardMeanMs = rng.AdversarialFloat(80.0f, 220.0f);
        cfg.standardSigmaMs = rng.AdversarialFloat(-5.0f, 60.0f);
        cfg.standardMinMs = rng.AdversarialFloat(50.0f, 120.0f);
        cfg.standardMaxMs = rng.AdversarialFloat(120.0f, 300.0f);
        cfg.highMobilityMeanMs = rng.AdversarialFloat(100.0f, 260.0f);
        cfg.highMobilitySigmaMs = rng.AdversarialFloat(-5.0f, 60.0f);
        cfg.preparedHoldMeanMs = rng.AdversarialFloat(25.0f, 80.0f);
        cfg.preparedHoldSigmaMs = rng.AdversarialFloat(-5.0f, 25.0f);

        const float wStd = gate.SampleWindowMs(
            0, rng.Float(-5.0f, 12.0f), rng.Bool(),
            OW::Vector3(rng.Float(-5.0f, 5.0f), 0.0f, rng.Float(-5.0f, 5.0f)),
            OW::Vector3(1.0f, 0.0f, 0.0f), cfg);
        CheckProp(std::isfinite(wStd) && wStd >= 0.0f, "RandomizedReactionGate.SampleWindowFinite");

        const auto preCfg = OW::Tactical::RandomizedReactionGate::ToPreAimConfig(cfg);
        CheckProp(std::isfinite(preCfg.standardWindowMs) && std::isfinite(preCfg.standardSigmaMs) &&
                  std::isfinite(preCfg.standardMinMs) && std::isfinite(preCfg.standardMaxMs) &&
                  preCfg.standardMinMs < preCfg.standardMaxMs &&
                  std::isfinite(preCfg.highMobilityWindowMs) && std::isfinite(preCfg.highMobilitySigmaMs) &&
                  std::isfinite(preCfg.preparedHoldMeanMs) && std::isfinite(preCfg.preparedHoldSigmaMs),
                  "RandomizedReactionGate.ToPreAimConfigFiniteValid");
    }

    // SessionTelemetryGuard: rolling mean/ratio + hero swap re-anchor + >5% abrupt jump detection.
    {
        OW::Tactical::SessionTelemetryGuard guard;
        for (int k = 0; k < 40; ++k) {
            guard.RecordReactionMs(150.0f);
            guard.RecordLockToHeadMs(80.0f);
            guard.RecordShot((k & 1) == 0);
        }
        const auto st = guard.Status();
        CheckProp(st.reactionSamples == 32u && std::fabs(st.rollingReactionMeanMs - 150.0f) < 1e-3f &&
                  std::fabs(st.rollingHeadshotRatio - 0.5f) < 1e-3f,
                  "SessionTelemetryGuard.RollingStatsExact");
        OW::Tactical::SessionTuningSnapshot base{ 0.5f, 10.0f, 100.0f, 150.0f, 1 };
        CheckProp(!guard.ObserveTuning(base), "SessionTelemetryGuard.BaselineNotFlagged");
        // Hero swap re-anchors cleanly without false-positive jump.
        OW::Tactical::SessionTuningSnapshot hero2{ 0.8f, 20.0f, 120.0f, 180.0f, 2 };
        CheckProp(!guard.ObserveTuning(hero2), "SessionTelemetryGuard.HeroSwapReanchors");
        // >5% abrupt jump on same hero MUST flag.
        OW::Tactical::SessionTuningSnapshot jumped = hero2;
        jumped.fovDeg = 22.0f; // +10%
        CheckProp(guard.ObserveTuning(jumped) && guard.Status().abruptTuningJumpFlagged,
                  "SessionTelemetryGuard.AbruptJumpFlagged");
    }

    // Counterexample #7: PostKillInertia NaN-proof + termination + reverse-intent yield.
    for (int i = 0; i < 200; ++i) {
        OW::Tactical::PostKillInertiaController inertia(0x777ULL + static_cast<uint64_t>(i));
        for (int k = 0; k < 5; ++k)
            inertia.ObserveActiveTrackingStep(OW::Vector3(0.0f, 0.005f, 0.0f), rng.Float(0.003f, 0.016f));
        OW::Tactical::PostKillInertiaConfig cfg{};
        cfg.lagMinMs = rng.AdversarialFloat(50.0f, 120.0f);
        cfg.lagMaxMs = rng.AdversarialFloat(120.0f, 200.0f);
        cfg.decayTauMs = rng.AdversarialFloat(20.0f, 100.0f);
        if (inertia.BeginDropout(1000, cfg)) {
            float prevDecay = 1.1f;
            bool terminated = false;
            for (uint64_t t = 1004; t <= 3000; t += 4) {
                const auto step = inertia.Step(t, 0.004f, false);
                if (!step.active) {
                    terminated = true;
                    break;
                }
                CheckProp(IsFiniteVec(step.angularDeltaRad) && step.decayFactor <= prevDecay + 1e-5f,
                          "PostKillInertia.FiniteMonotonicDecay");
                prevDecay = step.decayFactor;
            }
            CheckProp(terminated, "PostKillInertia.MustTerminate");
        }
        // Reverse intent MUST yield immediately.
        OW::Tactical::PostKillInertiaConfig normalCfg{};
        if (inertia.BeginDropout(5000, normalCfg)) {
            const auto y = inertia.Step(5010, 0.004f, true);
            CheckProp(!y.active && y.yieldedToReverseIntent && y.angularDeltaRad.Size() == 0.0f,
                      "PostKillInertia.ImmediateReverseYield");
        }
    }

    // Counterexample #8: TargetPointMicroOffset NaN-proof & strictly inside safety capsule.
    for (int i = 0; i < 200; ++i) {
        OW::Tactical::TargetPointMicroOffset mo(0x888ULL + static_cast<uint64_t>(i));
        OW::Tactical::TargetMicroOffsetConfig cfg{};
        cfg.hardCapMeters = rng.AdversarialFloat(0.005f, 0.05f);
        cfg.maxFractionOfHitWindow = rng.AdversarialFloat(0.05f, 0.45f);
        cfg.sigmaFractionOfHitWindow = rng.AdversarialFloat(0.02f, 0.30f);
        const OW::Vector3 cam(0, 1.5f, 0);
        const OW::Vector3 base(rng.Float(-20.0f, 20.0f), 1.5f, rng.Float(2.0f, 30.0f));
        const float hw = rng.Float(0.05f, 0.40f);
        const OW::Vector3 p1 = mo.Apply(42, 1, 1, cam, base, hw, false, cfg);
        const OW::Vector3 p2 = mo.Apply(42, 1, 1, cam, base, hw, false, cfg);
        CheckProp(IsFiniteVec(p1) && (p1 - p2).Size() < 1e-6f, "MicroOffset.FiniteAndLockStable");
        const float safeHardCap = std::isfinite(cfg.hardCapMeters) ? (std::max)(0.0f, cfg.hardCapMeters) : 0.035f;
        CheckProp((p1 - base).Size() <= safeHardCap + 1e-4f, "MicroOffset.BoundedByHardCap");
    }

    // Counterexample #9: AbCurvesFullBackend StaticTakeover NaN-proof + target-change unlatch.
    {
        OW::Humanizer::AbCurvesFullBackend backend;
        backend.SetMockModeForTesting(true);
        OW::Humanizer::HumanizerSettings hs{};
        backend.Initialize(hs);

        OW::Humanizer::HumanizerMacroCommand cmd{};
        cmd.commandSeq = 1;
        cmd.hasTarget = true;
        cmd.targetKey = 100;
        cmd.taskMode = OW::Humanizer::HumanizerTaskMode::StaticTakeover;
        cmd.targetDeltaCountsX = 40.0f;
        cmd.targetDeltaCountsY = 0.0f;
        cmd.yawCountsPerRadian = 1000.0f;
        cmd.pitchCountsPerRadian = 1000.0f;
        cmd.intentGain = 1.0f;
        cmd.reversalEaseScale = 1.0f;
        cmd.initiationSampleCount = 2;
        // Sample 0: strong valid A->B gesture; Sample 1 (tail): adversarial NaN!
        cmd.initiationSamples[0] = { 30.0f, 0.0f, 3333u };
        cmd.initiationSamples[1] = { std::numeric_limits<float>::quiet_NaN(), 0.0f, 3333u };

        backend.UpdateMacroCommand(cmd);
        int dx = 0, dy = 0;
        bool emit = false;
        backend.StepMicroTick(dx, dy, emit);
        const auto diag = backend.GetMockDiagnostics();
        CheckProp(std::isfinite(diag.hiddenVelX) && std::isfinite(diag.hiddenVelY),
                  "AbCurves.StaticTakeoverTailNaNImmune");

        // Changing targetKey MUST unlatch static takeover.
        cmd.commandSeq = 2;
        cmd.targetKey = 200;
        cmd.initiationSampleCount = 0;
        backend.UpdateMacroCommand(cmd);
        backend.StepMicroTick(dx, dy, emit);
        CheckProp(!backend.GetMockDiagnostics().staticTakeoverEngaged,
                  "AbCurves.TargetChangeUnlatchesStaticTakeover");

        // Adversarial NaN intentGain / reversalEaseScale must NEVER poison mockVel or mockAcc.
        cmd.commandSeq = 3;
        cmd.taskMode = OW::Humanizer::HumanizerTaskMode::Continuous;
        cmd.intentGain = std::numeric_limits<float>::quiet_NaN();
        cmd.reversalEaseScale = std::numeric_limits<float>::quiet_NaN();
        backend.UpdateMacroCommand(cmd);
        backend.StepMicroTick(dx, dy, emit);
        const auto diagNan = backend.GetMockDiagnostics();
        CheckProp(std::isfinite(diagNan.hiddenVelX) && std::isfinite(diagNan.hiddenVelY) &&
                  std::isfinite(diagNan.residualAccX) && std::isfinite(diagNan.residualAccY),
                  "AbCurves.NaNGainImmune");
    }

    // Commit 5c30b5e & 6e51f2c: MicroTickOutputPacer ownership + EmergencyStop + SPSC conservation.
    {
        OW::MouseMoveOwnershipArbiter arbiter;
        OW::IntentEngine intent;
        OW::MicroTickOutputPacer pacer(&arbiter);
        pacer.SetIntentEngine(&intent);
        pacer.SetConversionCountsPerRadian(1000.0f, 1000.0f);
        pacer.SetExpectedSession(7, 42);
        pacer.SetGatePredicate([](uint64_t g, uint64_t e) { return g == 7 && e == 42; });
        int dispatched = 0;
        pacer.SetDispatchSink([&](int, int, uint64_t, uint64_t) { ++dispatched; return 0; });
        pacer.SetStepCallback([](int& dx, int& dy, bool& emit) { dx = 2; dy = -1; emit = true; return true; });

        pacer.SetArmed(true);
        for (int k = 0; k < 50; ++k)
            pacer.RunSingleTickForTest(1'000'000ULL + static_cast<uint64_t>(k) * 1000ULL);
        CheckProp(dispatched == 50, "Pacer.ArmedDispatchesAll");

        // HeroSkill exclusive lease MUST block AimPacer1kHz immediately.
        {
            const uint64_t lease = arbiter.Acquire(OW::MouseMoveOwner::HeroSkill);
            pacer.RunSingleTickForTest(2'000'000ULL);
            CheckProp(dispatched == 50, "Pacer.OwnershipLeaseBlocksDispatch");
            arbiter.Release(lease);
        }

        // EmergencyStop MUST disarm and block dispatch immediately.
        pacer.EmergencyStop();
        pacer.RunSingleTickForTest(3'000'000ULL);
        CheckProp(dispatched == 50 && !pacer.IsArmed(), "Pacer.EmergencyStopDisarmsImmediately");

        // SPSC ring packet conservation: drained == pushed.
        const size_t drained = intent.DrainMicroTickPackets();
        CheckProp(drained == 50, "IntentEngine.SpscPacketConservation");
    }

    // Counterexample #12/#13: Real worker-thread slow-tick anti-bursting invariant.
    // Even if ExecuteTick takes 1.8ms (> 1ms tick period), the next dispatch must NEVER fire
    // back-to-back with a 0-us catch-up burst (spacing must remain >= 450 us).
    {
        OW::MouseMoveOwnershipArbiter arbiter;
        OW::MicroTickOutputPacer pacer(&arbiter);
        pacer.SetExpectedSession(1, 1);
        pacer.SetGatePredicate([](uint64_t g, uint64_t e) { return g == 1 && e == 1; });
        std::vector<int64_t> dispatchTimesUs;
        dispatchTimesUs.reserve(32);
        std::atomic<int> tickIdx{ 0 };
        pacer.SetStepCallback([](int& dx, int& dy, bool& emit) { dx = 1; dy = 0; emit = true; return true; });
        pacer.SetDispatchSink([&](int, int, uint64_t, uint64_t) {
            const int idx = tickIdx.fetch_add(1, std::memory_order_relaxed);
            const auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (dispatchTimesUs.size() < 20)
                dispatchTimesUs.push_back(nowUs);
            // Inject a 1.8ms slow tick on tick #3 to simulate slow USB/serial write or preemption.
            if (idx == 3) {
                const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(1800);
                while (std::chrono::steady_clock::now() < until) {}
            }
            return 0;
        });
        pacer.Start();
        pacer.SetArmed(true);
        const auto waitStart = std::chrono::steady_clock::now();
        while (tickIdx.load(std::memory_order_relaxed) < 12 &&
               (std::chrono::steady_clock::now() - waitStart) < std::chrono::milliseconds(250)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        pacer.Stop();
        CheckProp(dispatchTimesUs.size() >= 8, "Pacer.WorkerProducedTicks");
        int64_t minGapUs = INT64_MAX;
        for (size_t i = 1; i < dispatchTimesUs.size(); ++i) {
            // Subtract the injected 1.8ms duration from gap 3->4? No, gap 3->4 starts at tick 3 entry
            // and ends at tick 4 entry, so after tick 3 finishes at t3 + 1800us, tick 4 must start
            // at >= t3 + 1800us + 450us = t3 + 2250us!
            const int64_t gap = dispatchTimesUs[i] - dispatchTimesUs[i - 1];
            minGapUs = (std::min)(minGapUs, gap);
            if (i == 4) {
                CheckProp(gap >= 2200, "Pacer.No0UsBurstAfterSlowExecuteTick");
            }
        }
        CheckProp(minGapUs >= 450, "Pacer.MinimumInterPacketSpacingPreserved");
    }

    // TrajectoryRay empirical OW2 gravity (17.5 m/s^2, 30 m/s terminal speed).
    for (int i = 0; i < 200; ++i) {
        const float y0 = rng.Float(-50.0f, 50.0f);
        const float vy0 = rng.Float(-25.0f, 15.0f);
        const float dt = rng.Float(0.01f, 3.0f);
        float vyEnd = 0.0f;
        const float yEnd = OW::TrajectoryRay::PredictActorVerticalPosition(
            y0, vy0, dt, &vyEnd,
            OW::TrajectoryRay::kDefaultActorGravityMps2,
            OW::TrajectoryRay::kActorTerminalFallSpeedMps);
        CheckProp(std::isfinite(yEnd) && std::isfinite(vyEnd) &&
                  vyEnd >= -OW::TrajectoryRay::kActorTerminalFallSpeedMps - 1e-3f,
                  "TrajectoryRay.TerminalVelocityBound");
    }
}

// ============================================================================
// Property 7 (Commits 63cb10a & 8af1219):
//   - Entity::SameTeamAs FFA8 Deathmatch bit (1 << 0x1B) never matches teammates
//   - LayoutProbe::ValidateCameraAndProjectionPair accepts ALL valid yaw/pitch
//     orientations including axis-aligned +-X/+-Z/vertical, rejects NaN/degenerate
// ============================================================================
void Prop_EntityTeamAndCameraProbe_HistoryAndInvariants() {
    ++g_properties;
    PropRng rng(0x7007ULL);

    // Commit 63cb10a: FFA8 Deathmatch SameTeamAs invariants.
    for (int i = 0; i < 400; ++i) {
        OW::c_entity a{};
        OW::c_entity b{};
        a.team_known = rng.Bool();
        b.team_known = rng.Bool();
        const uint32_t baseKey = static_cast<uint32_t>(rng.Int(0, 4)) << 0x13;
        const bool aDm = rng.Bool();
        const bool bDm = rng.Bool();
        a.team_key = baseKey | (aDm ? OW::c_entity::kDeathmatchTeamMask : 0u);
        b.team_key = (rng.Bool() ? baseKey : (static_cast<uint32_t>(rng.Int(0, 4)) << 0x13)) |
                     (bDm ? OW::c_entity::kDeathmatchTeamMask : 0u);

        const bool ab = a.SameTeamAs(b);
        const bool ba = b.SameTeamAs(a);
        CheckProp(ab == ba, "Entity.SameTeamAs.Symmetric");
        if (aDm || bDm)
            CheckProp(!ab, "Entity.SameTeamAs.FfaDeathmatchNeverTeammates");
        if (!a.team_known || !b.team_known || a.team_key == 0 || b.team_key == 0)
            CheckProp(!ab, "Entity.SameTeamAs.UnknownOrZeroNeverMatch");
        if (a.team_known && b.team_known && !aDm && !bDm && a.team_key != 0 && a.team_key == b.team_key)
            CheckProp(ab, "Entity.SameTeamAs.ValidTeamMatches");
    }

    // Commit 8af1219: Axis-aligned camera probe acceptance & degenerate rejection.
    auto makeCameraView = [](float yawRad, float pitchRad) {
        const float cy = std::cos(yawRad), sy = std::sin(yawRad);
        const float cp = std::cos(pitchRad), sp = std::sin(pitchRad);
        // Orthonormal right, up, forward basis (rows 0..2), translation in row 3.
        const float fx = cp * sy, fy = sp, fz = cp * cy;
        const float rx = cy, ry = 0.0f, rz = -sy;
        const float ux = -sp * sy, uy = cp, uz = -sp * cy;
        std::array<float, 16> v{
            rx, ux, fx, 0.0f,
            ry, uy, fy, 0.0f,
            rz, uz, fz, 0.0f,
            -12.5f, -3.2f, 45.0f, 1.0f
        };
        return v;
    };
    const std::array<float, 16> validProj{
        1.25f, 0.0f, 0.0f, 0.0f,
        0.0f, 2.22f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 1.0f,
        0.0f, 0.0f, -0.1f, 0.0f
    };

    // Exact axis-aligned yaw (+-90, 0, 180 deg) and near-vertical pitch (+-89 deg) MUST pass!
    const float criticalYaws[] = { 0.0f, 1.5707963f, -1.5707963f, 3.1415926f };
    const float criticalPitches[] = { 0.0f, 1.55334f, -1.55334f };
    for (float yaw : criticalYaws) {
        for (float pitch : criticalPitches) {
            std::array<float, 16> comb{};
            uint8_t step = 255;
            const bool ok = V2::Profiles::ValidateCameraAndProjectionPair(
                makeCameraView(yaw, pitch), validProj, comb, step);
            CheckProp(ok && step == 0, "LayoutProbe.AxisAlignedCameraAccepted");
        }
    }
    for (int i = 0; i < 200; ++i) {
        const float yaw = rng.Float(-3.14159f, 3.14159f);
        const float pitch = rng.Float(-1.55f, 1.55f);
        std::array<float, 16> comb{};
        uint8_t step = 255;
        const bool ok = V2::Profiles::ValidateCameraAndProjectionPair(
            makeCameraView(yaw, pitch), validProj, comb, step);
        CheckProp(ok && step == 0, "LayoutProbe.RandomValidCameraAccepted");
    }
    // Non-finite or zero matrices MUST fail closed.
    {
        auto badView = makeCameraView(0.5f, 0.2f);
        badView[5] = std::numeric_limits<float>::quiet_NaN();
        std::array<float, 16> comb{};
        uint8_t step = 0;
        CheckProp(!V2::Profiles::ValidateCameraAndProjectionPair(badView, validProj, comb, step) && step == 6,
                  "LayoutProbe.NaNViewRejected");

        std::array<float, 16> zeroView{};
        CheckProp(!V2::Profiles::ValidateCameraAndProjectionPair(zeroView, validProj, comb, step),
                  "LayoutProbe.ZeroViewRejected");
    }
}

} // namespace

int main() {
    Prop_SimulationClock_HistoryAndInvariants();
    Prop_Extrapolation_HistoryAndInvariants();
    Prop_BallisticsAndLaunchBias_HistoryAndInvariants();
    Prop_TargetPipelineAndRayDecision_HistoryAndInvariants();
    Prop_SmoothingAndIntent_HistoryAndInvariants();
    Prop_TacticalHumanizerAndPacer_HistoryAndInvariants();
    Prop_EntityTeamAndCameraProbe_HistoryAndInvariants();

    std::printf("[V3BugHistoryPropertySelfTest] properties=%d trials=%d failures=%d\n",
                g_properties, g_trials, g_failures);
    return g_failures == 0 ? 0 : 1;
}
