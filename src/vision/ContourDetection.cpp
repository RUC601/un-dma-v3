#include "vision/ContourDetection.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define UN_VISION_HAS_SSE2 1
#else
#define UN_VISION_HAS_SSE2 0
#endif

namespace V2::Vision {
bool PixelView::valid() const {
    if (!data || width <= 0 || height <= 0 || row0 > bytes ||
        bytes > static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)())) return false;
    const auto pitch = static_cast<std::int64_t>(rowStride);
    const auto line = static_cast<std::int64_t>(width) * 4;
    if (pitch < line && pitch > -line) return false;
    if (static_cast<std::uint64_t>(line) > bytes - row0) return false;
    if (height == 1) return true;
    if (pitch >= 0) return static_cast<std::uint64_t>(pitch) <=
        (static_cast<std::uint64_t>(bytes - row0) - line) / (height - 1);
    const auto magnitude = static_cast<std::uint64_t>(-(pitch + 1)) + 1;
    return magnitude <= row0 / (height - 1);
}
double MonotonicMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
bool ValidateSettings(const Settings& s, std::wstring* error) {
    const auto fail = [&](const wchar_t* text) { if (error) *error = text; return false; };
    if (error) error->clear();
    if (s.capture.width <= 0 || s.capture.height <= 0 || s.capture.width > 8192 || s.capture.height > 8192 ||
        static_cast<std::uint64_t>(s.capture.width) * s.capture.height > 33554432 ||
        !std::isfinite(s.capture.fps) || s.capture.fps < 1.0 || s.capture.fps > 1000.0)
        return fail(L"采集尺寸或帧率无效。");
    if (s.capture.devicePath.empty() && s.capture.deviceName.empty()) return fail(L"请选择采集设备。");
    if (s.capture.devicePath.size() > 32767 || s.capture.deviceName.size() > 1024 ||
        s.capture.devicePath.find(L'\0') != std::wstring::npos || s.capture.deviceName.find(L'\0') != std::wstring::npos)
        return fail(L"采集设备名称或路径无效。");
    if (s.tolerance < 0 || s.tolerance > 128 || s.roiWidth < 1 || s.roiHeight < 1 || s.roiWidth > 8192 || s.roiHeight > 8192)
        return fail(L"颜色容差或检测区域无效。");
    if (!std::isfinite(s.maxFrameAgeMs) || s.maxFrameAgeMs < 1.0 || s.maxFrameAgeMs > 1000.0 ||
        !std::isfinite(s.associationRadiusPx) || s.associationRadiusPx < 0.f || s.associationRadiusPx > 512.f ||
        !std::isfinite(s.contactRadiusPx) || s.contactRadiusPx < 0.f || s.contactRadiusPx > 64.f ||
        s.touchDelayMs < 0 || s.touchDelayMs > 1000 || s.lostGraceMs < 0 || s.lostGraceMs > 1000 ||
        s.minComponentPixels < 1 || s.minComponentPixels > 10000)
        return fail(L"帧龄、轮廓距离或确认时间无效。");
    return true;
}
bool IsFresh(const Frame& frame, const Settings& settings, double nowMs) {
    const double age = nowMs - frame.arrivalMs;
    return frame.sequence != 0 && frame.epoch != 0 && frame.width > 0 && frame.height > 0 &&
        std::isfinite(nowMs) && std::isfinite(frame.arrivalMs) &&
        std::isfinite(settings.maxFrameAgeMs) && age >= 0.0 && age <= settings.maxFrameAgeMs;
}
namespace {
inline std::uint8_t MatchColorsScalar(const unsigned char* pixel, const Settings& settings) noexcept {
    std::uint8_t bits = 0;
    const int b = pixel[0];
    const int g = pixel[1];
    const int r = pixel[2];
    const int tol = settings.tolerance;
    for (std::size_t i = 0; i < settings.colors.size(); ++i) {
        const auto& color = settings.colors[i];
        if (std::abs(r - color.r) <= tol &&
            std::abs(g - color.g) <= tol &&
            std::abs(b - color.b) <= tol)
            bits |= static_cast<std::uint8_t>(1u << i);
    }
    return bits;
}

inline bool MatchRoiRow(const std::uint8_t* rowPixels,
                        std::uint8_t* rowMask,
                        int count,
                        const Settings& settings) noexcept {
    bool anyMatch = false;
    int x = 0;
#if UN_VISION_HAS_SSE2
    static_assert(std::tuple_size_v<decltype(settings.colors)> == 3,
                  "SSE2 MatchRoiRow expects 3 palette colors");
    const __m128i vTol = _mm_set1_epi8(static_cast<char>(static_cast<std::uint8_t>(settings.tolerance)));
    const __m128i vRgbMask = _mm_set1_epi32(0x00FFFFFF);
    const __m128i vZero = _mm_setzero_si128();
    const auto packBgr = [](const Rgb& c) noexcept -> __m128i {
        return _mm_set1_epi32(
            static_cast<int>(c.b) |
            (static_cast<int>(c.g) << 8) |
            (static_cast<int>(c.r) << 16));
    };
    const __m128i vCol0 = packBgr(settings.colors[0]);
    const __m128i vCol1 = packBgr(settings.colors[1]);
    const __m128i vCol2 = packBgr(settings.colors[2]);

    const auto match4 = [&](__m128i vPix, __m128i vCol) noexcept -> unsigned int {
        const __m128i diff = _mm_or_si128(_mm_subs_epu8(vPix, vCol), _mm_subs_epu8(vCol, vPix));
        const __m128i excess = _mm_and_si128(_mm_subs_epu8(diff, vTol), vRgbMask);
        const __m128i eq = _mm_cmpeq_epi32(excess, vZero);
        return static_cast<unsigned int>(_mm_movemask_ps(_mm_castsi128_ps(eq)));
    };

    for (; x + 4 <= count; x += 4) {
        const __m128i vPix = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(rowPixels + static_cast<std::size_t>(x) * 4));
        const unsigned int m0 = match4(vPix, vCol0);
        const unsigned int m1 = match4(vPix, vCol1);
        const unsigned int m2 = match4(vPix, vCol2);
        if ((m0 | m1 | m2) == 0u) {
            constexpr std::uint32_t kZero4 = 0u;
            std::memcpy(rowMask + x, &kZero4, sizeof(kZero4));
            continue;
        }
        anyMatch = true;
        rowMask[x + 0] = static_cast<std::uint8_t>((m0 & 1u) | ((m1 & 1u) << 1) | ((m2 & 1u) << 2));
        rowMask[x + 1] = static_cast<std::uint8_t>(((m0 >> 1) & 1u) | (((m1 >> 1) & 1u) << 1) | (((m2 >> 1) & 1u) << 2));
        rowMask[x + 2] = static_cast<std::uint8_t>(((m0 >> 2) & 1u) | (((m1 >> 2) & 1u) << 1) | (((m2 >> 2) & 1u) << 2));
        rowMask[x + 3] = static_cast<std::uint8_t>(((m0 >> 3) & 1u) | (((m1 >> 3) & 1u) << 1) | (((m2 >> 3) & 1u) << 2));
    }
#endif
    for (; x < count; ++x) {
        const std::uint8_t bits = MatchColorsScalar(rowPixels + static_cast<std::size_t>(x) * 4, settings);
        rowMask[x] = bits;
        if (bits != 0u)
            anyMatch = true;
    }
    return anyMatch;
}

inline void ClearRectZero(Frame& frame, const Rect& rect) noexcept {
    if (frame.width <= 0 || frame.height <= 0)
        return;
    const int left = std::clamp(rect.left, 0, frame.width);
    const int right = std::clamp(rect.right, left, frame.width);
    const int top = std::clamp(rect.top, 0, frame.height);
    const int bottom = std::clamp(rect.bottom, top, frame.height);
    const int span = right - left;
    if (span <= 0 || top >= bottom)
        return;
    for (int y = top; y < bottom; ++y) {
        const std::size_t rowOffset = static_cast<std::size_t>(y) * frame.width + left;
        std::memset(frame.mask.data() + rowOffset, 0, static_cast<std::size_t>(span));
        std::memset(frame.componentIds.data() + rowOffset, 0,
                    static_cast<std::size_t>(span) * sizeof(std::uint32_t));
    }
}

struct BfsCell {
    int x;
    int y;
};
} // namespace

bool DetectContoursReuse(const PixelView& image, const Settings& settings, Frame& frame,
                         bool cleanOutsidePrevRoi, std::wstring* error) {
    const int prevWidth = frame.width;
    const int prevHeight = frame.height;
    const Rect prevRoi = frame.detectionRoi;

    auto resetOnFailure = [&]() {
        frame.width = frame.height = 0;
        frame.pixels.clear();
        frame.mask.clear();
        frame.componentIds.clear();
        frame.components.clear();
        frame.detectionRoi = {};
    };

    if (!ValidateSettings(settings, error)) {
        resetOnFailure();
        return false;
    }
    if (!image.valid() || image.originX != 0 || image.originY != 0 || image.width > 8192 || image.height > 8192 ||
        static_cast<std::uint64_t>(image.width) * image.height > 33554432) {
        resetOnFailure();
        if (error) *error = L"轮廓输入必须是完整、有效的原尺寸 BGRA 图像。";
        return false;
    }

    const auto count = static_cast<std::size_t>(image.width) * image.height;
    const bool canReuseCleanBuffers =
        cleanOutsidePrevRoi &&
        prevWidth == image.width &&
        prevHeight == image.height &&
        frame.mask.size() == count &&
        frame.componentIds.size() == count;

    frame.width = image.width;
    frame.height = image.height;
    frame.components.clear();
    frame.pixels.resize(count * 4);
    const std::size_t rowBytes = static_cast<std::size_t>(image.width) * 4;
    if (image.row0 == 0 && image.rowStride == static_cast<std::ptrdiff_t>(rowBytes)) {
        std::memcpy(frame.pixels.data(), image.data, count * 4);
    } else {
        for (int y = 0; y < image.height; ++y) {
            std::memcpy(frame.pixels.data() + static_cast<std::size_t>(y) * rowBytes,
                image.data + image.row0 + static_cast<std::ptrdiff_t>(y) * image.rowStride,
                rowBytes);
        }
    }

    if (canReuseCleanBuffers) {
        ClearRectZero(frame, prevRoi);
    } else {
        frame.mask.assign(count, 0);
        frame.componentIds.assign(count, 0);
    }

    const int rw = (std::min)(settings.roiWidth, image.width);
    const int rh = (std::min)(settings.roiHeight, image.height);
    const Rect roi{(image.width - rw) / 2, (image.height - rh) / 2,
                   (image.width - rw) / 2 + rw, (image.height - rh) / 2 + rh};
    frame.detectionRoi = roi;

    thread_local std::vector<std::uint8_t> tlRowHasMatch;
    tlRowHasMatch.resize(static_cast<std::size_t>(rh));
    bool anyMatch = false;
    for (int ry = 0; ry < rh; ++ry) {
        const int y = roi.top + ry;
        const std::size_t rowStart = static_cast<std::size_t>(y) * image.width + roi.left;
        const bool rowMatched = MatchRoiRow(
            frame.pixels.data() + rowStart * 4,
            frame.mask.data() + rowStart,
            rw,
            settings);
        tlRowHasMatch[static_cast<std::size_t>(ry)] = rowMatched ? 1u : 0u;
        if (rowMatched)
            anyMatch = true;
    }

    if (!anyMatch) {
        return true;
    }

    // 8-connected pieces of the union of all colours. A colour change never
    // splits the identity into a different target; target ownership is external.
    thread_local std::vector<std::uint8_t> tlVisited;
    thread_local std::vector<BfsCell> tlPending;
    tlVisited.assign(static_cast<std::size_t>(rw) * rh, 0);

    const int width = image.width;
    const int roiLeft = roi.left;
    const int roiTop = roi.top;
    const int roiRightMinus1 = roi.right - 1;
    const int roiBottomMinus1 = roi.bottom - 1;

    for (int ry = 0; ry < rh; ++ry) {
        if (!tlRowHasMatch[static_cast<std::size_t>(ry)])
            continue;
        const int y = roiTop + ry;
        const std::size_t rowBase = static_cast<std::size_t>(y) * width;
        const std::size_t localRowBase = static_cast<std::size_t>(ry) * rw;
        for (int rx = 0; rx < rw; ++rx) {
            const int x = roiLeft + rx;
            const auto index = static_cast<std::uint32_t>(rowBase + x);
            const std::size_t local = localRowBase + rx;
            if (!frame.mask[index] || tlVisited[local])
                continue;

            Component component;
            component.bounds = {x, y, x + 1, y + 1};
            tlPending.clear();
            tlPending.push_back(BfsCell{x, y});
            tlVisited[local] = 1;
            for (std::size_t next = 0; next < tlPending.size(); ++next) {
                const int px = tlPending[next].x;
                const int py = tlPending[next].y;
                const auto current = static_cast<std::uint32_t>(static_cast<std::size_t>(py) * width + px);
                component.pixelIndices.push_back(current);
                component.colorBits |= frame.mask[current];
                if (px < component.bounds.left) component.bounds.left = px;
                if (py < component.bounds.top) component.bounds.top = py;
                if (px + 1 > component.bounds.right) component.bounds.right = px + 1;
                if (py + 1 > component.bounds.bottom) component.bounds.bottom = py + 1;

                const int nyMin = py > roiTop ? py - 1 : roiTop;
                const int nyMax = py < roiBottomMinus1 ? py + 1 : roiBottomMinus1;
                const int nxMin = px > roiLeft ? px - 1 : roiLeft;
                const int nxMax = px < roiRightMinus1 ? px + 1 : roiRightMinus1;
                for (int ny = nyMin; ny <= nyMax; ++ny) {
                    const std::size_t nRowBase = static_cast<std::size_t>(ny) * width;
                    const std::size_t nLocalRowBase = static_cast<std::size_t>(ny - roiTop) * rw;
                    for (int nx = nxMin; nx <= nxMax; ++nx) {
                        const std::size_t nl = nLocalRowBase + static_cast<std::size_t>(nx - roiLeft);
                        if (tlVisited[nl])
                            continue;
                        if (frame.mask[nRowBase + nx]) {
                            tlVisited[nl] = 1;
                            tlPending.push_back(BfsCell{nx, ny});
                        }
                    }
                }
            }
            if (component.pixelIndices.size() < static_cast<std::size_t>(settings.minComponentPixels)) {
                for (auto pixel : component.pixelIndices)
                    frame.mask[pixel] = 0;
            } else {
                component.id = static_cast<std::uint32_t>(frame.components.size() + 1);
                for (auto pixel : component.pixelIndices)
                    frame.componentIds[pixel] = component.id;
                frame.components.push_back(std::move(component));
            }
        }
    }
    return true;
}

bool DetectContours(const PixelView& image, const Settings& settings, Frame& frame, std::wstring* error) {
    return DetectContoursReuse(image, settings, frame, /*cleanOutsidePrevRoi=*/false, error);
}

Match NearestMatch(const Frame& frame, std::span<const Point> bones, const Rect& entityRoi, float radiusPx) {
    Match best;
    if (!std::isfinite(radiusPx) || radiusPx < 0.f || frame.width <= 0 || frame.height <= 0 ||
        bones.empty() || frame.components.empty()) {
        return best;
    }
    const auto pixelCount = static_cast<std::size_t>(frame.width) * frame.height;
    const std::size_t validMaskSize = (std::min)(pixelCount, frame.mask.size());
    if (validMaskSize == 0)
        return best;

    // Collect finite bones once so inner loops skip NaN checks and enable tight AABB pruning.
    struct ValidBone {
        float x;
        float y;
        std::size_t index;
    };
    std::array<ValidBone, 32> stackBones{};
    std::vector<ValidBone> heapBones;
    ValidBone* validBones = stackBones.data();
    std::size_t validBoneCount = 0;
    if (bones.size() > stackBones.size()) {
        heapBones.reserve(bones.size());
        for (std::size_t b = 0; b < bones.size(); ++b) {
            if (std::isfinite(bones[b].x) && std::isfinite(bones[b].y))
                heapBones.push_back(ValidBone{bones[b].x, bones[b].y, b});
        }
        validBones = heapBones.data();
        validBoneCount = heapBones.size();
    } else {
        for (std::size_t b = 0; b < bones.size(); ++b) {
            if (std::isfinite(bones[b].x) && std::isfinite(bones[b].y))
                stackBones[validBoneCount++] = ValidBone{bones[b].x, bones[b].y, b};
        }
    }
    if (validBoneCount == 0)
        return best;

    // Exact division-free row/col decoding for width in [1, 8192] and index < 33,554,432:
    // floor(index / width) == (index * (floor(2^40 / width) + 1)) >> 40 for all width >= 2.
    const int width = frame.width;
    const bool useRecip = (width >= 2 && width <= 8192 && validMaskSize <= 33554432u);
    const std::uint64_t invWidth = useRecip
        ? ((std::uint64_t{1} << 40) / static_cast<std::uint64_t>(width) + 1u)
        : 0u;

    float limit = radiusPx * radiusPx;
    std::array<ValidBone, 32> activeStackBones{};
    std::vector<ValidBone> activeHeapBones;

    for (const auto& component : frame.components) {
        const int clippedLeft = (std::max)(component.bounds.left, entityRoi.left);
        const int clippedRight = (std::min)(component.bounds.right, entityRoi.right);
        const int clippedTop = (std::max)(component.bounds.top, entityRoi.top);
        const int clippedBottom = (std::min)(component.bounds.bottom, entityRoi.bottom);
        if (clippedLeft >= clippedRight || clippedTop >= clippedBottom)
            continue;

        // Filter bones whose minimum possible squared distance to the clipped component AABB
        // can still beat `limit`. Skips entire distant components in O(validBoneCount).
        const float minX = static_cast<float>(clippedLeft);
        const float maxX = static_cast<float>(clippedRight - 1);
        const float minY = static_cast<float>(clippedTop);
        const float maxY = static_cast<float>(clippedBottom - 1);

        ValidBone* activeBones = activeStackBones.data();
        std::size_t activeBoneCount = 0;
        if (validBoneCount > activeStackBones.size()) {
            activeHeapBones.clear();
            for (std::size_t i = 0; i < validBoneCount; ++i) {
                const float cx = std::clamp(validBones[i].x, minX, maxX);
                const float cy = std::clamp(validBones[i].y, minY, maxY);
                const float dx = validBones[i].x - cx;
                const float dy = validBones[i].y - cy;
                const float minDistSq = dx * dx + dy * dy;
                if (minDistSq < limit || (!best.found && minDistSq <= limit))
                    activeHeapBones.push_back(validBones[i]);
            }
            activeBones = activeHeapBones.data();
            activeBoneCount = activeHeapBones.size();
        } else {
            for (std::size_t i = 0; i < validBoneCount; ++i) {
                const float cx = std::clamp(validBones[i].x, minX, maxX);
                const float cy = std::clamp(validBones[i].y, minY, maxY);
                const float dx = validBones[i].x - cx;
                const float dy = validBones[i].y - cy;
                const float minDistSq = dx * dx + dy * dy;
                if (minDistSq < limit || (!best.found && minDistSq <= limit))
                    activeStackBones[activeBoneCount++] = validBones[i];
            }
        }
        if (activeBoneCount == 0)
            continue;

        for (auto index : component.pixelIndices) {
            if (index >= validMaskSize || !frame.mask[index])
                continue;
            int x = 0;
            int y = 0;
            if (width == 1) {
                y = static_cast<int>(index);
                x = 0;
            } else if (useRecip) {
                y = static_cast<int>((static_cast<std::uint64_t>(index) * invWidth) >> 40);
                x = static_cast<int>(index) - y * width;
            } else {
                y = static_cast<int>(index / static_cast<std::uint32_t>(width));
                x = static_cast<int>(index % static_cast<std::uint32_t>(width));
            }
            if (!entityRoi.Contains(x, y))
                continue;
            const float fx = static_cast<float>(x);
            const float fy = static_cast<float>(y);
            for (std::size_t bi = 0; bi < activeBoneCount; ++bi) {
                const float dx = activeBones[bi].x - fx;
                const float dy = activeBones[bi].y - fy;
                const float distance = dx * dx + dy * dy;
                if (distance > limit || (best.found && distance == limit))
                    continue;
                limit = distance;
                best = {true, {fx, fy}, activeBones[bi].index, component.id, frame.mask[index], distance};
            }
        }
    }
    return best;
}
bool SampleColor(const Frame& frame, int x, int y, Rgb& color) {
    if (x < 0 || y < 0 || x >= frame.width || y >= frame.height) return false;
    const auto offset = (static_cast<std::size_t>(y) * frame.width + x) * 4;
    if (offset + 3 >= frame.pixels.size()) return false;
    color = {frame.pixels[offset+2],frame.pixels[offset+1],frame.pixels[offset]};
    return true;
}
} // namespace V2::Vision
