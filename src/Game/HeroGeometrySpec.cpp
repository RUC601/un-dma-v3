#include "Game/HeroGeometrySpec.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>

#include <DirectXMath.h>

#include "Game/Structs.hpp"
#include "Game/PresentationTiming.hpp"
#include "Utils/Config.hpp"

namespace OW {
namespace {

using DirectX::XMFLOAT3;
using DirectX::XMMATRIX;
using DirectX::XMMatrixRotationY;
using DirectX::XMLoadFloat3;
using DirectX::XMStoreFloat3;
using DirectX::XMVector3Transform;

constexpr std::string_view kGeometryDataNote =
    "Compiled fallback geometry; evidence: research/weapon-data-sources-20261104/legacy-v2-data; conservative non-public measurements.";

constexpr std::array<BoneHitboxSpec, 18> kFallbackBones = {
    BoneHitboxSpec{ BONE_HEAD, "head", 0.16f, Vector3{}, "sphere", "", kGeometryDataNote, 0.20f },
    BoneHitboxSpec{ BONE_NECK, "neck", 0.14f, Vector3{}, "sphere", "", kGeometryDataNote, 0.20f },
    BoneHitboxSpec{ BONE_CHEST, "chest", 0.22f, Vector3{}, "sphere", "", kGeometryDataNote, 0.20f },
    BoneHitboxSpec{ BONE_BODY, "body", 0.22f, Vector3{}, "sphere", "", kGeometryDataNote, 0.20f },
    BoneHitboxSpec{ BONE_BODY_BOT, "lower_body", 0.20f, Vector3{}, "sphere", "", kGeometryDataNote, 0.20f },
    BoneHitboxSpec{ BONE_PELVIS, "pelvis", 0.20f, Vector3{}, "sphere", "", kGeometryDataNote, 0.20f },
    BoneHitboxSpec{ BONE_R_SHOULDER, "right_shoulder", 0.13f, Vector3{}, "sphere", "", kGeometryDataNote, 0.20f },
    BoneHitboxSpec{ BONE_L_SHOULDER, "left_shoulder", 0.13f, Vector3{}, "sphere", "", kGeometryDataNote, 0.20f },
    BoneHitboxSpec{ BONE_R_ELBOW, "right_elbow", 0.11f, Vector3{}, "sphere", "", kGeometryDataNote, 0.15f },
    BoneHitboxSpec{ BONE_L_ELBOW, "left_elbow", 0.11f, Vector3{}, "sphere", "", kGeometryDataNote, 0.15f },
    BoneHitboxSpec{ BONE_R_HAND, "right_hand", 0.10f, Vector3{}, "sphere", "", kGeometryDataNote, 0.20f },
    BoneHitboxSpec{ BONE_L_HAND, "left_hand", 0.10f, Vector3{}, "sphere", "", kGeometryDataNote, 0.20f },
    BoneHitboxSpec{ BONE_R_KNEE, "right_knee", 0.12f, Vector3{}, "sphere", "", kGeometryDataNote, 0.15f },
    BoneHitboxSpec{ BONE_L_KNEE, "left_knee", 0.12f, Vector3{}, "sphere", "", kGeometryDataNote, 0.15f },
    BoneHitboxSpec{ BONE_R_SHANK, "right_shank", 0.11f, Vector3{}, "sphere", "", kGeometryDataNote, 0.15f },
    BoneHitboxSpec{ BONE_L_SHANK, "left_shank", 0.11f, Vector3{}, "sphere", "", kGeometryDataNote, 0.15f },
    BoneHitboxSpec{ BONE_R_ANKLE, "right_ankle", 0.10f, Vector3{}, "sphere", "", kGeometryDataNote, 0.15f },
    BoneHitboxSpec{ BONE_L_ANKLE, "left_ankle", 0.10f, Vector3{}, "sphere", "", kGeometryDataNote, 0.15f },
};

constexpr HeroGeometrySpec kFallbackGeometry{
    0,
    "fallback",
    kFallbackBones.data(),
    static_cast<int>(kFallbackBones.size())
};

bool IsZeroOffset(const Vector3& value)
{
    return value.X == 0.0f && value.Y == 0.0f && value.Z == 0.0f;
}

bool IsFiniteVector(const Vector3& value)
{
    return std::isfinite(value.X) && std::isfinite(value.Y) && std::isfinite(value.Z);
}

bool NativeHitboxSampleUsableInternal(const c_entity& entity, uint32_t now)
{
    const auto& sample = entity.native_hitboxes;
    return sample.Matches(entity.VelocityBase, entity.skeleton_revision) &&
        PresentationTiming::Fresh(sample.tick, now);
}

float Dot(const Vector3& a, const Vector3& b)
{
    return a.X * b.X + a.Y * b.Y + a.Z * b.Z;
}

float RayAxisDistanceSquared(const Vector3& a, const Vector3& b, const Vector3& unitRay)
{
    const auto distanceToRay = [&](const Vector3& point) {
        const auto perpendicular = point - unitRay * (std::max)(0.0f, Dot(point, unitRay));
        return Dot(perpendicular, perpendicular);
    };
    const Vector3 axis = b - a;
    const float axisLengthSquared = Dot(axis, axis);
    if (axisLengthSquared <= 0.00000001f)
        return distanceToRay(a);

    const float closestToOrigin = std::clamp(-Dot(a, axis) / axisLengthSquared, 0.0f, 1.0f);
    float distance = (std::min)({distanceToRay(a), distanceToRay(b),
        distanceToRay(a + axis * closestToOrigin)});
    const Vector3 projectedAxis = axis - unitRay * Dot(axis, unitRay);
    const float projectedLengthSquared = Dot(projectedAxis, projectedAxis);
    if (projectedLengthSquared > 0.00000001f) {
        const float closestOnAxis = std::clamp(-Dot(a, projectedAxis) / projectedLengthSquared, 0.0f, 1.0f);
        distance = (std::min)(distance, distanceToRay(a + axis * closestOnAxis));
    }
    return distance;
}

float DistanceSquaredPointSegment(const Vector3& point, const Vector3& a, const Vector3& b)
{
    const Vector3 axis = b - a;
    const float lengthSquared = Dot(axis, axis);
    if (lengthSquared <= 0.00000001f)
        return point.DistTo(a) * point.DistTo(a);
    const float t = std::clamp(Dot(point - a, axis) / lengthSquared, 0.0f, 1.0f);
    const Vector3 closest = a + axis * t;
    const Vector3 delta = point - closest;
    return Dot(delta, delta);
}

float DistanceSquaredSegmentSegment(const Vector3& p1, const Vector3& q1,
                                    const Vector3& p2, const Vector3& q2)
{
    const Vector3 d1 = q1 - p1;
    const Vector3 d2 = q2 - p2;
    const Vector3 r = p1 - p2;
    const float a = Dot(d1, d1);
    const float e = Dot(d2, d2);
    const float f = Dot(d2, r);
    float s = 0.0f;
    float t = 0.0f;
    constexpr float epsilon = 0.00000001f;
    if (a <= epsilon && e <= epsilon)
        return Dot(r, r);
    if (a <= epsilon) {
        s = 0.0f;
        t = std::clamp(f / e, 0.0f, 1.0f);
    } else {
        const float c = Dot(d1, r);
        if (e <= epsilon) {
            t = 0.0f;
            s = std::clamp(-c / a, 0.0f, 1.0f);
        } else {
            const float b = Dot(d1, d2);
            const float denominator = a * e - b * b;
            if (denominator != 0.0f)
                s = std::clamp((b * f - c * e) / denominator, 0.0f, 1.0f);
            t = (b * s + f) / e;
            if (t < 0.0f) {
                t = 0.0f;
                s = std::clamp(-c / a, 0.0f, 1.0f);
            } else if (t > 1.0f) {
                t = 1.0f;
                s = std::clamp((b - c) / a, 0.0f, 1.0f);
            }
        }
    }
    const Vector3 delta = r + d1 * s - d2 * t;
    return Dot(delta, delta);
}

Vector3 TrajectoryPosition(const ProjectileTrajectory& trajectory, float time)
{
    return trajectory.origin + (trajectory.initialVelocity - trajectory.targetVelocity) * time +
        trajectory.acceleration * (0.5f * time * time);
}

bool ContinuousTrajectoryIntersectsHitboxInternal(const ProjectileTrajectory& trajectory,
                                          const HitboxSegment& hitbox,
                                          float projectileRadius,
                                          float* hitTimeSeconds)
{
    if (hitTimeSeconds)
        *hitTimeSeconds = 0.0f;
    if (!IsFiniteVector(trajectory.origin) || !IsFiniteVector(trajectory.initialVelocity) ||
        !IsFiniteVector(trajectory.acceleration) || !IsFiniteVector(hitbox.a) ||
        !IsFiniteVector(hitbox.b) || !std::isfinite(hitbox.radius) || hitbox.radius <= 0.0f ||
        !std::isfinite(projectileRadius) || projectileRadius < 0.0f ||
        !std::isfinite(trajectory.maxTimeSeconds) || trajectory.maxTimeSeconds <= 0.0f)
        return false;

    const float radius = hitbox.radius + projectileRadius;
    const float radiusSquared = radius * radius;
    const float accelerationMagnitude = trajectory.acceleration.Size();
    constexpr int maxDepth = 18;
    constexpr float minimumInterval = 1.0f / 4096.0f;
    const auto distanceToAxisSquared = [&](const Vector3& point) {
        return DistanceSquaredPointSegment(point, hitbox.a, hitbox.b);
    };
    const Vector3 t0Point = TrajectoryPosition(trajectory, 0.0f);
    if (distanceToAxisSquared(t0Point) <= radiusSquared) {
        if (hitTimeSeconds) *hitTimeSeconds = 0.0f;
        return true;
    }
    const Vector3 tMaxPoint = TrajectoryPosition(trajectory, trajectory.maxTimeSeconds);
    if (distanceToAxisSquared(tMaxPoint) <= radiusSquared) {
        if (hitTimeSeconds) *hitTimeSeconds = trajectory.maxTimeSeconds;
        return true;
    }
    const auto search = [&](const auto& self, float start, float end,
                            const Vector3& startPoint, const Vector3& endPoint, int depth) -> bool {
        const float chordDistanceSquared = DistanceSquaredSegmentSegment(
            startPoint, endPoint, hitbox.a, hitbox.b);
        const float interval = end - start;
        const float curveDeviation = accelerationMagnitude * interval * interval * 0.125f;
        const float lowerDistance = std::sqrt((std::max)(0.0f, chordDistanceSquared)) - curveDeviation;
        if (lowerDistance > radius)
            return false;

        const float middle = (start + end) * 0.5f;
        const Vector3 middlePoint = TrajectoryPosition(trajectory, middle);
        if (distanceToAxisSquared(middlePoint) <= radiusSquared) {
            if (hitTimeSeconds) *hitTimeSeconds = middle;
            return true;
        }
        if (depth >= maxDepth || interval <= minimumInterval)
            return false;
        return self(self, start, middle, startPoint, middlePoint, depth + 1) ||
               self(self, middle, end, middlePoint, endPoint, depth + 1);
    };
    return search(search, 0.0f, trajectory.maxTimeSeconds, t0Point, tMaxPoint, 0);
}

Vector3 NativeShapeCenter(const c_entity& entity,
                          const ModelShapes::Shape& shape,
                          const ModelShapes::Pose& pose)
{
    const Vector3 local = shape.a + (shape.b - shape.a) * 0.5f;
    return entity.native_hitboxes.world.TransformPoint(ModelShapes::Transform(local, pose)) +
        (entity.pos - entity.native_hitboxes.world.sampleAnchor);
}

Vector3 NativeBoneReference(const c_entity& entity, int boneId)
{
    switch (boneId) {
    case BONE_HEAD: return entity.head_pos;
    case BONE_NECK: return entity.neck_pos;
    case BONE_CHEST: return entity.chest_pos;
    case BONE_PELVIS:
        if (entity.skeleton_bone_valid.size() > 3 && entity.skeleton_bone_valid[3])
            return entity.skeleton_bones[3];
        return entity.pos;
    default: return entity.pos;
    }
}

// Fallback index for exotic/future hero rigs when no shape matches NativeShapeMatchesBoneId:
// selects the single valid native shape closest to NativeBoneReference within 0.55 m.
std::optional<size_t> FindClosestFallbackNativeShapeIndex(const c_entity& entity, int boneId)
{
    const auto& sample = entity.native_hitboxes;
    const Vector3 reference = NativeBoneReference(entity, boneId);
    if (!IsFiniteVector(reference) || IsZeroOffset(reference))
        return std::nullopt;
    constexpr float kMaxFallbackDistanceM = 0.55f;
    std::optional<size_t> bestIndex;
    float bestDistance = kMaxFallbackDistanceM;
    for (size_t i = 0; i < sample.shapes.size() && i < sample.poses.size(); ++i) {
        const auto& shape = sample.shapes[i];
        const auto& pose = sample.poses[i];
        if (!std::isfinite(shape.radius) || shape.radius <= 0.0f || !pose.Valid())
            continue;
        if (boneId != BONE_HEAD && shape.critical == ModelShapes::CriticalState::Critical)
            continue;
        const Vector3 center = NativeShapeCenter(entity, shape, pose);
        if (!IsFiniteVector(center))
            continue;
        const float dist = reference.DistTo(center);
        if (std::isfinite(dist) && dist < bestDistance) {
            bestDistance = dist;
            bestIndex = i;
        }
    }
    return bestIndex;
}

} // namespace

bool NativeHitboxSampleUsable(const c_entity& entity, uint32_t now)
{
    return NativeHitboxSampleUsableInternal(entity, now);
}

bool ContinuousTrajectoryIntersectsHitbox(const ProjectileTrajectory& trajectory,
                                          const HitboxSegment& hitbox,
                                          float projectileRadius,
                                          float* hitTimeSeconds)
{
    return ContinuousTrajectoryIntersectsHitboxInternal(
        trajectory, hitbox, projectileRadius, hitTimeSeconds);
}

const HeroGeometrySpec* ResolveHeroGeometrySpec(uint64_t heroId)
{
    (void)heroId;
    return &kFallbackGeometry;
}

const BoneHitboxSpec* ResolveBoneHitboxSpec(uint64_t heroId, int boneId)
{
    const HeroGeometrySpec* geometry = ResolveHeroGeometrySpec(heroId);
    if (!geometry || !geometry->bones || geometry->boneCount <= 0)
        return nullptr;

    for (int index = 0; index < geometry->boneCount; ++index) {
        const BoneHitboxSpec& bone = geometry->bones[index];
        if (bone.boneId == boneId)
            return &bone;
    }

    return nullptr;
}

float ResolveBoneHitboxRadius(uint64_t heroId, int boneId, float fallbackRadius)
{
    const BoneHitboxSpec* spec = ResolveBoneHitboxSpec(heroId, boneId);
    if (spec && spec->radiusWorld > 0.0f)
        return spec->radiusWorld;
    return (std::max)(0.0f, fallbackRadius);
}

float EffectiveExpandedHitboxRadius(float shapeRadius,
                                    float projectileRadius,
                                    float hitboxScalePercent)
{
    if (!std::isfinite(shapeRadius) || shapeRadius <= 0.0f || !std::isfinite(hitboxScalePercent))
        return 0.0f;
    const float safeProjectile = std::isfinite(projectileRadius) ? (std::max)(0.0f, projectileRadius) : 0.0f;
    return (shapeRadius + safeProjectile) * Config::HitboxScaleMultiplier(hitboxScalePercent);
}

Vector3 ComputeReverseLateralAimOffset(const Vector3& camera,
                                       const Vector3& rawAimPoint,
                                       const Vector3& predictedAimPoint,
                                       const Vector3& targetVelocity,
                                       float effectiveHitRadius,
                                       float projectileRadius,
                                       float hitboxScalePercent)
{
    if (!IsFiniteVector(camera) || !IsFiniteVector(rawAimPoint) ||
        !IsFiniteVector(predictedAimPoint) || !IsFiniteVector(targetVelocity) ||
        !std::isfinite(effectiveHitRadius) || effectiveHitRadius <= 0.0f ||
        !std::isfinite(hitboxScalePercent) || hitboxScalePercent <= 0.0f) {
        return {};
    }

    const Vector3 los = predictedAimPoint - camera;
    const float distance = los.Size();
    if (!std::isfinite(distance) || distance <= 0.0001f)
        return {};

    const Vector3 unitLos = los / distance;
    const Vector3 lateralVelocity = targetVelocity - unitLos * Dot(targetVelocity, unitLos);
    const float lateralSpeed = lateralVelocity.Size();
    if (!std::isfinite(lateralSpeed) || lateralSpeed <= 0.10f)
        return {};

    const Vector3 lateralDir = lateralVelocity / lateralSpeed;
    const float lateralLeadMeters = Dot(predictedAimPoint - rawAimPoint, lateralDir);
    if (!std::isfinite(lateralLeadMeters) || lateralLeadMeters <= 0.0001f)
        return {};

    const float maxSafeOffset = effectiveHitRadius * 0.5f;
    const float requestedOffset = (std::isfinite(projectileRadius) && projectileRadius > 0.0f)
        ? projectileRadius
        : (effectiveHitRadius * 0.25f);
    const float offsetMeters = std::clamp(
        requestedOffset,
        0.0f,
        (std::min)(maxSafeOffset, lateralLeadMeters));
    if (!std::isfinite(offsetMeters) || offsetMeters <= 0.00001f)
        return {};

    return lateralDir * (-offsetMeters);
}

float ResolveEffectiveHitWindow(uint64_t heroId,
                                int boneId,
                                const WeaponSpec* weapon,
                                float hitboxScalePercent,
                                float fallbackBoneRadius,
                                float projectileRadiusOverride)
{
    const float boneRadius = ResolveBoneHitboxRadius(heroId, boneId, fallbackBoneRadius);
    const float projectileRadius = projectileRadiusOverride >= 0.0f
        ? (std::max)(0.0f, projectileRadiusOverride)
        : (weapon ? (std::max)(0.0f, weapon->projectile.projectileRadius) : 0.0f);
    return EffectiveExpandedHitboxRadius(boneRadius, projectileRadius, hitboxScalePercent);
}

float ResolveEffectiveHitWindow(const c_entity& entity,
                                int boneId,
                                const WeaponSpec* weapon,
                                float hitboxScalePercent,
                                float fallbackBoneRadius,
                                float projectileRadiusOverride)
{
    float boneRadius = ResolveBoneHitboxRadius(entity.HeroID, boneId, fallbackBoneRadius);
    if (NativeHitboxSampleUsableInternal(entity, GetTickCount())) {
        const Vector3 reference = NativeBoneReference(entity, boneId);
        float nearestDistance = (std::numeric_limits<float>::max)();
        float nativeRadius = 0.0f;
        for (size_t index = 0; index < entity.native_hitboxes.shapes.size(); ++index) {
            const auto& shape = entity.native_hitboxes.shapes[index];
            if (!NativeShapeMatchesBoneId(shape.boneId, boneId, shape.critical, false) ||
                index >= entity.native_hitboxes.poses.size())
                continue;
            const Vector3 center = NativeShapeCenter(entity, shape, entity.native_hitboxes.poses[index]);
            const float distance = IsFiniteVector(reference) && IsFiniteVector(center)
                ? reference.DistTo(center) : (std::numeric_limits<float>::max)();
            if (distance < nearestDistance) {
                nearestDistance = distance;
                nativeRadius = shape.radius;
            }
        }
        if (nativeRadius > 0.0f && std::isfinite(nativeRadius))
            boneRadius = nativeRadius;
    }
    const float projectileRadius = projectileRadiusOverride >= 0.0f
        ? (std::max)(0.0f, projectileRadiusOverride)
        : (weapon ? (std::max)(0.0f, weapon->projectile.projectileRadius) : 0.0f);
    return EffectiveExpandedHitboxRadius(boneRadius, projectileRadius, hitboxScalePercent);
}

int AimBoneToSkeletonBoneId(int aimBone)
{
    switch (aimBone) {
    case Config::kAimBoneHead:
        return BONE_HEAD;
    case Config::kAimBoneNeck:
        return BONE_NECK;
    case Config::kAimBoneChest:
    case Config::kAimBoneClosest:
    default:
        return BONE_CHEST;
    }
}

bool IsCoreHitboxBoneId(int boneId)
{
    return boneId == BONE_HEAD || boneId == BONE_NECK || boneId == BONE_CHEST;
}

Vector3 ResolveBoneHitboxOffsetLocal(uint64_t heroId, int boneId)
{
    const BoneHitboxSpec* spec = ResolveBoneHitboxSpec(heroId, boneId);
    return spec ? spec->centerOffsetLocal : Vector3{};
}

Vector3 ResolveBoneHitboxCenter(const c_entity& entity, int boneId, const Vector3& bonePoint)
{
    const Vector3 offset = ResolveBoneHitboxOffsetLocal(entity.HeroID, boneId);
    if (IsZeroOffset(offset) || !IsFiniteVector(bonePoint))
        return bonePoint;

    XMFLOAT3 localOffset(offset.X, offset.Y, offset.Z);
    XMFLOAT3 rotatedOffset{};
    const XMMATRIX rotMatrix = XMMatrixRotationY(entity.Rot.X);
    XMStoreFloat3(
        &rotatedOffset,
        XMVector3Transform(XMLoadFloat3(&localOffset), rotMatrix));
    return bonePoint + Vector3(rotatedOffset.x, rotatedOffset.y, rotatedOffset.z);
}

bool TryResolveNativeHitboxCenter(const c_entity& entity, int boneId, Vector3& outPoint)
{
    outPoint = {};
    if (!NativeHitboxSampleUsableInternal(entity, GetTickCount()))
        return false;
    const Vector3 reference = NativeBoneReference(entity, boneId);
    float nearestDistance = (std::numeric_limits<float>::max)();
    for (size_t index = 0; index < entity.native_hitboxes.shapes.size(); ++index) {
        const auto& shape = entity.native_hitboxes.shapes[index];
        if (!NativeShapeMatchesBoneId(shape.boneId, boneId, shape.critical, false) ||
            index >= entity.native_hitboxes.poses.size())
            continue;
        const auto& pose = entity.native_hitboxes.poses[index];
        const Vector3 center = NativeShapeCenter(entity, shape, pose);
        const float distance = IsFiniteVector(reference) && IsFiniteVector(center)
            ? reference.DistTo(center) : (std::numeric_limits<float>::max)();
        if (distance < nearestDistance) {
            nearestDistance = distance;
            outPoint = center;
        }
    }
    return nearestDistance != (std::numeric_limits<float>::max)() &&
        IsFiniteVector(outPoint) && !IsZeroOffset(outPoint);
}

std::optional<float> NativeHitWindowScore(const c_entity& entity, int boneId, uint32_t now,
    const Vector3& origin, const Vector3& direction, const Vector3& predictedDisplacement,
    float projectileRadius, float hitboxScalePercent, bool requireExplicitCritical)
{
    if (!NativeHitboxSampleUsableInternal(entity, now) || !IsFiniteVector(origin) ||
        !IsFiniteVector(direction) || !IsFiniteVector(predictedDisplacement) ||
        !std::isfinite(projectileRadius) || !std::isfinite(hitboxScalePercent))
        return std::nullopt;
    const float rayLength = direction.Size();
    if (!std::isfinite(rayLength))
        return std::nullopt;

    const auto& sample = entity.native_hitboxes;
    const Vector3 unitRay = rayLength > 0.0001f ? direction / rayLength : Vector3{};
    const Vector3 relativeAnchor = entity.pos - sample.world.sampleAnchor + predictedDisplacement - origin;
    const float worldScale = (std::min)({sample.world.record.scale[0], sample.world.record.scale[1],
        sample.world.record.scale[2]});
    std::optional<float> score;
    bool matchedAnyShape = false;
    auto evaluateShape = [&](size_t i) {
        const auto& shape = sample.shapes[i];
        const auto& pose = sample.poses[i];
        if (!std::isfinite(shape.radius) || shape.radius <= 0.0f || !pose.Valid())
            return;
        const Vector3 a = sample.world.TransformPoint(ModelShapes::Transform(shape.a, pose)) + relativeAnchor;
        const Vector3 b = sample.world.TransformPoint(ModelShapes::Transform(shape.b, pose)) + relativeAnchor;
        // Minimum axis scale gives an inscribed radius for non-uniform transforms.
        const float poseScale = (std::min)({pose.scale[0], pose.scale[1], pose.scale[2]});
        const float radius = EffectiveExpandedHitboxRadius(
            shape.radius * poseScale * worldScale, projectileRadius, hitboxScalePercent);
        if (!IsFiniteVector(a) || !IsFiniteVector(b) || !std::isfinite(radius) || radius <= 0.0f)
            return;
        const float normalized = std::sqrt(RayAxisDistanceSquared(a, b, unitRay)) / radius;
        if (std::isfinite(normalized) && (!score || normalized < *score))
            score = normalized;
    };
    for (size_t i = 0; i < sample.shapes.size() && i < sample.poses.size(); ++i) {
        const auto& shape = sample.shapes[i];
        if (!NativeShapeMatchesBoneId(shape.boneId, boneId, shape.critical, requireExplicitCritical))
            continue;
        matchedAnyShape = true;
        evaluateShape(i);
    }
    if (!matchedAnyShape && !requireExplicitCritical) {
        if (const auto fallbackIdx = FindClosestFallbackNativeShapeIndex(entity, boneId))
            evaluateShape(*fallbackIdx);
    }
    return score;
}

std::optional<float> NativeHitWindowScore(const c_entity& entity, int boneId, uint32_t now,
    const Vector3& origin, const Vector3& direction, const NativeHitWindowInput& input,
    const Vector3& extraDisplacement, bool requireExplicitCritical)
{
    if (input.projectileRadius < 0.0f || !IsFiniteVector(origin) || !IsFiniteVector(direction))
        return std::nullopt;
    const float directionLength = direction.Size();
    if (!std::isfinite(directionLength) || directionLength <= 0.0001f)
        return std::nullopt;

    const Vector3 unitDirection = direction / directionLength;
    if (input.projectileSpeed <= 0.0f) {
        Vector3 launchDirection = unitDirection + Vector3(0.0f, input.launchUpBias, 0.0f);
        const float launchLength = launchDirection.Size();
        if (!std::isfinite(launchLength) || launchLength <= 0.0001f)
            return std::nullopt;
        launchDirection = launchDirection / launchLength;
        return NativeHitWindowScore(entity, boneId, now, origin, launchDirection,
            input.displacement + extraDisplacement, input.projectileRadius, input.hitboxScalePercent,
            requireExplicitCritical);
    }

    if (!std::isfinite(input.projectileSpeed) || input.projectileSpeed <= 0.0f ||
        !std::isfinite(input.gravityAcceleration) || !IsFiniteVector(input.targetVelocity))
        return std::nullopt;
    Vector3 launchDirection = unitDirection + Vector3(0.0f, input.launchUpBias, 0.0f);
    const float launchLength = launchDirection.Size();
    if (!std::isfinite(launchLength) || launchLength <= 0.0001f)
        return std::nullopt;
    launchDirection = launchDirection / launchLength;
    const Vector3 initialVelocity = launchDirection * input.projectileSpeed;
    const float maxTime = input.maxFlightSeconds > 0.0f
        ? input.maxFlightSeconds
        : std::clamp(directionLength / input.projectileSpeed * 1.5f + 0.05f, 0.05f, 4.0f);
    const ProjectileTrajectory trajectory{
        origin,
        initialVelocity,
        input.targetVelocity,
        input.gravity ? Vector3(0.0f, -std::fabs(input.gravityAcceleration), 0.0f) : Vector3{},
        maxTime
    };

    if (!NativeHitboxSampleUsableInternal(entity, now))
        return std::nullopt;
    const auto& sample = entity.native_hitboxes;
    const Vector3 relativeAnchor = entity.pos - sample.world.sampleAnchor +
        input.displacement + extraDisplacement;
    const float worldScale = (std::min)({sample.world.record.scale[0], sample.world.record.scale[1],
        sample.world.record.scale[2]});
    std::optional<float> bestHitTime;
    std::optional<float> bestHitScore;
    bool matchedAnyShape = false;
    auto evaluateTrajectoryShape = [&](size_t i) {
        const auto& shape = sample.shapes[i];
        const auto& pose = sample.poses[i];
        if (!std::isfinite(shape.radius) || shape.radius <= 0.0f || !pose.Valid())
            return;
        const Vector3 a = sample.world.TransformPoint(ModelShapes::Transform(shape.a, pose)) + relativeAnchor;
        const Vector3 b = sample.world.TransformPoint(ModelShapes::Transform(shape.b, pose)) + relativeAnchor;
        const float poseScale = (std::min)({pose.scale[0], pose.scale[1], pose.scale[2]});
        const float radius = EffectiveExpandedHitboxRadius(
            shape.radius * poseScale * worldScale, input.projectileRadius, input.hitboxScalePercent);
        if (!IsFiniteVector(a) || !IsFiniteVector(b) || !std::isfinite(radius) || radius <= 0.0f)
            return;
        float hitTime = 0.0f;
        if (ContinuousTrajectoryIntersectsHitboxInternal(trajectory, {a, b, radius}, 0.0f, &hitTime)) {
            const Vector3 impact = TrajectoryPosition(trajectory, hitTime);
            const float score = std::sqrt(DistanceSquaredPointSegment(impact, a, b)) / radius;
            if (!bestHitTime || hitTime < *bestHitTime) {
                bestHitTime = hitTime;
                bestHitScore = score;
            }
        }
    };
    for (size_t i = 0; i < sample.shapes.size() && i < sample.poses.size(); ++i) {
        const auto& shape = sample.shapes[i];
        if (!NativeShapeMatchesBoneId(shape.boneId, boneId, shape.critical, requireExplicitCritical))
            continue;
        matchedAnyShape = true;
        evaluateTrajectoryShape(i);
    }
    if (!matchedAnyShape && !requireExplicitCritical) {
        if (const auto fallbackIdx = FindClosestFallbackNativeShapeIndex(entity, boneId))
            evaluateTrajectoryShape(*fallbackIdx);
    }
    if (!bestHitTime || !bestHitScore)
        return std::nullopt;
    return std::isfinite(*bestHitScore) ? bestHitScore : std::nullopt;
}

bool AnyAllowedNativeHitWindowHit(const c_entity& entity,
                                  uint32_t now,
                                  const Vector3& origin,
                                  const Vector3& direction,
                                  const NativeHitWindowInput& input,
                                  const Vector3& extraDisplacement,
                                  std::span<const AllowedNativeBoneQuery> queries,
                                  SlotStaticBlockedFn staticBlockedFn,
                                  void* staticBlockedCtx)
{
    if (queries.empty() || input.projectileRadius < 0.0f ||
        !IsFiniteVector(origin) || !IsFiniteVector(direction) ||
        !IsFiniteVector(input.displacement) || !IsFiniteVector(extraDisplacement) ||
        !std::isfinite(input.projectileRadius) || !std::isfinite(input.hitboxScalePercent) ||
        !NativeHitboxSampleUsableInternal(entity, now)) {
        return false;
    }

    const float directionLength = direction.Size();
    if (!std::isfinite(directionLength) || directionLength <= 0.0001f)
        return false;

    Vector3 launchDirection = (direction / directionLength) + Vector3(0.0f, input.launchUpBias, 0.0f);
    const float launchLength = launchDirection.Size();
    if (!std::isfinite(launchLength) || launchLength <= 0.0001f)
        return false;
    launchDirection = launchDirection / launchLength;

    const bool isProjectile = input.projectileSpeed > 0.0f;
    ProjectileTrajectory trajectory{};
    if (isProjectile) {
        if (!std::isfinite(input.projectileSpeed) ||
            !std::isfinite(input.gravityAcceleration) ||
            !IsFiniteVector(input.targetVelocity)) {
            return false;
        }
        const float maxTime = input.maxFlightSeconds > 0.0f
            ? input.maxFlightSeconds
            : std::clamp(directionLength / input.projectileSpeed * 1.5f + 0.05f, 0.05f, 4.0f);
        trajectory = ProjectileTrajectory{
            origin,
            launchDirection * input.projectileSpeed,
            input.targetVelocity,
            input.gravity ? Vector3(0.0f, -std::fabs(input.gravityAcceleration), 0.0f) : Vector3{},
            maxTime
        };
    }

    const auto& sample = entity.native_hitboxes;
    const size_t shapeCount = (std::min)(sample.shapes.size(), sample.poses.size());
    if (shapeCount == 0)
        return false;

    const Vector3 totalDisplacement = input.displacement + extraDisplacement;
    const Vector3 hitscanRelativeAnchor = entity.pos - sample.world.sampleAnchor + totalDisplacement - origin;
    const Vector3 projRelativeAnchor = entity.pos - sample.world.sampleAnchor + totalDisplacement;
    const float worldScale = (std::min)({
        sample.world.record.scale[0],
        sample.world.record.scale[1],
        sample.world.record.scale[2]});

    auto shapeHits = [&](size_t shapeIdx) -> bool {
        const auto& shape = sample.shapes[shapeIdx];
        const auto& pose = sample.poses[shapeIdx];
        if (!std::isfinite(shape.radius) || shape.radius <= 0.0f || !pose.Valid())
            return false;
        const float poseScale = (std::min)({pose.scale[0], pose.scale[1], pose.scale[2]});
        const float radius = EffectiveExpandedHitboxRadius(
            shape.radius * poseScale * worldScale, input.projectileRadius, input.hitboxScalePercent);
        if (!std::isfinite(radius) || radius <= 0.0f)
            return false;
        const bool isSphere =
            (shape.a.X == shape.b.X) && (shape.a.Y == shape.b.Y) && (shape.a.Z == shape.b.Z);

        if (!isProjectile) {
            const Vector3 a = sample.world.TransformPoint(ModelShapes::Transform(shape.a, pose)) + hitscanRelativeAnchor;
            const Vector3 b = isSphere
                ? a
                : (sample.world.TransformPoint(ModelShapes::Transform(shape.b, pose)) + hitscanRelativeAnchor);
            if (!IsFiniteVector(a) || (!isSphere && !IsFiniteVector(b)))
                return false;
            float distSq = 0.0f;
            if (isSphere) {
                const float proj = (std::max)(0.0f, Dot(a, launchDirection));
                const Vector3 perp = a - launchDirection * proj;
                distSq = Dot(perp, perp);
            } else {
                distSq = RayAxisDistanceSquared(a, b, launchDirection);
            }
            if (!std::isfinite(distSq) || distSq > radius * radius * 1.00001f)
                return false;
            const float normalized = std::sqrt((std::max)(0.0f, distSq)) / radius;
            return std::isfinite(normalized) && normalized <= 1.0f;
        }

        const Vector3 a = sample.world.TransformPoint(ModelShapes::Transform(shape.a, pose)) + projRelativeAnchor;
        const Vector3 b = isSphere
            ? a
            : (sample.world.TransformPoint(ModelShapes::Transform(shape.b, pose)) + projRelativeAnchor);
        if (!IsFiniteVector(a) || (!isSphere && !IsFiniteVector(b)))
            return false;
        float hitTime = 0.0f;
        if (!ContinuousTrajectoryIntersectsHitboxInternal(trajectory, {a, b, radius}, 0.0f, &hitTime))
            return false;
        const Vector3 impact = TrajectoryPosition(trajectory, hitTime);
        const float score = std::sqrt(DistanceSquaredPointSegment(impact, a, b)) / radius;
        return std::isfinite(score) && score <= 1.0f;
    };

    constexpr std::array<int, 16> kCanonicalBoneIds{{
        BONE_HEAD,       BONE_NECK,       BONE_CHEST,      BONE_PELVIS,
        BONE_L_SHOULDER, BONE_R_SHOULDER, BONE_L_ELBOW,    BONE_R_ELBOW,
        BONE_L_HAND,     BONE_R_HAND,     BONE_L_KNEE,     BONE_R_KNEE,
        BONE_L_SHANK,    BONE_R_SHANK,    BONE_L_ANKLE,    BONE_R_ANKLE
    }};

    constexpr size_t kShapeBoneMaskTableSize = 388;

    // Single-source-of-truth constexpr lookup table derived directly from
    // NativeShapeMatchesBoneId so the fast path can never drift from it.
    constexpr std::array<uint16_t, kShapeBoneMaskTableSize> kShapeBoneCanonicalMask = [&]() constexpr {
        std::array<uint16_t, kShapeBoneMaskTableSize> table{};
        for (size_t shapeBone = 0; shapeBone < kShapeBoneMaskTableSize; ++shapeBone) {
            uint16_t mask = 0u;
            for (size_t slot = 0; slot < kCanonicalBoneIds.size(); ++slot) {
                if (NativeShapeMatchesBoneId(
                        static_cast<int>(shapeBone),
                        kCanonicalBoneIds[slot],
                        ModelShapes::CriticalState::Ordinary,
                        false)) {
                    mask |= static_cast<uint16_t>(1u << slot);
                }
            }
            table[shapeBone] = mask;
        }
        return table;
    }();

    // Compile-time proof that kShapeBoneCanonicalMask matches NativeShapeMatchesBoneId
    // for every shapeBoneId in [-1..512] across all 16 canonical slots.
    static_assert([&]() constexpr {
        for (int shapeBone = -1; shapeBone <= 512; ++shapeBone) {
            const uint16_t fast = (shapeBone >= 0 && static_cast<size_t>(shapeBone) < kShapeBoneMaskTableSize)
                ? kShapeBoneCanonicalMask[static_cast<size_t>(shapeBone)]
                : uint16_t{0};
            uint16_t expected = 0u;
            for (size_t slot = 0; slot < kCanonicalBoneIds.size(); ++slot) {
                if (NativeShapeMatchesBoneId(
                        shapeBone, kCanonicalBoneIds[slot], ModelShapes::CriticalState::Ordinary, false)) {
                    expected |= static_cast<uint16_t>(1u << slot);
                }
            }
            if (fast != expected)
                return false;
        }
        return true;
    }(), "kShapeBoneCanonicalMask must stay in exact sync with NativeShapeMatchesBoneId");

    auto canonicalSlotForBoneId = [](int boneId) noexcept -> int {
        switch (boneId) {
        case BONE_HEAD:       return 0;
        case BONE_NECK:       return 1;
        case BONE_CHEST:      return 2;
        case BONE_PELVIS:     return 3;
        case BONE_L_SHOULDER: return 4;
        case BONE_R_SHOULDER: return 5;
        case BONE_L_ELBOW:    return 6;
        case BONE_R_ELBOW:    return 7;
        case BONE_L_HAND:     return 8;
        case BONE_R_HAND:     return 9;
        case BONE_L_KNEE:     return 10;
        case BONE_R_KNEE:     return 11;
        case BONE_L_SHANK:    return 12;
        case BONE_R_SHANK:    return 13;
        case BONE_L_ANKLE:    return 14;
        case BONE_R_ANKLE:    return 15;
        default:              return -1;
        }
    };

    auto canonicalMaskForShapeBone = [&](int shapeBoneId) noexcept -> uint16_t {
        if (shapeBoneId >= 0 && static_cast<size_t>(shapeBoneId) < kShapeBoneCanonicalMask.size())
            return kShapeBoneCanonicalMask[static_cast<size_t>(shapeBoneId)];
        return uint16_t{0};
    };

    // Process in chunks of up to 32 queries (standard OW has <= 17 slots so 1 chunk).
    for (size_t chunkStart = 0; chunkStart < queries.size(); chunkStart += 32) {
        const size_t chunkCount = (std::min)(size_t{32}, queries.size() - chunkStart);
        std::array<uint32_t, 16> canonicalToQueryMask{};
        uint32_t requireCritMask = 0u;
        uint32_t customQueryMask = 0u;
        for (size_t q = 0; q < chunkCount; ++q) {
            const auto& query = queries[chunkStart + q];
            const uint32_t qBit = 1u << static_cast<uint32_t>(q);
            if (query.requireExplicitCritical)
                requireCritMask |= qBit;
            const int cSlot = canonicalSlotForBoneId(query.boneId);
            if (cSlot >= 0) {
                canonicalToQueryMask[static_cast<size_t>(cSlot)] |= qBit;
            } else {
                customQueryMask |= qBit;
            }
        }

        uint32_t matchedQueryMask = 0u;
        uint32_t staticBlockedMask = 0u;

        for (size_t i = 0; i < shapeCount; ++i) {
            const auto& shape = sample.shapes[i];
            uint32_t matchMask = 0u;
            const bool isCrit = (shape.critical == ModelShapes::CriticalState::Critical);
            uint16_t cMask = canonicalMaskForShapeBone(shape.boneId);
            if (isCrit)
                cMask |= uint16_t{1u << 0}; // Critical shapes always match BONE_HEAD
            while (cMask != 0u) {
                const unsigned int bitIdx = static_cast<unsigned int>(std::countr_zero(cMask));
                matchMask |= canonicalToQueryMask[bitIdx];
                cMask &= static_cast<uint16_t>(cMask - 1u);
            }
            if (!isCrit)
                matchMask &= ~requireCritMask;
            if (customQueryMask != 0u) {
                uint32_t rem = customQueryMask;
                while (rem != 0u) {
                    const unsigned int q = static_cast<unsigned int>(std::countr_zero(rem));
                    const auto& query = queries[chunkStart + q];
                    if (NativeShapeMatchesBoneId(
                            shape.boneId, query.boneId, shape.critical, query.requireExplicitCritical)) {
                        matchMask |= (1u << q);
                    }
                    rem &= (rem - 1u);
                }
            }
            if (matchMask == 0u)
                continue;
            matchedQueryMask |= matchMask;
            uint32_t unblockedMask = matchMask & ~staticBlockedMask;
            if (unblockedMask == 0u)
                continue;
            if (!shapeHits(i))
                continue;
            while (unblockedMask != 0u) {
                const unsigned int q = static_cast<unsigned int>(std::countr_zero(unblockedMask));
                if (!staticBlockedFn ||
                    !staticBlockedFn(queries[chunkStart + q].slotDistance, staticBlockedCtx)) {
                    return true;
                }
                staticBlockedMask |= (1u << q);
                unblockedMask &= (unblockedMask - 1u);
            }
        }

        // Preserve exact fallback behavior for exotic rigs where no shape explicitly matched a bone.
        for (size_t q = 0; q < chunkCount; ++q) {
            const uint32_t bit = 1u << static_cast<uint32_t>(q);
            const auto& query = queries[chunkStart + q];
            if ((matchedQueryMask & bit) != 0u || query.requireExplicitCritical)
                continue;
            if (const auto fallbackIdx = FindClosestFallbackNativeShapeIndex(entity, query.boneId)) {
                if (shapeHits(*fallbackIdx)) {
                    if (!staticBlockedFn ||
                        !staticBlockedFn(query.slotDistance, staticBlockedCtx)) {
                        return true;
                    }
                }
            }
        }
    }

    return false;
}

namespace {
const bool kRegisterAllowedNativeHitWindowFastPath = []() noexcept {
    AllowedNativeHitWindowFastPath().store(&AnyAllowedNativeHitWindowHit, std::memory_order_release);
    return true;
}();
} // namespace

} // namespace OW
