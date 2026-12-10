#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "Features/aim/tactical/KinematicTailController.hpp"
#include "Features/aim/tactical/TacticalPolicyEngine.hpp"
#include "Features/humanizer/AbCurvesFullBackend.hpp"
#include "Game/BehaviorPreset.hpp"
#include "Game/IntentEngine.hpp"
#include "output/MicroTickOutputPacer.hpp"

Memory::~Memory() = default;

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << '\n';
        ++g_failures;
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

constexpr float kPi = 3.14159265358979323846f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kDegToRad = kPi / 180.0f;

std::string LocateRealAbCurvesDll() {
    namespace fs = std::filesystem;
    if (const char* envPath = std::getenv("ABCURVES_DLL_PATH"); envPath && envPath[0] != '\0') {
        std::error_code ec;
        if (fs::exists(envPath, ec))
            return std::string(envPath);
    }
    const std::vector<std::string> candidates = {
        "abcurves.dll",
        "../abcurves.dll",
        "../../abcurves.dll",
        "../../../un-dma-v3/build/Release/abcurves.dll",
        "../../../../un-dma-v3/build/Release/abcurves.dll",
        "D:/Desktop/SenseZen/ECS_O/01_PRODUCTS/un-dma-v3/build/Release/abcurves.dll"
    };
    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::exists(c, ec))
            return fs::weakly_canonical(c, ec).string();
    }
    return {};
}

// ============================================================================
// 1. TrackingRelease: C1 Hermite smoothness, jerk drop vs hard freeze,
//    analytic displacement cap <= postReleaseMaxDeg, and exit exclusions.
// ============================================================================
void TestTrackingReleaseHermiteAndExclusions() {
    using namespace OW;
    using namespace OW::Tactical;
    using namespace OW::Remake;

    KinematicTailController ctrl(0xA1B2C3D4ULL);
    TailMotionConfig cfg{};
    cfg.postReleaseEnabled = true;
    cfg.postReleaseAlpha = 0.55f;
    cfg.postReleaseDurationMs = 42.0f;
    cfg.postReleaseMaxDeg = 0.55f;

    // Feed steady 4.0 rad/s (~229 deg/s) yaw tracking at 300Hz for 60ms.
    // Raw uncapped displacement = 0.5 * 0.55 * 229.18 * 0.042 = 2.647 deg >> 0.55 deg,
    // so analytic alpha scaling MUST activate cleanly without cliff truncation.
    uint64_t tsUs = 1000000ULL;
    for (int i = 0; i < 20; ++i) {
        tsUs += 3333ULL;
        ctrl.ObserveDispatchedAngularDelta(Vector3(0.0f, 4.0f * 0.003333f, 0.0f), tsUs);
    }
    CHECK(ctrl.HasObservedVelocity());
    CHECK(std::fabs(ctrl.CurrentTrackedVelocityRadPerSec().Y - 4.0f) < 0.25f);

    // Check all exit exclusions BEFORE running the valid release.
    {
        TailExitEligibility parked{};
        parked.fromPreAimParked = true;
        CHECK(!ctrl.BeginTrackingRelease(5000, tsUs, cfg, parked));
        CHECK(!ctrl.Active());

        TailExitEligibility deadzone{};
        deadzone.fromStationaryOrDeadzone = true;
        CHECK(!ctrl.BeginTrackingRelease(5000, tsUs, cfg, deadzone));
        CHECK(!ctrl.Active());

        TailExitEligibility inBox{};
        inBox.fromInsideHitboxStop = true;
        CHECK(!ctrl.BeginTrackingRelease(5000, tsUs, cfg, inBox));
        CHECK(!ctrl.Active());

        TailExitEligibility abnormal{};
        abnormal.abnormalExit = true;
        CHECK(!ctrl.BeginTrackingRelease(5000, tsUs, cfg, abnormal));
        CHECK(!ctrl.Active());

        TailExitEligibility notKeyRelease{};
        notKeyRelease.normalKeyRelease = false;
        CHECK(!ctrl.BeginTrackingRelease(5000, tsUs, cfg, notKeyRelease));
        CHECK(!ctrl.Active());

        TailMotionConfig disabledCfg = cfg;
        disabledCfg.postReleaseEnabled = false;
        CHECK(!ctrl.BeginTrackingRelease(5000, tsUs, disabledCfg, TailExitEligibility{}));
        CHECK(!ctrl.Active());
    }

    // Valid active key release: zero visual lag, analytically scaled alpha, C1 Hermite curve.
    const uint64_t tStart = 5000ULL;
    CHECK(ctrl.BeginTrackingRelease(tStart, tsUs, cfg, TailExitEligibility{}));
    CHECK(ctrl.Active());
    CHECK(ctrl.ActiveProfile() == TailProfile::TrackingRelease);
    CHECK(ctrl.SubmitFenceMs() == 0.0f);
    CHECK(ctrl.EffectiveAlpha() < cfg.postReleaseAlpha); // Analytically scaled down

    const float vBeforeRelease = ctrl.CurrentTrackedVelocityRadPerSec().Y;
    const float initVelY = ctrl.ActiveInitialVelocityRadPerSec().Y;
    CHECK(initVelY > 0.0f);
    IntentFrameSnapshot quietSnap{};
    quietSnap.residualValid = true;
    quietSnap.residualNormDeg = 0.0f;

    // Duplicate same-ms poll at tStart must emit 0 (no double emission).
    const auto s0 = ctrl.Step(tStart, 0.003f, quietSnap);
    CHECK(s0.active && !s0.inSubmitFence && std::fabs(s0.angularDeltaRad.Y) < 1e-6f);

    float totalYawRad = 0.0f;
    float prevVelY = initVelY;
    float prevAccel = 0.0f;
    float maxJerk = 0.0f;
    float maxVelDropPerStep = 0.0f;
    float lastActiveVelY = prevVelY;
    bool terminated = false;

    for (uint64_t elapsed = 3; elapsed <= 60; elapsed += 3) {
        const auto st = ctrl.Step(tStart + elapsed, 0.003f, quietSnap);
        if (!st.active) {
            terminated = true;
            break;
        }
        CHECK(!st.inSubmitFence);
        CHECK(std::isfinite(st.angularDeltaRad.Y) && st.angularDeltaRad.Y >= 0.0f);
        CHECK(st.angularVelRadPerSec.Y <= prevVelY + 1e-5f); // Strictly monotonic deceleration
        const float drop = prevVelY - st.angularVelRadPerSec.Y;
        const float accel = -drop / 0.003f;
        const float jerk = std::fabs(accel - prevAccel) / 0.003f;
        maxJerk = (std::max)(maxJerk, jerk);
        prevAccel = accel;
        maxVelDropPerStep = (std::max)(maxVelDropPerStep, drop);
        prevVelY = st.angularVelRadPerSec.Y;
        lastActiveVelY = st.angularVelRadPerSec.Y;
        totalYawRad += st.angularDeltaRad.Y;
    }

    CHECK(terminated);
    const float totalYawDeg = totalYawRad * kRadToDeg;
    // Analytically capped <= postReleaseMaxDeg without cliff truncation (reaches ~95-100% of cap).
    CHECK(totalYawDeg <= cfg.postReleaseMaxDeg + 1e-3f);
    CHECK(totalYawDeg >= cfg.postReleaseMaxDeg * 0.88f);
    // Final active tick approaches 0 smoothly (C1 zero-slope landing, no cliff!).
    CHECK(lastActiveVelY < initVelY * 0.05f);
    // Peak angular jerk and per-step drop are dramatically lower than an instant 1-frame freeze.
    const float hardFreezeJerk = vBeforeRelease / (0.003f * 0.003f);
    CHECK(maxJerk < hardFreezeJerk * 0.20f);
    CHECK(maxVelDropPerStep < vBeforeRelease * 0.25f);

    // Regression: realistic 300Hz alternating (3, 3, 4 ms) integer-ms cadence with dtSec=0.00333s
    // MUST telescope exact Hermite integral without dropping slices on 4ms rounding ticks.
    CHECK(ctrl.BeginTrackingRelease(9000ULL, tsUs, cfg, TailExitEligibility{}));
    float total300HzYawRad = 0.0f;
    uint64_t tCur = 9000ULL;
    for (int stepIdx = 0; stepIdx < 20; ++stepIdx) {
        const uint64_t stepMs = (stepIdx % 3 == 2) ? 4ULL : 3ULL;
        tCur += stepMs;
        const auto st = ctrl.Step(tCur, 0.003333f, quietSnap);
        if (!st.active)
            break;
        total300HzYawRad += st.angularDeltaRad.Y;
    }
    const float total300HzYawDeg = total300HzYawRad * kRadToDeg;
    CHECK(total300HzYawDeg <= cfg.postReleaseMaxDeg + 1e-3f);
    CHECK(total300HzYawDeg >= cfg.postReleaseMaxDeg * 0.97f);
}

// ============================================================================
// 2. PostFireFollowThrough: 4-8ms mandatory fence, pre-fire 15-35ms velocity
//    freeze (recoil immunity), pitch recoil scale, and 30ms kill upgrade.
// ============================================================================
void TestPostFireFenceRecoilScaleAndKillUpgrade() {
    using namespace OW;
    using namespace OW::Tactical;
    using namespace OW::Remake;

    KinematicTailController ctrl(0x13572468ULL);

    // Phase A: 0..36ms steady diagonal flick (yaw = +3.0 rad/s, pitch = +2.0 rad/s).
    uint64_t tsUs = 2000000ULL;
    for (int i = 0; i < 12; ++i) {
        tsUs += 3000ULL;
        ctrl.ObserveDispatchedAngularDelta(
            Vector3(2.0f * 0.003f, 3.0f * 0.003f, 0.0f), tsUs);
    }
    // Phase B: last 12ms before shot -> violent upward recoil jump (pitch = -18.0 rad/s, yaw = 0).
    for (int i = 0; i < 4; ++i) {
        tsUs += 3000ULL;
        ctrl.ObserveDispatchedAngularDelta(
            Vector3(-18.0f * 0.003f, 0.0f, 0.0f), tsUs);
    }

    // Verify fence clamping to mandatory [4, 8] ms range.
    TailMotionConfig lowFenceCfg{};
    lowFenceCfg.postFireSubmitFenceMs = 0.0f; // Must clamp up to 4.0ms
    CHECK(ctrl.BeginPostFireFollowThrough(10000, tsUs, lowFenceCfg, 0xBEEF, 1));
    CHECK(ctrl.SubmitFenceMs() >= 4.0f && ctrl.SubmitFenceMs() <= 8.0f);
    ctrl.Abort();

    TailMotionConfig highFenceCfg{};
    highFenceCfg.postFireSubmitFenceMs = 20.0f; // Must clamp down to 8.0ms
    CHECK(ctrl.BeginPostFireFollowThrough(10000, tsUs, highFenceCfg, 0xBEEF, 1));
    CHECK(ctrl.SubmitFenceMs() >= 4.0f && ctrl.SubmitFenceMs() <= 8.0f);
    ctrl.Abort();

    // Standard PostFireFollowThrough with 5ms fence & 0.35 pitch recoil scale.
    TailMotionConfig cfg{};
    cfg.postFireEnabled = true;
    cfg.postFireSubmitFenceMs = 5.0f;
    cfg.postFireAlpha = 0.32f;
    cfg.postFireDurationMs = 45.0f;
    cfg.postFirePitchRecoilScale = 0.35f;
    cfg.postFireMaxDeg = 1.50f;
    cfg.postKillEnabled = true;
    cfg.postKillLagMinMs = 90.0f;
    cfg.postKillLagMaxMs = 150.0f;
    cfg.postKillDecayTauMs = 55.0f;

    const uint64_t tShot = 10000ULL;
    CHECK(ctrl.BeginPostFireFollowThrough(tShot, tsUs, cfg, 0xCAFE, 7));
    CHECK(ctrl.Active());
    CHECK(ctrl.ActiveProfile() == TailProfile::PostFireFollowThrough);
    CHECK(std::fabs(ctrl.SubmitFenceMs() - 5.0f) < 1e-4f);

    // Check frozen pre-fire velocity immunity to the -18 rad/s recoil jump AND pitch recoil scale:
    // Frozen pre-fire velocity should be (+2.0 pitch, +3.0 yaw) -> after pitchScale=0.35:
    // pitch/yaw ratio = (2.0 * 0.35) / 3.0 = 0.2333 (strictly positive pitch, NOT negative recoil!).
    const Vector3 initV = ctrl.ActiveInitialVelocityRadPerSec();
    CHECK(initV.Y > 0.5f);
    CHECK(initV.X > 0.0f); // Immune to negative recoil spike!
    const float expectedRatio = (2.0f * cfg.postFirePitchRecoilScale) / 3.0f;
    const float actualRatio = initV.X / initV.Y;
    CHECK(std::fabs(actualRatio - expectedRatio) < 0.06f);

    IntentFrameSnapshot quiet{};
    quiet.residualValid = true;
    quiet.residualNormDeg = 0.0f;

    // Mandatory fence: firing frame (t+0) and t+2, t+4 MUST emit 0 glide displacement!
    for (uint64_t dtMs : { 0ULL, 2ULL, 4ULL }) {
        const auto fenceStep = ctrl.Step(tShot + dtMs, 0.002f, quiet);
        CHECK(fenceStep.active);
        CHECK(fenceStep.inSubmitFence);
        CHECK(fenceStep.angularDeltaRad.Size() == 0.0f);
        CHECK(fenceStep.angularVelRadPerSec.Size() == 0.0f);
    }

    // Upgrade before 15ms window MUST be rejected.
    CHECK(!ctrl.TryUpgradePostFireToPostKill(tShot + 10ULL, cfg));
    CHECK(ctrl.ActiveProfile() == TailProfile::PostFireFollowThrough);

    // Advance into active glide up to 30ms post-shot.
    float preUpgradeYaw = 0.0f;
    for (uint64_t t = 6; t <= 30; t += 3) {
        const auto s = ctrl.Step(tShot + t, 0.003f, quiet);
        CHECK(s.active && !s.inSubmitFence);
        CHECK(s.angularDeltaRad.Y > 0.0f);
        preUpgradeYaw += s.angularDeltaRad.Y;
    }
    CHECK(preUpgradeYaw > 0.0f);

    // Target dies at t = 30ms post-shot -> seamless upgrade to PostKillDropout!
    const Vector3 velBeforeUpgrade = ctrl.InstantaneousVelocityAt(tShot + 30ULL);
    CHECK(velBeforeUpgrade.Y > 0.05f);
    CHECK(ctrl.TryUpgradePostFireToPostKill(tShot + 30ULL, cfg));
    CHECK(ctrl.Active());
    CHECK(ctrl.ActiveProfile() == TailProfile::PostKillDropout);
    CHECK(ctrl.UpgradedFromPostFire());

    // Exact C0 velocity continuity at handoff (zero step jump!).
    const Vector3 velAfterUpgrade = ctrl.InstantaneousVelocityAt(tShot + 30ULL);
    CHECK(std::fabs(velAfterUpgrade.X - velBeforeUpgrade.X) < 1e-5f);
    CHECK(std::fabs(velAfterUpgrade.Y - velBeforeUpgrade.Y) < 1e-5f);

    // Upgraded PostKillDropout continues decaying smoothly and terminates cleanly.
    const auto pk1 = ctrl.Step(tShot + 40ULL, 0.010f, quiet);
    const auto pk2 = ctrl.Step(tShot + 80ULL, 0.010f, quiet);
    CHECK(pk1.active && pk2.active);
    CHECK(pk1.angularDeltaRad.Y > pk2.angularDeltaRad.Y && pk2.angularDeltaRad.Y > 0.0f);
    const auto pkDone = ctrl.Step(tShot + 250ULL, 0.010f, quiet);
    CHECK(!pkDone.active && pkDone.angularDeltaRad.Size() == 0.0f);

    // Upgrade AFTER 50ms window (> 50ms) MUST also be rejected even if glide duration > 50ms.
    TailMotionConfig longCfg = cfg;
    longCfg.postFireDurationMs = 80.0f;
    CHECK(ctrl.BeginPostFireFollowThrough(20000ULL, tsUs, longCfg, 0xCAFE, 8));
    CHECK(!ctrl.TryUpgradePostFireToPostKill(20055ULL, longCfg));
    CHECK(ctrl.ActiveProfile() == TailProfile::PostFireFollowThrough);
    ctrl.Abort();

    // Verify ApplyBehaviorPresetTacticalOverrides propagates full TailMotionConfig cleanly.
    BehaviorPreset preset{};
    preset.tailMotion.postReleaseMaxDeg = 0.77f;
    preset.tailMotion.postFireSubmitFenceMs = 6.5f;
    preset.tailMotion.postFirePitchRecoilScale = 0.22f;
    const auto overlaid = ApplyBehaviorPresetTacticalOverrides(TacticalPolicyConfig{}, preset);
    CHECK(std::fabs(overlaid.tailMotion.postReleaseMaxDeg - 0.77f) < 1e-5f);
    CHECK(std::fabs(overlaid.tailMotion.postFireSubmitFenceMs - 6.5f) < 1e-5f);
    CHECK(std::fabs(overlaid.tailMotion.postFirePitchRecoilScale - 0.22f) < 1e-5f);

    // Regression: stale >60ms old velocity from an unrelated previous flick MUST NOT be picked
    // as the short (<15ms) flick fallback when a fresh short burst moved in the opposite direction.
    KinematicTailController staleCtrl(0x77778888ULL);
    uint64_t staleTsUs = 8000000ULL;
    for (int i = 0; i < 6; ++i) {
        staleTsUs += 3000ULL;
        staleCtrl.ObserveDispatchedAngularDelta(Vector3(0.0f, -4.0f * 0.003f, 0.0f), staleTsUs);
    }
    // 100ms idle pause (outside [15ms, 60ms] lookback), then a short 9ms burst in +yaw.
    staleTsUs += 100000ULL;
    staleCtrl.DrainDispatchedMicroTicks(staleTsUs);
    for (int i = 0; i < 3; ++i) {
        staleTsUs += 3000ULL;
        staleCtrl.ObserveDispatchedAngularDelta(Vector3(0.0f, +3.0f * 0.003f, 0.0f), staleTsUs);
    }
    CHECK(staleCtrl.BeginPostFireFollowThrough(30000ULL, staleTsUs + 2000ULL, cfg, 0x22, 1));
    CHECK(staleCtrl.ActiveInitialVelocityRadPerSec().Y > 0.0f);
    staleCtrl.Abort();
}

// ============================================================================
// 3. Bug #2 Regression Lock: IntentEngine no-target reverseBreakTriggered reset
//    -> KinematicTailController reads raw residual and yields in 1 frame.
// ============================================================================
void TestBug2NoTargetRawResidualInstantYield() {
    using namespace OW;
    using namespace OW::Tactical;
    using namespace OW::Remake;

    // Reproduce exact Bug #2 condition with real IntentEngine:
    IntentEngine intent{};
    // Frame 0: establish camera baseline while tracking target.
    intent.ObserveCamera(100000ULL, 10.0f, 0.0f, 1ULL, /*hasCommittedTarget=*/true, 1ULL);
    intent.UpdateActiveTargetFeedback(2.0f, 0.0f, /*hasActiveTarget=*/true);

    // Frame 1: target dies/lost; player pulls strongly left (-0.8 deg yaw) while tail wants +yaw.
    intent.ObserveCamera(104000ULL, 9.2f, 0.0f, 1ULL, /*hasCommittedTarget=*/false, 2ULL);
    const auto noTargetSnap = intent.UpdateActiveTargetFeedback(0.0f, 0.0f, /*hasActiveTarget=*/false);

    // Confirm historical Bug #2 trigger: reverseBreakTriggered is FALSE on no-target frame,
    // while raw residualYawDeg is preserved and valid!
    CHECK(!noTargetSnap.reverseBreakTriggered);
    CHECK(noTargetSnap.residualValid);
    CHECK(noTargetSnap.residualYawDeg < -0.5f);

    KinematicTailController ctrl(0x55667788ULL);
    uint64_t tsUs = 500000ULL;
    for (int i = 0; i < 12; ++i) {
        tsUs += 3333ULL;
        ctrl.ObserveDispatchedAngularDelta(Vector3(0.0f, 2.5f * 0.003333f, 0.0f), tsUs);
    }

    TailMotionConfig cfg{};

    // (a) PostKillDropout: opposite raw residual -> 1-frame immediate abort!
    CHECK(ctrl.BeginDropout(2000, tsUs, cfg));
    const auto y1 = ctrl.Step(2004, 0.004f, noTargetSnap);
    CHECK(!y1.active && y1.yieldedToHumanResidual && y1.angularDeltaRad.Size() == 0.0f && !ctrl.Active());

    // (b) TrackingRelease: orthogonal raw residual (cos = 0.0 < 0.35) -> 1-frame abort!
    IntentFrameSnapshot orthoSnap{};
    orthoSnap.residualValid = true;
    orthoSnap.residualYawDeg = 0.0f;
    orthoSnap.residualPitchDeg = 0.40f;
    orthoSnap.residualNormDeg = 0.40f;
    CHECK(ctrl.BeginTrackingRelease(3000, tsUs, cfg, TailExitEligibility{}));
    const auto y2 = ctrl.Step(3004, 0.004f, orthoSnap);
    CHECK(!y2.active && y2.yieldedToHumanResidual && !ctrl.Active());

    // (c) PostFireFollowThrough: marginal off-axis pull (cos = 0.30 < 0.35) even during fence -> 1-frame abort!
    IntentFrameSnapshot offAxisSnap{};
    offAxisSnap.residualValid = true;
    offAxisSnap.residualYawDeg = 0.30f;
    offAxisSnap.residualPitchDeg = std::sqrt(1.0f - 0.30f * 0.30f);
    offAxisSnap.residualNormDeg = std::hypot(offAxisSnap.residualYawDeg, offAxisSnap.residualPitchDeg);
    CHECK(ctrl.BeginPostFireFollowThrough(4000, tsUs, cfg, 0x1, 1));
    const auto y3 = ctrl.Step(4002, 0.002f, offAxisSnap);
    CHECK(!y3.active && y3.yieldedToHumanResidual && !ctrl.Active());

    // (d) Same-direction human drag (cos = 0.92 >= 0.35) -> MUST NOT abort!
    IntentFrameSnapshot alignedSnap{};
    alignedSnap.residualValid = true;
    alignedSnap.residualYawDeg = 0.92f;
    alignedSnap.residualPitchDeg = 0.39f;
    alignedSnap.residualNormDeg = std::hypot(alignedSnap.residualYawDeg, alignedSnap.residualPitchDeg);
    CHECK(ctrl.BeginTrackingRelease(5000, tsUs, cfg, TailExitEligibility{}));
    const auto sAligned = ctrl.Step(5004, 0.004f, alignedSnap);
    CHECK(sAligned.active && !sAligned.yieldedToHumanResidual && sAligned.angularDeltaRad.Y > 0.0f);

    // (e) Sub-noise jitter (0.02 deg <= 0.05 deg, opposite sign) -> MUST NOT falsely abort!
    IntentFrameSnapshot noiseSnap{};
    noiseSnap.residualValid = true;
    noiseSnap.residualYawDeg = -0.02f;
    noiseSnap.residualPitchDeg = 0.0f;
    noiseSnap.residualNormDeg = 0.02f;
    const auto sNoise = ctrl.Step(5008, 0.004f, noiseSnap);
    CHECK(sNoise.active && !sNoise.yieldedToHumanResidual);
}

// ============================================================================
// 4. Bug #3 Regression Lock: 1kHz true dispatched packet EMA via
//    MicroTickOutputPacer (zero stale-smoother distortion).
// ============================================================================
void TestBug3True1kHzVelocityEmaAccuracy() {
    using namespace OW;
    using namespace OW::Tactical;

    KinematicTailController tail(0x2468ACE0ULL);
    MicroTickOutputPacer pacer(nullptr);
    pacer.SetExpectedSession(1, 1);
    pacer.SetConversionCountsPerRadian(1200.0f, 1200.0f);
    pacer.SetGatePredicate([](uint64_t, uint64_t) { return true; });
    pacer.SetDispatchSink([](int, int, uint64_t, uint64_t) { return success; });
    pacer.SetEmitObserver([&tail](int dx, int dy, uint64_t tsUs, float yawCpr, float pitchCpr) {
        tail.PushDispatchedMicroTick(dx, dy, tsUs, yawCpr, pitchCpr);
    });

    // Steady 1kHz stream: dx = +3, dy = +1 counts/ms
    // Expected angular velocity: yaw = -3000/1200 = -2.5 rad/s, pitch = +1000/1200 = +0.8333 rad/s.
    pacer.SetStepCallback([](int& outDx, int& outDy, bool& outEmit) {
        outDx = 3;
        outDy = 1;
        outEmit = true;
        return true;
    });
    pacer.SetArmed(true);

    uint64_t tsUs = 1000000ULL;
    for (int ms = 0; ms < 80; ++ms) {
        tsUs += 1000ULL;
        pacer.RunSingleTickForTest(tsUs);
    }
    const std::size_t drained = tail.DrainDispatchedMicroTicks(tsUs);
    CHECK(drained == 80u);
    CHECK(tail.HasObservedVelocity());
    const Vector3 vel = tail.CurrentTrackedVelocityRadPerSec();
    CHECK(std::fabs(vel.Y - (-2.5f)) < 0.12f);
    CHECK(std::fabs(vel.X - (1000.0f / 1200.0f)) < 0.06f);

    // Sparse fractional 1kHz cadence: 1 count every 2 ms => 0.5 counts/ms => -500/1200 = -0.4167 rad/s.
    tail.Reset();
    int tickIdx = 0;
    pacer.SetStepCallback([&tickIdx](int& outDx, int& outDy, bool& outEmit) {
        ++tickIdx;
        outDx = (tickIdx % 2 == 0) ? 1 : 0;
        outDy = 0;
        outEmit = (outDx != 0);
        return true;
    });
    for (int ms = 0; ms < 120; ++ms) {
        tsUs += 1000ULL;
        pacer.RunSingleTickForTest(tsUs);
    }
    tail.DrainDispatchedMicroTicks(tsUs);
    const Vector3 sparseVel = tail.CurrentTrackedVelocityRadPerSec();
    CHECK(std::fabs(sparseVel.Y - (-500.0f / 1200.0f)) < 0.04f);

    // Regression: slow steady 1kHz packets spaced 10ms apart (> 8ms quiet-decay threshold!)
    // while 300Hz aim loop calls DrainDispatchedMicroTicks(nowUs) every 3.3ms.
    // Expected velocity: 100 counts/s => -100/1200 = -0.0833 rad/s (MUST NOT spike 10x to -0.833!).
    tail.Reset();
    int slowTickIdx = 0;
    pacer.SetStepCallback([&slowTickIdx](int& outDx, int& outDy, bool& outEmit) {
        ++slowTickIdx;
        outDx = (slowTickIdx % 10 == 0) ? 1 : 0;
        outDy = 0;
        outEmit = (outDx != 0);
        return true;
    });
    for (int ms = 0; ms < 200; ++ms) {
        tsUs += 1000ULL;
        pacer.RunSingleTickForTest(tsUs);
        if (ms % 3 == 0) {
            tail.DrainDispatchedMicroTicks(tsUs);
        }
    }
    tail.DrainDispatchedMicroTicks(tsUs);
    const Vector3 slowSparseVel = tail.CurrentTrackedVelocityRadPerSec();
    const float expectedSlowYaw = -100.0f / 1200.0f;
    CHECK(std::fabs(slowSparseVel.Y - expectedSlowYaw) < 0.03f);

    // Packets emitted WHILE tail is active must be drained cleanly without polluting EMA!
    OW::Remake::TailMotionConfig cfg{};
    CHECK(tail.BeginTrackingRelease(5000, tsUs, cfg, TailExitEligibility{}));
    const Vector3 velAtTailStart = tail.CurrentTrackedVelocityRadPerSec();
    pacer.SetStepCallback([](int& outDx, int& outDy, bool& outEmit) {
        outDx = -20; // Opposite huge pulse during tail
        outDy = 0;
        outEmit = true;
        return true;
    });
    for (int ms = 0; ms < 10; ++ms) {
        tsUs += 1000ULL;
        pacer.RunSingleTickForTest(tsUs);
    }
    CHECK(tail.DrainDispatchedMicroTicks(tsUs) == 10u);
    CHECK(std::fabs(tail.CurrentTrackedVelocityRadPerSec().Y - velAtTailStart.Y) < 1e-5f);
    pacer.SetArmed(false);
}

// ============================================================================
// 5. Bug #4a & #4b Regression Lock: Lossless 1kHz continuous tail velocity
//    channel (eliminating 42% step loss) + SoftFade 20-30ms GRU settle +
//    automatic MicroTickOutputPacer::SetArmed(false) disarm.
//    Verified on BOTH deterministic mock backend AND real abcurves.dll!
// ============================================================================
void TestBug4Lossless1kHzTailAndSoftFadeAutoDisarm_Mock() {
    using namespace OW;
    using namespace OW::Humanizer;
    using namespace OW::Tactical;

    AbCurvesFullBackend backend;
    backend.SetMockModeForTesting(true);
    HumanizerSettings settings{};
    settings.motionMode = static_cast<int>(HumanizerMotionMode::AbCurvesContinuous);
    CHECK(backend.Initialize(settings));

    int totalTailDx = 0;
    MicroTickOutputPacer pacer(nullptr);
    pacer.SetExpectedSession(1, 1);
    pacer.SetConversionCountsPerRadian(1200.0f, 1200.0f);
    pacer.SetGatePredicate([](uint64_t, uint64_t) { return true; });
    pacer.SetStepCallback([&backend](int& dx, int& dy, bool& emit) {
        return backend.StepMicroTick(dx, dy, emit);
    });
    pacer.SetAutoDisarmPredicate([&backend]() {
        return backend.IsSoftFadeSettled();
    });
    pacer.SetDispatchSink([&totalTailDx](int dx, int, uint64_t, uint64_t) {
        totalTailDx += dx;
        return success;
    });

    // Stream a 42ms C1 Hermite tail velocity refreshed at 300Hz (every 3ms):
    // v(u) = 3.0 * (1 - 3u^2 + 2u^3) counts/ms -> exact integral = 0.5 * 3.0 * 42 = 63.0 counts.
    // Under the old 42%-loss bug, only ~36 counts were emitted; lossless channel MUST deliver ~63.
    pacer.SetArmed(true);
    uint64_t seq = 1;
    uint64_t tsUs = 3000000ULL;
    for (int ms = 0; ms < 42; ++ms) {
        if (ms % 3 == 0) {
            // Sample midpoint of the 3ms 300Hz frame for faithful piecewise-constant refresh
            const float u = std::clamp((static_cast<float>(ms) + 1.5f) / 42.0f, 0.0f, 1.0f);
            const float h = 1.0f - 3.0f * u * u + 2.0f * u * u * u;
            HumanizerMacroCommand cmd{};
            cmd.commandSeq = seq++;
            cmd.hasTarget = false;
            cmd.insideHitboxStop = false;
            cmd.tailVelocityActive = true;
            cmd.tailVelCountsPerMsX = 3.0f * h;
            cmd.tailVelCountsPerMsY = 0.0f;
            cmd.tailHoldTimeoutMs = 20.0f;
            cmd.yawCountsPerRadian = 1200.0f;
            cmd.pitchCountsPerRadian = 1200.0f;
            cmd.intentGain = 1.0f;
            cmd.reversalEaseScale = 1.0f;
            backend.UpdateMacroCommand(cmd);
        }
        tsUs += 1000ULL;
        pacer.RunSingleTickForTest(tsUs);
    }

    // Tail finishes -> issue SoftFade (20-30ms zero-input GRU decay window + auto-disarm).
    HumanizerMacroCommand fadeCmd{};
    fadeCmd.commandSeq = seq++;
    fadeCmd.hasTarget = false;
    fadeCmd.insideHitboxStop = false;
    fadeCmd.tailVelocityActive = false;
    fadeCmd.yawCountsPerRadian = 1200.0f;
    fadeCmd.pitchCountsPerRadian = 1200.0f;
    fadeCmd.intentGain = 0.0f;
    fadeCmd.reversalEaseScale = 1.0f;
    fadeCmd.transition = HumanizerTransition::SoftFade;
    backend.UpdateMacroCommand(fadeCmd);

    int disarmedAtMs = -1;
    for (int ms = 1; ms <= 45; ++ms) {
        tsUs += 1000ULL;
        pacer.RunSingleTickForTest(tsUs);
        if (!pacer.IsArmed() && disarmedAtMs < 0) {
            disarmedAtMs = ms;
            break;
        }
    }

    // Bug #4a check: lossless integral (~63 counts, well above old 58% = 36.5 counts!).
    CHECK(totalTailDx >= 58 && totalTailDx <= 68);
    // Bug #4b check: auto-disarmed cleanly inside [20, 35] ms decay window with 0 hard resets!
    CHECK(disarmedAtMs >= 20 && disarmedAtMs <= 35);
    CHECK(!pacer.IsArmed());
    CHECK(backend.IsSoftFadeSettled());
    CHECK(pacer.Stats().autoDisarms >= 1u);
    CHECK(backend.GetStatus().hardResetCount == 0u);
    CHECK(backend.GetStatus().softFadeSettled);

    // Re-arming for a fresh target MUST clear softFadeSettled and immediately resume output.
    HumanizerMacroCommand freshCmd{};
    freshCmd.commandSeq = seq++;
    freshCmd.hasTarget = true;
    freshCmd.targetDeltaCountsX = 120.0f;
    freshCmd.yawCountsPerRadian = 1200.0f;
    freshCmd.pitchCountsPerRadian = 1200.0f;
    freshCmd.intentGain = 1.0f;
    freshCmd.reversalEaseScale = 1.0f;
    backend.UpdateMacroCommand(freshCmd);
    CHECK(!backend.IsSoftFadeSettled());
    pacer.SetArmed(true);
    CHECK(pacer.IsArmed());
    const int beforeResume = totalTailDx;
    for (int ms = 0; ms < 15; ++ms) {
        tsUs += 1000ULL;
        pacer.RunSingleTickForTest(tsUs);
    }
    CHECK(totalTailDx > beforeResume + 10);
    CHECK(pacer.IsArmed());

    // Failsafe check: if 300Hz producer stalls during tailVelocityActive (no new commandSeq),
    // tailHoldTimeoutMs caps the 1kHz velocity integration so output decays to 0 (no runaway!).
    HumanizerMacroCommand stalledTail{};
    stalledTail.commandSeq = seq++;
    stalledTail.hasTarget = false;
    stalledTail.tailVelocityActive = true;
    stalledTail.tailVelCountsPerMsX = 4.0f;
    stalledTail.tailHoldTimeoutMs = 8.0f;
    stalledTail.yawCountsPerRadian = 1200.0f;
    stalledTail.pitchCountsPerRadian = 1200.0f;
    stalledTail.intentGain = 1.0f;
    stalledTail.reversalEaseScale = 1.0f;
    backend.UpdateMacroCommand(stalledTail);
    for (int ms = 0; ms < 40; ++ms) {
        tsUs += 1000ULL;
        pacer.RunSingleTickForTest(tsUs);
    }
    const int dxAfterStallDecay = totalTailDx;
    for (int ms = 0; ms < 10; ++ms) {
        tsUs += 1000ULL;
        pacer.RunSingleTickForTest(tsUs);
    }
    CHECK(totalTailDx == dxAfterStallDecay); // Zero runaway after hold timeout!
    pacer.SetArmed(false);
}

void TestBug4Lossless1kHzTailAndSoftFadeAutoDisarm_RealDll() {
    using namespace OW;
    using namespace OW::Humanizer;

    const std::string dllPath = LocateRealAbCurvesDll();
    if (dllPath.empty()) {
        std::cout << "[INFO] Real abcurves.dll not found in search paths; skipping native DLL subtest.\n";
        return;
    }
    std::cout << "[INFO] Testing real abcurves.dll at: " << dllPath << '\n';

    // Subtest A: Real abcurves.dll WITH 1kHz GRU global renderer enabled.
    {
        AbCurvesFullBackend backend;
        HumanizerSettings settings{};
        settings.motionMode = static_cast<int>(HumanizerMotionMode::AbCurvesContinuous);
        settings.commitmentMs = 16u;
        settings.useGlobalRenderer = true;
        settings.dllPathOverride = dllPath;
        CHECK(backend.Initialize(settings));
        CHECK(backend.IsDllLoaded());
        CHECK(backend.GetStatus().rendererReady);

        int emittedDx = 0;
        MicroTickOutputPacer pacer(nullptr);
        pacer.SetExpectedSession(1, 1);
        pacer.SetConversionCountsPerRadian(1200.0f, 1200.0f);
        pacer.SetGatePredicate([](uint64_t, uint64_t) { return true; });
        pacer.SetStepCallback([&backend](int& dx, int& dy, bool& emit) {
            return backend.StepMicroTick(dx, dy, emit);
        });
        pacer.SetAutoDisarmPredicate([&backend]() {
            return backend.IsSoftFadeSettled();
        });
        pacer.SetDispatchSink([&emittedDx](int dx, int, uint64_t, uint64_t) {
            emittedDx += dx;
            return success;
        });

        pacer.SetArmed(true);
        uint64_t seq = 1;
        uint64_t tsUs = 4000000ULL;

        // Warm up persistent GRU with 16ms active target tracking.
        for (int ms = 0; ms < 16; ++ms) {
            if (ms % 3 == 0) {
                HumanizerMacroCommand trackCmd{};
                trackCmd.commandSeq = seq++;
                trackCmd.hasTarget = true;
                trackCmd.targetDeltaCountsX = 120.0f;
                trackCmd.yawCountsPerRadian = 1200.0f;
                trackCmd.pitchCountsPerRadian = 1200.0f;
                trackCmd.intentGain = 1.0f;
                trackCmd.reversalEaseScale = 1.0f;
                backend.UpdateMacroCommand(trackCmd);
            }
            tsUs += 1000ULL;
            pacer.RunSingleTickForTest(tsUs);
        }

        // Reset counter and stream 42ms lossless C1 Hermite tail (3.0 -> 0.0 counts/ms, integral = 63 counts).
        emittedDx = 0;
        for (int ms = 0; ms < 42; ++ms) {
            if (ms % 3 == 0) {
                const float u = std::clamp((static_cast<float>(ms) + 1.5f) / 42.0f, 0.0f, 1.0f);
                const float h = 1.0f - 3.0f * u * u + 2.0f * u * u * u;
                HumanizerMacroCommand tailCmd{};
                tailCmd.commandSeq = seq++;
                tailCmd.hasTarget = false;
                tailCmd.insideHitboxStop = false;
                tailCmd.tailVelocityActive = true;
                tailCmd.tailVelCountsPerMsX = 3.0f * h;
                tailCmd.tailVelCountsPerMsY = 0.0f;
                tailCmd.tailHoldTimeoutMs = 20.0f;
                tailCmd.yawCountsPerRadian = 1200.0f;
                tailCmd.pitchCountsPerRadian = 1200.0f;
                tailCmd.intentGain = 1.0f;
                tailCmd.reversalEaseScale = 1.0f;
                backend.UpdateMacroCommand(tailCmd);
            }
            tsUs += 1000ULL;
            pacer.RunSingleTickForTest(tsUs);
        }

        // Issue SoftFade -> 20-30ms zero-input GRU decay window -> auto-disarm!
        HumanizerMacroCommand fadeCmd{};
        fadeCmd.commandSeq = seq++;
        fadeCmd.hasTarget = false;
        fadeCmd.insideHitboxStop = false;
        fadeCmd.tailVelocityActive = false;
        fadeCmd.yawCountsPerRadian = 1200.0f;
        fadeCmd.pitchCountsPerRadian = 1200.0f;
        fadeCmd.intentGain = 0.0f;
        fadeCmd.reversalEaseScale = 1.0f;
        fadeCmd.transition = HumanizerTransition::SoftFade;
        backend.UpdateMacroCommand(fadeCmd);

        int disarmedAtMs = -1;
        for (int ms = 1; ms <= 45; ++ms) {
            tsUs += 1000ULL;
            pacer.RunSingleTickForTest(tsUs);
            if (!pacer.IsArmed() && disarmedAtMs < 0) {
                disarmedAtMs = ms;
                break;
            }
        }

        std::cout << "[INFO] Real abcurves.dll (GRU renderer): emittedDx=" << emittedDx
                  << " (expected ~63), disarmedAtMs=" << disarmedAtMs << '\n';
        CHECK(emittedDx >= 50 && emittedDx <= 85); // Eliminates 42% truncation while honoring GRU momentum
        CHECK(disarmedAtMs >= 20 && disarmedAtMs <= 35);
        CHECK(!pacer.IsArmed());
        CHECK(backend.IsSoftFadeSettled());
        CHECK(pacer.Stats().autoDisarms >= 1u);
        CHECK(backend.GetStatus().hardResetCount == 0u);
    }

    // Subtest B: Real abcurves.dll planner-only Delta-Sigma fallback (exact 100% count conservation).
    {
        AbCurvesFullBackend backend;
        HumanizerSettings settings{};
        settings.motionMode = static_cast<int>(HumanizerMotionMode::AbCurvesContinuous);
        settings.commitmentMs = 16u;
        settings.useGlobalRenderer = false;
        settings.dllPathOverride = dllPath;
        CHECK(backend.Initialize(settings));
        CHECK(backend.IsDllLoaded());
        CHECK(!backend.GetStatus().rendererReady);

        int emittedDx = 0;
        MicroTickOutputPacer pacer(nullptr);
        pacer.SetExpectedSession(1, 1);
        pacer.SetConversionCountsPerRadian(1200.0f, 1200.0f);
        pacer.SetGatePredicate([](uint64_t, uint64_t) { return true; });
        pacer.SetStepCallback([&backend](int& dx, int& dy, bool& emit) {
            return backend.StepMicroTick(dx, dy, emit);
        });
        pacer.SetAutoDisarmPredicate([&backend]() {
            return backend.IsSoftFadeSettled();
        });
        pacer.SetDispatchSink([&emittedDx](int dx, int, uint64_t, uint64_t) {
            emittedDx += dx;
            return success;
        });

        pacer.SetArmed(true);
        uint64_t seq = 1;
        uint64_t tsUs = 5000000ULL;
        for (int ms = 0; ms < 42; ++ms) {
            if (ms % 3 == 0) {
                const float u = std::clamp((static_cast<float>(ms) + 1.5f) / 42.0f, 0.0f, 1.0f);
                const float h = 1.0f - 3.0f * u * u + 2.0f * u * u * u;
                HumanizerMacroCommand tailCmd{};
                tailCmd.commandSeq = seq++;
                tailCmd.hasTarget = false;
                tailCmd.tailVelocityActive = true;
                tailCmd.tailVelCountsPerMsX = 3.0f * h;
                tailCmd.tailVelCountsPerMsY = 0.0f;
                tailCmd.tailHoldTimeoutMs = 20.0f;
                tailCmd.yawCountsPerRadian = 1200.0f;
                tailCmd.pitchCountsPerRadian = 1200.0f;
                tailCmd.intentGain = 1.0f;
                tailCmd.reversalEaseScale = 1.0f;
                backend.UpdateMacroCommand(tailCmd);
            }
            tsUs += 1000ULL;
            pacer.RunSingleTickForTest(tsUs);
        }

        HumanizerMacroCommand fadeCmd{};
        fadeCmd.commandSeq = seq++;
        fadeCmd.hasTarget = false;
        fadeCmd.tailVelocityActive = false;
        fadeCmd.transition = HumanizerTransition::SoftFade;
        backend.UpdateMacroCommand(fadeCmd);

        int disarmedAtMs = -1;
        for (int ms = 1; ms <= 40; ++ms) {
            tsUs += 1000ULL;
            pacer.RunSingleTickForTest(tsUs);
            if (!pacer.IsArmed() && disarmedAtMs < 0) {
                disarmedAtMs = ms;
                break;
            }
        }
        std::cout << "[INFO] Real abcurves.dll (Delta-Sigma fallback): emittedDx=" << emittedDx
                  << " (expected 63), disarmedAtMs=" << disarmedAtMs << '\n';
        CHECK(std::abs(emittedDx - 63) <= 2); // Exact lossless integration!
        CHECK(disarmedAtMs >= 20 && disarmedAtMs <= 30);
        CHECK(!pacer.IsArmed());
    }
}

// ============================================================================
// 6. Adversarial NaN/Inf & strict termination stress across all 3 profiles
// ============================================================================
void TestAdversarialNanAndTermination() {
    using namespace OW;
    using namespace OW::Tactical;
    using namespace OW::Remake;

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();

    for (uint64_t seed = 1; seed <= 60; ++seed) {
        KinematicTailController ctrl(0x99887766ULL + seed);
        uint64_t tsUs = 100000ULL;
        for (int i = 0; i < 8; ++i) {
            tsUs += 3000ULL;
            ctrl.ObserveDispatchedAngularDelta(Vector3(0.004f, 0.006f, 0.0f), tsUs);
        }
        // Inject NaN/Inf observation (must be ignored safely)
        ctrl.ObserveDispatchedAngularDelta(Vector3(qnan, inf, 0.0f), tsUs + 3000ULL);
        CHECK(std::isfinite(ctrl.CurrentTrackedVelocityRadPerSec().X));
        CHECK(std::isfinite(ctrl.CurrentTrackedVelocityRadPerSec().Y));

        TailMotionConfig badCfg{};
        badCfg.postKillLagMinMs = (seed % 3 == 0) ? qnan : -50.0f;
        badCfg.postKillLagMaxMs = (seed % 4 == 0) ? inf : 20.0f;
        badCfg.postKillDecayTauMs = (seed % 5 == 0) ? qnan : 0.0f;
        badCfg.postReleaseAlpha = (seed % 2 == 0) ? qnan : 5.0f;
        badCfg.postReleaseDurationMs = (seed % 3 == 0) ? inf : 40.0f;
        badCfg.postReleaseMaxDeg = (seed % 4 == 0) ? qnan : 0.55f;
        badCfg.postFireSubmitFenceMs = (seed % 2 == 0) ? qnan : -10.0f;
        badCfg.postFireAlpha = (seed % 3 == 0) ? inf : 0.35f;
        badCfg.postFireDurationMs = (seed % 4 == 0) ? qnan : 35.0f;
        badCfg.postFirePitchRecoilScale = (seed % 5 == 0) ? -inf : 0.35f;
        badCfg.postFireMaxDeg = (seed % 2 == 0) ? inf : 0.45f;

        IntentFrameSnapshot badSnap{};
        badSnap.residualValid = true;
        badSnap.residualYawDeg = qnan;
        badSnap.residualPitchDeg = inf;
        badSnap.residualNormDeg = qnan;

        const auto runUntilDone = [&](uint64_t startMs) {
            bool done = false;
            for (uint64_t t = 0; t <= 1200; t += 4) {
                const auto s = ctrl.Step(startMs + t, 0.004f, badSnap);
                CHECK(std::isfinite(s.angularDeltaRad.X) && std::isfinite(s.angularDeltaRad.Y));
                CHECK(std::isfinite(s.angularVelRadPerSec.X) && std::isfinite(s.angularVelRadPerSec.Y));
                if (!s.active) {
                    done = true;
                    break;
                }
            }
            CHECK(done);
        };

        if (ctrl.BeginDropout(1000, tsUs, badCfg)) runUntilDone(1000);
        if (ctrl.BeginTrackingRelease(3000, tsUs, badCfg, TailExitEligibility{})) runUntilDone(3000);
        if (ctrl.BeginPostFireFollowThrough(5000, tsUs, badCfg, 1, 1)) runUntilDone(5000);
    }
}

// ============================================================================
// 7. Multithreaded 1kHz MicroTickOutputPacer::Start() stress test:
//    real OS worker thread cycling tailVelocityActive -> SoftFade -> autoDisarm
//    -> rapid SetArmed(true) re-arm (proves zero missed wakeups & zero spurious disarms).
// ============================================================================
void TestMultithreadedPacerAutoDisarmAndRearmStress() {
    using namespace OW;
    using namespace OW::Humanizer;

    AbCurvesFullBackend backend;
    backend.SetMockModeForTesting(true);
    HumanizerSettings settings{};
    settings.motionMode = static_cast<int>(HumanizerMotionMode::AbCurvesContinuous);
    CHECK(backend.Initialize(settings));

    std::atomic<int64_t> emittedSumX{ 0 };
    MicroTickOutputPacer pacer(nullptr);
    pacer.SetExpectedSession(1, 1);
    pacer.SetConversionCountsPerRadian(1200.0f, 1200.0f);
    pacer.SetGatePredicate([](uint64_t, uint64_t) { return true; });
    pacer.SetStepCallback([&backend](int& dx, int& dy, bool& emit) {
        return backend.StepMicroTick(dx, dy, emit);
    });
    pacer.SetAutoDisarmPredicate([&backend]() {
        return backend.IsSoftFadeSettled();
    });
    pacer.SetDispatchSink([&emittedSumX](int dx, int, uint64_t, uint64_t) {
        emittedSumX.fetch_add(dx, std::memory_order_relaxed);
        return success;
    });

    CHECK(pacer.Start());
    uint64_t seq = 1;

    // Run 6 real-time cycles: tail -> SoftFade -> autoDisarm (or race re-arm at 18-24ms) -> fresh active target.
    for (int cycle = 0; cycle < 6; ++cycle) {
        // 1. Stream active tail for ~12ms
        const int64_t beforeTail = emittedSumX.load(std::memory_order_relaxed);
        HumanizerMacroCommand tailCmd{};
        tailCmd.commandSeq = seq++;
        tailCmd.hasTarget = false;
        tailCmd.tailVelocityActive = true;
        tailCmd.tailVelCountsPerMsX = 3.0f;
        tailCmd.tailHoldTimeoutMs = 30.0f;
        tailCmd.yawCountsPerRadian = 1200.0f;
        tailCmd.pitchCountsPerRadian = 1200.0f;
        tailCmd.intentGain = 1.0f;
        tailCmd.reversalEaseScale = 1.0f;
        backend.UpdateMacroCommand(tailCmd);
        pacer.SetArmed(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(14));
        CHECK(emittedSumX.load(std::memory_order_relaxed) > beforeTail + 5);

        // 2. Issue SoftFade
        HumanizerMacroCommand fadeCmd{};
        fadeCmd.commandSeq = seq++;
        fadeCmd.hasTarget = false;
        fadeCmd.tailVelocityActive = false;
        fadeCmd.yawCountsPerRadian = 1200.0f;
        fadeCmd.pitchCountsPerRadian = 1200.0f;
        fadeCmd.intentGain = 0.0f;
        fadeCmd.reversalEaseScale = 1.0f;
        fadeCmd.transition = HumanizerTransition::SoftFade;
        backend.UpdateMacroCommand(fadeCmd);

        if (cycle % 2 == 0) {
            // Even cycles: wait for clean auto-disarm + parking
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
            while (pacer.IsArmed() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            CHECK(!pacer.IsArmed());
            CHECK(backend.IsSoftFadeSettled());
        } else {
            // Odd cycles: intentionally race SetArmed(true) right around the 20ms settle boundary!
            std::this_thread::sleep_for(std::chrono::milliseconds(19 + (cycle % 3)));
        }

        // 3. Re-arm with a fresh active target; MUST never deadlock or spuriously disarm!
        const int64_t beforeFresh = emittedSumX.load(std::memory_order_relaxed);
        HumanizerMacroCommand freshCmd{};
        freshCmd.commandSeq = seq++;
        freshCmd.hasTarget = true;
        freshCmd.targetDeltaCountsX = 160.0f;
        freshCmd.yawCountsPerRadian = 1200.0f;
        freshCmd.pitchCountsPerRadian = 1200.0f;
        freshCmd.intentGain = 1.0f;
        freshCmd.reversalEaseScale = 1.0f;
        backend.UpdateMacroCommand(freshCmd);
        pacer.SetArmed(true);

        const auto resumeDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(120);
        while (emittedSumX.load(std::memory_order_relaxed) <= beforeFresh + 8 &&
               std::chrono::steady_clock::now() < resumeDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(pacer.IsArmed());
        CHECK(emittedSumX.load(std::memory_order_relaxed) > beforeFresh + 8);
    }

    // Final SoftFade -> verify clean auto-disarm and zero-CPU parking.
    HumanizerMacroCommand finalFade{};
    finalFade.commandSeq = seq++;
    finalFade.hasTarget = false;
    finalFade.tailVelocityActive = false;
    finalFade.transition = HumanizerTransition::SoftFade;
    backend.UpdateMacroCommand(finalFade);
    const auto finalDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
    while ((pacer.IsArmed() || !pacer.IsParked()) && std::chrono::steady_clock::now() < finalDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(!pacer.IsArmed());
    CHECK(pacer.IsParked());
    CHECK(pacer.Stats().autoDisarms >= 3u);
    CHECK(backend.GetStatus().hardResetCount == 0u);
    pacer.Stop();
}

} // namespace

int main() {
    std::cout << "[1/7] Testing TrackingRelease C1 Hermite smoothness, analytic cap & exclusions...\n";
    TestTrackingReleaseHermiteAndExclusions();

    std::cout << "[2/7] Testing PostFireFollowThrough 4-8ms fence, recoil immunity, pitch scale & 30ms kill upgrade...\n";
    TestPostFireFenceRecoilScaleAndKillUpgrade();

    std::cout << "[3/7] Testing Bug #2 regression lock (no-target raw residual 1-frame instant yield)...\n";
    TestBug2NoTargetRawResidualInstantYield();

    std::cout << "[4/7] Testing Bug #3 regression lock (1kHz true dispatched packet EMA accuracy)...\n";
    TestBug3True1kHzVelocityEmaAccuracy();

    std::cout << "[5/7] Testing Bug #4a/#4b regression lock (1kHz lossless tail + SoftFade auto-disarm: mock & real DLL)...\n";
    TestBug4Lossless1kHzTailAndSoftFadeAutoDisarm_Mock();
    TestBug4Lossless1kHzTailAndSoftFadeAutoDisarm_RealDll();

    std::cout << "[6/7] Testing adversarial NaN/Inf sanitization & strict termination across all profiles...\n";
    TestAdversarialNanAndTermination();

    std::cout << "[7/7] Testing multithreaded 1kHz MicroTickOutputPacer::Start() SoftFade auto-disarm & rapid re-arm...\n";
    TestMultithreadedPacerAutoDisarmAndRearmStress();

    if (g_failures != 0) {
        std::cerr << "RemakeKinematicTailSelfTest FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }
    std::cout << "RemakeKinematicTailSelfTest PASSED (all 7 suites green).\n";
    return 0;
}
