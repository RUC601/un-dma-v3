#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include "Features/aim/ReaperReloadCancel.hpp"
#include "Features/aim/tactical/TacticalPolicyEngine.hpp"
#include "Game/EmbreeWorldScene.hpp"
#include "Game/IntentEngine.hpp"
#include "Game/PreAimState.hpp"
#include "Game/TargetHitWindow.hpp"
#include "Game/TargetSolutionTypes.hpp"
#include "Game/TrajectoryRayPlanner.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

Memory::~Memory() = default;

namespace {

int Fail(const std::string& msg) {
    std::cerr << "FAIL V3TacticalEmbreeSelfTest: " << msg << '\n';
    return EXIT_FAILURE;
}

bool Near(float a, float b, float eps = 1e-3f) noexcept {
    return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= eps;
}

void AppendQuad(std::vector<OW::Vector3>& verts,
                std::vector<uint32_t>& indices,
                const OW::Vector3& p0,
                const OW::Vector3& p1,
                const OW::Vector3& p2,
                const OW::Vector3& p3) {
    const uint32_t base = static_cast<uint32_t>(verts.size());
    verts.push_back(p0);
    verts.push_back(p1);
    verts.push_back(p2);
    verts.push_back(p3);
    indices.push_back(base + 0);
    indices.push_back(base + 1);
    indices.push_back(base + 2);
    indices.push_back(base + 0);
    indices.push_back(base + 2);
    indices.push_back(base + 3);
}

// ============================================================================
// 1. AirborneTacticalPolicy (30-jump HitscanSingle mix + !isBallistic + Genji)
// ============================================================================
bool TestAirborneTacticalPolicy() {
    using namespace OW;
    using namespace OW::Tactical;

    // Flat floor at Y = 0.0 across X,Z in [-30, +30] for Embree -Y ground height ray.
    std::vector<Vector3> verts;
    std::vector<uint32_t> indices;
    AppendQuad(verts, indices,
               Vector3(-30.0f, 0.0f, -30.0f),
               Vector3( 30.0f, 0.0f, -30.0f),
               Vector3( 30.0f, 0.0f,  30.0f),
               Vector3(-30.0f, 0.0f,  30.0f));

    EmbreeWorld::EmbreeWorldScene world;
    if (!world.LoadFromTriangles(verts, indices, 0x0688, "AirborneFloorTest")) {
        return false;
    }
    const auto scene = world.Snapshot();
    if (!scene || !scene->Valid()) return false;

    WeaponSpec hitscanSingle{};
    hitscanSingle.aimClass = AimClass::HitscanSingle;
    WeaponSpec hitscanAuto{};
    hitscanAuto.aimClass = AimClass::HitscanAuto;

    AirborneTacticalPolicy policy(0x123456789ABCDEF0ULL);
    AirbornePolicyConfig cfg{};
    cfg.enabled = true;
    cfg.hitscanSingleHoldLandingProb = 0.80f;

    auto makeJumpingCand = [&](uint64_t key, uint64_t heroId, bool isBallistic,
                               bool doubleJumpConsumed, const WeaponSpec* weapon) {
        TargetCandidate c{};
        c.valid = true;
        c.tier = VisibilityTier::Engageable;
        c.entityKey = key;
        c.actorGeneration = 1;
        c.entitySnapshot.HeroID = heroId;
        c.entitySnapshot.pos = Vector3(0.0f, 0.20f, 12.0f);
        c.entitySnapshot.chest_pos = Vector3(0.0f, 1.35f, 12.0f);
        c.entitySnapshot.neck_pos = Vector3(0.0f, 1.60f, 12.0f);
        c.rawAimPoint = Vector3(0.0f, 1.75f, 12.0f);  // 1.55m head height above root
        c.aimPoint = c.rawAimPoint;
        c.visibilityPolicy = VisibilityPolicy::HybridEmbreeWorld;
        c.visibilityCapabilities = ResolveModeVisibilityCapabilities(VisibilityPolicy::HybridEmbreeWorld);
        c.weaponSpec = weapon;
        c.motion.kind = EntityMotionState::Kind::AirborneRising;
        c.motion.worldVelocity = Vector3(5.5f, 5.71f, 0.0f);
        c.motion.verticalVelocity = 5.71f;
        c.motion.isBallistic = isBallistic;
        c.motion.doubleJumpConsumed = doubleJumpConsumed;
        return c;
    };

    // A. 30 distinct jumps for HitscanSingle -> must produce probabilistic mix (majority
    //    PreHoldLanding + minority ApexFlick), NEVER 100% deterministic!
    int holdCount = 0;
    int apexCount = 0;
    uint64_t tMs = 1000;
    for (int j = 0; j < 30; ++j) {
        // Grounded reset between jumps
        TargetCandidate grounded = makeJumpingCand(0x1001, GameData::MakeHeroId(0x200), true, false, &hitscanSingle);
        grounded.motion.kind = EntityMotionState::Kind::Grounded;
        grounded.motion.verticalVelocity = 0.0f;
        policy.Evaluate(grounded, tMs, scene.get(), cfg);
        tMs += 50;

        // New jump episode
        TargetCandidate air = makeJumpingCand(0x1001, GameData::MakeHeroId(0x200), true, false, &hitscanSingle);
        const auto dec = policy.Evaluate(air, tMs, scene.get(), cfg);
        tMs += 50;
        if (!dec.active) return false;
        if (dec.mode == AirborneTacticalMode::PreHoldLanding) {
            ++holdCount;
            if (!dec.overrideAimPoint || !dec.hasGroundHeight || !Near(dec.groundY, 0.0f, 0.02f)) {
                return false;
            }
            // Predicted head height above floor (0.0 + 1.55m) and positive X landing projection
            if (!Near(dec.tacticalAimPoint.Y, 1.55f, 0.03f) || dec.tacticalAimPoint.X <= 2.0f) {
                return false;
            }
            // Exact closed-form landing time from y=0.20, vy=5.71 to groundY=0.0 (~0.688s)
            if (!(dec.predictedLandingTimeSec > 0.62f && dec.predictedLandingTimeSec < 0.74f)) {
                return false;
            }
        } else if (dec.mode == AirborneTacticalMode::ApexFlick) {
            ++apexCount;
            // While rising with t_apex ~ 326ms > 110ms window -> defer flick until apex window
            if (!dec.deferFlickUntilReady) return false;
        } else {
            return false;
        }

        // Decision must stay latched within the same jump episode
        const auto decSame = policy.Evaluate(air, tMs, scene.get(), cfg);
        if (decSame.mode != dec.mode) return false;
        tMs += 50;
    }

    if (holdCount + apexCount != 30 || holdCount < 18 || holdCount > 28 || apexCount < 2) {
        std::cerr << "  Unexpected 30-jump mix: hold=" << holdCount << " apex=" << apexCount << '\n';
        return false;
    }

    // B. Non-ballistic glider (!isBallistic, e.g. Echo/Mercy/Pharah) -> NormalTrackFallback
    const auto echoCand = makeJumpingCand(0x1002, GameData::MakeHeroId(0x206), false, false, &hitscanSingle);
    const auto echoDec = policy.Evaluate(echoCand, tMs, scene.get(), cfg);
    if (!echoDec.active || echoDec.mode != AirborneTacticalMode::NormalTrackFallback || echoDec.overrideAimPoint) {
        return false;
    }

    // C. Genji before double jump -> NormalTrackFallback; after doubleJumpConsumed -> mixed policy
    const uint64_t kGenjiHeroId = GameData::MakeHeroId(0x029);
    const auto genjiJump1 = makeJumpingCand(0x1003, kGenjiHeroId, true, false, &hitscanSingle);
    const auto genjiDec1 = policy.Evaluate(genjiJump1, tMs, scene.get(), cfg);
    if (!genjiDec1.active || genjiDec1.mode != AirborneTacticalMode::NormalTrackFallback) {
        return false;
    }
    const auto genjiJump2 = makeJumpingCand(0x1003, kGenjiHeroId, true, true, &hitscanSingle);
    const auto genjiDec2 = policy.Evaluate(genjiJump2, tMs + 50, scene.get(), cfg);
    if (!genjiDec2.active ||
        (genjiDec2.mode != AirborneTacticalMode::PreHoldLanding &&
         genjiDec2.mode != AirborneTacticalMode::ApexFlick)) {
        return false;
    }

    // D. HitscanAuto -> TorsoTrack (chest/neck midpoint)
    const auto autoCand = makeJumpingCand(0x1004, GameData::MakeHeroId(0x200), true, false, &hitscanAuto);
    const auto autoDec = policy.Evaluate(autoCand, tMs + 100, scene.get(), cfg);
    if (!autoDec.active || autoDec.mode != AirborneTacticalMode::TorsoTrack ||
        !autoDec.overrideAimPoint || !Near(autoDec.tacticalAimPoint.Y, 1.475f, 0.02f)) {
        return false;
    }

    return true;
}

// ============================================================================
// 2. EmbreePeekHoldEngine (Shoulder Peek vs Full Swing + Dynamic Park + TTV)
// ============================================================================
bool TestEmbreePeekHoldEngine() {
    using namespace OW;
    using namespace OW::Tactical;

    EmbreePeekHoldEngine engine;
    EmbreePeekHoldConfig cfg{};

    // A. Dynamic park offset clamps cleanly to [0.25m, doorwayMax]
    const float offSlow = EmbreePeekHoldEngine::ComputeDynamicParkOffset(0.0f, 0.85f, cfg);
    const float offFast = EmbreePeekHoldEngine::ComputeDynamicParkOffset(5.5f, 0.85f, cfg);
    const float offNarrow = EmbreePeekHoldEngine::ComputeDynamicParkOffset(5.5f, 0.40f, cfg);
    if (!Near(offSlow, 0.30f, 1e-3f) ||
        !(offFast > offSlow && offFast <= 0.85f) ||
        !Near(offNarrow, 0.40f, 1e-3f)) {
        return false;
    }

    // B. PreAim behind World wall: charge-hero TTV pre-charge hint + Parked 100% hands-off
    TargetCandidate preCand{};
    preCand.valid = true;
    preCand.tier = VisibilityTier::PreAim;
    preCand.preAimPhase = PreAimPhase::Positioning;
    preCand.preAimParkPointValid = true;
    preCand.entityKey = 0x2001;
    preCand.actorGeneration = 1;
    preCand.hitKind = TraceHitKind::World;
    preCand.peekSide = PeekSide::Right;
    preCand.peekDistanceMeters = 1.2f;
    preCand.timeToVisibleSec = 0.22f;
    preCand.rawAimPoint = Vector3(-1.2f, 1.6f, 10.0f);
    preCand.aimPoint = Vector3(0.35f, 1.6f, 10.0f);
    preCand.motion.worldVelocity = Vector3(5.5f, 0.0f, 0.0f);
    preCand.visibilityPolicy = VisibilityPolicy::HybridEmbreeWorld;
    preCand.visibilityCapabilities = ResolveModeVisibilityCapabilities(VisibilityPolicy::HybridEmbreeWorld);

    const auto posDec = engine.Evaluate(preCand, 1000, /*localWeaponSupportsCharge=*/true, 0.85f, cfg);
    if (!posDec.active || posDec.classification != PeekBehaviorClass::StaticCornerHold ||
        !posDec.preChargeHint || !posDec.suppressFire || posDec.suppressPull ||
        !posDec.overrideParkPoint) {
        return false;
    }

    preCand.preAimPhase = PreAimPhase::Parked;
    const auto parkDec = engine.Evaluate(preCand, 1020, true, 0.85f, cfg);
    if (!parkDec.active || !parkDec.suppressPull || !parkDec.suppressFire) {
        return false;
    }

    // C. DynamicWorld PreAim (moving payload/door) -> DynamicCoverFollow with conservative gain
    TargetCandidate dynCand = preCand;
    dynCand.entityKey = 0x2002;
    dynCand.hitKind = TraceHitKind::DynamicWorld;
    const auto dynDec = engine.Evaluate(dynCand, 1020, false, 0.85f, cfg);
    if (!dynDec.active || dynDec.classification != PeekBehaviorClass::DynamicCoverFollow ||
        !(dynDec.dynamicFollowGainScale < 0.5f) || !dynDec.suppressFire || dynDec.preChargeHint) {
        return false;
    }

    // D. VerticalCrest high-ground hold
    TargetCandidate crestCand = preCand;
    crestCand.entityKey = 0x2003;
    crestCand.peekSide = PeekSide::VerticalCrest;
    const auto crestDec = engine.Evaluate(crestCand, 1020, false, 0.85f, cfg);
    if (!crestDec.active || crestDec.classification != PeekBehaviorClass::VerticalCrestHold) {
        return false;
    }

    // E. Shoulder Peek (<0.28 exposure, <90ms, decel/reversing) -> suppresses pull & fire!
    TargetCandidate peekCand = preCand;
    peekCand.tier = VisibilityTier::Engageable;
    peekCand.exposureRatioMeasured = true;
    peekCand.multipointExposureRatio = 0.18f;
    peekCand.motion.worldVelocity = Vector3(1.2f, 0.0f, 0.0f);  // Slow / braking bait peek
    const auto sp1 = engine.Evaluate(peekCand, 1050, false, 0.85f, cfg);
    const auto sp2 = engine.Evaluate(peekCand, 1100, false, 0.85f, cfg);  // 50ms < 90ms
    if (!sp1.active || sp1.classification != PeekBehaviorClass::ShoulderPeekHold ||
        !sp1.suppressPull || !sp1.suppressFire ||
        !sp2.suppressPull || !sp2.suppressFire) {
        return false;
    }

    // F. Full Swing (exposure rises >= 0.28) -> releases immediately!
    peekCand.multipointExposureRatio = 0.45f;
    peekCand.motion.worldVelocity = Vector3(5.5f, 0.0f, 0.0f);
    const auto swingDec = engine.Evaluate(peekCand, 1110, false, 0.85f, cfg);
    if (!swingDec.active || swingDec.classification != PeekBehaviorClass::FullSwingRelease ||
        swingDec.suppressPull || swingDec.suppressFire) {
        return false;
    }

    // G. Non-Embree Lite capabilities -> inactive
    TargetCandidate liteCand = peekCand;
    liteCand.visibilityCapabilities = ResolveModeVisibilityCapabilities(VisibilityPolicy::Lite);
    const auto liteDec = engine.Evaluate(liteCand, 1200, false, 0.85f, cfg);
    if (liteDec.active) return false;

    return true;
}

// ============================================================================
// 3. PostKillInertiaController (90-160ms glide + exponential decay + reverse yield)
// ============================================================================
bool TestPostKillInertiaController() {
    using namespace OW;
    using namespace OW::Tactical;

    PostKillInertiaController ctrl(0x55AA33CC11223344ULL);
    PostKillInertiaConfig cfg{};
    cfg.lagMinMs = 90.0f;
    cfg.lagMaxMs = 160.0f;
    cfg.decayTauMs = 55.0f;

    // Feed active tracking motion (2.0 rad/s yaw)
    for (int i = 0; i < 8; ++i) {
        ctrl.ObserveActiveTrackingStep(Vector3(0.0f, 0.020f, 0.0f), 0.010f);
    }

    const uint64_t tDrop = 5000;
    if (!ctrl.BeginDropout(tDrop, cfg)) return false;
    const float lag = ctrl.SampledLagMs();
    const float tau = ctrl.SampledTauMs();
    if (!(lag >= 90.0f && lag <= 160.0f) || !(tau >= 45.0f && tau <= 70.0f)) {
        return false;
    }

    // Exponentially decaying deltas during [0, lag)
    const auto s1 = ctrl.Step(tDrop + 10, 0.010f, false);
    const auto s2 = ctrl.Step(tDrop + 50, 0.010f, false);
    const auto s3 = ctrl.Step(tDrop + 85, 0.010f, false);
    if (!s1.active || !s2.active || !s3.active) return false;
    if (!(s1.angularDeltaRad.Y > s2.angularDeltaRad.Y &&
          s2.angularDeltaRad.Y > s3.angularDeltaRad.Y &&
          s3.angularDeltaRad.Y > 0.0f)) {
        return false;
    }

    // Once past sampled lag -> cleanly terminates to zero
    const auto sDone = ctrl.Step(tDrop + static_cast<uint64_t>(lag) + 5, 0.010f, false);
    if (sDone.active || !Near(sDone.angularDeltaRad.Y, 0.0f, 1e-6f)) return false;

    // Immediate yield on player reverse pull!
    if (!ctrl.BeginDropout(tDrop + 500, cfg)) return false;
    const auto sYield = ctrl.Step(tDrop + 510, 0.010f, /*reverseIntentBroken=*/true);
    if (sYield.active || !sYield.yieldedToReverseIntent ||
        !Near(sYield.angularDeltaRad.Y, 0.0f, 1e-6f) || ctrl.Active()) {
        return false;
    }

    return true;
}

// ============================================================================
// 4. RandomizedReactionGate & PreAim::ReactionDelayGate Integration
// ============================================================================
bool TestRandomizedReactionGate() {
    using namespace OW;
    using namespace OW::Tactical;

    // A. Backwards compatibility: default ReactionDelayConfig keeps deterministic 140/200ms
    PreAim::ReactionDelayGate legacyGate{};
    legacyGate.ObserveOccludedOrPreAim(0x3001, 1, 1000, false);
    bool emerged = false;
    const float legacyStd = legacyGate.OnEngageable(
        0x3001, 1, GameData::MakeHeroId(0x200), 0.0f, 1020, emerged);
    if (!emerged || !Near(legacyStd, 140.0f, 1e-3f)) return false;

    // B. Randomized mode: 100 standard samples -> continuous spread inside [105, 240]
    RandomizedReactionConfig rCfg{};
    PreAim::ReactionDelayGate randGate(RandomizedReactionGate::ToPreAimConfig(rCfg), 0x9988776655443322ULL);
    double sumStd = 0.0, sumSqStd = 0.0;
    float minStd = 1e9f, maxStd = 0.0f;
    for (int i = 0; i < 100; ++i) {
        const uint64_t t = 10000ULL + static_cast<uint64_t>(i) * 500ULL;
        randGate.ObserveOccludedOrPreAim(0x4001, 1, t, false);
        const float w = randGate.OnEngageable(
            0x4001, 1, GameData::MakeHeroId(0x200), 0.0f, t + 20, emerged);
        if (!emerged || w < 105.0f || w > 240.0f) return false;
        sumStd += w;
        sumSqStd += static_cast<double>(w) * static_cast<double>(w);
        minStd = (std::min)(minStd, w);
        maxStd = (std::max)(maxStd, w);
    }
    const double meanStd = sumStd / 100.0;
    const double stdDevStd = std::sqrt((std::max)(0.0, (sumSqStd / 100.0) - meanStd * meanStd));
    if (stdDevStd < 10.0 || (maxStd - minStd) < 40.0f) {
        std::cerr << "  Reaction spread too narrow: mean=" << meanStd << " sd=" << stdDevStd << '\n';
        return false;
    }

    // C. High mobility samples inside [150, 310] with higher mean than standard
    double sumHi = 0.0;
    for (int i = 0; i < 60; ++i) {
        const uint64_t t = 70000ULL + static_cast<uint64_t>(i) * 500ULL;
        randGate.ObserveOccludedOrPreAim(0x4002, 1, t, false);
        const float w = randGate.OnEngageable(
            0x4002, 1, GameData::MakeHeroId(0x003), 0.0f, t + 20, emerged);  // Tracer
        if (!emerged || w < 150.0f || w > 310.0f) return false;
        sumHi += w;
    }
    if ((sumHi / 60.0) <= meanStd + 20.0) return false;

    // D. Prepared-hold left shift (~35-70ms) when emerging from PreAimPhase::Parked along peekDir
    double sumPrep = 0.0;
    for (int i = 0; i < 40; ++i) {
        const uint64_t t = 120000ULL + static_cast<uint64_t>(i) * 500ULL;
        randGate.ObserveOccludedOrPreAim(
            0x4003, 1, t, /*inPreAim=*/true, /*wasParkedPreAim=*/true, Vector3(1.0f, 0.0f, 0.0f));
        const float w = randGate.OnEngageable(
            0x4003, 1, GameData::MakeHeroId(0x200), 0.0f, t + 20, emerged,
            Vector3(5.0f, 0.0f, 0.0f));  // Emerging along +X peekDir
        if (!emerged || w < 35.0f || w > 70.0f) return false;
        sumPrep += w;
    }
    if (!((sumPrep / 40.0) >= 38.0 && (sumPrep / 40.0) <= 65.0)) return false;

    // E. Opposite-direction surprise emergence from Parked does NOT left-shift
    randGate.ObserveOccludedOrPreAim(
        0x4004, 1, 200000ULL, true, true, Vector3(1.0f, 0.0f, 0.0f));
    const float wOpposite = randGate.OnEngageable(
        0x4004, 1, GameData::MakeHeroId(0x200), 0.0f, 200020ULL, emerged,
        Vector3(-5.0f, 0.0f, 0.0f));  // Opposite direction!
    if (!emerged || wOpposite < 105.0f) return false;

    return true;
}

// ============================================================================
// 5. InitiationTakeoverGate (Aligned A->B triggers; micro-adjust hands-off)
// ============================================================================
bool TestInitiationTakeoverGate() {
    using namespace OW;
    using namespace OW::Tactical;

    IntentEngineConfig iCfg{};
    iCfg.noiseFloorDeg = 0.01f;
    IntentEngine engine(iCfg);
    InitiationTakeoverGate gate;
    InitiationTakeoverConfig cfg{};
    cfg.minSpeedDegPerSec = 18.0f;
    cfg.alignmentThreshold = 0.65f;
    cfg.takeoverFovDeg = 12.0f;
    cfg.microAdjustHandsOff = true;
    cfg.microAdjustThresholdDeg = 1.25f;

    // A. Aligned player flick initiation (+X/+yaw toward target at +8 deg yaw)
    uint64_t tUs = 1000000ULL;
    float yaw = 0.0f;
    engine.ObserveCamera(tUs, yaw, 0.0f, 1, false);
    for (int i = 1; i <= 10; ++i) {
        tUs += 10000ULL;  // 10ms steps -> 100ms total
        yaw += 0.6f;      // 6 deg total -> 60 deg/s >> 18 deg/s
        engine.ObserveCamera(tUs, yaw, 0.0f, 1, false);
    }
    Humanizer::HumanizerMacroCommand cmd{};
    const auto dAlign = gate.Evaluate(engine, 8.0f, 0.0f, 8.0f, tUs, 1000.0f, 1000.0f, cfg, &cmd);
    if (!dAlign.engaged || dAlign.handsOffMicroAdjust ||
        dAlign.alignmentCos < 0.90f || cmd.initiationSampleCount < 5) {
        return false;
    }

    // B. Unaligned target (target is at -8 deg while player moves +yaw) -> hands-off
    const auto dOpp = gate.Evaluate(engine, -8.0f, 0.0f, 8.0f, tUs, 1000.0f, 1000.0f, cfg);
    if (dOpp.engaged) return false;

    // C. Fine player micro-adjustment (0.3 deg over 100ms = 3 deg/s) -> hands-off
    engine.Reset();
    tUs = 2000000ULL;
    yaw = 0.0f;
    engine.ObserveCamera(tUs, yaw, 0.0f, 1, false);
    for (int i = 1; i <= 10; ++i) {
        tUs += 10000ULL;
        yaw += 0.03f;
        engine.ObserveCamera(tUs, yaw, 0.0f, 1, false);
    }
    const auto dMicro = gate.Evaluate(engine, 2.0f, 0.0f, 2.0f, tUs, 1000.0f, 1000.0f, cfg);
    if (dMicro.engaged || !dMicro.handsOffMicroAdjust) return false;

    // D. Oscillatory counter-strafe jitter -> hands-off
    engine.Reset();
    tUs = 3000000ULL;
    yaw = 0.0f;
    engine.ObserveCamera(tUs, yaw, 0.0f, 1, false);
    for (int i = 1; i <= 8; ++i) {
        tUs += 10000ULL;
        yaw += (i % 2 == 0) ? -1.0f : 1.0f;
        engine.ObserveCamera(tUs, yaw, 0.0f, 1, false);
    }
    const auto dOsc = gate.Evaluate(engine, 4.0f, 0.0f, 4.0f, tUs, 1000.0f, 1000.0f, cfg);
    if (dOsc.engaged || !dOsc.handsOffMicroAdjust) return false;

    return true;
}

// ============================================================================
// 6. TargetPointMicroOffset (Constant within lock + bounded + refreshes on switch)
// ============================================================================
bool TestTargetPointMicroOffset() {
    using namespace OW;
    using namespace OW::Tactical;

    TargetPointMicroOffset offsetter(0xABCDEF0123456789ULL);
    TargetMicroOffsetConfig cfg{};
    const Vector3 cam(0.0f, 1.6f, 0.0f);
    const Vector3 base(0.0f, 1.6f, 10.0f);

    const Vector3 first = offsetter.Apply(0x6001, 1, 17, cam, base, 0.14f, false, cfg);
    const float distFromCenter = (first - base).Size();
    if (!(distFromCenter > 0.0f && distFromCenter <= cfg.hardCapMeters + 1e-5f)) {
        return false;
    }

    // Must remain strictly constant across 50 ticks on the same lock
    for (int i = 0; i < 50; ++i) {
        const Vector3 p = offsetter.Apply(0x6001, 1, 17, cam, base, 0.14f, false, cfg);
        if (!Near(p.X, first.X, 1e-6f) || !Near(p.Y, first.Y, 1e-6f) || !Near(p.Z, first.Z, 1e-6f)) {
            return false;
        }
    }

    // Multipoint edge target must NOT be displaced off the narrow exposed edge
    const Vector3 edgePass = offsetter.Apply(0x6001, 1, 17, cam, base, 0.14f, /*usedMultipointEdge=*/true, cfg);
    if (!Near(edgePass.X, base.X, 1e-6f) || !Near(edgePass.Y, base.Y, 1e-6f)) {
        return false;
    }

    // Switching target refreshes the offset
    const Vector3 second = offsetter.Apply(0x6002, 1, 17, cam, base, 0.14f, false, cfg);
    if (Near(second.X, first.X, 1e-6f) && Near(second.Y, first.Y, 1e-6f)) {
        return false;
    }

    return true;
}

// ============================================================================
// 7. SessionTelemetryGuard (Rolling stats + >5% abrupt tuning jump detection)
// ============================================================================
bool TestSessionTelemetryGuard() {
    using namespace OW::Tactical;

    SessionTelemetryGuard guard;
    guard.RecordReactionMs(150.0f);
    guard.RecordReactionMs(170.0f);
    guard.RecordLockToHeadMs(120.0f);
    guard.RecordShot(true);
    guard.RecordShot(false);
    guard.RecordShot(true);

    SessionTuningSnapshot base{10.0f, 15.0f, 100.0f, 155.0f};
    if (guard.ObserveTuning(base)) return false;

    // 4% tweak (<= 5%) must NOT flag abrupt jump
    SessionTuningSnapshot mild{10.4f, 15.6f, 104.0f, 160.0f};
    if (guard.ObserveTuning(mild)) return false;

    // 8% jump (> 5%) MUST flag abrupt jump on "smooth"
    SessionTuningSnapshot abrupt{10.8f, 15.0f, 100.0f, 155.0f};
    if (!guard.ObserveTuning(abrupt)) return false;

    const auto st = guard.Status();
    if (!st.abruptTuningJumpFlagged ||
        std::string(st.flaggedParameter) != "smooth" ||
        st.maxObservedTuningJumpFraction < 0.079f ||
        !Near(st.rollingReactionMeanMs, 160.0f, 1e-2f) ||
        !Near(st.rollingHeadshotRatio, 2.0f / 3.0f, 1e-3f)) {
        return false;
    }

    return true;
}

// ============================================================================
// 8. Refinement Edge Cases: Narrow Corridor, Takeover Latch, Reaction Bounds,
//    Hero-Swap Re-anchor, Yaw-Seam HitWindow, and Micro-Offset Decoupling
// ============================================================================
bool TestRefinementEdgeCases() {
    using namespace OW;
    using namespace OW::Tactical;

    // 8A. EmbreePeekHoldEngine::ComputeDynamicParkOffset narrow corridor & slider > max
    {
        EmbreePeekHoldConfig cfg{};
        cfg.dynamicParkMarginMinM = 0.25f;
        cfg.dynamicParkMarginMaxM = 0.85f;
        cfg.baseParkMarginM = 0.30f;
        // Narrow doorway (0.10m < min 0.25m) MUST clamp to <= 0.10m (never punch opposite wall)
        const float narrow = EmbreePeekHoldEngine::ComputeDynamicParkOffset(5.0f, 0.10f, cfg);
        if (!(narrow >= 0.0f && narrow <= 0.101f)) return false;

        // Inverted min > max from high UI slider must NOT UB and must return valid finite offset
        cfg.dynamicParkMarginMinM = 1.20f;
        cfg.dynamicParkMarginMaxM = 0.85f;
        const float highSlider = EmbreePeekHoldEngine::ComputeDynamicParkOffset(2.0f, 1.50f, cfg);
        if (!std::isfinite(highSlider) || highSlider < 1.19f || highSlider > 1.50f) return false;
    }

    // 8B. EmbreePeekHoldEngine staleness reset (>500ms gap clears wasFullSwing)
    {
        EmbreePeekHoldEngine engine;
        EmbreePeekHoldConfig cfg{};
        TargetCandidate c{};
        c.valid = true;
        c.tier = VisibilityTier::Engageable;
        c.entityKey = 0x7701;
        c.actorGeneration = 1;
        c.visibilityCapabilities = ResolveModeVisibilityCapabilities(VisibilityPolicy::HybridEmbreeWorld);
        c.exposureRatioMeasured = true;
        c.multipointExposureRatio = 0.80f; // Clearly exposed -> latches wasFullSwing
        const auto dFull = engine.Evaluate(c, 1000, false, 0.85f, cfg);
        if (dFull.classification != PeekBehaviorClass::FullSwingRelease) return false;

        // 700ms unobserved gap -> stale latch cleared -> brief low-exposure peek suppressed again
        c.multipointExposureRatio = 0.15f;
        const auto dAfterGap = engine.Evaluate(c, 1700, false, 0.85f, cfg);
        if (dAfterGap.classification != PeekBehaviorClass::ShoulderPeekHold || !dAfterGap.suppressPull) {
            return false;
        }
    }

    // 8C. InitiationTakeoverGate per-target latch survives zero human residual after handoff
    {
        IntentEngineConfig iCfg{};
        iCfg.noiseFloorDeg = 0.01f;
        IntentEngine intent(iCfg);
        InitiationTakeoverGate gate;
        InitiationTakeoverConfig cfg{};
        cfg.minSpeedDegPerSec = 18.0f;
        cfg.alignmentThreshold = 0.65f;
        cfg.takeoverFovDeg = 12.0f;

        uint64_t tUs = 1000000ULL;
        float yaw = 0.0f;
        intent.ObserveCamera(tUs, yaw, 0.0f, 1, false);
        for (int i = 1; i <= 10; ++i) {
            tUs += 10000ULL;
            yaw += 0.6f;
            intent.ObserveCamera(tUs, yaw, 0.0f, 1, false);
        }
        const auto d1 = gate.Evaluate(intent, 8.0f, 0.0f, 8.0f, tUs, 1000.0f, 1000.0f, cfg, nullptr, 0x8801, 1);
        if (!d1.engaged || !gate.IsLatchedFor(0x8801, 1)) return false;

        // Player hand stops moving (zero residual) -> latch MUST keep B->C engaged for same target
        // AND replay cached A->B initiation prefix so fast 300Hz updates never starve the 1kHz backend.
        intent.Reset();
        tUs += 50000ULL;
        intent.ObserveCamera(tUs, yaw, 0.0f, 1, true);
        Humanizer::HumanizerMacroCommand latchedCmd{};
        const auto d2 = gate.Evaluate(intent, 4.0f, 0.0f, 4.0f, tUs, 1000.0f, 1000.0f, cfg, &latchedCmd, 0x8801, 1);
        if (!d2.engaged || latchedCmd.initiationSampleCount < 5) return false;

        // Switching target key MUST clear latch and re-evaluate (zero motion -> disengaged)
        const auto d3 = gate.Evaluate(intent, 4.0f, 0.0f, 4.0f, tUs + 10000ULL, 1000.0f, 1000.0f, cfg, nullptr, 0x8802, 1);
        if (d3.engaged || gate.IsLatchedFor(0x8801, 1)) return false;

        // Pre-latch tiny target error (< microAdjustThresholdDeg) must stay hands-off
        // even with fast hand motion (aligned with AbCurvesFullBackend::EvaluateStaticTakeoverGate).
        intent.Reset();
        tUs = 2000000ULL;
        yaw = 0.0f;
        intent.ObserveCamera(tUs, yaw, 0.0f, 1, false);
        for (int i = 1; i <= 10; ++i) {
            tUs += 10000ULL;
            yaw += 0.6f;
            intent.ObserveCamera(tUs, yaw, 0.0f, 1, false);
        }
        const auto dTinyErr = gate.Evaluate(intent, 0.5f, 0.0f, 0.5f, tUs, 1000.0f, 1000.0f, cfg, nullptr, 0x8803, 1);
        if (dTinyErr.engaged || !dTinyErr.handsOffMicroAdjust) return false;
    }

    // 8D. RandomizedReactionGate widens bounds for customized slider means
    {
        RandomizedReactionConfig rCfg{};
        rCfg.enabled = true;
        rCfg.standardMeanMs = 320.0f;
        rCfg.standardSigmaMs = 30.0f;
        const auto preCfg = RandomizedReactionGate::ToPreAimConfig(rCfg);
        if (!(preCfg.standardMaxMs > 320.0f && preCfg.standardMinMs < 320.0f)) return false;
    }

    // 8E. SessionTelemetryGuard lobby (heroId=0) -> match entry & hero-swap re-anchor cleanly
    {
        SessionTelemetryGuard guard;
        SessionTuningSnapshot lobby{ 12.0f, 18.0f, 100.0f, 155.0f, 0ULL };
        SessionTuningSnapshot heroA{ 8.0f, 12.0f, 100.0f, 155.0f, 0x101ULL };
        SessionTuningSnapshot heroB{ 20.0f, 22.0f, 100.0f, 155.0f, 0x202ULL };
        if (guard.ObserveTuning(lobby)) return false;
        if (guard.ObserveTuning(heroA)) return false;
        if (guard.ObserveTuning(heroB)) return false;
        if (guard.Status().abruptTuningJumpFlagged) return false;
    }

    // 8F. HitWindowAngleInside wraps across +/-pi yaw seam cleanly
    {
        const Vector3 cam(0.0f, 1.6f, 0.0f);
        const Vector3 aimPt(0.0f, 1.6f, -10.0f); // yaw ~ +/-pi
        const Vector3 viewAngle(0.0f, 3.135f, 0.0f);
        const Vector3 targetAngle(0.0f, -3.135f, 0.0f); // 0.013 rad away across seam
        if (!OW::HitWindowAngleInside(viewAngle, targetAngle, cam, aimPt, 0.25f)) return false;
    }

    // 8G. AirborneTacticalPolicy ledge-drop secondary -Y probe re-projects X/Z + pit fallback
    {
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        // High takeoff ledge: x in [-2, 1], y = 5.0, z in [8, 12]
        AppendQuad(verts, indices, {-2.0f, 5.0f, 8.0f}, {1.0f, 5.0f, 8.0f}, {1.0f, 5.0f, 12.0f}, {-2.0f, 5.0f, 12.0f});
        // Lower destination floor: x in [1, 10], y = 0.0, z in [8, 12]
        AppendQuad(verts, indices, {1.0f, 0.0f, 8.0f}, {10.0f, 0.0f, 8.0f}, {10.0f, 0.0f, 12.0f}, {1.0f, 0.0f, 12.0f});
        EmbreeWorld::EmbreeWorldScene world;
        if (!world.LoadFromTriangles(verts, indices, 0x0688, "ledge_drop_test")) return false;
        const auto scene = world.Snapshot();
        if (!scene || !scene->Valid()) return false;

        WeaponSpec hitscanSpec{};
        hitscanSpec.aimClass = AimClass::HitscanSingle;
        AirborneTacticalPolicy air(0x1234ULL);
        AirbornePolicyConfig aCfg{};
        aCfg.hitscanSingleHoldLandingProb = 1.0f;

        TargetCandidate c{};
        c.valid = true;
        c.tier = VisibilityTier::Engageable;
        c.entityKey = 0x9101;
        c.actorGeneration = 1;
        c.weaponSpec = &hitscanSpec;
        c.visibilityCapabilities = ResolveModeVisibilityCapabilities(VisibilityPolicy::HybridEmbreeWorld);
        c.entitySnapshot.pos = Vector3(0.0f, 5.2f, 10.0f);
        c.rawAimPoint = Vector3(0.0f, 6.6f, 10.0f);
        c.motion.kind = EntityMotionState::Kind::AirborneRising;
        c.motion.isBallistic = true;
        c.motion.worldVelocity = Vector3(5.5f, 3.5f, 0.0f);

        const Vector3 cam(0.0f, 6.0f, 0.0f);
        const auto dec = air.Evaluate(c, 1000, scene.get(), aCfg, nullptr, &cam);
        if (!dec.active || dec.mode != AirborneTacticalMode::PreHoldLanding || !dec.overrideAimPoint) return false;
        // Ledge-only tLand (~0.45s) would have stopped X near ~2.5m; re-projected drop to y=0 (~1.0s) must reach >4.5m!
        if (!Near(dec.groundY, 0.0f, 0.05f) || dec.tacticalAimPoint.X < 4.5f) return false;

        // Jumping in -X direction off the ledge into an open pit (no floor below x < -2) -> NormalTrackFallback
        TargetCandidate pitCand = c;
        pitCand.entityKey = 0x9102;
        pitCand.entitySnapshot.pos = Vector3(-1.5f, 5.2f, 10.0f);
        pitCand.rawAimPoint = Vector3(-1.5f, 6.6f, 10.0f);
        pitCand.motion.worldVelocity = Vector3(-5.5f, 3.5f, 0.0f);
        const auto pitDec = air.Evaluate(pitCand, 1000, scene.get(), aCfg, nullptr, &cam);
        if (pitDec.mode != AirborneTacticalMode::NormalTrackFallback || pitDec.overrideAimPoint) return false;
    }

    // 8H. EmbreePeekHoldEngine corridor width probe anchored at exact corner (not bodyMargin-shifted aimPoint)
    {
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        // Opposite corridor wall at x = 1.60m (0.60m clear span from exact corner at x = 1.00m)
        AppendQuad(verts, indices, {1.60f, 0.0f, 8.0f}, {1.60f, 4.0f, 8.0f}, {1.60f, 4.0f, 12.0f}, {1.60f, 0.0f, 12.0f});
        EmbreeWorld::EmbreeWorldScene world;
        if (!world.LoadFromTriangles(verts, indices, 0x0688, "corridor_width_test")) return false;
        const auto scene = world.Snapshot();
        if (!scene || !scene->Valid()) return false;

        EmbreePeekHoldEngine peek;
        EmbreePeekHoldConfig pCfg{};
        pCfg.dynamicParkMarginMinM = 0.25f;
        pCfg.dynamicParkMarginMaxM = 0.85f;
        pCfg.baseParkMarginM = 0.30f;

        TargetCandidate c{};
        c.valid = true;
        c.tier = VisibilityTier::PreAim;
        c.preAimPhase = PreAimPhase::Positioning;
        c.preAimParkPointValid = true;
        c.entityKey = 0x9201;
        c.actorGeneration = 1;
        c.visibilityCapabilities = ResolveModeVisibilityCapabilities(VisibilityPolicy::HybridEmbreeWorld);
        c.rawAimPoint = Vector3(0.0f, 1.5f, 10.0f);
        c.peekDistanceMeters = 1.00f; // Exact corner at x = 1.00m
        c.aimPoint = Vector3(1.40f, 1.5f, 10.0f); // Already shifted by 0.40m bodyMargin!
        c.motion.worldVelocity = Vector3(3.0f, 0.0f, 0.0f);
        const Vector3 cam(0.5f, 1.5f, 0.0f);
        const auto pDec = peek.Evaluate(c, 1000, false, 0.85f, pCfg, scene.get(), &cam);
        // Free span from x=1.02 to x=1.60 is 0.58m -> minus 0.15m margin = ~0.43m (NOT 0.05m from x=1.40!).
        if (!pDec.overrideParkPoint || pDec.computedParkOffsetMeters < 0.35f ||
            pDec.adjustedParkPoint.X > 1.50f) {
            return false;
        }
    }

    // 8I. Non-blocking Reaper reload-cancel state machine (enabled + ammo-refill guards) & Flick2nd Stage-1 in-hitbox stop invariant
    {
        OW::AimControl::ReaperReloadCancelState rs{};
        OW::AimControl::ReaperReloadCancelInput in{};
        in.workersAndCameraReady = true;
        in.connected = true;
        in.isReaper = true;
        in.isReloading = true;
        in.connectionEpoch = 10;
        in.outputTransitionEpoch = 3;
        in.outputTransitionMatchesPending = true;
        in.nowMs = 1000;

        // Default enabled == false MUST NEVER arm or pulse Melee even when Reaper is reloading!
        if (in.enabled || in.delayMs != 550ULL) return false;
        if (OW::AimControl::StepReaperReloadCancel(rs, in) || rs.pending || rs.firedForReload) return false;
        in.nowMs = 1700;
        if (OW::AimControl::StepReaperReloadCancel(rs, in) || rs.pending || rs.firedForReload) return false;

        // Enable AutoSkill: Tick 0 arms 550ms timer, does NOT pulse immediately
        in.enabled = true;
        in.nowMs = 1000;
        if (OW::AimControl::StepReaperReloadCancel(rs, in) || !rs.pending) return false;
        // Tick +250ms: still waiting
        in.nowMs = 1250;
        if (OW::AimControl::StepReaperReloadCancel(rs, in) || !rs.pending) return false;
        // Reload aborted at 260ms -> cancels cleanly without pulsing
        in.nowMs = 1260;
        in.isReloading = false;
        if (OW::AimControl::StepReaperReloadCancel(rs, in) || rs.pending || rs.firedForReload) return false;

        // Empty-gun reload (ammoKnown=true, currentAmmo=0): at >=550ms MUST hold pending WITHOUT pulsing
        // until OW2 refills ammo (currentAmmo > 0), preventing infinite empty-gun reload-cancel loops!
        in.isReloading = true;
        in.ammoKnown = true;
        in.currentAmmo = 0;
        in.nowMs = 2000;
        if (OW::AimControl::StepReaperReloadCancel(rs, in) || !rs.pending) return false;
        in.nowMs = 2550;
        if (OW::AimControl::StepReaperReloadCancel(rs, in) || !rs.pending || rs.firedForReload) return false;
        in.nowMs = 2620;
        in.currentAmmo = 8; // Ammo refilled!
        if (!OW::AimControl::StepReaperReloadCancel(rs, in) || !rs.firedForReload || rs.pending) return false;
        in.nowMs = 2700;
        if (OW::AimControl::StepReaperReloadCancel(rs, in)) return false; // No duplicate!

        // Reload ends and starts again -> epoch mismatch mid-wait cancels cleanly
        in.isReloading = false;
        in.ammoKnown = false;
        in.currentAmmo = -1;
        in.nowMs = 2800;
        if (OW::AimControl::StepReaperReloadCancel(rs, in)) return false;
        in.isReloading = true;
        in.nowMs = 3000;
        if (OW::AimControl::StepReaperReloadCancel(rs, in) || !rs.pending) return false;
        in.nowMs = 3600;
        in.outputTransitionMatchesPending = false;
        if (OW::AimControl::StepReaperReloadCancel(rs, in) || rs.pending) return false;

        // Flick2nd Stage-1 (twoStageActive && !twoStageTriggerOpen) MUST NOT halt inside hitbox
        if (OW::AimControl::ShouldApplyFlickInHitboxStop(
                /*twoStageActive=*/true, /*twoStageTriggerOpen=*/false,
                /*contactBeforeMove=*/true, /*willFireFromContact=*/false,
                /*stopAssistInsideHitbox=*/true, /*ordinaryFlick=*/false, true)) {
            return false;
        }
        // Flick2nd Stage-2 (twoStageTriggerOpen == true) MUST honor stopAssistInsideHitbox
        if (!OW::AimControl::ShouldApplyFlickInHitboxStop(
                /*twoStageActive=*/true, /*twoStageTriggerOpen=*/true,
                /*contactBeforeMove=*/true, /*willFireFromContact=*/false,
                /*stopAssistInsideHitbox=*/true, /*ordinaryFlick=*/false, true)) {
            return false;
        }
    }

    // 8J. Delayed-shot timeout & Tracking SingleShot fire-gate invariants
    {
        // Delayed timeout MUST NOT blind-fire when crosshair is off target (hitBeforeMove == false)
        if (OW::AimControl::ShouldFireDelayedTimeout(false, true, true, false, true, true, true)) {
            return false;
        }
        // Delayed timeout MUST NOT fire during Flick2nd Stage 1 (stageAllows == false)
        if (OW::AimControl::ShouldFireDelayedTimeout(false, true, true, true, false, true, true)) {
            return false;
        }
        // Delayed timeout MUST NOT fire when weapon charge/ammo gate fails
        if (OW::AimControl::ShouldFireDelayedTimeout(false, true, true, true, true, false, true)) {
            return false;
        }
        // Delayed timeout fires when ALL gates pass
        if (!OW::AimControl::ShouldFireDelayedTimeout(false, true, true, true, true, true, true)) {
            return false;
        }
        // Tracking SingleShot MUST respect charge & ammo gate
        if (OW::AimControl::ShouldFireTrackingSingleShot(true, true, true, false)) {
            return false;
        }
        if (!OW::AimControl::ShouldFireTrackingSingleShot(true, true, true, true)) {
            return false;
        }
    }

    // 8K. Close-Range / AutoMelee gate + debounce, TargetDelay hold-fire gate,
    //     Secondary Triggerbot cadence action index, and non-blocking AntiAFK state machine
    {
        // Tracking hold-fire MUST NOT engage prematurely while waiting on TargetDelayReady
        if (OW::AimControl::ShouldHoldTrackingFire(true, /*targetDelayReady=*/false, true, true, true)) {
            return false;
        }
        if (!OW::AimControl::ShouldHoldTrackingFire(true, /*targetDelayReady=*/true, true, true, true)) {
            return false;
        }

        // Secondary Triggerbot (triggerbot2) always resolves weapon cadence/charge on action 1 (Secondary)
        if (OW::AimControl::ResolveTriggerAttackAction(/*secondary=*/false, 0) != 0 ||
            OW::AimControl::ResolveTriggerAttackAction(/*secondary=*/false, 1) != 1 ||
            OW::AimControl::ResolveTriggerAttackAction(/*secondary=*/true, 0) != 1 ||
            OW::AimControl::ResolveTriggerAttackAction(/*secondary=*/true, 1) != 1) {
            return false;
        }

        // Non-blocking AntiAFK: pulses on session entry, suppresses across 300Hz ticks, pulses at +1000ms
        OW::AimControl::AntiAfkState afk{};
        if (OW::AimControl::StepAntiAfk(afk, /*enabled=*/false, true, true, 7, 1000)) return false;
        if (!OW::AimControl::StepAntiAfk(afk, /*enabled=*/true, true, true, 7, 1000)) return false;
        if (OW::AimControl::StepAntiAfk(afk, /*enabled=*/true, true, true, 7, 1003)) return false;
        if (OW::AimControl::StepAntiAfk(afk, /*enabled=*/true, true, true, 7, 1999)) return false;
        if (!OW::AimControl::StepAntiAfk(afk, /*enabled=*/true, true, true, 7, 2000)) return false;
        // Connection epoch change re-initializes cleanly
        if (!OW::AimControl::StepAntiAfk(afk, /*enabled=*/true, true, true, 8, 2100)) return false;
        // Disabling clears session state
        if (OW::AimControl::StepAntiAfk(afk, /*enabled=*/false, true, true, 8, 2200)) return false;
        if (afk.initializedForSession) return false;

        // Close-Range / AutoMelee safety & 500ms non-blocking debounce
        OW::AimControl::CloseRangeMeleeState meleeState{};
        auto makeValidMeleeInput = []() {
            OW::AimControl::CloseRangeMeleeInput m{};
            m.autoMeleeEnabled = true;
            m.workersAndCameraReady = true;
            m.connected = true;
            m.connectionEpoch = 42;
            m.candidateValid = true;
            m.targetAlive = true;
            m.targetIsEnemy = true;
            m.targetIsVentureBurrowed = false;
            m.candidateEngageable = true;
            m.reactionRemainingMs = 0.0f;
            m.autoFireGateAllowed = true;
            m.targetHealth = 28.0f;
            m.meleeHealthThreshold = 30.0f;
            m.trueEnemyDistance = 2.6f;
            m.meleeDistanceThreshold = 3.0f;
            m.nowMs = 5000;
            m.cooldownMs = 500ULL;
            return m;
        };

        // 1) Never melee a low-HP teammate (e.g. Support healing ally within 3m)
        {
            auto m = makeValidMeleeInput();
            m.targetIsEnemy = false;
            if (OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
        }
        // 2) Never punch walls in PreAim (!candidateEngageable) or ReactionDelayGate (>0ms) or !autoFireGateAllowed
        {
            auto m = makeValidMeleeInput();
            m.candidateEngageable = false;
            if (OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
            m = makeValidMeleeInput();
            m.reactionRemainingMs = 45.0f;
            if (OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
            m = makeValidMeleeInput();
            m.autoFireGateAllowed = false;
            if (OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
        }
        // 3) Never punch burrowed Venture or dead/0-HP or NaN/out-of-range enemy (e.g. PreHoldLanding floor spot closer than airborne enemy)
        {
            auto m = makeValidMeleeInput();
            m.targetIsVentureBurrowed = true;
            if (OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
            m = makeValidMeleeInput();
            m.targetHealth = 0.0f;
            if (OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
            m = makeValidMeleeInput();
            m.trueEnemyDistance = 4.2f; // Airborne enemy at 4.2m even if floor landing point was 2.5m
            if (OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
            m = makeValidMeleeInput();
            m.trueEnemyDistance = std::numeric_limits<float>::quiet_NaN();
            if (OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
        }
        // 4) Valid enemy triggers once, then debounces for 500ms (zero 10ms Sleep spam at 300Hz)
        {
            auto m = makeValidMeleeInput();
            if (!OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
            m.nowMs = 5003;
            if (OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
            m.nowMs = 5499;
            if (OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
            m.nowMs = 5500;
            if (!OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
            // New connectionEpoch clears debounce immediately
            m.connectionEpoch = 43;
            m.nowMs = 5510;
            if (!OW::AimControl::StepCloseRangeMelee(meleeState, m)) return false;
        }
    }

    // 8L. Parabolic HeroSkill multi-chord Embree LoS: clears waist-high cover while rejecting indoor ceilings
    {
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        // Waist-high wall at z = 9.0m, y in [0.0, 1.35m] (blocks straight line from y=1.5 to y=1.0 at z=18m)
        AppendQuad(verts, indices,
            {-4.0f, 0.0f, 9.0f}, {4.0f, 0.0f, 9.0f}, {4.0f, 1.35f, 9.0f}, {-4.0f, 1.35f, 9.0f});
        EmbreeWorld::EmbreeWorldScene lowCoverWorld;
        if (!lowCoverWorld.LoadFromTriangles(verts, indices, 0x0689, "parabolic_skill_low_cover")) return false;
        const auto lowCoverScene = lowCoverWorld.Snapshot();
        if (!lowCoverScene || !lowCoverScene->Valid()) return false;

        const Vector3 source(0.0f, 1.5f, 0.0f);
        const Vector3 targetPt(0.0f, 1.0f, 18.0f);
        // Straight-line segment MUST be blocked by the waist-high wall at z=9m (y_line(0.5) = 1.25m < 1.35m)
        if (!lowCoverScene->IsSegmentOccluded(source, targetPt)) return false;

        // Parabolic grenade (v=25 m/s, g=9.84 m/s^2 -> T ~= 0.73s, arch ~= 0.65m, midpoint y ~= 1.90m > 1.35m)
        const auto overWallPlan = OW::TrajectoryRay::BuildParabolicChordPlan(
            source, targetPt, Vector3(0.0f, 0.0f, 0.0f), 25.0f, 9.84f, targetPt);
        if (overWallPlan.segmentCount < 2) return false;
        bool overWallOccluded = false;
        for (uint8_t s = 0; s < overWallPlan.segmentCount; ++s) {
            if (lowCoverScene->IsSegmentOccluded(overWallPlan.segments[s].first, overWallPlan.segments[s].second)) {
                overWallOccluded = true;
                break;
            }
        }
        if (overWallOccluded) return false; // Over-cover parabolic grenade arc MUST pass!

        // Add low indoor ceiling at y = 1.75m across z in [4.0, 14.0]: parabolic arc MUST be blocked!
        AppendQuad(verts, indices,
            {-4.0f, 1.75f, 4.0f}, {4.0f, 1.75f, 4.0f}, {4.0f, 1.75f, 14.0f}, {-4.0f, 1.75f, 14.0f});
        EmbreeWorld::EmbreeWorldScene indoorWorld;
        if (!indoorWorld.LoadFromTriangles(verts, indices, 0x068A, "parabolic_skill_ceiling")) return false;
        const auto indoorScene = indoorWorld.Snapshot();
        if (!indoorScene || !indoorScene->Valid()) return false;

        bool ceilingOccluded = false;
        for (uint8_t s = 0; s < overWallPlan.segmentCount; ++s) {
            if (indoorScene->IsSegmentOccluded(overWallPlan.segments[s].first, overWallPlan.segments[s].second)) {
                ceilingOccluded = true;
                break;
            }
        }
        if (!ceilingOccluded) return false; // Indoor ceiling MUST block parabolic skill throw!
    }

    return true;
}

}  // namespace

int main() {
    std::cout << "[1/8] Testing AirborneTacticalPolicy (30-jump HitscanSingle mix, !isBallistic, Genji)...\n";
    if (!TestAirborneTacticalPolicy()) return Fail("TestAirborneTacticalPolicy");

    std::cout << "[2/8] Testing EmbreePeekHoldEngine (Shoulder Peek vs Full Swing, Dynamic Park, TTV)...\n";
    if (!TestEmbreePeekHoldEngine()) return Fail("TestEmbreePeekHoldEngine");

    std::cout << "[3/8] Testing PostKillInertiaController (90-160ms glide & immediate reverse yield)...\n";
    if (!TestPostKillInertiaController()) return Fail("TestPostKillInertiaController");

    std::cout << "[4/8] Testing RandomizedReactionGate & PreAim::ReactionDelayGate...\n";
    if (!TestRandomizedReactionGate()) return Fail("TestRandomizedReactionGate");

    std::cout << "[5/8] Testing InitiationTakeoverGate (aligned A->B vs micro-adjust/oscillation)...\n";
    if (!TestInitiationTakeoverGate()) return Fail("TestInitiationTakeoverGate");

    std::cout << "[6/8] Testing TargetPointMicroOffset (constant per lock & bounded)...\n";
    if (!TestTargetPointMicroOffset()) return Fail("TestTargetPointMicroOffset");

    std::cout << "[7/8] Testing SessionTelemetryGuard (rolling baseline & >5% jump flag)...\n";
    if (!TestSessionTelemetryGuard()) return Fail("TestSessionTelemetryGuard");

    std::cout << "[8/8] Testing Refinement Edge Cases (corridor clamp, latch, reaction bounds, hero swap, yaw seam)...\n";
    if (!TestRefinementEdgeCases()) return Fail("TestRefinementEdgeCases");

    std::cout << "PASS V3TacticalEmbreeSelfTest (8/8)\n";
    return EXIT_SUCCESS;
}
