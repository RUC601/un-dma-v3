#pragma once

#include <algorithm>
#include <cstdint>

namespace OW {

// 1. Guidance target selection policy: determines where guidanceAimPoint pulls.
enum class AimPriority : uint8_t {
    HeadOnly = 0,       // Strict head (or explicit native critical shape)
    HeadThenBody,       // Head -> Neck -> Chest -> Pelvis (hard cutoff at torso core unless execute fallback)
    NeckSpread,         // Neck / upper chest center for shotguns / recoil climb weapons
    BodyCenter,         // Always torso center (Chest / Pelvis), never dragged to hands/feet
    NearestHitbox,      // Closest valid hitbox within allowed mask (local peek / execute finish)
};

// 2. Hit acceptance policy: determines when Trigger / Flick / MagneticTrigger may fire.
enum class HitAcceptance : uint8_t {
    SelectedOnly = 0,   // Fire only when crosshair hits the selected guidance part (or critical shape)
    AnyValidHitbox,     // Fire when crosshair hits any valid hitbox in acceptanceMask
};

enum class VisibilityTier : uint8_t {
    Ignored = 0,
    PreAim,             // Behind wall/barrier pre-aim hold: one-shot park then hands-off, fire forbidden
    Engageable,         // Confirmed hittable: full tracking / flick / fire after reaction gate
};

enum class PreAimPhase : uint8_t {
    None = 0,
    Positioning,        // Probing edge fan and executing one-shot park to wall edge
    Parked,             // Parked at wall edge (or no edge found): 100% hands-off
};

enum class BarrierPolicy : uint8_t {
    IgnoreBarrier = 0,  // Ordinary/shield-break slots: do not query barrier mask
    WaitBarrierDrop,    // Sniper/peek slots: barrier occlusion enters PreAim until shield drops
};

enum class TransitionKind : uint8_t {
    None = 0,
    Hold,               // Same entity and same guidance bone as previous frame
    BoneFallback,       // Same entity, guidance bone switched (e.g. Head -> Chest)
    PeekEmerge,         // Same entity transitioned from PreAim/Ignored to Engageable
    TargetSwitch,       // Switched to a different entity
};

enum class TraceHitKind : uint8_t {
    Unknown = 0,
    None,               // Clear path
    World,              // Blocked by static world geometry / terrain
    Barrier,            // Blocked by dynamic barrier (shield_blocks_fire)
    Actor,              // Blocked by another actor body
    DynamicWorld,       // Blocked by runtime dynamic world collider (door / payload / Mei wall)
};

enum class InputStance : uint8_t {
    ActiveDrag = 0,     // Active human camera residual present (or committed target active)
    IdleHold,           // Physically stationary 150-250ms with no locked target: FOV shrinks
};

// Stage 2 consolidated visibility verification policy (§2, §6.3, Hybrid Embree).
enum class VisibilityPolicy : uint8_t {
    Lite = 0,                       // Entity Vis + local native Hitbox only (zero ray, zero capture)
    Vision,                         // Entity Vis + ContourService exposure-first fallback when Vis==false
    RayWorld,                       // Async TraceCache + 6-engine VisionProbe (world geometry mask)
    RayWorldAndBarrier,             // Async TraceCache + 6-engine VisionProbe (world + Slot 3 barrier mask)
    HybridEmbreeWorld,              // Embree 4 CPU static world + UniCore dynamic colliders (doors/payloads)
    HybridEmbreeWorldAndBarrier,    // Embree 4 CPU static world + UniCore dynamic colliders + barrier layer
};

enum class PeekSide : uint8_t {
    None = 0,
    Left,
    Right,
    VelocityHeading,
    VerticalCrest,
};

// Read-only Stage 2 visibility capability contract attached to TargetSolution / TargetCandidate.
// Downstream L2/L3/L4 consumers inspect these capabilities instead of switching on ActiveRayBackend().
struct VisibilityCapabilities {
    bool perBoneOcclusion = false;      // Per-bone occlusion verification (Ray / HybridEmbree)
    bool leakShotMode = false;          // Multi-bone / limb leak-shot fallback when core bones occluded
    bool cornerGeometry = false;        // Wall-edge corner geometry (EdgeFan or Embree bisection)
    bool dynamicColliderCheck = false;  // Dynamic collider check (doors / payloads / Mei wall via UniCore)
    bool staticWorldQuery = false;      // Synchronous static world BVH query (Embree 4 CPU)
    bool multipointExposure = false;    // Capsule multipoint edge sweep & exposure ratio measurement
    bool contourFallback = false;       // 2D ContourService exposure fallback (Vision mode)

    constexpr bool operator==(const VisibilityCapabilities&) const noexcept = default;
};

// Intrinsic capabilities advertised by a VisibilityPolicy (mode-level contract).
inline constexpr VisibilityCapabilities ResolveModeVisibilityCapabilities(VisibilityPolicy policy) noexcept
{
    VisibilityCapabilities caps{};
    switch (policy) {
    case VisibilityPolicy::Lite:
        break;
    case VisibilityPolicy::Vision:
        caps.contourFallback = true;
        break;
    case VisibilityPolicy::RayWorld:
    case VisibilityPolicy::RayWorldAndBarrier:
        caps.perBoneOcclusion = true;
        caps.leakShotMode = true;
        caps.cornerGeometry = true;
        caps.dynamicColliderCheck = true;
        break;
    case VisibilityPolicy::HybridEmbreeWorld:
    case VisibilityPolicy::HybridEmbreeWorldAndBarrier:
        caps.perBoneOcclusion = true;
        caps.leakShotMode = true;
        caps.cornerGeometry = true;
        caps.dynamicColliderCheck = true;
        caps.staticWorldQuery = true;
        caps.multipointExposure = true;
        break;
    }
    return caps;
}

// Runtime-resolved capabilities reflecting live Embree map & UniCore service readiness.
inline constexpr VisibilityCapabilities ResolveRuntimeVisibilityCapabilities(
    VisibilityPolicy policy,
    bool embreeStaticReady,
    bool unicornServiceReady) noexcept
{
    VisibilityCapabilities caps{};
    switch (policy) {
    case VisibilityPolicy::Lite:
        break;
    case VisibilityPolicy::Vision:
        caps.contourFallback = true;
        break;
    case VisibilityPolicy::RayWorld:
    case VisibilityPolicy::RayWorldAndBarrier:
        if (unicornServiceReady) {
            caps.perBoneOcclusion = true;
            caps.leakShotMode = true;
            caps.cornerGeometry = true;
            caps.dynamicColliderCheck = true;
        }
        break;
    case VisibilityPolicy::HybridEmbreeWorld:
    case VisibilityPolicy::HybridEmbreeWorldAndBarrier:
        caps.staticWorldQuery = embreeStaticReady;
        caps.multipointExposure = embreeStaticReady;
        caps.dynamicColliderCheck = unicornServiceReady;
        caps.perBoneOcclusion = embreeStaticReady || unicornServiceReady;
        caps.leakShotMode = embreeStaticReady || unicornServiceReady;
        caps.cornerGeometry = embreeStaticReady || unicornServiceReady;
        break;
    }
    return caps;
}

inline constexpr const char* PeekSideName(PeekSide side) noexcept
{
    switch (side) {
    case PeekSide::None: return "none";
    case PeekSide::Left: return "left";
    case PeekSide::Right: return "right";
    case PeekSide::VelocityHeading: return "velocity_heading";
    case PeekSide::VerticalCrest: return "vertical_crest";
    }
    return "none";
}

// Pluggable Stage 1/2 role utility mode (§4.2, Phase 3).
enum class RoleUtilityMode : uint8_t {
    Auto = 0,               // Activate built-in hero plugin matching local hero (e.g. Smart Ana)
    Off,                    // Disable role utility plugins (roleUtility = 0)
    SmartAna,               // Explicitly enable Smart Ana (ally low-HP crisis vs enemy execute)
};

inline constexpr int kAimPriorityCount = 5;
inline constexpr int kHitAcceptanceCount = 2;
inline constexpr int kBarrierPolicyCount = 2;
inline constexpr int kVisibilityPolicyCount = 6;
inline constexpr int kRoleUtilityModeCount = 3;

// Render-slot bitmasks matching Plexies20260609::kRenderSkeletonHitboxBones (16 active slots):
// 0=Head, 1=Neck, 2=Chest, 3=Pelvis,
// 4..7=L/R Shoulder & Elbow, 8..11=L/R Knee & Shank, 12..13=L/R Hand, 14..15=L/R Ankle/Foot.
inline constexpr uint32_t kCoreRenderSlotMask =
    (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3);
inline constexpr uint32_t kUpperLimbRenderSlotMask =
    (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 12) | (1u << 13);
inline constexpr uint32_t kLowerLegRenderSlotMask =
    (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 14) | (1u << 15);
inline constexpr uint32_t kLimbRenderSlotMask =
    kUpperLimbRenderSlotMask | kLowerLegRenderSlotMask;
inline constexpr uint32_t kAllActiveRenderSlotMask =
    kCoreRenderSlotMask | kLimbRenderSlotMask;

inline constexpr AimPriority ClampAimPriority(int value) noexcept
{
    return static_cast<AimPriority>(std::clamp(value, 0, kAimPriorityCount - 1));
}

inline constexpr HitAcceptance ClampHitAcceptance(int value) noexcept
{
    return static_cast<HitAcceptance>(std::clamp(value, 0, kHitAcceptanceCount - 1));
}

inline constexpr BarrierPolicy ClampBarrierPolicy(int value) noexcept
{
    return static_cast<BarrierPolicy>(std::clamp(value, 0, kBarrierPolicyCount - 1));
}

inline constexpr VisibilityPolicy ClampVisibilityPolicy(int value) noexcept
{
    return static_cast<VisibilityPolicy>(std::clamp(value, 0, kVisibilityPolicyCount - 1));
}

inline constexpr RoleUtilityMode ClampRoleUtilityMode(int value) noexcept
{
    return static_cast<RoleUtilityMode>(std::clamp(value, 0, kRoleUtilityModeCount - 1));
}

// Consolidates the explicit 4-state global visibility mode (0=Lite, 1=Vision, 2=Ray,
// 3=HybridEmbree), per-slot BarrierPolicy, and profile barrier-mask availability into the single
// authoritative VisibilityPolicy (§2, §6.3). The four modes are strictly mutually exclusive:
//   0 (Lite):         Entity Vis + local native Hitbox only (no contour, no ray, no Embree)
//   1 (Vision):       Entity Vis + global Contour exposure fallback (Aim + Trigger, no ray)
//   2 (Ray):          UniCore 6-engine async ray (+ Slot 3 barrier when WaitBarrierDrop & mask != 0)
//   3 (HybridEmbree): Embree 4 CPU static world + UniCore dynamic colliders (+ barrier layer)
inline constexpr VisibilityPolicy ResolveVisibilityPolicyFromMode(int visibilityMode,
                                                                  BarrierPolicy barrierPolicy,
                                                                  uint64_t barrierMask) noexcept
{
    if (visibilityMode == 3) {
        if (barrierPolicy == BarrierPolicy::WaitBarrierDrop && barrierMask != 0)
            return VisibilityPolicy::HybridEmbreeWorldAndBarrier;
        return VisibilityPolicy::HybridEmbreeWorld;
    }
    if (visibilityMode == 2) {
        if (barrierPolicy == BarrierPolicy::WaitBarrierDrop && barrierMask != 0)
            return VisibilityPolicy::RayWorldAndBarrier;
        return VisibilityPolicy::RayWorld;
    }
    if (visibilityMode == 1)
        return VisibilityPolicy::Vision;
    return VisibilityPolicy::Lite;
}

inline constexpr bool IsEngineBarrierPolicy(VisibilityPolicy policy) noexcept
{
    return policy == VisibilityPolicy::RayWorldAndBarrier ||
           policy == VisibilityPolicy::HybridEmbreeWorldAndBarrier;
}

inline constexpr bool IsHybridEmbreePolicy(VisibilityPolicy policy) noexcept
{
    return policy == VisibilityPolicy::HybridEmbreeWorld ||
           policy == VisibilityPolicy::HybridEmbreeWorldAndBarrier;
}

inline constexpr bool IsRayVisibilityPolicy(VisibilityPolicy policy) noexcept
{
    return policy == VisibilityPolicy::RayWorld ||
           policy == VisibilityPolicy::RayWorldAndBarrier ||
           policy == VisibilityPolicy::HybridEmbreeWorld ||
           policy == VisibilityPolicy::HybridEmbreeWorldAndBarrier;
}

// Legacy 2-state rayDecisionPolicy (0=NativeOnly, 1=Hybrid) + contourEnabled projection.
inline constexpr VisibilityPolicy ResolveVisibilityPolicy(int rayDecisionPolicy,
                                                          bool contourEnabled,
                                                          BarrierPolicy barrierPolicy,
                                                          uint64_t barrierMask) noexcept
{
    const int mode = (rayDecisionPolicy == 1) ? 2 : (contourEnabled ? 1 : 0);
    return ResolveVisibilityPolicyFromMode(mode, barrierPolicy, barrierMask);
}

inline constexpr const char* AimPriorityName(AimPriority priority) noexcept
{
    switch (priority) {
    case AimPriority::HeadOnly: return "HeadOnly";
    case AimPriority::HeadThenBody: return "HeadThenBody";
    case AimPriority::NeckSpread: return "NeckSpread";
    case AimPriority::BodyCenter: return "BodyCenter";
    case AimPriority::NearestHitbox: return "NearestHitbox";
    }
    return "HeadThenBody";
}

inline constexpr const char* HitAcceptanceName(HitAcceptance acceptance) noexcept
{
    switch (acceptance) {
    case HitAcceptance::SelectedOnly: return "SelectedOnly";
    case HitAcceptance::AnyValidHitbox: return "AnyValidHitbox";
    }
    return "SelectedOnly";
}

inline constexpr const char* VisibilityTierName(VisibilityTier tier) noexcept
{
    switch (tier) {
    case VisibilityTier::Ignored: return "Ignored";
    case VisibilityTier::PreAim: return "PreAim";
    case VisibilityTier::Engageable: return "Engageable";
    }
    return "Ignored";
}

inline constexpr const char* TransitionKindName(TransitionKind kind) noexcept
{
    switch (kind) {
    case TransitionKind::None: return "None";
    case TransitionKind::Hold: return "Hold";
    case TransitionKind::BoneFallback: return "BoneFallback";
    case TransitionKind::PeekEmerge: return "PeekEmerge";
    case TransitionKind::TargetSwitch: return "TargetSwitch";
    }
    return "None";
}

inline constexpr const char* TraceHitKindName(TraceHitKind kind) noexcept
{
    switch (kind) {
    case TraceHitKind::Unknown: return "Unknown";
    case TraceHitKind::None: return "None";
    case TraceHitKind::World: return "World";
    case TraceHitKind::Barrier: return "Barrier";
    case TraceHitKind::Actor: return "Actor";
    case TraceHitKind::DynamicWorld: return "DynamicWorld";
    }
    return "Unknown";
}

inline constexpr const char* InputStanceName(InputStance stance) noexcept
{
    switch (stance) {
    case InputStance::ActiveDrag: return "ActiveDrag";
    case InputStance::IdleHold: return "IdleHold";
    }
    return "ActiveDrag";
}

inline constexpr const char* BarrierPolicyName(BarrierPolicy policy) noexcept
{
    switch (policy) {
    case BarrierPolicy::IgnoreBarrier: return "IgnoreBarrier";
    case BarrierPolicy::WaitBarrierDrop: return "WaitBarrierDrop";
    }
    return "IgnoreBarrier";
}

inline constexpr const char* VisibilityPolicyName(VisibilityPolicy policy) noexcept
{
    switch (policy) {
    case VisibilityPolicy::Lite: return "Lite";
    case VisibilityPolicy::Vision: return "Vision";
    case VisibilityPolicy::RayWorld: return "Ray[World]";
    case VisibilityPolicy::RayWorldAndBarrier: return "Ray[World+Barrier]";
    case VisibilityPolicy::HybridEmbreeWorld: return "Hybrid[Embree+UniCore]";
    case VisibilityPolicy::HybridEmbreeWorldAndBarrier: return "Hybrid[Embree+UniCore+Barrier]";
    }
    return "Lite";
}

inline constexpr const char* RoleUtilityModeName(RoleUtilityMode mode) noexcept
{
    switch (mode) {
    case RoleUtilityMode::Auto: return "Auto";
    case RoleUtilityMode::Off: return "Off";
    case RoleUtilityMode::SmartAna: return "SmartAna";
    }
    return "Auto";
}

} // namespace OW
