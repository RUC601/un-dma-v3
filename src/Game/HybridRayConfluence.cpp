#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "Game/HybridRayConfluence.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <utility>

namespace OW::HybridRay {
namespace {

inline bool IsFiniteVec3(const Vector3& v) noexcept {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}

inline float Dot3(const Vector3& a, const Vector3& b) noexcept {
    return a.X * b.X + a.Y * b.Y + a.Z * b.Z;
}

inline Vector3 Cross3(const Vector3& a, const Vector3& b) noexcept {
    return Vector3(
        a.Y * b.Z - a.Z * b.Y,
        a.Z * b.X - a.X * b.Z,
        a.X * b.Y - a.Y * b.X);
}

inline Vector3 NormalizeSafe(const Vector3& v) noexcept {
    if (!IsFiniteVec3(v)) return {};
    const float lenSq = Dot3(v, v);
    if (!std::isfinite(lenSq) || lenSq <= 1e-12f) return {};
    const float inv = 1.0f / std::sqrt(lenSq);
    return Vector3(v.X * inv, v.Y * inv, v.Z * inv);
}

inline float PointSegmentDistSq(const Vector3& p, const Vector3& a, const Vector3& b) noexcept {
    const Vector3 ab = b - a;
    const float abLenSq = Dot3(ab, ab);
    if (abLenSq <= 1e-10f) {
        const Vector3 d = p - a;
        return Dot3(d, d);
    }
    const float t = std::clamp(Dot3(p - a, ab) / abLenSq, 0.0f, 1.0f);
    const Vector3 nearest = a + ab * t;
    const Vector3 d = p - nearest;
    return Dot3(d, d);
}

inline uint64_t NowUs() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

void ApplyStaticHitMetadata(RayDecision& decision, const EmbreeWorld::StaticRayHit& hit) noexcept {
    decision.fraction = hit.hit ? hit.fraction : 1.0f;
    decision.latencyUs = hit.latencyUs;
    decision.ageMs = 0;
    decision.staleReason = RayStaleReason::None;
    if (hit.hit) {
        decision.hitPosX = hit.hitPosition.X;
        decision.hitPosY = hit.hitPosition.Y;
        decision.hitPosZ = hit.hitPosition.Z;
        decision.hasHitPosition = true;
        if (hit.hasHitNormal) {
            decision.hitNormalX = hit.hitNormal.X;
            decision.hitNormalY = hit.hitNormal.Y;
            decision.hitNormalZ = hit.hitNormal.Z;
            decision.hasHitNormal = true;
        }
    }
}

float ComputeWallTangentAlignedMargin(const Vector3& dir,
                                      const Vector3& wallNormal,
                                      bool hasWallNormal,
                                      float baseMargin) noexcept {
    const float safeMargin = (std::isfinite(baseMargin) && baseMargin >= 0.0f)
        ? baseMargin : PreAim::kDefaultBodyRadiusMeters;
    if (!hasWallNormal || !IsFiniteVec3(wallNormal))
        return safeMargin;
    const float horizNorm = std::hypot(wallNormal.X, wallNormal.Z);
    if (horizNorm <= 0.25f)
        return safeMargin;
    const float nx = wallNormal.X / horizNorm;
    const float nz = wallNormal.Z / horizNorm;
    float tx = -nz;
    float tz = nx;
    if (tx * dir.X + tz * dir.Z < 0.0f) {
        tx = -tx;
        tz = -tz;
    }
    const float tangentAlign = std::clamp(std::fabs(tx * dir.X + tz * dir.Z), 0.35f, 1.0f);
    return safeMargin * tangentAlign;
}

PeekSideResult ProbeSinglePeekDirection(const EmbreeWorld::CompiledScene& scene,
                                        const Vector3& eyePos,
                                        const Vector3& targetPos,
                                        const Vector3& unitDir,
                                        float maxSearchMeters,
                                        float coarseStepMeters,
                                        int bisectionIterations,
                                        float bodyMarginMeters,
                                        bool checkReachability,
                                        uint32_t& ioRaysCast) noexcept {
    PeekSideResult out{};
    out.direction = unitDir;
    if (!std::isfinite(maxSearchMeters) || maxSearchMeters <= 0.05f ||
        !std::isfinite(coarseStepMeters) || coarseStepMeters <= 0.01f) {
        return out;
    }

    // Step 1: Determine how far the target can actually move along unitDir without hitting a wall.
    float reachableLimit = maxSearchMeters;
    if (checkReachability) {
        const Vector3 farReach = targetPos + unitDir * maxSearchMeters;
        const auto reachHit = scene.TraceSegment(targetPos, farReach, 1e-3f);
        ++ioRaysCast;
        if (reachHit.valid && reachHit.hit) {
            reachableLimit = (std::max)(0.0f, maxSearchMeters * reachHit.fraction - 0.05f);
            out.blockedByReachability = true;
        }
    }
    out.maxReachableMeters = reachableLimit;
    if (reachableLimit < 0.05f) {
        return out;
    }

    // Step 2: Build coarse lateral/vertical probe ray bundle up to reachableLimit on the stack
    // (zero heap allocations) and trace with Embree 8-wide SIMD packet occlusion (rtcOccluded8).
    constexpr size_t kMaxPeekCoarseSteps = 64;
    std::array<float, kMaxPeekCoarseSteps> offsets{};
    std::array<std::pair<Vector3, Vector3>, kMaxPeekCoarseSteps> segments{};
    std::array<uint8_t, kMaxPeekCoarseSteps> occluded{};
    size_t segCount = 0;

    const float minAdaptiveStep = reachableLimit / static_cast<float>(kMaxPeekCoarseSteps - 1);
    const float effectiveStep = (std::max)(coarseStepMeters, minAdaptiveStep);
    for (float off = effectiveStep;
         off < reachableLimit - 1e-3f && segCount + 1 < kMaxPeekCoarseSteps;
         off += effectiveStep) {
        offsets[segCount] = off;
        segments[segCount] = {eyePos, targetPos + unitDir * off};
        occluded[segCount] = 1u;
        ++segCount;
    }
    offsets[segCount] = reachableLimit;
    segments[segCount] = {eyePos, targetPos + unitDir * reachableLimit};
    occluded[segCount] = 1u;
    ++segCount;

    scene.OccludedBatch(
        std::span<const std::pair<Vector3, Vector3>>(segments.data(), segCount),
        std::span<uint8_t>(occluded.data(), segCount));
    ioRaysCast += static_cast<uint32_t>(segCount);

    size_t firstClearIdx = segCount;
    for (size_t i = 0; i < segCount; ++i) {
        if (occluded[i] == 0u) {
            firstClearIdx = i;
            break;
        }
    }
    if (firstClearIdx >= segCount) {
        return out;  // Entire reachable span stays occluded behind cover
    }

    // Step 3: Binary bisection inside [loBlocked, hiClear] for millimeter-accurate corner edge.
    float lo = (firstClearIdx == 0) ? 0.0f : offsets[firstClearIdx - 1];
    float hi = offsets[firstClearIdx];
    const int iters = std::clamp(bisectionIterations, 1, 16);
    for (int iter = 0; iter < iters; ++iter) {
        const float mid = 0.5f * (lo + hi);
        const Vector3 midPt = targetPos + unitDir * mid;
        const bool midBlocked = scene.IsSegmentOccluded(eyePos, midPt);
        ++ioRaysCast;
        if (midBlocked) {
            lo = mid;
        } else {
            hi = mid;
        }
    }

    // Step 4: Query exact blocking surface normal just inside the occluded side (`lo`).
    const float normalProbeOff = (std::max)(0.0f, lo);
    const auto wallHit = scene.TraceSegment(eyePos, targetPos + unitDir * normalProbeOff);
    ++ioRaysCast;
    if (wallHit.valid && wallHit.hit) {
        out.wallFraction = wallHit.fraction;
        if (wallHit.hasHitNormal) {
            out.wallNormal = wallHit.hitNormal;
            out.hasWallNormal = true;
        }
    }

    out.found = true;
    out.distanceToVisibleMeters = hi;
    out.exactCornerPoint = targetPos + unitDir * hi;
    const float effectiveMargin = ComputeWallTangentAlignedMargin(
        unitDir, out.wallNormal, out.hasWallNormal, bodyMarginMeters);
    const float desiredParkOffset = (std::min)(reachableLimit, hi + effectiveMargin);
    Vector3 candidatePark = targetPos + unitDir * desiredParkOffset;
    // Narrow doorway/slit protection: verify the margin-offset park point is actually
    // line-of-sight visible from eyePos (never place parkPoint behind an opposite doorframe).
    if (desiredParkOffset > hi + 1e-3f) {
        ++ioRaysCast;
        if (scene.IsSegmentOccluded(eyePos, candidatePark)) {
            bool resolvedVisiblePark = false;
            const float backoffFractions[2] = {0.5f, 0.25f};
            for (float frac : backoffFractions) {
                const float altOffset = hi + (desiredParkOffset - hi) * frac;
                const Vector3 altPt = targetPos + unitDir * altOffset;
                ++ioRaysCast;
                if (!scene.IsSegmentOccluded(eyePos, altPt)) {
                    candidatePark = altPt;
                    resolvedVisiblePark = true;
                    break;
                }
            }
            if (!resolvedVisiblePark) {
                candidatePark = out.exactCornerPoint;
            }
        }
    }
    out.parkPoint = candidatePark;
    return out;
}

}  // namespace

HybridConfluenceResult ResolveHybridConfluence(const HybridConfluenceInput& in) noexcept {
    HybridConfluenceResult out{};
    out.decision.barrierCheckRequired = in.barrierCheckRequired;

    // ------------------------------------------------------------------------
    // Case A: Embree static map is NOT loaded -> transparent fallback to UniCore
    // ------------------------------------------------------------------------
    if (!in.embreeMapLoaded || !in.embreeStaticHit.valid) {
        out.usedEmbree = false;
        out.usedUnicornFallback = true;
        out.shouldQueryUnicornDynamic = in.unicornAttached && in.unicornSceneBound;

        if (!in.unicornAttached || !in.unicornSceneBound) {
            out.decision.world = RayDecisionStatus::Unavailable;
            out.hitKind = TraceHitKind::Unknown;
            return out;
        }

        if (in.hasUnicornVerdict) {
            out.decision = in.unicornDecision;
            out.decision.barrierCheckRequired = in.barrierCheckRequired;
        } else {
            out.decision.world = RayDecisionStatus::Unknown;
        }

        if (out.decision.world == RayDecisionStatus::Occluded && out.decision.Fresh(in.maxAgeMs)) {
            out.hitKind = TraceHitKind::World;
            return out;
        }
        if (out.decision.world != RayDecisionStatus::Clear || !out.decision.Fresh(in.maxAgeMs)) {
            out.hitKind = TraceHitKind::Unknown;
            return out;
        }

        // Unicorn world is Fresh Clear; now evaluate barrier layer if required.
        if (in.barrierCheckRequired) {
            if (in.hasEngineBarrierVerdict &&
                in.engineBarrierDecision.world == RayDecisionStatus::Occluded &&
                in.engineBarrierDecision.Fresh(in.maxAgeMs)) {
                out.decision.barrier = RayDecisionStatus::Occluded;
                out.decision.barrierAgeMs = in.engineBarrierDecision.ageMs;
                out.barrierBlocked = true;
                out.hitKind = TraceHitKind::Barrier;
                return out;
            }
            if (in.analyticBarrierBlocked) {
                out.decision.barrier = RayDecisionStatus::Occluded;
                out.decision.barrierAgeMs = 0;
                out.barrierBlocked = true;
                out.hitKind = TraceHitKind::Barrier;
                return out;
            }
            if (in.hasEngineBarrierVerdict) {
                out.decision.barrier = in.engineBarrierDecision.world;
                out.decision.barrierAgeMs = in.engineBarrierDecision.ageMs;
                if (in.engineBarrierDecision.world == RayDecisionStatus::Clear &&
                    in.engineBarrierDecision.Fresh(in.maxAgeMs)) {
                    out.hitKind = TraceHitKind::None;
                    out.allowsSelection = true;
                    out.allowsAutoFire = true;
                } else {
                    out.hitKind = TraceHitKind::Unknown;
                    out.allowsSelection = true;
                    out.allowsAutoFire = false;
                }
                return out;
            }
            out.decision.barrier = RayDecisionStatus::Clear;
            out.decision.barrierAgeMs = 0;
        }

        out.hitKind = TraceHitKind::None;
        out.allowsSelection = true;
        out.allowsAutoFire = true;
        return out;
    }

    // ------------------------------------------------------------------------
    // Case B: Embree static world map IS loaded
    // ------------------------------------------------------------------------
    out.usedEmbree = true;
    ApplyStaticHitMetadata(out.decision, in.embreeStaticHit);

    // B.1: Hard static-world short-circuit. A static wall cannot vanish at runtime;
    // block immediately and spend ZERO Unicorn slots on occluded geometry.
    if (in.embreeStaticHit.hit) {
        out.decision.world = RayDecisionStatus::Occluded;
        out.staticWorldBlocked = true;
        out.shouldQueryUnicornDynamic = false;
        out.hitKind = TraceHitKind::World;
        out.allowsSelection = false;
        out.allowsAutoFire = false;
        return out;
    }

    // B.2: Embree StaticClear -> check zero-latency analytic dynamic barriers first.
    if (in.barrierCheckRequired && in.analyticBarrierBlocked) {
        out.decision.world = RayDecisionStatus::Clear;
        out.decision.barrier = RayDecisionStatus::Occluded;
        out.decision.barrierAgeMs = 0;
        out.barrierBlocked = true;
        out.shouldQueryUnicornDynamic = false;
        out.hitKind = TraceHitKind::Barrier;
        out.allowsSelection = false;
        out.allowsAutoFire = false;
        return out;
    }

    // B.3: Dynamic World Colliders (Doors / Payloads / Mei Walls) via UniCore.
    const bool unicornReady = in.unicornAttached && in.unicornSceneBound;
    if (!unicornReady) {
        out.shouldQueryUnicornDynamic = false;
        if (!in.allowEmbreeOnlyWhenUnicornDetached) {
            out.decision.world = RayDecisionStatus::Unavailable;
            out.hitKind = TraceHitKind::Unknown;
            return out;
        }
        out.decision.world = RayDecisionStatus::Clear;
        if (in.barrierCheckRequired) {
            out.decision.barrier = RayDecisionStatus::Clear;
            out.decision.barrierAgeMs = 0;
        }
        out.hitKind = TraceHitKind::None;
        out.allowsSelection = true;
        out.allowsAutoFire = true;
        return out;
    }

    // Unicorn IS attached and scene-bound: request dynamic verification for this clear segment.
    out.shouldQueryUnicornDynamic = true;

    const bool unicornFresh = in.hasUnicornVerdict && in.unicornDecision.Fresh(in.maxAgeMs);
    if (unicornFresh && in.unicornDecision.world == RayDecisionStatus::Occluded) {
        // Embree said StaticClear, Unicorn hit something -> dynamic world collider
        // (spawn door, payload, Mei ice wall, moving platform, etc.).
        out.decision = in.unicornDecision;
        out.decision.barrierCheckRequired = in.barrierCheckRequired;
        out.decision.world = RayDecisionStatus::Occluded;
        out.dynamicWorldBlocked = true;
        out.hitKind = TraceHitKind::DynamicWorld;
        out.allowsSelection = false;
        out.allowsAutoFire = false;
        return out;
    }

    const bool unicornConfirmedClear =
        unicornFresh && in.unicornDecision.world == RayDecisionStatus::Clear;

    if (!unicornConfirmedClear) {
        // Dynamic verdict is in observation vacuum (cold cache / drift / pending wave).
        if (!in.entityVis) {
            // Embree StaticClear + entity.Vis == false is the classic signature of a closed door,
            // payload, or Mei ice wall. Hold strictly until Unicorn confirms!
            out.decision.world = in.hasUnicornVerdict
                ? in.unicornDecision.world
                : RayDecisionStatus::Unknown;
            out.decision.staleReason = in.hasUnicornVerdict
                ? in.unicornDecision.staleReason
                : RayStaleReason::None;
            out.hitKind = TraceHitKind::Unknown;
            out.allowsSelection = false;
            out.allowsAutoFire = false;
            return out;
        }

        // Embree StaticClear + entity.Vis == true: static world and game visibility agree.
        out.decision.world = RayDecisionStatus::Clear;
        if (in.barrierCheckRequired) {
            if (in.hasEngineBarrierVerdict &&
                in.engineBarrierDecision.world == RayDecisionStatus::Occluded &&
                in.engineBarrierDecision.Fresh(in.maxAgeMs)) {
                out.decision.barrier = RayDecisionStatus::Occluded;
                out.decision.barrierAgeMs = in.engineBarrierDecision.ageMs;
                out.barrierBlocked = true;
                out.hitKind = TraceHitKind::Barrier;
                return out;
            }
            if (in.hasEngineBarrierVerdict) {
                out.decision.barrier = in.engineBarrierDecision.world;
                out.decision.barrierAgeMs = in.engineBarrierDecision.ageMs;
            } else {
                out.decision.barrier = RayDecisionStatus::Clear;
                out.decision.barrierAgeMs = 0;
            }
        }
        const bool barrierAllowsFire = !in.barrierCheckRequired ||
            out.decision.BarrierClear(in.maxAgeMs);
        out.hitKind = barrierAllowsFire ? TraceHitKind::None : TraceHitKind::Unknown;
        out.allowsSelection = true;
        out.allowsAutoFire = !in.requireStrictDynamicAutoFire && barrierAllowsFire;
        return out;
    }

    // Both Embree Static AND Unicorn Dynamic confirmed Fresh Clear!
    out.decision.world = RayDecisionStatus::Clear;
    out.decision.fraction = 1.0f;
    out.decision.staleReason = RayStaleReason::None;
    if (in.barrierCheckRequired) {
        if (in.hasEngineBarrierVerdict) {
            out.decision.barrier = in.engineBarrierDecision.world;
            out.decision.barrierAgeMs = in.engineBarrierDecision.ageMs;
            if (in.engineBarrierDecision.world == RayDecisionStatus::Occluded &&
                in.engineBarrierDecision.Fresh(in.maxAgeMs)) {
                out.barrierBlocked = true;
                out.hitKind = TraceHitKind::Barrier;
                out.allowsSelection = false;
                out.allowsAutoFire = false;
                return out;
            }
            out.hitKind = (in.engineBarrierDecision.world == RayDecisionStatus::Clear &&
                           in.engineBarrierDecision.Fresh(in.maxAgeMs))
                ? TraceHitKind::None
                : TraceHitKind::Unknown;
            out.allowsSelection = true;
            out.allowsAutoFire = (out.hitKind == TraceHitKind::None);
            return out;
        }
        out.decision.barrier = RayDecisionStatus::Clear;
        out.decision.barrierAgeMs = 0;
    }

    out.hitKind = TraceHitKind::None;
    out.allowsSelection = true;
    out.allowsAutoFire = true;
    return out;
}

bool IsPointInsideWorldShape(const Vector3& point,
                             const V3Raycast::WorldShape& shape,
                             float radiusScale) noexcept {
    if (!IsFiniteVec3(point) || !IsFiniteVec3(shape.a) || !IsFiniteVec3(shape.b) ||
        !std::isfinite(shape.radius) || shape.radius <= 0.0f ||
        !std::isfinite(radiusScale) || radiusScale <= 0.0f) {
        return false;
    }
    const float r = shape.radius * radiusScale;
    return PointSegmentDistSq(point, shape.a, shape.b) <= (r * r);
}

CapsuleMultipointSet GenerateCapsuleMultipoints(const V3Raycast::WorldShape& shape,
                                                const Vector3& eyePos,
                                                bool isCriticalOrHead,
                                                float requestedScale,
                                                bool includeBottomDiagonals) noexcept {
    CapsuleMultipointSet out{};
    if (!IsFiniteVec3(shape.a) || !IsFiniteVec3(shape.b) || !IsFiniteVec3(eyePos) ||
        !std::isfinite(shape.radius) || shape.radius <= 1e-4f ||
        !std::isfinite(requestedScale)) {
        return out;
    }

    const Vector3 axis = shape.b - shape.a;
    const float axisLenSq = Dot3(axis, axis);
    const float axisLen = std::sqrt((std::max)(0.0f, axisLenSq));
    const Vector3 center = shape.a + axis * 0.5f;

    // Never touch the outer mathematical boundary (0.88 hard cap keeps margin against
    // float quantization and hit-reg edge grazing).
    const float hitgroupCap = isCriticalOrHead ? 0.80f : 0.74f;
    out.appliedScale = std::clamp(requestedScale, 0.0f, 1.0f) * hitgroupCap;
    out.appliedScale = (std::min)(out.appliedScale, 0.88f);

    const auto append = [&](const Vector3& pos, MultipointRole role) {
        if (out.count >= kMaxCapsuleMultipoints) return;
        if (!IsPointInsideWorldShape(pos, shape, 0.98f)) return;
        for (size_t i = 0; i < out.count; ++i) {
            const Vector3 diff = out.points[i].position - pos;
            if (Dot3(diff, diff) < 2.5e-5f) return;  // < 5mm duplicate
        }
        CapsuleSamplePoint pt{};
        pt.position = pos;
        pt.role = role;
        if (role == MultipointRole::Center ||
            role == MultipointRole::AxisLow ||
            role == MultipointRole::AxisHigh) {
            pt.normalizedRadialOffset = 0.0f;
            pt.safetyWeight = (role == MultipointRole::Center) ? 1.0f : 0.92f;
        } else {
            const float radialDist = std::sqrt((std::max)(0.0f, PointSegmentDistSq(pos, shape.a, shape.b)));
            pt.normalizedRadialOffset = std::clamp(radialDist / shape.radius, 0.0f, 1.0f);
            pt.safetyWeight = std::clamp(1.0f - 0.55f * pt.normalizedRadialOffset, 0.1f, 1.0f);
        }
        out.points[out.count++] = pt;
    };

    // 1. Center point first (highest safety margin).
    append(center, MultipointRole::Center);

    // 2. Interior capsule axis points for elongated body/limb capsules.
    if (axisLen > 0.02f) {
        append(shape.a + axis * 0.20f, MultipointRole::AxisLow);
        append(shape.a + axis * 0.80f, MultipointRole::AxisHigh);
    }

    const float radialDist = shape.radius * out.appliedScale;
    if (radialDist < 0.005f) {
        return out;
    }

    // 3. Build orthonormal screen/view-oriented frame (top, side) in OW native +Y up space.
    const Vector3 worldUp(0.0f, 1.0f, 0.0f);
    Vector3 viewDir = NormalizeSafe(center - eyePos);
    if (Dot3(viewDir, viewDir) < 0.5f) {
        viewDir = Vector3(0.0f, 0.0f, 1.0f);
    }

    // Side is perpendicular to viewDir and worldUp so Left/Right always span the silhouette edge
    // visible from the shooter's camera (ideal for corner peeks!).
    Vector3 side = NormalizeSafe(Cross3(worldUp, viewDir));
    if (Dot3(side, side) < 0.5f) {
        side = Vector3(1.0f, 0.0f, 0.0f);
    }
    Vector3 top = NormalizeSafe(Cross3(viewDir, side));
    if (Dot3(top, top) < 0.5f) {
        top = worldUp;
    }

    // Cardinal edge points: Left & Right span mid-height silhouette (corner peeks); Top & Bottom
    // anchor near the upper/lower segment end on elongated capsules so upper-torso/head-glitch
    // peeking over low cover is detected while staying strictly inside the capsule radius.
    const float topFactor = isCriticalOrHead ? 0.92f : 0.75f;
    const float bottomFactor = isCriticalOrHead ? 0.65f : 0.75f;
    Vector3 topAnchor = center;
    Vector3 bottomAnchor = center;
    if (axisLen > 0.02f) {
        const float axisTopDot = Dot3(axis, top);
        if (axisTopDot > 0.01f) {
            topAnchor = shape.a + axis * 0.85f;
            bottomAnchor = shape.a + axis * 0.15f;
        } else if (axisTopDot < -0.01f) {
            topAnchor = shape.a + axis * 0.15f;
            bottomAnchor = shape.a + axis * 0.85f;
        }
    }
    append(center - side * radialDist, MultipointRole::Left);
    append(center + side * radialDist, MultipointRole::Right);
    append(topAnchor + top * (radialDist * topFactor), MultipointRole::Top);
    append(bottomAnchor - top * (radialDist * bottomFactor), MultipointRole::Bottom);

    // Diagonal edge points for angled doorway & ramp head-glitches.
    const float diagDist = radialDist * (isCriticalOrHead ? 0.85f : 0.72f);
    const Vector3 topLeft = NormalizeSafe(top - side);
    const Vector3 topRight = NormalizeSafe(top + side);
    append(center + topLeft * diagDist, MultipointRole::TopLeft);
    append(center + topRight * diagDist, MultipointRole::TopRight);
    if (includeBottomDiagonals) {
        const Vector3 botLeft = NormalizeSafe(Vector3(-top.X - side.X, -top.Y - side.Y, -top.Z - side.Z));
        const Vector3 botRight = NormalizeSafe(Vector3(-top.X + side.X, -top.Y + side.Y, -top.Z + side.Z));
        append(center + botLeft * diagDist, MultipointRole::BottomLeft);
        append(center + botRight * diagDist, MultipointRole::BottomRight);
    }
    return out;
}

MultipointProbeResult ProbeBoneMultipoints(const EmbreeWorld::CompiledScene& scene,
                                           const Vector3& eyePos,
                                           std::span<const V3Raycast::WorldShape> boneShapes,
                                           const Vector3& fallbackCenter,
                                           bool isCriticalOrHead,
                                           const DynamicBarrierCheckFn& barrierBlockedFn,
                                           float edgeScale,
                                           bool scanAllForExposureRatio) noexcept {
    MultipointProbeResult out{};
    out.bestAimPoint = fallbackCenter;
    if (!scene.Valid() || !IsFiniteVec3(eyePos)) {
        return out;
    }

    // Fallback when no capsule shapes exist for this bone: single-ray test on fallbackCenter.
    if (boneShapes.empty()) {
        if (!IsFiniteVec3(fallbackCenter)) return out;
        out.testedPoints = 1;
        if (scene.IsSegmentOccluded(eyePos, fallbackCenter)) {
            out.staticBlockedPoints = 1;
            return out;
        }
        if (barrierBlockedFn && barrierBlockedFn(eyePos, fallbackCenter)) {
            out.barrierBlockedPoints = 1;
            return out;
        }
        out.anyVisible = true;
        out.centerVisible = true;
        out.visiblePoints = 1;
        out.bestAimPoint = fallbackCenter;
        out.bestRole = MultipointRole::Center;
        return out;
    }

    // Fast path: test primary capsule center first (1 ray!) when full exposure ratio is not needed.
    if (!scanAllForExposureRatio) {
        for (size_t s = 0; s < boneShapes.size(); ++s) {
            const Vector3 center = (boneShapes[s].a + boneShapes[s].b) * 0.5f;
            if (!IsFiniteVec3(center)) continue;
            ++out.testedPoints;
            if (scene.IsSegmentOccluded(eyePos, center)) {
                ++out.staticBlockedPoints;
                continue;
            }
            if (barrierBlockedFn && barrierBlockedFn(eyePos, center)) {
                ++out.barrierBlockedPoints;
                continue;
            }
            out.anyVisible = true;
            out.centerVisible = true;
            out.usedEdgePoint = false;
            out.visiblePoints = 1;
            out.bestAimPoint = center;
            out.bestRole = MultipointRole::Center;
            out.bestShapeIndex = static_cast<int>(s);
            out.bestRadialOffset = 0.0f;
            return out;
        }
    }

    // Full edge-point sweep packed into one stack-allocated SIMD rtcOccluded8 batch across all
    // bone capsules (zero heap allocations).
    struct PendingSample {
        CapsuleSamplePoint pt{};
        int shapeIndex = -1;
    };
    constexpr size_t kMaxMultipointProbeSamples = kMaxCapsuleMultipoints * 8;
    std::array<PendingSample, kMaxMultipointProbeSamples> samples{};
    std::array<std::pair<Vector3, Vector3>, kMaxMultipointProbeSamples> segments{};
    std::array<uint8_t, kMaxMultipointProbeSamples> staticOccluded{};
    size_t sampleCount = 0;

    for (size_t s = 0; s < boneShapes.size() && sampleCount < kMaxMultipointProbeSamples; ++s) {
        const auto mp = GenerateCapsuleMultipoints(
            boneShapes[s], eyePos, isCriticalOrHead, edgeScale, true);
        for (size_t p = 0; p < mp.count && sampleCount < kMaxMultipointProbeSamples; ++p) {
            if (!scanAllForExposureRatio && mp.points[p].role == MultipointRole::Center) {
                continue;  // Already tested in fast-path above
            }
            samples[sampleCount] = PendingSample{mp.points[p], static_cast<int>(s)};
            segments[sampleCount] = {eyePos, mp.points[p].position};
            staticOccluded[sampleCount] = 1u;
            ++sampleCount;
        }
    }

    if (sampleCount == 0) {
        return out;
    }

    scene.OccludedBatch(
        std::span<const std::pair<Vector3, Vector3>>(segments.data(), sampleCount),
        std::span<uint8_t>(staticOccluded.data(), sampleCount));

    float bestScore = -1.0f;
    for (size_t i = 0; i < sampleCount; ++i) {
        ++out.testedPoints;
        if (staticOccluded[i] != 0u) {
            ++out.staticBlockedPoints;
            continue;
        }
        if (barrierBlockedFn && barrierBlockedFn(eyePos, samples[i].pt.position)) {
            ++out.barrierBlockedPoints;
            continue;
        }
        ++out.visiblePoints;
        const bool isCenter = samples[i].pt.role == MultipointRole::Center;
        if (isCenter) {
            out.centerVisible = true;
        }
        // Prefer center / lowest radial offset (highest safetyWeight).
        const float score = samples[i].pt.safetyWeight;
        if (!out.anyVisible || score > bestScore) {
            bestScore = score;
            out.anyVisible = true;
            out.bestAimPoint = samples[i].pt.position;
            out.bestRole = samples[i].pt.role;
            out.bestShapeIndex = samples[i].shapeIndex;
            out.bestRadialOffset = samples[i].pt.normalizedRadialOffset;
            out.usedEdgePoint = !isCenter;
        }
    }

    return out;
}

PeekDistanceEstimate EstimatePeekCornerDistance(const EmbreeWorld::CompiledScene& scene,
                                                const Vector3& eyePos,
                                                const Vector3& targetPos,
                                                const Vector3& targetVelocity,
                                                const Vector3& cameraForward,
                                                const PeekCornerConfig& config) noexcept {
    PeekDistanceEstimate out{};
    if (!scene.Valid() || !IsFiniteVec3(eyePos) || !IsFiniteVec3(targetPos)) {
        return out;
    }

    const uint64_t tStartUs = NowUs();

    // 1. Direct LOS check first: if already visible, distance-to-visible is 0.
    const bool directBlocked = scene.IsSegmentOccluded(eyePos, targetPos);
    ++out.raysCast;
    if (!directBlocked) {
        out.targetAlreadyVisible = true;
        out.distanceToVisibleMeters = 0.0f;
        out.timeToVisibleSec = 0.0f;
        out.exactCornerPoint = targetPos;
        out.parkPoint = targetPos;
        const uint64_t tEndUs = NowUs();
        out.elapsedUs = tEndUs >= tStartUs ? static_cast<uint32_t>(tEndUs - tStartUs) : 0u;
        return out;
    }

    // 2. Construct right-handed horizontal perpendicular axis in XZ plane.
    const float lx = targetPos.X - eyePos.X;
    const float lz = targetPos.Z - eyePos.Z;
    const float horizLen = std::hypot(lx, lz);
    Vector3 rightDir(1.0f, 0.0f, 0.0f);
    if (std::isfinite(horizLen) && horizLen > 1e-4f) {
        // Cross(worldUp(0,1,0), forward(lx,0,lz)) = (+lz, 0, -lx) -> screen-right / perpendicular.
        rightDir = Vector3(lz / horizLen, 0.0f, -lx / horizLen);
    }
    const Vector3 leftDir = rightDir * -1.0f;

    // 3. Probe Right (+perp) and Left (-perp) bilaterally.
    out.right = ProbeSinglePeekDirection(
        scene, eyePos, targetPos, rightDir,
        config.maxLateralSearchMeters, config.coarseStepMeters,
        config.bisectionIterations, config.bodyMarginMeters,
        config.checkTargetReachability, out.raysCast);

    out.left = ProbeSinglePeekDirection(
        scene, eyePos, targetPos, leftDir,
        config.maxLateralSearchMeters, config.coarseStepMeters,
        config.bisectionIterations, config.bodyMarginMeters,
        config.checkTargetReachability, out.raysCast);

    // 4. Optional velocity-heading probe when target is actively moving obliquely (e.g. diagonal
    // push out of a corridor at ~45 deg to eye->target).
    if (config.probeVelocityHeading && IsFiniteVec3(targetVelocity)) {
        const float vHoriz = std::hypot(targetVelocity.X, targetVelocity.Z);
        if (vHoriz >= 0.5f) {
            const Vector3 velDir(targetVelocity.X / vHoriz, 0.0f, targetVelocity.Z / vHoriz);
            const float alignPerp = std::fabs(Dot3(velDir, rightDir));
            // Only cast a separate velocity probe if moving noticeably off the ±perp axis.
            if (alignPerp < 0.96f) {
                out.velocitySide = ProbeSinglePeekDirection(
                    scene, eyePos, targetPos, velDir,
                    config.maxLateralSearchMeters, config.coarseStepMeters,
                    config.bisectionIterations, config.bodyMarginMeters,
                    config.checkTargetReachability, out.raysCast);
            }
        }
    }

    // 5. Optional vertical crest probe (+Y jump-peek / high-ground ledge).
    if (config.probeVerticalCrest && config.maxVerticalSearchMeters > 0.1f) {
        out.verticalCrest = ProbeSinglePeekDirection(
            scene, eyePos, targetPos, Vector3(0.0f, 1.0f, 0.0f),
            config.maxVerticalSearchMeters, config.verticalStepMeters,
            config.bisectionIterations, 0.15f,
            config.checkTargetReachability, out.raysCast);
    }

    // 6. Arbitrate best corner side:
    //    - Compute time-to-visible along each found direction when target moves toward it.
    //    - Prefer an actively approached corner (smallest timeToVisibleSec) when moving meaningfully;
    //      otherwise select the geometrically nearest reachable corner (tie-breaking toward cameraForward).
    struct CandidateCorner {
        PeekSide side;
        const PeekSideResult* result;
        float speedToward;
        float ttvSec;
    };
    const std::array<std::pair<PeekSide, const PeekSideResult*>, 4> allSides{{
        {PeekSide::Right, &out.right},
        {PeekSide::Left, &out.left},
        {PeekSide::VelocityHeading, &out.velocitySide},
        {PeekSide::VerticalCrest, &out.verticalCrest},
    }};

    const bool hasVel = IsFiniteVec3(targetVelocity);
    const bool hasCamFwd = IsFiniteVec3(cameraForward);
    float bestDist = (std::numeric_limits<float>::infinity)();
    float bestTtv = (std::numeric_limits<float>::infinity)();
    float bestCamAlign = -2.0f;
    const CandidateCorner* chosenByTtv = nullptr;
    const CandidateCorner* chosenByDist = nullptr;

    std::array<CandidateCorner, 4> cands{};
    size_t candCount = 0;
    for (const auto& [side, res] : allSides) {
        if (!res->found || !std::isfinite(res->distanceToVisibleMeters)) continue;
        float speedToward = 0.0f;
        if (hasVel) {
            speedToward = Dot3(targetVelocity, res->direction);
        }
        const float ttv = (speedToward >= config.minSpeedForTimeEstimateMps)
            ? (res->distanceToVisibleMeters / speedToward)
            : (std::numeric_limits<float>::infinity)();
        cands[candCount++] = CandidateCorner{side, res, speedToward, ttv};
    }

    for (size_t i = 0; i < candCount; ++i) {
        const auto& c = cands[i];
        // Vertical crest is only chosen by distance if no horizontal corner is nearly as close
        // (avoids preferring a 1.5m jump when a 1.6m walk corner exists).
        const float effectiveDist = (c.side == PeekSide::VerticalCrest)
            ? (c.result->distanceToVisibleMeters + 0.35f)
            : c.result->distanceToVisibleMeters;
        const float camAlign = hasCamFwd ? Dot3(cameraForward, c.result->direction) : 0.0f;
        if (effectiveDist < bestDist - 0.05f ||
            (std::fabs(effectiveDist - bestDist) <= 0.05f && camAlign > bestCamAlign)) {
            bestDist = effectiveDist;
            bestCamAlign = camAlign;
            chosenByDist = &c;
        }
        if (std::isfinite(c.ttvSec) && c.ttvSec < bestTtv) {
            bestTtv = c.ttvSec;
            chosenByTtv = &c;
        }
    }

    const CandidateCorner* winner = nullptr;
    if (chosenByTtv != nullptr && chosenByDist != nullptr) {
        // Favor the corner the target is actively moving toward unless it is drastically farther
        // than the nearest static corner (> 2.5x).
        if (chosenByTtv->result->distanceToVisibleMeters <=
            chosenByDist->result->distanceToVisibleMeters * 2.5f + 0.5f) {
            winner = chosenByTtv;
        } else {
            winner = chosenByDist;
        }
    } else if (chosenByTtv != nullptr) {
        winner = chosenByTtv;
    } else {
        winner = chosenByDist;
    }

    if (winner != nullptr) {
        out.cornerFound = true;
        out.bestSide = winner->side;
        out.distanceToVisibleMeters = winner->result->distanceToVisibleMeters;
        out.timeToVisibleSec = winner->ttvSec;
        out.peekDirection = winner->result->direction;
        out.exactCornerPoint = winner->result->exactCornerPoint;
        out.parkPoint = winner->result->parkPoint;
        out.blockingWallNormal = winner->result->wallNormal;
        out.hasBlockingWallNormal = winner->result->hasWallNormal;
    }

    const uint64_t tEndUs = NowUs();
    out.elapsedUs = tEndUs >= tStartUs ? static_cast<uint32_t>(tEndUs - tStartUs) : 0u;
    return out;
}

const char* MultipointRoleName(MultipointRole role) noexcept {
    switch (role) {
        case MultipointRole::Center: return "center";
        case MultipointRole::AxisLow: return "axis_low";
        case MultipointRole::AxisHigh: return "axis_high";
        case MultipointRole::Left: return "left";
        case MultipointRole::Right: return "right";
        case MultipointRole::Top: return "top";
        case MultipointRole::Bottom: return "bottom";
        case MultipointRole::TopLeft: return "top_left";
        case MultipointRole::TopRight: return "top_right";
        case MultipointRole::BottomLeft: return "bottom_left";
        case MultipointRole::BottomRight: return "bottom_right";
    }
    return "center";
}

}  // namespace OW::HybridRay
