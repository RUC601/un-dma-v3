#pragma once

#include "Game/EmbreeWorldScene.hpp"
#include "Game/PreAimState.hpp"
#include "Game/RayDecision.hpp"
#include "Game/TargetSolutionTypes.hpp"
#include "Game/V3Raycast.hpp"
#include "Utils/Types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <span>

namespace OW::HybridRay {

// ============================================================================
// 1. Static Embree x Dynamic Collider Confluence Semantics
// ============================================================================

struct HybridConfluenceInput {
    bool embreeMapLoaded = false;
    EmbreeWorld::StaticRayHit embreeStaticHit{};

    bool unicornAttached = false;
    bool unicornSceneBound = false;
    bool hasUnicornVerdict = false;
    RayDecision unicornDecision{};

    bool barrierCheckRequired = false;       // BarrierPolicy::WaitBarrierDrop
    bool analyticBarrierBlocked = false;     // BarrierGeometry::IsSegmentBlockedByEnemyBarrier
    bool hasEngineBarrierVerdict = false;
    RayDecision engineBarrierDecision{};

    bool entityVis = false;                  // Native game entity.Vis bit
    uint32_t maxAgeMs = RayDecision::kDefaultMaxAgeMs;

    // When true and Unicorn is attached+bound, Embree StaticClear + entityVis==true allows
    // immediate tracking/selection, while auto-fire waits for fresh Unicorn dynamic confirmation.
    // When false (default), Embree StaticClear + entityVis==true confirms both static & dynamic
    // agreement (eliminating cold-start blind spots), while entityVis==false always requires
    // Unicorn dynamic confirmation to catch doors / payloads / Mei walls.
    bool requireStrictDynamicAutoFire = false;

    // Graceful degradation when Unicorn is detached/unready while an Embree map IS loaded
    // (e.g., offline simulation or temporary Unicorn outage).
    bool allowEmbreeOnlyWhenUnicornDetached = true;
};

struct HybridConfluenceResult {
    RayDecision decision{};
    TraceHitKind hitKind = TraceHitKind::Unknown;

    bool staticWorldBlocked = false;
    bool dynamicWorldBlocked = false;
    bool barrierBlocked = false;
    bool usedEmbree = false;
    bool usedUnicornFallback = false;

    // True ONLY when a Unicorn dynamic check is actually needed (Embree StaticClear or
    // map unavailable, and not already blocked by an analytic barrier). Static walls
    // short-circuit with shouldQueryUnicornDynamic == false, freeing Unicorn slots.
    bool shouldQueryUnicornDynamic = false;

    bool allowsSelection = false;
    bool allowsAutoFire = false;
};

HybridConfluenceResult ResolveHybridConfluence(const HybridConfluenceInput& in) noexcept;

// ============================================================================
// 2. Hitbox Center + Edge-Point (Multipoint) Generator & Embree Prober
// ============================================================================

inline constexpr size_t kMaxCapsuleMultipoints = 11;

enum class MultipointRole : uint8_t {
    Center = 0,
    AxisLow,
    AxisHigh,
    Left,
    Right,
    Top,
    Bottom,
    TopLeft,
    TopRight,
    BottomLeft,
    BottomRight,
};

struct CapsuleSamplePoint {
    Vector3 position{};
    MultipointRole role = MultipointRole::Center;
    float normalizedRadialOffset = 0.0f;  // 0 = on capsule axis, < 1 = strictly inside radius
    float safetyWeight = 1.0f;            // higher = closer to center / safer shot
};

struct CapsuleMultipointSet {
    std::array<CapsuleSamplePoint, kMaxCapsuleMultipoints> points{};
    size_t count = 0;
    float appliedScale = 0.0f;
};

// Generates Center + Axis + Cardinal + Diagonal edge points strictly inside an OW capsule
// using Overwatch native +Y up coordinates (adapted from KEV0143-DMA capsule multipoint).
CapsuleMultipointSet GenerateCapsuleMultipoints(const V3Raycast::WorldShape& shape,
                                                const Vector3& eyePos,
                                                bool isCriticalOrHead,
                                                float requestedScale = 0.78f,
                                                bool includeBottomDiagonals = true) noexcept;

// Verifies point lies within capsule radius (+ optional tolerance).
bool IsPointInsideWorldShape(const Vector3& point,
                             const V3Raycast::WorldShape& shape,
                             float radiusScale = 1.0f) noexcept;

struct MultipointProbeResult {
    bool anyVisible = false;
    bool centerVisible = false;
    bool usedEdgePoint = false;
    Vector3 bestAimPoint{};
    MultipointRole bestRole = MultipointRole::Center;
    int bestShapeIndex = -1;
    float bestRadialOffset = 0.0f;
    uint32_t testedPoints = 0;
    uint32_t visiblePoints = 0;
    uint32_t staticBlockedPoints = 0;
    uint32_t barrierBlockedPoints = 0;

    float ExposureRatio() const noexcept {
        return testedPoints > 0
            ? static_cast<float>(visiblePoints) / static_cast<float>(testedPoints)
            : 0.0f;
    }
};

using DynamicBarrierCheckFn = std::function<bool(const Vector3&, const Vector3&)>;

// Probes a bone's WorldShape capsule(s) against the compiled Embree static scene (+ optional
// analytic dynamic barrier callback). Tests Center first (1 ray fast-path); when Center is
// occluded, sweeps edge points with SIMD 8-wide rtcOccluded8 and selects the lowest-offset
// exposed edge point.
MultipointProbeResult ProbeBoneMultipoints(const EmbreeWorld::CompiledScene& scene,
                                           const Vector3& eyePos,
                                           std::span<const V3Raycast::WorldShape> boneShapes,
                                           const Vector3& fallbackCenter,
                                           bool isCriticalOrHead,
                                           const DynamicBarrierCheckFn& barrierBlockedFn = {},
                                           float edgeScale = 0.78f,
                                           bool scanAllForExposureRatio = false) noexcept;

// ============================================================================
// 3. Bilateral Corner / Peek-Distance Estimator (Embree CPU Bisection)
// ============================================================================

struct PeekCornerConfig {
    float maxLateralSearchMeters = 6.0f;
    float coarseStepMeters = 0.35f;
    int bisectionIterations = 8;             // 0.35m / 256 ~= 1.4mm corner accuracy
    float bodyMarginMeters = PreAim::kDefaultBodyRadiusMeters;
    bool checkTargetReachability = true;     // Rejects corners behind impassable walls
    bool probeVelocityHeading = true;        // Also probes along target's actual XZ heading
    bool probeVerticalCrest = true;          // Checks +Y jump-peek / high-ground crest
    float maxVerticalSearchMeters = 2.5f;
    float verticalStepMeters = 0.35f;
    float minSpeedForTimeEstimateMps = 0.4f;
};

using PeekSide = ::OW::PeekSide;

struct PeekSideResult {
    bool found = false;
    bool blockedByReachability = false;
    float distanceToVisibleMeters = (std::numeric_limits<float>::infinity)();
    float maxReachableMeters = 0.0f;
    Vector3 direction{};
    Vector3 exactCornerPoint{};
    Vector3 parkPoint{};
    Vector3 wallNormal{};
    bool hasWallNormal = false;
    float wallFraction = 0.0f;
};

struct PeekDistanceEstimate {
    bool targetAlreadyVisible = false;
    bool cornerFound = false;
    PeekSide bestSide = PeekSide::None;
    float distanceToVisibleMeters = (std::numeric_limits<float>::infinity)();
    float timeToVisibleSec = (std::numeric_limits<float>::infinity)();
    Vector3 peekDirection{};
    Vector3 exactCornerPoint{};
    Vector3 parkPoint{};
    Vector3 blockingWallNormal{};
    bool hasBlockingWallNormal = false;

    PeekSideResult left{};
    PeekSideResult right{};
    PeekSideResult velocitySide{};
    PeekSideResult verticalCrest{};

    uint32_t raysCast = 0;
    uint32_t elapsedUs = 0;
};

// Synchronously estimates how far an occluded target must move to become visible around
// static world cover (Left, Right, VelocityHeading, and +Y VerticalCrest), verifying target
// walkability and bisecting the exact geometric corner edge to millimeter precision.
PeekDistanceEstimate EstimatePeekCornerDistance(const EmbreeWorld::CompiledScene& scene,
                                                const Vector3& eyePos,
                                                const Vector3& targetPos,
                                                const Vector3& targetVelocity,
                                                const Vector3& cameraForward,
                                                const PeekCornerConfig& config = {}) noexcept;

using ::OW::PeekSideName;
const char* MultipointRoleName(MultipointRole role) noexcept;

}  // namespace OW::HybridRay
