#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <span>

#include "Game/Entity.hpp"
#include "Game/HeroGeometrySpec.hpp"
#include "Game/V3Raycast.hpp"
#include "Utils/Types.hpp"

namespace OW::Visibility {

inline constexpr size_t kMaxBoneWorldShapes = 32;

// Fixed-capacity, stack-allocated world-space capsule buffer for a single bone.
// Eliminates per-frame std::vector heap allocations and consolidates the capsule
// world-transform logic shared across actor raycast, behind-cover lead guard,
// multipoint edge sweep, and trigger crosshair-impact verification.
struct BoneWorldShapeBuffer {
    std::array<V3Raycast::WorldShape, kMaxBoneWorldShapes> shapes{};
    size_t count = 0;
    float maxRadius = 0.0f;

    bool Empty() const noexcept { return count == 0; }

    std::span<const V3Raycast::WorldShape> Span() const noexcept {
        return {shapes.data(), count};
    }

    std::span<V3Raycast::WorldShape> MutableSpan() noexcept {
        return {shapes.data(), count};
    }
};

// Transforms all native capsule shapes matching boneId from model space into world space.
// - extraDisplacement: added after (entity.pos - sample.world.sampleAnchor) (e.g. lead
//   displacement or trigger sample-age displacement).
// - radiusScaleFactor: multiplier applied to capsule radius (use 1.0f before V3Raycast::TraceNative
//   which applies hitboxScalePercent internally; use hitboxScalePercent/100.0f before
//   HybridRay::ProbeBoneMultipoints so generated edge points stay strictly within hit window).
inline BoneWorldShapeBuffer BuildBoneWorldShapes(
    const c_entity& entity,
    int boneId,
    const Vector3& extraDisplacement = {},
    float radiusScaleFactor = 1.0f,
    bool requireExplicitCritical = false) noexcept
{
    BoneWorldShapeBuffer out{};
    const auto& sample = entity.native_hitboxes;
    if (sample.shapes.empty() || sample.poses.empty()) {
        return out;
    }

    const float worldScale = (std::min)({
        sample.world.record.scale[0],
        sample.world.record.scale[1],
        sample.world.record.scale[2]});
    if (!std::isfinite(worldScale) || worldScale <= 0.0f ||
        !std::isfinite(radiusScaleFactor) || radiusScaleFactor <= 0.0f) {
        return out;
    }

    const Vector3 shapeShift = (entity.pos - sample.world.sampleAnchor) + extraDisplacement;
    if (!std::isfinite(shapeShift.X) || !std::isfinite(shapeShift.Y) || !std::isfinite(shapeShift.Z)) {
        return out;
    }

    const size_t limit = (std::min)(sample.shapes.size(), sample.poses.size());
    for (size_t i = 0; i < limit && out.count < kMaxBoneWorldShapes; ++i) {
        const auto& src = sample.shapes[i];
        const auto& pose = sample.poses[i];
        if (!NativeShapeMatchesBoneId(src.boneId, boneId, src.critical, requireExplicitCritical) ||
            !pose.Valid() ||
            !std::isfinite(src.radius) || src.radius <= 0.0f) {
            continue;
        }
        const float poseScale = (std::min)({pose.scale[0], pose.scale[1], pose.scale[2]});
        if (!std::isfinite(poseScale) || poseScale <= 0.0f) {
            continue;
        }

        V3Raycast::WorldShape ws{};
        ws.a = sample.world.TransformPoint(ModelShapes::Transform(src.a, pose)) + shapeShift;
        ws.b = sample.world.TransformPoint(ModelShapes::Transform(src.b, pose)) + shapeShift;
        ws.radius = src.radius * poseScale * worldScale * radiusScaleFactor;
        ws.mappedBone = src.boneId;
        ws.critical = src.critical;
        if (!std::isfinite(ws.a.X) || !std::isfinite(ws.a.Y) || !std::isfinite(ws.a.Z) ||
            !std::isfinite(ws.b.X) || !std::isfinite(ws.b.Y) || !std::isfinite(ws.b.Z) ||
            !std::isfinite(ws.radius) || ws.radius <= 0.0f) {
            continue;
        }
        out.maxRadius = (std::max)(out.maxRadius, ws.radius);
        out.shapes[out.count++] = ws;
    }
    return out;
}

// Scales all capsule radii in an existing BoneWorldShapeBuffer (e.g. reusing unscaled
// TraceNative shapes for multipoint exposure ratio probing without recomputing transforms).
inline BoneWorldShapeBuffer ScaleBoneWorldShapes(
    const BoneWorldShapeBuffer& src,
    float radiusScaleFactor) noexcept
{
    BoneWorldShapeBuffer out{};
    if (!std::isfinite(radiusScaleFactor) || radiusScaleFactor <= 0.0f) {
        return out;
    }
    for (size_t i = 0; i < src.count && i < kMaxBoneWorldShapes; ++i) {
        V3Raycast::WorldShape ws = src.shapes[i];
        ws.radius *= radiusScaleFactor;
        if (!std::isfinite(ws.radius) || ws.radius <= 0.0f) {
            continue;
        }
        out.maxRadius = (std::max)(out.maxRadius, ws.radius);
        out.shapes[out.count++] = ws;
    }
    return out;
}

}  // namespace OW::Visibility

namespace OW {

using Visibility::BoneWorldShapeBuffer;
using Visibility::BuildBoneWorldShapes;
using Visibility::ScaleBoneWorldShapes;

}  // namespace OW
