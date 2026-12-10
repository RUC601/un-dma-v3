#include "Features/aim/UnifiedAimExecutor.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

namespace OW::Remake {
namespace {

inline bool IsFiniteVec3(const Vector3& v) noexcept {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}

inline Vector3 LerpVec3(const Vector3& a, const Vector3& b, float t) noexcept {
    return a * (1.0f - t) + b * t;
}

inline Vector3 PerpendicularTo(const Vector3& value) noexcept {
    Vector3 perp(-value.Y, value.X, 0.0f);
    if (perp.Size() <= 0.0001f)
        perp = Vector3(0.0f, -value.Z, value.Y);
    const float len = perp.get_length();
    if (!std::isfinite(len) || len <= 1e-7f)
        return Vector3(0.0f, 1.0f, 0.0f);
    return perp / len;
}

inline Vector3 EvaluateBezier(const std::vector<Vector3>& controlPoints, float t) noexcept {
    if (controlPoints.empty())
        return Vector3{};
    t = std::isfinite(t) ? std::clamp(t, 0.0f, 1.0f) : 0.0f;
    if (controlPoints.size() <= 8) {
        std::array<Vector3, 8> pts{};
        for (size_t i = 0; i < controlPoints.size(); ++i)
            pts[i] = controlPoints[i];
        for (size_t count = controlPoints.size(); count > 1; --count) {
            for (size_t idx = 0; idx + 1 < count; ++idx)
                pts[idx] = LerpVec3(pts[idx], pts[idx + 1], t);
        }
        return pts[0];
    }
    std::vector<Vector3> pts = controlPoints;
    for (size_t count = pts.size(); count > 1; --count) {
        for (size_t idx = 0; idx + 1 < count; ++idx)
            pts[idx] = LerpVec3(pts[idx], pts[idx + 1], t);
    }
    return pts.front();
}

inline void GenerateBezierControlPoints(AimExecutorBezierState& state,
                                        const Vector3& current,
                                        const Vector3& target,
                                        const AimPlan::Motion& motion) noexcept {
    const int intermediateCount = std::clamp(motion.bezierControlPoints, 2, 6);
    const float curvature = std::isfinite(motion.bezierCurvature)
        ? std::clamp(motion.bezierCurvature, 0.0f, 1.0f)
        : 0.5f;
    const Vector3 delta = target - current;
    const float distance = delta.Size();

    state.controlPoints.clear();
    state.controlPoints.reserve(static_cast<size_t>(intermediateCount) + 2);
    state.controlPoints.push_back(current);

    if (std::isfinite(distance) && distance > 0.0001f) {
        const Vector3 perp = PerpendicularTo(delta);
        const float offsetScale = distance * curvature * 0.35f;
        for (int idx = 1; idx <= intermediateCount; ++idx) {
            const float alpha = static_cast<float>(idx) / static_cast<float>(intermediateCount + 1);
            const float wave = std::sin(alpha * UnifiedAimExecutor::kPiF);
            const Vector3 base = current + delta * alpha;
            state.controlPoints.push_back(base + perp * (offsetScale * wave));
        }
    }

    state.controlPoints.push_back(target);
    state.lastTarget = target;
    state.t = 0.0f;
    state.initialArcDeg = (std::isfinite(distance) && distance > 0.0f)
        ? (std::max)(distance * UnifiedAimExecutor::kRadToDeg, 0.25f)
        : 0.25f;
    state.initialized = true;
}

inline float ClampExecutorDeltaTime(float dt) noexcept {
    if (!std::isfinite(dt) || dt <= 0.0f)
        return AimExecutorInstanceState::kDefaultDeltaTimeSec;
    return std::clamp(
        dt,
        AimExecutorInstanceState::kMinDeltaTimeSec,
        AimExecutorInstanceState::kMaxDeltaTimeSec);
}

inline float MeasureInstanceDeltaTime(AimExecutorInstanceState& state,
                                      float dtOverrideSec) noexcept {
    if (std::isfinite(dtOverrideSec) && dtOverrideSec > 0.0f) {
        const float clamped = ClampExecutorDeltaTime(dtOverrideSec);
        state.lastDtSec = clamped;
        return clamped;
    }
    const auto now = std::chrono::steady_clock::now();
    if (state.lastTick == std::chrono::steady_clock::time_point{}) {
        state.lastTick = now;
        state.lastDtSec = AimExecutorInstanceState::kDefaultDeltaTimeSec;
        return state.lastDtSec;
    }
    const float rawDt = std::chrono::duration<float>(now - state.lastTick).count();
    state.lastTick = now;
    const float clamped = ClampExecutorDeltaTime(rawDt);
    state.lastDtSec = clamped;
    return clamped;
}

inline BehaviorPreset ResolveFallbackBuiltInPreset(BehaviorPresetRef ref) noexcept {
    NormalizeBehaviorPresetRef(ref);
    static const std::vector<BehaviorPreset> kBuiltIns = MakeBuiltInBehaviorPresets();
    const BehaviorPreset* base = nullptr;
    for (const auto& p : kBuiltIns) {
        if (p.id == ref.presetId) {
            base = &p;
            break;
        }
    }
    if (base == nullptr && !kBuiltIns.empty()) {
        base = &kBuiltIns.front();
    }
    if (base == nullptr) {
        BehaviorPreset fallback{};
        NormalizeBehaviorPreset(fallback);
        return ResolveEffectiveBehaviorPreset(fallback, ref);
    }
    return ResolveEffectiveBehaviorPreset(*base, ref);
}

inline uint64_t DefaultMonotonicNowUs() noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

} // namespace

float UnifiedAimExecutor::WrapAngleRad(float deltaRad) noexcept {
    if (!std::isfinite(deltaRad))
        return 0.0f;
    // O(1) modular reduction via std::remainder prevents infinite loops on huge finite floats (e.g. 1e20f).
    return std::remainder(deltaRad, 2.0f * kPiF);
}

Vector3 UnifiedAimExecutor::DirectionFromAimEuler(const Vector3& eulerRad) noexcept {
    if (!std::isfinite(eulerRad.X) || !std::isfinite(eulerRad.Y))
        return Vector3(0.0f, 0.0f, 1.0f);
    const float cosPitch = std::cos(eulerRad.X);
    return Vector3(
        cosPitch * std::sin(eulerRad.Y),
        -std::sin(eulerRad.X),
        cosPitch * std::cos(eulerRad.Y));
}

Vector3 UnifiedAimExecutor::ComputeWrappedTargetEuler(const Vector3& cameraPos,
                                                      const Vector3& targetWorldPos,
                                                      const Vector3& localAngle) noexcept {
    if (!IsFiniteVec3(cameraPos) || !IsFiniteVec3(targetWorldPos) ||
        !std::isfinite(localAngle.X) || !std::isfinite(localAngle.Y)) {
        return localAngle;
    }
    const float dx = targetWorldPos.X - cameraPos.X;
    const float dy = targetWorldPos.Y - cameraPos.Y;
    const float dz = targetWorldPos.Z - cameraPos.Z;
    const float horiz = std::hypot(dx, dz);
    if (!std::isfinite(horiz) || (horiz <= 1e-5f && std::fabs(dy) <= 1e-5f)) {
        return localAngle;
    }
    const float pitch = -std::atan2(dy, horiz);
    const float yaw = std::atan2(dx, dz);
    const float wrappedYawDelta = WrapAngleRad(yaw - localAngle.Y);
    return Vector3(pitch, localAngle.Y + wrappedYawDelta, 0.0f);
}

bool UnifiedAimExecutor::PopulateCalibratedPixelConversion(
    MouseMoveQuantizationOptions& options,
    const Matrix& viewMatrix,
    const Vector2& screenSize,
    const Vector3& cameraPos,
    const Vector3& localAngle,
    const Vector3& stepDeltaRad,
    float yawCountsPerRad,
    float pitchCountsPerRad,
    float effectiveSensitivity) noexcept {
    options.screenErrorPixels = {};
    options.pureCountsPerPixel = {};

    if (!IsFiniteVec3(cameraPos) || !IsFiniteVec3(localAngle) || !IsFiniteVec3(stepDeltaRad) ||
        !std::isfinite(screenSize.X) || !std::isfinite(screenSize.Y) ||
        screenSize.X < 64.0f || screenSize.Y < 64.0f ||
        !std::isfinite(yawCountsPerRad) || yawCountsPerRad <= 0.0f ||
        !std::isfinite(pitchCountsPerRad) || pitchCountsPerRad <= 0.0f ||
        !std::isfinite(effectiveSensitivity) || effectiveSensitivity <= 0.0f) {
        return false;
    }
    // Avoid near-pole gimbal degeneracy (|pitch| >= ~85 deg) and extreme frustum-edge steps.
    if (std::fabs(localAngle.X) >= 1.48f ||
        std::fabs(stepDeltaRad.X) > 0.85f ||
        std::fabs(stepDeltaRad.Y) > 0.85f ||
        std::fabs(localAngle.X + stepDeltaRad.X) >= 1.50f) {
        return false;
    }

    constexpr float kProbeDist = 10.0f;
    constexpr float kProbeEpsRad = 0.005f;
    constexpr float kMinPxPerRad = 10.0f;

    const Vector3 dirCenter = DirectionFromAimEuler(localAngle);
    const Vector3 dirYawProbe = DirectionFromAimEuler(
        Vector3(localAngle.X, localAngle.Y + kProbeEpsRad, 0.0f));
    const Vector3 dirPitchProbe = DirectionFromAimEuler(
        Vector3(localAngle.X + kProbeEpsRad, localAngle.Y, 0.0f));

    Vector2 p0{}, pYaw{}, pPitch{};
    if (!viewMatrix.WorldToScreen(cameraPos + dirCenter * kProbeDist, &p0, screenSize, false) ||
        !viewMatrix.WorldToScreen(cameraPos + dirYawProbe * kProbeDist, &pYaw, screenSize, false) ||
        !viewMatrix.WorldToScreen(cameraPos + dirPitchProbe * kProbeDist, &pPitch, screenSize, false)) {
        return false;
    }

    const float dPxPerRadX = (pYaw.X - p0.X) / kProbeEpsRad;
    const float dPxPerRadY = (pPitch.Y - p0.Y) / kProbeEpsRad;
    if (!std::isfinite(dPxPerRadX) || !std::isfinite(dPxPerRadY) ||
        std::fabs(dPxPerRadX) < kMinPxPerRad || std::fabs(dPxPerRadY) < kMinPxPerRad) {
        return false;
    }

    const float signX = dPxPerRadX >= 0.0f ? 1.0f : -1.0f;
    const float signY = dPxPerRadY >= 0.0f ? 1.0f : -1.0f;

    // Project decoupled orthogonal yaw and pitch step probes so high-pitch latitude-cone
    // horizon curvature never leaks yaw rotation into vertical pixel error (or vice versa).
    float stepPxX = 0.0f;
    if (std::fabs(stepDeltaRad.Y) > 1e-7f) {
        const Vector3 dirStepYaw = DirectionFromAimEuler(
            Vector3(localAngle.X, localAngle.Y + stepDeltaRad.Y, 0.0f));
        Vector2 pStepYaw{};
        if (!viewMatrix.WorldToScreen(cameraPos + dirStepYaw * kProbeDist, &pStepYaw, screenSize, false)) {
            return false;
        }
        stepPxX = pStepYaw.X - p0.X;
    }

    float stepPxY = 0.0f;
    if (std::fabs(stepDeltaRad.X) > 1e-7f) {
        const Vector3 dirStepPitch = DirectionFromAimEuler(
            Vector3(localAngle.X + stepDeltaRad.X, localAngle.Y, 0.0f));
        Vector2 pStepPitch{};
        if (!viewMatrix.WorldToScreen(cameraPos + dirStepPitch * kProbeDist, &pStepPitch, screenSize, false)) {
            return false;
        }
        stepPxY = pStepPitch.Y - p0.Y;
    }

    if (!std::isfinite(stepPxX) || !std::isfinite(stepPxY) ||
        std::fabs(stepPxX) > screenSize.X * 2.0f || std::fabs(stepPxY) > screenSize.Y * 2.0f) {
        return false;
    }

    // Match ConvertPurePixelErrorToCounts sign & sensitivity scaling:
    //   counts.X = -screenErrorPixels.X * pureCountsPerPixel.X * (5.0f / effectiveSensitivity)
    //            = -deltaYaw * yawCountsPerRad
    //   counts.Y = -screenErrorPixels.Y * pureCountsPerPixel.Y * (5.0f / effectiveSensitivity)
    //            = +deltaPitch * pitchCountsPerRad
    const float sensFactor = effectiveSensitivity / 5.0f;
    const Vector2 screenErr(signX * stepPxX, -signY * stepPxY);
    const Vector2 countsPerPx(
        (yawCountsPerRad / std::fabs(dPxPerRadX)) * sensFactor,
        (pitchCountsPerRad / std::fabs(dPxPerRadY)) * sensFactor);

    if (!std::isfinite(screenErr.X) || !std::isfinite(screenErr.Y) ||
        !std::isfinite(countsPerPx.X) || !std::isfinite(countsPerPx.Y) ||
        countsPerPx.X <= 0.0f || countsPerPx.Y <= 0.0f) {
        return false;
    }

    options.screenErrorPixels = screenErr;
    options.pureCountsPerPixel = countsPerPx;
    return true;
}

Vector3 UnifiedAimExecutor::AdvanceRuleKernel(AimExecutorInstanceState& state,
                                              const Vector3& localAngle,
                                              const Vector3& targetAngle,
                                              float speedScale,
                                              const AimPlan::Motion& rawMotion,
                                              float effectiveFovDeg,
                                              float deltaTimeSec,
                                              uint64_t sampleTimeUs) noexcept {
    if (!IsFiniteVec3(localAngle) || !IsFiniteVec3(targetAngle)) {
        state.ResetMotionKernels();
        return IsFiniteVec3(localAngle) ? localAngle : Vector3{};
    }

    AimPlan::Motion motion = rawMotion;
    AimPlan::NormalizeMotion(motion);
    const int method = std::clamp(motion.method, 0, AimPlan::kMotionMethodCount - 1);
    const float dt = ClampExecutorDeltaTime(deltaTimeSec);

    if (method != state.previousRuleMethod) {
        state.ResetMotionKernels();
        state.previousRuleMethod = method;
    }

    const float slotSpeed = std::isfinite(speedScale) ? std::clamp(speedScale, 0.0f, 3.0f) : 0.0f;
    const float methodSpeed = std::clamp(motion.angularSpeedScale / 100.0f, 0.0f, 3.0f);
    const float combinedScale = std::clamp(slotSpeed * methodSpeed, 0.0f, 3.0f);
    if (combinedScale <= 0.0f) {
        return localAngle;
    }
    const Vector3 error = targetAngle - localAngle;
    (void)effectiveFovDeg; // Rule kernels use FOV-independent angular metrics for cross-hero consistency.

    Vector3 result = localAngle;
    switch (method) {
    case 0: { // HybridPID
        const float accelScale = (std::max)(combinedScale * combinedScale, 0.0025f);
        AimHybrid::Tuning tuning{};
        tuning.p = motion.pidP * combinedScale;
        tuning.i = motion.pidI * combinedScale;
        tuning.d = motion.pidD * combinedScale;
        tuning.maxIntegral = motion.pidMaxIntegral;
        tuning.deadzoneDeg = motion.hybridDeadzoneDeg;
        tuning.constantSpeedDegPerSec = motion.hybridConstantSpeedDeg * combinedScale;
        tuning.maxSpeedDegPerSec = motion.hybridMaxSpeedDeg * combinedScale;
        tuning.accelerationDegPerSec2 = motion.hybridAccelerationDeg * accelScale;
        tuning.decelerationDegPerSec2 = motion.hybridDecelerationDeg * accelScale;
        tuning.nearRadiusDeg = motion.hybridNearRadiusDeg;
        tuning.targetMotionGain = motion.hybridTargetMotionGain * std::clamp(combinedScale, 0.0f, 1.5f);
        tuning.suddenMotionBoost = motion.hybridSuddenMotionBoost;

        const AimHybrid::StepResult hybrid = AimHybrid::Advance(
            localAngle, targetAngle, dt, tuning, state.hybrid);
        result = hybrid.value;
        break;
    }
    case 1: { // ErrorResponseCurve (or linear/proportional via AimKoi)
        if (motion.responseCurveProportionalMode) {
            const auto move = AimKoi::Advance(
                state.koi,
                error.X,
                error.Y,
                dt,
                combinedScale,
                sampleTimeUs);
            result = localAngle + Vector3(static_cast<float>(move.pitch), static_cast<float>(move.yaw), 0.0f);
        } else {
            // Fixed 15 deg reference window ensures identical response speed across heroes regardless
            // of per-hero Aim FOV, while scaling strength linearly across speedScale 5%..300%.
            constexpr float kReferenceCurveFovDeg = 15.0f;
            constexpr float kBaseResponseStrength = 0.25f;
            const float curveStrength = combinedScale * kBaseResponseStrength;
            const float factor = AimResponseCurve::StepFactor(
                error.Size(), kReferenceCurveFovDeg * kDegToRad, curveStrength, dt, motion.responseCurve);
            result = localAngle + error * factor;
        }
        break;
    }
    case 2: { // Bezier (physical deg/s arc advancement)
        const float bezierSpeedDegPerSec = std::clamp(motion.bezierSpeed * combinedScale, 1.0f, 7200.0f);
        constexpr float kRetargetAngleThreshold = 0.0872665f; // ~5 degrees in radians
        const bool resetBezier = !state.bezier.initialized ||
            state.bezier.controlPoints.empty() ||
            targetAngle.DistTo(state.bezier.lastTarget) > kRetargetAngleThreshold;
        if (resetBezier) {
            GenerateBezierControlPoints(state.bezier, localAngle, targetAngle, motion);
        } else {
            state.bezier.lastTarget = targetAngle;
            state.bezier.controlPoints.back() = targetAngle;
        }
        const float arcDeg = (std::isfinite(state.bezier.initialArcDeg) && state.bezier.initialArcDeg > 0.25f)
            ? state.bezier.initialArcDeg
            : (std::max)(error.Size() * kRadToDeg, 0.25f);
        const float prevT = std::isfinite(state.bezier.t) ? state.bezier.t : 0.0f;
        const float tStep = (bezierSpeedDegPerSec / arcDeg) * dt;
        state.bezier.t = std::clamp(prevT + tStep, 0.0f, 1.0f);
        result = (state.bezier.t >= 1.0f)
            ? targetAngle
            : EvaluateBezier(state.bezier.controlPoints, state.bezier.t);
        break;
    }
    default:
        result = localAngle;
        break;
    }

    return IsFiniteVec3(result) ? result : localAngle;
}

UnifiedAimStepResult UnifiedAimExecutor::PrepareStep(
    AimExecutorInstanceState& state,
    const UnifiedAimStepInput& in,
    const std::function<BehaviorPreset(const BehaviorPresetRef&)>& resolvePreset) noexcept {
    UnifiedAimStepResult out{};

    if (!std::isfinite(in.localAngle.X) || !std::isfinite(in.localAngle.Y)) {
        return out;
    }

    // 1. Resolve effective BehaviorPreset (single authoritative preset owner; Schema v2).
    BehaviorPreset resolved{};
    if (in.presetOverride != nullptr) {
        if (in.hasBehaviorRef) {
            resolved = ResolveEffectiveBehaviorPreset(*in.presetOverride, in.behaviorRef);
        } else {
            resolved = *in.presetOverride;
            NormalizeBehaviorPreset(resolved);
        }
    } else if (resolvePreset) {
        BehaviorPresetRef ref = in.behaviorRef;
        NormalizeBehaviorPresetRef(ref);
        resolved = resolvePreset(ref);
        NormalizeBehaviorPreset(resolved);
    } else {
        resolved = ResolveFallbackBuiltInPreset(in.behaviorRef);
    }

    // 2. Context transition guard (strictly scoped to `state`).
    const bool sessionChanged = !state.contextInitialized ||
        state.sessionGeneration != in.sessionGeneration ||
        state.connectionEpoch != in.connectionEpoch ||
        state.targetKey != in.targetKey;
    if (sessionChanged) {
        state.ResetMotionKernels();
        state.inFlight.Reset();
        PrepareMouseMoveQuantizationState(
            state.quantization,
            in.sessionGeneration,
            in.connectionEpoch,
            in.targetKey);
        state.sessionGeneration = in.sessionGeneration;
        state.connectionEpoch = in.connectionEpoch;
        state.targetKey = in.targetKey;
        state.activePresetId = resolved.id;
        state.contextInitialized = true;
    } else if (state.activePresetId != resolved.id) {
        state.ResetMotionKernels();
        state.activePresetId = resolved.id;
    }

    // 3. Resolve effective camera angle (accounting for in-flight dispatched moves when
    //    250 Hz skill ticks outrun 60 Hz camera snapshots) and wrapped target Euler angles.
    const Vector3 observedAngle(in.localAngle.X, in.localAngle.Y, 0.0f);
    const Vector3 outstandingInFlight = in.deduplicateInFlightMove
        ? state.inFlight.Outstanding(observedAngle, in.nowMs)
        : Vector3{};
    const Vector3 localAngle(
        observedAngle.X + outstandingInFlight.X,
        observedAngle.Y + WrapAngleRad(outstandingInFlight.Y),
        0.0f);
    Vector3 targetAngle{};
    if (in.targetAngleValid) {
        if (!std::isfinite(in.targetAngle.X) || !std::isfinite(in.targetAngle.Y))
            return out;
        targetAngle = Vector3(
            in.targetAngle.X,
            localAngle.Y + WrapAngleRad(in.targetAngle.Y - localAngle.Y),
            0.0f);
    } else if (in.hasCameraAndTargetPos) {
        if (!IsFiniteVec3(in.cameraPos) || !IsFiniteVec3(in.targetWorldPos))
            return out;
        const float dist = in.cameraPos.DistTo(in.targetWorldPos);
        if (!std::isfinite(dist) || dist <= 1e-4f)
            return out;
        targetAngle = ComputeWrappedTargetEuler(in.cameraPos, in.targetWorldPos, localAngle);
    } else {
        return out;
    }

    if (std::isfinite(in.yawOffsetRad) && std::fabs(in.yawOffsetRad) > 1e-7f) {
        targetAngle.Y = localAngle.Y + WrapAngleRad((targetAngle.Y - localAngle.Y) + in.yawOffsetRad);
    }

    // 4. Enforce phase / axis scaling and horizontal-only pitch lock BEFORE the L3 kernel
    //    so zero-pitch windows (RocketPunch, Ashe 35ms post-shot vertical pause) never
    //    accumulate pitch integral or distort 2D speed budgets.
    const float effYawScale = std::clamp(
        std::isfinite(in.yawScale) ? in.yawScale : 1.0f, 0.0f, 2.0f);
    const float effPitchScale = in.horizontalOnly
        ? 0.0f
        : std::clamp(std::isfinite(in.pitchScale) ? in.pitchScale : 1.0f, 0.0f, 2.0f);
    const bool lockPitch = in.horizontalOnly || effPitchScale <= 1e-6f;
    const bool lockYaw = effYawScale <= 1e-6f;

    Vector3 kernelTargetAngle = targetAngle;
    if (lockPitch)
        kernelTargetAngle.X = localAngle.X;
    if (lockYaw)
        kernelTargetAngle.Y = localAngle.Y;

    // 5. L3 trajectory planner execution (Rule planners 0..2 OR ABCurves Neural Planner handoff).
    const float dtSec = MeasureInstanceDeltaTime(state, in.deltaTimeOverrideSec);
    const bool isAbcNeural = resolved.UsesAbCurvesNeuralPlanner();
    AimPlan::Motion motion = resolved.motionParams;
    AimPlan::NormalizeMotion(motion);
    if (resolved.UsesRulePlanner()) {
        motion.method = resolved.EffectiveRulePlannerIndex();
    }
    const int ruleMethod = std::clamp(motion.method, 0, AimPlan::kMotionMethodCount - 1);

    Vector3 smoothedAngle = localAngle;
    if (in.directSnap) {
        smoothedAngle = kernelTargetAngle;
    } else if (!(isAbcNeural && in.allowAbCurvesHandoff)) {
        const float presetSpeedRatio = std::clamp(resolved.speedScale / 100.0f, 0.0f, 3.0f);
        const float extSpeedRatio = std::clamp(
            std::isfinite(in.externalSpeedScale) ? in.externalSpeedScale : 1.0f, 0.0f, 3.0f);
        const float kernelSpeed = std::clamp(presetSpeedRatio * extSpeedRatio, 0.0f, 3.0f);
        smoothedAngle = AdvanceRuleKernel(
            state,
            localAngle,
            kernelTargetAngle,
            kernelSpeed,
            motion,
            in.effectiveFovDeg,
            dtSec,
            in.sampleTimeUs);
    }

    const float scaledDeltaPitch = lockPitch
        ? 0.0f
        : (smoothedAngle.X - localAngle.X) * effPitchScale;
    const float scaledDeltaYaw = lockYaw
        ? 0.0f
        : WrapAngleRad(smoothedAngle.Y - localAngle.Y) * effYawScale;
    const Vector3 scaledOutputAngle(
        localAngle.X + scaledDeltaPitch,
        localAngle.Y + scaledDeltaYaw,
        0.0f);

    // 6. Step delta relative to the effective (predicted) camera angle.
    //    Because `localAngle` already includes any outstanding in-flight dispatched moves,
    //    `scaledDelta` is directly the incremental unsent delta without throttling 250 Hz
    //    skills by 4x across 60 Hz camera snapshots.
    Vector3 moveDelta(scaledDeltaPitch, scaledDeltaYaw, 0.0f);
    if (lockPitch)
        moveDelta.X = 0.0f;
    if (lockYaw)
        moveDelta.Y = 0.0f;

    // 7. Build unified output convergence & quantization options (ED / UN / Pure / AngleThenPixels + Q16).
    Vector3 fullRemainingDelta(
        lockPitch ? 0.0f : (kernelTargetAngle.X - localAngle.X),
        lockYaw ? 0.0f : WrapAngleRad(kernelTargetAngle.Y - localAngle.Y),
        0.0f);
    if (lockPitch)
        fullRemainingDelta.X = 0.0f;
    if (lockYaw)
        fullRemainingDelta.Y = 0.0f;
    const float presetPitchScale = std::clamp(
        std::isfinite(resolved.pitchScale) ? resolved.pitchScale : 1.0f, 0.1f, 3.0f);

    MouseMoveQuantizationOptions qOpts{};
    qOpts.state = &state.quantization;
    qOpts.fallbackDirectionDelta = fullRemainingDelta;
    qOpts.pitchScaleOverride = presetPitchScale;
    qOpts.nearWindowCounts = (std::isfinite(in.nearWindowCounts) && in.nearWindowCounts > 0.0f)
        ? in.nearWindowCounts
        : 4.0f;
    qOpts.forceNonZero = in.forceNonZero;

    PopulateQuantizationOptionsFromPreset(
        qOpts,
        resolved,
        localAngle.X,
        &fullRemainingDelta,
        in.yawCountsPerRad,
        in.pitchCountsPerRad,
        presetPitchScale);

    bool pixelCalValid = false;
    const bool needsPixelCalibration =
        qOpts.conversionModel == MouseMoveConversionModel::PurePixels ||
        qOpts.conversionModel == MouseMoveConversionModel::AngleThenPixels;
    // Wide open-loop directSnap moves (> ~5.7 deg) bypass image-plane tangent
    // projection and use exact angular UnAngle counts to prevent single-shot
    // tan(theta) vs theta overshoot (5-27% across 20-45 deg).
    const bool wideDirectSnapBypass = in.directSnap &&
        (std::fabs(moveDelta.X) > 0.10f || std::fabs(moveDelta.Y) > 0.10f);
    if (needsPixelCalibration && !wideDirectSnapBypass &&
        in.hasScreenProjection && in.hasCameraAndTargetPos &&
        in.yawCountsPerRad > 0.0f && in.pitchCountsPerRad > 0.0f) {
        const float effSens = (std::isfinite(in.effectiveGameSensitivity) && in.effectiveGameSensitivity > 0.0f)
            ? in.effectiveGameSensitivity
            : 5.0f;
        // Project relative to observedAngle (the exact camera orientation that produced
        // in.viewMatrix) so optical-axis calibration has zero off-center skew even when
        // deduplicateInFlightMove advances localAngle ahead of a 60 Hz camera snapshot.
        pixelCalValid = PopulateCalibratedPixelConversion(
            qOpts,
            in.viewMatrix,
            in.screenSize,
            in.cameraPos,
            observedAngle,
            moveDelta,
            in.yawCountsPerRad,
            in.pitchCountsPerRad,
            effSens);
    }

    if (lockPitch) {
        qOpts.remainingErrorCountsY = 0.0f;
        qOpts.fallbackDirectionDelta.X = 0.0f;
        qOpts.screenErrorPixels.Y = 0.0f;
        state.quantization.residualY = 0.0f;
        state.quantization.q16.residualQ16Y = 0;
    }
    if (lockYaw) {
        qOpts.remainingErrorCountsX = 0.0f;
        qOpts.fallbackDirectionDelta.Y = 0.0f;
        qOpts.screenErrorPixels.X = 0.0f;
        state.quantization.residualX = 0.0f;
        state.quantization.q16.residualQ16X = 0;
    }

    out.valid = true;
    out.abCurvesHandoffRequested = isAbcNeural && in.allowAbCurvesHandoff;
    out.horizontalLocked = lockPitch;
    out.pixelCalibrationValid = pixelCalValid;
    out.resolvedRuleMethod = ruleMethod;
    out.deltaTimeSec = dtSec;
    out.resolvedPreset = std::move(resolved);
    out.localAngle = observedAngle;
    out.targetAngle = targetAngle;
    out.kernelTargetAngle = kernelTargetAngle;
    out.smoothedAngle = smoothedAngle;
    out.scaledOutputAngle = scaledOutputAngle;
    out.moveDeltaRad = moveDelta;
    out.quantizationOptions = qOpts;
    return out;
}

void UnifiedAimExecutor::QuantizeOffline(AimExecutorInstanceState& state,
                                         const UnifiedAimStepInput& in,
                                         UnifiedAimStepResult& step) noexcept {
    if (!step.valid || step.abCurvesHandoffRequested)
        return;

    const float yawCpr = in.yawCountsPerRad;
    const float pitchCpr = in.pitchCountsPerRad;
    if (!std::isfinite(yawCpr) || yawCpr <= 0.0f ||
        !std::isfinite(pitchCpr) || pitchCpr <= 0.0f) {
        return;
    }

    const auto& qOpts = step.quantizationOptions;
    const float pitchScale = std::clamp(
        (std::isfinite(qOpts.pitchScaleOverride) && qOpts.pitchScaleOverride > 0.0f)
            ? qOpts.pitchScaleOverride
            : 1.0f,
        0.1f, 3.0f);
    const float effSens = (std::isfinite(in.effectiveGameSensitivity) && in.effectiveGameSensitivity > 0.0f)
        ? in.effectiveGameSensitivity
        : 5.0f;

    float scaledYaw = -step.moveDeltaRad.Y * yawCpr;
    float scaledPitch = step.moveDeltaRad.X * pitchCpr * pitchScale;
    bool usedPurePixels = false;

    if (qOpts.conversionModel == MouseMoveConversionModel::EdSinePitch) {
        Vector2 edCounts{};
        if (ConvertEdSinePitchToCounts(
                qOpts.currentPitchRad,
                step.moveDeltaRad.X,
                step.moveDeltaRad.Y,
                yawCpr,
                pitchCpr,
                pitchScale,
                edCounts)) {
            scaledYaw = edCounts.X;
            scaledPitch = edCounts.Y;
        }
    } else if (qOpts.conversionModel == MouseMoveConversionModel::PurePixels) {
        Vector2 pxCounts{};
        if (ConvertPurePixelErrorToCounts(
                qOpts.screenErrorPixels,
                qOpts.pureCountsPerPixel,
                effSens,
                pxCounts)) {
            scaledYaw = pxCounts.X;
            scaledPitch = pxCounts.Y * pitchScale;
            usedPurePixels = true;
        }
    } else if (qOpts.conversionModel == MouseMoveConversionModel::AngleThenPixels) {
        Vector2 hybridCounts{};
        bool usedPx = false;
        if (ConvertAngleThenPixelsToCounts(
                qOpts.errorAngleDeg,
                qOpts.angleThenPixelsWindowDeg,
                step.moveDeltaRad.X,
                step.moveDeltaRad.Y,
                yawCpr,
                pitchCpr,
                pitchScale,
                qOpts.screenErrorPixels,
                qOpts.pureCountsPerPixel,
                effSens,
                hybridCounts,
                &usedPx)) {
            scaledYaw = hybridCounts.X;
            scaledPitch = hybridCounts.Y;
            usedPurePixels = usedPx;
        }
    }

    if (step.horizontalLocked) {
        scaledPitch = 0.0f;
    }

    const float fallbackYaw = -qOpts.fallbackDirectionDelta.Y * yawCpr;
    const float fallbackPitch = step.horizontalLocked
        ? 0.0f
        : (qOpts.fallbackDirectionDelta.X * pitchCpr * pitchScale);

    MouseMoveQuantizationResult qRes = QuantizeMouseMoveCounts(
        scaledYaw,
        scaledPitch,
        fallbackYaw,
        fallbackPitch,
        state.quantization,
        qOpts.forceNonZero,
        qOpts.useQ16Convergence,
        qOpts.remainingErrorCountsX,
        qOpts.remainingErrorCountsY,
        qOpts.nearWindowCounts);
    if (step.horizontalLocked) {
        qRes.countY = 0;
        state.quantization.residualY = 0.0f;
        state.quantization.q16.residualQ16Y = 0;
    }

    qRes.status = 0;
    qRes.dispatched = (qRes.countX != 0 || qRes.countY != 0);
    step.usedPurePixels = usedPurePixels;
    step.quantization = qRes;
    step.dispatched = qRes.dispatched;

    if (qRes.dispatched) {
        const Vector3 accepted(
            static_cast<float>(qRes.countY) / pitchCpr,
            -static_cast<float>(qRes.countX) / yawCpr,
            0.0f);
        if (std::isfinite(accepted.X) && std::isfinite(accepted.Y)) {
            step.acceptedAngularRad = accepted;
            if (in.deduplicateInFlightMove) {
                state.inFlight.RecordDispatched(step.localAngle, accepted, in.nowMs);
            }
            state.CommitAcceptedCommand(accepted, in.dispatchTimestampUs, step.deltaTimeSec);
        } else {
            step.acceptedAngularRad = {};
        }
    } else {
        step.acceptedAngularRad = {};
    }
}

UnifiedAimStepResult UnifiedAimExecutor::StepOffline(
    AimExecutorInstanceState& state,
    const UnifiedAimStepInput& in,
    const std::function<BehaviorPreset(const BehaviorPresetRef&)>& resolvePreset) noexcept {
    UnifiedAimStepResult step = PrepareStep(state, in, resolvePreset);
    QuantizeOffline(state, in, step);
    return step;
}

UnifiedAimStepResult UnifiedAimExecutor::ExecuteWithCallbacks(
    AimExecutorInstanceState& state,
    const UnifiedAimStepInput& in,
    const UnifiedAimDispatchCallbacks& callbacks) noexcept {
    UnifiedAimStepResult step = PrepareStep(state, in, callbacks.resolvePreset);
    if (!step.valid || step.abCurvesHandoffRequested || !callbacks.sendMouseMove) {
        return step;
    }

    std::optional<ScopedMouseMoveOwnership> skillLease;
    if (in.acquireHeroSkillLease) {
        MouseMoveOwnershipArbiter& arbiter = callbacks.ownershipArbiter
            ? *callbacks.ownershipArbiter
            : RuntimeMouseMoveOwnership();
        skillLease.emplace(
            MouseMoveOwner::HeroSkill,
            in.heroSkillTrailingSoftMuteUs,
            arbiter);
    }

    const auto nowUsFn = [&]() noexcept -> uint64_t {
        return callbacks.monotonicNowUs ? callbacks.monotonicNowUs() : DefaultMonotonicNowUs();
    };

    const uint64_t sendStartUs = nowUsFn();
    MouseMoveQuantizationResult sent = callbacks.sendMouseMove(
        step.moveDeltaRad,
        in.moveTimeMs,
        step.quantizationOptions);
    const uint64_t sendEndUs = nowUsFn();
    const uint64_t sendMidUs = (sendEndUs >= sendStartUs)
        ? (sendStartUs + (sendEndUs - sendStartUs) / 2ULL)
        : sendStartUs;

    step.quantization = sent;
    step.dispatched = sent.dispatched && sent.status == 0;

    // Determine whether PurePixels was active on this step for diagnostics/tests.
    if (step.pixelCalibrationValid) {
        if (step.quantizationOptions.conversionModel == MouseMoveConversionModel::PurePixels) {
            step.usedPurePixels = true;
        } else if (step.quantizationOptions.conversionModel == MouseMoveConversionModel::AngleThenPixels &&
                   std::isfinite(step.quantizationOptions.errorAngleDeg) &&
                   step.quantizationOptions.errorAngleDeg <= step.quantizationOptions.angleThenPixelsWindowDeg) {
            step.usedPurePixels = true;
        }
    }

    const float yawCpr = in.yawCountsPerRad;
    const float pitchCpr = in.pitchCountsPerRad;
    if (step.dispatched && std::isfinite(yawCpr) && yawCpr > 0.0f &&
        std::isfinite(pitchCpr) && pitchCpr > 0.0f) {
        const Vector3 accepted(
            static_cast<float>(sent.countY) / pitchCpr,
            -static_cast<float>(sent.countX) / yawCpr,
            0.0f);
        if (std::isfinite(accepted.X) && std::isfinite(accepted.Y)) {
            step.acceptedAngularRad = accepted;
            if (in.deduplicateInFlightMove) {
                state.inFlight.RecordDispatched(step.localAngle, accepted, in.nowMs);
            }
            state.CommitAcceptedCommand(accepted, sendMidUs, step.deltaTimeSec);
            if (in.recordIntentProgramSent && callbacks.recordIntentProgramSent) {
                callbacks.recordIntentProgramSent(accepted, sendMidUs);
            }
            if (in.recordIntoAimKinematicTail && callbacks.recordAimKinematicTail) {
                callbacks.recordAimKinematicTail(accepted, sendMidUs);
            }
        } else {
            step.acceptedAngularRad = {};
        }
    } else {
        step.acceptedAngularRad = {};
    }

    return step;
}

} // namespace OW::Remake
