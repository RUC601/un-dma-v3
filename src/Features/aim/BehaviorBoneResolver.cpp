#include "Features/aim/BehaviorBoneResolver.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

#include "Game/BoneSlots.hpp"
#include "Game/HeroGeometrySpec.hpp"
#include "Game/ModelShapes.hpp"
#include "Game/NativeHitboxes.hpp"
#include "Game/Structs.hpp"

namespace OW::Remake {
namespace {

inline bool IsFiniteVec3(const Vector3& v) noexcept {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}

inline bool IsZeroVec3(const Vector3& v) noexcept {
    return v.X == 0.0f && v.Y == 0.0f && v.Z == 0.0f;
}

inline float Dot3(const Vector3& a, const Vector3& b) noexcept {
    return a.X * b.X + a.Y * b.Y + a.Z * b.Z;
}

inline Vector3 Cross3(const Vector3& a, const Vector3& b) noexcept {
    return {
        a.Y * b.Z - a.Z * b.Y,
        a.Z * b.X - a.X * b.Z,
        a.X * b.Y - a.Y * b.X
    };
}

inline Vector3 SafeNormalize(const Vector3& v, const Vector3& fallback) noexcept {
    const float lenSq = Dot3(v, v);
    if (!std::isfinite(lenSq) || lenSq <= 1e-10f)
        return fallback;
    const float invLen = 1.0f / std::sqrt(lenSq);
    return { v.X * invLen, v.Y * invLen, v.Z * invLen };
}

inline Vector3 ClampVec3Length(const Vector3& v, float maxLen) noexcept {
    if (!IsFiniteVec3(v) || !std::isfinite(maxLen) || maxLen <= 0.0f)
        return {};
    const float lenSq = Dot3(v, v);
    if (lenSq <= maxLen * maxLen)
        return v;
    const float inv = maxLen / std::sqrt(lenSq);
    return { v.X * inv, v.Y * inv, v.Z * inv };
}

inline Vector3 LerpVec3(const Vector3& a, const Vector3& b, float t) noexcept {
    const float s = std::clamp(t, 0.0f, 1.0f);
    return a + (b - a) * s;
}

// Render-slot indices matching Plexies20260609::kRenderSkeletonHitboxBones
inline constexpr int kSlotHead = 0;
inline constexpr int kSlotNeck = 1;
inline constexpr int kSlotChest = 2;
inline constexpr int kSlotPelvis = 3;
inline constexpr int kSlotLShoulder = 4;
inline constexpr int kSlotRShoulder = 5;
inline constexpr int kSlotLElbow = 6;
inline constexpr int kSlotRElbow = 7;
inline constexpr int kSlotLKnee = 8;
inline constexpr int kSlotRKnee = 9;
inline constexpr int kSlotLShank = 10;
inline constexpr int kSlotRShank = 11;
inline constexpr int kSlotLHand = 12;
inline constexpr int kSlotRHand = 13;
inline constexpr int kSlotLFoot = 14;
inline constexpr int kSlotRFoot = 15;

inline constexpr uint32_t SlotBit(int slot) noexcept {
    return (slot >= 0 && slot < 32) ? (1u << static_cast<uint32_t>(slot)) : 0u;
}

inline bool TryGetEntitySlotPoint(const c_entity& entity, int slot, Vector3& outPt) noexcept {
    if (slot < 0 || slot >= static_cast<int>(Plexies20260609::kSkeletonSlotCount))
        return false;
    if (static_cast<std::size_t>(slot) < entity.skeleton_bone_valid.size() &&
        entity.skeleton_bone_valid[static_cast<std::size_t>(slot)]) {
        const Vector3 p = entity.skeleton_bones[static_cast<std::size_t>(slot)];
        if (IsFiniteVec3(p) && !IsZeroVec3(p)) {
            outPt = p;
            return true;
        }
    }
    switch (slot) {
    case kSlotHead:
        if (IsFiniteVec3(entity.head_pos) && !IsZeroVec3(entity.head_pos)) {
            outPt = entity.head_pos;
            return true;
        }
        break;
    case kSlotNeck:
        if (IsFiniteVec3(entity.neck_pos) && !IsZeroVec3(entity.neck_pos)) {
            outPt = entity.neck_pos;
            return true;
        }
        break;
    case kSlotChest:
        if (IsFiniteVec3(entity.chest_pos) && !IsZeroVec3(entity.chest_pos)) {
            outPt = entity.chest_pos;
            return true;
        }
        break;
    case kSlotPelvis:
        if (IsFiniteVec3(entity.chest_pos) && !IsZeroVec3(entity.chest_pos) &&
            IsFiniteVec3(entity.pos) && !IsZeroVec3(entity.pos)) {
            outPt = LerpVec3(entity.pos, entity.chest_pos, 0.55f);
            return true;
        }
        break;
    default:
        break;
    }
    return false;
}

// Extracts transformed world capsule from native_hitboxes matching a canonical boneId, if usable.
struct WorldCapsule {
    AnchorCapsuleId id = AnchorCapsuleId::SpineUpper;
    Vector3 a{};
    Vector3 b{};
    float radius = 0.16f;
    float tMin = 0.0f;
    float tMax = 1.0f;
    int primarySlot = kSlotChest;
    int boneId = BONE_CHEST;
    bool valid = false;
    bool isCore = false;
    bool isLowerBody = false;
    bool isFootOnly = false;
};

inline bool TryExtractNativeBoneCapsule(const c_entity& entity,
                                        int requestedBoneId,
                                        bool requireCrit,
                                        Vector3& outA,
                                        Vector3& outB,
                                        float& outRadius) noexcept {
    const auto& sample = entity.native_hitboxes;
    if (!sample.world.valid || sample.shapes.empty() || sample.shapes.size() != sample.poses.size())
        return false;

    const Vector3 anchorDelta = (IsFiniteVec3(entity.pos) && IsFiniteVec3(sample.world.sampleAnchor) &&
                                 !IsZeroVec3(sample.world.sampleAnchor))
        ? (entity.pos - sample.world.sampleAnchor)
        : Vector3{};

    bool found = false;
    float bestScore = -1.0f;
    for (std::size_t i = 0; i < sample.shapes.size(); ++i) {
        const auto& shape = sample.shapes[i];
        if (!NativeShapeMatchesBoneId(shape.boneId, requestedBoneId, shape.critical, requireCrit))
            continue;
        if (!std::isfinite(shape.radius) || shape.radius <= 0.0f)
            continue;
        const auto& pose = sample.poses[i];
        const Vector3 wa = sample.world.TransformPoint(ModelShapes::Transform(shape.a, pose)) + anchorDelta;
        const Vector3 wb = sample.world.TransformPoint(ModelShapes::Transform(shape.b, pose)) + anchorDelta;
        if (!IsFiniteVec3(wa) || !IsFiniteVec3(wb))
            continue;
        const float len = wa.DistTo(wb);
        const float score = shape.radius + len * 0.5f;
        if (!found || score > bestScore) {
            found = true;
            bestScore = score;
            outA = wa;
            outB = wb;
            outRadius = shape.radius;
        }
    }
    return found;
}

inline TargetLocalFrame BuildTargetLocalFrame(const c_entity& entity,
                                              const Vector3& cameraPos,
                                              const Vector3& fallbackAnchor) noexcept {
    TargetLocalFrame frame{};
    Vector3 pelvis{}, chest{}, neck{}, head{}, lShoulder{}, rShoulder{}, lKnee{}, rKnee{};
    const bool hasPelvis = TryGetEntitySlotPoint(entity, kSlotPelvis, pelvis);
    const bool hasChest = TryGetEntitySlotPoint(entity, kSlotChest, chest);
    const bool hasNeck = TryGetEntitySlotPoint(entity, kSlotNeck, neck);
    const bool hasHead = TryGetEntitySlotPoint(entity, kSlotHead, head);
    const bool hasLShoulder = TryGetEntitySlotPoint(entity, kSlotLShoulder, lShoulder);
    const bool hasRShoulder = TryGetEntitySlotPoint(entity, kSlotRShoulder, rShoulder);
    const bool hasLKnee = TryGetEntitySlotPoint(entity, kSlotLKnee, lKnee);
    const bool hasRKnee = TryGetEntitySlotPoint(entity, kSlotRKnee, rKnee);

    if (hasPelvis) frame.origin = pelvis;
    else if (hasChest) frame.origin = chest;
    else if (IsFiniteVec3(entity.pos) && !IsZeroVec3(entity.pos)) frame.origin = entity.pos;
    else if (IsFiniteVec3(fallbackAnchor) && !IsZeroVec3(fallbackAnchor)) frame.origin = fallbackAnchor;
    else return frame;

    Vector3 upAxis{0.0f, 1.0f, 0.0f};
    if (hasPelvis && hasNeck && pelvis.DistTo(neck) > 0.05f) {
        upAxis = SafeNormalize(neck - pelvis, upAxis);
    } else if (hasPelvis && hasChest && pelvis.DistTo(chest) > 0.05f) {
        upAxis = SafeNormalize(chest - pelvis, upAxis);
    } else if (hasChest && hasHead && chest.DistTo(head) > 0.05f) {
        upAxis = SafeNormalize(head - chest, upAxis);
    }
    frame.up = upAxis;

    Vector3 rawRight{1.0f, 0.0f, 0.0f};
    bool hasRightHint = false;
    if (hasLShoulder && hasRShoulder && lShoulder.DistTo(rShoulder) > 0.05f) {
        rawRight = rShoulder - lShoulder;
        hasRightHint = true;
    } else if (hasLKnee && hasRKnee && lKnee.DistTo(rKnee) > 0.05f) {
        rawRight = rKnee - lKnee;
        hasRightHint = true;
    } else if (IsFiniteVec3(cameraPos)) {
        const Vector3 toCam = cameraPos - frame.origin;
        const Vector3 perp = Cross3(frame.up, toCam);
        if (Dot3(perp, perp) > 1e-6f) {
            rawRight = perp;
            hasRightHint = true;
        }
    }
    if (!hasRightHint) {
        rawRight = std::fabs(frame.up.X) < 0.9f ? Vector3{1.0f, 0.0f, 0.0f} : Vector3{0.0f, 0.0f, 1.0f};
    }

    // Gram-Schmidt orthonormalization
    const Vector3 orthoRight = rawRight - frame.up * Dot3(rawRight, frame.up);
    frame.right = SafeNormalize(orthoRight, Vector3{1.0f, 0.0f, 0.0f});
    frame.forward = SafeNormalize(Cross3(frame.right, frame.up), Vector3{0.0f, 0.0f, 1.0f});
    frame.right = SafeNormalize(Cross3(frame.up, frame.forward), frame.right);
    frame.valid = true;
    return frame;
}

struct RayCapsuleClosestResult {
    bool valid = false;
    float rayT = 0.0f;
    float segT = 0.0f;
    float distance = (std::numeric_limits<float>::max)();
    Vector3 pointOnRay{};
    Vector3 pointOnAxis{};
};

// Computes closest point pair between ray (origin + s*unitDir, s>=0) and clamped segment (a + t*(b-a), t in [tMin, tMax]).
inline RayCapsuleClosestResult ClosestRayToSegment(const Vector3& rayOrigin,
                                                   const Vector3& rayUnitDir,
                                                   const Vector3& segA,
                                                   const Vector3& segB,
                                                   float tMin,
                                                   float tMax) noexcept {
    RayCapsuleClosestResult res{};
    if (!IsFiniteVec3(rayOrigin) || !IsFiniteVec3(rayUnitDir) ||
        !IsFiniteVec3(segA) || !IsFiniteVec3(segB) ||
        !std::isfinite(tMin) || !std::isfinite(tMax)) {
        return res;
    }
    const float lo = std::clamp(tMin, 0.0f, 1.0f);
    const float hi = std::clamp(tMax, lo, 1.0f);
    const Vector3 p0 = segA + (segB - segA) * lo;
    const Vector3 p1 = segA + (segB - segA) * hi;
    const Vector3 u = rayUnitDir;
    const Vector3 v = p1 - p0;
    const Vector3 w0 = rayOrigin - p0;

    const float a = Dot3(u, u); // ~1.0
    const float b = Dot3(u, v);
    const float c = Dot3(v, v);
    const float d = Dot3(u, w0);
    const float e = Dot3(v, w0);
    const float denom = a * c - b * b;

    float s = 0.0f;
    float localT = 0.0f;
    if (c <= 1e-8f) {
        // Degenerate sphere segment
        localT = 0.0f;
        s = (std::max)(0.0f, -d / (std::max)(1e-8f, a));
    } else if (std::fabs(denom) <= 1e-7f) {
        // Nearly parallel
        localT = std::clamp(e / c, 0.0f, 1.0f);
        s = (std::max)(0.0f, (b * localT - d) / (std::max)(1e-8f, a));
    } else {
        s = (b * e - c * d) / denom;
        localT = (a * e - b * d) / denom;
        if (s < 0.0f) {
            s = 0.0f;
            localT = std::clamp(e / c, 0.0f, 1.0f);
        } else if (localT < 0.0f) {
            localT = 0.0f;
            s = (std::max)(0.0f, -d / (std::max)(1e-8f, a));
        } else if (localT > 1.0f) {
            localT = 1.0f;
            s = (std::max)(0.0f, (b - d) / (std::max)(1e-8f, a));
        }
    }

    res.rayT = s;
    res.segT = lo + (hi - lo) * localT;
    res.pointOnRay = rayOrigin + u * s;
    res.pointOnAxis = segA + (segB - segA) * res.segT;
    res.distance = res.pointOnRay.DistTo(res.pointOnAxis);
    res.valid = std::isfinite(res.rayT) && std::isfinite(res.segT) &&
        std::isfinite(res.distance) &&
        IsFiniteVec3(res.pointOnRay) && IsFiniteVec3(res.pointOnAxis);
    return res;
}

inline Vector3 EvaluateCapsulePointWorld(const WorldCapsule& cap,
                                         float segT,
                                         const Vector3& localRadial,
                                         const TargetLocalFrame& frame,
                                         float safeRadiusScale) noexcept {
    const float clampedT = std::clamp(segT, cap.tMin, cap.tMax);
    const Vector3 axisPt = cap.a + (cap.b - cap.a) * clampedT;
    const float safeMaxRadial = (std::max)(0.0f, cap.radius * std::clamp(safeRadiusScale, 0.50f, 1.0f));
    const Vector3 clampedLocal = ClampVec3Length(localRadial, safeMaxRadial);
    const Vector3 worldOffset =
        frame.right * clampedLocal.X +
        frame.up * clampedLocal.Y +
        frame.forward * clampedLocal.Z;
    return axisPt + worldOffset;
}

inline Vector3 WorldOffsetToFrameLocal(const Vector3& worldDelta,
                                       const TargetLocalFrame& frame) noexcept {
    return {
        Dot3(worldDelta, frame.right),
        Dot3(worldDelta, frame.up),
        Dot3(worldDelta, frame.forward)
    };
}

inline Vector3 ProjectCapsuleRadialOffsetLocal(const WorldCapsule& cap,
                                               const Vector3& worldPointOnRay,
                                               const Vector3& worldPointOnAxis,
                                               const TargetLocalFrame& frame,
                                               float safeRadiusScale) noexcept {
    Vector3 worldDelta = worldPointOnRay - worldPointOnAxis;
    const Vector3 axis = cap.b - cap.a;
    const float axisLen = axis.Size();
    if (axisLen > 1e-4f) {
        const Vector3 unitAxis = axis / axisLen;
        // Strip axial protrusion past segment endpoints so an anchor never bleeds
        // beyond [tMin, tMax] into an occluded adjacent bone (e.g. Neck -> occluded Head).
        worldDelta = worldDelta - unitAxis * Dot3(worldDelta, unitAxis);
    }
    const Vector3 rawLocal = WorldOffsetToFrameLocal(worldDelta, frame);
    return ClampVec3Length(rawLocal, cap.radius * safeRadiusScale);
}

// Fixed-size set of body capsules built strictly from entity geometry and filtered by effectiveClearSlotMask.
struct ResolvedBodyCapsules {
    static constexpr std::size_t kMaxCapsules = 12;
    std::array<WorldCapsule, kMaxCapsules> items{};
    std::size_t count = 0;

    void Push(const WorldCapsule& cap) noexcept {
        if (cap.valid && count < kMaxCapsules)
            items[count++] = cap;
    }

    const WorldCapsule* Find(AnchorCapsuleId id, int fallbackSlot = -1) const noexcept {
        for (std::size_t i = 0; i < count; ++i) {
            if (items[i].id != id)
                continue;
            if (id == AnchorCapsuleId::FallbackLimb && fallbackSlot >= 0 &&
                items[i].primarySlot != fallbackSlot) {
                continue;
            }
            return &items[i];
        }
        return nullptr;
    }
};

inline ResolvedBodyCapsules BuildVisibleBodyCapsules(const TargetSolution& solution,
                                                     const TargetLocalFrame& frame,
                                                     uint32_t clearSlotMask,
                                                     bool includePassiveLegs) noexcept {
    ResolvedBodyCapsules out{};
    const c_entity& ent = solution.entitySnapshot;
    const uint64_t heroId = ent.HeroID;

    Vector3 head{}, neck{}, chest{}, pelvis{};
    const bool hasHead = TryGetEntitySlotPoint(ent, kSlotHead, head);
    const bool hasNeck = TryGetEntitySlotPoint(ent, kSlotNeck, neck);
    const bool hasChest = TryGetEntitySlotPoint(ent, kSlotChest, chest);
    const bool hasPelvis = TryGetEntitySlotPoint(ent, kSlotPelvis, pelvis);

    const bool headClear = (clearSlotMask & SlotBit(kSlotHead)) != 0u;
    const bool neckClear = (clearSlotMask & SlotBit(kSlotNeck)) != 0u;
    const bool chestClear = (clearSlotMask & SlotBit(kSlotChest)) != 0u;
    const bool pelvisClear = (clearSlotMask & SlotBit(kSlotPelvis)) != 0u;

    // 1. Head capsule/sphere (only if slot 0 Head is clear)
    if (headClear) {
        WorldCapsule cap{};
        cap.id = AnchorCapsuleId::Head;
        cap.primarySlot = kSlotHead;
        cap.boneId = BONE_HEAD;
        cap.isCore = true;
        if (TryExtractNativeBoneCapsule(ent, BONE_HEAD, false, cap.a, cap.b, cap.radius)) {
            cap.valid = true;
        } else if (hasHead) {
            cap.a = head;
            cap.b = head;
            cap.radius = ResolveBoneHitboxRadius(heroId, BONE_HEAD, 0.15f);
            cap.valid = true;
        }
        out.Push(cap);
    }

    // 2. Continuous Spine Upper: Chest (t=0) <-> Neck (t=1)
    if ((chestClear || neckClear) && (hasChest || hasNeck)) {
        WorldCapsule cap{};
        cap.id = AnchorCapsuleId::SpineUpper;
        cap.primarySlot = chestClear ? kSlotChest : kSlotNeck;
        cap.boneId = chestClear ? BONE_CHEST : BONE_NECK;
        cap.isCore = true;
        cap.a = hasChest ? chest : (neck - frame.up * 0.22f);
        cap.b = hasNeck ? neck : (chest + frame.up * 0.22f);
        Vector3 na{}, nb{};
        float nr = 0.0f;
        const float chestR = TryExtractNativeBoneCapsule(ent, BONE_CHEST, false, na, nb, nr)
            ? nr : ResolveBoneHitboxRadius(heroId, BONE_CHEST, 0.22f);
        const float neckR = ResolveBoneHitboxRadius(heroId, BONE_NECK, 0.14f);
        cap.radius = 0.5f * (chestR + neckR);
        // Strictly constrain segment interval to certified visible endpoints
        if (chestClear && neckClear) {
            cap.tMin = 0.0f;
            cap.tMax = 1.0f;
        } else if (neckClear) {
            cap.tMin = 0.60f;
            cap.tMax = 1.0f;
        } else {
            cap.tMin = 0.0f;
            cap.tMax = 0.45f;
        }
        cap.valid = true;
        out.Push(cap);
    }

    // 3. Continuous Spine Lower: Pelvis (t=0) <-> Chest (t=1)
    if ((pelvisClear || chestClear) && (hasPelvis || hasChest)) {
        WorldCapsule cap{};
        cap.id = AnchorCapsuleId::SpineLower;
        cap.primarySlot = pelvisClear ? kSlotPelvis : kSlotChest;
        cap.boneId = pelvisClear ? BONE_PELVIS : BONE_CHEST;
        cap.isCore = true;
        cap.a = hasPelvis ? pelvis : (chest - frame.up * 0.28f);
        cap.b = hasChest ? chest : (pelvis + frame.up * 0.28f);
        Vector3 na{}, nb{};
        float nr = 0.0f;
        const float pelvisR = TryExtractNativeBoneCapsule(ent, BONE_PELVIS, false, na, nb, nr)
            ? nr : ResolveBoneHitboxRadius(heroId, BONE_PELVIS, 0.20f);
        cap.radius = pelvisR;
        if (pelvisClear && chestClear) {
            cap.tMin = 0.0f;
            cap.tMax = 1.0f;
        } else if (chestClear) {
            cap.tMin = 0.55f;
            cap.tMax = 1.0f;
        } else {
            cap.tMin = 0.0f;
            cap.tMax = 0.45f;
        }
        cap.valid = true;
        out.Push(cap);
    }

    // 4. Native Left/Right Articulated Leg Capsules (Passive lower-body catch band).
    //    Strictly separate Left & Right leg chains anchored at left/right hip joints
    //    so there is ZERO central bridge across the crotch gap during stride or jump.
    if (includePassiveLegs) {
        auto addLegChain = [&](bool isLeft) {
            const int kneeSlot = isLeft ? kSlotLKnee : kSlotRKnee;
            const int shankSlot = isLeft ? kSlotLShank : kSlotRShank;
            const int footSlot = isLeft ? kSlotLFoot : kSlotRFoot;
            const int kneeBone = isLeft ? BONE_L_KNEE : BONE_R_KNEE;
            const int shankBone = isLeft ? BONE_L_SHANK : BONE_R_SHANK;
            const int footBone = isLeft ? BONE_L_ANKLE : BONE_R_ANKLE;
            const AnchorCapsuleId upperId = isLeft ? AnchorCapsuleId::LeftUpperLeg : AnchorCapsuleId::RightUpperLeg;
            const AnchorCapsuleId lowerId = isLeft ? AnchorCapsuleId::LeftLowerLeg : AnchorCapsuleId::RightLowerLeg;

            Vector3 knee{}, shank{}, foot{};
            const bool hasKnee = TryGetEntitySlotPoint(ent, kneeSlot, knee);
            const bool hasShank = TryGetEntitySlotPoint(ent, shankSlot, shank);
            const bool hasFoot = TryGetEntitySlotPoint(ent, footSlot, foot);

            const bool kneeClear = (clearSlotMask & SlotBit(kneeSlot)) != 0u;
            const bool shankClear = (clearSlotMask & SlotBit(shankSlot)) != 0u;
            const bool footClear = (clearSlotMask & SlotBit(footSlot)) != 0u;

            // Upper leg capsule: Left/Right hip -> Knee
            if (kneeClear) {
                WorldCapsule cap{};
                cap.id = upperId;
                cap.primarySlot = kneeSlot;
                cap.boneId = kneeBone;
                cap.isLowerBody = true;
                if (TryExtractNativeBoneCapsule(ent, kneeBone, false, cap.a, cap.b, cap.radius)) {
                    cap.valid = true;
                } else if (hasKnee) {
                    const float sideSign = isLeft ? -1.0f : 1.0f;
                    const Vector3 hipBase = hasPelvis ? pelvis : frame.origin;
                    // Offset laterally onto the actual left/right hip joint (never pelvis center)
                    const Vector3 kneeLateral = knee - hipBase;
                    const float kneeRightProj = Dot3(kneeLateral, frame.right);
                    const float hipLateralOffset = (std::fabs(kneeRightProj) > 0.04f)
                        ? std::clamp(kneeRightProj * 0.65f, -0.18f, 0.18f)
                        : (sideSign * 0.11f);
                    cap.a = hipBase + frame.right * hipLateralOffset;
                    cap.b = knee;
                    cap.radius = ResolveBoneHitboxRadius(heroId, kneeBone, 0.13f);
                    cap.valid = true;
                }
                if (cap.valid && !pelvisClear) {
                    // Pelvis/hip occluded: keep anchor near the visible Knee end.
                    cap.tMin = 0.55f;
                    cap.tMax = 1.0f;
                }
                out.Push(cap);
            }

            // Lower leg capsule: Knee -> Shank/Foot
            if (shankClear || footClear) {
                WorldCapsule cap{};
                cap.id = lowerId;
                cap.primarySlot = shankClear ? shankSlot : footSlot;
                cap.boneId = shankClear ? shankBone : footBone;
                cap.isLowerBody = true;
                cap.isFootOnly = (!shankClear && footClear);
                const int targetBone = shankClear ? shankBone : footBone;
                if (TryExtractNativeBoneCapsule(ent, targetBone, false, cap.a, cap.b, cap.radius)) {
                    cap.valid = true;
                } else if ((hasKnee || hasShank) && (hasShank || hasFoot)) {
                    cap.a = hasKnee ? knee : shank;
                    cap.b = hasFoot ? foot : shank;
                    cap.radius = ResolveBoneHitboxRadius(heroId, targetBone, 0.11f);
                    cap.valid = true;
                }
                if (cap.valid) {
                    if (!shankClear && footClear) {
                        cap.tMin = 0.65f;
                        cap.tMax = 1.0f;
                    } else if (!kneeClear && shankClear && !footClear) {
                        cap.tMin = 0.30f;
                        cap.tMax = 0.70f;
                    } else if (!kneeClear && shankClear && footClear) {
                        cap.tMin = 0.35f;
                        cap.tMax = 1.0f;
                    } else if (kneeClear && shankClear && !footClear) {
                        cap.tMin = 0.0f;
                        cap.tMax = 0.70f;
                    }
                }
                out.Push(cap);
            }
        };

        addLegChain(true);
        addLegChain(false);
    }

    // 5. Exposed Limb Fallback Capsules (for coreOccluded leak-shot tracking)
    if ((clearSlotMask & kCoreRenderSlotMask) == 0u) {
        constexpr std::array<int, 12> kLimbPrioritySlots{{
            kSlotLShoulder, kSlotRShoulder,
            kSlotLElbow, kSlotRElbow,
            kSlotLKnee, kSlotRKnee,
            kSlotLShank, kSlotRShank,
            kSlotLHand, kSlotRHand,
            kSlotLFoot, kSlotRFoot
        }};
        for (int slot : kLimbPrioritySlots) {
            if ((clearSlotMask & SlotBit(slot)) == 0u)
                continue;
            // Avoid duplicating leg slots already added as articulated leg capsules above.
            if (includePassiveLegs && (SlotBit(slot) & kLowerLegRenderSlotMask) != 0u) {
                bool alreadyPresent = false;
                for (std::size_t idx = 0; idx < out.count; ++idx) {
                    if (out.items[idx].isLowerBody && out.items[idx].primarySlot == slot) {
                        alreadyPresent = true;
                        break;
                    }
                }
                if (alreadyPresent)
                    continue;
            }
            const int bId = Plexies20260609::HitboxBoneIdForRenderSlot(static_cast<std::size_t>(slot));
            WorldCapsule cap{};
            cap.id = AnchorCapsuleId::FallbackLimb;
            cap.primarySlot = slot;
            cap.boneId = bId;
            cap.isCore = false;
            cap.isLowerBody = (SlotBit(slot) & kLowerLegRenderSlotMask) != 0u;
            cap.isFootOnly = (slot == kSlotLFoot || slot == kSlotRFoot);
            if (TryExtractNativeBoneCapsule(ent, bId, false, cap.a, cap.b, cap.radius)) {
                cap.valid = true;
            } else {
                Vector3 pt{};
                if (TryGetEntitySlotPoint(ent, slot, pt)) {
                    cap.a = pt;
                    cap.b = pt;
                    cap.radius = ResolveBoneHitboxRadius(heroId, bId, 0.11f);
                    cap.valid = true;
                }
            }
            out.Push(cap);
        }
    }

    return out;
}

inline void SelectPreferredStartAnchor(const ResolvedBodyCapsules& caps,
                                       const BoneResolverInput& in,
                                       AnchorCapsuleId& outCapId,
                                       int& outFallbackSlot,
                                       float& outSegT) noexcept {
    outCapId = AnchorCapsuleId::SpineUpper;
    outFallbackSlot = -1;
    outSegT = 0.45f;

    // Splash/explosive weapons may actively start on lower body / feet if visible.
    if (in.isSplashOrExplosiveWeapon) {
        if (const auto* ll = caps.Find(AnchorCapsuleId::LeftLowerLeg)) {
            outCapId = ll->id;
            outSegT = ll->tMax;
            return;
        }
        if (const auto* rl = caps.Find(AnchorCapsuleId::RightLowerLeg)) {
            outCapId = rl->id;
            outSegT = rl->tMax;
            return;
        }
        if (const auto* sl = caps.Find(AnchorCapsuleId::SpineLower)) {
            outCapId = sl->id;
            outSegT = sl->tMin;
            return;
        }
    }

    // Non-explosive weapons: active start lock NEVER starts on feet/legs while any core capsule is visible.
    const AimPriority prio = in.solution.aimPriority;
    const bool preferHead = !in.isBeamOrNonHeadshotWeapon &&
        (prio == AimPriority::HeadOnly || prio == AimPriority::HeadThenBody) &&
        ((in.userAllowedBoneMask & kSkeletonBoneHead) != 0u);

    if (preferHead) {
        if (const auto* headCap = caps.Find(AnchorCapsuleId::Head)) {
            outCapId = headCap->id;
            outSegT = 0.5f;
            return;
        }
    }

    if (prio == AimPriority::NeckSpread) {
        if (const auto* su = caps.Find(AnchorCapsuleId::SpineUpper)) {
            outCapId = su->id;
            outSegT = std::clamp(0.85f, su->tMin, su->tMax);
            return;
        }
    }

    if (const auto* su = caps.Find(AnchorCapsuleId::SpineUpper)) {
        outCapId = su->id;
        outSegT = std::clamp(in.isBeamOrNonHeadshotWeapon ? 0.35f : 0.65f, su->tMin, su->tMax);
        return;
    }
    if (const auto* sl = caps.Find(AnchorCapsuleId::SpineLower)) {
        outCapId = sl->id;
        outSegT = std::clamp(0.75f, sl->tMin, sl->tMax);
        return;
    }
    if (const auto* headCap = caps.Find(AnchorCapsuleId::Head)) {
        outCapId = headCap->id;
        outSegT = 0.5f;
        return;
    }

    // Core completely occluded -> choose best visible limb fallback
    for (std::size_t i = 0; i < caps.count; ++i) {
        if (caps.items[i].id == AnchorCapsuleId::FallbackLimb) {
            outCapId = AnchorCapsuleId::FallbackLimb;
            outFallbackSlot = caps.items[i].primarySlot;
            outSegT = 0.5f;
            return;
        }
    }
    if (caps.count > 0) {
        outCapId = caps.items[0].id;
        outFallbackSlot = caps.items[0].primarySlot;
        outSegT = 0.5f * (caps.items[0].tMin + caps.items[0].tMax);
    }
}

inline int SelectPrecisionSlot(const TargetSolution& solution,
                               const BonePolicyConfig& policy,
                               uint32_t clearSlotMask,
                               SkeletonBoneMask userAllowedMask,
                               Vector3& outRawPoint) noexcept {
    const c_entity& ent = solution.entitySnapshot;

    auto trySlot = [&](int slot) -> bool {
        if ((clearSlotMask & SlotBit(slot)) == 0u)
            return false;
        Vector3 pt{};
        if (!TryGetEntitySlotPoint(ent, slot, pt))
            return false;
        outRawPoint = pt;
        return true;
    };

    // Priority-ordered visible core ladder (never dwell on limbs while any core slot is clear).
    std::array<int, 4> coreOrder{};
    std::size_t coreCount = 0;
    switch (solution.aimPriority) {
    case AimPriority::HeadOnly:
        coreOrder = { kSlotHead, -1, -1, -1 };
        coreCount = 1;
        break;
    case AimPriority::NeckSpread:
        coreOrder = { kSlotNeck, kSlotChest, kSlotHead, kSlotPelvis };
        coreCount = 4;
        break;
    case AimPriority::BodyCenter:
        coreOrder = { kSlotChest, kSlotPelvis, -1, -1 };
        coreCount = 2;
        break;
    case AimPriority::HeadThenBody:
    case AimPriority::NearestHitbox:
    default:
        coreOrder = { kSlotHead, kSlotNeck, kSlotChest, kSlotPelvis };
        coreCount = 4;
        break;
    }

    // First pass: respect userAllowedMask among visible core bones
    for (std::size_t i = 0; i < coreCount; ++i) {
        const int slot = coreOrder[i];
        if (slot < 0) continue;
        if ((userAllowedMask & kSkeletonBoneGroupForRenderSlot[static_cast<std::size_t>(slot)]) == 0u)
            continue;
        if (trySlot(slot))
            return slot;
    }
    // Second pass: any visible core bone in priority order
    for (std::size_t i = 0; i < coreCount; ++i) {
        const int slot = coreOrder[i];
        if (slot < 0) continue;
        if (trySlot(slot))
            return slot;
    }
    // Third pass (HeadOnly doesn't fall back to torso unless guidanceBoneId itself was core)
    if (solution.aimPriority != AimPriority::HeadOnly) {
        for (int slot : { kSlotHead, kSlotNeck, kSlotChest, kSlotPelvis }) {
            if (trySlot(slot))
                return slot;
        }
    }

    // All core slots occluded -> permit exposed limbs ONLY if leak-shot or execute HP permits it
    const bool allowLimbGuidance =
        !policy.excludeLimbsByDefault ||
        (solution.coreOccluded && policy.allowLimbsOnLeakShot) ||
        (solution.targetExecuteEligible && policy.allowLimbsOnExecuteHp);
    if (allowLimbGuidance) {
        constexpr std::array<int, 12> kLimbOrder{{
            kSlotLShoulder, kSlotRShoulder,
            kSlotLElbow, kSlotRElbow,
            kSlotLKnee, kSlotRKnee,
            kSlotLShank, kSlotRShank,
            kSlotLHand, kSlotRHand,
            kSlotLFoot, kSlotRFoot
        }};
        for (int slot : kLimbOrder) {
            if (trySlot(slot))
                return slot;
        }
    }

    return -1;
}

} // namespace

Vector3 TargetLocalFrame::WorldToLocal(const Vector3& world) const noexcept {
    if (!valid) return world;
    const Vector3 rel = world - origin;
    return {
        Dot3(rel, right),
        Dot3(rel, up),
        Dot3(rel, forward)
    };
}

Vector3 TargetLocalFrame::LocalToWorld(const Vector3& local) const noexcept {
    if (!valid) return local;
    return origin + right * local.X + up * local.Y + forward * local.Z;
}

uint32_t ResolveEffectiveClearSlotMask(const TargetSolution& solution) noexcept {
    uint32_t mask = solution.effectiveClearSlotMask();
    if (mask != 0u)
        return mask;

    // Fallback when Stage 2 did not pre-populate slot bits (e.g., Lite/Vision synthetic solutions
    // or Hybrid vacuum grace): constrain strictly to guidance bone if perBoneOcclusion is active,
    // or pass through valid skeleton slots in Lite/Vision.
    if (solution.visibilityCapabilities.perBoneOcclusion) {
        return TargetPipeline::RenderSlotBitForBoneId(solution.guidanceBoneId);
    }

    uint32_t fallback = TargetPipeline::RenderSlotBitForBoneId(solution.guidanceBoneId);
    for (int slot = 0; slot < static_cast<int>(Plexies20260609::kSkeletonSlotCount); ++slot) {
        Vector3 pt{};
        if (TryGetEntitySlotPoint(solution.entitySnapshot, slot, pt)) {
            fallback |= SlotBit(slot);
        }
    }
    return fallback;
}

SkeletonBoneMask ResolvePrecisionFireAcceptanceMask(const TargetSolution& solution,
                                                    const BonePolicyConfig& policy,
                                                    SkeletonBoneMask userAllowedMask,
                                                    int resolvedGuidanceBoneId,
                                                    bool* outLimbsExcluded,
                                                    bool* outAllowedByLeak,
                                                    bool* outAllowedByExecute) noexcept {
    if (outLimbsExcluded) *outLimbsExcluded = false;
    if (outAllowedByLeak) *outAllowedByLeak = false;
    if (outAllowedByExecute) *outAllowedByExecute = false;

    const SkeletonBoneMask baseMask = solution.acceptanceMask != 0u
        ? NormalizeSkeletonBoneMask(solution.acceptanceMask)
        : NormalizeSkeletonBoneMask(userAllowedMask);
    const SkeletonBoneMask guidanceGroup = TargetPipeline::BoneGroupMaskForBoneId(resolvedGuidanceBoneId);

    if (!policy.excludeLimbsByDefault) {
        return NormalizeSkeletonBoneMask(baseMask | guidanceGroup);
    }

    const bool leakAllows = solution.coreOccluded && policy.allowLimbsOnLeakShot;
    const bool execAllows = solution.targetExecuteEligible && policy.allowLimbsOnExecuteHp;
    if (outAllowedByLeak) *outAllowedByLeak = leakAllows;
    if (outAllowedByExecute) *outAllowedByExecute = execAllows;

    if (!leakAllows && !execAllows) {
        // Default Flick / MagneticTrigger: strictly strip limbs from fire hit acceptance
        // to prevent premature arm shots ("擦手早泄").
        if (outLimbsExcluded) *outLimbsExcluded = true;
        SkeletonBoneMask coreOnly = baseMask & TargetPipeline::kTorsoCoreBoneMask;
        if ((guidanceGroup & TargetPipeline::kTorsoCoreBoneMask) != 0u) {
            coreOnly |= guidanceGroup;
        }
        if (coreOnly == 0u) {
            coreOnly = kSkeletonBoneHead | kSkeletonBoneNeck | kSkeletonBoneChest;
        }
        return coreOnly;
    }

    // Leak-shot or execute HP: permit exposed limb groups certified in effectiveClearSlotMask().
    const uint32_t clearSlots = ResolveEffectiveClearSlotMask(solution);
    SkeletonBoneMask clearGroupMask = 0u;
    for (std::size_t slot = 0; slot < Plexies20260609::kSkeletonSlotCount; ++slot) {
        if ((clearSlots & SlotBit(static_cast<int>(slot))) != 0u) {
            clearGroupMask |= kSkeletonBoneGroupForRenderSlot[slot];
        }
    }
    SkeletonBoneMask expanded = (baseMask & TargetPipeline::kTorsoCoreBoneMask) |
                                (TargetPipeline::kLimbBoneMask & clearGroupMask);
    if (guidanceGroup != 0u)
        expanded |= guidanceGroup;
    return NormalizeSkeletonBoneMask(expanded);
}

// ============================================================================
// ContinuousAnchorResolver (Tracking)
// ============================================================================

void ContinuousAnchorResolver::Reset() noexcept {
    initialized_ = false;
    entityKey_ = 0;
    actorGeneration_ = 0;
    activeCapsule_ = AnchorCapsuleId::SpineUpper;
    activeFallbackSlot_ = -1;
    segmentT_ = 0.5f;
    localRadialOffset_ = {};
    dwellFreezeRemainingMs_ = 0.0f;
    lastResolvedRawWorld_ = {};
    hasLastResolvedRawWorld_ = false;
    transitioning_ = false;
    transitionFromLocal_ = {};
    transitionElapsedMs_ = 0.0f;
    transitionDurationMs_ = 80.0f;
}

BoneResolverOutput ContinuousAnchorResolver::Resolve(const BoneResolverInput& in) noexcept {
    BoneResolverOutput out{};
    if (!in.solution.valid) {
        Reset();
        return out;
    }

    const uint32_t clearSlotMask = ResolveEffectiveClearSlotMask(in.solution);
    out.effectiveClearSlotMask = clearSlotMask;

    // Fallback if continuousAnchorEnabled is turned off in preset
    if (!in.bonePolicy.continuousAnchorEnabled) {
        PrecisionCoreResolver fallback{};
        return fallback.Resolve(in);
    }

    const float dtSec = (std::isfinite(in.dtSec) && in.dtSec > 0.0f)
        ? std::clamp(in.dtSec, 0.0005f, 0.050f)
        : (1.0f / 300.0f);
    const float dtMs = dtSec * 1000.0f;
    const float safeScale = std::clamp(
        std::isfinite(in.bonePolicy.safeEnvelopeRadiusScale) ? in.bonePolicy.safeEnvelopeRadiusScale : 0.75f,
        0.50f, 1.0f);
    const Vector3 rayDir = SafeNormalize(in.viewForward, Vector3{0.0f, 0.0f, 1.0f});

    const TargetLocalFrame frame = BuildTargetLocalFrame(
        in.solution.entitySnapshot, in.cameraPos, in.solution.rawGuidancePoint);
    if (!frame.valid) {
        if (!IsFiniteVec3(in.solution.rawGuidancePoint) ||
            !IsFiniteVec3(in.solution.guidanceAimPoint)) {
            return out;
        }
        out.valid = true;
        out.rawAnchorPoint = in.solution.rawGuidancePoint;
        out.guidanceAimPoint = in.solution.guidanceAimPoint;
        out.resolvedBoneId = in.solution.guidanceBoneId;
        out.fireAcceptanceMask = in.solution.acceptanceMask != 0u
            ? in.solution.acceptanceMask
            : NormalizeSkeletonBoneMask(in.userAllowedBoneMask);
        return out;
    }

    const ResolvedBodyCapsules caps = BuildVisibleBodyCapsules(
        in.solution, frame, clearSlotMask, in.bonePolicy.lowerBodyPassiveCatch);
    if (caps.count == 0) {
        if (!IsFiniteVec3(in.solution.rawGuidancePoint) ||
            !IsFiniteVec3(in.solution.guidanceAimPoint)) {
            return out;
        }
        out.valid = true;
        out.rawAnchorPoint = in.solution.rawGuidancePoint;
        out.guidanceAimPoint = in.solution.guidanceAimPoint;
        out.resolvedBoneId = in.solution.guidanceBoneId;
        out.fireAcceptanceMask = in.solution.acceptanceMask != 0u
            ? in.solution.acceptanceMask
            : NormalizeSkeletonBoneMask(in.userAllowedBoneMask);
        return out;
    }

    AnchorCapsuleId prefCapId = AnchorCapsuleId::SpineUpper;
    int prefFallbackSlot = -1;
    float prefSegT = 0.5f;
    SelectPreferredStartAnchor(caps, in, prefCapId, prefFallbackSlot, prefSegT);

    const bool targetChanged = !initialized_ ||
        entityKey_ != in.solution.entityKey ||
        actorGeneration_ != in.solution.actorGeneration;

    const float safeBoneTransitionMs = std::isfinite(in.bonePolicy.boneTransitionMs)
        ? std::clamp(in.bonePolicy.boneTransitionMs, 0.0f, 500.0f)
        : 80.0f;
    const float safeHandDwellFreezeMs = std::isfinite(in.bonePolicy.handDwellFreezeMs)
        ? std::clamp(in.bonePolicy.handDwellFreezeMs, 0.0f, 3000.0f)
        : 320.0f;
    const float safeXRecenterTauMs = std::isfinite(in.bonePolicy.xRecenterTauMs)
        ? std::clamp(in.bonePolicy.xRecenterTauMs, 10.0f, 30000.0f)
        : 450.0f;
    const float safeYRecenterTauMs = std::isfinite(in.bonePolicy.yRecenterTauMs)
        ? std::clamp(in.bonePolicy.yRecenterTauMs, 10.0f, 60000.0f)
        : 900.0f;

    auto startCrossCapsuleTransition = [&](AnchorCapsuleId newCapId,
                                           int newFallbackSlot,
                                           float newSegT,
                                           const Vector3& newRadial) {
        if (hasLastResolvedRawWorld_ && safeBoneTransitionMs >= 1.0f &&
            IsFiniteVec3(lastResolvedRawWorld_)) {
            const Vector3 fromLocal = frame.WorldToLocal(lastResolvedRawWorld_);
            // Suppress cross-capsule interpolation if a same-generation teleport moved the body > 2.5m.
            if (IsFiniteVec3(fromLocal) && fromLocal.Size() <= 2.5f) {
                transitionFromLocal_ = fromLocal;
                transitionElapsedMs_ = 0.0f;
                transitionDurationMs_ = safeBoneTransitionMs;
                transitioning_ = true;
            } else {
                transitioning_ = false;
            }
        } else {
            transitioning_ = false;
        }
        activeCapsule_ = newCapId;
        activeFallbackSlot_ = newFallbackSlot;
        segmentT_ = newSegT;
        localRadialOffset_ = newRadial;
    };

    if (targetChanged) {
        Reset();
        initialized_ = true;
        entityKey_ = in.solution.entityKey;
        actorGeneration_ = in.solution.actorGeneration;
        activeCapsule_ = prefCapId;
        activeFallbackSlot_ = prefFallbackSlot;
        segmentT_ = prefSegT;
        localRadialOffset_ = {};

        // On initial acquisition frame: if crosshair ray is ALREADY directly inside a visible
        // core capsule (or a visible leg capsule for passive Y-offset catch, excluding foot-only
        // unless splash/explosive), anchor in-place within the inward safe envelope for zero snap.
        // If crosshair is OUTSIDE the body, strictly honor prefCapId (never active-start on feet!).
        const WorldCapsule* hitCap = nullptr;
        RayCapsuleClosestResult bestHit{};
        float bestRatio = 1.0001f;
        for (std::size_t i = 0; i < caps.count; ++i) {
            const WorldCapsule& c = caps.items[i];
            if (c.isFootOnly && !in.isSplashOrExplosiveWeapon)
                continue;
            if (c.isLowerBody && !in.bonePolicy.lowerBodyPassiveCatch && !in.isSplashOrExplosiveWeapon)
                continue;
            const auto r = ClosestRayToSegment(in.cameraPos, rayDir, c.a, c.b, c.tMin, c.tMax);
            if (!r.valid || c.radius <= 1e-4f)
                continue;
            const float ratio = r.distance / c.radius;
            if (ratio <= 1.0f && ratio < bestRatio) {
                bestRatio = ratio;
                bestHit = r;
                hitCap = &c;
            }
        }
        if (hitCap != nullptr) {
            activeCapsule_ = hitCap->id;
            activeFallbackSlot_ = hitCap->primarySlot;
            segmentT_ = bestHit.segT;
            localRadialOffset_ = ProjectCapsuleRadialOffsetLocal(
                *hitCap, bestHit.pointOnRay, bestHit.pointOnAxis, frame, safeScale);
        }
    } else {
        // Check whether current active capsule is still visible in effectiveClearSlotMask().
        const WorldCapsule* currentCap = caps.Find(activeCapsule_, activeFallbackSlot_);
        if (currentCap == nullptr) {
            // Current capsule occluded -> transition smoothly in target-local space (60-100ms).
            startCrossCapsuleTransition(prefCapId, prefFallbackSlot, prefSegT, Vector3{});
        } else {
            // Clamp segmentT if partial occlusion shrunk visible range (e.g. Chest occluded, Pelvis clear)
            const float clampedT = std::clamp(segmentT_, currentCap->tMin, currentCap->tMax);
            if (std::fabs(clampedT - segmentT_) > 0.15f && hasLastResolvedRawWorld_ &&
                safeBoneTransitionMs >= 1.0f) {
                startCrossCapsuleTransition(activeCapsule_, activeFallbackSlot_, clampedT, localRadialOffset_);
            } else {
                segmentT_ = clampedT;
            }
        }

        // IntentEngine-gated anchor sliding (ANTI-DRIFT INVARIANT):
        // ONLY slide the local anchor toward the crosshair ray when IntentEngine confirms
        // active human hand motion (humanActiveDrag == true). During pure tracking
        // (humanActiveDrag == false), lagged crosshair NEVER back-writes into the local anchor!
        if (in.humanActiveDrag) {
            const WorldCapsule* bestCap = nullptr;
            RayCapsuleClosestResult bestHit{};
            float bestRatio = 1.15f; // Mild catch margin around visible capsules
            for (std::size_t i = 0; i < caps.count; ++i) {
                const WorldCapsule& c = caps.items[i];
                if (c.isLowerBody && !in.bonePolicy.lowerBodyPassiveCatch && !in.isSplashOrExplosiveWeapon)
                    continue;
                const auto r = ClosestRayToSegment(in.cameraPos, rayDir, c.a, c.b, c.tMin, c.tMax);
                if (!r.valid || c.radius <= 1e-4f)
                    continue;
                const float ratio = r.distance / c.radius;
                if (ratio < bestRatio) {
                    bestRatio = ratio;
                    bestHit = r;
                    bestCap = &c;
                }
            }
            if (bestCap != nullptr) {
                const Vector3 clampedRadial = ProjectCapsuleRadialOffsetLocal(
                    *bestCap, bestHit.pointOnRay, bestHit.pointOnAxis, frame, safeScale);
                if (bestCap->id != activeCapsule_ || bestCap->primarySlot != activeFallbackSlot_) {
                    // Human deliberately slid to another connected capsule (e.g., chest -> pelvis or leg)
                    activeCapsule_ = bestCap->id;
                    activeFallbackSlot_ = bestCap->primarySlot;
                    segmentT_ = bestHit.segT;
                    localRadialOffset_ = clampedRadial;
                    transitioning_ = false;
                } else {
                    segmentT_ = bestHit.segT;
                    localRadialOffset_ = clampedRadial;
                }
                dwellFreezeRemainingMs_ = safeHandDwellFreezeMs;
            }
        } else {
            // Pure tracking (no human drag):
            // 1. Respect handDwellFreezeMs (do NOT recenter while player's recent manual placement is frozen).
            if (dwellFreezeRemainingMs_ > 0.0f) {
                dwellFreezeRemainingMs_ = (std::max)(0.0f, dwellFreezeRemainingMs_ - dtMs);
            } else {
                // 2. Split-axis X/Y soft recentering toward preferred resting zone.
                //    Beam weapons set very large yRecenterTauMs (~30000ms) -> near-zero vertical pull!
                const float xTau = safeXRecenterTauMs;
                const float yTau = safeYRecenterTauMs;
                const float alphaX = 1.0f - std::exp(-dtMs / xTau);
                const float alphaY = 1.0f - std::exp(-dtMs / yTau);

                // Horizontal / radial axis recentering toward capsule centerline
                localRadialOffset_.X *= (1.0f - alphaX);
                localRadialOffset_.Z *= (1.0f - alphaX);

                // Vertical axis recentering along spine / from passive leg toward core
                const bool highYStiffnessForbidden = yTau >= 10000.0f;
                const bool headDownwardRecenter = !highYStiffnessForbidden &&
                    activeCapsule_ == AnchorCapsuleId::Head &&
                    (prefCapId == AnchorCapsuleId::SpineUpper || prefCapId == AnchorCapsuleId::SpineLower);
                if (!headDownwardRecenter) {
                    localRadialOffset_.Y *= (1.0f - alphaY);
                }
                if (!highYStiffnessForbidden) {
                    if (activeCapsule_ == prefCapId) {
                        segmentT_ += (prefSegT - segmentT_) * alphaY;
                    } else if (headDownwardRecenter) {
                        // Gentle downward recentering from Head back toward preferred torso capsule
                        if (const auto* headCap = caps.Find(AnchorCapsuleId::Head)) {
                            const float downLimit = -headCap->radius * safeScale;
                            localRadialOffset_.Y += (downLimit - localRadialOffset_.Y) * alphaY;
                            if (localRadialOffset_.Y <= downLimit * 0.70f && caps.Find(prefCapId) != nullptr) {
                                startCrossCapsuleTransition(prefCapId, prefFallbackSlot, prefSegT, Vector3{});
                            }
                        }
                    } else if (activeCapsule_ == AnchorCapsuleId::SpineUpper &&
                               prefCapId == AnchorCapsuleId::Head) {
                        segmentT_ += (1.0f - segmentT_) * alphaY;
                        if (segmentT_ >= 0.96f && caps.Find(AnchorCapsuleId::Head) != nullptr) {
                            startCrossCapsuleTransition(
                                AnchorCapsuleId::Head, kSlotHead, 0.5f, localRadialOffset_);
                        }
                    } else if (activeCapsule_ == AnchorCapsuleId::SpineLower &&
                               (prefCapId == AnchorCapsuleId::SpineUpper || prefCapId == AnchorCapsuleId::Head)) {
                        segmentT_ += (1.0f - segmentT_) * alphaY;
                        if (segmentT_ >= 0.96f) {
                            if (const auto* su = caps.Find(AnchorCapsuleId::SpineUpper)) {
                                activeCapsule_ = AnchorCapsuleId::SpineUpper;
                                activeFallbackSlot_ = su->primarySlot;
                                segmentT_ = std::clamp(0.05f, su->tMin, su->tMax);
                            }
                        }
                    } else if (activeCapsule_ == AnchorCapsuleId::LeftUpperLeg ||
                               activeCapsule_ == AnchorCapsuleId::RightUpperLeg) {
                        // Gentle climb toward hip (t -> 0) then transfer to SpineLower if visible
                        segmentT_ += (0.0f - segmentT_) * alphaY;
                        if (segmentT_ <= 0.05f && caps.Find(AnchorCapsuleId::SpineLower) != nullptr) {
                            startCrossCapsuleTransition(
                                AnchorCapsuleId::SpineLower, kSlotPelvis, 0.05f, localRadialOffset_);
                        }
                    } else if (activeCapsule_ == AnchorCapsuleId::LeftLowerLeg ||
                               activeCapsule_ == AnchorCapsuleId::RightLowerLeg) {
                        const AnchorCapsuleId upperLeg = (activeCapsule_ == AnchorCapsuleId::LeftLowerLeg)
                            ? AnchorCapsuleId::LeftUpperLeg
                            : AnchorCapsuleId::RightUpperLeg;
                        segmentT_ += (0.0f - segmentT_) * alphaY;
                        if (segmentT_ <= 0.05f) {
                            if (const auto* ul = caps.Find(upperLeg)) {
                                activeCapsule_ = upperLeg;
                                activeFallbackSlot_ = ul->primarySlot;
                                segmentT_ = std::clamp(0.95f, ul->tMin, ul->tMax);
                            }
                        }
                    }
                }
            }
        }
    }

    const WorldCapsule* resolvedCap = caps.Find(activeCapsule_, activeFallbackSlot_);
    if (resolvedCap == nullptr) {
        resolvedCap = &caps.items[0];
        activeCapsule_ = resolvedCap->id;
        activeFallbackSlot_ = resolvedCap->primarySlot;
        segmentT_ = std::clamp(segmentT_, resolvedCap->tMin, resolvedCap->tMax);
    }

    // Clamp radial offset strictly inside the inward safe envelope
    localRadialOffset_ = ClampVec3Length(localRadialOffset_, resolvedCap->radius * safeScale);
    segmentT_ = std::clamp(segmentT_, resolvedCap->tMin, resolvedCap->tMax);

    const Vector3 targetAnchorWorld = EvaluateCapsulePointWorld(
        *resolvedCap, segmentT_, localRadialOffset_, frame, safeScale);

    Vector3 finalRawWorld = targetAnchorWorld;
    float blendAlpha = 1.0f;
    if (transitioning_) {
        transitionElapsedMs_ += dtMs;
        const float u = std::clamp(
            transitionElapsedMs_ / (std::max)(1.0f, transitionDurationMs_), 0.0f, 1.0f);
        // C1 smoothstep in target-local space, then transformed through current frame pose
        blendAlpha = u * u * (3.0f - 2.0f * u);
        const Vector3 targetLocal = frame.WorldToLocal(targetAnchorWorld);
        const Vector3 blendedLocal = LerpVec3(transitionFromLocal_, targetLocal, blendAlpha);
        finalRawWorld = frame.LocalToWorld(blendedLocal);
        if (u >= 1.0f) {
            transitioning_ = false;
            blendAlpha = 1.0f;
        }
    }

    const Vector3 safeLead = IsFiniteVec3(in.leadOffset) ? in.leadOffset : Vector3{};
    const Vector3 guidedWorld = finalRawWorld + safeLead;
    if (!IsFiniteVec3(finalRawWorld) || !IsFiniteVec3(guidedWorld)) {
        return out;
    }
    lastResolvedRawWorld_ = finalRawWorld;
    hasLastResolvedRawWorld_ = true;

    out.valid = true;
    out.rawAnchorPoint = finalRawWorld;
    out.guidanceAimPoint = guidedWorld;
    out.resolvedBoneId = resolvedCap->boneId;
    out.resolvedRenderSlot = resolvedCap->primarySlot;
    out.activeCapsule = resolvedCap->id;
    out.continuousAnchorUsed = true;
    out.passiveLowerBodyCaught = resolvedCap->isLowerBody;
    out.crossCapsuleTransitioning = transitioning_;
    out.crossCapsuleBlendAlpha = blendAlpha;
    out.dwellFreezeRemainingMs = dwellFreezeRemainingMs_;

    // Tracking fire acceptance respects clearSlotMask and user mask (plus active capsule group)
    const SkeletonBoneMask activeGroup = TargetPipeline::BoneGroupMaskForBoneId(resolvedCap->boneId);
    const SkeletonBoneMask baseAccept = in.solution.acceptanceMask != 0u
        ? in.solution.acceptanceMask
        : NormalizeSkeletonBoneMask(in.userAllowedBoneMask);
    out.fireAcceptanceMask = NormalizeSkeletonBoneMask(baseAccept | activeGroup);
    return out;
}

// ============================================================================
// PrecisionCoreResolver (Flick / MagneticTrigger)
// ============================================================================

BoneResolverOutput PrecisionCoreResolver::Resolve(const BoneResolverInput& in) const noexcept {
    BoneResolverOutput out{};
    if (!in.solution.valid)
        return out;

    const uint32_t clearSlotMask = ResolveEffectiveClearSlotMask(in.solution);
    out.effectiveClearSlotMask = clearSlotMask;

    Vector3 rawPoint = in.solution.rawGuidancePoint;
    int selectedSlot = SelectPrecisionSlot(
        in.solution, in.bonePolicy, clearSlotMask, in.userAllowedBoneMask, rawPoint);
    int resolvedBoneId = in.solution.guidanceBoneId;
    if (selectedSlot >= 0) {
        resolvedBoneId = Plexies20260609::HitboxBoneIdForRenderSlot(
            static_cast<std::size_t>(selectedSlot));
    } else {
        // Fallback to Stage 2 guidance point if skeleton slots were absent
        for (int s = 0; s < static_cast<int>(Plexies20260609::kSkeletonSlotCount); ++s) {
            if (Plexies20260609::HitboxBoneIdForRenderSlot(static_cast<std::size_t>(s)) == resolvedBoneId) {
                selectedSlot = s;
                break;
            }
        }
    }

    const Vector3 safeLead = IsFiniteVec3(in.leadOffset) ? in.leadOffset : Vector3{};
    const Vector3 guidedPoint = rawPoint + safeLead;
    if (!IsFiniteVec3(rawPoint) || !IsFiniteVec3(guidedPoint)) {
        return out;
    }
    out.valid = true;
    out.rawAnchorPoint = rawPoint;
    out.guidanceAimPoint = guidedPoint;
    out.resolvedBoneId = resolvedBoneId;
    out.resolvedRenderSlot = selectedSlot;
    out.activeCapsule = (selectedSlot == kSlotHead) ? AnchorCapsuleId::Head
        : ((selectedSlot == kSlotPelvis) ? AnchorCapsuleId::SpineLower : AnchorCapsuleId::SpineUpper);

    out.fireAcceptanceMask = ResolvePrecisionFireAcceptanceMask(
        in.solution,
        in.bonePolicy,
        in.userAllowedBoneMask,
        resolvedBoneId,
        &out.limbsExcludedFromFire,
        &out.limbsAllowedByLeakShot,
        &out.limbsAllowedByExecute);
    return out;
}

// ============================================================================
// TwoStageBoneResolver (Flick2nd)
// ============================================================================

void TwoStageBoneResolver::Reset() noexcept {
    entityKey_ = 0;
    actorGeneration_ = 0;
    torsoReached_ = false;
    innerStageStarted_ = false;
    outerFromLocal_ = {};
    innerBlendElapsedMs_ = 0.0f;
    lastOuterRawWorld_ = {};
    hasLastOuterRawWorld_ = false;
}

BoneResolverOutput TwoStageBoneResolver::Resolve(const BoneResolverInput& in) noexcept {
    BoneResolverOutput out{};
    if (!in.solution.valid) {
        Reset();
        return out;
    }

    const uint32_t clearSlotMask = ResolveEffectiveClearSlotMask(in.solution);
    out.effectiveClearSlotMask = clearSlotMask;

    if (entityKey_ != in.solution.entityKey || actorGeneration_ != in.solution.actorGeneration) {
        Reset();
        entityKey_ = in.solution.entityKey;
        actorGeneration_ = in.solution.actorGeneration;
    }

    const c_entity& ent = in.solution.entitySnapshot;
    const float dtSec = (std::isfinite(in.dtSec) && in.dtSec > 0.0f)
        ? std::clamp(in.dtSec, 0.0005f, 0.050f)
        : (1.0f / 300.0f);
    const float dtMs = dtSec * 1000.0f;
    const Vector3 safeLead = IsFiniteVec3(in.leadOffset) ? in.leadOffset : Vector3{};
    const TargetLocalFrame frame = BuildTargetLocalFrame(
        ent, in.cameraPos, in.solution.rawGuidancePoint);

    // Build visible upper-body screen box strictly from slots certified in effectiveClearSlotMask().
    float boxLeft = (std::numeric_limits<float>::max)();
    float boxTop = (std::numeric_limits<float>::max)();
    float boxRight = -(std::numeric_limits<float>::max)();
    float boxBottom = -(std::numeric_limits<float>::max)();
    int boxPoints = 0;

    Vector3 bestOuterWorld{};
    int bestOuterSlot = -1;
    float bestOuterDist = (std::numeric_limits<float>::max)();

    constexpr std::array<int, 6> kUpperBodySlots{{
        kSlotHead, kSlotNeck, kSlotChest, kSlotPelvis, kSlotLShoulder, kSlotRShoulder
    }};
    for (int slot : kUpperBodySlots) {
        if ((clearSlotMask & SlotBit(slot)) == 0u)
            continue;
        Vector3 pt{};
        if (!TryGetEntitySlotPoint(ent, slot, pt))
            continue;
        const bool isTorsoCore = (slot == kSlotChest || slot == kSlotNeck || slot == kSlotPelvis);
        if (in.hasViewMatrix) {
            Vector2 sc{};
            if (in.viewMatrix.WorldToScreen(pt, &sc, in.screenSize, false)) {
                boxLeft = (std::min)(boxLeft, sc.X);
                boxRight = (std::max)(boxRight, sc.X);
                boxTop = (std::min)(boxTop, sc.Y);
                boxBottom = (std::max)(boxBottom, sc.Y);
                ++boxPoints;
                if (isTorsoCore) {
                    const float d = in.crosshair.Distance(sc);
                    if (d < bestOuterDist) {
                        bestOuterDist = d;
                        bestOuterWorld = pt;
                        bestOuterSlot = slot;
                    }
                }
            }
        } else if (isTorsoCore && bestOuterSlot < 0) {
            bestOuterWorld = pt;
            bestOuterSlot = slot;
        }
    }

    const bool hasBox = boxPoints >= 1;
    const float padding = std::isfinite(in.flick2ndBoxPadding)
        ? std::clamp(in.flick2ndBoxPadding, 0.0f, 80.0f) : 8.0f;
    const float effectiveBoxPad = (boxPoints == 1) ? (std::max)(padding, 8.0f) : padding;
    if (hasBox) {
        boxLeft -= effectiveBoxPad;
        boxTop -= effectiveBoxPad;
        boxRight += effectiveBoxPad;
        boxBottom += effectiveBoxPad;
    }

    bool insideBox = false;
    if (hasBox) {
        insideBox = in.crosshair.X >= boxLeft && in.crosshair.X <= boxRight &&
                    in.crosshair.Y >= boxTop && in.crosshair.Y <= boxBottom;
    } else if (!in.hasViewMatrix) {
        // Ray-based angular fallback when no screen matrix is supplied (e.g., headless 3D tests)
        const Vector3 rayDir = SafeNormalize(in.viewForward, Vector3{0.0f, 0.0f, 1.0f});
        Vector3 chestPt = bestOuterSlot >= 0 ? bestOuterWorld : in.solution.rawGuidancePoint;
        const Vector3 toChest = chestPt - in.cameraPos;
        const float dist = toChest.Size();
        if (dist > 0.1f) {
            const float cosA = std::clamp(Dot3(rayDir, toChest / dist), -1.0f, 1.0f);
            const float angDeg = RAD2DEG(std::acos(cosA));
            const float torsoHalfAngleDeg = RAD2DEG(std::atan2(0.28f, dist));
            insideBox = angDeg <= torsoHalfAngleDeg;
        }
    }

    // Resolve visible Head inner target (fallback to Neck/Chest if Head occluded in clearSlotMask)
    Vector3 headRaw{};
    int headSlot = -1;
    for (int slot : { kSlotHead, kSlotNeck, kSlotChest, kSlotPelvis }) {
        if ((clearSlotMask & SlotBit(slot)) != 0u && TryGetEntitySlotPoint(ent, slot, headRaw)) {
            headSlot = slot;
            break;
        }
    }
    if (headSlot < 0) {
        headRaw = in.solution.rawGuidancePoint;
        headSlot = kSlotHead;
    }

    float headDistPx = (std::numeric_limits<float>::max)();
    if (in.hasViewMatrix) {
        Vector2 headSc{};
        if (in.viewMatrix.WorldToScreen(headRaw, &headSc, in.screenSize, false)) {
            headDistPx = in.crosshair.Distance(headSc);
        }
    }

    const float innerRadius = std::isfinite(in.flick2ndInnerRadius)
        ? std::clamp(in.flick2ndInnerRadius, 0.0f, 250.0f) : 34.0f;
    if (insideBox || (in.hasViewMatrix && headDistPx <= innerRadius))
        torsoReached_ = true;

    const bool innerStage = torsoReached_;

    // Outer torso point fallback
    if (bestOuterSlot < 0) {
        bestOuterWorld = headRaw;
        bestOuterSlot = headSlot;
    }

    Vector3 finalRaw = bestOuterWorld;
    int finalSlot = bestOuterSlot;
    float blendAlpha = 1.0f;
    bool transitioning = false;

    if (!innerStage) {
        lastOuterRawWorld_ = bestOuterWorld;
        hasLastOuterRawWorld_ = true;
    } else {
        if (!innerStageStarted_) {
            innerStageStarted_ = true;
            innerBlendElapsedMs_ = 0.0f;
            if (hasLastOuterRawWorld_ && frame.valid) {
                outerFromLocal_ = frame.WorldToLocal(lastOuterRawWorld_);
            } else if (frame.valid) {
                outerFromLocal_ = frame.WorldToLocal(bestOuterWorld);
            }
        }
        const float transMs = std::isfinite(in.bonePolicy.boneTransitionMs)
            ? std::clamp(in.bonePolicy.boneTransitionMs, 0.0f, 500.0f) : 80.0f;
        if (transMs >= 1.0f && frame.valid && hasLastOuterRawWorld_ &&
            IsFiniteVec3(outerFromLocal_) && outerFromLocal_.Size() <= 2.5f) {
            innerBlendElapsedMs_ += dtMs;
            const float u = std::clamp(innerBlendElapsedMs_ / transMs, 0.0f, 1.0f);
            blendAlpha = u * u * (3.0f - 2.0f * u);
            const Vector3 headLocal = frame.WorldToLocal(headRaw);
            finalRaw = frame.LocalToWorld(LerpVec3(outerFromLocal_, headLocal, blendAlpha));
            transitioning = (u < 1.0f);
        } else {
            finalRaw = headRaw;
        }
        finalSlot = headSlot;
    }

    const int resolvedBoneId = (finalSlot >= 0 && finalSlot < static_cast<int>(Plexies20260609::kSkeletonSlotCount))
        ? Plexies20260609::HitboxBoneIdForRenderSlot(static_cast<std::size_t>(finalSlot))
        : in.solution.guidanceBoneId;

    const Vector3 guidedFinal = finalRaw + safeLead;
    if (!IsFiniteVec3(finalRaw) || !IsFiniteVec3(guidedFinal)) {
        return out;
    }
    out.valid = true;
    out.rawAnchorPoint = finalRaw;
    out.guidanceAimPoint = guidedFinal;
    out.resolvedBoneId = resolvedBoneId;
    out.resolvedRenderSlot = finalSlot;
    out.activeCapsule = innerStage ? AnchorCapsuleId::Head : AnchorCapsuleId::SpineUpper;
    out.crossCapsuleTransitioning = transitioning;
    out.crossCapsuleBlendAlpha = blendAlpha;

    out.twoStageActive = true;
    out.twoStageTorsoReached = torsoReached_;
    out.twoStageInnerStage = innerStage;
    out.twoStageTriggerOpen = !in.flick2ndTriggerGate || torsoReached_;
    // CRITICAL INVARIANT: never allow premature stopAssistInsideHitbox on outer torso before torsoReached!
    out.allowStopAssistInsideHitbox = torsoReached_;
    out.innerMethodOverride = innerStage
        ? RulePlannerIndex(IsRulePlanner(in.flick2ndInnerPlanner)
            ? in.flick2ndInnerPlanner
            : TrajectoryPlannerKind::ResponseCurve)
        : -1;
    out.innerSmoothScale = innerStage
        ? (std::isfinite(in.flick2ndInnerSmoothScale)
            ? std::clamp(in.flick2ndInnerSmoothScale, 0.1f, 1.0f)
            : 0.55f)
        : 1.0f;

    out.fireAcceptanceMask = ResolvePrecisionFireAcceptanceMask(
        in.solution,
        in.bonePolicy,
        in.userAllowedBoneMask,
        resolvedBoneId,
        &out.limbsExcludedFromFire,
        &out.limbsAllowedByLeakShot,
        &out.limbsAllowedByExecute);
    return out;
}

// ============================================================================
// BehaviorBoneResolver Facade
// ============================================================================

void BehaviorBoneResolver::Reset() noexcept {
    continuous_.Reset();
    precision_.Reset();
    twoStage_.Reset();
}

BoneResolverOutput BehaviorBoneResolver::Resolve(BehaviorKind kind,
                                                 const BoneResolverInput& in) noexcept {
    switch (kind) {
    case BehaviorKind::Tracking:
        return continuous_.Resolve(in);
    case BehaviorKind::Flick:
    case BehaviorKind::MagneticTrigger:
        return precision_.Resolve(in);
    case BehaviorKind::Flick2nd:
        return twoStage_.Resolve(in);
    default:
        return continuous_.Resolve(in);
    }
}

} // namespace OW::Remake
