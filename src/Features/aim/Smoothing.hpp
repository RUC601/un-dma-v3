#pragma once
#include "Game/AimPlan.hpp"
#include "Utils/Types.hpp"

namespace OW {
// L3 Rule Trajectory Planner dispatcher (3 orthogonal rule planners):
//   0 = HybridPid
//   1 = ResponseCurve (with optional linear/proportional mode via AimKoi)
//   2 = Bezier (physical deg/s arc advancement)
// Orthogonal to output renderer (Direct 300Hz Q16 vs ABCurves 1kHz GRU) and
// mutually exclusive with ABCurves Neural Planner (handled by HumanizerRuntime).
// State is thread-local per worker; call ResetAimSmoothingState on target/slot/session switch.
void ResetAimSmoothingState();
void HoldAimSmoothingState();
void PrimeAimSmoothingClock();
void CommitAimMotionCommand(const Vector3& acceptedAngularCommand);

Vector3 SmoothBezier(Vector3 current,
                     Vector3 target,
                     float deltaTime,
                     float speed,
                     const AimPlan::Motion* motion = nullptr);

Vector3 SmoothDispatchRuleKernel(Vector3 local,
                                 Vector3 target,
                                 float speedScale,
                                 const AimPlan::Motion& motion,
                                 float effectiveFovDeg = 15.0f,
                                 float deltaTimeOverride = -1.0f);

Vector3 SmoothDispatchWithMethod(Vector3 local,
                                 Vector3 target,
                                 float speed,
                                 float accel,
                                 int methodOverride,
                                 float bezierSpeedOverride = -1.0f,
                                 bool unusedLegacyCommitFlag = false,
                                 float effectiveFovDeg = -1.0f,
                                 bool inheritTargetMotion = true);

namespace AimSmoothingDetail {
    float ComputeDeltaTime();
}
} // namespace OW
