#pragma once

#include <algorithm>
#include <cmath>

#include "Game/HybridRayConfluence.hpp"
#include "Game/visibility/BoneWorldShapes.hpp"
#include "Game/visibility/UniCoreRayProvider.hpp"
#include "Game/visibility/VisibilityProvider.hpp"

namespace OW::Visibility {

// Mode 3 (HybridEmbree): Embree 4 CPU static world + UniCore dynamic colliders (doors/payloads/
// Mei walls) + capsule multipoint edge sweep & exposure ratio + throttled synchronous corner
// bisection + synchronous terrain ground-clip. Falls back transparently to UniCoreRayProvider
// when no static .tri map is loaded.
class HybridEmbreeProvider final : public IVisibilityProvider {
public:
    ProviderKind Kind() const noexcept override { return ProviderKind::HybridEmbree; }
    const char* Name() const noexcept override { return "HybridEmbree"; }

    VisibilityCapabilities Capabilities(const FrameContext& ctx) const noexcept override {
        return ResolveRuntimeVisibilityCapabilities(
            ctx.policy, ctx.EmbreeStaticReady(), ctx.UnicornReady());
    }

    bool ShouldScheduleUnicornBatch(const FrameContext& ctx) const noexcept override {
        return ctx.UnicornReady();
    }

    bool ResolveGroundClip(const FrameContext& ctx,
                           const Vector3& gcStart,
                           const Vector3& gcEnd,
                           std::optional<RayDecision>& outSyncDecision) const noexcept override {
        outSyncDecision.reset();
        if (!ctx.EmbreeStaticReady()) {
            return false;
        }
        const auto gcHit = ctx.embreeScene->TraceSegment(gcStart, gcEnd);
        if (!gcHit.valid) {
            return false;
        }
        RayDecision syncGc{};
        syncGc.world = gcHit.hit ? RayDecisionStatus::Occluded : RayDecisionStatus::Clear;
        syncGc.fraction = gcHit.hit ? gcHit.fraction : 1.0f;
        syncGc.segmentKind = RaySegmentKind::GroundClip;
        outSyncDecision = syncGc;
        return true;
    }

    bool EvaluateBoneVisibility(const FrameContext& ctx,
                                const BoneVisibilityRequest& req,
                                BoneVisibilityResult& out) const noexcept override {
        if (!ctx.EmbreeStaticReady()) {
            static const UniCoreRayProvider fallbackRay{};
            return fallbackRay.EvaluateBoneVisibility(ctx, req, out);
        }

        out = BoneVisibilityResult{};
        out.ray = req.baseActorDecision;
        out.resolvedAimPoint = req.resolvedAimPoint;
        out.resolvedChordPlan = req.chordPlan;
        if (out.resolvedChordPlan.segmentCount == 0) {
            out.resolvedChordPlan.segmentCount = 1;
            out.resolvedChordPlan.segmentKind = RaySegmentKind::Direct;
            out.resolvedChordPlan.impactPoint = out.resolvedAimPoint;
            out.resolvedChordPlan.segments[0] = {ctx.camera, out.resolvedAimPoint};
        }

        if (!req.entity || out.ray.actor == RayDecisionStatus::Miss) {
            out.hitKind = TraceHitKind::Unknown;
            return false;
        }

        const auto& embree = *ctx.embreeScene;

        auto evaluateConfluence = [&](const TrajectoryRay::ParabolicChordPlan& plan,
                                      const Vector3& targetPt) noexcept {
            const uint8_t segCount = (plan.segmentCount >= 1)
                ? std::clamp<uint8_t>(plan.segmentCount, 1u,
                                      static_cast<uint8_t>(TrajectoryRay::kMaxParabolicSegments))
                : static_cast<uint8_t>(1u);
            const RaySegmentKind segKind = segCount > 1
                ? RaySegmentKind::ParabolicChord : RaySegmentKind::Direct;

            EmbreeWorld::StaticRayHit staticAgg{};
            staticAgg.valid = true;
            staticAgg.hit = false;
            staticAgg.fraction = 1.0f;
            uint8_t blockedSegIdx = 0;
            uint32_t totalLatencyUs = 0;
            if (segCount == 1) {
                const auto segHit = embree.TraceSegment(plan.segments[0].first, plan.segments[0].second);
                totalLatencyUs = segHit.latencyUs;
                if (!segHit.valid) {
                    staticAgg.valid = false;
                } else if (segHit.hit) {
                    staticAgg = segHit;
                    blockedSegIdx = 0;
                }
            } else {
                std::array<EmbreeWorld::StaticRayHit, TrajectoryRay::kMaxParabolicSegments> segHits{};
                embree.TraceBatch(
                    std::span<const std::pair<Vector3, Vector3>>(plan.segments.data(), segCount),
                    std::span<EmbreeWorld::StaticRayHit>(segHits.data(), segCount),
                    1e-4f,
                    /*coherent=*/false);
                for (uint8_t s = 0; s < segCount; ++s) {
                    totalLatencyUs = (std::max)(totalLatencyUs, segHits[s].latencyUs);
                }
                for (uint8_t s = 0; s < segCount; ++s) {
                    if (!segHits[s].valid) {
                        staticAgg.valid = false;
                        break;
                    }
                    if (segHits[s].hit) {
                        staticAgg = segHits[s];
                        blockedSegIdx = s;
                        break;
                    }
                }
            }
            staticAgg.latencyUs = totalLatencyUs;

            HybridRay::HybridConfluenceInput confIn{};
            confIn.embreeMapLoaded = staticAgg.valid;
            confIn.embreeStaticHit = staticAgg;
            confIn.unicornAttached = ctx.unicornAttached;
            confIn.unicornSceneBound = ctx.unicornSceneBound && ctx.liveRayScene != 0 && ctx.broker != nullptr;
            confIn.entityVis = req.entity->Vis;
            confIn.maxAgeMs = req.maxAgeMs;
            confIn.allowEmbreeOnlyWhenUnicornDetached = true;

            if (staticAgg.valid && !staticAgg.hit && confIn.unicornAttached && confIn.unicornSceneBound) {
                confIn.unicornDecision = TrajectoryRay::EvaluateParabolicBrokerDecision(
                    *ctx.broker,
                    &plan,
                    ctx.camera,
                    targetPt,
                    ctx.frameSequence,
                    req.entity->connection_epoch,
                    ctx.liveRayScene,
                    req.entityKey,
                    req.entity->actor_generation,
                    req.boneId,
                    req.entity->native_hitboxes.tick,
                    ctx.worldRayMask,
                    req.maxAgeMs,
                    req.submitBrokerQuery,
                    req.entity->body_authority_revision);
                confIn.hasUnicornVerdict = true;
            }

            const auto confOut = HybridRay::ResolveHybridConfluence(confIn);
            out.staticWorldOccluded = confOut.staticWorldBlocked;
            out.dynamicWorldOccluded = confOut.dynamicWorldBlocked;
            out.barrierOccluded = confOut.barrierBlocked;
            out.hitKind = confOut.hitKind;
            out.shouldQueryUnicornDynamic = confOut.shouldQueryUnicornDynamic;
            out.allowsSelection = confOut.allowsSelection;
            out.allowsAutoFire = confOut.allowsAutoFire;

            out.ray.sceneEpoch = ctx.liveRayScene != 0
                ? ctx.liveRayScene
                : embree.Metadata().sceneGeneration;
            out.ray.bodyAuthorityRevision = req.entity->body_authority_revision;
            out.ray.world = confOut.decision.world;
            out.ray.ageMs = confOut.decision.ageMs;
            out.ray.latencyUs = confOut.decision.latencyUs;
            out.ray.completedAtUs = confOut.decision.completedAtUs;
            out.ray.fraction = confOut.decision.fraction;
            out.ray.hitPosX = confOut.decision.hitPosX;
            out.ray.hitPosY = confOut.decision.hitPosY;
            out.ray.hitPosZ = confOut.decision.hitPosZ;
            out.ray.hasHitPosition = confOut.decision.hasHitPosition;
            out.ray.hitNormalX = confOut.decision.hitNormalX;
            out.ray.hitNormalY = confOut.decision.hitNormalY;
            out.ray.hitNormalZ = confOut.decision.hitNormalZ;
            out.ray.hasHitNormal = confOut.decision.hasHitNormal;
            out.ray.hitFlags = confOut.decision.hitFlags;
            out.ray.hitbox = confOut.decision.hitbox;
            out.ray.hitEntityId = confOut.decision.hitEntityId;
            out.ray.staleReason = confOut.decision.staleReason;
            out.ray.segmentKind = segKind;
            out.ray.segmentIndex = staticAgg.hit ? blockedSegIdx : confOut.decision.segmentIndex;
        };

        evaluateConfluence(out.resolvedChordPlan, out.resolvedAimPoint);

        const bool nativeUsable = NativeHitboxSampleUsable(*req.entity, ctx.nowMs);

        // Behind-cover lead guard: prevent straight-line lead extrapolation past a static corner
        // from firing into open air while the target's actual bone & capsule remain behind cover.
        // Exempt multi-segment parabolic arcs (segmentCount > 1, Decision #8): an over-wall
        // ballistic arc legitimately clears a low wall even when the straight line to root is blocked.
        bool leadBlockedBehindStaticCover = false;
        if (!req.entity->Vis && !out.staticWorldOccluded &&
            out.resolvedChordPlan.segmentCount == 1 &&
            (out.resolvedAimPoint - req.rootPosition).Size() > 0.05f &&
            embree.IsSegmentOccluded(ctx.camera, req.rootPosition)) {
            bool anyCurrentEdgeVisible = false;
            if (nativeUsable) {
                const BoneWorldShapeBuffer curShapes = BuildBoneWorldShapes(
                    *req.entity, req.boneId, Vector3{},
                    req.hitboxScaleFactor, req.requireExplicitCritical);
                if (!curShapes.Empty()) {
                    const auto curMp = HybridRay::ProbeBoneMultipoints(
                        embree, ctx.camera, curShapes.Span(),
                        req.rootPosition, req.isHeadOrCritical, {}, 0.78f, false);
                    anyCurrentEdgeVisible = curMp.anyVisible;
                }
            }
            if (!anyCurrentEdgeVisible) {
                const auto rawHit = embree.TraceSegment(ctx.camera, req.rootPosition);
                leadBlockedBehindStaticCover = true;
                out.staticWorldOccluded = true;
                out.hitKind = TraceHitKind::World;
                out.ray.world = RayDecisionStatus::Occluded;
                out.ray.fraction = (rawHit.valid && rawHit.hit) ? rawHit.fraction : 0.0f;
                out.ray.staleReason = RayStaleReason::None;
                out.ray.ageMs = 0;
                out.allowsSelection = false;
                out.allowsAutoFire = false;
                out.shouldQueryUnicornDynamic = false;
                out.exposureRatioMeasured = true;
                out.multipointExposureRatio = 0.0f;
            }
        }

        // Multipoint edge sweep (when center blocked) + true exposure ratio measurement
        // (fixing P0 inversion where visible bone centers previously reported 0.0f).
        HybridRay::DynamicBarrierCheckFn mpBarrierFn{};
        if (ctx.barrierPolicy == BarrierPolicy::WaitBarrierDrop && ctx.analyticBarrierBlockedFn) {
            mpBarrierFn = ctx.analyticBarrierBlockedFn;
        }

        if (out.staticWorldOccluded && !leadBlockedBehindStaticCover &&
            out.resolvedChordPlan.segmentCount == 1 && nativeUsable) {
            const BoneWorldShapeBuffer boneShapes = BuildBoneWorldShapes(
                *req.entity, req.boneId, req.shapeExtraDisplacement,
                req.hitboxScaleFactor, req.requireExplicitCritical);
            if (!boneShapes.Empty()) {
                const auto mp = HybridRay::ProbeBoneMultipoints(
                    embree, ctx.camera, boneShapes.Span(),
                    out.resolvedAimPoint, req.isHeadOrCritical, mpBarrierFn, 0.78f, false);
                out.exposureRatioMeasured = mp.testedPoints > 0;
                out.multipointExposureRatio = mp.ExposureRatio();
                if (mp.anyVisible) {
                    out.resolvedAimPoint = mp.bestAimPoint;
                    out.resolvedChordPlan.impactPoint = mp.bestAimPoint;
                    out.resolvedChordPlan.segments[0] = {ctx.camera, mp.bestAimPoint};
                    out.usedMultipointEdge = mp.usedEdgePoint;
                    evaluateConfluence(out.resolvedChordPlan, out.resolvedAimPoint);
                }
            } else {
                out.exposureRatioMeasured = true;
                out.multipointExposureRatio = 0.0f;
            }
        } else if (!out.staticWorldOccluded) {
            // Bone center is static-clear. Perform full 8-wide SIMD multipoint exposure scan
            // for Top-1 (or explicitly requested) candidates so near-cover exposure is accurate;
            // otherwise report 1.0f (never inverted 0.0f!).
            if ((req.isTop1Candidate || req.measureFullExposure) &&
                out.resolvedChordPlan.segmentCount == 1 && nativeUsable) {
                const BoneWorldShapeBuffer boneShapes = BuildBoneWorldShapes(
                    *req.entity, req.boneId, req.shapeExtraDisplacement,
                    req.hitboxScaleFactor, req.requireExplicitCritical);
                if (!boneShapes.Empty()) {
                    const auto mp = HybridRay::ProbeBoneMultipoints(
                        embree, ctx.camera, boneShapes.Span(),
                        out.resolvedAimPoint, req.isHeadOrCritical, mpBarrierFn, 0.78f,
                        /*scanAllForExposureRatio=*/true);
                    out.exposureRatioMeasured = mp.testedPoints > 0;
                    out.multipointExposureRatio = mp.testedPoints > 0 ? mp.ExposureRatio() : 1.0f;
                } else {
                    out.exposureRatioMeasured = true;
                    out.multipointExposureRatio = 1.0f;
                }
            } else {
                out.exposureRatioMeasured = true;
                out.multipointExposureRatio = 1.0f;
            }
        }

        if (out.allowsSelection && out.ray.WorldClear() &&
            ctx.barrierPolicy == BarrierPolicy::WaitBarrierDrop) {
            UniCoreRayProvider::EvaluateBarrierOverlay(ctx, req, out);
        }

        return out.allowsSelection;
    }

    PreAimCornerResult ResolvePreAimCorner(const FrameContext& ctx,
                                           const PreAimCornerRequest& req) const noexcept override {
        PreAimCornerResult res{};
        const bool barrierPreAim = req.seedHitKind == TraceHitKind::Barrier;
        const bool dynamicWorldPreAim = req.seedHitKind == TraceHitKind::DynamicWorld;
        const bool useEmbreeCorner = ctx.EmbreeStaticReady() && !barrierPreAim && !dynamicWorldPreAim;

        if (!useEmbreeCorner || !ctx.cameraValid) {
            static const UniCoreRayProvider fallbackRay{};
            return fallbackRay.ResolvePreAimCorner(ctx, req);
        }

        // Throttle synchronous Embree corner probes while PreAimPhase::Parked (~25ms).
        if (req.tracker != nullptr && !req.tracker->ShouldRefreshDirectCornerEstimate(ctx.now64Ms)) {
            res.handledSynchronously = true;
            res.usedCachedThrottled = true;
            res.cornerFound = req.tracker->HasParkPoint();
            res.peekDistanceMeters = req.tracker->PeekDistanceMeters();
            res.timeToVisibleSec = req.tracker->TimeToVisibleSec();
            res.peekSide = req.tracker->CurrentPeekSide();
            res.peekDirection = req.tracker->LateralDir();
            res.parkPoint = req.tracker->ParkPoint();
            res.blockingWallNormal = req.tracker->BlockingWallNormal();
            res.hasBlockingWallNormal = req.tracker->HasBlockingWallNormal();
            return res;
        }

        HybridRay::PeekCornerConfig peekCfg{};
        if (std::isfinite(req.maxFanWidthMeters) && req.maxFanWidthMeters >= 0.5f) {
            peekCfg.maxLateralSearchMeters = std::clamp(req.maxFanWidthMeters, 0.5f, 8.0f);
        }

        const auto peekEst = HybridRay::EstimatePeekCornerDistance(
            *ctx.embreeScene, ctx.camera, req.targetPos,
            req.targetVelocity, ctx.cameraForward, peekCfg);

        res.targetAlreadyVisible = peekEst.targetAlreadyVisible;
        if (!peekEst.targetAlreadyVisible) {
            res.handledSynchronously = true;
            res.cornerFound = peekEst.cornerFound;
            res.peekDistanceMeters = peekEst.distanceToVisibleMeters;
            res.timeToVisibleSec = peekEst.timeToVisibleSec;
            res.peekSide = peekEst.bestSide;
            res.peekDirection = peekEst.peekDirection;
            res.parkPoint = peekEst.parkPoint;
            res.blockingWallNormal = peekEst.blockingWallNormal;
            res.hasBlockingWallNormal = peekEst.hasBlockingWallNormal;
            if (req.tracker != nullptr) {
                req.tracker->ApplyDirectCornerEstimate(
                    peekEst.cornerFound,
                    peekEst.parkPoint,
                    peekEst.peekDirection,
                    peekEst.distanceToVisibleMeters,
                    peekEst.timeToVisibleSec,
                    ctx.now64Ms,
                    peekEst.bestSide,
                    peekEst.blockingWallNormal,
                    peekEst.hasBlockingWallNormal);
            }
            return res;
        }

        // Target is static-clear in Embree yet in PreAim -> dynamic occluder; defer to Unicorn EdgeFan.
        res.needsEdgeFan = ctx.UnicornReady();
        return res;
    }
};

}  // namespace OW::Visibility
