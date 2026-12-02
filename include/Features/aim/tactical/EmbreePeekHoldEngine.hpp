#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "Game/AimArchitecture.hpp"
#include "Game/EmbreeWorldScene.hpp"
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
        const float cfgLo = (std::isfinite(cfg.dynamicParkMarginMinM) && cfg.dynamicParkMarginMinM >= 0.0f)
            ? cfg.dynamicParkMarginMinM : 0.0f;
        const float cfgHi = (std::isfinite(cfg.dynamicParkMarginMaxM) && cfg.dynamicParkMarginMaxM >= cfgLo)
            ? cfg.dynamicParkMarginMaxM : cfgLo;
        const float hi = (std::isfinite(doorwayMaxMeters) && doorwayMaxMeters >= 0.0f)
            ? (std::min)(cfgHi, doorwayMaxMeters)
            : cfgHi;
        const float lo = (std::min)(cfgLo, hi);
        return std::clamp(rawOffset, lo, hi);
    }

    EmbreePeekHoldDecision Evaluate(const TargetCandidate& candidate,
                                    uint64_t nowMs,
                                    bool localWeaponSupportsCharge,
                                    float doorwayMaxMeters = 0.85f,
                                    const EmbreePeekHoldConfig& cfg = {},
                                    const EmbreeWorld::CompiledScene* embreeScene = nullptr,
                                    const Vector3* cameraPos = nullptr) noexcept {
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
        // If this actor was unobserved for > 500ms (e.g. rotated to a new angle without entering
        // PreAim), clear the old FullSwing latch so future shoulder peeks are still suppressed.
        if (state.prevTouchedMs != 0 && nowMs > state.prevTouchedMs &&
            (nowMs - state.prevTouchedMs) > 500ULL) {
            state.wasFullSwing = false;
            state.emergeStartedMs = 0;
            state.inPreAim = false;
            state.hasLastParkPoint = false;
        }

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
                    const float baseOffset = (std::max)(0.0f, candidate.peekDistanceMeters);
                    float effectiveDoorwayMax = doorwayMaxMeters;
                    if (embreeScene != nullptr && embreeScene->Valid()) {
                        // Measure actual corridor/doorway width outward from the exact corner
                        // along peekDir (matching proposedPark's origin) so narrow doorways
                        // neither under-measure by bodyMargin nor punch into the opposite wall.
                        const float probeDist = (std::max)(doorwayMaxMeters, cfg.dynamicParkMarginMaxM) + 0.25f;
                        Vector3 probeStart = (std::isfinite(baseOffset) && baseOffset < 20.0f)
                            ? (candidate.rawAimPoint + peekDir * (baseOffset + 0.02f))
                            : candidate.aimPoint;
                        probeStart.Y = candidate.aimPoint.Y;
                        const Vector3 probeEnd = probeStart + peekDir * probeDist;
                        const auto oppHit = embreeScene->TraceSegment(probeStart, probeEnd);
                        if (oppHit.valid && oppHit.hit) {
                            const float freeSpan = (std::max)(0.0f, oppHit.fraction * probeDist - 0.15f);
                            effectiveDoorwayMax = (std::min)(effectiveDoorwayMax, freeSpan);
                        }
                    }
                    const float desiredOffset = ComputeDynamicParkOffset(
                        approachSpeed, effectiveDoorwayMax, cfg);
                    out.computedParkOffsetMeters = desiredOffset;
                    if (std::isfinite(baseOffset) && baseOffset < 20.0f) {
                        Vector3 proposedPark = candidate.rawAimPoint +
                            peekDir * (baseOffset + desiredOffset);
                        proposedPark.Y = candidate.aimPoint.Y;
                        const bool occludedFromCamera = (embreeScene != nullptr && embreeScene->Valid() &&
                            cameraPos != nullptr && (*cameraPos - proposedPark).Size() > 0.25f &&
                            embreeScene->IsSegmentOccluded(*cameraPos, proposedPark));
                        if (!occludedFromCamera) {
                            out.adjustedParkPoint = proposedPark;
                            out.overrideParkPoint = true;
                            state.lastParkPoint = out.adjustedParkPoint;
                            state.hasLastParkPoint = true;
                        }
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
        uint64_t prevTouchedMs = 0;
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
                s.prevTouchedMs = s.lastTouchedMs;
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
