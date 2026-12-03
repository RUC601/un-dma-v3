#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "Game/AimArchitecture.hpp"
#include "Game/TargetSolutionTypes.hpp"
#include "Utils/Types.hpp"

namespace OW::Tactical {

struct EmbreePeekHoldConfig {
    bool enabled = true;
    float shoulderPeekMaxExposure = 0.28f;  // Below this exposure ratio -> candidate shoulder peek
    float shoulderPeekMaxMs = 90.0f;        // Duration ceiling for shoulder peek suppression
    float dynamicParkMarginMinM = 0.25f;    // Minimum corner hold offset (meters)
    float dynamicParkMarginMaxM = 0.85f;    // Maximum corner hold offset (doorway cap)
    float baseParkMarginM = 0.30f;          // Baseline outward corner offset
    float approachLeadReactionSec = 0.08f;  // Velocity-scaled outward park anticipation
    float chargePreChargeMinTtvSec = 0.10f; // Charge-hero TTV pre-charge lower bound
    float chargePreChargeLeadSec = 0.38f;   // Charge-hero TTV pre-charge upper bound
};

enum class PeekBehaviorClass : uint8_t {
    None = 0,
    StaticCornerHold,     // World PreAim: 100% hands-off at corner once Parked
    DynamicCoverFollow,   // DynamicWorld (payload/door): conservative follow
    VerticalCrestHold,    // High-ground +Y crest hold
    ShoulderPeekHold,     // Brief low-exposure bait (<0.28, <90ms): suppress pull & fire
    FullSwingRelease,     // Confirmed full swing: release immediately for engagement
};

struct EmbreePeekHoldDecision {
    bool active = false;
    PeekBehaviorClass classification = PeekBehaviorClass::None;
    bool suppressPull = false;
    bool suppressFire = false;
    bool overrideParkPoint = false;
    Vector3 adjustedParkPoint{};
    float computedParkOffsetMeters = 0.0f;
    float dynamicFollowGainScale = 1.0f;
    bool preChargeHint = false;
};

// Embree-assisted tactical corner hold & Shoulder Peek vs Full Swing discriminator.
// Strictly gated on solution.visibilityCapabilities.cornerGeometry & multipointExposure so
// non-Embree modes degrade cleanly without guessing geometry.
class EmbreePeekHoldEngine {
public:
    static constexpr size_t kActorCapacity = 16;

    void Reset() noexcept {
        for (auto& s : slots_) s = ActorPeekState{};
    }

    static float ComputeDynamicParkOffset(float approachSpeedMps,
                                          float doorwayMaxMeters,
                                          const EmbreePeekHoldConfig& cfg) noexcept {
        const float safeSpeed = (std::isfinite(approachSpeedMps) && approachSpeedMps > 0.0f)
            ? approachSpeedMps : 0.0f;
        const float rawOffset = cfg.baseParkMarginM + safeSpeed * cfg.approachLeadReactionSec;
        const float hi = (std::isfinite(doorwayMaxMeters) && doorwayMaxMeters > cfg.dynamicParkMarginMinM)
            ? (std::min)(cfg.dynamicParkMarginMaxM, doorwayMaxMeters)
            : cfg.dynamicParkMarginMaxM;
        return std::clamp(rawOffset, cfg.dynamicParkMarginMinM, hi);
    }

    EmbreePeekHoldDecision Evaluate(const TargetCandidate& candidate,
                                    uint64_t nowMs,
                                    bool localWeaponSupportsCharge,
                                    float doorwayMaxMeters = 0.85f,
                                    const EmbreePeekHoldConfig& cfg = {}) noexcept {
        EmbreePeekHoldDecision out{};
        if (!cfg.enabled || !candidate.valid) {
            return out;
        }

        const bool hasCornerCap = candidate.visibilityCapabilities.cornerGeometry;
        const bool hasExposureCap = candidate.visibilityCapabilities.multipointExposure;
        if (!hasCornerCap && !hasExposureCap) {
            return out;
        }

        ActorPeekState& state = FindOrAllocate(candidate.entityKey, candidate.actorGeneration, nowMs);

        // --------------------------------------------------------------------
        // Case 1: PreAim behind cover (World vs DynamicWorld, VerticalCrest, TTV pre-charge)
        // --------------------------------------------------------------------
        if (candidate.tier == VisibilityTier::PreAim && hasCornerCap) {
            out.active = true;
            state.inPreAim = true;
            state.emergeStartedMs = 0;
            state.wasFullSwing = false;
            state.lastParkPoint = candidate.aimPoint;
            state.hasLastParkPoint = candidate.preAimParkPointValid;

            // Charge-hero TTV pre-charge hint (e.g. Widow/Hanzo/Sojourn/Symmetra)
            if (localWeaponSupportsCharge &&
                std::isfinite(candidate.timeToVisibleSec) &&
                candidate.timeToVisibleSec > cfg.chargePreChargeMinTtvSec &&
                candidate.timeToVisibleSec <= cfg.chargePreChargeLeadSec) {
                out.preChargeHint = true;
            }

            // DynamicWorld (payload/doors) vs Static World corner hold
            if (candidate.hitKind == TraceHitKind::DynamicWorld) {
                out.classification = PeekBehaviorClass::DynamicCoverFollow;
                out.dynamicFollowGainScale = 0.35f;
                out.suppressFire = true;
                return out;
            }

            if (candidate.peekSide == PeekSide::VerticalCrest) {
                out.classification = PeekBehaviorClass::VerticalCrestHold;
            } else {
                out.classification = PeekBehaviorClass::StaticCornerHold;
            }

            // Static World PreAim: compute velocity-aware dynamic park offset during Positioning;
            // once Parked, remain 100% hands-off at corner.
            if (candidate.preAimPhase == PreAimPhase::Positioning && candidate.preAimParkPointValid) {
                const Vector3 toPark = candidate.aimPoint - candidate.rawAimPoint;
                const float horizLen = std::hypot(toPark.X, toPark.Z);
                if (horizLen > 0.05f) {
                    const Vector3 peekDir(toPark.X / horizLen, 0.0f, toPark.Z / horizLen);
                    const float approachSpeed =
                        candidate.motion.worldVelocity.X * peekDir.X +
                        candidate.motion.worldVelocity.Z * peekDir.Z;
                    const float desiredOffset = ComputeDynamicParkOffset(
                        approachSpeed, doorwayMaxMeters, cfg);
                    out.computedParkOffsetMeters = desiredOffset;
                    const float baseOffset = (std::max)(0.0f, candidate.peekDistanceMeters);
                    if (std::isfinite(baseOffset) && baseOffset < 20.0f) {
                        out.adjustedParkPoint = candidate.rawAimPoint +
                            peekDir * (baseOffset + desiredOffset);
                        out.adjustedParkPoint.Y = candidate.aimPoint.Y;
                        out.overrideParkPoint = true;
                        state.lastParkPoint = out.adjustedParkPoint;
                        state.hasLastParkPoint = true;
                    }
                }
            } else if (candidate.preAimPhase == PreAimPhase::Parked) {
                out.suppressPull = true;
            }
            out.suppressFire = true;
            return out;
        }

        // --------------------------------------------------------------------
        // Case 2: Engageable target -> Shoulder Peek vs Full Swing discrimination
        // --------------------------------------------------------------------
        if (candidate.tier == VisibilityTier::Engageable &&
            hasExposureCap &&
            candidate.exposureRatioMeasured) {
            const float expRatio = candidate.multipointExposureRatio;
            const float horizSpeed = std::hypot(
                candidate.motion.worldVelocity.X, candidate.motion.worldVelocity.Z);

            // Already confirmed Full Swing or clearly exposed -> release immediately.
            if (state.wasFullSwing || expRatio >= cfg.shoulderPeekMaxExposure) {
                state.wasFullSwing = true;
                state.inPreAim = false;
                state.prevExposure = expRatio;
                state.prevHorizSpeed = horizSpeed;
                out.active = true;
                out.classification = PeekBehaviorClass::FullSwingRelease;
                return out;
            }

            // Low exposure (< 0.28) during initial emergence window (< 90ms).
            if (state.emergeStartedMs == 0 || nowMs < state.emergeStartedMs) {
                state.emergeStartedMs = nowMs;
                state.initialExposure = expRatio;
                state.prevExposure = expRatio;
                state.prevHorizSpeed = horizSpeed;
            }
            const float emergeElapsedMs = static_cast<float>(nowMs - state.emergeStartedMs);
            const bool risingExposure = (expRatio - state.initialExposure) >= 0.08f &&
                (expRatio > state.prevExposure + 0.01f);
            const bool steadyOutwardSwing = horizSpeed >= 3.5f &&
                (horizSpeed >= state.prevHorizSpeed - 0.35f) &&
                risingExposure;

            state.prevExposure = expRatio;
            state.prevHorizSpeed = horizSpeed;

            if (emergeElapsedMs < cfg.shoulderPeekMaxMs && !steadyOutwardSwing) {
                out.active = true;
                out.classification = PeekBehaviorClass::ShoulderPeekHold;
                out.suppressPull = true;
                out.suppressFire = true;
                if (state.hasLastParkPoint) {
                    out.adjustedParkPoint = state.lastParkPoint;
                    out.overrideParkPoint = true;
                }
                return out;
            }

            // Exceeded shoulder-peek window or confirmed steady swing -> release!
            state.wasFullSwing = true;
            state.inPreAim = false;
            out.active = true;
            out.classification = PeekBehaviorClass::FullSwingRelease;
            return out;
        }

        state.inPreAim = false;
        return out;
    }

private:
    struct ActorPeekState {
        bool used = false;
        uint64_t entityKey = 0;
        uint64_t actorGeneration = 0;
        uint64_t lastTouchedMs = 0;
        uint64_t emergeStartedMs = 0;
        float initialExposure = 0.0f;
        float prevExposure = 0.0f;
        float prevHorizSpeed = 0.0f;
        bool inPreAim = false;
        bool wasFullSwing = false;
        bool hasLastParkPoint = false;
        Vector3 lastParkPoint{};
    };

    ActorPeekState& FindOrAllocate(uint64_t entityKey,
                                   uint64_t actorGeneration,
                                   uint64_t nowMs) noexcept {
        for (auto& s : slots_) {
            if (s.used && s.entityKey == entityKey && s.actorGeneration == actorGeneration) {
                s.lastTouchedMs = nowMs;
                return s;
            }
        }
        size_t victim = 0;
        uint64_t oldest = UINT64_MAX;
        for (size_t i = 0; i < kActorCapacity; ++i) {
            if (!slots_[i].used) {
                victim = i;
                break;
            }
            if (slots_[i].lastTouchedMs < oldest) {
                oldest = slots_[i].lastTouchedMs;
                victim = i;
            }
        }
        slots_[victim] = ActorPeekState{};
        slots_[victim].used = true;
        slots_[victim].entityKey = entityKey;
        slots_[victim].actorGeneration = actorGeneration;
        slots_[victim].lastTouchedMs = nowMs;
        return slots_[victim];
    }

    std::array<ActorPeekState, kActorCapacity> slots_{};
};

}  // namespace OW::Tactical
