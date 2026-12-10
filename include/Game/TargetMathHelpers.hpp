#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <windows.h>

#include "Game/AimArchitecture.hpp"
#include "Game/Entity.hpp"
#include "Utils/Types.hpp"

namespace OW {

    inline Vector3 DirectionToAimEuler(const Vector3& direction) {
        if (!std::isfinite(direction.X) || !std::isfinite(direction.Y) || !std::isfinite(direction.Z))
            return Vector3{};
        const double dx = static_cast<double>(direction.X);
        const double dy = static_cast<double>(direction.Y);
        const double dz = static_cast<double>(direction.Z);
        const double len = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (!std::isfinite(len) || len <= 1e-6)
            return Vector3{};
        const double uy = std::clamp(dy / len, -1.0, 1.0);
        return Vector3(
            static_cast<float>(-std::asin(uy)),
            static_cast<float>(std::atan2(dx / len, dz / len)),
            0.0f
        );
    }

    inline bool in_range(Vector3 MyAngle, Vector3 EnemyAngle, Vector3 MyPosition, Vector3 EnemyPosition, float radius) {
        if (!std::isfinite(radius) || radius <= 0.0f ||
            !std::isfinite(MyAngle.X) || !std::isfinite(MyAngle.Y) || !std::isfinite(MyAngle.Z) ||
            !std::isfinite(EnemyAngle.X) || !std::isfinite(EnemyAngle.Y) || !std::isfinite(EnemyAngle.Z)) {
            return false;
        }
        const float dist = MyPosition.DistTo(EnemyPosition);
        if (!std::isfinite(dist) || dist <= 0.0001f) {
            return false;
        }
        if (radius >= dist)
            return true;
        const float dPitch = MyAngle.X - EnemyAngle.X;
        const float dYaw = std::remainder(MyAngle.Y - EnemyAngle.Y, 6.28318530717958647692f);
        const float dRoll = MyAngle.Z - EnemyAngle.Z;
        const float angDistSq = dPitch * dPitch + dYaw * dYaw + dRoll * dRoll;
        const float maxAng = radius / dist;
        return std::isfinite(angDistSq) && std::isfinite(maxAng) && angDistSq <= (maxAng * maxAng);
    }

    namespace TargetingDetail {

        constexpr float kNoTargetScore = 100000.f;

        struct TargetLockRuntime {
            uint64_t entityKey = 0;
            uint64_t actorGeneration = 0;
            int entityIndex = -1;
            int boneId = Plexies20260609::kUnusedRenderSkeletonBone;
            DWORD boneStartedTick = 0;
            DWORD lockStartedTick = 0;
            DWORD lastSeenTick = 0;
            float lastScore = kNoTargetScore;
            Vector3 lastVelocity{};
            bool hasLastVelocity = false;
            DWORD reversalStartedTick = 0;
            DWORD reversalLatchedUntilTick = 0;
            Vector3 reversalReferenceVelocity{};
            bool active = false;
        };

        inline DWORD ResolvePolicySliderMs(float value) {
            if (!std::isfinite(value))
                return 0;
            return static_cast<DWORD>(std::clamp(value, 0.0f, 5000.0f) * 10.0f);
        }

        inline bool TargetLockExpired(const TargetLockRuntime& state,
                                      const TargetLockPolicy& policy,
                                      DWORD now) {
            if (!state.active || state.entityKey == 0)
                return true;
            if (!std::isfinite(policy.maxLockMs) || policy.maxLockMs <= 0.0f)
                return false;
            const int32_t elapsedMs = static_cast<int32_t>(now - state.lockStartedTick);
            if (elapsedMs < 0)
                return false;
            const DWORD maxMs = static_cast<DWORD>(std::clamp(policy.maxLockMs, 0.0f, 600000.0f));
            return static_cast<DWORD>(elapsedMs) >= maxMs;
        }

        inline bool CandidateCanBypassTrace(const TargetLockPolicy& policy,
                                            const TargetLockRuntime& state,
                                            uint64_t candidateKey) {
            if (policy.traceMode == TraceMode::Off)
                return true;
            if (policy.traceMode == TraceMode::Relaxed &&
                state.active &&
                candidateKey != 0 &&
                candidateKey == state.entityKey) {
                return true;
            }
            return false;
        }

        inline bool CandidateBlockedByMinLock(const TargetLockPolicy& policy,
                                              const TargetLockRuntime& state,
                                              uint64_t candidateKey,
                                              DWORD now) {
            if (!state.active || state.entityKey == 0 || candidateKey == 0 ||
                candidateKey == state.entityKey) {
                return false;
            }
            if (!std::isfinite(policy.minLockMs) || policy.minLockMs <= 0.0f)
                return false;
            const DWORD minLockMs = static_cast<DWORD>(std::clamp(policy.minLockMs, 0.0f, 600000.0f));
            const int32_t elapsedMs = static_cast<int32_t>(now - state.lockStartedTick);
            if (elapsedMs < 0)
                return minLockMs > 0;
            return minLockMs > 0 && static_cast<DWORD>(elapsedMs) < minLockMs;
        }

        inline float ApplyRetargetHysteresis(float score,
                                             const TargetLockPolicy& policy,
                                             const TargetLockRuntime& state,
                                             uint64_t candidateKey) {
            if (!std::isfinite(score))
                return score;
            if (!state.active || state.entityKey == 0 || candidateKey == state.entityKey)
                return score;
            const float safeHyst = std::isfinite(policy.retargetHysteresis)
                ? std::clamp(policy.retargetHysteresis, 0.0f, 100.0f)
                : 0.0f;
            const float multiplier = 1.0f + safeHyst * 0.01f;
            return score * multiplier;
        }

    } // namespace TargetingDetail

} // namespace OW
