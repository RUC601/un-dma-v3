#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "Features/aim/tactical/TacticalPrng.hpp"
#include "Game/AimArchitecture.hpp"
#include "Game/EmbreeWorldScene.hpp"
#include "Game/GameData.hpp"
#include "Game/TrajectoryRayPlanner.hpp"
#include "Utils/Types.hpp"

namespace OW::Tactical {

struct AirbornePolicyConfig {
    bool enabled = true;
    float hitscanSingleHoldLandingProb = 0.80f;  // 75-85% pre-hold landing head height vs 15-25% apex flick
    float apexFlickWindowMs = 110.0f;            // Ready window near apex for ApexFlick branch
    float maxLandingHorizonSec = 1.60f;          // Cap horizontal projection on deep drops
    float maxGroundProbeMeters = 24.0f;          // Embree -Y ray length
};

enum class AirborneTacticalMode : uint8_t {
    None = 0,
    NormalTrackFallback,   // !isBallistic (Echo/Mercy/Juno/Pharah) or Genji before double jump
    PreHoldLanding,        // HitscanSingle majority branch: pre-aim predicted landing head height
    ApexFlick,             // HitscanSingle minority branch: hold until apex then flick
    TorsoTrack,            // HitscanAuto / Beam: prefer chest/neck stability over head bob
};

struct AirborneTacticalDecision {
    bool active = false;
    AirborneTacticalMode mode = AirborneTacticalMode::None;
    bool overrideAimPoint = false;
    Vector3 tacticalAimPoint{};
    bool deferFlickUntilReady = false;
    float predictedLandingTimeSec = 0.0f;
    float predictedApexTimeSec = 0.0f;
    float groundY = 0.0f;
    bool hasGroundHeight = false;
};

// Empirical-gravity (g0 = 17.50 m/s^2, v_term = 30.0 m/s) probabilistic airborne policy.
// Latches one strategy per jump episode per actor so HitscanSingle mixes landing pre-hold
// (75-85%) with apex flicks (15-25%), while respecting !isBallistic gliders and Genji's
// unconsumed double jump.
class AirborneTacticalPolicy {
public:
    static constexpr size_t kActorCapacity = 16;

    explicit AirborneTacticalPolicy(uint64_t seed = 0xA1B2C3D4E5F60718ULL) noexcept
        : prng_(seed) {}

    void Seed(uint64_t seed) noexcept { prng_.Seed(seed); }

    void Reset() noexcept {
        for (auto& s : slots_) s = JumpEpisodeState{};
    }

    AirborneTacticalDecision Evaluate(const TargetCandidate& candidate,
                                      uint64_t nowMs,
                                      const EmbreeWorld::CompiledScene* embreeScene,
                                      const AirbornePolicyConfig& cfg = {},
                                      const float* explicitGroundY = nullptr,
                                      const Vector3* cameraPos = nullptr) noexcept {
        AirborneTacticalDecision out{};
        if (!cfg.enabled || !candidate.valid || candidate.tier != VisibilityTier::Engageable) {
            return out;
        }

        const auto kind = candidate.motion.kind;
        const bool isAirborne =
            kind == EntityMotionState::Kind::AirborneRising ||
            kind == EntityMotionState::Kind::AirborneApex ||
            kind == EntityMotionState::Kind::AirborneFalling;

        JumpEpisodeState& ep = FindOrAllocate(candidate.entityKey, candidate.actorGeneration, nowMs);
        if (!isAirborne) {
            ep.inAirborneEpisode = false;
            ep.latchedMode = AirborneTacticalMode::None;
            return out;
        }

        out.active = true;

        // 1. Non-ballistic flight/gliding (Echo/Mercy/Juno/Pharah): fall back smoothly.
        if (!candidate.motion.isBallistic) {
            out.mode = AirborneTacticalMode::NormalTrackFallback;
            return out;
        }

        // 2. Genji double-jump guard: never lock single-shot landing point before double jump is consumed.
        const bool isGenji = candidate.entitySnapshot.HeroID == GameData::MakeHeroId(0x029);
        if (isGenji && !candidate.motion.doubleJumpConsumed) {
            out.mode = AirborneTacticalMode::NormalTrackFallback;
            return out;
        }

        const AimClass aimClass = candidate.weaponSpec
            ? candidate.weaponSpec->aimClass
            : AimClass::HitscanSingle;

        // 3. HitscanAuto / Beam: steady chest/neck tracking while target is airborne.
        if (aimClass == AimClass::HitscanAuto || aimClass == AimClass::Beam) {
            out.mode = AirborneTacticalMode::TorsoTrack;
            const Vector3& chest = candidate.entitySnapshot.chest_pos;
            const Vector3& neck = candidate.entitySnapshot.neck_pos;
            const bool chestValid = std::isfinite(chest.X) && (chest.X != 0.0f || chest.Y != 0.0f || chest.Z != 0.0f);
            const bool neckValid = std::isfinite(neck.X) && (neck.X != 0.0f || neck.Y != 0.0f || neck.Z != 0.0f);
            if (chestValid && neckValid) {
                out.tacticalAimPoint = (chest + neck) * 0.5f;
                out.overrideAimPoint = true;
            } else if (chestValid) {
                out.tacticalAimPoint = chest;
                out.overrideAimPoint = true;
            }
            return out;
        }

        // 4. Only HitscanSingle uses probabilistic Landing Pre-Hold vs Apex Flick mix.
        if (aimClass != AimClass::HitscanSingle) {
            out.mode = AirborneTacticalMode::NormalTrackFallback;
            return out;
        }

        // Latch one strategy per jump episode (or re-roll when Genji triggers double jump).
        const bool episodeReset = !ep.inAirborneEpisode ||
            (isGenji && candidate.motion.doubleJumpConsumed && !ep.doubleJumpWasConsumed);
        if (episodeReset) {
            ep.inAirborneEpisode = true;
            ep.doubleJumpWasConsumed = candidate.motion.doubleJumpConsumed;
            const float prob = std::clamp(cfg.hitscanSingleHoldLandingProb, 0.0f, 1.0f);
            ep.latchedMode = (prng_.NextUnitFloat() < prob)
                ? AirborneTacticalMode::PreHoldLanding
                : AirborneTacticalMode::ApexFlick;
        }

        out.mode = ep.latchedMode;

        const Vector3 rootPos = candidate.entitySnapshot.pos;
        const Vector3 vel = candidate.motion.worldVelocity;
        float tApex = 0.0f;
        float yApex = rootPos.Y;
        TrajectoryRay::PredictActorApex(rootPos.Y, vel.Y, tApex, yApex);
        out.predictedApexTimeSec = tApex;

        if (out.mode == AirborneTacticalMode::ApexFlick) {
            // Wait calmly while rising far below apex; release flick inside apex window or once falling.
            if (kind == EntityMotionState::Kind::AirborneRising &&
                (tApex * 1000.0f) > cfg.apexFlickWindowMs) {
                out.deferFlickUntilReady = true;
            }
            return out;
        }

        // PreHoldLanding: query Embree -Y ground height (or explicit test groundY) and compute
        // exact closed-form landing time t_land with quadratic drag (g0 = 17.5, v_term = 30.0).
        float groundY = rootPos.Y;
        bool hasGround = false;
        if (explicitGroundY != nullptr && std::isfinite(*explicitGroundY)) {
            groundY = *explicitGroundY;
            hasGround = true;
        } else if (embreeScene != nullptr && embreeScene->Valid() &&
                   candidate.visibilityCapabilities.staticWorldQuery) {
            const Vector3 rayStart(rootPos.X, rootPos.Y + 0.25f, rootPos.Z);
            const Vector3 rayEnd(rootPos.X, rootPos.Y - cfg.maxGroundProbeMeters, rootPos.Z);
            const auto hit = embreeScene->TraceSegment(rayStart, rayEnd);
            if (hit.valid && hit.hit && std::isfinite(hit.hitPosition.Y)) {
                groundY = hit.hitPosition.Y;
                hasGround = true;
            }
        }

        if (!hasGround) {
            out.mode = AirborneTacticalMode::NormalTrackFallback;
            return out;
        }

        out.groundY = groundY;
        out.hasGroundHeight = true;

        const float tLand = TrajectoryRay::PredictActorLandingTimeSec(
            rootPos.Y, vel.Y, groundY);
        out.predictedLandingTimeSec = tLand;

        const float clampedHorizT = std::clamp(tLand, 0.0f, cfg.maxLandingHorizonSec);
        Vector3 landRoot(
            rootPos.X + vel.X * clampedHorizT,
            groundY,
            rootPos.Z + vel.Z * clampedHorizT);

        // Clip horizontal landing projection against static walls if Embree scene is present.
        if (embreeScene != nullptr && embreeScene->Valid()) {
            auto clipHorizontalToWalls = [&](Vector3& pt) noexcept {
                const Vector3 horizStart(rootPos.X, rootPos.Y + 0.5f, rootPos.Z);
                const Vector3 horizEnd(pt.X, rootPos.Y + 0.5f, pt.Z);
                if ((horizEnd - horizStart).Size() > 0.1f) {
                    const auto wallHit = embreeScene->TraceSegment(horizStart, horizEnd);
                    if (wallHit.valid && wallHit.hit) {
                        const float frac = std::clamp(wallHit.fraction - 0.05f, 0.0f, 1.0f);
                        pt.X = rootPos.X + (pt.X - rootPos.X) * frac;
                        pt.Z = rootPos.Z + (pt.Z - rootPos.Z) * frac;
                    }
                }
            };
            clipHorizontalToWalls(landRoot);
            // Secondary -Y ground probe at the projected landing (X, Z) so ledge/high-ground
            // jumps resolve the true destination floor height (and re-project X/Z for drops).
            if (explicitGroundY == nullptr &&
                std::hypot(landRoot.X - rootPos.X, landRoot.Z - rootPos.Z) > 0.35f) {
                const Vector3 landProbeStart(landRoot.X, rootPos.Y + 0.35f, landRoot.Z);
                const Vector3 landProbeEnd(landRoot.X, rootPos.Y - cfg.maxGroundProbeMeters, landRoot.Z);
                const auto landFloorHit = embreeScene->TraceSegment(landProbeStart, landProbeEnd);
                if (!landFloorHit.valid || !landFloorHit.hit || !std::isfinite(landFloorHit.hitPosition.Y)) {
                    // Projected landing hangs over a pit/void with no floor -> do not hold thin air.
                    out.mode = AirborneTacticalMode::NormalTrackFallback;
                    return out;
                }
                const float newGroundY = landFloorHit.hitPosition.Y;
                const float heightDiff = std::fabs(newGroundY - groundY);
                groundY = newGroundY;
                landRoot.Y = groundY;
                out.groundY = groundY;
                const float newTLand = TrajectoryRay::PredictActorLandingTimeSec(
                    rootPos.Y, vel.Y, groundY);
                out.predictedLandingTimeSec = newTLand;
                if (heightDiff > 0.15f) {
                    const float newHorizT = std::clamp(newTLand, 0.0f, cfg.maxLandingHorizonSec);
                    landRoot.X = rootPos.X + vel.X * newHorizT;
                    landRoot.Z = rootPos.Z + vel.Z * newHorizT;
                    clipHorizontalToWalls(landRoot);
                }
            }
        }

        const float boneHeightAboveRoot = (std::max)(0.2f, candidate.rawAimPoint.Y - rootPos.Y);
        const Vector3 candidateLandAim(landRoot.X, groundY + boneHeightAboveRoot, landRoot.Z);

        // Never pre-hold a landing point that is hidden behind static map cover while the
        // target is visible in mid-air (e.g. enemy jumping above a parapet/bridge).
        if (embreeScene != nullptr && embreeScene->Valid() && cameraPos != nullptr &&
            std::isfinite(cameraPos->X) && std::isfinite(cameraPos->Y) && std::isfinite(cameraPos->Z) &&
            (*cameraPos - candidateLandAim).Size() > 0.25f) {
            if (embreeScene->IsSegmentOccluded(*cameraPos, candidateLandAim)) {
                out.mode = AirborneTacticalMode::NormalTrackFallback;
                return out;
            }
        }

        out.tacticalAimPoint = candidateLandAim;
        out.overrideAimPoint = true;
        return out;
    }

private:
    struct JumpEpisodeState {
        bool used = false;
        uint64_t entityKey = 0;
        uint64_t actorGeneration = 0;
        uint64_t lastTouchedMs = 0;
        bool inAirborneEpisode = false;
        bool doubleJumpWasConsumed = false;
        AirborneTacticalMode latchedMode = AirborneTacticalMode::None;
    };

    JumpEpisodeState& FindOrAllocate(uint64_t entityKey,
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
        slots_[victim] = JumpEpisodeState{};
        slots_[victim].used = true;
        slots_[victim].entityKey = entityKey;
        slots_[victim].actorGeneration = actorGeneration;
        slots_[victim].lastTouchedMs = nowMs;
        return slots_[victim];
    }

    FastPrng prng_{};
    std::array<JumpEpisodeState, kActorCapacity> slots_{};
};

}  // namespace OW::Tactical
