#include "SmoothingInternal.hpp"
#include "Utils/Config.hpp"
#include "Utils/Diagnostics.hpp"
#include "Game/AimSmoothingTiming.hpp"
#include <algorithm>
#include <cmath>

namespace OW {
namespace {
inline bool IsFiniteVec3(const Vector3& v) noexcept {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}
} // namespace

namespace AimSmoothingDetail {

OW::Remake::AimExecutorInstanceState& GetAimExecutorState() {
    thread_local OW::Remake::AimExecutorInstanceState state{};
    return state;
}

float ClampDeltaTime(float deltaTime) {
    if (!std::isfinite(deltaTime) || deltaTime <= 0.0f)
        return kDefaultDeltaTime;
    return std::clamp(deltaTime, kMinDeltaTime, kMaxDeltaTime);
}

std::chrono::steady_clock::time_point& LastSmoothingTick() {
    return GetAimExecutorState().lastTick;
}

float& LastSmoothingDeltaTime() {
    return GetAimExecutorState().lastDtSec;
}

float ComputeDeltaTime() {
    const auto currentTick = std::chrono::steady_clock::now();
    auto& lastTick = LastSmoothingTick();
    if (lastTick == std::chrono::steady_clock::time_point{}) {
        lastTick = currentTick;
        LastSmoothingDeltaTime() = kDefaultDeltaTime;
        return kDefaultDeltaTime;
    }

    const float deltaTime =
        std::chrono::duration<float>(currentTick - lastTick).count();
    lastTick = currentTick;
    const float clamped = ClampDeltaTime(deltaTime);
    LastSmoothingDeltaTime() = clamped;
    return clamped;
}

} // namespace AimSmoothingDetail

void ResetAimSmoothingState() {
    auto& state = AimSmoothingDetail::GetAimExecutorState();
    state.ResetMotionKernels();
    state.ResetClock();
    state.previousRuleMethod = -1;
}

void HoldAimSmoothingState() {
    AimSmoothingDetail::GetAimExecutorState().HoldClock();
}

void PrimeAimSmoothingClock() {
    AimSmoothingDetail::LastSmoothingTick() = std::chrono::steady_clock::now();
}

Vector3 SmoothBezier(Vector3 current,
                     Vector3 target,
                     float deltaTime,
                     float speed,
                     const AimPlan::Motion* motion) {
    auto& state = AimSmoothingDetail::GetAimExecutorState();
    if (!IsFiniteVec3(current) || !IsFiniteVec3(target)) {
        state.bezier.Reset();
        return IsFiniteVec3(current) ? current : Vector3{};
    }
    const float safeSpeed = std::isfinite(speed) ? std::clamp(speed, 10.0f, 3600.0f) : 220.0f;
    AimPlan::Motion bezierMotion = motion ? *motion : AimPlan::Motion{};
    bezierMotion.method = 2;
    bezierMotion.angularSpeedScale = 100.0f;
    bezierMotion.bezierSpeed = safeSpeed;
    return OW::Remake::UnifiedAimExecutor::AdvanceRuleKernel(
        state,
        current,
        target,
        1.0f,
        bezierMotion,
        15.0f,
        AimSmoothingDetail::ClampDeltaTime(deltaTime),
        0ULL);
}

Vector3 SmoothDispatchRuleKernel(Vector3 local,
                                 Vector3 target,
                                 float speedScale,
                                 const AimPlan::Motion& rawMotion,
                                 float effectiveFovDeg,
                                 float deltaTimeOverride) {
    if (!IsFiniteVec3(local) || !IsFiniteVec3(target)) {
        ResetAimSmoothingState();
        return IsFiniteVec3(local) ? local : Vector3{};
    }

    const float deltaTime = deltaTimeOverride > 0.0f
        ? AimSmoothingDetail::ClampDeltaTime(deltaTimeOverride)
        : AimSmoothingDetail::ComputeDeltaTime();
    const float fov = (std::isfinite(effectiveFovDeg) && effectiveFovDeg > 0.0f)
        ? effectiveFovDeg
        : (Config::selectedAimFovDeg > 0.0f ? Config::selectedAimFovDeg : 15.0f);

    auto& state = AimSmoothingDetail::GetAimExecutorState();
    const Vector3 result = OW::Remake::UnifiedAimExecutor::AdvanceRuleKernel(
        state,
        local,
        target,
        speedScale,
        rawMotion,
        fov,
        deltaTime,
        Config::selectedAimSample);

    if (!IsFiniteVec3(result))
        return local;

    const int method = std::clamp(rawMotion.method, 0, AimPlan::kMotionMethodCount - 1);
    const Vector3 outputDelta = result - local;
    Diagnostics::Aim(
        "smooth.result method=%d result=(%.9f,%.9f,%.9f) output_delta=(%.9f,%.9f,%.9f) output_len=%.9f",
        method,
        result.X, result.Y, result.Z,
        outputDelta.X, outputDelta.Y, outputDelta.Z,
        outputDelta.Size());
    return result;
}

Vector3 SmoothDispatchWithMethod(Vector3 local,
                                 Vector3 target,
                                 float speed,
                                 float /*accel*/,
                                 int methodOverride,
                                 float bezierSpeedOverride,
                                 bool /*unusedLegacyCommitFlag*/,
                                 float effectiveFovDeg,
                                 bool inheritTargetMotion) {
    thread_local uint64_t previousPlanTarget = 0, previousActor = 0, previousEpoch = 0, previousScene = 0;
    thread_local AimPlan::Effective previousPlan{};
    thread_local bool previousInheritTargetMotion = true;

    const bool usePlan = Config::targetAimPlanEnabled;
    const auto selectedPlan = usePlan ? Config::selectedAimPlan : AimPlan::Effective{};
    const uint64_t planTarget = usePlan ? Config::selectedAimPlanTarget : 0;
    if (previousPlanTarget != planTarget ||
        previousPlan != selectedPlan ||
        previousActor != Config::selectedAimActor ||
        previousEpoch != Config::selectedAimEpoch ||
        previousScene != Config::selectedAimScene ||
        previousInheritTargetMotion != inheritTargetMotion) {
        ResetAimSmoothingState();
        previousPlanTarget = planTarget;
        previousPlan = selectedPlan;
        previousActor = Config::selectedAimActor;
        previousEpoch = Config::selectedAimEpoch;
        previousScene = Config::selectedAimScene;
        previousInheritTargetMotion = inheritTargetMotion;
    }

    const int method = std::clamp(methodOverride, 0, AimPlan::kMotionMethodCount - 1);
    AimPlan::Motion motion = Config::ActiveBehaviorMotion(method, inheritTargetMotion);
    motion.method = method;
    if (method == 2 && std::isfinite(bezierSpeedOverride) && bezierSpeedOverride > 0.0f) {
        motion.bezierSpeed = std::clamp(bezierSpeedOverride, 10.0f, 3600.0f);
    }

    const float fov = effectiveFovDeg >= 0.0f ? effectiveFovDeg : Config::selectedAimFovDeg;
    return SmoothDispatchRuleKernel(local, target, speed, motion, fov);
}

void CommitAimMotionCommand(const Vector3& /*acceptedAngularCommand*/) {
    // No-op: legacy AimShuwu command observer removed in BehaviorPreset Schema v2.
}

} // namespace OW
