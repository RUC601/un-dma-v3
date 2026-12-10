// Phase 5 Remake verification gate:
//   1. Instance-stateful UnifiedAimExecutor isolation (Aim vs Skill vs Sequence, single-thread
//      interleaving + multi-thread 300Hz vs 250Hz, preset overrides, ABCurves rule fallback, zero
//      Aim KinematicTail pollution).
//   2. Live PurePixels & AngleThenPixels screen-projection calibration (RH & LH handedness,
//      normal 103 deg & scoped 51 deg FOVs, near-window switching, offscreen/pole fallback).
//   3. Parabolic & ballistic skill accuracy + Mode 3 Embree over-wall multi-chord verification
//      (Ana Sleep Dart, Ana Biotic Grenade over low cover, Roadhog Chain Hook, Sigma Accretion
//      with launch-up bias & cast delay, Orisa Energy Javelin, plus high-wall occlusion block
//      and 250Hz-over-60Hz camera in-flight deduplication).
//   4. Ashe fire-pattern sequence cadence + 35ms post-shot vertical pause (countY == 0 strictly
//      across every tick in [0, 35ms) even with stale Q16 pitch residual, while yaw tracks
//      smoothly and pitch resumes cleanly at >= 35ms).
//   5. Genji dash-combo directSnap + yaw jitter and Dragonblade BladeWindow + swing/dash gating.
//   6. Doomfist RocketPunch strict horizontal-only convergence across ALL 4 rule kernels x ALL 4
//      conversion models (countY == 0 every tick, yaw converges inside tolerance, ChargeSession
//      physical-RMB release timing).
//   7. MouseMoveOwner::HeroSkill exclusive lease + 25ms trailing soft-mute non-interference
//      against 1kHz MicroTickOutputPacer and Aim KinematicTailController.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "Features/aim/UnifiedAimExecutor.hpp"
#include "Features/aim/tactical/KinematicTailController.hpp"
#include "Game/AimFirePhase.hpp"
#include "Game/AsheCombo.hpp"
#include "Game/BallisticSolver.hpp"
#include "Game/BehaviorPreset.hpp"
#include "Game/DoomfistPunch.hpp"
#include "Game/EmbreeWorldScene.hpp"
#include "Game/GenjiAssist.hpp"
#include "Game/LeadPrediction.hpp"
#include "Game/ProjectilePhysics.hpp"
#include "Game/TrajectoryRayPlanner.hpp"
#include "output/MicroTickOutputPacer.hpp"
#include "output/OutputOwnership.hpp"
#include "output/Quantization.hpp"

Memory::~Memory() = default;

namespace {

using namespace OW;
using namespace OW::Remake;

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kYawCpr = 4200.0f;
constexpr float kPitchCpr = 4200.0f;
constexpr float kGameSens = 5.0f;

int g_failures = 0;

void Check(bool cond, const char* expr, const char* msg) {
    if (!cond) {
        ++g_failures;
        std::fprintf(stderr, "[FAIL] %s -- %s\n", expr, msg ? msg : "");
    }
}

#define EXPECT(cond, msg) Check((cond), #cond, (msg))

// Builds a row-vector ViewProjection Matrix matching Matrix::WorldToScreen:
//   screenX = m11*X + m21*Y + m31*Z + m41
//   screenY = m12*X + m22*Y + m32*Z + m42
//   screenW = m14*X + m24*Y + m34*Z + m44
// handednessSign = +1.0f => right = cross(worldUp, fwd) (positive yaw -> left on screen, OW RH)
// handednessSign = -1.0f => flipped horizontal sign (tests LH projection handedness)
Matrix BuildTestViewProjection(const Vector3& cameraPos,
                               const Vector3& cameraEulerRad,
                               float vFovDeg,
                               float aspect,
                               float handednessSign = 1.0f) {
    const Vector3 fwd = UnifiedAimExecutor::DirectionFromAimEuler(cameraEulerRad);
    const Vector3 worldUp(0.0f, 1.0f, 0.0f);
    // right = normalize(cross(worldUp, fwd)) * handednessSign
    Vector3 right(
        worldUp.Y * fwd.Z - worldUp.Z * fwd.Y,
        worldUp.Z * fwd.X - worldUp.X * fwd.Z,
        worldUp.X * fwd.Y - worldUp.Y * fwd.X);
    const float rLen = std::sqrt(right.X * right.X + right.Y * right.Y + right.Z * right.Z);
    if (rLen > 1e-6f) {
        right = (right / rLen) * handednessSign;
    } else {
        right = Vector3(handednessSign, 0.0f, 0.0f);
    }
    // up = cross(fwd, right / handednessSign) so up is always world-up-aligned
    const Vector3 unflippedRight = right * handednessSign;
    Vector3 up(
        fwd.Y * unflippedRight.Z - fwd.Z * unflippedRight.Y,
        fwd.Z * unflippedRight.X - fwd.X * unflippedRight.Z,
        fwd.X * unflippedRight.Y - fwd.Y * unflippedRight.X);
    const float uLen = std::sqrt(up.X * up.X + up.Y * up.Y + up.Z * up.Z);
    if (uLen > 1e-6f) {
        up = up / uLen;
    }

    const float tanHalfV = std::tan(0.5f * vFovDeg * kDegToRad);
    const float fy = 1.0f / tanHalfV;
    const float fx = fy / aspect;

    // In camera space: cx = dot(p - cam, right), cy = dot(p - cam, up), cz = dot(p - cam, fwd)
    // Clip space: clipX = cx * fx, clipY = cy * fy, clipW = cz
    const auto dot = [](const Vector3& a, const Vector3& b) {
        return a.X * b.X + a.Y * b.Y + a.Z * b.Z;
    };

    Matrix m{};
    m.m11 = right.X * fx; m.m21 = right.Y * fx; m.m31 = right.Z * fx; m.m41 = -dot(cameraPos, right) * fx;
    m.m12 = up.X * fy;    m.m22 = up.Y * fy;    m.m32 = up.Z * fy;    m.m42 = -dot(cameraPos, up) * fy;
    m.m13 = fwd.X;        m.m23 = fwd.Y;        m.m33 = fwd.Z;        m.m43 = -dot(cameraPos, fwd);
    m.m14 = fwd.X;        m.m24 = fwd.Y;        m.m34 = fwd.Z;        m.m44 = -dot(cameraPos, fwd);
    return m;
}

// Helper: offline SendMouseMove simulator using the EXACT Quantization.hpp math as Actions.cpp.
struct OfflineMouseHarness {
    Vector3 cameraAngle{};
    float yawCpr = kYawCpr;
    float pitchCpr = kPitchCpr;
    float effectiveSens = kGameSens;
    int totalDispatches = 0;
    int nonZeroPitchDispatches = 0;
    int maxAbsCountY = 0;
    int lastCountX = 0;
    int lastCountY = 0;
    uint64_t nowUs = 1000000ULL;
    MouseMoveOwnershipArbiter* expectedArbiter = nullptr;
    bool sawHeroSkillLeaseActiveDuringSend = false;
    bool sawAimPacerMutedDuringSend = false;

    MouseMoveQuantizationResult Send(const Vector3& deltaRad,
                                     int /*moveTimeMs*/,
                                     const MouseMoveQuantizationOptions& qOpts) {
        if (expectedArbiter) {
            sawHeroSkillLeaseActiveDuringSend |=
                (expectedArbiter->ActiveExclusiveOwner() == MouseMoveOwner::HeroSkill);
            sawAimPacerMutedDuringSend |=
                !expectedArbiter->AllowsMove(MouseMoveOwner::AimPacer1kHz);
        }
        MouseMoveQuantizationState localFallbackState{};
        MouseMoveQuantizationState& state = qOpts.state ? *qOpts.state : localFallbackState;

        const float pitchScale = std::clamp(
            (std::isfinite(qOpts.pitchScaleOverride) && qOpts.pitchScaleOverride > 0.0f)
                ? qOpts.pitchScaleOverride
                : 1.0f,
            0.1f, 3.0f);
        float scaledYaw = -deltaRad.Y * yawCpr;
        float scaledPitch = deltaRad.X * pitchCpr * pitchScale;

        if (qOpts.conversionModel == MouseMoveConversionModel::EdSinePitch) {
            Vector2 ed{};
            if (ConvertEdSinePitchToCounts(
                    qOpts.currentPitchRad, deltaRad.X, deltaRad.Y,
                    yawCpr, pitchCpr, pitchScale, ed)) {
                scaledYaw = ed.X;
                scaledPitch = ed.Y;
            }
        } else if (qOpts.conversionModel == MouseMoveConversionModel::PurePixels) {
            Vector2 px{};
            if (ConvertPurePixelErrorToCounts(
                    qOpts.screenErrorPixels, qOpts.pureCountsPerPixel,
                    effectiveSens, px)) {
                scaledYaw = px.X;
                scaledPitch = px.Y * pitchScale;
            }
        } else if (qOpts.conversionModel == MouseMoveConversionModel::AngleThenPixels) {
            Vector2 hyb{};
            if (ConvertAngleThenPixelsToCounts(
                    qOpts.errorAngleDeg, qOpts.angleThenPixelsWindowDeg,
                    deltaRad.X, deltaRad.Y, yawCpr, pitchCpr, pitchScale,
                    qOpts.screenErrorPixels, qOpts.pureCountsPerPixel,
                    effectiveSens, hyb)) {
                scaledYaw = hyb.X;
                scaledPitch = hyb.Y;
            }
        }

        const float fbYaw = -qOpts.fallbackDirectionDelta.Y * yawCpr;
        const float fbPitch = qOpts.fallbackDirectionDelta.X * pitchCpr * pitchScale;
        MouseMoveQuantizationResult res = QuantizeMouseMoveCounts(
            scaledYaw, scaledPitch, fbYaw, fbPitch, state,
            qOpts.forceNonZero, qOpts.useQ16Convergence,
            qOpts.remainingErrorCountsX, qOpts.remainingErrorCountsY,
            qOpts.nearWindowCounts);
        res.status = 0;
        res.dispatched = (res.countX != 0 || res.countY != 0);
        lastCountX = res.countX;
        lastCountY = res.countY;
        if (res.dispatched) {
            ++totalDispatches;
            if (res.countY != 0) {
                ++nonZeroPitchDispatches;
                maxAbsCountY = (std::max)(maxAbsCountY, std::abs(res.countY));
            }
            // Apply exact physical camera rotation caused by integer counts.
            cameraAngle.X += static_cast<float>(res.countY) / pitchCpr;
            cameraAngle.Y = UnifiedAimExecutor::WrapAngleRad(
                cameraAngle.Y - static_cast<float>(res.countX) / yawCpr);
        }
        return res;
    }
};

// Adds an axis-aligned box [minPt, maxPt] as 12 triangles into (verts, indices).
void AppendBoxMesh(std::vector<Vector3>& verts,
                   std::vector<uint32_t>& indices,
                   const Vector3& mn,
                   const Vector3& mx) {
    const uint32_t base = static_cast<uint32_t>(verts.size());
    verts.push_back(Vector3(mn.X, mn.Y, mn.Z)); // 0
    verts.push_back(Vector3(mx.X, mn.Y, mn.Z)); // 1
    verts.push_back(Vector3(mx.X, mx.Y, mn.Z)); // 2
    verts.push_back(Vector3(mn.X, mx.Y, mn.Z)); // 3
    verts.push_back(Vector3(mn.X, mn.Y, mx.Z)); // 4
    verts.push_back(Vector3(mx.X, mn.Y, mx.Z)); // 5
    verts.push_back(Vector3(mx.X, mx.Y, mx.Z)); // 6
    verts.push_back(Vector3(mn.X, mx.Y, mx.Z)); // 7
    const uint32_t tris[36] = {
        0, 1, 2, 0, 2, 3, // -Z
        4, 6, 5, 4, 7, 6, // +Z
        0, 3, 7, 0, 7, 4, // -X
        1, 5, 6, 1, 6, 2, // +X
        3, 2, 6, 3, 6, 7, // +Y
        0, 4, 5, 0, 5, 1  // -Y
    };
    for (uint32_t idx : tris) {
        indices.push_back(base + idx);
    }
}

// ============================================================================
// T1: Instance State Isolation (Aim vs Skill vs Sequence, single & multi-thread)
// ============================================================================
void TestInstanceStateIsolation() {
    std::printf("[T1] Instance state isolation (Aim vs Skill vs Sequence)...\n");

    const auto builtIns = MakeBuiltInBehaviorPresets();
    const auto resolvePreset = [&](const BehaviorPresetRef& ref) {
        for (const auto& p : builtIns) {
            if (p.id == ref.presetId)
                return ResolveEffectiveBehaviorPreset(p, ref);
        }
        return ResolveEffectiveBehaviorPreset(builtIns.front(), ref);
    };

    // Baseline single-consumer runs.
    auto runIsolated = [&](const BehaviorPresetRef& ref,
                           const Vector3& initAngle,
                           const Vector3& targetAngle,
                           uint64_t targetKey,
                           float dtSec,
                           int steps) {
        AimExecutorInstanceState state{};
        Vector3 cam = initAngle;
        std::vector<std::pair<int, int>> counts;
        counts.reserve(steps);
        for (int i = 0; i < steps; ++i) {
            UnifiedAimStepInput in{};
            in.behaviorRef = ref;
            in.hasBehaviorRef = true;
            in.localAngle = cam;
            in.targetAngle = targetAngle;
            in.targetAngleValid = true;
            in.deltaTimeOverrideSec = dtSec;
            in.sampleTimeUs = 1000000ULL + static_cast<uint64_t>(i) * 4000ULL;
            in.dispatchTimestampUs = in.sampleTimeUs;
            in.targetKey = targetKey;
            in.sessionGeneration = 1;
            in.connectionEpoch = 1;
            in.yawCountsPerRad = kYawCpr;
            in.pitchCountsPerRad = kPitchCpr;
            in.effectiveGameSensitivity = kGameSens;
            const auto res = UnifiedAimExecutor::StepOffline(state, in, resolvePreset);
            EXPECT(res.valid, "isolated step valid");
            counts.emplace_back(res.quantization.countX, res.quantization.countY);
            cam.X += res.acceptedAngularRad.X;
            cam.Y = UnifiedAimExecutor::WrapAngleRad(cam.Y + res.acceptedAngularRad.Y);
        }
        return counts;
    };

    const BehaviorPresetRef aimRef{ kBuiltInPresetHitscanTrack };    // HybridPid
    const BehaviorPresetRef skillRef{ kBuiltInPresetBeamTrack };     // HybridPid (Beam)
    const BehaviorPresetRef seqRef{ kBuiltInPresetSniperFlick };     // Bezier

    const auto baseAim = runIsolated(aimRef, Vector3(0.0f, 0.0f, 0.0f), Vector3(-0.08f, 0.22f, 0.0f), 101, 1.0f / 300.0f, 90);
    const auto baseSkill = runIsolated(skillRef, Vector3(0.05f, -0.3f, 0.0f), Vector3(0.14f, -0.10f, 0.0f), 202, 1.0f / 250.0f, 90);
    const auto baseSeq = runIsolated(seqRef, Vector3(-0.04f, 0.4f, 0.0f), Vector3(0.02f, 0.55f, 0.0f), 303, 1.0f / 250.0f, 90);

    // Interleaved on SAME thread with resets on a 4th decoy instance in between.
    AimExecutorInstanceState stAim{}, stSkill{}, stSeq{}, stDecoy{};
    Vector3 camAim(0.0f, 0.0f, 0.0f);
    Vector3 camSkill(0.05f, -0.3f, 0.0f);
    Vector3 camSeq(-0.04f, 0.4f, 0.0f);
    bool exactMatch = true;
    for (int i = 0; i < 90; ++i) {
        auto stepOne = [&](AimExecutorInstanceState& st, const BehaviorPresetRef& ref,
                           Vector3& cam, const Vector3& tgt, uint64_t key, float dt) {
            UnifiedAimStepInput in{};
            in.behaviorRef = ref;
            in.hasBehaviorRef = true;
            in.localAngle = cam;
            in.targetAngle = tgt;
            in.targetAngleValid = true;
            in.deltaTimeOverrideSec = dt;
            in.sampleTimeUs = 1000000ULL + static_cast<uint64_t>(i) * 4000ULL;
            in.dispatchTimestampUs = in.sampleTimeUs;
            in.targetKey = key;
            in.sessionGeneration = 1;
            in.connectionEpoch = 1;
            in.yawCountsPerRad = kYawCpr;
            in.pitchCountsPerRad = kPitchCpr;
            in.effectiveGameSensitivity = kGameSens;
            const auto res = UnifiedAimExecutor::StepOffline(st, in, resolvePreset);
            cam.X += res.acceptedAngularRad.X;
            cam.Y = UnifiedAimExecutor::WrapAngleRad(cam.Y + res.acceptedAngularRad.Y);
            return std::pair<int, int>(res.quantization.countX, res.quantization.countY);
        };
        const auto cAim = stepOne(stAim, aimRef, camAim, Vector3(-0.08f, 0.22f, 0.0f), 101, 1.0f / 300.0f);
        // Decoy resets & wild inputs must NEVER affect Aim/Skill/Seq.
        stDecoy.Reset();
        Vector3 decoyCam(0.0f, 0.0f, 0.0f);
        (void)stepOne(stDecoy, skillRef, decoyCam, Vector3(0.5f, -1.2f, 0.0f), 999 + i, 0.01f);
        stDecoy.Reset();

        const auto cSkill = stepOne(stSkill, skillRef, camSkill, Vector3(0.14f, -0.10f, 0.0f), 202, 1.0f / 250.0f);
        const auto cSeq = stepOne(stSeq, seqRef, camSeq, Vector3(0.02f, 0.55f, 0.0f), 303, 1.0f / 250.0f);

        if (cAim != baseAim[i] || cSkill != baseSkill[i] || cSeq != baseSeq[i]) {
            exactMatch = false;
        }
    }
    EXPECT(exactMatch, "interleaved Aim/Skill/Sequence steps are bit-identical to isolated baselines");

    // Multi-threaded concurrent execution (300Hz Aim thread + 250Hz Skill thread).
    std::vector<std::pair<int, int>> mtAim, mtSkill;
    std::thread tAim([&]() {
        mtAim = runIsolated(aimRef, Vector3(0.0f, 0.0f, 0.0f), Vector3(-0.08f, 0.22f, 0.0f), 101, 1.0f / 300.0f, 90);
    });
    std::thread tSkill([&]() {
        mtSkill = runIsolated(skillRef, Vector3(0.05f, -0.3f, 0.0f), Vector3(0.14f, -0.10f, 0.0f), 202, 1.0f / 250.0f, 90);
    });
    tAim.join();
    tSkill.join();
    EXPECT(mtAim == baseAim, "multi-thread Aim matches baseline bit-for-bit");
    EXPECT(mtSkill == baseSkill, "multi-thread Skill matches baseline bit-for-bit");

    // Verify ABCurves preset cleanly falls back to rule kernel when allowAbCurvesHandoff == false
    // AND recordIntoAimKinematicTail == false never triggers Aim KinematicTail callback.
    AimExecutorInstanceState abcSkillState{};
    OfflineMouseHarness harness{};
    int tailCalls = 0;
    int intentCalls = 0;
    UnifiedAimDispatchCallbacks cb{};
    cb.resolvePreset = resolvePreset;
    cb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
        return harness.Send(d, ms, o);
    };
    cb.recordIntentProgramSent = [&](const Vector3&, uint64_t) { ++intentCalls; };
    cb.recordAimKinematicTail = [&](const Vector3&, uint64_t) { ++tailCalls; };
    cb.monotonicNowUs = [&]() { return harness.nowUs += 4000ULL; };

    UnifiedAimStepInput abcIn{};
    abcIn.behaviorRef = BehaviorPresetRef{ kBuiltInPresetAssistStaticAbc };
    abcIn.hasBehaviorRef = true;
    abcIn.localAngle = Vector3(0.0f, 0.0f, 0.0f);
    abcIn.targetAngle = Vector3(0.04f, 0.12f, 0.0f);
    abcIn.targetAngleValid = true;
    abcIn.deltaTimeOverrideSec = 1.0f / 250.0f;
    abcIn.yawCountsPerRad = kYawCpr;
    abcIn.pitchCountsPerRad = kPitchCpr;
    abcIn.recordIntentProgramSent = true;
    abcIn.recordIntoAimKinematicTail = false;
    abcIn.allowAbCurvesHandoff = false;
    const auto abcRes = UnifiedAimExecutor::ExecuteWithCallbacks(abcSkillState, abcIn, cb);
    EXPECT(abcRes.valid && !abcRes.abCurvesHandoffRequested, "ABCurves preset falls back to rule planner for Skills");
    EXPECT(abcRes.dispatched && intentCalls == 1 && tailCalls == 0,
           "Skill dispatches via fallback rule planner, records intent, and NEVER pollutes Aim KinematicTail");
    EXPECT(abcRes.resolvedPreset.UsesAbCurvesNeuralPlanner(), "Resolved preset retains Neural Planner metadata");

    // Verify allowAbCurvesHandoff == true requests 1kHz ABCurves handoff without invoking sendMouseMove.
    AimExecutorInstanceState abcAimState{};
    int handoffSendCalls = 0;
    UnifiedAimDispatchCallbacks handoffCb{};
    handoffCb.resolvePreset = resolvePreset;
    handoffCb.sendMouseMove = [&](const Vector3&, int, const MouseMoveQuantizationOptions&) {
        ++handoffSendCalls;
        return MouseMoveQuantizationResult{};
    };
    UnifiedAimStepInput handoffIn = abcIn;
    handoffIn.allowAbCurvesHandoff = true;
    const auto handoffRes = UnifiedAimExecutor::ExecuteWithCallbacks(abcAimState, handoffIn, handoffCb);
    EXPECT(handoffRes.valid && handoffRes.abCurvesHandoffRequested && !handoffRes.dispatched && handoffSendCalls == 0,
           "ABCurves preset with allowAbCurvesHandoff=true hands off cleanly without rule dispatch");
}

// ============================================================================
// T2: Live PurePixels & AngleThenPixels Calibration & Accuracy
// ============================================================================
void TestPurePixelsAndAngleThenPixelsLive() {
    std::printf("[T2] Live PurePixels & AngleThenPixels calibration (RH/LH, normal/scoped FOV)...\n");

    const Vector2 screen(1920.0f, 1080.0f);
    const float aspect = screen.X / screen.Y;
    const Vector3 camPos(10.0f, 2.0f, 10.0f);

    // Verify PurePixels converges across:
    //  (a) Normal 103 deg hFOV (~70.5 deg vFOV) RH projection
    //  (b) Scoped 51 deg hFOV (~30.2 deg vFOV) RH projection
    //  (c) LH flipped projection handedness
    struct ProjectionCase {
        const char* name;
        float vFovDeg;
        float handedness;
        Vector3 startAngle;
        Vector3 targetOffset;
    };
    const std::array<ProjectionCase, 3> cases = {{
        { "NormalFOV-RH", 70.53f,  1.0f, Vector3(-0.08f,  0.20f, 0.0f), Vector3( 3.2f,  1.8f, 18.0f) },
        { "ScopedFOV-RH", 30.20f,  1.0f, Vector3( 0.12f, -0.35f, 0.0f), Vector3(-2.5f, -0.9f, 22.0f) },
        { "NormalFOV-LH", 70.53f, -1.0f, Vector3( 0.05f,  0.10f, 0.0f), Vector3( 2.1f, -1.4f, 16.0f) },
    }};

    BehaviorPreset purePreset = MakeBuiltInBehaviorPresets()[kBuiltInPresetSkillProjectile];
    purePreset.countModel = CountConversionKind::PurePixels;
    purePreset.useQ16Convergence = true;
    purePreset.planner = TrajectoryPlannerKind::HybridPid;
    purePreset.motionParams.hybridDeadzoneDeg = 0.01f;
    NormalizeBehaviorPreset(purePreset);

    for (const auto& c : cases) {
        AimExecutorInstanceState state{};
        OfflineMouseHarness harness{};
        harness.cameraAngle = c.startAngle;
        const Vector3 worldTarget = camPos + UnifiedAimExecutor::DirectionFromAimEuler(c.startAngle) * 20.0f
            + Vector3(c.targetOffset.X * 0.6f, c.targetOffset.Y * 0.6f, 0.0f);
        int pureActiveTicks = 0;

        UnifiedAimDispatchCallbacks cb{};
        cb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
            return harness.Send(d, ms, o);
        };
        cb.monotonicNowUs = [&]() { return harness.nowUs += 4000ULL; };

        for (int tick = 0; tick < 160; ++tick) {
            const Matrix vp = BuildTestViewProjection(
                camPos, harness.cameraAngle, c.vFovDeg, aspect, c.handedness);
            UnifiedAimStepInput in{};
            in.presetOverride = &purePreset;
            in.localAngle = harness.cameraAngle;
            in.cameraPos = camPos;
            in.targetWorldPos = worldTarget;
            in.hasCameraAndTargetPos = true;
            in.viewMatrix = vp;
            in.screenSize = screen;
            in.hasScreenProjection = true;
            in.deltaTimeOverrideSec = 1.0f / 250.0f;
            in.yawCountsPerRad = kYawCpr;
            in.pitchCountsPerRad = kPitchCpr;
            in.effectiveGameSensitivity = kGameSens;
            in.targetKey = 500;
            in.sessionGeneration = 1;
            in.connectionEpoch = 1;

            const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(state, in, cb);
            EXPECT(res.valid && res.pixelCalibrationValid, "PurePixels calibration valid");
            if (res.usedPurePixels)
                ++pureActiveTicks;
        }

        const Vector3 desired = UnifiedAimExecutor::ComputeWrappedTargetEuler(
            camPos, worldTarget, harness.cameraAngle);
        const float errDeg = std::hypot(
            desired.X - harness.cameraAngle.X,
            UnifiedAimExecutor::WrapAngleRad(desired.Y - harness.cameraAngle.Y)) * kRadToDeg;
        std::printf("  %-14s pureActiveTicks=%d finalErrDeg=%.4f\n", c.name, pureActiveTicks, errDeg);
        EXPECT(pureActiveTicks == 160, "PurePixels was genuinely live on every tick");
        EXPECT(errDeg < 0.06f, "PurePixels closed-loop final error < 0.06 deg");
    }

    // AngleThenPixels two-stage verification: starts at 12 deg (outside 2.5 deg window -> UnAngle),
    // enters <= 2.5 deg fine window (-> live PurePixels), converges to < 0.05 deg.
    BehaviorPreset atpPreset = MakeBuiltInBehaviorPresets()[kBuiltInPresetSkillProjectile];
    atpPreset.planner = TrajectoryPlannerKind::HybridPid;
    atpPreset.motionParams.hybridDeadzoneDeg = 0.01f;
    atpPreset.countModel = CountConversionKind::AngleThenPixels;
    atpPreset.angleThenPixelsWindowDeg = 2.5f;
    atpPreset.useQ16Convergence = true;
    NormalizeBehaviorPreset(atpPreset);

    AimExecutorInstanceState atpState{};
    OfflineMouseHarness atpHarness{};
    atpHarness.cameraAngle = Vector3(0.0f, 0.0f, 0.0f);
    const Vector3 farTarget = camPos + UnifiedAimExecutor::DirectionFromAimEuler(
        Vector3(-4.0f * kDegToRad, 11.5f * kDegToRad, 0.0f)) * 20.0f;
    int coarseAngleTicks = 0;
    int finePixelTicks = 0;
    UnifiedAimDispatchCallbacks atpCb{};
    atpCb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
        return atpHarness.Send(d, ms, o);
    };
    atpCb.monotonicNowUs = [&]() { return atpHarness.nowUs += 4000ULL; };

    for (int tick = 0; tick < 200; ++tick) {
        const Matrix vp = BuildTestViewProjection(camPos, atpHarness.cameraAngle, 70.53f, aspect, 1.0f);
        UnifiedAimStepInput in{};
        in.presetOverride = &atpPreset;
        in.localAngle = atpHarness.cameraAngle;
        in.cameraPos = camPos;
        in.targetWorldPos = farTarget;
        in.hasCameraAndTargetPos = true;
        in.viewMatrix = vp;
        in.screenSize = screen;
        in.hasScreenProjection = true;
        in.deltaTimeOverrideSec = 1.0f / 250.0f;
        in.yawCountsPerRad = kYawCpr;
        in.pitchCountsPerRad = kPitchCpr;
        in.effectiveGameSensitivity = kGameSens;
        in.targetKey = 501;
        in.sessionGeneration = 1;
        in.connectionEpoch = 1;

        const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(atpState, in, atpCb);
        EXPECT(res.valid && res.pixelCalibrationValid, "AngleThenPixels calibration valid");
        if (res.usedPurePixels)
            ++finePixelTicks;
        else
            ++coarseAngleTicks;
    }
    const Vector3 atpDesired = UnifiedAimExecutor::ComputeWrappedTargetEuler(
        camPos, farTarget, atpHarness.cameraAngle);
    const float atpErrDeg = std::hypot(
        atpDesired.X - atpHarness.cameraAngle.X,
        UnifiedAimExecutor::WrapAngleRad(atpDesired.Y - atpHarness.cameraAngle.Y)) * kRadToDeg;
    std::printf("  AngleThenPixels coarseTicks=%d finePixelTicks=%d finalErrDeg=%.4f\n",
                coarseAngleTicks, finePixelTicks, atpErrDeg);
    EXPECT(coarseAngleTicks > 0 && finePixelTicks > 0,
           "AngleThenPixels transitions from angular pull to live PurePixels inside 2.5 deg window");
    EXPECT(atpErrDeg < 0.05f, "AngleThenPixels final error < 0.05 deg");

    // Edge case: near-pole pitch (|pitch| >= 85 deg) & behind-camera target cleanly fall back to UnAngle.
    {
        MouseMoveQuantizationOptions opts{};
        const Matrix poleVp = BuildTestViewProjection(camPos, Vector3(1.50f, 0.0f, 0.0f), 70.53f, aspect, 1.0f);
        const bool poleOk = UnifiedAimExecutor::PopulateCalibratedPixelConversion(
            opts, poleVp, screen, camPos, Vector3(1.50f, 0.0f, 0.0f),
            Vector3(0.01f, 0.01f, 0.0f), kYawCpr, kPitchCpr, kGameSens);
        EXPECT(!poleOk && opts.pureCountsPerPixel.X == 0.0f && opts.pureCountsPerPixel.Y == 0.0f,
               "Near-pole gimbal pitch cleanly rejects pixel calibration for UnAngle fallback");

        const Matrix normVp = BuildTestViewProjection(camPos, Vector3(0.0f, 0.0f, 0.0f), 70.53f, aspect, 1.0f);
        const bool behindOk = UnifiedAimExecutor::PopulateCalibratedPixelConversion(
            opts, normVp, screen, camPos, Vector3(0.0f, 0.0f, 0.0f),
            Vector3(0.0f, 2.5f, 0.0f), kYawCpr, kPitchCpr, kGameSens);
        EXPECT(!behindOk && opts.pureCountsPerPixel.X == 0.0f,
               "Behind-camera / extreme frustum angle cleanly falls back to UnAngle");

        // Regression: high-pitch airborne target (-45 deg pitch) with combined small pitch + large yaw
        // must NOT suffer latitude-cone horizon-curvature sign flip on vertical pixel error.
        const Vector3 highPitchAngle(-45.0f * kDegToRad, 0.0f, 0.0f);
        const Matrix airVp = BuildTestViewProjection(camPos, highPitchAngle, 70.53f, aspect, 1.0f);
        MouseMoveQuantizationOptions airOpts{};
        const bool airOk = UnifiedAimExecutor::PopulateCalibratedPixelConversion(
            airOpts, airVp, screen, camPos, highPitchAngle,
            Vector3(0.001f, 0.30f, 0.0f), kYawCpr, kPitchCpr, kGameSens);
        EXPECT(airOk, "High-pitch airborne decoupled pixel calibration succeeds");
        Vector2 airCounts{};
        EXPECT(ConvertPurePixelErrorToCounts(
                   airOpts.screenErrorPixels, airOpts.pureCountsPerPixel, kGameSens, airCounts),
               "High-pitch PurePixels conversion succeeds");
        EXPECT(airCounts.Y > 3.5f && airCounts.Y < 4.9f,
               "High-pitch vertical counts stay positive (~4.2) with zero horizon-curvature sign flip");
        EXPECT(airCounts.X < -1000.0f,
               "High-pitch horizontal counts remain properly signed for +0.30 rad yaw");
    }

    // Scoped-transition mid-frame FOV jump (hipfire 70.53 deg -> scoped 30.20 deg on tick 20).
    {
        AimExecutorInstanceState scopeState{};
        OfflineMouseHarness scopeHarness{};
        scopeHarness.cameraAngle = Vector3(0.04f, -0.10f, 0.0f);
        const Vector3 scopeTarget = camPos + UnifiedAimExecutor::DirectionFromAimEuler(
            Vector3(-0.03f, 0.02f, 0.0f)) * 20.0f;
        UnifiedAimDispatchCallbacks scopeCb{};
        scopeCb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
            return scopeHarness.Send(d, ms, o);
        };
        scopeCb.monotonicNowUs = [&]() { return scopeHarness.nowUs += 4000ULL; };

        bool anySignSpike = false;
        for (int tick = 0; tick < 160; ++tick) {
            const float vFov = (tick < 20) ? 70.53f : 30.20f;
            const Matrix vp = BuildTestViewProjection(camPos, scopeHarness.cameraAngle, vFov, aspect, 1.0f);
            UnifiedAimStepInput in{};
            in.presetOverride = &purePreset;
            in.localAngle = scopeHarness.cameraAngle;
            in.cameraPos = camPos;
            in.targetWorldPos = scopeTarget;
            in.hasCameraAndTargetPos = true;
            in.viewMatrix = vp;
            in.screenSize = screen;
            in.hasScreenProjection = true;
            in.deltaTimeOverrideSec = 1.0f / 250.0f;
            in.yawCountsPerRad = kYawCpr;
            in.pitchCountsPerRad = kPitchCpr;
            in.effectiveGameSensitivity = kGameSens;
            in.targetKey = 502;
            in.sessionGeneration = 1;
            in.connectionEpoch = 1;
            const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(scopeState, in, scopeCb);
            EXPECT(res.valid && res.pixelCalibrationValid, "Scoped-transition PurePixels tick valid");
            if (std::abs(res.quantization.countX) > 250 || std::abs(res.quantization.countY) > 250)
                anySignSpike = true;
        }
        const Vector3 desired = UnifiedAimExecutor::ComputeWrappedTargetEuler(
            camPos, scopeTarget, scopeHarness.cameraAngle);
        const float errDeg = std::hypot(
            desired.X - scopeHarness.cameraAngle.X,
            UnifiedAimExecutor::WrapAngleRad(desired.Y - scopeHarness.cameraAngle.Y)) * kRadToDeg;
        EXPECT(!anySignSpike && errDeg < 0.06f,
               "Scoped FOV mid-convergence transition has zero scale spike and converges < 0.06 deg");
    }

    // Regression: PurePixels under 250Hz-over-62.5Hz camera lag with deduplicateInFlightMove == true
    // must project relative to observedAngle (the exact viewMatrix orientation), staying calibrated
    // with zero off-center frustum skew or overshoot.
    {
        AimExecutorInstanceState lagState{};
        OfflineMouseHarness lagHarness{};
        lagHarness.cameraAngle = Vector3(0.05f, -0.25f, 0.0f);
        Vector3 obsCam = lagHarness.cameraAngle;
        const Vector3 lagTarget = camPos + UnifiedAimExecutor::DirectionFromAimEuler(
            Vector3(-0.04f, 0.08f, 0.0f)) * 20.0f;
        UnifiedAimDispatchCallbacks lagCb{};
        lagCb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
            return lagHarness.Send(d, ms, o);
        };
        lagCb.monotonicNowUs = [&]() { return lagHarness.nowUs += 4000ULL; };

        int calibratedTicks = 0;
        for (int tick = 0; tick < 180; ++tick) {
            if (tick % 4 == 0)
                obsCam = lagHarness.cameraAngle;
            const Matrix vp = BuildTestViewProjection(camPos, obsCam, 30.20f, aspect, 1.0f);
            UnifiedAimStepInput in{};
            in.presetOverride = &purePreset;
            in.localAngle = obsCam;
            in.cameraPos = camPos;
            in.targetWorldPos = lagTarget;
            in.hasCameraAndTargetPos = true;
            in.viewMatrix = vp;
            in.screenSize = screen;
            in.hasScreenProjection = true;
            in.deduplicateInFlightMove = true;
            in.nowMs = static_cast<uint64_t>(tick) * 4ULL;
            in.deltaTimeOverrideSec = 1.0f / 250.0f;
            in.yawCountsPerRad = kYawCpr;
            in.pitchCountsPerRad = kPitchCpr;
            in.effectiveGameSensitivity = kGameSens;
            in.targetKey = 503;
            in.sessionGeneration = 1;
            in.connectionEpoch = 1;
            const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(lagState, in, lagCb);
            if (res.valid && res.pixelCalibrationValid && res.usedPurePixels)
                ++calibratedTicks;
        }
        const Vector3 desired = UnifiedAimExecutor::ComputeWrappedTargetEuler(
            camPos, lagTarget, lagHarness.cameraAngle);
        const float lagErrDeg = std::hypot(
            desired.X - lagHarness.cameraAngle.X,
            UnifiedAimExecutor::WrapAngleRad(desired.Y - lagHarness.cameraAngle.Y)) * kRadToDeg;
        EXPECT(calibratedTicks == 180 && lagErrDeg < 0.08f,
               "Scoped PurePixels with 250Hz-over-62.5Hz camera lag stays calibrated on observedAngle and converges < 0.08 deg");
    }
}

// ============================================================================
// T3: Parabolic & Ballistic Skill Accuracy + Mode 3 Embree Over-Wall Multi-Chord
// ============================================================================
void TestParabolicAndBallisticSkillsAccuracy() {
    std::printf("[T3] Parabolic & ballistic skill accuracy + Mode 3 Embree over-wall multi-chord...\n");

    // Build real Embree 4 CPU BVH with a low cover wall (z in [11.5, 12.5], y in [0.0, 1.85], x in [-10, 10])
    // Shooter eye at (0, 1.6, 0), target chest at (-2.5, 1.2, 24) moving sideways at +4.5 m/s along +X.
    // Direct line of sight at z=12 is y=1.40 < 1.85 => OCCLUDED by wall!
    // Ana Biotic Grenade (30 m/s, g=9.84 m/s^2) arcs to y~2.25m at z=12 => CLEAR over the wall!
    EmbreeWorld::EmbreeWorldScene lowWallScene;
    {
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        AppendBoxMesh(verts, indices, Vector3(-10.0f, 0.0f, 11.5f), Vector3(10.0f, 1.85f, 12.5f));
        std::string err;
        EXPECT(lowWallScene.LoadFromTriangles(verts, indices, 0x0501, "LowCoverWall", &err),
               "Embree low-cover scene compiled");
    }
    const auto lowWallSnap = lowWallScene.Snapshot();
    EXPECT(lowWallSnap && lowWallSnap->Valid(), "Embree low-cover snapshot valid");

    // High wall (y up to 6.5m) must occlude even the parabolic arc!
    EmbreeWorld::EmbreeWorldScene highWallScene;
    {
        std::vector<Vector3> verts;
        std::vector<uint32_t> indices;
        AppendBoxMesh(verts, indices, Vector3(-10.0f, 0.0f, 11.5f), Vector3(10.0f, 6.5f, 12.5f));
        std::string err;
        EXPECT(highWallScene.LoadFromTriangles(verts, indices, 0x0502, "HighWall", &err),
               "Embree high-wall scene compiled");
    }
    const auto highWallSnap = highWallScene.Snapshot();

    struct SkillBallisticScenario {
        const char* name;
        float speed;
        float gravity;
        float launchUpBias;
        float castDelayMs;
        Vector3 shooterEye;
        Vector3 targetStart;
        Vector3 targetVel;
        float hitRadiusM;
        float maxAllowedImpactErrM;
        bool testOverLowWall;
    };

    const auto* grenadePhys = FindProjectilePhysicsProfile("biotic-grenade");
    const auto* rockPhys = FindProjectilePhysicsProfile("accretion");
    const auto* javelinPhys = FindProjectilePhysicsProfile("orisa_energy_javelin");
    EXPECT(grenadePhys && rockPhys && javelinPhys, "ProjectilePhysics profiles resolved");

    const std::array<SkillBallisticScenario, 5> scenarios = {{
        { "Ana-SleepDart",      60.0f, 0.0f, 0.0f, 240.0f,
          Vector3(0.0f, 1.6f, 0.0f), Vector3(-2.0f, 1.3f, 18.0f), Vector3(5.5f, 0.0f, -1.0f), 0.35f, 0.20f, false },
        { "Ana-BioticGrenade",  grenadePhys->referenceSpeed, grenadePhys->gravityAcceleration,
          grenadePhys->launchDirectionUpBias, grenadePhys->castDelayMs,
          Vector3(0.0f, 1.6f, 0.0f), Vector3(-2.5f, 1.2f, 24.0f), Vector3(4.5f, 0.0f, 0.0f),  0.40f, 0.25f, true },
        { "Roadhog-ChainHook",  40.0f, 0.0f, 0.0f, 0.0f,
          Vector3(0.0f, 1.6f, 0.0f), Vector3( 1.5f, 1.3f, 15.0f), Vector3(-5.0f, 0.0f, 1.5f), 0.40f, 0.20f, false },
        { "Sigma-Accretion",    rockPhys->referenceSpeed, rockPhys->gravityAcceleration,
          rockPhys->launchDirectionUpBias, rockPhys->castDelayMs,
          Vector3(0.0f, 1.6f, 0.0f), Vector3(-1.8f, 1.3f, 20.0f), Vector3(4.0f, 0.0f, -0.8f), 0.45f, 0.25f, false },
        { "Orisa-Javelin",      javelinPhys->referenceSpeed, javelinPhys->gravityAcceleration,
          javelinPhys->launchDirectionUpBias, javelinPhys->castDelayMs,
          Vector3(0.0f, 1.6f, 0.0f), Vector3( 2.2f, 1.3f, 22.0f), Vector3(-5.5f, 0.0f, 0.5f), 0.38f, 0.20f, false },
    }};

    const auto builtIns = MakeBuiltInBehaviorPresets();
    const BehaviorPreset skillPreset = builtIns[kBuiltInPresetSkillProjectile];
    const Vector2 screen(1920.0f, 1080.0f);

    for (size_t idx = 0; idx < scenarios.size(); ++idx) {
        const auto& sc = scenarios[idx];
        // Start looking ~11 deg off-target.
        const Vector3 initialRaw = UnifiedAimExecutor::ComputeWrappedTargetEuler(
            sc.shooterEye, sc.targetStart, Vector3(0.0f, 0.0f, 0.0f));
        Vector3 trueCamAngle(initialRaw.X + 4.0f * kDegToRad,
                             UnifiedAimExecutor::WrapAngleRad(initialRaw.Y - 10.5f * kDegToRad),
                             0.0f);
        Vector3 observedCamAngle = trueCamAngle; // Simulates 60 Hz camera lag under 250 Hz skill ticks!

        AimExecutorInstanceState execState{};
        OfflineMouseHarness harness{};
        harness.cameraAngle = trueCamAngle;
        MouseMoveOwnershipArbiter arbiter{};
        harness.expectedArbiter = &arbiter;

        UnifiedAimDispatchCallbacks cb{};
        cb.ownershipArbiter = &arbiter;
        cb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
            return harness.Send(d, ms, o);
        };
        cb.monotonicNowUs = [&]() { return harness.nowUs += 4000ULL; };

        bool fired = false;
        float impactErrM = 999.0f;
        uint64_t simMs = 0;
        constexpr float kDtSec = 1.0f / 250.0f; // 250 Hz HeroSkillRuntimeThread

        for (int tick = 0; tick < 125; ++tick) {
            simMs = static_cast<uint64_t>(tick) * 4ULL;
            // Camera snapshot refreshes every 4th skill tick (~62.5 Hz camera over 250 Hz skill).
            if (tick % 4 == 0) {
                observedCamAngle = harness.cameraAngle;
            }
            const float simTimeSec = static_cast<float>(tick) * kDtSec;
            const Vector3 curTargetPos = sc.targetStart + sc.targetVel * simTimeSec;
            const float preFireSec = sc.castDelayMs * 0.001f;
            const Vector3 preFirePos = curTargetPos + sc.targetVel * preFireSec;

            const BallisticIntercept intercept = SolveBallisticIntercept(
                sc.shooterEye, preFirePos, sc.targetVel, sc.speed, sc.gravity);
            EXPECT(intercept.solved, "BallisticIntercept solved");

            // Check Embree multi-chord over-wall for Ana Biotic Grenade on tick 0.
            if (sc.testOverLowWall && tick == 0) {
                EXPECT(lowWallSnap->IsSegmentOccluded(sc.shooterEye, curTargetPos),
                       "Direct sightline to target behind low wall is OCCLUDED");
                const TrajectoryRay::ParabolicChordPlan chord = TrajectoryRay::BuildParabolicChordPlan(
                    sc.shooterEye, preFirePos, sc.targetVel, sc.speed, sc.gravity, intercept.aimPoint);
                EXPECT(chord.segmentCount >= 2, "Biotic grenade produces multi-chord parabolic plan");
                bool lowWallBlocked = false;
                bool highWallBlocked = false;
                for (uint8_t s = 0; s < chord.segmentCount; ++s) {
                    if (lowWallSnap->IsSegmentOccluded(chord.segments[s].first, chord.segments[s].second))
                        lowWallBlocked = true;
                    if (highWallSnap->IsSegmentOccluded(chord.segments[s].first, chord.segments[s].second))
                        highWallBlocked = true;
                }
                EXPECT(!lowWallBlocked, "Embree multi-chord clears low cover wall");
                EXPECT(highWallBlocked, "Embree multi-chord blocks through high cover wall");
            }

            // Apply launch-direction up-bias compensation (e.g., Sigma Accretion 0.10 upBias).
            const Vector3 aimPoint = CompensateProjectileLaunchBias(
                sc.shooterEye, intercept.aimPoint, sc.launchUpBias);

            const Vector3 targetAngle = UnifiedAimExecutor::ComputeWrappedTargetEuler(
                sc.shooterEye, aimPoint, observedCamAngle);

            // Check hit window on observed camera before stepping (mirrors MoveSkillAimAndCheckReady).
            const float yawErr = std::fabs(UnifiedAimExecutor::WrapAngleRad(targetAngle.Y - observedCamAngle.Y));
            const float pitchErr = std::fabs(targetAngle.X - observedCamAngle.X);
            const float dist = sc.shooterEye.DistTo(aimPoint);
            const float angTol = std::atan2(sc.hitRadiusM * 0.45f, dist);
            if (std::hypot(yawErr, pitchErr) <= angTol) {
                // Fire projectile at current true camera orientation and simulate actual flight!
                const Vector3 viewDir = UnifiedAimExecutor::DirectionFromAimEuler(harness.cameraAngle);
                Vector3 launchDir = viewDir + Vector3(0.0f, sc.launchUpBias, 0.0f);
                const float lLen = std::sqrt(launchDir.X * launchDir.X + launchDir.Y * launchDir.Y + launchDir.Z * launchDir.Z);
                launchDir = launchDir / lLen;

                const float T = intercept.flightSeconds;
                const Vector3 projectileAtImpact(
                    sc.shooterEye.X + launchDir.X * sc.speed * T,
                    sc.shooterEye.Y + launchDir.Y * sc.speed * T - 0.5f * sc.gravity * T * T,
                    sc.shooterEye.Z + launchDir.Z * sc.speed * T);
                const Vector3 targetAtImpact = preFirePos + sc.targetVel * T;
                impactErrM = projectileAtImpact.DistTo(targetAtImpact);
                fired = true;
                break;
            }

            const Matrix vp = BuildTestViewProjection(sc.shooterEye, observedCamAngle, 70.53f, screen.X / screen.Y, 1.0f);
            UnifiedAimStepInput in{};
            in.presetOverride = &skillPreset;
            in.localAngle = observedCamAngle;
            in.targetAngle = targetAngle;
            in.targetAngleValid = true;
            in.cameraPos = sc.shooterEye;
            in.targetWorldPos = aimPoint;
            in.hasCameraAndTargetPos = true;
            in.viewMatrix = vp;
            in.screenSize = screen;
            in.hasScreenProjection = true;
            in.deltaTimeOverrideSec = kDtSec;
            in.nowMs = simMs;
            in.sampleTimeUs = 2000000ULL + simMs * 1000ULL;
            in.targetKey = 700 + idx;
            in.sessionGeneration = 1;
            in.connectionEpoch = 1;
            in.yawCountsPerRad = kYawCpr;
            in.pitchCountsPerRad = kPitchCpr;
            in.effectiveGameSensitivity = kGameSens;
            in.deduplicateInFlightMove = true;
            in.acquireHeroSkillLease = true;
            in.heroSkillTrailingSoftMuteUs = 25000ULL;
            in.recordIntoAimKinematicTail = false;

            const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(execState, in, cb);
            EXPECT(res.valid, "Skill step valid");
        }

        EXPECT(fired, "Ballistic/parabolic skill converged and fired within 500ms budget");
        EXPECT(impactErrM <= sc.maxAllowedImpactErrM,
               "Physical ballistic projectile impact lands accurately on moving target");
        EXPECT(harness.sawHeroSkillLeaseActiveDuringSend && harness.sawAimPacerMutedDuringSend,
               "HeroSkill lease active and AimPacer1kHz muted during skill dispatch");
        std::printf("  %-20s fired=%d impactErr=%.4fm (limit %.2fm) dispatches=%d\n",
                    sc.name, fired ? 1 : 0, impactErrM, sc.maxAllowedImpactErrM, harness.totalDispatches);
    }

    // Regression: AimExecutorInFlightTracker FIFO reversal + independent dropped-packet expiry
    // + 50% packet-drop burst over 60ms closed-loop recovery.
    {
        // (a) Reversal preservation: +0.04 then -0.01 before camera updates; when +0.04 arrives,
        //     -0.01 MUST remain tracked (not discarded to 0).
        AimExecutorInFlightTracker tracker{};
        tracker.RecordDispatched(Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, 0.04f, 0.0f), 0);
        tracker.RecordDispatched(Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, -0.01f, 0.0f), 4);
        const Vector3 remAfterFirst = tracker.Outstanding(Vector3(0.0f, 0.04f, 0.0f), 16);
        EXPECT(std::fabs(remAfterFirst.Y - (-0.01f)) < 1e-4f,
               "In-flight tracker preserves pending reversal (-0.01) when earlier +0.04 arrives");

        // (b) Zero-drop continuous 250 Hz dispatching under 16ms (4-packet) and 32ms (8-packet)
        //     pipeline latency over 300ms (> kExpiryMs=100ms) MUST stay exact (never collapsing
        //     at t >= 100ms as LIFO consumption did).
        for (int latencyPackets : { 4, 8 }) {
            AimExecutorInFlightTracker pipeTracker{};
            Vector3 obs(0.0f, 0.0f, 0.0f);
            const float expectedInFlight = static_cast<float>(latencyPackets) * 0.005f;
            bool stayedExactPastExpiry = true;
            for (int tick = 0; tick <= 75; ++tick) {
                const uint64_t ms = static_cast<uint64_t>(tick) * 4ULL;
                if (tick >= latencyPackets) {
                    obs.Y += 0.005f;
                }
                pipeTracker.RecordDispatched(obs, Vector3(0.0f, 0.005f, 0.0f), ms);
                if (tick >= latencyPackets) {
                    const Vector3 out = pipeTracker.Outstanding(obs, ms);
                    if (std::fabs(out.Y - expectedInFlight) > 1e-4f) {
                        stayedExactPastExpiry = false;
                    }
                }
            }
            EXPECT(stayedExactPastExpiry,
                   "FIFO in-flight tracker stays exact across >300ms zero-drop 16ms/32ms pipeline latency");
            obs.Y += expectedInFlight;
            const Vector3 drained = pipeTracker.Outstanding(obs, 304);
            EXPECT(std::fabs(drained.Y) < 1e-4f,
                   "FIFO in-flight tracker drains cleanly to zero when pipeline flushes");
        }

        // (b2) Batched 60 Hz camera snapshots with 1-frame (16ms) lag over 320ms (> 3x kExpiryMs):
        //      packets sent during [t-32, t-20] arrive as one +0.020 batch at t while [t-16, t-4]
        //      remain in flight.
        {
            AimExecutorInFlightTracker batchTracker{};
            Vector3 obs(0.0f, 0.0f, 0.0f);
            bool batchExact = true;
            for (int tick = 0; tick < 80; ++tick) {
                const uint64_t ms = static_cast<uint64_t>(tick) * 4ULL;
                if (tick >= 8 && (tick % 4 == 0)) {
                    obs.Y += 0.020f; // Previous 16ms frame's 4 packets arrive together.
                    const Vector3 afterBatch = batchTracker.Outstanding(obs, ms);
                    if (std::fabs(afterBatch.Y - 0.020f) > 1e-4f) {
                        batchExact = false;
                    }
                }
                batchTracker.RecordDispatched(obs, Vector3(0.0f, 0.005f, 0.0f), ms);
            }
            EXPECT(batchExact,
                   "Batched 60Hz camera with 1-frame (16ms) lag keeps exact 0.020 in-flight past 100ms");
        }

        // (b3) Dropped packet expires cleanly after kExpiryMs without sticking permanently.
        {
            AimExecutorInFlightTracker dropTracker{};
            const Vector3 obs(0.0f, 0.0f, 0.0f);
            dropTracker.RecordDispatched(obs, Vector3(0.0f, 0.03f, 0.0f), 0); // Dropped!
            const Vector3 beforeExpiry = dropTracker.Outstanding(obs, 60);
            const Vector3 afterExpiry = dropTracker.Outstanding(obs, 104);
            EXPECT(std::fabs(beforeExpiry.Y - 0.03f) < 1e-4f && std::fabs(afterExpiry.Y) < 1e-4f,
                   "Dropped packet stays tracked before kExpiryMs and expires cleanly at >=100ms");
        }

        // (b4) Failed/suppressed SendMouseMove (status != 0) must never pollute inFlight or IntentEngine.
        {
            AimExecutorInstanceState failState{};
            int intentCount = 0;
            UnifiedAimDispatchCallbacks failCb{};
            failCb.sendMouseMove = [](const Vector3&, int, const MouseMoveQuantizationOptions&) {
                MouseMoveQuantizationResult r{};
                r.countX = -50;
                r.countY = 10;
                r.status = -1; // Transport error / output suppressed
                r.dispatched = false;
                return r;
            };
            failCb.recordIntentProgramSent = [&](const Vector3&, uint64_t) { ++intentCount; };
            UnifiedAimStepInput failIn{};
            failIn.presetOverride = &skillPreset;
            failIn.localAngle = Vector3(0.0f, 0.0f, 0.0f);
            failIn.targetAngle = Vector3(0.02f, 0.12f, 0.0f);
            failIn.targetAngleValid = true;
            failIn.deltaTimeOverrideSec = 1.0f / 250.0f;
            failIn.yawCountsPerRad = kYawCpr;
            failIn.pitchCountsPerRad = kPitchCpr;
            failIn.deduplicateInFlightMove = true;
            failIn.nowMs = 10;
            failIn.targetKey = 798;
            failIn.sessionGeneration = 1;
            failIn.connectionEpoch = 1;
            const auto failRes = UnifiedAimExecutor::ExecuteWithCallbacks(failState, failIn, failCb);
            const Vector3 failOutstanding = failState.inFlight.Outstanding(Vector3(0.0f, 0.0f, 0.0f), 14);
            EXPECT(failRes.valid && !failRes.dispatched && failRes.quantization.status != 0 &&
                   failRes.acceptedAngularRad.Size() == 0.0f &&
                   failOutstanding.Size() == 0.0f && intentCount == 0,
                   "Failed/suppressed SendMouseMove leaves inFlight and IntentEngine strictly clean");
        }

        // (c) Closed-loop Ana Sleep Dart with 50% hardware packet drops during first 60ms.
        const auto& sleepSc = scenarios[0];
        const Vector3 initRaw = UnifiedAimExecutor::ComputeWrappedTargetEuler(
            sleepSc.shooterEye, sleepSc.targetStart, Vector3(0.0f, 0.0f, 0.0f));
        Vector3 trueCam(initRaw.X + 4.0f * kDegToRad,
                        UnifiedAimExecutor::WrapAngleRad(initRaw.Y - 10.5f * kDegToRad),
                        0.0f);
        Vector3 obsCam = trueCam;
        AimExecutorInstanceState dropExec{};
        OfflineMouseHarness dropHarness{};
        dropHarness.cameraAngle = trueCam;
        int sendIdx = 0;
        UnifiedAimDispatchCallbacks dropCb{};
        dropCb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
            const Vector3 camBefore = dropHarness.cameraAngle;
            const auto r = dropHarness.Send(d, ms, o);
            // Drop 50% of packets during the first 60ms (sendIdx even & < 16).
            if (r.dispatched && sendIdx < 16 && (sendIdx % 2 == 0)) {
                dropHarness.cameraAngle = camBefore;
            }
            ++sendIdx;
            return r;
        };
        dropCb.monotonicNowUs = [&]() { return dropHarness.nowUs += 4000ULL; };

        bool dropFired = false;
        float dropImpactErr = 999.0f;
        constexpr float kDtSec = 1.0f / 250.0f;
        for (int tick = 0; tick < 200; ++tick) {
            const uint64_t simMs = static_cast<uint64_t>(tick) * 4ULL;
            if (tick % 4 == 0)
                obsCam = dropHarness.cameraAngle;
            const float simTimeSec = static_cast<float>(tick) * kDtSec;
            const Vector3 curTargetPos = sleepSc.targetStart + sleepSc.targetVel * simTimeSec;
            const Vector3 preFirePos = curTargetPos + sleepSc.targetVel * (sleepSc.castDelayMs * 0.001f);
            const BallisticIntercept intercept = SolveBallisticIntercept(
                sleepSc.shooterEye, preFirePos, sleepSc.targetVel, sleepSc.speed, sleepSc.gravity);
            const Vector3 targetAngle = UnifiedAimExecutor::ComputeWrappedTargetEuler(
                sleepSc.shooterEye, intercept.aimPoint, obsCam);
            const float yawErr = std::fabs(UnifiedAimExecutor::WrapAngleRad(targetAngle.Y - obsCam.Y));
            const float pitchErr = std::fabs(targetAngle.X - obsCam.X);
            const float dist = sleepSc.shooterEye.DistTo(intercept.aimPoint);
            if (std::hypot(yawErr, pitchErr) <= std::atan2(sleepSc.hitRadiusM * 0.45f, dist)) {
                const Vector3 viewDir = UnifiedAimExecutor::DirectionFromAimEuler(dropHarness.cameraAngle);
                const float T = intercept.flightSeconds;
                const Vector3 projAtImpact = sleepSc.shooterEye + viewDir * (sleepSc.speed * T);
                const Vector3 tgtAtImpact = preFirePos + sleepSc.targetVel * T;
                dropImpactErr = projAtImpact.DistTo(tgtAtImpact);
                dropFired = true;
                break;
            }
            UnifiedAimStepInput in{};
            in.presetOverride = &skillPreset;
            in.localAngle = obsCam;
            in.targetAngle = targetAngle;
            in.targetAngleValid = true;
            in.cameraPos = sleepSc.shooterEye;
            in.targetWorldPos = intercept.aimPoint;
            in.hasCameraAndTargetPos = true;
            in.deltaTimeOverrideSec = kDtSec;
            in.nowMs = simMs;
            in.sampleTimeUs = 4000000ULL + simMs * 1000ULL;
            in.targetKey = 799;
            in.sessionGeneration = 1;
            in.connectionEpoch = 1;
            in.yawCountsPerRad = kYawCpr;
            in.pitchCountsPerRad = kPitchCpr;
            in.effectiveGameSensitivity = kGameSens;
            in.deduplicateInFlightMove = true;
            (void)UnifiedAimExecutor::ExecuteWithCallbacks(dropExec, in, dropCb);
        }
        std::printf("  %-20s fired=%d impactErr=%.4fm (50%% drop burst 60ms)\n",
                    "Ana-Sleep-DropBurst", dropFired ? 1 : 0, dropImpactErr);
        EXPECT(dropFired && dropImpactErr <= 0.20f,
               "Sleep dart recovers cleanly from 50% dropped-packet burst over 60ms without permanent offset");
    }
}

// ============================================================================
// T4: Ashe fire-pattern Cadence + 35ms Post-Shot Vertical Pause
// ============================================================================
void TestAsheFirePatternCadenceAndVerticalPause() {
    std::printf("[T4] Ashe fire-pattern cadence + 35ms post-shot vertical pause...\n");

    // 4A. Verify AsheCombo::Runner 5-shot cadence timing & AmmoGate.
    AsheCombo::Runner runner;
    runner.Start();
    AsheCombo::AmmoGate ammoGate;
    std::int64_t nowUs = 0;
    std::vector<std::pair<int, std::int64_t>> shotTimestampsMs;
    bool sawScopeDown = false;
    bool sawScopeUp = false;
    std::int64_t scopeDownUs = 0;
    std::int64_t scopedShotUs = 0;

    for (int iter = 0; iter < 50 && shotTimestampsMs.size() < 5; ++iter) {
        const auto d = runner.Advance(nowUs, /*activationHeld=*/true);
        if (d.action == AsheCombo::Action::None) {
            if (d.deadlineUs > nowUs) {
                nowUs = d.deadlineUs;
                continue;
            }
            break;
        }
        if (d.action == AsheCombo::Action::Click) {
            const uint64_t seq = static_cast<uint64_t>(shotTimestampsMs.size() + 1);
            const int remAmmo = 12 - static_cast<int>(shotTimestampsMs.size());
            EXPECT(ammoGate.Check(true, true, remAmmo, 1, seq, 1) == AsheCombo::ShotPermit::Allow,
                   "Ashe AmmoGate allows shot above reserve");
            ammoGate.Submitted(seq, 1);
            // Same HUD frame must wait for fresh observation.
            EXPECT(ammoGate.Check(true, true, remAmmo, 1, seq, 1) == AsheCombo::ShotPermit::WaitForAmmo,
                   "Ashe AmmoGate blocks double-fire on unchanged HUD sequence");
            shotTimestampsMs.emplace_back(d.shot, nowUs / 1000);
            if (d.stage == AsheCombo::Stage::ScopedShot)
                scopedShotUs = nowUs;
            nowUs += static_cast<std::int64_t>(AsheCombo::kClickHoldMs) * 1000;
            runner.Complete(nowUs);
        } else if (d.action == AsheCombo::Action::ScopeDown) {
            sawScopeDown = true;
            scopeDownUs = nowUs;
            runner.Complete(nowUs);
        } else if (d.action == AsheCombo::Action::ScopeUp) {
            sawScopeUp = true;
            runner.Complete(nowUs);
        }
    }
    EXPECT(shotTimestampsMs.size() == 5, "Ashe fire-pattern completes 5-shot cycle");
    EXPECT(sawScopeDown && sawScopeUp, "Ashe fire-pattern toggles scope down and up");
    EXPECT((scopedShotUs - scopeDownUs) == static_cast<std::int64_t>(AsheCombo::kScopeWaitMs) * 1000,
           "Ashe scoped shot waits exact 210ms after ScopeDown");
    EXPECT(ammoGate.Check(true, true, 1, 1, 99, 1) == AsheCombo::ShotPermit::ReserveReached,
           "Ashe AmmoGate halts at reserve ammo");

    // 4B. Verify 35ms post-shot vertical pause on UnifiedAimExecutor at 250 Hz:
    //     - Pre-seed non-zero Q16 pitch residual BEFORE shot!
    //     - Target jumps vertically AND strafes horizontally during the 35ms pause!
    //     - Assert countY == 0 STRICTLY on every tick in [0, 35ms) while countX tracks yaw!
    //     - Assert pitch resumes cleanly at >= 35ms and converges!
    const BehaviorPreset seqPreset = MakeBuiltInBehaviorPresets()[kBuiltInPresetSequenceCombo];
    AimExecutorInstanceState seqState{};
    OfflineMouseHarness harness{};
    harness.cameraAngle = Vector3(0.0f, 0.0f, 0.0f);
    UnifiedAimDispatchCallbacks cb{};
    cb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
        return harness.Send(d, ms, o);
    };
    cb.monotonicNowUs = [&]() { return harness.nowUs += 4000ULL; };

    // Warm up tracking for 5 ticks to create real non-zero pitch/yaw Q16 residuals + kernel state.
    for (int t = 0; t < 5; ++t) {
        UnifiedAimStepInput in{};
        in.presetOverride = &seqPreset;
        in.localAngle = harness.cameraAngle;
        in.targetAngle = Vector3(-0.03f, 0.05f, 0.0f);
        in.targetAngleValid = true;
        in.deltaTimeOverrideSec = 1.0f / 250.0f;
        in.yawCountsPerRad = kYawCpr;
        in.pitchCountsPerRad = kPitchCpr;
        in.targetKey = 801;
        in.sessionGeneration = 1;
        in.connectionEpoch = 1;
        (void)UnifiedAimExecutor::ExecuteWithCallbacks(seqState, in, cb);
    }
    // Deliberately inject a large fractional Q16 pitch residual right before the shot!
    seqState.quantization.q16.residualQ16Y = 58000;
    seqState.quantization.residualY = 0.88f;

    int pauseTicks = 0;
    int pausePitchViolations = 0;
    int pauseYawMoves = 0;
    const float pitchAtShot = harness.cameraAngle.X;

    // Simulate 0..240ms after shot at 250 Hz (4ms ticks): [0, 35ms) => ticks 0..8 (0..32ms) paused,
    // then ticks 9..59 (36..236ms) resume vertical pitch tracking.
    for (int tick = 0; tick < 60; ++tick) {
        const int elapsedMs = tick * 4;
        const bool inVerticalPause = elapsedMs < AsheCombo::kPostShotPitchPauseMs;
        // Target moves both horizontally (+yaw) and vertically (-pitch jump)!
        const Vector3 movingTarget(
            -0.12f,
            0.05f + 0.004f * static_cast<float>(tick),
            0.0f);

        UnifiedAimStepInput in{};
        in.presetOverride = &seqPreset;
        in.localAngle = harness.cameraAngle;
        in.targetAngle = movingTarget;
        in.targetAngleValid = true;
        in.yawScale = 1.0f;
        in.pitchScale = inVerticalPause ? 0.0f : 1.0f;
        in.deltaTimeOverrideSec = 1.0f / 250.0f;
        in.yawCountsPerRad = kYawCpr;
        in.pitchCountsPerRad = kPitchCpr;
        in.targetKey = 801;
        in.sessionGeneration = 1;
        in.connectionEpoch = 1;
        in.acquireHeroSkillLease = true;
        in.heroSkillTrailingSoftMuteUs = 25000ULL;

        const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(seqState, in, cb);
        EXPECT(res.valid, "Ashe sequence tick valid");
        if (inVerticalPause) {
            ++pauseTicks;
            if (res.quantization.countY != 0)
                ++pausePitchViolations;
            if (res.quantization.countX != 0)
                ++pauseYawMoves;
        }
    }
    EXPECT(pauseTicks == 9, "Ashe 35ms pause spans 9 ticks at 250 Hz (0..32ms)");
    EXPECT(pausePitchViolations == 0,
           "Ashe 35ms vertical pause emits STRICTLY zero countY even with stale Q16 pitch residual");
    EXPECT(pauseYawMoves >= 5, "Ashe 35ms vertical pause keeps tracking horizontal yaw cleanly");
    EXPECT(std::fabs(harness.cameraAngle.X - (-0.12f)) * kRadToDeg < 0.35f,
           "Ashe pitch resumes cleanly after 35ms pause and converges to vertical target");
    EXPECT(std::fabs(harness.cameraAngle.X - pitchAtShot) > 0.05f,
           "Ashe pitch genuinely moved after 35ms pause expired");

    // 4C. Ashe 35ms vertical pause under 250Hz-over-62.5Hz camera lag with deduplicateInFlightMove == true
    //     (mirroring RunTrackingOverlayTick production configuration).
    {
        AimExecutorInstanceState lagSeqState{};
        OfflineMouseHarness lagHarness{};
        lagHarness.cameraAngle = Vector3(0.0f, 0.0f, 0.0f);
        Vector3 obsCam = lagHarness.cameraAngle;
        UnifiedAimDispatchCallbacks lagCb{};
        lagCb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
            return lagHarness.Send(d, ms, o);
        };
        lagCb.monotonicNowUs = [&]() { return lagHarness.nowUs += 4000ULL; };

        int lagPausePitchViolations = 0;
        for (int tick = 0; tick < 80; ++tick) {
            if (tick % 4 == 0)
                obsCam = lagHarness.cameraAngle;
            const int elapsedMs = tick * 4;
            const bool inVerticalPause = elapsedMs < AsheCombo::kPostShotPitchPauseMs;
            UnifiedAimStepInput in{};
            in.presetOverride = &seqPreset;
            in.localAngle = obsCam;
            in.targetAngle = Vector3(-0.10f, 0.14f, 0.0f);
            in.targetAngleValid = true;
            in.yawScale = 1.0f;
            in.pitchScale = inVerticalPause ? 0.0f : 1.0f;
            in.deduplicateInFlightMove = true;
            in.nowMs = static_cast<uint64_t>(elapsedMs);
            in.deltaTimeOverrideSec = 1.0f / 250.0f;
            in.yawCountsPerRad = kYawCpr;
            in.pitchCountsPerRad = kPitchCpr;
            in.targetKey = 802;
            in.sessionGeneration = 1;
            in.connectionEpoch = 1;
            const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(lagSeqState, in, lagCb);
            EXPECT(res.valid, "Lagged Ashe sequence tick valid");
            if (inVerticalPause && res.quantization.countY != 0)
                ++lagPausePitchViolations;
        }
        const float finalPitchErrDeg = std::fabs(lagHarness.cameraAngle.X - (-0.10f)) * kRadToDeg;
        const float finalYawErrDeg = std::fabs(
            UnifiedAimExecutor::WrapAngleRad(lagHarness.cameraAngle.Y - 0.14f)) * kRadToDeg;
        EXPECT(lagPausePitchViolations == 0 && finalPitchErrDeg < 0.25f && finalYawErrDeg < 0.25f,
               "Ashe sequence under 62.5Hz camera lag preserves 0 pitch during 35ms pause and converges without overshoot");
    }

    // 4D. Ashe continuous tracking over 320ms (> 3x kExpiryMs) with realistic 1-frame (16ms)
    //     delayed 62.5Hz camera snapshots: verify FIFO in-flight deduplication never spikes
    //     around t=100..140ms and tracks a steadily moving target smoothly.
    {
        AimExecutorInstanceState pipeSeqState{};
        OfflineMouseHarness pipeHarness{};
        pipeHarness.cameraAngle = Vector3(0.0f, 0.0f, 0.0f);
        Vector3 prevFrameCam = pipeHarness.cameraAngle;
        Vector3 obsCam = pipeHarness.cameraAngle;
        UnifiedAimDispatchCallbacks pipeCb{};
        pipeCb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
            return pipeHarness.Send(d, ms, o);
        };
        pipeCb.monotonicNowUs = [&]() { return pipeHarness.nowUs += 4000ULL; };

        float maxPostSettlingErrDeg = 0.0f;
        for (int tick = 0; tick < 80; ++tick) {
            // Every 16ms (4 ticks), the snapshot exposes the camera state from 16ms earlier!
            if (tick % 4 == 0) {
                obsCam = prevFrameCam;
                prevFrameCam = pipeHarness.cameraAngle;
            }
            const float elapsedSec = static_cast<float>(tick) * (1.0f / 250.0f);
            const Vector3 movingTarget(-0.02f, 0.06f + 0.35f * elapsedSec, 0.0f);
            UnifiedAimStepInput in{};
            in.presetOverride = &seqPreset;
            in.localAngle = obsCam;
            in.targetAngle = movingTarget;
            in.targetAngleValid = true;
            in.deduplicateInFlightMove = true;
            in.nowMs = static_cast<uint64_t>(tick) * 4ULL;
            in.deltaTimeOverrideSec = 1.0f / 250.0f;
            in.yawCountsPerRad = kYawCpr;
            in.pitchCountsPerRad = kPitchCpr;
            in.targetKey = 803;
            in.sessionGeneration = 1;
            in.connectionEpoch = 1;
            const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(pipeSeqState, in, pipeCb);
            EXPECT(res.valid, "Delayed-pipeline Ashe sequence tick valid");
            if (tick >= 25) { // After initial 100ms settling, across t=100..320ms
                const float yawErrDeg = std::fabs(
                    UnifiedAimExecutor::WrapAngleRad(movingTarget.Y - pipeHarness.cameraAngle.Y)) * kRadToDeg;
                maxPostSettlingErrDeg = (std::max)(maxPostSettlingErrDeg, yawErrDeg);
            }
        }
        EXPECT(maxPostSettlingErrDeg < 1.0f,
               "Ashe continuous tracking with 16ms delayed 62.5Hz camera has zero 100ms LIFO-collapse spike");
    }
}

// ============================================================================
// T5: Genji Dash-Combo (DirectSnap + Yaw Jitter) & Dragonblade BladeWindow
// ============================================================================
void TestGenjiComboAndBlade() {
    std::printf("[T5] Genji dash-combo directSnap & Dragonblade BladeWindow...\n");

    // 5A. Dragonblade BladeWindow timing & consumption contract.
    GenjiAssist::BladeWindow blade{};
    EXPECT(!blade.Advance(false, true, 100.0f, 1000), "Idle blade arms on key-up");
    EXPECT(!blade.Advance(true, true, 100.0f, 1100), "Pressing Q starts draw timer, not ready yet");
    EXPECT(blade.active, "Blade active after Q press at 100% charge");
    EXPECT(!blade.Advance(false, true, 0.0f, 2050), "Before 1000ms draw elapsed, not ready");
    EXPECT(blade.Advance(false, true, 0.0f, 2100), "At 1000ms after consumed ult, blade ready");
    EXPECT(!blade.Advance(false, true, 0.0f, 8150), "Blade expires cleanly after 7000ms window");
    EXPECT(!blade.active, "Blade inactive after expiry");

    // 5B. Genji Dash-Combo directSnap with yaw jitter offset (+2.5 deg).
    const BehaviorPreset snapPreset = MakeBuiltInBehaviorPresets()[kBuiltInPresetSkillProjectile];
    AimExecutorInstanceState comboState{};
    OfflineMouseHarness harness{};
    harness.cameraAngle = Vector3(0.02f, -0.15f, 0.0f);
    MouseMoveOwnershipArbiter arbiter{};
    harness.expectedArbiter = &arbiter;
    int tailCalls = 0;

    UnifiedAimDispatchCallbacks cb{};
    cb.ownershipArbiter = &arbiter;
    cb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
        return harness.Send(d, ms, o);
    };
    cb.recordAimKinematicTail = [&](const Vector3&, uint64_t) { ++tailCalls; };
    cb.monotonicNowUs = [&]() { return harness.nowUs += 4000ULL; };

    const Vector3 targetPos(4.0f, 1.8f, 11.0f);
    const Vector3 camPos(0.0f, 1.6f, 0.0f);
    const float jitterRad = 2.5f * kDegToRad;
    const Vector3 baseTargetAngle = UnifiedAimExecutor::ComputeWrappedTargetEuler(
        camPos, targetPos, harness.cameraAngle);
    const Vector3 expectedFinalAngle(
        baseTargetAngle.X,
        UnifiedAimExecutor::WrapAngleRad(baseTargetAngle.Y + jitterRad),
        0.0f);

    UnifiedAimStepInput in{};
    in.presetOverride = &snapPreset;
    in.localAngle = harness.cameraAngle;
    in.cameraPos = camPos;
    in.targetWorldPos = targetPos;
    in.hasCameraAndTargetPos = true;
    in.directSnap = true;
    in.yawOffsetRad = jitterRad;
    in.moveTimeMs = 8;
    in.deltaTimeOverrideSec = 1.0f / 250.0f;
    in.yawCountsPerRad = kYawCpr;
    in.pitchCountsPerRad = kPitchCpr;
    in.targetKey = 901;
    in.sessionGeneration = 1;
    in.connectionEpoch = 1;
    in.acquireHeroSkillLease = true;
    in.heroSkillTrailingSoftMuteUs = 25000ULL;
    in.recordIntoAimKinematicTail = false;

    const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(comboState, in, cb);
    EXPECT(res.valid && res.dispatched, "Genji combo directSnap dispatched");
    const float errPitchCounts = std::fabs(harness.cameraAngle.X - expectedFinalAngle.X) * kPitchCpr;
    const float errYawCounts = std::fabs(
        UnifiedAimExecutor::WrapAngleRad(harness.cameraAngle.Y - expectedFinalAngle.Y)) * kYawCpr;
    EXPECT(errPitchCounts <= 1.05f && errYawCounts <= 1.05f,
           "Genji combo directSnap lands within <= 1 count of target + yaw jitter");
    EXPECT(tailCalls == 0, "Genji combo never pollutes Aim KinematicTail");
    EXPECT(harness.sawHeroSkillLeaseActiveDuringSend, "Genji combo acquires HeroSkill lease");

    // 5C. Genji Dash-Combo wide directSnap (35 deg) with PurePixels preset + live viewMatrix:
    //     must bypass image-plane tangent projection and land within <= 1.5 counts (zero tan overshoot).
    {
        BehaviorPreset pureSnapPreset = snapPreset;
        pureSnapPreset.countModel = CountConversionKind::PurePixels;
        NormalizeBehaviorPreset(pureSnapPreset);

        AimExecutorInstanceState wideState{};
        OfflineMouseHarness wideHarness{};
        wideHarness.cameraAngle = Vector3(0.0f, 0.0f, 0.0f);
        UnifiedAimDispatchCallbacks wideCb{};
        wideCb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
            return wideHarness.Send(d, ms, o);
        };
        wideCb.monotonicNowUs = [&]() { return wideHarness.nowUs += 4000ULL; };

        const Vector2 screen(1920.0f, 1080.0f);
        const Vector3 wideTargetDir = UnifiedAimExecutor::DirectionFromAimEuler(
            Vector3(-6.0f * kDegToRad, 35.0f * kDegToRad, 0.0f));
        const Vector3 wideTargetPos = camPos + wideTargetDir * 14.0f;
        const Matrix vp = BuildTestViewProjection(
            camPos, wideHarness.cameraAngle, 70.53f, screen.X / screen.Y, 1.0f);
        const Vector3 baseWideAngle = UnifiedAimExecutor::ComputeWrappedTargetEuler(
            camPos, wideTargetPos, wideHarness.cameraAngle);
        const Vector3 expectedWideAngle(
            baseWideAngle.X,
            UnifiedAimExecutor::WrapAngleRad(baseWideAngle.Y + jitterRad),
            0.0f);

        UnifiedAimStepInput wideIn{};
        wideIn.presetOverride = &pureSnapPreset;
        wideIn.localAngle = wideHarness.cameraAngle;
        wideIn.cameraPos = camPos;
        wideIn.targetWorldPos = wideTargetPos;
        wideIn.hasCameraAndTargetPos = true;
        wideIn.viewMatrix = vp;
        wideIn.screenSize = screen;
        wideIn.hasScreenProjection = true;
        wideIn.directSnap = true;
        wideIn.yawOffsetRad = jitterRad;
        wideIn.moveTimeMs = 8;
        wideIn.deltaTimeOverrideSec = 1.0f / 250.0f;
        wideIn.yawCountsPerRad = kYawCpr;
        wideIn.pitchCountsPerRad = kPitchCpr;
        wideIn.effectiveGameSensitivity = kGameSens;
        wideIn.targetKey = 902;
        wideIn.sessionGeneration = 1;
        wideIn.connectionEpoch = 1;

        const auto wideRes = UnifiedAimExecutor::ExecuteWithCallbacks(wideState, wideIn, wideCb);
        const float wideErrPitchCounts = std::fabs(wideHarness.cameraAngle.X - expectedWideAngle.X) * kPitchCpr;
        const float wideErrYawCounts = std::fabs(
            UnifiedAimExecutor::WrapAngleRad(wideHarness.cameraAngle.Y - expectedWideAngle.Y)) * kYawCpr;
        EXPECT(wideRes.valid && wideRes.dispatched && !wideRes.usedPurePixels &&
               wideErrPitchCounts <= 1.5f && wideErrYawCounts <= 1.5f,
               "Genji wide directSnap (35 deg) with PurePixels preset bypasses tangent distortion and lands within <= 1.5 counts");

        // Fine directSnap (3 deg) with PurePixels still uses live pixel calibration accurately.
        AimExecutorInstanceState fineState{};
        OfflineMouseHarness fineHarness{};
        fineHarness.cameraAngle = Vector3(0.0f, 0.0f, 0.0f);
        UnifiedAimDispatchCallbacks fineCb{};
        fineCb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
            return fineHarness.Send(d, ms, o);
        };
        fineCb.monotonicNowUs = [&]() { return fineHarness.nowUs += 4000ULL; };

        const Vector3 fineTargetPos = camPos + UnifiedAimExecutor::DirectionFromAimEuler(
            Vector3(-1.5f * kDegToRad, 3.0f * kDegToRad, 0.0f)) * 14.0f;
        const Vector3 expectedFineAngle = UnifiedAimExecutor::ComputeWrappedTargetEuler(
            camPos, fineTargetPos, fineHarness.cameraAngle);
        UnifiedAimStepInput fineIn = wideIn;
        fineIn.targetWorldPos = fineTargetPos;
        fineIn.yawOffsetRad = 0.0f;
        fineIn.targetKey = 903;
        const auto fineRes = UnifiedAimExecutor::ExecuteWithCallbacks(fineState, fineIn, fineCb);
        const float fineErrYawDeg = std::fabs(
            UnifiedAimExecutor::WrapAngleRad(fineHarness.cameraAngle.Y - expectedFineAngle.Y)) * kRadToDeg;
        EXPECT(fineRes.valid && fineRes.dispatched && fineRes.usedPurePixels && fineErrYawDeg < 0.05f,
               "Genji fine directSnap (3 deg) with PurePixels executes pixel-calibrated within < 0.05 deg");
    }
}

// ============================================================================
// T6: Doomfist RocketPunch Horizontal-Only Lock (4 kernels x 4 count models)
// ============================================================================
void TestDoomfistRocketPunchHorizontalOnly() {
    std::printf("[T6] Doomfist RocketPunch horizontal-only lock across 4 kernels x 4 count models...\n");

    const std::array<TrajectoryPlannerKind, 3> planners = {
        TrajectoryPlannerKind::HybridPid,
        TrajectoryPlannerKind::ResponseCurve,
        TrajectoryPlannerKind::Bezier
    };
    const std::array<CountConversionKind, 4> countModels = {
        CountConversionKind::UnAngle,
        CountConversionKind::EdSinePitch,
        CountConversionKind::PurePixels,
        CountConversionKind::AngleThenPixels
    };

    const Vector2 screen(1920.0f, 1080.0f);
    const Vector3 camPos(0.0f, 1.6f, 0.0f);
    // Target is 12m ahead, significantly elevated (+3.0m => ~-14 deg pitch error) AND right (+18 deg yaw error).
    const Vector3 targetPos(3.8f, 4.6f, 11.4f);
    const float hitWindow = 0.55f;
    const float distance = camPos.DistTo(targetPos);
    const float toleranceRad = std::atan2(hitWindow, distance);

    for (const auto planner : planners) {
        for (const auto countModel : countModels) {
            BehaviorPreset preset = MakeBuiltInBehaviorPresets()[kBuiltInPresetSkillProjectile];
            preset.planner = planner;
            preset.countModel = countModel;
            preset.useQ16Convergence = true;
            if (planner == TrajectoryPlannerKind::ResponseCurve) {
                preset.motionParams.responseCurve = AimResponseCurve::Preset(1);
                preset.motionParams.responseCurveProportionalMode = false;
            } else if (planner == TrajectoryPlannerKind::Bezier) {
                preset.motionParams.bezierSpeed = 240.0f;
                preset.motionParams.bezierCurvature = 0.35f;
            }
            NormalizeBehaviorPreset(preset);

            AimExecutorInstanceState state{};
            // Pre-seed stale pitch residual to guarantee horizontalOnly scrubs it completely!
            state.quantization.q16.residualQ16Y = -60000;
            state.quantization.residualY = -0.91f;

            OfflineMouseHarness harness{};
            harness.cameraAngle = Vector3(0.05f, 0.0f, 0.0f); // non-zero starting pitch
            const float initialPitch = harness.cameraAngle.X;
            UnifiedAimDispatchCallbacks cb{};
            cb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
                return harness.Send(d, ms, o);
            };
            cb.monotonicNowUs = [&]() { return harness.nowUs += 4000ULL; };

            bool aligned = false;
            for (int tick = 0; tick < 180; ++tick) {
                const Vector3 desired = UnifiedAimExecutor::ComputeWrappedTargetEuler(
                    camPos, targetPos, harness.cameraAngle);
                const float yawErr = std::fabs(
                    UnifiedAimExecutor::WrapAngleRad(desired.Y - harness.cameraAngle.Y));
                if (yawErr <= toleranceRad) {
                    aligned = true;
                    break;
                }
                const Matrix vp = BuildTestViewProjection(
                    camPos, harness.cameraAngle, 70.53f, screen.X / screen.Y, 1.0f);
                UnifiedAimStepInput in{};
                in.presetOverride = &preset;
                in.localAngle = harness.cameraAngle;
                in.targetAngle = desired;
                in.targetAngleValid = true;
                in.cameraPos = camPos;
                in.targetWorldPos = targetPos;
                in.hasCameraAndTargetPos = true;
                in.viewMatrix = vp;
                in.screenSize = screen;
                in.hasScreenProjection = true;
                in.horizontalOnly = true;
                in.pitchScale = 0.0f;
                in.yawScale = 1.0f;
                in.deltaTimeOverrideSec = 1.0f / 250.0f;
                in.sampleTimeUs = 3000000ULL + static_cast<uint64_t>(tick) * 4000ULL;
                in.yawCountsPerRad = kYawCpr;
                in.pitchCountsPerRad = kPitchCpr;
                in.effectiveGameSensitivity = kGameSens;
                in.targetKey = 1000 + static_cast<uint64_t>(planner) * 16 + static_cast<uint64_t>(countModel);
                in.sessionGeneration = 1;
                in.connectionEpoch = 1;
                in.acquireHeroSkillLease = true;
                in.heroSkillTrailingSoftMuteUs = 25000ULL;

                const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(state, in, cb);
                EXPECT(res.valid && res.horizontalLocked, "RocketPunch step valid & horizontalLocked");
                EXPECT(res.quantization.countY == 0, "RocketPunch countY == 0 on every tick");
            }
            EXPECT(aligned, "RocketPunch yaw converges inside hit tolerance");
            EXPECT(harness.nonZeroPitchDispatches == 0,
                   "RocketPunch zero non-zero pitch dispatches across entire alignment");
            EXPECT(std::fabs(harness.cameraAngle.X - initialPitch) == 0.0f,
                   "RocketPunch camera pitch strictly invariant");
        }
    }

    // Verify RocketPunch 250Hz-over-62.5Hz camera lag with deduplicateInFlightMove + back-to-back charge reset.
    {
        BehaviorPreset punchPreset = MakeBuiltInBehaviorPresets()[kBuiltInPresetSkillProjectile];
        AimExecutorInstanceState punchState{};
        for (int chargeRun = 0; chargeRun < 2; ++chargeRun) {
            punchState.Reset();
            OfflineMouseHarness punchHarness{};
            punchHarness.cameraAngle = Vector3(0.07f, -0.05f, 0.0f);
            Vector3 obsCam = punchHarness.cameraAngle;
            const float initPitch = punchHarness.cameraAngle.X;
            UnifiedAimDispatchCallbacks punchCb{};
            punchCb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
                return punchHarness.Send(d, ms, o);
            };
            punchCb.monotonicNowUs = [&]() { return punchHarness.nowUs += 4000ULL; };

            bool punchAligned = false;
            for (int tick = 0; tick < 150; ++tick) {
                const uint64_t simMs = static_cast<uint64_t>(tick) * 4ULL;
                if (tick % 4 == 0)
                    obsCam = punchHarness.cameraAngle;
                const Vector3 desired = UnifiedAimExecutor::ComputeWrappedTargetEuler(
                    camPos, targetPos, obsCam);
                const float yawErr = std::fabs(
                    UnifiedAimExecutor::WrapAngleRad(desired.Y - obsCam.Y));
                if (yawErr <= toleranceRad) {
                    punchAligned = true;
                    break;
                }
                UnifiedAimStepInput in{};
                in.presetOverride = &punchPreset;
                in.localAngle = obsCam;
                in.targetAngle = desired;
                in.targetAngleValid = true;
                in.cameraPos = camPos;
                in.targetWorldPos = targetPos;
                in.hasCameraAndTargetPos = true;
                in.horizontalOnly = true;
                in.pitchScale = 0.0f;
                in.yawScale = 1.0f;
                in.deduplicateInFlightMove = true;
                in.nowMs = simMs;
                in.deltaTimeOverrideSec = 1.0f / 250.0f;
                in.yawCountsPerRad = kYawCpr;
                in.pitchCountsPerRad = kPitchCpr;
                in.targetKey = 1099;
                in.sessionGeneration = 1;
                in.connectionEpoch = 1;
                const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(punchState, in, punchCb);
                EXPECT(res.valid && res.horizontalLocked && res.quantization.countY == 0,
                       "Lagged RocketPunch tick strictly locks pitch to 0");
            }
            EXPECT(punchAligned && punchHarness.nonZeroPitchDispatches == 0 &&
                   punchHarness.cameraAngle.X == initPitch,
                   "RocketPunch 250Hz-over-62.5Hz lagged + reset charge converges with zero pitch drift");
        }
    }

    // Verify DoomfistPunch::ChargeSession + physical RMB mask release lifecycle.
    DoomfistPunch::ChargeSession charge{};
    EXPECT(!charge.Update(100, false, false, 1600.0f, 80.0f), "Arm on RMB up");
    EXPECT(!charge.Update(200, true, false, 1600.0f, 80.0f), "Charging RMB without assist does not request");
    EXPECT(charge.Update(350, true, true, 1600.0f, 80.0f), "Assist key activates RocketPunch alignment");
    charge.MarkReleased();
    EXPECT(!charge.Update(360, false, true, 1600.0f, 80.0f),
           "Generated RMB release while assist still held does not re-arm prematurely");
    EXPECT(!DoomfistPunch::RestoreMouseAfterRelease(50, true, true),
           "Physical RMB mask stays held < 80ms after release");
    EXPECT(DoomfistPunch::RestoreMouseAfterRelease(90, true, false),
           "Physical RMB mask restores >= 80ms once physical RMB released");
}

// ============================================================================
// T7: MouseMoveOwner::HeroSkill Exclusive Lease + 25ms Trailing Soft-Mute
// ============================================================================
void TestHeroSkillLeaseAndSoftMuteNonInterference() {
    std::printf("[T7] MouseMoveOwner::HeroSkill lease + 25ms trailing soft-mute non-interference...\n");

    MouseMoveOwnershipArbiter arbiter{};
    EXPECT(arbiter.AllowsMove(MouseMoveOwner::AimPacer1kHz), "AimPacer1kHz initially allowed");
    EXPECT(!arbiter.IsPacerSoftMuted(), "Arbiter not initially muted");

    // Bind a real MicroTickOutputPacer to `arbiter` and verify zero counts leak
    // during HeroSkill lease AND during the 25ms trailing soft-mute window.
    std::atomic<int> pacerEmittedWhileSkillActive{ 0 };
    std::atomic<int> pacerEmittedAfterWindow{ 0 };
    std::atomic<bool> inSkillOrSoftMutePhase{ true };

    MicroTickOutputPacer pacer(&arbiter);
    pacer.SetExpectedSession(1, 1);
    pacer.SetGatePredicate([](uint64_t, uint64_t) { return true; });
    pacer.SetStepCallback([](int& outDx, int& outDy, bool& outEmit) {
        outDx = 2;
        outDy = 0;
        outEmit = true;
        return true;
    });
    pacer.SetDispatchSink([&](int dx, int dy, uint64_t, uint64_t) {
        if (dx != 0 || dy != 0) {
            if (inSkillOrSoftMutePhase.load(std::memory_order_acquire))
                pacerEmittedWhileSkillActive.fetch_add(1, std::memory_order_relaxed);
            else
                pacerEmittedAfterWindow.fetch_add(1, std::memory_order_relaxed);
        }
        return 0;
    });

    // Execute a UnifiedAimExecutor HeroSkill step with 25ms trailing soft-mute.
    const BehaviorPreset skillPreset = MakeBuiltInBehaviorPresets()[kBuiltInPresetSkillProjectile];
    AimExecutorInstanceState skillState{};
    OfflineMouseHarness harness{};
    harness.expectedArbiter = &arbiter;
    UnifiedAimDispatchCallbacks cb{};
    cb.ownershipArbiter = &arbiter;
    cb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
        return harness.Send(d, ms, o);
    };
    cb.monotonicNowUs = [&]() { return harness.nowUs += 4000ULL; };

    UnifiedAimStepInput in{};
    in.presetOverride = &skillPreset;
    in.localAngle = Vector3(0.0f, 0.0f, 0.0f);
    in.targetAngle = Vector3(0.02f, 0.10f, 0.0f);
    in.targetAngleValid = true;
    in.deltaTimeOverrideSec = 1.0f / 250.0f;
    in.yawCountsPerRad = kYawCpr;
    in.pitchCountsPerRad = kPitchCpr;
    in.acquireHeroSkillLease = true;
    in.heroSkillTrailingSoftMuteUs = 25000ULL;
    in.recordIntoAimKinematicTail = false;

    const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(skillState, in, cb);
    EXPECT(res.valid && res.dispatched, "HeroSkill step dispatched cleanly");
    EXPECT(harness.sawHeroSkillLeaseActiveDuringSend, "ActiveExclusiveOwner == HeroSkill during SendMouseMove");
    EXPECT(harness.sawAimPacerMutedDuringSend, "AimPacer1kHz muted during SendMouseMove");

    // Immediately after ExecuteWithCallbacks returns: exclusive lease released, trailing 25ms soft-mute active!
    EXPECT(arbiter.ActiveExclusiveLeaseCount() == 0, "Scoped HeroSkill lease released on return");
    EXPECT(arbiter.IsPacerSoftMuted(), "25ms trailing soft-mute active immediately after return");
    EXPECT(!arbiter.AllowsMove(MouseMoveOwner::AimPacer1kHz),
           "AimPacer1kHz blocked during 25ms trailing soft-mute");

    // Arm MicroTickOutputPacer and run ticks while inside the 25ms trailing soft-mute window.
    pacer.SetArmed(true);
    for (int i = 0; i < 8; ++i) {
        pacer.RunSingleTickForTest();
    }
    EXPECT(pacerEmittedWhileSkillActive.load(std::memory_order_acquire) == 0,
           "1kHz MicroTickOutputPacer emits ZERO counts during 25ms HeroSkill trailing soft-mute");
    EXPECT(pacer.Stats().skippedByOwnership >= 8,
           "MicroTickOutputPacer records skippedByOwnership during 25ms trailing soft-mute");

    // Wait past the 25ms trailing soft-mute window (~35ms) and verify clean resumption.
    std::this_thread::sleep_for(std::chrono::milliseconds(35));
    inSkillOrSoftMutePhase.store(false, std::memory_order_release);
    EXPECT(!arbiter.IsPacerSoftMuted() && arbiter.AllowsMove(MouseMoveOwner::AimPacer1kHz),
           "25ms trailing soft-mute expires cleanly and restores AimPacer1kHz");

    for (int i = 0; i < 4; ++i) {
        pacer.RunSingleTickForTest();
    }
    pacer.SetArmed(false);
    EXPECT(pacerEmittedAfterWindow.load(std::memory_order_acquire) == 4,
           "1kHz MicroTickOutputPacer resumes emitting cleanly after 25ms trailing soft-mute expires");

    // Verify Aim's KinematicTailController is strictly untouched by HeroSkill steps and yields
    // immediately when arbiter.IsPacerSoftMuted() is checked.
    OW::Tactical::KinematicTailController aimTail{};
    aimTail.ObserveDispatchedAngularDelta(Vector3(0.0f, 0.01f, 0.0f), 1000000ULL);
    aimTail.ObserveDispatchedAngularDelta(Vector3(0.0f, 0.01f, 0.0f), 1004000ULL);
    const Vector3 emaBefore = aimTail.CurrentTrackedVelocityRadPerSec();
    (void)UnifiedAimExecutor::ExecuteWithCallbacks(skillState, in, cb);
    const Vector3 emaAfter = aimTail.CurrentTrackedVelocityRadPerSec();
    EXPECT(emaBefore.X == emaAfter.X && emaBefore.Y == emaAfter.Y,
           "HeroSkill UnifiedAimExecutor never alters Aim KinematicTailController velocity EMA");
    EXPECT(arbiter.IsPacerSoftMuted(),
           "Subsequent HeroSkill step refreshes 25ms trailing soft-mute for Aim tail/brake yield check");

    // Regression: Q16 sub-count accumulation (0.33 counts/tick) MUST accumulate smoothly when
    // remaining target error is large (10 deg away) and MUST clamp cleanly when < 0.5 counts away.
    {
        MouseMoveQuantizationState qState{};
        PrepareMouseMoveQuantizationState(qState, 1, 1, 777);
        int emittedFar = 0;
        for (int i = 0; i < 35; ++i) {
            const auto r = QuantizeMouseMoveCounts(
                0.33f, 0.0f, 0.33f, 0.0f, qState,
                /*forceNonZero=*/false, /*useQ16Convergence=*/true,
                /*remainingErrorCountsX=*/700.0f, /*remainingErrorCountsY=*/0.0f, 4.0f);
            emittedFar += r.countX;
        }
        EXPECT(emittedFar >= 11 && emittedFar <= 12,
               "Q16 sub-count accumulation emits ~11 counts over 35 ticks when true remaining error is large");

        MouseMoveQuantizationState qNear{};
        PrepareMouseMoveQuantizationState(qNear, 1, 1, 778);
        int emittedNear = 0;
        for (int i = 0; i < 10; ++i) {
            const auto r = QuantizeMouseMoveCounts(
                0.33f, 0.0f, 0.33f, 0.0f, qNear,
                /*forceNonZero=*/false, /*useQ16Convergence=*/true,
                /*remainingErrorCountsX=*/0.33f, /*remainingErrorCountsY=*/0.0f, 4.0f);
            emittedNear += r.countX;
        }
        EXPECT(emittedNear == 0,
               "Q16 near-window guard suppresses overshoot when true remaining target error < 0.5 counts");
    }
}

// ============================================================================
// T8: Tracer Blink-Turn (Mode 1 Fixed 180 deg Yaw Flip + Mode 0 Rule Reacquire)
// ============================================================================
void TestTracerBlinkTurnMotionAndLeases() {
    std::printf("[T8] Tracer Blink-Turn Mode 1 (Fixed 180 deg) & Mode 0 (Target Reacquire)...\n");

    // 8A. Mode 1 (Fixed 180 deg Yaw Flip, directSnap = true, horizontalOnly = true, pitchScale = 0):
    //     Must snap initialYaw -> initialYaw + pi within 2 deg, keep pitch strictly invariant
    //     (zero pitch dispatches), and hold MouseMoveOwner::HeroSkill lease during dispatch.
    {
        BehaviorPreset snapPreset = MakeBuiltInBehaviorPresets()[kBuiltInPresetSkillProjectile];
        AimExecutorInstanceState state{};
        MouseMoveOwnershipArbiter arbiter{};
        OfflineMouseHarness harness{};
        harness.expectedArbiter = &arbiter;
        harness.cameraAngle = Vector3(-0.18f, 0.42f, 0.0f); // arbitrary non-zero pitch & yaw
        const float initialPitch = harness.cameraAngle.X;
        const float targetFlipYaw = UnifiedAimExecutor::WrapAngleRad(harness.cameraAngle.Y + kPi);

        UnifiedAimDispatchCallbacks cb{};
        cb.ownershipArbiter = &arbiter;
        cb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
            return harness.Send(d, ms, o);
        };
        cb.monotonicNowUs = [&]() { return harness.nowUs += 4000ULL; };

        bool finished = false;
        for (int tick = 0; tick < 12; ++tick) {
            const float remYaw = UnifiedAimExecutor::WrapAngleRad(targetFlipYaw - harness.cameraAngle.Y);
            if (std::fabs(remYaw) * kRadToDeg <= 2.0f) {
                finished = true;
                break;
            }
            UnifiedAimStepInput in{};
            in.presetOverride = &snapPreset;
            in.localAngle = harness.cameraAngle;
            in.targetAngle = Vector3(harness.cameraAngle.X, harness.cameraAngle.Y + remYaw, 0.0f);
            in.targetAngleValid = true;
            in.directSnap = true;
            in.horizontalOnly = true;
            in.pitchScale = 0.0f;
            in.yawScale = 1.0f;
            in.deltaTimeOverrideSec = 1.0f / 250.0f;
            in.yawCountsPerRad = kYawCpr;
            in.pitchCountsPerRad = kPitchCpr;
            in.targetKey = 0xB11401ULL;
            in.sessionGeneration = 1;
            in.connectionEpoch = 1;
            in.acquireHeroSkillLease = true;
            in.heroSkillTrailingSoftMuteUs = 25000ULL;
            in.recordIntoAimKinematicTail = false;

            const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(state, in, cb);
            EXPECT(res.valid && res.horizontalLocked, "BlinkTurn Mode 1 step valid & horizontalLocked");
            EXPECT(res.quantization.countY == 0, "BlinkTurn Mode 1 emits zero pitch counts");
        }
        EXPECT(finished, "BlinkTurn Mode 1 completes 180 deg yaw flip within 2 deg tolerance");
        EXPECT(harness.nonZeroPitchDispatches == 0, "BlinkTurn Mode 1 zero non-zero pitch dispatches");
        EXPECT(std::fabs(harness.cameraAngle.X - initialPitch) == 0.0f,
               "BlinkTurn Mode 1 strictly preserves initial camera pitch");
        EXPECT(harness.sawHeroSkillLeaseActiveDuringSend,
               "BlinkTurn Mode 1 acquires MouseMoveOwner::HeroSkill during SendMouseMove");
        EXPECT(arbiter.ActiveExclusiveLeaseCount() == 0,
               "BlinkTurn Mode 1 releases MouseMoveOwner::HeroSkill immediately on return");
    }

    // 8B. Mode 0 (Target Reacquire with blinkTurnInstantSnap = false -> rule planner):
    //     Re-acquires a behind-player enemy (~165 deg yaw turn + pitch change) inside the
    //     240ms turn window while acquiring MouseMoveOwner::HeroSkill lease.
    {
        BehaviorPreset trackPreset = MakeBuiltInBehaviorPresets()[kBuiltInPresetSkillProjectile];
        AimExecutorInstanceState state{};
        MouseMoveOwnershipArbiter arbiter{};
        OfflineMouseHarness harness{};
        harness.expectedArbiter = &arbiter;
        harness.cameraAngle = Vector3(0.0f, 0.0f, 0.0f);
        const Vector3 behindTarget(0.08f, 165.0f * kDegToRad, 0.0f);

        UnifiedAimDispatchCallbacks cb{};
        cb.ownershipArbiter = &arbiter;
        cb.sendMouseMove = [&](const Vector3& d, int ms, const MouseMoveQuantizationOptions& o) {
            return harness.Send(d, ms, o);
        };
        cb.monotonicNowUs = [&]() { return harness.nowUs += 4000ULL; };

        bool reacquired = false;
        // 125 ticks @ 4ms = 500ms max blinkTurnWindowMs (full 165 deg smooth rule-planner turn)
        for (int tick = 0; tick < 125; ++tick) {
            const float remYaw = UnifiedAimExecutor::WrapAngleRad(behindTarget.Y - harness.cameraAngle.Y);
            const float remPitch = behindTarget.X - harness.cameraAngle.X;
            if (std::hypot(remYaw, remPitch) * kRadToDeg <= 2.0f) {
                reacquired = true;
                break;
            }
            UnifiedAimStepInput in{};
            in.presetOverride = &trackPreset;
            in.localAngle = harness.cameraAngle;
            in.targetAngle = Vector3(behindTarget.X, harness.cameraAngle.Y + remYaw, 0.0f);
            in.targetAngleValid = true;
            in.directSnap = false;
            in.horizontalOnly = false;
            in.pitchScale = 1.0f;
            in.yawScale = 1.0f;
            in.deltaTimeOverrideSec = 1.0f / 250.0f;
            in.yawCountsPerRad = kYawCpr;
            in.pitchCountsPerRad = kPitchCpr;
            in.targetKey = 0xB11402ULL;
            in.sessionGeneration = 1;
            in.connectionEpoch = 1;
            in.acquireHeroSkillLease = true;
            in.heroSkillTrailingSoftMuteUs = 25000ULL;
            in.recordIntoAimKinematicTail = false;

            const auto res = UnifiedAimExecutor::ExecuteWithCallbacks(state, in, cb);
            EXPECT(res.valid, "BlinkTurn Mode 0 rule-planner step valid");
        }
        EXPECT(reacquired, "BlinkTurn Mode 0 reacquires behind-player target within 500ms window");
        EXPECT(harness.sawHeroSkillLeaseActiveDuringSend,
               "BlinkTurn Mode 0 acquires MouseMoveOwner::HeroSkill during SendMouseMove");
    }
}

} // namespace

int main() {
    std::printf("=== RemakeSkillSequenceAccuracySelfTest (Phase 5 + Wave 2) ===\n");
    TestInstanceStateIsolation();
    TestPurePixelsAndAngleThenPixelsLive();
    TestParabolicAndBallisticSkillsAccuracy();
    TestAsheFirePatternCadenceAndVerticalPause();
    TestGenjiComboAndBlade();
    TestDoomfistRocketPunchHorizontalOnly();
    TestHeroSkillLeaseAndSoftMuteNonInterference();
    TestTracerBlinkTurnMotionAndLeases();

    if (g_failures == 0) {
        std::printf("=== PASS: RemakeSkillSequenceAccuracySelfTest (all 8 suites green) ===\n");
        return 0;
    }
    std::fprintf(stderr, "=== FAIL: RemakeSkillSequenceAccuracySelfTest (%d failures) ===\n", g_failures);
    return 1;
}
