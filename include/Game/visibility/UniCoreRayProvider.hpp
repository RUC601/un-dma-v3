#pragma once

#include "Game/visibility/VisibilityProvider.hpp"

namespace OW::Visibility {

// Mode 2 (Ray / UniCore): Async TraceCache + 6-engine VisionProbe (world + optional Slot 3 barrier)
// with 6-ray EdgeFan corner geometry.
class UniCoreRayProvider final : public IVisibilityProvider {
public:
    ProviderKind Kind() const noexcept override { return ProviderKind::UniCoreRay; }
    const char* Name() const noexcept override { return "UniCoreRay"; }

    VisibilityCapabilities Capabilities(const FrameContext& ctx) const noexcept override {
        return ResolveRuntimeVisibilityCapabilities(
            ctx.policy, /*embreeStaticReady=*/false, ctx.UnicornReady());
    }

    bool ShouldScheduleUnicornBatch(const FrameContext& ctx) const noexcept override {
        return ctx.UnicornReady();
    }

    bool EvaluateBoneVisibility(const FrameContext& ctx,
                                const BoneVisibilityRequest& req,
                                BoneVisibilityResult& out) const noexcept override {
        out = BoneVisibilityResult{};
        out.ray = req.baseActorDecision;
        out.resolvedAimPoint = req.resolvedAimPoint;
        out.resolvedChordPlan = req.chordPlan;
        out.exposureRatioMeasured = false;
        out.multipointExposureRatio = 0.0f;

        if (!req.entity || out.ray.actor == RayDecisionStatus::Miss) {
            out.hitKind = TraceHitKind::Unknown;
            return false;
        }

        if (!ctx.UnicornReady()) {
            out.ray.world = RayDecisionStatus::Invalid;
            out.hitKind = TraceHitKind::Unknown;
            return false;
        }

        out.shouldQueryUnicornDynamic = true;
        out.ray.sceneEpoch = ctx.liveRayScene;
        out.ray.bodyAuthorityRevision = req.entity->body_authority_revision;

        const RayDecision worldVerdict = TrajectoryRay::EvaluateParabolicBrokerDecision(
            *ctx.broker,
            &req.chordPlan,
            ctx.camera,
            req.resolvedAimPoint,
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

        out.ray.world = worldVerdict.world;
        out.ray.ageMs = worldVerdict.ageMs;
        out.ray.latencyUs = worldVerdict.latencyUs;
        out.ray.completedAtUs = worldVerdict.completedAtUs;
        out.ray.fraction = worldVerdict.fraction;
        out.ray.hitPosX = worldVerdict.hitPosX;
        out.ray.hitPosY = worldVerdict.hitPosY;
        out.ray.hitPosZ = worldVerdict.hitPosZ;
        out.ray.hasHitPosition = worldVerdict.hasHitPosition;
        out.ray.hitNormalX = worldVerdict.hitNormalX;
        out.ray.hitNormalY = worldVerdict.hitNormalY;
        out.ray.hitNormalZ = worldVerdict.hitNormalZ;
        out.ray.hasHitNormal = worldVerdict.hasHitNormal;
        out.ray.hitFlags = worldVerdict.hitFlags;
        out.ray.hitbox = worldVerdict.hitbox;
        out.ray.hitEntityId = worldVerdict.hitEntityId;
        out.ray.staleReason = worldVerdict.staleReason;
        out.ray.segmentKind = worldVerdict.segmentKind;
        out.ray.segmentIndex = worldVerdict.segmentIndex;

        if (out.ray.world == RayDecisionStatus::Occluded) {
            out.hitKind = TraceHitKind::World;
            return false;
        }
        if (out.ray.world != RayDecisionStatus::Clear || !out.ray.Fresh(req.maxAgeMs)) {
            out.hitKind = TraceHitKind::Unknown;
            return false;
        }

        out.hitKind = TraceHitKind::None;
        out.allowsSelection = true;
        out.allowsAutoFire = true;

        if (ctx.barrierPolicy == BarrierPolicy::WaitBarrierDrop) {
            EvaluateBarrierOverlay(ctx, req, out);
        }
        return out.allowsSelection;
    }

    PreAimCornerResult ResolvePreAimCorner(const FrameContext& ctx,
                                           const PreAimCornerRequest& req) const noexcept override {
        PreAimCornerResult res{};
        const bool barrierPreAim = req.seedHitKind == TraceHitKind::Barrier;
        res.needsEdgeFan = !barrierPreAim && ctx.UnicornReady() && ctx.cameraValid;
        if (req.tracker && req.tracker->HasBlockingWallNormal()) {
            res.blockingWallNormal = req.tracker->BlockingWallNormal();
            res.hasBlockingWallNormal = true;
        }
        return res;
    }

    // Shared Slot 3 engine barrier + analytic barrier evaluation for Ray and HybridEmbree modes.
    static void EvaluateBarrierOverlay(const FrameContext& ctx,
                                       const BoneVisibilityRequest& req,
                                       BoneVisibilityResult& out) noexcept {
        bool engineBarrierBlocked = false;
        bool engineBarrierActive = false;
        if (IsEngineBarrierPolicy(ctx.policy) && ctx.UnicornReady() && ctx.barrierRayMask != 0) {
            const auto barrierEval = TrajectoryRay::EvaluateBarrierLayerDecision(
                *ctx.broker,
                ctx.policy,
                ctx.barrierPolicy,
                ctx.barrierRayMask,
                true,
                ctx.camera,
                out.resolvedChordPlan.impactPoint,
                ctx.frameSequence,
                req.entity->connection_epoch,
                ctx.liveRayScene,
                req.entityKey,
                req.entity->actor_generation,
                req.boneId,
                req.entity->native_hitboxes.tick,
                req.maxAgeMs,
                req.submitBrokerQuery,
                req.entity->body_authority_revision);
            if (barrierEval.barrierActive) {
                engineBarrierActive = true;
                out.ray.barrierCheckRequired = true;
                out.ray.barrier = barrierEval.barrierDecision.world;
                out.ray.barrierAgeMs = barrierEval.barrierDecision.ageMs;
                out.slot3BarrierQuery = barrierEval.slot3Query;
                out.slot3BarrierUrgent = barrierEval.slot3Urgent;
                if (barrierEval.barrierBlocked) {
                    engineBarrierBlocked = true;
                    out.barrierOccluded = true;
                    out.hitKind = TraceHitKind::Barrier;
                    out.allowsSelection = false;
                    out.allowsAutoFire = false;
                } else if (barrierEval.barrierClear) {
                    out.hitKind = TraceHitKind::None;
                } else {
                    out.hitKind = TraceHitKind::Unknown;
                    out.allowsAutoFire = false;
                }
            }
        }

        if (!engineBarrierBlocked) {
            const bool geoBlocked = ctx.analyticBarrierBlockedFn &&
                ctx.analyticBarrierBlockedFn(ctx.camera, out.resolvedChordPlan.impactPoint);
            if (geoBlocked) {
                out.ray.barrierCheckRequired = true;
                out.ray.barrier = RayDecisionStatus::Occluded;
                out.ray.barrierAgeMs = 0;
                out.barrierOccluded = true;
                out.hitKind = TraceHitKind::Barrier;
                out.allowsSelection = false;
                out.allowsAutoFire = false;
            } else if (!engineBarrierActive) {
                out.ray.barrierCheckRequired = true;
                out.ray.barrier = RayDecisionStatus::Clear;
                out.ray.barrierAgeMs = 0;
                out.hitKind = TraceHitKind::None;
            }
        }
    }
};

}  // namespace OW::Visibility
