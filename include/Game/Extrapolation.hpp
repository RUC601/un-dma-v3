#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "Game/AimArchitecture.hpp"
#include "Game/TargetPipeline.hpp"
#include "Game/TrajectoryRayPlanner.hpp"
#include "Utils/Types.hpp"

namespace OW::Extrapolation {

enum class Mode : int {
    Off = 0,
    SampleAgeOnly = 1,
    AdaptiveKinematic = 2,
    BallisticOnly = 3,
};

inline constexpr int kModeCount = 4;

inline constexpr Mode ClampMode(int value) noexcept {
    return static_cast<Mode>(std::clamp(value, 0, kModeCount - 1));
}

inline constexpr const char* ModeName(Mode mode) noexcept {
    switch (mode) {
    case Mode::Off:               return "off";
    case Mode::SampleAgeOnly:     return "sample_age_only";
    case Mode::AdaptiveKinematic: return "adaptive_kinematic";
    case Mode::BallisticOnly:     return "ballistic_only";
    default:                      return "off";
    }
}

enum class Regime : uint8_t {
    Off = 0,
    Stationary,
    SteadyLinear,
    Accelerating,
    AirborneBallistic,
    ReversalDamped,
    StrafeDamped,
    WallPushSuppressed,
    TeleportReset,
    YieldedToTactical,
};

inline constexpr const char* RegimeName(Regime regime) noexcept {
    switch (regime) {
    case Regime::Off:                return "off";
    case Regime::Stationary:         return "stationary";
    case Regime::SteadyLinear:       return "steady_linear";
    case Regime::Accelerating:       return "accelerating";
    case Regime::AirborneBallistic:  return "airborne_ballistic";
    case Regime::ReversalDamped:     return "reversal_damped";
    case Regime::StrafeDamped:       return "strafe_damped";
    case Regime::WallPushSuppressed: return "wall_push_suppressed";
    case Regime::TeleportReset:      return "teleport_reset";
    case Regime::YieldedToTactical:  return "yielded_to_tactical";
    default:                         return "off";
    }
}

enum class WeaponHorizonKind : uint8_t {
    // Hitscan / Beam / Shotgun: compensates local sample age + local external pipeline latency
    // (DMA + processing + output transport). NEVER adds network RTT or IND.
    HitscanOrBeam = 0,
    // Projectile with ResolveLeadPrediction active: compensates ONLY observation freshness
    // (excludes outputInputDelayMs & aim settle time already accounted for by BuildLeadTiming).
    ProjectilePreFire = 1,
};

struct Config {
    bool enabled = true;
    Mode mode = Mode::AdaptiveKinematic;
    // Local external pipeline latency budget (DMA + processing + output transport), ms.
    // Strictly local; NEVER network RTT/IND.
    float pipelineLatencyMs = 8.0f;
    // Hard cap on total hitscan extrapolation horizon (sampleAge + pipelineLatency), ms.
    float maxHorizonMs = 45.0f;
    // Hard spatial safety clamp on extrapolated displacement, meters.
    float maxDisplacementMeters = 0.65f;
    // Damped horizontal acceleration weight [0, 1] (auto-zeroed on reversal/strafe-spam/airborne).
    float accelWeight = 0.35f;
    // Cubic recovery window after detected horizontal reversal or sudden stop, ms.
    float reversalDampMs = 110.0f;
    // Horizontal+vertical speed below which displacement is clamped to exact zero, m/s.
    float stationaryDeadbandMps = 0.30f;
    // Use empirical OW2 actor gravity (g0=17.5 m/s^2, v_term=30.0 m/s) for ballistic airborne targets.
    bool useBallisticGravity = true;
    // Clip extrapolated displacement against static Embree world geometry when available.
    bool useEmbreeWorldClip = true;
    // Synchronize tick-boundary deduplication & subtick age with read-only game SimulationClock.
    bool useSimClockSync = true;
    // Unify triggerbot hit-window & aim-point extrapolation (supersedes TriggerSampleAgeDisplacement).
    bool applyToTriggerbot = true;
    // Render raw-to-extrapolated lead marker on the ESP overlay for live verification.
    bool visualDebugOverlay = false;

    constexpr bool operator==(const Config&) const noexcept = default;
};

inline Config NormalizeConfig(Config cfg) noexcept {
    auto clampF = [](float v, float def, float lo, float hi) noexcept {
        return std::clamp(std::isfinite(v) ? v : def, lo, hi);
    };
    cfg.mode = ClampMode(static_cast<int>(cfg.mode));
    cfg.pipelineLatencyMs = clampF(cfg.pipelineLatencyMs, 8.0f, 0.0f, 35.0f);
    cfg.maxHorizonMs = clampF(cfg.maxHorizonMs, 45.0f, 0.0f, 80.0f);
    cfg.maxDisplacementMeters = clampF(cfg.maxDisplacementMeters, 0.65f, 0.05f, 1.50f);
    cfg.accelWeight = clampF(cfg.accelWeight, 0.35f, 0.0f, 1.0f);
    cfg.reversalDampMs = clampF(cfg.reversalDampMs, 110.0f, 20.0f, 250.0f);
    cfg.stationaryDeadbandMps = clampF(cfg.stationaryDeadbandMps, 0.30f, 0.0f, 2.0f);
    return cfg;
}

struct WorldClipHit {
    bool hit = false;
    float fraction = 1.0f;
    Vector3 hitPosition{};
    Vector3 hitNormal{};
};

using WorldClipFn = WorldClipHit (*)(const Vector3& start, const Vector3& end, const void* ctx) noexcept;

struct Input {
    uint64_t actorKey = 0;
    uint64_t actorGeneration = 0;
    uint64_t bodyAuthorityRevision = 0;
    uint64_t nowUs = 0;
    uint64_t sampleTimeUs = 0;
    uint64_t positionChangedTimeUs = 0;
    uint32_t simTick = 0;
    uint32_t simSubtickUs = 0;
    bool simClockValid = false;

    Vector3 rootPos{};
    Vector3 aimBonePos{};
    Vector3 reportedVelocity{};
    EntityMotionState motionState{};

    WeaponHorizonKind horizonKind = WeaponHorizonKind::HitscanOrBeam;
    bool allowWorldClip = true;
    // When true (e.g. VisibilityTier::PreAim parked wall-edge or Airborne PreHoldLanding),
    // kinematic engine still observes state but yields zero displacement.
    bool yieldToStaticTacticalPoint = false;
};

struct Result {
    bool active = false;
    Regime regime = Regime::Off;
    Vector3 displacement{};
    Vector3 extrapolatedPoint{};
    Vector3 filteredVelocity{};
    Vector3 horizontalAccel{};
    float sampleAgeMs = 0.0f;
    float pipelineLeadMs = 0.0f;
    float appliedHorizonMs = 0.0f;
    float confidence = 0.0f;
    float reversalScale = 1.0f;
    bool usedSimClock = false;
    bool clippedByWorld = false;
    bool reversalDetected = false;
    uint8_t recentReversalCount = 0;
};

struct OnlineValidationStats {
    uint64_t evalCount = 0;
    uint64_t reversalDampCount = 0;
    uint64_t strafeDampCount = 0;
    uint64_t teleportResetCount = 0;
    uint64_t worldClipCount = 0;
    uint64_t airborneBallisticCount = 0;
    uint64_t wallPushSuppressedCount = 0;
    uint64_t validationSamples = 0;
    float rawMaeMeters = 0.0f;
    float extrapMaeMeters = 0.0f;
};

// Deconfliction helper for HitboxMotionAssist: when extrapolation is active,
// attenuate in-hitbox follow gain and suppress suddenBoost so HitboxMotionAssist
// never double-leads the already-extrapolated hitbox or fights reversal damping.
struct DeconflictedHitboxAssistScale {
    float motionGainScale = 1.0f;
    float suddenBoostScale = 1.0f;
};

inline DeconflictedHitboxAssistScale ComputeDeconflictedHitboxAssistScale(
    bool extrapolationActive,
    float extrapolationConfidence,
    bool reversalActive) noexcept {
    if (!extrapolationActive)
        return {};
    const float conf = std::clamp(std::isfinite(extrapolationConfidence) ? extrapolationConfidence : 0.0f, 0.0f, 1.0f);
    DeconflictedHitboxAssistScale out{};
    // Attenuate follow gain smoothly as extrapolation confidence rises (down to 15% residual).
    out.motionGainScale = std::clamp(1.0f - 0.85f * conf, 0.15f, 1.0f);
    // Suppress suddenBoost during active extrapolation (and completely during reversals).
    out.suddenBoostScale = reversalActive ? 0.0f : std::clamp(1.0f - 0.75f * conf, 0.25f, 1.0f);
    return out;
}

inline bool IsFiniteVec(const Vector3& v) noexcept {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}

inline bool IsZeroVec(const Vector3& v) noexcept {
    return v.X == 0.0f && v.Y == 0.0f && v.Z == 0.0f;
}

// Pure, lock-free static world collision clipping (walls + floor) for an extrapolated
// displacement vector. Returns true if the displacement was clipped by wall or floor.
inline bool ApplyWorldClip(const Vector3& rootPos,
                           const Vector3& aimBonePos,
                           Vector3& inOutDisp,
                           WorldClipFn worldClipFn,
                           const void* worldClipCtx) noexcept {
    if (worldClipFn == nullptr)
        return false;
    const float dispLen = inOutDisp.Size();
    if (!std::isfinite(dispLen) || dispLen <= 0.04f)
        return false;

    bool clipped = false;
    const Vector3 traceStart = aimBonePos;
    const Vector3 traceEnd = aimBonePos + inOutDisp;
    const WorldClipHit wallHit = worldClipFn(traceStart, traceEnd, worldClipCtx);
    if (wallHit.hit && std::isfinite(wallHit.fraction) &&
        wallHit.fraction >= 0.0f && wallHit.fraction < 1.0f) {
        const float safeFrac = std::clamp(wallHit.fraction - 0.06f, 0.0f, 1.0f);
        Vector3 nextDisp = inOutDisp * safeFrac;
        // Tangent wall-slide projection for remaining displacement if normal is valid.
        const float nLen = wallHit.hitNormal.Size();
        if (IsFiniteVec(wallHit.hitNormal) && nLen > 0.5f && nLen < 1.5f) {
            const Vector3 n = wallHit.hitNormal / nLen;
            const Vector3 rem = inOutDisp * (1.0f - safeFrac);
            const float intoWall = rem.X * n.X + rem.Y * n.Y + rem.Z * n.Z;
            if (intoWall < 0.0f) {
                const Vector3 tangent = rem - n * intoWall;
                nextDisp += tangent * 0.45f;
            }
        }
        inOutDisp = nextDisp;
        clipped = true;
    }

    // Floor clamp when moving downward so airborne targets never sink underground.
    if (inOutDisp.Y < -0.02f) {
        const Vector3 floorStart(rootPos.X + inOutDisp.X, rootPos.Y + 0.25f, rootPos.Z + inOutDisp.Z);
        const Vector3 floorEnd(rootPos.X + inOutDisp.X, rootPos.Y + inOutDisp.Y - 0.05f, rootPos.Z + inOutDisp.Z);
        const WorldClipHit floorHit = worldClipFn(floorStart, floorEnd, worldClipCtx);
        if (floorHit.hit && std::isfinite(floorHit.hitPosition.Y)) {
            const float minDy = floorHit.hitPosition.Y - rootPos.Y;
            if (inOutDisp.Y < minDy) {
                inOutDisp.Y = (std::min)(0.0f, minDy);
                clipped = true;
            }
        }
    }
    return clipped;
}

// Pure, deterministic, zero-heap-allocation kinematic extrapolation engine.
// Safe for 300 Hz production execution and offline unit/replay testing.
class KinematicEngine {
public:
    static constexpr size_t kActorCapacity = 32;
    static constexpr size_t kReversalRingCapacity = 6;
    static constexpr size_t kValidationRingCapacity = 8;

    static constexpr float kMinPosAdvanceMeters = 0.0005f;     // 0.5 mm (replaces 30 mm sawtooth)
    static constexpr float kMinVelAdvanceMps = 0.02f;
    static constexpr float kMaxPlausibleSpeedMps = 85.0f;
    static constexpr float kTeleportResidualMeters = 1.80f;
    static constexpr float kMaxHorizAccelMps2 = 22.0f;
    static constexpr float kAccelDeadbandMps2 = 1.2f;
    static constexpr float kVelocityTauSec = 0.018f;
    static constexpr float kAccelTauSec = 0.050f;
    static constexpr uint64_t kStaleResetUs = 250'000ull;      // 250 ms
    static constexpr uint64_t kReversalWindowUs = 450'000ull;  // 450 ms AD-spam window
    static constexpr float kMaxSampleAgeMs = 32.0f;
    static constexpr float kSampleAgeFadeEndMs = 64.0f;

    void Reset() noexcept {
        for (auto& slot : actors_)
            slot = ActorSlot{};
        stats_ = OnlineValidationStats{};
    }

    void ClearActor(uint64_t actorKey, uint64_t actorGeneration = 0) noexcept {
        for (auto& slot : actors_) {
            if (slot.used && slot.actorKey == actorKey &&
                (actorGeneration == 0 || slot.actorGeneration == actorGeneration)) {
                slot = ActorSlot{};
            }
        }
    }

    OnlineValidationStats Stats() const noexcept { return stats_; }

    void ResetValidationStats() noexcept { stats_ = OnlineValidationStats{}; }

    void RecordWorldClipEvent() noexcept { ++stats_.worldClipCount; }

    Result Evaluate(const Input& in,
                    const Config& rawCfg,
                    WorldClipFn worldClipFn = nullptr,
                    const void* worldClipCtx = nullptr) noexcept {
        Result out{};
        out.extrapolatedPoint = in.aimBonePos;

        const Config cfg = NormalizeConfig(rawCfg);
        if (!cfg.enabled || cfg.mode == Mode::Off) {
            out.regime = Regime::Off;
            return out;
        }
        if (in.actorKey == 0 || !IsFiniteVec(in.aimBonePos) || !IsFiniteVec(in.rootPos) ||
            (IsZeroVec(in.aimBonePos) && IsZeroVec(in.rootPos))) {
            out.regime = Regime::Off;
            return out;
        }
        if (in.motionState.kind == EntityMotionState::Kind::TeleportOrInvalid) {
            ClearActor(in.actorKey, in.actorGeneration);
            ++stats_.teleportResetCount;
            out.regime = Regime::TeleportReset;
            return out;
        }

        ++stats_.evalCount;
        const uint64_t nowUs = in.nowUs != 0 ? in.nowUs : in.sampleTimeUs;
        const uint64_t obsSampleUs = in.sampleTimeUs != 0 ? in.sampleTimeUs : nowUs;
        const bool useSimClock = cfg.useSimClockSync && in.simClockValid && in.simTick != 0;

        ActorSlot& slot = FindOrAllocate(in.actorKey, in.actorGeneration, nowUs);

        // Check lifetime / revision / clock discontinuities.
        const bool revisionChanged =
            slot.initialized &&
            in.bodyAuthorityRevision != 0 &&
            slot.bodyAuthorityRevision != 0 &&
            slot.bodyAuthorityRevision != in.bodyAuthorityRevision;
        const bool staleGap =
            slot.initialized &&
            (obsSampleUs < slot.lastSampleUs ||
             (obsSampleUs - slot.lastSampleUs) > kStaleResetUs);

        const Vector3 safeReportedVel = IsFiniteVec(in.reportedVelocity) &&
                in.reportedVelocity.Size() <= kMaxPlausibleSpeedMps
            ? in.reportedVelocity
            : Vector3{};

        if (!slot.initialized || revisionChanged || staleGap) {
            InitSlot(slot, in, obsSampleUs, safeReportedVel, useSimClock);
            if (revisionChanged) {
                slot.warmupTicksRemaining = 2;
                ++stats_.teleportResetCount;
                out.regime = Regime::TeleportReset;
                out.filteredVelocity = safeReportedVel;
                return out;
            }
        } else {
            // Tick-boundary deduplication: only advance position/world-delta state when a
            // real game tick or spatial displacement (or >=40ms heartbeat) has occurred.
            // Mid-tick reported-velocity jitter alone must NEVER reset lastStateAdvanceUs
            // or synthesize a fake zero worldDeltaVel (which would collapse sampleAgeMs and
            // cause a 4x worldDeltaVel spike on the next tick).
            const float posDelta = (in.rootPos - slot.lastObsPos).Size();
            const float velDelta = (safeReportedVel - slot.lastObsVel).Size();
            const bool simTickAdvanced = useSimClock && (in.simTick != slot.lastSimTick);
            const bool spatialAdvanced = posDelta > kMinPosAdvanceMeters;
            const bool velAdvanced = velDelta > kMinVelAdvanceMps;
            const uint64_t sinceAdvanceUs = obsSampleUs > slot.lastStateAdvanceUs
                ? (obsSampleUs - slot.lastStateAdvanceUs)
                : 0ull;
            const bool heartbeatAdvance = sinceAdvanceUs >= 40'000ull;

            if (simTickAdvanced || spatialAdvanced || heartbeatAdvance) {
                const float dtSec = static_cast<float>(sinceAdvanceUs) * 1e-6f;
                const bool validDt = dtSec >= 0.002f && dtSec <= 0.120f;

                // Evaluate online self-validation against prior predictions before overwriting state.
                if (spatialAdvanced || simTickAdvanced) {
                    EvaluateOnlineValidation(slot, slot.lastStateAdvanceUs, slot.lastObsPos, obsSampleUs, in.rootPos);
                }

                // Catch sub-4ms teleports/blinks/respawns before dt gating skips worldDeltaVel,
                // and also catch 120ms..250ms stall-gap teleports between validDt and kStaleResetUs.
                if (!std::isfinite(posDelta) ||
                    (dtSec < 0.004f && posDelta > kTeleportResidualMeters) ||
                    (dtSec > 0.120f && posDelta > kMaxPlausibleSpeedMps * dtSec)) {
                    InitSlot(slot, in, obsSampleUs, safeReportedVel, useSimClock);
                    slot.warmupTicksRemaining = 2;
                    ++stats_.teleportResetCount;
                    out.regime = Regime::TeleportReset;
                    out.filteredVelocity = safeReportedVel;
                    return out;
                }

                // Compute tick-to-tick world velocity when dt is meaningful.
                Vector3 worldDeltaVel{};
                bool hasWorldDelta = false;
                if (validDt && dtSec >= 0.004f) {
                    worldDeltaVel = (in.rootPos - slot.lastObsPos) / dtSec;
                    const float worldSpeed = worldDeltaVel.Size();
                    // Teleport / blink / knockback discontinuity detection.
                    const Vector3 expectedPos = slot.lastObsPos + slot.filteredVelocity * dtSec;
                    const float residualJump = (in.rootPos - expectedPos).Size();
                    const bool teleported =
                        !std::isfinite(worldSpeed) ||
                        worldSpeed > kMaxPlausibleSpeedMps ||
                        (dtSec <= 0.080f && residualJump > kTeleportResidualMeters &&
                         posDelta > 1.25f);
                    if (teleported) {
                        InitSlot(slot, in, obsSampleUs, safeReportedVel, useSimClock);
                        slot.warmupTicksRemaining = 2;
                        ++stats_.teleportResetCount;
                        out.regime = Regime::TeleportReset;
                        out.filteredVelocity = safeReportedVel;
                        return out;
                    }
                    hasWorldDelta = std::isfinite(worldSpeed);
                }

                // Wall-push detection: reported horizontal velocity is sustained in the SAME
                // direction (not reversing!), yet world displacement across >= 12ms is near zero.
                // Never misclassify a single-tick reversal turnaround as a wall-push!
                const float repHorizSpeed = std::hypot(safeReportedVel.X, safeReportedVel.Z);
                const float prevHorizSpeed = std::hypot(slot.filteredVelocity.X, slot.filteredVelocity.Z);
                const float repPrevCos = (repHorizSpeed >= 1.0f && prevHorizSpeed >= 1.0f)
                    ? ((safeReportedVel.X * slot.filteredVelocity.X + safeReportedVel.Z * slot.filteredVelocity.Z) /
                       (repHorizSpeed * prevHorizSpeed))
                    : 1.0f;
                const float worldHorizSpeed = hasWorldDelta
                    ? std::hypot(worldDeltaVel.X, worldDeltaVel.Z)
                    : repHorizSpeed;
                const bool wallPushCandidate =
                    hasWorldDelta &&
                    dtSec >= 0.012f &&
                    repHorizSpeed >= 1.5f &&
                    repPrevCos > 0.50f &&
                    worldHorizSpeed <= repHorizSpeed * 0.22f &&
                    posDelta < 0.02f;
                if (wallPushCandidate) {
                    if (slot.wallPushStreak < 8u) ++slot.wallPushStreak;
                } else {
                    slot.wallPushStreak = 0u;
                }
                // Confirm wall-push on >= 2 blocked ticks (or a single long blocked interval >= 28ms).
                const bool wallPushing = wallPushCandidate &&
                    (slot.wallPushStreak >= 2u || dtSec >= 0.028f);
                slot.wallPushSuppressed = wallPushing;

                // Fuse world-delta velocity and game-reported velocity.
                Vector3 fusedVel = safeReportedVel;
                float velConfidence = 0.72f;
                if (wallPushing) {
                    fusedVel = Vector3(worldDeltaVel.X, safeReportedVel.Y, worldDeltaVel.Z);
                    velConfidence = 0.25f;
                } else if (hasWorldDelta) {
                    const float diff = (worldDeltaVel - safeReportedVel).Size();
                    const float agreeMargin = (std::max)(2.0f, repHorizSpeed * 0.55f);
                    if (repHorizSpeed < 0.15f && worldHorizSpeed < 0.25f) {
                        fusedVel = worldDeltaVel * 0.5f + safeReportedVel * 0.5f;
                        velConfidence = 0.90f;
                    } else if (diff <= agreeMargin) {
                        fusedVel = worldDeltaVel * 0.60f + safeReportedVel * 0.40f;
                        velConfidence = 0.95f;
                    } else if (repHorizSpeed >= 0.5f) {
                        // Prefer reported velocity when single-tick quantization diverges,
                        // with reduced confidence.
                        fusedVel = safeReportedVel * 0.75f + worldDeltaVel * 0.25f;
                        velConfidence = 0.68f;
                    } else {
                        fusedVel = worldDeltaVel;
                        velConfidence = 0.60f;
                    }
                }

                // Detect horizontal reversal or sudden stop before updating filtered velocity.
                const bool reversal = TargetPipeline::DetectTargetVelocityReversal(
                    slot.filteredVelocity, fusedVel, 1.4f);
                bool sharpAngleFlip = false;
                {
                    const float prevH = std::hypot(slot.filteredVelocity.X, slot.filteredVelocity.Z);
                    const float currH = std::hypot(fusedVel.X, fusedVel.Z);
                    if (prevH >= 1.4f && currH >= 0.8f) {
                        const float cosTheta =
                            (slot.filteredVelocity.X * fusedVel.X + slot.filteredVelocity.Z * fusedVel.Z) /
                            (prevH * currH);
                        sharpAngleFlip = cosTheta < -0.25f;
                    }
                }

                if (reversal || sharpAngleFlip) {
                    slot.horizAccel = {};
                    slot.reversalLatchUs = obsSampleUs;
                    slot.reversalActive = true;
                    PushReversalTimestamp(slot, obsSampleUs);
                }

                // Exponential velocity filter & damped horizontal acceleration estimate.
                if (validDt) {
                    const float alphaV = 1.0f - std::exp(-dtSec / kVelocityTauSec);
                    const Vector3 prevFiltered = slot.filteredVelocity;
                    slot.filteredVelocity = (reversal || sharpAngleFlip)
                        ? fusedVel // Snap velocity immediately on reversal so we don't lag in the old direction
                        : (prevFiltered + (fusedVel - prevFiltered) * alphaV);

                    if (!reversal && !sharpAngleFlip && !wallPushing) {
                        const Vector3 rawAccel(
                            (slot.filteredVelocity.X - prevFiltered.X) / dtSec,
                            0.0f,
                            (slot.filteredVelocity.Z - prevFiltered.Z) / dtSec);
                        const float accMag = std::hypot(rawAccel.X, rawAccel.Z);
                        Vector3 clampedAccel = rawAccel;
                        if (accMag > kMaxHorizAccelMps2 && accMag > 1e-5f) {
                            const float scale = kMaxHorizAccelMps2 / accMag;
                            clampedAccel.X *= scale;
                            clampedAccel.Z *= scale;
                        }
                        const float alphaA = 1.0f - std::exp(-dtSec / kAccelTauSec);
                        slot.horizAccel.X += (clampedAccel.X - slot.horizAccel.X) * alphaA;
                        slot.horizAccel.Y = 0.0f;
                        slot.horizAccel.Z += (clampedAccel.Z - slot.horizAccel.Z) * alphaA;
                    } else {
                        slot.horizAccel = {};
                    }
                } else {
                    slot.filteredVelocity = fusedVel;
                }

                slot.velocityConfidence = velConfidence;
                slot.lastObsPos = in.rootPos;
                slot.lastObsVel = safeReportedVel;
                slot.lastStateAdvanceUs = obsSampleUs;
                if (useSimClock) {
                    slot.lastSimTick = in.simTick;
                    slot.lastSimSubtickUs = in.simSubtickUs;
                }
                if (slot.warmupTicksRemaining > 0 && (simTickAdvanced || spatialAdvanced))
                    --slot.warmupTicksRemaining;
            } else if (velAdvanced) {
                // Mid-tick velocity-only update: catch immediate sharp reversals/stops from
                // reported velocity without touching lastObsPos / lastStateAdvanceUs.
                const bool midReversal = TargetPipeline::DetectTargetVelocityReversal(
                    slot.filteredVelocity, safeReportedVel, 1.4f);
                bool midAngleFlip = false;
                {
                    const float prevH = std::hypot(slot.filteredVelocity.X, slot.filteredVelocity.Z);
                    const float currH = std::hypot(safeReportedVel.X, safeReportedVel.Z);
                    if (prevH >= 1.4f && currH >= 0.8f) {
                        const float cosTheta =
                            (slot.filteredVelocity.X * safeReportedVel.X +
                             slot.filteredVelocity.Z * safeReportedVel.Z) /
                            (prevH * currH);
                        midAngleFlip = cosTheta < -0.25f;
                    }
                }
                if (midReversal || midAngleFlip) {
                    slot.horizAccel = {};
                    slot.filteredVelocity = safeReportedVel;
                    slot.reversalLatchUs = obsSampleUs;
                    slot.reversalActive = true;
                    PushReversalTimestamp(slot, obsSampleUs);
                }
                slot.lastObsVel = safeReportedVel;
            }
            slot.lastSampleUs = obsSampleUs;
            slot.bodyAuthorityRevision = in.bodyAuthorityRevision;
        }

        out.filteredVelocity = slot.filteredVelocity;
        out.horizontalAccel = slot.horizAccel;
        out.usedSimClock = useSimClock;

        // If caller explicitly yielded to a static tactical anchor (PreAim wall corner or
        // Airborne PreHoldLanding ground point), preserve updated filter state and return zero shift.
        if (in.yieldToStaticTacticalPoint) {
            out.regime = Regime::YieldedToTactical;
            out.active = false;
            return out;
        }

        if (slot.warmupTicksRemaining > 0) {
            out.regime = Regime::TeleportReset;
            out.active = false;
            return out;
        }

        if (slot.wallPushSuppressed) {
            ++stats_.wallPushSuppressedCount;
            out.regime = Regime::WallPushSuppressed;
            out.confidence = slot.velocityConfidence;
            out.active = true;
            return out;
        }

        // Compute true observation sample age (us -> ms) with staleness fade-out.
        uint64_t anchorUs = slot.lastStateAdvanceUs;
        if (in.positionChangedTimeUs != 0 && in.positionChangedTimeUs > anchorUs &&
            in.positionChangedTimeUs <= nowUs) {
            anchorUs = in.positionChangedTimeUs;
        }
        float rawAgeMs = (nowUs > anchorUs)
            ? (static_cast<float>(nowUs - anchorUs) * 1e-3f)
            : 0.0f;
        // When SimClock is live and we just observed a tick boundary, blend in subtick phase
        // conservatively (never exceeding max sample age).
        if (useSimClock && in.simSubtickUs > 0u && in.simSubtickUs <= 20000u && rawAgeMs < 16.0f) {
            const float subtickAgeMs = static_cast<float>(in.simSubtickUs) * 1e-3f;
            rawAgeMs = (std::max)(rawAgeMs, (std::min)(subtickAgeMs * 0.5f, 8.0f));
        }
        float effectiveSampleAgeMs = 0.0f;
        if (rawAgeMs > 0.0f && rawAgeMs < kSampleAgeFadeEndMs) {
            if (rawAgeMs <= kMaxSampleAgeMs) {
                effectiveSampleAgeMs = rawAgeMs;
            } else {
                const float fade = (kSampleAgeFadeEndMs - rawAgeMs) / (kSampleAgeFadeEndMs - kMaxSampleAgeMs);
                effectiveSampleAgeMs = kMaxSampleAgeMs * std::clamp(fade, 0.0f, 1.0f);
            }
        }
        out.sampleAgeMs = effectiveSampleAgeMs;

        const Vector3 vel = slot.filteredVelocity;
        const float horizSpeed = std::hypot(vel.X, vel.Z);
        const float totalSpeed = vel.Size();
        const bool isAirborne =
            in.motionState.kind == EntityMotionState::Kind::AirborneRising ||
            in.motionState.kind == EntityMotionState::Kind::AirborneApex ||
            in.motionState.kind == EntityMotionState::Kind::AirborneFalling;
        const bool isBallisticAirborne = cfg.useBallisticGravity && isAirborne && in.motionState.isBallistic;

        // BallisticOnly mode strictly extrapolates ballistic airborne targets;
        // grounded and gliding targets stay untouched (while keeping filter state warm).
        if (cfg.mode == Mode::BallisticOnly && !isBallisticAirborne) {
            out.regime = Regime::Off;
            out.active = false;
            return out;
        }

        // Stationary deadband: output exact zero so standing targets stay rock-steady.
        if (totalSpeed < cfg.stationaryDeadbandMps && !isBallisticAirborne) {
            out.regime = Regime::Stationary;
            out.confidence = slot.velocityConfidence;
            out.active = true;
            return out;
        }

        // Compute non-overlapping time horizon based on weapon class and mode.
        float pipelineMs = 0.0f;
        float horizonCapMs = cfg.maxHorizonMs;
        if (in.horizonKind == WeaponHorizonKind::ProjectilePreFire) {
            // Projectile path: BuildLeadTiming already adds outputInputDelayMs + settleMs.
            // Compensate only observation freshness + minimal DMA/frame capture margin.
            pipelineMs = (cfg.mode == Mode::SampleAgeOnly)
                ? 0.0f
                : (std::min)(cfg.pipelineLatencyMs * 0.35f, 4.0f);
            horizonCapMs = (std::min)(cfg.maxHorizonMs, 20.0f);
        } else {
            switch (cfg.mode) {
            case Mode::SampleAgeOnly:
                pipelineMs = 0.0f;
                horizonCapMs = (std::min)(cfg.maxHorizonMs, kMaxSampleAgeMs);
                break;
            case Mode::BallisticOnly:
                pipelineMs = cfg.pipelineLatencyMs;
                horizonCapMs = cfg.maxHorizonMs;
                break;
            case Mode::AdaptiveKinematic:
            default:
                pipelineMs = cfg.pipelineLatencyMs;
                horizonCapMs = cfg.maxHorizonMs;
                break;
            }
        }

        const float baseHorizonMs = std::clamp(effectiveSampleAgeMs + pipelineMs, 0.0f, horizonCapMs);
        out.pipelineLeadMs = pipelineMs;

        // Evaluate reversal damping & AD-strafe-spam guard.
        float reversalElapsedMs = 9999.0f;
        bool reversalActive = false;
        if (slot.reversalActive && nowUs >= slot.reversalLatchUs) {
            reversalElapsedMs = static_cast<float>(nowUs - slot.reversalLatchUs) * 1e-3f;
            if (reversalElapsedMs < cfg.reversalDampMs) {
                reversalActive = true;
            } else {
                slot.reversalActive = false;
            }
        }
        const uint8_t recentReversals = CountRecentReversals(slot, nowUs);
        out.recentReversalCount = recentReversals;
        out.reversalDetected = reversalActive;

        const float revDelayMs = (std::min)(20.0f, cfg.reversalDampMs * 0.25f);
        const float revRampMs = (std::max)(15.0f, cfg.reversalDampMs - revDelayMs);
        const float reversalScale = TargetPipeline::ComputeReversalEaseScale(
            reversalActive, reversalElapsedMs, revDelayMs, revRampMs, 0.12f);
        const float strafeScale = (recentReversals >= 3u)
            ? 0.35f
            : (recentReversals >= 2u ? 0.55f : 1.0f);
        const float horizScale = reversalScale * strafeScale;
        out.reversalScale = horizScale;

        const float appliedHorizMs = baseHorizonMs * horizScale;
        const float appliedVertMs = baseHorizonMs; // Vertical ballistic trajectory does not reverse horizontally
        const float tHoriz = appliedHorizMs * 1e-3f;
        const float tVert = appliedVertMs * 1e-3f;

        // Horizontal displacement: velocity + damped acceleration (when steady & not reversing).
        Vector3 disp{};
        disp.X = vel.X * tHoriz;
        disp.Z = vel.Z * tHoriz;

        bool usedAccel = false;
        if (cfg.mode == Mode::AdaptiveKinematic &&
            in.horizonKind == WeaponHorizonKind::HitscanOrBeam &&
            cfg.accelWeight > 0.001f &&
            !reversalActive &&
            recentReversals < 2u &&
            !isAirborne &&
            horizSpeed >= 1.2f &&
            tHoriz > 0.0f) {
            const float accMag = std::hypot(slot.horizAccel.X, slot.horizAccel.Z);
            if (accMag >= kAccelDeadbandMps2) {
                const float halfT2 = 0.5f * cfg.accelWeight * tHoriz * tHoriz;
                float axDisp = slot.horizAccel.X * halfT2;
                float azDisp = slot.horizAccel.Z * halfT2;
                const float velDispLen = std::hypot(disp.X, disp.Z);
                const float accDispLen = std::hypot(axDisp, azDisp);
                const float maxAccDisp = velDispLen * 0.35f;
                if (accDispLen > maxAccDisp && accDispLen > 1e-5f) {
                    const float s = maxAccDisp / accDispLen;
                    axDisp *= s;
                    azDisp *= s;
                }
                disp.X += axDisp;
                disp.Z += azDisp;
                usedAccel = true;
            }
        }

        // Vertical displacement: exact empirical OW2 gravity (g0=17.5, v_term=30.0) when ballistic.
        if (isBallisticAirborne && tVert > 0.0f) {
            const float predictedRootY = TrajectoryRay::PredictActorVerticalPosition(
                in.rootPos.Y,
                vel.Y,
                tVert,
                nullptr,
                TrajectoryRay::kDefaultActorGravityMps2,
                TrajectoryRay::kActorTerminalFallSpeedMps);
            disp.Y = predictedRootY - in.rootPos.Y;
            ++stats_.airborneBallisticCount;
        } else if (!isAirborne && std::fabs(vel.Y) < 0.35f) {
            // Suppress grounded walk-cycle vertical chatter.
            disp.Y = 0.0f;
        } else {
            disp.Y = vel.Y * tVert * slot.velocityConfidence;
        }

        // Hard spatial safety clamp.
        const float rawDispLen = disp.Size();
        if (!std::isfinite(rawDispLen)) {
            disp = {};
        } else if (rawDispLen > cfg.maxDisplacementMeters && rawDispLen > 1e-6f) {
            disp = disp * (cfg.maxDisplacementMeters / rawDispLen);
        }

        // Optional Embree static world collision clipping (walls & floor).
        if (cfg.useEmbreeWorldClip && in.allowWorldClip && worldClipFn != nullptr) {
            if (ApplyWorldClip(in.rootPos, in.aimBonePos, disp, worldClipFn, worldClipCtx)) {
                out.clippedByWorld = true;
                ++stats_.worldClipCount;
            }
        }

        // Classify active regime and record online self-validation checkpoint.
        if (reversalActive) {
            out.regime = Regime::ReversalDamped;
            ++stats_.reversalDampCount;
        } else if (recentReversals >= 2u) {
            out.regime = Regime::StrafeDamped;
            ++stats_.strafeDampCount;
        } else if (isBallisticAirborne) {
            out.regime = Regime::AirborneBallistic;
        } else if (usedAccel) {
            out.regime = Regime::Accelerating;
        } else {
            out.regime = Regime::SteadyLinear;
        }

        out.displacement = disp;
        out.extrapolatedPoint = in.aimBonePos + disp;
        if (!IsFiniteVec(out.extrapolatedPoint)) {
            out.displacement = {};
            out.extrapolatedPoint = in.aimBonePos;
        }
        out.appliedHorizonMs = isBallisticAirborne ? (std::max)(appliedHorizMs, appliedVertMs) : appliedHorizMs;
        out.confidence = std::clamp(slot.velocityConfidence * (0.4f + 0.6f * horizScale), 0.0f, 1.0f);
        out.active = true;

        // Record online self-validation checkpoint (throttled to ~1 every 12ms per actor).
        // disp advances rootPos (observed at anchorUs = nowUs - effectiveSampleAgeMs) to the
        // delivery instant nowUs + effectiveDeliveryLeadMs (NOT nowUs + appliedHorizonMs, which
        // would double-count effectiveSampleAgeMs!).
        if (in.horizonKind == WeaponHorizonKind::HitscanOrBeam &&
            out.appliedHorizonMs >= 4.0f &&
            disp.Size() >= 0.01f &&
            (slot.lastValidationRecordUs == 0 ||
             (nowUs > slot.lastValidationRecordUs && (nowUs - slot.lastValidationRecordUs) >= 12'000ull))) {
            const float deliveryLeadMs = (std::max)(0.0f, baseHorizonMs - effectiveSampleAgeMs);
            RecordValidationCheckpoint(
                slot,
                nowUs + static_cast<uint64_t>(deliveryLeadMs * 1000.0f),
                in.rootPos,
                in.rootPos + disp);
            slot.lastValidationRecordUs = nowUs;
        }

        return out;
    }

private:
    struct ValidationEntry {
        bool valid = false;
        uint64_t targetTimeUs = 0;
        Vector3 rawRootPos{};
        Vector3 predictedRootPos{};
    };

    struct ActorSlot {
        bool used = false;
        bool initialized = false;
        uint64_t actorKey = 0;
        uint64_t actorGeneration = 0;
        uint64_t bodyAuthorityRevision = 0;
        uint64_t lastTouchedUs = 0;
        uint64_t lastSampleUs = 0;
        uint64_t lastStateAdvanceUs = 0;
        uint32_t lastSimTick = 0;
        uint32_t lastSimSubtickUs = 0;

        Vector3 lastObsPos{};
        Vector3 lastObsVel{};
        Vector3 filteredVelocity{};
        Vector3 horizAccel{};
        float velocityConfidence = 0.70f;
        uint8_t warmupTicksRemaining = 0;
        uint8_t wallPushStreak = 0;
        bool wallPushSuppressed = false;

        bool reversalActive = false;
        uint64_t reversalLatchUs = 0;
        std::array<uint64_t, kReversalRingCapacity> reversalHistoryUs{};
        size_t reversalWriteIdx = 0;

        std::array<ValidationEntry, kValidationRingCapacity> validationRing{};
        size_t validationWriteIdx = 0;
        uint64_t lastValidationRecordUs = 0;
    };

    static void InitSlot(ActorSlot& slot,
                         const Input& in,
                         uint64_t obsSampleUs,
                         const Vector3& safeReportedVel,
                         bool useSimClock) noexcept {
        slot.initialized = true;
        slot.bodyAuthorityRevision = in.bodyAuthorityRevision;
        slot.lastSampleUs = obsSampleUs;
        slot.lastStateAdvanceUs = (in.positionChangedTimeUs != 0 && in.positionChangedTimeUs <= obsSampleUs)
            ? in.positionChangedTimeUs
            : obsSampleUs;
        slot.lastSimTick = useSimClock ? in.simTick : 0u;
        slot.lastSimSubtickUs = useSimClock ? in.simSubtickUs : 0u;
        slot.lastObsPos = in.rootPos;
        slot.lastObsVel = safeReportedVel;
        slot.filteredVelocity = safeReportedVel;
        slot.horizAccel = {};
        slot.velocityConfidence = 0.70f;
        slot.warmupTicksRemaining = 0;
        slot.wallPushStreak = 0;
        slot.wallPushSuppressed = false;
        slot.reversalActive = false;
        slot.reversalLatchUs = 0;
        slot.reversalHistoryUs = {};
        slot.reversalWriteIdx = 0;
        for (auto& e : slot.validationRing)
            e.valid = false;
        slot.validationWriteIdx = 0;
        slot.lastValidationRecordUs = 0;
    }

    static void PushReversalTimestamp(ActorSlot& slot, uint64_t tsUs) noexcept {
        slot.reversalHistoryUs[slot.reversalWriteIdx] = tsUs;
        slot.reversalWriteIdx = (slot.reversalWriteIdx + 1u) % kReversalRingCapacity;
    }

    static uint8_t CountRecentReversals(const ActorSlot& slot, uint64_t nowUs) noexcept {
        uint8_t count = 0;
        for (uint64_t ts : slot.reversalHistoryUs) {
            if (ts != 0 && nowUs >= ts && (nowUs - ts) <= kReversalWindowUs)
                ++count;
        }
        return count;
    }

    static void RecordValidationCheckpoint(ActorSlot& slot,
                                           uint64_t targetTimeUs,
                                           const Vector3& rawRootPos,
                                           const Vector3& predictedRootPos) noexcept {
        slot.validationRing[slot.validationWriteIdx] = ValidationEntry{
            true, targetTimeUs, rawRootPos, predictedRootPos
        };
        slot.validationWriteIdx = (slot.validationWriteIdx + 1u) % kValidationRingCapacity;
    }

    void EvaluateOnlineValidation(ActorSlot& slot,
                                  uint64_t prevObsTimeUs,
                                  const Vector3& prevObsPos,
                                  uint64_t obsTimeUs,
                                  const Vector3& actualRootPos) noexcept {
        constexpr uint64_t kMatchHalfWindowUs = 9'000ull; // +/- 9 ms direct match
        constexpr uint64_t kMaxBracketGapUs = 80'000ull;  // <= 80 ms bracket interpolation
        const bool canBracket =
            prevObsTimeUs != 0 &&
            obsTimeUs > prevObsTimeUs &&
            (obsTimeUs - prevObsTimeUs) <= kMaxBracketGapUs &&
            IsFiniteVec(prevObsPos) && IsFiniteVec(actualRootPos);

        for (auto& entry : slot.validationRing) {
            if (!entry.valid)
                continue;
            bool matched = false;
            Vector3 truthPos = actualRootPos;
            if (canBracket &&
                entry.targetTimeUs >= prevObsTimeUs &&
                entry.targetTimeUs <= obsTimeUs) {
                const float alpha = static_cast<float>(entry.targetTimeUs - prevObsTimeUs) /
                                    static_cast<float>(obsTimeUs - prevObsTimeUs);
                truthPos = prevObsPos + (actualRootPos - prevObsPos) * std::clamp(alpha, 0.0f, 1.0f);
                matched = true;
            } else {
                if (obsTimeUs + kMatchHalfWindowUs < entry.targetTimeUs)
                    continue; // Not reached yet
                const uint64_t diffUs = obsTimeUs >= entry.targetTimeUs
                    ? (obsTimeUs - entry.targetTimeUs)
                    : (entry.targetTimeUs - obsTimeUs);
                if (diffUs <= kMatchHalfWindowUs) {
                    matched = true;
                } else if (obsTimeUs > entry.targetTimeUs + kMatchHalfWindowUs) {
                    entry.valid = false; // Expired
                    continue;
                }
            }
            if (matched) {
                const float rawErr = (truthPos - entry.rawRootPos).Size();
                const float extErr = (truthPos - entry.predictedRootPos).Size();
                if (std::isfinite(rawErr) && std::isfinite(extErr) && rawErr < 2.5f && extErr < 2.5f) {
                    const float alpha = stats_.validationSamples < 32u
                        ? (1.0f / static_cast<float>(stats_.validationSamples + 1u))
                        : 0.04f;
                    stats_.rawMaeMeters += (rawErr - stats_.rawMaeMeters) * alpha;
                    stats_.extrapMaeMeters += (extErr - stats_.extrapMaeMeters) * alpha;
                    ++stats_.validationSamples;
                }
                entry.valid = false;
            }
        }
    }

    ActorSlot& FindOrAllocate(uint64_t actorKey, uint64_t actorGeneration, uint64_t nowUs) noexcept {
        for (auto& slot : actors_) {
            if (slot.used && slot.actorKey == actorKey && slot.actorGeneration == actorGeneration) {
                slot.lastTouchedUs = nowUs;
                return slot;
            }
        }
        size_t victim = 0;
        uint64_t oldest = UINT64_MAX;
        for (size_t i = 0; i < kActorCapacity; ++i) {
            if (!actors_[i].used) {
                victim = i;
                break;
            }
            if (actors_[i].lastTouchedUs < oldest) {
                oldest = actors_[i].lastTouchedUs;
                victim = i;
            }
        }
        actors_[victim] = ActorSlot{};
        actors_[victim].used = true;
        actors_[victim].actorKey = actorKey;
        actors_[victim].actorGeneration = actorGeneration;
        actors_[victim].lastTouchedUs = nowUs;
        return actors_[victim];
    }

    std::array<ActorSlot, kActorCapacity> actors_{};
    OnlineValidationStats stats_{};
};

} // namespace OW::Extrapolation
