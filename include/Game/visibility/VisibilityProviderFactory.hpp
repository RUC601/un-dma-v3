#pragma once

#include "Game/visibility/BoneWorldShapes.hpp"
#include "Game/visibility/HybridEmbreeProvider.hpp"
#include "Game/visibility/LiteVisibilityProvider.hpp"
#include "Game/visibility/UniCoreRayProvider.hpp"
#include "Game/visibility/VisionContourProvider.hpp"
#include "Game/visibility/VisibilityProvider.hpp"

namespace OW::Visibility {

// Returns the orthogonal Stage 2 visibility provider for the active visibility mode
// (0=Lite, 1=Vision, 2=UniCoreRay, 3=HybridEmbree). Stateless & zero-allocation.
inline const IVisibilityProvider& SelectVisibilityProvider(int visibilityMode) noexcept {
    static const LiteVisibilityProvider kLite{};
    static const VisionContourProvider kVision{};
    static const UniCoreRayProvider kUniCoreRay{};
    static const HybridEmbreeProvider kHybridEmbree{};

    switch (visibilityMode) {
        case 3: return kHybridEmbree;
        case 2: return kUniCoreRay;
        case 1: return kVision;
        default: return kLite;
    }
}

inline const IVisibilityProvider& SelectVisibilityProvider(VisibilityPolicy policy) noexcept {
    switch (policy) {
        case VisibilityPolicy::HybridEmbreeWorld:
        case VisibilityPolicy::HybridEmbreeWorldAndBarrier:
            return SelectVisibilityProvider(3);
        case VisibilityPolicy::RayWorld:
        case VisibilityPolicy::RayWorldAndBarrier:
            return SelectVisibilityProvider(2);
        case VisibilityPolicy::Vision:
            return SelectVisibilityProvider(1);
        case VisibilityPolicy::Lite:
        default:
            return SelectVisibilityProvider(0);
    }
}

}  // namespace OW::Visibility
