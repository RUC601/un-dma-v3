#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <optional>

#include "Game/ContourTargeting.hpp"
#include "Game/EmbreeWorldScene.hpp"
#include "Game/Entity.hpp"
#include "Game/PreAimState.hpp"
#include "Game/RayDecision.hpp"
#include "Game/RayQueryBroker.hpp"
#include "Game/TargetSolutionTypes.hpp"
#include "Game/TrajectoryRayPlanner.hpp"
#include "Utils/Types.hpp"

namespace OW::Visibility {

enum class ProviderKind : uint8_t {
    Lite = 0,
    Vision = 1,
    UniCoreRay = 2,
    HybridEmbree = 3,
};

using AnalyticBarrierFn = std::function<bool(const Vector3&, const Vector3&)>;

struct FrameContext {
    int visibilityMode = 0;
    VisibilityPolicy policy = VisibilityPolicy::Lite;
    BarrierPolicy barrierPolicy = BarrierPolicy::IgnoreBarrier;
    uint64_t frameSequence = 0;
    uint32_t nowMs = 0;
    uint64_t now64Ms = 0;
    uint64_t liveRayScene = 0;
    uint64_t worldRayMask = 0;
    uint64_t barrierRayMask = 0;
    bool unicornAttached = false;
    bool unicornSceneBound = false;
    EmbreeWorld::CompiledScenePtr embreeScene{};
    Vector3 camera{};
    Vector3 cameraForward{};
    bool cameraValid = false;
    bool ignoreInvisible = true;
    EngineTrace::RayQueryBroker* broker = nullptr;
    AnalyticBarrierFn analyticBarrierBlockedFn{};

    bool EmbreeStaticReady() const noexcept {
        return embreeScene && embreeScene->Valid();
    }

    bool UnicornReady() const noexcept {
        return unicornAttached && unicornSceneBound && liveRayScene != 0 && broker != nullptr;
    }
};

struct BoneVisibilityRequest {
    const c_entity* entity = nullptr;
    uint64_t entityKey = 0;
    int boneId = -1;
    bool requireExplicitCritical = false;
    bool isHeadOrCritical = false;
    bool isTop1Candidate = false;
    bool measureFullExposure = false;
    bool submitBrokerQuery = false;
    bool bypassNativeVis = false;
    uint32_t maxAgeMs = RayDecision::kDefaultMaxAgeMs;
    float hitboxScaleFactor = 1.0f;
    Vector3 rootPosition{};
    Vector3 resolvedAimPoint{};
    Vector3 shapeExtraDisplacement{};
    TrajectoryRay::ParabolicChordPlan chordPlan{};
    RayDecision baseActorDecision{};
    bool contourFallbackActive = false;
    Contour::Observation contourObservation{};
};

struct BoneVisibilityResult {
    RayDecision ray{};
    TraceHitKind hitKind = TraceHitKind::Unknown;
    bool staticWorldOccluded = false;
    bool dynamicWorldOccluded = false;
    bool barrierOccluded = false;
    bool usedMultipointEdge = false;
    bool exposureRatioMeasured = false;
    float multipointExposureRatio = 0.0f;
    Vector3 resolvedAimPoint{};
    TrajectoryRay::ParabolicChordPlan resolvedChordPlan{};
    bool allowsSelection = false;
    bool allowsAutoFire = false;
    bool shouldQueryUnicornDynamic = false;
    std::optional<EngineTrace::RayQueryBroker::Query> slot3BarrierQuery{};
    bool slot3BarrierUrgent = false;
};

struct PreAimCornerRequest {
    uint64_t entityKey = 0;
    uint64_t actorGeneration = 0;
    Vector3 targetPos{};
    Vector3 targetVelocity{};
    float maxFanWidthMeters = 0.0f;
    TraceHitKind seedHitKind = TraceHitKind::World;
    PreAim::PreAimTracker* tracker = nullptr;
};

struct PreAimCornerResult {
    bool handledSynchronously = false;
    bool usedCachedThrottled = false;
    bool cornerFound = false;
    bool targetAlreadyVisible = false;
    bool needsEdgeFan = false;
    float peekDistanceMeters = (std::numeric_limits<float>::infinity)();
    float timeToVisibleSec = (std::numeric_limits<float>::infinity)();
    PeekSide peekSide = PeekSide::None;
    Vector3 peekDirection{};
    Vector3 parkPoint{};
    Vector3 blockingWallNormal{};
    bool hasBlockingWallNormal = false;
};

// Shared Stage 2 visibility provider interface.
// Each of the 4 visibility modes (Lite, Vision, UniCoreRay, HybridEmbree) implements this
// orthogonal contract so Target.hpp orchestration and downstream L2/L3/L4 stages stay unified
// on TargetSolution + VisibilityCapabilities.
class IVisibilityProvider {
public:
    virtual ~IVisibilityProvider() = default;

    virtual ProviderKind Kind() const noexcept = 0;
    virtual const char* Name() const noexcept = 0;
    virtual VisibilityCapabilities Capabilities(const FrameContext& ctx) const noexcept = 0;

    virtual bool UsesContourFallback(const FrameContext& ctx,
                                     const c_entity& entity) const noexcept {
        (void)ctx;
        (void)entity;
        return false;
    }

    virtual bool ShouldScheduleUnicornBatch(const FrameContext& ctx) const noexcept {
        (void)ctx;
        return false;
    }

    virtual bool EvaluateBoneVisibility(const FrameContext& ctx,
                                        const BoneVisibilityRequest& req,
                                        BoneVisibilityResult& out) const noexcept = 0;

    virtual PreAimCornerResult ResolvePreAimCorner(const FrameContext& ctx,
                                                   const PreAimCornerRequest& req) const noexcept {
        (void)ctx;
        (void)req;
        return PreAimCornerResult{};
    }

    virtual bool ResolveGroundClip(const FrameContext& ctx,
                                   const Vector3& gcStart,
                                   const Vector3& gcEnd,
                                   std::optional<RayDecision>& outSyncDecision) const noexcept {
        (void)ctx;
        (void)gcStart;
        (void)gcEnd;
        outSyncDecision.reset();
        return false;
    }
};

}  // namespace OW::Visibility
