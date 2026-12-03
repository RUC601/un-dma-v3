#pragma once

#include "Game/visibility/VisibilityProvider.hpp"

namespace OW::Visibility {

// Mode 0 (Lite): Entity Vis + local native hitbox + analytic dynamic barriers (WaitBarrierDrop).
// Zero contour capture, zero UniCore rays, zero Embree BVH queries.
class LiteVisibilityProvider final : public IVisibilityProvider {
public:
    ProviderKind Kind() const noexcept override { return ProviderKind::Lite; }
    const char* Name() const noexcept override { return "Lite"; }

    VisibilityCapabilities Capabilities(const FrameContext&) const noexcept override {
        return ResolveModeVisibilityCapabilities(VisibilityPolicy::Lite);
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

        if (ctx.ignoreInvisible && !req.entity->Vis && !req.bypassNativeVis) {
            out.ray.world = RayDecisionStatus::Occluded;
            out.hitKind = TraceHitKind::World;
            out.allowsSelection = false;
            out.allowsAutoFire = false;
            return false;
        }

        out.ray.world = RayDecisionStatus::Clear;
        out.ray.fraction = 1.0f;
        out.hitKind = TraceHitKind::None;

        if (ctx.barrierPolicy == BarrierPolicy::WaitBarrierDrop) {
            out.ray.barrierCheckRequired = true;
            out.ray.barrierAgeMs = 0;
            const bool blocked = ctx.analyticBarrierBlockedFn &&
                ctx.analyticBarrierBlockedFn(ctx.camera, out.resolvedChordPlan.impactPoint);
            if (blocked) {
                out.ray.barrier = RayDecisionStatus::Occluded;
                out.barrierOccluded = true;
                out.hitKind = TraceHitKind::Barrier;
                out.allowsSelection = false;
                out.allowsAutoFire = false;
                return false;
            }
            out.ray.barrier = RayDecisionStatus::Clear;
        }

        out.allowsSelection = true;
        out.allowsAutoFire = true;
        return true;
    }
};

}  // namespace OW::Visibility
