#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Game/BallisticSolver.hpp"
#include "Game/BarrierGeometry.hpp"
#include "Game/BoneSlots.hpp"
#include "Game/EmbreeWorldScene.hpp"
#include "Game/HeroGeometrySpec.hpp"
#include "Game/ModelShapes.hpp"
#include "Game/TargetHitWindow.hpp"
#include "Game/visibility/HybridEmbreeProvider.hpp"
#include "vision/AsheAmmo.hpp"
#include "vision/ContourDetection.hpp"
#include "vision/FramePool.hpp"
#include "vision/ZaryaAmmo.hpp"
#include "vision/HudAmmoDetail.hpp"
#include "vision/ZaryaAmmoTemplates.hpp"

// Offline selftest stubs so no DMA/UI globals are needed.
Memory::~Memory() {}

namespace UI::Preferences {
int ActiveVisibilityMode() noexcept { return 3; }
int ActiveRayBackend() noexcept { return 1; }
}

namespace {

int g_failures = 0;

void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "[FAIL] " << message << "\n";
        ++g_failures;
    }
}

using Clock = std::chrono::steady_clock;

double ElapsedMs(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

// ============================================================================
// Reference implementations for exact parity verification
// ============================================================================

namespace RefBallistic {
using Poly = std::array<double, 5>;

double Eval(const Poly& c, int deg, double t) {
    double v = c[deg];
    while (deg > 0) v = v * t + c[--deg];
    return v;
}

int Roots(const Poly& c, int deg, double lo, double hi, std::array<double, 4>& roots) {
    if (deg == 1) {
        const double r = -c[0] / c[1];
        if (std::isfinite(r) && r >= lo && r <= hi) {
            roots[0] = r;
            return 1;
        }
        return 0;
    }
    Poly d{};
    for (int i = 1; i <= deg; ++i) d[i - 1] = i * c[i];
    std::array<double, 4> ex{};
    const int n = Roots(d, deg - 1, lo, hi, ex);
    int found = 0;
    const auto add = [&](double r) {
        if (found < deg && (found == 0 || r - roots[found - 1] > 1e-9 * (1.0 + r)))
            roots[found++] = r;
    };
    const auto isZero = [&](double t, double val) {
        double s = std::abs(c[deg]);
        for (int i = deg - 1; i >= 0; --i) s = s * std::abs(t) + std::abs(c[i]);
        return std::abs(val) <= 1e-12 * (std::max)(1.0, s);
    };
    double left = lo;
    double lv = Eval(c, deg, left);
    if (isZero(left, lv)) add(left);
    for (int i = 0; i <= n; ++i) {
        const double right = i < n ? ex[i] : hi;
        const double rv = Eval(c, deg, right);
        if (!isZero(left, lv) && !isZero(right, rv) && std::signbit(lv) != std::signbit(rv)) {
            double a = left, b = right;
            for (int step = 0; step < 64; ++step) {
                const double m = (a + b) * 0.5;
                if (std::signbit(Eval(c, deg, m)) == std::signbit(lv)) a = m;
                else b = m;
            }
            add((a + b) * 0.5);
        }
        if (isZero(right, rv)) add(right);
        left = right;
        lv = rv;
    }
    return found;
}

OW::BallisticIntercept SolveRef(const OW::Vector3& cam, const OW::Vector3& tgt,
                                const OW::Vector3& vel, float speed, float grav) {
    OW::BallisticIntercept res{tgt};
    auto fin = [](const OW::Vector3& v) {
        return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
    };
    if (!fin(cam) || !fin(tgt) || !fin(vel) || !std::isfinite(speed) || speed <= 0.f ||
        !std::isfinite(grav) || grav < 0.f)
        return res;
    const double x = double(tgt.X) - cam.X, y = double(tgt.Y) - cam.Y, z = double(tgt.Z) - cam.Z;
    const double vx = vel.X, vy = vel.Y, vz = vel.Z, s = speed, g = grav;
    const double d2 = x * x + y * y + z * z, v2 = vx * vx + vy * vy + vz * vz;
    if (d2 <= 1e-12) return res;
    const double a = v2 - s * s, b = 2.0 * (x * vx + y * vy + z * vz);
    double bestT = (std::numeric_limits<double>::infinity)();
    const auto accept = [&](double r) {
        if (std::isfinite(r) && r > 0.0) bestT = (std::min)(bestT, r);
    };
    if (g == 0.0) {
        if (std::abs(a) <= 1e-12 * (std::max)(1.0, v2 + s * s)) {
            if (b != 0.0) accept(-d2 / b);
        } else {
            const double disc = b * b - 4.0 * a * d2;
            if (disc >= 0.0) {
                const double q = -0.5 * (b + std::copysign(std::sqrt(disc), b));
                accept(q / a);
                if (q != 0.0) accept(d2 / q);
            }
        }
    } else {
        const Poly coeff{d2, b, a + g * y, g * vy, 0.25 * g * g};
        const double sb = s + std::sqrt(v2);
        const double upper = (sb + std::sqrt(sb * sb + 2.0 * g * std::sqrt(d2))) / g;
        std::array<double, 4> roots{};
        const int cnt = Roots(coeff, 4, 0.0, upper, roots);
        for (int i = 0; i < cnt; ++i) accept(roots[i]);
    }
    if (!std::isfinite(bestT)) return res;
    const OW::Vector3 pt(float(tgt.X + vx * bestT),
                         float(tgt.Y + vy * bestT + 0.5 * g * bestT * bestT),
                         float(tgt.Z + vz * bestT));
    const double reqS = (pt - cam).Size() / bestT;
    if (!fin(pt) || std::abs(reqS - s) > s * 0.0001) return res;
    res.aimPoint = pt;
    res.flightSeconds = static_cast<float>(bestT);
    res.solved = true;
    return res;
}
} // namespace RefBallistic

// Scalar reference color match + BFS for Vision parity check.
void DetectContoursScalarReference(const V2::Vision::PixelView& image,
                                   const V2::Vision::Settings& settings,
                                   V2::Vision::Frame& frame) {
    using namespace V2::Vision;
    frame.width = image.width;
    frame.height = image.height;
    const std::size_t count = static_cast<std::size_t>(image.width) * image.height;
    frame.pixels.resize(count * 4);
    for (int y = 0; y < image.height; ++y) {
        std::memcpy(frame.pixels.data() + static_cast<std::size_t>(y) * image.width * 4,
                    image.data + image.row0 + static_cast<std::ptrdiff_t>(y) * image.rowStride,
                    static_cast<std::size_t>(image.width) * 4);
    }
    frame.mask.assign(count, 0);
    frame.componentIds.assign(count, 0);
    frame.components.clear();
    const int rw = (std::min)(settings.roiWidth, image.width);
    const int rh = (std::min)(settings.roiHeight, image.height);
    const Rect roi{(image.width - rw) / 2, (image.height - rh) / 2,
                   (image.width - rw) / 2 + rw, (image.height - rh) / 2 + rh};
    frame.detectionRoi = roi;
    for (int y = roi.top; y < roi.bottom; ++y) {
        for (int x = roi.left; x < roi.right; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * image.width + x;
            const unsigned char* p = frame.pixels.data() + idx * 4;
            std::uint8_t bits = 0;
            for (std::size_t i = 0; i < settings.colors.size(); ++i) {
                const auto& c = settings.colors[i];
                if (std::abs(int(p[2]) - c.r) <= settings.tolerance &&
                    std::abs(int(p[1]) - c.g) <= settings.tolerance &&
                    std::abs(int(p[0]) - c.b) <= settings.tolerance) {
                    bits |= static_cast<std::uint8_t>(1u << i);
                }
            }
            frame.mask[idx] = bits;
        }
    }
    std::vector<std::uint8_t> visited(static_cast<std::size_t>(rw) * rh, 0);
    std::vector<std::uint32_t> pending;
    for (int y = roi.top; y < roi.bottom; ++y) {
        for (int x = roi.left; x < roi.right; ++x) {
            const auto idx = static_cast<std::uint32_t>(y * image.width + x);
            const auto loc = static_cast<std::size_t>(y - roi.top) * rw + (x - roi.left);
            if (!frame.mask[idx] || visited[loc]) continue;
            Component comp;
            comp.bounds = {x, y, x + 1, y + 1};
            pending.clear();
            pending.push_back(idx);
            visited[loc] = 1;
            for (std::size_t next = 0; next < pending.size(); ++next) {
                const auto cur = pending[next];
                const int px = static_cast<int>(cur % image.width);
                const int py = static_cast<int>(cur / image.width);
                comp.pixelIndices.push_back(cur);
                comp.colorBits |= frame.mask[cur];
                comp.bounds.left = (std::min)(comp.bounds.left, px);
                comp.bounds.top = (std::min)(comp.bounds.top, py);
                comp.bounds.right = (std::max)(comp.bounds.right, px + 1);
                comp.bounds.bottom = (std::max)(comp.bounds.bottom, py + 1);
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = px + dx, ny = py + dy;
                        if (!roi.Contains(nx, ny)) continue;
                        const auto ni = static_cast<std::uint32_t>(ny * image.width + nx);
                        const auto nl = static_cast<std::size_t>(ny - roi.top) * rw + (nx - roi.left);
                        if (frame.mask[ni] && !visited[nl]) {
                            visited[nl] = 1;
                            pending.push_back(ni);
                        }
                    }
                }
            }
            if (comp.pixelIndices.size() < static_cast<std::size_t>(settings.minComponentPixels)) {
                for (auto pixel : comp.pixelIndices) frame.mask[pixel] = 0;
            } else {
                comp.id = static_cast<std::uint32_t>(frame.components.size() + 1);
                for (auto pixel : comp.pixelIndices) frame.componentIds[pixel] = comp.id;
                frame.components.push_back(std::move(comp));
            }
        }
    }
}

V2::Vision::Match NearestMatchReference(const V2::Vision::Frame& frame,
                                        std::span<const V2::Vision::Point> bones,
                                        const V2::Vision::Rect& entityRoi,
                                        float radiusPx) {
    V2::Vision::Match best;
    if (!std::isfinite(radiusPx) || radiusPx < 0.f || frame.width <= 0 || frame.height <= 0) return best;
    const auto pixelCount = static_cast<std::size_t>(frame.width) * frame.height;
    float limit = radiusPx * radiusPx;
    for (const auto& component : frame.components) {
        if (component.bounds.right <= entityRoi.left || component.bounds.left >= entityRoi.right ||
            component.bounds.bottom <= entityRoi.top || component.bounds.top >= entityRoi.bottom) continue;
        for (auto index : component.pixelIndices) {
            if (index >= pixelCount || index >= frame.mask.size() || !frame.mask[index]) continue;
            const int x = static_cast<int>(index % frame.width);
            const int y = static_cast<int>(index / frame.width);
            if (!entityRoi.Contains(x, y)) continue;
            for (std::size_t b = 0; b < bones.size(); ++b) {
                if (!std::isfinite(bones[b].x) || !std::isfinite(bones[b].y)) continue;
                const float dx = bones[b].x - x, dy = bones[b].y - y;
                const float dist = dx * dx + dy * dy;
                if (dist > limit || (best.found && dist == limit)) continue;
                limit = dist;
                best = {true, {static_cast<float>(x), static_cast<float>(y)}, b, component.id, frame.mask[index], dist};
            }
        }
    }
    return best;
}

// ============================================================================
// Test 1: PreparedEnemyBarriers parity, >24 overflow, edge cases & benchmark
// ============================================================================
void TestPreparedEnemyBarriers() {
    using namespace OW;

    c_entity local{};
    local.address = 0x1000;
    local.Alive = true;
    local.team_known = true;
    local.team_key = 0x1111;

    std::vector<c_entity> entities;
    // Enemy Rein at (0, 0, 12), facing -Z (shield at (0, 1.5, 10))
    c_entity rein{};
    rein.address = 0x2001;
    rein.Alive = true;
    rein.HeroID = eHero::HERO_REINHARDT;
    rein.team_known = true;
    rein.team_key = 0x2222;
    rein.pos = Vector3(0.f, 0.f, 12.f);
    entities.push_back(rein);

    // Enemy Brig very close to shield (tests rotation fallback path!)
    c_entity brig{};
    brig.address = 0x2002;
    brig.Alive = true;
    brig.HeroID = eHero::HERO_BRIGITTE;
    brig.team_known = true;
    brig.team_key = 0x2222;
    brig.pos = Vector3(6.f, 0.f, 10.f);
    brig.rotation_valid = true;
    brig.Rot = Vector3(3.14159265f, 0.f, 0.f); // faces -Z
    entities.push_back(brig);

    // Fill with 8 other enemies (realistic 5v5/6v6 roster)
    for (int i = 0; i < 8; ++i) {
        c_entity e{};
        e.address = 0x3000 + i;
        e.Alive = true;
        e.HeroID = eHero::HERO_SOLDIER76;
        e.team_known = true;
        e.team_key = 0x2222;
        e.pos = Vector3(float(i) * 3.f - 10.f, 0.f, 20.f);
        entities.push_back(e);
    }

    const uint32_t nowTick = 50000;
    const uint64_t sceneGen = 7;

    std::vector<hpanddy> dyn;
    // 1. Enemy Rein shield
    hpanddy reinShield{};
    reinShield.entityid = 0x040000000000011AULL;
    reinShield.POS = {0.f, 1.5f, 10.f};
    reinShield.team_known = true;
    reinShield.team_key = 0x2222;
    reinShield.health_known = true;
    reinShield.health = 1200.f;
    reinShield.health_max = 1600.f;
    reinShield.position_tick_ms = nowTick - 10;
    reinShield.scene_generation = sceneGen;
    dyn.push_back(reinShield);

    // 2. Enemy Brig shield (rotation fallback: dist <= 0.4m)
    hpanddy brigShield{};
    brigShield.entityid = 0x0400000000002284ULL;
    brigShield.POS = {6.f, 1.0f, 9.8f};
    brigShield.team_known = true;
    brigShield.team_key = 0x2222;
    brigShield.position_tick_ms = nowTick - 5;
    brigShield.scene_generation = sceneGen;
    dyn.push_back(brigShield);

    // 3. Enemy Winston bubble at (-10, 0, 15)
    hpanddy winstonBubble{};
    winstonBubble.entityid = 0x04000000000001C3ULL;
    winstonBubble.POS = {-10.f, 0.f, 15.f};
    winstonBubble.team_known = true;
    winstonBubble.team_key = 0x2222;
    winstonBubble.position_tick_ms = nowTick - 15;
    winstonBubble.scene_generation = sceneGen;
    dyn.push_back(winstonBubble);

    // 4. Friendly Winston bubble (must NOT block!)
    hpanddy friendlyBubble = winstonBubble;
    friendlyBubble.POS = {0.f, 0.f, 5.f};
    friendlyBubble.team_key = local.team_key;
    dyn.push_back(friendlyBubble);

    // 5. Broken (0 HP) enemy bubble (must NOT block!)
    hpanddy brokenBubble = winstonBubble;
    brokenBubble.POS = {2.f, 0.f, 5.f};
    brokenBubble.health_known = true;
    brokenBubble.health = 0.f;
    brokenBubble.health_max = 650.f;
    dyn.push_back(brokenBubble);

    // 6. Stale (>250ms) enemy bubble (must NOT block!)
    hpanddy staleBubble = winstonBubble;
    staleBubble.POS = {-2.f, 0.f, 5.f};
    staleBubble.position_tick_ms = nowTick - 300;
    dyn.push_back(staleBubble);

    // 7. Wrong scene generation (must NOT block!)
    hpanddy wrongSceneBubble = winstonBubble;
    wrongSceneBubble.POS = {0.f, 0.f, 4.f};
    wrongSceneBubble.scene_generation = sceneGen - 1;
    dyn.push_back(wrongSceneBubble);

    // 8. Non-barrier dynamic objects (turrets/pylons)
    for (int i = 0; i < 6; ++i) {
        hpanddy nonBarrier{};
        nonBarrier.entityid = 0x0400000000009900ULL + i;
        nonBarrier.POS = {float(i), 1.f, 8.f};
        nonBarrier.position_tick_ms = nowTick;
        nonBarrier.scene_generation = sceneGen;
        dyn.push_back(nonBarrier);
    }

    BarrierGeometry::PreparedEnemyBarriers prepared{};
    prepared.Prepare(local, entities, dyn, nowTick, sceneGen);
    Check(prepared.Count() == 3, "PreparedEnemyBarriers should retain exactly 3 valid enemy barriers");
    Check(!prepared.Overflowed(), "PreparedEnemyBarriers should not overflow with 3 barriers");

    // 500 diverse rays + deterministic edge cases (inside bubble, backface shield, NaN, zero)
    std::mt19937 rng(0xB411E5u);
    std::uniform_real_distribution<float> distX(-18.f, 18.f);
    std::uniform_real_distribution<float> distY(-2.f, 5.f);
    std::uniform_real_distribution<float> distZ(-5.f, 25.f);

    std::vector<std::pair<Vector3, Vector3>> testRays;
    testRays.push_back({Vector3(0.f, 1.5f, 0.f), Vector3(0.f, 1.5f, 15.f)});     // Front of Rein shield -> blocked
    testRays.push_back({Vector3(0.f, 1.5f, 15.f), Vector3(0.f, 1.5f, 0.f)});     // Backface of Rein shield -> NOT blocked
    testRays.push_back({Vector3(6.f, 1.0f, 0.f), Vector3(6.f, 1.0f, 15.f)});     // Front of Brig shield -> blocked
    testRays.push_back({Vector3(-10.f, 0.f, 0.f), Vector3(-10.f, 0.f, 20.f)});   // Through Winston bubble -> blocked
    testRays.push_back({Vector3(-10.f, 0.f, 15.f), Vector3(-10.f, 0.f, 25.f)});  // Origin inside bubble -> NOT blocked
    testRays.push_back({Vector3(0.f, 0.f, 0.f), Vector3(0.f, 0.f, 8.f)});        // Zero origin -> NOT blocked
    testRays.push_back({Vector3(std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f), Vector3(0.f, 0.f, 15.f)});
    for (int i = 0; i < 500; ++i) {
        testRays.push_back({
            Vector3(distX(rng), distY(rng), distZ(rng)),
            Vector3(distX(rng), distY(rng), distZ(rng))
        });
    }

    int blockedCount = 0;
    for (const auto& [a, b] : testRays) {
        const bool ref = BarrierGeometry::IsSegmentBlockedByEnemyBarrier(
            a, b, local, entities, dyn, nowTick, sceneGen);
        const bool fast = prepared.IsSegmentBlocked(a, b);
        if (ref != fast) {
            Check(false, "PreparedEnemyBarriers diverged from reference IsSegmentBlockedByEnemyBarrier");
            break;
        }
        if (fast) ++blockedCount;
    }
    Check(blockedCount > 20, "Barrier parity corpus should include many blocked and clear rays");

    // Overflow test: 30 active enemy barriers where ONLY barrier #28 blocks the ray.
    std::vector<hpanddy> manyDyn;
    for (int i = 0; i < 30; ++i) {
        hpanddy b = winstonBubble;
        b.POS = {float(i) * 20.f, 0.f, 50.f};
        manyDyn.push_back(b);
    }
    BarrierGeometry::PreparedEnemyBarriers overflowed{};
    overflowed.Prepare(local, entities, manyDyn, nowTick, sceneGen);
    Check(overflowed.Overflowed(), "30 enemy barriers must trigger overflow fallback");
    Check(overflowed.Count() == BarrierGeometry::PreparedEnemyBarriers::kMaxBarriers,
          "Overflowed PreparedEnemyBarriers must fill fixed capacity");
    const Vector3 ovStart(28.f * 20.f, 0.f, 40.f);
    const Vector3 ovEnd(28.f * 20.f, 0.f, 60.f);
    Check(overflowed.IsSegmentBlocked(ovStart, ovEnd) == true,
          "Overflow fallback must still block barrier #28");
    Check(overflowed.IsSegmentBlocked(Vector3(10.f, 0.f, 40.f), Vector3(10.f, 0.f, 60.f)) == false,
          "Overflow fallback must leave clear rays unblocked");

    // Benchmark: 1,000 frames x 180 rays/frame (typical Mode 3 multipoint + AnyValidHitbox workload)
    constexpr int kFrames = 1000;
    volatile int sinkRef = 0, sinkFast = 0;
    const auto t0 = Clock::now();
    for (int f = 0; f < kFrames; ++f) {
        for (int r = 0; r < 180; ++r) {
            const auto& seg = testRays[static_cast<size_t>(r) % testRays.size()];
            sinkRef += BarrierGeometry::IsSegmentBlockedByEnemyBarrier(
                seg.first, seg.second, local, entities, dyn, nowTick, sceneGen) ? 1 : 0;
        }
    }
    const auto t1 = Clock::now();
    for (int f = 0; f < kFrames; ++f) {
        BarrierGeometry::PreparedEnemyBarriers frameBarriers{};
        frameBarriers.Prepare(local, entities, dyn, nowTick, sceneGen);
        for (int r = 0; r < 180; ++r) {
            const auto& seg = testRays[static_cast<size_t>(r) % testRays.size()];
            sinkFast += frameBarriers.IsSegmentBlocked(seg.first, seg.second) ? 1 : 0;
        }
    }
    const auto t2 = Clock::now();
    Check(sinkRef == sinkFast, "Benchmark hit counts for BarrierGeometry must match exactly");
    const double refMs = ElapsedMs(t0, t1);
    const double fastMs = ElapsedMs(t1, t2);
    std::printf("[BENCH] BarrierGeometry (1000 frames x 180 rays): ref=%.2f ms, prepared=%.2f ms (%.2fx speedup)\n",
                refMs, fastMs, fastMs > 0.001 ? refMs / fastMs : 0.0);
}

// ============================================================================
// Test 2: BallisticSolver exact parity, edge cases & speedup benchmark
// ============================================================================
void TestBallisticSolver() {
    using namespace OW;

    struct Case {
        Vector3 cam, tgt, vel;
        float speed, grav;
    };
    std::vector<Case> cases;
    // Curated edge cases
    cases.push_back({{0, 0, 0}, {0, 0, 30}, {5, 0, 0}, 110.f, 9.81f});          // Hanzo
    cases.push_back({{0, 0, 0}, {0, 2, 22}, {-4, 1, -2}, 25.f, 12.35f});        // Junkrat
    cases.push_back({{0, 5, 0}, {10, -4, 40}, {6, -3, 2}, 70.f, 9.81f});        // Downward Torb
    cases.push_back({{0, 0, 0}, {0, 15, 25}, {0, 0, 0}, 30.f, 9.84f});          // High-ground Ana
    cases.push_back({{0, 0, 0}, {0, 0, 200}, {0, 0, 5}, 25.f, 12.35f});         // Unreachable
    cases.push_back({{0, 0, 0}, {0, 0, 20}, {0, 0, 25}, 25.f, 0.f});            // Zero-g speed==vel (linear)
    cases.push_back({{0, 0, 0}, {0, 0, 20}, {0, 0, -25}, 25.f, 0.f});           // Zero-g approaching
    cases.push_back({{0, 0, 0}, {0, 0, 1e-7f}, {1, 0, 0}, 50.f, 9.81f});        // Zero distance
    cases.push_back({{0, 0, 0}, {10, 0, 10}, {0, 0, 0}, -5.f, 9.81f});          // Negative speed
    cases.push_back({{0, 0, 0}, {10, 0, 10}, {0, 0, 0}, 50.f, -1.f});           // Negative gravity
    cases.push_back({{std::numeric_limits<float>::quiet_NaN(), 0, 0}, {10, 0, 10}, {0, 0, 0}, 50.f, 9.81f});

    // Near-max-range / exact double tangent root / tiny gravity / large coordinate probes
    const float maxRange = (30.f * 30.f) / 9.81f;
    cases.push_back({{0, 0, 0}, {0, 0, maxRange * 0.999f}, {0, 0, 0}, 30.f, 9.81f});
    cases.push_back({{0, 0, 0}, {0, 0, maxRange * 1.001f}, {0, 0, 0}, 30.f, 9.81f});
    cases.push_back({{0, 0, 0}, {0, 0, 100.f}, {0, 0, 0}, 30.f, 9.0f});             // Exact double tangent root (v^2/g == 100.0)
    cases.push_back({{0, 0, 0}, {20, 0, 0}, {1, 0, 0}, 100.f, 5e-6f});              // Tiny gravity (regression: 3*g^2 << |c| but dominates on [0, upper])
    cases.push_back({{0, 0, 0}, {20, 0, 0}, {1, 0, 0}, 200.f, 1e-5f});              // High speed + tiny gravity
    cases.push_back({{0, 0, 0}, {20, 0, 0}, {1, 0, 0}, 100.f, 1e-6f});              // Ultra-tiny gravity
    cases.push_back({{0, 0, 0}, {20, 0, 0}, {0, 0, 0}, 100.f, 1e-8f});              // Extreme bracket [0, 2e10]
    cases.push_back({{0, 0, 0}, {20, 0, 0}, {1, 0, 0}, 100.f, 1e-8f});              // Extreme bracket + moving away
    cases.push_back({{4000, 100, -4000}, {4030, 105, -3980}, {-5, 2, 3}, 80.f, 9.81f}); // Large world coords

    // Verify negative-interval deduplication in RootsInInterval (1.0 + |root|, not 1.0 + root)
    {
        BallisticDetail::Polynomial dupNeg{4.0, 4.0, 1.0, 0.0, 0.0}; // (t+2)^2
        std::array<double, 4> negRoots{};
        const int nDup = BallisticDetail::RootsInInterval(dupNeg, 2, -5.0, 0.0, negRoots);
        Check(nDup == 1 && std::fabs(negRoots[0] + 2.0) < 1e-12,
              "Quadratic double root on negative interval must deduplicate to 1 root");
        const double eps = 1e-12;
        BallisticDetail::Polynomial closeNeg{(-2.0) * (-2.0 + eps), -(-4.0 + eps), 1.0, 0.0, 0.0};
        const int nClose = BallisticDetail::RootsInInterval(closeNeg, 2, -5.0, 0.0, negRoots);
        Check(nClose == 1 && std::fabs(negRoots[0] + 2.0) < 1e-9,
              "Close negative roots within 1e-9*(1+|r|) must deduplicate");
    }

    std::mt19937 rng(0xBA11157u);
    std::uniform_real_distribution<float> posDist(-45.f, 45.f);
    std::uniform_real_distribution<float> yDist(-12.f, 15.f);
    std::uniform_real_distribution<float> velDist(-12.f, 12.f);
    const std::array<std::pair<float, float>, 5> weapons{{
        {110.f, 9.81f}, {70.f, 9.81f}, {30.f, 9.84f}, {25.f, 12.35f}, {90.f, 0.f}
    }};
    for (int i = 0; i < 600; ++i) {
        const auto [spd, grv] = weapons[static_cast<size_t>(i) % weapons.size()];
        cases.push_back({
            {posDist(rng) * 0.2f, yDist(rng) * 0.2f, posDist(rng) * 0.2f},
            {posDist(rng), yDist(rng), posDist(rng)},
            {velDist(rng), velDist(rng) * 0.5f, velDist(rng)},
            spd, grv
        });
    }

    int solvedCount = 0;
    for (size_t i = 0; i < cases.size(); ++i) {
        const auto& c = cases[i];
        const auto ref = RefBallistic::SolveRef(c.cam, c.tgt, c.vel, c.speed, c.grav);
        const auto opt = SolveBallisticIntercept(c.cam, c.tgt, c.vel, c.speed, c.grav);
        if (ref.solved != opt.solved) {
            Check(false, "BallisticSolver solved flag diverged from reference");
            break;
        }
        if (opt.solved) {
            ++solvedCount;
            if (std::fabs(ref.flightSeconds - opt.flightSeconds) > 1e-4f ||
                ref.aimPoint.DistTo(opt.aimPoint) > 1e-3f) {
                Check(false, "BallisticSolver intercept diverged from reference beyond tolerance");
                break;
            }
        }
    }
    Check(solvedCount > 400, "BallisticSolver parity corpus should solve >400 intercepts");

    // Benchmark gravity solves (exclude zero-g & invalid cases)
    std::vector<Case> gravCases;
    for (const auto& c : cases) {
        if (c.grav > 0.f && c.speed > 0.f && std::isfinite(c.cam.X))
            gravCases.push_back(c);
    }
    constexpr int kRounds = 40;
    double accRef = 0.0, accOpt = 0.0;
    const auto t0 = Clock::now();
    for (int r = 0; r < kRounds; ++r) {
        for (const auto& c : gravCases) {
            const auto res = RefBallistic::SolveRef(c.cam, c.tgt, c.vel, c.speed, c.grav);
            accRef += res.flightSeconds;
        }
    }
    const auto t1 = Clock::now();
    for (int r = 0; r < kRounds; ++r) {
        for (const auto& c : gravCases) {
            const auto res = SolveBallisticIntercept(c.cam, c.tgt, c.vel, c.speed, c.grav);
            accOpt += res.flightSeconds;
        }
    }
    const auto t2 = Clock::now();
    Check(std::fabs(accRef - accOpt) < 1e-2, "BallisticSolver benchmark accumulators should match");
    const double refMs = ElapsedMs(t0, t1);
    const double optMs = ElapsedMs(t1, t2);
    std::printf("[BENCH] BallisticSolver (%zu gravity solves): ref=%.2f ms, opt=%.2f ms (%.2fx speedup)\n",
                gravCases.size() * kRounds, refMs, optMs, optMs > 0.001 ? refMs / optMs : 0.0);
}

// ============================================================================
// Test 3: Single-pass AnyAllowedNativeHitWindowHit & trajectory recursion
// ============================================================================
OW::c_entity MakeNativeHitboxTestHero(uint32_t nowTick) {
    using namespace OW;
    c_entity e{};
    e.address = 0x5000;
    e.VelocityBase = 0x5100;
    e.skeleton_revision = 42;
    e.Alive = true;
    e.Team = true;
    e.pos = Vector3(0.f, 0.f, 15.f);
    e.head_pos = Vector3(0.f, 1.65f, 15.f);
    e.neck_pos = Vector3(0.f, 1.45f, 15.f);
    e.chest_pos = Vector3(0.f, 1.20f, 15.f);

    e.native_hitboxes.modelBase = e.VelocityBase;
    e.native_hitboxes.skeletonRevision = e.skeleton_revision;
    e.native_hitboxes.tick = nowTick;
    ModelWorld::QstRecord worldRec{};
    worldRec.q[3] = 1.0f;
    worldRec.scale[0] = worldRec.scale[1] = worldRec.scale[2] = 1.0f;
    worldRec.translation[0] = 0.f;
    worldRec.translation[1] = 0.f;
    worldRec.translation[2] = 15.f;
    e.native_hitboxes.world.Set(e.VelocityBase, worldRec);
    e.native_hitboxes.world.sampleAnchor = e.pos;

    ModelShapes::Pose idPose{};
    idPose.q[3] = 1.0f;
    idPose.scale[0] = idPose.scale[1] = idPose.scale[2] = 1.0f;

    auto addShape = [&](int boneId, Vector3 a, Vector3 b, float r, ModelShapes::CriticalState crit) {
        ModelShapes::Shape s{};
        s.boneId = boneId;
        s.a = a;
        s.b = b;
        s.radius = r;
        s.critical = crit;
        e.native_hitboxes.shapes.push_back(s);
        e.native_hitboxes.poses.push_back(idPose);
    };

    // Realistic 24-shape rig: core + limbs + 8 decorative/unmatched shapes
    addShape(17, {0.f, 1.62f, 0.f}, {0.f, 1.72f, 0.f}, 0.14f, ModelShapes::CriticalState::Critical); // Head
    addShape(16, {0.f, 1.42f, 0.f}, {0.f, 1.54f, 0.f}, 0.12f, ModelShapes::CriticalState::Ordinary); // Neck
    addShape(5,  {0.f, 1.05f, 0.f}, {0.f, 1.38f, 0.f}, 0.22f, ModelShapes::CriticalState::Ordinary); // Chest
    addShape(3,  {0.f, 0.80f, 0.f}, {0.f, 1.02f, 0.f}, 0.20f, ModelShapes::CriticalState::Ordinary); // Pelvis
    addShape(13, {-0.26f, 1.35f, 0.f}, {-0.32f, 1.15f, 0.f}, 0.11f, ModelShapes::CriticalState::Ordinary);
    addShape(54, { 0.26f, 1.35f, 0.f}, { 0.32f, 1.15f, 0.f}, 0.11f, ModelShapes::CriticalState::Ordinary);
    addShape(14, {-0.32f, 1.15f, 0.f}, {-0.36f, 0.92f, 0.f}, 0.09f, ModelShapes::CriticalState::Ordinary);
    addShape(55, { 0.32f, 1.15f, 0.f}, { 0.36f, 0.92f, 0.f}, 0.09f, ModelShapes::CriticalState::Ordinary);
    addShape(28, {-0.36f, 0.92f, 0.f}, {-0.38f, 0.80f, 0.f}, 0.08f, ModelShapes::CriticalState::Ordinary);
    addShape(58, { 0.36f, 0.92f, 0.f}, { 0.38f, 0.80f, 0.f}, 0.08f, ModelShapes::CriticalState::Ordinary);
    addShape(85, {-0.14f, 0.78f, 0.f}, {-0.16f, 0.44f, 0.f}, 0.11f, ModelShapes::CriticalState::Ordinary);
    addShape(95, { 0.14f, 0.78f, 0.f}, { 0.16f, 0.44f, 0.f}, 0.11f, ModelShapes::CriticalState::Ordinary);
    addShape(89, {-0.16f, 0.44f, 0.f}, {-0.17f, 0.12f, 0.f}, 0.09f, ModelShapes::CriticalState::Ordinary);
    addShape(99, { 0.16f, 0.44f, 0.f}, { 0.17f, 0.12f, 0.f}, 0.09f, ModelShapes::CriticalState::Ordinary);
    addShape(90, {-0.17f, 0.12f, 0.f}, {-0.17f, 0.02f, 0.f}, 0.08f, ModelShapes::CriticalState::Ordinary);
    addShape(100,{ 0.17f, 0.12f, 0.f}, { 0.17f, 0.02f, 0.f}, 0.08f, ModelShapes::CriticalState::Ordinary);
    for (int extra = 0; extra < 8; ++extra) {
        addShape(200 + extra, {0.f, 0.5f, -0.3f}, {0.f, 0.7f, -0.3f}, 0.06f, ModelShapes::CriticalState::Ordinary);
    }

    // Populate skeleton_bones matching render slots
    e.skeleton_bones.fill(Vector3{});
    e.skeleton_bone_valid.fill(false);
    for (size_t s = 0; s < Plexies20260609::kSkeletonSlotCount; ++s) {
        e.skeleton_bones[s] = e.native_hitboxes.world.TransformPoint(
            (e.native_hitboxes.shapes[s].a + e.native_hitboxes.shapes[s].b) * 0.5f);
        e.skeleton_bone_valid[s] = true;
    }
    return e;
}

void TestAllowedNativeHitWindow() {
    using namespace OW;
    Check(AllowedNativeHitWindowFastPath().load(std::memory_order_acquire) != nullptr,
          "HeroGeometrySpec.cpp must auto-register AllowedNativeHitWindowFastPath");

    const uint32_t now = GetTickCount();
    const c_entity hero = MakeNativeHitboxTestHero(now);
    const Vector3 camera(0.f, 1.5f, 0.f);

    std::array<AllowedNativeBoneQuery, Plexies20260609::kSkeletonSlotCount> allQueries{};
    for (size_t s = 0; s < Plexies20260609::kSkeletonSlotCount; ++s) {
        const int bid = Plexies20260609::HitboxBoneIdForRenderSlot(s);
        const float d = camera.DistTo(hero.skeleton_bones[s]);
        allQueries[s] = AllowedNativeBoneQuery{bid, false, d};
    }

    NativeHitWindowInput hitscanIn{};
    hitscanIn.projectileRadius = 0.05f;
    hitscanIn.hitboxScalePercent = 100.f;

    NativeHitWindowInput projIn{};
    projIn.projectileRadius = 0.08f;
    projIn.hitboxScalePercent = 100.f;
    projIn.projectileSpeed = 70.f;
    projIn.gravity = true;
    projIn.gravityAcceleration = 9.81f;
    projIn.targetVelocity = Vector3(2.5f, 0.f, -1.0f);

    std::mt19937 rng(0x1117B0Cu);
    std::uniform_real_distribution<float> xDist(-0.7f, 0.7f);
    std::uniform_real_distribution<float> yDist(-0.2f, 2.1f);

    std::vector<Vector3> dirs;
    for (int i = 0; i < 250; ++i) {
        dirs.push_back(Vector3(xDist(rng), yDist(rng) - camera.Y, 15.f));
    }

    auto verifyMode = [&](const NativeHitWindowInput& in, const char* label) {
        int hits = 0;
        for (const auto& dir : dirs) {
            bool refHit = false;
            for (const auto& q : allQueries) {
                const auto score = NativeHitWindowScore(
                    hero, q.boneId, now, camera, dir, in, {}, q.requireExplicitCritical);
                if (score && *score <= 1.0f) {
                    refHit = true;
                    break;
                }
            }
            const bool fastHit = AnyAllowedNativeHitWindowHit(
                hero, now, camera, dir, in, {}, allQueries);
            if (refHit != fastHit) {
                std::cerr << "[FAIL] AnyAllowedNativeHitWindowHit parity mismatch in " << label << "\n";
                ++g_failures;
                return;
            }
            if (fastHit) ++hits;
        }
        Check(hits > 20 && hits < static_cast<int>(dirs.size()),
              "NativeHitWindow parity test must contain both hits and misses");
    };

    verifyMode(hitscanIn, "hitscan");
    verifyMode(projIn, "parabolic-projectile");

    // Regression: launchUpBias must be applied to UNIT direction, not unnormalized distance-scaled direction.
    // At 20m with Junkrat launchUpBias=0.075, compensating ballisticAimPoint must produce score <= 1.0 in BOTH
    // NativeHitWindowScore and AnyAllowedNativeHitWindowHit!
    {
        c_entity farHero = MakeNativeHitboxTestHero(now);
        farHero.pos = Vector3(0.f, 0.f, 20.f);
        farHero.head_pos = Vector3(0.f, 1.65f, 20.f);
        ModelWorld::QstRecord wr{};
        wr.q[3] = 1.0f;
        wr.scale[0] = wr.scale[1] = wr.scale[2] = 1.0f;
        wr.translation[2] = 20.f;
        farHero.native_hitboxes.world.Set(farHero.VelocityBase, wr);
        farHero.native_hitboxes.world.sampleAnchor = farHero.pos;

        const Vector3 cam(0.f, 1.65f, 0.f);
        const auto intercept = SolveBallisticIntercept(cam, farHero.head_pos, Vector3{}, 30.f, 12.35f);
        Check(intercept.solved, "Junkrat 20m intercept must solve");
        const float upBias = 0.075f;
        const Vector3 offset = intercept.aimPoint - cam;
        const float dist = offset.Size();
        const Vector3 launchDir = offset / dist;
        const float sc = upBias * launchDir.Y +
            std::sqrt(1.0f - upBias * upBias * (1.0f - launchDir.Y * launchDir.Y));
        const Vector3 compensatedDir = (launchDir * sc - Vector3(0.f, upBias, 0.f)) * dist;

        NativeHitWindowInput junkIn{};
        junkIn.projectileRadius = 0.325f;
        junkIn.hitboxScalePercent = 100.f;
        junkIn.projectileSpeed = 30.f;
        junkIn.gravity = true;
        junkIn.gravityAcceleration = 12.35f;
        junkIn.launchUpBias = upBias;

        const auto score = NativeHitWindowScore(farHero, BONE_HEAD, now, cam, compensatedDir, junkIn);
        Check(score.has_value() && *score <= 1.0f,
              "NativeHitWindowScore must apply launchUpBias to unit direction at 20m");
        const AllowedNativeBoneQuery headQ{BONE_HEAD, false, dist};
        Check(AnyAllowedNativeHitWindowHit(
                  farHero, now, cam, compensatedDir, junkIn, {},
                  std::span<const AllowedNativeBoneQuery>(&headQ, 1)),
              "AnyAllowedNativeHitWindowHit must apply launchUpBias to unit direction at 20m");
    }

    // Verify per-slot staticBlockedFn: aim at crown of Head (y=1.74, outside Neck capsule reach)
    // so ONLY Head matches; block Head's slotDistance -> rejected; aim at Chest -> still passes!
    const float headDist = allQueries[0].slotDistance;
    auto blockHeadOnly = [](float dist, void* ctx) noexcept -> bool {
        const float hd = *static_cast<const float*>(ctx);
        return std::fabs(dist - hd) < 1e-4f;
    };
    const Vector3 headCrownDir = Vector3(0.f, 1.74f, 15.f) - camera;
    const Vector3 chestDir = hero.chest_pos - camera;
    Check(AnyAllowedNativeHitWindowHit(hero, now, camera, headCrownDir, hitscanIn, {}, allQueries),
          "Head crown ray must hit Head capsule when unblocked");
    Check(!AnyAllowedNativeHitWindowHit(hero, now, camera, headCrownDir, hitscanIn, {}, allQueries,
                                        blockHeadOnly, const_cast<float*>(&headDist)),
          "Head crown ray must be rejected when staticBlockedFn blocks head slot");
    Check(AnyAllowedNativeHitWindowHit(hero, now, camera, chestDir, hitscanIn, {}, allQueries,
                                       blockHeadOnly, const_cast<float*>(&headDist)),
          "Chest ray must still pass when only head slot is blocked");

    // Exhaustive shape.boneId x CriticalState x requireExplicitCritical parity (incl. custom boneId)
    {
        c_entity singleShapeHero = hero;
        singleShapeHero.native_hitboxes.shapes.resize(1);
        singleShapeHero.native_hitboxes.poses.resize(1);
        singleShapeHero.native_hitboxes.shapes[0].a = {0.f, 1.5f, 0.f};
        singleShapeHero.native_hitboxes.shapes[0].b = {0.f, 1.5f, 0.f}; // sphere fast-path too!
        singleShapeHero.native_hitboxes.shapes[0].radius = 0.25f;
        const Vector3 centerDir = Vector3(0.f, 1.5f, 15.f) - camera;
        std::array<AllowedNativeBoneQuery, 17> extQueries{};
        for (size_t s = 0; s < 16; ++s) extQueries[s] = allQueries[s];
        extQueries[16] = AllowedNativeBoneQuery{250, false, 15.f}; // non-canonical custom boneId

        const std::array<ModelShapes::CriticalState, 3> critStates{{
            ModelShapes::CriticalState::Unknown,
            ModelShapes::CriticalState::Ordinary,
            ModelShapes::CriticalState::Critical
        }};
        // Full exhaustive sweep across every shape.boneId in [-1..512]
        for (int sBone = -1; sBone <= 512; ++sBone) {
            for (auto cs : critStates) {
                for (bool reqCrit : {false, true}) {
                    singleShapeHero.native_hitboxes.shapes[0].boneId = sBone;
                    singleShapeHero.native_hitboxes.shapes[0].critical = cs;
                    for (size_t q = 0; q < extQueries.size(); ++q) {
                        AllowedNativeBoneQuery oneQ = extQueries[q];
                        oneQ.requireExplicitCritical = reqCrit;
                        const bool ref = NativeHitWindowScore(
                            singleShapeHero, oneQ.boneId, now, camera, centerDir, hitscanIn, {}, reqCrit)
                            .value_or(2.0f) <= 1.0f;
                        const bool fast = AnyAllowedNativeHitWindowHit(
                            singleShapeHero, now, camera, centerDir, hitscanIn, {},
                            std::span<const AllowedNativeBoneQuery>(&oneQ, 1));
                        if (ref != fast) {
                            Check(false, "Exhaustive shape.boneId/critical parity mismatch in AnyAllowedNativeHitWindowHit");
                            return;
                        }
                    }
                }
            }
        }
    }

    // Benchmark hitscan: 1000 x 250 rays (miss-heavy + hit mix)
    constexpr int kBenchRounds = 200;
    volatile int refHits = 0, fastHits = 0;
    const auto t0 = Clock::now();
    for (int r = 0; r < kBenchRounds; ++r) {
        for (const auto& dir : dirs) {
            for (const auto& q : allQueries) {
                const auto sc = NativeHitWindowScore(hero, q.boneId, now, camera, dir, hitscanIn, {}, false);
                if (sc && *sc <= 1.0f) { ++refHits; break; }
            }
        }
    }
    const auto t1 = Clock::now();
    for (int r = 0; r < kBenchRounds; ++r) {
        for (const auto& dir : dirs) {
            if (AnyAllowedNativeHitWindowHit(hero, now, camera, dir, hitscanIn, {}, allQueries))
                ++fastHits;
        }
    }
    const auto t2 = Clock::now();
    Check(refHits == fastHits, "Hitscan NativeHitWindow benchmark counts must match");
    const double refMs = ElapsedMs(t0, t1);
    const double fastMs = ElapsedMs(t1, t2);
    std::printf("[BENCH] NativeHitWindow 16-slot hitscan (%d rays): ref=%.2f ms, single-pass=%.2f ms (%.2fx speedup)\n",
                kBenchRounds * static_cast<int>(dirs.size()), refMs, fastMs, fastMs > 0.001 ? refMs / fastMs : 0.0);

    // Benchmark projectile: 20 x 250 rays
    volatile int refProjHits = 0, fastProjHits = 0;
    const auto p0 = Clock::now();
    for (int r = 0; r < 20; ++r) {
        for (const auto& dir : dirs) {
            for (const auto& q : allQueries) {
                const auto sc = NativeHitWindowScore(hero, q.boneId, now, camera, dir, projIn, {}, false);
                if (sc && *sc <= 1.0f) { ++refProjHits; break; }
            }
        }
    }
    const auto p1 = Clock::now();
    for (int r = 0; r < 20; ++r) {
        for (const auto& dir : dirs) {
            if (AnyAllowedNativeHitWindowHit(hero, now, camera, dir, projIn, {}, allQueries))
                ++fastProjHits;
        }
    }
    const auto p2 = Clock::now();
    Check(refProjHits == fastProjHits, "Projectile NativeHitWindow benchmark counts must match");
    const double pRefMs = ElapsedMs(p0, p1);
    const double pFastMs = ElapsedMs(p1, p2);
    std::printf("[BENCH] NativeHitWindow 16-slot parabolic (%d rays): ref=%.2f ms, single-pass=%.2f ms (%.2fx speedup)\n",
                20 * static_cast<int>(dirs.size()), pRefMs, pFastMs, pFastMs > 0.001 ? pRefMs / pFastMs : 0.0);
}

// ============================================================================
// Test 4: Vision SSE2 DetectContours, ROI reuse, NearestMatch & shared HudAmmo
// ============================================================================
void TestVisionPipeline() {
    using namespace V2::Vision;

    // 4a. Exhaustive 40-bit reciprocal division identity check at boundary widths.
    const std::array<int, 8> testWidths{{2, 3, 7, 1920, 2560, 4096, 8191, 8192}};
    for (int w : testWidths) {
        const std::uint64_t inv = (std::uint64_t{1} << 40) / static_cast<std::uint64_t>(w) + 1u;
        const std::uint32_t maxIdx = 33554431u;
        // Test low range, every remainder around high range, and multiples of w - 1
        for (std::uint32_t n = 0; n < 20000u; ++n) {
            const std::uint32_t q = static_cast<std::uint32_t>((static_cast<std::uint64_t>(n) * inv) >> 40);
            if (q != n / static_cast<std::uint32_t>(w)) {
                Check(false, "40-bit reciprocal division mismatch at low index");
                return;
            }
        }
        for (std::uint32_t n = maxIdx - 20000u; n <= maxIdx; ++n) {
            const std::uint32_t q = static_cast<std::uint32_t>((static_cast<std::uint64_t>(n) * inv) >> 40);
            if (q != n / static_cast<std::uint32_t>(w)) {
                Check(false, "40-bit reciprocal division mismatch at high index");
                return;
            }
        }
    }

    // 4b. SSE2 vs Scalar exact parity across tricky widths (including non-multiples of 4 & tol=0,16,128)
    Settings settings{};
    settings.enabled = true;
    settings.capture.deviceName = L"TestCard";
    settings.colors = {{{255, 255, 255}, {255, 0, 0}, {255, 255, 0}}};
    settings.minComponentPixels = 2;

    const std::array<int, 3> tolerances{{0, 16, 128}};
    const std::array<std::pair<int, int>, 6> dims{{{1, 1}, {3, 5}, {17, 13}, {65, 33}, {128, 96}, {323, 211}}};
    std::mt19937 rng(0xC047004u);

    for (int tol : tolerances) {
        settings.tolerance = tol;
        for (const auto& [w, h] : dims) {
            settings.roiWidth = w;
            settings.roiHeight = h;
            const std::size_t rowBytes = static_cast<std::size_t>(w) * 4;
            // Test with extra stride padding AND bottom-up negative stride on alternating sizes
            const bool bottomUp = (w % 2 == 1) && h > 1;
            const std::size_t stride = rowBytes + 12;
            std::vector<unsigned char> buf(stride * static_cast<std::size_t>(h), 0);
            for (std::size_t i = 0; i < buf.size(); ++i) {
                buf[i] = static_cast<unsigned char>(rng() & 0xFFu);
            }
            // Plant exact boundary matches (diff == tol, diff == tol + 1, arbitrary alpha)
            for (int y = 0; y < h; ++y) {
                unsigned char* row = buf.data() + static_cast<std::size_t>(y) * stride;
                if (w >= 2 && y % 3 == 0) {
                    // Exact red match with alpha=0x7F
                    row[0] = static_cast<unsigned char>(tol);
                    row[1] = 0;
                    row[2] = static_cast<unsigned char>(255 - tol);
                    row[3] = 0x7F;
                    // Adjacent pixel diff == tol + 1 (if tol < 128)
                    row[4] = static_cast<unsigned char>((std::min)(255, tol + 1));
                    row[5] = 0;
                    row[6] = 255;
                    row[7] = 0x00;
                }
            }
            PixelView view{};
            view.data = buf.data();
            view.bytes = buf.size();
            view.width = w;
            view.height = h;
            view.row0 = bottomUp ? stride * static_cast<std::size_t>(h - 1) : 0;
            view.rowStride = bottomUp ? -static_cast<std::ptrdiff_t>(stride)
                                      : static_cast<std::ptrdiff_t>(stride);

            Frame optFrame, refFrame;
            std::wstring err;
            Check(DetectContours(view, settings, optFrame, &err), "DetectContours must succeed");
            DetectContoursScalarReference(view, settings, refFrame);

            Check(optFrame.mask == refFrame.mask, "SSE2 DetectContours mask must match scalar reference bit-for-bit");
            Check(optFrame.componentIds == refFrame.componentIds, "DetectContours componentIds must match reference");
            Check(optFrame.components.size() == refFrame.components.size(), "DetectContours component count must match");
            for (size_t c = 0; c < optFrame.components.size() && c < refFrame.components.size(); ++c) {
                const auto& a = optFrame.components[c];
                const auto& b = refFrame.components[c];
                if (a.id != b.id || a.colorBits != b.colorBits ||
                    a.bounds.left != b.bounds.left || a.bounds.top != b.bounds.top ||
                    a.bounds.right != b.bounds.right || a.bounds.bottom != b.bounds.bottom ||
                    a.pixelIndices != b.pixelIndices) {
                    Check(false, "DetectContours component fields/pixelIndices diverged from reference");
                    break;
                }
            }

            // Verify NearestMatch parity on this frame
            const std::array<Point, 5> bones{{
                {w * 0.25f, h * 0.25f},
                {w * 0.50f, h * 0.50f},
                {std::numeric_limits<float>::quiet_NaN(), 10.f},
                {w * 0.75f, h * 0.75f},
                {0.f, 0.f}
            }};
            const Rect entityRoi{0, 0, w, h};
            const auto optMatch = NearestMatch(optFrame, bones, entityRoi, 48.f);
            const auto refMatch = NearestMatchReference(refFrame, bones, entityRoi, 48.f);
            Check(optMatch.found == refMatch.found &&
                  optMatch.boneIndex == refMatch.boneIndex &&
                  optMatch.componentId == refMatch.componentId &&
                  optMatch.colorBits == refMatch.colorBits &&
                  optMatch.pixel.x == refMatch.pixel.x &&
                  optMatch.pixel.y == refMatch.pixel.y &&
                  optMatch.distanceSquared == refMatch.distanceSquared,
                  "NearestMatch AABB-pruned + reciprocal must match reference identically");
        }
    }

    // 4c. ROI-scoped reuse safety test & dirty-buffer safety test
    {
        const int w = 256, h = 256;
        std::vector<unsigned char> img(static_cast<size_t>(w) * h * 4, 0);
        // Paint red pixels everywhere
        for (int i = 0; i < w * h; ++i) {
            img[static_cast<size_t>(i) * 4 + 2] = 255;
            img[static_cast<size_t>(i) * 4 + 3] = 255;
        }
        PixelView view{img.data(), img.size(), 0, w, h, 0, 0, w * 4};
        Settings s = settings;
        s.tolerance = 8;
        s.roiWidth = 200;
        s.roiHeight = 200;

        Frame pooled;
        Check(DetectContoursReuse(view, s, pooled, false), "Initial DetectContoursReuse must succeed");
        Check(pooled.MatchPixel(30, 30) != 0, "Large ROI pixel must match");

        // Shrink ROI and reuse with cleanOutsidePrevRoi=true -> old pixels outside new ROI must be cleared!
        s.roiWidth = 64;
        s.roiHeight = 64;
        Check(DetectContoursReuse(view, s, pooled, true), "Shrunk ROI DetectContoursReuse must succeed");
        Check(pooled.MatchPixel(30, 30) == 0, "Old ROI pixel outside new ROI must be cleared on reuse");
        Check(pooled.componentIds[30 * w + 30] == 0, "Old componentId outside new ROI must be cleared on reuse");
        Check(pooled.MatchPixel(128, 128) != 0, "Center pixel inside new ROI must match");

        // Public DetectContours MUST clean even externally dirtied buffers outside ROI
        pooled.mask[0] = 7;
        pooled.componentIds[0] = 99;
        Check(DetectContours(view, s, pooled), "Public DetectContours must succeed on dirty Frame");
        Check(pooled.mask[0] == 0 && pooled.componentIds[0] == 0,
              "Public DetectContours must zero dirty pixels outside ROI");
    }

    // 4d. Shared DetectHudAmmo parity vs standalone DetectAsheAmmo + DetectZaryaAmmo
    //     using REAL rendered HUD templates (Ashe 10/12, Ashe 7/12, Ashe reload-bounce rejection,
    //     Zarya 100/100, Zarya 57/100) so non-trivial recognition paths are deeply verified!
    {
        auto renderTemplate = [](Frame& f, int left, int top, int right, int bottom,
                                 const AsheAmmoDetail::GlyphTemplate& tmpl, int tmplWidth) {
            const int bw = right - left;
            const int bh = bottom - top;
            for (int y = 0; y < bh; ++y) {
                const int ty = (std::min)(23, ((2 * y + 1) * 24) / (2 * bh));
                for (int x = 0; x < bw; ++x) {
                    const int tx = (std::min)(tmplWidth - 1, ((2 * x + 1) * tmplWidth) / (2 * bw));
                    if ((tmpl.rows[static_cast<size_t>(ty)] & (std::uint64_t{1} << tx)) != 0) {
                        const size_t at = (static_cast<size_t>(top + y) * f.width + (left + x)) * 4;
                        f.pixels[at + 0] = 240;
                        f.pixels[at + 1] = 240;
                        f.pixels[at + 2] = 240;
                        f.pixels[at + 3] = 255;
                    }
                }
            }
        };
        auto findAsheTmpl = [](int digit) -> const AsheAmmoDetail::GlyphTemplate& {
            for (const auto& t : AsheAmmoDetail::kTemplates) {
                if (t.digit == digit) return t;
            }
            return AsheAmmoDetail::kTemplates[0];
        };
        auto makeBlank2560 = []() {
            Frame f;
            f.width = 2560;
            f.height = 1440;
            f.pixels.assign(static_cast<size_t>(f.width) * f.height * 4, 20);
            return f;
        };
        auto verifyHudParity = [&](const Frame& src, int expectAshe, int expectZarya, const char* label) {
            Frame standalone = src;
            Frame shared = src;
            DetectAsheAmmo(standalone);
            DetectZaryaAmmo(standalone);
            HudAmmoDetail::DetectHudAmmo(shared);
            Check(standalone.asheAmmoRemaining == expectAshe, label);
            Check(standalone.zaryaAmmoRemaining == expectZarya, label);
            Check(standalone.asheAmmoRemaining == shared.asheAmmoRemaining &&
                  standalone.asheAmmoConfidence == shared.asheAmmoConfidence &&
                  standalone.zaryaAmmoRemaining == shared.zaryaAmmoRemaining &&
                  standalone.zaryaAmmoConfidence == shared.zaryaAmmoConfidence,
                  "Shared DetectHudAmmo must match standalone DetectAsheAmmo + DetectZaryaAmmo");
        };

        auto renderAsheRifle = [&](Frame& f) {
            renderTemplate(f, 2131, 1221, 2279, 1262, findAsheTmpl(-1), 64);
            // Restore 1px antialiasing bridges lost when downsampling the 148x41 rifle to 64x24
            auto setWhite = [&](int x, int y) {
                const size_t at = (static_cast<size_t>(y) * f.width + x) * 4;
                f.pixels[at + 0] = f.pixels[at + 1] = f.pixels[at + 2] = 240;
                f.pixels[at + 3] = 255;
            };
            for (int x = 2240; x <= 2270; ++x) setWhite(x, 1239); // receiver-to-stock bridge
            for (int y = 1256; y <= 1261; ++y) setWhite(2276, y); // buttstock bottom corner
        };

        // Ashe 10/12 (native 2560x1440 coordinates from AsheAmmoTemplates.hpp)
        {
            Frame f = makeBlank2560();
            renderAsheRifle(f);
            renderTemplate(f, 2312, 1238, 2319, 1259, findAsheTmpl(1), 16);  // '1'
            renderTemplate(f, 2325, 1239, 2341, 1260, findAsheTmpl(0), 16);  // '0'
            renderTemplate(f, 2364, 1242, 2371, 1262, findAsheTmpl(1), 16);  // denom '1'
            renderTemplate(f, 2378, 1243, 2393, 1264, findAsheTmpl(2), 16);  // denom '2'
            verifyHudParity(f, 10, -1, "DetectHudAmmo must recognize real Ashe 10/12 frame");
        }
        // Ashe 7/12
        {
            Frame f = makeBlank2560();
            renderAsheRifle(f);
            renderTemplate(f, 2325, 1239, 2341, 1260, findAsheTmpl(7), 16);
            renderTemplate(f, 2364, 1242, 2371, 1262, findAsheTmpl(1), 16);
            renderTemplate(f, 2378, 1243, 2393, 1264, findAsheTmpl(2), 16);
            verifyHudParity(f, 7, -1, "DetectHudAmmo must recognize real Ashe 7/12 frame");
        }
        // Ashe reload-bounce rejection: raised leading '1' must reject whole reading -> -1
        {
            Frame f = makeBlank2560();
            renderAsheRifle(f);
            renderTemplate(f, 2312, 1226, 2319, 1247, findAsheTmpl(1), 16);  // raised 12px!
            renderTemplate(f, 2325, 1239, 2341, 1260, findAsheTmpl(0), 16);
            renderTemplate(f, 2364, 1242, 2371, 1262, findAsheTmpl(1), 16);
            renderTemplate(f, 2378, 1243, 2393, 1264, findAsheTmpl(2), 16);
            verifyHudParity(f, -1, -1, "DetectHudAmmo must reject Ashe reload-bounce frame");
        }
        // Zarya 100/100 (native 2560x1440 coordinates from ZaryaAmmoTemplates.hpp)
        {
            Frame f = makeBlank2560();
            renderTemplate(f, 2104, 1217, 2240, 1265, ZaryaAmmoDetail::kCannon, 64);
            renderTemplate(f, 2277, 1237, 2284, 1258, ZaryaAmmoDetail::kDigits[0], 16); // '1'
            renderTemplate(f, 2290, 1238, 2306, 1259, ZaryaAmmoDetail::kDigits[1], 16); // '0'
            renderTemplate(f, 2308, 1239, 2324, 1260, ZaryaAmmoDetail::kDigits[2], 16); // '0'
            renderTemplate(f, 2347, 1242, 2353, 1262, ZaryaAmmoDetail::kDigits[3], 16); // denom '1'
            renderTemplate(f, 2360, 1243, 2376, 1264, ZaryaAmmoDetail::kDigits[4], 16); // denom '0'
            renderTemplate(f, 2378, 1244, 2393, 1265, ZaryaAmmoDetail::kDigits[5], 16); // denom '0'
            verifyHudParity(f, -1, 100, "DetectHudAmmo must recognize real Zarya 100/100 frame");
        }
        // Zarya 57/100
        {
            Frame f = makeBlank2560();
            renderTemplate(f, 2104, 1217, 2240, 1265, ZaryaAmmoDetail::kCannon, 64);
            renderTemplate(f, 2291, 1238, 2305, 1259, findAsheTmpl(5), 16);             // '5'
            renderTemplate(f, 2309, 1239, 2324, 1260, findAsheTmpl(7), 16);             // '7'
            renderTemplate(f, 2347, 1242, 2353, 1262, ZaryaAmmoDetail::kDigits[3], 16); // denom '1'
            renderTemplate(f, 2360, 1243, 2376, 1264, ZaryaAmmoDetail::kDigits[4], 16); // denom '0'
            renderTemplate(f, 2378, 1244, 2393, 1265, ZaryaAmmoDetail::kDigits[5], 16); // denom '0'
            verifyHudParity(f, -1, 57, "DetectHudAmmo must recognize real Zarya 57/100 frame");
        }
    }

    // 4e. Realistic 2560x1440 benchmark (roi=1000x800, 3 enemy silhouette clusters)
    {
        const int w = 2560, h = 1440;
        std::vector<unsigned char> img(static_cast<size_t>(w) * h * 4, 24);
        auto paintCluster = [&](int cx, int cy, int rad) {
            for (int y = cy - rad; y <= cy + rad; ++y) {
                for (int x = cx - rad; x <= cx + rad; ++x) {
                    if (std::abs(x - cx) == rad || std::abs(y - cy) == rad) {
                        const size_t at = (static_cast<size_t>(y) * w + x) * 4;
                        img[at] = 10; img[at + 1] = 8; img[at + 2] = 252; img[at + 3] = 255;
                    }
                }
            }
        };
        paintCluster(1280, 720, 40);
        paintCluster(1050, 680, 30);
        paintCluster(1510, 740, 25);
        PixelView view{img.data(), img.size(), 0, w, h, 0, 0, w * 4};
        Settings s = settings;
        s.tolerance = 16;
        s.roiWidth = 1000;
        s.roiHeight = 800;

        constexpr int kFrames = 20;
        // Reference: fresh Frame per frame + scalar matcher + separate Ashe & Zarya HUD passes
        const auto t0 = Clock::now();
        for (int i = 0; i < kFrames; ++i) {
            auto f = std::make_unique<Frame>();
            DetectContoursScalarReference(view, s, *f);
        }
        const auto t1 = Clock::now();
        // Optimized: recycled Frame pool + SSE2 SIMD + ROI-scoped clear + division-free BFS
        Frame pooled;
        DetectContoursReuse(view, s, pooled, false); // warm pool once
        const auto t2 = Clock::now();
        for (int i = 0; i < kFrames; ++i) {
            DetectContoursReuse(view, s, pooled, true);
        }
        const auto t3 = Clock::now();
        const double refMs = ElapsedMs(t0, t1) / kFrames;
        const double optMs = ElapsedMs(t2, t3) / kFrames;
        std::printf("[BENCH] Vision 2560x1440 DetectContours (1000x800 ROI): ref-fresh-scalar=%.2f ms/frame, pooled-SSE2=%.2f ms/frame (%.2fx speedup)\n",
                    refMs, optMs, optMs > 0.001 ? refMs / optMs : 0.0);

        // HUD ammo single-pass vs dual-pass benchmark on 2560x1440
        const auto h0 = Clock::now();
        for (int i = 0; i < kFrames; ++i) {
            DetectAsheAmmo(pooled);
            DetectZaryaAmmo(pooled);
        }
        const auto h1 = Clock::now();
        for (int i = 0; i < kFrames; ++i) {
            HudAmmoDetail::DetectHudAmmo(pooled);
        }
        const auto h2 = Clock::now();
        const double hudDualMs = ElapsedMs(h0, h1) / kFrames;
        const double hudSharedMs = ElapsedMs(h1, h2) / kFrames;
        std::printf("[BENCH] Vision 2560x1440 HUD Ammo: dual-pass=%.2f ms/frame, shared-seg=%.2f ms/frame (%.2fx speedup)\n",
                    hudDualMs, hudSharedMs, hudSharedMs > 0.001 ? hudDualMs / hudSharedMs : 0.0);
    }
}

// ============================================================================
// Test 5: Embree 4 SIMD parabolic TraceBatch & 18-slot OccludedBatch parity
// ============================================================================
void TestEmbreeSimdVisibility() {
    using namespace OW;
    // Build a low cover wall at z = 10, x in [-10, 10], y in [0, 2.0]
    std::vector<Vector3> verts;
    std::vector<uint32_t> indices;
    auto addQuad = [&](Vector3 a, Vector3 b, Vector3 c, Vector3 d) {
        const uint32_t base = static_cast<uint32_t>(verts.size());
        verts.push_back(a); verts.push_back(b); verts.push_back(c); verts.push_back(d);
        indices.push_back(base + 0); indices.push_back(base + 1); indices.push_back(base + 2);
        indices.push_back(base + 0); indices.push_back(base + 2); indices.push_back(base + 3);
    };
    // Tessellated low wall (40x20 grid = 1600 triangles for realistic BVH depth)
    for (int ix = 0; ix < 40; ++ix) {
        const float x0 = -10.f + 0.5f * ix;
        const float x1 = x0 + 0.5f;
        for (int iy = 0; iy < 20; ++iy) {
            const float y0 = 0.1f * iy;
            const float y1 = y0 + 0.1f;
            addQuad({x0, y0, 10.f}, {x1, y0, 10.f}, {x1, y1, 10.f}, {x0, y1, 10.f});
        }
    }

    EmbreeWorld::EmbreeWorldScene world;
    std::string err;
    Check(world.LoadFromTriangles(verts, indices, 1u, "batch4_test_wall", &err),
          "EmbreeWorldScene must compile synthetic low wall");
    const auto scene = world.Snapshot();
    Check(scene && scene->Valid(), "Compiled Embree scene must be valid");

    Visibility::HybridEmbreeProvider provider;
    Visibility::FrameContext ctx{};
    ctx.policy = VisibilityPolicy::HybridEmbreeWorld;
    ctx.embreeScene = scene;
    ctx.camera = Vector3(0.f, 1.5f, 0.f);
    ctx.cameraValid = true;
    ctx.nowMs = GetTickCount();

    c_entity target{};
    target.Alive = true;
    target.Vis = true;
    target.pos = Vector3(0.f, 0.f, 20.f);

    // 5a. Over-wall 4-segment parabolic arc (apex at y=4.0 clears wall y<=2.0) -> CLEAR!
    {
        Visibility::BoneVisibilityRequest req{};
        req.entity = &target;
        req.boneId = BONE_HEAD;
        req.rootPosition = Vector3(0.f, 1.2f, 20.f);
        req.resolvedAimPoint = Vector3(0.f, 1.2f, 20.f);
        req.baseActorDecision.actor = RayDecisionStatus::Clear;
        req.chordPlan.segmentCount = 4;
        req.chordPlan.segmentKind = RaySegmentKind::ParabolicChord;
        req.chordPlan.impactPoint = Vector3(0.f, 1.2f, 20.f);
        req.chordPlan.segments[0] = {{0.f, 1.5f, 0.f}, {0.f, 3.5f, 5.f}};
        req.chordPlan.segments[1] = {{0.f, 3.5f, 5.f}, {0.f, 4.0f, 10.f}};
        req.chordPlan.segments[2] = {{0.f, 4.0f, 10.f}, {0.f, 3.0f, 15.f}};
        req.chordPlan.segments[3] = {{0.f, 3.0f, 15.f}, {0.f, 1.2f, 20.f}};

        Visibility::BoneVisibilityResult res{};
        const bool ok = provider.EvaluateBoneVisibility(ctx, req, res);
        Check(ok && !res.staticWorldOccluded && res.ray.world == RayDecisionStatus::Clear,
              "Parabolic arc clearing low wall must evaluate StaticClear via SIMD TraceBatch");
    }

    // 5b. Low parabolic arc hitting wall on segment #2 -> OCCLUDED with segmentIndex == 2!
    {
        Visibility::BoneVisibilityRequest req{};
        req.entity = &target;
        req.boneId = BONE_HEAD;
        req.rootPosition = Vector3(0.f, 1.2f, 20.f);
        req.resolvedAimPoint = Vector3(0.f, 1.2f, 20.f);
        req.baseActorDecision.actor = RayDecisionStatus::Clear;
        req.chordPlan.segmentCount = 4;
        req.chordPlan.segmentKind = RaySegmentKind::ParabolicChord;
        req.chordPlan.impactPoint = Vector3(0.f, 1.2f, 20.f);
        req.chordPlan.segments[0] = {{0.f, 1.5f, 0.f}, {0.f, 1.7f, 4.f}};
        req.chordPlan.segments[1] = {{0.f, 1.7f, 4.f}, {0.f, 1.6f, 8.f}};
        req.chordPlan.segments[2] = {{0.f, 1.6f, 8.f}, {0.f, 1.4f, 14.f}}; // crosses z=10 at y=1.53 (blocked!)
        req.chordPlan.segments[3] = {{0.f, 1.4f, 14.f}, {0.f, 1.2f, 20.f}};

        Visibility::BoneVisibilityResult res{};
        const bool ok = provider.EvaluateBoneVisibility(ctx, req, res);
        Check(!ok && res.staticWorldOccluded && res.ray.world == RayDecisionStatus::Occluded &&
              res.ray.segmentIndex == 2,
              "Blocked parabolic arc must report StaticOccluded on exact earliest segment index 2");
        const auto refHit = scene->TraceSegment(req.chordPlan.segments[2].first,
                                                req.chordPlan.segments[2].second);
        Check(refHit.hit && std::fabs(res.ray.fraction - refHit.fraction) < 1e-4f,
              "SIMD TraceBatch hit fraction must match scalar TraceSegment");
    }

    // 5c. 18-slot coherent OccludedBatch parity vs scalar IsSegmentOccluded
    std::array<std::pair<Vector3, Vector3>, 18> slotSegs{};
    std::array<uint8_t, 18> batchOcc{};
    for (size_t s = 0; s < 18; ++s) {
        const float y = 0.2f + 0.18f * static_cast<float>(s); // spans y=0.2 (blocked) .. y=3.26 (clear)
        slotSegs[s] = {ctx.camera, Vector3(0.f, y, 20.f)};
    }
    scene->OccludedBatch(slotSegs, batchOcc, 1e-4f, /*coherent=*/true);
    int occCount = 0;
    for (size_t s = 0; s < 18; ++s) {
        const uint8_t ref = scene->IsSegmentOccluded(slotSegs[s].first, slotSegs[s].second) ? 1u : 0u;
        Check(batchOcc[s] == ref, "18-slot coherent OccludedBatch must match scalar IsSegmentOccluded");
        occCount += ref;
    }
    Check(occCount > 0 && occCount < 18, "18-slot wall test must have both occluded and clear bones");
}

// ============================================================================
// Test 6: Multi-threaded FramePool concurrency, DisableAndClear & late teardown
// ============================================================================
void TestFramePoolConcurrency() {
    using namespace V2::Vision;

    auto pool = std::make_shared<FramePool>();
    pool->Enable();

    // 6a. Basic recycle & capacity cap (kMaxPooledFrames = 3)
    {
        bool r0 = false, r1 = false, r2 = false, r3 = false;
        auto f0 = pool->Acquire(r0);
        auto f1 = pool->Acquire(r1);
        auto f2 = pool->Acquire(r2);
        auto f3 = pool->Acquire(r3);
        Check(!r0 && !r1 && !r2 && !r3, "First 4 concurrent acquires must be fresh");
        f0->pixels.resize(1024);
        f1->pixels.resize(1024);
        f2->pixels.resize(1024);
        f3->pixels.resize(1024);
        f0.reset(); f1.reset(); f2.reset(); f3.reset();
        Check(pool->PooledCount() == FramePool::kMaxPooledFrames,
              "FramePool must cap retained frames at kMaxPooledFrames");
        bool recycled = false;
        auto reused = pool->Acquire(recycled);
        Check(recycled && reused->pixels.size() == 1024,
              "FramePool::Acquire must return pre-allocated recycled buffer");
    }

    // 6b. Late consumer release after DisableAndClear() (frozen preview held across Stop)
    {
        bool rec = false;
        auto frozen = pool->Acquire(rec);
        frozen->pixels.resize(4096);
        pool->DisableAndClear();
        Check(pool->PooledCount() == 0, "DisableAndClear must empty freelist");
        frozen.reset(); // late release while service is stopped
        Check(pool->PooledCount() == 0,
              "Late-released consumer Frame after DisableAndClear must be deleted, not pinned in pool");
    }

    // 6c. Heavy multi-threaded producer + 4 concurrent consumers + mid-stream DisableAndClear
    {
        pool->Enable();
        std::mutex latestMutex;
        std::shared_ptr<const Frame> latest;
        std::atomic<bool> done{false};
        std::atomic<uint64_t> reads{0};
        std::atomic<uint64_t> recycledCount{0};

        std::array<std::thread, 4> consumers;
        for (auto& th : consumers) {
            th = std::thread([&]() {
                std::shared_ptr<const Frame> held;
                while (!done.load(std::memory_order_acquire)) {
                    std::shared_ptr<const Frame> snap;
                    {
                        std::lock_guard lk(latestMutex);
                        snap = latest;
                    }
                    if (snap) {
                        Check(snap->sequence > 0 && snap->pixels.size() == 256,
                              "Concurrent consumer observed corrupted Vision::Frame");
                        if ((snap->sequence & 7u) == 0u) {
                            held = snap; // simulate frozen preview hold
                        }
                        reads.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                held.reset();
            });
        }

        for (uint64_t seq = 1; seq <= 2000; ++seq) {
            if (seq == 1000) {
                pool->DisableAndClear();
                pool->Enable();
            }
            bool rec = false;
            auto f = pool->Acquire(rec);
            if (rec) recycledCount.fetch_add(1, std::memory_order_relaxed);
            f->sequence = seq;
            f->pixels.assign(256, static_cast<uint8_t>(seq & 0xFFu));
            {
                std::lock_guard lk(latestMutex);
                latest = std::move(f);
            }
        }
        done.store(true, std::memory_order_release);
        for (auto& th : consumers) th.join();
        {
            std::lock_guard lk(latestMutex);
            latest.reset();
        }
        pool->DisableAndClear();
        Check(recycledCount.load() > 1000, "Multi-threaded FramePool should recycle most frames");
        Check(pool->PooledCount() == 0, "FramePool must have 0 pooled frames after final DisableAndClear");
    }

    // 6d. Pool destroyed while a consumer still holds the last Frame (weak_ptr safety)
    {
        auto ephemeralPool = std::make_shared<FramePool>();
        bool rec = false;
        auto survivor = ephemeralPool->Acquire(rec);
        survivor->pixels.resize(512);
        ephemeralPool.reset(); // destroy pool first
        survivor.reset();      // must safely delete Frame without accessing dead pool
    }
}

} // namespace

int main() {
    TestPreparedEnemyBarriers();
    TestBallisticSolver();
    TestAllowedNativeHitWindow();
    TestVisionPipeline();
    TestEmbreeSimdVisibility();
    TestFramePoolConcurrency();

    if (g_failures > 0) {
        std::cerr << "[V3Batch4PerfRefineSelfTest] FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }
    std::cout << "[V3Batch4PerfRefineSelfTest] ALL CHECKS PASSED.\n";
    return 0;
}
