#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

#include "Game/EmbreeWorldScene.hpp"

#include <embree4/rtcore.h>
#include <embree4/rtcore_ray.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>

namespace OW::EmbreeWorld {
namespace {

inline bool IsFiniteVec3(const Vector3& v) noexcept {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}

inline uint64_t NowUs() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

void EmbreeErrorCallback(void*, RTCError, const char*) {
    // Intentionally silent in hot/selftest paths; explicit error strings are returned by Load*.
}

struct OwtrHeader {
    char magic[4];
    uint32_t version;
    uint32_t vertexCount;
    uint32_t triangleCount;
};
static_assert(sizeof(OwtrHeader) == 16, "OWTR v1 header must be exactly 16 bytes");

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string FindTriInDir(const std::filesystem::path& dir, const std::string& hexPrefixLower) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return {};
    }
    const std::string prefixWithUnderscore = hexPrefixLower + "_";
    std::string bestMatch;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const auto ext = ToLowerAscii(entry.path().extension().string());
        if (ext != ".tri") continue;
        const auto fname = ToLowerAscii(entry.path().filename().string());
        if (fname.rfind(prefixWithUnderscore, 0) == 0 || fname == (hexPrefixLower + ".tri")) {
            const std::string candidate = entry.path().string();
            if (bestMatch.empty() || candidate < bestMatch) {
                bestMatch = candidate;
            }
        }
    }
    return bestMatch;
}

std::filesystem::path GetExecutableDirectory() {
#ifdef _WIN32
    std::vector<wchar_t> buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(
            nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (len == 0) {
            return {};
        }
        if (len < buffer.size() - 1) {
            return std::filesystem::path(buffer.data()).parent_path();
        }
        if (buffer.size() >= 32768u) {
            return {};
        }
        buffer.resize(buffer.size() * 2u, L'\0');
    }
#else
    return {};
#endif
}

}  // namespace

struct EmbreeWorldScene::DeviceImpl {
    RTCDevice device = nullptr;

    DeviceImpl() {
        // Pure CPU Embree 4 device with default TBB tasking (zero GPU / SYCL usage).
        device = rtcNewDevice("verbose=0");
        if (device) {
            rtcSetDeviceErrorFunction(device, EmbreeErrorCallback, nullptr);
        }
    }

    ~DeviceImpl() {
        if (device) {
            rtcReleaseDevice(device);
            device = nullptr;
        }
    }
};

struct CompiledScene::Impl {
    std::shared_ptr<EmbreeWorldScene::DeviceImpl> deviceOwner;
    RTCScene scene = nullptr;

    ~Impl() {
        if (scene) {
            rtcReleaseScene(scene);
            scene = nullptr;
        }
    }
};

CompiledScene::CompiledScene() = default;
CompiledScene::~CompiledScene() = default;

bool CompiledScene::Valid() const noexcept {
    return impl_ && impl_->scene != nullptr && metadata_.triangleCount > 0;
}

StaticRayHit CompiledScene::TraceSegment(const Vector3& start,
                                         const Vector3& end,
                                         float tNearEps) const noexcept {
    StaticRayHit out{};
    if (!Valid() || !IsFiniteVec3(start) || !IsFiniteVec3(end)) {
        return out;
    }

    const float dx = end.X - start.X;
    const float dy = end.Y - start.Y;
    const float dz = end.Z - start.Z;
    const float lenSq = dx * dx + dy * dy + dz * dz;
    if (!std::isfinite(lenSq)) {
        return out;
    }
    if (lenSq <= 1e-10f) {
        out.valid = true;
        out.hit = false;
        out.fraction = 1.0f;
        return out;
    }
    const float len = std::sqrt(lenSq);
    const float invLen = 1.0f / len;
    const float clampedNear = std::clamp(
        std::isfinite(tNearEps) ? tNearEps : 1e-4f, 0.0f, len * 0.25f);

    alignas(16) RTCRayHit rayhit{};
    rayhit.ray.org_x = start.X;
    rayhit.ray.org_y = start.Y;
    rayhit.ray.org_z = start.Z;
    rayhit.ray.tnear = clampedNear;
    rayhit.ray.dir_x = dx * invLen;
    rayhit.ray.dir_y = dy * invLen;
    rayhit.ray.dir_z = dz * invLen;
    rayhit.ray.time = 0.0f;
    rayhit.ray.tfar = len;
    rayhit.ray.mask = 0xFFFFFFFFu;
    rayhit.ray.id = 0;
    rayhit.ray.flags = 0;
    rayhit.hit.geomID = RTC_INVALID_GEOMETRY_ID;
    rayhit.hit.primID = RTC_INVALID_GEOMETRY_ID;
    rayhit.hit.instID[0] = RTC_INVALID_GEOMETRY_ID;

    RTCIntersectArguments args;
    rtcInitIntersectArguments(&args);

    const uint64_t t0 = NowUs();
    rtcIntersect1(impl_->scene, &rayhit, &args);
    const uint64_t t1 = NowUs();

    out.valid = true;
    out.latencyUs = t1 >= t0 ? static_cast<uint32_t>(t1 - t0) : 0u;
    if (rayhit.hit.geomID != RTC_INVALID_GEOMETRY_ID &&
        std::isfinite(rayhit.ray.tfar) &&
        rayhit.ray.tfar >= 0.0f && rayhit.ray.tfar <= len) {
        out.hit = true;
        out.fraction = std::clamp(rayhit.ray.tfar * invLen, 0.0f, 1.0f);
        out.hitPosition = Vector3(
            start.X + rayhit.ray.dir_x * rayhit.ray.tfar,
            start.Y + rayhit.ray.dir_y * rayhit.ray.tfar,
            start.Z + rayhit.ray.dir_z * rayhit.ray.tfar);
        out.primId = rayhit.hit.primID;

        const float nx = rayhit.hit.Ng_x;
        const float ny = rayhit.hit.Ng_y;
        const float nz = rayhit.hit.Ng_z;
        const float nLenSq = nx * nx + ny * ny + nz * nz;
        if (std::isfinite(nLenSq) && nLenSq > 1e-12f) {
            const float invN = 1.0f / std::sqrt(nLenSq);
            float unx = nx * invN;
            float uny = ny * invN;
            float unz = nz * invN;
            // Orient geometric normal to oppose incoming ray direction.
            if (unx * rayhit.ray.dir_x + uny * rayhit.ray.dir_y + unz * rayhit.ray.dir_z > 0.0f) {
                unx = -unx;
                uny = -uny;
                unz = -unz;
            }
            out.hitNormal = Vector3(unx, uny, unz);
            out.hasHitNormal = true;
        }
    } else {
        out.hit = false;
        out.fraction = 1.0f;
    }
    return out;
}

bool CompiledScene::IsSegmentOccluded(const Vector3& start,
                                      const Vector3& end,
                                      float tNearEps) const noexcept {
    if (!Valid() || !IsFiniteVec3(start) || !IsFiniteVec3(end)) {
        return false;
    }

    const float dx = end.X - start.X;
    const float dy = end.Y - start.Y;
    const float dz = end.Z - start.Z;
    const float lenSq = dx * dx + dy * dy + dz * dz;
    if (!std::isfinite(lenSq) || lenSq <= 1e-10f) {
        return false;
    }
    const float len = std::sqrt(lenSq);
    const float invLen = 1.0f / len;
    const float clampedNear = std::clamp(
        std::isfinite(tNearEps) ? tNearEps : 1e-4f, 0.0f, len * 0.25f);

    alignas(16) RTCRay ray{};
    ray.org_x = start.X;
    ray.org_y = start.Y;
    ray.org_z = start.Z;
    ray.tnear = clampedNear;
    ray.dir_x = dx * invLen;
    ray.dir_y = dy * invLen;
    ray.dir_z = dz * invLen;
    ray.time = 0.0f;
    ray.tfar = len;
    ray.mask = 0xFFFFFFFFu;
    ray.id = 0;
    ray.flags = 0;

    RTCOccludedArguments args;
    rtcInitOccludedArguments(&args);
    rtcOccluded1(impl_->scene, &ray, &args);
    // Embree sets tfar = -inf when any occluder is found in [tnear, tfar].
    return ray.tfar < 0.0f;
}

void CompiledScene::OccludedBatch(std::span<const std::pair<Vector3, Vector3>> segments,
                                  std::span<uint8_t> outOccluded,
                                  float tNearEps,
                                  bool coherent) const noexcept {
    const size_t count = (std::min)(segments.size(), outOccluded.size());
    if (count == 0) return;
    if (!Valid()) {
        std::fill(outOccluded.begin(), outOccluded.begin() + static_cast<std::ptrdiff_t>(count), uint8_t{0});
        return;
    }

    RTCOccludedArguments args;
    rtcInitOccludedArguments(&args);
    args.flags = coherent ? RTC_RAY_QUERY_FLAG_COHERENT : RTC_RAY_QUERY_FLAG_INCOHERENT;

    size_t idx = 0;
    while (idx + 2 <= count) {
        const size_t lanes = (std::min)(static_cast<size_t>(8), count - idx);
        alignas(32) int valid[8]{};
        alignas(32) RTCRay8 ray8{};
        bool anyActive = false;
        for (size_t lane = 0; lane < lanes; ++lane) {
            const auto& [start, end] = segments[idx + lane];
            outOccluded[idx + lane] = 0;
            if (!IsFiniteVec3(start) || !IsFiniteVec3(end)) continue;
            const float dx = end.X - start.X;
            const float dy = end.Y - start.Y;
            const float dz = end.Z - start.Z;
            const float lenSq = dx * dx + dy * dy + dz * dz;
            if (!std::isfinite(lenSq) || lenSq <= 1e-10f) continue;
            const float len = std::sqrt(lenSq);
            const float invLen = 1.0f / len;
            const float clampedNear = std::clamp(
                std::isfinite(tNearEps) ? tNearEps : 1e-4f, 0.0f, len * 0.25f);

            valid[lane] = -1;
            anyActive = true;
            ray8.org_x[lane] = start.X;
            ray8.org_y[lane] = start.Y;
            ray8.org_z[lane] = start.Z;
            ray8.tnear[lane] = clampedNear;
            ray8.dir_x[lane] = dx * invLen;
            ray8.dir_y[lane] = dy * invLen;
            ray8.dir_z[lane] = dz * invLen;
            ray8.time[lane] = 0.0f;
            ray8.tfar[lane] = len;
            ray8.mask[lane] = 0xFFFFFFFFu;
            ray8.id[lane] = static_cast<unsigned int>(lane);
            ray8.flags[lane] = 0;
        }
        if (anyActive) {
            rtcOccluded8(valid, impl_->scene, &ray8, &args);
            for (size_t lane = 0; lane < lanes; ++lane) {
                if (valid[lane] != 0 && ray8.tfar[lane] < 0.0f) {
                    outOccluded[idx + lane] = 1;
                }
            }
        }
        idx += lanes;
    }

    for (; idx < count; ++idx) {
        const auto& [start, end] = segments[idx];
        outOccluded[idx] = IsSegmentOccluded(start, end, tNearEps) ? 1u : 0u;
    }
}

void CompiledScene::TraceBatch(std::span<const std::pair<Vector3, Vector3>> segments,
                               std::span<StaticRayHit> outHits,
                               float tNearEps,
                               bool coherent) const noexcept {
    const size_t count = (std::min)(segments.size(), outHits.size());
    if (count == 0) return;
    if (!Valid()) {
        for (size_t i = 0; i < count; ++i)
            outHits[i] = StaticRayHit{};
        return;
    }

    RTCIntersectArguments args;
    rtcInitIntersectArguments(&args);
    args.flags = coherent ? RTC_RAY_QUERY_FLAG_COHERENT : RTC_RAY_QUERY_FLAG_INCOHERENT;

    size_t idx = 0;
    while (idx + 2 <= count) {
        const size_t lanes = (std::min)(static_cast<size_t>(8), count - idx);
        alignas(32) int valid[8]{};
        alignas(32) RTCRayHit8 rayhit8{};
        float laneLen[8]{};
        float laneInvLen[8]{};
        bool anyActive = false;

        for (size_t lane = 0; lane < lanes; ++lane) {
            outHits[idx + lane] = StaticRayHit{};
            const auto& [start, end] = segments[idx + lane];
            if (!IsFiniteVec3(start) || !IsFiniteVec3(end))
                continue;
            const float dx = end.X - start.X;
            const float dy = end.Y - start.Y;
            const float dz = end.Z - start.Z;
            const float lenSq = dx * dx + dy * dy + dz * dz;
            if (!std::isfinite(lenSq))
                continue;
            if (lenSq <= 1e-10f) {
                outHits[idx + lane].valid = true;
                outHits[idx + lane].hit = false;
                outHits[idx + lane].fraction = 1.0f;
                continue;
            }
            const float len = std::sqrt(lenSq);
            const float invLen = 1.0f / len;
            const float clampedNear = std::clamp(
                std::isfinite(tNearEps) ? tNearEps : 1e-4f, 0.0f, len * 0.25f);

            valid[lane] = -1;
            anyActive = true;
            laneLen[lane] = len;
            laneInvLen[lane] = invLen;
            rayhit8.ray.org_x[lane] = start.X;
            rayhit8.ray.org_y[lane] = start.Y;
            rayhit8.ray.org_z[lane] = start.Z;
            rayhit8.ray.tnear[lane] = clampedNear;
            rayhit8.ray.dir_x[lane] = dx * invLen;
            rayhit8.ray.dir_y[lane] = dy * invLen;
            rayhit8.ray.dir_z[lane] = dz * invLen;
            rayhit8.ray.time[lane] = 0.0f;
            rayhit8.ray.tfar[lane] = len;
            rayhit8.ray.mask[lane] = 0xFFFFFFFFu;
            rayhit8.ray.id[lane] = static_cast<unsigned int>(lane);
            rayhit8.ray.flags[lane] = 0;
            rayhit8.hit.geomID[lane] = RTC_INVALID_GEOMETRY_ID;
            rayhit8.hit.primID[lane] = RTC_INVALID_GEOMETRY_ID;
            rayhit8.hit.instID[0][lane] = RTC_INVALID_GEOMETRY_ID;
        }

        if (anyActive) {
            const uint64_t t0 = NowUs();
            rtcIntersect8(valid, impl_->scene, &rayhit8, &args);
            const uint64_t t1 = NowUs();
            const uint32_t packetLatencyUs = t1 >= t0 ? static_cast<uint32_t>(t1 - t0) : 0u;

            for (size_t lane = 0; lane < lanes; ++lane) {
                if (valid[lane] == 0)
                    continue;
                StaticRayHit& out = outHits[idx + lane];
                out.valid = true;
                out.latencyUs = packetLatencyUs;
                const float tfar = rayhit8.ray.tfar[lane];
                if (rayhit8.hit.geomID[lane] != RTC_INVALID_GEOMETRY_ID &&
                    std::isfinite(tfar) &&
                    tfar >= 0.0f && tfar <= laneLen[lane]) {
                    const Vector3& start = segments[idx + lane].first;
                    out.hit = true;
                    out.fraction = std::clamp(tfar * laneInvLen[lane], 0.0f, 1.0f);
                    out.hitPosition = Vector3(
                        start.X + rayhit8.ray.dir_x[lane] * tfar,
                        start.Y + rayhit8.ray.dir_y[lane] * tfar,
                        start.Z + rayhit8.ray.dir_z[lane] * tfar);
                    out.primId = rayhit8.hit.primID[lane];

                    const float nx = rayhit8.hit.Ng_x[lane];
                    const float ny = rayhit8.hit.Ng_y[lane];
                    const float nz = rayhit8.hit.Ng_z[lane];
                    const float nLenSq = nx * nx + ny * ny + nz * nz;
                    if (std::isfinite(nLenSq) && nLenSq > 1e-12f) {
                        const float invN = 1.0f / std::sqrt(nLenSq);
                        float unx = nx * invN;
                        float uny = ny * invN;
                        float unz = nz * invN;
                        if (unx * rayhit8.ray.dir_x[lane] +
                            uny * rayhit8.ray.dir_y[lane] +
                            unz * rayhit8.ray.dir_z[lane] > 0.0f) {
                            unx = -unx;
                            uny = -uny;
                            unz = -unz;
                        }
                        out.hitNormal = Vector3(unx, uny, unz);
                        out.hasHitNormal = true;
                    }
                } else {
                    out.hit = false;
                    out.fraction = 1.0f;
                }
            }
        }
        idx += lanes;
    }

    for (; idx < count; ++idx) {
        outHits[idx] = TraceSegment(segments[idx].first, segments[idx].second, tNearEps);
    }
}

EngineTrace::Result CompiledScene::TraceEngineResult(const EngineTrace::Request& request,
                                                     float tNearEps) const noexcept {
    EngineTrace::Result res{};
    if (!Valid()) {
        res.status = EngineTrace::Status::Unavailable;
        return res;
    }
    const Vector3 start(request.start.x, request.start.y, request.start.z);
    const Vector3 end(request.end.x, request.end.y, request.end.z);
    const StaticRayHit hit = TraceSegment(start, end, tNearEps);
    if (!hit.valid) {
        res.status = EngineTrace::Status::Error;
        return res;
    }
    res.status = EngineTrace::Status::Ok;
    res.fraction = hit.hit ? hit.fraction : 1.0f;
    res.latencyUs = hit.latencyUs;
    if (hit.hit) {
        res.hitPosition = {hit.hitPosition.X, hit.hitPosition.Y, hit.hitPosition.Z};
        res.hasHitPosition = true;
        if (hit.hasHitNormal) {
            res.hitNormal = {hit.hitNormal.X, hit.hitNormal.Y, hit.hitNormal.Z};
            res.hasHitNormal = true;
        }
    }
    return res;
}

EmbreeWorldScene::EmbreeWorldScene() = default;

EmbreeWorldScene::~EmbreeWorldScene() {
    Unload();
}

std::shared_ptr<EmbreeWorldScene::DeviceImpl> EmbreeWorldScene::EnsureDevice() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (device_) return device_;
    }
    auto created = std::make_shared<DeviceImpl>();
    if (!created || !created->device) {
        return {};
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!device_) {
        device_ = std::move(created);
        hasDevice_.store(true, std::memory_order_release);
    }
    return device_;
}

bool EmbreeWorldScene::PublishCompiledScene(std::shared_ptr<CompiledScene> compiled,
                                            uint64_t requestEpoch,
                                            uint32_t mapIndex,
                                            std::string* outError,
                                            bool* outCancelled) {
    CompiledScenePtr previousScene;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (requestEpoch_.load(std::memory_order_acquire) != requestEpoch) {
            if (outCancelled) *outCancelled = true;
            if (outError) *outError = "Embree scene load superseded or cancelled by unload";
            return false;
        }
        const uint64_t nextGen = sceneGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
        compiled->metadata_.sceneGeneration = nextGen;
        previousScene = std::move(activeScene_);
        activeScene_ = std::move(compiled);
        loadedMapIndex_.store(mapIndex & 0xFFFFFFu, std::memory_order_release);
        loaded_.store(true, std::memory_order_release);
    }
    previousScene.reset();
    return true;
}

bool EmbreeWorldScene::LoadFromTriangles(std::span<const Vector3> vertices,
                                         std::span<const uint32_t> indices,
                                         uint32_t mapIndex,
                                         std::string mapName,
                                         std::string* outError,
                                         bool* outCancelled) {
    if (outCancelled) *outCancelled = false;
    const uint64_t myEpoch = requestEpoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (vertices.empty() || indices.empty() || (indices.size() % 3) != 0) {
        if (outError) *outError = "Empty vertices or triangle index count not divisible by 3";
        return false;
    }

    auto dev = EnsureDevice();
    if (!dev || !dev->device) {
        if (outError) *outError = "Embree RTCDevice failed to initialize";
        return false;
    }

    const uint32_t vCount = static_cast<uint32_t>(vertices.size());
    const uint32_t tCount = static_cast<uint32_t>(indices.size() / 3);
    Vector3 aabbMin(
        (std::numeric_limits<float>::max)(),
        (std::numeric_limits<float>::max)(),
        (std::numeric_limits<float>::max)());
    Vector3 aabbMax(
        -(std::numeric_limits<float>::max)(),
        -(std::numeric_limits<float>::max)(),
        -(std::numeric_limits<float>::max)());

    for (const Vector3& v : vertices) {
        if (!IsFiniteVec3(v)) {
            if (outError) *outError = "Non-finite vertex coordinate encountered";
            return false;
        }
        aabbMin.X = (std::min)(aabbMin.X, v.X);
        aabbMin.Y = (std::min)(aabbMin.Y, v.Y);
        aabbMin.Z = (std::min)(aabbMin.Z, v.Z);
        aabbMax.X = (std::max)(aabbMax.X, v.X);
        aabbMax.Y = (std::max)(aabbMax.Y, v.Y);
        aabbMax.Z = (std::max)(aabbMax.Z, v.Z);
    }
    for (uint32_t idx : indices) {
        if (idx >= vCount) {
            if (outError) *outError = "Triangle vertex index out of bounds";
            return false;
        }
    }

    (void)rtcGetDeviceError(dev->device);
    const uint64_t tStartUs = NowUs();
    RTCScene rtcScene = rtcNewScene(dev->device);
    if (!rtcScene) {
        if (outError) *outError = "rtcNewScene returned null";
        return false;
    }
    // Static map geometry: watertight robust traversal + high-quality SAH BVH.
    rtcSetSceneFlags(rtcScene, RTC_SCENE_FLAG_ROBUST);
    rtcSetSceneBuildQuality(rtcScene, RTC_BUILD_QUALITY_HIGH);

    RTCGeometry geom = rtcNewGeometry(dev->device, RTC_GEOMETRY_TYPE_TRIANGLE);
    if (!geom) {
        rtcReleaseScene(rtcScene);
        if (outError) *outError = "rtcNewGeometry returned null";
        return false;
    }

    auto* vb = static_cast<float*>(rtcSetNewGeometryBuffer(
        geom, RTC_BUFFER_TYPE_VERTEX, 0, RTC_FORMAT_FLOAT3, 3 * sizeof(float), vCount));
    auto* ib = static_cast<uint32_t*>(rtcSetNewGeometryBuffer(
        geom, RTC_BUFFER_TYPE_INDEX, 0, RTC_FORMAT_UINT3, 3 * sizeof(uint32_t), tCount));
    if (!vb || !ib) {
        rtcReleaseGeometry(geom);
        rtcReleaseScene(rtcScene);
        if (outError) *outError = "rtcSetNewGeometryBuffer failed";
        return false;
    }

    for (uint32_t i = 0; i < vCount; ++i) {
        vb[i * 3 + 0] = vertices[i].X;
        vb[i * 3 + 1] = vertices[i].Y;
        vb[i * 3 + 2] = vertices[i].Z;
    }
    std::memcpy(ib, indices.data(), indices.size() * sizeof(uint32_t));

    rtcCommitGeometry(geom);
    rtcAttachGeometry(rtcScene, geom);
    rtcReleaseGeometry(geom);
    rtcCommitScene(rtcScene);

    const RTCError err = rtcGetDeviceError(dev->device);
    if (err != RTC_ERROR_NONE) {
        rtcReleaseScene(rtcScene);
        if (outError) *outError = "Embree scene commit reported error code " + std::to_string(static_cast<int>(err));
        return false;
    }

    const uint64_t tEndUs = NowUs();
    auto compiled = std::make_shared<CompiledScene>();
    compiled->impl_ = std::make_unique<CompiledScene::Impl>();
    compiled->impl_->deviceOwner = std::move(dev);
    compiled->impl_->scene = rtcScene;

    compiled->metadata_.mapIndex = mapIndex & 0xFFFFFFu;
    compiled->metadata_.mapName = std::move(mapName);
    compiled->metadata_.vertexCount = vCount;
    compiled->metadata_.triangleCount = tCount;
    compiled->metadata_.aabbMin = aabbMin;
    compiled->metadata_.aabbMax = aabbMax;
    compiled->metadata_.buildTimeMs = tEndUs >= tStartUs
        ? static_cast<uint32_t>((tEndUs - tStartUs) / 1000u)
        : 0u;

    return PublishCompiledScene(std::move(compiled), myEpoch, mapIndex, outError, outCancelled);
}

bool EmbreeWorldScene::LoadOwtrFile(const std::string& triPath,
                                    uint32_t mapIndex,
                                    std::string mapName,
                                    std::string* outError,
                                    bool* outCancelled) {
    if (outCancelled) *outCancelled = false;
    const uint64_t myEpoch = requestEpoch_.fetch_add(1, std::memory_order_acq_rel) + 1;

    std::ifstream in(triPath, std::ios::binary | std::ios::ate);
    if (!in) {
        if (outError) *outError = "Unable to open OWTR file: " + triPath;
        return false;
    }
    const auto fileSizeSigned = in.tellg();
    if (fileSizeSigned < static_cast<std::streamoff>(sizeof(OwtrHeader))) {
        if (outError) *outError = "OWTR file smaller than 16B header: " + triPath;
        return false;
    }
    const uint64_t fileSize = static_cast<uint64_t>(fileSizeSigned);
    in.seekg(0, std::ios::beg);

    OwtrHeader hdr{};
    if (!in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
        if (outError) *outError = "Failed reading OWTR header";
        return false;
    }
    if (std::memcmp(hdr.magic, "OWTR", 4) != 0) {
        if (outError) *outError = "Invalid OWTR magic";
        return false;
    }
    if (hdr.version != 1u) {
        if (outError) *outError = "Unsupported OWTR version: " + std::to_string(hdr.version);
        return false;
    }
    if (hdr.vertexCount == 0 || hdr.triangleCount == 0) {
        if (outError) *outError = "OWTR mesh has zero vertices or triangles";
        return false;
    }
    const uint64_t vertexBytes = static_cast<uint64_t>(hdr.vertexCount) * 3ull * sizeof(float);
    const uint64_t indexBytes = static_cast<uint64_t>(hdr.triangleCount) * 3ull * sizeof(uint32_t);
    const uint64_t expectedBytes = sizeof(OwtrHeader) + vertexBytes + indexBytes;
    if (fileSize != expectedBytes) {
        if (outError) {
            *outError = "OWTR byte size mismatch: actual=" + std::to_string(fileSize) +
                        " expected=" + std::to_string(expectedBytes);
        }
        return false;
    }

    auto dev = EnsureDevice();
    if (!dev || !dev->device) {
        if (outError) *outError = "Embree RTCDevice failed to initialize";
        return false;
    }

    (void)rtcGetDeviceError(dev->device);
    const uint64_t tStartUs = NowUs();
    RTCScene rtcScene = rtcNewScene(dev->device);
    if (!rtcScene) {
        if (outError) *outError = "rtcNewScene returned null";
        return false;
    }
    rtcSetSceneFlags(rtcScene, RTC_SCENE_FLAG_ROBUST);
    rtcSetSceneBuildQuality(rtcScene, RTC_BUILD_QUALITY_HIGH);

    RTCGeometry geom = rtcNewGeometry(dev->device, RTC_GEOMETRY_TYPE_TRIANGLE);
    if (!geom) {
        rtcReleaseScene(rtcScene);
        if (outError) *outError = "rtcNewGeometry returned null";
        return false;
    }

    auto* vb = static_cast<float*>(rtcSetNewGeometryBuffer(
        geom, RTC_BUFFER_TYPE_VERTEX, 0, RTC_FORMAT_FLOAT3, 3 * sizeof(float), hdr.vertexCount));
    auto* ib = static_cast<uint32_t*>(rtcSetNewGeometryBuffer(
        geom, RTC_BUFFER_TYPE_INDEX, 0, RTC_FORMAT_UINT3, 3 * sizeof(uint32_t), hdr.triangleCount));
    if (!vb || !ib) {
        rtcReleaseGeometry(geom);
        rtcReleaseScene(rtcScene);
        if (outError) *outError = "rtcSetNewGeometryBuffer allocation failed";
        return false;
    }

    if (!in.read(reinterpret_cast<char*>(vb), static_cast<std::streamsize>(vertexBytes)) ||
        !in.read(reinterpret_cast<char*>(ib), static_cast<std::streamsize>(indexBytes))) {
        rtcReleaseGeometry(geom);
        rtcReleaseScene(rtcScene);
        if (outError) *outError = "Failed reading OWTR payload bytes";
        return false;
    }

    Vector3 aabbMin(
        (std::numeric_limits<float>::max)(),
        (std::numeric_limits<float>::max)(),
        (std::numeric_limits<float>::max)());
    Vector3 aabbMax(
        -(std::numeric_limits<float>::max)(),
        -(std::numeric_limits<float>::max)(),
        -(std::numeric_limits<float>::max)());

    for (uint32_t i = 0; i < hdr.vertexCount; ++i) {
        const float x = vb[i * 3 + 0];
        const float y = vb[i * 3 + 1];
        const float z = vb[i * 3 + 2];
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
            rtcReleaseGeometry(geom);
            rtcReleaseScene(rtcScene);
            if (outError) *outError = "OWTR contains non-finite vertex coordinate";
            return false;
        }
        aabbMin.X = (std::min)(aabbMin.X, x);
        aabbMin.Y = (std::min)(aabbMin.Y, y);
        aabbMin.Z = (std::min)(aabbMin.Z, z);
        aabbMax.X = (std::max)(aabbMax.X, x);
        aabbMax.Y = (std::max)(aabbMax.Y, y);
        aabbMax.Z = (std::max)(aabbMax.Z, z);
    }

    const size_t totalIndices = static_cast<size_t>(hdr.triangleCount) * 3u;
    for (size_t i = 0; i < totalIndices; ++i) {
        if (ib[i] >= hdr.vertexCount) {
            rtcReleaseGeometry(geom);
            rtcReleaseScene(rtcScene);
            if (outError) *outError = "OWTR contains out-of-range triangle index";
            return false;
        }
    }

    // Abort before expensive SAH BVH build if already cancelled/superseded during disk read.
    if (requestEpoch_.load(std::memory_order_acquire) != myEpoch) {
        rtcReleaseGeometry(geom);
        rtcReleaseScene(rtcScene);
        if (outCancelled) *outCancelled = true;
        if (outError) *outError = "Embree scene load cancelled before BVH build";
        return false;
    }

    rtcCommitGeometry(geom);
    rtcAttachGeometry(rtcScene, geom);
    rtcReleaseGeometry(geom);
    rtcCommitScene(rtcScene);

    const RTCError err = rtcGetDeviceError(dev->device);
    if (err != RTC_ERROR_NONE) {
        rtcReleaseScene(rtcScene);
        if (outError) *outError = "Embree rtcCommitScene error " + std::to_string(static_cast<int>(err));
        return false;
    }

    const uint64_t tEndUs = NowUs();
    auto compiled = std::make_shared<CompiledScene>();
    compiled->impl_ = std::make_unique<CompiledScene::Impl>();
    compiled->impl_->deviceOwner = std::move(dev);
    compiled->impl_->scene = rtcScene;

    compiled->metadata_.mapIndex = mapIndex & 0xFFFFFFu;
    compiled->metadata_.mapName = mapName.empty()
        ? std::filesystem::path(triPath).stem().string()
        : std::move(mapName);
    compiled->metadata_.triPath = triPath;
    compiled->metadata_.vertexCount = hdr.vertexCount;
    compiled->metadata_.triangleCount = hdr.triangleCount;
    compiled->metadata_.aabbMin = aabbMin;
    compiled->metadata_.aabbMax = aabbMax;
    compiled->metadata_.buildTimeMs = tEndUs >= tStartUs
        ? static_cast<uint32_t>((tEndUs - tStartUs) / 1000u)
        : 0u;

    return PublishCompiledScene(std::move(compiled), myEpoch, mapIndex, outError, outCancelled);
}

std::string EmbreeWorldScene::ResolveTriPathForMapIndex(uint32_t mapIndex,
                                                        const std::string& mapGeometryRoot) {
    const uint32_t masked = mapIndex & 0xFFFFFFu;
    if (masked == 0) return {};

    char hexBuf[16]{};
    std::snprintf(hexBuf, sizeof(hexBuf), "%04x", static_cast<unsigned>(masked));
    const std::string hexPrefix(hexBuf);

    std::vector<std::filesystem::path> candidateDirs;
    if (!mapGeometryRoot.empty()) {
        std::filesystem::path root(mapGeometryRoot);
        candidateDirs.push_back(root);
        candidateDirs.push_back(root / "maps");
        candidateDirs.push_back(root / "assets" / "maps");
    } else {
        if (const char* envDir = std::getenv("UN_DMA_MAP_GEOMETRY_DIR"); envDir && envDir[0] != '\0') {
            std::filesystem::path root(envDir);
            candidateDirs.push_back(root);
            candidateDirs.push_back(root / "maps");
            candidateDirs.push_back(root / "assets" / "maps");
        }
        if (const auto exeDir = GetExecutableDirectory(); !exeDir.empty()) {
            // Probe exeDir plus up to 3 parent levels to cover portable releases (<exe>/assets/maps),
            // build/Release/ (2 levels), and build/selftests/Release/ (3 levels).
            std::filesystem::path probe = exeDir;
            for (int depth = 0; depth <= 3; ++depth) {
                candidateDirs.push_back(probe / "assets" / "maps");
                if (!probe.has_parent_path() || probe.parent_path() == probe) {
                    break;
                }
                probe = probe.parent_path();
            }
        }
        candidateDirs.emplace_back(std::filesystem::path("assets") / "maps");
    }

    for (const auto& dir : candidateDirs) {
        std::string found = FindTriInDir(dir, hexPrefix);
        if (!found.empty()) return found;
    }
    return {};
}

bool EmbreeWorldScene::LoadMapByIndex(uint32_t mapIndex,
                                      const std::string& mapGeometryRoot,
                                      std::string* outError,
                                      bool* outCancelled) {
    if (outCancelled) *outCancelled = false;
    const uint32_t masked = mapIndex & 0xFFFFFFu;
    if (masked == 0) {
        if (outError) *outError = "Invalid mapIndex 0";
        return false;
    }
    const std::string triPath = ResolveTriPathForMapIndex(masked, mapGeometryRoot);
    if (triPath.empty()) {
        if (outError) {
            char hexBuf[16]{};
            std::snprintf(hexBuf, sizeof(hexBuf), "0x%04X", static_cast<unsigned>(masked));
            *outError = std::string("No OWTR .tri geometry found for map ") + hexBuf;
        }
        return false;
    }
    return LoadOwtrFile(triPath, masked, {}, outError, outCancelled);
}

void EmbreeWorldScene::Unload() {
    requestEpoch_.fetch_add(1, std::memory_order_acq_rel);
    unloadGeneration_.fetch_add(1, std::memory_order_acq_rel);
    CompiledScenePtr oldScene;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        oldScene = std::move(activeScene_);
        loadedMapIndex_.store(0, std::memory_order_release);
        loaded_.store(false, std::memory_order_release);
    }
    // Release Embree RTCScene outside mutex_ so concurrent Snapshot()/Unload() never stall.
    oldScene.reset();
}

CompiledScenePtr EmbreeWorldScene::Snapshot() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return activeScene_;
}

bool EmbreeWorldScene::IsLoaded() const noexcept {
    return loaded_.load(std::memory_order_acquire);
}

bool EmbreeWorldScene::HasDevice() const noexcept {
    return hasDevice_.load(std::memory_order_acquire);
}

uint32_t EmbreeWorldScene::LoadedMapIndex() const noexcept {
    return loadedMapIndex_.load(std::memory_order_acquire);
}

uint64_t EmbreeWorldScene::SceneGeneration() const noexcept {
    return sceneGeneration_.load(std::memory_order_acquire);
}

uint64_t EmbreeWorldScene::UnloadGeneration() const noexcept {
    return unloadGeneration_.load(std::memory_order_acquire);
}

MapMetadata EmbreeWorldScene::Metadata() const {
    const auto snap = Snapshot();
    return snap ? snap->Metadata() : MapMetadata{};
}

}  // namespace OW::EmbreeWorld
