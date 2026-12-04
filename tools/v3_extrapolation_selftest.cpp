#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

#include "Game/Extrapolation.hpp"
#include "Game/ExtrapolationRuntime.hpp"
#include "Game/SimulationClock.hpp"
#include "Utils/Config.hpp"
#include "config/HumanizerTacticalConfig.hpp"

Memory::~Memory() = default;

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

void WriteU32(OW::SimulationClock::RawBlock& blk, size_t off, uint32_t v) {
    std::memcpy(blk.bytes.data() + off, &v, sizeof(v));
}

void WriteF32(OW::SimulationClock::RawBlock& blk, size_t off, float v) {
    std::memcpy(blk.bytes.data() + off, &v, sizeof(v));
}

// 1. SimulationClock parsing, monotonicity, plausibility, and QPC fallback.
void TestSimulationClock() {
    OW::SimulationClock::Tracker tracker;
    tracker.SetPointerResolution(OW::SimulationClock::Status::Inactive, 1, 1, 0x100000, 0x200000, 0x300000);

    OW::SimulationClock::RawBlock blk{};
    WriteU32(blk, OW::SimulationClock::kOffsetSubtickUs, 4200u);
    WriteU32(blk, OW::SimulationClock::kOffsetCurrentTick, 1000u);
    WriteF32(blk, OW::SimulationClock::kOffsetBaseDelay, 0.020f); // 20 ms in seconds
    WriteF32(blk, OW::SimulationClock::kOffsetCachedInd, 0.024f); // 24 ms in seconds

    // First sample: not yet verified (needs >= 2 forward advances).
    auto s0 = tracker.IngestSample(blk, true, 1'000'000ull);
    CHECK(!s0.valid);
    CHECK(s0.currentTick == 1000u);
    CHECK(s0.subtickUs == 4200u);
    CHECK(std::fabs(s0.baseDelayMs - 20.0f) < 0.01f);
    CHECK(std::fabs(s0.cachedIndMs - 24.0f) < 0.01f);

    // Same tick repeated 4ms later -> still waiting.
    WriteU32(blk, OW::SimulationClock::kOffsetSubtickUs, 8200u);
    auto s1 = tracker.IngestSample(blk, true, 1'004'000ull);
    CHECK(!s1.valid);

    // Tick 1001 (+16ms): 1st confirmation.
    WriteU32(blk, OW::SimulationClock::kOffsetSubtickUs, 200u);
    WriteU32(blk, OW::SimulationClock::kOffsetCurrentTick, 1001u);
    auto s2 = tracker.IngestSample(blk, true, 1'016'000ull);
    CHECK(!s2.valid);
    CHECK(s2.tickAdvanceCount == 1u);

    // Tick 1002 (+16ms): 2nd confirmation -> LiveVerified!
    WriteU32(blk, OW::SimulationClock::kOffsetCurrentTick, 1002u);
    auto s3 = tracker.IngestSample(blk, true, 1'032'000ull);
    CHECK(s3.valid);
    CHECK(s3.status == OW::SimulationClock::Status::LiveVerified);
    CHECK(s3.measuredTickHz > 60.0f && s3.measuredTickHz < 65.0f);

    // Lock-free seqlock publish & read parity.
    OW::SimulationClock::Global().Publish(s3);
    const auto pub = OW::SimulationClock::Global().Read();
    CHECK(pub.valid && pub.currentTick == 1002u && pub.measuredTickHz == s3.measuredTickHz);

    // Frozen tick > 300ms fails closed.
    auto sFrozen = tracker.IngestSample(blk, true, 1'400'000ull);
    CHECK(!sFrozen.valid);
    CHECK(sFrozen.status == OW::SimulationClock::Status::ImplausibleData);

    // Backward tick jump fails closed.
    WriteU32(blk, OW::SimulationClock::kOffsetCurrentTick, 500u);
    auto sBack = tracker.IngestSample(blk, true, 1'416'000ull);
    CHECK(!sBack.valid);

    // Read failure fails closed.
    auto sFail = tracker.IngestSample(blk, false, 1'432'000ull);
    CHECK(!sFail.valid);
    CHECK(sFail.status == OW::SimulationClock::Status::ReadFailed);

    OW::SimulationClock::Global().Clear();
    std::printf("[PASS] SimulationClock parsing, monotonicity & fail-closed fallback\n");
}

// 2. 300 Hz DMA polling vs 62.5 Hz game tick deduplication (zero sawtooth!).
void Test300HzVs62HzDeduplication() {
    OW::Extrapolation::KinematicEngine eng;
    OW::Extrapolation::Config cfg{};
    cfg.pipelineLatencyMs = 8.0f;
    cfg.accelWeight = 0.0f;

    // Simulate a target moving at constant +6.0 m/s along X, updated every 16ms (62.5 Hz)
    // while DMA polls at 300 Hz (3.333 ms).
    const float vx = 6.0f;
    uint64_t tUs = 10'000'000ull;
    uint32_t simTick = 500u;
    OW::Vector3 pos(0.0f, 0.0f, 0.0f);
    uint64_t posChangedUs = tUs;

    for (int tick = 0; tick < 8; ++tick) {
        pos.X = vx * (tick * 0.016f);
        posChangedUs = tUs;
        for (int sub = 0; sub < 5; ++sub) {
            const uint64_t pollUs = tUs + static_cast<uint64_t>(sub) * 3333ull;
            OW::Extrapolation::Input in{};
            in.actorKey = 0x1001ull;
            in.actorGeneration = 1;
            in.nowUs = pollUs;
            in.sampleTimeUs = pollUs;
            in.positionChangedTimeUs = posChangedUs;
            in.simTick = simTick + static_cast<uint32_t>(tick);
            in.simSubtickUs = static_cast<uint32_t>(sub * 3333u);
            in.simClockValid = true;
            in.rootPos = pos;
            in.aimBonePos = OW::Vector3(pos.X, pos.Y + 1.5f, pos.Z);
            in.reportedVelocity = OW::Vector3(vx, 0.0f, 0.0f);
            in.motionState.kind = OW::EntityMotionState::Kind::Strafing;
            in.motionState.worldVelocity = in.reportedVelocity;

            const auto res = eng.Evaluate(in, cfg);
            CHECK(res.active);
            CHECK(res.usedSimClock);
            // Filtered velocity must never collapse to zero on duplicate 300 Hz sub-frames!
            CHECK(std::fabs(res.filteredVelocity.X - vx) < 0.25f);
            if (tick >= 2) {
                // True future position at pollUs + 8ms is vx * (tick*0.016 + sub*0.003333 + 0.008).
                const float trueFutureX = vx * (tick * 0.016f + sub * 0.003333f + 0.008f);
                const float errX = std::fabs(res.extrapolatedPoint.X - trueFutureX);
                CHECK(errX < 0.03f); // Within 3 cm across the entire 16ms tick!
            }
        }
        tUs += 16'000ull;
    }
    std::printf("[PASS] 300Hz DMA vs 62.5Hz tick deduplication (< 3cm error across sub-frames)\n");
}

// 3. Stationary deadband, steady linear, damped acceleration & spatial clamp.
void TestStationaryLinearAccelAndClamp() {
    OW::Extrapolation::KinematicEngine eng;
    OW::Extrapolation::Config cfg{};
    cfg.pipelineLatencyMs = 10.0f;
    cfg.maxHorizonMs = 45.0f;
    cfg.maxDisplacementMeters = 0.50f;
    cfg.accelWeight = 0.50f;
    cfg.stationaryDeadbandMps = 0.30f;

    // Stationary micro-jitter -> exact zero displacement.
    {
        OW::Extrapolation::Input in{};
        in.actorKey = 0x2001ull;
        in.actorGeneration = 1;
        in.nowUs = 1'000'000ull;
        in.sampleTimeUs = 1'000'000ull;
        in.rootPos = { 10.0f, 0.0f, 5.0f };
        in.aimBonePos = { 10.0f, 1.5f, 5.0f };
        in.reportedVelocity = { 0.15f, 0.0f, -0.10f };
        in.motionState.kind = OW::EntityMotionState::Kind::Grounded;
        const auto res = eng.Evaluate(in, cfg);
        CHECK(res.active);
        CHECK(res.regime == OW::Extrapolation::Regime::Stationary);
        CHECK(res.displacement.Size() == 0.0f);
    }

    // Fast Genji dash (60 m/s over 25ms = 1.5m) -> clamped to maxDisplacementMeters (0.50m).
    {
        OW::Extrapolation::Input in{};
        in.actorKey = 0x2002ull;
        in.actorGeneration = 1;
        in.nowUs = 1'015'000ull;
        in.sampleTimeUs = 1'000'000ull;
        in.positionChangedTimeUs = 1'000'000ull;
        in.rootPos = { 0.0f, 0.0f, 0.0f };
        in.aimBonePos = { 0.0f, 1.5f, 0.0f };
        in.reportedVelocity = { 60.0f, 0.0f, 0.0f };
        in.motionState.kind = OW::EntityMotionState::Kind::Strafing;
        const auto res = eng.Evaluate(in, cfg);
        CHECK(res.active);
        CHECK(res.displacement.Size() <= cfg.maxDisplacementMeters + 1e-4f);
        CHECK(res.displacement.Size() >= cfg.maxDisplacementMeters - 1e-4f);
    }

    // Accelerating horizontal target -> Regime::Accelerating with positive accel term.
    {
        OW::Extrapolation::KinematicEngine accEng;
        const float accel = 14.0f; // m/s^2
        uint64_t t = 5'000'000ull;
        OW::Extrapolation::Result last{};
        for (int i = 0; i < 12; ++i) {
            const float sec = i * 0.016f;
            const float vx = 1.5f + accel * sec;
            const float x = 1.5f * sec + 0.5f * accel * sec * sec;
            OW::Extrapolation::Input in{};
            in.actorKey = 0x2003ull;
            in.actorGeneration = 1;
            in.nowUs = t;
            in.sampleTimeUs = t;
            in.positionChangedTimeUs = t;
            in.rootPos = { x, 0.0f, 0.0f };
            in.aimBonePos = { x, 1.5f, 0.0f };
            in.reportedVelocity = { vx, 0.0f, 0.0f };
            in.motionState.kind = OW::EntityMotionState::Kind::Strafing;
            last = accEng.Evaluate(in, cfg);
            t += 16'000ull;
        }
        CHECK(last.active);
        CHECK(last.regime == OW::Extrapolation::Regime::Accelerating);
        CHECK(last.horizontalAccel.X > 4.0f);
    }
    std::printf("[PASS] Stationary deadband, spatial clamp & damped acceleration\n");
}

// 4. Sharp 180-deg reversal, sudden-stop, and AD-strafe-spam guard.
void TestReversalAndStrafeSpam() {
    OW::Extrapolation::KinematicEngine eng;
    OW::Extrapolation::Config cfg{};
    cfg.pipelineLatencyMs = 10.0f;
    cfg.reversalDampMs = 120.0f;

    uint64_t t = 2'000'000ull;
    float x = 0.0f;
    // Steady rightward strafe (+6 m/s) for 6 ticks.
    OW::Extrapolation::Result steady{};
    for (int i = 0; i < 6; ++i) {
        OW::Extrapolation::Input in{};
        in.actorKey = 0x3001ull;
        in.actorGeneration = 1;
        in.nowUs = t;
        in.sampleTimeUs = t;
        in.positionChangedTimeUs = t;
        in.rootPos = { x, 0.0f, 0.0f };
        in.aimBonePos = { x, 1.5f, 0.0f };
        in.reportedVelocity = { 6.0f, 0.0f, 0.0f };
        in.motionState.kind = OW::EntityMotionState::Kind::Strafing;
        steady = eng.Evaluate(in, cfg);
        x += 6.0f * 0.016f;
        t += 16'000ull;
    }
    CHECK(steady.displacement.X > 0.05f);

    // Instant 180-deg reversal (-6 m/s)!
    OW::Extrapolation::Input revIn{};
    revIn.actorKey = 0x3001ull;
    revIn.actorGeneration = 1;
    revIn.nowUs = t;
    revIn.sampleTimeUs = t;
    revIn.positionChangedTimeUs = t;
    revIn.rootPos = { x - 0.096f, 0.0f, 0.0f };
    revIn.aimBonePos = { x - 0.096f, 1.5f, 0.0f };
    revIn.reportedVelocity = { -6.0f, 0.0f, 0.0f };
    revIn.motionState.kind = OW::EntityMotionState::Kind::Strafing;
    const auto revRes = eng.Evaluate(revIn, cfg);
    CHECK(revRes.active);
    CHECK(revRes.reversalDetected);
    CHECK(revRes.regime == OW::Extrapolation::Regime::ReversalDamped);
    CHECK(revRes.horizontalAccel.Size() == 0.0f);
    CHECK(revRes.reversalScale <= 0.20f);
    CHECK(std::fabs(revRes.displacement.X) < std::fabs(steady.displacement.X) * 0.30f);

    // Second reversal 150ms later -> AD-strafe spam! After reversal latch clears, StrafeDamped persists.
    t += 150'000ull;
    revIn.nowUs = t;
    revIn.sampleTimeUs = t;
    revIn.positionChangedTimeUs = t;
    revIn.reportedVelocity = { 6.0f, 0.0f, 0.0f };
    revIn.rootPos = { x, 0.0f, 0.0f };
    revIn.aimBonePos = { x, 1.5f, 0.0f };
    const auto spamRev = eng.Evaluate(revIn, cfg);
    CHECK(spamRev.recentReversalCount >= 2u);

    // Advance 130ms (> reversalDampMs) while still inside 450ms window -> StrafeDamped!
    t += 130'000ull;
    revIn.nowUs = t;
    revIn.sampleTimeUs = t;
    revIn.positionChangedTimeUs = t;
    revIn.rootPos = { x + 6.0f * 0.130f, 0.0f, 0.0f };
    revIn.aimBonePos = { revIn.rootPos.X, 1.5f, 0.0f };
    const auto strafeRes = eng.Evaluate(revIn, cfg);
    CHECK(strafeRes.regime == OW::Extrapolation::Regime::StrafeDamped);
    CHECK(strafeRes.reversalScale < 0.70f);
    std::printf("[PASS] Reversal damping & AD-strafe-spam entropy guard\n");
}

// 5. Wall-push suppression & Teleport / Blink / revision discontinuity reset.
void TestWallPushAndTeleportReset() {
    OW::Extrapolation::KinematicEngine eng;
    OW::Extrapolation::Config cfg{};
    cfg.pipelineLatencyMs = 10.0f;

    // Wall-push: reported velocity is 5.5 m/s into a wall, but position does not move across 16ms ticks.
    OW::Extrapolation::Input wp{};
    wp.actorKey = 0x4001ull;
    wp.actorGeneration = 1;
    wp.nowUs = 3'000'000ull;
    wp.sampleTimeUs = 3'000'000ull;
    wp.positionChangedTimeUs = 3'000'000ull;
    wp.rootPos = { 5.0f, 0.0f, 5.0f };
    wp.aimBonePos = { 5.0f, 1.5f, 5.0f };
    wp.reportedVelocity = { 5.5f, 0.0f, 0.0f };
    wp.motionState.kind = OW::EntityMotionState::Kind::Strafing;
    (void)eng.Evaluate(wp, cfg);

    wp.nowUs += 32'000ull;
    wp.sampleTimeUs = wp.nowUs;
    wp.positionChangedTimeUs = wp.nowUs;
    wp.rootPos.X += 0.002f; // Blocked by wall (2mm jitter over 32ms vs expected 176mm)
    const auto wpRes = eng.Evaluate(wp, cfg);
    CHECK(wpRes.regime == OW::Extrapolation::Regime::WallPushSuppressed);
    CHECK(wpRes.displacement.Size() == 0.0f);

    // Tracer Blink (7.5m instant jump) -> TeleportReset + 2-tick warmup.
    OW::Extrapolation::Input tp{};
    tp.actorKey = 0x4002ull;
    tp.actorGeneration = 1;
    tp.bodyAuthorityRevision = 10;
    tp.nowUs = 4'000'000ull;
    tp.sampleTimeUs = 4'000'000ull;
    tp.rootPos = { 0.0f, 0.0f, 0.0f };
    tp.aimBonePos = { 0.0f, 1.5f, 0.0f };
    tp.reportedVelocity = { 6.0f, 0.0f, 0.0f };
    tp.motionState.kind = OW::EntityMotionState::Kind::Strafing;
    (void)eng.Evaluate(tp, cfg);

    tp.nowUs += 16'000ull;
    tp.sampleTimeUs = tp.nowUs;
    tp.rootPos = { 7.5f, 0.0f, 0.0f }; // Blink!
    tp.aimBonePos = { 7.5f, 1.5f, 0.0f };
    const auto tpRes = eng.Evaluate(tp, cfg);
    CHECK(tpRes.regime == OW::Extrapolation::Regime::TeleportReset);
    CHECK(!tpRes.active);
    CHECK(tpRes.displacement.Size() == 0.0f);
    std::printf("[PASS] Wall-push suppression & Teleport/Blink discontinuity reset\n");
}

// 6. Empirical OW2 airborne ballistic gravity (g0=17.5, v_term=30.0) vs glider.
void TestBallisticAirborneGravity() {
    OW::Extrapolation::KinematicEngine eng;
    OW::Extrapolation::Config cfg{};
    cfg.pipelineLatencyMs = 25.0f;
    cfg.maxHorizonMs = 50.0f;
    cfg.useBallisticGravity = true;

    OW::Extrapolation::Input in{};
    in.actorKey = 0x5001ull;
    in.actorGeneration = 1;
    in.nowUs = 5'000'000ull;
    in.sampleTimeUs = 5'000'000ull;
    in.positionChangedTimeUs = 5'000'000ull;
    in.rootPos = { 0.0f, 3.0f, 0.0f };
    in.aimBonePos = { 0.0f, 4.5f, 0.0f };
    in.reportedVelocity = { 4.0f, 6.0f, 0.0f };
    in.motionState.kind = OW::EntityMotionState::Kind::AirborneRising;
    in.motionState.isBallistic = true;
    const auto res = eng.Evaluate(in, cfg);
    const float expectedDy = OW::TrajectoryRay::PredictActorVerticalPosition(
        3.0f, 6.0f, 0.025f, nullptr, 17.5f, 30.0f) - 3.0f;
    CHECK(res.active);
    CHECK(res.regime == OW::Extrapolation::Regime::AirborneBallistic);
    CHECK(std::fabs(res.displacement.Y - expectedDy) < 1e-4f);
    // Ballistic vertical displacement must be strictly lower than naive linear (vy * t).
    CHECK(res.displacement.Y < 6.0f * 0.025f - 0.004f);

    // Non-ballistic glider (Mercy/Pharah): isBallistic == false -> no gravity drop applied.
    in.actorKey = 0x5002ull;
    in.motionState.isBallistic = false;
    const auto glideRes = eng.Evaluate(in, cfg);
    CHECK(glideRes.active);
    CHECK(glideRes.regime != OW::Extrapolation::Regime::AirborneBallistic);
    std::printf("[PASS] Empirical OW2 ballistic gravity (17.5 m/s^2) vs non-ballistic glider\n");
}

// 7. Embree-compatible static world wall & floor clipping.
void TestWorldWallAndFloorClip() {
    auto syntheticClip = [](const OW::Vector3& start, const OW::Vector3& end, const void*) noexcept
        -> OW::Extrapolation::WorldClipHit {
        OW::Extrapolation::WorldClipHit hit{};
        // Wall plane at X = 10.0
        if (start.X < 10.0f && end.X > 10.0f) {
            const float frac = (10.0f - start.X) / (end.X - start.X);
            hit.hit = true;
            hit.fraction = frac;
            hit.hitPosition = start + (end - start) * frac;
            hit.hitNormal = OW::Vector3(-1.0f, 0.0f, 0.0f);
            return hit;
        }
        // Floor plane at Y = 0.0
        if (start.Y > 0.0f && end.Y < 0.0f) {
            const float frac = (0.0f - start.Y) / (end.Y - start.Y);
            hit.hit = true;
            hit.fraction = frac;
            hit.hitPosition = OW::Vector3(start.X, 0.0f, start.Z);
            hit.hitNormal = OW::Vector3(0.0f, 1.0f, 0.0f);
            return hit;
        }
        return hit;
    };

    OW::Extrapolation::KinematicEngine eng;
    OW::Extrapolation::Config cfg{};
    cfg.pipelineLatencyMs = 20.0f;
    cfg.useEmbreeWorldClip = true;

    // Wall clip: moving +10 m/s toward wall at X = 10.0 from X = 9.92.
    OW::Extrapolation::Input wallIn{};
    wallIn.actorKey = 0x6001ull;
    wallIn.actorGeneration = 1;
    wallIn.nowUs = 6'000'000ull;
    wallIn.sampleTimeUs = 6'000'000ull;
    wallIn.positionChangedTimeUs = 6'000'000ull;
    wallIn.rootPos = { 9.92f, 1.0f, 0.0f };
    wallIn.aimBonePos = { 9.92f, 2.5f, 0.0f };
    wallIn.reportedVelocity = { 10.0f, 0.0f, 4.0f };
    wallIn.motionState.kind = OW::EntityMotionState::Kind::Strafing;
    const auto wallRes = eng.Evaluate(wallIn, cfg, syntheticClip, nullptr);
    CHECK(wallRes.active);
    CHECK(wallRes.clippedByWorld);
    CHECK(wallRes.extrapolatedPoint.X <= 10.0f + 1e-4f);

    // Floor clip: falling -12 m/s at Y = 0.05 -> cannot sink below Y = 0.0!
    OW::Extrapolation::Input floorIn{};
    floorIn.actorKey = 0x6002ull;
    floorIn.actorGeneration = 1;
    floorIn.nowUs = 6'000'000ull;
    floorIn.sampleTimeUs = 6'000'000ull;
    floorIn.positionChangedTimeUs = 6'000'000ull;
    floorIn.rootPos = { 0.0f, 0.05f, 0.0f };
    floorIn.aimBonePos = { 0.0f, 1.55f, 0.0f };
    floorIn.reportedVelocity = { 0.0f, -12.0f, 0.0f };
    floorIn.motionState.kind = OW::EntityMotionState::Kind::AirborneFalling;
    floorIn.motionState.isBallistic = true;
    const auto floorRes = eng.Evaluate(floorIn, cfg, syntheticClip, nullptr);
    CHECK(floorRes.active);
    CHECK(floorRes.clippedByWorld);
    CHECK(floorIn.rootPos.Y + floorRes.displacement.Y >= -1e-4f);
    std::printf("[PASS] Embree wall & floor clipping (zero penetration)\n");
}

// 8. Deconfliction contracts: Projectile vs Hitscan, Static Tactical Yield, HitboxMotionAssist.
void TestDeconflictionContracts() {
    OW::Extrapolation::KinematicEngine eng;
    OW::Extrapolation::Config cfg{};
    cfg.pipelineLatencyMs = 20.0f;
    cfg.maxHorizonMs = 45.0f;

    OW::Extrapolation::Input in{};
    in.actorKey = 0x7001ull;
    in.actorGeneration = 1;
    in.nowUs = 7'004'000ull;
    in.sampleTimeUs = 7'000'000ull;
    in.positionChangedTimeUs = 7'000'000ull;
    in.rootPos = { 0.0f, 0.0f, 0.0f };
    in.aimBonePos = { 0.0f, 1.5f, 0.0f };
    in.reportedVelocity = { 5.5f, 0.0f, 0.0f };
    in.motionState.kind = OW::EntityMotionState::Kind::Strafing;

    // Hitscan gets full sampleAge (4ms) + pipelineLatency (20ms) = 24ms.
    in.horizonKind = OW::Extrapolation::WeaponHorizonKind::HitscanOrBeam;
    const auto hitscanRes = eng.Evaluate(in, cfg);
    CHECK(std::fabs(hitscanRes.appliedHorizonMs - 24.0f) < 0.1f);

    // ProjectilePreFire excludes outputInputDelayMs & caps pipeline overhead <= 4ms -> 4 + 4 = 8ms.
    in.actorKey = 0x7002ull;
    in.horizonKind = OW::Extrapolation::WeaponHorizonKind::ProjectilePreFire;
    const auto projRes = eng.Evaluate(in, cfg);
    CHECK(projRes.appliedHorizonMs <= 8.1f);
    CHECK(projRes.appliedHorizonMs < hitscanRes.appliedHorizonMs * 0.5f);

    // Static tactical anchor yield (PreAim corner / Airborne PreHoldLanding).
    in.actorKey = 0x7003ull;
    in.horizonKind = OW::Extrapolation::WeaponHorizonKind::HitscanOrBeam;
    in.yieldToStaticTacticalPoint = true;
    const auto yieldRes = eng.Evaluate(in, cfg);
    CHECK(!yieldRes.active);
    CHECK(yieldRes.regime == OW::Extrapolation::Regime::YieldedToTactical);
    CHECK(yieldRes.displacement.Size() == 0.0f);

    // HitboxMotionAssist deconfliction scale.
    const auto scaleOff = OW::Extrapolation::ComputeDeconflictedHitboxAssistScale(false, 0.9f, false);
    CHECK(scaleOff.motionGainScale == 1.0f && scaleOff.suddenBoostScale == 1.0f);
    const auto scaleOn = OW::Extrapolation::ComputeDeconflictedHitboxAssistScale(true, 1.0f, false);
    CHECK(scaleOn.motionGainScale <= 0.20f && scaleOn.suddenBoostScale <= 0.30f);
    const auto scaleRev = OW::Extrapolation::ComputeDeconflictedHitboxAssistScale(true, 0.8f, true);
    CHECK(scaleRev.suddenBoostScale == 0.0f);
    std::printf("[PASS] Projectile/Hitscan budget, Tactical Yield & HitboxMotionAssist deconfliction\n");
}

// 9. Config INI round-trip & NaN/out-of-range normalization.
void TestConfigPersistenceRoundTrip() {
    std::unordered_map<std::string, std::string> store;
    auto makeKey = [](const char* sec, const char* key) {
        return std::string(sec) + "." + key;
    };

    OW::Config::ExtrapolationSettings custom{};
    custom.enabled = true;
    custom.mode = OW::Config::kExtrapolationModeBallisticOnly;
    custom.pipelineLatencyMs = 12.5f;
    custom.maxHorizonMs = 38.0f;
    custom.maxDisplacementM = 0.55f;
    custom.accelWeight = 0.25f;
    custom.reversalDampMs = 95.0f;
    custom.stationaryDeadbandMps = 0.45f;
    custom.ballisticGravity = true;
    custom.embreeWorldClip = false;
    custom.simClockSync = true;
    custom.applyToTriggerbot = false;
    custom.visualDebugOverlay = true;
    OW::Config::ApplyExtrapolationSettings(custom);

    OW::Config::HumanizerTacticalIni::SaveUnlocked(
        [&](const char* s, const char* k, int v) { store[makeKey(s, k)] = std::to_string(v); },
        [&](const char* s, const char* k, bool v) { store[makeKey(s, k)] = v ? "1" : "0"; },
        [&](const char* s, const char* k, float v) { store[makeKey(s, k)] = std::to_string(v); },
        [&](const char* s, const char* k, const char* v) { store[makeKey(s, k)] = v ? v : ""; });

    // Overwrite with defaults, then reload from INI store.
    OW::Config::ApplyExtrapolationSettings(OW::Config::ExtrapolationSettings{});
    OW::Config::HumanizerTacticalIni::LoadUnlocked(
        [&](const char* s, const char* k, int def) {
            auto it = store.find(makeKey(s, k));
            return it == store.end() ? def : std::atoi(it->second.c_str());
        },
        [&](const char* s, const char* k, bool def) {
            auto it = store.find(makeKey(s, k));
            return it == store.end() ? def : (it->second == "1" || it->second == "true");
        },
        [&](const char* s, const char* k, float def) {
            auto it = store.find(makeKey(s, k));
            return it == store.end() ? def : static_cast<float>(std::atof(it->second.c_str()));
        },
        [&](const char* s, const char* k, const char* def) -> std::string {
            auto it = store.find(makeKey(s, k));
            return it == store.end() ? std::string(def ? def : "") : it->second;
        });

    const auto loaded = OW::Config::ReadExtrapolationSettings();
    CHECK(loaded.enabled == custom.enabled);
    CHECK(loaded.mode == custom.mode);
    CHECK(std::fabs(loaded.pipelineLatencyMs - custom.pipelineLatencyMs) < 0.01f);
    CHECK(std::fabs(loaded.maxHorizonMs - custom.maxHorizonMs) < 0.01f);
    CHECK(std::fabs(loaded.maxDisplacementM - custom.maxDisplacementM) < 0.01f);
    CHECK(std::fabs(loaded.accelWeight - custom.accelWeight) < 0.01f);
    CHECK(std::fabs(loaded.reversalDampMs - custom.reversalDampMs) < 0.01f);
    CHECK(std::fabs(loaded.stationaryDeadbandMps - custom.stationaryDeadbandMps) < 0.01f);
    CHECK(loaded.embreeWorldClip == custom.embreeWorldClip);
    CHECK(loaded.applyToTriggerbot == custom.applyToTriggerbot);
    CHECK(loaded.visualDebugOverlay == custom.visualDebugOverlay);

    // Out-of-range / NaN clamping check.
    OW::Config::ExtrapolationSettings bad{};
    bad.mode = 999;
    bad.pipelineLatencyMs = std::numeric_limits<float>::quiet_NaN();
    bad.maxHorizonMs = -10.0f;
    bad.maxDisplacementM = 50.0f;
    const auto clamped = OW::Config::NormalizeExtrapolationSettings(bad);
    CHECK(clamped.mode == OW::Config::kExtrapolationModeCount - 1);
    CHECK(clamped.pipelineLatencyMs == 8.0f);
    CHECK(clamped.maxHorizonMs == 0.0f);
    CHECK(clamped.maxDisplacementM == 1.50f);
    std::printf("[PASS] Config INI persistence round-trip & NaN/range clamping\n");
}

// 10. Online self-validation MAE & 100k hot-path latency micro-benchmark.
void TestOnlineValidationAndPerformance() {
    OW::Extrapolation::KinematicEngine eng;
    OW::Extrapolation::Config cfg{};
    cfg.pipelineLatencyMs = 12.0f;
    cfg.accelWeight = 0.35f;

    // Simulate 12 active actors (smooth strafing + circular arcs + jumps) for 60 ticks.
    uint64_t tUs = 20'000'000ull;
    for (int tick = 0; tick < 80; ++tick) {
        const float sec = tick * 0.016f;
        for (int a = 0; a < 12; ++a) {
            const float freq = 1.2f + 0.15f * a;
            const float radius = 3.0f;
            const float x = radius * std::sin(freq * sec + a);
            const float z = radius * std::cos(freq * sec + a);
            const float vx = radius * freq * std::cos(freq * sec + a);
            const float vz = -radius * freq * std::sin(freq * sec + a);
            OW::Extrapolation::Input in{};
            in.actorKey = 0x8000ull + static_cast<uint64_t>(a);
            in.actorGeneration = 1;
            in.nowUs = tUs + 4000ull;
            in.sampleTimeUs = tUs;
            in.positionChangedTimeUs = tUs;
            in.rootPos = { x, 0.0f, z };
            in.aimBonePos = { x, 1.5f, z };
            in.reportedVelocity = { vx, 0.0f, vz };
            in.motionState.kind = OW::EntityMotionState::Kind::Strafing;
            (void)eng.Evaluate(in, cfg);
        }
        tUs += 16'000ull;
    }

    const auto stats = eng.Stats();
    CHECK(stats.validationSamples > 100u);
    CHECK(stats.extrapMaeMeters < stats.rawMaeMeters * 0.35f);
    std::printf("[PASS] Online self-validation: Raw MAE=%.2f cm -> Extrap MAE=%.2f cm (N=%llu)\n",
                stats.rawMaeMeters * 100.0f,
                stats.extrapMaeMeters * 100.0f,
                static_cast<unsigned long long>(stats.validationSamples));

    // Hot-path micro-benchmark: 100,000 evaluations.
    OW::Extrapolation::Input benchIn{};
    benchIn.actorKey = 0x8001ull;
    benchIn.actorGeneration = 1;
    benchIn.rootPos = { 1.0f, 0.0f, 2.0f };
    benchIn.aimBonePos = { 1.0f, 1.5f, 2.0f };
    benchIn.reportedVelocity = { 5.5f, 0.0f, -2.0f };
    benchIn.motionState.kind = OW::EntityMotionState::Kind::Strafing;
    constexpr int kBenchIters = 100000;
    const auto t0 = std::chrono::steady_clock::now();
    float sink = 0.0f;
    for (int i = 0; i < kBenchIters; ++i) {
        benchIn.nowUs = tUs + static_cast<uint64_t>(i) * 3333ull;
        benchIn.sampleTimeUs = benchIn.nowUs;
        benchIn.rootPos.X += 0.018f;
        benchIn.aimBonePos.X = benchIn.rootPos.X;
        const auto r = eng.Evaluate(benchIn, cfg);
        sink += r.displacement.X;
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double totalUs = std::chrono::duration<double, std::micro>(t1 - t0).count();
    const double meanUs = totalUs / static_cast<double>(kBenchIters);
    std::printf("[BENCH] 100k KinematicEngine::Evaluate: mean=%.3f us/call (total=%.2f ms, sink=%.2f)\n",
                meanUs, totalUs / 1000.0, sink);
    CHECK(meanUs < 2.5); // Well under 2.5 us/eval (typical ~0.1-0.4 us)
}

// 11. Adversarial review regressions:
//   - Mid-tick reportedVelocity jitter must NOT reset lastStateAdvanceUs, drop sampleAgeMs,
//     false-trigger WallPushSuppressed, or cause a 4x worldDeltaVel spike / false TeleportReset.
//   - Online MAE validation targetTimeUs must NOT double-count sampleAgeMs (verify SampleAgeOnly
//     and AdaptiveKinematic on constant-velocity targets with 12ms mid-tick sample age).
//   - Mode::BallisticOnly must NOT extrapolate grounded targets (active=false, disp=0), while
//     activating immediately upon ballistic jump with zero warmup lag.
//   - SimulationClock single-step DMA jitter tolerance vs consecutive out-of-band fail-closed.
//   - RuntimeHub::ResetValidationStatsAndTelemetry() clears published MAE readout immediately.
void TestReviewRegressions() {
    // (a) Mid-tick velocity jitter on steady 6 m/s and fast 22 m/s targets.
    {
        OW::Extrapolation::KinematicEngine eng;
        OW::Extrapolation::Config cfg{};
        cfg.pipelineLatencyMs = 8.0f;
        cfg.accelWeight = 0.0f;

        uint64_t tUs = 30'000'000ull;
        uint32_t tick = 2000u;
        for (int k = 0; k < 6; ++k) {
            const float x = 6.0f * (k * 0.016f);
            // Tick boundary sample
            OW::Extrapolation::Input in{};
            in.actorKey = 0x9001ull;
            in.actorGeneration = 1;
            in.nowUs = tUs;
            in.sampleTimeUs = tUs;
            in.positionChangedTimeUs = tUs;
            in.simTick = tick + static_cast<uint32_t>(k);
            in.simSubtickUs = 0u;
            in.simClockValid = true;
            in.rootPos = { x, 0.0f, 0.0f };
            in.aimBonePos = { x, 1.5f, 0.0f };
            in.reportedVelocity = { 6.0f, 0.0f, 0.0f };
            in.motionState.kind = OW::EntityMotionState::Kind::Strafing;
            const auto rTick = eng.Evaluate(in, cfg);
            CHECK(rTick.active);
            CHECK(rTick.regime != OW::Extrapolation::Regime::TeleportReset);
            CHECK(rTick.regime != OW::Extrapolation::Regime::WallPushSuppressed);
            CHECK(std::fabs(rTick.filteredVelocity.X - 6.0f) < 0.35f);

            // Mid-tick poll at +12ms with +/-0.05 m/s velocity jitter (> kMinVelAdvanceMps=0.02),
            // while rootPos and simTick have NOT changed yet.
            in.nowUs = tUs + 12'000ull;
            in.sampleTimeUs = tUs + 12'000ull;
            in.reportedVelocity = { 6.05f, 0.0f, 0.0f };
            const auto rMid = eng.Evaluate(in, cfg);
            CHECK(rMid.active);
            CHECK(rMid.regime != OW::Extrapolation::Regime::WallPushSuppressed);
            // sampleAgeMs MUST NOT collapse to 0 on mid-tick velocity jitter!
            CHECK(rMid.sampleAgeMs >= 11.5f && rMid.sampleAgeMs <= 12.5f);
            CHECK(std::fabs(rMid.filteredVelocity.X - 6.0f) < 0.35f);

            tUs += 16'000ull;
        }

        // Fast 22 m/s target with mid-tick velocity jitter must never false-trigger TeleportReset.
        tUs = 40'000'000ull;
        for (int k = 0; k < 5; ++k) {
            const float x = 22.0f * (k * 0.016f);
            OW::Extrapolation::Input fast{};
            fast.actorKey = 0x9002ull;
            fast.actorGeneration = 1;
            fast.nowUs = tUs;
            fast.sampleTimeUs = tUs;
            fast.positionChangedTimeUs = tUs;
            fast.simTick = 3000u + static_cast<uint32_t>(k);
            fast.simClockValid = true;
            fast.rootPos = { x, 0.0f, 0.0f };
            fast.aimBonePos = { x, 1.5f, 0.0f };
            fast.reportedVelocity = { 22.0f, 0.0f, 0.0f };
            fast.motionState.kind = OW::EntityMotionState::Kind::Strafing;
            const auto r0 = eng.Evaluate(fast, cfg);
            CHECK(r0.regime != OW::Extrapolation::Regime::TeleportReset);

            fast.nowUs = tUs + 12'000ull;
            fast.sampleTimeUs = tUs + 12'000ull;
            fast.reportedVelocity = { 22.08f, 0.0f, 0.0f };
            const auto r1 = eng.Evaluate(fast, cfg);
            CHECK(r1.regime != OW::Extrapolation::Regime::TeleportReset);
            tUs += 16'000ull;
        }
    }

    // (b) Online MAE validation ground-truth timestamp accuracy in SampleAgeOnly & AdaptiveKinematic.
    {
        OW::Extrapolation::KinematicEngine eng;
        OW::Extrapolation::Config cfg{};
        cfg.mode = OW::Extrapolation::Mode::SampleAgeOnly;
        cfg.pipelineLatencyMs = 0.0f;
        cfg.accelWeight = 0.0f;

        uint64_t tUs = 50'000'000ull;
        for (int k = 0; k < 25; ++k) {
            const float x = 6.0f * (k * 0.016f);
            OW::Extrapolation::Input in{};
            in.actorKey = 0x9010ull;
            in.actorGeneration = 1;
            in.simTick = 4000u + static_cast<uint32_t>(k);
            in.simClockValid = true;
            in.rootPos = { x, 0.0f, 0.0f };
            in.aimBonePos = { x, 1.5f, 0.0f };
            in.reportedVelocity = { 6.0f, 0.0f, 0.0f };
            in.motionState.kind = OW::EntityMotionState::Kind::Strafing;

            // Tick arrival
            in.nowUs = tUs;
            in.sampleTimeUs = tUs;
            in.positionChangedTimeUs = tUs;
            (void)eng.Evaluate(in, cfg);

            // Mid-tick query at +12ms (SampleAgeOnly predicts exact position at nowUs = tUs + 12ms)
            in.nowUs = tUs + 12'000ull;
            in.sampleTimeUs = tUs + 12'000ull;
            (void)eng.Evaluate(in, cfg);

            tUs += 16'000ull;
        }
        const auto st = eng.Stats();
        CHECK(st.validationSamples >= 15u);
        // Raw MAE is ~7.2 cm (12ms * 6 m/s); exact SampleAgeOnly MAE must be < 1.0 cm!
        CHECK(st.rawMaeMeters > 0.05f);
        CHECK(st.extrapMaeMeters < 0.01f);
    }

    // (c) Mode::BallisticOnly strictly ignores grounded targets and engages immediately when jumping.
    {
        OW::Extrapolation::KinematicEngine eng;
        OW::Extrapolation::Config cfg{};
        cfg.mode = OW::Extrapolation::Mode::BallisticOnly;
        cfg.pipelineLatencyMs = 15.0f;
        cfg.useBallisticGravity = true;

        OW::Extrapolation::Input in{};
        in.actorKey = 0x9020ull;
        in.actorGeneration = 1;
        in.nowUs = 60'012'000ull;
        in.sampleTimeUs = 60'000'000ull;
        in.positionChangedTimeUs = 60'000'000ull;
        in.rootPos = { 1.0f, 0.0f, 0.0f };
        in.aimBonePos = { 1.0f, 1.5f, 0.0f };
        in.reportedVelocity = { 6.0f, 0.0f, 0.0f };
        in.motionState.kind = OW::EntityMotionState::Kind::Strafing;
        in.motionState.isBallistic = false;
        const auto grounded = eng.Evaluate(in, cfg);
        CHECK(!grounded.active);
        CHECK(grounded.regime == OW::Extrapolation::Regime::Off);
        CHECK(grounded.displacement.Size() == 0.0f);

        // Immediately jump -> BallisticOnly activates on the very first airborne tick!
        in.nowUs += 16'000ull;
        in.sampleTimeUs = in.nowUs;
        in.positionChangedTimeUs = in.nowUs;
        in.rootPos = { 1.096f, 0.10f, 0.0f };
        in.aimBonePos = { 1.096f, 1.60f, 0.0f };
        in.reportedVelocity = { 6.0f, 5.5f, 0.0f };
        in.motionState.kind = OW::EntityMotionState::Kind::AirborneRising;
        in.motionState.isBallistic = true;
        const auto airborne = eng.Evaluate(in, cfg);
        CHECK(airborne.active);
        CHECK(airborne.regime == OW::Extrapolation::Regime::AirborneBallistic);
        CHECK(airborne.displacement.Y > 0.01f);
    }

    // (d) SimulationClock single DMA jitter step resilience vs 2 consecutive out-of-band steps.
    {
        OW::SimulationClock::Tracker tracker;
        tracker.SetPointerResolution(OW::SimulationClock::Status::Inactive, 1, 1, 0x1000, 0x2000, 0x3000);
        OW::SimulationClock::RawBlock blk{};
        WriteU32(blk, OW::SimulationClock::kOffsetSubtickUs, 1000u);
        WriteU32(blk, OW::SimulationClock::kOffsetCurrentTick, 500u);
        (void)tracker.IngestSample(blk, true, 1'000'000ull);
        WriteU32(blk, OW::SimulationClock::kOffsetCurrentTick, 501u);
        (void)tracker.IngestSample(blk, true, 1'016'000ull);
        WriteU32(blk, OW::SimulationClock::kOffsetCurrentTick, 502u);
        const auto verified = tracker.IngestSample(blk, true, 1'032'000ull);
        CHECK(verified.valid && verified.rejectCount == 0u);

        // Single short jittered step (4ms after late observation) keeps LiveVerified intact.
        WriteU32(blk, OW::SimulationClock::kOffsetCurrentTick, 503u);
        const auto jitter1 = tracker.IngestSample(blk, true, 1'036'000ull);
        CHECK(jitter1.valid && jitter1.rejectCount == 0u);

        // Consecutive second out-of-band step (3ms) fails closed!
        WriteU32(blk, OW::SimulationClock::kOffsetCurrentTick, 504u);
        const auto jitter2 = tracker.IngestSample(blk, true, 1'039'000ull);
        CHECK(!jitter2.valid && jitter2.rejectCount == 1u);
    }

    // (e) RuntimeHub::ResetValidationStatsAndTelemetry clears published MAE readout immediately.
    {
        auto& hub = OW::ExtrapolationRuntime::Global();
        OW::ExtrapolationRuntime::TelemetryReadout t{};
        t.active = true;
        t.evalCount = 500;
        t.validationSamples = 123;
        t.rawMaeCm = 6.5f;
        t.extrapMaeCm = 1.9f;
        hub.PublishTelemetry(t);
        CHECK(hub.ReadTelemetry().validationSamples == 123u);
        hub.ResetValidationStatsAndTelemetry();
        const auto after = hub.ReadTelemetry();
        CHECK(after.validationSamples == 0u);
        CHECK(after.evalCount == 0u);
        CHECK(after.rawMaeCm == 0.0f && after.extrapMaeCm == 0.0f);
    }

    std::printf("[PASS] Review regressions (mid-tick vel jitter, MAE timestamp, BallisticOnly, SimClock jitter, telemetry reset)\n");
}

} // namespace

int main() {
    TestSimulationClock();
    Test300HzVs62HzDeduplication();
    TestStationaryLinearAccelAndClamp();
    TestReversalAndStrafeSpam();
    TestWallPushAndTeleportReset();
    TestBallisticAirborneGravity();
    TestWorldWallAndFloorClip();
    TestDeconflictionContracts();
    TestConfigPersistenceRoundTrip();
    TestOnlineValidationAndPerformance();
    TestReviewRegressions();

    if (g_failures > 0) {
        std::fprintf(stderr, "V3ExtrapolationSelfTest FAILED (%d failures)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("V3ExtrapolationSelfTest: ALL TESTS PASSED\n");
    return EXIT_SUCCESS;
}
