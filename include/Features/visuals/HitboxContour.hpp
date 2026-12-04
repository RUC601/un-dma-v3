#pragma once

#include "Game/Entity.hpp"
#include "Game/Overwatch.hpp"
#include "Utils/Types.hpp"
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <imgui.h>
#include <span>
#include <vector>

namespace OverlayRenderDetail {

namespace HitboxContourDetail {

struct ContourScreenCircle {
    Vector2 center{};
    float radius = 0.0f;
};

struct ContourFillSpan {
    int y = 0;
    int x0 = 0;
    int x1 = 0;
};

// Populates the marching-squares SDF grid into a caller-reusable buffer using an exact
// squared-distance early-out (r + 1.05 * step) and sqrtf instead of per-cell std::hypot.
// Any vertex adjacent to an inside (>0) vertex is mathematically guaranteed to have
// dist <= r + step for the winning circle, so pruning beyond r + 1.05*step preserves
// exact marching-squares cell codes and edge zero-crossing interpolations.
inline void FillContourSdfGrid(std::span<const ContourScreenCircle> circles,
                               float minX,
                               float minY,
                               float step,
                               int cols,
                               int rows,
                               std::vector<float>& grid) {
    if (cols <= 0 || rows <= 0 || !(step > 0.0f) ||
        !std::isfinite(step) || !std::isfinite(minX) || !std::isfinite(minY)) {
        grid.clear();
        return;
    }
    const size_t stride = static_cast<size_t>(cols + 1);
    grid.assign(stride * static_cast<size_t>(rows + 1), -FLT_MAX);

    for (const auto& circle : circles) {
        if (!std::isfinite(circle.center.X) || !std::isfinite(circle.center.Y) ||
            !std::isfinite(circle.radius) || circle.radius <= 0.0f) {
            continue;
        }
        const float fx0 = std::floor((circle.center.X - circle.radius - minX) / step) - 1.0f;
        const float fx1 = std::ceil((circle.center.X + circle.radius - minX) / step) + 1.0f;
        const float fy0 = std::floor((circle.center.Y - circle.radius - minY) / step) - 1.0f;
        const float fy1 = std::ceil((circle.center.Y + circle.radius - minY) / step) + 1.0f;
        if (std::isnan(fx0) || std::isnan(fx1) || std::isnan(fy0) || std::isnan(fy1))
            continue;
        const int x0 = static_cast<int>(std::clamp(fx0, 0.0f, static_cast<float>(cols + 1)));
        const int x1 = static_cast<int>(std::clamp(fx1, -1.0f, static_cast<float>(cols)));
        const int y0 = static_cast<int>(std::clamp(fy0, 0.0f, static_cast<float>(rows + 1)));
        const int y1 = static_cast<int>(std::clamp(fy1, -1.0f, static_cast<float>(rows)));
        if (x0 > x1 || y0 > y1)
            continue;

        const float maxDist = circle.radius + step * 1.05f;
        const float maxDistSq = maxDist * maxDist;
        // Require finite maxDistSq AND preserved float32 pruning margin above r + step
        // so large radii (e.g. >= 2^24 where r + 1.05*step rounds back to r) fall back
        // to std::hypot instead of pruning valid adjacent outside vertices.
        const bool fastMetric =
            std::isfinite(maxDistSq) &&
            maxDist <= 1e6f &&
            (maxDist - circle.radius) >= step * 1.01f;

        for (int y = y0; y <= y1; ++y) {
            const float dy = (minY + static_cast<float>(y) * step) - circle.center.Y;
            const float dySq = dy * dy;
            if (fastMetric && dySq >= maxDistSq)
                continue;
            float* rowPtr = grid.data() + static_cast<size_t>(y) * stride;
            for (int x = x0; x <= x1; ++x) {
                const float dx = (minX + static_cast<float>(x) * step) - circle.center.X;
                float signedVal = 0.0f;
                if (fastMetric) {
                    const float distSq = dx * dx + dySq;
                    if (distSq >= maxDistSq)
                        continue;
                    signedVal = circle.radius - std::sqrt(distSq);
                } else {
                    signedVal = circle.radius - std::hypot(dx, dy);
                }
                if (signedVal > rowPtr[x])
                    rowPtr[x] = signedVal;
            }
        }
    }
}

// Coalesces contiguous filled marching-squares cells (code != 0) per scanline row into
// horizontal spans [x0, x1) so uniform 2D fill emits one quad per run instead of per cell.
inline void CollectContourFillSpans(std::span<const float> grid,
                                    int cols,
                                    int rows,
                                    std::vector<ContourFillSpan>& outSpans) {
    outSpans.clear();
    if (cols <= 0 || rows <= 0)
        return;
    const size_t stride = static_cast<size_t>(cols + 1);
    if (grid.size() < stride * static_cast<size_t>(rows + 1))
        return;

    for (int y = 0; y < rows; ++y) {
        const float* row0 = grid.data() + static_cast<size_t>(y) * stride;
        const float* row1 = row0 + stride;
        int runStart = -1;
        for (int x = 0; x < cols; ++x) {
            const bool filled =
                (row0[x] > 0.0f) || (row0[x + 1] > 0.0f) ||
                (row1[x + 1] > 0.0f) || (row1[x] > 0.0f);
            if (filled) {
                if (runStart < 0)
                    runStart = x;
            } else if (runStart >= 0) {
                outSpans.push_back({y, runStart, x});
                runStart = -1;
            }
        }
        if (runStart >= 0)
            outSpans.push_back({y, runStart, cols});
    }
}

} // namespace HitboxContourDetail

// Draws the projected union of native sphere/capsule collision shapes. The
// caller owns the frame snapshot; this module only performs screen projection
// and emits overlay primitives.
bool DrawNativeHitboxContour(const OW::c_entity& entity,
                             const OW::Matrix& view,
                             ImU32 outline,
                             const ImVec4& fill,
                             float thickness,
                             Vector2 offset,
                             bool drawContour,
                             bool drawFill);

// Draws the same projected union for the static model-shape fallback used by
// World and Nexon profiles when native collision-shape reads are unavailable.
bool DrawModelHitboxContour(const OW::c_entity& entity,
                            const OW::Matrix& view,
                            ImU32 outline,
                            const ImVec4& fill,
                            float thickness,
                            Vector2 offset,
                            bool drawContour,
                            bool drawFill);

}
