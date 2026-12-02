#pragma once

#include "Game/visibility/VisibilityProvider.hpp"

namespace OW::Visibility {

// Mode 1 (Vision): Entity Vis + ContourService exposure-first fallback when entity.Vis == false.
// Zero UniCore rays, zero Embree BVH queries.
class VisionContourProvider final : public IVisibilityProvider {
public:
    ProviderKind Kind() const noexcept override { return ProviderKind::Vision; }
    const char* Name() const noexcept override { return "Vision"; }

    VisibilityCapabilities Capabilities(const FrameContext&) const noexcept override {
        return ResolveModeVisibilityCapabilities(VisibilityPolicy::Vision);
    }

    bool UsesContourFallback(const FrameContext&,
                             const c_entity& entity) const noexcept override {
        return !entity.Vis;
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

        if (!req.entity) {
            out.hitKind = TraceHitKind::Unknown;
            return false;
        }

        if (req.contourFallbackActive) {
            const bool exposed = req.contourObservation.evidence.exposed &&
                req.contourObservation.evidence.fresh;
            out.ray.world = exposed ? RayDecisionStatus::Clear : RayDecisionStatus::Occluded;
            out.hitKind = exposed ? TraceHitKind::None : TraceHitKind::World;
            out.allowsSelection = exposed;
            out.allowsAutoFire = exposed;
            return exposed;
        }

        if (out.ray.actor == RayDecisionStatus::Miss) {
            out.hitKind = TraceHitKind::Unknown;
            return false;
        }

        if (ctx.ignoreInvisible && !req.entity->Vis && !req.bypassNativeVis) {
            out.ray.world = RayDecisionStatus::Occluded;
            out.hitKind = TraceHitKind::World;
            return false;
        }

        out.ray.world = RayDecisionStatus::Clear;
        out.ray.fraction = 1.0f;
        out.hitKind = TraceHitKind::None;

        // Vision (Contour) mode intentionally omits spatial barrier checks (pixel contours
        // remain visible through translucent barriers, and Aim/Trigger UI hides BarrierPolicy
        // in Vision mode to keep runtime behavior aligned with visible controls).
        out.allowsSelection = true;
        out.allowsAutoFire = true;
        return true;
    }
};

}  // namespace OW::Visibility
